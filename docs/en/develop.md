# Development Guide

> Related: [design](design/index.md) (architecture) · [plugins.md](design/plugins.md) (plugins) ·
> [ffi.md](design/ffi.md) (FFI) · [tui.md](../zh-cn/design/tui.md) (TUI, Chinese only)

> Translation base: docs/zh-cn/develop.md (2026-12-01).

## 1. Testing

### Running Tests

```bash
# Run everything (sync + async, including client side)
./agent/build/linux-debug/exec/agentxx_test

# Stop at the first failure
./agent/build/linux-debug/exec/agentxx_test -f

# Run selected modules only
./agent/build/linux-debug/exec/agentxx_test string_util regex agent plugins
```

Module names come from the module list in
`agent/test/include/agentxx-test/test_module_list.h` (`test.cpp` expands the registration from
it). The full list (grouped by sync/async and build condition) is in
[test-modules.md](../zh-cn/design/test-modules.md) (generated with
`AGENTXX_UPDATE_TEST_MODULES=1 path/to/agentxx_test test_modules`). Client-side modules require
`AGENTXX_BUILD_CLIENT`.

For automated runs add `--log-level warn`: `[PASS]` / `[INFO]` / `[SKIP]` are info, so only warnings
and errors are printed; `[FAIL]` is independent of the log level.

At the end the run prints `Total: passed=… failed=… skipped=…`, and modules that called `TEST_SKIP`
(skipped because the environment is incomplete) are listed under `Skipped modules`.
`--skip-allow name1,name2` lists modules allowed to skip (empty means none): when a module outside
the list reports skips, the test program exits non-zero; `gate.sh` / `gate.ps1` use it to require
zero skips or an allow-list (the environment variable `AGENTXX_TEST_SKIP_ALLOW` replaces the
default list).

Test conventions that are easy to get wrong:

- A few modules read source files to check themselves (`config_keys` scans
  `client/src/config_loader*.cpp`, `boundaries` checks layering rules). The source root is provided
  through the build-time macro `AGENTXX_TEST_SOURCE_ROOT` (resolved by `sourceRootDir` /
  `sourceFilePath` in `test_framework.h`). Do **not** derive it from `__FILE__`: ccache
  normalization rewrites the compiler's path into a relative one, which makes `boundaries` skip
  silently and `config_keys` find 0 keys.
- Heap usage assertions (for example the render tree limit in `ftxui_text`) must use
  `__sanitizer_get_current_allocated_bytes` in ASan builds: once ASan owns the allocator,
  `mallinfo2` / malloc zone / CRT live allocations read 0.
- Assertions must not open dialogs in debug builds (`_CRTDBG_MODE_FILE` writes to stderr); otherwise
  unattended runs block on a modal dialog.

### Adding a Test Module

- Header location: `agent/test/include/agentxx-test/<core|plugin|client>/test_xxx.h`, matching
  `agent/test/<core|plugin|client>/test_xxx.cpp`; the shared `test_framework.h` lives directly under
  `agent/test/include/agentxx-test/`. Shared fixtures live under
  `agent/test/include/agentxx-test/fixtures/` with their implementations in `agent/test/fixtures/`.
- Includes always carry the `agentxx-test/` prefix (the only include root is `agent/test/include/`):
  `#include "agentxx-test/core/test_xxx.h"` / `#include "agentxx-test/test_framework.h"`. Source
  directories are not include roots, so test headers cannot clash with same-named headers from other
  libraries.
- Headers contain declarations only. Assertion counters are defined in an anonymous namespace in the
  `*.cpp`, with `#define XX_TEST_PASSED g_xxx_passed` / `XX_TEST_FAILED` mapping to the macros in
  `test_framework.h`, and the file ends with `return TestResult{g_xxx_passed, g_xxx_failed};`.
- Never override macros or `extern`-export counters in a header (macro leakage across translation
  units has caused counters to be mixed up between modules).
