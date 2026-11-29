# 实施记录

## 进度

- [x] 收集完整警告清单 (debug 全量重编; release 全量重编时只跑到 cxx_* 结束就转去修, 其余与 debug 同源)
- [x] cxx_* 导出头的 C4251/C4275
- [x] agentxx 侧的 C4100 / C4456 / C4457 / C4458 / C4702 / C4996 / C4005 / C4505 / C4129 / C4189 / C4245 / C4834
- [x] debug 重编验证: `debug_verify1.log` / `debug_verify3.log` 均为 0 条 warning, 构建 exit=0
- [x] release 完整重编验证: clean 全量 `release_verify.log` (exit=0, 4872s) 里本项目代码只剩 3 条
      (benchmark 两条 + `bench_mem_probe.h` 引起的 xutility C4244) 与 kit 的 C4702、`test_memgrowth.cpp`
      的 C4101; 这些都是最后才看到的, 改完后用增量重编 `release_verify2.log` (exit=0, 2662s) 复核,
      本项目代码 **0 条**警告
- [x] debug 增量重编验证: `debug_verify4.log` (exit=0, 1553s), 0 条 warning
- [x] 跑一遍测试确认没有行为变化: 全量 148 个模块 / 44368 条断言, 1 条失败是
      `boundaries` 的用词规则命中一处注释 (既有问题, 与本次改动无关), 改掉后单跑 20/20 通过

## 逐项改动

### cxx_utilxx_base / cxx_utilxx / cxx_pluginxx

- 三个 `export.h` 各新增一对宏 `XXX_DLL_IFACE_WARN_PUSH` / `_POP`
  (MSVC 展开为 `#pragma warning(push)` + `disable : 4251 4275`, 其它平台展开为空),
  并在声明"导出类带标准库成员"的头文件里成对包住声明:
  `env.h` / `json.h` / `json_view.h` / `log.h` / `system.h` (base)、
  `http_client.h` / `http_error.h` / `http_header.h` / `http_server.h` / `tcp.h` /
  `udp.h` / `ws_client.h` (utilxx)、`broadcast_registry.h` / `capability_registry.h` (pluginxx)。
  理由写在各 `export.h` 的注释里: 库与使用方始终同一编译器 + 同一 CRT, 成员布局一致。
- `regex.cpp`: 两个构造函数里的 `flags` 形参本来就不参与 (用 `caseInsensitive` 决定),
  改成不具名 `unsigned int /*flags*/`。
- `string_util.cpp`: `autoConvertToUtf8(std::string_view, bool)` 的第二参不用, 去掉形参名。
- `http_client.cpp` / `ws_client.cpp` / `net_hub_tls.cpp`: OpenSSL 4.0 起 `SSL_set1_host`
  被标废弃 (C4996), 改用等价的参数层 API `X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host, 0)`。

### agent/lib

- `nodes/wrap_handle.h`: 三个错误回调的默认实现不引用形参, 形参不具名 (`/*in*/` 等)。
- `agent/io/client_event_sink.h`: 8 个默认空实现的形参不具名。
- `nodes/agentcall.cpp`: `onHandleEndError` 覆写不引用任何形参 → 全部不具名, 空函数体。
- `nodes/toolcall.cpp`:
  - `insertAbortedToolResults` 的 `result` 形参没有用到 → 删除 (两个调用点同步改);
    因此 `onHandleBaseRunError` 的 `result` 也变成未使用 → 形参不具名。
  - `onHandleStartError` 的 `item` 不具名。
  - `defStdoutLogOnToolcallEnd` 的 `in` 没有用到 → 删除形参 (声明在 `nodes/toolcall.h`,
    调用点是 `agent/code_agent.cpp` 的 `onToolcallEnd`)。
- `event/hub_text.cpp` + `event/hub.h`: `renderAwaitTimeout` 的 `EventWaitSpec` 形参没有用到
  → 只保留 `waitedMs`; 调用点 (`tools/async_tools.cpp`) 同步去掉只为传参而构造的 `spec`
  与随之失效的 `kAsyncDoneEvent` 常量。
- `agent/code_agent.cpp`、`agent/io/agent_server.cpp`、`agent/resource_applier.cpp`、
  `util/task_scope.cpp`: `catchError<bool>` 的 lambda 在 `rethrow_exception` 之后还写
  `return true` (不可达代码 C4702) → 改用 void 形态 `catchError(...)`, 回调里只记日志。
- `agent/context.cpp`: `getOrCreate` / `getOrCreateAsync` 里的局部 `sessionStore` 与成员同名
  → 改名 `localStore` (供 lambda 按值捕获的副本)。
- `event/event_stream.cpp`: `flushOpenStream` 里新声明的 `id` 遮蔽了同名的已取 id
  → 新声明改名 `rowId`。
- `middlewares/skill.cpp`: 循环里的 `name` 遮蔽成员 → `skillName`。
- `middlewares/summarization.cpp`:
  - 工具名局部 `name` 遮蔽成员 → `toolName`;
  - 会话消息引用 `messages` 与压缩分支里的拷贝同名 → 引用改名 `sessionMessages`
    (拷贝与它之后的所有引用保持原名, 行为不变)。
