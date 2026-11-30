# Customized `clangd` for Unity-Build & Hierarchical-PCH C++ Codebases (`nov2026`) — Agent Project Guide

> **Audience:** LLM coding agents working on downstream tooling (e.g., a Microsoft Visual Studio 2022/2026 VSIX extension for `.vcxproj`/`.sln` projects) or extending this `clangd` fork.

---

## 1. Project Purpose & Background

Large legacy C++ codebases often break standard `clangd` because:
1. **Non-self-contained headers and `.cpp` files:** Individual `.hpp`/`.cpp` files omit `#include` directives for their dependencies and rely on a layer-wide umbrella header (typically `stdafx.h` / `stdafx.hpp`).
2. **Unity / jumbo builds (`auto_generated.cpp`):** Individual `.cpp` files are *excluded from direct compilation* (`ExcludedFromBuild="true"` in MSBuild / `.vcxproj`, or aggregated into CMake/custom unity files) and instead compiled inside aggregator translation units (`unity_*.cpp`) that `#include "stdafx.hpp"` (or receive it via `/Yu`/`/FI`/`-include`) followed by `#include "file1.cpp"`, `#include "file2.cpp"`, etc., often stored outside `src/`.
3. **Hierarchical PCH chains:** Multiple architectural layers each have their own umbrella header (`L1/stdafx.hpp` <- `L2/stdafx.hpp` <- `L3/stdafx.hpp`), where higher layers `#include` lower layers' `stdafx.hpp`.
4. **Header editing isolation:** Editing a header `world.hpp` included midway through `L2/stdafx.hpp` requires declarations *before* `world.hpp` (plus `L1/stdafx.hpp`) to be visible via PCH, while *skipping* `world.hpp` itself and everything *after* `world.hpp` so definitions in `world.hpp` do not collide with the live editor buffer.

### Branch History (`jul2025` vs `nov2026`)
- **`jul2025` (legacy):** Based on older LLVM (`58c3affdaa732fd6f8c7e6640396e7c6366bac9d`). Required external `prepare_cc/` to rewrite `compile_commands.json` with `"pch"`/`"depends_on"`/`"include"` metadata and fake `.__ghost__.cpp` entries.
- **`nov2026` (current, active development):** Based on **`llvmorg-23.1.6`**. Eliminates `compile_commands.json` preprocessing (`prepare_cc` is obsolete). Unity discovery, PCH chaining, dynamic header PCH synthesis, build-system `-include-pch` stripping, CMake `cmake_pch.*` unwrapping, config validation, SIMD fuzzy workspace symbol search, and multi-invocation refactoring tweaks all live inside `clangd` itself.
- **Hard architectural constraint on `nov2026`:** Zero modifications to LLVM/Clang's `clang/lib/Tooling/*CompilationDatabase*` or `clang/include/clang/Tooling/*CompilationDatabase*`. All custom CDB logic stays inside `clang-tools-extra/clangd/`.

---

## 2. Repository & Workspace Map

### Outer Workspace (`/home/theorlangur/myapps/cpp/cpp_indexer`)
| Path | Purpose | Status |
| :--- | :--- | :--- |
| `llvm-project/` | Main LLVM 23.1.6 fork (`nov2026` branch) containing modified `clangd` | **Active** |
| `AGENT_PROJECT_GUIDE.md` | This agent reference (also committed at root of `llvm-project/`) | Active |
| `example_project/` | Sample 3-layer C++20 unity-build CMake codebase (`foundation` -> `engine` -> `app`) for testing | Active |
| `vs_to_cc/` | Legacy Windows CLI tool converting MSVC `CL.command.*.tlog` files into `compile_commands.json` | Reference for `.tlog` format |
| `prepare_cc/` | Legacy `compile_commands.json` pre-processor from `jul2025` | **Obsolete** under `nov2026` |
| `PROJECT.md`, `PROJECT_ANALYSIS.md`, `SUGGESTIONS.md` | Historical design analysis & migration notes (`jul2025` -> `nov2026`) | Historical context |

