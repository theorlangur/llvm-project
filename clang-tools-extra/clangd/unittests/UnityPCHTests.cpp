//===-- UnityPCHTests.cpp - UnityProjectCDB, PCHManager, and FuzzySW tests -===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangdLSPServer.h"
#include "ClangdServer.h"
#include "CompileCommands.h"
#include "Compiler.h"
#include "FindSymbols.h"
#include "GlobalCompilationDatabase.h"
#include "PCHManager.h"
#include "ParsedAST.h"
#include "Protocol.h"
#include "SemanticHighlighting.h"
#include "TUScheduler.h"
#include "Transport.h"
#include "URI.h"
#include "UnityProjectCDB.h"
#include "XRefs.h"
#include "fuzzy_sw/fuzzy_sw.hpp"
#include "index/Index.h"
#include "index/MemIndex.h"
#include "index/Symbol.h"
#include "support/Logger.h"
#include "support/Path.h"
#include "support/ThreadsafeFS.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace clang {
namespace clangd {
namespace {

std::string normalizeTestPath(llvm::StringRef P) {
  llvm::SmallString<256> Buf(P);
  llvm::sys::path::native(Buf);
  llvm::sys::path::remove_dots(Buf, /*remove_dot_dot=*/true);
  return normalizePathDriveLetter(Buf);
}

std::string toIncludeSlashPath(llvm::StringRef P) {
  return llvm::sys::path::convert_to_slash(P);
}

class TempDir {
public:
  TempDir(llvm::StringRef Prefix) {
    llvm::SmallString<128> P;
    std::error_code EC = llvm::sys::fs::createUniqueDirectory(Prefix, P);
    EXPECT_FALSE(EC);
    PathStr = normalizeTestPath(P);
  }
  ~TempDir() {
    if (!PathStr.empty())
      llvm::sys::fs::remove_directories(PathStr);
  }
  std::string path(llvm::StringRef Rel) const {
    llvm::SmallString<128> P(PathStr);
    llvm::sys::path::append(P, Rel);
    return normalizeTestPath(P);
  }
  std::string root() const { return PathStr; }

private:
  std::string PathStr;
};

void writeFileText(llvm::StringRef FullPath, llvm::StringRef Contents) {
  llvm::sys::fs::create_directories(llvm::sys::path::parent_path(FullPath));
  std::error_code EC;
  llvm::raw_fd_ostream OS(FullPath, EC);
  ASSERT_FALSE(EC) << FullPath << ": " << EC.message();
  OS << Contents;
}

TEST(UnityPCHTests, UnityProjectCDBDiscoveryAndFallback) {
  TempDir Tmp("unity-cdb-test");
  std::string BuildDir = Tmp.path("build");

  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string CoreMath = Tmp.path("src/core/math.hpp");
  std::string CoreMathCpp = Tmp.path("src/core/math.cpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string AppWorldCpp = Tmp.path("src/app/world.cpp");
  std::string AppPost = Tmp.path("src/app/post.hpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");
  std::string Standalone = Tmp.path("src/tools/standalone.cpp");

  writeFileText(CoreStdafx,
                "#pragma once\n#include \"core/math.hpp\"\ninline int core_base() { return 1; }\n");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"core/stdafx.hpp\"\n#include \"app/world.hpp\"\n#include \"app/post.hpp\"\ninline int app_base() { return 2; }\n");
  writeFileText(CoreMath,
                "#ifndef CORE_MATH_HPP\n#define CORE_MATH_HPP\ninline int add1(int x) { return x + 1; }\n#endif\n");
  writeFileText(CoreMathCpp, "int core_dummy() { return add1(1); }\n");
  writeFileText(AppWorld,
                "#pragma once\nstruct WorldObj { int v = add1(1); };\n");
  writeFileText(AppWorldCpp, "int app_dummy() { return WorldObj{}.v; }\n");
  writeFileText(AppPost,
                "#pragma once\nstruct AfterWorld { int z = 99; };\n");
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/math.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/world.cpp\"\n");
  writeFileText(Standalone, "int main() { return 0; }\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityCore, UnityApp, Standalone}) {
    llvm::json::Array Args{"clang++", "-std=c++20", "-I" + Tmp.path("src"),
                           "-c", TU};
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", std::move(Args)},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);

  // Trigger discovery and check app/world.hpp.
  auto AppCmd = UnityCDB.getCompileCommand(AppWorld);
  ASSERT_TRUE(AppCmd.has_value());

  auto WorldSpec = UnityCDB.getPCHSpec(AppWorld);
  ASSERT_TRUE(WorldSpec.has_value());
  EXPECT_TRUE(WorldSpec->IsDynamic);
  EXPECT_EQ(llvm::sys::path::filename(WorldSpec->UmbrellaHeader), "stdafx.hpp");
  EXPECT_EQ(llvm::sys::path::filename(WorldSpec->StopBeforeHeader), "world.hpp");
  EXPECT_EQ(llvm::sys::path::filename(WorldSpec->ParentPCHHeader), "stdafx.hpp");

  // App .cpp receives static PCH spec for app/stdafx.hpp (with parent core/stdafx.hpp).
  auto AppCppSpec = UnityCDB.getPCHSpec(AppWorldCpp);
  ASSERT_TRUE(AppCppSpec.has_value());
  EXPECT_FALSE(AppCppSpec->IsDynamic);
  EXPECT_EQ(llvm::sys::path::filename(AppCppSpec->PCHHeader), "stdafx.hpp");
  EXPECT_FALSE(AppCppSpec->ParentPCHHeader.empty());

  // Header included via #ifndef guard inside core/stdafx.hpp.
  auto MathSpec = UnityCDB.getPCHSpec(CoreMath);
  ASSERT_TRUE(MathSpec.has_value());
  EXPECT_TRUE(MathSpec->IsDynamic);
  EXPECT_EQ(llvm::sys::path::filename(MathSpec->UmbrellaHeader), "stdafx.hpp");
  EXPECT_TRUE(MathSpec->ParentPCHHeader.empty());

  // Querying app/stdafx.hpp returns its parent PCH spec (core/stdafx.hpp).
  auto AppStdafxParent = UnityCDB.getPCHSpec(AppStdafx);
  ASSERT_TRUE(AppStdafxParent.has_value());
  EXPECT_TRUE(pathEqual(AppStdafxParent->PCHHeader, CoreStdafx));
  EXPECT_TRUE(AppStdafxParent->ParentPCHHeader.empty());

  // Level-1 core/stdafx.hpp has no parent PCH.
  EXPECT_FALSE(UnityCDB.getPCHSpec(CoreStdafx).has_value());

  // Standalone TU must pass through without a PCHSpec.
  EXPECT_FALSE(UnityCDB.getPCHSpec(Standalone).has_value());
}

TEST(UnityPCHTests, HierarchicalAndDynamicPCHWithPersistence) {
  TempDir Tmp("unity-pch-mgr-test");
  std::string BuildDir = Tmp.path("build");

  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string PreWorld = Tmp.path("src/app/pre_world.hpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string PostWorld = Tmp.path("src/app/post_world.hpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  writeFileText(CoreStdafx,
                "#ifndef CORE_STDAFX\n#define CORE_STDAFX\n#define CORE_CONST 10\ninline int core_fn() { return CORE_CONST; }\n#endif\n");
  writeFileText(CoreImpl, "int use_core() { return core_fn(); }\n");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"core/stdafx.hpp\"\ninline int app_fn() { return core_fn() + 1; }\n#include \"app/pre_world.hpp\"\n#include \"app/world.hpp\"\n#include \"app/post_world.hpp\"\n");
  writeFileText(AppImpl, "int use_app() { return WorldType{}.get(); }\n");
  writeFileText(PreWorld,
                "#pragma once\nstruct PreWorldType { int x = app_fn(); };\n");
  writeFileText(AppWorld,
                "#pragma once\nstruct WorldType { PreWorldType pw; int get() const { return pw.x; } };\n");
  writeFileText(PostWorld,
                "#pragma once\nstruct PostWorldOnlyType { int y = 7; };\n");
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");

  auto WriteCDB = [&](llvm::StringRef ExtraFlag) {
    llvm::json::Array DB;
    for (const std::string &TU : {UnityCore, UnityApp}) {
      llvm::json::Array Args{"clang++", "-std=c++20", ExtraFlag.str(),
                             "-I" + Tmp.path("src"), "-c", TU};
      DB.push_back(llvm::json::Object{
          {"directory", BuildDir},
          {"arguments", std::move(Args)},
          {"file", TU},
      });
    }
    writeFileText(Tmp.path("build/compile_commands.json"),
                  llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());
  };
  WriteCDB("-DTEST_VER=1");

  RealThreadsafeFS TFS;
  ParsingCallbacks NoopCallbacks;

  {
    DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
    CDBOpts.CompileCommandsDir = BuildDir;
    CDBOpts.ClangdCacheDir = "clangd_test";
    auto BaseCDB =
        std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
    UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);

    PCHManager::Options PCHOpts;
    PCHOpts.StorePCHInMemory = true;
    PCHOpts.WaitForInit = true;
    PCHOpts.WorkspaceRoot = Tmp.root();
    PCHOpts.ClangdCacheDir = "clangd_test";
    PCHOpts.MaxConcurrency = 2;
    PCHManager Mgr(UnityCDB, TFS, NoopCallbacks, PCHOpts);

    // 1) Static PCH for unity_app.cpp builds cleanly with parent chained PCH.
    auto CmdApp = UnityCDB.getCompileCommand(UnityApp);
    ASSERT_TRUE(CmdApp.has_value());
    auto StaticAccess = Mgr.findPCH(UnityApp, *CmdApp);
    ASSERT_TRUE(bool(StaticAccess));
    EXPECT_TRUE(Mgr.hasPCHInDependencies(UnityApp, *CmdApp, AppStdafx));
    EXPECT_TRUE(Mgr.hasPCHInDependencies(UnityApp, *CmdApp, CoreStdafx));

    // 2) Dynamic header PCH for app/world.hpp chains onto app/stdafx.hpp,
    // contains PreWorldType, and skips world.hpp + post_world.hpp.
    auto CmdWorld = UnityCDB.getCompileCommand(AppWorld);
    ASSERT_TRUE(CmdWorld.has_value());
    auto FS = TFS.view(std::nullopt);
    ASSERT_TRUE(Mgr.tryAddDynamicPCH(AppWorld, FS));

    // Wait briefly until the async rebuild builds the dynamic PCH (up to 10s).
    PCHManager::PCHAccess DynAccess;
    for (int Attempt = 0; Attempt < 200; ++Attempt) {
      DynAccess = Mgr.tryFindPCH(AppWorld, *CmdWorld);
      if (DynAccess && pathEqual(DynAccess.filename(), AppWorld))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ASSERT_TRUE(bool(DynAccess));
    EXPECT_TRUE(pathEqual(DynAccess.filename(), AppWorld));

    // Parse world.hpp using the dynamic PCH in isolation: PreWorldType must be
    // visible while PostWorldOnlyType must NOT be visible.
    ParseInputs Inputs;
    Inputs.TFS = &TFS;
    Inputs.CompileCommand = *CmdWorld;
    Inputs.Contents =
        "#pragma once\n"
        "struct WorldType { PreWorldType pw; int get() const { return pw.x; } };\n"
        "static_assert(CORE_CONST == 10);\n";
    IgnoreDiagnostics IgnoreDiags;
    auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
    ASSERT_TRUE(CI != nullptr);
    auto AST = ParsedAST::build(AppWorld, Inputs, std::move(CI), {}, nullptr,
                                &DynAccess);
    ASSERT_TRUE(AST.has_value());
    for (const auto &D : AST->getDiagnostics())
      EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << D.Message;

    // 3) Verify Level-1 fix: tryRemoveDynamicPCH clears the dynamic PCH,
    // and ZERO .ghost.pch_cache files are written to disk.
    EXPECT_TRUE(Mgr.tryRemoveDynamicPCH(AppWorld));
    for (const auto &Entry :
         std::filesystem::recursive_directory_iterator(Tmp.root())) {
      EXPECT_EQ(Entry.path().string().find(".ghost.pch_cache"),
                std::string::npos)
          << "Unexpected ghost PCH cache on disk: " << Entry.path().string();
    }
  }

  // 4) Second PCHManager instance should have .pch_cache files on disk and load
  // them, then invalidate on command-hash change.
  bool FoundCacheFile = false;
  for (const auto &Entry :
       std::filesystem::recursive_directory_iterator(Tmp.root())) {
    if (llvm::StringRef(Entry.path().string()).ends_with(".pch_cache")) {
      FoundCacheFile = true;
      break;
    }
  }
  EXPECT_TRUE(FoundCacheFile);

  WriteCDB("-DTEST_VER=2");
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts2(TFS);
  CDBOpts2.CompileCommandsDir = BuildDir;
  CDBOpts2.ClangdCacheDir = "clangd_test";
  auto BaseCDB2 =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts2);
  UnityProjectCDB UnityCDB2(std::move(BaseCDB2), TFS);
  PCHManager::Options PCHOpts2;
  PCHOpts2.StorePCHInMemory = true;
  PCHOpts2.WaitForInit = true;
  PCHOpts2.WorkspaceRoot = Tmp.root();
  PCHOpts2.ClangdCacheDir = "clangd_test";
  PCHManager Mgr2(UnityCDB2, TFS, NoopCallbacks, PCHOpts2);

