# Implementation Notes

> Translation base: docs/zh-cn/design/implementation-notes.md (2026-12-01).

This page collects implementation details that are easy to get wrong and do not fit into the
design documents. Read the matching section before changing related code.

## 1. Coroutine Frame Size

With MSVC and whole-program LTO, an outer coroutine frame adds the size of every `co_await`ed inner
coroutine frame again (the inner frames are still allocated separately), so an MB-sized frame
doubles along the call chain. Measured: the 2.5 MB frame of `AgentRunner::run` is roughly the two
inner engine frames (825 KB + 1.66 MB) plus its own, while only the first 64 KB of the frame is used
densely (the scanning script is in [benchmark/2026-09-28_c957b504-windows.md](../../zh-cn/design/benchmark/2026-09-28_c957b504-windows.md) section 13).

Break inlining where needed when writing "heavy" coroutines:

- If you own the source: add `AGENTXX_NOINLINE` (`__declspec(noinline)`, defined in
  `agent_runner.h`).
- If you cannot change the callee (third-party library): wrap the call in a **non-coroutine
  noinline forwarding function** (the wrapper itself has no frame, see `engineRunStreamAsync` and
  friends in `agent_runner.cpp`).

## 2. Structured Bindings and a GCC Warning

GCC 16 with `-O3` wrongly reports structured bindings inside coroutines as
`-Wmaybe-uninitialized` (`auto [a, b] = co_await ...`, and also non-await forms such as
`auto [a, b] = makePair(...)`). The warning points at the end of the function, at the anonymous
object behind the binding. `-O0` does not report it; it only appears in optimized builds.

Replace such bindings with a named variable and take the members one by one:

```c++
auto v = co_await ...;      // or auto v = makePair(...);
std::get<0>(v);             // same for v.first / v.second
```

## 3. Coroutine Closure Lifetime

Always pass a **callable object** to `asio::co_spawn` / `TaskScope::spawn`:

```c++
asio::co_spawn(ex, [ctx]() -> asio::awaitable<void> { ... }, asio::detached);  // correct
// asio::co_spawn(ex, [ctx]() -> asio::awaitable<void> { ... }(), ...);        // wrong
```

Do not pass the awaitable produced by a named lambda either. A lambda coroutine frame stores only a
pointer to the closure, not a copy. A temporary closure is destroyed at the end of the statement,
while the coroutine may resume later (detached background work is the obvious case: the caller
returns while the task keeps running), so touching captured variables is a use-after-free.

ASan reports heap-use-after-free. The background tool body path is covered by
`test_tool_closure_lifetime` in the `async_tools` module; the rule matches the spawn note in
`task_scope.h`.

## 4. Two Forms of Plugin Table Calls

Plugin code uses only two forms:

- **asio async operation**: `xxxAsync(...)` (the kit wrappers `tableOpAsync` / `sendInputAsync` /
  `openChannelAsync` / `submitAsyncWorkAsync` are all of this kind);
- **callback**: `tableOpCallback(ctx, start, done)`, used from synchronous functions that need a
  result.

All synchronous waiting primitives and blocking wrappers have been removed (`tableOpSyncWait` /
`tableOpBlocking` / `invoke_capability_blocking` / `call_tool_blocking` and the runtime `*Sync`
convenience forms). Nothing may wait on the plugin thread: kit entry points call
`refuseOnPluginThread` and return a failure with the reason.

`tableOpCallback`'s `user_data` must point to at least 8 bytes of real memory (the application reads
8 bytes through the pointer), so the implementation wraps the functor in a `Holder` with a `magic`
field. Passing `new Done(...)` directly with an empty functor allocates 1 byte and ASan reports
heap-buffer-overflow.

Plugin code is asynchronous or submits and returns: `finishLater(notify)` + `ctx.spawn(...)` +
`return later.provider()`, and every table call is `co_await`ed. When a mount keeps per-mount state,
return that state object (unmount receives it).

## 5. asio Objects and io_context Destruction Order

asio objects (especially `asio::experimental::concurrent_channel`, the two ends of
`ChannelAgentIOTransport`) must be destroyed before the io_context they belong to. Destroying a
channel calls `service_->destroy(impl_)`, and `service_` points into the io_context; when the
io_context dies first, that is a use-after-free.

On Linux the symptom is an occasional hang during shutdown (a thread stuck on the channel mutex) or
a glibc assertion abort (`pthread_mutex_lock.c:94: Assertion 'mutex->__data.__owner == 0' failed`).
On Windows it usually just reads stale memory that looks unlocked. Rules:

