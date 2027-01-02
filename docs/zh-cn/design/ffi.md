# libagentxx FFI C API 导出层

> 已实现并测试通过 (`agentxx_test ffi_c_api`, 625 条断言)
> 相关文档: [design](index.md) (主程序架构) · [plugins.md](plugins.md) (纯 C ABI 写法)
> 修改了 ffi 源码、设计后，应当更新当前文档，如果 ffi 接口变动，应当同步更新
> [其他编程语言导出接口](/agent/ffi/) 和 [示例](/agent/example/ffi/)

## 1. 概述与目标

为 `libagentxx_shared.so` 提供**受控且规范的 C ABI 导出面**, 供其他编程语言
(Python/Rust/Go/C#/Java/Node/Dart 等) 经 FFI (ctypes / JNA / jextract / ffigen
等) 在**嵌入方程序进程内嵌入 agent 会话运行**, 复用 agentxx 全部能力 (ReAct 循环、
工具、MCP、插件、子代理委派、会话持久化、HIL 权限/中断)。

核心规范与目标:

1. **导出符号缩减**: 共享库导出面只有 **33 个** C 符号 (`agent/lib/ffi_symbols.map`
   白名单), 其余 C++ 符号全部隐藏。**每个能力 = 具名导出函数 + 同名 op**:
   具名函数入参是结构体 (绑定生成器能据此生成严格参数校验的 SDK), op 保留给脚本与
   动态调用, 两者走同一份实现 (见 4.3、4.4)。
2. **提交 + 应答的调用模型**: 业务入口有两个——通用 `agentxx_ffi_call(op, args)` 与
   具名函数 (`agentxx_ffi_input_send` / `agentxx_ffi_cli_exec` / ...); 两者都立即返回
   `requestId`, 结果经 `EVENT_RESULT` 事件送达; 每个受理的 requestId **恰好一条应答**。
3. **严格 C ABI 规约**:
   - 8 字节结构体对齐: 全局 `#pragma pack(push, 8)`
   - 定长基础数据类型: 统一使用 `int32_t` / `int64_t` / `uint32_t` / `uint64_t`
   - 明确调用约定: 跨边界导出符号统一使用 `AGENTXX_FFI_CALL` (Windows 下为
     `__stdcall`, x64 Unix 下为空)
   - 结构体传参强制指针 (`const Struct*`), 结构体返回值一律改为指针出参
     (`Struct* out`) 并返回 `int32_t` 状态码
   - 字符串边界统一: 只读视图 `AgentxxStringView` 与跨堆分配字符串
     `AgentxxString` 全面替换 `const char*` / `char*`
4. **事件 payload 归回调所有**: `on_event` 收到的 `AgentxxString*` 是库分配的**一整块**
   堆内存 (结构体 + JSON 正文), 回调取完正文后用 `agentxx_ffi_free(payload)` 释放;
   结构体本身也位于同一块内存上, 因此回调可以安全地投递到自己的线程/事件循环
   (Dart `NativeCallable.listener`、Node threadsafe function、Python queue 等)。
5. **交互参考 client**: FFI 层实现一个自定义 client 端点 (`FfiClientAgentIO`,
   派生自 `EmbeddedClientAgentIO`), 经进程内 `ChannelAgentIOTransport` 接到
   `AgentHost` 的 `HostEndpoint`，一条连接、关注默认会话 —— 与 TUI/CLI client
   **完全同构**, agent 核心零改动。

## 2. 总体架构与线程结构

每个 `FfiAgentRuntime` 实例内部自封闭、强隔离:

```
┌─────────────────────────────────────────────────────────────┐
│ 嵌入方程序 (Python/Rust/Go/Dart/... 经各自 FFI 绑定)              │
│   持有多个 AgentxxFFIAgent* 句柄, 注册 AgentxxFFICallbacks C 回调  │
└──────────────┬──────────────────────────────────────────────┘
               │ extern "C" API (agentxx/ffi_api.h, 纯 C)
┌──────────────▼──────────────────────────────────────────────┐
│ FfiAgentRuntime (client 线程 + server 线程 + 收尾线程)          │
│                                                             │
│  ┌─────────────────────────┐  ┌───────────────────────────┐ │
│  │ Client-IO 线程          │  │ FfiClientAgentIO          │ │
│  │ (专属 clientIoCtx_)     │◄─┤ (ClientAgentIOBase 端点)   │ │
│  │                         │  │  按 requestId 分流应答         │ │
│  │ - 事件分发 & C 回调     │  │  中断挂起 / 合批冲刷       │ │
│  │ - 超时检查 (共享定时器)  │  │  日志搬运 (1s pump)        │ │
│  └─────────────┬───────────┘  └─────────────┬─────────────┘ │
│                │ ChannelAgentIOTransport    │ (进程内跨线程)│
│  ┌─────────────▼────────────────────────────▼─────────────┐ │
│  │ Server-IO 线程 (专属 serverIoCtx_)                     │ │
│  │ AgentHost + HostEndpoint + SessionRuntime + CodeAgent  │ │
│  │ - ReAct 循环 / LLM 流式拉取 / 工具调用 / SQLite 会话存储 │ │
│  └────────────────────────────────────────────────────────┘ │
│                                                             │
│  收尾线程 (只在 stop 时起): 等会话停 → 插件 shutdown →         │
│  停两条 io 线程 → 置 Stopped → 发 EVENT_STOPPED                  │
└─────────────────────────────────────────────────────────────┘
```

启动时序 (clientEx ↔ agentEx):

1. `LocalHostRuntime::create(agent_, clientIO_, cfg)` 建进程内 channel 对并给
   `clientIO_` 绑上客户端一侧的 transport；`start()` 里由运行壳统一组织下面几步
2. **在 client 线程**: `co_spawn(clientIO->runTransportLoop())` 并发出 `hello` 与
   `session_focus{agentId:"root", sessionId, historyTail, language}`，服务端一侧的
   transport 已建好，init 期间的消息不会丢
3. **在 server 线程**: `AgentHost::create` → `agent->init()` → `attachRoot` →
   `host->endpoint()->serveTransport` 接入连接 → `onServerReady`。其中 `create` 复用传入的 host，
   `attachRoot` 负责子代理委派，`onServerReady` 发出 `EVENT_READY`
4. `session_focus` 的应答带 `workDir` / `title`, 随后服务端按关注推送 `sync` / `model_list` /
   `model_info` / `permission_state` / `context_stats` 等，其中 `sync` 带尾窗 `syncTailCount`。
   推送的事件有 `EVENT_SYNC` / `EVENT_MODEL_INFO` / `EVENT_PERMISSION_STATE` 等；启动组件信息由
   运行壳自动拉一次，对应配置 `autoRequestComponents`，结果走 `EVENT_COMPONENTS`

停止时序 (`stopInternal`, 收尾线程执行):

1. `runtime_->stop()`: 失败挂起中断 + 冲刷合批 + 关传输 + 停服务端点
2. client io 屏障 (5s 内): 把仍在等待的调用按 `canceled` 收尾
   —— 这些应答一定排在 `EVENT_STOPPED` 之前
3. 等 `runtime_->running()==false` (最长 20s)
4. 摘日志 sink → `agent_->shutdownAsync` (插件关闭, 25s) → 停 server io + join
5. 停 client io + join
6. 显式释放 `clientIO_` / `runtime_` / `agent_` / `calls_`, 确保 channel 先于
   `io_context` 销毁
7. 置 `Stopped` → 发 `EVENT_STOPPED` (最后一个事件)

## 3. 线程模型特性

- **双 IO 线程完全解耦**: 每个 `FfiAgentRuntime` 持有一条专属 server-io 线程与一条
  专属 client-io 线程; 收尾线程只在 stop 期间存在。
- **保护 Agent 核心**: 嵌入方程序在 `on_event` 回调里的耗时逻辑只发生在 client-io
  线程, 不会阻塞 server-io 线程的 ReAct 循环、LLM 数据接收和工具调用。
- **实例强隔离**: 多 Runtime 并发创建时, 每个 Runtime 的生命周期、事件处理和会话
  状态完全正交, 无全局锁竞争。
- **调用线程上没有任何跨线程等待**: `agentxx_ffi_call` / `call_cancel` / `stop`
  都是"受理即返回", 因此**事件回调里可以放心继续调它们** (v3 的同步查询会在这里死锁)。
- **任意线程可调用**: `call` / `call_cancel` / `stop` / `drain_logs` /
  `get_capabilities` 都可在任意线程调用; 只有 `destroy` 要求不在内部线程上
  (事件回调 / 收尾线程) 且状态是 Created / Stopped。

## 4. C API 约定 (`agent/lib/include/agentxx/ffi_api.h`)

### 4.1 核心数据结构与调用约定