  auto CmdApp2 = UnityCDB2.getCompileCommand(UnityApp);
  ASSERT_TRUE(CmdApp2.has_value());
  auto Access2 = Mgr2.findPCH(UnityApp, *CmdApp2);
  ASSERT_TRUE(bool(Access2));
}

TEST(FuzzySWTests, ScalarSIMDAndWorkspaceSymbolCache) {
  // Verify scalar and SIMD matchers agree on scores and delimiter boundaries.
  int ExactScore = fuzzy_sw::match("world", "aurora::WorldState");
  int NonMatch = fuzzy_sw::match("xyz", "aurora::WorldState");
  EXPECT_GT(ExactScore, NonMatch);

  fuzzy_sw::SIMDParMatcher Matcher;
  std::vector<std::string_view> Inputs = {
      "aurora::WorldState", "aurora::RigidBody", "std::vector"};
  auto SingleRes = Matcher.match("World", std::vector<std::string_view>(Inputs),
                                 {3, true});
  ASSERT_FALSE(SingleRes.empty());
  EXPECT_EQ(SingleRes[0].target, "aurora::WorldState");

  // Parallel match without threads must safely fall back to single-threaded.
  auto ParNoThread =
      Matcher.match_par("Rigid", std::vector<std::string_view>(Inputs),
                        {3, true});
  ASSERT_FALSE(ParNoThread.empty());
  EXPECT_EQ(ParNoThread[0].target, "aurora::RigidBody");

  // Parallel match with worker threads.
  Matcher.SetupThreads(2);
  auto ParRes =
      Matcher.match_par("World", std::vector<std::string_view>(Inputs),
                        {3, true});
  ASSERT_FALSE(ParRes.empty());
  EXPECT_EQ(ParRes[0].target, "aurora::WorldState");

  // Verify SwapIndex generation & WorkspaceSymbolCache snapshot lifecycle.
  TempDir WsTmp("fuzzy-ws-test");
  std::string WorldFile = WsTmp.path("world.hpp");
  std::string WorldURI = URI::createFile(WorldFile).toString();
  auto MakeIdx = [&](llvm::StringRef Name) {
    SymbolSlab::Builder B;
    Symbol S;
    S.ID = SymbolID(Name);
    S.Name = Name;
    S.Scope = "aurora::";
    S.Definition.FileURI = WorldURI.c_str();
    S.CanonicalDeclaration = S.Definition;
    B.insert(S);
    return MemIndex::build(std::move(B).build(), RefSlab(), RelationSlab());
  };

  SwapIndex Idx(MakeIdx("WorldOne"));
  WorkspaceSymbolCache Cache;
  WorkspaceSymbolOptions WSOpts;
  auto Res1 = getWorkspaceSymbolsV2("WorldOne", 10, &Idx, WsTmp.root(),
                                    Matcher, WSOpts, &Cache);
  ASSERT_TRUE(bool(Res1));
  ASSERT_EQ(Res1->size(), 1u);
  EXPECT_EQ((*Res1)[0].name, "WorldOne");

  auto Snap1 = Cache.getOrRebuild(&Idx, WsTmp.root());
  auto Snap2 = Cache.getOrRebuild(&Idx, WsTmp.root());
  EXPECT_EQ(Snap1.get(), Snap2.get());

  // Swapping index bumps generation and invalidates snapshot cleanly.
  Idx.reset(MakeIdx("WorldTwo"));
  auto Snap3 = Cache.getOrRebuild(&Idx, WsTmp.root());
  EXPECT_NE(Snap1.get(), Snap3.get());

  auto Res2 = getWorkspaceSymbolsV2("WorldTwo", 10, &Idx, WsTmp.root(),
                                    Matcher, WSOpts, &Cache);
  ASSERT_TRUE(bool(Res2));
  ASSERT_EQ(Res2->size(), 1u);
  EXPECT_EQ((*Res2)[0].name, "WorldTwo");

  Matcher.StopThreads();
}

TEST(UnityPCHTests, ProjectWithActiveIncludePCHFlags) {
  // Part A: CommandMangler strips pre-existing build-system PCH flags in both
  // GCC/Clang and clang-cl modes without losing forced-include or input args.
  {
    auto Mangler = CommandMangler::forTests();
    tooling::CompileCommand Cmd;
    Cmd.CommandLine = {
        "clang++", "-std=c++20", "-Winvalid-pch",
        "-Xclang", "-include-pch", "-Xclang", "/nonexistent/cmake_pch.hxx.pch",
        "-Xclang", "-include", "-Xclang", "/path/to/cmake_pch.hxx",
        "-include-pch", "/nonexistent/other.pch",
        "-include-pch=/nonexistent/joined.pch",
        "-Xclang", "-emit-pch", "-Xclang", "-building-pch-with-obj",
        "-c", "foo.cpp"};
    Mangler(Cmd, "foo.cpp");
    EXPECT_THAT(Cmd.CommandLine,
                testing::AllOf(
                    testing::Not(testing::Contains("-include-pch")),
                    testing::Not(testing::Contains("/nonexistent/cmake_pch.hxx.pch")),
                    testing::Not(testing::Contains("/nonexistent/other.pch")),
                    testing::Not(testing::Contains("-include-pch=/nonexistent/joined.pch")),
                    testing::Not(testing::Contains("-emit-pch")),
                    testing::Not(testing::Contains("-building-pch-with-obj")),
                    testing::Not(testing::Contains("-Winvalid-pch")),
                    testing::Contains("-include"),
                    testing::Contains("/path/to/cmake_pch.hxx")));
  }
  {
    auto Mangler = CommandMangler::forTests();
    tooling::CompileCommand Cmd;
    Cmd.CommandLine = {
        "clang-cl", "/Yustdafx.h", "/Fpbuild/app.pch", "/Fp:", "build/alt.pch",
        "/clang:-include-pch", "/clang:build/c.pch", "/c", "foo.cpp"};
    Mangler(Cmd, "foo.cpp");
    EXPECT_THAT(Cmd.CommandLine,
                testing::AllOf(
                    testing::Not(testing::Contains("/Yustdafx.h")),
                    testing::Not(testing::Contains("/Fpbuild/app.pch")),
                    testing::Not(testing::Contains("/Fp:")),
                    testing::Not(testing::Contains("build/alt.pch")),
                    testing::Not(testing::Contains("/clang:-include-pch")),
                    testing::Not(testing::Contains("/clang:build/c.pch")),
                    testing::Contains("foo.cpp")));

    // Bare /Yu with no joined header must NOT consume the positional input file.
    tooling::CompileCommand HdrStopCmd;
    HdrStopCmd.CommandLine = {"clang-cl", "/Yu", "/Fpfoo.pch", "foo.cpp"};
    Mangler(HdrStopCmd, "foo.cpp");
    EXPECT_THAT(HdrStopCmd.CommandLine,
                testing::AllOf(testing::Not(testing::Contains("/Yu")),
                               testing::Not(testing::Contains("/Fpfoo.pch")),
                               testing::Contains("foo.cpp")));
  }

  // Part B: End-to-end CMake CMAKE_UNITY_BUILD + target_precompile_headers
  // with 2 levels, cmake_pch.hxx wrappers, nonexistent .pch binaries on disk,
  // and a standalone -include-pch non-unity TU.
  TempDir Tmp("cmake-pch-unity-test");
  std::string BuildDir = Tmp.path("build");

  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppPre = Tmp.path("src/app/pre.hpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string AppPost = Tmp.path("src/app/post.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");

  std::string CoreCMakePCH = Tmp.path("build/CMakeFiles/core.dir/cmake_pch.hxx");
  std::string CoreCMakePCHSrc =
      Tmp.path("build/CMakeFiles/core.dir/cmake_pch.hxx.cxx");
  std::string CoreCMakePCHBin =
      Tmp.path("build/CMakeFiles/core.dir/cmake_pch.hxx.pch");
  std::string CoreUnity =
      Tmp.path("build/CMakeFiles/core.dir/Unity/unity_0_cxx.cxx");

  std::string AppCMakePCH = Tmp.path("build/CMakeFiles/app.dir/cmake_pch.hxx");
  std::string AppCMakePCHSrc =
      Tmp.path("build/CMakeFiles/app.dir/cmake_pch.hxx.cxx");
  std::string AppCMakePCHBin =
      Tmp.path("build/CMakeFiles/app.dir/cmake_pch.hxx.pch");
  std::string AppUnity =
      Tmp.path("build/CMakeFiles/app.dir/Unity/unity_0_cxx.cxx");

  std::string ToolPCHHdr = Tmp.path("src/tools/tool_pch.hpp");
  std::string ToolPCHBin = Tmp.path("build/tool_pch.hpp.pch");
  std::string ToolCpp = Tmp.path("src/tools/tool.cpp");

  writeFileText(CoreStdafx,
                "#pragma once\n#define CORE_MAGIC 42\ninline int core_val() { return CORE_MAGIC; }\n");
  writeFileText(CoreImpl, "int call_core() { return core_val(); }\n");
  writeFileText(AppPre, "#pragma once\nstruct PreWorld { int a = core_val(); };\n");
  writeFileText(AppWorld,
                "#pragma once\nstruct WorldThing { PreWorld p; };\n");
  writeFileText(AppPost, "#pragma once\nstruct PostWorldOnly { int z = 9; };\n");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"core/stdafx.hpp\"\n"
                "#include \"app/pre.hpp\"\n#include \"app/world.hpp\"\n"
                "#include \"app/post.hpp\"\n");
  writeFileText(AppImpl, "int call_app() { WorldThing w; return w.p.a; }\n");

  writeFileText(CoreCMakePCH,
                "#include \"" + toIncludeSlashPath(CoreStdafx) + "\"\n");
  writeFileText(CoreCMakePCHSrc, "/* CMake PCH TU */\n");
  writeFileText(CoreUnity,
                "#include \"" + toIncludeSlashPath(CoreImpl) + "\"\n");

  writeFileText(AppCMakePCH,
                "#include \"" + toIncludeSlashPath(AppStdafx) + "\"\n");
  writeFileText(AppCMakePCHSrc, "/* CMake PCH TU */\n");
  writeFileText(AppUnity,
                "#include \"" + toIncludeSlashPath(AppImpl) + "\"\n");

  writeFileText(ToolPCHHdr, "#pragma once\ninline int tool_helper() { return 7; }\n");
  writeFileText(ToolCpp, "int use_tool() { return tool_helper(); }\n");
  // Intentionally write a corrupt external .pch to ensure clangd never loads it.
  writeFileText(CoreCMakePCHBin, "NOT_A_VALID_PCH");

  llvm::json::Array DB;
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                      "-I" + Tmp.path("src"), "-Winvalid-pch",
                                      "-Xclang", "-emit-pch", "-Xclang",
                                      "-include", "-Xclang", CoreCMakePCH, "-c",
                                      CoreCMakePCHSrc}},
      {"file", CoreCMakePCHSrc},
  });
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments",
       llvm::json::Array{"clang++", "-std=c++20", "-I" + Tmp.path("src"),
                         "-Winvalid-pch", "-Xclang", "-include-pch", "-Xclang",
                         CoreCMakePCHBin, "-Xclang", "-include", "-Xclang",
                         CoreCMakePCH, "-c", CoreUnity}},
      {"file", CoreUnity},
  });
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                      "-I" + Tmp.path("src"), "-Winvalid-pch",
                                      "-Xclang", "-emit-pch", "-Xclang",
                                      "-include", "-Xclang", AppCMakePCH, "-c",
                                      AppCMakePCHSrc}},
      {"file", AppCMakePCHSrc},
  });
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments",
       llvm::json::Array{"clang++", "-std=c++20", "-I" + Tmp.path("src"),
                         "-Winvalid-pch", "-Xclang", "-include-pch", "-Xclang",
                         AppCMakePCHBin, "-Xclang", "-include", "-Xclang",
                         AppCMakePCH, "-c", AppUnity}},
      {"file", AppUnity},
  });
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                      "-I" + Tmp.path("src"), "-include-pch",
                                      ToolPCHBin, "-c", ToolCpp}},
      {"file", ToolCpp},
  });
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  auto UnityOwner = std::make_unique<UnityProjectCDB>(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(UnityOwner.get(), {}, CommandMangler::forTests());

  auto WorldSpec = MangledCDB.getPCHSpec(AppWorld);
  ASSERT_TRUE(WorldSpec.has_value());
  EXPECT_TRUE(WorldSpec->IsDynamic);
  EXPECT_EQ(llvm::sys::path::filename(WorldSpec->UmbrellaHeader), "stdafx.hpp");
  EXPECT_EQ(llvm::sys::path::filename(WorldSpec->ParentPCHHeader), "stdafx.hpp");
  // Ensure BaseCmd stripped cmake_pch.hxx so HdrCmd and DynSpec stay isolated.
  auto WorldCmd = MangledCDB.getCompileCommand(AppWorld);
  ASSERT_TRUE(WorldCmd.has_value());
  EXPECT_THAT(WorldCmd->CommandLine,
              testing::AllOf(testing::Not(testing::Contains(AppCMakePCH)),
                             testing::Not(testing::Contains(AppCMakePCHBin)),
                             testing::Not(testing::Contains("-include-pch"))));

  // Standalone -include-pch without -include recovers -include tool_pch.hpp.
  auto ToolCmd = MangledCDB.getCompileCommand(ToolCpp);
  ASSERT_TRUE(ToolCmd.has_value());
  EXPECT_THAT(ToolCmd->CommandLine,
              testing::AllOf(testing::Not(testing::Contains("-include-pch")),
                             testing::Contains("-include")));
  EXPECT_TRUE(llvm::any_of(ToolCmd->CommandLine, [&](llvm::StringRef Arg) {
    return pathEqual(Arg, ToolPCHHdr);
  }));

  ParsingCallbacks NoopCallbacks;
  PCHManager::Options PCHOpts;
  PCHOpts.StorePCHInMemory = true;
  PCHOpts.WaitForInit = true;
  PCHOpts.WorkspaceRoot = Tmp.root();
  PCHOpts.ClangdCacheDir = "clangd_test";
  PCHOpts.MaxConcurrency = 2;
  PCHManager Mgr(MangledCDB, TFS, NoopCallbacks, PCHOpts);

  auto FS = TFS.view(std::nullopt);
  ASSERT_TRUE(Mgr.tryAddDynamicPCH(AppWorld, FS));
  PCHManager::PCHAccess DynAccess;
  for (int Attempt = 0; Attempt < 200; ++Attempt) {
    DynAccess = Mgr.tryFindPCH(AppWorld, *WorldCmd);
    if (DynAccess && pathEqual(DynAccess.filename(), AppWorld))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(bool(DynAccess));

  // Verify WorldThing compiles cleanly in isolation (no redefinition from
  // leaked cmake_pch.hxx; PreWorld is visible; PostWorldOnly is not).
  ParseInputs Inputs;
  Inputs.TFS = &TFS;
  Inputs.CompileCommand = *WorldCmd;
  Inputs.Contents =
      "#pragma once\n"
      "struct WorldThing { PreWorld p; int ok = CORE_MAGIC; };\n";
  IgnoreDiagnostics IgnoreDiags;
  auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
  ASSERT_TRUE(CI != nullptr);
  auto AST = ParsedAST::build(AppWorld, Inputs, std::move(CI), {}, nullptr,
                              &DynAccess);
  ASSERT_TRUE(AST.has_value());
  for (const auto &D : AST->getDiagnostics())
    EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << D.Message;

  // Verify standalone tool.cpp with recovered -include builds cleanly too.
  ParseInputs ToolInputs;
  ToolInputs.TFS = &TFS;
  ToolInputs.CompileCommand = *ToolCmd;
  ToolInputs.Contents = "int use_tool() { return tool_helper(); }\n";
  auto ToolCI = buildCompilerInvocation(ToolInputs, IgnoreDiags);
  ASSERT_TRUE(ToolCI != nullptr);
  auto ToolPreamble = buildPreamble(ToolCpp, *ToolCI, ToolInputs, true, {});
  ASSERT_TRUE(ToolPreamble != nullptr);
  auto ToolAST = ParsedAST::build(ToolCpp, ToolInputs, std::move(ToolCI), {},
                                  ToolPreamble, nullptr);
  ASSERT_TRUE(ToolAST.has_value());
  for (const auto &D : ToolAST->getDiagnostics())
    EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << D.Message;
}

TEST(UnityPCHTests, LowerLayerHeaderEditInvalidationAndSafety) {
  TempDir Tmp("lower-layer-edit-test");
  std::string BuildDir = Tmp.path("build");

  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreVec3 = Tmp.path("src/core/vec3.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  std::string Vec3V1 = "#pragma once\nstruct Vec3 { int x = 1; };\n";
  std::string WorldV1 =
      "#pragma once\nstruct World { Vec3 v; int val() const { return v.x; } };\n";

  writeFileText(CoreVec3, Vec3V1);
  writeFileText(CoreStdafx, "#pragma once\n#include \"core/vec3.hpp\"\n");
  writeFileText(CoreImpl, "int f_core() { return Vec3{}.x; }\n");
  writeFileText(AppWorld, WorldV1);
  writeFileText(
      AppStdafx,
      "#pragma once\n#include \"core/stdafx.hpp\"\n#include \"app/world.hpp\"\n");
  writeFileText(AppImpl, "int f_app() { return World{}.val(); }\n");
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityCore, UnityApp}) {
    llvm::json::Array Args{"clang++", "-std=c++20", "-I" + Tmp.path("src"),
                           "-c", TU};
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", std::move(Args)},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  auto UnityOwner = std::make_unique<UnityProjectCDB>(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(UnityOwner.get(), {}, CommandMangler::forTests());

  struct DiagCapture : public ClangdServer::Callbacks {
    std::mutex Mu;
    llvm::StringMap<std::vector<Diag>> DiagsByFile;
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag> Diagnostics) override {
      std::lock_guard<std::mutex> G(Mu);
      DiagsByFile[File].assign(Diagnostics.begin(), Diagnostics.end());
    }
  } Capture;

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB, TFS, SOpts, &Capture);
  Server.addDocument(CoreVec3, Vec3V1, "1", WantDiagnostics::Yes);
  Server.addDocument(AppWorld, WorldV1, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  // Unsaved draft edits changing size heavily must not crash or corrupt L2.
  std::string Vec3Draft =
      "#pragma once\n// extra draft padding to alter file byte size...\n"
      "struct Vec3 { int x = 1; int tmp_unsaved(); };\n";
  Server.addDocument(CoreVec3, Vec3Draft, "2", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  // Now save lower-layer header with a new symbol and reference it from L2.
  std::string Vec3V2 =
      "#pragma once\n// Saved lower-layer header with new API\n"
      "struct Vec3 { int x = 1; };\n"
      "inline int newlyAddedLowerLayerFn() { return 123; }\n";
  std::string WorldV2 =
      "#pragma once\nstruct World { Vec3 v; int val() const { return v.x + newlyAddedLowerLayerFn(); } };\n";
  writeFileText(CoreVec3, Vec3V2);
  writeFileText(AppWorld, WorldV2);
  Server.addDocument(CoreVec3, Vec3V2, "3", WantDiagnostics::Yes);
  EXPECT_TRUE(Server.checkChangedFile(CoreVec3));
  Server.addDocument(AppWorld, WorldV2, "2", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  {
    std::lock_guard<std::mutex> G(Capture.Mu);
    for (const auto &F : {CoreVec3, AppWorld}) {
      auto It = Capture.DiagsByFile.find(F);
      ASSERT_NE(It, Capture.DiagsByFile.end()) << "Missing diags for " << F;
      for (const auto &D : It->second)
        EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << F << ": " << D.Message;
    }
  }

  // Directly verify PCHAccess::addPCH size-mismatch safety guard: if a workspace
  // header changes size on disk before invalidation runs, addPCH rejects the
  // stale PCH snapshot rather than letting Clang read invalid SLocEntry offsets.
  ParsingCallbacks NoopCallbacks;
  PCHManager::Options PCHOpts;
  PCHOpts.StorePCHInMemory = true;
  PCHOpts.WaitForInit = true;
  PCHOpts.WorkspaceRoot = Tmp.root();
  PCHOpts.ClangdCacheDir = "clangd_test";
  PCHManager GuardMgr(MangledCDB, TFS, NoopCallbacks, PCHOpts);
  auto CmdApp = MangledCDB.getCompileCommand(AppImpl);
  ASSERT_TRUE(CmdApp.has_value());
  auto Access = GuardMgr.findPCH(AppImpl, *CmdApp);
  ASSERT_TRUE(bool(Access));

  writeFileText(CoreVec3, Vec3V2 + "\n// Resize before invalidation runs\nint extra_fn();\n");
  ParseInputs TestInputs;
  TestInputs.TFS = &TFS;
  TestInputs.CompileCommand = *CmdApp;
  IgnoreDiagnostics IgnoreDiags;
  auto TestCI = buildCompilerInvocation(TestInputs, IgnoreDiags);
  ASSERT_TRUE(TestCI != nullptr);
  auto FreshVFS = TFS.view(CmdApp->Directory);
  EXPECT_FALSE(Access.addPCH(TestCI.get(), FreshVFS));
  EXPECT_TRUE(GuardMgr.blockUntilIdle(timeoutSeconds(30)));
}

TEST(UnityPCHTests, ConfigLoadingValidationAndOutOfSourceBuild) {
  struct CapturingLogger : public Logger {
    std::mutex Mu;
    std::string Output;
    void log(Level L, const char *,
             const llvm::formatv_object_base &Message) override {
      std::lock_guard<std::mutex> G(Mu);
      Output += indicator(L);
      Output += ": ";
      Output += Message.str();
      Output += '\n';
    }
  } CapLogger;
  LoggingSession LogGuard(CapLogger);

  TempDir Tmp("unity-config-val-test");
  std::string BuildDir = Tmp.path("build");
  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string SharedHdr = Tmp.path("src/shared/common.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");

  writeFileText(SharedHdr, "#pragma once\ninline int shared_val() { return 5; }\n");
  writeFileText(CoreStdafx,
                "#pragma once\n#include \"shared/common.hpp\"\ninline int core_val() { return shared_val(); }\n");
  writeFileText(CoreImpl, "int call_core() { return core_val(); }\n");
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");

  // Out-of-source compile_commands.json in build/, while unity_pch.json is in
  // the parent workspace root.
  llvm::json::Array DB;
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                      "-I" + Tmp.path("src"), "-c", UnityCore}},
      {"file", UnityCore},
  });
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  std::string MissingUmbrella = Tmp.path("src/missing/stdafx.hpp");
  std::string MissingFilterDir = Tmp.path("nonexistent_dir");
  writeFileText(Tmp.path("unity_pch.json"), R"json({
  "unknown-key": 123,
  "filter-in": ["src/", "nonexistent_dir/"],
  "filter-out": [""],
  "skip-deps": ["[unclosed"],
  "pch": [
    {
      "file": "src/core/stdafx.hpp",
      "allow-includes-from": ["src/shared"]
    },
    {
      "file": "src/missing/stdafx.hpp",
      "allow-includes-from": ["src/missing_inc"]
    }
  ]
})json");

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);

  // Trigger discovery and verify valid config entries work (shared/common.hpp
  // is allowed via pch[0].allow-includes-from and empty "" in filter-out
  // was ignored rather than excluding the whole repo).
  auto SharedSpec = UnityCDB.getPCHSpec(SharedHdr);
  ASSERT_TRUE(SharedSpec.has_value());
  EXPECT_TRUE(SharedSpec->IsDynamic);
  EXPECT_TRUE(pathEqual(SharedSpec->UmbrellaHeader, CoreStdafx));

  std::string Logs;
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    Logs = CapLogger.Output;
  }
  EXPECT_THAT(Logs, testing::HasSubstr("Config: discovered"));
  EXPECT_THAT(Logs, testing::HasSubstr("unknown top-level key 'unknown-key'"));
  EXPECT_THAT(Logs, testing::HasSubstr("filter-in[1]"));
  EXPECT_THAT(Logs, testing::HasSubstr("does not exist"));
  EXPECT_THAT(Logs, testing::HasSubstr("'filter-out[0]' is empty"));
  EXPECT_THAT(Logs, testing::HasSubstr("invalid regex in 'skip-deps[0]'"));
  EXPECT_THAT(Logs, testing::HasSubstr("did not match any discovered unity umbrella header"));
  EXPECT_THAT(Logs, testing::HasSubstr("Config filter summary: 1/1 C++ TU(s) passed filters"));
}

