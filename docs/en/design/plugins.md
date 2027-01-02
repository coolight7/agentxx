# Plugin System Development Guide

> Translation base: docs/zh-cn/design/plugins.md (2026-12-01).
> The Chinese page is authoritative; sections 16-24 were added later and are being synchronized.


> Related: [design](index.md) (Core Architecture) · [ffi.md](ffi.md) (FFI) · Source: [agent/plugins/](/agent/plugins/) · C ABI Contracts: [plugin_api.h](/agent/lib/include/agentxx/plugin/api/plugin_api.h) / [client_plugin_api.h](/agent/lib/include/agentxx/plugin/api/client_plugin_api.h) / SDK: [plugin_kit.h](/agent/lib/include/agentxx/plugin/api/plugin_kit.h)
>
> Translation status: the Chinese guide (`docs/zh-cn/design/plugins.md`) is the reference;
> it has 22 sections, including the instance lifecycle / async contract (§15), the version and
> baseline rules (§17), multi-agent mounts (§18), the session runtime (§19), broadcasts (§20),
> the naming contract (§21) and the network capability (§22) that this page only summarises.
> Check the Chinese page when a section here looks out of date.

---

## 1. Overview

The Agentxx plugin system is built on a **pure C ABI + COM-style interface table query** architecture:

- **Pure C Boundary**: Only pure C primitive types, function pointers, opaque handles, and `PluginxxStringView` (data + size borrowed read-only view, NUL-termination not required) cross boundaries. Direct transfer of `std::string`, `std::vector`, `std::function`, or C++ exceptions is strictly forbidden.
- **Cross-Compiler / Cross-STL / Cross-Language Compatibility**: Host and plugins can be compiled independently using different compilers, different standard C++ libraries (libstdc++, libc++, MSVC STL), or entirely different programming languages, guaranteeing stable runtime binary compatibility.
- **Memory Ownership**: All cross-boundary heap allocations are strictly managed via `host->alloc/free` (the core vtable memory pair). The receiver is responsible for releasing memory using `host->free`. String cloning uses the header-inlined helper `pluginxx_strdup(host, ...)`.
- **Native Coroutine Asynchrony**: Using `Task<T>` from `plugin_kit.h`, plugin coroutines execute directly within the host's IO thread. Coroutines yield cooperatively on suspension and wake up via IO thread callbacks. Host and plugin coroutines interleave cooperatively without thread locks, polling, or private event loops.
- **Single-Threaded Session State**: Mutable host session state is accessed serially only on the primary IO thread. Plugin registration and state queries are automatically posted back to the IO thread by the host when necessary, completely transparent to the plugin.

---

## 2. Core Architecture & Compatibility Standards

```
Host (libagentxx / agentxx)
  Core vtable (Frozen) ── alloc / free / query_interface (IID → interface table)
                          │
         ┌────────────────┼────────────────┬─────────────────┐
         │ tools          │ hooks          │ events          │ scheduler   ...20 agent + 17 client tables
         │ register/      │ 7 hook points  │ publish/        │ sleep/      capabilities/
         │ call_tool      │                │ subscribe       │ offload     session/plugins/
         └────────────────┘                └─────────────────┘             config/model/cancel/...
Plugin Shared Library (Any compiler) ── PLUGINXX_EXPORT ── PluginBase context ── SDK registry
```

- **Frozen Core vtable**: Contains only `alloc`, `free`, and `query_interface`. Will never be modified. All host capabilities are retrieved by querying dedicated interface tables via stable `IID` string identifiers (`AGENTXX_PLUGIN_QUERY_INTERFACE` macro).
- **Strict ABI Specification**:
  - 8-byte struct alignment: Headers uniformly wrap definitions in `#pragma pack(push, 8)` / `#pragma pack(pop)`.
  - Fixed-width primitive types: Naked `int`, `long`, and `size_t` are forbidden across boundaries; `int32_t`, `int64_t`, `uint64_t`, etc., are strictly required.
  - Explicit calling conventions: Exported symbols and function pointers crossing boundaries must carry the `PLUGINXX_CALL` macro (`__stdcall` on Windows, empty on x64 Unix).
  - Passing structs by pointer: Passing aggregate structs by value is prohibited. Input parameters must be passed by pointer (`const Struct*`); struct return values are converted into pointer out-parameters (`Struct* out`), with the function returning an `int32_t` status code (0 for success).
  - Streamlined core vtable: Removed the previous `strdup` slot in favor of a header-inlined `pluginxx_strdup` based on `alloc`.
  - C++ helper convenience layer: `PluginxxStringView` and `PluginxxString` provide implicit `operator const T*()` address conversions and `.empty()` helpers, along with value-passing compatibility overloads and `pluginxx_string_free` overloads.
- **Independent Interface Table Evolution**: The first field of each table is an `int32_t version` indicating its independent version number. Function pointers within tables may be `NULL` (indicating the host has not implemented that specific sub-capability; check before calling).
- **Version Check**: Global `PLUGINXX_API_VERSION` and `AGENTXX_CLIENT_PLUGIN_API_VERSION` are reset to 1. Host requires plugin api_version >= host version upon load; lower versions are rejected. New features introduce new interface tables or append fields with incremented table versions, leaving the global version untouched.
- **Threading Rules**: `query_interface` and `alloc` can be called from any thread. Registration and IO-constrained operations (session, config, prompt) are dispatched internally by the host with synchronous waiting. The two-piece `start/cancel` operations are driven by the host on the IO thread (< ~1ms). `PluginxxOperatorNotify.done` may be called from any thread. Host completion callbacks dispatched to the plugin (`AgentxxOpCb`, sleep/offload done) are guaranteed to be queued on the IO thread via `post`.

---

## 3. Three Hard Rules for Multi-Instance Safety

A single plugin shared library may be loaded simultaneously by multiple independent Agent hosts within a single process, creating multiple concurrent instances (e.g. multiple FFI handles, AgentHost subagents):

1. **No Mutable Global / Function-Static State**: All mutable state must be encapsulated within a heap context object allocated per instance (`*plugin_ctx`, typically inheriting from `kit::PluginBase`).
2. **State Recovered via Context Closures**: All tools, hooks, and event callbacks must recover their instance context via `spec.user_data`.
3. **Cache Interface Tables in Instance Context**: Results of `AgentInterfaces` queries must be stored as instance members, preventing interference across instances. Adapters for offload thread pool asynchronous interfaces (`plugin_kit.h`) must be embedded within the caller's instance context and destroyed alongside the instance.

---

## 4. Exported Symbol Visibility

Plugin shared libraries hide all symbols by default, exporting only the entry-point symbols looked up by name by the host. Entry functions must be declared with `PLUGINXX_EXPORT` (inside `extern "C"`):

```c
#include "agentxx/plugin/api/plugin_api.h"
extern "C" PLUGINXX_EXPORT const PluginxxInfo* agentxx_agent_plugin_get_info(void);
extern "C" PLUGINXX_EXPORT int32_t agentxx_agent_plugin_create(const PluginxxHost* host, void** plugin_ctx);
extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_destroy(void* plugin_ctx);
```

- **Entry Symbol Sets**:
  - Agent side: `agentxx_agent_plugin_get_info` / `agentxx_agent_plugin_create` / `agentxx_agent_plugin_destroy`
  - Client side (Dual-sided or UI-only): `agentxx_client_plugin_get_info` / `agentxx_client_plugin_create` / `agentxx_client_plugin_destroy`
- **Automated Build Configuration**: `plugins/CMakeLists.txt` configures ELF `-fvisibility=hidden` + version script whitelists (wildcarding `agentxx_agent_plugin_*` / `agentxx_client_plugin_*`, allowing single-sided plugins to link under Android lld), macOS `-exported_symbols_list`, and MSVC `dllexport`. Third-party static library symbols are hidden automatically.

---

## 5. Tool Function Reuse (`cxx_utilxx_base` / `cxx_utilxx`)

Built-in plugins can reuse all core utility functions (string manipulation, encoding detection, UTF-8 conversion, path normalization, Base64, logging, JSON, plus HTTP/regex/diff) via two standalone static libraries. They live under `agent/third_party/` as project-maintained independent CMake projects (siblings of fmt/simdjson); the superbuild builds and installs them first, then `libagentxx` and each plugin pull the **static variants** via `find_package`:

```cmake
# base utilities (no heavy deps): log/json/string/container/env/system probe/
# cancel token/async offload
find_package(cxx_utilxx_base REQUIRED)
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_base_static)

# heavy utilities (depend on the base): HTTP/WS/regex/router/diff/crypto
find_package(cxx_utilxx REQUIRED)
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_static)
```

> Database utilities are **not** part of these libraries: the SQLite wrapper (`SqliteDb`) and
> the global settings store (`SettingsDb`) live in host-only code (`agentxx/util/sqlite.h` /
> `settings_db.h`, tied to the host data-directory convention and `AgentConfigStatic`); the
> utility libraries (including `cxx_utilxx`) do not link SQLite. A plugin needing a database
> links one itself or requests persistence through a host capability table.

```cpp
#include "utilxx_base/string_util.h"
auto b64 = utilxx_base::base64Encode(data);
#include "utilxx_base/json.h"
#include "utilxx_base/json_view.h"
// Business/plugin code uniformly uses utilxx_base::Json/JsonView (simdjson-backed); hot read-only paths route via JsonView::parse first, then to_json() on hit
```