- Do not let a client endpoint be owned strongly by an object that outlives its io_context; use
  `weak_ptr` in callbacks such as `AgentContext::initNotifier` (`LocalHostRuntime` and the FFI
  runtime capture only a weak reference and clear the notifier in `finishMain` / `stopInternal`);
- Tear down explicitly in the order "both transport ends → endpoints → io_context"; do not rely on
  local variable destruction order;
- The asio objects of a `SessionRuntime` (`wakeChannel_` / timers / interrupt reply channels) must
  also die before the io_context: the driver coroutine frame holds the runtime strongly, so
  `HostEndpoint::~HostEndpoint()` calls `shutdownSessions()` and then `shutdownSessionsAndDrain()`
  (restart a stopped io_context, keep calling `poll_one()` until no session driver loop is running
  and no handler is ready, up to 5 seconds), ensuring the last runtime reference is released while
  the io_context is still alive; `~SessionRuntime()` only asserts `running_ == false` and no longer
  calls `stopImpl()`;
- Existing precedent: `mode_runners.cpp` calls `runtime->stop()`, waits for the driver loop to exit,
  and only then returns.

## 6. Windows Console State

Windows console state is **shared**, not per process. Any child process that calls
`SetConsoleOutputCP` (`chcp`, batch files, some native tools) changes the code page of the console
the parent runs on, and does not restore it. Once the code page changes, UTF-8 TUI output turns into
garbage and the width assumptions break (3 bytes of Chinese decoded as code page 936 take about 3
columns while FTXUI lays out 2), so lines overflow and wrap; the relative cursor positioning then
lands on the wrong row and the screen drifts down every frame.

Keep both layers of protection:

1. Do not let child processes share the console: `agentxx_execute_command` and the MCP client use
   `CREATE_NO_WINDOW` on Windows (`process_creation_flags<CREATE_NO_WINDOW>` from `boost::process v2`).
2. Check the output side: `ConsoleStateGuard::check()` in
   `agentxx-client/util/console_state.h` (at the start of every TUI frame and before every CLI
   output) restores the code page and required mode bits; the TUI additionally writes
   `consoleRealignSequence()` to clear the screen and realign from the origin.

Only check the bits that are definitely broken when missing (output VT processing; input VT input
plus window events). Do not check `ENABLE_LINE_INPUT` / `ENABLE_ECHO_INPUT` / WRAP: conhost keeps
the first two set after enabling VT input, so using them as the condition reports a problem every
frame and clears the screen constantly (the startup animation flickers).

## 7. SSE Connection Teardown

Existing constraints for LLM connections and SSE keep-alive:

- `connect_timeout` is the **total budget for DNS + TCP + TLS**, 30 seconds by default. It must be
  larger than the system SYN timeout (21 seconds on Windows). When it is shorter, a single lost SYN
  cancels the attempt and the second resolved address is never tried (it used to be 16 seconds, and
  on weak networks each attempt died at exactly 16.0 s).
- After the application-level end of an SSE stream (`[DONE]` / `message_stop` /
  `response.completed`), the HTTP layer keeps reading the chunked terminator in a background
  coroutine and only then returns the connection to the pool (`RequestConfig::sseFinishGrace`,
  1 second by default). Providers must not call any "delayed close" API.

Two hard constraints for teardown (otherwise they trip over each other):

1. The timer callback of that read must **not close the connection after the operation finished**.
   Once teardown ends, the connection may already be back in the pool and borrowed by the next
   request; a late `close` hands another request a locally closed socket and that request fails
   immediately with `bad_descriptor` (Windows text `提供的文件句柄无效` / `[system:10009]`, failing in
   8-50 ms with 0 bytes).
2. A connection whose teardown did not finish cleanly (timeout or read error) is never returned to
   the pool.

Covered by `test_http_client_sse_tail_timer_after_release` in the `http` module; see
`resource/history/llm-sse-pool-race/` and `resource/history/llm-network-stability/`.

## 8. "Stuck on the llm Node for a Long Time"

The inter-chunk timeout `read_chunk_timeout` resets whenever a read receives bytes, so keep-alive
heartbeats from upstream or a gateway (SSE comments `: ping`, Anthropic `{"type":"ping"}`, empty
delta events) can keep it from expiring forever.

