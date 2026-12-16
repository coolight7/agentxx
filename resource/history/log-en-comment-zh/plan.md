# 计划：日志改英文、注释改中文与用词统一

## 1. 背景

代码里的日志与注释此前是中英混用：同一个模块的日志一部分写中文、一部分写英文，注释同理。
另有一些注释用了产品文档里的说法（`东西`、`搞定` 这类口语词和黑话），读者要先猜它在指什么。
本次把三件事一次做完：日志统一英文、注释统一中文、用词按 `docs/zh-cn/design/writing-style.md`
换成常用说法。

## 2. 现状调查

改动前用脚本按字符串字面量扫描 `XX_LOG*` 调用，共 247 处中文日志消息；英文注释分布在：

- `agent/lib/include`（22 个文件）与 `agent/lib/src`（34 个文件）：`ffi_api.h`、`agent_host.cpp`、
  `base_agent.cpp`、`modelcall.cpp`、`toolcall.cpp`、`openai_provider.cpp`、`mcp_client.cpp`、
  `a2a_client.cpp`、`a2a_server.cpp`、`ws_io_transport.cpp`、`client_plugin_manager.cpp`、
  `summarization.cpp`、`feature/*`、`plugin/plugin_manager_*.cpp` 等。
- `agent/client`：`main.cpp`、`config_loader.cpp`、`agent_tui.cpp`、`tui_settings.h`。
- `agent/plugins`：`agentxx_chatbot`（14 个文件，日志改动最多）、`agentxx_ggml`、
  `agentxx_javascript_engine`、`agentxx_rag_search`、`agentxx_system_monitor` 等。
- `agent/test`、`agent/benchmark`：测试用例里的说明注释。
- 自研库：`cxx_utilxx`（`net_hub.cpp`、`tcp.cpp`、`tls_roots.cpp`、`http_client.cpp`）、
  `cxx_utilxx_base`（`regex.cpp`、`async_offload.h`）、`cxx_pluginxx`（`api/ui.h`、
  `host/ui_*.h`、`ui_content.cpp`、`ui_slots.cpp`、`runtime.h`）。

检查入口：`agent/test/core/test_boundaries.cpp` 的规则 15 会扫描代码注释、`docs/`、`AGENTS.md`
与四个自研库中的停用词，命中即失败。

## 3. 方案

1. 用临时脚本找出中文日志消息，逐文件把消息文字改成英文，参数与占位符不动。
2. 逐文件翻译英文注释；按句意写中文，不逐词替换。
3. 跑 `agentxx_test boundaries`，把规则 15 报出的词改掉。
4. 用临时脚本核对每条 `XX_LOG*` 的占位符数量与实参数量一致。
5. 构建并跑测试。

## 4. 边界与兼容

- 只改字符串字面量和注释，不改函数签名、协议字段、配置键、日志级别与参数个数。
- 日志文本没有对外约定，测试不依赖日志文字；`agentxx_test` 里的断言不读日志内容。
- `agent/third_party/` 里的上游仓库不动。

## 5. 验证

- `agent/script/windows_debug_build.bat --quick`
- `agentxx_test --log-level warn boundaries`
- `agentxx_test --log-level warn`（全量）
- 临时脚本：中文日志扫描、英文注释扫描、占位符数量核对。

## 6. 风险

- 改日志文字时漏掉或多余的 `{}` 会在运行期格式化出错：用脚本核对占位符数量。
- 译文引入停用词：由 `boundaries` 规则 15 检查。
- 只改文字与注释，不改逻辑，回滚就是还原对应文件的字符串与注释。
