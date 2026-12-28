# 受检模块失败操作序列的自动缩短，算法是 ddmin
#
# 做什么：给一份操作文件，首行是 `module <模块名>`，其后每行一个操作。脚本反复删掉一段操作，
# 用 Lean 模型的 gen_vectors --expects 与 C++ 模块的 agentxx_test --verify-eval 各算一遍，
# 只要两边结果仍然不一致就保留更短的序列，最后打印最短的失败序列与不一致的那一行。
#
# 说明：
#   - 操作文件的写法见 agent/test/lean/GenVectors.lean 的 `--expects`；
#     agentxx_test state_machine 失败时会把失败段写到临时目录的 agentxx_verify_repro_*.txt
#   - 每次求值各调用一次 lake exe 与 agentxx_test，-MaxRuns 限制最多跑多少次求值
#
# 用法：
#   pwsh -NoProfile -File agent/script/verify_shrink.ps1 -OpsFile repro.txt
#   pwsh -NoProfile -File agent/script/verify_shrink.ps1 -OpsFile repro.txt -Out minimal.txt
param(
    [Parameter(Mandatory = $true)][string]$OpsFile,
    [string]$Out = '',
    [string]$TestExe = '',
    [int]$MaxRuns = 200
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
    Write-Output '[verify_shrink] 找不到 lake，需要 Lean 4 工具链: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH'
    exit 1
}
if ($TestExe -eq '') {
    $TestExe = Join-Path $agentDir 'build\windows-debug\exec\agentxx_test.exe'
}
if (-not (Test-Path $TestExe)) {
    Write-Output "[verify_shrink] 找不到 agentxx_test: $TestExe，先跑 agent/script/windows_debug_build.bat"
    exit 1
}

# 读操作文件：`module mX` 行定模块，其余行去掉 `| 预期` 后留下操作文本
$module = ''
$list   = New-Object System.Collections.Generic.List[string]
foreach ($line in Get-Content -Path $OpsFile) {
    $t = $line.Trim()
    if ($t -eq '' -or $t.StartsWith('#')) { continue }
    $parts = $t -split '\s+'
    if ($parts.Count -eq 2 -and $parts[0] -eq 'module') { $module = $parts[1]; continue }
    $bar = $t.IndexOf('|')
    if ($bar -ge 0) { $t = $t.Substring(0, $bar).Trim() }
    if ($t -ne '') { $list.Add($t) }
}
if ($module -eq '') {
    Write-Output "[verify_shrink] $OpsFile 缺少首行 ``module <模块名>``"
    exit 2
}

$tmpRoot = Join-Path ([IO.Path]::GetTempPath()) ('agentxx_shrink_' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmpRoot | Out-Null
$opsPath = Join-Path $tmpRoot 'ops.txt'
$outDir  = Join-Path $tmpRoot 'out'
$script:runs = 0

function Write-Ops([string[]]$lines) {
    $text = (@("module $module") + $lines) -join "`n"
    [IO.File]::WriteAllText($opsPath, $text + "`n", [Text.UTF8Encoding]::new($false))
}

# 两边各算一遍：不一致返回 $true，一致或某一边算不出来时返回 $false
function Test-Mismatch([string[]]$lines) {
    $script:runs++
    Write-Ops $lines
    Push-Location $leanDir
    try {
        & $lake exe gen_vectors $outDir --expects $opsPath | Out-Null
        $leanOk = ($LASTEXITCODE -eq 0)
    } finally {
        Pop-Location
    }
    if (-not $leanOk) { return $false }
    $lean = @(
        [IO.File]::ReadAllLines((Join-Path $outDir 'expects.txt')) |
            Where-Object { -not $_.StartsWith('#') }
    )
    $cpp = @(& $TestExe --verify-eval $opsPath)
    if ($LASTEXITCODE -ne 0) { return $false }
    if ($lean.Count -ne $cpp.Count) { return $true }
    for ($i = 0; $i -lt $lean.Count; $i++) {
        if ($lean[$i].TrimEnd() -ne $cpp[$i].TrimEnd()) { return $true }
    }
    return $false
}

$cur = [string[]]$list.ToArray()
if (-not (Test-Mismatch $cur)) {
    Write-Output '[verify_shrink] 这份操作序列两边结果一致，没有可缩短的失败'
    Remove-Item -Recurse -Force $tmpRoot
    exit 1
}

# ddmin：把序列切成 n 段，逐段删除，还能复现就留下更短的，并把 n 减小；
# 一轮都删不掉时把分块变细，n 翻倍，直到每块只有一步
$n = 2
while ($cur.Count -ge 2 -and $script:runs -lt $MaxRuns) {
    $chunk   = [int][Math]::Ceiling($cur.Count / [double]$n)
    $reduced = $false
    for ($i = 0; $i -lt $n; $i++) {
        $start = $i * $chunk
        if ($start -ge $cur.Count) { break }
        $end = [Math]::Min($start + $chunk, $cur.Count)
        $comp = New-Object System.Collections.Generic.List[string]
        for ($j = 0; $j -lt $cur.Count; $j++) {
            if ($j -lt $start -or $j -ge $end) { $comp.Add($cur[$j]) }
        }
        $cand = [string[]]$comp.ToArray()
        if (Test-Mismatch $cand) {
            $cur = $cand
            $n = [Math]::Max(2, $n - 1)
            $reduced = $true
            break
        }
        if ($script:runs -ge $MaxRuns) { break }
    }
    if (-not $reduced) {
        if ($n -ge $cur.Count) { break }
        $n = [Math]::Min($cur.Count, $n * 2)
    }
}

Write-Ops $cur
Push-Location $leanDir
try {
    & $lake exe gen_vectors $outDir --expects $opsPath | Out-Null
} finally {
    Pop-Location
}
$lean = @(
    [IO.File]::ReadAllLines((Join-Path $outDir 'expects.txt')) |
        Where-Object { -not $_.StartsWith('#') }
)
$cpp = @(& $TestExe --verify-eval $opsPath)

Write-Output ("[verify_shrink] 最短失败序列，" + $cur.Count + " 步，求值 " + $script:runs + " 次:")
Write-Output ("module " + $module)
foreach ($l in $cur) { Write-Output $l }
for ($i = 0; $i -lt [Math]::Min($lean.Count, $cpp.Count); $i++) {
    if ($lean[$i].TrimEnd() -ne $cpp[$i].TrimEnd()) {
        Write-Output ("[verify_shrink] 不一致行 " + ($i + 1) + ":")
        Write-Output ("  模型: " + $lean[$i])
        Write-Output ("  实现: " + $cpp[$i])
    }
}
if ($Out -ne '') {
    $text = (@("module $module") + $cur) -join "`n"
    [IO.File]::WriteAllText($Out, $text + "`n", [Text.UTF8Encoding]::new($false))
    Write-Output "[verify_shrink] 已写到 $Out"
}
Remove-Item -Recurse -Force $tmpRoot
