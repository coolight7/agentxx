# 受检模块多种子随机扫描：每个种子生成一套随机操作序列，Lean 模型与 C++ 实现各算一遍再逐行比对
#
# 做什么：
#   1. 用 lake exe gen_vectors 按种子生成各模块的向量文件，内容是随机操作序列
#   2. 去掉每行的 `| 预期结果`，写成操作文件。首行是 `module <模块名>`，写法见 gen_vectors --expects
#   3. Lean 模型跑 `gen_vectors --expects`，C++ 实现跑 `agentxx_test --verify-eval`，逐行比对
#   4. 不一致的序列存到 -Out 目录，并调用 verify_shrink.ps1 缩到最短
#
# 用法：
#   pwsh -NoProfile -File agent/script/verify_scan.ps1
#   pwsh -NoProfile -File agent/script/verify_scan.ps1 -Seed 1,2,3 -Steps 300 -ToolSteps 200
#   pwsh -NoProfile -File agent/script/verify_scan.ps1 -TestExe <agentxx_test 路径> -Out <目录>
param(
    [string]$Seed = '1,2,3,4,5',
    [int]$Steps = 600,
    [int]$ToolSteps = 400,
    [string]$TestExe = '',
    [string]$Out = '',
    [int]$MaxShrinkRuns = 200,
    [switch]$NoShrink
)

$ErrorActionPreference = 'Stop'

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$agentDir  = Split-Path -Parent $scriptDir
$leanDir   = Join-Path $agentDir 'test\lean'

function Find-Lake {
    if ($env:AGENTXX_LEAN_BIN) {
        $candidate = Join-Path $env:AGENTXX_LEAN_BIN 'lake.exe'
        if (Test-Path $candidate) { return $candidate }
        $candidate = Join-Path $env:AGENTXX_LEAN_BIN 'lake'
        if (Test-Path $candidate) { return $candidate }
    }
    # 与 lean_check.ps1 一致：先找本机已知的完整工具链目录，再看 PATH
    $known = @(
        'D:\0Acoolight\Program\math\.tools\lean-4.36.0-windows\bin\lake.exe',
        (Join-Path $HOME '.elan\toolchains\leanprover--lean4---v4.36.0\bin\lake'),
        (Join-Path $HOME '.elan\bin\lake.exe'),
        (Join-Path $HOME '.elan\bin\lake')
    )
    foreach ($candidate in $known) {
        if (Test-Path $candidate) { return $candidate }
    }
    $onPath = Get-Command lake -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    return $null
}

$lake = Find-Lake
if (-not $lake) {
    Write-Output '[verify_scan] 找不到 lake，需要 Lean 4 工具链: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH'
    exit 1
}
if ($TestExe -eq '') {
    $TestExe = Join-Path $agentDir 'build\windows-debug\exec\agentxx_test.exe'
}
if (-not (Test-Path $TestExe)) {
    Write-Output "[verify_scan] 找不到 agentxx_test: $TestExe，先跑 agent/script/windows_debug_build.bat"
    exit 1
}
if ($Out -eq '') {
    $Out = Join-Path ([IO.Path]::GetTempPath()) 'agentxx_verify_scan'
}
if (-not (Test-Path $Out)) {
    New-Item -ItemType Directory -Path $Out | Out-Null
}

# 向量文件名与模块名的对应。向量文件由 gen_vectors 写出，模块名是 --expects 的 module 标记
$moduleFiles = [ordered]@{
    'session' = 'session_vectors.txt'
    'tool' = 'tool_vectors.txt'
    'task' = 'task_vectors.txt'
    'event' = 'event_vectors.txt'
    'extension' = 'extension_vectors.txt'
    'subscriber' = 'subscriber_vectors.txt'
}

