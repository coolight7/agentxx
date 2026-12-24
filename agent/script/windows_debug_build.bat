@echo off
rem set utf8
chcp 65001 > NUL
rem Tell the build chain that the console code page is UTF-8(65001).
rem CMake generates Directory.Build.targets which forces MSBuild CustomBuild
rem tasks to decode child-process output as UTF-8 (fix garbled CJK in nested builds).
rem NOTE: keep this batch file pure ASCII, multi-byte chars after chcp 65001 may
rem trigger cmd.exe batch file-pointer misalignment bug.
set AgentxxBuildConsoleCP=65001

rem NOTE: this file uses CRLF line endings on purpose: cmd.exe searches jump
rem targets by byte offset and misses labels in a long LF-only batch file
rem (seen as 'The system cannot find the batch label specified').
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
rem - all dirs are stored WITHOUT a trailing backslash (every use appends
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
set "build_dir=%src_dir%\build\windows-debug"
set "output_dir=%src_dir%\build\windows-debug-output"
if not exist "%build_dir%" mkdir "%build_dir%"
echo [paths] script=%script_dir%
echo [paths] src=%src_dir% build=%build_dir% output=%output_dir%

rem ===== arguments =====
rem Usage: windows_debug_build.bat [target ...] [--install] [--copy] [--list]
rem        windows_debug_build.bat --quick [lib|test|client ...] [--copy]
rem
rem - no target: full build, then install + copy exec to the output dir
rem   (same as before this option existed).
rem - with target(s): only those CMake targets are built, e.g.
rem     windows_debug_build.bat agentxx_test
rem     windows_debug_build.bat agentxx_test agentxx
rem   install and copy stay off unless --install / --copy is passed, because
rem   install needs every install rule's file to exist and a partial exec copy
rem   would mix old and new binaries.
rem - --quick drives the nested lib / test / client projects directly instead
rem   of going through the top-level ExternalProject targets. The top level
rem   re-runs cmake configure and install for ~40 dependency projects on every
rem   build (a no-op lib target measured ~35 min); the nested projects only
rem   compile what changed (~15 s no-op for the lib, ~30 s for the tests).
rem   --quick needs a build dir that was configured once by a normal build.
rem   Stages default to `lib test`; `lib` always runs when test or client is
rem   asked for, because both link the installed library.
rem - --list prints the targets that matter here and exits.
set "build_targets="
set "opt_install="
set "opt_copy="
set "opt_quick="
:parse_args
if "%~1"=="" goto args_done
if /i "%~1"=="--install" (
    set "opt_install=1"
    shift
    goto parse_args
)
if /i "%~1"=="--copy" (
    set "opt_copy=1"
    shift
    goto parse_args
)
if /i "%~1"=="--quick" (
    set "opt_quick=1"
    shift
    goto parse_args
)
if /i "%~1"=="--list" goto args_list
if /i "%~1"=="--help" goto args_list
if /i "%~1"=="-h" goto args_list
rem anything else is a CMake target name (or a stage name under --quick)
set "build_targets=%build_targets% %~1"
shift
goto parse_args

:args_list
echo [targets] agentxx_lib_repo    library only (top-level target; slow)
echo [targets] agentxx_test_repo   library + test executable (top-level target)
echo [targets] agentxx_client_repo library + client executable (top-level target)
echo [quick]   --quick lib        library only (~15 s when nothing changed)
echo [quick]   --quick           library + test executable (default)
echo [quick]   --quick all       library + test + client
echo [flags]   --install         also run cmake --install
echo [flags]   --copy            also copy exec to the output dir
exit /b 0

:args_done
rem strip the leading space the loop leaves behind
if defined build_targets set "build_targets=%build_targets:~1%"
if defined opt_quick goto args_quick_scope
if defined build_targets goto args_scope_targets
if not defined opt_install set "opt_install=1"
if not defined opt_copy set "opt_copy=1"
goto args_scope_ready
:args_scope_targets
if not defined opt_install set "opt_install=0"
if not defined opt_copy set "opt_copy=0"
goto args_scope_ready

:args_quick_scope
rem stage flags: lib / test / client; default = lib + test
set "q_lib="
set "q_test="
set "q_client="
if not defined build_targets (
    set "build_targets=lib test"
)
for %%T in (%build_targets%) do (
    if /i "%%T"=="lib" set "q_lib=1"
    if /i "%%T"=="test" set "q_test=1"
    if /i "%%T"=="client" set "q_client=1"
    if /i "%%T"=="all" (
        set "q_lib=1"
        set "q_test=1"
        set "q_client=1"
    )
)
rem Test project links the installed agentxx_client_static when client tests are
rem enabled; rebuild/install the client project first in that case.
if defined q_test if not defined q_client (
    if exist "%build_dir%\agentxx_test_repo-prefix\src\agentxx_test_repo-build\CMakeCache.txt" (
        findstr /R /C:"^AGENTXX_BUILD_CLIENT:.*=ON" "%build_dir%\agentxx_test_repo-prefix\src\agentxx_test_repo-build\CMakeCache.txt" >NUL 2>&1
        if not errorlevel 1 set "q_client=1"
    )
)
if not defined q_lib if defined q_test set "q_lib=1"
if not defined q_lib if defined q_client set "q_lib=1"
if not defined q_lib if not defined q_test if not defined q_client (
    echo [quick] no known stage in "%build_targets%" ^(use lib / test / client / all^)
    exit /b 1
)
set "opt_install=0"
if not defined opt_copy set "opt_copy=0"
echo [quick] stages lib=%q_lib% test=%q_test% client=%q_client% copy=%opt_copy%

goto args_scope_ready

:args_scope_ready
if defined opt_quick goto scope_echo_quick
if defined build_targets (
    echo [scope] targets=%build_targets% install=%opt_install% copy=%opt_copy%
) else (
    echo [scope] full build install=%opt_install% copy=%opt_copy%
)
goto scope_echo_done
:scope_echo_quick
echo [scope] quick nested build
:scope_echo_done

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
rem artifact check live in deps\win_env.ps1 (shared with the release bat):
rem exit code 2 = pre-check failed (reason already printed), 1 = prepare failed
powershell -NoProfile -ExecutionPolicy Bypass -File "%script_dir%\deps\win_env.ps1" ensure-deps Debug "%src_dir%\third_party"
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
    if exist "%src_dir%\third_party\boost-windows-build-debug\" (
        set "BOOST_ROOT=%src_dir%\third_party\boost-windows-build-debug"
    )
)
if not defined OPENSSL_ROOT_DIR (
    if exist "%src_dir%\third_party\OpenSSL-windows-build\" (
        set "OPENSSL_ROOT_DIR=%src_dir%\third_party\OpenSSL-windows-build"
    )
)

