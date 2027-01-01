# 计划：对外名字里的缩写改成完整单词（EVT → EVENT 等）

## 1. 背景

对外头文件里的名字有缩写：FFI 事件枚举叫 `AGENTXX_FFI_EVT_*`，插件通道事件枚举叫
`AGENTXX_PLUGIN_CHANNEL_EVT_*`，后台任务事件阶段叫 `AGENTXX_PLUGIN_ASYNC_WORK_EVT_*`，
注释与设计文档里还把它们简写成 `EVT_READY`、`EVT_STOPPED`。名字里省掉几个字母，读的人
要多猜一次；项目上一轮破坏性重构还没发布，现在改这些名字不需要留兼容。

同时把仓库里其余缩写查一遍，列出还值得改成完整单词的候选，等确认后再改。

## 2. 现状调查

### 2.1 事件名字是编译期常量，不进数据

- FFI：`agent/lib/include/agentxx/ffi_api.h` 的 `enum AgentxxFFIEventType`（20 个值），
  回调 `AgentxxFFICallbacks::on_event(int32_t type, ...)` 的 `type` 是整数。
- 插件通道：`agent/lib/include/agentxx/plugin/api/plugin_api.h` 的
  `enum AgentxxPluginChannelEventKind`（17 个值，最后一个是 `_COUNT`），
  事件结构 `AgentxxPluginChannelEvent::kind` 是整数。
- 插件后台任务：同一头文件的 4 个宏 `AGENTXX_PLUGIN_ASYNC_WORK_EVT_*`，
  交给 `AgentxxPluginAsyncWorkEventFn(user_data, phase, payload_json)`。

三条都是纯编译期名字：会话库、wire 协议、FFI 应答 JSON 里都没有这些字符串，改名不动数据格式、
不动 API 版本号，也不必保留旧名的别名。

### 2.2 用到这些名字的位置

| 位置 | 文件 | 命中行数 |
|---|---|---|
| FFI 头 | `agent/lib/include/agentxx/ffi_api.h` | 46 |
| FFI 发送与注释 | `agent/lib/src/ffi/ffi_client_io.cpp` / `.h`、`ffi_runtime.cpp` / `.h`、`ffi_ops.cpp` / `.h`、`ffi_client_plugin.cpp` / `.h`、`ffi_api.cpp` | 63 |
| 插件接口头 | `agent/lib/include/agentxx/plugin/api/plugin_api.h`、`agent_plugin_kit.h`、`client_plugin_api.h`、`plugin_interfaces.h`、`plugin/client/client_plugin_manager.h`、`agent/io/plugin_channel_agent_io.h` | 30 |
| 插件通道实现 | `agent/lib/src/agent/io/plugin_channel_agent_io.cpp`、`plugin_manager_runtime.cpp`、`agent/io/client_io.cpp` | 22 |
| 内置与示例插件 | `agent/plugins/agentxx_chatbot/*`、`agentxx_javascript_engine/*`、`agentxx_planning/planning_client.cpp`、`example_runtime/example_runtime.cpp` | 66 |
| 测试与基准 | `agent/test/test_ffi_c_api.cpp`、`plugin/test_plugin_agent_runtime.cpp`、`plugin/test_client_plugins.cpp`、`agent/benchmark/bench_resource.cpp` | 95 |
| Dart 绑定与示例 | `agent/ffi/dart/lib/agentxx_ffi_bindings.dart`、`ffigen.yaml`、`README.md`、`agent/example/ffi/dart/*` | 99 |
| 文档 | `docs/zh-cn/design/{ffi,plugins,ui-layer,benchmark}.md`、`docs/en/design/{ffi,plugins,ui-layer}.md` | 123 |

事件实际发出的位置：

- `FfiClientIO::emitEvent` 一族（`ffi_client_io.cpp`）：`EVT_READY` / `EVT_RESULT` / `EVT_DELTA` /
  `EVT_DELTA_TEXT_BATCH` / `EVT_SYNC` / `EVT_TURN_END` / `EVT_CONTEXT_STATS` / `EVT_MODEL_INFO` /
  `EVT_PERMISSION_STATE` / `EVT_MESSAGE_QUEUE` / `EVT_PLUGIN_DATA` / `EVT_ERROR` /
  `EVT_HOST_TOOL_CALL` / `EVT_HOST_TOOL_CANCELED` / `EVT_INTERRUPT_REQ` / `EVT_INTERRUPT_EXPIRED` /
  `EVT_CLIENT_PLUGIN`；
