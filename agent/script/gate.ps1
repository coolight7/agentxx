# gate.ps1 —— 一键质量检查 (Windows 版)
#
# 与 agent/script/gate.sh 对应的 Windows 实现: 构建 (可选) → 全模块 fail-fast 测试
# (含 boundaries 边界检查 / wire_roundtrip 协议往返 / config_validation 配置校验 /
# ui_snapshot UI 快照) → 基准 (可选)。
# 导出符号白名单与 SDK 反例编译依赖 nm/python3 与 bash, 在 Windows 上跳过 (请在
# Linux/macOS 侧跑 gate.sh 完成这两项)。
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

if ([string]::IsNullOrEmpty($BuildDir)) {
    $BuildDir = Join-Path $repoRoot "agent/build/windows-debug"
}

$testExe = Join-Path $BuildDir "exec/agentxx_test.exe"
$testBuildDir = Join-Path $BuildDir "agentxx_test_repo-prefix/src/agentxx_test_repo-build"
$failures = 0
$summary = New-Object System.Collections.Generic.List[string]

function Record-Result([string]$Name, [string]$Status, [string]$Detail = "") {
    $line = "{0,-6} {1}" -f $Status.ToUpper(), $Name
    if ($Detail -ne "") { $line += "  ($Detail)" }
    $summary.Add($line)
    if ($Status -eq "fail") { $script:failures++ }
}

Write-Output "[gate] repo      : $repoRoot"
Write-Output "[gate] build dir : $BuildDir"

# ---------------- 1. 构建 ----------------
if ($Build) {
    $buildParallel = if ($env:AGENTXX_BUILD_PARALLEL) {
        [int] $env:AGENTXX_BUILD_PARALLEL
    } elseif ($env:NUMBER_OF_PROCESSORS) {
        [int] $env:NUMBER_OF_PROCESSORS
    } else {
        4
    }
    Write-Output "[gate] building agentxx_test (top-level target + install) ..."
    & cmake --build $BuildDir --config Debug --target agentxx_test_repo --parallel $buildParallel
    if ($LASTEXITCODE -ne 0) {
        Record-Result "build" "fail" "cmake --build agentxx_test_repo"
        Write-Output "`n===== gate summary ====="
        $summary | ForEach-Object { Write-Output $_ }
        exit 1
    }
    & cmake --install $BuildDir --config Debug
    if ($LASTEXITCODE -ne 0) {
        Record-Result "build" "fail" "cmake --install"
        Write-Output "`n===== gate summary ====="
        $summary | ForEach-Object { Write-Output $_ }
        exit 1
    }
    Write-Output "[gate] building plugin targets ..."
    & pwsh -NoProfile -File (Join-Path $scriptDir "build_plugins.ps1") -BuildDir $BuildDir -Config Debug
    if ($LASTEXITCODE -ne 0) {
        Record-Result "build" "fail" "build_plugins.ps1"
        Write-Output "`n===== gate summary ====="
        $summary | ForEach-Object { Write-Output $_ }
        exit 1
    }
    Record-Result "build" "ok"
} else {
    Record-Result "build" "skip" "use -Build"
}

# ---------------- 2. id 头与声明一致 ----------------
if (-not (Get-Command dart -ErrorAction SilentlyContinue)) {
    Record-Result "id headers" "fail" "dart not available"
} else {
    Write-Output "[gate] checking generated id headers ..."
    Push-Location $repoRoot
    try {
        & dart run agent/tool/gen_ids.dart --check
        if ($LASTEXITCODE -eq 0) {
            Record-Result "id headers" "ok" "agent/schema/ids.def.json"
        } else {
            Record-Result "id headers" "fail" "run agent/script/gen_ids.ps1 and commit"
        }
    }
    finally {
        Pop-Location
    }
}

# ---------------- 3. 单元测试 (fail-fast) ----------------
if (-not (Test-Path $testExe)) {
    Record-Result "unit tests" "fail" "missing $testExe"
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
        Record-Result "unit tests" "ok" "fail-fast, all modules"
    } else {
        Record-Result "unit tests" "fail" "see output above (or disallowed skip)"
    }
}

# ---------------- 4. 基准 (可选) ----------------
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

# ---------------- 5. 平台相关检查 (bash 脚本) ----------------
Record-Result "plugin exports" "skip" "run agent/script/gate.sh on Linux/macOS (needs nm)"
Record-Result "sdk negative compile" "skip" "run agent/script/gate.sh on Linux/macOS (needs python3)"

Write-Output "`n===== gate summary ====="
$summary | ForEach-Object { Write-Output $_ }
if ($failures -ne 0) {
    Write-Output "[gate] FAILED: $failures check(s) failed"
    exit 1
}
Write-Output "[gate] OK"
