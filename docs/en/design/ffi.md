# libagentxx FFI C API Export Layer

> Translation base: docs/zh-cn/design/ffi.md (2026-12-19).
> The Chinese page is authoritative.


> Implemented and verified by tests (`agentxx_test ffi_c_api`, 625 assertions)
> Related docs: [design](index.md) (Core Architecture) · [plugins.md](plugins.md) (Pure C ABI Plugin Paradigm)
- When modifying FFI source code or design, this document must be updated. If the FFI interface changes, synchronously update the [exported bindings for other programming languages](/agent/ffi/) and [examples](/agent/example/ffi/).

## 1. Overview & Objectives

Provides a **strictly controlled C ABI export surface** for `libagentxx_shared.so`, letting
other programming languages (Python, Rust, Go, C#, Java, Node.js, Dart, ...) embed an agent
session runtime **inside the host process** via FFI (ctypes / JNA / jextract / ffigen), reusing
all Agentxx capabilities (ReAct loop, tools, MCP, plugins, sub-agent delegation, session
persistence, HITL permissions / interruptions).

Core specifications and goals:

1. **Converged export surface**: only **33** C symbols (`agent/lib/ffi_symbols.map`
   whitelist); every other C++ symbol is hidden. **Every capability is a named export plus
   an op of the same name**: the named function takes a struct (so binding generators can
   emit a strictly validated SDK), the op stays for scripts and dynamic calls, and both go
   through one implementation (see 4.3, 4.4).
2. **Submit + reply call model**: there are two business entry points — the generic
   `agentxx_ffi_call(op, args)` and the named functions (`agentxx_ffi_input_send` /
   `agentxx_ffi_cli_exec` / ...). Both return a `requestId` immediately and the outcome arrives
   as an `EVENT_RESULT` event. Every accepted requestId gets **exactly one** reply.
3. **Strict C ABI conventions**:
   - 8-byte struct alignment: global `#pragma pack(push, 8)`
   - Fixed-width primitive types: `int32_t` / `int64_t` / `uint32_t` / `uint64_t`
   - Explicit calling convention: `AGENTXX_FFI_CALL` (`__stdcall` on Windows, empty on
     x64 Unix)
   - Pointer-only struct parameters (`const Struct*`), struct returns replaced by pointer
     out-parameters (`Struct* out`) plus an `int32_t` status code
   - Unified string boundary: read-only view `AgentxxStringView` and cross-heap allocated
     `AgentxxString` replace raw `const char*` / `char*`
4. **Event payloads belong to the callback**: the `AgentxxString*` handed to `on_event`
   is one heap block allocated by the library (struct + JSON body); after reading the body
   the callback releases it with `agentxx_ffi_free(payload)`. Because the struct itself
   lives in that block, the callback may forward the payload to its own thread / event loop
   (Dart `NativeCallable.listener`, Node threadsafe function, a Python queue, ...).
5. **Client-parity design**: the FFI layer implements a custom client endpoint
   (`FfiClientAgentIO`, derived from `EmbeddedClientAgentIO`) which connects through the
   in-process `ChannelAgentIOTransport` to the `HostEndpoint` of the `AgentHost` (one
   connection, focusing the default session) — **isomorphic** to the TUI/CLI client, zero
   changes to the agent core.

## 2. Overall Architecture & Thread Topology

Each `FfiAgentRuntime` instance is self-contained and strongly isolated:

```
┌─────────────────────────────────────────────────────────────┐
│ Host Application (Python/Rust/Go/Dart/... via FFI bindings) │
│   Holds multiple AgentxxFFIAgent* handles, registers        │
│   AgentxxFFICallbacks C callbacks                           │
└──────────────┬──────────────────────────────────────────────┘
               │ extern "C" API (agentxx/ffi_api.h, pure C)
┌──────────────▼──────────────────────────────────────────────┐
│ FfiAgentRuntime (client thread + server thread + finish thd)│
│                                                             │
│  ┌─────────────────────────┐  ┌───────────────────────────┐ │
│  │ Client-IO Thread        │  │ FfiClientAgentIO          │ │
│  │ (dedicated clientIoCtx_)│◄─┤ (ClientAgentIOBase endpt) │ │
│  │                         │  │  reply routing by requestId   │ │
│  │ - Event dispatch & C cb │  │  interrupt parking/batch  │ │
│  │ - Timeout check (1 tmr) │  │  log pump (1s)            │ │
│  └─────────────┬───────────┘  └─────────────┬─────────────┘ │
│                │ ChannelAgentIOTransport    │ (In-process   │
│                │                            │  x-thread)    │
│  ┌─────────────▼────────────────────────────▼─────────────┐ │
│  │ Server-IO Thread (dedicated serverIoCtx_)              │ │
│  │ AgentHost + HostEndpoint + SessionRuntime + CodeAgent  │ │
│  │ - ReAct loop / LLM streaming / Tool calls / SQLite DB  │ │
│  └────────────────────────────────────────────────────────┘ │
│                                                             │
│  Finish thread (created only for stop): wait session end →   │
│  plugin shutdown → stop both io threads → Stopped →          │
│  emit EVENT_STOPPED                                            │
└─────────────────────────────────────────────────────────────┘
```

Assembly sequence (clientEx ↔ agentEx):

1. `LocalHostRuntime::create(agent_, clientIO_, cfg)` builds the in-process channel pair
   and binds the client-side transport to `clientIO_`; `start()` runs the steps below (the
   run shell drives them in order).
2. **On the client thread**: `co_spawn(clientIO->runTransportLoop())` and send `hello` and
   `session_focus{agentId:"root", sessionId, historyTail, language}` (the server-side
   transport already exists, so messages during init are not lost).
3. **On the server thread**: `AgentHost::create` (reusing the passed host) → `agent->init()`
   → `attachRoot` (sub-agent delegation) → `host->endpoint()->serveTransport` attaches the
   connection → `onServerReady` (`EVENT_READY`).
4. The `session_focus` reply carries `workDir` / `title`, then the server pushes `sync`
   (tail window `syncTailCount`) / `model_list` / `model_info` / `permission_state` /
   `context_stats` etc. for the focused session (`EVENT_SYNC` / `EVENT_MODEL_INFO` /
   `EVENT_PERMISSION_STATE` ...); startup component info is requested once automatically by
   the run shell (`autoRequestComponents`) → `EVENT_COMPONENTS`.

Stop sequence (`stopInternal`, runs on the finish thread):

1. `runtime_->stop()`: fail parked interrupts + flush batching + close transport + stop the
   server endpoint
2. Client-io barrier (within 5s): settle every still-pending call as `canceled` — those
   replies must precede `EVENT_STOPPED`
3. Wait for `runtime_->running() == false` (up to 20s)
4. Remove the log sink → `agent_->shutdownAsync` (plugin shutdown, 25s) → stop + join the
   server io thread
5. Stop + join the client io thread
6. Explicitly release `clientIO_` / `runtime_` / `agent_` / `calls_` so channels die before
   their `io_context`
7. Move to `Stopped` → emit `EVENT_STOPPED` (the very last event)

## 3. Thread Model Characteristics

- **Two fully decoupled IO threads**: each runtime owns one server-io thread and one
  client-io thread; the finish thread exists only while stopping.
- **Agent core protected**: slow host code inside `on_event` runs on the client-io thread
  only, and never blocks the ReAct loop, LLM streaming or tool execution.
- **Strong instance isolation**: concurrent runtimes are fully orthogonal (no global locks).
- **No cross-thread waiting on the calling thread**: `agentxx_ffi_call`, `call_cancel` and
  `stop` all return as soon as they are accepted, so they are safe to call from inside an
  event callback (the v3 synchronous queries deadlocked there).
- **Any thread**: `call` / `call_cancel` / `stop` / `drain_logs` / `get_capabilities` may be
  called from any thread. Only `destroy` requires "not an internal thread" (event callback /
  finish thread) and the state to be Created or Stopped.

## 4. C API Contract (`agent/lib/include/agentxx/ffi_api.h`)

### 4.1 Core Data Structures & Calling Conventions

```c
#pragma pack(push, 8)

// Read-only string view (borrowed ownership, 8-byte aligned)
typedef struct AgentxxStringView {
    const char* data;
    uint64_t    size;
} AgentxxStringView;

// Cross-CRT heap string (explicit ownership; free with agentxx_ffi_string_free)
typedef struct AgentxxString {
    char*    data;
    uint64_t size;
} AgentxxString;

// Error codes (int32_t)
#define AGENTXX_FFI_OK              0
#define AGENTXX_FFI_ERROR_INVALID    -1   /* bad argument (NULL handle/empty/unknown op/type) */
#define AGENTXX_FFI_ERROR_STATE      -2   /* state not allowed (not started/stopped/destroy) */
#define AGENTXX_FFI_ERROR_JSON       -3   /* JSON parse failed */
#define AGENTXX_FFI_ERROR_CONFIG     -4   /* bad configuration (missing model/field type) */
#define AGENTXX_FFI_ERROR_INIT       -5   /* agent init failed */
#define AGENTXX_FFI_ERROR_INTERRUPT  -6   /* interrupt id invalid/answered/expired */
#define AGENTXX_FFI_ERROR_TIMEOUT    -7   /* call timeout (also appears inside EVENT_RESULT) */
#define AGENTXX_FFI_ERROR_OOM        -8
#define AGENTXX_FFI_ERROR_CANCELED   -9   /* canceled by call_cancel / still pending at stop */
#define AGENTXX_FFI_ERROR_REJECTED  -10   /* server rejected (error.name says why) */
#define AGENTXX_FFI_ERROR_INTERNAL  -99

// Event callbacks (struct_size decides which fields this version may look at)
typedef struct AgentxxFFICallbacks {
    uint32_t struct_size;   /* = sizeof(AgentxxFFICallbacks) */
    uint32_t reserved;      /* must be 0 */
    void(AGENTXX_FFI_CALL* on_event)(int32_t type, AgentxxString* payload, void* user_data);
    void* user_data;
} AgentxxFFICallbacks;
```

- `AgentxxFFICallbacks` is copied by value and may be released right after `create`;
  `struct_size` must be `sizeof(AgentxxFFICallbacks)` and `reserved` must be 0 (otherwise
  `create` returns NULL).
- `on_event == NULL` means **headless**: no event serialization at all (no payload is
  allocated).

### 4.2 Call Model (submit + reply + cancel)

```c
uint64_t requestId = 0;
AgentxxString log = {NULL, 0};
AgentxxStringView req = {"{\"op\":\"model.list\",\"args\":{}}", 27};
int32_t rc = agentxx_ffi_call(agent, &req, &requestId, &log);   /* accepted immediately */
/* ... later on_event delivers EVENT_RESULT {requestId, op, ok, result?|error?} ... */
```

- `rc == AGENTXX_FFI_OK` means **accepted**: the outcome arrives as an `EVENT_RESULT` carrying
  that `requestId`.
- `rc != 0` is a synchronous failure (bad argument / bad state); there will be **no reply**,
  and `log` explains why.
- Raced with `agentxx_ffi_stop`: once admission has stopped (state already `Stopping` /
  the pending table has been drained) every new call returns `AGENTXX_FFI_ERROR_STATE` with
  no reply, and everything already accepted is settled as `canceled` — `rc` is the only
  thing that decides, there is no "accepted but never answered" state.
- Any number of calls may be in flight on one handle; replies are matched by `requestId`.
- When "the previous step must be effective first", await its reply before submitting the
  next call. Concurrently submitted calls **do not complete in submission order**.
- `timeoutMs` defaults to the per-op value in the table (`0` = no limit); a timeout arrives
  as `ok:false, error:{code:-7, name:"timeout"}`.

Cancellation:

```c
agentxx_ffi_call_cancel(agent, requestId, &log);   /* any thread, idempotent */
```

- Stops **this wait only**; it does not retract the operation already handed to the server
  (use `input.cancel` to retract an input).
- The call settles immediately as `code=-9 canceled`; a late server reply is dropped (no
  second reply is produced).
- An unknown `requestId` (already done / never issued) returns `OK` with "already completed" in
  `log`, so races do not have to treat an idempotent cancel as an error.

### 4.3 Exported Symbol Inventory (33 symbols, see `agent/lib/ffi_symbols.map`)

| Group | Symbols | Notes |
|-------|---------|-------|
| Memory | `agentxx_ffi_malloc` / `agentxx_ffi_free` / `agentxx_ffi_string_free` / `agentxx_ffi_strdup_n` | The only allocation/free channel across the CRT boundary |
| Version | `agentxx_ffi_api_version` / `agentxx_ffi_library_version` | API version check / library version string-view out-parameter |
| Errors | `agentxx_ffi_strerror` | Error code → static string view |
| Capabilities | `agentxx_ffi_get_capabilities` | `{"apiVersion","libraryVersion","ops":[...],"features":[...]}`; works with a NULL handle too |
| Lifecycle | `agentxx_ffi_create` / `agentxx_ffi_start` / `agentxx_ffi_stop` / `agentxx_ffi_destroy` | Create (no threads) / async start (EVENT_READY) / async stop (EVENT_STOPPED) / destroy (pure release) |
| Calls | `agentxx_ffi_call` / `agentxx_ffi_call_cancel` | Generic entry point and cancel |
| Named entries | `agentxx_ffi_cli_exec` / `agentxx_ffi_input_send` / `agentxx_ffi_host_tool_respond` | One symbol per capability, struct input, internally builds the same-named op (see 4.4) |
| Logs | `agentxx_ffi_drain_logs` | Drain buffered logs `[{"level","message"},...]` |
| Client plugin UI | `agentxx_ffi_client_ui_snapshot` / `_content` / `_request` / `_action` / `_command` / `_keybind` / `_tool_row` / `_region` / `_client_state` | Host-side plugin UI (see 4.13); structured inputs, JSON outputs |
| Per-slot content channel | `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` / `_set_selected` / `_set_route` / `_registrations` | Activate a slot from a mount point / change scope / selection / route / list candidates (submit + reply, see 4.13) |

Version policy: `AGENTXX_FFI_API_VERSION` is **7**

- 1 → 2: the text parameter of `agentxx_ffi_send_input` became input JSON (attachments)
- 2 → 3: single-writer view history (wire v4), deltas addressed by message id
- 3 → 4: **the surface collapsed into "submit + reply"**: 35 symbols → 15; all synchronous
  queries, `send_wire` and `event_queue_*` removed; `call` / `call_cancel` and `EVENT_RESULT` /
  `EVENT_STOPPED` added; `on_event` payloads became callback-owned; `stop` became async and
  `destroy` became a pure release
- 4 → 5: the client plugin UI group was added (9 typed exports + 2 structs + 2 enums) along
  with `EVENT_CLIENT_PLUGIN`; the existing 15 symbols keep their semantics and structs
  (surface 15 → 24)
- 5 → 6: the "business capabilities only add op names" rule is gone. Every capability gets a
  named export with struct input while keeping the same-named op, both on one implementation;
  this release adds `agentxx_ffi_cli_exec` / `agentxx_ffi_input_send` /
  `agentxx_ffi_host_tool_respond` (surface 24 → 27) and a `typed_symbols` entry in
  `get_capabilities`'s `features`; the existing 24 symbols keep their semantics
- 6 → 7: the client plugin UI gains a per-slot content channel (6 exports:
  `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` /
  `_set_selected` / `_set_route` / `_registrations`), each with a same-named op
  (`client_ui.*`); `EVENT_CLIENT_PLUGIN` adds `slot_changed`; `content_updated` and the
  entries of `_content` / `snapshot` add `hasContent` / `documentVersion` /
  `hasAnimation` / `error` etc. (surface 27 → 33; the existing 27 symbols keep their
  semantics and structs)

Bindings should verify `agentxx_ffi_api_version() >= AGENTXX_FFI_API_VERSION` when loading.

### 4.4 Op Table (shared by `agentxx_ffi_call` and the named functions)

The table below lists every op. The last table maps the ops that also have a struct-input
named export; parameters correspond one to one and behaviour is identical.

| Named entry | Op | Struct |
|---|---|---|
| `agentxx_ffi_cli_exec` | `cli.exec` | `AgentxxFFICliRequest{cmd, args_json, session_id, timeout_ms}` |
| `agentxx_ffi_input_send` | `input.send` | `AgentxxFFIInputSend{text, model, delivery, attachments_json, timeout_ms}` |
| `agentxx_ffi_host_tool_respond` | `hosttool.respond` | `AgentxxFFIHostToolResult{call_id, ok, result_json, error, timeout_ms}` |
| `agentxx_ffi_client_ui_activate` | `client_ui.activate` | `AgentxxClientUiActivate{slot, ids_json, args_json, values_json, parent}` |
| `agentxx_ffi_client_ui_deactivate` | `client_ui.deactivate` | input is an `int64_t handle` (not a struct) |
| `agentxx_ffi_client_ui_update_scope` | `client_ui.update_scope` | `AgentxxClientUiScopeUpdate{handle, args_json, values_json}` |
| `agentxx_ffi_client_ui_set_selected` | `client_ui.set_selected` | inputs are the two string views `slot` / `item_id` |
| `agentxx_ffi_client_ui_set_route` | `client_ui.set_route` | inputs are the two string views `slot` / `route` |
| `agentxx_ffi_client_ui_registrations` | `client_ui.registrations` | input is the single string view `slot` |

Rule: `timeout_ms < 0` uses the op default, `0` means no limit, `> 0` is that many
milliseconds. Other ops only have the generic entry for now; a new capability adds both
(named function + op of the same name).

**Named entries skip the request envelope**: `agentxx_ffi_call` has to parse the
`{op,args,timeoutMs}` JSON; the named functions hand their struct to the same submit path
(`FfiAgentRuntime::submitArgs` / `submitBody`) without dumping or re-parsing it:

| Named entry | Argument handling |
|---|---|
| `input.send` / `hosttool.respond` | no JSON at all: fields become a wire message directly (validated by `buildUserInput`); only `attachments_json` / `result_json` are still parsed, because they are variable-shaped |
| `cli.exec` | command arguments are a JSON object whose shape the command defines, so one object is built (but there is no "build envelope → dump → parse" round trip) |

Validation and delivery functions are shared by both entries (`buildUserInput` /
`emitUserInput` / `emitHostToolResult`), so the two paths cannot diverge.

"Completion" column: `reply` = the server's uniform acknowledgment (`WireReply`, result in
`data`); `local` = never touches the wire. "Default timeout" applies when the request
omits `timeoutMs` (`0` = no limit). The session scope is filled in by the FFI layer (do not
pass `sessionId` in `args`; `session.switch` is the exception).

