# 实施记录

## 进度

### 测试源码审查修复（X-1 §8 清单）

- [x] P0-1 等待辅助与协程异常
  - 新增 `fixtures/bounded_wait.h/.cpp`：`waitIoUntil` / `waitIoUntilCond`（5ms 泵送，30s 上限，完成后再排空就绪回调）。
  - `coro_util.h` 的 `keepAliveRun` 接住异常并打印 `[detached coroutine threw]`。
  - `test_async_tools`、`test_agent_host`、`test_prompt_cache_prefix`、`test_event_subagent` 接入 `waitIoUntil`；超时记失败。
  - `test_event_subagent` / `test_async_tools` 的 `runOnIo` 捕获协程异常与异常文本，不再只靠完成标志。
  - `test_agent_host` 端口等待加 10s 截止；`io->run()` 改为 spawn stop + `waitIoUntil`。
  - `test_a2a` 的 `startServerThread` 加 10s 截止与线程 try/catch。
  - `test_plugins` 的 5 处等待改为 `waitUntil(pred, 30s)`（`cbDone` 改 `std::atomic`）；`cbStarted` 等待加 10s 截止。
  - 验证：`async_tools agent_host event_subagent prompt_cache_prefix a2a` 全绿。
- [x] P0-2 断言后解引用
  - `test_event_hub`：`queryEvent` / `queryWait` 的全部解引用改为先判空（`has_value()` + if 或 `&&` 短路）。
  - `test_event_delivery`：`watched`、`runtime`、`hub` 判空+提前返回；`inputs.front()` / `injects.front()` 判空；`queryWait` 判空。
  - `test_event_subagent`：`queryWait(watched->waitId)` 判空。
  - `test_filesystem_tools`：插件注册工具段新增 `toolFlag()` 安全取值与 `readTool` 判空。
  - `test_input_delivery`：`makeFixture` 等运行时就绪失败记失败；`Fixture` 新增 `queueState()/queuePaused()/queueSize()` 安全访问，替换 10 处直接解引用。
  - `test_interrupt_ui`：`findControl(single, "text")` 判空。
  - 验证：`event_hub event_delivery event_subagent input_delivery interrupt_ui` 全绿；`filesystem` 全绿。
- [x] P0-3 无验证用例
  - `test_plugin_net`：新增 `HangingHttpServer`（接受连接后不回响应），重写 `test_shutdown_cancels_pending`：请求发到本地悬停服务，等 accepted>0、断言 `state.done==false`，`netShutdownPlugin` 后断言 `PLUGINXX_OPERATOR_CANCELED`，再 cancel 返回 `ErrNotFound`。
  - `test_chatbot_core`：`|| true` 恒真循环改为逐段 `utilxx_base::utf8IsAvail(part)`。
  - `test_interrupt_bus`：`test_permission_relative_path` 改为断言具体期望值；`/*` 规则在 Windows 不匹配子路径，改在上级目录注册 `{parent}/*`。
  - `test_agent`：`test_agent_large_history` 加 `DaSimStateGuard`，预置 100 条带标记历史，断言消息保留、末条为回答、模拟器最后一次请求包含首尾标记且 >30KB。
  - 验证：`interrupt_bus plugin_net agent chatbot_core` 全绿。
- [x] P0-4 异常计通过 / 副本
  - `test_filesystem_tools` 4 个 catch：按异常文本（`empty` / `already exist` / `no match`）判定，非标准异常不再计通过；中文路径同样判定。
  - `test_mcp`：删除副本用例 `test_mcp_version_negotiation_unit`；`test_mcp_server_cross_version_stdio` 补两条 pairs（`2026-07-28`、空版本→`2024-11-05`）。
  - `test_openai_provider`：6 个 `extract_think_tags_*` 用例改为调用 `server::OpenAIProvider::extractThinkTags`。
  - `test_fake_provider`：更正文件头（任何错误都重试到 `llm.max_retry`；删掉不存在的压缩用例声明）。
  - 验证：`filesystem fake_provider openai_provider mcp` 全绿。
