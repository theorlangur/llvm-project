//===--- PCHManager.cpp - Hierarchical & Dynamic PCH Manager -----*- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "PCHManager.h"
#include "CompileCommands.h"
#include "Preamble.h"
#include "TUScheduler.h"
#include "support/Logger.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/Version.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Frontend/PrecompiledPreamble.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Serialization/ASTReader.h"
#include "clang/Serialization/ASTWriter.h"
#include "clang/Serialization/PCHContainerOperations.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Chrono.h"
#include "llvm/Support/CrashRecoveryContext.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <string>
#include <utility>

namespace clang {
namespace clangd {
namespace {

constexpr char kPCHCacheMagic[4] = {'C', 'P', 'C', 'H'};
constexpr uint32_t kPCHCacheSchemaVersion = 3;

std::string normalizeKey(PathRef P) {
  llvm::SmallString<256> Buf(P);
  llvm::sys::path::native(Buf);
  llvm::sys::path::remove_dots(Buf, /*remove_dot_dot=*/true);
  return normalizePathDriveLetter(Buf);
}

llvm::ErrorOr<llvm::vfs::Status> statusWithDriveFallback(llvm::vfs::FileSystem &VFS,
                                                         StringRef Path) {
  auto Status = VFS.status(Path);
  if (!Status &&
      llvm::sys::path::is_style_windows(llvm::sys::path::Style::native)) {
    std::string Alt = normalizePathDriveLetter(Path, true);
    Status = VFS.status(Alt);
    if (!Status) {
      Alt = normalizePathDriveLetter(Path, false);
      Status = VFS.status(Alt);
    }
  }
  return Status;
}

std::string resolveFileEntryNormalized(SourceManager &SM, FileEntryRef FE) {
  StringRef Real = FE.getFileEntry().tryGetRealPathName();
  if (!Real.empty())
    return normalizeKey(Real);
  llvm::SmallString<256> Buf(FE.getName());
  SM.getFileManager().makeAbsolutePath(Buf);
  return normalizeKey(Buf);
}

bool isWorkspaceHeader(PathRef Header, PathRef WorkspaceRoot,
                       PathRef SourceRoot) {
  if (!llvm::sys::path::is_absolute(Header))
    return true;
  if (!WorkspaceRoot.empty() && pathStartsWith(WorkspaceRoot, Header))
    return true;
  if (!SourceRoot.empty() && pathStartsWith(SourceRoot, Header))
    return true;
  return false;
}

class PrecompilePCHAction : public ASTFrontendAction {
public:
  PrecompilePCHAction(SmallVectorImpl<char> *InMemStorage,
                      PreambleCallbacks &Callbacks)
      : InMemStorage(InMemStorage), Callbacks(Callbacks) {}

  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI,
                                                 StringRef InFile) override;

  bool hasEmittedPreamblePCH() const { return HasEmittedPreamblePCH; }

  void setEmittedPreamblePCH(ASTWriter &Writer) {
    HasEmittedPreamblePCH = true;
    Callbacks.AfterPCHEmitted(Writer);
  }

  bool BeginSourceFileAction(CompilerInstance &CI) override {
    assert(CI.getLangOpts().CompilingPCH);
    return ASTFrontendAction::BeginSourceFileAction(CI);
  }

  bool shouldEraseOutputFiles() override { return !hasEmittedPreamblePCH(); }
  bool hasCodeCompletionSupport() const override { return false; }
  bool hasASTFileSupport() const override { return false; }
  TranslationUnitKind getTranslationUnitKind() override { return TU_Prefix; }

private:
  friend class PrecompilePCHConsumer;
  bool HasEmittedPreamblePCH = false;
  SmallVectorImpl<char> *InMemStorage;
  PreambleCallbacks &Callbacks;
};

class PrecompilePCHConsumer : public PCHGenerator {
public:
  PrecompilePCHConsumer(PrecompilePCHAction &Action, Preprocessor &PP,
                        ModuleCache &ModCache, StringRef Isysroot,
                        const CodeGenOptions &CodeGenOpts,
                        SmallVectorImpl<char> *InMemStorage)
      : PCHGenerator(PP, ModCache, "", Isysroot, std::make_shared<PCHBuffer>(),
                     CodeGenOpts,
                     ArrayRef<std::shared_ptr<ModuleFileExtension>>(),
                     /*AllowASTWithErrors=*/true),
        Action(Action), InMemStorage(InMemStorage) {}

  bool HandleTopLevelDecl(DeclGroupRef DG) override {
    Action.Callbacks.HandleTopLevelDecl(DG);
    return true;
  }

  void HandleTranslationUnit(ASTContext &Ctx) override {
    PCHGenerator::HandleTranslationUnit(Ctx);
    if (!hasEmittedPCH())
      return;

    *InMemStorage = std::move(getPCH());
    Action.setEmittedPreamblePCH(getWriter());
  }

  bool shouldSkipFunctionBody(Decl *D) override {
    return Action.Callbacks.shouldSkipFunctionBody(D);
  }

private:
  PrecompilePCHAction &Action;
  SmallVectorImpl<char> *InMemStorage;
};

std::unique_ptr<ASTConsumer>
PrecompilePCHAction::CreateASTConsumer(CompilerInstance &CI, StringRef InFile) {
  std::string Sysroot;
  if (!GeneratePCHAction::ComputeASTConsumerArguments(CI, Sysroot))
    return nullptr;

  if (!CI.getFrontendOpts().RelocatablePCH)
    Sysroot.clear();

  return std::make_unique<PrecompilePCHConsumer>(
      *this, CI.getPreprocessor(), CI.getModuleCache(), Sysroot,
      CI.getCodeGenOpts(), InMemStorage);
}

class SharedMemoryBuffer : public llvm::MemoryBuffer {
  std::shared_ptr<const llvm::MemoryBuffer> Owner;
  std::string Name;

public:
  SharedMemoryBuffer(std::shared_ptr<const llvm::MemoryBuffer> Owner,
                     StringRef Name = "")
      : Owner(std::move(Owner)), Name(Name.str()) {
    init(this->Owner->getBufferStart(), this->Owner->getBufferEnd(),
         /*RequiresNullTerminator=*/false);
  }
  StringRef getBufferIdentifier() const override { return Name; }
  BufferKind getBufferKind() const override { return MemoryBuffer_Malloc; }
};

class CppFilePreambleCallbacks : public PreambleCallbacks {
public:
  CppFilePreambleCallbacks(PathRef File) : File(File) {}

  IncludeStructure takeIncludes() { return std::move(Includes); }
  include_cleaner::PragmaIncludes takePragmaIncludes() {
    return std::move(Pragmas);
  }
  std::optional<CapturedASTCtx> takeLife() { return std::move(CapturedCtx); }

  void AfterExecute(CompilerInstance &CI) override {
    if (CI.getASTReader()) {
      CI.getASTReader()->setDeserializationListener(nullptr);
      CI.getASTReader()->StartTranslationUnit(nullptr);
    }
    CI.getASTContext().setASTMutationListener(nullptr);
    CapturedCtx.emplace(CI);
  }

  void BeforeExecute(CompilerInstance &CI) override {
    CanonIncludes.addSystemHeadersMapping(CI.getLangOpts());
    Pragmas.record(CI);
  }

  void InitiateIncludeCollection(CompilerInstance &CI) {
    Includes.collect(CI);
  }

private:
  PathRef File;
  std::optional<CapturedASTCtx> CapturedCtx;
  IncludeStructure Includes;
  CanonicalIncludes CanonIncludes;
  include_cleaner::PragmaIncludes Pragmas;
};

} // namespace

bool PCHManager::DbgLog = false;

PCHManager::PCHManager(const GlobalCompilationDatabase &CDB,
                       const ThreadsafeFS &TFS, ParsingCallbacks &Callbacks,
                       const Options &Opts)
    : CDB(CDB), TFS(TFS), Callbacks(Callbacks),
      OnProgress(Opts.OnProgress), WaitForInit(Opts.WaitForInit),
      WorkspaceRoot(Opts.WorkspaceRoot), ClangdCacheDir(Opts.ClangdCacheDir),
      MaxConcurrency(Opts.MaxConcurrency
                         ? Opts.MaxConcurrency
                         : std::clamp(std::thread::hardware_concurrency() / 2,
                                      2u, 8u)),
      MaxDynamicPCHs(Opts.MaxDynamicPCHs) {
  DbgLog = Opts.DbgLog;
  ThreadPool.runAsync("pch-worker",
                      [this, Ctx(Context::current().clone())]() mutable {
                        WithContext BGContext(std::move(Ctx));
                        Queue.work();
                      });
  DebounceThread = std::thread([this, Ctx(Context::current().clone())]() mutable {
    WithContext BGContext(std::move(Ctx));
    debounceLoop();
  });
  CommandsChanged =
      CDB.watch([this](const std::vector<std::string> &ChangedFiles) {
        enqueue(ChangedFiles, FSType());
      });
  PCHAnnounce =
      CDB.watch([this](const std::vector<PCHSpec> &Specs) { enqueue(Specs); });
  CDB.replayPCHAnnounce();
}

void PCHManager::stop() {
  ShuttingDown.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> Lock(ChangedMtx);
    StopDebouncer = true;
  }
  ChangedCV.notify_all();
  Queue.stop();
  InitCV.notify_all();
  {
    shared_lck Lock(PCHLock);
    for (const auto &I : PCHs)
      I->CV.notify_all();
  }
  {
    shared_lck DynLock(DynamicPCHLock);
    for (const auto &Entry : DynamicPCHs)
      Entry.second->CV.notify_all();
  }
}

PCHManager::~PCHManager() {
  // Subscriptions must be destroyed or stopped before Queue/ThreadPools.
  CommandsChanged = {};
  PCHAnnounce = {};
  stop();
  if (DebounceThread.joinable())
    DebounceThread.join();
  ThreadPool.wait();
  CacheWritePool.wait();
}

void PCHManager::enqueue(std::vector<std::string> ChangedFiles, FSType FS) {
  Queue.push(changedFilesTask(std::move(ChangedFiles), std::move(FS)));
}

void PCHManager::enqueue(std::vector<PCHSpec> AnnouncedPCHs) {
  Queue.push(announcedPCHTask(std::move(AnnouncedPCHs)));
}

PCHQueue::Task
PCHManager::changedFilesTask(std::vector<std::string> ChangedFiles, FSType FS) {
  PCHQueue::Task T([this, Files = std::move(ChangedFiles),
                    FS = std::move(FS)]() mutable {
    // Empty FS signals CDB/configuration changes; verify command hashes too.
    invalidateAffectedPCH(Files, FS, /*CheckCommandHashes=*/!FS);
    rebuildInvalidatedPCH(std::move(FS));
  });
  T.ThreadPri = llvm::ThreadPriority::Default;
  return T;
}

void PCHManager::debounceLoop() {
  using namespace std::chrono_literals;
  std::unique_lock<std::mutex> Lock(ChangedMtx);
  while (true) {
    ChangedCV.wait(Lock, [&] { return StopDebouncer || !Changed.empty(); });
    if (StopDebouncer)
      return;

    auto TargetTime = ChangedLastTime + 2000ms;
    if (std::chrono::steady_clock::now() < TargetTime) {
      ChangedCV.wait_until(Lock, TargetTime,
                           [&] { return StopDebouncer; });
      if (StopDebouncer)
        return;
      // If more edits arrived while waiting, keep debouncing.
      if (std::chrono::steady_clock::now() < ChangedLastTime + 2000ms)
        continue;
    }

    std::vector<std::string> Batch = std::move(Changed);
    Changed.clear();
    FSType BatchFS = std::move(ChangedFS);
    ChangedFS = nullptr;
    Lock.unlock();

    if (DbgLog)
      log("(PCH) sending {0} debounced changed file(s) for processing",
          Batch.size());
    enqueue(std::move(Batch), std::move(BatchFS));

    Lock.lock();
  }
}

