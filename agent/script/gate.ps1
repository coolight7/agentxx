# gate.ps1 —— 一键质量检查 (Windows 版)
#
# 与 agent/script/gate.sh 对应的 Windows 实现: 构建 (可选) → id 头校验 → 全模块
# fail-fast 测试 (含 boundaries 边界检查 / wire_roundtrip 协议往返 / config_validation
# 配置校验 / ui_snapshot UI 快照) → 基准 (可选)。检查项与摘要顺序来自共用清单
# agent/script/gate_checks.txt (与 gate.sh 同一份)。
# 导出符号白名单与 SDK 反例编译依赖 nm/python3 与 bash, 在 Windows 上记 skip
# (请在 Linux/macOS 侧跑 gate.sh 完成这两项)。
#
# sanitizer: 本项目 Debug 构建默认带 ASan (+ MSVC 无 UBSan), 即"跑 Debug 测试"本身
# 就是 sanitizer 检查。
#
# 用法:
#   pwsh -File agent/script/gate.ps1
#   pwsh -File agent/script/gate.ps1 -Build
#   pwsh -File agent/script/gate.ps1 -Build -Bench -BuildDir agent/build/windows-debug
#
# 退出码: 0 = 全部通过; 1 = 有检查失败
[CmdletBinding()]
param(
    [switch]$Build,
    [switch]$Bench,
    [string]$BuildDir = "",
    [string]$Modules = ""
)

$ErrorActionPreference = "Continue"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$repoRoot = (Resolve-Path (Join-Path $scriptDir "../..")).Path

# Windows 构建环境的共用实现 (vcpkg 集成关闭、并行数默认值、VS 发现等)
. (Join-Path $scriptDir "deps/win_env.ps1")

# 检查清单: 每行 `id|显示名`, 与 gate.sh 共用
$checksFile = Join-Path $scriptDir "gate_checks.txt"
if (-not (Test-Path -LiteralPath $checksFile)) {
    Write-Output "[gate] missing check list: $checksFile"
    exit 2
}
$checkRows = @()
foreach ($line in Get-Content -LiteralPath $checksFile) {
    $trim = $line.Trim()
    if ($trim -eq "" -or $trim.StartsWith("#")) { continue }
    $parts = $trim.Split("|", 2)
    if ($parts.Count -ne 2) {
        Write-Output "[gate] bad check list line: $trim"
        exit 2
    }
    $checkRows += , @($parts[0].Trim(), $parts[1].Trim())
}

if ([string]::IsNullOrEmpty($BuildDir)) {
    $BuildDir = Join-Path $repoRoot "agent/build/windows-debug"
}

$testExe = Join-Path $BuildDir "exec/agentxx_test.exe"
$failures = 0
$results = @{}

function Record-Result([string]$Id, [string]$Status, [string]$Detail = "") {
    $known = $false
    foreach ($row in $checkRows) {
        if ($row[0] -eq $Id) { $known = $true; break }
    }
    if (-not $known) {
        Write-Output "[gate] internal: unknown check id '$Id'"
        $script:failures++
        return
    }
    $script:results[$Id] = @{ status = $Status; detail = $Detail }
    if ($Status -eq "fail") { $script:failures++ }
}

function Write-GateSummary {
    Write-Output "`n===== gate summary ====="
    foreach ($row in $checkRows) {
        $id = $row[0]
        $name = $row[1]
        if (-not $script:results.ContainsKey($id)) {
            Write-Output ("FAIL  {0}  (missing result)" -f $name)
            $script:failures++
            continue
        }
        $r = $script:results[$id]
        $tag = "FAIL"
        if ($r.status -eq "ok") { $tag = "PASS" }
        elseif ($r.status -eq "skip") { $tag = "SKIP" }
        $line = "{0,-5} {1}" -f $tag, $name
        if ($r.detail -ne "") { $line += "  ($($r.detail))" }
        Write-Output $line
    }
}

Write-Output "[gate] repo      : $repoRoot"
Write-Output "[gate] build dir : $BuildDir"

