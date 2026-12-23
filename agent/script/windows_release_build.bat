@echo off
rem set utf8
chcp 65001 > NUL
rem Tell the build chain that the console code page is UTF-8(65001).
rem CMake generates Directory.Build.targets which forces MSBuild CustomBuild
rem tasks to decode child-process output as UTF-8 (fix garbled CJK in nested builds).
rem NOTE: keep this batch file pure ASCII, multi-byte chars after chcp 65001 may
rem trigger cmd.exe batch file-pointer misalignment bug.
set AgentxxBuildConsoleCP=65001

rem ===== resolve absolute paths: script dir / source root / build dir =====
rem - %~dp0 already carries the drive, so derive every path from it instead of
rem   from the caller's %CD%
rem - normalize through pushd + %CD% (NOT a plain `cd`): `cd D:\dir` executed
rem   while the current drive is C: only changes D:'s current directory and
rem   leaves %CD% on C:, so the old code stored e.g. C:\Windows\System32 and
rem   then wrongly reported the Boost/OpenSSL/ragel artifacts as missing and
rem   lost the directory of prepare_windows_deps.ps1
rem - a UNC script path (\\server\share\...) is kept verbatim: pushd maps a
rem   temporary drive letter which popd releases again
rem - all three dirs are stored WITHOUT a trailing backslash (every use appends
rem   `\...` explicitly), which also avoids the trailing-backslash/quote pitfall
rem   described next to the BOOST_ROOT assignment below
set "script_dir=%~dp0"
set "script_drive=%~d0"
if not "%script_drive:~1,1%"==":" goto paths_verbatim
pushd "%script_dir%"
set "script_dir=%CD%"
popd
pushd "%script_dir%\.."
set "src_dir=%CD%"
popd
goto paths_ready
:paths_verbatim
set "script_dir=%script_dir:~0,-1%"
set "src_dir=%script_dir%\.."
:paths_ready
set "script_drive="
set "build_dir=%src_dir%\build\windows-release"
if not exist "%build_dir%" mkdir "%build_dir%"
echo [paths] script=%script_dir%
echo [paths] src=%src_dir% build=%build_dir%

rem MSVC output english, vcpkg integration off (VCPKG_ROOT= and
rem VCPkgLocalAppDataDisabled=1: without them MSBuild auto-imports
rem vcpkg.targets for every project and runs the applocal.ps1 DLL-gathering
rem step), WinGet Links on PATH (ragel fallback) and AGENTXX_BUILD_PARALLEL
rem (default = core count, min 4): all computed by deps\win_env.ps1, shared
rem with the other Windows scripts.
set "AGENTXX_ENV_FILE=%TEMP%\agentxx_windows_env_%RANDOM%%RANDOM%.cmd"
powershell -NoProfile -ExecutionPolicy Bypass -File "%script_dir%\deps\win_env.ps1" env "%AGENTXX_ENV_FILE%"
if errorlevel 1 (
    echo [env] failed to write %AGENTXX_ENV_FILE%
    exit /b 1
)
call "%AGENTXX_ENV_FILE%"
del "%AGENTXX_ENV_FILE%" >nul 2>&1

rem ===== Hermetic deps: self-build/fetch Boost/OpenSSL/ragel (not system installs) =====
rem - SKIP: set AGENTXX_SKIP_AUTO_DEPS=1 to disable auto-fetch (then the dirs
rem   below must already exist, else cmake fails with a clear message)
rem - Prebuilt dirs under third_party are reused automatically when present.
rem - OpenSSL is downloaded as slproweb Win64 prebuilt installer (no perl).
rem - The ps1 is pure ASCII; output goes through powershell stdout.
if "%AGENTXX_SKIP_AUTO_DEPS%"=="1" goto deps_skip_all
rem pre-check (cmake, git, Visual Studio via vswhere / dir scan) and dependency
rem artifact check live in deps\win_env.ps1 (shared with the debug bat):
rem exit code 2 = pre-check failed (reason already printed), 1 = prepare failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%script_dir%\deps\win_env.ps1" ensure-deps Release "%src_dir%\third_party"
if errorlevel 2 exit /b 1
if errorlevel 1 (
    echo [deps] auto deps failed ^(AGENTXX_SKIP_AUTO_DEPS=1 to skip^)
    exit /b 1
)
:deps_skip_all
rem NOTE: assign WITHOUT a trailing backslash: `set "VAR=...\dir\"` makes the
rem closing quote part of the value (cmd pairs the quotes), corrupting the
rem later -DBOOST_ROOT=... expansion (seen as `debug" -DOPENSSL_ROOT_DIR=...`).
if not defined BOOST_ROOT (
    if exist "%src_dir%\third_party\boost-windows-build-release\" (
        set "BOOST_ROOT=%src_dir%\third_party\boost-windows-build-release"
    )
)
if not defined OPENSSL_ROOT_DIR (
    if exist "%src_dir%\third_party\OpenSSL-windows-build\" (
        set "OPENSSL_ROOT_DIR=%src_dir%\third_party\OpenSSL-windows-build"
    )
)