- Library/namespace mapping: `cxx_utilxx_base` → `utilxx_base` (plus the cross-library contract `utilxx::CancelToken` and `utilxx::offloadAsync*` in `utilxx/cancel.h` / `utilxx/async_offload.h`); `cxx_utilxx` → `utilxx` (http/ws/regex/router/diff/crypto).
- Both build a shared and a static variant with libagentxx-style naming (Release: `libcxx_utilxx.so` / `libcxx_utilxx_static.a`; Debug appends `d`).
- Both `libagentxx` and individual plugins statically link their own copy; symbols are hidden via export visibility control without conflict. Dependencies are transitively propagated as `PUBLIC` (fmt, simdjson, uchardet, iconv + OpenSSL, html2md, Boost headers).
- **Conditional dependencies are declared by name only; each consumer locates them on its own machine (dependency libraries first, then the libraries themselves)**: the exported interfaces contain `PkgConfig::uring` (io_uring — used by `cxx_utilxx_base`'s asio async-file-IO probe) and `PkgConfig::hyperscan` plus the bare name `hs_runtime` (HyperScan — used by `cxx_utilxx`'s regex), never a library file path. Static archives do not carry dependency binaries, so whoever links must resolve them: consumers must run `pkg_check_modules` **before** `find_package` for the util libraries / `agentxx_static`, because the exported targets verify that targets referenced by their `INTERFACE` already exist. lib/client/test/benchmark key off the top-level `AGENTXX_LINUX_IO_URING_SUPPORTED` / `AGENTXX_ENABLE_HYPERSCAN` switches (same source as the util libraries' own build switches); one lookup in the plugins directory covers every plugin target (so plugins need no per-plugin configuration), while the two util libraries themselves key off the neutral `XX_LINUX_IO_URING_SUPPORTED` (the superbuild forwards the top-level value through it). A missing lookup fails loudly at configure time, or at `dlopen` time with `undefined symbol: io_uring_queue_init`.
- **Standalone-release constraint**: the three libraries are published as standalone projects and contain no host-specific names — build variables all use the neutral `XX_*` prefix (`XX_INSTALL_DIR` / `XX_EXEC_INSTALL_PREFIX` / `XX_LINUX_IO_URING_SUPPORTED`, plus the `XX_IS_*_D` platform/toolchain macros) and fall back to defaults when not supplied; the host superbuild forwards its values through those `XX_*` variables (see the common argument list in `agent/CMakeLists.txt`), so `AGENTXX_*` names appear only in the host's own build directories.
- Intended as a convenience library for built-in plugins (built within the same superbuild with full dependencies). Third-party plugins only need the pure C header `plugin_api.h` / SDK `plugin_kit.h` without linking against host libraries.
- Unreferenced modules are automatically pruned based on object file extraction (9 built-in plugins have `DT_NEEDED` pointing only to system libraries).
- Split background and migration record: `resource/history/split-util-plugin-core/plan.md`.

### 5.1 Plugin Framework Kernel (`cxx_pluginxx`)

The plugin framework itself is split into a third standalone project, `agent/third_party/cxx_pluginxx` (namespace `pluginxx`, depends on `cxx_utilxx_base` + fmt + yaml-cpp, Boost headers only; **no** neograph / OpenSSL / SQLite / agentxx headers). Directory layout:

| Path | Contents |
|---|---|
| `pluginxx/api/` | Pure C ABI base (`abi.h`: export macros / calling convention / alignment / `StringView` / `String` / info / unified operation primitives / host vtable / entry symbol names) and the 10 generic interface tables (`tables.h`) |
| `pluginxx/kit/` | Plugin-side C++ SDK (header-only): cross-boundary string helpers, generic table aggregate `PluginInterfaceCore`, `Task<T>` anchored coroutines and anchored primitives (`sleep`/`yield`/`offload`/`invoke_cap`), `CancelRegistry`/`OpCtl`/`ArgReader`, background `spawn`, instance context base `PluginBaseT<InterfacesT>`, export macros, plus `guard.h` (C ABI exception guard) |
| `pluginxx/runtime/` | Host-side runtime: instance state machine / execution lease / delivery channel (`runtime.h`), coroutine driver tickets (`driver.h`), instance base + host control block (`instance_base.h`), manager base + vtable entry context (`manager_base.h`), unified operation driver (`op_driver.h`) |
| `pluginxx/host/` | Generic host facilities: `loader.h` (dlopen/LoadLibrary), `manifest.h` (plugin.yaml / name inference / topological sort), `abi_util.h`, `capability_registry.h`, `event_bus.h`, `domain_hooks.h`, `host_core.h` (`PluginHostCore<InstanceT>`: generic table state and method implementations), `tables_impl.h` (C ABI entries + `queryGenericPluginInterface<I,M>`), `lifecycle.h` (`PluginHostLifecycle<InstanceT>`: the shared lifecycle implementation) |

- **Generic tables' layouts and implementations live in the kernel** (log/json/config/plugins/events/scheduler/coroutine_runtime/tasks/cancel/capabilities); their **IIDs are defined by the host** (`agentxx/plugin/api/agentxx_table_ids.h` for the 9 generic tables, `agentxx_shared_table_ids.h` for the shared net / kind / ui_content tables) and handed to `queryGenericPluginInterface<InstanceT, ManagerT, TableIds>` through the host's `TableIds` type (`agentxx/plugin/plugin_table_ids.h`): a host only implements `pluginxx::DomainHooks` (event back end, worker pool, config/language/session work dir/cancel state/plugin listing) and routes `query_interface` through `queryGenericPluginInterface` before dispatching its own domain tables.
- **The lifecycle implementation lives in the kernel** (`host/lifecycle.h`): library loading and entry-symbol validation, `create`/`start` transactions, enable/disable cascades, `stop` completion, inflight drain waiting, `destroy` + dlclose, failure rollback and close timeout retry all have exactly one implementation. A host supplies a few seams:
  - pure virtual: `selfRef()` (manager self reference; the kernel cannot inherit `enable_shared_from_this` itself without creating an ambiguous multi-base lookup with the host manager), `createInstance(name)`, `hostVtable()`;
  - optional overrides: `detachDomainRegistrations`, `clearDomainRegistrations`, `detachDomainOwnedResources`, `applyDeclaredResources`, `releaseInstanceResources`, `onInstanceEnabledChanged`, `onInstanceLoaded`/`onInstanceUnloaded`, `cascadeUnloadEnabledOnly`, `logTag`.
  - Both agentxx managers derive from it (`PluginManager` and `ClientPluginManager`). The client keeps its own *loading* path (dlopen offloaded to an internal thread pool, interface negotiation, dual agent/client entry probing) but shares unload/start-stop/cascade/close-wait with the agent side.
  - `destroyPlugin()` (destroy entry lookup + call + host control block retirement) lives on `pluginxx::PluginInstanceBase`; both instance classes only provide their own `pluginDestroySymbol()`.
- **SDK layering**: the generic part lives in the kernel; the host business helpers are split by side into three headers under `agentxx/plugin/api/`: `plugin_kit.h` (shared: kernel name re-exports, blocking work `offloadAsync`, broadcast / net helpers, lifecycle entry helpers, `agentxx::ui` alias), `agent_plugin_kit.h` (tool registration / schema builder / graph nodes / path permission queries and asks / runtime / async work / `PluginBase`) and `client_plugin_kit.h` (client tables / UI components / `ClientPluginBase`). Dual-side plugins include both side headers.
- Cross-boundary C names / struct names are frozen; table IIDs are defined by the host as dotted strings (`agentxx.<name>`, `agentxx.agent.<name>`, `agentxx.client.<name>`).

---

## 6. C++ Plugin Development Workflow (SDK `agent_plugin_kit.h` / `client_plugin_kit.h`)

We recommend the official header-only SDK under `agentxx/plugin/api/`: agent-side plugins include `agent_plugin_kit.h`, client-side ones include `client_plugin_kit.h`, and dual-side plugins include both (both already pull in the shared `plugin_kit.h`).
The modern framework provides declarative export macros, a fluent schema builder, tolerant argument parsing, and centralized cancellation management:

```cpp
#include "agentxx/plugin/api/agent_plugin_kit.h"

using namespace agentxx::plugin;

struct MyPluginCtx : public PluginBase {};

// Declarative export macro (encapsulates entry symbols, C ABI boundary guards, and context lifecycle)
AGENTXX_AGENT_PLUGIN_EXPORT(
    MyPluginCtx,
    "my_plugin",
    "1.0.0",
    "My awesome plugin description",
    [](MyPluginCtx& ctx) -> int32_t {
        // 1. ToolSchemaBuilder: fluent JSON schema declaration (auto-merged with host toolPrompt)
        auto mySchema = ctx.schema("my_sync_tool")
                            .string("path", "Target file path", /*required=*/true)
                            .integer("timeout", "Timeout in seconds", false, 60)
                            .boolean("full_output", "Return all output", false, true)
                            .build();

        // 2. Blocking tool (automatically offloaded to host blockingPool, non-blocking to IO thread)
        // Injected callback: (ctx, args_json, tid, workDir, cancel_flag)
        tool(
            ctx,
            "my_sync_tool",
            "Perform heavy work in worker thread",
            mySchema,
            [](MyPluginCtx&     c,
               std::string_view args_json,
               std::string_view tid,
               std::string_view workDir,
               volatile int32_t* cancel_flag) -> std::string {
                // ArgReader: typed read (a value it cannot convert is an argument error, never a guess)
                ArgReader args(args_json);
                auto path = args.require<std::string>("path");
                if (!args.ok()) {
                    return args.errorMessage();
                }

                // Check cancellation via CancelRegistry or flag
                if ((cancel_flag && *cancel_flag != 0) || c.sessionCancelled(tid)) {
                    return "cancelled";
                }

                return R"({"status":"done"})";
            }
        );

        // 3. Fast synchronous inline tool (<~1ms, executed directly on IO thread)
        tool(ctx, ref, "my_short_tool", "Fast tool depict", R"({"type":"object","properties":{}})",
            [](MyPluginCtx& c, std::string_view args_json, std::string_view tid) -> std::string {
                return R"({"result":42})";
            }
        );

        // 4. Task coroutine tool (supports co_await sleep / yield / call_tool / offload)
        tool(ctx, "my_async_tool", "Async coroutine tool", R"({"type":"object","properties":{}})",
            [](MyPluginCtx& c, std::string_view args_json, OpCtl ctl) -> Task<std::string> {
                co_await sleep(c, 100);
                ctl.throw_if_canceled();
                // Cross-plugin call: co_await call_tool(c, ref, "other_tool", "{}", ctl.scopeKey);
                co_return R"({"status":"ok"})";
            }
        );

        // 4b. Controlled-polling tool: the body is an asio coroutine awaiting kernel readiness
        //     on the plugin's local reactor (socket / subprocess pipe / file / local timer).
        //     Registration declares "this tool needs controlled polling"; the bridge then keeps
        //     requesting tickets while the operation is in flight (immediate on progress, 10ms
        //     backoff when idle, zero overhead when idle) and never occupies a host worker
        //     thread. See §15.5.
        tool(
            ctx,
            "my_awaitable_tool",
            "Async IO tool driven by controlled polling",
            R"({"type":"object","properties":{"url":{"type":"string"}}})",
            [](MyPluginCtx&     c,
               std::string_view args_json,
               std::string_view tid,
               std::string_view workDir,
               const PluginxxCancelToken* cancel) -> asio::awaitable<std::string> {
                ArgReader args(args_json);
                std::string workDirStr(workDir);
                if (pluginxx_cancel_is_requested(cancel)) {
                    throw pluginxx::CanceledException("canceled");
                }
                // await the existing asio coroutine implementation directly (no local
                // io_context + run() dance)
                co_return co_await doHttpGetAsync(args.raw(), workDirStr);
            }
        );

        // 5. Host-managed background task
        spawn(ctx, [](MyPluginCtx& c, OpCtl ctl) -> Task<void> {
            while (!ctl.canceled()) {
                co_await sleep(c, 5000);
                if (ctl.canceled()) break;
                // Periodic event publishing
            }
        });

        // 6. Hooks (7 hook points)
        hook(ctx, AGENTXX_PLUGIN_HOOK_MODEL_START, [](MyPluginCtx& c, std::string_view in) {
            // ...
        });

        // 7. Capabilities (generic cross-plugin RPC)
        capability(ctx, "my.cap", [](MyPluginCtx& c, const PluginxxHost* caller,
                                     std::string_view method, std::string_view args) {
            return "{}";
        });

        return 0;
    }
);
```

### SDK Core Infrastructure Highlights

1. **Export Macros (`AGENTXX_AGENT_PLUGIN_EXPORT` / `AGENTXX_CLIENT_PLUGIN_EXPORT`)**:
   - Automatically defines exported C entry points (`agentxx_agent_plugin_get_info`, `create`, `destroy`).
   - Wraps all entry calls in `guardCall` exception guards, intercepting C++ exceptions from crossing C ABI boundaries.
   - Manages heap-allocated instance context (`PluginBase`) lifecycle cleanly.
2. **Fluent Schema Builder (`ToolSchemaBuilder`)**:
   - Obtainable via `ctx.schema("tool_name")`, supporting `.string()`, `.integer()`, `.number()`, `.boolean()`, `.array()`, `.stringArray()`, `.enumString()`, and `.build()`.
   - Merges localized descriptions from host `toolPrompt` automatically.
3. **Typed Parameter Reader (`ArgReader`)**:
   - Read-only: returns the type the caller asks for, and "cannot read" simply means a missing/wrong argument — no guessing, no partial values. A string to number conversion needs the **whole** string to be numeric (`" 42 "` → 42, `"100 lines"`/`"0x10"` cannot be read) and the integer must fit the target type; a floating-point JSON value read as an integer is rounded to the nearest integer (ceil when it is within 1e-6 of the next integer, otherwise floor: `3.7` → 3, `4.999999999` → 5, `-3.7` → -4); string to boolean ignores case and accepts `true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` as true and `false`/`no`/`n`/`off`/`disable`/`disabled`/`0` as false (other text cannot be read instead of silently becoming false).
   - Provides `require<T>()`, `get<T>()`, `ok()`, and `errorMessage()`; a failed read is reported as an argument error, never thrown across the SDK boundary.
   - Fixing the argument names and shapes is not its job: before a tool runs, the host already corrects the argument names according to the tool JSON Schema (case and underscores are ignored, so `delayms`/`delay_ms` become the declared `delayMs`) and coerces their types (`agentxx::util::autoFixToolArgsTypes`), so a plugin reads exactly the names and types the tool is declared with.
4. **Event-Driven Cancellation Registry (`CancelRegistry`)**:
   - Centralized, instance-isolated cancellation manager (`ctx.cancelRegistry`).
   - Automatically clears per-session cancellation flags when `plugin.agentxx.round_start` fires.
   - Supports `registerCallback(sessionKey, cb)` returning an RAII `ScopedRegistration` guard with reentrant mutex and lifetime safety protection to eliminate dangling references during concurrent teardowns.
   - Ideal for sub-processes or long-running blocking operations (`agentxx_execute_command`) to immediately kill process trees and close IO pipes on cancellation.

**Unified Asynchronous Operation Model (Two-piece start/cancel)**: Tools, hooks, and capabilities all adhere to the `start` (non-blocking invocation on IO thread) + `cancel` (cooperative cancellation) lifecycle. Completion is reported exactly once via `AgentxxOpNotify.done(status, payload)`. `Task` coroutine frames are destroyed before invoking `done`, supporting `offload` blocking-pool delegation and `call_tool` / `invoke_cap` cross-plugin invocations.

**Shared Convenience Helpers (the small things every plugin used to hand-write)**:
- `pluginLog(ctx, level, msg)` / `pluginLog(host, logIf, level, msg)`: instance logging
  (silent when the context is null; the 4-arg form serves plugins that only hold host + log iface)
- `pluginStrdup(host, s)`: copy a C string via host `alloc` (for C ABI `char*` out-parameters)
- `ctxGuardLogger(ctx)`: log closure used by `guardCall`/`guardCallVoid` C ABI guards
- `jsonEscape(host, jsonInterface, text)`: text to JSON string literal (host `json_escape` when
  available, local escaping as fallback) for hand-assembled JSON text
- Import inside the plugin namespace with `using agentxx::plugin::xxx;` (all built-in plugins do)

**Host-Managed Background Task Spawning (`spawn`)**: Background cooperative tasks started via `spawn` (e.g. periodic collection `while(!ctl.canceled()) { offload; sleep; }`, where `ctl` is the `OpCtl`) are registered to the host `agentxx.agent.tasks` interface table since API v1, managed isomorphically with tool/capability ops:

- **Registration**: `spawn()` automatically calls `register_task` (on the IO thread) → Host records the handle into the instance's `outstandingOps` (shared with tool ops) and holds an `inflight` reference.
- **Execution**: The coroutine suspends via `sleep`/`offload` through the host; transparent to the host.
- **Unload Coordination**: When the plugin unloads, the host's `detachAll` cancels all registered tasks (invoking the plugin's `cancel_fn`, setting `cancelFlag` and waking sleeping/offloaded tasks) → Coroutine exits `while(!ctl.canceled())` loop → `finishIfDone` (after coroutine frame destruction, reports completion exactly once via `notify.done`) → Host decrements `inflight` (`guard.reset`) and releases handle → `waitInflightZero` cleanly awaits zero active operations → `dlclose` occurs safely without dangling frames or UAF.
- **No fallback**: `spawn` fails directly when the host lacks the `agentxx.agent.tasks` table or registration is refused (there is no unmanaged-coroutine degradation path).
- **Threading Rules**: `cancel_fn` is invoked by the host on the IO thread (cooperative); `notify.done` may be reported from any plugin thread (host handles atomic CAS in `OpCore::onDone` and posts back to IO); `kit` coroutine completion is guaranteed on the IO thread.

