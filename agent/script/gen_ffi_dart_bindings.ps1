# 重新生成 Dart FFI 绑定 (agent/ffi/dart/lib/agentxx_ffi_bindings.dart)
#
# 用法 (需要 Dart SDK 与 LLVM/clang):
#   pwsh -NoProfile -File agent/script/gen_ffi_dart_bindings.ps1
#   pwsh -NoProfile -File agent/script/gen_ffi_dart_bindings.ps1 -LlmPath D:/LLVM
#
# 说明：
# - ffigen.yaml 里不写死本机的 LLVM 路径 (boundaries 规则 19 会检查)；
# - 本脚本按 -LlmPath → 环境变量 LLVM_PATH → PATH 里的 clang 找到 LLVM 目录，
#   在 ffigen.yaml 末尾补一行 llvm-path 写成临时配置 ffigen.local.yaml，跑完删掉；
# - 生成物随 ffi_api.h 的改动一起提交；boundaries 规则 19 会比对导出符号与 API 版本。
param(
    [string]$LlmPath = $env:LLVM_PATH,
    [string]$DartDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'ffi/dart')
)

$ErrorActionPreference = 'Stop'

if (-not $LlmPath) {
    $clang = Get-Command clang -ErrorAction SilentlyContinue
    if ($clang) {
        $LlmPath = Split-Path -Parent $clang.Source
    }
}
if (-not $LlmPath) {
    throw '找不到 LLVM：用 -LlmPath 或环境变量 LLVM_PATH 指定 LLVM 目录 (例如 D:/LLVM)'
}

$configPath = Join-Path $DartDir 'ffigen.yaml'
$localPath = Join-Path $DartDir 'ffigen.local.yaml'
if (-not (Test-Path -LiteralPath $configPath)) {
    throw "找不到 $configPath"
}

$text = [IO.File]::ReadAllText($configPath)
if ($text -match '(?m)^llvm-path:') {
    throw 'ffigen.yaml 里不应写 llvm-path (本机路径不进仓库配置)'
}
$llvm = $LlmPath.Replace('\', '/').TrimEnd('/')
$local = $text.TrimEnd("`r", "`n") + "`nllvm-path:`n  - '$llvm'`n"
[IO.File]::WriteAllText($localPath, $local, [Text.UTF8Encoding]::new($false))

$code = 0
try {
    Push-Location $DartDir
    & dart run ffigen --config 'ffigen.local.yaml'
    $code = $LASTEXITCODE
} finally {
    Pop-Location
    Remove-Item -LiteralPath $localPath -ErrorAction SilentlyContinue
}
if ($code -ne 0) {
    throw "ffigen 失败 (exit $code)"
}
Write-Output '已重新生成 agent/ffi/dart/lib/agentxx_ffi_bindings.dart'