rem ===== Read unified version (agent/VERSION) =====
if not defined AGENTXX_VERSION (
    if exist "%src_dir%\VERSION" (
        set /p AGENTXX_VERSION=<"%src_dir%\VERSION"
    ) else if exist "%src_dir%\..\VERSION" (
        set /p AGENTXX_VERSION=<"%src_dir%\..\VERSION"
    )
)
if not defined AGENTXX_VERSION set "AGENTXX_VERSION=0.1.0"
echo [version] Agentxx version: %AGENTXX_VERSION%

rem mimalloc (OFF by default; set AGENTXX_ENABLE_MIMALLOC=ON to enable):
rem - AGENTXX_ENABLE_MIMALLOC=ON      enable mimalloc (long-context runs cost
rem   clearly more resident memory, see docs/zh-cn/design/benchmark.md section 10)
rem - AGENTXX_MIMALLOC_LINK=SHARED    link mimalloc.dll instead of the static lib
if not defined AGENTXX_ENABLE_MIMALLOC set "AGENTXX_ENABLE_MIMALLOC=OFF"
if not defined AGENTXX_MIMALLOC_LINK set "AGENTXX_MIMALLOC_LINK=SHARED"

cmake -DAGENTXX_VERSION="%AGENTXX_VERSION%" ^
    -DAGENTXX_BUILD_CLIENT=ON ^
    -DAGENTXX_BUILD_TEST=ON ^
    -DAGENTXX_BUILD_BENCHMARK=ON ^
    -DAGENTXX_ENABLE_HYPERSCAN=ON ^
    -DAGENTXX_ENABLE_BOOST_PROCESS=ON ^
    -DAGENTXX_ENABLE_MIMALLOC="%AGENTXX_ENABLE_MIMALLOC%" ^
    -DAGENTXX_MIMALLOC_LINK="%AGENTXX_MIMALLOC_LINK%" ^
    -DBOOST_ROOT="%BOOST_ROOT%" ^
    -DOPENSSL_ROOT_DIR="%OPENSSL_ROOT_DIR%" ^
    -DXX_IS_RELEASE_D=1 ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DCMAKE_CONFIGURATION_TYPES=Release ^
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON ^
    -DCMAKE_SYSTEM_PROCESSOR=AMD64 ^
    -A x64 -B %build_dir% -S %src_dir%

if %ERRORLEVEL% neq 0 (
    echo cmake config failed!
    exit /b 1
)

rem parallel build jobs: AGENTXX_BUILD_PARALLEL (default = core count, min 4)
rem was computed by deps\win_env.ps1 into the env file, so it is defined here

cmake --build "%build_dir%" --config Release --parallel %AGENTXX_BUILD_PARALLEL%
if %ERRORLEVEL% neq 0 (
    echo cmake build failed!
    exit /b 1
)

cmake --install "%build_dir%" --config Release
if %ERRORLEVEL% neq 0 (
    echo cmake install failed!
    exit /b 1
)

