# =============================================================================
# agentxx Windows build environment helpers (shared by bat / ps1 entry scripts)
#
# - vcpkg integration off, MSVC English output, WinGet Links on PATH
# - build parallelism default (AGENTXX_BUILD_PARALLEL -> NUMBER_OF_PROCESSORS, min 4)
# - Visual Studio discovery (vswhere first, directory scan fallback)
# - MSVC CRT redist directory (used when bundling runtime DLLs)
# - dependency artifact check (Boost / OpenSSL / ragel) + prepare_windows_deps.ps1
#
# Dot-source for the functions (no arguments needed, no param block so it never
# overwrites caller variables such as $SrcDir / $Mode):
#   . agent/script/deps/win_env.ps1
#
# Command-line use (windows_debug_build.bat / windows_release_build.bat):
#   ... -File deps\win_env.ps1 env <file.cmd>
#       writes the `set "NAME=value"` lines for the build environment;
#       the caller runs `call <file.cmd>` and deletes it
#   ... -File deps\win_env.ps1 ensure-deps Debug|Release <third_party>
#       pre-checks cmake / git / Visual Studio, then runs prepare_windows_deps.ps1
#       when Boost / OpenSSL / ragel artifacts are missing
#       exit code: 0 ok, 2 pre-check failed, 1 dependency prepare failed
#   ... -File deps\win_env.ps1 check-deps Debug|Release <third_party>
#       only reports missing artifacts (exit code 0 / 1)
#
# Keep this file pure ASCII: the build bats call it with Windows PowerShell 5.1,
# which reads BOM-less files in the system code page.
# =============================================================================

function Get-AgentxxVsInstallPath {
    $pf86 = ${env:ProgramFiles(x86)}
    $candidates = @()
    if ($pf86) { $candidates += (Join-Path $pf86 "Microsoft Visual Studio\Installer\vswhere.exe") }
    if ($env:ProgramFiles) { $candidates += (Join-Path $env:ProgramFiles "Microsoft Visual Studio\Installer\vswhere.exe") }
    foreach ($vswhere in $candidates) {
        if (-not (Test-Path -LiteralPath $vswhere)) { continue }
        $argSets = @(
            @("-latest", "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"),
            @("-latest", "-property", "installationPath")
        )
        foreach ($argSet in $argSets) {
            $found = & $vswhere @argSet 2>$null
            if ($found) {
                $path = ("$found" -split "`r?`n")[0].Trim()
                if ($path -and (Test-Path -LiteralPath $path)) { return $path }
            }
        }
    }
    return ""
}

function Get-AgentxxVsDevCmdPath {
    $install = Get-AgentxxVsInstallPath
    if ($install) {
        $dev = Join-Path $install "Common7\Tools\VsDevCmd.bat"
        if (Test-Path -LiteralPath $dev) { return $dev }
    }
    # fallback: scan "<pf>\Microsoft Visual Studio\<ver>\<edition>\Common7\Tools\"
    # (VS2022/2026 install under ProgramFiles, VS2019 under ProgramFiles(x86))
    foreach ($pf in @($env:ProgramFiles, ${env:ProgramFiles(x86)})) {
        if (-not $pf) { continue }
        $vsRoot = Join-Path $pf "Microsoft Visual Studio"
        if (-not (Test-Path -LiteralPath $vsRoot)) { continue }
        foreach ($ver in Get-ChildItem -LiteralPath $vsRoot -Directory -ErrorAction SilentlyContinue) {
            foreach ($ed in Get-ChildItem -LiteralPath $ver.FullName -Directory -ErrorAction SilentlyContinue) {
                $dev = Join-Path $ed.FullName "Common7\Tools\VsDevCmd.bat"
                if (Test-Path -LiteralPath $dev) { return $dev }
            }
        }
    }
    return ""
}

