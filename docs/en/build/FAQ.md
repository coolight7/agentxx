# Frequently Asked Questions

> Translation base: docs/zh-cn/build/FAQ.md (2026-12-01).

## Compiler crash: GCC internal compiler error (ICE)

- GCC itself crashed; simply rebuild.
- Or reduce the parallel job count in the build script. Sometimes the cause is out of memory or
  actually faulty memory hardware (often seen when mixing memory modules).
- If repeated builds fail, the code may indeed be wrong. Try building with MSVC or Clang on Windows,
  and inspect the file that was being compiled when the compiler crashed.

## The code was changed but the program still behaves the same

- Some tools run `make` with an explicit target but never install, so the program you run may still
  be the old executable. Run the build script under `agent/script/` manually and try again.

## Boost static libraries with fPIC

Add `cflags=-fPIC cxxflags=-fPIC`:

```sh
cd boost/

# Clear the build cache
./b2 --clean-all
rm -rf bin.v2

./b2 cflags=-fPIC cxxflags=-fPIC {original arguments}
```

## ExternalProject or FetchContent for a new dependency

- Prefer `ExternalProject`. `FetchContent` works too, but they run at different times: a library
  imported by `FetchContent` (configure time) cannot find libraries imported by `ExternalProject`
  (build time) through `find_package`.
- Using `FetchContent` everywhere was tried. It inherits variables from the main project, which is
  convenient for cross-platform and cross-compilation, but it does not support non-CMake projects and
  gives too little control over install and build details. The project therefore uses
  `ExternalProject`.

## Incremental builds stop working

When the same file is rebuilt on every Windows build, check these three things first:

1. **vcpkg user-wide integration**: `%LOCALAPPDATA%\vcpkg\vcpkg.user.props` / `.targets`, written by
   `vcpkg integrate install`, adds compile and link arguments to every project depending on the
   environment variables `VCPkgLocalAppDataDisabled` / `VcpkgEnabled`. The command line of a build
   started by a script then differs from one started by `cmake --build` in a terminal or IDE, MSVC
   FileTracker decides the sources are out of date, and everything is rebuilt starting from the
   dependency libraries. The top-level `agent/CMakeLists.txt` now writes
   `{build}/Directory.Build.props` to disable vcpkg for the build tree, so every entry point uses the
   same command line and no manual environment switching is needed.
2. **`/FS` `/MP`**: a duplicated `/FS` on the command line breaks FileTracker in VS18/MSVC 14.51 (the
   child compiler does not write per-file tracking records), so every build recompiles everything.
   The project does not use either option (arguments passed through several CMake layers easily
   duplicate). Do not use `/p:UseMultiToolTask=true` as a workaround either: it implies `/FS`.
3. **Parallel compilation inside one project**: the VS generator does not compile files of one
   `.vcxproj` in parallel; `cmake --build --parallel N` only parallelizes across projects. The
   sources of lib/test/client are split by `agent/cmake/agentxx_split_sources.cmake` into multiple
   OBJECT projects with at most 8 sources each (`AGENTXX_MSVC_SPLIT_OBJECTS`, default ON, MSVC only).
   Measured full rebuild: lib 861 s → 194 s, test 1510 s → 317 s.

Two more fixed settings: `CMAKE_CXX_SCAN_FOR_MODULES=OFF` (the project does not use C++20 modules,
but the VS generator scans for them on every build, costing about 10 s) and PCH enabled for MSVC as
well (`AGENTXX_ENABLE_PCH`, precompiling only std / fmt / asio / boost.exception headers).

## A library header changed but tests or the client behave the same

`agent/test` and `agent/client` use `find_package(agentxx_static)` and therefore the headers in the
install prefix `{build}/agentxx-project-install/include`. Building only the inner
`agentxx_test_repo-...-build` / `agentxx_client_repo-...-build` directories keeps using the previous
headers, which shows up as "test assertions do not match the source" (for example, a compatibility
branch that was removed is still active). Two correct approaches:

- build the **top-level** build directory (it refreshes the lib install step first);
- or build `agentxx_static` in the inner lib build directory, then
  `cmake --install <lib-build> --config Debug`.

## Plugin dynamic libraries are not updated

Plugin dynamic libraries are not produced by the top-level ALL build (`plugins/` is a subproject of
lib). After changing plugin sources or bumping the plugin API generation, name the plugin targets in
the **inner lib build directory**; otherwise `exec/plugins` still contains the previous library
("plugin API version too low" or a refused load at runtime). Use the scripts:

```bash
pwsh -NoProfile -File agent/script/build_plugins.ps1            # Windows, all plugins
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_math
agent/script/build_plugins.sh --list                            # Linux / macOS
```

Only one plugin build may run in a build directory at a time (the script records its pid in
`.build_plugins.lock`). If another build is running it exits with code `3` instead of letting two
MSBuild processes wait on each other in the same project.

## agentxx_cli is running and the DLL is locked

- On Windows the build script cannot overwrite the binary while the program is running.
- On Linux overwriting works, but it can crash the running program (segmentation fault).
- A failed copy of `agentxx_cli` at the end of a Windows build does not affect the programs and tests
  in `windows-debug`. Do not kill the running process for it.
