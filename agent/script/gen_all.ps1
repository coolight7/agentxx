# 生成物的统一入口：id 头、界面 kit 与 FFI Dart 绑定
#
# 用法：在任意目录执行
#   pwsh -NoProfile -File agent/script/gen_all.ps1                # 依次跑 ids 与 ui_kit
#   pwsh -NoProfile -File agent/script/gen_all.ps1 ui_kit         # 只跑指定目标，可给多个
#   pwsh -NoProfile -File agent/script/gen_all.ps1 ffi            # FFI Dart 绑定，需要 LLVM
#   pwsh -NoProfile -File agent/script/gen_all.ps1 -List          # 列出目标与对应生成脚本
#
# 每个生成器自己检查前置条件，包括 dart、子模块、LLVM 与仓库根；这里只按目标调度并以子进程
# 运行：被调脚本里的 exit 只结束它自己，后面的目标仍会继续。
param(
    [Parameter(Position = 0)]
    [string[]]$Targets = @('ids', 'ui_kit'),
    [switch]$List
)

$ErrorActionPreference = 'Stop'

# 目标名 → 同级目录下的生成脚本
$generators = [ordered]@{
    ids    = 'gen_ids.ps1'
    ui_kit = 'gen_ui_kit.ps1'
    ffi    = 'gen_ffi_dart_bindings.ps1'
}

if ($List) {
    foreach ($name in $generators.Keys) {
        Write-Output ("{0} -> {1}" -f $name, $generators[$name])
    }
    exit 0
}

if (-not $Targets -or $Targets.Count -eq 0) {
    Write-Error ('没有指定生成目标; 可选: ' + ($generators.Keys -join ', ')) -ErrorAction Continue
    exit 2
}
foreach ($name in $Targets) {
    if (-not $generators.Contains($name)) {
        Write-Error ("未知生成目标: {0}; 可选: {1}" -f $name, ($generators.Keys -join ', ')) -ErrorAction Continue
        exit 2
    }
}

$pwshExe = [Environment]::ProcessPath
if (-not $pwshExe) {
    $pwshExe = (Get-Process -Id $PID).Path
}

foreach ($name in $Targets) {
    $script = Join-Path $PSScriptRoot $generators[$name]
    if (-not (Test-Path -LiteralPath $script)) {
        Write-Error "找不到生成脚本: $script" -ErrorAction Continue
        exit 2
    }
    & $pwshExe -NoProfile -File $script
    if ($LASTEXITCODE -and ($LASTEXITCODE -ne 0)) {
        Write-Error ("生成目标 {0} 失败, 退出码 {1}" -f $name, $LASTEXITCODE) -ErrorAction Continue
        exit $LASTEXITCODE
    }
}
exit 0