$tmpRoot = Join-Path ([IO.Path]::GetTempPath()) ('agentxx_scan_' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmpRoot | Out-Null
$expectsOut = Join-Path $tmpRoot 'expects'
New-Item -ItemType Directory -Path $expectsOut | Out-Null

$seedList = @($Seed -split ',' | ForEach-Object { [int]$_.Trim() })
$failures = 0
$compared = 0
$stepsTotal = 0

foreach ($curSeed in $seedList) {
    $genDir = Join-Path $tmpRoot ("gen_" + ${curSeed})
    New-Item -ItemType Directory -Path $genDir | Out-Null
    Push-Location $leanDir
    try {
        & $lake exe gen_vectors $genDir --seed ${curSeed} --steps $Steps --tool-steps $ToolSteps | Out-Null
        $genOk = ($LASTEXITCODE -eq 0)
    } finally {
        Pop-Location
    }
    if (-not $genOk) {
        Write-Output "[verify_scan] 种子 ${curSeed}: gen_vectors 失败"
        Remove-Item -Recurse -Force $tmpRoot
        exit 1
    }

    foreach ($module in $moduleFiles.Keys) {
        $module = "$module"
        $vectorFile = Join-Path $genDir $moduleFiles[$module]
        if (-not (Test-Path $vectorFile)) {
            Write-Output "[verify_scan] 种子 ${curSeed}: 缺少 $(Split-Path -Leaf $vectorFile)"
            $failures++
            continue
        }
        # 向量文件去掉 `| 预期结果` 就是操作文件，开头补 `module mX`
        $opLines = New-Object System.Collections.Generic.List[string]
        $opLines.Add("module $module")
        foreach ($line in [IO.File]::ReadAllLines($vectorFile)) {
            $t = $line.Trim()
            if ($t -eq '' -or $t.StartsWith('#')) { continue }
            $bar = $t.IndexOf('|')
            if ($bar -ge 0) { $t = $t.Substring(0, $bar).Trim() }
            if ($t -ne '') { $opLines.Add($t) }
        }
        $opsPath = Join-Path $tmpRoot ("ops_" + $module + ".txt")
        [IO.File]::WriteAllText($opsPath, (($opLines -join "`n") + "`n"),
            [Text.UTF8Encoding]::new($false))

        Push-Location $leanDir
        try {
            & $lake exe gen_vectors $expectsOut --expects $opsPath | Out-Null
            $leanOk = ($LASTEXITCODE -eq 0)
        } finally {
            Pop-Location
        }
        $compared++
        if (-not $leanOk) {
            Write-Output "[verify_scan] 种子 ${curSeed} / ${module}: gen_vectors --expects 失败"
            $failures++
            continue
        }
        $lean = @(
            [IO.File]::ReadAllLines((Join-Path $expectsOut 'expects.txt')) |
                Where-Object { -not $_.StartsWith('#') }
        )
        $cpp = @(& $TestExe --verify-eval $opsPath)
        if ($LASTEXITCODE -ne 0) {
            Write-Output "[verify_scan] 种子 ${curSeed} / ${module}: agentxx_test --verify-eval 失败"
            $failures++
            continue
        }
        $stepsTotal += $lean.Count
        $badLine = -1
        if ($lean.Count -ne $cpp.Count) {
            $badLine = [Math]::Min($lean.Count, $cpp.Count)
        } else {
            for ($i = 0; $i -lt $lean.Count; $i++) {
                if ($lean[$i].TrimEnd() -ne $cpp[$i].TrimEnd()) {
                    $badLine = $i
                    break
                }
            }
        }
        if ($badLine -lt 0) {
            Write-Output ("[verify_scan] 种子 " + ${curSeed} + " / " + $module + ": " +
                ($opLines.Count - 1) + " 步一致")
            continue
        }
        $failures++
        Write-Output ("[verify_scan] 种子 " + ${curSeed} + " / " + $module + ": 第 " +
            ($badLine + 1) + " 行不一致，模型 " + $lean.Count + " 行，实现 " + $cpp.Count + " 行")
        Write-Output ("  模型: " + $(if ($badLine -lt $lean.Count) { $lean[$badLine] } else { '<无>' }))
        Write-Output ("  实现: " + $(if ($badLine -lt $cpp.Count) { $cpp[$badLine] } else { '<无>' }))
        $repro = Join-Path $Out ("scan_" + $module + "_seed" + ${curSeed} + ".txt")
        Copy-Item $opsPath $repro -Force
        Write-Output "[verify_scan] 复现文件: $repro"
        if (-not $NoShrink) {
            $minPath = Join-Path $Out ("min_" + $module + "_seed" + ${curSeed} + ".txt")
            & (Join-Path $scriptDir 'verify_shrink.ps1') -OpsFile $repro -Out $minPath `
                -TestExe $TestExe -MaxRuns $MaxShrinkRuns
        }
    }
}

Remove-Item -Recurse -Force $tmpRoot

if ($failures -gt 0) {
    Write-Output "[verify_scan] $compared 组里有 $failures 组不一致"
    exit 1
}
Write-Output ("[verify_scan] 全部一致，" + $seedList.Count + " 个种子 × " + $moduleFiles.Count +
    " 个模块，共比对 " + $stepsTotal + " 步")
exit 0