```c
#pragma pack(push, 8)

// 基础字符串视图 (借用所有权, 8 字节对齐)
typedef struct AgentxxStringView {
    const char* data;
    uint64_t    size;
} AgentxxStringView;

// 跨 CRT 堆分配字符串 (显式所有权, 用后 agentxx_ffi_string_free 释放)
typedef struct AgentxxString {
    char*    data;
    uint64_t size;
} AgentxxString;

// 错误码 (int32_t)
#define AGENTXX_FFI_OK              0
#define AGENTXX_FFI_ERROR_INVALID    -1   /* 参数非法 (NULL 句柄/空串/未知 op/字段类型错) */
#define AGENTXX_FFI_ERROR_STATE      -2   /* 状态不允许 (未 start / 已 stop / 运行中 destroy) */
#define AGENTXX_FFI_ERROR_JSON       -3   /* JSON 解析失败 */
#define AGENTXX_FFI_ERROR_CONFIG     -4   /* 配置非法 (模型缺失/字段类型错误) */
#define AGENTXX_FFI_ERROR_INIT       -5   /* agent init 失败 */
#define AGENTXX_FFI_ERROR_INTERRUPT  -6   /* 中断 id 无效/已应答/已过期 */
#define AGENTXX_FFI_ERROR_TIMEOUT    -7   /* 调用超时 (也可出现在 EVENT_RESULT 里) */
#define AGENTXX_FFI_ERROR_OOM        -8
#define AGENTXX_FFI_ERROR_CANCELED   -9   /* 被 call_cancel 取消 / 收尾时仍未完成 */
#define AGENTXX_FFI_ERROR_REJECTED  -10   /* 服务端拒绝 (error.name 给结构化原因) */
#define AGENTXX_FFI_ERROR_INTERNAL  -99

// 事件回调 (struct_size 用于跨版本扩展时判定字段可见性)
typedef struct AgentxxFFICallbacks {
    uint32_t struct_size;   /* = sizeof(AgentxxFFICallbacks) */
    uint32_t reserved;      /* 必须为 0 */
    void(AGENTXX_FFI_CALL* on_event)(int32_t type, AgentxxString* payload, void* user_data);
    void* user_data;
} AgentxxFFICallbacks;
```

- `AgentxxFFICallbacks` 按值复制, 之后可以立刻释放; `struct_size` 须填
  `sizeof(AgentxxFFICallbacks)`, `reserved` 须为 0 (否则 `create` 返回 NULL)
- `on_event` 传 **NULL** = headless: 完全不做事件序列化 (也不分配 payload)

### 4.2 调用模型 (提交 + 应答 + 取消)

```c
uint64_t requestId = 0;
AgentxxString log = {NULL, 0};
AgentxxStringView req = {"{\"op\":\"model.list\",\"args\":{}}", 27};
int32_t rc = agentxx_ffi_call(agent, &req, &requestId, &log);   /* 受理即返回 */
/* ... 稍后 on_event 收到 EVENT_RESULT {requestId, op, ok, result?|error?} ... */
```

- `rc == AGENTXX_FFI_OK` = **已受理**, 结果一定经 `EVENT_RESULT` 到达
  (`requestId` 与之对应)
- `rc != 0` = 同步失败 (参数/状态), **不会有应答**, `log` 里是原因
- 与 `agentxx_ffi_stop` 并发时: 停止受理之后 (`stop()` 已把状态推进到 Stopping /
  收尾已清表) 提交的调用一律返回 `AGENTXX_FFI_ERROR_STATE` 且无应答; 已受理的全部
  以 `canceled` 收尾 —— 受不受理只看 `rc`, 没有"受理了但没有应答"的中间态
- 同一句柄可以同时有任意多个未完成调用; 各自的应答按 `requestId` 匹配
- 需要"前一步真的生效再发下一步"时, 等前一步应答再提交下一步;
  同时提交的多个调用**不保证完成顺序**
- `timeoutMs` 缺省用 op 表里的默认值 (`0` = 不限); 超时的应答是
  `ok:false, error:{code:-7, name:"timeout"}`

取消:

```c
agentxx_ffi_call_cancel(agent, requestId, &log);   /* 任意线程, 幂等 */
```

- 只停止"这次等待", **不撤回**已经提交给服务端的操作 (要撤回输入用 `input.cancel`)
- 该调用立刻以 `code=-9 canceled` 收尾; 迟到的服务端应答被丢弃 (不会产生第二条应答)
- `requestId` 不存在 (已完成/从未发出) 返回 `OK` 并在 `log` 里说明 "already completed"

### 4.3 导出符号清单 (33 个, 白名单见 `agent/lib/ffi_symbols.map`)

| 分组 | 符号 | 说明 |
|------|------|------|
| 内存 | `agentxx_ffi_malloc` / `agentxx_ffi_free` / `agentxx_ffi_string_free` / `agentxx_ffi_strdup_n` | 跨 CRT 堆边界唯一分配与释放通道 |
| 版本 | `agentxx_ffi_api_version` / `agentxx_ffi_library_version` | API 版本校验 / 库版本字符串视图出参 |
| 错误 | `agentxx_ffi_strerror` | 错误码 → 静态字符串视图出参 |
| 能力清单 | `agentxx_ffi_get_capabilities` | `{"apiVersion","libraryVersion","ops":[...],"features":[...]}`; 传 NULL 句柄也可查询 |
| 生命周期 | `agentxx_ffi_create` / `agentxx_ffi_start` / `agentxx_ffi_stop` / `agentxx_ffi_destroy` | 创建 (不启动线程) / 异步启动 (EVENT_READY) / 异步停止 (EVENT_STOPPED) / 销毁 (纯释放) |
| 调用 | `agentxx_ffi_call` / `agentxx_ffi_call_cancel` | 通用入口与取消入口 |
| 具名入口 | `agentxx_ffi_cli_exec` / `agentxx_ffi_input_send` / `agentxx_ffi_host_tool_respond` | 每个能力一个符号, 结构体入参, 内部拼成同名 op (见 4.4) |
| 日志 | `agentxx_ffi_drain_logs` | 取走积压日志 `[{"level","message"},...]` |
| 客户端插件界面 | `agentxx_ffi_client_ui_snapshot` / `_content` / `_request` / `_action` / `_command` / `_keybind` / `_tool_row` / `_region` / `_client_state` | 嵌入方程序画插件界面用 (见 4.13); 入参结构化, 出参 JSON |
| 按插槽的内容通道 | `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` / `_set_selected` / `_set_route` / `_registrations` | 嵌入方程序按挂载点激活插槽 / 改作用域 / 选中 / 路由 / 列候选 (提交 + 应答, 见 4.13) |

版本策略: 当前 `AGENTXX_FFI_API_VERSION` 为 **7**

- 1 → 2: `agentxx_ffi_send_input` 的文本参数改为输入 JSON (支持附件)
- 2 → 3: 展示历史单写者 (wire 协议 v4), delta 改为按消息 id 寻址的操作集合
- 3 → 4: **导出接口缩减为"提交 + 应答"**: 35 个符号 → 15 个; 删除全部同步阻塞查询、
  `send_wire` 与 `event_queue_*`; 新增 `call` / `call_cancel` 与 `EVENT_RESULT` /
  `EVENT_STOPPED`; `on_event` 的 payload 改为归回调所有; `stop` 改异步、`destroy` 变纯释放
- 4 → 5: 新增客户端插件界面这一组 (9 个带类型导出函数 + 2 结构体 + 2 枚举) 与
  `EVENT_CLIENT_PLUGIN`; 原有 15 个符号的语义与结构体不变 (导出面 15 → 24)
- 5 → 6: 取消“业务能力只加 op 名, 不加符号”的约定。每个能力都给具名导出函数
  (结构体入参) 并保留同名 op, 两者走同一份实现; 本次新增 `agentxx_ffi_cli_exec` /
  `agentxx_ffi_input_send` / `agentxx_ffi_host_tool_respond` (导出面 24 → 27),
  `get_capabilities` 的 `features` 增加 `typed_symbols`; 原有 24 个符号语义不变
- 6 → 7: 客户端插件界面增加按插槽的内容通道一组 (6 个导出符号:
  `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` /
  `_set_selected` / `_set_route` / `_registrations`), 每个有一个同名 op (`client_ui.*`);
  `EVENT_CLIENT_PLUGIN` 增加 `slot_changed`; `content_updated` 与 `_content` / `snapshot`
  的条目增加 `hasContent` / `documentVersion` / `hasAnimation` / `error` 等字段
  (导出面 27 → 33; 原有 27 个符号的语义与结构体不变)

绑定加载时应当校验 `agentxx_ffi_api_version() >= AGENTXX_FFI_API_VERSION`。

### 4.4 op 表 (通用入口 `agentxx_ffi_call` 与具名函数共用)

下表是全部 op。“已有具名入口”列标出哪些 op 还额外有一个结构体入参的导出函数
(`agentxx_ffi_*`); 两者参数一一对应, 行为完全一致:

| 具名入口 | 对应 op | 结构体 |
|---|---|---|
| `agentxx_ffi_cli_exec` | `cli.exec` | `AgentxxFFICliRequest{cmd, args_json, session_id, timeout_ms}` |
| `agentxx_ffi_input_send` | `input.send` | `AgentxxFFIInputSend{text, model, delivery, attachments_json, timeout_ms}` |
| `agentxx_ffi_host_tool_respond` | `hosttool.respond` | `AgentxxFFIHostToolResult{call_id, ok, result_json, error, timeout_ms}` |
| `agentxx_ffi_client_ui_activate` | `client_ui.activate` | `AgentxxClientUiActivate{slot, ids_json, args_json, values_json, parent}` |
| `agentxx_ffi_client_ui_deactivate` | `client_ui.deactivate` | 入参是 `int64_t handle` (不是结构体) |
| `agentxx_ffi_client_ui_update_scope` | `client_ui.update_scope` | `AgentxxClientUiScopeUpdate{handle, args_json, values_json}` |
| `agentxx_ffi_client_ui_set_selected` | `client_ui.set_selected` | 入参是 `slot` / `item_id` 两个字符串视图 |
| `agentxx_ffi_client_ui_set_route` | `client_ui.set_route` | 入参是 `slot` / `route` 两个字符串视图 |
| `agentxx_ffi_client_ui_registrations` | `client_ui.registrations` | 入参是 `slot` 一个字符串视图 |