- `FfiRuntime::emitOwnedEvent`（`ffi_runtime.cpp:647`）发 `EVT_STOPPED`；
- `PluginChannelAgentIO::emit`（`plugin_channel_agent_io.cpp`）发通道事件 17 处；
- `plugin_manager_runtime.cpp`（619、621、661、727 行）发 `TURN_START` / `TURN_END` / `READY` / `CLOSED`。

### 2.3 两处要顺手改的旧名字

- `agent/plugins/agentxx_planning/planning_client.cpp:28` 注释写 `EVT_SESSION_SWITCH`，这个事件名早已
  不存在，现在的做法是订阅广播 `agentxx.client.session_switch`（同文件 627 行）。
- `agent/lib/src/agent/io/host_endpoint.cpp:48` 与 `agent/test/core/test_event_hub.cpp:179` 的局部常量
  `kEvtClientAttached` / `kEvtServerPlugins` / `kEvtPrefix` 用的也是 `Evt` 缩写。

### 2.4 生成物

- `agent/ffi/dart/lib/agentxx_ffi_bindings.dart` 由 ffigen 从 `ffi_api.h` 生成
  （`agent/script/gen_ffi_dart_bindings.ps1`），本次按同一规则手改，枚举常量仍按字母排序。
- `TODOS.md:40` 记着「AGENTXX_FFI_EVT_* 重构为 AGENTXX_FFI_EVENT_*」，本次做完删除。

## 3. 方案

1. 头文件里的常量：`AGENTXX_FFI_EVT_` → `AGENTXX_FFI_EVENT_`、`AGENTXX_PLUGIN_CHANNEL_EVT_` →
   `AGENTXX_PLUGIN_CHANNEL_EVENT_`、`AGENTXX_PLUGIN_ASYNC_WORK_EVT_` →
   `AGENTXX_PLUGIN_ASYNC_WORK_EVENT_`；注释与文档里的简写 `EVT_XXX` → `EVENT_XXX`。
2. 同一轮扫过所有源码、测试、基准、插件、文档、Dart 绑定与示例，规则同上（只替换整词 `EVT_`，
   不对其它缩写动手）。
3. 单独两处手改：`planning_client.cpp` 的 `EVT_SESSION_SWITCH` 注释改成现在的广播名；
   三个 `kEvt*` 常量改成 `kEvent*`。
4. 删掉 `TODOS.md` 里对应的待办。
5. 构建、跑测试、全仓库确认没有 `EVT_` 残留（`resource/history/` 与 `agent/third_party/` 除外）。

## 4. 边界与兼容

- 不保留旧名字的别名：上一轮破坏性重构还没发布，插件与本库一起重新编译。
- 不改 API 版本号：没有删除、增加或改动任何导出符号，只改了常量名。
- 改完需要重编插件动态库（插件 API 头变了），本机用 `agent/script/build_plugins.sh` 编；
  测试里用到插件动态库的用例依赖它。
- 旧会话库、配置、wire JSON 里没有这些名字，不需要迁移。

## 5. 验证

- 残留检查：`grep -rn 'EVT_'`（排除 `agent/build`、`agent/third_party`、`resource/history`）。
- 构建：`cmake --build agent/build/linux-release --config Release`（本机已有 release 构建目录，
  增量编译；改的是公共头，重编面较大）。
- 测试：`agentxx_test --log-level warn boundaries ffi_c_api plugin_runtime plugin_bridge plugin_sdk`，
  再跑与事件相关的 `events`、以及全量回归。
- 插件：`agent/script/build_plugins.sh --config Release --build-dir agent/build/linux-release`。

## 6. 风险

- 改的是公共头，编译面广；漏改一处就是编译错误，不会静默出错。
- 文档里的 `EVT_XXX` 简写要逐处替换，避免只改了一半。
- Dart 绑定是生成物，若日后重新生成，结果应与手改一致。

