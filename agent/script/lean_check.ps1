# Lean 4 模型证明与测试向量生成。独立脚本，不进普通构建，也不进 CI
#
# 做什么：
#   1. lake build 检查 agent/test/lean 下的全部模型与证明，要求 0 error 0 warning
#   2. lake exe gen_vectors 重新生成 agent/test/fixtures/state_machine/*.txt
#      C++ 测试 agentxx_test state_machine 回放这些向量
#   3. -Check 模式下不覆盖仓库里的文件，只比对是否一致
#
# 用法：
#   pwsh -NoProfile -File agent/script/lean_check.ps1
#   pwsh -NoProfile -File agent/script/lean_check.ps1 -Check
#   pwsh -NoProfile -File agent/script/lean_check.ps1 -Seed 777 -Steps 2000   # 用别的种子/步数写一份向量
#
# Lean 工具链查找顺序：$env:AGENTXX_LEAN_BIN 指向含 lake 的目录，然后是 PATH，最后是本机已知位置
param(
    [switch]$Check,
    [int[]]$Seed = @(),
    [int]$Steps = 0,
    [int]$ToolSteps = 0
)

$ErrorActionPreference = 'Stop'

$scriptDir  = Split-Path -Parent $MyInvocation.MyCommand.Path
$agentDir   = Split-Path -Parent $scriptDir
$leanDir    = Join-Path $agentDir 'test\lean'
$fixtureDir = Join-Path $agentDir 'test\fixtures\state_machine'

function Find-Lake {
    if ($env:AGENTXX_LEAN_BIN) {
        $candidate = Join-Path $env:AGENTXX_LEAN_BIN 'lake.exe'
        if (Test-Path $candidate) { return $candidate }
        $candidate = Join-Path $env:AGENTXX_LEAN_BIN 'lake'
        if (Test-Path $candidate) { return $candidate }
    }
    # 先找本机已知的完整工具链目录: PATH 上的 lake 可能是 elan 的转发器,
    # 没配好工具链时会去下载 (卡住) 而不是用本地的 Lean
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
    Write-Output '[lean_check] 找不到 lake，需要 Lean 4 工具链: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH'
    exit 1
}
Write-Output "[lean_check] lake = $lake"

# gen_vectors 的额外参数：种子与步数；-Check 只比对默认参数生成的结果
$genArgs = @()
if ($Check -and ($Seed.Count -gt 0 -or $Steps -gt 0 -or $ToolSteps -gt 0)) {
    Write-Output '[lean_check] -Check 只比对默认参数生成的向量，不能同时给 -Seed / -Steps / -ToolSteps'
    exit 2
}
foreach ($s in $Seed) { $genArgs += @('--seed', "$s") }
if ($Steps -gt 0) { $genArgs += @('--steps', "$Steps") }
if ($ToolSteps -gt 0) { $genArgs += @('--tool-steps', "$ToolSteps") }

Push-Location $leanDir
try {
    Write-Output '[lean_check] lake build'
    & $lake build
    if ($LASTEXITCODE -ne 0) {
        Write-Output '[lean_check] lake build 失败'
        exit 1
    }

    if ($Check) {
        # 生成到临时目录后与仓库里的文件比对，不覆盖
        $tmp = Join-Path ([System.IO.Path]::GetTempPath()) 'agentxx_lean_vectors'
        if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
        New-Item -ItemType Directory -Path $tmp | Out-Null
        & $lake exe gen_vectors $tmp
        if ($LASTEXITCODE -ne 0) {
            Write-Output '[lean_check] gen_vectors 失败'
            exit 1
        }
        $diff = $false
        foreach ($file in Get-ChildItem $tmp -File) {
            $repoFile = Join-Path $fixtureDir $file.Name
            if (-not (Test-Path $repoFile)) {
                Write-Output "[lean_check] 缺少生成物: $repoFile"
                $diff = $true
                continue
            }
            $fresh = Get-Content $file.FullName -Raw
            $stored = Get-Content $repoFile -Raw
            if ($fresh -ne $stored) {
                Write-Output "[lean_check] 生成物与仓库不一致: $repoFile"
                $diff = $true
            }
        }
        Remove-Item -Recurse -Force $tmp
        if ($diff) {
            Write-Output '[lean_check] 请运行不带 -Check 的本脚本重新生成测试向量并提交'
            exit 1
        }
        Write-Output '[lean_check] 测试向量与仓库一致'
    } else {
        Write-Output '[lean_check] 生成测试向量'
        & $lake exe gen_vectors $fixtureDir @genArgs
        if ($LASTEXITCODE -ne 0) {
            Write-Output '[lean_check] gen_vectors 失败'
            exit 1
        }
    }
} finally {
    Pop-Location
}

Write-Output '[lean_check] 通过'
exit 0