std::optional<std::string> PCHManager::getPCHCacheDirFor(PathRef File) const {
  std::string CacheName = ClangdCacheDir.empty() ? "clangd" : ClangdCacheDir;
  if (auto PI = CDB.getProjectInfo(File)) {
    llvm::SmallString<128> StorageDir(PI->SourceRoot);
    if (!PI->ClangdCacheDir.empty())
      CacheName = PI->ClangdCacheDir;
    llvm::sys::path::append(StorageDir, ".cache", CacheName, "pch");
    return std::string(StorageDir);
  }
  if (WorkspaceRoot && !WorkspaceRoot->empty()) {
    llvm::SmallString<128> StorageDir(*WorkspaceRoot);
    llvm::sys::path::append(StorageDir, ".cache", CacheName, "pch");
    return std::string(StorageDir);
  }
  return std::nullopt;
}

bool PCHManager::checkChangedFile(PathRef File, FSType FS, bool Force,
                                  bool Immediate) {
  std::string FileStr = File.str();
  return checkChangedFiles(llvm::ArrayRef<std::string>(FileStr), std::move(FS),
                           Force, Immediate);
}

bool PCHManager::checkChangedFiles(llvm::ArrayRef<std::string> Files, FSType FS,
                                   bool Force, bool Immediate) {
  if (ShuttingDown.load(std::memory_order_acquire) ||
      !Initialized.load(std::memory_order_acquire)) {
    if (DbgLog)
      log("(PCH) checkChangedFiles: not initialized or shutting down");
    return false;
  }

  std::vector<std::string> MatchedNormFiles;
  llvm::StringSet<> SeenNorm;
  {
    shared_lck SharedAccess(UsedHeadersLock);
    for (const std::string &File : Files) {
      std::string NormFile = normalizeKey(File);
      if (!SeenNorm.insert(NormFile).second)
        continue;
      bool Tracked = AllUsedHeaders.contains(NormFile);
      if (!Tracked) {
        std::string AltUpper = normalizePathDriveLetter(NormFile, true);
        std::string AltLower = normalizePathDriveLetter(NormFile, false);
        Tracked =
            AllUsedHeaders.contains(AltUpper) || AllUsedHeaders.contains(AltLower);
      }
      if (!Tracked) {
        if (DbgLog)
          log("(PCH) file {0} doesn't affect any PCHs", NormFile);
        continue;
      }
      MatchedNormFiles.push_back(std::move(NormFile));
    }
  }

  if (MatchedNormFiles.empty())
    return false;

  if (Immediate) {
    llvm::StringSet<> MatchedSet;
    for (const std::string &NormFile : MatchedNormFiles)
      MatchedSet.insert(NormFile);
    {
      std::lock_guard<std::mutex> Lock(ChangedMtx);
      llvm::erase_if(Changed, [&](const std::string &Pending) {
        StringRef S(Pending);
        if (S.starts_with("*"))
          S = S.drop_front(1);
        return MatchedSet.contains(S);
      });
    }
    // Synchronously drop stale snapshots so concurrent TU parses don't consume
    // an outdated PCH while the queued invalidation+rebuild wave runs. Never
    // mutate ItemState outside the single pch-worker Queue, or an in-flight
    // rebuild wave could deadlock waiting on a parent's Rebuild state.
    dropSnapshotsForChangedFiles(MatchedNormFiles);
    std::vector<std::string> ForcedEntries;
    ForcedEntries.reserve(MatchedNormFiles.size());
    for (const std::string &NormFile : MatchedNormFiles)
      ForcedEntries.push_back("*" + NormFile);
    PCHQueue::Task T = changedFilesTask(std::move(ForcedEntries), std::move(FS));
    T.QueuePri = 10;
    Queue.push(std::move(T));
    return true;
  }

  {
    std::lock_guard<std::mutex> Lock(ChangedMtx);
    ChangedLastTime = std::chrono::steady_clock::now();
    for (const std::string &NormFile : MatchedNormFiles)
      Changed.push_back(Force ? ("*" + NormFile) : NormFile);
    ChangedFS = std::move(FS);
  }
  ChangedCV.notify_one();
  return true;
}

bool PCHManager::blockUntilIdle(Deadline D) const {
  std::vector<std::string> Pending;
  FSType PendingFS;
  {
    std::lock_guard<std::mutex> Lock(ChangedMtx);
    if (!Changed.empty()) {
      Pending = std::move(Changed);
      Changed.clear();
      PendingFS = std::move(ChangedFS);
      ChangedFS = nullptr;
    }
  }
  if (!Pending.empty())
    const_cast<PCHManager *>(this)->enqueue(std::move(Pending),
                                            std::move(PendingFS));
  if (!Queue.blockUntilIdle(D))
    return false;
  return CacheWritePool.wait(D);
}

void PCHManager::updateAllHeaders() {
  llvm::StringSet<> NewAllHeaders;
  std::vector<shared_pch_item> StaticItems;
  {
    shared_lck SharedAccessToPCH(PCHLock);
    StaticItems = PCHs;
  }
  for (const auto &I : StaticItems) {
    std::lock_guard<std::mutex> Meta(I->MetaMu);
    for (const auto &H : I->Includes)
      NewAllHeaders.insert(normalizeKey(H));
    NewAllHeaders.insert(normalizeKey(I->Spec.PCHHeader));
  }

  std::vector<shared_pch_item> DynItems;
  {
    shared_lck DynLock(DynamicPCHLock);
    DynItems.reserve(DynamicPCHs.size());
    for (const auto &Entry : DynamicPCHs)
      DynItems.push_back(Entry.second);
  }
  for (const auto &Item : DynItems) {
    std::lock_guard<std::mutex> Meta(Item->MetaMu);
    for (const auto &H : Item->DynamicIncludes)
      NewAllHeaders.insert(normalizeKey(H.getKey()));
    if (!Item->Spec.UmbrellaHeader.empty())
      NewAllHeaders.insert(normalizeKey(Item->Spec.UmbrellaHeader));
  }

  std::unique_lock<std::shared_timed_mutex> ExclusiveAccess(UsedHeadersLock);
  AllUsedHeaders = std::move(NewAllHeaders);
}

PCHQueue::Task
PCHManager::announcedPCHTask(std::vector<PCHSpec> AnnouncedPCHs) {
  PCHQueue::Task T([this, Specs = std::move(AnnouncedPCHs)]() mutable {
    if (!Initialized.load(std::memory_order_acquire))
      log("(PCH) initializing ({0} announced)", Specs.size());
    analyzePCHDependencies(std::move(Specs));

    if (!Initialized.load(std::memory_order_acquire)) {
      Initialized.store(true, std::memory_order_release);
      InitCV.notify_all();
    }

    rebuildInvalidatedPCH(FSType());
    log("(PCH) updated after announce");
  });
  T.ThreadPri = llvm::ThreadPriority::Default;
  return T;
}

void PCHManager::analyzePCHDependencies(std::vector<PCHSpec> PCHSpecs) {
  {
    shared_lck ReadAccessToPCH(PCHLock);
    for (auto &I : PCHs) {
      {
        uniq_lck FullLock(I->Lock);
        I->Retired.store(true, std::memory_order_release);
        I->setSnapshot(nullptr);
        I->ItemState.store(PCHItem::State::Invalid, std::memory_order_release);
      }
      I->CV.notify_all();
    }
  }

  {
    uniq_lck ExclusiveAccessToPCH(PCHLock);
    PCHs.clear();
    StaticPCHMap.clear();
    PCHs.reserve(PCHSpecs.size());

    // 1. Partition PCHs with no parent dependency.
    auto NoDepIt = std::partition(PCHSpecs.begin(), PCHSpecs.end(),
                                  [](const PCHSpec &S) {
                                    return S.ParentPCHHeader.empty();
                                  });
    for (auto J = PCHSpecs.begin(); J != NoDepIt; ++J) {
      auto Item = std::make_shared<PCHItem>(std::move(*J));
      StaticPCHMap[normalizeKey(Item->Spec.PCHHeader)] = Item;
      PCHs.push_back(std::move(Item));
    }

    // 2. Iteratively link dependent levels.
    auto PartBeg = NoDepIt;
    auto End = PCHSpecs.end();
    while (PartBeg != End) {
      auto NewPartEnd =
          std::partition(PartBeg, End, [&](const PCHSpec &S) {
            return StaticPCHMap.contains(normalizeKey(S.ParentPCHHeader));
          });
      if (NewPartEnd == PartBeg) {
        // Unresolved cycle or missing parent: emit remaining as root PCHs to
        // avoid infinite loop.
        for (auto J = PartBeg; J != End; ++J) {
          auto Item = std::make_shared<PCHItem>(std::move(*J));
          StaticPCHMap[normalizeKey(Item->Spec.PCHHeader)] = Item;
          PCHs.push_back(std::move(Item));
        }
        break;
      }

      for (auto J = PartBeg; J != NewPartEnd; ++J) {
        std::string ParentKey = normalizeKey(J->ParentPCHHeader);
        auto Item = std::make_shared<PCHItem>(std::move(*J));
        if (auto DepIt = StaticPCHMap.find(ParentKey);
            DepIt != StaticPCHMap.end()) {
          DepIt->second->DependOnMe.push_back(Item);
          Item->IdependOn.push_back(DepIt->second);
        }
        StaticPCHMap[normalizeKey(Item->Spec.PCHHeader)] = Item;
        PCHs.push_back(std::move(Item));
      }
      PartBeg = NewPartEnd;
    }
  }

  // Re-link any active dynamic PCHs onto the updated static PCH hierarchy so
  // rescanning compile_commands / stdafx never drops open headers' PCHs.
  uniq_lck DynLock(DynamicPCHLock);
  shared_lck ReadPCH(PCHLock);
  for (auto It = DynamicPCHs.begin(); It != DynamicPCHs.end();) {
    auto &DynItem = It->second;
    std::string DynPCHHeader;
    {
      std::lock_guard<std::mutex> Meta(DynItem->MetaMu);
      DynPCHHeader = DynItem->Spec.PCHHeader;
    }
    auto NewSpec = CDB.getPCHSpec(DynPCHHeader);
    if (!NewSpec || !NewSpec->IsDynamic) {
      shared_pch_item Removed = std::move(It->second);
      DynamicPCHs.erase(It++);
      {
        uniq_lck FullLock(Removed->Lock);
        Removed->Retired.store(true, std::memory_order_release);
        Removed->setSnapshot(nullptr);
        Removed->ItemState.store(PCHItem::State::Invalid,
                                 std::memory_order_release);
      }
      Removed->CV.notify_all();
      continue;
    }
    shared_pch_item NewParent;
    if (!NewSpec->ParentPCHHeader.empty()) {
      if (auto PIt =
              StaticPCHMap.find(normalizeKey(NewSpec->ParentPCHHeader));
          PIt != StaticPCHMap.end()) {
        NewParent = PIt->second;
      }
    }
    {
      std::lock_guard<std::mutex> Meta(DynItem->MetaMu);
      DynItem->IdependOn.clear();
      DynItem->Spec = std::move(*NewSpec);
      if (NewParent)
        DynItem->IdependOn.push_back(NewParent);
    }
    if (NewParent) {
      std::lock_guard<std::mutex> ParentMeta(NewParent->MetaMu);
      llvm::erase_if(NewParent->DependOnMe,
                     [](const weak_pch_item &W) { return W.expired(); });
      NewParent->DependOnMe.push_back(DynItem);
    }
    DynItem->invalidate();
    ++It;
  }
}