- [x] P1-1 全局状态与清理
  - `llm_simulator` 新增 `DaSimStateGuard`；`test_event_delivery` 三处改模拟器全局量的用例接入；`DaSimServer::stop()` / `startDaSimServer()` 补清空 `g_da_sim_response_script`。
  - `test_feature_points`：`DevModeGuard`；`ResettablePoint` 改 `shared_ptr` + `keepAliveRun` 按值捕获。
  - `test_console_state`：`ConsoleTestRestore` RAII（代码页/控制台模式/句柄恢复，幂等）。
  - `test_tui_tool_header`：`TerminalTrueColorScope` 作为 `ToolHeaderFixture` 首个成员（先设 TrueColor 再构造 theme）。
  - `tui_settings.h` 新增 `detachDb()`；`test_tui_settings` 的 `test_persist_to_db` 加 `PersistGuard` 局部守卫并断言清理结果。
  - `test_config_loader`：`BuiltinEnvGuard` 替换 5 处裸 `setBuiltinEnvVar`。
  - `test_plugin_sdk` / `test_plugin_bridge` / `test_plugin_executor` / `test_plugin_dispatch` 入口复位全局状态与计数器。
  - 验证：`feature_points plugin_sdk plugin_bridge plugin_executor plugin_dispatch event_delivery tui_tool_header tui_settings config_loader console_state` 全绿。
- [x] P1-2 大协程隔离
  - `test_plugins`：67 个 section 块外包 try/catch（std::exception + ...），失败记 `g_plugin_failed` 并打印 `[plugins] section N`。
  - `test_client_plugins`：52 个 section 块同样包 try/catch。
  - 验证：`plugins 757`、`client_plugins 1424` 全绿。
- [x] P1-3 时间依赖
  - `LazyScrollable` / `MessageListComponent`：`AGENTXX_TUI_TEST_ACCESS` 下新增 `expireWheelIgnoreWindow()`；`test_tui_scroll` 的滚轮忽略窗口改成长窗口 + 显式失效，删掉 20ms 窗口与 sleep 轮询。
  - `InputComponent`：内部时钟可注入（`setClockForTest`），`test_tui_input::test_paste_timeout_recovery` 用假时钟推进超时，不再 `sleep_for(2100ms)`。
  - `test_a2a`：6 处固定 200ms 等任务终态改为 `waitTaskTerminal`（轮询 `getTask` 状态，5s 上限，超时记失败）。
  - `test_event_subagent`：受理耗时断言窗口拉到 1200ms 延迟 + `<1000ms` 余量。
  - `test_event_hub`：`test_hub_no_time_expiry` 删除 sleep 并断言 `sweepExpired()==0`；等待超时用例用 `sweepExpired(now+1000)` 显式推进时间。
  - `test_plugins` 33 段：sleep 50ms 的上界从 120ms 放宽到 1000ms（只验下界，不测精度）。
  - `test_client_plugins` 30 段定时器 / 31.2 快捷键：固定 sleep 后断言精确 tick/hits 改为有界 `waitUntil` 等条件 + 反向有界等待。
  - `test_feature_points::test_inflight_reset_wakes_waiters`：等实现真正进入（`implEntered` 标志 + 有界轮询）再派等待方，`post` 让出执行权，等待改成截止时间循环。
  - `test_util_misc`：Throttle 用 `time_until_acquire()` 有界等待；Debounce 间隔取 1000ms 留出余量后轮询到 ready。
  - `test_tui_ui_items`：加载动画帧变化改为有界循环重渲染直到换帧。
  - 验证：`tui_scroll tui_input tui_ui_items util_misc event_hub event_subagent feature_points a2a plugins client_plugins` 全绿。
- [x] P1-4 静默跳过
  - `test_plugins` 39/40/43/43b 缺插件或缺宏分支加 `TEST_SKIP`；`test_plugin_host_mount` / `test_client_plugins` 的 `#ifdef` 缺失分支加 `TEST_SKIP`。
  - `test_tui_settings` 删除空壳用例 `test_tui_sync_follows_server_session_id`（及其调用）。
  - `test_ui_snapshot` 已有 `TEST_SKIP` 提示（X-9 已覆盖），保留。
