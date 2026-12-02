# Customized `clangd` for Unity-Build & Hierarchical-PCH C++ Codebases (`nov2026`) — Agent Project Guide

> **Audience:** LLM coding agents working on downstream integrations (e.g., a Microsoft Visual Studio 2022/2026 VSIX extension for `.vcxproj`/`.sln` projects) or extending this `clangd` fork. Everything needed to understand and use this repository is self-contained in this document and inside `llvm-project/`.

---

## 1. Purpose & Key Capabilities

Large legacy C++ codebases frequently break stock `clangd` because:
1. **Non-self-contained headers and `.cpp` files:** Individual `.hpp` and `.cpp` files omit `#include` directives for their dependencies and rely entirely on a layer-wide umbrella header (typically `stdafx.h` / `stdafx.hpp`).
2. **Unity / jumbo builds:** Individual `.cpp` files under `src/` are excluded from direct compilation (`ExcludedFromBuild="true"` in `.vcxproj`, or omitted from CMake target sources) and instead `#include`d inside out-of-tree aggregator `.cpp` translation units (`unity_*.cpp`).
3. **Hierarchical PCH chains:** Multiple architectural layers each maintain their own umbrella header (`L1/stdafx.hpp` <- `L2/stdafx.hpp` <- `L3/stdafx.hpp`), where higher layers `#include` lower layers' `stdafx.hpp`.
4. **Header editing isolation:** Editing a header `world.hpp` included midway through `L2/stdafx.hpp` requires symbols declared *before* `world.hpp` (plus `L1/stdafx.hpp`) to be visible via PCH, while *skipping* `world.hpp` itself and everything *after* `world.hpp` so definitions in `world.hpp` do not collide with the live editor buffer.

This fork (branch **`nov2026`**, based on **`llvmorg-23.1.6`**) solves all of the above directly inside `clangd` with **zero preprocessing of `compile_commands.json`**:
- Automatic discovery of unity TUs, hierarchical `stdafx` chains, per-file compile commands, and dynamic prefix-truncated header PCHs directly from a standard `compile_commands.json`.
- Safe handling of projects whose own build system actively passes PCH flags (`-include-pch`, `-emit-pch`, `/Yu`, `/Yc`, `/Fp`, CMake `cmake_pch.*`).
- Smith-Waterman SIMD workspace symbol search (`--workspace-symbol-fuzzy-sw`).
- Multi-invocation refactoring tweaks (`CreateOutline`, `OverrideVirtualMulti`, `ChangeSignature`, `AddRemoveMethodConst`).

---

## 2. Target Codebase Structure & Principles (Reference Example)

Below is the canonical 3-layer C++20 unity-build project layout (`foundation` -> `engine` -> `app`) that illustrates every principle this fork handles:

```text
my_repo/
  CMakeLists.txt (or MySolution.sln + .vcxproj files)
  projects/                                 # Out-of-tree compiled unity TUs (can also live in src/)
    foundation/
      foundation_unity_1.cpp
      foundation_unity_2.cpp
    engine/
      engine_unity_1.cpp
    app/
      app_unity_1.cpp
      app_unity_2.cpp
      app_unity_3.cpp
  src/                                      # Non-self-contained headers and .cpp implementations
    foundation/                             # Layer 1 (lowest)
      stdafx.hpp
      types.hpp / types.cpp
      logger.hpp / logger.cpp
      math_utils.hpp / math_utils.cpp
      clock.hpp / clock.cpp
    engine/                                 # Layer 2 (depends on Layer 1)
      stdafx.hpp
      component.hpp / component.cpp
      entity.hpp / entity.cpp
    app/                                    # Layer 3 (depends on Layer 2 -> Layer 1)
      stdafx.hpp
      transform_component.hpp / transform_component.cpp
      physics_component.hpp / physics_component.cpp
      sensor_component.hpp / sensor_component.cpp
      world.hpp / world.cpp
      reporter.hpp / reporter.cpp
      application.hpp / application.cpp
```

### Core Structural Principles