unsigned PCHManager::PCHItem::invalidate() {
  unsigned Res = 0;
  std::vector<shared_pch_item> Children;
  {
    uniq_lck FullLock(Lock);
    setSnapshot(nullptr);
    if (ItemState.load(std::memory_order_relaxed) != PCHItem::State::Rebuild) {
      ++Res;
      ItemState.store(PCHItem::State::Rebuild, std::memory_order_release);
      ++Version;
    }
    std::lock_guard<std::mutex> Meta(MetaMu);
    Children.reserve(DependOnMe.size());
    size_t WriteIdx = 0;
    for (size_t ReadIdx = 0; ReadIdx < DependOnMe.size(); ++ReadIdx) {
      if (auto D = DependOnMe[ReadIdx].lock()) {
        Children.push_back(std::move(D));
        if (WriteIdx != ReadIdx)
          DependOnMe[WriteIdx] = std::move(DependOnMe[ReadIdx]);
        ++WriteIdx;
      }
    }
    DependOnMe.resize(WriteIdx);
  }
  CV.notify_all();

  if (Res) {
    for (auto &Child : Children)
      Res += Child->invalidate();
  }
  return Res;
}

void PCHManager::PCHItem::dropSnapshotCascade() {
  setSnapshot(nullptr);
  std::vector<shared_pch_item> Children;
  {
    std::lock_guard<std::mutex> Meta(MetaMu);
    Children.reserve(DependOnMe.size());
    for (const auto &W : DependOnMe) {
      if (auto D = W.lock())
        Children.push_back(std::move(D));
    }
  }
  for (auto &Child : Children)
    Child->dropSnapshotCascade();
}

bool PCHManager::dropSnapshotsForChangedFile(PathRef NormFile) {
  return dropSnapshotsForChangedFiles({NormFile.str()});
}

bool PCHManager::dropSnapshotsForChangedFiles(
    const std::vector<std::string> &NormFiles) {
  if (NormFiles.empty())
    return false;
  bool Hit = false;
  auto MatchesAny = [&](PathRef Candidate) {
    std::string NormCand = normalizeKey(Candidate);
    for (const std::string &NormFile : NormFiles) {
      if (NormCand == NormFile || pathEqual(NormCand, NormFile))
        return true;
    }
    return false;
  };

  std::vector<shared_pch_item> StaticItems;
  {
    shared_lck SharedPCH(PCHLock);
    StaticItems = PCHs;
  }
  for (const auto &UI : StaticItems) {
    bool Match = false;
    {
      std::lock_guard<std::mutex> Meta(UI->MetaMu);
      Match = MatchesAny(UI->Spec.PCHHeader);
      if (!Match) {
        for (const std::string &Inc : UI->Includes) {
          if (MatchesAny(Inc)) {
            Match = true;
            break;
          }
        }
      }
    }
    if (Match) {
      UI->dropSnapshotCascade();
      Hit = true;
    }
  }

  std::vector<shared_pch_item> DynItems;
  {
    shared_lck DynLock(DynamicPCHLock);
    DynItems.reserve(DynamicPCHs.size());
    for (const auto &Entry : DynamicPCHs)
      DynItems.push_back(Entry.second);
  }
  for (const auto &Item : DynItems) {
    // Dynamic PCHs stop BEFORE Spec.PCHHeader, so editing Spec.PCHHeader itself
    // does not invalidate its prefix snapshot; only UmbrellaHeader and
    // DynamicIncludes contribute to the dynamic PCH content.
    bool Match = false;
    {
      std::lock_guard<std::mutex> Meta(Item->MetaMu);
      Match = !Item->Spec.UmbrellaHeader.empty() &&
              MatchesAny(Item->Spec.UmbrellaHeader);
      if (!Match) {
        for (const auto &H : Item->DynamicIncludes) {
          if (MatchesAny(H.getKey())) {
            Match = true;
            break;
          }
        }
      }
    }
    if (Match) {
      Item->dropSnapshotCascade();
      Hit = true;
    }
  }
  return Hit;
}

PCHManager::PCHItem::IncFileState::IncFileState(const llvm::vfs::Status &S)
    : Size(S.getSize()),
      ModTime(llvm::sys::toTimePoint(
          llvm::sys::toTimeT(S.getLastModificationTime()))) {}

bool PCHManager::PCHItem::IncFileState::compare(StringRef Path,
                                                const llvm::vfs::Status &S,
                                                llvm::vfs::FileSystem &VFS,
                                                bool CheckMD5) {
  if (Size != S.getSize())
    return false;
  auto TModTime =
      llvm::sys::toTimePoint(llvm::sys::toTimeT(S.getLastModificationTime()));
  if (ModTime != TModTime) {
    if (CheckMD5 && MD5 != llvm::MD5::MD5Result{}) {
      if (auto Buf = VFS.getBufferForFile(Path)) {
        auto TMD5 = llvm::MD5::hash(
            llvm::arrayRefFromStringRef((*Buf)->getBuffer()));
        if (TMD5 != MD5) {
          if (DbgLog)
            log("(PCH) MD5 changed for {0}", Path);
          return false;
        }
        ModTime = TModTime;
        return true;
      }
    }
    return false;
  }
  return true;
}

bool PCHManager::PCHItem::isAnyIncludeStateDifferent(FSType &VFS,
                                                     PathRef WorkspaceRoot,
                                                     PathRef SourceRoot) {
  for (auto &[Path, State] : IncludeStates) {
    bool CheckMD5 = isWorkspaceHeader(Path, WorkspaceRoot, SourceRoot);
    auto Status = statusWithDriveFallback(*VFS, Path);
    if (!Status) {
      if (DbgLog)
        elog("(PCH) Missing include while checking cache: {0}", Path);
      return true;
    }
    if (!State.compare(Path, *Status, *VFS, CheckMD5)) {
      if (DbgLog)
        elog("(PCH) Include state changed for {0}", Path);
      return true;
    }
  }
  return false;
}

bool PCHManager::PCHItem::isIncludeStateDifferent(StringRef Path, FSType &VFS,
                                                  bool CheckMD5) {
  auto It = IncludeStates.find(normalizeKey(Path));
  if (It == IncludeStates.end())
    It = IncludeStates.find(Path);
  if (It == IncludeStates.end())
    return false;
  auto Status = statusWithDriveFallback(*VFS, Path);
  if (Status)
    return !It->getValue().compare(Path, *Status, *VFS, CheckMD5);
  return true;
}

void PCHManager::PCHItem::updateIncludeStates(
    FSType &VFS, PathRef WorkspaceRoot, PathRef SourceRoot,
    const std::vector<std::string> &StaticIncludes,
    const llvm::StringSet<> &DynIncludes, PathRef SelfHeader) {
  IncludeStates.clear();
  auto Record = [&](StringRef IncPath) {
    std::string NormInc = normalizeKey(IncPath);
    if (auto S = statusWithDriveFallback(*VFS, IncPath)) {
      auto [It, Inserted] = IncludeStates.insert_or_assign(NormInc, *S);
      bool InWS = isWorkspaceHeader(NormInc, WorkspaceRoot, SourceRoot);
      It->second.IsWorkspace = InWS;
      if (InWS) {
        if (auto Buf = VFS->getBufferForFile(IncPath)) {
          It->second.MD5 =
              llvm::MD5::hash(llvm::arrayRefFromStringRef((*Buf)->getBuffer()));
        } else {
          It->second.MD5 = {};
        }
      } else {
        It->second.MD5 = {};
      }
    }
  };

  if (Dynamic) {
    for (const auto &H : DynIncludes)
      Record(H.getKey());
  } else {
    if (!SelfHeader.empty())
      Record(SelfHeader);
    for (const auto &I : StaticIncludes)
      Record(I);
  }
}

unsigned
PCHManager::invalidateAffectedPCH(const std::vector<std::string> &ChangedFiles,
                                  FSType FS, bool CheckCommandHashes) {
  unsigned Invalidated = 0;
  llvm::StringSet<> ChangedSet;
  llvm::StringSet<> ForcedSet;
  for (const std::string &Raw : ChangedFiles) {
    bool Forced = !Raw.empty() && Raw[0] == '*';
    std::string Norm = normalizeKey(Forced ? StringRef(Raw).drop_front(1)
                                           : StringRef(Raw));
    ChangedSet.insert(Norm);
    if (Forced)
      ForcedSet.insert(Norm);
  }

  FSType CheckFS = FS ? FS : TFS.view(std::nullopt);

  auto DidCommandChange = [&](const PCHItem &Item) -> bool {
    uint64_t PrevHash = Item.LastCmdHash.load(std::memory_order_acquire);
    if (!CheckCommandHashes || PrevHash == 0)
      return false;
    std::string Header;
    {
      std::lock_guard<std::mutex> Meta(Item.MetaMu);
      Header = Item.Spec.PCHHeader;
    }
    if (!Item.Dynamic) {
      if (auto Cmd = CDB.getCompileCommand(Header))
        return computeCommandHash(*Cmd) != PrevHash;
    } else {
      if (auto Spec = CDB.getPCHSpec(Header))
        return computeCommandHash(Spec->BuildCommand) != PrevHash;
    }
    return false;
  };

  std::string WRoot = WorkspaceRoot.value_or("");
  std::vector<shared_pch_item> StaticItems;
  {
    shared_lck SharedPCH(PCHLock);
    StaticItems = PCHs;
  }
  for (auto &UI : StaticItems) {
    PCHItem &Item = *UI;
    auto CurState = Item.ItemState.load(std::memory_order_acquire);
    if (CurState == PCHItem::State::Rebuild)
      continue;
    if (CurState == PCHItem::State::Valid && !Item.getSnapshot()) {
      Invalidated += Item.invalidate();
      continue;
    }

    std::string PCHHeader;
    std::vector<std::string> LocalIncludes;
    {
      std::lock_guard<std::mutex> Meta(Item.MetaMu);
      PCHHeader = Item.Spec.PCHHeader;
      LocalIncludes = Item.Includes;
    }

    std::string SRoot;
    if (auto PI = CDB.getProjectInfo(PCHHeader))
      SRoot = PI->SourceRoot;

    if (ChangedSet.contains(normalizeKey(PCHHeader)) || DidCommandChange(Item)) {
      Invalidated += Item.invalidate();
      continue;
    }

    for (const std::string &S : LocalIncludes) {
      std::string NormInc = normalizeKey(S);
      if (!ChangedSet.contains(NormInc))
        continue;
      bool Forced = ForcedSet.contains(NormInc);
      if (Forced ||
          Item.isIncludeStateDifferent(
              S, CheckFS, isWorkspaceHeader(S, WRoot, SRoot))) {
        Invalidated += Item.invalidate();
        break;
      }
    }
  }

  std::vector<shared_pch_item> DynItems;
  {
    shared_lck DynLock(DynamicPCHLock);
    DynItems.reserve(DynamicPCHs.size());
    for (auto &Entry : DynamicPCHs)
      DynItems.push_back(Entry.second);
  }
  for (auto &DynPtr : DynItems) {
    PCHItem &Item = *DynPtr;
    auto CurState = Item.ItemState.load(std::memory_order_acquire);
    if (CurState == PCHItem::State::Rebuild)
      continue;
    if (CurState == PCHItem::State::Valid && !Item.getSnapshot()) {
      Invalidated += Item.invalidate();
      continue;
    }

    std::string PCHHeader;
    std::string UmbrellaHeader;
    shared_pch_item Parent;
    std::vector<std::string> LocalDynIncludes;
    {
      std::lock_guard<std::mutex> Meta(Item.MetaMu);
      PCHHeader = Item.Spec.PCHHeader;
      UmbrellaHeader = Item.Spec.UmbrellaHeader;
      if (!Item.IdependOn.empty())
        Parent = Item.IdependOn[0];
      LocalDynIncludes.reserve(Item.DynamicIncludes.size());
      for (const auto &H : Item.DynamicIncludes)
        LocalDynIncludes.push_back(H.getKey().str());
    }

    bool ParentRebuilding = false;
    for (shared_pch_item P = Parent; P;) {
      if (P->ItemState.load(std::memory_order_acquire) ==
          PCHItem::State::Rebuild) {
        ParentRebuilding = true;
        break;
      }
      shared_pch_item Next;
      {
        std::lock_guard<std::mutex> Meta(P->MetaMu);
        if (!P->IdependOn.empty())
          Next = P->IdependOn[0];
      }
      P = std::move(Next);
    }
    if (ParentRebuilding) {
      Invalidated += Item.invalidate();
      continue;
    }

    if ((!UmbrellaHeader.empty() &&
         ChangedSet.contains(normalizeKey(UmbrellaHeader))) ||
        DidCommandChange(Item)) {
      Invalidated += Item.invalidate();
      continue;
    }

    std::string SRoot;
    if (auto PI = CDB.getProjectInfo(PCHHeader))
      SRoot = PI->SourceRoot;

    for (const std::string &Inc : LocalDynIncludes) {
      std::string NormInc = normalizeKey(Inc);
      if (!ChangedSet.contains(NormInc))
        continue;
      bool Forced = ForcedSet.contains(NormInc);
      if (Forced ||
          Item.isIncludeStateDifferent(
              Inc, CheckFS, isWorkspaceHeader(Inc, WRoot, SRoot))) {
        Invalidated += Item.invalidate();
        break;
      }
    }
  }
  return Invalidated;
}