约定: `timeout_ms < 0` 用 op 默认值, `0` 不限, `> 0` 该毫秒数; 其余 op 暂时只有通用入口,
新增能力时两件一起做 (具名函数 + 同名 op)。

**具名入口不经过请求信封**: `agentxx_ffi_call` 要解析 `{op,args,timeoutMs}` 这段 JSON;
具名函数把结构体直接交给同一个提交路径 (`FfiAgentRuntime::submitArgs` /
`submitBody`), 不 dump 也不重新 parse:

| 具名入口 | 参数处理 |
|---|---|
| `input.send` / `hosttool.respond` | 完全不走 JSON: 字段直接组装成 wire 消息 (`buildUserInput` 校验后投递); 只有 `attachments_json` / `result_json` 还要解析, 因为它们本身是可变形状 |
| `cli.exec` | 命令参数是一段形状由命令自己定的 JSON, 因此仍构一次对象 (但没有“拼信封→dump→parse”的往返) |

两个入口共用的校验与投递函数只有一份 (`buildUserInput` / `emitUserInput` /
emitHostToolResult`), 不会出现两边行为不一致。

"完成"列: `reply` = 服务端的统一应答 (`WireReply`, 结果在 `data` 里); `本地` = 不进 wire。
"默认超时"是该 op 未给 `timeoutMs` 时的取值 (`0` = 不限)。会话作用域由 FFI 自动填
(args 里不写 `sessionId`, 一律用当前会话; `session.switch` 例外)。

| op | args | 完成 | 默认超时 | result / 说明 |
|---|---|---|---|---|
| `input.send` | `text` / `attachments` / `model` / `delivery` | `reply` | 10s | `{status, delivery, itemId?, reason?, detail?}`; `status=rejected` → `ok:false`, `error.name=<InputRejectReason>` |
| `input.cancel` | – | `reply` | 10s | 应答表示服务端已处理该取消请求 (`cancel` 只置取消标记) |
| `input.queue.clear` | – | `reply` | 10s | – |
| `input.queue.remove` | `itemId` | `reply` | 10s | 条目不存在 → `ok:false, error.name:"item_not_found"` |
| `input.queue.run_next` | – | `reply` | 10s | 中断当前轮次并开始队列里的下一条 |
| `model.list` | – | 本地 | – | `{currentModel, models[], capabilities[]}`; 取端点里缓存的 `model_list` / `model_info` 推送 |
| `model.select` | `name` (空 = 沿用当前) | `reply` | 10s | result `{model}`: 生效后的模型名; 名字不在注册表 → `error.name:"model_not_found"` |
| `model.add` | 模型配置对象 (同 `create` 的 `model_json`) | `reply` | 30s | result `{name}`; 失败 `code=-4` (要写 yaml 文件) |
| `model.remove` | `name` | `reply` | 30s | result `{name}`; 删除当前模型被拒 |
| `session.list` | `beforeMs?` / `beforeId?` / `limit?` (默认 50) / `keyword?` | `reply` | 10s | `{sessions[], totalCount, hasMore, totalBytes, error?}`; 每条还带 `storeBytes` (该会话目录占用的字节数), 嵌入方据此显示存储占用并决定删除哪些; 取数出错 (库损坏/目录读不了) 时 `sessions` 为空且 `error` 带原因 —— **不会没有应答**, 也不会把失败当成“没有会话” |
| `session.switch` | `sessionId` | `reply` | 60s | 切本地默认会话绑定 + 先 `session_unfocus`(旧) 再 `session_focus`(新); 在关注**提交后**应答 (result `{workDir, title}`); 历史 `EVENT_SYNC` / `EVENT_MODEL_INFO` / `EVENT_CONTEXT_STATISTICS` 已先于它发出 |
| `session.rename` | `title` | `reply` | 10s | result `{title}`; 空标题被拒 |
| `session.compact` | – | `reply` | 0 (不限) | 压缩**完成后**应答 |
| `context.get` | `tail?` (只取最近 N 条) | `reply` | 10s | `{messages[]}`; 不给 `tail` 为整份上下文 |
| `context.view_page` | `beforeIndex?` / `count?` | `reply` | 10s | `{startIndex, totalCount, messages[]}` |
| `components.get` | – | `reply` | 10s | `{notifications[]}`; 启动时仍会自动拉一次 (→ `EVENT_COMPONENTS`) |
| `permission.get_state` | `sessionId?` | 本地 | – | 不带 `sessionId`: `{accessPolicy, available}`，取端点里缓存的 `permission_state` 推送；带 `sessionId`: 经控制面命令 `permission.get_state` 计算，必回 `{accessPolicy, available, sessionId, sessionAccessPolicy, effectiveAccessPolicy}` (`sessionAccessPolicy` 无覆盖为 `inherit`) |
| `permission.set_access_policy` | `accessPolicy` / `sessionId?` | `reply` | 10s | 结果 `{accessPolicy}` 是根默认策略（生效后）；带 `sessionId` 时改或清 (`inherit`) 该会话覆盖，根默认不变；权限中间件缺失 → `error.name:"no_permission_middleware"` |
| `fs.list_dir` | `path?` / `allowedExtensions?` | `reply` | 30s | `{currentDir, parentDir, entries[]}`; 跨设备附件选择用 |
| `interrupt.respond` | `interruptId` / `values` (对象) / `canceled?` (布尔, true = 取消整份表单) | `reply` | 10s | 中断不存在/已应答/已过期 → 同步失败 `code=-6`; 服务端也说没有 → `error.name:"interrupt_not_found"`; 中断展示行由服务端写入与更新 |
| `hosttool.register` | `tools[]` (同 `tool_register` 的条目) | `reply` | 10s | result `{registered[], failed[{name,error}]}` |
| `hosttool.unregister` | `names[]` (或单个 `name`) | `reply` | 10s | result `{removed[]}` |
| `hosttool.respond` | `callId` / `ok` / `result` 或 `error` | `reply` (本地发 `WireReply`) | 10s | callId 未知 → `error.name:"call_not_found"` |
| `plugin.data_up` | `topic` / `data` | `reply` | 10s | 应答表示已发布到 agent 总线 |
| `delta.set_batch` | `maxDelayMs` | 本地 | – | `{maxDelayMs}`; `0` 关闭合批 |
| `language.get` | – | 本地 | – | `{language}` |
| `language.set` | `language` | 本地 | – | `{language}`，取值已规范化; 投递到 host io 设会话语言 |
| `cli.exec` | `cmd` / `args?` / `sessionId?` | 本地 | – | 控制面命令结果, 与命令行同一信封 `{ok,cmd,runtimeId,elapsedMs,data\|error}`；命令本身失败也是 `ok:true` 的应答 |
| `client_ui.activate` | `slot` / `ids?` / `args?` / `values?` / `parent?` | 本地 | – | `{handle,slot,valid,slotVersion,items[]}`; 挂载点创建时调一次, 之后的变化走 `slot_changed` (见 4.13) |
| `client_ui.deactivate` | `handle` | 本地 | – | `{slot}` (句柄未知时为空串); 同一句柄重复调用安全 |
| `client_ui.update_scope` | `handle` / `args?` / `values?` | 本地 | – | `{valid}`; 没给的段保留原值 |
| `client_ui.set_selected` | `slot` / `itemId` | 本地 | – | `{slot,selected}` (`selected` 是解析后的内容全名, 空 = 都不选; `itemId` 可给短名) |
| `client_ui.set_route` | `slot` / `route` | 本地 | – | `{slot,route}` |
| `client_ui.registrations` | `slot` | 本地 | – | `{slot,items[]}`: 注册候选 (还没生成也能列出来) |

`reply` / `本地` 类 op 的应答**只发一条 `EVENT_RESULT`**; 服务端推送仍按各自的事件类型
到达 (`EVENT_MODEL_INFO` / `EVENT_PERMISSION_STATE` 等)。

### 4.5 事件类型 (`AgentxxFFIEventType`)

payload 均为 `AgentxxString*` JSON, **归回调所有**: 结构体与正文是一块堆内存,
取完正文后用 `agentxx_ffi_free(payload)` 释放 (不是 `agentxx_ffi_string_free`)。

| 事件 | payload | 说明 |
|------|---------|------|
| `EVENT_READY` | `{"sessionId"}` | 服务端就绪, 可开始提交调用与输入 |
| `EVENT_STOPPED` | `{}` | 收尾完成 —— **最后一个事件**, 之后不会再有回调 |
| `EVENT_RESULT` | `{requestId, op, ok, result?}` 或 `{requestId, op, ok:false, error:{code,name,message}}` | 调用应答 (每个受理的 requestId 恰好一条) |
| `EVENT_ERROR` | `{code, name?, message}` | 与具体调用无关的内部错误 |
| `EVENT_SYNC` | wire sync JSON | 完整/尾窗历史同步 (`fromIndex` / `totalMessages`) |
| `EVENT_DELTA` | wire delta JSON | 流式增量: 消息级 op (stream_begin/text_token/thinking_token/insert_message/update_message/stream_end, 均带 `msgId`) + 界面状态类 op; 工具就是普通历史行 |
| `EVENT_DELTA_TEXT_BATCH` | `{"msgId","kind","text"}` | 合批后的文本/思考增量 (`delta.set_batch(>0)` 时才产出) |
| `EVENT_TURN_END` | wire turn_result JSON | 轮次结束 (`hasError` 报告异步错误) |
| `EVENT_CONTEXT_STATISTICS` | wire context_stats JSON | 上下文 token 统计 + 会话累计用量 (`promptTokens`/`completionTokens`/`totalTokens`/`cachedPromptTokens`) |
| `EVENT_MODEL_INFO` | wire `model_list` 或 `model_info` JSON | 模型状态推送: `model_list` (按根: `models[]` + 各模型多模态输入能力 `capabilities[]`) 与 `model_info` (按会话: `currentModel`) 都从这条事件到达, 按 JSON 里的 `type` 区分 |
| `EVENT_COMPONENTS` | wire append_component_info JSON | 启动组件 (MCP/Skill/Memory/插件) 加载信息 |
| `EVENT_MESSAGE_QUEUE` | wire message_queue_update JSON | 待发队列变化 `{sessionId, items[], state?}` |
| `EVENT_PERMISSION_STATE` | `{"agentId","accessPolicy"}` | 授权策略状态**广播** (根默认) |
| `EVENT_INTERRUPT_REQUEST` | `{"interruptId","agentId","sessionId","agentType","sessionTitle","node","handle","argJson","createdAtMs","deadlineMs"}` | HIL 中断询问 (服务端待处理中断列表里新出现的条目; 列表由全部会话共用, 按 `interruptId` 唯一); `argJson` 为 `InterruptHandleArg` (`{name,arg,resultId,ui}`), 渲染指引见 4.7 |
| `EVENT_INTERRUPT_EXPIRED` | `{"interruptId"}` | 中断从待处理列表消失 (已处理/过期/取消), 不再可应答 |
| `EVENT_HOST_TOOL_CALL` | `{"callId","name","argsJson","sessionId","timeoutSec"}` | 服务端请求嵌入方程序执行已注册的嵌入方工具 (见 4.8) |
| `EVENT_HOST_TOOL_CANCELED` | `{"callId","reason"}` | 嵌入方工具调用被取消 (停止/销毁时未应答的调用统一上报) |
| `EVENT_PLUGIN_DATA` | wire plugin_data JSON | agent 侧插件事件转发 (`{topic,data}`) |
| `EVENT_CLIENT_PLUGIN` | `{kind, ...}` | 客户端插件界面事件 (见 4.13): `plugins_loaded` / `content_registered` / `content_updated` / `content_removed` / `slot_changed` / `toast` / `overlay_open` / `overlay_updated` / `overlay_close` / `tool_render_updated` / `send_message` / `request_cancel` / `plugin_data` |

### 4.6 配置与模型 JSON (`agentxx_ffi_create` 参数)

```c
// config_json (可 NULL; 未知字段忽略):
{ "dataDir": "~/.agentxx",            // 空=不持久化 (默认)
  "workDir": "/abs/project/dir",      // 会话工作目录; 空=进程 cwd (默认)。
                                      // 生效范围: permission Ask 放行范围 /
                                      // filesystem 与权限校验相对路径基准 /
                                      // 命令执行子进程初始目录 / 插件 projectRoot。
                                      // 支持 ~/相对路径 (按进程 cwd 展开为绝对);
                                      // 嵌入多实例 (多句柄) 各自绑定独立项目目录
  "enableSessionStore": false,
  "sessionStoreDirectory": "",        // 为空时使用 {dataDir}/sqlite/sessions/
  "syncTailCount": 200,               // 首屏只同步最近 N 条展示消息 (0 = 完整同步;
                                      // 更早的历史用 context.view_page 按页拉)
  "permissionMode": "ask",            // ask|all_ask|pass|deny (yaml permission.mode 同值;
                                      // ask=工作目录内 ALLOW 其余 INTERRUPT)
  "permissionAllowPaths": ["..."],    // 权限白名单
  "permissionDenyPaths": ["..."],     // 权限黑名单
  "skills": ["..."],                  // 技能目录列表
  "memoryFiles": ["..."],             // 上下文文件列表
  "mcpServers": {"ns": {"url": "...", "timeoutSec": 120}},
  "plugins": [{"path":"...", "enabled":true, "sides":["agent","client"], "args":{},
               "config":""}],
  "clientPlugins": false,            // 是否让本库加载客户端插件并驱动界面 (缺省 false)
  "clientUi": {                       // 客户端界面能力 (加载后不可变)
    "kind": "gui",                   // tui / gui
    "capabilities": { "apiVersion": 1, "blocks": ["Text"], "controls": ["buttons"] },
    "animationLevel": "normal"       // normal / low / disabled (disabled 时插件定时器注册失败)
  },
  "llmMaxRetry": 5,
  "agentName": "Agentxx",
  "language": "zh-cn",                // 界面/会话语言 (缺省 en)
  "devMode": false,
  "interruptTimeoutSec": 0 }          // HIL 等待嵌入方程序应答超时, 0=不限 (默认)

// model_json (建议必填; isValid: baseUrl 非空 或 apiKey != "EMPTY"):
{ "name": "显示名", "type": "openai|anthropic|openai-responses",
  "baseUrl": "...", "apiKey": "...", "modelName": "(请求 model 字段)",
  "apiPath": "", "connectTimeoutSeconds": 16, "readChunkTimeoutSeconds": 100,
  "sslVerify": true|null, "maxConcurrentConnections": 5,
  "anthropicVersion": "2023-06-01", "modelContextMaxToken": 0,
  "outputIdleTimeoutSeconds": 600, "requestReasoningSummary": true,
  "cacheControl": false,
  "imageInput": false, "audioInput": false, "videoInput": false,
  // ↑ 多模态输入能力 (与 yaml 的 image_input/audio_input/video_input 一致,
  //   字段名兼容下划线写法): 经 model.list / EVENT_MODEL_INFO 的 capabilities
  //   下发给嵌入方程序, 供其决定是否展示图片/音频/视频输入入口
  "extraHeaders": {"k":"v"}, "extraConfig": {} }
```

配置键名与 yaml 配置共用一份映射 (`agentxx/agent/config_map.h`): 同一个键在 yaml 里写
`base_url` / `connect_timeout` / `plugin.list[]` 这样, 在 FFI 的 JSON 里写 `baseUrl` /
`connectTimeoutSeconds` / `plugins[]`; 键名、取值规则与非法值处理只有一份代码。JSON 侧找不到
驼峰别名时也接受 yaml 的下划线键名 (`image_input` 等旧写法仍然有效)。条目里没写的键保持
`ModelConfig` / `PluginConfig` / `McpServerConfig` 自己的默认值; FFI 侧另有自己的两个历史
默认值 (`connectTimeoutSeconds` 16 秒、`readChunkTimeoutSeconds` 100 秒)。`mcpServers` 条目除
`url` / `timeoutSec` 外还认 `command` / `args` / `headers` (与 yaml `mcp.list` 条目相同)。

### 4.7 中断 UI 描述渲染指引 (嵌入方程序 GUI 零语义渲染)

`EVENT_INTERRUPT_REQUEST.argJson.ui` 是**自包含的表单描述**: 嵌入方程序不需要了解任何具体
询问类型 (权限确认/repeat 提醒/未来新增), 按下面的块类型表依次渲染即可;
应答经 `interrupt.respond` 回传 `{"interruptId":N,"values":{"<控件 id>": 值}}`
(FFI 侧负责包成服务端要的 `{"values": {...}}`)。

> `version` 当前为 1 (schema 首版)。**不保留旧版本兼容**: 描述缺失/非法按约定
> 错误处理 (输出提示且不可交互); 未识别的块类型/字段忽略或降级为 `fallback`
> 文本 (向前兼容, 不要报错)。

**结构**

```
ui = { "version": 1,
       "header": { "segments": [ {"text","labelKey","color","bold","dim"}, ... ] },  // 可空 = 默认前缀
       "blocks": [ ... ] }                                    // 按顺序渲染 (内容块与控件块混排)
```

**内容块 (`blocks[].kind`)**

| kind | 字段 | 渲染 |
|------|------|------|
| `text` | `text`/`textKey`, `color`, `bold`, `dim`, `wrap`, `indent` | 文本行 (wrap=按宽度硬折行; 空文本不渲染) |
| `markdown` | `text`, `indent` | markdown 富文本 (无 markdown 能力的嵌入方程序可直接打印原文) |
| `diff` | `path`, `oldStr`, `newStr` | 差异对比 (可降级为统一 diff 文本) |
| `image` | `dataUrl` 或 `path`, `alt`, `maxHeight` | 图片预览 (无图嵌入方程序降级为 `alt` 文本行) |
| `progress` | `value`, `total`, `label`/`labelKey`, `text`/`textKey` | 进度条 (`total` 为 0 = 不确定态; 可降级为 `value/total` 文本) |
| `separator` | `indent` | 分隔线 |
| `gap` | `lines` | 空行 |
| `custom` | `component`, `props`, `fallback` | **预留字段**: 客户端自定义渲染组件; 无该组件时渲染 `fallback` 文本 |

**控件块 (`blocks[].kind == "control"`)**

| `control` | 字段 | 渲染 | 结果值 |
|-----------|------|------|--------|
| `buttons` | `options[{value,label,labelKey,color}]`, `defaultValue`, `commitOnPick` | 横排按钮; `commitOnPick=true` 点击即选中并提交整份表单 | 选中项 `value` (原始 JSON) |
| `select` | `options`, `defaultValue` | 竖排单选列表 | 选中项 `value` |
| `checkbox` | `label`/`labelKey`, `defaultValue`(bool) | 勾选行 | 布尔 |
| `text` | `label`/`labelKey`, `help`/`helpKey`, `defaultValue`, `multiline`(预留) | 文本输入框 | 字符串 |
| `number` | `defaultValue`, `integer`, `min`, `max`, `step` | 数值控件 | 数值 (`integer=true` 时整数) |
| `path` | `label`/`labelKey`, `mode`(`file`/`dir`/`multi`), `filter`, `defaultValue` | 路径选择 (无选择器时降级为文本输入) | 路径字符串 (多选为数组) |

通用控件字段: `id` (结果键, 同一描述内唯一; 缺省 "value")、`label`/`labelKey`、
`help`/`helpKey`、`indent`。

**提交行 (`blocks[].kind == "submit"`**

`label`/`labelKey` = 确认按钮 (缺省 "确认"), `cancelLabel`/`cancelLabelKey` = 取消。
点击确认 = 提交整份表单; 点击取消 = 取消整个中断请求。

- `color` 取值 `error`/`accent`/`hint`/`normal`/`thinking`/`tool`, 嵌入方程序按主题映射
- 结果恒为对象 `{"values": {"<控件 id>": 值}}`; **空对象 = 未提交/取消** (按未应答处理)
- 内容块与控件块可任意混排; 未知块类型忽略

**示例 (权限询问的应答, 含勾选项)**

```jsonc
// EVENT_INTERRUPT_REQUEST.argJson.ui (节选; 由 preset::permissionCard 生成)
// 固定文案只带 i18n 键 (text/label/help 为空, 见下"文案约定"), 故示例中无字面文本
{ "version": 1,
  "header": { "segments": [ {"labelKey":"interrupt.permissionBadge",
                             "color":"error","bold":true},
                            {"text":"read_file","color":"accent","bold":true},
                            {"text":" filesystem_read","color":"hint"} ] },
  "blocks": [ {"kind":"text","text":"• /workspace/data/x.txt","color":"hint","wrap":true,"indent":2},
              {"kind":"gap"},
              {"kind":"control","id":"remember","control":"checkbox",
               "labelKey":"interrupt.remember","defaultValue":false},
              {"kind":"control","id":"allowAll","control":"checkbox",
               "labelKey":"interrupt.allowAll","defaultValue":false},
              {"kind":"gap"},
              {"kind":"control","id":"decision","control":"buttons",
               "options":[{"value":"true","labelKey":"interrupt.allow"},
                          {"value":"false","labelKey":"interrupt.deny",
                           "color":"error"}],
               "defaultValue":"false","commitOnPick":true} ] }

// 嵌入方程序应答 (允许 + 记住本次选择):
{"op":"interrupt.respond","args":{"interruptId":1,
  "values":{"decision":true,"remember":true}}}
```

> **文案约定**: agent 侧内置预设模板生成的固定文案**只声明 i18n 键**
> (`labelKey`/`helpKey`/`textKey`), 字面文本留空 —— 文案由客户端词表提供;
> 生产者自定义的文本没有对应键, 仍按字面文本渲染 (客户端缺键时回退字面文本)。
> 嵌入方程序未实现词表时可直接用键名或自备映射, 键名为稳定约定。

> `remember: true` 表示"记住本次选择": agent 侧权限中间件按本次目标路径注册
> 允许/拒绝规则, 后续同目标访问直接按规则处理, 不再询问; 目标为目录时
> (描述内目标路径带尾斜杠) 点击授权或勾选全部授权均表示同时授权其全部子目录与文件
> —— 此时在目标描述行后附加 `textKey = "interrupt.rememberDir"` 的生效范围提示行
>
> **多个目标合并成一次询问**: 一次权限询问可以列出多个目标 (`ask_paths`, 如文件系统
> list / glob / grep 枚举出的条目): `blocks` 逐条给出 `• {目标}` (最多 20 条, 超出时
> 末行 `• … (+N)`), `arg` JSON 里带 `targets` 数组; 结果形态不变
> (`decision` / `remember` / `allowAll`), `remember` 时每个目标各注册一条规则

**示例 (多控件表单 + 提交行)**

```jsonc
// 控件 id: path / count / force
{"values":{"path":"/tmp/a.txt","count":4,"force":true}}
```

伪代码 (任意语言): 遍历 `blocks`, 内容块直接渲染, `control` 块按 `control` 字段渲染
控件并维护 `id → 值` map; 点击 `submit` 的确认 (或 `commitOnPick` 按钮) 时把 map 拼成
`{"interruptId":N,"values":{...}}` 交给 `agentxx_ffi_call`; 取消时传
`{"interruptId":N,"canceled":true}` (不带 `values`)。

> 参考实现: 控制台嵌入方程序见 `agent/example/ffi/dart/` (按 `control` 块逐项问答的最小形态);
> 完整描述驱动渲染见 TUI 的中断弹窗 `InterruptOverlay` (`agent/client/src/io/tui/components/overlays_interrupt.cpp`)。

### 4.8 生命周期与嵌入方工具

**生命周期状态机**

```
Created ──start()──► Starting ──就绪──► Ready ──stop()──► Stopping ──收尾完──► Stopped
                        └──init 失败──► Failed ──stop()──► Stopping
```

- `create`: 任意线程, 同步完成 (解析配置 + 构造 agent, 不启动线程)
- `start`: 受理即返回; 就绪发 `EVENT_READY`, 失败发 `EVENT_ERROR`
- `stop`: 受理即返回 (任意线程, 含事件回调内), 收尾完成发 `EVENT_STOPPED`;
  **幂等** (重复调用只发一次); Starting / Ready 期间提交的 `call` 照常受理,
  Stopping 之后返回 `ERROR_STATE`
- `destroy`: **只在 Created / Stopped 成功**, 纯释放不再阻塞收尾; 其余状态返回
  `ERROR_STATE` 并提示"先 stop 并等 EVENT_STOPPED"; 在内部线程 (事件回调 / 收尾线程)
  上调用同样被拒绝。收尾期间未完成的调用会以 `canceled` 收尾 (排在 `EVENT_STOPPED` 之前)

**嵌入方程序提供的工具**

```
hosttool.register {tools:[...]}        → 服务端注册进 ToolRegistry
input.send(...)                        → 模型决定调用嵌入方工具
EVENT_HOST_TOOL_CALL {callId,name,argsJson,sessionId,timeoutSec}
hosttool.respond {callId,ok,result}    → 回送结果 (服务端协程继续本轮)
```

- 每个工具需 `name` (必填), 可选 `description` / `inputSchema` (JSON Schema 对象) /
  `timeoutSec` (0 = 不限) / `maxConcurrent`; 应答 `{registered[], failed[{name,error}]}`
- 同名工具重复注册会先注销旧的再注册
- 超过 `timeoutSec` 由服务端判定超时并让本轮继续 (工具结果记为失败), 不会永久挂住会话
- 客户端断开时该客户端注册的嵌入方工具自动注销; `stop` / `destroy` 时未应答的调用统一
  上报 `EVENT_HOST_TOOL_CANCELED {callId, reason}`
- 嵌入方程序工具在 `ToolRegistry` 里带 `HostTool` 包装, 调用时经 `callHostToolAsync`
  向注册该工具的客户端发 `host_tool_call` 并等应答

### 4.9 文本增量合批 (`delta.set_batch`)

本地路径唯一高频跨语言边界的是逐 token 的文本增量。`delta.set_batch(maxDelayMs)`
把同一轮次同一流里的文本/思考 token 累积到窗口结束再发一条
`EVENT_DELTA_TEXT_BATCH {msgId, kind, text}`:

```
delta.set_batch {maxDelayMs: 24}      → 打开合批 (建议 16~33ms)
EVENT_DELTA_TEXT_BATCH {kind,text} × N  → 嵌入方程序直接追加文本
delta.set_batch {maxDelayMs: 0}       → 关闭, 逐条事件 (默认关闭)
```

- **默认关闭**: 合批会减少跨边界事件数 (SDK 只在推送大流量时打开),
  但文本会按窗口成块到达 —— 需要"应答之前的增量都已到齐"这种强顺序时不要打开
- 合批**不改变事件顺序语义**: 工具开始/结束、轮次结束、中断必须单独成条且严格有序
  —— 这些事件到达时先冲刷积压文本, 再按原顺序发出
- 思考内容与正文分开合批 (`kind: "thinking"` / `"text"`)
- 轮次结束/停止/销毁时冲刷积压文本, 不丢尾部内容

### 4.10 用户输入 (`input.send` 的 args)

```json
{ "text": "看一下这张图",                 // 与 attachments 至少一个非空
  "attachments": [                        // 可选; 单条消息 ≤ 5 个
    { "type": "image",                    // image|audio|video (别名 kind)
      "display_name": "diagram.png",      // 别名 name
      "mime_type": "image/png",           // 别名 mimeType
      "data_url": "data:image/png;base64,...",  // 别名 dataUrl; 小文件直接内嵌
      "path_or_url": "/abs/photo.png",    // 别名 path; 与 data_url 二选一
      "size_bytes": 68 }                  // 别名 size
  ],
  "model": "m2",                          // 可选; 空 = 不切换模型
  "delivery": "next-turn" }               // 可选; 空 = next-turn
```

限额与拒绝 (与 wire 侧同一套约定; 超限是**同步失败** `AGENTXX_FFI_ERROR_INVALID`,
`log` 写明是哪一项):

| 项 | 上限 | 说明 |
| --- | --- | --- |
| 单条消息附件数 | 5 | 超限即拒绝, 不进入轮次 |
| 图片 | 10 MB | 按 `size_bytes` 判定; 缺失时按 `data_url` 的 Base64 长度估算, 再退到本地文件大小 |
| 音频 | 25 MB | 同上 |
| 视频 | 50 MB | 同上 |

- `data_url` 为空且 `path_or_url` 为本机路径时, **服务端读取并编码**, 嵌入方程序不必
  自己读文件 (跨设备场景先经 `fs.list_dir` 选服务端文件, 只传路径即可)
- 附件最终按类型汇入 `ChatMessage` 的 `image_urls` / `audio_urls` / `video_urls`
- 图片格式规范化: 上游图片输入只接受 png/jpeg/gif/webp, 所以 `image/bmp` 等会先转成
  PNG, 声明与内容不一致时按文件头改标签, 转不了的跳过该附件并把原因写进模型看到的正文
  (见 [implementation-notes.md](implementation-notes.md) §12)
- 受理结果即 `input.send` 的应答: `{status, delivery, itemId?}`, `status` 取
  `started|queued|steered|rejected`; 拒绝原因见 `InputRejectReason`
  (`empty_content` / `attachment_too_large` / `too_many_attachments` /
  `session_mismatch` / `server_stopped` / `bad_delivery` / `queue_cleared`)
- 带附件的输入按 **next-turn 排队**(附件需要服务端加载编码, 只在轮次起始处理)
- 模型能力: 先从 `model.list` / `EVENT_MODEL_INFO` 的 `capabilities` 读到当前模型是否
  支持图片/音频/视频输入, 再决定是否给出附件入口; **服务端还会再检查一次**: 模型未声明
  的类型不会投给模型 (正文里补一行「[附件未传给模型] …」并保留文件名/路径)

### 4.11 顺序、超时与取消语义

- **顺序**: 同时提交的多个调用完成顺序不确定 (服务端按各自处理速度应答)。
  需要顺序就 `await` 前一条应答再发下一条 —— 这是唯一可靠的顺序手段。
  `input.send` 的文本按提交顺序入队, 与应答到达顺序无关。
- **超时**: 每条调用的初始时限 = `timeoutMs` (缺省用 op 表); 到点后 FFI 自己回一条
  `code=-7 timeout` 应答并忘掉该 requestId, 之后到达的服务端应答被丢弃。超时**不撤回**
  已提交的操作 (输入仍会执行, 只是没人等它的结果)。
- **取消**: `call_cancel` 只结束等待, 与超时同一条路径; 因此"先超时后取消"或
  "先取消后超时"都只会产生一条应答。
- **收尾**: `stop` 期间仍未完成的调用由 FFI 统一以 `canceled` 收尾 (排在
  `EVENT_STOPPED` 之前), 因此 `EVENT_STOPPED` 之后一定没有待完成的调用。
- **回调内调用**: 回调 (client io 线程) 里 `call` / `call_cancel` / `stop` /
  `drain_logs` 都是安全的 (没有任何跨线程等待); 但**不要**在回调里长时间阻塞,
  它挡着所有事件的分发。

### 4.12 性能默认值与建议

- `syncTailCount` 默认 200: 首屏只同步最近 200 条展示消息, 更早的用
  `context.view_page` 按页拉 (设为 0 = 完整同步, 长会话会显著变慢/变大)
- 合批默认关闭: 逐 token 事件在跨语言边界上有固定成本, 高频流式输出时用
  `delta.set_batch {maxDelayMs: 24}` 打开
- headless (`callbacks == NULL`) 完全不做事件序列化; 只需要会话结果、不需要界面的
  嵌入方程序应当用这种形态
- 每个实例的常驻线程: client io + server io (收尾期间多一条); 日志经 client io
  每秒 `pump()` 一次搬运, 不再单独起线程

### 4.13 客户端插件界面 (`agentxx_ffi_client_ui_*`, 嵌入方专用)

客户端插件由本库加载 (`clientPlugins: true`), 插件声明的界面由嵌入方程序自己画。
TUI 在进程内直接调 `ClientPluginManager`, 不走这一组; 需要画界面的第三方嵌入方走这里。

**为什么这一组用结构体入参**: 入参字段固定 (动作、工具行请求、区域上报、插槽激活)。导出结构体与
枚举后, 各语言的绑定生成器能给出带类型的签名: 字段名写错、枚举值传错、漏填
`struct_size` 会在编译期或首次调用就暴露; 走 JSON op 只能到运行期才发现。
与 4.4 的具名入口方向一致 (入参结构化, 数据走 JSON)。

**出参仍然是 JSON**: 注册表条目数量与字段随上游演进, 结构体数组反而更容易和库版本对不上,
而内容本体本身就是 JSON。界线是**入参结构化, 数据走 JSON**。

| 函数 | 入参 | 出参 | 说明 |
|------|------|------|------|
| `agentxx_ffi_client_ui_snapshot` | – | `{enabled,state,loaded,error,kind,animationLevel,capabilities,plugins[],skipped[],entries[],contents[],slots[],commands[],keybinds[]}` | 全量注册表; `state` 为 `disabled` / `loading` / `load_failed` / `loaded`, `error` 是加载失败的原因; 内容本体不在这里 (`contents[]` 每条带 `seq` / `hasContent` / `documentVersion` / `hasAnimation` / `error`) |
| `agentxx_ffi_client_ui_content` | `id` | `{found,id,shortId,slot,title,rev,hasResult,hasContent,documentVersion,hasAnimation,error,json,data}` | 一份内容的最新结果 (`id` 可给全名或唯一短名); `json` 是求值后的文本 |
| `agentxx_ffi_client_ui_request` | `id` / `force` | `{accepted}` | 催一次生成; 库内按内容去重, 结果走事件 (`force` 预留) |
| `agentxx_ffi_client_ui_action` | `AgentxxClientUiAction*` | `{handled,accepted,pending,plugin,reason}` | 按钮 / 控件 / 提交行; `handled` 与 `accepted` 同义, `reason` 给出没受理的原因 (`route_or_none` / `disabled` / `no_plugin`); `ROUTE`/`NONE` 由嵌入方程序自己处理 |
| `agentxx_ffi_client_ui_command` | `name` / `args_json` | `{handled,accepted,pending,plugin,reason}` | `/` 命令, 命中就不发给模型; 没命中时 `reason` 为 `unknown_command` / `disabled` |
| `agentxx_ffi_client_ui_keybind` | `keys` | `{handled,accepted,pending,plugin,reason}` | 快捷键 (规范化描述, 与 `keybinds[].keys` 同格式); 没命中时 `reason` 为 `unknown_keybind` / `disabled` |
| `agentxx_ffi_client_ui_tool_row` | `AgentxxClientUiToolRowRequest*` | `{matched,pending,isDecor,text}` 或 `{...,items[]}` | 工具行折叠头 / 展开体; 结果按 (调用, 部分) 由库缓存 |
| `agentxx_ffi_client_ui_region` | `id` / `width` / `height` / `visible` | – | 上报展示区域, 喂 `agentxx.client.regions` 与定时器可见性门控 |
| `agentxx_ffi_client_ui_client_state` | `conn_state` / `startup_progress` | – | 上报嵌入方程序连接状态, 喂 `agentxx.client.state` (`conn_state` 只认 `connecting` / `ready` / `reconnecting` / `stopped`, 空 = `connecting`) |
| `agentxx_ffi_client_ui_activate` | `AgentxxClientUiActivate*` | `{handle,slot,valid,slotVersion,items[]}` (应答) | 激活一个插槽 (挂载点创建时调一次); 这次给这个挂载点自己的整份条目 (按它的作用域求值), 之后只收这个句柄的 `slot_changed` |
| `agentxx_ffi_client_ui_deactivate` | `handle` | `{slot}` (应答) | 取消激活 (结束 / 销毁时调); 同一句柄重复调用安全 |
| `agentxx_ffi_client_ui_update_scope` | `AgentxxClientUiScopeUpdate*` | `{valid}` (应答) | 改作用域两段 (没给的段保留原值) |
| `agentxx_ffi_client_ui_set_selected` | `slot` / `item_id` | `{slot,selected}` (应答) | 可选样式插槽当前选中的内容 (`item_id` 可给短名, 空 = 都不选) |
| `agentxx_ffi_client_ui_set_route` | `slot` / `route` | `{slot,route}` (应答) | 页面背景插槽当前所在的路由 |
| `agentxx_ffi_client_ui_registrations` | `slot` | `{slot,items[]}` (应答) | 一个插槽上的注册候选 (还没生成也能列出来) |

后 6 个是**提交 + 应答**: 返回 `requestId`, 结果经 `EVENT_RESULT` 回来 (op 名 `client_ui.*`,
与 4.4 的同名 op 是同一份实现); 入参不合法时直接返回错误码 (不写 `out_request_id`, 也不发应答)。
内容运行时只在主程序的 client io 线程上修改, 所以它们不能同步给结果。

入参结构体 (其余入参是字符串视图, 与其它导出函数一致):

```c
/* 一次动作派发 */
typedef struct AgentxxClientUiAction {
    uint32_t                  struct_size;   /* = sizeof */
    AgentxxClientUiActionKind kind;          /* CALL=0 / ROUTE=1 / NONE=2 */
    AgentxxStringView         plugin;        /* 空 = 从 owner_id 的全名推导 */
    AgentxxStringView         target_id;     /* 面板/段落/工具行 id; 空 = 实例级默认绑定 */
    AgentxxStringView         owner_id;      /* 触发它的内容全名 */
    AgentxxStringView         name;          /* 能力名 / __submit / __cancel */
    AgentxxStringView         args_json;
    AgentxxStringView         value_json;    /* 控件值: 对象与 args_json 浅合并 */
} AgentxxClientUiAction;

/* 一次工具行请求 */
typedef struct AgentxxClientUiToolRowRequest {
    uint32_t                struct_size;
    AgentxxStringView       tool_call_id, tool_name, args_json, result_text;
    uint8_t                 finished, error;
    int32_t                 max_width;       /* 0 = 未知 */
    AgentxxClientUiToolPart part;            /* SUMMARY=0 / BODY=1 */
} AgentxxClientUiToolRowRequest;

/* 一次插槽激活 */
typedef struct AgentxxClientUiActivate {
    uint32_t          struct_size;  /* = sizeof */
    AgentxxStringView slot;         /* 插槽全名; 短名按主程序的插槽目录补全 */
    AgentxxStringView ids_json;     /* 只关心这几个内容全名 (JSON 字符串数组文本; 可空 = 这个插槽全部) */
    AgentxxStringView args_json;    /* 作用域 args (JSON 对象文本; 可空) */
    AgentxxStringView values_json;  /* 作用域 values (JSON 对象文本; 可空) */
    int64_t           parent;       /* 嵌套时的外层句柄 (0 = 顶层; 负数非法) */
} AgentxxClientUiActivate;

/* 改一次激活的作用域两段 (没给的段保留原值) */
typedef struct AgentxxClientUiScopeUpdate {
    uint32_t          struct_size;  /* = sizeof */
    int64_t           handle;       /* activate 给的句柄 (必填, > 0) */
    AgentxxStringView args_json;    /* 新 args (JSON 对象文本; 空 = 保留原值) */
    AgentxxStringView values_json;  /* 新 values (JSON 对象文本; 空 = 保留原值) */
} AgentxxClientUiScopeUpdate;
```

**按插槽的内容通道** (跨进程的界面把内容运行时当内容来源用):

- 挂载点创建时调 `_activate`: 这次拿到这个挂载点自己的整份条目 (`items[]`) 与自己的句柄,
  之后只收这个句柄的 `slot_changed` 事件 (带 `handle`, 只带变了的条目与删掉的条目),
  不再每次去问快照;
- 同一个插槽同时挂多个挂载点 (两次 `_activate`, 两个句柄) 时, 各自的条目按各自的作用域求值,
  互不覆盖; 一个句柄取消激活不影响别的句柄。取消激活之后这个句柄号不再收到事件
  (客户端自己还拿着它迟到的事件就丢掉);
- 只有激活中的插槽才推送; 同一帧里的多次变化合成一次。`slotVersion` 按句柄各自递增
  (每次推送 +1, 新句柄的激活结果从 1 开始): 客户端按「这个句柄的新版本 > 它已知的版本」
  判断新旧, 不同句柄的版本不用互相比。主程序重启后版本与句柄号都从头开始,
  客户端要清掉本地缓存重新激活;
- 生成结果只有一份: 内容按「拥有它的句柄」的作用域生成 (最后激活、`ids` 为空或包含它的
  那个句柄), 求值成文档时每个挂载点用自己的作用域。所以两个挂载点的 `args` / `values`
  不同时, 生成函数看到的是拥有者那一份, 而文档里 `{"var":"scope:…"}` 各自解析成自己的值。
  `_content` 与 `snapshot` 的 `json` 是这个插槽当前作用域 (最后激活的句柄) 的那一份文档;
  要每个挂载点自己的那份, 读它的激活结果与 `slot_changed` 条目;
- `_activate` / `_update_scope` 的 `args` 与 `values` 不只是生成函数的输入, 求值后的 `json` 里也读得到:
  文档写 `{"var":"scope:agentxx.slot.args"}` 拿到的是 args, `{"var":"scope:agentxx.<名字>"}`
  按原键取 `values` (嵌套激活沿父句柄链继承父级的 `values`; 内容自己的信息如
  `scope:agentxx.slot` / `scope:agentxx.title` 以内容为准);
- `_activate` 的 `valid` 为 false 表示这次激活不能用 (嵌套超限 / 循环 / 不能嵌): 调用方画回退, `items` 为空;
- 条目 (激活结果的 `items[]` 与 `slot_changed` 的 `items[]` 同形; 字段只增不改, 读者忽略不认识的键):

| 字段 | 含义 |
|------|------|
| `itemId` | 内容全名 `plugin.<插件 id>.<短名>` |
| `id` / `plugin` / `slot` | 短名 / 插件 id / 插槽全名 |
| `title` / `subtitle` | 标题与一行说明 (注册时给的; 空则不带) |
| `order` / `seq` | 排序 (`order` 小的在前, 同 `order` 按注册顺序) |
| `rev` | 结果版本: 每次成功结果 +1 (失败不增) |
| `documentVersion` | 文档版本: 每换一份求值后的文档 +1 (版本不复用; 按句柄各算各的, 同一个内容在两个挂载点上可以不一样) |
| `hasResult` / `hasContent` | 有没有成功结果 / `json` 是不是一份有效内容 |
| `json` | 求值后的界面描述文本 (`{"var": …}` / `$bind` / 插值都已换好值; 没内容时不带) |
| `data` | 同一次结果的附带数据 (有才带) |
| `hasAnimation` | 文档里有没有随时间变化的内容 (渲染器据此决定是否按帧重画) |
| `error` | 最近一次生成失败的原因 (空 = 没有失败; 失败时 `json` 还是上一次成功那份) |

- 注册候选 (`_registrations` 的 `items[]`, 还没生成也能列出来):
  `{itemId, id, plugin, slot, title?, subtitle?, routes?, order, seq, minIntervalMs, inputs[], rev, error?}`

`EVENT_CLIENT_PLUGIN` 的 `kind`:

| kind | payload | 嵌入方程序做什么 |
|------|---------|----------|
| `plugins_loaded` | `{count, plugins[], skipped[], state, error?}` | 重取 `snapshot` (插件在 start 事务里注册的内容此时才齐全); 加载失败时带 `error` |
| `load_failed` | `{error, state}` | 客户端插件加载抛异常: 显示失败原因 (`snapshot` 的 `state` 为 `load_failed`, `error` 同一句话) |
| `content_registered` | `{slot,id,title}` | 建面板 tab / 记候选名 |
| `content_updated` | `{slot,id,fullId,rev,documentVersion,hasResult,hasContent,hasAnimation,error}` | 调 `_content` 重取这一份内容并重绘 |
| `content_removed` | `{slot,id}` | 摘 tab / 清缓存 |
| `slot_changed` | `{handle,slot,slotVersion,items[],removed[]}` | 只对经 `_activate` 激活的挂载点推: `handle` 是收这条事件的那个句柄 (版本也是它的), 把 `items` 的条目按 `itemId` 换掉, 把 `removed` 的全名摘掉, 重绘 |
| `toast` | `{text,level}` | 弹提示 (0 info / 1 warning / 2 error) |
| `overlay_open` | `{plugin,kind,title,payload,extraJson}` | 打开浮层 (`kind`: 0 mermaid / 1 text / 2 diff / 3 custom) |
| `overlay_updated` | `{plugin,payload,rev}` | 就地换浮层内容 (不重建浮层; `rev` 不比已显示的大就丢掉这份) |
| `overlay_close` | `{plugin}` | 关闭浮层 |
| `tool_render_updated` | `{toolCallId,toolName}` | 重新问 `_tool_row` |
| `send_message` | `{text}` | 代发一条用户消息 (与用户输入同排队语义) |
| `request_cancel` | `{sessionId}` | 取消当前轮次 (等价于用户按 Esc) |
| `plugin_data` | `{topic,json}` | client → agent 的跨端插件数据 |

其它约定:

- **异步**: `_request` 只表示受理, 结果一定走事件; 嵌入方程序不要每帧催 (库内按内容去重)
- **未启用**: `clientPlugins: false` 或管理器还没建出来时, 函数返回 `AGENTXX_FFI_OK`
  并给空结果 (`enabled:false` / `found:false` / `matched:false`), 不必先探测能力;
  `snapshot` 的 `state` 区分 `disabled` / `loading` / `load_failed` / `loaded`,
  `load_failed` 时 `error` 给出原因
- **派发结果**: `action` / `command` / `keybind` 的 `handled` 与 `accepted` 同义 (已交给插件
  执行线程), `pending` 表示还没执行完, 没命中时 `reason` 说明原因 (`route_or_none` /
  `disabled` / `no_plugin` / `unknown_command` / `unknown_keybind`)
- **入参校验** (启用插件后): 必填的 `id` / `name` / `keys` / `tool_call_id` 为空、枚举
  越界、尺寸为负回 `AGENTXX_FFI_ERROR_INVALID` (`action.name` 只在 CALL / ROUTE 时必填);
  `args_json` / `value_json` 语法错回 `AGENTXX_FFI_ERROR_JSON`, `args_json` 不是 JSON 对象回
  `AGENTXX_FFI_ERROR_INVALID`; 句柄已停止回 `AGENTXX_FFI_ERROR_STATE`。嵌入方程序的拼接错误
  不会被当成"插件没内容"静默吞掉
- **会话切换**: `session.switch` 后嵌入方程序应清本地内容缓存并重新 `snapshot`
- **区域与可见性**: 面板切走时 `visible:0`, 让声明了 `pause_when_hidden` 的定时器暂停
- **错误可见性**: 内容生成失败保留上一份内容 (不推快照), 失败原因看条目的 `error` 或 `agentxx_ffi_drain_logs`

## 5. 语言绑定与示例

| 目录 | 说明 |
|------|------|
| [`agent/ffi/dart/`](/agent/ffi/dart/) | Dart FFI 绑定包: `ffigen.yaml` 由 `ffi_api.h` 自动生成符号定义 (`agent/script/gen_ffi_dart_bindings.ps1`, 输出 `lib/agentxx_ffi_bindings.dart`; 配置里不写本机 LLVM 路径, `boundaries` 规则 19 比对导出符号与 `AGENTXX_FFI_API_VERSION`) |
| [`agent/ffi/dart_wire/`](/agent/ffi/dart_wire/) | 纯 Dart wire 客户端包: 全消息模型与 JSON 编解码 + WebSocket 连接管理 (握手/心跳/事件流/嵌入方工具应答), 不依赖 FFI 与原生库 |
| [`agent/example/ffi/dart/`](/agent/example/ffi/dart/) | Dart CLI 示例 (`agentxx_dart_cli`): 提交 + `Future` 应答封装 / 取消令牌 / 事件流渲染 / HIL 权限交互 / `/model` `/sessions` `/compact` `/batch` 等命令; 含 mock LLM 基本功能检查 (`example/smoke_check.dart`); 详见其 README |

Dart SDK 的用法 (v4 形态):

```dart
final client = AgentClient();
client.events.listen((e) { /* ReadyEvent / ResultEvent / DeltaEvent / ... */ });
await client.start(configJson: cfg, modelJson: model, syncTailCount: 200);
await client.ready;

await client.sendInput('你好');                       // 提交 + 等受理应答
final models = await client.listModels();              // 提交 + 等结果
await client.enableDeltaBatch(maxDelayMs: 24);         // 本地 op
final token = AgentxxCancelToken();
final pending = client.call('session.compact', cancel: token);
token.cancel();                                        // → AgentxxCanceledException

await client.stop();                                   // 等 EVENT_STOPPED
await client.dispose();                                // destroy + 释放回调
```

其他语言按同样模式接入: 经 dlopen/dlsym (或平台等价物) 查找白名单符号, 注册
`AgentxxFFICallbacks` 回调; 回调内立刻释放 payload (或把内容拷走), 再按 requestId 把
`EVENT_RESULT` 还原成各自的 Future/Promise。**同步等待原生调用返回结果是不可能的** ——
所有等待都在嵌入方程序自己的事件循环里完成。

## 6. 测试

- `agent/test/test_ffi_c_api.cpp` (模块名 `ffi_c_api`, 625 条断言): 生命周期 / 17 个
  用例, 含并发 20 调用、取消与迟到应答、超时、顺序、回调内调用、事件所有权、
  多句柄并发、headless; 内置 mock LLM Server 全流程验证
- 基准: `agentxx_benchmark resource_ffi` 场景 (调用吞吐 / 合批对比 / 首屏尾窗)

---

## 7. 实现细节补充

- **Channel 直连**: 运行壳 `LocalHostRuntime` 建进程内 channel 对 (零序列化
  concurrent_channel), 连接交给 `AgentHost` 的 `HostEndpoint`; `FfiClientAgentIO` 为
  client 端点, 与 TUI/CLI 的 transport 抽象完全同构
- **工作目录回退**: `config_json.workDir` 支持 `~`/`${VAR}` 展开与相对路径;
  未配置时回退进程 `cwd`; 会话级 worktree 绑定 (`WorktreeBinding`) 与
  `AgentContext::getSessionWorkDir` 的多源回退对 FFI 句柄同样生效
- **插件端 sides**: `plugins[].sides` 是列表 (`["agent"]` / `["client"]` /
  `["agent", "client"]`)，不写 = 未声明，两端都允许；只挂列出的那一端，
  生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 本配置声明的端
  (FFI 场景的 agent 端通常是 agent)
- **调用表**: `CallRegistry` 记 `requestId → (op, 到期时刻)`; 超时靠**一个共享
  `steady_timer`** + 按到期时刻排序的索引 (不是每调用一条定时器);
  `settle` 用 CAS 保证"恰好一条应答", 谁先到谁赢
- **应答投递**: 已在 client io 线程 (服务端应答 / 超时 / 收尾) 就地发;
  其余线程 (`call_cancel` / 本地 op) `asio::post` 过去 —— 这样"取消/收尾产生的
  应答排在 `EVENT_STOPPED` 之前"不需要额外同步
- **`input.send` 的 wire `requestId` 直接用 FFI 自己的 requestId**, 服务端回的 `reply`
  (`data` 里有 `status` / `delivery` / `itemId` / `reason` / `detail`) 按它匹配,
  不需要第二张映射表
- **HIL 输入描述**: `EVENT_INTERRUPT_REQUEST` 的 `argJson` 为 `InterruptHandleArg`
  序列化 (`{name,arg,resultId,ui}`); `ui` 为必填的中断 UI 描述
  (schema 见 `agentxx/ui_desc/interrupt_ui.h`), 渲染指引见 4.7
- **跨 CRT 堆**: 所有 `AgentxxString` 出参与事件 payload 均经 `agentxx_ffi_malloc`
  分配, 用后 `agentxx_ffi_string_free`; `agentxx_ffi_strdup_n` 为统一拷贝入口
  (空视图 `NULL` / `size == 0` 统一为空输出, 不分配内存)
- **导出源文件划分**: `ffi_api.cpp` 放内存 / 版本 / 生命周期 / 调用与本地同步查询,
  `ffi_client_ui_api.cpp` 放 `agentxx_ffi_client_ui_*` 的 15 个导出, 两块共用
  `ffi_api_internal.h` 的 inline 辅助 (出参清空 `clearOut` / `beginOutCall`、句柄检查
  `checkHandle`、`beginRequestCall`、错误码转 `log` 的 `ffiFail` / `ffiFinish` 等);
  导出函数开头只写一次, 校验顺序 (句柄、状态、入参) 在各函数里保持原样

---

## 8. 与 `musicxx_extern_plugin` 共用的规则

四条约定由 musicxx 仓库的 `docs/history/plugin-framework-compare/plan.md` 定稿，两边文档互相引用；
通用实现放在子模块 `cxx_pluginxx`，涉及 `host/ffi_bridge.h`、`api/ui.h`、`host/ui_content.h`、
`host/ui_slots.h`、`host/kind_registry.h`、`host/manifest_targets.h`。

### 8.1 事件 `type` 与 `seq`

`AgentxxFFIEventType` 枚举保留，保证现有绑定不破，但**新事件的判定以 payload 里的 `type` 字符串为准**：
主程序按名字路由，不认识的忽略；`seq` 单调递增，用来发现丢事件。老主程序不认识新事件也不会崩。

### 8.2 超时与取消

- 超时归调用方：`agentxx_ffi_call(..., timeoutMs <= 0)` = 不限，op 表的默认值只是默认；
  到点由 `CallRegistry` 产生一条 `timeout` 应答。
- `agentxx_ffi_call_cancel(requestId)` 立刻以 `canceled` 收尾，晚到应答丢弃；`requestId` 不存在时返回 OK，该操作幂等。
- 停机时先以 `canceled` 结算全部未完成请求，**然后**才发 `EVENT_STOPPED`。
- 不变量：受理成功 ⇒ 恰好一条应答；不受理 ⇒ 不推应答；事件队列满要显式回 `busy`，不静默丢。

### 8.3 日志英文

运行期字符串一律英文，包括日志、错误原因、事件里的 `message` / `reason`；中文只在代码注释与本地化表里。
检查脚本 `agent/script/check_log_language.sh`。

### 8.4 界面

client 侧界面改成“注册声明项 + 注册内容生成函数”，渲染线程只读缓存；块树 / 插槽约定与 musicxx 共用，
见 `cxx_pluginxx/api/ui.h`、`host/ui_content.h`、`host/ui_slots.h`。渲染器各写各的，如 FTXUI 与 Flutter。