The added criterion is **semantic idleness**: `StreamOutputWatchdog` in `provider_common.h` counts
only parsed content, thinking and tool-argument fragments as progress. The limit comes from
`model.list[].output_idle_timeout` (seconds, 600 by default, 0 = disabled). When it expires, the
existing read-timeout path closes the connection and modelcall retries as a transport failure (error
text `LLM stream idle timeout: ...`). While waiting, one WARN is logged every 60 s (at most 8 per
request).

When adding streaming parsing to a provider, call `StreamProgress::noteOutput()` at every content,
thinking and tool-argument fragment; otherwise that provider only has heartbeats and is considered
"still waiting".

## 9. Retries and Summarization

LLM requests are **always retried**. A turn stops for two reasons only: cancellation, or reaching
`llm.max_retry`. Error classification (`agentxx/nodes/llm_error.h`) only decides the backoff delay;
it does not decide whether a request is worth retrying. Do not infer "context too long → summarize
then retry" from status 400/413 or a `context length` string.

Every retry re-runs the summarization decision: the retry loop in `modelcall` calls
`handle->onModelcallRunFunc` each time, so code that rewrites the context must invalidate the
trigger. After automatic or manual summarization writes the session, rewrite
`graphDataKey_LLMTokenUsage` to the token count of the summarized context. Otherwise the next
attempt still sees the old value, decides "still above 75%", and summarizes repeatedly in one turn.
When the cooldown branch triggers, only skip; do not reset `summarizationLastMsgCount`.

## 10. Test Helpers

- A few modules read source files to check themselves (`config_keys` scans keys in
  `client/src/config_loader*.cpp`, `boundaries` checks layering rules). The source root is provided
  through the build-time macro `AGENTXX_TEST_SOURCE_ROOT` (resolved by `sourceRootDir` /
  `sourceFilePath` in `test_framework.h`). Do **not** derive it from `__FILE__`: ccache
  normalization (`CCACHE_BASEDIR`) rewrites the path the compiler sees into a relative one, which
  makes `boundaries` skip silently and `config_keys` find 0 keys.
- Heap usage assertions (for example the render tree limit in `ftxui_text`) must use ASan's own
  allocation counter (`__sanitizer_get_current_allocated_bytes`) in ASan builds. Once ASan owns the
  allocator, `mallinfo2` / malloc zone / CRT live allocations cannot see its memory (they read 0).
- Assertions must not open dialogs in debug builds: `main` in `agent/test/test.cpp` sets the report
  mode of `_CRT_WARN/_CRT_ERROR/_CRT_ASSERT` to `_CRTDBG_MODE_FILE` + `_CRTDBG_FILE_STDERR`.
  Otherwise unattended test runs block on a modal dialog, and the MessageBox loads IME DLLs (with
  Sogou installed it has a heap-use-after-free in its window procedure, which makes ASan abort and
  hides the real assertion text).

## 11. Non-UTF-8 Text in Command Output

The raw bytes of command output are not always UTF-8. Two sources:

- The wrapper script of `agentxx_execute_command` starts by setting `[Console]::OutputEncoding` to
  UTF8, but when the command has a syntax error PowerShell fails during parsing and runs none of
  the script. `ParserError` is then written by PowerShell itself using the code page of the child
  console, which is GBK on a Chinese Windows.
- Native tools (`net` / `ipconfig` / `tasklist` / compiler diagnostics) write bytes in the code
  page and PowerShell forwards them unchanged.

Three layers handle it; dropping any one of them lets invalid bytes reach the model request:

| Layer | Where | What it does |
|-------|-------|--------------|
| Tool | `ensureUtf8Output` in `execute_command_impl.h` | valid UTF-8 untouched -> BOM-based conversion -> on CJK code pages convert by the system code page first -> one charset-detection guess -> invalid bytes become U+FFFD |
| Plugin adapter | `mapPluginOpResult` in `plugin_manager_adapters.cpp` | a plugin `result` may hold non-UTF-8 bytes; `autoConvertToUtf8WithFix` converts it (the `utf8Repair` step replaces bad bytes when detection fails) |
| Before the request | `modelcall.cpp` | `utf8Repair` per message plus the `Message.content is not utf8 available` log (the last check) |

Two things to keep in mind:

- Do not move the charset guess in front of the code-page step. Command output is mostly "a lot of
  ASCII plus a bit of local encoding", and uchardet often guesses wrong on such samples (in a real
  case it read GBK "中文测试" as KOI8-R and produced Cyrillic letters), while the code-page
  conversion is right there. Single-byte code pages (1252 and friends) are the exception: that
  conversion almost never fails, so trying it first would turn text in another encoding into
  garbage; the guess runs first there.