void PCHManager::invalidateStalePCH(shared_pch_item StaleItem, PathRef HdrPath,
                                    FSType OverlayFS) {
  if (ShuttingDown.load(std::memory_order_acquire))
    return;
  if (StaleItem)
    StaleItem->dropSnapshotCascade();
  std::string NormHdr = normalizeKey(HdrPath);
  dropSnapshotsForChangedFile(NormHdr);

  std::string ForcedEntry = "*" + NormHdr;
  PCHQueue::Task T([this, StaleItem = std::move(StaleItem),
                    Entry = std::move(ForcedEntry),
                    FS = std::move(OverlayFS)]() mutable {
    if (ShuttingDown.load(std::memory_order_acquire))
      return;
    invalidateAffectedPCH({Entry}, FS, /*CheckCommandHashes=*/false);
    if (StaleItem &&
        StaleItem->ItemState.load(std::memory_order_acquire) !=
            PCHItem::State::Rebuild) {
      bool StillActive = false;
      if (StaleItem->Dynamic) {
        shared_lck DynLock(DynamicPCHLock);
        for (const auto &E : DynamicPCHs) {
          if (E.second.get() == StaleItem.get()) {
            StillActive = true;
            break;
          }
        }
      } else {
        shared_lck Lock(PCHLock);
        for (const auto &I : PCHs) {
          if (I.get() == StaleItem.get()) {
            StillActive = true;
            break;
          }
        }
      }
      if (StillActive)
        StaleItem->invalidate();
    }
    rebuildInvalidatedPCH(std::move(FS));
  });
  T.QueuePri = 10;
  Queue.push(std::move(T));
}

std::optional<PCHManager::PCHItem::IncFileState>
PCHManager::PCHItem::IncFileState::read(StringRef &Data) {
  constexpr size_t Needed = 8 + 8 + 1 + sizeof(MD5);
  if (Data.size() < Needed)
    return std::nullopt;
  IncFileState Res;
  Res.Size = llvm::support::endian::read64le(Data.data());
  Data = Data.drop_front(8);
  uint64_t UnixTime = llvm::support::endian::read64le(Data.data());
  Data = Data.drop_front(8);
  Res.ModTime = llvm::sys::toTimePoint(UnixTime);
  Res.IsWorkspace = Data[0] != 0;
  Data = Data.drop_front(1);
  std::memcpy(Res.MD5.data(), Data.data(), sizeof(Res.MD5));
  Data = Data.drop_front(sizeof(Res.MD5));
  return Res;
}

void PCHManager::PCHItem::IncFileState::write(llvm::raw_ostream &OS) const {
  uint64_t Sz = Size;
  uint64_t UnixEpoch = llvm::sys::toTimeT(ModTime);
  char Buf[17];
  llvm::support::endian::write64le(Buf, Sz);
  llvm::support::endian::write64le(Buf + 8, UnixEpoch);
  Buf[16] = IsWorkspace ? 1 : 0;
  OS.write(Buf, sizeof(Buf));
  OS.write(reinterpret_cast<const char *>(MD5.data()), sizeof(MD5));
}

bool PCHManager::tryAddDynamicPCH(PathRef File, FSType FS) {
  if (ShuttingDown.load(std::memory_order_acquire))
    return false;
  auto Spec = CDB.getPCHSpec(File);
  if (!Spec || !Spec->IsDynamic)
    return false;

  if (!Initialized.load(std::memory_order_acquire)) {
    shared_lck Lock(PCHLock);
    auto Start = std::chrono::steady_clock::now();
    while (!InitCV.wait_for(Lock, std::chrono::seconds(15), [&] {
      return ShuttingDown.load(std::memory_order_acquire) ||
             Initialized.load(std::memory_order_acquire);
    })) {
      auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - Start)
                        .count();
      elog("(PCH) tryAddDynamicPCH('{0}') still waiting {1}s for initialization",
           File, Waited);
    }
    if (ShuttingDown.load(std::memory_order_acquire))
      return false;
  }

  std::string Key = normalizeKey(File);
  {
    uniq_lck Lock(DynamicPCHLock);
    if (auto It = DynamicPCHs.find(Key); It != DynamicPCHs.end()) {
      shared_pch_item Existing = It->second;
      Existing->LastUsedSeq.store(++DynamicUseSeq, std::memory_order_relaxed);
      auto St = Existing->ItemState.load(std::memory_order_acquire);
      bool NeedsSelfHeal =
          (St == PCHItem::State::Invalid) ||
          (St == PCHItem::State::Valid && !Existing->getSnapshot());
      Lock.unlock();
      if (NeedsSelfHeal) {
        Queue.push(PCHQueue::Task([this, Existing = std::move(Existing),
                                   FS = std::move(FS)]() mutable {
          if (ShuttingDown.load(std::memory_order_acquire))
            return;
          auto CurSt = Existing->ItemState.load(std::memory_order_acquire);
          if (CurSt == PCHItem::State::Invalid ||
              (CurSt == PCHItem::State::Valid && !Existing->getSnapshot())) {
            Existing->invalidate();
            rebuildInvalidatedPCH(std::move(FS));
          }
        }));
      }
      return true;
    }

    shared_pch_item ParentItem;
    if (!Spec->ParentPCHHeader.empty()) {
      shared_lck ReadPCH(PCHLock);
      if (auto It = StaticPCHMap.find(normalizeKey(Spec->ParentPCHHeader));
          It != StaticPCHMap.end())
        ParentItem = It->second;
    }

    auto Item = std::make_shared<PCHItem>(std::move(*Spec));
    if (ParentItem) {
      Item->IdependOn.push_back(ParentItem);
      std::lock_guard<std::mutex> ParentMeta(ParentItem->MetaMu);
      llvm::erase_if(ParentItem->DependOnMe,
                     [](const weak_pch_item &W) { return W.expired(); });
      ParentItem->DependOnMe.push_back(Item);
    }
    Item->Dynamic = true;
    Item->LastUsedSeq.store(++DynamicUseSeq, std::memory_order_relaxed);
    DynamicPCHs[Key] = Item;

    if (DbgLog) {
      std::string ParentHdr = "<none>";
      if (ParentItem) {
        std::lock_guard<std::mutex> ParentMeta(ParentItem->MetaMu);
        ParentHdr = ParentItem->Spec.PCHHeader;
      }
      log("(DynPCH) added dynamic PCH for {0} (parent: {1})", File, ParentHdr);
    }
  }

  evictDynamicPCHsIfNeeded();
  Queue.push(PCHQueue::Task(
      [this, FS = std::move(FS)]() mutable { rebuildInvalidatedPCH(std::move(FS)); }));
  return true;
}

bool PCHManager::tryRemoveDynamicPCH(PathRef File) {
  std::string Key = normalizeKey(File);
  shared_pch_item Removed;
  {
    uniq_lck Lock(DynamicPCHLock);
    if (auto It = DynamicPCHs.find(Key); It != DynamicPCHs.end()) {
      Removed = std::move(It->second);
      DynamicPCHs.erase(It);
    }
  }
  if (Removed) {
    {
      uniq_lck FullLock(Removed->Lock);
      Removed->Retired.store(true, std::memory_order_release);
      Removed->setSnapshot(nullptr);
      Removed->ItemState.store(PCHItem::State::Invalid,
                               std::memory_order_release);
    }
    Removed->CV.notify_all();
    if (DbgLog)
      log("(DynPCH) removed dynamic PCH for {0}", File);
    return true;
  }
  return false;
}

void PCHManager::evictDynamicPCHsIfNeeded() {
  if (MaxDynamicPCHs == 0)
    return;
  std::vector<shared_pch_item> Evicted;
  {
    uniq_lck Lock(DynamicPCHLock);
    while (DynamicPCHs.size() > MaxDynamicPCHs) {
      auto OldestIt = DynamicPCHs.end();
      uint64_t MinSeq = std::numeric_limits<uint64_t>::max();
      for (auto It = DynamicPCHs.begin(); It != DynamicPCHs.end(); ++It) {
        uint64_t Seq = It->second->LastUsedSeq.load(std::memory_order_relaxed);
        if (Seq < MinSeq) {
          MinSeq = Seq;
          OldestIt = It;
        }
      }
      if (OldestIt == DynamicPCHs.end())
        break;
      if (DbgLog)
        log("(DynPCH) evicting LRU dynamic PCH {0}", OldestIt->first());
      Evicted.push_back(std::move(OldestIt->second));
      DynamicPCHs.erase(OldestIt);
    }
  }
  for (auto &Removed : Evicted) {
    {
      uniq_lck FullLock(Removed->Lock);
      Removed->Retired.store(true, std::memory_order_release);
      Removed->setSnapshot(nullptr);
      Removed->ItemState.store(PCHItem::State::Invalid,
                               std::memory_order_release);
    }
    Removed->CV.notify_all();
  }
}

void PCHManager::addDynamicGhost(
    const shared_pch_item &Item,
    IntrusiveRefCntPtr<llvm::vfs::InMemoryFileSystem> MemFS) {
  auto Buf = llvm::MemoryBuffer::getMemBuffer("\nnamespace{};\n");
  MemFS->addFile(Item->Spec.BuildCommand.Filename, 0, std::move(Buf));
}

void PCHManager::makeSnapshot(const shared_pch_item &Item,
                              const PCHSnapshotPtr &Snap) {
  IntrusiveRefCntPtr<llvm::vfs::InMemoryFileSystem> PCHFS(
      new llvm::vfs::InMemoryFileSystem());
  Snap->MemFS = PCHFS;
  if (Item->Dynamic)
    addDynamicGhost(Item, PCHFS);

  if (Snap->PCHData) {
    PCHFS->addFile(Snap->Filename + ".pch", 0,
                   std::make_unique<SharedMemoryBuffer>(Snap->PCHData));
  }

  size_t N = std::min(Snap->PCHItems.size(), Snap->UsedPCHDatasSnapshot.size());
  for (size_t I = 0; I < N; ++I) {
    const auto &D = Snap->PCHItems[I];
    const auto &B = Snap->UsedPCHDatasSnapshot[I];
    if (B) {
      std::string DepHeader;
      {
        std::lock_guard<std::mutex> Meta(D->MetaMu);
        DepHeader = D->Spec.PCHHeader;
      }
      PCHFS->addFile(DepHeader + ".pch", 0,
                     std::make_unique<SharedMemoryBuffer>(B));
    }
  }

  for (const auto &[Path, St] : Item->IncludeStates) {
    if (St.IsWorkspace)
      Snap->WorkspaceIncludeSizes[Path] = St.Size;
  }
}

uint64_t PCHManager::computeCommandHash(const tooling::CompileCommand &Cmd) {
  std::string Joined = Cmd.Directory;
  for (const std::string &Arg : Cmd.CommandLine) {
    Joined.push_back('\0');
    Joined += Arg;
  }
  return llvm::xxh3_64bits(
      reinterpret_cast<const uint8_t *>(Joined.data()), Joined.size());
}