TEST(UnityPCHTests, WorkDoneProgressMonotonicAndSafe) {
  TempDir Tmp("progress-monotonic-test");
  std::string BuildDir = Tmp.path("build");
  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  writeFileText(CoreStdafx, "#pragma once\nstruct C { int v = 1; };\n");
  writeFileText(CoreImpl, "int fc() { return C{}.v; }\n");
  writeFileText(AppWorld, "#pragma once\nstruct W { C c; };\n");
  writeFileText(
      AppStdafx,
      "#pragma once\n#include \"core/stdafx.hpp\"\n#include \"app/world.hpp\"\n");
  writeFileText(AppImpl, "int fa() { return W{}.c.v; }\n");
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityCore, UnityApp}) {
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                        "-I" + Tmp.path("src"), "-c", TU}},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  std::mutex ProgressMu;
  std::vector<PCHManager::Stats> Events;
  ParsingCallbacks NoopCallbacks;
  PCHManager::Options PCHOpts;
  PCHOpts.StorePCHInMemory = true;
  PCHOpts.WaitForInit = true;
  PCHOpts.WorkspaceRoot = Tmp.root();
  PCHOpts.ClangdCacheDir = "clangd_test";
  PCHOpts.MaxConcurrency = 2;
  PCHOpts.OnProgress = [&](PCHManager::Stats S) {
    std::lock_guard<std::mutex> G(ProgressMu);
    Events.push_back(S);
  };

  PCHManager Mgr(MangledCDB, TFS, NoopCallbacks, PCHOpts);
  ASSERT_TRUE(Mgr.blockUntilIdle(timeoutSeconds(30)));
  auto FS = TFS.view(std::nullopt);
  ASSERT_TRUE(Mgr.tryAddDynamicPCH(AppWorld, FS));
  ASSERT_TRUE(Mgr.blockUntilIdle(timeoutSeconds(30)));

  std::lock_guard<std::mutex> G(ProgressMu);
  ASSERT_FALSE(Events.empty());
  for (const auto &E : Events) {
    EXPECT_GT(E.Total, 0u);
    EXPECT_LE(E.Completed, E.Total);
  }
  EXPECT_EQ(Events.back().Completed, Events.back().Total);
}