# ---------------- 1. 构建 ----------------
if ($Build) {
    # 顶层 agentxx_test_repo 目标会通过 ExternalProject 把 ~40 个依赖工程重新配置并
    # 安装一遍 (无改动也要 30 多分钟)。默认构建目录已经配置过时, 改走
    # windows_debug_build.bat --quick all: 直接构建嵌套的 lib / client / test 工程,
    # 只编译改动部分并安装到 exec 目录 (与顶层构建产出相同)。
    $debugBat = Join-Path $scriptDir "windows_debug_build.bat"
    $defaultBuildDir
        = [System.IO.Path]::GetFullPath((Join-Path $repoRoot "agent/build/windows-debug"))
    if ([System.IO.Path]::IsPathRooted($BuildDir)) {
        $resolvedBuildDir = [System.IO.Path]::GetFullPath($BuildDir)
    } else {
        $resolvedBuildDir
            = [System.IO.Path]::GetFullPath((Join-Path $repoRoot $BuildDir))
    }
    $nestedLibCache
        = Join-Path $resolvedBuildDir "agentxx_lib_repo-prefix/src/agentxx_lib_repo-build/CMakeCache.txt"
    $quickBuild = ($resolvedBuildDir -ieq $defaultBuildDir) -and (Test-Path -LiteralPath $nestedLibCache)
    if ($quickBuild) {
        Write-Output "[gate] building via windows_debug_build.bat --quick all ..."
        & cmd.exe /c "`"$debugBat`" --quick all"
        if ($LASTEXITCODE -ne 0) {
            Record-Result "build" "fail" "windows_debug_build.bat --quick all"
            Write-GateSummary
            exit 1
        }
    } else {
        Write-Output "[gate] nested projects not configured; building top-level target + install ..."
        $buildParallel = Get-AgentxxBuildParallel
        & cmake --build $BuildDir --config Debug --target agentxx_test_repo --parallel $buildParallel
        if ($LASTEXITCODE -ne 0) {
            Record-Result "build" "fail" "cmake --build agentxx_test_repo"
            Write-GateSummary
            exit 1
        }
        & cmake --install $BuildDir --config Debug
        if ($LASTEXITCODE -ne 0) {
            Record-Result "build" "fail" "cmake --install"
            Write-GateSummary
            exit 1
        }
    }
    Write-Output "[gate] building plugin targets ..."
    & pwsh -NoProfile -File (Join-Path $scriptDir "build_plugins.ps1") -BuildDir $BuildDir -Config Debug
    if ($LASTEXITCODE -ne 0) {
        Record-Result "build" "fail" "build_plugins.ps1"
        Write-GateSummary
        exit 1
    }
    Record-Result "build" "ok"
} else {
    Record-Result "build" "skip" "use -Build"
}

# ---------------- 2. id 头与声明一致 ----------------
if (-not (Get-Command dart -ErrorAction SilentlyContinue)) {
    Record-Result "ids" "fail" "dart not available"
} else {
    Write-Output "[gate] checking generated id headers ..."
    Push-Location $repoRoot
    try {
        & dart run agent/tool/gen_ids.dart --check
        if ($LASTEXITCODE -eq 0) {
            Record-Result "ids" "ok" "agent/schema/ids.def.json"
        } else {
            Record-Result "ids" "fail" "run agent/script/gen_ids.ps1 and commit"
        }
    }
    finally {
        Pop-Location
    }
}

# ---------------- 3. 单元测试 (fail-fast) ----------------
if (-not (Test-Path $testExe)) {
    Record-Result "tests" "fail" "missing $testExe"
} else {
    Write-Output "[gate] running unit tests (fail-fast) ..."
    # 允许跳过的模块 (逗号分隔): 默认不允许 (空); 名单外模块报告跳过时测试程序返回非零
    $skipAllow = ""
    if ($null -ne $env:AGENTXX_TEST_SKIP_ALLOW) { $skipAllow = $env:AGENTXX_TEST_SKIP_ALLOW }
    $testArgs = @("-f", "--skip-allow=$skipAllow")
    if (-not [string]::IsNullOrEmpty($Modules)) {
        $testArgs += ($Modules.Split(",") | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
    }
    & $testExe @testArgs
    if ($LASTEXITCODE -eq 0) {
        Record-Result "tests" "ok" "fail-fast, all modules"
    } else {
        Record-Result "tests" "fail" "see output above (or disallowed skip)"
    }
}

# ---------------- 4. 平台相关检查 (bash 脚本) ----------------
Record-Result "plugin_exports" "skip" "run agent/script/gate.sh on Linux/macOS (needs nm)"
Record-Result "sdk_negative_compile" "skip" "run agent/script/gate.sh on Linux/macOS (needs python3)"

# ---------------- 5. 基准 (可选) ----------------
if ($Bench) {
    $benchExe = Join-Path $BuildDir "exec/agentxx_benchmark.exe"
    if (Test-Path $benchExe) {
        Write-Output "[gate] running benchmark (report only) ..."
        & $benchExe
        if ($LASTEXITCODE -eq 0) {
            Record-Result "benchmark" "ok" "report under exec/bench"
        } else {
            Record-Result "benchmark" "fail"
        }
    } else {
        Record-Result "benchmark" "skip" "release build required: $benchExe"
    }
} else {
    Record-Result "benchmark" "skip" "use -Bench"
}

Write-GateSummary
if ($failures -ne 0) {
    Write-Output "[gate] FAILED: $failures check(s) failed"
    exit 1
}
Write-Output "[gate] OK"
