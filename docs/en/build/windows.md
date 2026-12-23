# Windows Executable / Dynamic Library Build Guide

- OS Environment: Windows
- C++ Standard: Requires C++26+.
- Compiler: MSVC
- Related: [Cross-compiling Windows Executables and Dynamic Libraries on Linux](cross-linux-for-windows.md)

## Build Environment Setup

### Installing Visual Studio 2026
- Recommended: VS 2026. You can also try older versions like VS 2022 (compatibility unverified).

### Installing CMake
- Install CMake:
    - https://cmake.org/download/
    - Choose the Windows installer, e.g.: `cmake-x.x.x-windows-x86_64.msi`
    - https://github.com/Kitware/CMake/releases/download/v4.4.0-rc2/cmake-4.4.0-rc2-windows-x86_64.msi

### Installing pkg-config
- Install pkg-config:
```pwsh
# Open PowerShell as Administrator
Set-ExecutionPolicy Bypass -Scope Process -Force; [System.Net.ServicePointManager]::SecurityProtocol = [System.Net.ServicePointManager]::SecurityProtocol -bor 3072; iex ((New-Object System.Net.WebClient).DownloadString('https://community.chocolatey.org/install.ps1'))

choco install pkgconfiglite

pkg-config --version
```

---
- There are two ways to start compilation:
  - [Automated Build Script](#automated-build-script): Handles dependencies and compilation automatically.
  - [Manual Compilation](#manual-compilation): Manually control versions, flags, and build steps for Boost, OpenSSL, and dependencies.
---

## Automated Build Script

- Simply execute the build script (`agent/script/windows_debug_build.bat` / `agent/script/windows_release_build.bat`).
- The build script automatically prepares the build environment and dependencies, handling:
>
> 1. **Prerequisite Environment Checks**: Checks for `cmake`, `git` (auto-downloads if source submodules are missing), and Visual Studio (MSVC; requires `VsDevCmd.bat`, located via `vswhere` or directory scanning without hardcoded paths), exiting with clear installation guidance if missing.
> 2. **Automatic Dependency Preparation**:
>    `Boost 1.92` (debug and release variants) is compiled from source with the host MSVC `b2` to `agent/third_party/boost-windows-build-{debug,release}/`;
>    `OpenSSL 4.x` automatically downloads the slproweb Win64 **precompiled** installer (SHA-256 verified) and silently installs it into `agent/third_party/OpenSSL-windows-build/`;
>    `ragel` (Hyperscan code generator) prioritizes system-installed versions (`winget install PolarGoose.Ragel`), downloading a precompiled binary to `agent/third_party/tools/ragel-*/bin/` if missing.
>
- Related Environment Variables (Optional; set in CMD using `set`):

| Variable | Description |
| --- | --- |
| `AGENTXX_SKIP_AUTO_DEPS=1` | Skips automatic dependency preparation (fails immediately if dependency directories are missing) |
| `AGENTXX_OPENSSL_VERSION=x.y.z` | Pins precompiled OpenSSL version (defaults to the `openssl-windows` entry in `agent/script/deps/deps.list`) |
| `BOOST_ROOT` / `OPENSSL_ROOT_DIR` | Manually specifies paths to existing installed libraries, taking precedence over auto-prep |
| `AGENTXX_BUILD_PARALLEL=N` | Number of parallel compilation jobs (default: 4) |
| `AGENTXX_ENABLE_HYPERSCAN=OFF` | Passed to CMake to disable Hyperscan; ragel is no longer required |

### Building only part of it

With no argument the script does a full build (build → install → copy `exec` into
`windows-debug-output/`). To build only a part, put the target name after the script:

```bat
rem library only
agent\script\windows_debug_build.bat agentxx_lib_repo

rem library and tests
agent\script\windows_debug_build.bat agentxx_test_repo

rem library and client
agent\script\windows_debug_build.bat agentxx_client_repo

rem add --install / --copy when they are wanted
agent\script\windows_debug_build.bat agentxx_test_repo --install --copy
```

- With a target named, install and copy stay off by default: install needs every install
  rule's file to exist, and copying only a part of the artifacts into `exec` mixes old
  and new programs.
- These three targets still go through the top-level `ExternalProject`: every build
  re-runs cmake configure and install for about 40 dependency projects (measured: a
  library-only target with nothing changed still takes about 35 minutes).

Use `--quick` when the question is only "does it compile" / "do the tests pass": it calls
the nested projects in the build directory directly and skips the repeated configure of
those 40 dependency projects.

```bat
agent\script\windows_debug_build.bat --quick          rem library + tests (default)
agent\script\windows_debug_build.bat --quick lib      rem library only
agent\script\windows_debug_build.bat --quick client   rem library + client
agent\script\windows_debug_build.bat --quick all      rem library + tests + client
```

- The order is fixed: build the library, install it (tests and client compile against
  the headers and import libraries in the install prefix), build the named projects,
  then install the test program and the test support plugins into `exec/`;
- it needs a build directory that a normal build already configured (the nested projects
  are created by the top-level build);
- measured with nothing changed: about 15 seconds for the library, about 20 seconds for
  library + tests.

Run one full build before committing; `--quick` is for checking while editing code.

## Manual Compilation

### Compiling Boost
- Install or compile Boost 1.92. Matching our development version `1.92` is recommended.
- To compile manually using Windows CMD:
```sh
# https://github.com/boostorg/boost/releases/
# Download release/boost-xxx-cmake.7z and extract to agent/third_party/boost/
cd boost\
.\bootstrap.bat

# Switch to cmd
cmd

# Create third_party/boost-windows-build-debug and third_party/boost-windows-build-release directories, then return to boost directory
set "boost_source_dir=%CD%"

set "boost_install_debug_dir=%CD%/../boost-windows-build-debug"
mkdir "%boost_install_debug_dir%"
cd "%boost_install_debug_dir%"
set "boost_install_debug_dir=%CD%"

set "boost_install_release_dir=%CD%/../boost-windows-build-release"
mkdir "%boost_install_release_dir%"
cd "%boost_install_release_dir%"
set "boost_install_release_dir=%CD%"

cd "%boost_source_dir%"

# Compile and install release / debug
.\b2.exe install --layout=system --prefix="%boost_install_release_dir%" link=static runtime-link=shared runtime-debugging=off address-model=64 variant=release

.\b2.exe install --layout=system --prefix="%boost_install_debug_dir%" link=static runtime-link=shared runtime-debugging=on   address-model=64 variant=debug

# To rebuild from scratch, clean first:
# .\b2.exe --clean-all
```

### Compiling OpenSSL
- There are two options; choose either:
  1. Download precompiled installer: Visit `https://slproweb.com/products/Win32OpenSSL.html`. Scroll down and find `Win64 OpenSSL vx.x.x` (make sure it does NOT say "Light"). Download either the `EXE` or `MSI` installer and run it. Set the installation directory to `{PROJECT_ROOT}/agent/third_party/OpenSSL-windows-build/`.
  2. Compile from source (Optional, requires Perl): Compile with host MSVC from source (`no-asm`, NASM not required), referencing `agent/third_party/openssl-4.0.1/NOTES-WINDOWS.md`:
```sh
perl Configure VC-WIN64A no-shared no-asm no-tests no-docs nmake
nmake install_sw
```
  - Set the installation directory to `{PROJECT_ROOT}/agent/third_party/OpenSSL-windows-build/`.

### Installing Ragel
- Required for compiling high-performance regex library support (`vectorize` / `hyperscan`). If you do not want to install it, you can add `-DAGENTXX_ENABLE_HYPERSCAN=OFF` to your CMake flags to disable it.
- The build script prioritizes system-installed versions and automatically downloads precompiled packages if missing, so manual installation is optional:
- Open CMD and check if Ragel is installed:
```sh
ragel -v
```
- If an error like `'ragel' is not recognized as an internal or external command` occurs, it is not installed. You can install it quickly using winget:
```sh
winget install --id=PolarGoose.Ragel -e

# View installation path and copy Ragel.exe location
dir %localappdata%\Microsoft\WinGet\Links\
# Equivalent to:
%localappdata%\Microsoft\WinGet\Links\Ragel.exe -v
```

### Compiling agentxx
- Launch agentxx compilation. Boost and OpenSSL will be built from source if missing, and other dependencies will be downloaded and built by CMake:
```bat
cd {PROJECT_ROOT}
agent\script\windows_debug_build.bat
agent\build\windows-debug\exec\agentxx_cli
```
- For release compilation, run:
```bat
cd {PROJECT_ROOT}
agent\script\windows_release_build.bat
agent\build\windows-release\exec\agentxx_cli
```

## Artifact Layout

- Executables: `agent/build/{platform}-{mode}/exec/agentxx_cli.exe` / `agentxx_test.exe` / `agentxx_benchmark.exe`
- Plugin Shared Libraries (Standalone Dynamic Library Mode): `agent/build/{platform}-{mode}/exec/plugins/<plugin_name>/` (dispatched by directory when containing a `plugin.yaml` manifest)
- Shared Library (FFI): `agent/build/{platform}-{mode}/lib/libagentxx_shared.dll` (Exports C symbols; see `agent/lib/ffi_symbols.map`)

## LTO (link-time optimization) in Release builds
- Release builds enable LTO by default: MSVC uses `/GL` (compile) + `/LTCG` (link); GCC/Clang use `-flto`
- To compare or debug (for example when suspecting cross-module inlining), disable it with `-DAGENTXX_ENABLE_LTO=OFF`
- **Every** artifact participates in LTO (lib, plugins, client, test, the three base libraries and all dependencies) — no exceptions

### Symbol exports: hidden by default, only explicitly marked APIs are exported
- The `cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx` shared libraries no longer use CMake's
  `WINDOWS_EXPORT_ALL_SYMBOLS`; their public headers mark exported symbols with `UTILXX_BASE_API` /
  `UTILXX_API` / `PLUGINXX_API`, and anything unmarked stays unexported (statically linked
  third-party symbols and std template instantiations no longer leak):
  - building the shared library expands the macro to `dllexport`; static consumers get
    `CXX_UTILXX_BASE_STATIC` etc. from the target interface, so the macro becomes empty
    (no `dllimport`)
  - the same annotations serve MSVC and GCC/Clang (the latter expands to
    `__attribute__((visibility("default")))`)
  - measured on Windows Release: `libcxx_utilxx_base.dll` 3144 → 208 exports,
    `libcxx_utilxx.dll` 46163 → 119, `libcxx_pluginxx.dll` 1273 → 27, and a symbol-by-symbol
    comparison confirms no API declared in the public headers was lost
- Why this is required: `WINDOWS_EXPORT_ALL_SYMBOLS` parses every `.obj` symbol table to build the
  `.def`, while `/GL` (LTO) objects hold only compiler intermediate representation with no symbol
  table (dumpbin reports `File Type: ANONYMOUS OBJECT`) — the two are mutually exclusive. Explicit
  exports remove that conflict and let the linker trim internal symbols safely

### SIMD baseline for HyperScan
- User machines may sit at an SSE4.2 baseline (x86-64-v2) or lack AVX2/AVX-512 entirely, so
  HyperScan's fat runtime (multi-microarchitecture dispatch chosen at load time) is **off by
  default**; a compile-time baseline is used instead: `AGENTXX_HYPERSCAN_MARCH` (default
  `x86-64-v2`). The fat runtime renames per-variant symbols via `nm` + `objcopy --redefine-syms`,
  which cannot work on LTO objects (the two are mutually exclusive); with it off, HyperScan takes
  part in LTO as well
- To get runtime dispatch back, pass `-DAGENTXX_HYPERSCAN_FAT_RUNTIME=ON` (Linux only); HyperScan
  then falls back to a non-LTO build automatically

## Common Issues
- [FAQ for more issues](FAQ.md)

### Generation error: MSB3073 / unrecognized file format in 'xxx.obj, 0'
- Symptom: the `Auto build dll exports` step fails while linking a DLL; `cmake -E __create_def` cannot parse an object file
- Cause: the target enables both `WINDOWS_EXPORT_ALL_SYMBOLS` and `/GL` (LTO). `/GL` objects hold compiler
  intermediate representation with no symbol table, so CMake cannot generate the `.def` from them
- Fix: the two are mutually exclusive; pick one:
    - turn LTO off: add `-DAGENTXX_ENABLE_LTO=OFF`
    - switch that library to explicit exports (recommended: mark with `__declspec(dllexport)` and
      export nothing by default; this is what the three base libraries do via `UTILXX_BASE_API` /
      `UTILXX_API` / `PLUGINXX_API`)
    - strip LTO flags for that library's nested build only (see `agentxx_strip_lto_args` in the
      top-level `agent/CMakeLists.txt`; used only for HyperScan when the fat runtime is enabled)
    - strip LTO flags for that library's nested build only (what this project does for `cxx_utilxx*`,
      see `agentxx_strip_lto_args` in `agent/CMakeLists.txt`)