PPSkipIncludes::PPSkipIncludes(SourceManager &SM, StringRef TargetFile,
                               bool SkipTarget)
    : SM(SM), Target(TargetFile.str()), TargetNorm(normalizeKey(TargetFile)),
      SkipTarget(SkipTarget) {
  if (auto E = SM.getFileManager().getFileRef(Target))
    TargetRef = *E;
}

bool PPSkipIncludes::InclusionAllowed(
    SourceLocation HashLoc, const Token &IncludeTok, StringRef FileName,
    bool IsAngled, CharSourceRange FilenameRange, OptionalFileEntryRef File,
    StringRef SearchPath, StringRef RelativePath, const Module *Imported,
    SrcMgr::CharacteristicKind FileType) {
  if (Skipped)
    return false;

  if (File) {
    std::string ResolvedPath = resolveFileEntryNormalized(SM, *File);
    bool IsTarget = TargetRef && (*TargetRef == *File);
    if (!IsTarget && !ResolvedPath.empty() &&
        pathEqual(ResolvedPath, TargetNorm)) {
      IsTarget = true;
    }
    if (IsTarget) {
      Skipped = true;
      if (!SkipTarget && !ResolvedPath.empty())
        AllowedIncludes.insert(ResolvedPath);
      return !SkipTarget;
    }
    if (!ResolvedPath.empty())
      AllowedIncludes.insert(ResolvedPath);
  }
  return true;
}