- Async module signature: `asio::awaitable<TestResult> run_xxx_tests()`; sync module:
  `TestResult testXxx()`.
- Async modules that use `EndpointFixture` or `pumpEndpointIos()` create an `EndpointIoScope`
  (`fixtures/endpoint_fixture.h`) on the entry function's stack; fixture io_contexts register into
  that scope and the list is dropped when the module finishes.

### Mock LLM (DaSimServer)

`DaSimServer` in `include/agentxx-test/fixtures/llm_simulator.h` is a shared mock LLM server reused by
other modules (`agent_host` / `session_persistence` / `remote_agent` / `cancel` / `memgrowth`, ...).
It returns `content` / `thinking` / `tool_calls` as an SSE stream based on the request body.
`core/test_agent.h` only declares that module's test functions.

## 2. Adding Tools and Middlewares

- **Built-in tools**: all have been moved to plugins (`agent/plugins/agentxx_*`). New tools should be
  implemented as plugins (registered through `tool` in `plugin_kit.h`; the body can be a kit
  coroutine, a synchronous body or an asio coroutine), keeping the same name and behavior. Tests
  exercise the same `*_impl.h` implementation.
- **Middlewares**: inherit from `MiddlewareWrapHandle<TState>` and select the stages to mount with
  `MiddlewareHooks` (`onAgentcallStart/End`, `onModelcallStart/Run/End`, `onToolcallStart/End`;
  stages you do not select never run). Register them in stack order in
  `BaseAgent::initMiddleware` / `CodeAgent::initMiddleware`; middlewares' tool calls are collected
  automatically by `initMiddlewareTools`.
- **Permissions**: filesystem permissions use longest-prefix matching (`utilxx::XXRouter`) plus `*`
  wildcards in `PermissionMiddlewareHandle`; the default rule comes from `permission.mode`.
  Permission state is shared per root in `PermissionGroupState`, and the access policy (`ask` /
  `allow` / `deny`) is resolved per session along the creator chain. When an ask is needed the
  `agentxx.agent.interrupt` feature point chain is consulted first, then the `service.permission`
  topic. A new controlled resource needs an ask category.
  Plugin tools check permissions themselves at run time before accessing a path
  (`agentxx.agent.permission` interface table: `check_paths` three-state query / `ask_paths` ask);
  the host does not pre-check before a tool call and keeps no declaration table.
- **Tool results**: tools return `agentxx::util::ToolResult{text, status}`; success is decided by
  `status` alone. Throw `std::invalid_argument` for argument errors and `std::runtime_error` for
  runtime errors, or return `ToolResult::fail(...)` directly. The execution layer
  (`nodes/toolcall.cpp`) formats failures as `[Error: ...]`. Do not write an `[Error: ...]` prefix in
  `text`, and do not return `{"error": ...}` (see [plugins.md](design/plugins.md) §8).

## 3. Plugin Development

- **Declarative macros**: prefer `AGENTXX_AGENT_PLUGIN_EXPORT` (client side
  `AGENTXX_CLIENT_PLUGIN_EXPORT`); they generate the entry symbols and wrap the C ABI exception guard
  and instance lifetime.
- **Declarative schema and argument reader**: declare argument types and descriptions with
  `ctx.schema(toolName)`; it merges with the application's `toolPrompt` overrides. Inside the
  execution body use `ArgReader` to read arguments as the target type (a value that cannot be
  converted is an argument error; do not guess and do not take part of it).
- **Event-driven cancellation**: long-running external processes and blocking IO register a
  cancellation action through `ctx.cancelRegistry.registerCallback(sessionKey, cb)` (with
  `ScopedRegistration` RAII auto-unregister and protection against dangling callbacks), which stops
  them immediately.
- **Follow the three hard rules**: no mutable global/static state; keep instance state behind
  `user_data`; cache interface table lookups in the instance context.
- **Component failure reporting**: failures while initializing external resources (MCP, skills,
  memory) are recorded in `appendComponentInfo.failedComponents` so the client can show details.