- `middlewares/middleware.cpp`: `getGraphDataToState` 的 `state` 形参未使用 → 不具名。
- `ffi/ffi_runtime.cpp`: `stop(std::string& err)` 的 `err` 未使用 → 不具名。
- `protocol/acp_server.cpp` / `mcp_server.cpp` / `mcp_client.cpp`: 未使用的形参不具名;
  `McpClient::createTools` 里多余的一次 `shared_from_this()` 删掉。
- `plugin/client_plugin_manager.cpp`: `xx_cquery_interface` 的 `host` 形参未使用 → 不具名。
- `plugin/client_plugin_manager_domain_services.cpp`: 两个 `else if` 分支各自声明 `owner`
  遮蔽前一个 → 后一个改名 `pluginOwner`。
- `plugin/plugin_manager_vtable.cpp`: 局部 `ud` 遮蔽函数形参 → `eventUserData`。
- `plugin/plugin_manager_runtime.cpp` / `plugin/plugin_mount.cpp`: 函数内重复 `host_.lock()`
  并与已有局部 `host` 同名 → 直接复用前面已校验过的 `host`。
- `tools/git_worktree.cpp`: create/remove 两条路径里的局部 `name` 遮蔽成员 → `worktreeName` /
  `targetWorktreeName` (含 lambda 捕获)。
- `agent/io/agent_server.cpp` 之外, `agent/agent_server` 的同类不可达代码同上。

### agent/client

- `main.cpp`: `AGENTXX_LOG_MODULES` 由 `std::getenv` (MSVC C4996) 改为 `utilxx_base::getEnv`。
- `io/tui/components/message_list.cpp` + 头文件:
  - `buildStreamingHeader` 的 `st` 形参没有用到 → 去掉形参 (唯一调用点同步);
  - `retryButtonBox` 的 `for` 循环第一轮必返回, 后面的 `return` 不可达 → 改为取首项的 `if`。
- `io/tui/ui_components.cpp`: Block 分支里的 `Insets pad` 遮蔽前面的缩进字符串 `pad`
  → `blockPad`。

### agent/plugins

- `agentxx_codegraph/codegraph_manager.cpp`: 自建的 `XX_LOG*` 宏与 `utilxx_base/log.h` 同名
  (按实例 `this->log` 记日志), 先 `#undef` 再重定义并写明原因。
- `agentxx_filesystem/filesystem_impl.h`: 三个执行体的 `isCanceled` 形参不参与 (注释已说明
  只是为了签名一致) → 不具名。
- `agentxx_javascript_engine`: 能力入口 `jsKindStart` 的 `method` 形参未使用 → 不具名。
- `agentxx_llm_uncensored`: 未使用的 `uncensoredAgentStart` 删除, 顶部注释里的引用同步改掉。
- `agentxx_planning`: `planningSetup` 里取了没用的局部 `host` 删除。
- `agentxx_text_selection_monitor`: `OBJID_CLIENT`(LONG) 传给要求 DWORD 的形参 → `static_cast<DWORD>`。
- `agentxx_chatbot`: `spawnIo` 的形参 `work` 遮蔽同名成员 → `task`。
- 示例插件 (`example_event` / `example_feature` / `example_graph_node` / `example_multi_mount`):
  没人使用的 `*GuardLogger` 删除; 初始化 lambda 的 `ctx` 形参不具名。
  `example_resources` / `example_runtime` 的初始化 lambda 同样处理。

### agent/test

- `test/core/test_websocket.cpp` (22 处) 与 `test_network_timeout.cpp` (1 处):
  `co_await client->sendText/sendClose` 丢弃 `[[nodiscard]]` 结果 (C4834) → 显式 `(void)`。
- `test/core/test_boundaries.cpp`: 局部 `rest` 遮蔽外层 → `tail`。
- `test/core/test_util_misc.cpp`: lambda 形参 `errmsg` 未使用 → 不具名。
- `test/client/test_mermaid_state.cpp`: `NOMINMAX` 重复定义 → `#ifndef` 保护。
- `test/client/test_tui_tool_header.cpp`: 未使用的 `makeTestString` 删除。
- `test/client/test_tui_ui_items.cpp`: `collapseExpanded` 回调的第二形参未使用 → 不具名。
- `test/client/test_ui_snapshot.cpp` / `test/include/agentxx-test/core/schema_artifact.h`:
  `std::getenv` → `utilxx_base::getEnv`。
- `test/plugin/dso_plugins/test_client_start_fail`: 字符串里写错的转义 `{"{\json\:"}`
  → `{"json":` (C4129); 该插件只用纯 C ABI 头 (不链工具库), 读测试开关仍用 `std::getenv`,
  在调用处用 `#pragma warning` 局部关掉 C4996。
- `test/plugin/dso_plugins/test_start_fail`: `error_out` 形参未使用 → 不具名。
- `test/plugin/test_client_plugins.cpp` / `test_plugins.cpp` / `test_plugin_multi_instance.cpp`:
  内层变量与同函数外层同名 (inst / mgr / jsInst / hasAssistant / unloaded / ex) → 各自改名。