bool PCHManager::rebuildPCH(shared_pch_item ShItem, FSType FS) {
  if (ShuttingDown.load(std::memory_order_acquire))
    return false;
  auto &Item = *ShItem;
  auto S = PCHItem::State::Invalid;
  uniq_lck ThisItemFullLock(Item.Lock);
  llvm::scope_exit OnExit([&] {
    Item.ItemState.store(S, std::memory_order_release);
    if (ThisItemFullLock.owns_lock())
      ThisItemFullLock.unlock();
    Item.CV.notify_all();
    if (OnProgress && !ShuttingDown.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> PG(ProgressMu);
      unsigned Done = std::min(++Complete, Total);
      OnProgress(Stats{Done, Total});
    }
  });

  shared_pch_item Dep;
  PCHSpec SpecCopy;
  {
    std::lock_guard<std::mutex> Meta(Item.MetaMu);
    if (!Item.IdependOn.empty())
      Dep = Item.IdependOn[0];
    SpecCopy = Item.Spec;
  }

  PCHSnapshotPtr DepSnapshot;
  PCHSnapshotPtr NewSnapshot = std::make_shared<PCHSnapshot>();
  NewSnapshot->Filename = SpecCopy.PCHHeader;
  if (Dep) {
    std::string DepHeader;
    {
      std::lock_guard<std::mutex> DepMeta(Dep->MetaMu);
      DepHeader = Dep->Spec.PCHHeader;
    }
    shared_lck DepReadLock(Dep->Lock, std::defer_lock);
    auto WaitLockStart = std::chrono::steady_clock::now();
    auto LastLog = WaitLockStart;
    while (!DepReadLock.try_lock_for(std::chrono::milliseconds(200))) {
      if (ShuttingDown.load(std::memory_order_acquire))
        return false;
      auto Now = std::chrono::steady_clock::now();
      if (Now - LastLog >= std::chrono::seconds(15)) {
        LastLog = Now;
        auto Waited =
            std::chrono::duration_cast<std::chrono::seconds>(Now - WaitLockStart)
                .count();
        elog("(PCH) '{0}' still waiting {1}s for lock on parent PCH '{2}'",
             SpecCopy.PCHHeader, Waited, DepHeader);
      }
    }
    if (ShuttingDown.load(std::memory_order_acquire))
      return false;
    if (Dep->ItemState.load(std::memory_order_acquire) ==
        PCHItem::State::Rebuild) {
      if (DbgLog)
        log("(PCH) {0} waiting for parent PCH {1}", SpecCopy.PCHHeader,
            DepHeader);
      auto WaitStart = std::chrono::steady_clock::now();
      while (!Dep->CV.wait_for(DepReadLock, std::chrono::seconds(15), [&] {
        return ShuttingDown.load(std::memory_order_acquire) ||
               Dep->Retired.load(std::memory_order_acquire) ||
               Dep->ItemState.load(std::memory_order_acquire) !=
                   PCHItem::State::Rebuild;
      })) {
        auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - WaitStart)
                          .count();
        elog("(PCH) '{0}' still waiting {1}s for parent PCH '{2}' rebuild",
             SpecCopy.PCHHeader, Waited, DepHeader);
      }
    }
    if (ShuttingDown.load(std::memory_order_acquire) ||
        Dep->Retired.load(std::memory_order_acquire))
      return false;
    if (Dep->ItemState.load(std::memory_order_acquire) !=
        PCHItem::State::Valid) {
      elog("(PCH) Cannot rebuild PCH for {0} because parent {1} is invalid",
           SpecCopy.PCHHeader, DepHeader);
      return false;
    }

    DepSnapshot = Dep->getSnapshot();
    if (!DepSnapshot) {
      elog("(PCH) Parent {0} has null snapshot for {1}", DepHeader,
           SpecCopy.PCHHeader);
      return false;
    }
    NewSnapshot->PCHItems = DepSnapshot->PCHItems;
    NewSnapshot->PCHItems.push_back(Dep);
    NewSnapshot->UsedPCHDatasSnapshot = DepSnapshot->UsedPCHDatasSnapshot;
    NewSnapshot->UsedPCHDatasSnapshot.push_back(DepSnapshot->PCHData);
    NewSnapshot->WorkspaceIncludeSizes = DepSnapshot->WorkspaceIncludeSizes;
  }

  tooling::CompileCommand BuildCC = SpecCopy.BuildCommand;
  if (!Item.Dynamic) {
    if (auto Mangled = CDB.getCompileCommand(SpecCopy.PCHHeader))
      BuildCC = std::move(*Mangled);
  } else {
    if (auto MangledSpec = CDB.getPCHSpec(SpecCopy.PCHHeader))
      BuildCC = std::move(MangledSpec->BuildCommand);
  }
  uint64_t CmdHash = computeCommandHash(BuildCC);
  Item.LastCmdHash.store(CmdHash, std::memory_order_release);

  std::string WRoot = WorkspaceRoot.value_or("");
  std::string SRoot;
  if (auto PI = CDB.getProjectInfo(SpecCopy.PCHHeader))
    SRoot = PI->SourceRoot;

  // Static PCHs only: try loading from disk cache. Dynamic ghost PCHs stay
  // purely in-memory.
  llvm::SmallString<128> PCHCachePath;
  if (!Item.Dynamic) {
    if (auto PCHCacheDir = getPCHCacheDirFor(NewSnapshot->Filename)) {
      llvm::StringRef DirRef = *PCHCacheDir;
      llvm::StringRef ItemFN = NewSnapshot->Filename;
      while (!pathStartsWith(DirRef, ItemFN) && !DirRef.empty())
        DirRef = llvm::sys::path::parent_path(DirRef);

      llvm::SmallString<128> CacheName(
          ItemFN.size() >= DirRef.size() ? ItemFN.drop_front(DirRef.size())
                                         : ItemFN);
      CacheName += ".pch_cache";
      std::replace(CacheName.begin(), CacheName.end(), '/', '_');
      std::replace(CacheName.begin(), CacheName.end(), '\\', '_');
      std::replace(CacheName.begin(), CacheName.end(), ':', '_');

      PCHCachePath = *PCHCacheDir;
      llvm::sys::path::append(PCHCachePath, CacheName);
    }
  }

  auto OrigV = Item.Version;
  if (!Item.Dynamic && !FS && !Item.getSnapshot() &&
      !PCHCachePath.empty() && llvm::sys::fs::exists(PCHCachePath)) {
    if (auto Buffer = llvm::MemoryBuffer::getFile(PCHCachePath)) {
      StringRef Data = (*Buffer)->getBuffer();
      PCHItem::DependencyVersions DepsV;
      if (PCHItem::read(Data, Item, DepsV, CmdHash)) {
        auto VFS = TFS.view(BuildCC.Directory);
        std::vector<shared_pch_item> LocalDeps;
        {
          std::lock_guard<std::mutex> Meta(Item.MetaMu);
          LocalDeps = Item.IdependOn;
        }
        bool Diff = DepsV.size() != LocalDeps.size();
        if (!Diff && Item.isAnyIncludeStateDifferent(VFS, WRoot, SRoot))
          Diff = true;
        if (!Diff) {
          for (size_t I = 0; I < DepsV.size(); ++I) {
            const auto &D = LocalDeps[I];
            std::string DepHdr;
            {
              std::lock_guard<std::mutex> DepMeta(D->MetaMu);
              DepHdr = D->Spec.PCHHeader;
            }
            if (DepHdr != DepsV[I].FName ||
                static_cast<uint32_t>(D->Version) != DepsV[I].Version) {
              Diff = true;
              break;
            }
          }
        }
        if (!Diff) {
          NewSnapshot->PCHData = Item.PCHData;
          NewSnapshot->Version = Item.Version;
          makeSnapshot(ShItem, NewSnapshot);
          Item.setSnapshot(NewSnapshot);
          S = PCHItem::State::Valid;
          if (DbgLog)
            log("(PCH) Loaded cached PCH ({0} bytes) for {1}",
                Item.PCHData ? Item.PCHData->getBufferSize() : 0,
                SpecCopy.PCHHeader);
          return true;
        }
        if (DbgLog)
          log("(PCH) Cache invalid for {0}; rebuilding", SpecCopy.PCHHeader);
        ++Item.Version;
        if (Item.Version == OrigV)
          ++Item.Version;
      }
    }
  }

  if (ShuttingDown.load(std::memory_order_acquire))
    return false;

  ParseInputs Inputs;
  Inputs.TFS = &TFS;
  Inputs.ForceRebuild = true;
  Inputs.CompileCommand = BuildCC;

  if (DbgLog) {
    std::string CmdStr = std::accumulate(
        BuildCC.CommandLine.begin(), BuildCC.CommandLine.end(), std::string(),
        [](std::string R, const std::string &Arg) { return R + " " + Arg; });
    log("(PCH) cmdline for {0}:{1}", SpecCopy.PCHHeader, CmdStr);
  }

  StoreDiags CompilerInvocationDiagConsumer;
  std::vector<std::string> CC1Args;
  std::shared_ptr<CompilerInvocation> Invocation =
      buildCompilerInvocation(Inputs, CompilerInvocationDiagConsumer, &CC1Args);
  std::vector<Diag> DriverDiags = CompilerInvocationDiagConsumer.take();
  if (!Invocation) {
    elog("(PCH) Could not build CompilerInvocation for {0} ({1}PCH, Version "
         "{2}, dir='{3}')",
         SpecCopy.PCHHeader, Item.Dynamic ? "dynamic " : "", Item.Version,
         BuildCC.Directory);
    elog("(PCH)   cmd: {0}", printArgv(BuildCC.CommandLine));
    if (!CC1Args.empty())
      elog("(PCH)   cc1: {0}", printArgv(CC1Args));
    for (size_t I = 0; I < std::min<size_t>(DriverDiags.size(), 8); ++I)
      elog("(PCH)   driver diag: {0}", DriverDiags[I].Message);
    return false;
  }

  Invocation->getDiagnosticOpts().ErrorLimit = 0;

  auto &PreprocessorOpts = Invocation->getPreprocessorOpts();
  PreprocessorOpts.PrecompiledPreambleBytes.first = 0;
  PreprocessorOpts.PrecompiledPreambleBytes.second = false;
  PreprocessorOpts.DisablePCHOrModuleValidation =
      DisableValidationForModuleKind::PCH;
  PreprocessorOpts.WriteCommentListToPCH = false;

  auto VFS = TFS.view(BuildCC.Directory);
  if (FS) {
    IntrusiveRefCntPtr<llvm::vfs::OverlayFileSystem> Overlay(
        new llvm::vfs::OverlayFileSystem(VFS));
    Overlay->pushOverlay(FS);
    VFS = Overlay;
  }

  if (Item.Dynamic) {
    IntrusiveRefCntPtr<llvm::vfs::InMemoryFileSystem> DynamicFS(
        new llvm::vfs::InMemoryFileSystem());
    addDynamicGhost(ShItem, DynamicFS);
    IntrusiveRefCntPtr<llvm::vfs::OverlayFileSystem> Overlay(
        new llvm::vfs::OverlayFileSystem(VFS));
    Overlay->pushOverlay(DynamicFS);
    VFS = Overlay;
  }

  if (DepSnapshot) {
    PreprocessorOpts.ImplicitPCHInclude = DepSnapshot->Filename + ".pch";
    IntrusiveRefCntPtr<llvm::vfs::OverlayFileSystem> Overlay(
        new llvm::vfs::OverlayFileSystem(VFS));
    Overlay->pushOverlay(DepSnapshot->MemFS);
    VFS = Overlay;
  }

  FrontendOptions &FrontendOpts = Invocation->getFrontendOpts();
  FrontendOpts.ProgramAction = frontend::GeneratePCH;
  FrontendOpts.SkipFunctionBodies = true;

  std::vector<std::string> CollectedErrors;
  unsigned ErrorCount = 0;
  StoreDiags PreambleDiagnostics;
  PreambleDiagnostics.setDiagCallback(
      [&SpecCopy, &CollectedErrors, &ErrorCount](const clang::Diagnostic &,
                                                 clangd::Diag &Diag) {
        if (Diag.Severity >= DiagnosticsEngine::Level::Error) {
          ++ErrorCount;
          if (CollectedErrors.size() < 12) {
            if (!Diag.File.empty()) {
              CollectedErrors.push_back(
                  llvm::formatv("{0}:{1}:{2}: {3}", Diag.File,
                                Diag.Range.start.line + 1,
                                Diag.Range.start.character + 1, Diag.Message)
                      .str());
            } else {
              CollectedErrors.push_back(Diag.Message);
            }
          }
          if (DbgLog) {
            elog("(PCH) Error building {0}: {1}", SpecCopy.PCHHeader,
                 Diag.Message);
          }
        }
      });
  llvm::IntrusiveRefCntPtr<DiagnosticsEngine> PreambleDiagsEngine =
      CompilerInstance::createDiagnostics(*VFS, Invocation->getDiagnosticOpts(),
                                          &PreambleDiagnostics, false, nullptr);

  CppFilePreambleCallbacks SerializedDeclsCollector(SpecCopy.PCHHeader);
  SmallVector<char, 0> RawPCHBytes;
  bool CompileSucceeded = false;
  bool HadFatalError = false;
  bool HadSkipCB = false;
  bool SkipWasSkipped = false;
  std::string SkipTarget;
  IncludeStructure NewIncludes;
  llvm::StringSet<> NewDynIncludes;
  std::optional<CapturedASTCtx> CapturedCtx;
  include_cleaner::PragmaIncludes NewPragmas;

  {
    std::unique_ptr<CompilerInstance> Clang(new CompilerInstance(
        Invocation, std::make_shared<PCHContainerOperations>(), nullptr));
    llvm::CrashRecoveryContextCleanupRegistrar<CompilerInstance> CICleanup(
        Clang.get());

    auto LogFailureDetails = [&](StringRef Reason, bool EmittedPCH = false,
                                 size_t RawSize = 0) {
      elog("(PCH) {0} for {1} ({2}PCH, Version {3}) [umbrella='{4}', "
           "stopBefore='{5}', parent='{6}', dir='{7}']",
           Reason, SpecCopy.PCHHeader, Item.Dynamic ? "dynamic " : "",
           Item.Version, SpecCopy.UmbrellaHeader, SpecCopy.StopBeforeHeader,
           SpecCopy.ParentPCHHeader, BuildCC.Directory);
      if (!Clang->getFrontendOpts().Inputs.empty()) {
        const auto &Inp = Clang->getFrontendOpts().Inputs[0];
        elog("(PCH)   input: file='{0}', count={1}, lang={2}, fmt={3}, "
             "isHeader={4}, CompilingPCH={5}",
             Inp.getFile(), Clang->getFrontendOpts().Inputs.size(),
             static_cast<int>(Inp.getKind().getLanguage()),
             static_cast<int>(Inp.getKind().getFormat()),
             static_cast<int>(Clang->getLangOpts().IsHeaderFile),
             static_cast<int>(Clang->getLangOpts().CompilingPCH));
      }
      elog("(PCH)   diag state: emitted={0}, rawBytes={1}, errors={2}, "
           "hasError={3}, hasFatalError={4}, hasUncompilable={5}, moduleFatal={6}",
           EmittedPCH ? 1 : 0, RawSize, ErrorCount,
           PreambleDiagsEngine->hasErrorOccurred() ? 1 : 0,
           PreambleDiagsEngine->hasFatalErrorOccurred() ? 1 : 0,
           PreambleDiagsEngine->hasUncompilableErrorOccurred() ? 1 : 0,
           Clang->hasPreprocessor() &&
                   Clang->getPreprocessor().getModuleLoader().HadFatalFailure
               ? 1
               : 0);
      elog("(PCH)   driver cmd: {0}", printArgv(BuildCC.CommandLine));
      if (!CC1Args.empty())
        elog("(PCH)   cc1 args: {0}", printArgv(CC1Args));
      for (size_t I = 0; I < std::min<size_t>(DriverDiags.size(), 6); ++I)
        elog("(PCH)   driver diag: {0}", DriverDiags[I].Message);
      for (const std::string &ErrMsg : CollectedErrors)
        elog("(PCH)   frontend error: {0}", ErrMsg);
    };

    Clang->createVirtualFileSystem(VFS, &PreambleDiagnostics);
    Clang->setDiagnostics(&*PreambleDiagsEngine);
    if (!Clang->createTarget()) {
      LogFailureDetails("Failed to create target");
    } else if (Clang->getFrontendOpts().Inputs.size() != 1 ||
               Clang->getFrontendOpts().Inputs[0].getKind().getFormat() !=
                   InputKind::Source ||
               Clang->getFrontendOpts().Inputs[0].getKind().getLanguage() ==
                   Language::LLVM_IR) {
      LogFailureDetails("Bad inputs");
    } else {
      Clang->createFileManager();
      Clang->setSourceManager(
          new SourceManager(*PreambleDiagsEngine, Clang->getFileManager()));

      Clang->getLangOpts().CompilingPCH = true;
      Clang->getLangOpts().IsHeaderFile = true;
      Clang->createPreprocessor(TU_Prefix);

      auto Act = std::make_unique<PrecompilePCHAction>(
          &RawPCHBytes, SerializedDeclsCollector);
      SerializedDeclsCollector.BeforeExecute(*Clang);
      if (!Act->BeginSourceFile(*Clang, Clang->getFrontendOpts().Inputs[0])) {
        LogFailureDetails("Failed to begin source file");
      } else {
        SerializedDeclsCollector.InitiateIncludeCollection(*Clang);

        if (auto Delegated = SerializedDeclsCollector.createPPCallbacks())
          Clang->getPreprocessor().addPPCallbacks(std::move(Delegated));

        PPSkipIncludes *SkipCB = nullptr;
        if (Item.Dynamic && !SpecCopy.StopBeforeHeader.empty()) {
          Clang->getPreprocessor().addPPCallbacks(
              std::unique_ptr<PPCallbacks>(
                  SkipCB = new PPSkipIncludes(Clang->getSourceManager(),
                                              SpecCopy.StopBeforeHeader,
                                              /*SkipTarget=*/true)));
        }

        if (auto *CommentHandler = SerializedDeclsCollector.getCommentHandler())
          Clang->getPreprocessor().addCommentHandler(CommentHandler);

        if (llvm::Error Err = Act->Execute()) {
          std::string ErrStr = llvm::toString(std::move(Err));
          LogFailureDetails("Failure executing clang (" + ErrStr + ")");
        } else {
          SerializedDeclsCollector.AfterExecute(*Clang);
          Act->EndSourceFile();

          if (!Act->hasEmittedPreamblePCH() || RawPCHBytes.empty()) {
            LogFailureDetails("Failed to emit PCH",
                              Act->hasEmittedPreamblePCH(),
                              RawPCHBytes.size());
          } else {
            CompileSucceeded = true;
            HadFatalError = PreambleDiagsEngine->hasFatalErrorOccurred();
            NewIncludes = SerializedDeclsCollector.takeIncludes();
            if (Item.Dynamic && SkipCB) {
              HadSkipCB = true;
              SkipWasSkipped = SkipCB->wasSkipped();
              SkipTarget = SkipCB->getTarget().str();
              NewDynIncludes = SkipCB->takeAllowedIncludes();
            }
            CapturedCtx = SerializedDeclsCollector.takeLife();
            NewPragmas = SerializedDeclsCollector.takePragmaIncludes();
          }
        }
      }
    }
  }

  // Detach stack-local PreambleDiagnostics and release CompilerInstance/Invocation
  // before publishing the snapshot or handing CapturedCtx to IndexTasks.
  PreambleDiagsEngine->setClient(new IgnoringDiagConsumer,
                                 /*ShouldOwnClient=*/true);
  PreambleDiagsEngine.reset();
  Invocation.reset();

  if (!CompileSucceeded)
    return false;

  if (HadFatalError) {
    elog("(PCH) Emitted {0}PCH of size {1} bytes for {2} (Version {3}) despite "
         "fatal diagnostic ({4} error(s)); skipping disk cache",
         Item.Dynamic ? "dynamic " : "", RawPCHBytes.size(),
         SpecCopy.PCHHeader, Item.Version, ErrorCount);
  }

  if (HadSkipCB && !SkipWasSkipped) {
    elog("(PCH) Expected to skip {0} while generating dynamic PCH for {1}",
         SkipTarget, SpecCopy.PCHHeader);
  }

  std::vector<std::string> BuiltIncludes = NewIncludes.takeAllHeaders();
  if (Item.Dynamic && !SpecCopy.UmbrellaHeader.empty())
    NewDynIncludes.insert(normalizeKey(SpecCopy.UmbrellaHeader));

  Item.updateIncludeStates(VFS, WRoot, SRoot, BuiltIncludes, NewDynIncludes,
                           SpecCopy.PCHHeader);
  {
    std::lock_guard<std::mutex> Meta(Item.MetaMu);
    Item.Includes = std::move(BuiltIncludes);
    if (Item.Dynamic)
      Item.DynamicIncludes = std::move(NewDynIncludes);
  }

  auto NewPCHBuf = llvm::MemoryBuffer::getMemBufferCopy(
      StringRef(RawPCHBytes.data(), RawPCHBytes.size()));
  Item.PCHData = std::shared_ptr<const llvm::MemoryBuffer>(std::move(NewPCHBuf));

  NewSnapshot->PCHData = Item.PCHData;
  NewSnapshot->Version = Item.Version;
  makeSnapshot(ShItem, NewSnapshot);
  Item.setSnapshot(NewSnapshot);
  S = PCHItem::State::Valid;

  log("(PCH) Built {0}PCH of size {1} bytes for {2} (Version: {3})",
      Item.Dynamic ? "dynamic " : "", Item.PCHData->getBufferSize(),
      SpecCopy.PCHHeader, Item.Version);

  if (!Item.Dynamic && CapturedCtx &&
      !ShuttingDown.load(std::memory_order_acquire)) {
    Callbacks.onPreambleAST(
        SpecCopy.PCHHeader, std::to_string(Item.Version),
        std::move(*CapturedCtx),
        std::make_shared<const include_cleaner::PragmaIncludes>(
            std::move(NewPragmas)));
  }

  if (!Item.Dynamic && !FS && !PCHCachePath.empty() && !HadFatalError &&
      !ShuttingDown.load(std::memory_order_acquire)) {
    if (ErrorCount > 0) {
      log("(PCH) Persisting PCH cache '{0}' despite {1} non-fatal error(s) "
          "for {2}",
          PCHCachePath, ErrorCount, SpecCopy.PCHHeader);
      for (size_t I = 0; I < std::min<size_t>(CollectedErrors.size(), 3); ++I)
        log("(PCH)   non-fatal error: {0}", CollectedErrors[I]);
    } else if (DbgLog) {
      log("(PCH) Persisting PCH cache '{0}' for {1}", PCHCachePath,
          SpecCopy.PCHHeader);
    } else {
      vlog("(PCH) Persisting PCH cache '{0}' for {1}", PCHCachePath,
           SpecCopy.PCHHeader);
    }
    std::string Serialized;
    llvm::raw_string_ostream OS(Serialized);
    if (PCHItem::storeTo(OS, Item, CmdHash)) {
      std::string CacheDest = std::string(PCHCachePath);
      CacheWritePool.runAsync(
          "pch-cache-write",
          [CacheDest = std::move(CacheDest),
           Payload = std::move(Serialized)]() {
            llvm::sys::fs::create_directories(
                llvm::sys::path::parent_path(CacheDest));
            std::string TmpPath =
                CacheDest + ".tmp." +
                std::to_string(llvm::sys::Process::getProcessId());
            if (auto Err = llvm::writeToOutput(
                    TmpPath, [&](llvm::raw_ostream &Out) {
                      Out.write(Payload.data(), Payload.size());
                      return llvm::Error::success();
                    })) {
              elog("(PCH) Failed writing cache {0}: {1}", TmpPath,
                   llvm::toString(std::move(Err)));
              llvm::sys::fs::remove(TmpPath);
              return;
            }
            if (auto EC = llvm::sys::fs::rename(TmpPath, CacheDest)) {
              elog("(PCH) Failed renaming cache {0} -> {1}: {2}", TmpPath,
                   CacheDest, EC.message());
              llvm::sys::fs::remove(TmpPath);
            }
          });
    }
  } else if (!Item.Dynamic && !ShuttingDown.load(std::memory_order_acquire)) {
    const char *SkipReason =
        HadFatalError ? "fatal error(s)"
                      : (FS ? "dirty/overlay VFS" : "empty cache path");
    log("(PCH) Skipping disk cache for {0}: {1}", SpecCopy.PCHHeader,
        SkipReason);
  }
  return true;
}

