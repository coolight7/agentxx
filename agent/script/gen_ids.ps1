# 生成 / 校验 agentxx 的 id 头（声明源 agent/schema/ids.def.json）
#
# 用法（仓库根目录下）：
#   pwsh -NoProfile -File agent/script/gen_ids.ps1           # 生成
#   pwsh -NoProfile -File agent/script/gen_ids.ps1 -Check    # 只校验（不一致时退出码 1）
#
# 三份产物都是提交物：改完 ids.def.json 必须重新生成并提交。
param(
    [switch]$Check
)

$ErrorActionPreference = 'Stop'

if (-not (Get-Command dart -ErrorAction SilentlyContinue)) {
    Write-Error '找不到 dart 命令; 请先安装 Dart SDK 并加入 PATH 再重新生成 id 头.' -ErrorAction Continue
    exit 2
}
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$genScript = Join-Path $root 'agent/tool/gen_ids.dart'
if (-not (Test-Path -LiteralPath $genScript)) {
    Write-Error "找不到生成器: $genScript" -ErrorAction Continue
    exit 2
}
Push-Location $root
try {
    $args = @('run', 'agent/tool/gen_ids.dart')
    if ($Check) { $args += '--check' }
    & dart @args
    exit $LASTEXITCODE
}
finally {
    Pop-Location
}