### Key Files in `llvm-project/clang-tools-extra/clangd/`
| File(s) | Responsibility |
| :--- | :--- |
| [UnityProjectCDB.h](clang-tools-extra/clangd/UnityProjectCDB.h), [UnityProjectCDB.cpp](clang-tools-extra/clangd/UnityProjectCDB.cpp) | Auto-discovers unity TUs, hierarchical `stdafx` chains, per-file commands, dynamic `PCHSpec`s, directory fallbacks, build-system PCH flag handling, and `unity_pch.json` validation |
| [PCHManager.h](clang-tools-extra/clangd/PCHManager.h), [PCHManager.cpp](clang-tools-extra/clangd/PCHManager.cpp), [PCHManagerQueue.cpp](clang-tools-extra/clangd/PCHManagerQueue.cpp) | Topological static `.pch_cache` manager + in-memory chained dynamic header PCHs + `PPSkipIncludes` prefix truncation + immediate save/watcher invalidation & size-mismatch guard |
| [GlobalCompilationDatabase.h](clang-tools-extra/clangd/GlobalCompilationDatabase.h), [GlobalCompilationDatabase.cpp](clang-tools-extra/clangd/GlobalCompilationDatabase.cpp) | Base `PCHSpec` struct, `OnPCHAnnounce` event, `replayPCHAnnounce()`, `OverlayCDB::getPCHSpec()` |
| [CompileCommands.cpp](clang-tools-extra/clangd/CompileCommands.cpp) | `stripBuildSystemPCHFlags()` inside `CommandMangler` for both unity and non-unity projects |
| [ClangdServer.h](clang-tools-extra/clangd/ClangdServer.h), [ClangdServer.cpp](clang-tools-extra/clangd/ClangdServer.cpp) | Wires `PCHManager`, `WorkScheduler::reparseAfterPCH()`, `checkChangedFile()`, `WorkspaceSymbolCache`, `UseDirtyHeaders` guard |
| [TUScheduler.h](clang-tools-extra/clangd/TUScheduler.h), [TUScheduler.cpp](clang-tools-extra/clangd/TUScheduler.cpp) | Thread-safe `FilesMu`, `ASTWorker::reparseAfterPCH()`, `PCHManager::tryFindPCH()` integration |
| [ClangdLSPServer.cpp](clang-tools-extra/clangd/ClangdLSPServer.cpp) | Constructs `UnityProjectCDB`, `onDocumentDidSave`, `onFileEvent`, progress/fileStatus notifications, multi-param tweaks |
| [ParsedAST.cpp](clang-tools-extra/clangd/ParsedAST.cpp), [Preamble.cpp](clang-tools-extra/clangd/Preamble.cpp), [CodeComplete.cpp](clang-tools-extra/clangd/CodeComplete.cpp), [index/Background.cpp](clang-tools-extra/clangd/index/Background.cpp) | Consumes `PCHManager::PCHAccess` during AST build, completion, signature help, and background indexing (checking `addPCH()` return value) |
| [FindSymbols.h](clang-tools-extra/clangd/FindSymbols.h), [FindSymbols.cpp](clang-tools-extra/clangd/FindSymbols.cpp), `fuzzy_sw/*` | `--workspace-symbol-fuzzy-sw` portable C++17 Smith-Waterman + AVX2/SSE4.1 SIMD matcher (`fuzzy_sw_par.cpp`) and `WorkspaceSymbolCache` |
| `refactor/tweaks/{CreateOutline,OverrideVirtualMulti,ChangeSignature,AddRemoveMethodConst}.cpp` | Multi-invocation LSP code-action tweaks using `TweakArgs::param` |
| [tool/ClangdMain.cpp](clang-tools-extra/clangd/tool/ClangdMain.cpp) | Custom CLI flags (`--unity-pch*`, `--pch*`, `--cache-dir`, `--workspace-symbol-*`) |
| [unittests/UnityPCHTests.cpp](clang-tools-extra/clangd/unittests/UnityPCHTests.cpp) | Unit test suite (`UnityPCHTests.*`, `FuzzySWTests.*`) covering discovery, persistence, `-include-pch`, lower-layer edits, and config validation |
| [README_UNITY_PCH.md](clang-tools-extra/clangd/README_UNITY_PCH.md) | Concise CLI & user quickstart |

