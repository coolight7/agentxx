# 翻译表条目去掉首尾空格

## 基准

- 日期：2027-01-02
- 提交：`8ad02426`
- 难度：B
- 分类：重构

## 目标

- `TuiI18nEntry` 的 en / zh 两列文本不带首尾空格，条目只写文字本身
- 间距与缩进由使用 `tr()/trf()` 的地方按版式自己加
- 翻译表自检加一条：条目不得带首尾空格，避免以后又写回去

## 状态

- 已完成 (2027-01-02)

## 范围

| 位置 | 内容 |
|---|---|
| `agent/client/src/io/tui/tui_i18n.cpp` | 翻译表 46 条带首尾空格的条目去掉空格，列对齐重新补齐；注释说明新约定 |
| `agent/client/include/agentxx-client/io/tui/framework/tui_i18n.h` | 设计约定补一条：条目不带首尾空格 |
| `agent/client/src/io/tui/components/message_list.cpp` | 角色标签、Tip 前缀、轮次统计缩进、工具参数字段、中断标签、标题文字的间距改由调用处拼接 |
| `agent/client/src/io/tui/components/input_bar.cpp` | 中断行 / 待发送队列行的两格缩进 |
| `agent/client/src/io/tui/components/file_picker_overlay.cpp` | 路径标签、类型标签、Tab 按钮、不支持提示的间距 |
| `agent/client/src/io/tui/components/overlays_interrupt.cpp` | 中断表单头行的 `[Interrupt]` 后空格 |
| `agent/test/client/test_tui_settings.cpp` | 期望值跟着去掉空格；自检加首尾空格检查 |
| `docs/zh-cn/design/tui.md` | 文案约定补一条；事件前缀的说明不再写带空格的取值 |

弹窗底栏提示（各个 `*.hint`）与 `overlay.scrollHint` 居中显示，去掉空格不影响排版，调用处不改。

## 关键决策

- 保持现有渲染结果不变：角色标签写成 `" [Think] "` 这样的调用处拼接，条目本身只有 `[Think]`
- 居中底栏的提示文案（`interrupts.hint`、`picker.hint` 等）直接去空格，不再补空格
- 权限标记 `interrupt.permissionBadge` 的尾空格去掉后，表单头行两段之间由两格变成一格
  （渲染处本来每段前加一格）

## 结论

- 翻译表 46 条去掉首尾空格并重排对齐，使用处按版式补回空格；翻译表自检增加首尾空格断言
- 验证：`windows_debug_build.bat --quick` 通过；`boundaries`、15 个 TUI 模块与 11 个其他
  客户端模块全过（共 11512 项），`interrupt_bus` 的 3 项失败是 Windows 下路径盘符写法
  的旧断言，与本次改动无关，详见 [work.md](work.md)
- 可见文本变化：权限卡片头行 `[权限]` 后由两格变一格；其余位置与原来一致
- 遗留：`tool.file`、`tool.noChanges` 两条没有调用点，仅按同一规则去掉空格，未删条目