| op | args | Completion | Default timeout | result / notes |
|---|---|---|---|---|
| `input.send` | `text` / `attachments` / `model` / `delivery` | `reply` | 10s | `{status, delivery, itemId?, reason?, detail?}`; `status=rejected` → `ok:false`, `error.name=<InputRejectReason>` |
| `input.cancel` | – | `reply` | 10s | A reply means the server handled the cancel request (`cancel` only sets the flag) |
| `input.queue.clear` | – | `reply` | 10s | – |
| `input.queue.remove` | `itemId` | `reply` | 10s | Unknown item → `ok:false, error.name:"item_not_found"` |
| `input.queue.run_next` | – | `reply` | 10s | Interrupt the current turn and start the next queued input |
| `model.list` | – | `local` | – | `{currentModel, models[], capabilities[]}`; read from the `model_list` / `model_info` pushes cached in the endpoint |
| `model.select` | `name` (empty = keep current) | `reply` | 10s | result `{model}`: the effective model name; unknown name → `error.name:"model_not_found"` |
| `model.add` | model config object (same fields as `create`'s `model_json`) | `reply` | 30s | result `{name}`; failure `code=-4` (it writes the yaml config) |
| `model.remove` | `name` | `reply` | 30s | result `{name}`; removing the current model is rejected |
| `session.list` | `beforeMs?` / `beforeId?` / `limit?` (default 50) / `keyword?` | `reply` | 10s | `{sessions[], totalCount, hasMore, totalBytes, error?}`; each entry also carries `storeBytes` (bytes used on disk by that session directory), so the host can show storage usage and decide what to delete; when the fetch fails (broken store / unreadable dir) `sessions` is empty and `error` carries the reason — **a reply always arrives**, and a failure is never reported as "no sessions" |
| `session.switch` | `sessionId` | `reply` | 60s | Switches the local default session binding: `session_unfocus`(old) then `session_focus`(new); the reply is sent after the focus is **committed** (result `{workDir, title}`); the history `EVENT_SYNC` / `EVENT_MODEL_INFO` / `EVENT_CONTEXT_STATISTICS` were sent before it |
| `session.rename` | `title` | `reply` | 10s | result `{title}`; empty title rejected |
| `session.compact` | – | `reply` | 0 (no limit) | Acknowledged **after** compaction really finished |
| `context.get` | `tail?` (last N messages only) | `reply` | 10s | `{messages[]}`; without `tail` the whole context is returned |
| `context.view_page` | `beforeIndex?` / `count?` | `reply` | 10s | `{startIndex, totalCount, messages[]}` |
| `components.get` | – | `reply` | 10s | `{notifications[]}`; still fetched automatically at startup (→ `EVENT_COMPONENTS`) |
| `permission.get_state` | `sessionId?` | `local` | – | Without `sessionId`: `{accessPolicy, available}` read from the `permission_state` push cached in the endpoint; with `sessionId`: computed by the control command `permission.get_state`, always returns `{accessPolicy, available, sessionId, sessionAccessPolicy, effectiveAccessPolicy}` (`sessionAccessPolicy` is `inherit` without an override) |
| `permission.set_access_policy` | `accessPolicy` / `sessionId?` | `reply` | 10s | Result `{accessPolicy}` is the root default after the change; with `sessionId` it sets or clears (`inherit`) the session override while the root default stays unchanged; missing permission middleware → `error.name:"no_permission_middleware"` |
| `fs.list_dir` | `path?` / `allowedExtensions?` | `reply` | 30s | `{currentDir, parentDir, entries[]}`; for cross-device attachment picking |
| `interrupt.respond` | `interruptId` / `values` (object) / `canceled?` (boolean, true = cancel the whole form) | `reply` | 10s | Unknown/answered/expired interrupt → synchronous `code=-6`; server-side "not found" → `error.name:"interrupt_not_found"`; the interrupt view row is written and updated by the server |
| `hosttool.register` | `tools[]` (same entries as `tool_register`) | `reply` | 10s | result `{registered[], failed[{name,error}]}` |
| `hosttool.unregister` | `names[]` (or a single `name`) | `reply` | 10s | result `{removed[]}` |
| `hosttool.respond` | `callId` / `ok` / `result` or `error` | `reply` (sends `WireReply` locally) | 10s | Unknown callId → `error.name:"call_not_found"` |
| `plugin.data_up` | `topic` / `data` | `reply` | 10s | A reply means it was published to the agent bus |
| `delta.set_batch` | `maxDelayMs` | `local` | – | `{maxDelayMs}`; `0` disables batching |
| `language.get` | – | `local` | – | `{language}` |
| `language.set` | `language` | `local` | – | `{language}` (normalized); posted to the host io to set the session language |
| `cli.exec` | `cmd` / `args?` / `sessionId?` | `local` | – | Control-plane command result, same envelope as the CLI (`{ok,cmd,runtimeId,elapsedMs,data|error}`); a failing command is still an `ok:true` reply |
| `client_ui.activate` | `slot` / `ids?` / `args?` / `values?` / `parent?` | `local` | – | `{handle,slot,valid,slotVersion,items[]}`; called once when a mount point is created; later changes go through `slot_changed` (see 4.13) |
| `client_ui.deactivate` | `handle` | `local` | – | `{slot}` (empty string for an unknown handle); calling it again for the same handle is safe |
| `client_ui.update_scope` | `handle` / `args?` / `values?` | `local` | – | `{valid}`; a missing section keeps its previous value |
| `client_ui.set_selected` | `slot` / `itemId` | `local` | – | `{slot,selected}` (`selected` is the resolved full content id, empty = nothing selected; `itemId` may be a short id) |
| `client_ui.set_route` | `slot` / `route` | `local` | – | `{slot,route}` |
| `client_ui.registrations` | `slot` | `local` | – | `{slot,items[]}`: registration candidates (listed even before generation) |

Ops completed by `reply` / `local` emit **only one `EVENT_RESULT`**; server pushes still arrive under their own event types (`EVENT_MODEL_INFO` / `EVENT_PERMISSION_STATE`, ...).

### 4.5 Event Types (`AgentxxFFIEventType`)

Payloads are `AgentxxString*` JSON and **owned by the callback**: struct and body are one
heap block, released with `agentxx_ffi_free(payload)` after reading the body
(not `agentxx_ffi_string_free`).

| Event | Payload | Notes |
|-------|---------|-------|
| `EVENT_READY` | `{"sessionId"}` | Server ready; calls and inputs may be submitted |
| `EVENT_STOPPED` | `{}` | Teardown finished — **the last event**, no callback follows |
| `EVENT_RESULT` | `{requestId, op, ok, result?}` or `{requestId, op, ok:false, error:{code,name,message}}` | Call reply (exactly one per accepted requestId) |
| `EVENT_ERROR` | `{code, name?, message}` | Internal error unrelated to a specific call |
| `EVENT_SYNC` | wire sync JSON | Full / tail-window history sync (`fromIndex` / `totalMessages`) |
| `EVENT_DELTA` | wire delta JSON | Streaming delta: message-level ops (stream_begin/text_token/thinking_token/insert_message/update_message/stream_end, all carrying `msgId`) plus UI-state ops; a tool call is an ordinary history row |
| `EVENT_DELTA_TEXT_BATCH` | `{"msgId","kind","text"}` | Batched text/thinking delta (only with `delta.set_batch(>0)`) |
| `EVENT_TURN_END` | wire turn_result JSON | Turn finished (`hasError` reports async errors) |
| `EVENT_CONTEXT_STATISTICS` | wire context_stats JSON | Context token stats + session totals (`promptTokens`/`completionTokens`/`totalTokens`/`cachedPromptTokens`) |
| `EVENT_MODEL_INFO` | wire `model_list` or `model_info` JSON | Model state pushes: both `model_list` (per root: `models[]` + each model's multimodal `capabilities[]`) and `model_info` (per session: `currentModel`) arrive through this event; tell them apart by the JSON `type` |
| `EVENT_COMPONENTS` | wire append_component_info JSON | Startup components (MCP/Skill/Memory/plugins) |
| `EVENT_MESSAGE_QUEUE` | wire message_queue_update JSON | Pending-input queue changes `{sessionId, items[], state?}` |
| `EVENT_PERMISSION_STATE` | `{"agentId","accessPolicy"}` | Access policy state **broadcast** (root default) |
| `EVENT_INTERRUPT_REQUEST` | `{"interruptId","agentId","sessionId","agentType","sessionTitle","node","handle","argJson","createdAtMs","deadlineMs"}` | HIL interrupt (a new entry in the server pending interrupt list; the list is shared by all sessions and unique by `interruptId`); `argJson` is a serialized `InterruptHandleArg` (`{name,arg,resultId,ui}`), rendering guide in 4.7 |
| `EVENT_INTERRUPT_EXPIRED` | `{"interruptId"}` | The interrupt left the pending list (handled/expired/canceled), cannot be answered anymore |
| `EVENT_HOST_TOOL_CALL` | `{"callId","name","argsJson","sessionId","timeoutSec"}` | The server asks the host to run a registered host tool (see 4.8) |
| `EVENT_HOST_TOOL_CANCELED` | `{"callId","reason"}` | Host-tool call canceled (unanswered calls are reported on stop/destroy) |
| `EVENT_PLUGIN_DATA` | wire plugin_data JSON | Agent-side plugin event forwarding (`{topic,data}`) |
| `EVENT_CLIENT_PLUGIN` | `{kind, ...}` | Client plugin UI events (see 4.13): `plugins_loaded` / `content_registered` / `content_updated` / `content_removed` / `slot_changed` / `toast` / `overlay_open` / `overlay_updated` / `overlay_close` / `tool_render_updated` / `send_message` / `request_cancel` / `plugin_data` |

### 4.6 Configuration and Model JSON (`agentxx_ffi_create` parameters)

```c
// config_json (may be NULL; unknown fields are ignored):
{ "dataDir": "~/.agentxx",            // empty = no persistence (default)
  "workDir": "/abs/project/dir",      // session working directory; empty = process cwd.
                                      // Applies to: the permission Ask allow-range /
                                      // filesystem & permission relative-path base /
                                      // child-process initial dir / plugin projectRoot.
                                      // Supports ~ and relative paths (resolved against
                                      // the process cwd); multiple handles may bind
                                      // different project directories
  "enableSessionStore": false,
  "sessionStoreDirectory": "",        // empty → {dataDir}/sqlite/sessions/
  "syncTailCount": 200,               // first screen syncs only the last N view messages
                                      // (0 = full sync; older history via context.view_page)
  "permissionMode": "ask",            // ask|all_ask|pass|deny (same as yaml permission.mode;
                                      // ask = ALLOW inside the working dir, INTERRUPT elsewhere)
  "permissionAllowPaths": ["..."],    // permission allow list
  "permissionDenyPaths": ["..."],     // permission deny list
  "skills": ["..."],                  // skill directories
  "memoryFiles": ["..."],             // context files
  "mcpServers": {"ns": {"url": "...", "timeoutSec": 120}},
  "plugins": [{"path":"...", "enabled":true, "sides":["agent","client"], "args":{},
               "config":""}],
  "clientPlugins": false,            // let this library load client plugins and drive the UI
  "clientUi": {                       // client UI capabilities (immutable after load)
    "kind": "gui",                   // tui / gui
    "capabilities": { "apiVersion": 1, "blocks": ["Text"], "controls": ["buttons"] },
    "animationLevel": "normal"       // normal / low / disabled (disabled rejects plugin timers)
  },
  "llmMaxRetry": 5,
  "agentName": "Agentxx",
  "language": "zh-cn",                // UI/session language (default en)
  "devMode": false,
  "interruptTimeoutSec": 0 }          // HIL answer timeout, 0 = unlimited (default)

// model_json (recommended; isValid: baseUrl non-empty or apiKey != "EMPTY"):
{ "name": "display name", "type": "openai|anthropic|openai-responses",
  "baseUrl": "...", "apiKey": "...", "modelName": "(request model field)",
  "apiPath": "", "connectTimeoutSeconds": 16, "readChunkTimeoutSeconds": 100,
  "sslVerify": true|null, "maxConcurrentConnections": 5,
  "anthropicVersion": "2023-06-01", "modelContextMaxToken": 0,
  "outputIdleTimeoutSeconds": 600, "requestReasoningSummary": true,
  "cacheControl": false,
  "imageInput": false, "audioInput": false, "videoInput": false,
  // ↑ multimodal input capability (mirrors yaml image_input/audio_input/video_input;
  //   the underscore spelling is accepted too): exposed through the `capabilities`
  //   of model.list / EVENT_MODEL_INFO so the host can decide whether to offer
  //   image/audio/video entry points
  "extraHeaders": {"k":"v"}, "extraConfig": {} }
```

Config key names are shared with the yaml configuration (`agentxx/agent/config_map.h`): a key is
written as `base_url` / `connect_timeout` / `plugin.list[]` in yaml and as `baseUrl` /
`connectTimeoutSeconds` / `plugins[]` in the FFI JSON, with one implementation of the key names,
value rules and invalid-value handling. When the camelCase alias is missing the JSON side also
accepts the yaml snake_case key (`image_input` and other old spellings keep working). Keys left
out of an entry keep the defaults of `ModelConfig` / `PluginConfig` / `McpServerConfig`; the FFI
side keeps two historic defaults of its own (`connectTimeoutSeconds` 16 s and
`readChunkTimeoutSeconds` 100 s). An `mcpServers` entry also accepts `command` / `args` /
`headers` besides `url` / `timeoutSec` (same as a yaml `mcp.list` entry).

### 4.7 Interrupt UI Descriptor Rendering Guide (zero-semantics host rendering)

`EVENT_INTERRUPT_REQUEST.argJson.ui` is a **self-contained form descriptor**: the host does not need
to know any specific question kind (permission, repeat prompt, future additions) — render the
block types below in order. Answer through `interrupt.respond` with
`{"interruptId":N,"values":{"<control id>": value}}` (the FFI layer wraps it into the
`{"values": {...}}` shape the server expects).

> `version` is currently 1 (first schema). **No backward compatibility is kept**: a missing or
> invalid descriptor is a contract error (show a notice, stay non-interactive); unknown block
> kinds/fields are ignored or degraded to their `fallback` text (forward compatible — do not
> raise errors).

**Shape**

```
ui = { "version": 1,
       "header": { "segments": [ {"text","labelKey","color","bold","dim"}, ... ] },  // empty = default prefix
       "blocks": [ ... ] }                                    // rendered in order (content and control blocks mixed)
```

**Content blocks (`blocks[].kind`)**

| kind | fields | rendering |
|------|--------|-----------|
| `text` | `text`/`textKey`, `color`, `bold`, `dim`, `wrap`, `indent` | A text line (`wrap` = hard wrap by width; empty text is not rendered) |
| `markdown` | `text`, `indent` | Markdown rich text (hosts without markdown may print the raw text) |
| `diff` | `path`, `oldStr`, `newStr` | Diff view (may degrade to a unified diff) |
| `image` | `dataUrl` or `path`, `alt`, `maxHeight` | Image preview (hosts without images degrade to the `alt` line) |
| `progress` | `value`, `total`, `label`/`labelKey`, `text`/`textKey` | Progress bar (`total == 0` = indeterminate; may degrade to `value/total` text) |
| `separator` | `indent` | Separator line |
| `gap` | `lines` | Blank lines |
| `custom` | `component`, `props`, `fallback` | **Reserved**: client-defined component; hosts without it render `fallback` |

**Control blocks (`blocks[].kind == "control"`)**

| `control` | fields | rendering | result value |
|-----------|--------|-----------|--------------|
| `buttons` | `options[{value,label,labelKey,color}]`, `defaultValue`, `commitOnPick` | Button row; `commitOnPick=true` submits the whole form on click | Chosen `value` (raw JSON) |
| `select` | `options`, `defaultValue` | Vertical single-select list | Chosen `value` |
| `checkbox` | `label`/`labelKey`, `defaultValue`(bool) | Check row | Boolean |
| `text` | `label`/`labelKey`, `help`/`helpKey`, `defaultValue`, `multiline`(reserved) | Text input | String |
| `number` | `defaultValue`, `integer`, `min`, `max`, `step` | Numeric control | Number (integer when `integer=true`) |
| `path` | `label`/`labelKey`, `mode`(`file`/`dir`/`multi`), `filter`, `defaultValue` | Path picker (degrades to text input) | Path string (array when multi) |

Common control fields: `id` (result key, unique within one descriptor; defaults to "value"),
`label`/`labelKey`, `help`/`helpKey`, `indent`.

**Submit row (`blocks[].kind == "submit"`**

`label`/`labelKey` = confirm button (default "confirm"), `cancelLabel`/`cancelLabelKey` =
cancel. Confirm submits the whole form; cancel cancels the interrupt request.

- `color` is one of `error`/`accent`/`hint`/`normal`/`thinking`/`tool`; map it to your theme
- The result is always an object `{"values": {"<control id>": value}}`; **an empty object means
  "not submitted / canceled"** (treated as unanswered)
- Content and control blocks may be interleaved freely; unknown block kinds are ignored

**Example (permission answer with remember)**

```jsonc
// EVENT_INTERRUPT_REQUEST.argJson.ui (excerpt; produced by preset::permissionCard)
// Fixed copy only carries i18n keys (text/label/help are empty), hence no literal text here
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

// Host answer (allow + remember this choice):
{"op":"interrupt.respond","args":{"interruptId":1,
  "values":{"decision":true,"remember":true}}}
```

> **Copy convention**: fixed copy generated by the built-in presets declares **only i18n keys**
> (`labelKey`/`helpKey`/`textKey`) and leaves literal text empty — the client word list owns
> the wording. Producer-defined text has no key and is rendered literally (a missing key falls
> back to the literal text). Hosts without a word list may use the key names directly; the key
> names are a stable contract.

> `remember: true` means "remember this decision": the permission middleware registers an
> allow/deny rule for the current target, so later accesses to it are decided by the rule
> without asking. For a directory target (the described path ends with a slash) allowing also
> grants every sub-directory and file — the producer then appends a `textKey =
> "interrupt.rememberDir"` scope line after the target line.
>
> **Several targets in one ask**: one permission ask can list multiple targets (`ask_paths`, e.g.
> the entries enumerated by the filesystem list / glob / grep tools): `blocks` gives one `•
> {target}` line per target (at most 20; the last line then reads `• … (+N)`), and the `arg`
> JSON carries a `targets` array. The result shape is unchanged (`decision` / `remember` /
> `allowAll`); with `remember` each target gets its own rule.

**Example (multi-control form + submit row)**

```jsonc
// control ids: path / count / force
{"values":{"path":"/tmp/a.txt","count":4,"force":true}}
```

Pseudocode (any language): iterate `blocks`, render content blocks directly, render `control`
blocks by their `control` field while keeping an `id → value` map; on confirm (or a
`commitOnPick` button) encode the map as `{"interruptId":N,"values":{...}}` and pass it to
`agentxx_ffi_call`; on cancel send `{"interruptId":N,"canceled":true}` (without `values`).

> Reference implementations: the console host in `agent/example/ffi/dart/` (a minimal
> question-per-control form); the full descriptor-driven renderer is the TUI interrupt dialog
> `InterruptOverlay` (`agent/client/src/io/tui/components/overlays_interrupt.cpp`).

### 4.8 Lifecycle & Host Tools

**Lifecycle state machine**

```
Created ──start()──► Starting ──ready──► Ready ──stop()──► Stopping ──done──► Stopped
                        └──init failed──► Failed ──stop()──► Stopping
```

- `create`: any thread, synchronous (parse config + construct the agent; no threads started)
- `start`: accepted immediately; readiness arrives as `EVENT_READY`, failure as `EVENT_ERROR`
- `stop`: accepted immediately (any thread, including inside an event callback); `EVENT_STOPPED`
  is emitted when teardown finishes. It is **idempotent** (repeat calls emit nothing);
  calls submitted while Starting/Ready are still accepted, after Stopping they return
  `ERROR_STATE`
- `destroy`: succeeds **only in Created / Stopped**, and is a pure release (it never blocks on
  teardown). Other states return `ERROR_STATE` with "stop first and wait for EVENT_STOPPED";
  calling it from an internal thread (event callback / finish thread) is rejected as well.
  Calls still pending during teardown are settled as `canceled` (before `EVENT_STOPPED`)

**Host tools**

```
hosttool.register {tools:[...]}        → registered into the server-side ToolRegistry
input.send(...)                        → the model decides to call a host tool
EVENT_HOST_TOOL_CALL {callId,name,argsJson,sessionId,timeoutSec}
hosttool.respond {callId,ok,result}    → result goes back, the server coroutine continues
```

- Each tool needs `name` (required) and may set `description` / `inputSchema` (JSON Schema) /
  `timeoutSec` (0 = no limit) / `maxConcurrent`; the reply is
  `{registered[], failed[{name,error}]}`
- Registering a name that already exists unregisters the old one first
- Exceeding `timeoutSec` makes the server treat the call as a failed tool result and continue
  the turn, so the session is never stuck
- When the client disconnects, the host tools it registered are unregistered; on
  `stop` / `destroy` every unanswered call is reported as
  `EVENT_HOST_TOOL_CANCELED {callId, reason}`
- Host tools live in the `ToolRegistry` behind a `HostTool` wrapper; a call sends
  `host_tool_call` to the registering client and awaits the answer

### 4.9 Delta Batching (`delta.set_batch`)

The only genuinely high-frequency path across the language boundary is per-token text.
`delta.set_batch(maxDelayMs)` accumulates text/thinking tokens of one stream within the window
and emits a single `EVENT_DELTA_TEXT_BATCH {msgId, kind, text}`:

```
delta.set_batch {maxDelayMs: 24}      → enable batching (16~33ms recommended)
EVENT_DELTA_TEXT_BATCH {kind,text} × N  → append the text directly
delta.set_batch {maxDelayMs: 0}       → disable (default: off, one event per delta)
```

- **Off by default**: batching reduces cross-boundary events for high-rate streams, but text
  then arrives in windowed chunks — do not enable it when you need "all deltas before a reply
  are already delivered" ordering.
- Batching **does not change ordering semantics**: tool start/end, turn end and interrupts
  remain separate, strictly ordered events. When such an event arrives the pending text is
  flushed first, then the event is emitted in order.
- Thinking and body text are batched separately (`kind: "thinking"` / `"text"`).
- Pending text is flushed on turn end / stop / destroy, so nothing at the tail is lost.

### 4.10 User Input (`input.send` args)

```json
{ "text": "look at this picture",         // text and attachments: at least one non-empty
  "attachments": [                        // optional; at most 5 per message
    { "type": "image",                    // image|audio|video (alias: kind)
      "display_name": "diagram.png",      // alias: name
      "mime_type": "image/png",           // alias: mimeType
      "data_url": "data:image/png;base64,...",  // alias: dataUrl; inline the bytes
      "path_or_url": "/abs/photo.png",    // alias: path; either this or data_url
      "size_bytes": 68 }                  // alias: size
  ],
  "model": "m2",                          // optional; empty = keep the current model
  "delivery": "next-turn" }               // optional; empty = next-turn
```

Limits and rejections (same rules as the wire side; exceeding a limit is a **synchronous**
failure `AGENTXX_FFI_ERROR_INVALID` and `log` names the offending item):

| Item | Limit | Notes |
| --- | --- | --- |
| Attachments per message | 5 | Rejected outright, the turn does not start |
| Image | 10 MB | Uses `size_bytes`; falls back to the Base64 length of `data_url`, then to the local file size |
| Audio | 25 MB | Same |
| Video | 50 MB | Same |

- When `data_url` is empty and `path_or_url` is a local path, **the server reads and encodes
  the file**, so the host does not have to (cross-device setups pick a server file through
  `fs.list_dir` and pass only the path)
- Attachments are merged into `ChatMessage`'s `image_urls` / `audio_urls` / `video_urls` by type
- Image formats are normalized: the upstream accepts only png/jpeg/gif/webp, so `image/bmp` and
  friends are converted to PNG, a declaration that does not match the content is relabeled from the
  file header, and an attachment that cannot be converted is skipped with the reason written into
  the text the model sees (see [implementation-notes.md](implementation-notes.md) section 12)
- The acceptance result is the `input.send` reply itself: `{status, delivery, itemId?}` with
  `status` being `started|queued|steered|rejected`; rejection reasons follow
  `InputRejectReason` (`empty_content` / `attachment_too_large` / `too_many_attachments` /
  `session_mismatch` / `server_stopped` / `bad_delivery` / `queue_cleared`)
- Inputs with attachments are queued **next-turn** (the server loads and encodes them at turn
  start)
- Model capability: read `capabilities` from `model.list` / `EVENT_MODEL_INFO` to know whether
  the current model accepts image/audio/video input before offering an entry point. The server
  also guards this: types the model does not declare are never forwarded (the body gets a
  "[attachment not sent to the model] ..." line keeping the file names)

### 4.11 Ordering, Timeouts and Cancellation

- **Ordering**: concurrently submitted calls complete in no particular order (each is
  acknowledged as soon as the server finishes it). To enforce order, await the previous reply
  before submitting the next call — that is the only reliable mechanism. `input.send` texts
  are enqueued in submission order regardless of reply order.
- **Timeouts**: each call's initial limit is `timeoutMs` (default from the op table). When it
  expires the FFI layer produces a `code=-7 timeout` reply itself and forgets the requestId, so a
  server reply arriving later is dropped. A timeout does **not** retract the submitted
  operation (an input still runs, nobody waits for its result).
- **Cancellation**: `call_cancel` only ends the wait, sharing the timeout path — so
  "timeout then cancel" and "cancel then timeout" both produce exactly one reply.
- **Teardown**: calls still pending during `stop` are settled as `canceled` (before
  `EVENT_STOPPED`), hence nothing is left pending after `EVENT_STOPPED`.
- **Calling from a callback**: `call` / `call_cancel` / `stop` / `drain_logs` are all safe
  inside an event callback (no cross-thread waiting). Do not block there for long: it blocks
  all event dispatch.

### 4.12 Performance Defaults and Recommendations

- `syncTailCount` defaults to 200: the first screen only syncs the last 200 view messages and
  older history is pulled with `context.view_page` (0 = full sync, which is much slower and
  larger on long sessions)
- Batching is off by default: per-token events cost a fixed amount across the language
  boundary, so enable `delta.set_batch {maxDelayMs: 24}` for high-rate streams
- headless (`callbacks == NULL`) does no event serialization at all; hosts that only need
  results and no UI should use that form
- Resident threads per runtime: client io + server io (plus the finish thread while stopping);
  logs are pumped once per second on the client io instead of a dedicated thread

### 4.13 Client Plugin UI (`agentxx_ffi_client_ui_*`, host-only)

Client plugins are loaded by this library (`clientPlugins: true`) and the host draws the UI
they declare. The TUI calls `ClientPluginManager` in-process and never uses this group;
third-party hosts that draw their own UI do.

**Why this group uses struct inputs**: the fields are fixed (action, tool-row request,
region report, slot activation). Exporting the structs and enums lets binding generators produce typed
signatures: a wrong field name, a wrong enum value or a missing `struct_size` shows up at
compile time or on the first call, while a JSON op only fails at runtime. Same direction as
the named entries in 4.4 (structured inputs, JSON data).

**Outputs stay JSON**: registry entry counts and fields evolve with upstream, so struct
arrays would drift from the library version, and content bodies are JSON anyway. The line is
**structured inputs, JSON data**.

| Function | Inputs | Output | Notes |
|----------|--------|--------|-------|
| `agentxx_ffi_client_ui_snapshot` | – | `{enabled,loaded,kind,animationLevel,capabilities,plugins[],skipped[],entries[],contents[],slots[],commands[],keybinds[]}` | whole registry; content bodies are not included (each `contents[]` entry carries `seq` / `hasContent` / `documentVersion` / `hasAnimation` / `error`) |
| `agentxx_ffi_client_ui_content` | `id` | `{found,id,shortId,slot,title,rev,hasResult,hasContent,documentVersion,hasAnimation,error,json,data}` | latest result of one content (full id or a unique short id); `json` is the evaluated text |
| `agentxx_ffi_client_ui_request` | `id` / `force` | `{accepted}` | ask for one generation; the library dedupes per content, the result arrives as an event (`force` reserved) |
| `agentxx_ffi_client_ui_action` | `AgentxxClientUiAction*` | `{handled,plugin}` | buttons / controls / submit rows; `ROUTE`/`NONE` belong to the host |
| `agentxx_ffi_client_ui_command` | `name` / `args_json` | `{handled}` | `/` commands; a hit is not sent to the model |
| `agentxx_ffi_client_ui_keybind` | `keys` | `{handled}` | normalized key spec, same format as `keybinds[].keys` |
| `agentxx_ffi_client_ui_tool_row` | `AgentxxClientUiToolRowRequest*` | `{matched,pending,isDecor,text}` or `{...,items[]}` | tool row header / body; cached by the library per (call, part) |
| `agentxx_ffi_client_ui_region` | `id` / `width` / `height` / `visible` | – | feeds `agentxx.client.regions` and the timer visibility gate |
| `agentxx_ffi_client_ui_client_state` | `conn_state` / `startup_progress` | – | feeds `agentxx.client.state` (`conn_state` accepts only `connecting` / `ready` / `reconnecting` / `stopped`; empty = `connecting`) |
| `agentxx_ffi_client_ui_activate` | `AgentxxClientUiActivate*` | `{handle,slot,valid,slotVersion,items[]}` (reply) | activate a slot (called once when a mount point is created); delivers this mount point's own full item set (evaluated with its scope), that handle's `slot_changed` afterwards |
| `agentxx_ffi_client_ui_deactivate` | `handle` | `{slot}` (reply) | deactivate (on teardown / destroy); calling it again for the same handle is safe |
| `agentxx_ffi_client_ui_update_scope` | `AgentxxClientUiScopeUpdate*` | `{valid}` (reply) | change the two scope sections (a missing section keeps its previous value) |
| `agentxx_ffi_client_ui_set_selected` | `slot` / `item_id` | `{slot,selected}` (reply) | selected content of an optional-style slot (`item_id` may be a short id, empty = nothing selected) |
| `agentxx_ffi_client_ui_set_route` | `slot` / `route` | `{slot,route}` (reply) | current route of the page-background slot |
| `agentxx_ffi_client_ui_registrations` | `slot` | `{slot,items[]}` (reply) | registration candidates of one slot (listed even before generation) |

The last six are **submit + reply**: they return a `requestId` and the result arrives through
`EVENT_RESULT` (op names `client_ui.*`, same implementation as the 4.4 ops of the same name); an
invalid argument returns an error code directly (it neither writes `out_request_id` nor sends a
reply). The content runtime is only modified on the host's client io thread, so those calls
cannot hand back a result synchronously.

The input structs (the other inputs are string views, as elsewhere):

```c
/* one action dispatch */
typedef struct AgentxxClientUiAction {
    uint32_t                  struct_size;   /* = sizeof */
    AgentxxClientUiActionKind kind;          /* CALL=0 / ROUTE=1 / NONE=2 */
    AgentxxStringView         plugin;        /* empty = derive from owner_id */
    AgentxxStringView         target_id;     /* panel/section/tool-row id; empty = instance default */
    AgentxxStringView         owner_id;      /* full id of the content that triggered it */
    AgentxxStringView         name;          /* capability / __submit / __cancel */
    AgentxxStringView         args_json;
    AgentxxStringView         value_json;    /* control value: objects merge into args_json */
} AgentxxClientUiAction;

/* one tool-row request */
typedef struct AgentxxClientUiToolRowRequest {
    uint32_t                struct_size;
    AgentxxStringView       tool_call_id, tool_name, args_json, result_text;
    uint8_t                 finished, error;
    int32_t                 max_width;       /* 0 = unknown */
    AgentxxClientUiToolPart part;            /* SUMMARY=0 / BODY=1 */
} AgentxxClientUiToolRowRequest;

/* one slot activation */
typedef struct AgentxxClientUiActivate {
    uint32_t          struct_size;  /* = sizeof */
    AgentxxStringView slot;         /* full slot name; a short name is completed from the host's slot catalogue */
    AgentxxStringView ids_json;     /* only these full content ids (JSON string-array text; empty = everything in the slot) */
    AgentxxStringView args_json;    /* scope args (JSON object text; may be empty) */
    AgentxxStringView values_json;  /* scope values (JSON object text; may be empty) */
    int64_t           parent;       /* outer handle when nesting (0 = top level; negative is invalid) */
} AgentxxClientUiActivate;

/* change the two scope sections of one activation (a missing section keeps its previous value) */
typedef struct AgentxxClientUiScopeUpdate {
    uint32_t          struct_size;  /* = sizeof */
    int64_t           handle;       /* handle returned by activate (required, > 0) */
    AgentxxStringView args_json;    /* new args (JSON object text; empty = keep the previous value) */
    AgentxxStringView values_json;  /* new values (JSON object text; empty = keep the previous value) */
} AgentxxClientUiScopeUpdate;
```

**Per-slot content channel** (how a cross-process host uses the content runtime as a content
source):

- call `_activate` when a mount point is created: it delivers this mount point's own full set
  of items (`items[]`) plus a handle of its own; afterwards only that handle's `slot_changed`
  events arrive (carrying `handle`, with the changed items plus removed ids) instead of asking
  the snapshot every time;
- several mount points can be active in one slot at the same time (two `_activate` calls, two
  handles): each one's items are evaluated with its own scope and do not overwrite each other;
  deactivating one handle does not affect the others. After deactivation that handle number
  receives no more events (a late event the client still holds is dropped by the client);
- only activated slots push; several changes within one frame merge into one push.
  `slotVersion` grows per handle (increments on every push, a new handle's activation result
  starts at 1): the client compares "this handle's new version > the version it knows",
  versions of different handles are never compared. After a main program restart versions and
  handle numbers both start over; the client clears its local cache and activates again;
- there is only one generation result: a content is generated with the scope of the handle that
  owns it (the last activated handle whose `ids` is empty or contains it), while the document
  is evaluated with each mount point's own scope. So when two mount points pass different
  `args` / `values`, the generate function sees the owner's scope, but `{"var":"scope:…"}` in
  the document resolves to each mount point's own value. The `json` of `_content` and of
  `snapshot` is the document for the slot's current scope (the last activated handle); for a
  mount point's own copy read its activation result and its `slot_changed` items;
- the `args` and `values` passed to `_activate` / `_update_scope` are not just inputs of the
  generate function: the evaluated `json` sees them too: `{"var":"scope:agentxx.slot.args"}`
  reads the args object, `{"var":"scope:agentxx.<name>"}` reads a `values` entry by its key
  (a nested activation inherits the parent's `values` through the handle chain; the content's
  own fields such as `scope:agentxx.slot` / `scope:agentxx.title` always come from the content);
- `valid: false` on `_activate` means this activation cannot be used (nesting limit / cycle /
  not nestable): the host draws its fallback and `items` is empty;
- an item (the `items[]` of an activation result and of `slot_changed` share one shape; fields
  are only ever added, readers ignore unknown keys):

| Field | Meaning |
|-------|---------|
| `itemId` | full content id `plugin.<plugin id>.<short id>` |
| `id` / `plugin` / `slot` | short id / plugin id / full slot name |
| `title` / `subtitle` | title and one-line description (given at registration; omitted when empty) |
| `order` / `seq` | sort order (smaller `order` first, same `order` by registration order) |
| `rev` | result version: +1 per successful result (not on failure) |
| `documentVersion` | document version: +1 whenever the evaluated document is replaced (never reused; counted per handle, so the same content can have different values in two mount points) |
| `hasResult` / `hasContent` | whether a result exists / whether `json` holds valid content |
| `json` | evaluated UI description text (`{"var": …}` / `$bind` / interpolation already resolved; omitted when there is no content) |
| `data` | data accompanying the same result (only when present) |
| `hasAnimation` | whether the document contains anything that changes over time (the renderer decides per-frame redraw from it) |
| `error` | reason of the most recent failed generation (empty = no failure; on failure `json` is still the last successful one) |

- registration candidates (the `items[]` of `_registrations`, listed even before generation):
  `{itemId, id, plugin, slot, title?, subtitle?, routes?, order, seq, minIntervalMs, inputs[], rev, error?}`

`EVENT_CLIENT_PLUGIN` `kind` values:

| kind | payload | what the host does |
|------|---------|--------------------|
| `plugins_loaded` | `{count, plugins[], skipped[]}` | re-fetch `snapshot` (content registered in the start transaction is complete now) |
| `content_registered` | `{slot,id,title}` | create a panel tab / remember the title |
| `content_updated` | `{slot,id,fullId,rev,documentVersion,hasResult,hasContent,hasAnimation,error}` | re-fetch that content with `_content` and redraw |
| `content_removed` | `{slot,id}` | drop the tab / the cached entry |
| `slot_changed` | `{handle,slot,slotVersion,items[],removed[]}` | pushed only for mount points activated through `_activate`: `handle` is the handle receiving it (the version is its own too); replace the `items` by `itemId`, drop the ids in `removed`, redraw |
| `toast` | `{text,level}` | show a hint (0 info / 1 warning / 2 error) |
| `overlay_open` | `{plugin,kind,title,payload,extraJson}` | open an overlay (`kind`: 0 mermaid / 1 text / 2 diff / 3 custom) |
| `overlay_updated` | `{plugin,payload,rev}` | replace the overlay payload in place (no rebuild; drop the update when `rev` is not newer than what is shown) |
| `overlay_close` | `{plugin}` | close the overlay |
| `tool_render_updated` | `{toolCallId,toolName}` | ask `_tool_row` again |
| `send_message` | `{text}` | deliver a user message on behalf of the plugin |
| `request_cancel` | `{sessionId}` | cancel the current turn (same as Esc) |
| `plugin_data` | `{topic,json}` | client → agent plugin data |

Other rules:

- **Async**: `_request` only means accepted, the result always arrives as an event; do not
  call it every frame (the library dedupes per content)
- **Disabled**: with `clientPlugins: false`, or before the manager exists, these functions
  return `AGENTXX_FFI_OK` with empty results (`enabled:false` / `found:false` /
  `matched:false`), so no capability probing is needed
- **Argument checks** (once plugins are enabled): an empty required `id` / `name` / `keys` /
  `tool_call_id`, an out-of-range enum value or a negative size returns
  `AGENTXX_FFI_ERROR_INVALID` (`action.name` is required only for CALL / ROUTE); a syntax
  error in `args_json` / `value_json` returns `AGENTXX_FFI_ERROR_JSON`, and `args_json` that
  is not a JSON object returns `AGENTXX_FFI_ERROR_INVALID`; a stopped handle returns
  `AGENTXX_FFI_ERROR_STATE`. Host-side mistakes are not silently reported as "the plugin had
  no content"
- **Session switch**: after `session.switch` the host clears its content cache and takes a new
  `snapshot`
- **Regions and visibility**: report `visible:0` when a panel is hidden so timers declared
  with `pause_when_hidden` pause
- **Error visibility**: a failed generation keeps the previous content (no snapshot push); the
  reason is in the item's `error` or in `agentxx_ffi_drain_logs`

## 5. Language Bindings & Examples

| Directory | Description |
|-----------|-------------|
| [`agent/ffi/dart/`](/agent/ffi/dart/) | Dart FFI bindings package: `ffigen.yaml` generates symbol definitions from `ffi_api.h` (`dart run ffigen --config ffigen.yaml`, output `lib/agentxx_ffi_bindings.dart`) |
| [`agent/ffi/dart_wire/`](/agent/ffi/dart_wire/) | Pure-Dart wire client package: full message model + JSON codec + WebSocket connection management (handshake/heartbeat/event stream/host-tool answers); does not depend on FFI or the native library |
| [`agent/example/ffi/dart/`](/agent/example/ffi/dart/) | Dart CLI example (`agentxx_dart_cli`): submit + `Future` reply wrapper / cancel tokens / event-stream rendering / HIL permission interaction / `/model` `/sessions` `/compact` `/batch` commands; includes a mock-LLM smoke check (`example/smoke_check.dart`); see its README |

Dart SDK usage (v4 shape):

```dart
final client = AgentClient();
client.events.listen((e) { /* ReadyEvent / ResultEvent / DeltaEvent / ... */ });
await client.start(configJson: cfg, modelJson: model, syncTailCount: 200);
await client.ready;

await client.sendInput('hello');                       // submit + wait for acceptance
final models = await client.listModels();              // submit + wait for the result
await client.enableDeltaBatch(maxDelayMs: 24);         // local op
final token = AgentxxCancelToken();
final pending = client.call('session.compact', cancel: token);
token.cancel();                                        // → AgentxxCanceledException

await client.stop();                                   // wait for EVENT_STOPPED
await client.dispose();                                // destroy + release callbacks
```

Other languages follow the same pattern: resolve the whitelisted symbols with
dlopen/dlsym (or the platform equivalent), register `AgentxxFFICallbacks`, free each payload
right inside the callback (or copy what is needed), and turn `EVENT_RESULT` back into the
language's Future/Promise by `requestId`. **Waiting synchronously for a native call to return a
result is not possible** — all waiting happens in the host's own event loop.

## 6. Testing

- `agent/test/test_ffi_c_api.cpp` (module `ffi_c_api`, 625 assertions): lifecycle + 17 cases
  covering 20 concurrent calls, cancel with late replies, timeouts, ordering, calling from a
  callback, payload ownership, concurrent handles and headless; a built-in mock LLM server
  drives the full flow
- Benchmark: the `agentxx_benchmark resource_ffi` scene (call throughput / batching comparison
  / first-screen tail window)

---

## 7. Implementation Notes

- **Direct channel**: the run shell `LocalHostRuntime` builds the in-process channel pair
  (zero-serialization concurrent_channel) and hands the connection to the `HostEndpoint` of
  the `AgentHost`; `FfiClientAgentIO` is the client endpoint, fully isomorphic to the
  TUI/CLI transport abstraction
- **Working directory fallback**: `config_json.workDir` expands `~` / `${VAR}` and relative
  paths; when unset it falls back to the process `cwd`. Session-level worktree binding
  (`WorktreeBinding`) and the multi-source fallback of
  `AgentContext::getSessionWorkDir` apply to FFI handles too
- **Plugin sides**: `plugins[].sides` is a list (`["agent"]` / `["client"]` /
  `["agent", "client"]`); leaving it out means undeclared, so both sides are allowed. Only
  the listed sides are mounted; the effective sides are the intersection of what the current
  host supports, what the plugin manifest declares and what this config declares (the agent
  side of an FFI runtime is usually `agent`)
- **Call table**: `CallRegistry` keeps `requestId → (op, deadline)`; timeouts use **one shared
  `steady_timer`** plus an index sorted by deadline (not one timer per call), and `settle`
  uses a CAS so exactly one reply is produced (whoever arrives first wins)
- **Reply delivery**: already on the client io thread (server reply / timeout / teardown) it is
  emitted inline; other threads (`call_cancel`, local ops) `asio::post` it — this is why
  "cancel/teardown replies precede `EVENT_STOPPED`" needs no extra synchronization
- **`input.send` uses its FFI requestId as the wire `requestId`**, so the server's `reply`
  (`data` carries `status` / `delivery` / `itemId` / `reason` / `detail`) is matched directly
  and no second map is needed
- **HIL input descriptor**: `EVENT_INTERRUPT_REQUEST.argJson` is a serialized `InterruptHandleArg`
  (`{name,arg,resultId,ui}`); `ui` is the mandatory interrupt UI descriptor (schema in
  `agentxx/ui_desc/interrupt_ui.h`), rendering guide in 4.7
- **Cross-CRT heap**: every `AgentxxString` out-parameter and every event payload comes from
  `agentxx_ffi_malloc` and is released with `agentxx_ffi_string_free`;
  `agentxx_ffi_strdup_n` is the single copy helper (an empty view, `NULL` or `size == 0`,
  yields an empty output without allocating)
- **Export source files**: `ffi_api.cpp` holds memory / version / lifecycle / call and the
  local synchronous queries; `ffi_client_ui_api.cpp` holds the 15 `agentxx_ffi_client_ui_*`
  exports. Both share the inline helpers in `ffi_api_internal.h` (clearing `out` with
  `clearOut` / `beginOutCall`, `checkHandle`, `beginRequestCall`, and turning error codes
  into `log` with `ffiFail` / `ffiFinish`). The common preamble of each export is written
  once; the validation order (handle, state, arguments) stays the same in every function