rem Common switches come from the CMake build profile
rem (agent/cmake/agentxx_build_profile.cmake: AGENTXX_BUILD_PROFILE=windows-debug).
rem Optional env overrides:
rem   AGENTXX_ENABLE_MIMALLOC=ON        enable mimalloc
rem   AGENTXX_MIMALLOC_LINK=STATIC     link the static mimalloc library
set "AGENTXX_EXTRA_CMAKE_ARGS="
if defined AGENTXX_ENABLE_HYPERSCAN set "AGENTXX_EXTRA_CMAKE_ARGS=%AGENTXX_EXTRA_CMAKE_ARGS% -DAGENTXX_ENABLE_HYPERSCAN=%AGENTXX_ENABLE_HYPERSCAN%"
if defined AGENTXX_ENABLE_MIMALLOC set "AGENTXX_EXTRA_CMAKE_ARGS=%AGENTXX_EXTRA_CMAKE_ARGS% -DAGENTXX_ENABLE_MIMALLOC=%AGENTXX_ENABLE_MIMALLOC%"
if defined AGENTXX_MIMALLOC_LINK set "AGENTXX_EXTRA_CMAKE_ARGS=%AGENTXX_EXTRA_CMAKE_ARGS% -DAGENTXX_MIMALLOC_LINK=%AGENTXX_MIMALLOC_LINK%"
echo [version] Agentxx version: %AGENTXX_VERSION%

cmake -DAGENTXX_BUILD_PROFILE=windows-debug ^
    -DAGENTXX_VERSION="%AGENTXX_VERSION%" ^
    %AGENTXX_EXTRA_CMAKE_ARGS% ^
    -DBOOST_ROOT="%BOOST_ROOT%" ^
    -DOPENSSL_ROOT_DIR="%OPENSSL_ROOT_DIR%" ^
    -DCMAKE_CONFIGURATION_TYPES=Debug ^
    -DCMAKE_SYSTEM_PROCESSOR=AMD64 ^
    -A x64 -B %build_dir% -S %src_dir%

if %ERRORLEVEL% neq 0 (
    echo cmake config failed!
    exit /b 1
)

rem parallel build jobs: AGENTXX_BUILD_PARALLEL (default = core count, min 4)
rem was computed by deps\win_env.ps1 into the env file, so it is defined here
rem - MSBuild /m:N parallelizes across projects; each lib/client/test source is
rem   split into several object projects (AGENTXX_MSVC_SPLIT_OBJECTS) so the
rem   compile stage actually uses all cores

if defined opt_quick goto quick_build

if defined build_targets goto build_targets_only
cmake --build "%build_dir%" --config Debug --parallel %AGENTXX_BUILD_PARALLEL%
if %ERRORLEVEL% neq 0 (
    echo cmake build failed!
    exit /b 1
)
goto build_done
:build_targets_only
cmake --build "%build_dir%" --config Debug --parallel %AGENTXX_BUILD_PARALLEL% --target %build_targets%
if %ERRORLEVEL% neq 0 (
    echo cmake build failed ^(targets: %build_targets%^)!
    exit /b 1
)
:build_done

