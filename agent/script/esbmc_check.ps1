# ESBMC 有界检查（独立脚本；不进普通构建，也不进 CI）
#
# 对受检模块的纯转移函数做有界检查：不变量、数组下标、溢出与未定义行为。
# 入口与断言在 agent/test/lean/esbmc/*.cpp；展开步数与结论记录在
# docs/zh-cn/design/verification.md。
#
# 用法：
#   pwsh -NoProfile -File agent/script/esbmc_check.ps1
#
# 退出码：0 = 检查通过；1 = 检查失败；2 = 找不到 esbmc（工具未安装）
#
# esbmc 查找顺序：$env:AGENTXX_ESBMC → PATH
param()

$ErrorActionPreference = 'Stop'

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$agentDir  = Split-Path -Parent $scriptDir
$bmcDir    = Join-Path $agentDir 'test\lean\esbmc'

# 展开步数：循环 4 步 + 余量（入口里的定长数组长度也是 4，多留几次给循环的收尾条件）
$unwind = 10

# --ir：用整数算术求解。入口里的状态都是小整数（轮次、代次、步号），整数算术与位向量
# 算术在这些值上结果相同；位向量编码下 Z3 要慢很多（见 verification.md 的 4.2 节）。
# --quiet：不打印循环展开信息，只留断言结果与结论。
$solverArgs = @('--ir', '--quiet')

function Find-Esbmc {
    if ($env:AGENTXX_ESBMC) {
        if (Test-Path $env:AGENTXX_ESBMC) { return $env:AGENTXX_ESBMC }
    }
    $onPath = Get-Command esbmc -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    return $null
}

$esbmc = Find-Esbmc
if (-not $esbmc) {
    Write-Output '[esbmc_check] 找不到 esbmc: 安装 ESBMC 后把它放进 PATH，或设置 AGENTXX_ESBMC 指向可执行文件'
    exit 2
}
Write-Output "[esbmc_check] esbmc = $esbmc"

$failed = 0
foreach ($src in Get-ChildItem $bmcDir -Filter *.cpp) {
    Write-Output "[esbmc_check] $($src.Name) (--unwind $unwind $($solverArgs -join ' '))"
    & $esbmc $src.FullName --function main --unwind $unwind @solverArgs
    if ($LASTEXITCODE -ne 0) {
        Write-Output "[esbmc_check] $($src.Name) 检查失败"
        $failed = 1
    }
}

if ($failed -ne 0) {
    exit 1
}
Write-Output '[esbmc_check] 通过'
exit 0