function Get-AgentxxCrtRedistDir {
    # 1) VCToolsRedistDir (set when the caller already runs inside VsDevCmd)
    if ($env:VCToolsRedistDir) {
        $hits = @(Get-ChildItem -Path (Join-Path $env:VCToolsRedistDir "x64\Microsoft.VC*.CRT") -Directory -ErrorAction SilentlyContinue)
        if ($hits.Count -gt 0) { return $hits[$hits.Count - 1].FullName }
    }
    # 2) the Visual Studio install found by vswhere / directory scan
    $install = Get-AgentxxVsInstallPath
    if ($install) {
        $hits = @(Get-ChildItem -Path (Join-Path $install "VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT") -Directory -ErrorAction SilentlyContinue)
        if ($hits.Count -gt 0) { return $hits[$hits.Count - 1].FullName }
    }
    # 3) scan both ProgramFiles roots (no hard-coded version / edition)
    foreach ($pf in @($env:ProgramFiles, ${env:ProgramFiles(x86)})) {
        if (-not $pf) { continue }
        $vsRoot = Join-Path $pf "Microsoft Visual Studio"
        if (-not (Test-Path -LiteralPath $vsRoot)) { continue }
        $hits = @(Get-ChildItem -Path (Join-Path $vsRoot "*\*\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT") -Directory -ErrorAction SilentlyContinue)
        if ($hits.Count -gt 0) { return $hits[$hits.Count - 1].FullName }
    }
    return ""
}

function Get-AgentxxBuildParallel {
    param([int]$Minimum = 4)
    $value = 0
    if ($env:AGENTXX_BUILD_PARALLEL) {
        [void][int]::TryParse($env:AGENTXX_BUILD_PARALLEL, [ref]$value)
    }
    if ($value -le 0 -and $env:NUMBER_OF_PROCESSORS) {
        [void][int]::TryParse($env:NUMBER_OF_PROCESSORS, [ref]$value)
    }
    if ($value -le 0) { $value = $Minimum }
    if ($value -lt $Minimum) { $value = $Minimum }
    return $value
}

function Set-AgentxxWindowsBuildEnv {
    # Disable vcpkg entirely: the project builds all deps from third_party
    # sources. VCPKG_ROOT= turns off CMake toolchain integration;
    # VCPkgLocalAppDataDisabled=1 turns off the user-level MSBuild integration
    # installed by `vcpkg integrate install`.
    $env:VCPKG_ROOT = ""
    $env:VCPkgLocalAppDataDisabled = "1"
    if (-not $env:VSLANG) { $env:VSLANG = "1033" }
    $links = ""
    if ($env:LOCALAPPDATA) { $links = Join-Path $env:LOCALAPPDATA "Microsoft\WinGet\Links" }
    if ($links -and (Test-Path -LiteralPath $links)) {
        $parts = @($env:PATH -split ";")
        if ($parts -notcontains $links) { $env:PATH = $env:PATH + ";" + $links }
    }
}

function Get-AgentxxEnvLines {
    $lines = @()
    $lines += 'set "VSLANG=1033"'
    $lines += 'set "VCPKG_ROOT="'
    $lines += 'set "VCPkgLocalAppDataDisabled=1"'
    $links = ""
    if ($env:LOCALAPPDATA) { $links = Join-Path $env:LOCALAPPDATA "Microsoft\WinGet\Links" }
    if ($links -and (Test-Path -LiteralPath $links)) {
        $lines += 'set "PATH=%PATH%;' + $links + '"'
    }
    $lines += 'set "AGENTXX_BUILD_PARALLEL=' + (Get-AgentxxBuildParallel) + '"'
    $crt = Get-AgentxxCrtRedistDir
    if ($crt) { $lines += 'set "AGENTXX_CRT_SRC=' + $crt + '"' }
    # Version: reuse AGENTXX_VERSION from the caller, else read agent/VERSION
    # (fallback: repository root VERSION), same lookup as the shell scripts.
    $version = $env:AGENTXX_VERSION
    if (-not $version) {
        $agentDir = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
        foreach ($candidate in @((Join-Path $agentDir "VERSION"), (Join-Path (Split-Path -Parent $agentDir) "VERSION"))) {
            if (Test-Path -LiteralPath $candidate) {
                $line = Get-Content -LiteralPath $candidate -TotalCount 1
                if ($line) { $version = ("$line").Trim() }
                if ($version) { break }
            }
        }
    }
    if (-not $version) { $version = "0.1.0" }
    $lines += 'set "AGENTXX_VERSION=' + $version + '"'
    return $lines
}