TEST(UnityPCHTests, CompileCommandsFlagUpdatePropagatesToUnityCppAndOpenFiles) {
  TempDir Tmp("cdb-flag-prop-test");
  std::string BuildDir = Tmp.path("build");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");
  std::string Standalone = Tmp.path("src/standalone.cpp");
  std::string CdbPath = Tmp.path("build/compile_commands.json");

  writeFileText(AppStdafx, "#pragma once\ninline int base_fn() { return 1; }\n");
  std::string AppImplCode = "int use_macro() { return NEW_FEATURE_VALUE; }\n";
  std::string StandaloneCode =
      "int use_standalone_macro() { return NEW_FEATURE_VALUE; }\n";
  writeFileText(AppImpl, AppImplCode);
  writeFileText(Standalone, StandaloneCode);
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");

  auto WriteCDB = [&](std::optional<std::string> ExtraDefine) {
    llvm::json::Array DB;
    for (const std::string &TU : {UnityApp, Standalone}) {
      llvm::json::Array Args{"clang++", "-std=c++20", "-I" + Tmp.path("src")};
      if (ExtraDefine)
        Args.push_back(*ExtraDefine);
      Args.push_back("-c");
      Args.push_back(TU);
      DB.push_back(llvm::json::Object{
          {"directory", BuildDir},
          {"arguments", std::move(Args)},
          {"file", TU},
      });
    }
    writeFileText(CdbPath,
                  llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());
  };
  WriteCDB(std::nullopt);

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  std::mutex BroadcastMu;
  std::vector<std::string> BroadcastFiles;
  auto CDBSub = MangledCDB.watch([&](const std::vector<std::string> &Files) {
    std::lock_guard<std::mutex> G(BroadcastMu);
    llvm::append_range(BroadcastFiles, Files);
  });

  struct DiagCapture : public ClangdServer::Callbacks {
    std::mutex Mu;
    llvm::StringMap<std::vector<Diag>> DiagsByFile;
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag> Diagnostics) override {
      std::lock_guard<std::mutex> G(Mu);
      DiagsByFile[normalizeTestPath(File)].assign(Diagnostics.begin(),
                                                  Diagnostics.end());
    }
  } Capture;

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB, TFS, SOpts, &Capture);
  Server.addDocument(AppImpl, AppImplCode, "1", WantDiagnostics::Yes);
  Server.addDocument(Standalone, StandaloneCode, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  {
    std::lock_guard<std::mutex> G(Capture.Mu);
    auto HasError = [&](PathRef F) {
      auto It = Capture.DiagsByFile.find(normalizeTestPath(F));
      if (It == Capture.DiagsByFile.end())
        return false;
      return llvm::any_of(It->second, [](const Diag &D) {
        return D.Severity == DiagnosticsEngine::Error;
      });
    };
    EXPECT_TRUE(HasError(AppImpl));
    EXPECT_TRUE(HasError(Standalone));
  }

  // Update compile_commands.json with -DNEW_FEATURE_VALUE=42 and notify without
  // sending a dummy didChange/addDocument on the open files.
  WriteCDB("-DNEW_FEATURE_VALUE=42");
  Server.onCDBFileChanged(CdbPath);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  {
    std::lock_guard<std::mutex> G(Capture.Mu);
    for (const auto &F : {AppImpl, Standalone}) {
      auto It = Capture.DiagsByFile.find(normalizeTestPath(F));
      ASSERT_NE(It, Capture.DiagsByFile.end()) << "Missing diags for " << F;
      for (const auto &D : It->second) {
        EXPECT_NE(D.Severity, DiagnosticsEngine::Error)
            << F << ": " << D.Message;
      }
    }
  }

  // Ensure OnCommandChanged only broadcasts real compile_commands.json TUs
  // (never synthesized unity-included .cpp or stdafx headers).
  {
    std::lock_guard<std::mutex> G(BroadcastMu);
    EXPECT_THAT(BroadcastFiles, testing::Contains(UnityApp));
    EXPECT_THAT(BroadcastFiles, testing::Contains(Standalone));
    for (const std::string &F : BroadcastFiles) {
      EXPECT_FALSE(pathEqual(F, AppImpl)) << "Unexpected broadcast for " << F;
      EXPECT_FALSE(pathEqual(F, AppStdafx)) << "Unexpected broadcast for " << F;
    }
  }
}