1. **Hierarchical `stdafx` umbrella headers (both `#pragma once` and `#ifndef` guards supported):**
   - **Layer 1** (`src/foundation/stdafx.hpp`) includes STL/system headers first, then intra-layer headers in dependency order:
     ```cpp
     #ifndef AURORA_FOUNDATION_STDAFX_HPP
     #define AURORA_FOUNDATION_STDAFX_HPP
     #include <algorithm>
     #include <memory>
     #include <span>
     #include <string>
     #include <vector>
     // ...
     #include "types.hpp"
     #include "logger.hpp"
     #include "math_utils.hpp"
     #include "clock.hpp"
     #endif
     ```
   - **Layer 2** (`src/engine/stdafx.hpp`) includes Layer 1's umbrella first, then its own headers:
     ```cpp
     #ifndef AURORA_ENGINE_STDAFX_HPP
     #define AURORA_ENGINE_STDAFX_HPP
     #include "../foundation/stdafx.hpp"
     #include "component.hpp"
     #include "entity.hpp"
     #endif
     ```
   - **Layer 3** (`src/app/stdafx.hpp`) includes Layer 2's umbrella, then ordered Layer 3 headers:
     ```cpp
     #ifndef AURORA_APP_STDAFX_HPP
     #define AURORA_APP_STDAFX_HPP
     #include "../engine/stdafx.hpp"
     #include "transform_component.hpp"
     #include "physics_component.hpp"
     #include "sensor_component.hpp"
     #include "world.hpp"
     #include "reporter.hpp"
     #include "application.hpp"
     #endif
     ```
   - Notice: order matters! `world.hpp` depends on `engine::Entity` (Layer 2) and standard containers, while `reporter.hpp` and `application.hpp` (listed *after* `world.hpp`) depend on `World`.

2. **Non-self-contained headers and `.cpp` files (zero local `#include`s):**
   - `src/app/world.hpp`:
     ```cpp
     #ifndef AURORA_APP_WORLD_HPP
     #define AURORA_APP_WORLD_HPP
     namespace aurora::app {
     class World {
     public:
       explicit World(foundation::SimulationConfig config = {});
       engine::Entity &spawnEntity(std::string label);
       // ...
     private:
       foundation::SimulationConfig config_;
       foundation::SimulationClock clock_;
       std::vector<std::unique_ptr<engine::Entity>> entities_;
     };
     } // namespace aurora::app
     #endif
     ```
   - `src/app/world.cpp`:
     ```cpp
     namespace aurora::app {
     World::World(foundation::SimulationConfig config)
         : config_(config), clock_(config.fixedStepSeconds) {}
     // ... (no #include directives in this file at all)
     } // namespace aurora::app
     ```

3. **Out-of-tree unity aggregator TUs:**
   - Multiple unity files per layer allow parallel compilation across CPU cores. Each starts with the layer's umbrella (or receives it via compiler forced-include / PCH flags), followed by `#include`s of `.cpp` files:
     ```cpp
     // projects/app/app_unity_1.cpp
     #include "../../src/app/stdafx.hpp"
     #include "../../src/app/transform_component.cpp"
     #include "../../src/app/physics_component.cpp"
     ```
   - Alternatively (e.g., CMake `CMAKE_UNITY_BUILD` + `target_precompile_headers` or MSVC `/Yu`/`/FI`), the unity `.cpp` may contain **only** `#include "*.cpp"` lines while `stdafx.hpp` is supplied via `-include`, `/FI`, `/Yu`, or `-Xclang -include -Xclang cmake_pch.hxx`. Both patterns are supported automatically.

4. **What `compile_commands.json` contains:**
   - Standard build generators (`CMake -DCMAKE_EXPORT_COMPILE_COMMANDS=ON` or an MSBuild/`.vcxproj` exporter) emit entries **only** for the compiled unity TUs (`foundation_unity_1.cpp`, `foundation_unity_2.cpp`, `engine_unity_1.cpp`, `app_unity_1.cpp`, `app_unity_2.cpp`, `app_unity_3.cpp`)—plus any normal standalone `.cpp` files in the repo, and possibly build-system PCH `.pch` flags or CMake `cmake_pch.hxx.cxx` entries.
   - Individual `src/**/*.cpp` and `src/**/*.hpp` files do **not** appear in `compile_commands.json` (their commands and PCH chains are synthesized at runtime by `UnityProjectCDB`).

5. **Minimal `CMakeLists.txt` to recreate this test project locally:**
   ```cmake
   cmake_minimum_required(VERSION 3.20)
   project(aurora_sim LANGUAGES CXX)
   set(CMAKE_CXX_STANDARD 20)
   set(CMAKE_CXX_STANDARD_REQUIRED ON)
   set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

   add_library(foundation STATIC
     projects/foundation/foundation_unity_1.cpp
     projects/foundation/foundation_unity_2.cpp)
   add_library(engine STATIC
     projects/engine/engine_unity_1.cpp)
   target_link_libraries(engine PUBLIC foundation)
   add_executable(aurora_sim
     projects/app/app_unity_1.cpp
     projects/app/app_unity_2.cpp
     projects/app/app_unity_3.cpp)
   target_link_libraries(aurora_sim PRIVATE engine)
   ```

