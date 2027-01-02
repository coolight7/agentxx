# 计划：翻译表条目去掉首尾空格

## 1. 背景

`tui_i18n.cpp` 的翻译表里，不少条目的 en / zh 两列自带首尾空格：有的在文字前面加两格缩进
（`msg.turn*`、`tool.args`），有的在两侧加空格当分隔（`msg.roleThink` = `" [Think] "`）。
空格是版式的一部分，放进词条以后，同一段文案换个位置用就得改词条，看词条也看不出它带了空格。
这次把空格从词条里挪到使用处，词条只放文字本身。

## 2. 现状调查

表在 `agent/client/src/io/tui/tui_i18n.cpp` 的 `kTable[]`，294 条，其中 46 条的 en / zh
带首尾空格，分几类：

- 消息头部角色标签：`msg.roleSystem` / `msg.roleThink` / `msg.roleTool` / `msg.eventPrefix`
  值为 `" [Think] "`，`msg.tipPrefix` 为 `" [Tip] {}"`。使用处是
  `message_list.cpp` 的 `buildMessageBlock`（System / Event / Tip / Think / Tool 分支）、
  `buildStreamingItem`（`roleLabel`）、`buildGenPlaceholderItem`、`buildStreamingHeader`，
  拼在 1 列折叠标记后，列宽预算用 `markdown::utf8_display_width`。
- 轮次统计展开体：`msg.turn*` 十分钟一条，值为 `"  Model: {}"`，缩进两格与工具展开体对齐；
  使用处是 `message_list.cpp` 的 `turnStatsExpandedTextOf`（组装成多行文本）。
- 工具展开体字段：`tool.args` / `tool.result` 为 `"  args: "`、`"  result: "`；
  `tool.file`、`tool.noChanges` 两条现在没有调用点。使用处是 `buildMessageBlock` 的 Tool 分支。
- 中断标签：`interrupt.header`（`"[Interrupt] "`）用在 `message_list.cpp` 的 Tip 分支与
  `overlays_interrupt.cpp` 的表单头行；`interrupt.permissionBadge`（`"[Permission] "`）
  由权限卡片声明 labelKey，`overlays_interrupt.cpp` 渲染分段时每段前加一格。
- 顶栏行：`interrupts.barTitle`（`"  ! Pending Interrupts ({})"`）、
  `queue.barTitle`（`"  • Message Queue: {}"`）由 `input_bar.cpp` 渲染。
- 文件选择弹窗：`picker.path`（`"Path: "`）、`picker.image/audio/video`（`" Image 📷︎ "`）、
  `picker.tab_local/tab_server`（`" 💻 Local "`）、`picker.unsupported`（尾空格），使用处是
  `file_picker_overlay.cpp`。
- 标题文字：`banner.failed`（两侧各两个空格），使用处是 `message_list.cpp` 的
  `buildStatusArea`。
- 弹窗底栏提示：`interrupts.hint`、`interrupts.formHint`、`queue.hint`、`picker.hint`、
  `picker.hint_tabs`、`model.hint`、`model.form.hint`、`session.hint`、`settings.hint`、
  `update.hint`、`keybind.hint`、`menu.hint`、`about.hint`、`ctx.hint`、`overlay.scrollHint`，
  两侧各一个空格；都经 `tuiSurfaceFooterBar` / `tuiSurfacePopup` 居中显示
  （`surface.h`），空格只让居中位置偏一格。

表按字节对齐：键在字节 40 列，中文列在字节 121 列，单行条目整行 230 字节；英文超过 41 字的
条目把键单独放第一行，第二行放两列译文，同样 230 字节。

## 3. 方案

1. 用脚本改写表：46 条去掉首尾空格后按原对齐规则重新补齐（只改这 46 条，其余行不动）；
   `overlay.scrollHint` 原来跨两行的写法并回一行。
2. 改使用处，把间距加回去：
   - 角色标签、事件前缀、Tip 前缀：`fmt::format(" {} ", tr(...))`，列宽预算照旧按拼好的
     字符串算。
   - `msg.turn*`：`turnStatsExpandedTextOf` 每行加两格缩进。
   - `tool.args` / `tool.result`：两格缩进 + 尾空格。
   - `interrupt.header`：调用处补尾空格；`interrupt.permissionBadge` 渲染处已每段前一格，
     不用改。
   - `interrupts.barTitle` / `queue.barTitle`：调用处补两格缩进。
   - `banner.failed`：两侧各补两格。
   - `picker.*`：路径标签补尾空格，Tab 按钮两侧补一格，标题里的类型列表用一个空格连接，
     不支持提示的尾空格不再补。
3. 测试：`test_tui_settings.cpp` 的期望值改成不带空格的值；`test_i18n_table_integrity`
   加一条首尾空格检查。`test_tui_interrupt.cpp` 用 `trimSpaces` 查文案，不用改。
4. 文档：`tui_i18n.h` 的设计约定、`tui_i18n.cpp` 的表注释、`docs/zh-cn/design/tui.md`
   的文案约定各补一句；事件前缀的取值说明改成不带空格。

## 4. 边界与兼容

- 只有 `tr()` / `trf()` 的返回值变化，没有改函数签名与查词逻辑；`tr()` 仍然返回静态存储的
  文本，不拷贝。
- 插件提供的界面文本、技术字段标签（`args:` 这类协议内文本）不在翻译表里，不受影响。
- 渲染结果：除权限卡片头行两段之间由两格变一格外，其余位置的可见文本与原来一致。

## 5. 验证

- `agent/script/windows_debug_build.bat --quick`（改的是 client 与 test）
- `agentxx_test` 跑 `tui_settings`、`tui_interrupt`、`tui_scroll`、`tui_tool_header`、
  `tui_surface`、`tui_input`、`tui_widget`、`tui_form` 与 `boundaries`
- 抽查渲染文本的测试断言（`+ [Think] `、`+ [Tip] Warn · ` 等）是否仍然通过

## 6. 风险

- 漏改某个使用处会让相邻文字粘连；靠现有渲染测试里的整段文本断言捕捉。
- 表是手工对齐的长行，脚本改写后要核对每行仍是 230 字节、两列位置不变。