TEST(UnityPCHTests, ClangCLHeaderPCHWithSlashTPAndFailureLogging) {
  struct CapturingLogger : public Logger {
    std::mutex Mu;
    std::string Output;
    void log(Level L, const char *,
             const llvm::formatv_object_base &Message) override {
      std::lock_guard<std::mutex> G(Mu);
      Output += indicator(L);
      Output += ": ";
      Output += Message.str();
      Output += '\n';
    }
  } CapLogger;
  LoggingSession LogGuard(CapLogger);

  TempDir Tmp("clang-cl-tp-pch-test");
  std::string BuildDir = Tmp.path("build");
  std::string AppStdafx = Tmp.path("src/some_lib/stdafx.h");
  std::string PreHdr = Tmp.path("src/some_lib/pre.h");
  std::string SomeHdr = Tmp.path("src/some_lib/some_header.h");
  std::string BrokenHdr = Tmp.path("src/some_lib/broken_header.h");
  std::string AppImpl = Tmp.path("src/some_lib/some_impl.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  writeFileText(PreHdr, "#pragma once\nnamespace lib { struct Pre { int x = 7; }; }\n");
  writeFileText(SomeHdr,
                "#pragma once\nnamespace lib { struct HeaderData { Pre p; }; }\n");
  writeFileText(
      BrokenHdr,
      "#pragma once\n#include <definitely_missing_nonexistent_sdk_header_xyz.h>\n"
      "namespace lib { struct AfterMissing { int z = 1; }; }\n");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"some_lib/pre.h\"\n"
                "#include \"some_lib/some_header.h\"\n");
  writeFileText(AppImpl, "int call_lib() { lib::HeaderData d; return d.p.x; }\n");
  writeFileText(UnityApp,
                "#include \"some_lib/stdafx.h\"\n"
                "#include \"some_lib/some_impl.cpp\"\n");

  llvm::json::Array DB;
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang-cl.exe", "--driver-mode=cl",
                                      "--target=x86_64-pc-windows-msvc",
                                      "-I" + Tmp.path("src"), "/TP",
                                      "/std:c++latest", "-fms-compatibility",
                                      "/c", "--", UnityApp}},
      {"file", UnityApp},
  });
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  auto SomeSpec = MangledCDB.getPCHSpec(SomeHdr);
  ASSERT_TRUE(SomeSpec.has_value());
  EXPECT_TRUE(SomeSpec->IsDynamic);
  EXPECT_TRUE(
      llvm::StringRef(SomeSpec->BuildCommand.Filename).ends_with(".__clangd_ghost__.hpp"));
  auto SomeCmd = MangledCDB.getCompileCommand(SomeHdr);
  ASSERT_TRUE(SomeCmd.has_value());
  EXPECT_THAT(SomeCmd->CommandLine, testing::Contains("/TP"));

  ParsingCallbacks NoopCallbacks;
  PCHManager::Options PCHOpts;
  PCHOpts.StorePCHInMemory = true;
  PCHOpts.WaitForInit = true;
  PCHOpts.WorkspaceRoot = Tmp.root();
  PCHOpts.ClangdCacheDir = "clangd_test";
  PCHOpts.MaxConcurrency = 2;
  PCHManager Mgr(MangledCDB, TFS, NoopCallbacks, PCHOpts);

  auto FS = TFS.view(std::nullopt);
  ASSERT_TRUE(Mgr.tryAddDynamicPCH(SomeHdr, FS));
  ASSERT_TRUE(Mgr.blockUntilIdle(timeoutSeconds(30)));
  auto DynAccess = Mgr.tryFindPCH(SomeHdr, *SomeCmd);
  ASSERT_TRUE(bool(DynAccess));

  // Verify some_header.h parses cleanly in C++20/latest mode with the dynamic PCH.
  ParseInputs Inputs;
  Inputs.TFS = &TFS;
  Inputs.CompileCommand = *SomeCmd;
  Inputs.Contents =
      "#pragma once\nnamespace lib { struct HeaderData { Pre p; }; }\n";
  IgnoreDiagnostics IgnoreDiags;
  auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
  ASSERT_TRUE(CI != nullptr);
  auto AST =
      ParsedAST::build(SomeHdr, Inputs, std::move(CI), {}, nullptr, &DynAccess);
  ASSERT_TRUE(AST.has_value());
  for (const auto &D : AST->getDiagnostics())
    EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << D.Message;

  // Trigger rapid save/checkChangedFile + concurrent addDocument cycle on
  // a header with fatal missing #include in stdafx to ensure no deadlock and
  // verbose failure/recovery logging.
  writeFileText(AppStdafx,
                "#pragma once\n#include \"some_lib/pre.h\"\n"
                "#include \"some_lib/broken_header.h\"\n"
                "#include \"some_lib/some_header.h\"\n");
  UnityCDB.notifyFileChanged(AppStdafx);
  EXPECT_TRUE(Mgr.checkChangedFile(AppStdafx, FS, /*Force=*/true,
                                   /*Immediate=*/true));
  ASSERT_TRUE(Mgr.blockUntilIdle(timeoutSeconds(30)));

  std::string Logs;
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    Logs = CapLogger.Output;
  }
  EXPECT_THAT(Logs, testing::HasSubstr("definitely_missing_nonexistent_sdk_header_xyz.h"));
}

TEST(UnityPCHTests, GoToDefinitionBreadcrumbsAndUnityBoost) {
  struct CapturingLogger : public Logger {
    std::mutex Mu;
    std::string Output;
    void log(Level L, const char *,
             const llvm::formatv_object_base &Message) override {
      std::lock_guard<std::mutex> G(Mu);
      Output += indicator(L);
      Output += ": ";
      Output += Message.str();
      Output += '\n';
    }
  } CapLogger;
  LoggingSession LogGuard(CapLogger);

  TempDir Tmp("gotodef-unity-test");
  std::string BuildDir = Tmp.path("build");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string FooHdr = Tmp.path("src/app/foo.hpp");
  std::string FooCpp = Tmp.path("src/app/foo.cpp");
  std::string UnityFoo = Tmp.path("src/unity_foo.cpp");

  std::string FooHdrCode =
      "#pragma once\nstruct Foo {\n  int compute(int x) const;\n};\n";
  writeFileText(FooHdr, FooHdrCode);
  writeFileText(FooCpp,
                "int Foo::compute(int x) const { return x + 10; }\n");
  writeFileText(AppStdafx, "#pragma once\n#include \"app/foo.hpp\"\n");
  writeFileText(UnityFoo,
                "#include \"app/stdafx.hpp\"\n#include \"app/foo.cpp\"\n");

  llvm::json::Array DB;
  DB.push_back(llvm::json::Object{
      {"directory", BuildDir},
      {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                      "-I" + Tmp.path("src"), "-c", UnityFoo}},
      {"file", UnityFoo},
  });
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  // 1) Verify unity TU boost lookup maps foo.hpp -> unity_foo.cpp.
  auto BoostTU = MangledCDB.getContainingTUForHeader(FooHdr);
  ASSERT_TRUE(BoostTU.has_value());
  EXPECT_TRUE(pathEqual(*BoostTU, UnityFoo));

  // 2) Verify [GoToDef] breadcrumb when Index misses/lacks definition.
  {
    auto Cmd = MangledCDB.getCompileCommand(FooHdr);
    ASSERT_TRUE(Cmd.has_value());
    ParseInputs Inputs;
    Inputs.TFS = &TFS;
    Inputs.CompileCommand = *Cmd;
    Inputs.Contents = FooHdrCode;
    IgnoreDiagnostics IgnoreDiags;
    auto CI = buildCompilerInvocation(Inputs, IgnoreDiags);
    ASSERT_TRUE(CI != nullptr);
    auto AST = ParsedAST::build(FooHdr, Inputs, std::move(CI), {}, nullptr);
    ASSERT_TRUE(AST.has_value());
    Position DeclPos{2, 6}; // 'compute' on line 3
    auto Res = locateSymbolAt(*AST, DeclPos, /*Index=*/nullptr);
    ASSERT_FALSE(Res.empty());
    EXPECT_FALSE(Res[0].Definition.has_value());
  }
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    EXPECT_THAT(CapLogger.Output, testing::HasSubstr("[GoToDef]"));
    EXPECT_THAT(CapLogger.Output, testing::HasSubstr("Index is null"));
  }

  // 3) With BackgroundIndex + PCHManager, opening ONLY foo.hpp (never foo.cpp)
  //    must navigate Go-To-Definition to foo.cpp once indexing completes.
  //    (Use a fresh CDB so BackgroundIndex receives the initial CDB broadcast.)
  auto BaseCDB2 =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB2(std::move(BaseCDB2), TFS);
  OverlayCDB MangledCDB2(&UnityCDB2, {}, CommandMangler::forTests());

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.BackgroundIndex = true;
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB2, TFS, SOpts);
  Server.addDocument(FooHdr, FooHdrCode, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  std::optional<llvm::Expected<std::vector<LocatedSymbol>>> LocRes;
  std::mutex ReqMu;
  std::condition_variable ReqCV;
  bool Done = false;
  Server.locateSymbolAt(FooHdr, Position{2, 6},
                        [&](llvm::Expected<std::vector<LocatedSymbol>> R) {
                          std::lock_guard<std::mutex> G(ReqMu);
                          LocRes.emplace(std::move(R));
                          Done = true;
                          ReqCV.notify_all();
                        });
  {
    std::unique_lock<std::mutex> L(ReqMu);
    ASSERT_TRUE(ReqCV.wait_for(L, std::chrono::seconds(15),
                               [&] { return Done; }));
  }
  ASSERT_TRUE(LocRes.has_value());
  ASSERT_TRUE(bool(*LocRes)) << llvm::toString(LocRes->takeError());
  ASSERT_FALSE((*LocRes)->empty());
  ASSERT_TRUE((**LocRes)[0].Definition.has_value());
  EXPECT_TRUE(
      pathEqual((**LocRes)[0].Definition->uri.file(), FooCpp));
}

TEST(UnityPCHTests, ChainedPCHPersistsNonFatalErrorsAndIndexesStdlib) {
  struct CapturingLogger : public Logger {
    std::mutex Mu;
    std::string Output;
    void log(Level L, const char *,
             const llvm::formatv_object_base &Message) override {
      std::lock_guard<std::mutex> G(Mu);
      Output += indicator(L);
      Output += ": ";
      Output += Message.str();
      Output += '\n';
    }
  } CapLogger;
  LoggingSession LogGuard(CapLogger);

  TempDir Tmp("chained-pch-stdlib-persist-test");
  std::string BuildDir = Tmp.path("build");
  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  writeFileText(CoreStdafx, "#pragma once\ninline int core_ok() { return 1; }\n");
  writeFileText(CoreImpl, "int call_core() { return core_ok(); }\n");
  // Level 2 chains onto Level 1 and triggers a non-fatal top-level error
  // (-Werror=deprecated-declarations, which fires even with SkipFunctionBodies).
  writeFileText(AppStdafx,
                "#pragma once\n#include \"core/stdafx.hpp\"\n"
                "#include <vector>\n"
                "[[deprecated]] inline int old_api_val = 1;\n"
                "inline int new_api_val = old_api_val;\n"
                "inline int app_ok() { return core_ok() + new_api_val; }\n");
  std::string AppImplCode = "int call_app() { return app_ok(); }\n";
  writeFileText(AppImpl, AppImplCode);
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityCore, UnityApp}) {
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                        "-Werror=deprecated-declarations",
                                        "-I" + Tmp.path("src"), "-c", TU}},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  // Session 1: Build and persist both Level 1 and Level 2 .pch_cache to disk
  // (Level 2 persists despite non-fatal -Werror=deprecated-declarations).
  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.PCHDbgLog = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  {
    ClangdServer Server(MangledCDB, TFS, SOpts);
    Server.addDocument(AppImpl, AppImplCode, "1", WantDiagnostics::Yes);
    ASSERT_TRUE(Server.blockUntilIdleForTest(30));
  }

  unsigned CacheFileCount = 0;
  std::vector<std::string> Level2Caches;
  for (const auto &Entry :
       std::filesystem::recursive_directory_iterator(Tmp.root())) {
    std::string P = Entry.path().string();
    if (llvm::StringRef(P).ends_with(".pch_cache")) {
      ++CacheFileCount;
      if (llvm::StringRef(P).contains("app_stdafx"))
        Level2Caches.push_back(P);
    }
  }
  EXPECT_EQ(CacheFileCount, 2u);

  // Session 2: Remove only Level 2's cache so Level 1 loads from .pch_cache
  // and Level 2 rebuilds chained onto Level 1 while BuildDynamicSymbolIndex is
  // enabled, exercising indexStdlib on a chained PCH CI.
  for (const std::string &P : Level2Caches)
    llvm::sys::fs::remove(P);

  auto BaseCDB2 =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB2(std::move(BaseCDB2), TFS);
  OverlayCDB MangledCDB2(&UnityCDB2, {}, CommandMangler::forTests());
  SOpts.BuildDynamicSymbolIndex = true;
  {
    ClangdServer Server2(MangledCDB2, TFS, SOpts);
    Server2.addDocument(AppImpl, AppImplCode, "1", WantDiagnostics::Yes);
    ASSERT_TRUE(Server2.blockUntilIdleForTest(30));
  }

  std::string Logs;
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    Logs = CapLogger.Output;
  }
  EXPECT_THAT(Logs,
              testing::Not(testing::HasSubstr(
                  "Indexing standard library failed: bad CompilerInvocation")));
  EXPECT_THAT(Logs, testing::HasSubstr("Indexing c++20 standard library"));
  EXPECT_THAT(Logs, testing::HasSubstr("Persisting PCH cache"));
  EXPECT_THAT(Logs, testing::HasSubstr("non-fatal error(s)"));
  EXPECT_THAT(Logs, testing::HasSubstr("Attaching PCH"));
}