bool PCHManager::PCHItem::storeTo(llvm::raw_ostream &OS, const PCHItem &I,
                                  uint64_t CommandHash) {
  auto WriteU32 = [&OS](uint32_t V) {
    char Buf[4];
    llvm::support::endian::write32le(Buf, V);
    OS.write(Buf, 4);
  };
  auto WriteU64 = [&OS](uint64_t V) {
    char Buf[8];
    llvm::support::endian::write64le(Buf, V);
    OS.write(Buf, 8);
  };
  auto WriteStr = [&](StringRef S) {
    WriteU32(static_cast<uint32_t>(S.size()));
    OS.write(S.data(), S.size());
  };

  OS.write(kPCHCacheMagic, sizeof(kPCHCacheMagic));
  WriteU32(kPCHCacheSchemaVersion);
  WriteStr(clang::getClangFullVersion());
  WriteU64(CommandHash);

  WriteU32(static_cast<uint32_t>(I.Version));

  WriteU32(static_cast<uint32_t>(I.Includes.size()));
  for (const auto &V : I.Includes)
    WriteStr(V);

  WriteU32(static_cast<uint32_t>(I.DynamicIncludes.size()));
  for (const auto &V : I.DynamicIncludes)
    WriteStr(V.first());

  WriteU32(static_cast<uint32_t>(I.IncludeStates.size()));
  for (const auto &[K, V] : I.IncludeStates) {
    WriteStr(K);
    V.write(OS);
  }

  WriteU32(static_cast<uint32_t>(I.IdependOn.size()));
  for (const auto &D : I.IdependOn) {
    WriteStr(D->Spec.PCHHeader);
    WriteU32(static_cast<uint32_t>(D->Version));
  }

  if (I.PCHData)
    WriteStr(I.PCHData->getBuffer());
  else
    WriteU32(0);

  OS.flush();
  return true;
}

bool PCHManager::PCHItem::read(StringRef &Data, PCHItem &I,
                               DependencyVersions &Deps,
                               uint64_t ExpectedCmdHash) {
  auto ReadU32 = [&](uint32_t &Out) -> bool {
    if (Data.size() < 4)
      return false;
    Out = llvm::support::endian::read32le(Data.data());
    Data = Data.drop_front(4);
    return true;
  };
  auto ReadU64 = [&](uint64_t &Out) -> bool {
    if (Data.size() < 8)
      return false;
    Out = llvm::support::endian::read64le(Data.data());
    Data = Data.drop_front(8);
    return true;
  };
  auto ReadStr = [&](std::string &Out) -> bool {
    uint32_t Len = 0;
    if (!ReadU32(Len) || Data.size() < Len)
      return false;
    Out.assign(Data.data(), Len);
    Data = Data.drop_front(Len);
    return true;
  };
  auto ReadStrRef = [&](StringRef &Out) -> bool {
    uint32_t Len = 0;
    if (!ReadU32(Len) || Data.size() < Len)
      return false;
    Out = Data.take_front(Len);
    Data = Data.drop_front(Len);
    return true;
  };

  if (Data.size() < sizeof(kPCHCacheMagic) ||
      std::memcmp(Data.data(), kPCHCacheMagic, sizeof(kPCHCacheMagic)) != 0)
    return false;
  Data = Data.drop_front(sizeof(kPCHCacheMagic));

  uint32_t Schema = 0;
  if (!ReadU32(Schema) || Schema != kPCHCacheSchemaVersion)
    return false;

  std::string ClangVer;
  if (!ReadStr(ClangVer) || ClangVer != clang::getClangFullVersion())
    return false;

  uint64_t CmdHash = 0;
  if (!ReadU64(CmdHash) || CmdHash != ExpectedCmdHash)
    return false;

  uint32_t Ver = 0;
  if (!ReadU32(Ver))
    return false;
  I.Version = static_cast<int>(Ver);

  uint32_t IncCount = 0;
  if (!ReadU32(IncCount))
    return false;
  std::vector<std::string> ParsedIncludes(IncCount);
  for (uint32_t J = 0; J < IncCount; ++J) {
    if (!ReadStr(ParsedIncludes[J]))
      return false;
  }

  uint32_t DynIncCount = 0;
  if (!ReadU32(DynIncCount))
    return false;
  llvm::StringSet<> ParsedDynIncludes;
  for (uint32_t J = 0; J < DynIncCount; ++J) {
    std::string S;
    if (!ReadStr(S))
      return false;
    ParsedDynIncludes.insert(S);
  }
  {
    std::lock_guard<std::mutex> Meta(I.MetaMu);
    I.Includes = std::move(ParsedIncludes);
    I.DynamicIncludes = std::move(ParsedDynIncludes);
  }

  uint32_t StateCount = 0;
  if (!ReadU32(StateCount))
    return false;
  I.IncludeStates.clear();
  for (uint32_t J = 0; J < StateCount; ++J) {
    std::string K;
    if (!ReadStr(K))
      return false;
    auto St = IncFileState::read(Data);
    if (!St)
      return false;
    I.IncludeStates[K] = *St;
  }

  uint32_t DepCount = 0;
  if (!ReadU32(DepCount))
    return false;
  Deps.resize(DepCount);
  for (uint32_t J = 0; J < DepCount; ++J) {
    if (!ReadStr(Deps[J].FName) || !ReadU32(Deps[J].Version))
      return false;
  }

  StringRef PCHPayload;
  if (!ReadStrRef(PCHPayload))
    return false;
  auto Buf = llvm::MemoryBuffer::getMemBufferCopy(PCHPayload);
  I.PCHData = std::shared_ptr<const llvm::MemoryBuffer>(std::move(Buf));
  return true;
}

void PCHManager::rebuildInvalidatedPCH(FSType FS) {
  if (ShuttingDown.load(std::memory_order_acquire))
    return;
  std::vector<shared_pch_item> ToRebuild;
  llvm::DenseSet<const PCHItem *> Seen;
  auto AddIfNeedsRebuild = [&](const shared_pch_item &Item) {
    if (Item &&
        Item->ItemState.load(std::memory_order_acquire) ==
            PCHItem::State::Rebuild &&
        Seen.insert(Item.get()).second) {
      ToRebuild.push_back(Item);
    }
  };
  {
    shared_lck Lock(PCHLock);
    for (const auto &I : PCHs)
      AddIfNeedsRebuild(I);
  }
  {
    shared_lck DynLock(DynamicPCHLock);
    for (const auto &Entry : DynamicPCHs)
      AddIfNeedsRebuild(Entry.second);
  }

  // Pull in any parent PCHs currently needing rebuild so topological waves
  // always satisfy parent dependencies without cross-worker waits.
  for (size_t I = 0; I < ToRebuild.size(); ++I) {
    std::vector<shared_pch_item> Deps;
    {
      std::lock_guard<std::mutex> Meta(ToRebuild[I]->MetaMu);
      Deps = ToRebuild[I]->IdependOn;
    }
    for (const auto &Dep : Deps)
      AddIfNeedsRebuild(Dep);
  }

  if (ToRebuild.empty())
    return;

  {
    std::lock_guard<std::mutex> PG(ProgressMu);
    Complete = 0;
    Total = static_cast<unsigned>(ToRebuild.size());
    if (OnProgress)
      OnProgress(Stats{0, Total});
  }

  std::mutex BuiltMu;
  std::vector<std::string> BuiltPaths;

  llvm::DenseSet<const PCHItem *> RemainingSet;
  for (const auto &Item : ToRebuild)
    RemainingSet.insert(Item.get());

  while (!ToRebuild.empty() && !ShuttingDown.load(std::memory_order_acquire)) {
    std::vector<shared_pch_item> Wave;
    std::vector<shared_pch_item> NextRemaining;
    for (const auto &Item : ToRebuild) {
      bool HasPendingParent = false;
      std::vector<shared_pch_item> Deps;
      {
        std::lock_guard<std::mutex> Meta(Item->MetaMu);
        Deps = Item->IdependOn;
      }
      for (const auto &Dep : Deps) {
        if (RemainingSet.contains(Dep.get())) {
          HasPendingParent = true;
          break;
        }
      }
      if (!HasPendingParent)
        Wave.push_back(Item);
      else
        NextRemaining.push_back(Item);
    }
    if (Wave.empty()) {
      Wave = std::move(NextRemaining);
      NextRemaining.clear();
    }
    for (const auto &Item : Wave)
      RemainingSet.erase(Item.get());
    ToRebuild = std::move(NextRemaining);

    unsigned NumWorkers = std::min<unsigned>(
        static_cast<unsigned>(Wave.size()), std::max(1u, MaxConcurrency));
    std::atomic<size_t> NextIdx{0};
    std::vector<std::thread> Workers;
    Workers.reserve(NumWorkers);
    for (unsigned W = 0; W < NumWorkers; ++W) {
      Workers.emplace_back([this, &Wave, &NextIdx, FS, &BuiltMu, &BuiltPaths]() {
        while (!ShuttingDown.load(std::memory_order_acquire)) {
          size_t Idx = NextIdx.fetch_add(1, std::memory_order_relaxed);
          if (Idx >= Wave.size())
            break;
          if (rebuildPCH(Wave[Idx], FS)) {
            std::string BuiltHeader;
            {
              std::lock_guard<std::mutex> Meta(Wave[Idx]->MetaMu);
              BuiltHeader = Wave[Idx]->Spec.PCHHeader;
            }
            std::lock_guard<std::mutex> G(BuiltMu);
            BuiltPaths.push_back(std::move(BuiltHeader));
          }
        }
      });
    }
    for (auto &T : Workers)
      T.join();
  }

  if (ShuttingDown.load(std::memory_order_acquire))
    return;
  updateAllHeaders();
  if (!BuiltPaths.empty())
    OnPCHBuilt.broadcast(PCHEvent{std::move(BuiltPaths)});
}