if "%opt_install%"=="0" goto install_skipped
cmake --install "%build_dir%" --config Debug
if %ERRORLEVEL% neq 0 (
    echo cmake install failed!
    exit /b 1
)
goto install_done
:install_skipped
echo [install] skipped
:install_done

rem Copy the exe to the output dir. Failure (e.g. target file locked by a
rem running process / output dir missing) is only reported, and does NOT fail
rem the build, because the compiled artifact in %build_dir% is already valid.
rem NOTE: keep ASCII only - multi-byte chars break cmd.exe batch parsing.
if "%opt_copy%"=="0" goto copy_skipped
xcopy /E /I /H /Y "%build_dir%\exec" "%output_dir%" >NUL 2>&1
if errorlevel 1 echo copy `exec` to "%output_dir%" failed (ignored)
goto copy_done
:copy_skipped
echo [copy] skipped
:copy_done
rem the full build ends here; without this the flow falls through into the
rem --quick section below (which then runs with no stage selected)
exit /b 0

rem ===== quick nested build (--quick) =====
rem Same three projects the top level drives, but called directly, so the ~40
rem dependency ExternalProjects (each re-running cmake configure and install)
rem are skipped.
rem Order matters: the test and client projects compile against the headers and
rem import libraries in the install prefix, so the library is built and
rem installed first; the test project also links agentxx_client_static, so the
rem client project is built and installed before the test project.
:quick_build
set "nested_lib=%build_dir%\agentxx_lib_repo-prefix\src\agentxx_lib_repo-build"
set "nested_test=%build_dir%\agentxx_test_repo-prefix\src\agentxx_test_repo-build"
set "nested_client=%build_dir%\agentxx_client_repo-prefix\src\agentxx_client_repo-build"
if not exist "%nested_lib%\CMakeCache.txt" (
    echo [quick] nested projects are not configured yet, run one normal build first
    exit /b 1
)

if not "%q_lib%"=="1" goto quick_lib_done
echo [quick] library build
cmake --build "%nested_lib%" --config Debug --parallel %AGENTXX_BUILD_PARALLEL%
if errorlevel 1 (
    echo [quick] library build failed!
    exit /b 1
)
echo [quick] library install
cmake --install "%nested_lib%" --config Debug > "%TEMP%\agentxx_quick_install.log" 2>&1
if errorlevel 1 (
    echo [quick] library install failed, tail of the log:
    powershell -NoProfile -Command "Get-Content -LiteralPath '%TEMP%\agentxx_quick_install.log' -Tail 20"
    exit /b 1
)
:quick_lib_done

if not "%q_client%"=="1" goto quick_client_done
if not exist "%nested_client%\CMakeCache.txt" (
    echo [quick] nested client project is not configured yet, run one normal build first
    exit /b 1
)
echo [quick] client build
cmake --build "%nested_client%" --config Debug --parallel %AGENTXX_BUILD_PARALLEL%
if errorlevel 1 (
    echo [quick] client build failed!
    exit /b 1
)
cmake --install "%nested_client%" --config Debug > "%TEMP%\agentxx_quick_install.log" 2>&1
if errorlevel 1 (
    echo [quick] client install failed, tail of the log:
    powershell -NoProfile -Command "Get-Content -LiteralPath '%TEMP%\agentxx_quick_install.log' -Tail 20"
    exit /b 1
)
:quick_client_done

if not "%q_test%"=="1" goto quick_test_done
if not exist "%nested_test%\CMakeCache.txt" (
    echo [quick] nested test project is not configured yet, run one normal build first
    exit /b 1
)
echo [quick] test build
cmake --build "%nested_test%" --config Debug --parallel %AGENTXX_BUILD_PARALLEL%
if errorlevel 1 (
    echo [quick] test build failed!
    exit /b 1
)
rem install so the exe and the test support plugins land in the exec dir, which
rem is where the build output (and the usual test command) expects them
cmake --install "%nested_test%" --config Debug > "%TEMP%\agentxx_quick_install.log" 2>&1
if errorlevel 1 (
    echo [quick] test install failed, tail of the log:
    powershell -NoProfile -Command "Get-Content -LiteralPath '%TEMP%\agentxx_quick_install.log' -Tail 20"
    exit /b 1
)
:quick_test_done

if "%opt_copy%"=="0" goto quick_done
xcopy /E /I /H /Y "%build_dir%\exec" "%output_dir%" >NUL 2>&1
if errorlevel 1 echo copy `exec` to "%output_dir%" failed (ignored)
:quick_done
echo [quick] finished, test exe: %nested_test%\Debug\agentxx_test.exe
exit /b 0