- Mixed encodings (code-page bytes inside UTF-8 text) cannot be fully restored: converting the
  whole block only guarantees a valid UTF-8 result, and the misread part stays garbled. To read
  correct Chinese, still switch the console decoding inside the command or write a file and read it
  back with an explicit encoding.

Contract of `autoConvertToUtf8`: **success means the text is valid UTF-8**. It used to return
success without checking any byte when the source and target encoding were both detected as UTF-8,
so invalid sequences passed through as "converted". It now validates the result and reports failure
without touching the text, leaving the caller to discard, retry with a code page, or repair.

Error text from system calls (`e.what()` / `ec.message()`) is another source: on Windows,
`FormatMessage` returns a narrow string in the system code page (GBK on a Chinese system).
Convert it with `utilxx_base::autoConvertToUtf8WithFix` (`string_util.h`): it runs the charset
detection of `autoConvertToUtf8` first and, when that fails, `utf8Repair` replaces the bad bytes
with U+FFFD, so the result is always valid UTF-8. All network error paths use it: the connect
stage, the notice about reusing the last known addresses and download errors in `http_client.cpp`,
send/receive and listen errors in `tcp.cpp`, and the errors and log lines of `net_hub.cpp`, so
neither the log nor the error text handed back to the caller is garbled any more.

Cost: the common case is a single linear scan. Measured on a debug build with 8 MB of text:

| Work | Time |
|------|------|
| valid UTF-8: one validity check (the fast path now) | 123 ms |
| valid UTF-8: uchardet + conversion before this change | 228 ms |
| GBK: code-page conversion + result check (now) | 307 ms |
| GBK: uchardet + conversion before this change | 30.5 s |

Valid output is faster than before (the uchardet pass on every output is gone) and local-encoding
output is two orders of magnitude faster, because uchardet is very slow on samples full of high
bytes. The plugin result adapter also calls `autoConvertToUtf8WithFix` once (its
`autoConvertToUtf8` step checks validity itself) instead of scanning for non-ASCII first. What
still scales with output size is the iconv conversion itself; the 30k-character truncation
happens after conversion, so a command that prints hundreds of MB is processed in full
(existing behaviour).

## 12. Upstream Image Input Accepts Only a Few Formats

Session `sess-a8a6ec72b7a8-28548-fd9be45d-0000` failed every LLM request after it read an
`image/bmp` picture:

```
API error (HTTP {"error":{"code":"server_error", ... }})
request failed: [invalid_request_error] Input should be a valid string
```

- The message has nothing to do with images (it is a pydantic check on some string field), so the
  log alone does not point at the attachment.
- Measured against the opencode gateway (`POST /responses` and `POST /chat/completions` behave the
  same):

  | Declared MIME | Result |
  |---|---|
  | `image/png` / `image/jpeg` / `image/gif` / `image/webp` | accepted |
  | `image/bmp` / `image/tiff` | HTTP 422 `Input should be a valid string` |
  | bmp bytes declared as `image/png` | accepted (the upstream looks at the content) |

  The trigger is the **declared MIME**, not the pixel content.
- The attachment is a Base64 data URL stored in the session context and resent every turn, so one
  such attachment keeps the whole session unusable.

Handling:

| Where | What it does |
|---|---|
| `prepareMediaAttachment` in `attachment_prepare.cpp` | reads a local file into Base64; asks `media.detect` when the MIME is missing; hands the file to the `media.prepare` plugin implementation to decide whether a conversion is needed |
| `toolcall.cpp` / `base_agent.cpp` | user attachments and tool-result attachments share one preparation function; the skip reason is written into the text the model sees |
| `agentxx_mediaxx` plugin | `media.prepare` uses ffmpeg to turn bmp/tiff into png and ogg/flac/m4a into mp3; the converted file goes into the session temp directory (interface table member `get_session_temp_dir`); when the library is unavailable it answers "no opinion" |

Current policy: the core no longer judges formats itself. Without a plugin the attachment is sent
as-is with the type and MIME derived from its extension -- a bmp/tiff still produces the failure
described above (the whole request is rejected). Install `agentxx_mediaxx` to support more formats.
Attachments already stored in old sessions are no longer repaired automatically.

Why the built-in `bmpToPng` is gone: it covered only the common BMP variants (RLE and embedded
JPEG/PNG were refused), and chunk lengths, CRCs and width/height inside a PNG are **big-endian**;
written little-endian, the unit test (whose own parser had the same bug) still passed while Pillow
reported `Truncated File Read` -- maintenance cost in the core, with less capability than ffmpeg.
big-endian.