---

## 3. Repository & File Map (`llvm-project/`)

- **Hard boundary invariant:** Keep **zero** modifications in `clang/lib/Tooling/*CompilationDatabase*` and `clang/include/clang/Tooling/*CompilationDatabase*`. All custom CDB functionality lives inside `clang-tools-extra/clangd/`.

| Path (relative to `llvm-project/`) | Role |
| :--- | :--- |
| `config_for_clangd_nov2026.sh` | CMake/Ninja configure script for Linux Debug-with-assertions build (`build_nov2026/`) |
| `config_for_clangd_native.sh` | Release + `-march=native` + Full-LTO configure script |
| `clang-tools-extra/clangd/UnityProjectCDB.h`, `.cpp` | Auto-discovers unity TUs, hierarchical `stdafx` chains, per-file commands, dynamic `PCHSpec`s, directory fallbacks, `-include-pch` / `cmake_pch` handling, and `unity_pch.json` validation |
| `clang-tools-extra/clangd/PCHManager.h`, `.cpp`, `PCHManagerQueue.cpp` | Topological static `.pch_cache` builder + in-memory chained dynamic header PCHs + `PPSkipIncludes` prefix truncation + save invalidation & size-mismatch guard |
| `clang-tools-extra/clangd/GlobalCompilationDatabase.h`, `.cpp` | `PCHSpec`, `OnPCHAnnounce`, `replayPCHAnnounce()`, `OverlayCDB::getPCHSpec()` |
| `clang-tools-extra/clangd/CompileCommands.cpp` | `stripBuildSystemPCHFlags()` inside `CommandMangler` for unity and non-unity commands |
| `clang-tools-extra/clangd/ClangdServer.h`, `.cpp` | Wires `PCHManager`, `WorkScheduler::reparseAfterPCH()`, `checkChangedFile()`, `WorkspaceSymbolCache`, `UseDirtyHeaders` guard |
| `clang-tools-extra/clangd/TUScheduler.h`, `.cpp` | Thread-safe `FilesMu`, `ASTWorker::reparseAfterPCH()`, `PCHManager::tryFindPCH()` integration |
| `clang-tools-extra/clangd/ClangdLSPServer.cpp` | Wires `UnityProjectCDB`, `onDocumentDidSave`, `onFileEvent`, `$/progress`, `textDocument/clangd.fileStatus`, multi-param tweaks |
| `clang-tools-extra/clangd/ParsedAST.cpp`, `Preamble.cpp`, `CodeComplete.cpp`, `index/Background.cpp` | Attaches `PCHManager::PCHAccess` to builds/completions/indexing (checking `addPCH()` return value) |
| `clang-tools-extra/clangd/FindSymbols.h`, `.cpp`, `fuzzy_sw/*` | `--workspace-symbol-fuzzy-sw` portable Smith-Waterman AVX2/SSE4.1/scalar matcher and `WorkspaceSymbolCache` |
| `clang-tools-extra/clangd/refactor/tweaks/{CreateOutline,OverrideVirtualMulti,ChangeSignature,AddRemoveMethodConst}.cpp` | Multi-invocation LSP code-action tweaks using `TweakArgs::param` |
| `clang-tools-extra/clangd/tool/ClangdMain.cpp` | Custom CLI flags (`--unity-pch*`, `--pch*`, `--cache-dir`, `--workspace-symbol-*`) |
| `clang-tools-extra/clangd/unittests/UnityPCHTests.cpp` | Unit tests (`UnityPCHTests.*`, `FuzzySWTests.*`) |
| `clang-tools-extra/clangd/README_UNITY_PCH.md` | Short CLI & config quickstart |

---

## 4. Core Subsystems & Exact Runtime Behavior

### 4.1 `UnityProjectCDB` (Auto-Discovery & Command Synthesis)
In `ClangdLSPServer`, `DirectoryBasedGlobalCompilationDatabase` is wrapped by `UnityProjectCDB` (when `--unity-pch=true`), which is wrapped by `OverlayCDB` (running `CommandMangler` and fallback flags). Non-unity codebases pass through transparently.