rem ===== Bundle MSVC runtime DLLs to exec (release redist) =====
rem - client CMakeLists install TARGETS agentxx DESTINATION
rem   AGENTXX_EXEC_INSTALL_PREFIX (exec/); exe uses /MD dynamic CRT,
rem   needs VC Redist alongside for clean Win10+ machines without VS.
rem - UCRT (ucrtbase/api-ms-win-*) is inbox on Win10+, do NOT bundle.
rem - Skip when AGENTXX_SKIP_BUNDLE_RUNTIME=1
if "%AGENTXX_SKIP_BUNDLE_RUNTIME%"=="1" goto bundle_runtime_done
rem AGENTXX_CRT_SRC is found by deps\win_env.ps1 (env action: VCToolsRedistDir,
rem then vswhere, then a directory scan of both ProgramFiles roots) and arrives
rem in the env file; no VS discovery is duplicated here
if not defined AGENTXX_CRT_SRC (
  echo WARNING: MSVC CRT dir not found, skip bundling runtime DLLs
  goto bundle_runtime_done
)
echo [runtime] bundle MSVC CRT from "%AGENTXX_CRT_SRC%" to "%build_dir%\exec\"
copy /Y "%AGENTXX_CRT_SRC%\msvcp140*.dll" "%build_dir%\exec\" >NUL 2>&1
copy /Y "%AGENTXX_CRT_SRC%\vcruntime140*.dll" "%build_dir%\exec\" >NUL 2>&1
copy /Y "%AGENTXX_CRT_SRC%\concrt140.dll" "%build_dir%\exec\" >NUL 2>&1
if not exist "%build_dir%\exec\vcruntime140.dll" echo WARNING: vcruntime140.dll not bundled (ignored)
if not exist "%build_dir%\exec\msvcp140.dll" echo WARNING: msvcp140.dll not bundled (ignored)
set "AGENTXX_CRT_SRC="
:bundle_runtime_done

rem ===== Startup smoke check: the release output must actually run =====
rem - Release builds link with LTCG (/GL + /LTCG) and the linker caches its code
rem   generation in <IntDir><TargetName>.iobj (/LTCGOUT). If that cache is stale
rem   or mixed with inputs whose data layout changed, the linked image can end up
rem   self-inconsistent (code refers to a table that holds other data); loading a
rem   plugin then calls a garbage function pointer. The link itself reports
rem   success, so the breakage is only visible when the program runs.
rem - `--dump-config` initializes libagentxx plus every configured plugin and then
rem   exits; a crash (or non-zero exit) here means the fresh output is not usable.
rem - Skip when AGENTXX_SKIP_SMOKE=1
if "%AGENTXX_SKIP_SMOKE%"=="1" goto smoke_done
if defined TEMP (set "AGENTXX_SMOKE_DIR=%TEMP%\agentxx-release-smoke") else (set "AGENTXX_SMOKE_DIR=%TMP%\agentxx-release-smoke")
if not exist "%AGENTXX_SMOKE_DIR%\" mkdir "%AGENTXX_SMOKE_DIR%" >NUL 2>&1
pushd "%AGENTXX_SMOKE_DIR%"
"%build_dir%\exec\agentxx.exe" --dump-config >NUL 2>&1
set "AGENTXX_SMOKE_RC=%ERRORLEVEL%"
popd
if not "%AGENTXX_SMOKE_RC%"=="0" (
    echo [test] agentxx --dump-config failed: exit=%AGENTXX_SMOKE_RC%
    echo [test] the release output does not run; a broken plugin DLL is the usual cause
    echo [test] delete the stale LTCG caches and relink, then rebuild: del /S /Q "%build_dir%\*.iobj"
    exit /b 1
)
echo [test] agentxx starts and loads plugins OK
:smoke_done

rem ===== Archive release package (AGENTXX_PACKAGE_RELEASE=1 auto pack) =====
if "%AGENTXX_PACKAGE_RELEASE%"=="1" (
    if not exist "%src_dir%\build\dist\" mkdir "%src_dir%\build\dist\"
    echo [package] Packing release archive -> "%src_dir%\build\dist\agentxx-v%AGENTXX_VERSION%-windows-x86_64.zip"
    powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path '%build_dir%\exec\*' -DestinationPath '%src_dir%\build\dist\agentxx-v%AGENTXX_VERSION%-windows-x86_64.zip' -Force"
    echo [package] Done!
)