---

## 7. Plugin Classification & Compilation Modes

1. **By Served Side (`sides` in the manifest)**:

   A plugin lists the sides it serves in `plugin.yaml`'s `sides` list: `[agent]`, `[client]`
   or `[agent, client]` (a dual-sided plugin). Only `agent` and `client` are accepted
   (case-insensitive); there is no `both`. A scalar (e.g. `sides: agent`) or an unknown
   value logs a warning and is ignored. Without `sides` (or when nothing is recognized)
   nothing is declared and the loader falls back to the entry symbols the library exports.

   | Type | `sides` | Entry symbols | Loaded on |
   |---|---|---|---|
   | Agent plugin | `[agent]` | `agentxx_agent_plugin_*` | agent side only; extends the session flow (tools / broadcasts / events / capabilities / resources) |
   | Client plugin | `[client]` | `agentxx_client_plugin_*` | client side only; extends the TUI/CLI interface (status items, panels, Info sections and tool rows are slot content; plus commands and tool decors) |
   | Dual-sided plugin | `[agent, client]` | both sets | one instance per side; in a single process (tui local mode) these are two independent instances |

   - **Loading rule (effective sides = the intersection of three sets)**: whether a plugin
     is mounted on a side is decided by the intersection of what the current host supports
     (an agent host serves the agent side, a client host the client side), what the manifest's
     `sides` declares (the exported entry symbols when the manifest does not say), and what
     the config declares. The config `plugin.list[].sides` (same meaning as `plugins[].sides`
     in the FFI `config_json`) is a list too: `[agent]` / `[client]` / `[agent, client]` mounts
     only the listed sides; leaving it out means undeclared, i.e. both sides are allowed
     (mount on every side). A scalar or an unknown value logs a warning and is ignored. When
     the config or the manifest does not include this side, this side skips the plugin without
     opening the library.
   - **Dual-sided plugins**: one shared library carries two entry sets, each side owns its own
     context and does its own registration — the agent side registers tools,
     prompts, points, subscriptions and capabilities in the agent entry (`start` / `mount`),
     the client side registers UI content, commands, decors, actions, timers and keybinds in the
     client entry (`create`). The two registrations belong to two independent instances that
     share the plugin name; cross-side traffic goes through broadcast channels and Wire
     (`PluginData` agent→client / `PluginDataUp` client→agent, see §20).
   - **Capabilities registered on both sides**: a capability is a local RPC of "capability name
     + JSON payload", so the ones that do not depend on a side are registered on both (media
     handling (the 8 ffmpeg / ffprobe / analysis entries of `agentxx_mediaxx`), OCR
     (`agentxx_paddle_ocr.ocr`), system load (`agentxx.agent.system_usage` on the agent side /
     `agentxx.client.system_usage` on the client side), the example (`example.demo`)): both
     entries of the plugin register an implementation row (client uses the same capability table
     through `ClientInterfaces::capabilities`), and when the client host loads the plugin the row
     lands in the client host's capability table (process-wide scope). **Official capability ids
     carry a per-side prefix** (`agentxx.agent.*` / `agentxx.client.*`): the same system load
     capability has one name on each side, and both managers call `setOfficialPrefix` with their
     own prefix at construction. Tools, prompts and feature points stay agent-only.
     Official ids are declared first by each host (`declareAppCapabilities`).
   - **Declaration vs. entry symbols**: when the manifest declares a side but the library does
     not export that side's entry symbols, loading on that side is refused with the reason; when
     a plugin loads on one side while the manifest also declares the other side without the
     matching entry in the library, a warning is logged (the library wins).
   - **Script plugins** (`kind: js`) declare their sides the same way; the script reads
     `agentxx.side` at run time to see which side it is on (see §12).

2. **By Compilation & Distribution**:
   - **Standalone Shared Library (Default)**: Compiled as a separate dynamic shared library, dynamically loaded via the `plugins` array in `agentxx-config.yaml` based on `path` (supports directories containing `plugin.yaml` manifests).
   - **Monolithic Built-in Compilation**: Plugins specified in `AGENTXX_PLUGIN_BUILTIN_LIST` are compiled directly into `libagentxx`, providing zero-overhead in-process calls without external `.so`/`.dll` files. Configuration in `plugins` remains supported, with `path` specified as `builtin://<name>` or `name: <name>` (external path not required), and `config` specifying plugin configuration directory or file paths.

---

## 8. Agent-Side Interface Tables

There are 20 agent-side tables: 11 **business tables** (`agentxx.agent.*`, implemented by the
host) plus 9 **generic tables** (layout, version and baseline in the plugin framework's
`pluginxx/api/tables.h`, implementation through its generic-table dispatch; the IIDs are
defined by the host in `agentxx/plugin/api/agentxx_table_ids.h` as dotted strings: `agentxx.log`,
`agentxx.broadcasts`, ...). Table IIDs are literal strings everywhere and no longer built from
`PLUGINXX_APP_NAME`. One more table, `agentxx.net` (network, provided on both sides), is not
counted in those 20.

### 8.1 Business tables (`agentxx.agent.*`, 11)

