# 生成 agentxx 扩展 kit（插件界面描述层的 C++ 头与 JS 文件）与客户端定义
#
# 用法（需要 Dart SDK）：
#   pwsh -NoProfile -File agent/script/gen_ui_kit.ps1
#
# 说明：
# - 定义文件是 `agent/schema/agentxx-ui-kit.def.json`（合并库里子模块
#   `agent/third_party/cxx_pluginxx_ui` 的基础 kit：基础组件会并进来，同名组件以本文件为准）；
# - 客户端定义是 `agent/schema/agentxx-ui-blocks.def.json`：agentxx 没有专属块，只给
#   `color` 追加终端里的会话角色色（`tool` / `thinking` / `user` / `assistant` / `system`），
#   基础表的 `color` 只留通用语义名；
# - 实际生成在子模块的 `tools/gen_ui_kit.ps1`（与 musicxx 共用）：这里只给定义文件、目录、
#   前缀与命名空间；
# - 产物（生成物，改 kit 或客户端定义后重跑本脚本并一起提交）：
#     agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h      插件 SDK 的 C++ kit（命名空间 agentxx::ui::kit）
#     agent/js/agentxx_ui_kit.js                                    JS 插件用的 kit（全局 pluginxx.ui.kit）
#     docs/zh-cn/design/agentxx-ui-kit.md                          生成出来的组件说明
#     agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h  客户端定义（C++，含安装函数）
#     docs/zh-cn/design/agentxx-ui-blocks.md                       生成出来的语义色说明
param(
)

$ErrorActionPreference = 'Stop'

# 固定仓库根: 不论从哪个目录调用都按脚本位置推导 (生成器内部用相对仓库根的路径)
$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$root = Join-Path $repoRoot 'agent'
if (-not (Test-Path -LiteralPath (Join-Path $root 'schema/agentxx-ui-kit.def.json'))) {
    Write-Error "找不到界面 kit 定义: $root/schema/agentxx-ui-kit.def.json" -ErrorAction Continue
    exit 2
}
if (-not (Get-Command dart -ErrorAction SilentlyContinue)) {
    Write-Error '找不到 dart 命令; 请先安装 Dart SDK 并加入 PATH 再重新生成界面 kit.' -ErrorAction Continue
    exit 2
}
$libRoot = Join-Path $root 'third_party/cxx_pluginxx_ui'
$libScript = Join-Path $libRoot 'tools/gen_ui_kit.ps1'
if (-not (Test-Path -LiteralPath $libScript)) {
    Write-Error "找不到 $libScript （子模块没初始化？跑一次 git submodule update --init --recursive）" -ErrorAction Continue
    exit 2
}

Push-Location $repoRoot
try {
    & $libScript `
        -LibRoot $libRoot `
        -KitDef (Join-Path $root 'schema/agentxx-ui-kit.def.json') `
        -BlocksDef (Join-Path $root 'schema/agentxx-ui-blocks.def.json') `
        -Prefix 'agentxx' `
        -Namespace 'agentxx::ui::kit' `
        -BlocksNamespace 'agentxx::ui::blocks' `
        -Targets 'cpp,js' `
        -SdkDir (Join-Path $root 'lib/include/agentxx/plugin/api') `
        -JsDir (Join-Path $root 'js') `
        -DocsDir (Join-Path $repoRoot 'docs/zh-cn/design') `
        -SourceNote 'agent/schema/agentxx-ui-kit.def.json + agent/schema/agentxx-ui-blocks.def.json'
    if ($LASTEXITCODE -and ($LASTEXITCODE -ne 0)) {
        throw "界面 kit 生成失败, 退出码 $LASTEXITCODE"
    }
}
finally {
    Pop-Location
}

Write-Output ''
Write-Output '提示：JS 插件把这一个文件贴在 plugin.js 之前（见 agent/js/README.md）'