---

## 3. Core Subsystems & Exact Runtime Behavior

### 3.1 `UnityProjectCDB` (Zero-Preprocessing Compilation Database Wrapper)
In `ClangdLSPServer`, `DirectoryBasedGlobalCompilationDatabase` is wrapped by `UnityProjectCDB` (unless `--unity-pch=false`), which is then wrapped by `OverlayCDB` (applying `CommandMangler` and fallback flags). Non-unity codebases pass through transparently.

**Discovery Pipeline (`UnityProjectCDB::scanFiles`):**
1. **Phase 1 — Unity TU Detection:** Inspects `.cpp`/`.cc`/`.cxx`/`.c++`/`.cp` entries from the base CDB:
   - Skips PCH-generation TUs (`-emit-pch`, or CL-mode `/Yc` on `cmake_pch.*`).
   - Scans quoted includes via `Clang`'s `DependencyDirectivesScanner`.
   - Identifies `OwnerStdafx` from **either**:
     - The first `#include` inside the unity `.cpp` if it is a header followed by `>= 1` `.cpp` includes (traditional unity pattern), **OR**
     - Forced includes (`-include`, `-Xclang -include`, `/FI`, `/Yu`, or `<header>.<ext>.pch` via `-include-pch`) when the unity `.cpp` only `#include`s `.cpp` files (CMake `CMAKE_UNITY_BUILD` + `target_precompile_headers` pattern; CMake's `cmake_pch.hxx`/`cmake_pch.h` wrapper is automatically unwrapped to the project `stdafx.hpp` inside it).
   - Strips output/target/input flags (`/Fo`, `/Fd`, `/Fp`, `/Fp:`, `/Yc`, `/Yu`, `/bigobj`, `-o`, `-c`, `-x`, `-include-pch`, etc.) **and strips forced includes of `OwnerStdafx`/`cmake_pch.*`** from `U.BaseCmd` so per-header commands never force-include the whole umbrella header.
2. **Phase 2 — Umbrella Header Graph & Header Isolation:**
   - Recursively scans each `OwnerStdafx` for quoted `#include`s.
   - Stops recursion at any sibling/lower `AllStdafxSet` header and records `ParentPCHMap[Stdafx] = ParentStdafx`.
   - Claims headers residing in `parent_path(Stdafx)` plus any `allow-includes-from` directories configured in `unity_pch.json`, excluding regexes matching `skip-deps`.
   - Notice `#ifndef`/`#define` header guards work as well as `#pragma once` (scanning uses `DependencyDirectivesScanner`).
3. **Phase 3 — Topological Ordering & Synthesized Specs:**
   - Orders static PCHs `L1 -> L2 -> L3`.
   - For each **`.cpp` included by a unity TU** (`CppToInfo`): synthesizes command `[BaseCmd, -include <OwnerStdafx>, -c <Cpp>]` and static `PCHSpec` pointing to `OwnerStdafx`.
   - For each **header in `OwnerStdafx`** (`HeaderToInfo`):
     - `getCompileCommand(H)` returns isolated `[BaseCmd, -x c++-header -c <H>]` (NO `-include stdafx`).
     - `getPCHSpec(H)` returns a dynamic `PCHSpec` (`IsDynamic = true`, `UmbrellaHeader = OwnerStdafx`, `ParentPCHHeader = ParentStdafx`, `StopBeforeHeader = H`, `BuildCommand.Filename = H + ".__clangd_ghost__.cpp"`, command includes `-include ParentStdafx` + `-include OwnerStdafx`).
   - **Directory Fallback (`DirToFallback`):** Newly created headers/sources not yet listed in any `stdafx` or unity `.cpp` inherit commands and the directory's static `OwnerStdafx` until the unity/umbrella file is saved.
   - **Live Refresh & Late Replay:** `notifyFileChanged()` re-scans automatically when any tracked unity TU, umbrella header, or loaded `unity_pch.json` is saved or changed externally. `replayPCHAnnounce()` ensures `PCHManager` receives static `PCHSpec`s even if `UnityProjectCDB` initialized before `PCHManager` constructed.

### 3.2 `CommandMangler` Build-System PCH Stripping
Even with `--unity-pch=false`, `CompileCommands.cpp` (`stripBuildSystemPCHFlags`) strips external `.pch` flags (`-include-pch`, `-Xclang -include-pch -Xclang ...`, `-emit-pch`, `-building-pch-with-obj`, `-Winvalid-pch`, `-fpch-*`, `/clang:...` pass-throughs, and CL-mode `/Yu`, `/Yc`, `/Fp`, `/Fp:`) so `clangd` never fails on missing or compiler-incompatible external `.pch` files.
- For **standalone non-unity files**, `UnityProjectCDB::sanitizeNonUnityCommand` converts `-include-pch <path>/<hdr>.<ext>.pch` (when no `-include`/`/FI` is already present) into `-include <resolved_hdr>` so declarations inside non-unity PCHs are preserved.

### 3.3 `PCHManager` v2, `PPSkipIncludes`, & Lower-Layer Edit Safety
- **Static PCH waves & Disk Persistence:** Static PCHs build in topological order (`Dep->CV.wait(...)` on parent `State::Rebuild`). Chained children overlay their ancestor `.pch` buffers in an `InMemoryFileSystem` and set `ImplicitPCHInclude` + `DisableValidationForModuleKind::PCH`. Static PCHs persist to `<ProjectRoot>/.cache/<--cache-dir>/pch/*.pch_cache` (`kPCHCacheSchemaVersion = 3`), keyed on Clang version string, `CommandHash`, dependency versions, and per-include `(Size, ModTime, MD5, IsWorkspace)`.
- **Dynamic Header PCHs:** Opened headers trigger `tryAddDynamicPCH()` on `didOpen` (LRU-bounded by `--pch-max-dynamic=24`). A ghost source (`\nnamespace{};\n`) compiles `-include <ParentStdafx>` (chaining parent static PCH) + `-include <UmbrellaHeader>` using `PPSkipIncludes`, which halts inclusion upon reaching `StopBeforeHeader`. **Ghost PCHs stay strictly in-memory** and are re-linked (never wiped) if `analyzePCHDependencies()` runs again.
- **Safety Invariants for Lower-Layer Header Edits:**
  1. **Immediate invalidation on save / external change:** `ClangdServer::checkChangedFile()` (called on `didSave`) and `ClangdServer::onFileEvent()` (called on `didChangeWatchedFiles`) pass `Immediate = true` to `PCHManager::checkChangedFile()`, synchronously clearing `PCHDatasSnapshot` and cascading invalidation down `DependOnMe` (`L1 -> L2 -> L3 -> DynPCH`) while bypassing the 2000ms debouncer. `OnPCHBuilt` fires once per completed wave and schedules thread-safe `TUScheduler::reparseAfterPCH()`.
  2. **`WorkspaceIncludeSizes` guard in `PCHAccess::addPCH`:** Before attaching any PCH snapshot with `DisableValidationForModuleKind::PCH`, `addPCH` checks `VFS->status()` byte sizes of all workspace headers in the PCH against the snapshot. If a lower-layer header resized on disk before invalidation completed, `addPCH` triggers forced immediate invalidation and returns `false` so Clang never reads out-of-bounds `SLocEntry` offsets.
  3. **Keep `--use-dirty-headers` `false` (default):** Unsaved keystroke edits in `ClangdServer::addDocument` do **not** create `DraftFS` overlays across other open files or trigger keystroke PCH rebuild storms unless `--use-dirty-headers` is explicitly passed.

### 3.4 Smith-Waterman Workspace Symbol Search (`--workspace-symbol-fuzzy-sw`)
- Enabled via `--workspace-symbol-fuzzy-sw`. Uses `WorkspaceSymbolCache` (keyed off `SwapIndex::getCacheKey()` + `WorkspaceRoot`) and `fuzzy_sw::SIMDParMatcher` (`fuzzy_sw_par.cpp`, AVX2 / SSE4.1 / scalar fallback).
- Special query behaviors (when defaults `--workspace-symbol-first-space-split-scope-name=true` and `--workspace-symbol-extended-queries=true` are active):
  - `scope name` (first space splits into scope pattern + symbol name pattern).
  - Leading `?` includes symbols outside the workspace root.
  - Leading `!` falls back to upstream clangd `getWorkspaceSymbols`.

### 3.5 Multi-Invocation Tweaks
Four custom/extended tweaks return **multiple `CodeAction` items or parameterized choices** via `TweakArgs.param`:
- `CreateOutline`: generates out-of-line definition(s) in matching `.cpp` (handles unity-included `.cpp` via `UnityProjectCDB`).
- `OverrideVirtualMulti`: override base virtual methods (individual or multiple selections).
- `ChangeSignature`: propagate signature edits across declarations/definitions/callers.
- `AddRemoveMethodConst`: toggle `const` qualifier on method declarations + out-of-line definitions.

---

## 4. CLI Options & `unity_pch.json` Reference

### CLI Options Added in `ClangdMain.cpp`
| Flag | Default | Description |
| :--- | :--- | :--- |
| `--unity-pch` | `true` | Auto-discover unity TUs and hierarchical `stdafx` chains from `compile_commands.json` |
| `--unity-pch-config=<path>` | `""` | Explicit path to `unity_pch.json` (auto-discovers if omitted) |
| `--pch` | `true` | Enable `PCHManager` static + dynamic PCHs |
| `--pch-in-memory` | `true` | Keep static PCH buffers in RAM |
| `--pch-wait-for-init` | `true` | Block file AST/completion requests until initial static PCHs finish |
| `--pch-threads=<N>` | `0` | Max concurrent PCH workers (`0` = `clamp(hw_concurrency/2, 2, 8)`) |
| `--pch-max-dynamic=<N>` | `24` | Max in-memory LRU dynamic header PCHs retained |
| `--pch-dbg-log` | `false` | Verbose `(PCH)` logging (cmdlines, cache hits, waits) |
| `--cache-dir=<name>` | `"clangd"` | Cache subdirectory under `<root>/.cache/<name>/` (separates index & `.pch_cache` per VS configuration if desired, e.g. `--cache-dir=clangd-Debug-x64`) |
| `--workspace-symbol-fuzzy-sw` | `false` | Use Smith-Waterman fuzzy matcher for `workspace/symbol` |
| `--workspace-symbol-fuzzy-sw-threads=<N>` | `0` | Matcher worker threads (`0` = auto) |
| `--workspace-symbol-vscode-name-only` | `false` | Match symbol name only unless `::` appears |
| `--workspace-symbol-first-space-split-scope-name` | `true` | Split query on first space into `<scope> <name>` |
| `--workspace-symbol-extended-queries` | `true` | Enable `?` (external symbols) and `!` (legacy search) prefixes |

### `unity_pch.json` / `.clangd-unity.json`
**Discovery order** (when `--unity-pch-config` is empty): checks `unity_pch.json` then `.clangd-unity.json` in:
1. `WorkspaceRoot` (from LSP `initialize` `rootUri` / `rootPath`)
2. `SourceRoot` (`compile_commands.json` directory)
3. `parent_path(SourceRoot)` (supports out-of-source `<repo>/build/compile_commands.json`)

**Relative path resolution** inside JSON: resolved against the config file's directory first, falling back to `WorkspaceRoot`, then `SourceRoot`.

```json
{
  "filter-in": ["src/"],
  "filter-out": ["third_party/"],
  "skip-deps": [".*\\.generated\\.h$"],
  "pch": [
    {
      "file": "src/app/stdafx.hpp",
      "allow-includes-from": ["src/shared/"]
    }
  ]
}
```
**Built-in validation & log prefixes:** Every load logs discovery paths, resolved path statuses (`dir`/`file` or missing-path `elog`), unknown keys, empty filter strings, invalid `llvm::Regex` patterns in `skip-deps`, filter-in/filter-out shadowing, total TU filter counts, and unmatched `pch[].file` entries under `(UnityCDB) Config...`.

---

## 5. Guide for Building a Visual Studio 2022 / 2026 VSIX Extension (`.vcxproj` / `.sln`)

If you are building a VS 2022 (`17.x`, x64) or VS 2026 (`18.x`+) extension using `ILanguageClient` / `ILanguageClientMiddleLayer` backed by this `clangd.exe`, these details are essential:

### 5.1 Recommended `clangd.exe` Launch Command Line
```text
clangd.exe
  --compile-commands-dir=<solution_or_cache_cdb_dir>
  --background-index
  --header-insertion=never
  --clang-tidy=false
  --offset-encoding=utf-16
  --cache-dir=clangd-<Config>-<Platform>
  --workspace-symbol-fuzzy-sw
  --log=info
```
Notes:
- `--unity-pch` and `--pch` are **already `true` by default** on this fork; passing them explicitly is harmless and fine.
- `--offset-encoding=utf-16` matches Visual Studio `ITextSnapshot` character offsets directly.
- `--header-insertion=never` is strongly recommended for non-self-contained `stdafx`-based projects so completion does not inject `#include` lines into headers/sources whose dependencies belong in `stdafx.h`.
- Varying `--cache-dir` by active VS Configuration|Platform (or keeping separate `--compile-commands-dir` per config) keeps `.pch_cache` and background index shards isolated across `Debug|x64` vs `Release|x64`.
- **Do NOT pass `--use-dirty-headers`:** keep it `false` (default) so lower-layer unsaved edits do not destabilize higher-layer ASTs.
- **Process Environment (`INCLUDE`):** `ClangdMain.cpp` explicitly reads and logs MSVC environment variables (`INCLUDE`, `LIB`, `LIBPATH`, `CL`, `_CL_`). When spawning `clangd.exe` from VS, either set the process `INCLUDE` env var to the active VC++ Include Directories (`$(VC_IncludePath);$(WindowsSDK_IncludePath);...`) **or** emit `-imsvc <dir>` / `-isystem <dir>` in each `compile_commands.json` entry so MSVC STL / Windows SDK headers resolve accurately under `--driver-mode=cl` (`clang-cl.exe`).

### 5.2 Generating `compile_commands.json` from `.vcxproj` / `.sln`
Each entry must have `directory`, `file`, and `command` (or `arguments` array, preferred when paths contain spaces/quotes).

#### Option A (Recommended): Design-Time Evaluation via MSBuild / `VCProjectEngine` (no build required)
Query the active Solution Configuration|Platform for every loaded C++ `.vcxproj` using Visual Studio's COM/MEF APIs (`IVCConfiguration` / `VCProjectEngine` / `IVCRulePropertyStorage` or `Microsoft.Build.Evaluation.Project`):
1. **CRITICAL Unity-Build Filter (`ExcludedFromBuild`):**
   - Inspect each `<ClCompile>` item's `ExcludedFromBuild` metadata for the active configuration.
   - **You MUST skip any `.cpp` with `ExcludedFromBuild == true`!**
   - Reason: In MSVC unity builds, individual `.cpp` files are marked `ExcludedFromBuild="true"` and `#include`d into an aggregator `unity_*.cpp`. If your extension emits `ExcludedFromBuild="true"` `.cpp` files into `compile_commands.json`, `UnityProjectCDB` would use their incomplete standalone command instead of synthesizing `[BaseCmd + -include OwnerStdafx]`.
   - Note: `<ClInclude>` headers do **not** go into `compile_commands.json` (`UnityProjectCDB` synthesizes header commands and dynamic `PCHSpec`s automatically).
2. **Driver & Flags to Emit (`clang-cl` style):**
   - Executable / argv[0]: `"clang-cl.exe"` (or `"C:/.../clang-cl.exe"`, triggering `CommandMangler` CL-mode parsing) plus `"--target=x86_64-pc-windows-msvc"` (for x64) / `"--target=i686-pc-windows-msvc"` (Win32) / `"--target=aarch64-pc-windows-msvc"` (ARM64).
   - Language standard: `/std:c++20` or `/std:c++latest` (preserved by `CommandMangler`).
   - Defines: `/D<MACRO>` for every `PreprocessorDefinitions` entry (plus `/DWIN32`, `/D_WINDOWS`, `/D_DEBUG` or `/DNDEBUG`, etc., plus MSVC/ATL/WinRT flags like `/D_CRT_SECURE_NO_WARNINGS`, `/EHsc`, `/permissive-`, `-fms-compatibility`, `-fms-extensions`).
   - Include paths: `-I<dir>` or `/I<dir>` for `AdditionalIncludeDirectories`, **resolved to absolute normalized paths**. (Avoid trailing unescaped `\` before `"` in Windows command strings — prefer forward slashes `/` or `arguments` JSON array!)
   - Forced includes (`ForcedIncludeFiles`): `/FI<header>` (needed so `UnityProjectCDB` can discover forced `stdafx.h` on unity TUs that don't `#include "stdafx.h"` in source!).
   - PCH flags (`PrecompiledHeader` / `PrecompiledHeaderFile` / `PrecompiledHeaderOutputFile`): You may emit `/Yu<hdr>` / `/Fp<pch>` or omit them (`CommandMangler` and `UnityProjectCDB` safely strip `/Yu`/`/Yc`/`/Fp`), **EXCEPT**: if a unity `.cpp` does NOT `#include "stdafx.h"` in its source text AND relies on `/Yu"stdafx.h"` without `/FI"stdafx.h"`, emitting `/Yu<hdr>` or `/FI<hdr>` lets `UnityProjectCDB::extractForcedAndPCHHeaders` discover its `OwnerStdafx` automatically!
   - System / SDK includes: emit `-imsvc "<dir>"` for `VC_IncludePath` and `WindowsSDK_IncludePath` (or pass via `INCLUDE` env var), **plus `/imsvc` or `-Wno-msvc-not-found`** if needed; filter out MSVC-only flags unsupported by clang-cl if noisy, or let `CommandMangler` / `disableUnsupportedOptions` drop unknown flags.
   - Input file: `"/c"`, `"--"`, `"<abs_path_to_unity_or_standalone_cpp>"`.

#### Option B (Fallback): Post-Build `.tlog` Scraping (Reference: `vs_to_cc/main.cpp`)
MSBuild writes compiler invocations to `$(TLogLocation)\CL.command.*.tlog` files during builds:
- Files are typically **UTF-16LE with BOM (`0xFF 0xFE`)**.
- Format is alternating pairs of lines:
  - Line 1: `^C:\PATH\TO\COMPILED.CPP` (note: multiple files compiled in one batch may be `|`-separated in some MSBuild `.tlog`s!)
  - Line 2: raw `cl.exe` response-file / command-line flags (e.g., `/c /I... /std:c++20 ... C:\PATH\TO\COMPILED.CPP`).
- **Pitfalls to avoid if implementing in C# (do not copy `vs_to_cc/main.cpp`'s shortcuts blindly):**
  - `vs_to_cc` uses fixed 2048-byte `getline` buffers (too small for real projects with many `/I` and `/D` flags — use unrestricted line reading with `Encoding.Unicode`).
  - Handle Windows response files if `@file.rsp` appears.
  - Prepend `"clang-cl.exe"` + `"/imsvc ..."` SDK paths (or set `INCLUDE`).
  - MSBuild `.tlog` uppercases paths on Windows; normalize casing consistently (`clangd`'s `normalizeKey` / `normalizePathDriveLetter` handles drive-letter case differences, and consistent real-case or canonical lowercase paths work cleanly with `URIForFile` `file:///C:/...`).

### 5.3 Critical LSP Client & VSIX Integration Checklist
1. **`initialize` Request:**
   - Send accurate `rootUri` (`file:///C:/path/to/repo`, **not** `<repo>/build`) so `WorkspaceRoot` is populated — `UnityProjectCDB` uses it to locate `unity_pch.json`, and `--workspace-symbol-fuzzy-sw` uses it to scope workspace symbols.
   - Set `initializationOptions`:
     ```json
     {
       "compilationDatabasePath": "C:\\path\\to\\cdb_dir",
       "clangdFileStatus": true
     }
     ```
   - Set `capabilities.workspace.semanticTokens.refreshSupport = true` so `onPreamblePublished` / `reparseAfterPCH` triggers `workspace/semanticTokens/refresh` after a lower-layer PCH finishes rebuilding.
   - Advertise `capabilities.window.workDoneProgress = true` so `$/progress` reports `indexing` (`X/Y` and `PCH X/Y`).
2. **Document Lifecycle Notifications (`didOpen`, `didChange`, `didSave`, `didClose`):**
   - **Send `textDocument/didSave` on every Ctrl+S / save!** Because `--use-dirty-headers=false` avoids rebuilding the `L1 -> L2 -> L3` PCH pyramid on every unsaved keystroke, `didSave` is what triggers immediate synchronous `PCHManager::checkChangedFile(..., Immediate=true)` + topological PCH rebuild + automatic `reparseAfterPCH` of all open higher-layer `.hpp`/`.cpp` files!
   - **Send `textDocument/didClose` when tabs close** so `tryRemoveDynamicPCH` frees slots under `--pch-max-dynamic=24`.
   - **Send `workspace/didChangeWatchedFiles`** when git branch switches, solution config switches, `compile_commands.json` regeneration, `unity_pch.json` edits, or external header modifications occur. On `compile_commands.json` regeneration, prefer atomic write-temp + rename and notify watched file change (or restart/reload if `Config|Platform` changed cleanly via `--cache-dir`).
3. **Working with VS UI & Custom Responses:**
   - **Progress & Status:** Listen to `$/progress` (`token: "backgroundIndexProgress"`) and custom notification `textDocument/clangd.fileStatus` (`{ uri, state }`). Note during startup with `--pch-wait-for-init=true`, initial completion/diagnostics wait briefly while static PCHs compile or load from `.pch_cache`.
   - **`workspace/symbol`:** When `--workspace-symbol-fuzzy-sw` is enabled, `clangd` performs full Smith-Waterman ranking server-side; avoid aggressive client-side substring filtering in VS Search/Navigate-To that would hide `?external` or `scope name` space-split matches.
   - **Code Actions (`CreateOutline`, etc.):** Support `workspace/executeCommand` for `clangd.applyTweak` and server-initiated `workspace/applyEdit`.
   - **Built-in VC++ IntelliSense Conflict:** Disable or suppress VS's native C++ squiggles/completion when `clangd` LSP is active for a file to prevent duplicate diagnostics and completion popups (while optionally preserving MSBuild debugger/project features).

---

## 6. Build, Test, & Debugging Reference

### Linux Build & Tests (`llvm-project/`)
```bash
# Configure Debug-with-assertions (-Og) build in build_nov2026/:
./config_for_clangd_nov2026.sh

# Build clangd and unit test binary:
ninja -C build_nov2026 clangd ClangdTests

# Run custom feature + core lifecycle tests:
build_nov2026/tools/clang/tools/extra/clangd/unittests/ClangdTests \
  --gtest_filter="UnityPCHTests.*:FuzzySWTests.*:BuildCompilerInvocation.*:ArgStripperTest.*:CommandMangler.*:ClangdServerTest.*:TUSchedulerTests.*:WorkspaceSymbols*"
```

### Windows Build Notes (MSVC / Clang-cl + Ninja)
- When building on Windows with Clang + Full LTO (`-DLLVM_ENABLE_LTO=Full`, `lld-link`), always test lower-layer header save/edit workflows under load (`--pch-dbg-log --log=verbose`) because Full LTO inlines aggressively across translation units. Strict-aliasing puns in `fuzzy_sw_par.cpp` and cross-thread races in `PCHManager` / `TUScheduler` were specifically eliminated for Clang 22/23 Full-LTO compatibility.
- Quick isolated reproduction without an IDE:
  ```bash
  clangd --compile-commands-dir=<cdb_dir> --pch-dbg-log --log=verbose --check=<path/to/header_or_cpp>
  ```
- Inspecting `lsp.log` / `stderr`: grep for `(UnityCDB)` (discovery & config validation) and `(PCH)` / `(DynPCH)` (PCH builds, cache loads, size-mismatch guards, invalidation waves).