1. **Phase 1 — Unity TU Detection:** Scans `.cpp`/`.cc`/`.cxx`/`.c++`/`.cp` files in the base CDB:
   - Skips PCH-generation TUs (`isPCHGenerationCommand`: `-emit-pch`, or CL `/Yc` on `cmake_pch.*`).
   - Uses Clang's `DependencyDirectivesScanner` (`scanQuotedIncludes`) on the TU source.
   - Identifies `OwnerStdafx` from either:
     - `Includes.front()` if it is a header followed by `>= 1` `.cpp` includes, **OR**
     - Forced includes / PCH options (`-include`, `-Xclang -include`, `/FI`, `/Yu`, or `<hdr>.<ext>.pch` from `-include-pch`) when the unity TU only `#include`s `.cpp` files (unwrapping CMake's `cmake_pch.hxx`/`cmake_pch.h` wrapper to the project `stdafx.hpp` inside it).
   - Strips output/target/input/build-system-PCH flags (`/Fo`, `/Fd`, `/Fp`, `/Fp:`, `/Yc`, `/Yu`, `/bigobj`, `-o`, `-c`, `-x`, `-include-pch`, etc.) **and** forced includes of `OwnerStdafx`/`cmake_pch.*` from `U.BaseCmd` so per-header commands never force-include the full umbrella.
2. **Phase 2 — Umbrella Header Graph:** Recursively scans each `OwnerStdafx` via `scanQuotedIncludes`. Recursion stops when encountering any other `AllStdafxSet` header and records `ParentPCHMap[Stdafx] = ParentStdafx`. Owned headers are those under `parent_path(Stdafx)` plus `allow-includes-from` directories, excluding `skip-deps` regexes.
3. **Phase 3 — Topological Static PCHs & Synthesized Commands:**
   - Emits static PCHs ordered `L1 -> L2 -> L3`.
   - For each **unity-included `.cpp`** (`CppToInfo`): `[BaseCmd, -include <OwnerStdafx>, -c <Cpp>]` + static `PCHSpec` pointing to `OwnerStdafx`.
   - For each **owned header `H`** (`HeaderToInfo`):
     - `getCompileCommand(H)` -> isolated `[BaseCmd, -x c++-header -c <H>]` (or `/TP /clang:-Wno-pragma-once-outside-header /c <H>` in `clang-cl` mode, with input `/TP`/`/TC`/`/Tp`/`/Tc` stripped cleanly from `BaseCmd`).
     - `getPCHSpec(H)` -> dynamic `PCHSpec` (`IsDynamic = true`, `UmbrellaHeader = OwnerStdafx`, `ParentPCHHeader = ParentStdafx`, `StopBeforeHeader = H`, `BuildCommand.Filename = H + ".__clangd_ghost__.hpp"`).
   - **Directory Fallbacks (`DirToFallback`):** Newly created headers/sources not yet listed in any `stdafx` or unity `.cpp` inherit flags and the directory's static `OwnerStdafx` until the unity/umbrella file is saved.
   - **Live Refresh & Late Replay:** `notifyFileChanged()` re-scans when any tracked unity TU, umbrella header, or loaded `unity_pch.json` changes. `UnityProjectCDB` keeps `OnCommandChanged` broadcasts scoped strictly to real `compile_commands.json` TUs (so `BackgroundIndex` only indexes unity/standalone TUs and never prematurely indexes inferred `.cpp`s or headers individually), while `ClangdServer` automatically checks all currently open documents for command changes and reparses affected `.cpp`/`.hpp` files on `compile_commands.json` edits. `replayPCHAnnounce()` broadcasts cached static specs if `scanFiles()` finished before `PCHManager` subscribed.

### 4.2 `CommandMangler` Build-System PCH Stripping
In `CompileCommands.cpp`, `stripBuildSystemPCHFlags` strips external PCH consumption/emission flags (`-include-pch`, `-include-pch=*`, `-Xclang -include-pch`, `-emit-pch`, `-building-pch-with-obj`, `-Winvalid-pch`, `-fpch-*`, `-verify-pch`, `-relocatable-pch`, `-pch-through-*`, `/clang:...` pass-throughs, and CL `/Yu`, `/Yc`, `/Fp`, `/Fp:`) for both unity and non-unity projects.
- For standalone non-unity commands passed through `UnityProjectCDB::getCompileCommand`, `sanitizeNonUnityCommand` converts `-include-pch <path>/<hdr>.<ext>.pch` (when no `-include`/`/FI` is already present) into `-include <resolved_hdr>` so declarations inside the non-unity PCH remain visible.

### 4.3 `PCHManager` v2, `PPSkipIncludes`, & Lower-Layer Safety Invariants
- **Static PCHs & Disk Cache:** Built topologically (`Dep->CV.wait` on parent `State::Rebuild`), chaining ancestor `.pch` buffers via `InMemoryFileSystem` + `ImplicitPCHInclude` + `DisableValidationForModuleKind::PCH`. Persisted to `<root>/.cache/<--cache-dir>/pch/*.pch_cache` (`kPCHCacheSchemaVersion = 3`), keyed on Clang version string, `CommandHash`, parent versions, and per-include `(Size, ModTime, MD5, IsWorkspace)`.
- **Dynamic Header PCHs:** Created on `didOpen` via `tryAddDynamicPCH()` (LRU-bounded by `--pch-max-dynamic=24`, waited on `InitCV` so parent `StaticPCHMap` is ready, and re-linked across `analyzePCHDependencies()` rescans). A ghost buffer (`\nnamespace{};\n`) compiles `-include ParentStdafx` + `-include UmbrellaHeader` with `PPSkipIncludes`, halting preprocessing at `StopBeforeHeader`. Ghost PCHs are never written to disk.
- **Safety Invariants:**
  1. **Snapshot invalidation on save / file watch without state races:** `ClangdServer::checkChangedFile` (`didSave`) and `onFileEvent` (`didChangeWatchedFiles`) pass `Immediate = true`, synchronously dropping stale `PCHDatasSnapshot` pointers (`dropSnapshotCascade`) and enqueuing a high-priority invalidation+rebuild wave on `PCHManager`'s single queue thread—so `ItemState` is only mutated on the queue worker and topological parent waves always complete before dependent child waves start (preventing deadlocks). `ClangdServer` also notifies `TUScheduler::reparseAfterPCH()` when waves finish or CDB flags change.
  2. **Byte-size mismatch guard:** `PCHAccess::addPCH` checks current `VFS->status()` byte sizes of all workspace headers recorded in `WorkspaceIncludeSizes`. If any workspace header resized before invalidation completed, `addPCH` triggers forced immediate invalidation and returns `false` instead of letting Clang read out-of-bounds `SLocEntry` offsets.
  3. **Keep `--use-dirty-headers` `false` (default):** Unsaved keystroke edits do not overlay resized unsaved buffers across other open files or trigger keystroke PCH rebuild storms.
  4. **Unlimited header recovery + diagnostic emission:** `PCHManager::rebuildPCH` sets `ErrorLimit = 0` and `LangOpts.IsHeaderFile = true`, allowing in-memory PCH emission for legacy headers even when diagnostics occur (while skipping `.pch_cache` persistence if errors occurred) and logging full driver/cc1 arguments and errors on failure or >15s waits.

### 4.4 Smith-Waterman Workspace Symbol Search & Multi-Invocation Tweaks
- `--workspace-symbol-fuzzy-sw` enables `WorkspaceSymbolCache` + `fuzzy_sw::SIMDParMatcher` (`fuzzy_sw_par.cpp` with AVX2 / SSE4.1 / scalar paths using strict-aliasing-safe `memcpy`/`load`). Supports `<scope> <name>` first-space split, leading `?` (include symbols outside workspace root), and leading `!` (fallback to upstream trigram search).
- Custom/extended tweaks `CreateOutline`, `OverrideVirtualMulti`, `ChangeSignature`, and `AddRemoveMethodConst` use `TweakArgs::param` so one LSP `textDocument/codeAction` can expose multiple actions/signatures executed via `workspace/executeCommand` (`clangd.applyTweak`).

---

## 5. CLI Options & `unity_pch.json` Reference

### CLI Options (`ClangdMain.cpp`)
| Flag | Default | Description |
| :--- | :--- | :--- |
| `--unity-pch` | `true` | Auto-discover unity TUs and hierarchical `stdafx` chains from `compile_commands.json` |
| `--unity-pch-config=<path>` | `""` | Explicit path to `unity_pch.json` override |
| `--pch` | `true` | Enable `PCHManager` static + dynamic PCHs |
| `--pch-in-memory` | `true` | Keep static PCH buffers in RAM |
| `--pch-wait-for-init` | `true` | Wait for initial static PCH discovery/build before serving file requests |
| `--pch-threads=<N>` | `0` | Max concurrent PCH workers (`0` = auto, clamped `2..8`) |
| `--pch-max-dynamic=<N>` | `24` | Max in-memory chained dynamic header PCHs retained |
| `--pch-dbg-log` | `false` | Verbose `(PCH)` logging (command lines, waits, cache hits) |
| `--cache-dir=<name>` | `"clangd"` | Subdirectory under `.cache/<name>/` for index and `.pch_cache` |
| `--workspace-symbol-fuzzy-sw` | `false` | Use Smith-Waterman fuzzy search for `workspace/symbol` |
| `--workspace-symbol-fuzzy-sw-threads=<N>` | `0` | Worker threads for Smith-Waterman matcher (`0` = auto) |
| `--workspace-symbol-vscode-name-only` | `false` | Match symbol names only unless `::` appears in query |
| `--workspace-symbol-first-space-split-scope-name` | `true` | Split query on first space into scope and name queries |
| `--workspace-symbol-extended-queries` | `true` | Support leading `?` and `!` prefixes |

### `unity_pch.json` / `.clangd-unity.json`
When `--unity-pch-config` is omitted, `UnityProjectCDB` probes `unity_pch.json` then `.clangd-unity.json` in:
1. `WorkspaceRoot` (from LSP `initialize` `rootUri` / `rootPath`)
2. `SourceRoot` (`compile_commands.json` directory)
3. `parent_path(SourceRoot)` (supports out-of-source `<repo>/build/compile_commands.json`)

Relative paths inside the config resolve relative to the config file's directory first, falling back to `WorkspaceRoot`, then `SourceRoot`. Every key, path, regex (`skip-deps`), filter-in/filter-out shadowing, TU exclusion count, and unmatched `pch[].file` is validated and logged with `(UnityCDB) Config...` prefixes:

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

---

## 6. Building a Visual Studio 2022 / 2026 Extension (`.vcxproj` / `.sln`)

An extension for Visual Studio 2022 (`17.x`) or 2026 (`18.x`+) typically implements MEF `ILanguageClient` (+ optional `ILanguageClientMiddleLayer`) spawning `clangd.exe` over stdio JSON-RPC.

### 6.1 Recommended `clangd.exe` Arguments & Environment
```text
clangd.exe
  --compile-commands-dir=<per_config_cdb_dir>
  --background-index
  --header-insertion=never
  --clang-tidy=false
  --offset-encoding=utf-16
  --cache-dir=clangd-<Config>-<Platform>
  --workspace-symbol-fuzzy-sw
  --log=info
```
- **`--offset-encoding=utf-16`:** Matches VS `ITextSnapshot` offsets.
- **`--header-insertion=never`:** Prevents completion from inserting `#include` lines into non-self-contained files whose includes belong in `stdafx.hpp`.
- **`--cache-dir=clangd-<Config>-<Platform>`:** Keeps `.pch_cache` and index shards separate per Solution Configuration|Platform (`Debug|x64`, `Release|x64`).
- **Keep `--use-dirty-headers` off (default `false`).**
- **MSVC / Windows SDK Include Paths:** `ClangdMain.cpp` explicitly checks and logs `INCLUDE` (along with `LIB`, `LIBPATH`, `CL`, `_CL_`). Either populate `ProcessStartInfo.Environment["INCLUDE"]` with the active project/VC++ include paths (`VC_IncludePath`, `WindowsSDK_IncludePath`, etc.) **or** emit `-imsvc "<dir>"` flags in every `compile_commands.json` entry so `clang-cl` mode locates MSVC STL and Windows SDK headers cleanly.

### 6.2 Generating `compile_commands.json` from `.vcxproj` / `.sln`

#### Approach A (Preferred): Design-Time Evaluation (`VCProjectEngine` / MSBuild)
Evaluate every C++ `.vcxproj` in the open solution for the active `Configuration|Platform` (works immediately on solution open without needing a prior build):
1. **CRITICAL Unity-Build Filter (`ExcludedFromBuild`):**
   - For each `<ClCompile>` item under the active configuration, inspect `ExcludedFromBuild`.
   - **Skip any `.cpp` with `ExcludedFromBuild == true`!** In MSVC unity builds, individual `.cpp` files are excluded from build and `#include`d by an aggregator `unity_*.cpp`. If excluded `.cpp` files were emitted into `compile_commands.json`, `UnityProjectCDB` would use those incomplete standalone entries instead of synthesizing `[BaseCmd + -include OwnerStdafx]`.
   - Never emit `<ClInclude>` headers into `compile_commands.json` (`UnityProjectCDB` synthesizes header commands and dynamic PCH specs automatically).
2. **Fields & Command Flags (`arguments` array recommended for safe quoting):**
   - `"directory"`: `ProjectDir` (`$(ProjectDir)`) or directory relative to which include paths were specified.
   - `"file"`: full path to the compiled `.cpp` (`unity_*.cpp` or standalone `.cpp`).
   - `"arguments"` (or `"command"`):
     - Driver (`argv[0]`): `"clang-cl.exe"` (selects CL driver mode in `CommandMangler`) plus `"--target=x86_64-pc-windows-msvc"` (x64), `"--target=i686-pc-windows-msvc"` (Win32), or `"--target=aarch64-pc-windows-msvc"` (ARM64).
     - Language standard: `/std:c++20` or `/std:c++latest` (mapped from `LanguageStandard`).
     - Macros: `/D<DEF>` from `PreprocessorDefinitions` (expanding MSBuild properties/inheritance and stripping empty `;` entries; include standard MSVC defaults like `/D_MT`, `/D_DLL` as configured, plus `-fms-compatibility`, `-fms-extensions`, `/EHsc`).
     - Include directories: `/I<abs_dir>` for each `AdditionalIncludeDirectories` (resolve relative paths against `$(ProjectDir)`, normalize separators, and never leave a trailing `\` before a quote if formatting `"command"` strings).
     - System includes (if not passed via `INCLUDE` env var): `-imsvc <dir>` for `VC_IncludePath` and `WindowsSDK_IncludePath`.
     - Forced includes (`ForcedIncludeFiles`): `/FI<header>` for each forced include—important if unity TUs rely on forced `stdafx.h` rather than writing `#include "stdafx.hpp"` at line 1.
     - PCH properties (`PrecompiledHeader`, `PrecompiledHeaderFile`): `CommandMangler` strips `/Yu`/`/Yc`/`/Fp`/`/Fp:`, and if a unity TU omits `#include "stdafx.h"` in source, emitting `/Yu<hdr>` (or `/FI<hdr>`) allows `UnityProjectCDB` to detect its `OwnerStdafx`.
     - Compile input: `"/c"`, `"--"`, `"<abs_path_to_cpp>"`.

#### Approach B (Fallback): Post-Build MSBuild `.tlog` Parsing
During MSBuild builds, CL writes `CL.command.*.tlog` inside `$(TLogLocation)`:
- Encoded in **UTF-16LE (typically with `0xFF 0xFE` BOM)**.
- Pairs of lines:
  - Line 1: `^C:\PATH\TO\FILE.CPP` (note multi-file `/MP` batches may have multiple paths separated by `|`).
  - Line 2: raw `cl.exe` command arguments (`/c ...`).
- When parsing `.tlog`s in C#/.NET: read full lines dynamically (command lines often exceed 8–32 KB; do not use fixed buffers), expand any `@response.rsp` files if present, prepend `"clang-cl.exe"` + `--target=...` + `-imsvc` SDK paths (or pass `INCLUDE`), and normalize drive-letter casing consistently.

### 6.3 Required LSP Protocol Behaviors in the VS Extension
1. **`initialize` Request:**
   - Set `rootUri` to the **solution / repository root** (not the intermediate `build/` or `x64/Debug/` folder) so `UnityProjectCDB` locates `unity_pch.json` and `--workspace-symbol-fuzzy-sw` knows the workspace boundary.
   - Set `initializationOptions`:
     ```json
     {
       "compilationDatabasePath": "C:\\path\\to\\cdb_dir",
       "clangdFileStatus": true
     }
     ```
   - Advertise `capabilities.workspace.semanticTokens.refreshSupport = true` and `capabilities.window.workDoneProgress = true`.
2. **Document & File Watch Notifications:**
   - **`textDocument/didSave` MUST be sent on every file save (Ctrl+S):** Because `--use-dirty-headers` is `false`, `didSave` is what triggers immediate synchronous invalidation and rebuild of affected `L1 -> L2 -> L3 -> DynPCH` chains plus automatic re-parsing of open dependent files.
   - **`textDocument/didClose` MUST be sent when editor tabs close:** Calls `tryRemoveDynamicPCH` so `--pch-max-dynamic=24` slots stay available.
   - **`workspace/didChangeWatchedFiles`:** Emit notifications when files change on disk outside the editor (git branch switches, code generators, `.vcxproj` edits / regenerated `compile_commands.json` / `compile_flags.txt`, `unity_pch.json` edits). Prefer atomic temp-file + move when overwriting `compile_commands.json`. When `compile_commands.json` changes, `clangd` immediately revalidates it, updates both unity-included `.cpp`/header commands and static/dynamic PCHs, and automatically reparses open affected documents without needing a dummy `textDocument/didChange`.
   - **Windows Path & Drive-Letter Normalization:** On Windows, `UnityProjectCDB` and `PCHManager` normalize path separators and **lowercase drive letters** (`c:\...`), whereas Clang/Visual Studio APIs may emit uppercase `C:\...` (and encoded `file:///c%3A/...` or `file:///C:/...` URIs). Always normalize or compare paths and LSP URIs **case-insensitively on drive letters** (and treat `/` and `\` uniformly) when matching `clangd` diagnostics, locations, or `textDocument` URIs back to VS project buffers.
   - **Solution Configuration/Platform Changes (`Debug|x64` -> `Release|x64`):** Regenerate `compile_commands.json` into a config-specific directory and either restart `clangd.exe` with the updated `--compile-commands-dir` + `--cache-dir` or update `workspace/didChangeWatchedFiles` / `workspace/didChangeConfiguration`.
3. **UI & Diagnostic Logging Details:**
   - **Progress (`$/progress`):** Supports `window.workDoneProgress = true` cleanly (`token: "backgroundIndexProgress"`, messages `"PCH X/Y"` and `"X/Y"`), with monotonic per-wave totals synchronized across `PCHManager` and `BackgroundIndex`.
   - **Per-file status (`textDocument/clangd.fileStatus`):** Shows `"parsing includes"`, `"running ..."`, `"idle"`.
   - **`workspace/symbol`:** Let `clangd` perform fuzzy filtering/ranking when `--workspace-symbol-fuzzy-sw` is enabled; avoid extra client-side prefix/substring filtering that drops `scope name` space-split queries or `?` external queries.
   - **Code Actions:** Forward `workspace/executeCommand` (`clangd.applyTweak`) and handle server `workspace/applyEdit` requests (needed by multi-invocation tweaks like `CreateOutline`).
   - **Native VC++ IntelliSense:** Disable/suppress Visual Studio's built-in C++ squiggles and completion for projects managed by `clangd` to prevent duplicate diagnostics and UI races.
   - **Troubleshooting `lsp.log` / `stderr`:** Look for `(UnityCDB)`, `(PCH)`, `(DynPCH)`, and `[GoToDef]` log lines (which record index hits/misses, USR IDs, PCH wait times >15s, and full driver/`-cc1` flags on any PCH emission error).

---

## 7. Build, Test, & Debugging Commands

### Building & Testing on Linux (`llvm-project/`)
```bash
# Configure (Ninja + Clang + lld, Release with -Og debug info and assertions)
./config_for_clangd_nov2026.sh

# Build clangd and unit tests
ninja -C build_nov2026 clangd ClangdTests

# Run custom unity/PCH/fuzzy_sw suites + core lifecycle regression tests
build_nov2026/tools/clang/tools/extra/clangd/unittests/ClangdTests \
  --gtest_filter="UnityPCHTests.*:FuzzySWTests.*:BuildCompilerInvocation.*:ArgStripperTest.*:CommandMangler.*:ClangdServerTest.*:TUSchedulerTests.*:WorkspaceSymbols*"
```

### Building on Windows (`clang-cl` / Clang + Ninja + Full LTO)
- Standard LLVM CMake with `-DLLVM_ENABLE_PROJECTS="clang;clang-tools-extra"` and `-G Ninja` (x64 Native Tools prompt).
- If building with `-DLLVM_ENABLE_LTO=Full`, keep tests focused on lower-layer header edit + save workflows under load (`--pch-dbg-log --log=verbose`); strict-aliasing puns in `fuzzy_sw_par.cpp` and cross-thread `PCHManager` / `TUScheduler` races were audited and fixed specifically for Full-LTO correctness.

### Quick Standalone Diagnostics (`--check`)
```bash
clangd --compile-commands-dir=<cdb_dir> --pch-dbg-log --log=verbose --check=<path/to/header_or_cpp>
```
Look for `(UnityCDB)` lines in `stderr`/`lsp.log` (config discovery/validation, filter counts, unmatched umbrella headers) and `(PCH)` / `(DynPCH)` lines (topological build times, `.pch_cache` hits, workspace size-mismatch guards).