### Link Error: uchardet.lib(uchardet.obj) : error LNK2038
- MSVC-compiled libraries on Windows are split into Debug and Release versions, as well as static vs dynamic C++ runtime linking (4 configurations in total).
- This error occurs when a Release library is linked into a Debug build, or a Debug library is linked into a Release build.
- For uchardet, edit its `CMakeLists.txt` to remove or comment out the following block, then wipe the build cache and recompile:
```cmake
if (CMAKE_BUILD_TYPE MATCHES Debug)
    set(version_suffix .debug)
    add_compile_options("-fsanitize=address")
    add_link_options("-fsanitize=address")
endif (CMAKE_BUILD_TYPE MATCHES Debug)
```
- Certain libraries require defining `CMAKE_MSVC_RUNTIME_LIBRARY` and enabling `CMAKE_POLICY_DEFAULT_CMP0091=NEW` (requires CMake 3.16+). Example specifying dynamic CRT linking (if static CRT linking is desired, change `MultiThreaded$<$<CONFIG:Debug>:Debug>DLL` to `MultiThreaded$<$<CONFIG:Debug>:Debug>`):
```cmake
# If you can edit the project's CMakeLists.txt, add:
cmake_policy(SET CMP0091 NEW)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# If importing via dependency management, add to `CMAKE_ARGS`:
ExternalProject_Add(
  glob_repo
  SOURCE_DIR "path/to/glob/"
  CMAKE_ARGS
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
    "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW"
)
```

### Link Error: error C1128
- Simply add `/bigobj` to the compiler flags:
```cmake
if (MSVC)
	target_compile_options(your_target PRIVATE 
		"/bigobj"
	)
endif ()
```
