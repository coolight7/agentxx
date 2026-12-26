# 受检模块的完整检查（Lean 证明 + 测试向量 + ESBMC 有界检查）
#
# 依次运行 lean_check.ps1 与 esbmc_check.ps1；不进普通构建，也不进 CI。
# ESBMC 未安装（退出码 2）时只报告跳过，不让整体失败。
#
# 用法：
#   pwsh -NoProfile -File agent/script/verify_check.ps1 [-Check]
param(
    [switch]$Check
)

$ErrorActionPreference = 'Stop'

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path

& (Join-Path $scriptDir 'lean_check.ps1') @($Check.IsPresent ? @('-Check') : @())
if ($LASTEXITCODE -ne 0) {
    Write-Output '[verify_check] lean_check 失败'
    exit 1
}

& (Join-Path $scriptDir 'esbmc_check.ps1')
$esbmcExit = $LASTEXITCODE
if ($esbmcExit -eq 2) {
    Write-Output '[verify_check] 跳过 ESBMC（未安装）'
} elseif ($esbmcExit -ne 0) {
    Write-Output '[verify_check] esbmc_check 失败'
    exit 1
}

Write-Output '[verify_check] 全部通过'
exit 0