- **Reuse `cxx_utilxx_base` / `cxx_utilxx`**: built-in plugins use
  `find_package(cxx_utilxx_base|cxx_utilxx)` plus
  `target_link_libraries(PRIVATE cxx_utilxx_base_static|cxx_utilxx_static)` (third-party plugins only
  need the pure C ABI headers).
- **Platform support**: each plugin's `CMakeLists.txt` gates its supported platforms through the
  `gate` function in `plugin_platform_support.cmake`.

See [plugins.md](design/plugins.md).

## 4. Debugging and Logging

- Use `XX_LOG*` (see `agent/third_party/cxx_utilxx_base/include/utilxx_base/log.h`) instead of
  `std::cout` / `std::cerr` so TUI output is not disturbed.
- `TUILogSink` feeds the log panel on the right; `TestWarnErrorLogSink` writes Warn/Error to stderr in
  tests.
- Prefer `agentxx::util::catchError` / `catchErrorAsync` (they let
  `neograph::graph::CancelledException` / `NodeInterrupt` through); do not use `catch (...)` in
  coroutines, which would swallow cancellation.

## 5. Network and Reconnect Testing

You can cut the network at runtime with a proxy such as `clash` to test automatic reconnect and
incremental replay:

```sh
export http_proxy=http://127.0.0.1:7980
export https_proxy=http://127.0.0.1:7980
agentxx tui
# Close the agent connection on the clash "Connections" page and watch reconnect,
# Hello(lastSeq/tailHash) and Delta de-duplication.
```

## 6. Strings and Paths

- Prefer `std::string_view` over `const std::string&`.
- Resolve paths through `toCurrentSystemAbsolutePath` / `normalizePermissionPath` in `string_util`
  (`~/` and `${VAR}` expansion, `unix/windows/auto` normalization). Always get the session working
  directory from `AgentContext::getSessionWorkDir(sessionId)`.

## 7. Build Speed and Troubleshooting

- Debug builds enable `ccache`, `mold`/`gold`, PCH and multiple sources per compiler invocation by
  default; see [build/linux.md](build/linux.md) for the switches.
- On a compiler ICE, retry or clear caches (`echo 3 > /proc/sys/vm/drop_caches`) first; only then
  investigate the code.
- Windows incremental builds are easily broken by three things: vcpkg user-wide integration,
  `/FS` `/MP`, and the lack of parallel compilation inside one project. See the "incremental builds"
  section of [build/FAQ.md](build/FAQ.md).
- Plugin dynamic libraries are not produced by the top-level build; build the plugin targets
  separately (see [build/FAQ.md](build/FAQ.md) and `agent/script/build_plugins.{ps1,sh}`).
- After changing a header under `agent/lib/include/`, building only the inner test/client build
  directories uses the previously installed headers; either build the top-level directory or run
  `cmake --install` first (see [build/FAQ.md](build/FAQ.md)).

## 8. Checked Modules and Formal Checks

The control state machines live in `agent/lib/include/agentxx/verify/` and
`agent/lib/src/verify/`, with the same names and meaning as the Lean models in
`agent/test/lean/AgentxxVerify/`; see [design/verification.md](design/verification.md).

- Changing the state or a transition of a checked module: change the Lean model and proofs too,
  then run `agent/script/lean_check.ps1` to regenerate the test vectors, or `lean_check.sh` on
  Linux and macOS; add `-Check` to verify them without writing files.
- `agentxx_test state_machine` replays the test vectors and runs the targeted cases;
  `agentxx_test boundaries` checks module boundaries and that the token factory stays out of
  product code.
- ESBMC bounded check: `agent/script/esbmc_check.ps1`, exit code 2 when ESBMC is not installed.
- Integration points such as `Session`, `PluginManager` and `EventHub` call a checked module and
  only log when the result code is not `Ok`; existing behaviour does not change.