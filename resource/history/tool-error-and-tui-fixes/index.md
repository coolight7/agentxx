# 工具报错与 TUI 三个问题修复

## 基准
- 日期：2026-12-26
- 提交：`558062f6`
- 难度：C
- 分类：bug 修复

## 目标
- 去掉工具报错文本里 Boost 错误码附带的源位置（文件、行号、C++ 函数签名）
- 修复 TUI 点击附件后在文件管理器中定位失败、总是打开默认 C 盘路径的问题
- 内置侧边栏 tab id 改用 `agentxx.` 前缀

## 状态
- 已完成

## 范围
- `agent/lib/include/agentxx/util/tool_result.h`：失败工具结果的正文清理
- `agent/lib/src/agent/async_work.cpp`：后台工具任务失败文本同样处理
- `agent/client/src/io/tui/components/message_list.cpp`：Windows 下附件定位
- `agent/client/include/agentxx-client/io/tui/components/sidebar.h`：内置 tab id
- 测试：`test_misc_fixes`、`test_tui_sidebar`

## 关键决策
- Boost 源位置在格式化失败文本时按字符串形态去掉，只保留方括号里的错误码；
  不改 `agent/third_party/`（cxx_utilxx / boost）的编译参数与源码
- Windows 附件定位改用 `ShellExecuteW` 直接启动 `explorer.exe`，先把通用路径转成原生反斜杠路径；
  目标不存在时不启动 Explorer（否则它会打开默认目录）

## 结论
- 三个问题均已修复，`misc_fixes` / `tui_sidebar` / `boundaries` 等测试通过（见 work.md）