PCHManager::PCHAccess
PCHManager::tryFindPCH(PathRef File, const tooling::CompileCommand &Cmd) const {
  if (ShuttingDown.load(std::memory_order_acquire))
    return {};
  if (!Initialized.load(std::memory_order_acquire) && !WaitForInit) {
    if (DbgLog)
      log("(tryFindPCH) not initialized yet; returning empty for {0}", File);
    return {};
  }
  return findPCH(File, Cmd);
}

PCHManager::PCHAccess PCHManager::tryFindPCH(PathRef PCHFile) const {
  if (ShuttingDown.load(std::memory_order_acquire))
    return {};
  if (!Initialized.load(std::memory_order_acquire) && !WaitForInit) {
    if (DbgLog)
      log("(tryFindPCH) not initialized yet; returning empty for {0}", PCHFile);
    return {};
  }
  return findPCH(PCHFile);
}

bool PCHManager::hasPCHInDependencies(PathRef File,
                                      const tooling::CompileCommand &Cmd,
                                      PathRef PCHFile) const {
  auto Spec = CDB.getPCHSpec(File);
  if (!Spec)
    return false;

  std::string TargetKey = normalizeKey(PCHFile);
  shared_pch_item Start;
  if (Spec->IsDynamic) {
    shared_lck Lock(DynamicPCHLock);
    if (auto It = DynamicPCHs.find(normalizeKey(File));
        It != DynamicPCHs.end())
      Start = It->second;
  } else {
    shared_lck Lock(PCHLock);
    if (auto It = StaticPCHMap.find(normalizeKey(Spec->PCHHeader));
        It != StaticPCHMap.end())
      Start = It->second;
  }

  for (shared_pch_item Cur = std::move(Start); Cur;) {
    std::string CurHeader;
    shared_pch_item Next;
    {
      std::lock_guard<std::mutex> Meta(Cur->MetaMu);
      CurHeader = Cur->Spec.PCHHeader;
      if (!Cur->IdependOn.empty())
        Next = Cur->IdependOn[0];
    }
    if (pathEqual(normalizeKey(CurHeader), TargetKey))
      return true;
    Cur = std::move(Next);
  }
  return false;
}

PCHManager::PCHAccess
PCHManager::findPCH(PathRef File, const tooling::CompileCommand &) const {
  if (ShuttingDown.load(std::memory_order_acquire))
    return {};
  auto Spec = CDB.getPCHSpec(File);
  if (!Spec)
    return {};
  if (Spec->IsDynamic)
    return findDynPCH(Spec->PCHHeader);
  return findPCH(Spec->PCHHeader);
}

PCHManager::PCHAccess PCHManager::findDynPCH(PathRef PCHFile) const {
  if (ShuttingDown.load(std::memory_order_acquire))
    return {};
  if (!Initialized.load(std::memory_order_acquire)) {
    shared_lck Lock(PCHLock);
    auto Start = std::chrono::steady_clock::now();
    while (!InitCV.wait_for(Lock, std::chrono::seconds(15), [&] {
      return ShuttingDown.load(std::memory_order_acquire) ||
             Initialized.load(std::memory_order_acquire);
    })) {
      auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - Start)
                        .count();
      elog("(PCH) findDynPCH('{0}') still waiting {1}s for initialization",
           PCHFile, Waited);
    }
    if (ShuttingDown.load(std::memory_order_acquire))
      return {};
  }

  shared_pch_item Res;
  std::string Key = normalizeKey(PCHFile);
  {
    shared_lck Lock(DynamicPCHLock);
    if (auto It = DynamicPCHs.find(Key); It != DynamicPCHs.end())
      Res = It->second;
  }
  if (!Res)
    return {};

  Res->LastUsedSeq.store(++DynamicUseSeq, std::memory_order_relaxed);
  PCHSnapshotPtr Snap = Res->getSnapshot();
  if (!Snap) {
    shared_lck ItemLock(Res->Lock, std::defer_lock);
    auto LockStart = std::chrono::steady_clock::now();
    auto LastLog = LockStart;
    while (!ItemLock.try_lock_for(std::chrono::milliseconds(200))) {
      if (ShuttingDown.load(std::memory_order_acquire))
        return {};
      auto Now = std::chrono::steady_clock::now();
      if (Now - LastLog >= std::chrono::seconds(15)) {
        LastLog = Now;
        auto Waited =
            std::chrono::duration_cast<std::chrono::seconds>(Now - LockStart)
                .count();
        elog("(PCH) findDynPCH('{0}') waiting {1}s for in-flight rebuild lock",
             PCHFile, Waited);
      }
    }
    if (ShuttingDown.load(std::memory_order_acquire))
      return {};
    if (Res->ItemState.load(std::memory_order_acquire) ==
        PCHItem::State::Rebuild) {
      auto WaitStart = std::chrono::steady_clock::now();
      while (!Res->CV.wait_for(ItemLock, std::chrono::seconds(15), [&] {
        return ShuttingDown.load(std::memory_order_acquire) ||
               Res->Retired.load(std::memory_order_acquire) ||
               Res->ItemState.load(std::memory_order_acquire) !=
                   PCHItem::State::Rebuild;
      })) {
        auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now() - WaitStart)
                          .count();
        elog("(PCH) findDynPCH('{0}') still waiting {1}s for State::Rebuild",
             PCHFile, Waited);
      }
    }
    if (ShuttingDown.load(std::memory_order_acquire) ||
        Res->Retired.load(std::memory_order_acquire))
      return {};
    if (Res->ItemState.load(std::memory_order_acquire) !=
        PCHItem::State::Valid)
      return {};
    Snap = Res->getSnapshot();
  }
  if (!Snap)
    return {};
  return PCHAccess(std::move(Snap), std::move(Res),
                   const_cast<PCHManager *>(this));
}

PCHManager::PCHAccess PCHManager::findPCH(PathRef PCHFile) const {
  if (ShuttingDown.load(std::memory_order_acquire))
    return {};
  if (!Initialized.load(std::memory_order_acquire)) {
    shared_lck Lock(PCHLock);
    auto Start = std::chrono::steady_clock::now();
    while (!InitCV.wait_for(Lock, std::chrono::seconds(15), [&] {
      return ShuttingDown.load(std::memory_order_acquire) ||
             Initialized.load(std::memory_order_acquire);
    })) {
      auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - Start)
                        .count();
      elog("(PCH) findPCH('{0}') still waiting {1}s for initialization",
           PCHFile, Waited);
    }
    if (ShuttingDown.load(std::memory_order_acquire))
      return {};
  }

  std::string Key = normalizeKey(PCHFile);
  for (int Attempt = 0; Attempt < 4; ++Attempt) {
    if (ShuttingDown.load(std::memory_order_acquire))
      return {};
    shared_pch_item Res;
    {
      shared_lck Lock(PCHLock);
      if (auto It = StaticPCHMap.find(Key); It != StaticPCHMap.end())
        Res = It->second;
    }
    if (!Res)
      return {};
    if (Res->Retired.load(std::memory_order_acquire))
      continue;

    PCHSnapshotPtr Snap = Res->getSnapshot();
    if (!Snap) {
      shared_lck ItemLock(Res->Lock, std::defer_lock);
      auto LockStart = std::chrono::steady_clock::now();
      auto LastLog = LockStart;
      while (!ItemLock.try_lock_for(std::chrono::milliseconds(200))) {
        if (ShuttingDown.load(std::memory_order_acquire))
          return {};
        auto Now = std::chrono::steady_clock::now();
        if (Now - LastLog >= std::chrono::seconds(15)) {
          LastLog = Now;
          auto Waited =
              std::chrono::duration_cast<std::chrono::seconds>(Now - LockStart)
                  .count();
          elog("(PCH) findPCH('{0}') waiting {1}s for in-flight rebuild lock",
               PCHFile, Waited);
        }
      }
      if (ShuttingDown.load(std::memory_order_acquire))
        return {};
      if (Res->ItemState.load(std::memory_order_acquire) ==
          PCHItem::State::Rebuild) {
        auto WaitStart = std::chrono::steady_clock::now();
        while (!Res->CV.wait_for(ItemLock, std::chrono::seconds(15), [&] {
          return ShuttingDown.load(std::memory_order_acquire) ||
                 Res->Retired.load(std::memory_order_acquire) ||
                 Res->ItemState.load(std::memory_order_acquire) !=
                     PCHItem::State::Rebuild;
        })) {
          auto Waited = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - WaitStart)
                            .count();
          elog("(PCH) findPCH('{0}') still waiting {1}s for State::Rebuild",
               PCHFile, Waited);
        }
      }
      if (ShuttingDown.load(std::memory_order_acquire))
        return {};
      if (Res->Retired.load(std::memory_order_acquire))
        continue;
      if (Res->ItemState.load(std::memory_order_acquire) !=
          PCHItem::State::Valid)
        return {};
      Snap = Res->getSnapshot();
    }
    if (!Snap)
      return {};
    return PCHAccess(std::move(Snap), std::move(Res),
                     const_cast<PCHManager *>(this));
  }
  return {};
}

bool PCHManager::PCHAccess::addPCH(CompilerInvocation *CI, FSType &VFS,
                                   bool HasDirtyOverlay) const {
  if (!ItemSnapshot)
    return false;

  // Guard against reading stale PCHs when a workspace header was deleted or
  // changed size before invalidation completed (e.g., dirty overlay, rapid
  // save/edit, or git branch switch). With DisablePCHOrModuleValidation::PCH,
  // Clang would otherwise read out-of-bounds SLocEntry offsets.
  if (VFS) {
    for (const auto &Entry : ItemSnapshot->WorkspaceIncludeSizes) {
      StringRef HdrPath = Entry.first();
      uint64_t ExpectedSize = Entry.second;
      auto St = statusWithDriveFallback(*VFS, HdrPath);
      if (!St) {
        elog("(PCH) Workspace header {0} is missing/unreadable before PCH {1} "
             "invalidated; skipping stale PCH",
             HdrPath, ItemSnapshot->Filename);
        if (Manager)
          Manager->invalidateStalePCH(ShItem, HdrPath,
                                      HasDirtyOverlay ? VFS : FSType());
        return false;
      }
      if (static_cast<uint64_t>(St->getSize()) != ExpectedSize) {
        elog("(PCH) Workspace header {0} size changed ({1} -> {2}) before "
             "PCH {3} invalidated; skipping stale PCH",
             HdrPath, ExpectedSize, St->getSize(), ItemSnapshot->Filename);
        if (Manager)
          Manager->invalidateStalePCH(ShItem, HdrPath,
                                      HasDirtyOverlay ? VFS : FSType());
        return false;
      }
    }
  }

  auto &PP = CI->getPreprocessorOpts();
  PP.AllowPCHWithCompilerErrors = true;
  PP.DisablePCHOrModuleValidation = DisableValidationForModuleKind::PCH;
  PP.UsePredefines = false;
  PP.ImplicitPCHInclude = ItemSnapshot->Filename + ".pch";

  IntrusiveRefCntPtr<llvm::vfs::OverlayFileSystem> Overlay(
      new llvm::vfs::OverlayFileSystem(VFS));
  Overlay->pushOverlay(ItemSnapshot->MemFS);
  VFS = Overlay;

  llvm::StringRef TargetFile =
      !CI->getFrontendOpts().Inputs.empty()
          ? CI->getFrontendOpts().Inputs[0].getFile()
          : llvm::StringRef("<unknown>");
  if (PCHManager::DbgLog) {
    log("(PCH) Attaching PCH '{0}' (Version {1}) to '{2}'",
        ItemSnapshot->Filename, ItemSnapshot->Version, TargetFile);
  } else {
    vlog("(PCH) Attaching PCH '{0}' (Version {1}) to '{2}'",
         ItemSnapshot->Filename, ItemSnapshot->Version, TargetFile);
  }
  return true;
}

} // namespace clangd
} // namespace clang
