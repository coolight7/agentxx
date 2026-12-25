# 实施记录

## 进度
- [x] 定位三个问题（日期 2026-12-25）
- [x] 工具报错文本去掉 Boost 源位置
- [x] TUI 附件路径定位修复
- [x] TUI 内置 tab id 加 `agentxx.` 前缀
- [x] 构建与测试验证

## 工具报错文本去掉 Boost 源位置
- `agent/lib/include/agentxx/util/tool_result.h`：新增 `stripBoostErrorLocationSuffix`，
  `toolResultTextForModel` 的 `Failed` 分支先清理正文
- `agent/lib/src/agent/async_work.cpp`：后台工具失败文本与异常错误文本同样清理
- `agent/test/core/test_misc_fixes.cpp`：新增 `test_tool_error_text_strip` 用例
  （带函数签名、只有文件:行号、多行、普通方括号不改、`ok` 原样）

## TUI 附件路径定位修复
- `agent/client/src/io/tui/components/message_list.cpp`：Windows 分支改用原生反斜杠路径 +
  `ShellExecuteW` 启动 `explorer.exe /select,<路径>`；目标不存在时记警告并跳过

## TUI 内置 tab id 前缀
- `agent/client/include/agentxx-client/io/tui/components/sidebar.h`：
  `xx_info` → `agentxx.info`，`xx_logs` → `agentxx.logs`
- `agent/test/client/test_tui_sidebar.cpp`：夹具使用真实常量并断言 `agentxx.` 前缀

## 验证
- `agent\script\windows_debug_build.bat --quick lib` / `--quick client` / `--quick test`：成功
- `agentxx_test --log-level warn misc_fixes tui_sidebar boundaries`：191 passed / 0 failed
- `agentxx_test --log-level warn toolcall_parallel toolcall_args event_tools`：461 passed / 0 failed
- `agentxx_test --log-level warn misc_fixes tui_sidebar boundaries async_work async_tools toolcall_parallel`：589 passed / 0 failed
- 手工验证：Windows 下 Explorer 的 `/select,` 需反斜杠路径（代码已 `make_preferred()`）；
  点击附件未能在本机自动验证，需运行时在 TUI 里点一次确认

## 遗留事项
- 无