- [x] P2-1 直接打印
  - 删除 `test_cancel` 的 `fprintf(stderr, "[cancel-*-dbg] ...")` 调试输出，并去掉只看打印结果的 `foundSlow`/无用 try-catch。
  - `test_http` / `test_ffi_c_api` / `test_screen_capture` 的 stdout/cerr 改为 `TEST_INFO` / `TEST_SKIP` / `TEST_FAIL` / `TEST_WARN`。
  - 5 个插件测试收尾的 `std::cout << "[INFO] ... done"` 改 `TEST_INFO`（去掉不再需要的 `<iostream>`）。
  - 清理 `test_tui_scroll` 的 `[DBG*]` fprintf 诊断块与无断言的场景 15a；`test_tui_stream` / `test_codegraph_tools` / `test_rag_search_tools` 的 fprintf/iostream 改 `TEST_FAIL`。
  - `test_mcp` / `test_network_timeout` / `test_remote_agent` / `test_websocket` / `test_openai_provider` / `test_anthropic_provider` 的进度 `std::cout` 改 `TEST_INFO`。
- [x] P2-2 重复夹具
  - `findPluginDir` 统一到 `fixtures/plugin_fixture.h/.cpp`，11 个测试文件删除本地副本并改引用（`test_llm_uncensored` 传 `allowManifestOnly=true`）。
  - `pumpIoUntil` 统一走 `bounded_wait`。
  - 剩余：`makeFixture` 与临时目录 `uniqueTempDir()` 工厂未统一（各夹具结构差异大，见遗留事项）。
- [x] P2-3 计数器、占位断言与过期注释
  - 61 个测试模块入口补计数器清零（原返回累计值）。
  - 删除 `XX_TEST_EXPECT_TRUE(true)` 占位断言；`test_input_delivery` 改成真实断言 + 失败诊断，`test_tui_stream` 改为对渲染结果/元素判空。
  - `test_tui_stream` 文件头采样说明与实际采样点一致。
  - `test_toolcall_args` 的 `T5` 改取 `AgentConfig{}.toolcallRepeatCheckThreshold`，不再写死 5；`test_banner_art` 末帧推进用 `bannerArtFrames().size()`。
- [x] 遗留：FFI 插件加载
  - `ffi_runtime.cpp`：`hostCfg.pluginList = config->plugins`；`rtCfg.loadPluginsInHost = true`。`ffi_c_api` 全绿。
- [x] 遗留：plugins Linux 超时
  - `test_plugins.cpp` 32.3：Windows 改用 `Start-Sleep -Seconds 5`，断言 `PLUGINXX_OPERATOR_FAILED` 且 payload 含 `timed out`；等待改 `waitUntil` 有界。
  - Windows 验证：`plugins` 757 通过 0 失败；Linux 侧待 WSL 复验。
- [x] 遗留：gate.ps1 -Build
  - 默认 windows-debug 且嵌套 lib 工程已配置时改走 `windows_debug_build.bat --quick all`；否则回退原顶层构建路径。
- [x] WSL/Linux 实跑补修
  - `bounded_wait.cpp`：`pumpOnce` / `drainReady` 调 `io->restart()`，修复上一轮 `run()` 跑到没工作后 io 保持停止态、后续泵送空转超时。
  - `test_async_work.cpp`：本地 `pumpIoUntil` 改用 `waitIoUntil`（30s 上限，超时记失败）；入口补 `g_aw_passed/g_aw_failed` 清零（原先把无界 `io->run()` 留在停止态 io 上，Linux 全量跑到该模块时内存持续增长被系统杀掉）。
  - `test_plugin_agent_runtime.cpp`：4 个 `EventSink` 提到 `PluginThreadFixture threads` 之前声明，保证插件线程先停、事件槽后销毁；`close_channel` / `unmount_root` 后的 `CLOSED` 断言改为 `waitUntil` 等事件到达，消除 Linux ASan heap-use-after-free 与竞态断言。
  - `llm_simulator.h`：`DaSimValue` 按键 `operator[]` 直接返回子节点副本，不再用 `Value{...}`（Json 有初始化列表构造，大括号会再包一层数组导致 `test_remote_agent` 附件断言找不到 `image_url`）。
  - `test_ftxui_text.cpp`：glibc/Android 的 `mallinfo2` 统计为 0 时返回 `nullopt`（链接 ASan 运行库但本编译单元未开 ASan 时读不到分配量）。
  - `gate.sh`：默认 `skip_allow` 增加 `plugins`（Linux 默认不编可选媒体/OCR 插件）与 `http`（DNS 超时用例需 root 且黑洞 DNS 生效，环境不满足时跳过）。

