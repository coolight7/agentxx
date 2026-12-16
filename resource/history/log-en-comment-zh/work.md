# 实施记录

## 进度

- [x] 第一步：日志消息改英文（2026-12-16）
- [x] 第二步：英文注释改中文
- [x] 第三步：用词检查与占位符核对
- [x] 第四步：全量测试

## 第一步：日志消息改英文

- 用临时脚本（按词法切分字符串）扫描 `XX_LOG*` 调用里的字符串字面量，改动前中文 247 处。
- 逐文件把消息文字改成英文，参数与占位符不动。涉及的主要文件：
  - `agent/lib`：`feature/feature.cpp`、`feature/points_context.cpp`、`feature/points_media.cpp`、
    `feature/registry.cpp`、`feature/feature.h`、`feature/registry.h`、`agent/agent_host.cpp`、
    `agent/attachment_prepare.cpp`、`agent/base_agent.cpp`、`agent/session_store.cpp`、
    `control/uri_scheme.cpp`、`nodes/modelcall.cpp`、`middlewares/summarization.cpp`、
    `plugin/plugin_manager_{dispatch,lifecycle,runtime,runtime_config,runtime_trigger,vtable}.cpp`、
    `plugin/plugin_mount.cpp`。
  - `agent/client`：`main.cpp`、`src/io/tui/agent_tui.cpp`。
  - `agent/plugins`：`agentxx_chatbot/*`（14 个文件，含 `platform/qq/*` 与 `platform/fake/*`）、
    `agentxx_javascript_engine/agentxx_javascript_engine.cpp`。
  - `agent/test`、`agent/benchmark`：`test_console_state.cpp`、`test_session_persistence.cpp`、
    `test_session_schema.cpp`、`test_usage_ledger.cpp`、`test_writer_lease.cpp`、
    `test_client_plugins.cpp`、`bench_resource_real.cpp`。
  - 自研库：`cxx_utilxx`（`net_hub.cpp`、`tcp.cpp`、`tls_roots.cpp`）、`cxx_utilxx_base`（`regex.cpp`）。
- 常用译法：功能埋点 `feature point`、上下文压缩 `compaction`、硬截断 `hard truncation`、
  人设 `persona`、账号 `account`、通道 `channel`、附件 `attachment`、后台任务 `async work`。
- 改完再扫：中文日志 0 处（脚本报出的 2 处是括号配对跨语句造成的误报，已逐个看原文确认）。

## 第二步：英文注释改中文

- 逐文件翻译英文说明注释，主要文件：`lib/include/agentxx` 22 个、`lib/src` 34 个、
  `client`（`config_loader.cpp`、`agent_tui.cpp`、`tui_settings.h` 等）、
  `plugins`（`rag_search_impl.h`、`cpu_gpu_monitor.h`、`tav_config.h`、`selftest.cpp` 等）、
  `test`/`benchmark`，以及 `cxx_pluginxx`（`api/ui.h`、`host/ui_*.h`、`ui_content.cpp`、
  `ui_slots.cpp`、`runtime.h`）和 `cxx_utilxx`（`http_client.cpp`）。
- 保留英文的只有标识符、JSON 示例、注释掉的代码与编译器报错原文。
- 翻译时引入的一处停用词（`ui.h` 里的 `东西`）在下一步改掉。

## 第三步：用词检查与占位符核对

- `agentxx_test --log-level warn boundaries`：规则 15 报出
  `cxx_pluginxx/include/pluginxx/api/ui.h:52` 的 `东西`，改成“需要显示界面时注册内容”，重跑 22 项全过。
- 临时脚本核对改动文件里 696 处 `XX_LOG*` 调用的占位符个数与实参个数：0 处不一致。
- `git ls-files --eol`：改动的文件都是 LF；检查过没有 BOM。

## 第四步：验证

- `agent/script/windows_debug_build.bat --quick`：构建通过。
- `agentxx_test --log-level warn boundaries`：passed=22 failed=0。
- 全量 `agentxx_test --log-level warn`：passed=45550 failed=0。

## 遗留事项

- 无。
