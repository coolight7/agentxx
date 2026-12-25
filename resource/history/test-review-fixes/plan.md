# 计划：测试源码通读修复与遗留问题处理

## 1. 背景
`architecture-review-2` 第 8 批完成了测试用例源码通读（X-1），报告 §8 给出按 P0/P1/P2 排的修复清单，但当时只出报告没有改测试代码。之后又残留了三个可处理的问题：
- `ffi_c_api` 的 `testHilInterrupt` 3 条失败（Windows 与 Linux 都复现）；
- `plugins` 在 Linux 上 1 条平台相关失败（`test_plugins.cpp:2309`）；
- Windows `gate.ps1 -Build` 走顶层 ExternalProject，会重新配置并安装约 40 个依赖工程，实际不可用。

## 2. 现状调查
- 等待辅助无超时：`agent/test/core/test_async_tools.cpp:50`、`core/test_agent_host.cpp:70`、`core/test_event_subagent.cpp:163/186`、`core/test_prompt_cache_prefix.cpp` 的 `pumpIoUntil`；`core/test_a2a.cpp:222` 的 `startServerThread`；`plugin/test_plugins.cpp:1821/2214/2258/2304/2778` 的 `while` 等待。
- 断言后解引用：`core/test_event_delivery.cpp:242/306`、`core/test_event_hub.cpp:552/673/679/1324/227/290/302`、`core/test_event_subagent.cpp:384`、`core/test_filesystem_tools.cpp:3317` 起、`core/test_input_delivery.cpp:307`、`core/test_interrupt_ui.cpp:293`。
- 无验证用例：`plugin/test_plugin_net.cpp` 的 `test_shutdown_cancels_pending`（循环条件写反 + 恒真断言）、`core/test_chatbot_core.cpp:237` 的 `|| true`、`core/test_interrupt_bus.cpp:377/404` 只断言两边相等、`core/test_agent.cpp:939` 的「大历史」只有一轮。
- 异常计通过 / 副本测试：`core/test_filesystem_tools.cpp:924/1266/1452/2916`、`core/test_mcp.cpp:85`、`core/test_openai_provider.cpp:1307`、`core/test_fake_provider.cpp:12` 文件头与实际不符。
- 全局状态：`core/test_event_delivery.cpp:459` 等的 `g_da_sim_*`、`core/test_feature_points.cpp:843` 的 `devMode` 与 `:1142` 的分离协程捕获栈引用、`client/test_console_state.cpp:126` 的控制台代码页、`client/test_tui_tool_header.cpp:599` 的颜色能力、`client/test_tui_settings.cpp:701` 的 `attachDb`、`client/test_config_loader.cpp:1131` 的内置变量、`plugin/test_plugin_sdk.cpp` 与 `plugin/test_plugin_bridge.cpp` 的文件级全局。
- 大协程无隔离：`plugin/test_client_plugins.cpp`（单个协程 8300 行）、`plugin/test_plugins.cpp`。
- 真实时间依赖：`client/test_tui_scroll.cpp:669` 的 20ms 滚轮忽略窗口与 1s 轮询、`client/test_tui_input.cpp:296` 的 2.1s 粘贴超时，以及 §5.1 的代表项（`client/test_tui_interrupt.cpp`、`client/test_tui_ui_items.cpp`、`client/test_tui_widget.cpp`、`core/test_a2a.cpp`、`core/test_http.cpp`、`core/test_remote_agent.cpp`、`plugin/test_plugins.cpp` 等）。
- 静默跳过：`plugin/test_plugins.cpp:3915/3969/4269/43b`、`plugin/test_plugin_host_mount.cpp`、`plugin/test_client_plugins.cpp:26 段`、`client/test_tui_settings.cpp:1119`、`client/test_ui_snapshot.cpp:265`、`core/test_command_tools.cpp:567`。
- 直接打印：`core/test_cancel.cpp:341` 起、`core/test_http.cpp:902` 起、`test/test_ffi_c_api.cpp:1903/2215`、`plugin/test_screen_capture.cpp`、5 个插件测试的 `[INFO] ... done`；另有 `core/test_mcp.cpp:4149`、`core/test_network_timeout.cpp:495`、`core/test_openai_provider.cpp:5840`、`core/test_anthropic_provider.cpp:2716`、`core/test_websocket.cpp`、`core/test_remote_agent.cpp:4070`、`core/test_rag_search_tools.cpp`、`core/test_memgrowth.cpp` 等。
- 计数器入口不清零：`test_async_tools`、`test_diff_util`?（列出幂等）、`test_filesystem_tools`、`test_input_delivery`、`test_jsonl_mode`、`test_mcp`、`test_network_timeout`、`test_media_prepare`、`test_observability`、`test_persist_semantics`、`test_prompt_sources`、`test_regex`、`test_session_admin`、`test_session_schema`、`test_session_sync`、`test_prompt_stability`、`test_string_tools`、`test_usage_ledger`、`test_worktree`、`test_writer_lease`、`test_ui_kit`、`test_web_search_tools`、`test_websocket`、`test_control_commands`、`test_datetime_tool`、`test_test_modules`、`test_training`、`test_ui_items`、`test_toolcall_parallel`? 按报告逐项核对。
- 遗留：`ffi_c_api` 的 `testHilInterrupt` 失败根因已定位：`AgentHost::create` 在构造时把 `pluginHost_` 注入上下文，`BaseAgent::init` 因 `ownsPluginHost_ == false` 不加载配置插件，而 FFI 又把 `loadPluginsInHost` 设为 `false`，且 `hostCfg.pluginList` 没有填，结果插件一个都没加载（`tool.list` 只有内置工具）。

