# 实施记录

## 进度

- [x] 第一步：翻译表 46 条去掉首尾空格并重新对齐，2027-01-02
- [x] 第二步：使用处补回空格（消息列表 / 输入栏 / 文件选择 / 中断表单），2027-01-02
- [x] 第三步：测试期望值与翻译表自检，2027-01-02
- [x] 第四步：注释与设计文档，2027-01-02
- [x] 第五步：构建与测试验证，2027-01-02

## 第一步：翻译表去掉首尾空格

- 改了 `agent/client/src/io/tui/tui_i18n.cpp` 的 `kTable[]`：46 条的 en / zh 去掉首尾空格，
  按原对齐规则重排（单行条目键在字节 40 列、中文列在字节 121 列、整行 230 字节；折行条目
  同样 230 字节）。`overlay.scrollHint` 原来是两行写法（第二行只剩 `},`），并回一行。
- 表里其余 248 条没有空格要处理，保持原样。
- 注释：表头约定补一条"条目文本不带首尾空格"；角色标签、轮次统计字段、工具字段三段小标题
  改成说明空格由使用处添加。`agent/client/include/agentxx-client/io/tui/framework/tui_i18n.h`
  的设计约定也补了同一条。
- 验证：脚本检查 292 个单行 / 折行条目的列位置与行字节数全部符合；`git ls-files --eol`
  该文件为 `w/lf`。

## 第二步：使用处补回空格

- `message_list.cpp`：
  - 角色标签：`buildStreamingItem`、`buildStreamingHeader`、`buildMessageBlock` 的
    Think / Tool / System 分支都改成 `fmt::format(" {} ", tr(...))`，列宽预算用拼好的字符串；
    `buildGenPlaceholderItem` 同样处理。
  - 事件前缀：`fmt::format(" {} ", tr("msg.eventPrefix"))`。
  - Tip 前缀：`fmt::format(" {}", trf("msg.tipPrefix", ...))`，后面的去尾空格与补一格不变。
  - 中断提示行：`fmt::format("{} ", tr("interrupt.header"))`。
  - 轮次统计展开体：`turnStatsExpandedTextOf` 拼接时每行前加两格缩进。
  - 工具展开体：`fmt::format("  {} ", tr("tool.args"))`、`fmt::format("  {} ", tr("tool.result"))`。
  - 连接失败提示：`fmt::format("  {}  ", tr("banner.failed"))`。
- `input_bar.cpp`：待发送队列行与待处理中断行的标题先拼成 `fmt::format("  {}", trf(...))`
  再交给 `text`。
- `file_picker_overlay.cpp`：标题里的支持类型改为逐个追加、类型之间加一个空格；Tab 按钮
  `fmt::format(" {} ", ...)`；路径标签 `fmt::format("{} ", ...)`。不支持提示不补尾空格
  （行尾空格看不见）。
- `overlays_interrupt.cpp`：表单头行的默认前缀 `fmt::format("{} ", tr("interrupt.header"))`。
  权限标记渲染处本来每段前加一格，不用改。

## 第三步：测试

- `agent/test/client/test_tui_settings.cpp`：角色标签、事件前缀、Tip 前缀的期望值去掉空格；
  翻译表自检增加"条目不带首尾空格"断言。
- 其余测试用 `trimSpaces(tr(...))` 或按渲染后的整段文本断言，没有改动。

## 第四步：文档

- `docs/zh-cn/design/tui.md` §3.4 文案与样式补一条：翻译表条目只写文字本身，不带首尾空格；
  §事件输入一节的 `msg.eventPrefix` 取值说明改为 `[事件]`，并写明两侧空格由头部拼接处添加。

## 第五步：验证

- `agent/script/windows_debug_build.bat --quick` 通过。
- `agentxx_test --log-level warn` 跑 `boundaries`、`tui_settings`、`tui_input`、
  `tui_interrupt`、`tui_scroll`、`tui_lazy_view`、`tui_sidebar`、`tui_context_overlay`、
  `tui_form`、`tui_stream`、`tui_surface`、`tui_theme`、`tui_tool_header`、`tui_ui_items`、
  `tui_widget`、`tui_model`：全部通过（10291 项）。
- 另跑 `ui_items`、`interrupt_ui`、`console_state` 等客户端模块 (`ui_snapshot`、`jsonl_runner`、
  `training_mode`、`ui_capabilities`、`mermaid_state`、`markdown_block`、`ftxui_text`、
  `markdown_flow`): 全部通过。
- `interrupt_bus` 有 3 项失败（`/data/...` 路径在 Windows 上变成 `d:/...` 的断言），与本次改动无关。

## 遗留事项

- 可见文本变化：权限卡片头行 `[权限]` 与工具名之间由两格变成一格（原来词条自带尾空格，
  渲染处又每段加一格）。这是去掉词条空格后的自然结果。
- 翻译表里 `tool.file`、`tool.noChanges` 两条现在没有调用点，这次只按同一规则去掉了空格，
  没有删条目。