## 验证记录（Windows debug）

- `windows_debug_build.bat --quick test`：通过（仅既有 llama.cpp MSB8027 警告）。
- 本轮涉及测试模块全部实跑：
  - client/公共：`toolcall_args 306、ffi_c_api 630、config_loader 456、banner_art 5499、tui_settings 1948、tui_input 126、tui_interrupt 316、tui_scroll 1062、tui_lazy_view 3851、tui_sidebar 45、tui_context_overlay 117、tui_stream 180、tui_surface 868、console_state 25、tui_theme 40、tui_tool_header 179、tui_ui_items 342、tui_widget 217、tui_model 160、markdown_block 65、ftxui_text 38、markdown_flow 207`。
  - core：`boundaries 25、control_identity 59、control_info 116、control_uri 87、control_mcp 51、invisible_text 35、chatbot_core 623、regex 156、json 197、persist_semantics 35、prompt_stability 19、json_view 74、json_reflection 15、diff_util 63、events 21、observability 114、session_schema 123、writer_lease 25、test_modules 3、interrupt_ui 339、ui_items 117、ui_kit 268、event_stream 34、event_hub 318、event_delivery 65、event_subagent 68、async_tools 194、feature_points 170、media_prepare 48、interrupt_bus 217、agent_host 271、string_tools 18、local_host_runtime 66、worktree 25、http 406、network_timeout 49、websocket 254、control_commands 446、remote_agent 384、mcp 420、acp 79、a2a 215、openai_provider 573、input_delivery 152、fake_provider 41、session_admin 55、session_sync 38、prompt_cache_prefix 34、anthropic_provider 294、cancel 46、agent 228、usage_ledger 29、http_recorder 87、util_misc（含在 client 批次）`。
  - plugin：`plugin_runtime 844、plugin_sdk 166、plugin_bridge 72、codegraph 31、plugins 757、plugin_llm_uncensored 34、plugin_cleanup 95、plugin_feature 45、plugin_point 67、plugin_net 40、plugin_broadcast 113、plugin_dispatch 117、plugin_executor 677、plugin_resources 121、plugin_host_mount 148、plugin_agent_runtime 218、plugin_example_runtime 50、plugin_example_chatbot 271、plugin_multi_mount 48、plugin_multi_instance 82、client_plugins 1424`。
  - 全部 failed=0。
- 全量实跑（补修后）：`agentxx_test --log-level warn` 全部 159 个模块通过（passed=47773 failed=0 skipped=0）。

## 验证记录（WSL/Linux debug，12 并行完整构建）

- `linux_debug_build.sh` 完整构建 + 安装通过。
- 受影响模块实跑：`ffi_c_api 630、ftxui_text 38、event_subagent 68、async_tools 194、agent_host 271、prompt_cache_prefix 34、plugins 735（2 skipped）、plugin_agent_runtime 219、remote_agent 384` 全绿，无 ASan 报错。
- 全量实跑：`agentxx_test --log-level warn --skip-allow screen_capture,text_selection,plugins,http` 全部模块完成（passed=47586 failed=0 skipped=5；跳过项为 screen_capture 1、text_selection 1、http 1、plugins 2，均在 skip-allow 名单内）。
- `bash -n agent/script/gate.sh` 通过；带 `http`/`plugins` 的 `--skip-allow` 实跑退出码 0。

## 遗留事项

- macOS / iOS / Android 未实跑（环境限制）；Windows 与 WSL/Linux debug 已全量验证。
- `makeFixture` / 临时目录 `uniqueTempDir()` 工厂未进一步合并（各文件夹具结构不同，本轮只统一 `findPluginDir` 与 `pumpIoUntil`）。
- `screen_capture` / `text_selection` 需要平台权限，Linux `http` 的 DNS 超时用例需要 root 且黑洞 DNS 生效，未验证部分按 `--skip-allow` 跳过。
- `test_fake_provider` 3a 退避用例仍真实等待 2~4s（需要产品提供可配置退避基数或注入时钟，本轮未改产品）。