TEST(UnityPCHTests, ShutdownDuringCDBChangeReparseDoesNotCrashOrEmitLateCallbacks) {
  TempDir Tmp("shutdown-cdb-race-test");
  std::string BuildDir = Tmp.path("build");
  std::string FndStdafx = Tmp.path("src/foundation/stdafx.hpp");
  std::string FndImpl = Tmp.path("src/foundation/fnd.cpp");
  std::string EngStdafx = Tmp.path("src/engine/stdafx.hpp");
  std::string EngImpl = Tmp.path("src/engine/eng.cpp");
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  std::string WorldHdr = Tmp.path("src/app/world.hpp");
  std::string WorldCpp = Tmp.path("src/app/world.cpp");
  std::string PlainCpp = Tmp.path("plain/widget.cpp");
  std::string UnityFnd = Tmp.path("projects/foundation_unity.cpp");
  std::string UnityEng = Tmp.path("projects/engine_unity.cpp");
  std::string UnityApp = Tmp.path("projects/app_unity.cpp");

  writeFileText(FndStdafx, "#pragma once\ninline int fnd_fn() { return 1; }\n");
  writeFileText(FndImpl, "int use_fnd() { return fnd_fn(); }\n");
  writeFileText(EngStdafx,
                "#pragma once\n#include \"foundation/stdafx.hpp\"\n"
                "inline int eng_fn() { return fnd_fn() + 1; }\n");
  writeFileText(EngImpl, "int use_eng() { return eng_fn(); }\n");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"engine/stdafx.hpp\"\n"
                "#include \"app/world.hpp\"\n"
                "inline int app_fn() { return eng_fn() + 1; }\n");
  std::string WorldHdrCode =
      "#pragma once\nstruct WorldVal { int get() const { return eng_fn(); } };\n";
  std::string WorldCppCode =
      "int call_world() {\n"
      "#ifdef AURORA_EXPECT_DIAG\n"
      "  static int probe = undefined_symbol;\n"
      "#endif\n"
      "  return WorldVal{}.get();\n"
      "}\n";
  std::string PlainCode =
      "int plain_fn() {\n"
      "#ifdef AURORA_EXPECT_DIAG\n"
      "  return undefined_plain;\n"
      "#else\n"
      "  return 42;\n"
      "#endif\n"
      "}\n";
  writeFileText(WorldHdr, WorldHdrCode);
  writeFileText(WorldCpp, WorldCppCode);
  writeFileText(PlainCpp, PlainCode);
  writeFileText(UnityFnd,
                "#include \"foundation/stdafx.hpp\"\n#include \"foundation/fnd.cpp\"\n");
  writeFileText(UnityEng,
                "#include \"engine/stdafx.hpp\"\n#include \"engine/eng.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/world.cpp\"\n");

  std::string CDBFile = Tmp.path("build/compile_commands.json");
  auto WriteCDB = [&](bool WithDefine) {
    llvm::json::Array DB;
    for (const std::string &TU : {UnityFnd, UnityEng, UnityApp, PlainCpp}) {
      llvm::json::Array Args{"clang++", "-std=c++20", "-I" + Tmp.path("src")};
      if (WithDefine)
        Args.push_back("-DAURORA_EXPECT_DIAG");
      Args.push_back("-c");
      Args.push_back(TU);
      DB.push_back(llvm::json::Object{
          {"directory", BuildDir},
          {"arguments", std::move(Args)},
          {"file", TU},
      });
    }
    writeFileText(CDBFile,
                  llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());
  };

  struct RaceCallbacks : public ClangdServer::Callbacks {
    std::atomic<bool> DestroyFinished{false};
    std::atomic<int> LatePostDestroyCallbacks{0};
    std::atomic<int> WorldDiagsCount{0};

    void recordPostDestroy() {
      if (DestroyFinished.load(std::memory_order_acquire))
        ++LatePostDestroyCallbacks;
    }
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag>) override {
      recordPostDestroy();
      if (llvm::sys::path::filename(File) == "world.cpp")
        ++WorldDiagsCount;
    }
    void onBackgroundIndexProgress(const BackgroundQueue::Stats &) override {
      recordPostDestroy();
    }
    void onFileUpdated(PathRef, const TUStatus &) override {
      recordPostDestroy();
    }
    void onSemanticsMaybeChanged(PathRef) override { recordPostDestroy(); }
    void onInactiveRegionsReady(PathRef, std::vector<Range>) override {
      recordPostDestroy();
    }
  };

  RealThreadsafeFS TFS;
  for (int Iter = 0; Iter < 4; ++Iter) {
    WriteCDB(/*WithDefine=*/false);
    DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
    CDBOpts.CompileCommandsDir = BuildDir;
    CDBOpts.ClangdCacheDir = "clangd_test";
    auto BaseCDB =
        std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
    UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
    OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

    RaceCallbacks Callbacks;
    ClangdServer::Options SOpts = ClangdServer::optsForTest();
    SOpts.EnablePCH = true;
    SOpts.StorePCHInMemory = true;
    SOpts.PCHAlwaysWait = true;
    SOpts.BuildDynamicSymbolIndex = true;
    SOpts.BackgroundIndex = true;
    SOpts.WorkspaceRoot = Tmp.root();
    SOpts.ClangdCacheDir = "clangd_test";
    SOpts.PCHMaxConcurrency = 2;

    auto Server =
        std::make_unique<ClangdServer>(MangledCDB, TFS, SOpts, &Callbacks);
    Server->addDocument(WorldHdr, WorldHdrCode, "1", WantDiagnostics::Yes);
    Server->addDocument(WorldCpp, WorldCppCode, "1", WantDiagnostics::Yes);
    Server->addDocument(PlainCpp, PlainCode, "1", WantDiagnostics::Yes);
    ASSERT_TRUE(Server->blockUntilIdleForTest(30));

    // Toggle compile_commands.json and tear down immediately while CDB
    // re-announce, PCH rebuild waves, IndexTasks, and ReparseAfterPCH are in
    // flight.
    WriteCDB(/*WithDefine=*/true);
    DidChangeWatchedFilesParams CDBEvt;
    CDBEvt.changes.push_back(
        {URIForFile::canonicalize(CDBFile, CDBFile), FileChangeType::Changed});
    int PrevWorldDiags = Callbacks.WorldDiagsCount.load();
    Server->onFileEvent(CDBEvt);
    for (int Wait = 0;
         Wait < 100 && Callbacks.WorldDiagsCount.load() == PrevWorldDiags;
         ++Wait) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    WriteCDB(/*WithDefine=*/false);
    Server->onFileEvent(CDBEvt);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Server.reset();
    Callbacks.DestroyFinished.store(true, std::memory_order_release);

    EXPECT_EQ(Callbacks.LatePostDestroyCallbacks.load(), 0)
        << "Iteration " << Iter;
  }

  // Also verify full ClangdLSPServer shutdown (exact VS agent scenario):
  // once `exit` ends Transport::loop(), ZERO outgoing notifications/calls
  // (especially workspace/semanticTokens/refresh) may be sent during
  // ~ClangdLSPServer().
  for (int Iter = 0; Iter < 3; ++Iter) {
    WriteCDB(/*WithDefine=*/false);
    struct ScriptedTransport : public Transport {
      std::function<llvm::Error(MessageHandler &)> RunFn;
      std::atomic<bool> LoopExited{false};
      std::atomic<int> PostExitOutgoing{0};
      std::atomic<int> WorldDiags{0};
      std::atomic<bool> ShutdownReplied{false};

      void notify(llvm::StringRef Method, llvm::json::Value) override {
        if (LoopExited.load(std::memory_order_acquire))
          ++PostExitOutgoing;
        if (Method == "textDocument/publishDiagnostics")
          ++WorldDiags;
      }
      void call(llvm::StringRef, llvm::json::Value,
                llvm::json::Value) override {
        if (LoopExited.load(std::memory_order_acquire))
          ++PostExitOutgoing;
      }
      void reply(llvm::json::Value ID,
                 llvm::Expected<llvm::json::Value> Result) override {
        if (!Result)
          llvm::consumeError(Result.takeError());
        if (LoopExited.load(std::memory_order_acquire))
          ++PostExitOutgoing;
        if (ID.getAsInteger() == 9)
          ShutdownReplied.store(true, std::memory_order_release);
      }
      llvm::Error loop(MessageHandler &H) override { return RunFn(H); }
    } Transp;

    ClangdLSPServer::Options LspOpts;
    LspOpts.UseDirBasedCDB = true;
    LspOpts.UnityPCH = true;
    LspOpts.EnablePCH = true;
    LspOpts.StorePCHInMemory = true;
    LspOpts.PCHAlwaysWait = true;
    LspOpts.BuildDynamicSymbolIndex = true;
    LspOpts.BackgroundIndex = true;
    LspOpts.ClangdCacheDir = "clangd_test";
    LspOpts.PCHMaxConcurrency = 2;

    Transp.RunFn = [&](Transport::MessageHandler &H) -> llvm::Error {
      H.onCall(
          "initialize",
          llvm::json::Object{
              {"processId", 1},
              {"rootUri", URI::createFile(Tmp.root()).toString()},
              {"initializationOptions",
               llvm::json::Object{{"compilationDatabasePath", BuildDir},
                                  {"clangdFileStatus", true}}},
              {"capabilities",
               llvm::json::Object{
                   {"workspace",
                    llvm::json::Object{
                        {"semanticTokens",
                         llvm::json::Object{{"refreshSupport", true}}}}},
                   {"window", llvm::json::Object{{"workDoneProgress", true}}}}},
          },
          0);
      H.onNotify("initialized", llvm::json::Object{});
      auto OpenDoc = [&](PathRef P, llvm::StringRef Text) {
        H.onNotify("textDocument/didOpen",
                   llvm::json::Object{
                       {"textDocument",
                        llvm::json::Object{
                            {"uri", URI::createFile(P).toString()},
                            {"languageId", "cpp"},
                            {"version", 1},
                            {"text", Text}}}});
      };
      OpenDoc(WorldHdr, WorldHdrCode);
      OpenDoc(WorldCpp, WorldCppCode);
      OpenDoc(PlainCpp, PlainCode);
      H.onCall("sync", llvm::json::Object{}, 1);

      WriteCDB(/*WithDefine=*/true);
      H.onNotify("workspace/didChangeWatchedFiles",
                 llvm::json::Object{
                     {"changes",
                      llvm::json::Array{llvm::json::Object{
                          {"uri", URI::createFile(CDBFile).toString()},
                          {"type", 2}}}}});
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      H.onCall("shutdown", llvm::json::Value(nullptr), 9);
      H.onNotify("exit", llvm::json::Value(nullptr));
      return llvm::Error::success();
    };

    {
      auto LSP = std::make_unique<ClangdLSPServer>(Transp, TFS, LspOpts);
      EXPECT_TRUE(LSP->run());
      Transp.LoopExited.store(true, std::memory_order_release);
      LSP.reset();
    }
    EXPECT_TRUE(Transp.ShutdownReplied.load());
    EXPECT_EQ(Transp.PostExitOutgoing.load(), 0) << "LSP iteration " << Iter;
  }
}