function Get-AgentxxMissingDeps {
    param([string]$DepSrcDir, [ValidateSet("Debug", "Release")][string]$DepMode = "Debug")
    $missing = @()
    $variant = "release"
    if ($DepMode -eq "Debug") { $variant = "debug" }
    if (-not (Test-Path -LiteralPath (Join-Path $DepSrcDir "boost-windows-build-$variant\include\boost\version.hpp"))) {
        $missing += "boost"
    }
    if (-not (Test-Path -LiteralPath (Join-Path $DepSrcDir "OpenSSL-windows-build\include\openssl\opensslv.h"))) {
        $missing += "openssl"
    }
    # hyperscan needs ragel; when missing let prepare_windows_deps.ps1 fetch/stage it
    if ($env:AGENTXX_ENABLE_HYPERSCAN -ne "OFF") {
        if (-not (Get-Command ragel -ErrorAction SilentlyContinue)) { $missing += "ragel" }
    }
    return $missing
}

function Get-AgentxxPrecheckError {
    if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
        return "[env] cmake not found, install from https://cmake.org/download/"
    }
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
        return "[env] git not found (needed to fetch boost sources if missing)"
    }
    if (-not (Get-AgentxxVsDevCmdPath)) {
        return "[env] Visual Studio with MSVC not found (need VsDevCmd.bat, VS2022+ recommended)"
    }
    return ""
}

if ($MyInvocation.InvocationName -ne "." -and $args.Count -gt 0) {
    $actionName = ("$($args[0])").ToLowerInvariant()
    if ($actionName -eq "env") {
        if ($args.Count -lt 2) {
            Write-Host "[win_env] usage: win_env.ps1 env <file.cmd>"
            exit 2
        }
        $lines = @(Get-AgentxxEnvLines)
        [IO.File]::WriteAllLines("$($args[1])", $lines, (New-Object Text.UTF8Encoding $false))
        exit 0
    }
    if ($actionName -ne "ensure-deps" -and $actionName -ne "check-deps") {
        Write-Host "[win_env] unknown action: $actionName (env / ensure-deps / check-deps)"
        exit 2
    }
    if ($args.Count -lt 3) {
        Write-Host "[win_env] usage: win_env.ps1 $actionName Debug|Release <third_party>"
        exit 2
    }
    $depMode = "$($args[1])"
    if ($depMode -ne "Debug" -and $depMode -ne "Release") {
        Write-Host "[win_env] unknown mode: $depMode (Debug / Release)"
        exit 2
    }
    $depSrc = "$($args[2])"
    if ($actionName -eq "check-deps") {
        # CheckDeps: only report missing artifacts
        $missing = @(Get-AgentxxMissingDeps -DepSrcDir $depSrc -DepMode $depMode)
        if ($missing.Count -gt 0) {
            Write-Host ("missing deps: " + ($missing -join ", "))
            exit 1
        }
        exit 0
    }
    # ensure-deps: pre-check first (exit 2), then prepare only when artifacts are missing
    $problem = Get-AgentxxPrecheckError
    if ($problem) {
        Write-Host $problem
        exit 2
    }
    $missing = @(Get-AgentxxMissingDeps -DepSrcDir $depSrc -DepMode $depMode)
    if ($missing.Count -eq 0) { exit 0 }
    Write-Host "[deps] Boost/OpenSSL/ragel windows artifacts missing, self-building/fetching ..."
    $prep = Join-Path $PSScriptRoot "prepare_windows_deps.ps1"
    if (-not (Test-Path -LiteralPath $prep)) {
        Write-Host "[deps] missing script: $prep"
        exit 1
    }
    $psExe = Join-Path $PSHOME "powershell.exe"
    if ($PSVersionTable.PSEdition -eq "Core") { $psExe = Join-Path $PSHOME "pwsh.exe" }
    & $psExe -NoProfile -ExecutionPolicy Bypass -File $prep -Mode $depMode -SrcDir $depSrc
    if ($LASTEXITCODE -ne 0) { exit 1 }
    exit 0
}