## 7. 其它缩写排查

统计范围：`agent/{lib,client,plugins,test,ffi,example,schema,benchmark,script}`、`docs`；
不含 `agent/build`、`agent/third_party`、`resource/history`。计数是标识符里出现的次数。

### 7.1 建议改（对外 ABI 名字，改动价值高）

| 缩写 | 次数 | 代表名字 | 建议 | 影响面 |
|---|---|---|---|---|
| `ERR` | 781 | `AGENTXX_FFI_ERR_STATE`、`AGENTXX_RESULT_ERR_ARG`、`PLUGINXX_RESULT_ERR_*` | 改 `ERROR` | FFI 头 + 插件结果码 + 文档，和本次 `EVT` 同一类，机械替换 |
| `IFACE` | 434 | `PLUGINXX_IFACE_LOG`、`AGENTXX_PLUGIN_IFACE_AGENT_TOOLS`、`AGENTXX_IFACE_CLIENT_UI`、`ifaceHas` | 改 `INTERFACE` | 插件接口表标识、版本号宏、C++ 侧的 `iface*` 辅助函数，改动面最大 |
| `GEN` | 6 | `AGENTXX_PLUGIN_CHANNEL_EVENT_GEN_STATUS` | 改 `GENERATION_STATUS` | 只有通道事件枚举与文档、示例里的名字，`GEN` 有 generate / generation 两义 |
| `REQ` | 35 | `AGENTXX_FFI_EVENT_INTERRUPT_REQ`、`out_req_id`、`reqId`、`ReqAgentRun` | 常量改 `INTERRUPT_REQUEST`；字段 `reqId` 是 FFI 应答 JSON 的键，要改就连 `docs/*/design/ffi.md` 的报文示例一起改 | 中 |
| `IMPL` | 18 | `PLUGINXX_CAPABILITY_PHASE_MASK_IMPL`、`PLUGINXX_CAPABILITY_PHASE_IMPL` | 可选改 `IMPLEMENTATION` | 插件能力表，跟着 JS 引擎与示例插件一起改 |

### 7.2 可改可不改（通用缩写或收益小）

| 缩写 | 次数 | 说明 | 建议 |
|---|---|---|---|
| `STATS` | 24 | `..._CONTEXT_STATS` | 可选改 `STATISTICS`；`stats` 在代码里很常见，保持也行 |
| `ARG` | 113 | `AGENTXX_RESULT_ERR_ARG`、`PLUGINXX_RESULT_ERR_ARG` | 保持（C 里通用），要改就是 `ERROR_ARGUMENT` |
| `ACK` | 11 | `..._INPUT_ACK`、应答字段 `ack` | 保持（协议常用词） |
| `INIT` | 12 | `AGENTXX_FFI_ERR_INIT` | 保持 |
| `OOM` | 8 | `AGENTXX_FFI_ERR_OOM` | 保持（通用说法） |
| `EXEC` | 279（多数是构建宏 `AGENTXX_EXEC_*`） | `agentxx_ffi_cli_exec`、op 名 `cli.exec` | 保持（沿用 POSIX 词） |
| `CANCELLED` | 4 | 注释与文档里和 `CANCELED` 混用 | 不是缩写；统一拼成 `CANCELED` |
| `CTX` | 34 | 基准环境变量前缀 `AGENTXX_TUI_CTX_*`、`AGENTXX_SRV_CTX_*` | 保持（内部基准脚本） |
| `HIL` | 117 | 注释与文档里的「HIL 中断询问」（human in the loop） | 标识符不动；文档首次出现处写中文全称 |
| `WIN` | 282 | 自研库里 `XX_IS_WIN_D` 一类宏 | 属 `agent/third_party`，非必要不动 |

### 7.3 一直保留的通用缩写

`API`、`FFI`、`UI`、`TUI`、`IO`、`CLI`、`JSON`、`UTF8`、`MCP`、`LLM`、`URL`、`HTTP`、`WS`、
`CPU`、`GPU`、`SDK`、`ID`、`OS`、`SQL`、`TLS`；C++ 内部常用的局部短名 `ctx`、`cfg`、`args`、
`len`、`buf`、`idx`、`ptr`、`num`、`msg` 也保持。