| IID | Version | Capability |
|---|---|---|
| `agentxx.agent.tools` | 3 | `register_tool/unregister_tool`, `call_tool_async` (cross-plugin invocation; completion guaranteed posted to the IO thread; cancel goes through `agentxx.cancel.op_cancel`). v3: success is expressed by the final result status, the text carries no `[Error]` prefix. |
| `agentxx.agent.permission` | 5 | `check_paths` (batched three-state path check, never asks/interrupts; follows the session effective access policy and the root-shared permission group) + `ask_paths` (v4, appended at the table tail: unapproved paths are merged into one permission ask whose answer covers the whole batch). Tools check permissions themselves at run time; the host does not pre-check. v5 removes `register_tool_permission` / `unregister_tool_permission` and `AgentxxPluginToolPermissionSpec`, resetting the baseline and minimum version (plugins built before v5 must be rebuilt); v4 added `ask_paths`; see §8.2 of the Chinese doc. |
| `agentxx.agent.session` | 3 | `get_share_store/add_share_store` (async since v4; v6 removed the `scope` parameter, so they read and write the session's own store by `session_id` + `ns`, see §8.1.3 of the Chinese doc) + `get_session_work_dir(agent, session_id)` (effective session workdir: worktree binding wins, empty session id returns the default) + `is_canceled(agent, thread_id)` (advisory; the authoritative notification is still the cancel callback; the last two moved here from the framework tables in v3). v5 added session message access: `emit_message_tip` was removed (write a `tip` view message instead) and ten members were appended — `get/count/set/append/update` for view messages and for the LLM context (the old `agentxx_agent_context` table was merged in and deleted). v7 appended `get_session_temp_dir(agent, session_id)` (the session temp directory `{system temp}/agentxx/{session id}/`; the path is built, never created) and set the baseline to that member's offset, so older plugins keep loading. v8 appended seven session control members — `list_sessions` / `focus_session` / `unfocus_session` / `submit_input` / `cancel_session` / `query_session` / `run_agent_session` (session list with kind filter and paging, focus tracking, input delivery, cancel one turn, state query, create or continue an agent session); `MIN_VERSION` and the baseline stay unchanged and readers must gate them with `interfaceHas` (see §8.1.1 of the Chinese doc). The store belongs to the session, so removing the parameter changed the signature and the table got a reset version/struct size; the legacy underscore IIDs (`agentxx_agent_session3` / `agentxx_agent_session2`) are no longer provided and plugins using the shared store must be rebuilt. |
| `agentxx.agent.model` | 2 | `get_config(agent)` (the agent's main model and related config JSON). |
| `agentxx.agent.prompt` | 3 | `get_prompt/set_prompt` (host prompt read/write) + `get_tool_prompt(tool_name)` (per-tool prompt config JSON `{depict, args}`, host-level; moved here from the framework table in v3). |
| `agentxx.agent.resources` | 2 | `register_skill_dir/memory_file/mcp_server` (initialization phase only) + `get_own_resources` (immutable after freeze). |
| `agentxx.agent.graph` | 2 | Execution graph extensibility: `register_node_type/unregister_node_type` (custom node types injected into the per-agent `GraphRegistry`) + `get_graph_json/get_graph_name/set_graph_json` (inspect/modify the host execution graph, default name `agentxx.default`; applied during plugin load, consumed before the host builds the engine). **The graph state carries no conversation context**: `state_json` has no `messages` channel, only control channels and the read-only shadow channel `xx_messagesMeta`; use `agentxx.agent.session`'s `get_llm_messages` for content (or `append_llm_messages` to write), and note that a `messages` write is rejected as a write to an unknown channel (change the session through `agentxx.agent.runtime`'s `send_input` instead). Conditional edges use `xx_has_tool_calls`. |
| `agentxx.agent.mount` | 1 | Mount queries (diagnostics): `list` (all mount summaries as a JSON array, each with agentId/agentName/workDir/language/mountSeq/plugins) + `get` (one summary by agent id, -1 when absent). |
| `agentxx.agent.agent_type` | 1 | Agent type templates (the `agent_type` values of `agentxx_agent_run`): `register_agent_type` / `unregister_agent_type`. Built-in / code-registered names are `agentxx.<name>`; plugin-registered names must be `plugin.<plugin name>.<name>` (the host only validates the shape). A registration belongs to the mount that received the `agent` reference and is removed on unmount / disable / unload. A non-empty `system_prompt` becomes the system prompt of new sessions; empty keeps the caller session's. See §8.1.4 of the Chinese doc. |
| `agentxx.agent.runtime` | 4 | Session runtime (a plugin mounts its own root and drives sessions): `mount_root/unmount_root` + `open_channel/close_channel` (one channel per session id) + `send_input/cancel/select_model/respond_interrupt` + `get_channel_state/get_context_messages/list_runtime` + `register_trigger/unregister_trigger/emit_event/register_timer/unregister_timer`. v2 appended four background-task members (`submit/cancel/get/list_async_work`); v3 made all 21 members async operations; v4 reduced the submit spec fields (background tasks are tool tasks only); the IID is now the dotted `agentxx.agent.runtime`. See §19 of the Chinese doc. |
| `agentxx.agent.control` | 1 | Command table: `register_command` (registers a command under `plugin.<plugin id>.<short name>`; the body runs either in the plugin thread via `execute` or through a capability/broadcast via `target_json`; the spec has a trailing `timeout_ms`: 0 = host default wait limit, <0 = unlimited, a plugin that accepts but never answers fails with `timeout`) + `unregister_command` (own commands only) + `call_command` (any command, builtin or from another plugin; source is recorded as `plugin.<plugin id>` with `fromLocal=false`, the nesting depth is the calling plugin's current handler depth plus one, nesting limit 8, re-entering itself returns `permission_denied`; a request `timeout_ms` of 0 uses the target command's `defaultTimeoutMs`). Plugins declare `remote_safe` / `local` (`local` only accepts local users and rejects plugin calls by default), the http/mcp/ffi/plugin outlets and `mcp_tool` (a separate MCP tool only when it is set and the command is `remote_safe`); disable / unload / detaching a mount removes all of the plugin's commands in that agent. See §8.1.2 of the Chinese doc. |

Implementation split: the three members live in `agent/lib/src/plugin/plugin_vtable_control.cpp` and
only validate argument shapes; command-table operations go through `PluginCommandPort`
(`agentxx/plugin/plugin_command_port.h`), implemented by the control plane
(`agent/lib/src/control/plugin_control_port.cpp`), installed on `PluginManager` in
`ControlPlane::create` and removed in `stop`. The plugin module does not include control-plane headers.

### 8.2 Generic tables (`agentxx.*`, 9)

Layout, version and baseline live in the plugin framework (`pluginxx/api/tables.h`); the
implementation comes from its generic-table dispatch (C ABI entry in `pluginxx/host/tables_impl.h`
→ `PluginHostCore`), and the host defines the IIDs in `agentxx_table_ids.h` as dotted
`agentxx.<table>` strings handed over through `TableIds` (`agentxx/plugin/plugin_table_ids.h`).
The agent side and the client side each provide one copy, so plugins use the same calls on both
ends. Both `AgentInterfaces` and `ClientInterfaces` carry a `capabilities` field (the same
`PluginxxCapabilitiesInterface`), so either entry of a dual-sided plugin can declare, register
and invoke capabilities.

| IID | Version | Capability |
|---|---|---|
| `agentxx.broadcasts` | 3 | `declare_broadcast` (cache / publish permission / push current value on subscribe / rate limit / scope) + `publish_broadcast` + `subscribe_broadcast(_ex)` (with an end callback) + `read_broadcast` + `unsubscribe_broadcast` + `end_broadcast`. Plugin notifications and cross-side data both go through it; v3 added `end_broadcast` and `subscribe_broadcast_ex`. |
| `agentxx.capabilities` | 10 | `register_capability/unregister_capability/invoke_capability/capability_info/list_capabilities` (plus `unregister_capability_ex`). `invoke_capability` carries `timeout_ms` (the timeout of this call; `< 0` = use the declared value); v10 folded `invoke_capability_ex` back into it — one call entry, no "member missing, fall back to the old signature" path. Capability rows are isolated by **scope** (one row per mounted agent); a capability may have rows from several providers, and the chain is ordered by `(priority asc, registration order)`. **An extension point implementation row is a capability row.** |
| `agentxx.scheduler` | 1 | `is_io_thread/post_to_io/sleep/op_cancel/offload` (`sleep` = host timer; `offload` = blocking-pool delegation, requires a `cancel_token`). |
| `agentxx.coroutine_runtime` | 1 | Generic coroutine driver: `request_driver/cancel_driver/is_io_thread` (driver-ticket / wake protocol, see §15). |
| `agentxx.plugins` | 1 | `list_plugins/get_plugin/get_own_info` (JSON; each `list_plugins` item carries `mount_count` / `mount_agents`). |
| `agentxx.config` | 3 | `get_config/get_plugin_args/get_plugin_config_path/get_language/set_language` (`get_plugin_config_path` returns the normalized absolute path configured via YAML `config`, pointing to a file or a directory). Since v3 it carries no business members. |
| `agentxx.cancel` | 3 | `op_cancel` (cancel one operation handle; every table with cancellable entries funnels here). Since v3 `is_canceled` moved to `agentxx.agent.session`. |
| `agentxx.json` | 1 | `json_get_string/json_escape`. |
| `agentxx.log` | 1 | `log(level, msg)` (0: trace .. 4: error). |
| `agentxx.tasks` | 1 | Host-managed background tasks: `register_task/cancel_task` (auto-registered by kit `spawn`; the host tracks the handle, holds the inflight count and receives `notify.done`, which may be called from any thread). |

> Not counted in the 20: `agentxx.net` (v1) — `call / call_async / cancel`; HTTP / WebSocket /
> TCP / UDP / HTTP server all go through `utilxx::NetHub` (see §22 of the Chinese doc).

> **Built-in capabilities (callable by other plugins / the host side)**
>
> A capability is a name + JSON payload RPC: the provider registers it in `start` / `mount`
> with the kit helper `capability(ctx, "name", fn, opts)` (`PluginxxCapabilitySpec`), the caller
> goes through the `agentxx.capabilities` table's `invoke_capability` (kit: `co_await invoke_cap(ctx, ...)`).
> On the host side, `PluginManager::capabilities()`
> gives `infoJson` / `listJson` for discovery, and extension points go through
> `emitPoint` / `emitPointAsync`. A call must carry the **calling plugin instance** (the host
> holds its execution lease so unloading waits for the call). The FFI C API has no dedicated
> capability entry point today.
>
> **Official ids (`agentxx.agent.*` / `agentxx.client.*`) are declared by the host first**: the
> list lives in `agent/lib/include/agentxx/plugin/api/agentxx_capability_ids.h` (split into
> `kAgentAppCapabilities` / `kClientAppCapabilities`). Value-type feature points share the
> namespace (their list is `kValuePoints` in `agentxx_point_ids.h`) and have the same shape;
> notify-type feature points only declare a broadcast channel and are not in this header. The
> declaration is always `impls: many` + `merge: first` + `impl` phase only: several
> implementation rows may coexist, the first one that answers wins, and a later implementation
> does not replace an earlier one. Plugins can only add implementation rows for such ids;
> declaring one yourself is rejected (`register_capability: ... is not declared by the application`).
> To add a new official capability, add a line to that header — `PluginManager` /
> `ClientPluginManager` declare their own side's list at construction time (`declareAppCapabilities`).
>
> Both managers call `setOfficialPrefix("agentxx.agent.")` / `setOfficialPrefix("agentxx.client.")`
> at construction: when a plugin registers an official capability id outside its side's prefix,
> the framework treats it as a plugin-private id and prefixes it with `plugin.<id>.`.
> `PLUGINXX_APP_NAME` is still kept (the host overrides it to `agentxx`); it only decides
> `PLUGINXX_APP_ID` and the framework's default official prefix `appIdPrefix()`, not table IIDs.
>
> The two attachment points (`agentxx.agent.media.prepare` / `.media.detect`, fields in
> `agentxx/feature/points_media.h`) follow the same rule, with one detail: the request carries only
> the attachment path and its metadata, never the bytes (one feature-point payload is capped at 8MB,
> which a 10MB image exceeds as Base64). An implementation writes its intermediate files below the
> session temp directory it reads via `get_session_temp_dir` (see §11 below), so they are cleaned up
> with the session.
>
> The interrupt chain `agentxx.agent.interrupt` (`agentxx/feature/points_interrupt.h`) is evaluated
> when the session effective access policy is `ask` and a permission or interrupt ask is about to
> reach the UI. The request has public fields `sessionId` / `agentName`, permission fields
> `toolName` / `category` / `target` (empty when several targets are merged into one ask; the
> list is in `targets`) / `argumentsJson`, and interrupt fields `interruptNode` /
> `interruptValue` / `handleName` / `interruptArgsJson` / `resultId` (empty fields are omitted).
> Answer `{"decision":"allow"|"deny","reason":"..."}`: `allow` grants the permission ask and resumes
> an interrupt ask with `{}`; `deny` refuses the permission ask and cancels the interrupt ask
> (`{"__Canceled__":true}`). Return an empty string or `null` for "no opinion" so the next
> implementation or the UI decides; the chain is evaluated on the root registry, so an
> implementation mounted on the root sees asks from derived sessions under the same root.
>
> - `agentxx.agent.system_usage` / `agentxx.client.system_usage` (`agentxx_system_monitor`):
>   snapshot of the current system load. `method` does not branch (by convention `query`),
>   arguments are ignored. **Registered on both sides**: the agent row is added in the plugin
>   `start` under `agentxx.agent.system_usage`, the client row in the client entry `create`
>   under `agentxx.client.system_usage` (the client host declares its own-side official
>   capability at construction too). Fields (usage in percent, capacities in MB):
>   - `cpu` / `cpu_cores`
>   - `mem_total_mb` / `mem_used_mb` / `mem_available_mb` / `mem_percent`
>   - `gpu_count` / `gpu_peak_percent`: GPU count and the maximum per-card usage
>   - `vram_total_mb` / `vram_used_mb` / `vram_available_mb`: sum over all cards
>   - `gpus[]`: per card `name` / `usage_percent` / `vram_source`
>     (`dedicated` / `shared` / `none`) / `vram_total_mb` / `vram_used_mb` /
>     `vram_available_mb`, plus the raw `dedicated_vram_{mb,used_mb,available_mb}` and
>     `shared_vram_{mb,used_mb,available_mb}`
>   - VRAM selection: dedicated memory when present, otherwise shared memory (unified
>     memory GPUs / integrated graphics); a driver that reports no used VRAM yields 0 used,
>     so available equals total

---

## 9. Client-Side Interface Tables

17 tables: 9 **generic tables** (same set and IIDs as the agent side, `agentxx.log` ...
`agentxx.cancel`; the framework provides the layout and the host defines the IIDs in
`agentxx_table_ids.h`) plus 1 **network table** (`agentxx.net`, provided on both sides, IID in
`agentxx_shared_table_ids.h`) plus 7 business tables: the shared declarative UI table
`agentxx.client.ui_content` (IID also in `agentxx_shared_table_ids.h`) and the six
`agentxx.client.*` tables. Client events are broadcast channels now — the old
`agentxx.client.events` / `.json` / `.log` tables are gone (the latter two use `agentxx.json` /
`agentxx.log`).

| IID | Version | Capability |
|---|---|---|
| `agentxx.client.ui_content` | 4 | Declarative UI, the plugin framework's `PluginxxUiInterface` shared with other applications: `register_entry/unregister_entry/list_entries`, `register_content/unregister_content/push_content/list_contents/update_slot`, `define_slot/undefine_slot/list_slots`, `notify` (notification, same as a toast). Slots and broadcasts: §9.6 in the Chinese doc. |
| `agentxx.client.ui` | 6 | `register_command/unregister_command`, `show_toast`, `update_tool_decor(tool_call_id, decor_json)`, `bind_action_handler/unbind_action_handler`, `open_overlay/close_overlay`; v4 removed the tool-row callbacks (`register_tool_renderer / unregister_tool_renderer`) — a tool row is content on the `tool` slot; v5 removed the nine status-item / panel / Info-section members and their three handle types (those three places are content on the `status` / `panel` / `info` slots); v6 moved the declarative UI (entries / content / plugin-declared slots) to the shared table `agentxx.client.ui_content`. |
| `agentxx.client.session` | 1 | `get_client_state` (snapshot JSON), `send_user_input`, `request_cancel`. |
| `agentxx.client.wire` | 1 | `send_plugin_data(topic, json)` → published on the agent bus under the same topic (topic must be the full name `agentxx.client.plugin.<plugin name>.<event>`). |
| `agentxx.client.self` | 1 | `get_own_info/get_plugin_args/get_plugin_config_path` (Returns normalized absolute path configured via YAML `config`). |
| `agentxx.client.timer` | 1 | One-shot / periodic timers plus region visibility queries (pause policy: plugins.md §9.5 in the Chinese doc). |
| `agentxx.client.keybind` | 1 | Global keybind register/unregister/list (normalization and priority: §9.6 in the Chinese doc). |

Client channels declared by the host at startup (subscribe directly, no `declare_broadcast`
needed): `agentxx.client.session.id` (current session id string), `agentxx.client.model.name` (current model
name; empty until the server sends model info), `agentxx.client.ui.theme` (`dark` / `light`, re-sent when
the theme is switched), `agentxx.client.ready`, `agentxx.client.state`,
`agentxx.client.session_switch`, `agentxx.client.regions`, `agentxx.client.user_input`,
`agentxx.client.delta`, `agentxx.client.turn_end`, and
`agentxx.client.plugin.<plugin name>.<event>` for cross-side plugin data.

Status items, sidebar panels, Info sections and tool rows are all **a declaration item plus
content** (`register_entry` / `register_content` on `agentxx.client.ui_content`, slots `status` / `panel` /
`info` / `tool`).
The C++ kit registers them in one coroutine call:

- `co_await clientRegisterContentAsync(ctx, ContentSpec{.slot, .id, .title, .data, .broadcasts, .generate})`
  for status / panel / info, `co_await clientRegisterToolRowAsync(ctx, tool, displayName, ToolRowSpec)` for rows;
- content can be **computed from broadcasts** (the `generate` function receives the declared values plus
  `local`; keep it cheap) or **push only** (leave `generate` empty, call `Content::publish(doc)` from
  whichever thread owns the data). `publish` remembers the document, so the generate call the host makes
  later answers with that copy and never reads another thread's state. `ContentSpec.broadcasts` (name →
  broadcast id) is the **generation input**: a change asks the plugin to regenerate. The `broadcasts`
  table inside the document is the **binding name table**: a change only re-evaluates and redraws;