TEST(UnityPCHTests, DynamicPCHDoesNotLoopOnPostTargetHeaderEdit) {
  struct CapturingLogger : public Logger {
    std::mutex Mu;
    std::string Output;
    void log(Level L, const char *,
             const llvm::formatv_object_base &Message) override {
      std::lock_guard<std::mutex> G(Mu);
      Output += indicator(L);
      Output += ": ";
      Output += Message.str();
      Output += '\n';
    }
  } CapLogger;
  LoggingSession LogGuard(CapLogger);

  TempDir Tmp("dynpch-no-loop-test");
  std::string BuildDir = Tmp.path("build");
  std::string L1Stdafx = Tmp.path("src/l1/stdafx.hpp");
  std::string L1Impl = Tmp.path("src/l1/impl.cpp");
  std::string L2Before = Tmp.path("src/l2/before.hpp");
  std::string L2Target = Tmp.path("src/l2/target.hpp");
  std::string L2After = Tmp.path("src/l2/after.hpp");
  std::string L2Stdafx = Tmp.path("src/l2/stdafx.hpp");
  std::string L2Impl = Tmp.path("src/l2/impl.cpp");
  std::string UnityL1 = Tmp.path("src/unity_l1.cpp");
  std::string UnityL2 = Tmp.path("src/unity_l2.cpp");

  writeFileText(L1Stdafx, "#pragma once\ninline int l1_fn() { return 10; }\n");
  writeFileText(L1Impl, "int call_l1() { return l1_fn(); }\n");
  std::string BeforeV1 = "#pragma once\ninline int before_fn() { return 12; }\n";
  std::string TargetCode =
      "#pragma once\nstruct TargetObj { int v = l1_fn() + before_fn(); };\n";
  std::string AfterV1 = "#pragma once\ninline int after_fn() { return 123; }\n";
  writeFileText(L2Before, BeforeV1);
  writeFileText(L2Target, TargetCode);
  writeFileText(L2After, AfterV1);
  writeFileText(L2Stdafx,
                "#pragma once\n#include \"l1/stdafx.hpp\"\n"
                "#include \"l2/before.hpp\"\n"
                "#include \"l2/target.hpp\"\n"
                "#include \"l2/after.hpp\"\n");
  writeFileText(L2Impl, "int call_l2() { return TargetObj{}.v + after_fn(); }\n");
  writeFileText(UnityL1,
                "#include \"l1/stdafx.hpp\"\n#include \"l1/impl.cpp\"\n");
  writeFileText(UnityL2,
                "#include \"l2/stdafx.hpp\"\n#include \"l2/impl.cpp\"\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityL1, UnityL2}) {
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                        "-I" + Tmp.path("src"), "-c", TU}},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  struct DiagCapture : public ClangdServer::Callbacks {
    std::mutex Mu;
    llvm::StringMap<std::vector<Diag>> DiagsByFile;
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag> Diagnostics) override {
      std::lock_guard<std::mutex> G(Mu);
      DiagsByFile[File].assign(Diagnostics.begin(), Diagnostics.end());
    }
  } Capture;

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.PCHDbgLog = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB, TFS, SOpts, &Capture);
  Server.addDocument(L2Target, TargetCode, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  // Case A: Mutate after.hpp on disk by 1 byte WITHOUT notifying clangd.
  // Because target.hpp's dynamic PCH stops before target.hpp, after.hpp must
  // NOT be in target.hpp's WorkspaceIncludeSizes and must NOT trigger any
  // mismatch or rebuild loop.
  writeFileText(L2After, "#pragma once\ninline int after_fn() { return 12; }\n");
  std::string TargetCodeV2 =
      "#pragma once\nstruct TargetObj { int v = l1_fn() + before_fn() + 1; };\n";
  Server.addDocument(L2Target, TargetCodeV2, "2", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  auto GetSemTokens = [&](PathRef File) {
    std::optional<llvm::Expected<std::vector<HighlightingToken>>> Out;
    Server.semanticHighlights(
        File, [&](llvm::Expected<std::vector<HighlightingToken>> R) {
          Out.emplace(std::move(R));
        });
    EXPECT_TRUE(Server.blockUntilIdleForTest(30));
    return Out;
  };
  auto TokensA = GetSemTokens(L2Target);
  ASSERT_TRUE(TokensA && bool(*TokensA));
  EXPECT_FALSE((*TokensA)->empty());

  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    EXPECT_THAT(CapLogger.Output,
                testing::Not(testing::HasSubstr("skipping stale PCH")));
  }

  // Case B: Mutate before.hpp (which IS part of target.hpp's dynamic PCH) on
  // disk by 1 byte before invalidation arrives, then edit target.hpp to force
  // an AST build (bypassing IdleASTs). addPCH must reject once, invalidate &
  // rebuild target.hpp's dynamic PCH in one wave, keep disk cache clean (never
  // log dirty/overlay VFS when UseDirtyHeaders=false), and stop mismatching on
  // subsequent requests.
  writeFileText(L2Before,
                "#pragma once\ninline int before_fn() { return 9; }\n");
  std::string TargetCodeV3 =
      "#pragma once\nstruct TargetObj { int v = l1_fn() + before_fn() + 2; };\n";
  Server.addDocument(L2Target, TargetCodeV3, "3", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  auto TokensB1 = GetSemTokens(L2Target);
  ASSERT_TRUE(TokensB1 && bool(*TokensB1));
  EXPECT_FALSE((*TokensB1)->empty());
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  size_t MismatchCountAfterFirst = 0;
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    size_t Pos = 0;
    while ((Pos = CapLogger.Output.find("skipping stale PCH", Pos)) !=
           std::string::npos) {
      ++MismatchCountAfterFirst;
      Pos += 1;
    }
    EXPECT_EQ(MismatchCountAfterFirst, 1u);
    EXPECT_THAT(CapLogger.Output,
                testing::Not(testing::HasSubstr("dirty/overlay VFS")));
  }

  std::string TargetCodeV4 =
      "#pragma once\nstruct TargetObj { int v = l1_fn() + before_fn() + 3; };\n";
  Server.addDocument(L2Target, TargetCodeV4, "4", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  auto TokensB2 = GetSemTokens(L2Target);
  ASSERT_TRUE(TokensB2 && bool(*TokensB2));
  EXPECT_FALSE((*TokensB2)->empty());
  {
    std::lock_guard<std::mutex> G(CapLogger.Mu);
    size_t MismatchCountAfterSecond = 0;
    size_t Pos = 0;
    while ((Pos = CapLogger.Output.find("skipping stale PCH", Pos)) !=
           std::string::npos) {
      ++MismatchCountAfterSecond;
      Pos += 1;
    }
    EXPECT_EQ(MismatchCountAfterSecond, 1u);
  }
}

TEST(UnityPCHTests, Layer2HeaderEditsAndSaveKeepDynamicPCHWorking) {
  TempDir Tmp("l2-header-edits-save-test");
  std::string BuildDir = Tmp.path("build");
  std::string L1Stdafx = Tmp.path("src/l1/stdafx.hpp");
  std::string L1Impl = Tmp.path("src/l1/impl.cpp");
  std::string L2Before = Tmp.path("src/l2/before.hpp");
  std::string L2Edited = Tmp.path("src/l2/edited.hpp");
  std::string L2Stdafx = Tmp.path("src/l2/stdafx.hpp");
  std::string L2Impl = Tmp.path("src/l2/impl.cpp");
  std::string L3Stdafx = Tmp.path("src/l3/stdafx.hpp");
  std::string L3App = Tmp.path("src/l3/app.cpp");
  std::string UnityL1 = Tmp.path("src/unity_l1.cpp");
  std::string UnityL2 = Tmp.path("src/unity_l2.cpp");
  std::string UnityL3 = Tmp.path("src/unity_l3.cpp");

  writeFileText(L1Stdafx, "#pragma once\ninline int l1_val() { return 7; }\n");
  writeFileText(L1Impl, "int call_l1() { return l1_val(); }\n");
  writeFileText(L2Before, "#pragma once\nstruct L2Base { int b = l1_val(); };\n");
  std::string EditedV1 =
      "#pragma once\n"
      "struct EditedCls {\n"
      "  L2Base base;\n"
      "  int firstMethod() const { return base.b; }\n"
      "};\n";
  writeFileText(L2Edited, EditedV1);
  writeFileText(L2Stdafx,
                "#pragma once\n#include \"l1/stdafx.hpp\"\n"
                "#include \"l2/before.hpp\"\n#include \"l2/edited.hpp\"\n");
  writeFileText(L2Impl, "int call_l2() { return EditedCls{}.firstMethod(); }\n");
  writeFileText(L3Stdafx, "#pragma once\n#include \"l2/stdafx.hpp\"\n");
  writeFileText(L3App, "int call_l3() { return EditedCls{}.firstMethod(); }\n");
  writeFileText(UnityL1,
                "#include \"l1/stdafx.hpp\"\n#include \"l1/impl.cpp\"\n");
  writeFileText(UnityL2,
                "#include \"l2/stdafx.hpp\"\n#include \"l2/impl.cpp\"\n");
  writeFileText(UnityL3,
                "#include \"l3/stdafx.hpp\"\n#include \"l3/app.cpp\"\n");

  llvm::json::Array DB;
  for (const std::string &TU : {UnityL1, UnityL2, UnityL3}) {
    DB.push_back(llvm::json::Object{
        {"directory", BuildDir},
        {"arguments", llvm::json::Array{"clang++", "-std=c++20",
                                        "-I" + Tmp.path("src"), "-c", TU}},
        {"file", TU},
    });
  }
  writeFileText(Tmp.path("build/compile_commands.json"),
                llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  struct DiagCapture : public ClangdServer::Callbacks {
    std::mutex Mu;
    llvm::StringMap<std::vector<Diag>> DiagsByFile;
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag> Diagnostics) override {
      std::lock_guard<std::mutex> G(Mu);
      DiagsByFile[File].assign(Diagnostics.begin(), Diagnostics.end());
    }
  } Capture;

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.UseDirtyHeaders = false;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB, TFS, SOpts, &Capture);
  Server.addDocument(L2Edited, EditedV1, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  auto VerifyHeaderHealthy = [&](Position HoverPos, llvm::StringRef Stage) {
    {
      std::lock_guard<std::mutex> G(Capture.Mu);
      auto It = Capture.DiagsByFile.find(L2Edited);
      ASSERT_NE(It, Capture.DiagsByFile.end()) << Stage;
      for (const auto &D : It->second)
        EXPECT_NE(D.Severity, DiagnosticsEngine::Error)
            << Stage << ": " << D.Message;
    }

    std::optional<llvm::Expected<std::vector<HighlightingToken>>> Tokens;
    Server.semanticHighlights(
        L2Edited, [&](llvm::Expected<std::vector<HighlightingToken>> R) {
          Tokens.emplace(std::move(R));
        });
    std::optional<llvm::Expected<std::optional<HoverInfo>>> Hover;
    Server.findHover(
        L2Edited, HoverPos,
        [&](llvm::Expected<std::optional<HoverInfo>> R) {
          Hover.emplace(std::move(R));
        });
    std::optional<llvm::Expected<std::vector<LocatedSymbol>>> Defs;
    Server.locateSymbolAt(
        L2Edited, HoverPos,
        [&](llvm::Expected<std::vector<LocatedSymbol>> R) {
          Defs.emplace(std::move(R));
        });
    ASSERT_TRUE(Server.blockUntilIdleForTest(30)) << Stage;

    ASSERT_TRUE(Tokens && bool(*Tokens)) << Stage;
    EXPECT_GT((*Tokens)->size(), 2u) << Stage;
    ASSERT_TRUE(Hover && bool(*Hover)) << Stage;
    EXPECT_TRUE((*Hover)->has_value()) << Stage;
    ASSERT_TRUE(Defs && bool(*Defs)) << Stage;
    EXPECT_FALSE((*Defs)->empty()) << Stage;
  };

  // Initial check on L2Base at line 2, col 3 (`L2Base`).
  VerifyHeaderHealthy(Position{2, 3}, "initial open");

  // Edit 1 & Edit 2 without saving yet (adding two new methods).
  std::string EditedV2 =
      "#pragma once\n"
      "struct EditedCls {\n"
      "  L2Base base;\n"
      "  int firstMethod() const { return base.b; }\n"
      "  int secondMethod() const { return l1_val(); }\n"
      "};\n";
  Server.addDocument(L2Edited, EditedV2, "2", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  std::string EditedV3 =
      "#pragma once\n"
      "struct EditedCls {\n"
      "  L2Base base;\n"
      "  int firstMethod() const { return base.b; }\n"
      "  int secondMethod() const { return l1_val(); }\n"
      "  int thirdMethod() const { return firstMethod() + secondMethod(); }\n"
      "};\n";
  Server.addDocument(L2Edited, EditedV3, "3", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));
  VerifyHeaderHealthy(Position{2, 3}, "after 2nd edit");

  // Simulate didSave: rebuilds L2/L3 static PCHs; must NOT brick L2Edited's
  // dynamic PCH.
  writeFileText(L2Edited, EditedV3);
  UnityCDB.notifyFilesChanged(std::vector<std::string>{L2Edited},
                              /*RevalidateCDB=*/false);
  EXPECT_TRUE(Server.checkChangedFile(L2Edited));
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));
  VerifyHeaderHealthy(Position{2, 3}, "after didSave");

  // Edit 4 after save without :e (didClose/didOpen) must remain healthy.
  std::string EditedV4 =
      "#pragma once\n"
      "struct EditedCls {\n"
      "  L2Base base;\n"
      "  int firstMethod() const { return base.b; }\n"
      "  int secondMethod() const { return l1_val(); }\n"
      "  int thirdMethod() const { return firstMethod() + secondMethod(); }\n"
      "  int fourthMethod() const { return thirdMethod() + 1; }\n"
      "};\n";
  Server.addDocument(L2Edited, EditedV4, "4", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));
  VerifyHeaderHealthy(Position{2, 3}, "after edit post-save");
}