## 3. 方案
按报告 §8 的顺序分步实施，每步完成后用目标模块测试验证：

1. **等待辅助与协程异常（P0-1）**：新增 `fixtures/bounded_wait.h/.cpp`（`waitIoUntil` 返回是否按时完成）；`test_async_tools` / `test_agent_host` / `test_prompt_cache_prefix` / `test_event_subagent` / `test_a2a` 接入 30 秒上限与异常记录；`test_plugins` 的 `while` 等待改为带 deadline 的轮询。
2. **断言后解引用（P0-2）**：逐处判空并提前返回或使用可选值守卫；同步把同一类未列出的相邻位置（`event_hub`、`filesystem_tools` 3317 段）。
3. **无验证用例（P0-3）**：重写 `plugin_net` 在途取消用例（本地 2 秒延迟端点，发起后取消并等状态为 CANCELED）；`chatbot_core:237` 改为真实 UTF-8 合法性断言；`interrupt_bus:377/404` 补具体期望；`agent:939` 预置多轮大历史并断言请求体与消息数。
4. **异常计通过 / 副本（P0-4）**：`filesystem_tools` 的 catch 分支改为按预期错误文本判定，其余记失败；`test_mcp` 删除自写 `testNegotiate` 副本改测生产函数（导出或经 `runStdio`）；`test_openai_provider` 的 6 个副本用例改调 `OpenAIProvider::extractThinkTags`；`test_fake_provider` 文件头更正并补 `context_length_exceeded` 压缩用例。
5. **全局状态与清理（P1-1）**：为 `g_da_sim_*` 增加快照/恢复守卫（或复用模拟器重置接口）；`feature_points` 的 `devMode` 加作用域守卫、分离协程捕获共享状态并等待收尾；`console_state` 控制台代码页 RAII；`tui_tool_header` 颜色能力 RAII；`tui_settings` 增加 `detachDb`（或恢复无 db 状态）；`config_loader` 内置变量 RAII；`plugin_sdk` / `plugin_bridge` 全局按用例重置。
6. **大协程隔离（P1-2）**：`client_plugins` 每段包 try/catch（封装 `runSection` 协程），`test_plugins` 拆子函数并包 try/catch。
7. **时间依赖（P1-3）**：`tui_scroll` 用组件提供的立即过期入口或放宽窗口并把轮询超时写成失败；`tui_input` 粘贴超时改为按条件等待并可注入时钟；按报告 §5.1 的代表项把固定等待改「等条件 + 上界」。
8. **静默跳过（P1-4）**：上述几处改为 `TEST_SKIP` 或真实失败。
9. **直接打印（P2-1）**：改为 `XX_LOGI` / `TEST_INFO` 或删除调试输出。
10. **重复夹具（P2-2）**：`findPluginDir` 统一到 `fixtures/plugin_fixture.h/.cpp`；`pumpIoUntil` 统一到 `bounded_wait`。
11. **计数器与占位断言/过期注释（P2-3）**：各模块入口清零计数器；删 `XX_TEST_EXPECT_TRUE(true)` 占位断言；修正报告指出的过期注释。
12. **遗留问题**：修复 FFI 插件加载（`ffi_runtime` 把 `config->plugins` 交给 `AgentHost::pluginList` 并让运行壳在 host 加载插件）；`plugins` Linux 超时用例两端统一用真实睡眠命令并断言 `FAILED` + `timed out`；`gate.ps1 -Build` 改为调用 `windows_debug_build.bat --quick all` 后构建插件。

## 4. 边界与兼容
- 只改测试与上述两处产品/脚本修复；不改对外接口。`TUISettings::detachDb` 属内部客户端类接口，若新增只加测试所需的最小入口。
- 不改 `agent/third_party/`；不碰 `resource/history/architecture-review-2/` 旧记录。

## 5. 验证
- `agent/script/windows_debug_build.bat --quick all` 通过。
- `agentxx_test --log-level warn -f --skip-allow screen_capture,text_selection boundaries <受影响模块>` 全绿；尽可能跑全量 `-f`。
- WSL：重建 `linux-debug` 后跑 `plugins` / `ffi_c_api` 与受影响模块；`bash -n` 检查脚本。
- `boundaries` 用词检查与 `git ls-files --eol` 检查新文件 LF。

## 6. 风险
- 测试代码量大，逐处改动可能引入编译错误或新的假失败；每批编译并用目标模块测试验证。
- FFI 插件加载改动会影响所有带 `plugins` 配置的 FFI 调用，需跑 `ffi_c_api` 全模块覆盖。
- 时间相关用例调整后需确保断言仍有意义而不是放宽到恒过。