- panel, Info and status documents are `{"blocks":[…]}` (a status item is a single line);
- keep the returned handle alive until the instance unloads (the generate function's `user_data` points at it);
  to release one earlier, unregister it first with `clientUnregisterContentAsync(ctx, id)` /
  `clientUnregisterToolRowAsync(ctx, toolName)` (removes the content, then the declaration item).

There is exactly one path: v5 removed the nine legacy members (`register_status_item` /
`register_panel` / `register_info_section` and their `update_*` / `unregister_*`) together with the
three handle types, plus the kit wrappers and the JS globals that built on them. Every bundled plugin
(`agentxx_websearch`, `agentxx_chatbot`, `agentxx_codegraph`, `agentxx_system_monitor`,
`agentxx_planning`, `example_plugin`) and the JS bridge write content.

### Tool Row Content (Tool Rendering & Decor)

The Agentxx client renders tool rows from declarative content. The TUI core is completely decoupled, containing zero hardcoded tool names:

1. **Type-Level Tool Row Content (`agentxx.client.tool`)**:
   - During client initialization a plugin registers **one declaration item plus one content** on the
     `agentxx.client.tool` slot (`data_json` = `{"tool":"<tool name>","displayName":"<header name>"}`).
     The generate function receives `local` as its context (`local.tool` = name / arguments / result /
     width / state, `local.part` = summary or body) and takes effect whenever the TUI renders that tool's
     messages, live or replayed. **There is no separate callback registration**: both the collapsed header
     and the expanded body come from that one content (`part = summary` takes the first plain-text line,
     `body` takes `blocks`).
   - **The generated document may carry bindings**: its `broadcasts` and `$bind` are evaluated once against
     `local` before the result is cached, and the entry remembers which broadcasts it read. When one of
     them changes the entry is dropped and the UI asks the plugin to generate again on the next frame, so a
     static generator can use bindings too.
   - **The display name is fixed at registration time and readable synchronously on the UI thread**
     (`toolDisplayNameFor`: instance decoration > declaration name > raw tool name), so a tool row shows
     `Read` on its very first frame. Per-invocation renaming goes through instance-level decoration
     (`update_tool_decor`).
   - **Collapsed header and expanded body are requested and cached separately**: the header only takes the
     first plain-text line (truncated by the TUI), the body only takes the document's `blocks` and is
     **generated only when the user expands the row** — expensive bodies such as `edit` diffs or the
     `planning` state diagram never cost the collapsed row anything. Each part has its own cache key
     (`#c` / `#e`), input fingerprint and version, so one side never invalidates the other.
     Empty content = no custom content for that part (the default rendering is used).
   - **Do not put the separator in the header text**: the collapsed header is always
     `+ [Tool] <display name> · <content>`; `" · "` is added by the TUI.
   - **History replay is one of the main scenarios**: `Tool` messages replayed after a session restart /
     reconnect / session switch carry no instance-level decoration (see item 2) — their rendering relies
     entirely on this content, whose only inputs are the message's own arguments and result.
   - **Arguments are already self-healed against the tool schema, so content functions need no
     type-compatibility code**: the argument text is run through `agentxx::util::autoFixedToolArgsJson`
     when the display history is written, when the history window loads and when a page is read, with the
     schema coming from `ToolRegistry::parametersOf` — the same implementation used before execution by
     `ToolcallWrapNode::autoFixArgsType`. Only **tools with no registered schema / history of an unloaded
     plugin** keep the model's original text.
   - **Update your plugins**: the C++ kit helper is `clientRegisterToolRowAsync` (declaration item plus
     content in one call, callbacks written as `ToolRowSpec{summary, body}`); a JS plugin uses
     `registerUiItem` + `registerUiContent`. Tool rows registered through the removed
     `register_tool_renderer` / `registerToolRenderer` APIs must be migrated.
   - **Generic Diff Rendering**: the expanded body supports
     `{"kind":"agentxx.Diff","path":"...","oldStr":"...","newStr":"..."}` (or the kit helper
     `agentxx::ui::kit::pathDiffRow`). The TUI generically renders it as an adaptive side-by-side or
     unified diff, freely reusable by any plugin.
   - **Pending frames show no raw arguments**: both parts are computed outside the UI thread, so the first
     query always misses. A part that is not computed yet is reported as `pending`: the collapsed row
     draws only the name (no ` · `) and the expanded body stays empty — never a flash of default content
     that is replaced one frame later. The previous result of the same invocation/part is carried over
     while the fingerprint changes (result arrival, width change), so content never disappears for a frame.
2. **Instance-Level Tool Decorations (`update_tool_decor`)**:
   - Subscribing to `tool_start` / `tool_end` in `EVENT_DELTA`, the plugin pushes semantic JSON keyed by the specific invocation's `tool_call_id` (taking higher priority than type-level renderers). A prominent implementation is `agentxx_planning` (Mermaid state diagrams and reactive todo lists).
   - Payload: `{"title", "summary", "data"?, "broadcasts"?, "items"}`. `items` is the block array of a UI document, `data` lands in `local.data` and `broadcasts` names the broadcasts used by `$bind`. The host evaluates it once before writing the registry and re-evaluates when a broadcast changes; only a changed result bumps the version and redraws the message block. The header line (`title` / `summary`) is plain text and is not bindable — put changing content into the expanded body.
   - **Only real-time invocations of the current process are covered**: on client restart (session restore), reconnect or session switch, historical `Tool` messages are replayed by `WireSyncPayload` / the `get_view_messages` reply with no delta events and therefore no pushed decorations. Such messages must be rendered by **tool row content** derived from the message's own arguments/result (see item 1; `agentxx_planning` registers both, sharing one content builder).
3. **Priority Order and Fallback Path**:
   - Lookup order during rendering: `toolDecors` (by `tool_call_id`) > plugin tool-row content (by the declaration item's `tool`) > built-in tool rows (`agentxx_share_store`, the agent session tools `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` and the async task family `agentxx_async_run` / `agentxx_async_query` / `agentxx_async_await` / `agentxx_async_manager` / `agentxx_async_emit`, registered by the host) > generic fallback presentation (raw `toolName` + arguments/result text).
   - When a plugin unloads or is disabled, the host automatically strips its declaration item and content and cleanly reverts to the fallback presentation, restoring the specialized view losslessly upon re-enablement.
4. **Reuse Boundary: Plugin Items vs. Interrupt Content (after refactor)**:
   - **One descriptor layer**: plugin `items` (panels / Info sections / tool decors / overlays) and interrupt content blocks (`agent/lib/include/agentxx/ui_desc/interrupt_ui.h`) are both `cxx_pluginxx_ui` items (`pluginxx::ui::ItemPtr`, subclassed by kind — see `ui-layer.md` §1) rendered by the same TUI implementation ([ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h): a row model where rendering and height estimation are single-sourced); `color` coloring, button styling and `Diff` rendering come from the client's own mapping ([plugin_ui_items.h](/agent/client/include/agentxx-client/io/tui/plugin_ui_items.h)). The only difference is who owns the actions: plugin `call` goes back to `bind_action_handler`, interrupt `__submit`/`__cancel` are an in-project convention (see §9.2).
   - **Interrupt descriptors are generated by producers with preset templates** (permission card `preset::permissionCard`, typed input form `preset::inputForm`, confirm card `preset::confirmCard`, see [interrupt_presets.h](/agent/lib/include/agentxx/ui_desc/interrupt_presets.h)); **plugin-declared interrupt UI is not open yet**. `itemOf` / `blockOf` translate between the interrupt domain kinds (`text`/`markdown`/`diff`/`separator`/`gap`/`control`/`submit`) and the descriptor layer components (PascalCase).
   - **There is no "parameter type" concept in the protocol** (bool/int/enum etc. were removed): producers that need typed inputs call the preset templates (the type→control mapping lives only in the preset).
   - **Removed legacy spellings** (no parse branches left): `indent` (use `Padding`), `tone` (use `color`), `box` (`Block`), `separator` (`Divider`), `meter` (`Progress`), `children` on single-child containers (use `child`), old action kinds (`dispatch`→`call`, `command` removed), old button variants (`primary`/`secondary`/`ghost` → `normal`/`full`/`simple`), `custom`/`canvas`/`when`, per-side margin/padding (use `Edges`). See the library docs and [ui-layer.md](/docs/zh-cn/design/ui-layer.md).
   - Result contract: an interrupt answer is always `{"values": {"<control id>": value}}` (empty object = not answered).

---

## 10. Session Resource Contributions (Skills / Memory / MCP)

- **Declarative**: Resources declared alongside `plugin.yaml` in the plugin directory (applied via `AgentResourceApplier::applyDecls` upon successful entry, removed on unload/disable).
- **Programmatic**: Dynamically registered/unregistered at runtime via the `agentxx.agent.resources` interface table (e.g. `agentxx_codegraph` registering index paths based on configuration args).
- The host handles deduplication and lifecycle management for both declarative and programmatic resources (ownership semantics in `resource_applier.h`); failed items are tracked in `AppendComponentNotification` for UI reporting.

### Plugin Configuration Path (`config` field)

- Each plugin entry in `agentxx-config.yaml` can specify a configuration directory or file path via `config` (supports `~`, `${VAR}`, and relative paths, normalized to absolute paths by the host).
- Plugins query this path via `get_plugin_config_path` in `agentxx.agent.config` (agent side) or `agentxx.client.self` (client side), returning `NULL` when unconfigured. Plugins can determine file type and load accordingly (e.g. scanning `*.yaml` files or reading a specific file).
- Typical usage: `config: ${AGENTXX_WORK_DIR}/config/my_plugin.yaml` or `config: ./my_plugin_config/` (relative to work directory); wrapped conveniently as `PluginBase::configPath()` in the SDK.

---

## 11. Worktrees & Session Working Directories

- Plugins query the currently active session working directory via `AgentxxPluginSessionInterface::get_session_work_dir(host, agent, thread_id)` (session worktree binding takes precedence; returns default working directory when `thread_id` is empty). SDK wrapper: `PluginBase::workDir(scope, key)`.
- Session temp directory: `get_session_temp_dir(host, agent, thread_id)` (appended at the end of the table in v7) returns `{system temp}/agentxx/{session id}/`, the same directory the system prompt names as the Temp dir. It only builds the path, never the directory; SDK wrapper: `PluginBase::tempDir(ctx, scope, sessionId)`. Converters put their intermediate files there so the files go away with the session and need no expiry cleanup.
- Session cancel polling: `AgentxxPluginSessionInterface::is_canceled(host, agent, thread_id)` (SDK: `PluginBase::sessionCancelled` — checks the local registry first, only asks the host when it misses).
- The `workDir` a tool body receives is supplied by the host with the call (`AgentxxPluginToolInvoke.work_dir`), so plugins never look it up in a table and no cross-thread `ioCallSync` happens.
- Filesystem and command execution plugins dynamically resolve paths using the injected `sessionId` on each invocation; relative path references switch immediately upon session binding.

---

## 12. JavaScript Plugins (Powered by QuickJS Engine Plugin)

Agentxx maintains a single unified C++ plugin infrastructure. JavaScript script plugins are hosted via the built-in `agentxx_javascript_engine` plugin:

- **Unified Plugin Model**: All plugins are fundamentally C++ plugins; a JS plugin is packaged as a standard C++ dynamic library shell (e.g. `example_js`) bundled with `plugin.js`.
- **Execution Flow**: Host loads the JS plugin shell → Shell invokes `interpreter.js` capability during `create` to pass `plugin.js` to the QuickJS engine → Engine parses and runs the script on a dedicated worker thread, registering tools and hooks declared in JS back to the host.
- Custom script engines (Python, Lua, etc.) can be developed similarly to extend scripting capabilities.

---

## 13. Plugin Reference & Examples

| Plugin | Description |
|---|---|
| `example_plugin` | Comprehensive native C++ example (the three tool body kinds, call_tool/sleep, **coroutine bridge**, hooks, events, capabilities, client entry). |
| `example_graph_node` | Graph extension sample (custom node types + set_graph_json; requires `agentxx.agent.graph`). |
| `example_js` | JavaScript script plugin example (C++ shell wrapper + `plugin.js`). |
| `example_resources` | Session resource contribution example (declarative & programmatic MCP, Skills, rules, session environments). |
| `agentxx_filesystem` | Filesystem tools (list, read, write, edit, glob, grep, move, copy, remove; includes unit-tested `*_impl.h`). |
| `agentxx_execute_command` | Command execution tools (bash, windows; includes timeout handling); probes python/node (plus PowerShell on Windows) on first mount and writes the results into its own tool prompts. Prompt templates live in `prompts/*.txt`, are embedded into a generated header at build time and filled with the probe results at runtime by `fillPrompt`. |
| `agentxx_websearch` | Web search and retrieval tools (web_search, web_fetch; `format` = markdown\|raw). |
| `agentxx_rag_search` | Vector semantic search. |
| `agentxx_string` | String tools (html_to_markdown, regexp). |
| `agentxx_system` | System clock tool (`get_current_datetime`). |
| `agentxx_system_monitor` | System resource monitor (Windows/Linux/Android/macOS; tool + background periodic sampling + client Info section rendering). |
| `agentxx_planning` | Task planning tool + client-side Plan rendering (type-level tool renderer for both live and replayed history + runtime decoration + Info section). |
| `agentxx_math` | Math computation tool (`agentxx_math_calculate`; supports arithmetic, powers, factorials, bitwise, logic, trig, hyperbolic, log, combinations/permutations, implicit multiplication). |
| `agentxx_llm_uncensored` | Injects one extra system prompt section (default: avoid product jargon, no word-by-word translation; override the text/key with `args.text` / `args.key`; the section is removed automatically on disable/unload). |
| `agentxx_codegraph` | Code index & navigation (5 tools: search/context/callers/callees/path + client Info panel). |
| `agentxx_screen_capture` | Screen capture (Windows only). |
| `agentxx_computer_use` | Mouse and keyboard control (Windows only; depends on `screen_capture`). |
| `agentxx_audio_stream` | Audio stream capture (**skipped on all platforms**: WASAPI implementation not enabled; stub only). |
| `agentxx_text_selection_monitor` | Text selection event listener (Windows UIAutomation only). |
| `agentxx_javascript_engine` | QuickJS execution engine (exports `interpreter.js` capability). |
| `example_js_execute_command` | JS code execution tool (`example_js_execute_command`; depends on `agentxx_javascript_engine`). |
| `agentxx_paddle_ocr` | Local OCR front end: `paddle_ocr` tool and `plugin.agentxx_paddle_ocr.ocr` capability (the capability is registered on both sides; the tool lives on the agent side). Inference runs in the `agentxx_ggml` plugin's `paddle-ocr` engine through capability `plugin.agentxx_ggml.paddle_ocr` (models, thresholds and the task queue live there; the manifest declares `optional_depends: [agentxx_ggml]`, so without ggml the plugin still loads and calls fail with a clear "cannot call capability" error). Plugin args are only `model` (OCR model name passed to ggml; empty = let ggml pick the only OCR model) and `task_timeout_ms` (call wait limit, default 600000, 0 = no limit, capped at 24 h); the old stage args (`ppocr`, `det`, `rec`, `layout`, `cls`, `doc_ori`, `unwarp`, `table`, ...) moved to the ggml OCR model section and are ignored with a startup-log hint. The plugin renders the JSON returned by ggml (`lines` / `regions` / `table` / `docAngle` / `elapsedMs`) into text or markdown: per-region rendering when regions exist (headings with `#` / `##`, table regions as HTML, formulas wrapped in `$$`), whole-page table HTML when there are no regions but a table, otherwise paragraphs grouped from lines. Builds on Windows/Linux/macOS/Android/iOS (no platform-specific code); only local image files; formula recognition is not implemented. |
| `agentxx_mediaxx` | libmediaxx media tools (Windows only): 6 tools (in-process `agentxx_mediaxx_execute_ffmpeg` / `agentxx_mediaxx_execute_ffprobe`, `agentxx_mediaxx_cancel_ffmpeg`, `agentxx_mediaxx_audio_visualization`, `agentxx_mediaxx_analyse_audio_chorus`, `agentxx_mediaxx_analyse_picture_color`) plus 8 same-named capabilities (`plugin.agentxx_mediaxx.*`). Ships `ffmpeg.exe` / `ffprobe.exe` / `libmediaxx.dll` under `plugins/agentxx_mediaxx/bin/`; the library is loaded with `LoadLibraryEx` + `GetProcAddress`, so a missing library only degrades the execution tools. All calls run on one FIFO worker thread (the library serializes ffmpeg/ffprobe internally and swaps libav's global log streams), waiting happens on the host work pool, and tool cancellation either drops a queued job or calls `mediaxx_execute_fftools_cancel` for the running one. Args: `bin.dir` / `bin.library` / `output.dir` / `output.max_chars` / `cancel.poll_ms`. It also implements the `agentxx.agent.media.prepare` / `.media.detect` points: prepare converts a format the target does not accept (default table image png/jpeg/webp/gif, audio wav/mp3, video unrestricted; an `accept` list in the request wins) with ffmpeg and returns the converted file as `replace`, written below the session temp directory it reads via `get_session_temp_dir` (`{session temp}/plugins/agentxx_mediaxx/attachment/`, falling back to `cache/attachment/` in the plugin data dir); detect reports type/MIME/format/duration from ffprobe. Both run on the same plugin queue and answer `{}` (no opinion) when the library is unavailable, so the attachment is sent as-is. |

> **Plugins own their tool prompts (including runtime env probing)**: tool definitions
> (`description` / `parameters`) are frozen by `register_tool`, so a plugin must finish any
> probing/decisions **before** registering its tools (refreshing prompts afterwards does not
> change an already frozen tool definition). `agentxx_execute_command` follows this by probing
> python/node availability + version (and the PowerShell executable name + version on Windows)
> inside its `start` transaction, then injecting the resulting depict and argument descriptions
> as this instance's contribution through the `agentxx.agent.prompt` interface; the contribution
> is removed automatically on `disable` / unload. Probe results live only in the
> instance context (`ExecPluginCtx::env`) — no process-wide mutable statics (multi-instance
> constraint, see §4).

---

## 14. Build System & Platform Support

- **Platform support**: Each plugin determines platform compatibility at the start of its `CMakeLists.txt` via the `gate` function in `plugin_platform_support.cmake`. The `XX_IS_*_D` flags come from the single shared script `cxx_utilxx_base/cmake/xx_platform_macros.cmake` (the plugins directory includes the same file). Unsupported platforms are skipped during compilation (`screen_capture`, `computer_use`, and `text_selection_monitor` are Windows only; `audio_stream` is skipped on all platforms since its WASAPI implementation is not enabled, etc.). An empty platform list means "skip everywhere". `agentxx_system_monitor` covers windows/linux/android/macos: Windows uses PDH + DXGI, Linux/Android parse `/proc` + sysfs, and macOS uses mach `host_statistics`/`host_statistics64` plus IOKit `IOAccelerator` (`PerformanceStatistics`).
- **Verified platforms (current implementation)**: Windows (MSVC 14.51 / VS18, Debug + ASan: full plugin build, plugin-focused 1765/0, extended regression 2251/0), Linux (GCC, Debug + ASan/LSan, targeted UBSan/TSan) and macOS (Apple M1 / Apple clang, Debug + ASan: `agentxx_system_monitor` platform-matrix regression cpu_gpu 32/0, plugin_multi_instance 80/0, client_plugins 537/0). Android is not verified.
- **Running the test binary on Windows**: the working directory must be the executable's directory (`exec/`), because plugin paths are derived from `GetModuleFileNameW` (Linux uses `/proc/self/exe`).
- **Monolithic Built-in Compilation**: Plugins specified in `AGENTXX_PLUGIN_BUILTIN_LIST` are merged into `libagentxx`. In this mode, `test_ffi_c_api` and `client_plugins` tests conditionally bypass dynamic library path checks.
- **Artifact Layout**: Standalone shared libraries output to `{build}/exec/plugins/<plugin_name>/` (organized into subdirectories when accompanied by a `plugin.yaml` manifest). Dependencies a plugin ships (for example `audiocpp.dll` and `stable-diffusion.dll` for ggml) go in that same directory: on Windows the host loads the plugin with `LOAD_WITH_ALTERED_SEARCH_PATH` (`loader.cpp` in `pluginxx`), so dependencies are searched from the plugin's own directory first, and Linux / macOS get the same result through `$ORIGIN` / `@loader_path`. No extra copy next to the main program is needed.

---

## 15. Coroutine Driver (Generic pump/wake Protocol + `PollOneBridge`)

> This section describes the **coroutine driver protocol**: plugin
> coroutines and host coroutines interleave inside the *same* host IO execution sequence,
> without extra threads and without blocking the IO thread. Wait sources are primarily
> "host-visible"; kernel-readiness waits on a plugin-private reactor are driven by
> **declared controlled polling** (`tool` with an asio coroutine body, see §15.5).
> The design/phasing document lives in `resource/history/plugin-refactor-3/plugin.md`;
> the implementation record is in `resource/history/plugin-refactor-3/work.md`.

### 15.1 Why

A plugin may ship its own coroutine library, event loop and third-party async libraries,
while the host cannot register a plugin-private reactor's wait objects into its own
execution sequence (a private `io_context` exposes no portable API to hand its epoll/kqueue/
IOCP wait object to another `io_context`). Both sides therefore cooperate through exactly
two actions:

- **driver / pump**: the plugin asks the host to run one **bounded callback** asynchronously
  (advancing the local runtime by one finite step, e.g. one `poll_one` == one ready handler);
- **wake**: when the plugin adapter knows the local runtime has work (new root first step,
  a continuation posted by a host completion callback, a local post) it requests a driver
  ticket; duplicate wakes are merged by the adapter.

The host never learns which coroutine/future/actor library the plugin uses, and the plugin
never receives a host executor.

### 15.2 C ABI (`agentxx.agent.coroutine_runtime`, version 1)

```c
typedef struct PluginxxDriver PluginxxDriver;
typedef void(PLUGINXX_CALL* PluginxxDriveOnceFn)(void* user_data);

typedef struct PluginxxCoroutineRuntimeInterface {
    int32_t  version;      // == 1
    uint32_t struct_size;
    PluginxxDriver* (PLUGINXX_CALL* request_driver)(
        const PluginxxHost*, PluginxxDriveOnceFn, void* user_data, PluginxxString* error_out);
    void   (PLUGINXX_CALL* cancel_driver)(PluginxxDriver*);
    int32_t(PLUGINXX_CALL* is_io_thread)(const PluginxxHost*);
} PluginxxCoroutineRuntimeInterface;
```

**Contract (both sides)**

1. `request_driver` may be called from **any thread** and the callback is **never inlined**
   (even when the caller already runs on the IO thread). Inlining would cause unexpected
   re-entrancy between root start / completion / cancel and destroy interleaving fairness.
2. One ticket runs the callback **at most once**, and the callback advances exactly one
   bounded step: it must not block, must not wait for events and must not call host business
   APIs synchronously. Exceptions must be caught by the plugin.
3. The plugin adapter **merges wakes itself** (one ticket registered at a time per instance);
   the host still de-duplicates tickets and cancels on close as a last line of defence.
4. `cancel_driver` is **idempotent and non-blocking**: a ticket that has not started yet will
   never run its callback; a callback that already started is not interrupted and is closed
   out by the plugin's own root finalisation protocol.
5. A ticket **holds an instance execution lease** while queued and running, so `dlclose` can
   never pass by plugin code that is still queued or executing (the unload idle-wait covers it).
6. Failure: `NULL + error_out` means the host no longer provides drivers; the plugin must
   finalise the affected operations as failed/cancelled instead of silently dropping them
   (the kit does this automatically).

### 15.3 Host-side semantics

- **Ticket state machine**: `Idle → Running → Finished` or `Idle → Finished` (cancelled),
  arbitrated by a single CAS, guaranteeing "no callback after cancel" and "lease released
  exactly once".
- **Handle validation**: `cancel_driver` carries no host argument, so the host cannot resolve
  the owning instance from it. Tickets are therefore registered in a **process-level address
  registry** (holding `weak_ptr` only, removed by address when the ticket finishes); a forged
  or expired pointer is ignored safely with a log line and is **never dereferenced**.
- **Admission mode**: tickets use the `lifecycle` lease mode — drivers are still admitted
  while the instance is `Closing`. This is required: closing starts by cancelling every
  Operation, and the plugin's cancellation drain (cancel callback → wake → next finite step)
  must be able to finish; otherwise closing would always time out. `Disabled`/`Closed` are
  rejected.
- **Close rescue**: the host calls `cancelPendingDrivers()` only after it has already judged
  the close as failed (`waitInflightZero` timeout), cancelling tickets that never started so
  the instance lease cannot leak (with a warning log). The normal close path does not depend
  on it: the kit cancels its own ticket when the plugin context is destroyed.

### 15.4 Kit implementation (`detail::PollOneBridge` + `detail::BridgeRoot` / `detail::PolledRoot`)

`PluginBase::bridge()` returns the per-instance bridge; the kit requires the host
`coroutine_runtime` table and keeps no `post_to_io` fallback path.

**State machine (all three race windows are covered)**

| State | Meaning |
|---|---|
| `readySteps_` | local steps posted but not yet executed (each needs one `poll_one`) |
| `wakePending_` | one explicit `wake` not yet covered by a ticket (covers plugins posting directly to `local_executor`) |
| `driverQueued_` / `driverRunning_` | ticket requested (incl. the `request_driver` return window) / callback executing |
| `pendingEpoch_` / `nextEpoch_` | ticket generation, used to detect "this round's ticket was already consumed" |
| `polledRoots_` | in-flight **polled roots** (`tool` with an asio coroutine body; 0 = no polling, no timers) |
| `pumpPending_` | the pump decided "keep driving" (second reason to request a ticket) |
| `pumpWaitScheduled_` / `pumpWaitOp_` | in-flight backoff timer (host `scheduler.sleep`) and its handle |
| `pollBurst_` | consecutive "made progress" steps (used by the burst cap) |

Key invariants:

1. Each ticket performs **exactly one** `localIo_.poll_one()` (one host driver ⇔ one local
   continuation);
2. The next ticket is requested only when there really is work (`readySteps_ > 0`, an
   uncovered explicit wake, or in-flight polled operations whose scheduling policy says
   "keep going"); `poll_one()==0` **never** re-queues itself with no work — an idle plugin
   neither consumes host task-queue slots nor creates timers;
3. Host completion callbacks only do `postToLocal(continuation) + wake()`: a plugin coroutine
   is **never resumed inside a host callback frame** and plugin business code never runs on
   the host IO thread outside a driver;
4. Posting N steps concurrently yields N tickets (they are not collapsed into one);
5. When the host refuses drivers or the bridge stops, every active root (including polled
   roots) is finalised as `FAILED`, so host Operations cannot hang.

**Controlled-polling (pump) scheduling policy** (applies only to asio coroutine tool roots, §15.5):

```
this round's poll_one ran a handler (progress) and pollBurst_ < kPollBurstMax(256)
    -> request the next ticket immediately     (ready sockets/pipes/files are reaped promptly)
otherwise (no progress / burst cap reached)
    -> schedule one backoff via scheduler.sleep (10ms when idle, 1ms after the burst cap)
       whose expiry callback only calls request_driver (it never resumes plugin coroutines)
polledRoots_ drops to 0
    -> cancel the in-flight backoff; no further tickets are requested (zero idle overhead)
```

**Root lifetime (`BridgeRoot` / `PolledRoot`)**

- Live roots are **strongly referenced by the bridge** (`roots_`): a suspended root has no
  other owner than "its next resumption task", so without that reference the frame would be
  destroyed as soon as the queued task finished and a later host callback would touch freed
  memory;
- Completion/abandonment arbitration is **exactly-once** (CAS): normal completion goes through
  `finishIfDone`, host-refused driving goes through `abandon`, and only one of them can report
  the terminal state;
- Abandoned roots move to `abandonedRoots_` and their **frame stays alive until the bridge is
  destroyed** (at which point the instance has no outstanding host operations); late host
  callbacks safely skip them because `shouldAdvance()==false`;
- Coroutine-frame destruction and op-handle (`Job`) release happen together at a point where
  "the coroutine has finished or can never be resumed again" (`destroyFrame()`): on normal
  completion inside `finishIfDone`, or at bridge destruction on the abandoned path. This must
  **not** happen inside `abandon` — an abandoned root may still be executing inside a driver,
  with its inputs (`RootRequest`/`OpCtl`) referenced by the coroutine.

Polled roots use the same arbitration but a simpler shape (`PolledRoot`, see the asio coroutine tool path):

- the coroutine is an `asio::awaitable`, so **asio itself owns the frame** (released with the
  completion handler / local reactor); `PolledRoot` therefore never destroys frames and only
  arbitrates "terminal report + Job release" exactly once (normal completion vs bridge stop,
  decided by a single CAS);
- normal completion: `detail::runPolledPumpJob` claims, de-registers the root
  (`polledRoots_` decremented, stopping the pump when it hits 0), reports the terminal state
  and runs the cleanup that releases the `Job`;
- bridge stop: `failAllPolledRoots` detaches every in-flight root at once, reports `FAILED`
  once per root and runs the same cleanup; the suspended frames are released when the local
  reactor is destroyed.

**Kit paths that now go through the bridge**

| Kit component | Bridge semantics |
|---|---|
| `tool` / `hook` / `capability` / `graph_node` (returning `Task<T>`) | first step is driven by a host driver; no plugin coroutine code runs inside start |
| `spawn` (background task) | same (first step never runs in the caller's frame) |
| `sleep(ctx, ms)` | host timer adapter: the expiry callback only posts + wakes |
| `call_tool` / `invoke_cap` | host callback-style interop: the completion callback only posts + wakes |
| `yield(ctx)` | yields one round: posts the continuation, resumed by the next ticket |
| `offload(ctx, work)` | **the work body still runs on the host's worker pool** (explicit exception); only the resumption returns to the driver sequence |
| `tool(ctx, ref, name, ..., body returning asio::awaitable<T>)` | **declared controlled polling**: the body is `asio::awaitable<std::string>` and runs on the bridge's local executor, advanced by "request immediately on progress + 10ms backoff when idle + 1ms yield after a 256-step burst" (§15.5) |
| sync bodies / sync hooks | unchanged (sync paths need no driving) |

`bridge().local_executor()` exposes the local executor so plugins can `asio::co_spawn` their own
`asio::awaitable`s into the same sequence; those awaitables must await operations with a
host-visible wake source (host callback adapters, host timers, posted continuations), or the
operation must be registered as an asio coroutine tool (§15.5) so the bridge knows to keep polling.

### 15.5 Controlled polling (`tool` with an asio coroutine body) and remaining explicit limits

**Why it is needed**: `poll_one()` only runs *already ready* handlers; it cannot make waits on
the **plugin-private reactor** expire. Tools whose body already is an asio coroutine and whose
waits are kernel-readiness events (HTTP sockets in websearch, subprocess pipes in
execute_command, `asio::stream_file` in filesystem) therefore cannot be advanced without a
wake source.

**Approach: declared controlled polling (`tool` with an asio coroutine body)**. The plugin *declares* at
registration time that the tool needs controlled-polling drivers (it does not hide polling),
with explicit, observable parameters:

| Item | Value | Note |
|---|---|---|
| Trigger | `polledRoots_ > 0` | polling only while polled operations are in flight; zero tickets / zero timers when idle |
| Progress | request the next ticket immediately | `poll_one` ran a handler this round (a ready event was reaped) |
| No progress | 10ms backoff | `PollOneBridge::kPollIntervalMs` via host `scheduler.sleep`; the expiry callback only calls `request_driver` |
| Burst cap | 1ms yield after 256 consecutive steps | `kPollBurstMax` / `kPollBurstYieldMs`; prevents one instance from monopolising the IO thread |
| Cancel | set the cancel flag + cancel the in-flight backoff + write into `CancelRegistry` | the plugin sees cancellation without waiting a full backoff quantum, then drains its root |
| Host without drivers | unsupported | `coroutine_runtime` is a mandatory host capability; without it a driver request fails, finalises in-flight roots and is logged (no offload downgrade path) |

The business signature matches the 5-argument sync body (only the return type becomes
`asio::awaitable<std::string>`), so migration is usually a renamed registration call:

```cpp
tool(ctx, ref, name, depict, schema,
    [](Ctx& c, std::string_view args, std::string_view tid, std::string_view workDir,
       const PluginxxCancelToken* cancel) -> asio::awaitable<std::string> {
        ArgReader reader(args);
        co_return co_await doSomethingAsync(reader.raw(), c.workDir(tid));
    });
```

Costs and rules that must be respected together with the implementation:

1. **10ms quantum**: while an instance waits, that is ≈100 drivers/second (each ≈1 host post
   plus one non-blocking `epoll_wait(0)`); worst-case added latency is 10ms (fine for network
   and subprocess work). Implemented as a constant so the policy can be tuned later.
2. **Heavy CPU must not stay inside a polled coroutine**: it runs on the host IO thread
   (>100ms triggers the host watchdog warning). Directory traversal, whole-file scans and
   vector similarity keep using sync bodies; if heavy computation is genuinely needed
   inside a polled coroutine, offload it explicitly via the host `offload`.
3. **Do not use kit's `Task`-style primitives** (`sleep`/`call_tool`/`invoke_cap`) inside a
   polled coroutine: their awaiters rely on the kit's own promise interface while the polled
   coroutine is an `asio::awaitable`. Use asio's native `steady_timer` for timing (it works
   under the pump) and `bridge().local_executor()` to post follow-up steps when a host
   callback-style API is needed (asio-style adapters are a possible later enhancement).
4. **Replaceable**: once `wait_source` (the host waiting on an fd/handle handed over by the
   plugin) or a host-side IO service exists, only the "when to request the next ticket" policy
   changes from "10ms backoff" to "readiness notification"; polled tool bodies and the ABI
   stay unchanged.

**Still explicitly unsupported / requires an explicit exception**:

- **Depending on a private reactor without declaring polling**: waits that only rely on the
  plugin's private `io_context` (sockets/timers/process/files) are **not** advanced by the
  bridge. After 8 consecutive driver steps without progress while roots are still active the
  bridge logs a single warning ("awaited work has no host-visible wake source") pointing at
  (1) host callback-style completion (post + wake), (2) host timers (`co_await sleep`),
  (3) an asio coroutine tool, or (4) an explicit bounded worker
  (`offload` / sync body, documented in the capability notes). It does not spin, so the
  ticket count stops growing after the warning.
- **Misuse check**: the first driver verifies it runs on the host IO thread
  (`is_io_thread`) and logs when it does not.

### 15.6 Migration status of built-in plugins

- **Every kit-based plugin is bridged automatically**: the resumption paths of
  `tool`/`hook`/`capability`/`graph`/`spawn` and `sleep`/`call_tool`/`invoke_cap`/`yield`/
  `offload` all use the driver sequence; plugin business code needs no changes.
- **Migrated to asio coroutine bodies**:

  | Plugin / tool | Rationale |
  |---|---|
  | `agentxx_websearch`: `web_search` / `web_fetch` (`format` = markdown\|raw) | the bodies already were asio coroutines (`co_await HttpClient::*Async`); network waits no longer occupy the host worker pool and the per-instance HTTP keep-alive pool is reused |
  | `agentxx_execute_command`: `execute_bash_command` / `execute_windows_command` (Boost.Process v2 branch) | subprocess pipes and timers bind to the coroutine executor; concurrent commands share one poll sequence and one local reactor instead of each occupying a pool thread until its timeout |
  | `agentxx_filesystem`: `read` / `write` / `edit` | `asio::stream_file` async IO; file IO is genuinely asynchronous (availability decided by `utilxx_base::isAsyncFileIoSupported()`: compile-time macro plus a runtime io_uring probe), avoiding pool-thread occupation for large files |

- **Kept on sync bodies (explicit exceptions)**:
  - `agentxx_filesystem`: `list` / `glob` / `grep` — directory traversal plus whole-file
    scanning plus regex/encoding conversion is CPU/blocking IO (asio has no async directory
    API); putting it under the pump would only block the instance's other tools;
  - `agentxx_execute_command`: the non-Boost.Process-v2 `popen` fallback (synchronous);
  - `agentxx_filesystem`: environments without asynchronous file IO (synchronous fallback;
    the registration side automatically switches back to a sync body) — availability is
    decided by `utilxx_base::isAsyncFileIoSupported()`: either asio file IO is not enabled
    at compile time (neither `ASIO_HAS_FILE` nor `BOOST_ASIO_HAS_FILE` defined), or on
    Linux/Android no io_uring ring can be created at runtime (the seccomp filter of
    containers/VMs — `Seccomp: 2` in `/proc/self/status` — blocks `io_uring_setup`, and old
    kernels return `ENOSYS`); the result is cached per process and tests may force it off
    via `setAsyncFileIoSupported(false)` to cover the synchronous fallback path;
  - `agentxx_rag_search`: the embedding network request path needs its implementation restored
    to a coroutine shape first (its comments record "the original asio coroutine interface was
    rewritten synchronously"), then it can migrate; chunking/similarity CPU parts keep using
    offload (**phase 2**).
- **Unchanged (no private reactor waits)**: codegraph / planning / system_monitor / math /
  string / system / JS-family plugins; the JS engine already is the correct "own thread +
  notify" shape.
- **`ClientPluginManager`'s `asio::thread_pool(1)`** only performs unavoidable blocking dynamic
  library work (`dlopen`/entry; registrations inside entry are still dispatched back to the IO
  thread through the vtable) and stays an explicit, closable background facility. Client
  plugins create no coroutine roots that need driving, so the client kit does not create a
  bridge (the host already exposes the same IID for future use).
- **Samples**:
  - `example_bridge`: both real wake sources (host timer + host callback-style interop) plus
    bridge diagnostics;
  - `example_polled_timer`: the **controlled polling** sample — `co_await`-ing three asio
    `steady_timer` waits on the plugin's local executor and returning the measured elapsed
    time together with `driverAvailable/onHostIoThread/pumpOnStart`.

### 15.7 Verification

| Layer | Coverage |
|---|---|
| C ABI | `test_plugin_abi_c17.c`: driver table 8-byte alignment, `version/struct_size` offsets, version value; item-by-item C++ cross-check (`plugin_runtime`) |
| Host tickets | `plugin_runtime`: never inlined, at most one execution per ticket, no execution after cancel, lease held while queued, idempotent cancel, forged handle safely ignored, `Closing` admitted / `Closed` rejected, null callback returns `NULL + error_out` |
| Kit bridge | `plugin_bridge` (fake host implementing the C ABI driver): no inlining, one `poll_one` per ticket, no spinning when idle, wake preserved in all three windows, no re-entrancy from host callbacks, single terminal state on cancel, refused driver finalises roots, stop cancels queued tickets, multi-instance isolation |
| Kit controlled polling | `plugin_bridge`: first step never inlined; ticket requested immediately on progress; exactly one 10ms backoff when idle (no extra ticket); polling stops when the root finishes (in-flight backoff cancelled); cancel cancels the in-flight backoff and yields a single `CANCELED` terminal state; `stop` finalises in-flight polled roots as `FAILED` exactly once and releases the `Job`; the burst cap produces a 1ms yield |
| End-to-end | `plugins`: `example_bridge` and `example_polled_timer` through the real host asserting `driverAvailable/onHostIoThread/pumpOnStart`, that host work keeps progressing while the plugin is suspended (same IO sequence) and that the native asio timer really expires; plus the 1000-concurrent tool-call stress case |
| End-to-end (migrated plugins) | `plugins`: `agentxx_filesystem` read/write/edit (polled) alongside list (offload) in one instance; `agentxx_websearch` fetching through a local loopback HTTP server including 6 concurrent requests (non-blocking); `agentxx_execute_command` unloaded while `sleep 5` is in flight — cancel drain, pump stop, inflight reaching zero well before the command's own timeout |
| Memory | `plugin_bridge` alone reports 0 leaks; plugin-focused ASan+LSan matches the pre-refactor baseline item by item (4480 bytes / 64 allocations) and is unchanged after adding the controlled-polling cases (in-flight unload / abandoned path) |

## 16-24. Sections Only in the Chinese Version

The following chapters exist in the Chinese page and are not translated yet. They cover the coroutine
driver protocol, interface table versions, multi-agent mounts, the session runtime, the broadcast
surface, the naming contract and the network capability:

| Section | Topic |
|---|---|
| §16 | Coroutine driver (generic pump/wake protocol + `PollOneBridge`) |
| §17 | Interface table versions and baselines |
| §18 | Application and multi-agent mounts |
| §19 | Session runtime (`agentxx.agent.runtime`) |
| §20 | Broadcast surface (`agentxx.broadcasts`) |
| §21 | Naming contract (bus topics / event names / feature point ids) |
| §22 | Network capability (`agentxx.net`) |
| §23 | Rules shared with `musicxx_extern_plugin` |
| §24 | Local three-engine inference plugin (`agentxx_ggml`): llama.cpp text, audio.cpp speech, stable-diffusion.cpp images and video, one shared model pool and task queue; audio.cpp and stable-diffusion.cpp each keep their own patched ggml and are built as separate `audiocpp` / `stable-diffusion` libraries |

Read [docs/zh-cn/design/plugins.md](../../zh-cn/design/plugins.md) for the full text.