TEST(UnityPCHTests, BranchSwitchBurstFileEventsCoalesceAndHandleDeletedHeader) {
  TempDir Tmp("branch-switch-burst-test");
  std::string BuildDir = Tmp.path("build");
  std::string CoreVec3 = Tmp.path("src/core/vec3.hpp");
  std::string CoreOptOld = Tmp.path("src/core/optional_old.hpp");
  std::string CoreStdafx = Tmp.path("src/core/stdafx.hpp");
  std::string CoreImpl = Tmp.path("src/core/impl.cpp");
  std::string AppWorld = Tmp.path("src/app/world.hpp");
  std::string AppImpl = Tmp.path("src/app/impl.cpp");
  std::string UnityCore = Tmp.path("src/unity_core.cpp");
  std::string UnityApp = Tmp.path("src/unity_app.cpp");

  writeFileText(CoreVec3, "#pragma once\nstruct Vec3 { int x = 1; };\n");
  writeFileText(CoreOptOld, "#pragma once\ninline int old_only() { return 5; }\n");
  writeFileText(CoreStdafx,
                "#pragma once\n#include \"core/vec3.hpp\"\n"
                "#include \"core/optional_old.hpp\"\n");
  writeFileText(CoreImpl, "int call_core() { return Vec3{}.x; }\n");
  std::string WorldV1 =
      "#pragma once\nstruct World { Vec3 v; int f() const { return v.x; } };\n";
  std::string AppV1 = "int call_app() { return World{}.f(); }\n";
  writeFileText(AppWorld, WorldV1);
  writeFileText(AppImpl, AppV1);
  writeFileText(UnityCore,
                "#include \"core/stdafx.hpp\"\n#include \"core/impl.cpp\"\n");
  writeFileText(UnityApp,
                "#include \"app/stdafx.hpp\"\n#include \"app/impl.cpp\"\n");
  // app/stdafx.hpp added cleanly:
  std::string AppStdafx = Tmp.path("src/app/stdafx.hpp");
  writeFileText(AppStdafx,
                "#pragma once\n#include \"core/stdafx.hpp\"\n"
                "#include \"app/world.hpp\"\n");

  std::string CDBFile = Tmp.path("build/compile_commands.json");
  auto WriteCDB = [&](bool BranchV2) {
    llvm::json::Array DB;
    for (const std::string &TU : {UnityCore, UnityApp}) {
      llvm::json::Array Args{"clang++", "-std=c++20", "-I" + Tmp.path("src")};
      if (BranchV2)
        Args.push_back("-DBRANCH_V2=1");
      Args.push_back("-c");
      Args.push_back(TU);
      DB.push_back(llvm::json::Object{
          {"directory", BuildDir},
          {"arguments", std::move(Args)},
          {"file", TU},
      });
    }
    writeFileText(CDBFile,
                  llvm::formatv("{0:2}", llvm::json::Value(std::move(DB))).str());
  };
  WriteCDB(/*BranchV2=*/false);

  RealThreadsafeFS TFS;
  DirectoryBasedGlobalCompilationDatabase::Options CDBOpts(TFS);
  CDBOpts.CompileCommandsDir = BuildDir;
  CDBOpts.ClangdCacheDir = "clangd_test";
  auto BaseCDB =
      std::make_unique<DirectoryBasedGlobalCompilationDatabase>(CDBOpts);
  UnityProjectCDB UnityCDB(std::move(BaseCDB), TFS);
  OverlayCDB MangledCDB(&UnityCDB, {}, CommandMangler::forTests());

  struct DiagCapture : public ClangdServer::Callbacks {
    std::mutex Mu;
    llvm::StringMap<std::vector<Diag>> DiagsByFile;
    void onDiagnosticsReady(PathRef File, llvm::StringRef,
                            llvm::ArrayRef<Diag> Diagnostics) override {
      std::lock_guard<std::mutex> G(Mu);
      DiagsByFile[File].assign(Diagnostics.begin(), Diagnostics.end());
    }
  } Capture;

  ClangdServer::Options SOpts = ClangdServer::optsForTest();
  SOpts.EnablePCH = true;
  SOpts.StorePCHInMemory = true;
  SOpts.PCHAlwaysWait = true;
  SOpts.WorkspaceRoot = Tmp.root();
  SOpts.ClangdCacheDir = "clangd_test";
  SOpts.PCHMaxConcurrency = 2;

  ClangdServer Server(MangledCDB, TFS, SOpts, &Capture);
  Server.addDocument(AppWorld, WorldV1, "1", WantDiagnostics::Yes);
  Server.addDocument(AppImpl, AppV1, "1", WantDiagnostics::Yes);
  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  // Simulate instant git branch switch: rewrite stdafx + vec3 + CDB, delete
  // optional_old.hpp, and deliver all changes in one burst.
  writeFileText(CoreVec3,
                "#pragma once\nstruct Vec3 { int x = 1; int z = 2; };\n");
  writeFileText(CoreStdafx,
                "#pragma once\n#include \"core/vec3.hpp\"\n"
                "inline int branch_v2() { return 7; }\n");
  llvm::sys::fs::remove(CoreOptOld);
  WriteCDB(/*BranchV2=*/true);

  std::string WorldV2 =
      "#pragma once\n"
      "struct World { Vec3 v; int f() const { return v.x + v.z + branch_v2() + BRANCH_V2; } };\n";
  writeFileText(AppWorld, WorldV2);

  std::vector<std::string> BurstFiles = {CoreVec3, CoreOptOld, CoreStdafx,
                                         CoreStdafx, CDBFile};
  UnityCDB.notifyFilesChanged(BurstFiles, /*RevalidateCDB=*/false);
  DidChangeWatchedFilesParams Evt;
  Evt.changes.push_back(
      {URIForFile::canonicalize(CoreVec3, CoreVec3), FileChangeType::Changed});
  Evt.changes.push_back(
      {URIForFile::canonicalize(CoreOptOld, CoreOptOld), FileChangeType::Deleted});
  Evt.changes.push_back(
      {URIForFile::canonicalize(CoreStdafx, CoreStdafx), FileChangeType::Changed});
  Evt.changes.push_back(
      {URIForFile::canonicalize(CoreStdafx, CoreStdafx), FileChangeType::Changed});
  Evt.changes.push_back(
      {URIForFile::canonicalize(CDBFile, CDBFile), FileChangeType::Changed});
  Server.onFileEvent(Evt);
  Server.addDocument(AppWorld, WorldV2, "2", WantDiagnostics::Yes, false,
                     /*AfterChange=*/true);

  ASSERT_TRUE(Server.blockUntilIdleForTest(30));

  std::lock_guard<std::mutex> G(Capture.Mu);
  for (const auto &F : {AppWorld, AppImpl}) {
    auto It = Capture.DiagsByFile.find(F);
    ASSERT_NE(It, Capture.DiagsByFile.end()) << "Missing diags for " << F;
    for (const auto &D : It->second)
      EXPECT_NE(D.Severity, DiagnosticsEngine::Error) << F << ": " << D.Message;
  }
}

} // namespace
} // namespace clangd
} // namespace clang