- `test/plugin/test_plugin_agent_runtime.cpp`: 取了没用的 `victimId` 删除。

### 只在 Release 出现的几条 (最后补)

- `benchmark/bench_resource_real.cpp`:
  - `_open("NUL")` 被标 C4996 → 改 `_sopen_s(&fd, "NUL", _O_RDONLY, _SH_DENYNO, _S_IREAD)`;
  - `startHeadlessWsClient` 的 `plugins` 形参没用到 → 不具名。
- `benchmark/bench_mem_probe.h`: 用 `std::string(buf.begin(), buf.end())` 拼路径会经
  `std::string` 的迭代器构造函数把 `char` 转成 `wchar_t`(C4244, 报在 MSVC 的头 xutility 里)
  → 改为 `utilxx_base::pathToUtf8Generic(std::filesystem::path{buf})`。
- `test/core/test_memgrowth.cpp`: 三处 `#ifdef _MSC_VER` 的 CRT 堆快照在 Release 下
  `_CrtMemCheckpoint`/`_CrtMemDifference` 是空宏, 于是 `crtA`/`crtB` 变成未引用变量 (C4101)
  → 三处统一改成 `#if defined(_MSC_VER) && defined(_DEBUG)` (Debug 的 `/MDd` 定义 `_DEBUG`,
  原来的测量在 Debug 下照旧生效)。
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h` 的 `detail::invokeGraphNode`:
  测试里注册了一个只写 `throw` 的节点 lambda, LTO 内联后下面的 `return` 被判不可达 (C4702)
  → 该函数前后加 MSVC 专属的 `#pragma warning(push)/disable : 4702/pop`, 并写明原因
  (节点实现可以只抛出), 不在别处放宽这条警告。

### 测试跑出来的既有问题 (顺手修)

- `test/plugin/test_plugin_broadcast.cpp:358` 注释里的 `落地` 命中 `boundaries` 的"称呼与用词"
  禁用词表, 导致整份测试红 → 改成"等它跑完"。这行是上一次提交 (f26f26d8) 留下的, 与本次改动无关。

## 遇到的问题

- 内层构建清理后第一次 debug 全量重编在 test 阶段以非零退出, 日志里没有任何 `error`
  (编译器进程被系统杀掉/瞬时故障), 再次增量重编即通过 —— 属环境问题, 与方法无关。
- `agent/agent_server.cpp` 实际路径是 `agent/lib/src/agent/io/agent_server.cpp`。
- 取消后台构建任务只杀了外层 `pwsh/cmd`, 内层 MSBuild 进程树还在跑; 之后立刻再起一次构建
  会因为 `.obj` 被占用报 `C1083: Permission denied`。处理: `taskkill /PID <根 cmd> /T /F`
  清干净再重编。
- 改 `git_worktree.cpp` 时, 用 fixture 文本 `                        name,` 做替换误改了
  `bindSession` 的形参名 (第一个匹配), 编译报 `C2065: "name": 未声明的标识符`;
  改成带上下文的 old_str 修正 —— 提换短行时要用周围行做锚点。
- release 下 `third_party/uchardet` 的 `nsMBCSGroupProber.cpp(C4701)` 是 LTO 链接阶段
  由 cxx_utilxx_base 报出的, 代码属于第三方依赖, 本次不动 (按用户要求)。
- 判断"改完没生效"要先确认安装头刷新了: test/client 用的是
  `{build}/agentxx-project-install/include` 里的副本, 增量编译内层 test 目录不会刷新它;
  本次靠顶层构建的 install 步骤 (last-write 变了) 才算数。

## release 剩余警告 (全部在第三方依赖里, 本次不动)

`release_verify2.log` 共 30 条 (去重 21 处), 全部落在 `third_party/` 与 codegraph 的构建产物里:

| 位置 | 代码 | 条数 |
| --- | --- | --- |
| `third_party/quickjs/quickjs.c` | C4701 / C4702 | 14 |
| `third_party/uchardet/src/nsMBCSGroupProber.cpp:336` | C4701 | 每个 LTO 链接目标各一条 |
| `third_party/codegraph-cpp/node_modules/**` (tree-sitter 系 scanner) | C4701 / C4702 | 5 |
| `{build}/codegraph_repo-build/lang-swift-scanner-fixed.c:889` | C4701 | 1 |

## 验证数据

| 构建 | 日志 | 结果 | 本项目代码警告 |
| --- | --- | --- | --- |
| Debug clean 全量 | `debug_verify1.log` + `debug_verify3.log` | exit=0 (2618s) | 0 |
| Debug 增量 (最后三处改动后) | `debug_verify4.log` | exit=0 (1553s) | 0 |
| Release clean 全量 | `release_verify.log` | exit=0 (4872s) | 6 条 / 5 处 (随后已全部修) |
| Release 增量 (最后三处改动后) | `release_verify2.log` | exit=0 (2662s) | 0 |

测试: `agentxx_test.exe --log-level warn` 全量 148 个模块 / passed=44368 / failed=1
(即上面那处用词), 改后 `agentxx_test.exe boundaries` 20/20 通过。
