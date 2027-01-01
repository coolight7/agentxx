# Agentxx

[Github agentxx](https://github.com/coolight7/agentxx)

- **README.md**: [中文 zh-cn](/README.md) | [English en](/docs/en/README.md)

> Translation status: partially synchronized with README.md (2026-12-01). The Chinese README is the
> source of truth; the feature list, introduction and measurement tables below follow it, while some
> detailed roadmap items may lag behind.

```text
 █████╗  ██████╗ ███████╗███╗   ██╗████████╗    ██╗       ██╗   
██╔══██╗██╔════╝ ██╔════╝████╗  ██║╚══██╔══╝    ██║       ██║   
███████║██║  ███╗█████╗  ██╔██╗ ██║   ██║    ████████╗ ████████╗
██╔══██║██║   ██║██╔══╝  ██║╚██╗██║   ██║    ╚══██╔══╝ ╚══██╔══╝
██║  ██║╚██████╔╝███████╗██║ ╚████║   ██║       ██║       ██║   
╚═╝  ╚═╝ ╚═════╝ ╚══════╝╚═╝  ╚═══╝   ╚═╝       ╚═╝       ╚═╝   
```
- An AI Agent implemented asynchronously with C++ coroutines; it compiles to a `single executable` or a `dynamic library` and runs directly. The memory footprint and binary size are small, it does not need heavy dynamic libraries, Python or JavaScript, and it runs well on ordinary phones and computers.
- Designed to be embedded into applications to provide high-performance agent capabilities, alongside an out-of-the-box CLI / TUI Code Agent. GUI clients are planned to be supported by [Lumenxx](https://github.com/coolight7/lumenxx-docx), together with audio/video processing, automation control and other specialized agents.
- Measured: a single turn ran autonomously for `24+ hours and consumed more than 1 billion tokens` and completed reliably. Agentxx takes part in developing its own codebase and has been used on C/C++, Flutter, Python and Web projects.

- [Download](#download)
- [Screenshots](#screenshots)
- [Features](#features)
- [Compatibility](#compatibility)
    - [Cross-Platform Support](#cross-platform-support)
    - [Binary Size and Dependencies](#binary-size-and-dependencies)
- [Roadmap & Planned Features](#roadmap--planned-features)
    - [Core Modules](#core-modules)
    - [Prompt Training](#prompt-training)
    - [Plugin Support](#plugin-support)
    - [FFI Dynamic Library Interface](#ffi-dynamic-library-interface)
    - [Capabilities](#capabilities)
    - [Testing](#testing)
- [Directory Structure](#directory-structure)
- [Compilation](#compilation)
- [Configuration & Running](#configuration--running)

## Download

- Download the latest archive from [Releases](https://github.com/coolight7/agentxx/releases), extract it and start using it. See [Configuration & Running](#configuration--running) for startup options.

## Screenshots

| | |
|---|---|
|![Home](/resource/doc-src/image-1-zh-cn.jpg)|![Message list](/resource/doc-src/image-2-zh-cn.jpg)|
|![Plan state diagram](/resource/doc-src/image-3-zh-cn.jpg)|![Tool-specific rendering](/resource/doc-src/image-4-zh-cn.jpg)|
|![Attachment picker](/resource/doc-src/image-5-zh-cn.jpg)|![Settings](/resource/doc-src/image-6-zh-cn.jpg)|

> The screenshots show the Chinese UI.

## Features
- **Small size, low memory, high performance**: C++ coroutine implementation with a small binary and low memory use; coroutine network and file I/O do not block; optional hardware acceleration libraries such as Hyperscan can be added.
- **Plugin support**: an async C ABI plugin interface with broad compatibility; native plugins can be written in C, C++ or Rust. JavaScript plugins are loaded through the C++ QuickJS plugin. Built-in C++ plugins:
    - file I/O, command execution, codegraph, CPU/GPU/RAM information, screen capture, mouse text-selection event streams;
    - `chatbot`: connects to QQ private and group chats, replies automatically and has the full agent toolset (file I/O, command execution, ...).
- **Async event notification and background work**: the model registers event waits; when an event fires it is inserted into the context to notify the model, so plugins can implement responses to external events. The model can start tools or subagents in the background, keep working, and later wait, query or cancel, optionally having the result inserted into the context automatically.
- **Multiple agents**: the model can start several subagent sessions and receive their results asynchronously while the main session continues.
- **FFI support**: load the libagentxx dynamic library into your project to extend agent capabilities with high performance; existing plugins still load.
- **Cross-platform**: Windows / macOS / Linux / Android / iOS, with extra Windows compatibility work for encoding conversion, pwsh and cmd. Under WSL you can run Windows commands, launch Windows programs and convert file paths automatically.
- **Rich tools**: file I/O, command-line execution, task planning, codegraph parsing and more, composable at build time and run time; automatic correction of LLM argument types and character encodings.
- **UI and agent can be separated**: built-in TUI, CLI, GUI integration, WebSocket API, FFI calls, and dynamic/static embedding. Supports a single process or separate processes for the UI and the agent WebSocket server.
- **Multimodal**: the TUI can attach images, audio and video files; when the TUI and the agent run on different devices, files from both devices can be selected.
- **Automatic interruption and error handling**: long-running stability, network retries, dynamic timeouts, role-order checks and fixes in the message context, automatic encoding repair, retry on empty responses, and repeated tool-call detection.
- **Data safety**: Agentxx is fully open source and does not upload your data, add watermarks or scan your disks. Built-in prompts ask the model to use plain wording and normal developer terms (see the [writing style](design/writing-style.md)). With a local LLM it can run fully offline. Agentxx cannot vouch for the behavior and data safety of external LLM APIs, proxies, plugins or MCP servers; review them before use.

## Compatibility
### Cross-Platform Support
- Can be compiled into standalone executables or dynamic libraries without extra dynamic dependencies, relying only on basic system libraries.
- Supported operating systems:

| Status | System | Notes |
|---|---|---|
| ✅ | Windows 10+ | MSVC native build / cross-compiled on Linux |
| ✅ | Linux | Under WSL, additionally supports running Windows programs and commands directly |
| ✅ | Android 5.0+ | Cross-compiled on Linux |
| ✅ | macOS | arm64 / x86_64 with clang, including cross compilation |
| ✅ | iOS 16.4+ | arm64 library and plugins build (no TUI/tests); runtime not yet verified on device |

### Binary Size and Dependencies
- Both the executable `agentxx` and the shared library `libagentxx` statically link dependencies where possible to minimize dynamic library requirements. Symbol visibility control and pruning are applied during build.
- Default compilation optimizations favor performance. For minimal binary footprint, optional dependencies like Hyperscan / Boost.Process can be omitted and `-Os`/`-Oz` optimization flags applied.
- The measurements below reflect `Release compilation favoring performance, including all optional dependencies such as Hyperscan` (LTO on, mimalloc off). Windows figures were measured on `Date: 2026/11/29, commit: 24144189` (Windows 10.0 build 26200 / Ryzen 5 5600G 6C12T / 52 GB / MSVC 19.51); Linux figures (memory and binary sizes) on `Date: 2026/11/29, commit: e169525e` (WSL2 Ubuntu 22.04 / 12 cores / 35.2 GB / GCC 16.1.0); Android binary sizes (arm64-v8a cross build, bundled zstd) on `Date: 2026/11/30, commit: cccd7308`; macOS arm64, macOS x86_64 and iOS arm64 figures on `Date: 2026/11/30, commit: edb4b440` (the benchmark gained a Mach based macOS sampler, see `resource/history/release-3arch-bench/`).
- **Memory footprint** (Windows; real TUI thread + 5 common plugins loaded out-of-process: `agentxx_filesystem`, `agentxx_execute_command`, `agentxx_system`, `agentxx_websearch`, `agentxx_planning`; `agentxx_benchmark resource_real_tui` and `resource_tui_longctx` (module names as of that date; the resource scenarios have since been reworked, see `docs/zh-cn/design/benchmark.md` §1); figures use the Task Manager "Memory" column metric — **private working set**: private pages resident in physical memory, excluding shared DLL code pages):
    - If built with mimalloc, allocation gets faster (~10% on Windows, ~33% on Linux) but resident memory grows ~3x
    - **Long sessions do not grow with content**: 20 MB → 2 GB cumulative content (×102) and session store 27.9 MB → 2.14 GB (×78) keep in-memory content at 3.6 MB (0.18% of 2 GB); only three caps: server view tail window (400 messages; measured 303), client local window (100 messages), LLM context compaction at 75% of the model limit

| agentxx Target | Startup | 100K context | 200K context | Total 20M | Total 100M | Total 200M | Total 1G | Total 2G | No plugins | Notes |
|---|---|---|---|---|---|---|---|---|---|---|
| **Windows/TUI** | 4.5M | 8.9M | 11.4M | 25.7M | 28.4M | 28.4M | 26.4M | 31.0M | 3.2M | Task Manager "Memory" metric (private working set); startup = UI + 5 plugins ready before any turn, 100K/200K = token history injected (session store off), 20M~2G = cumulative content bytes (session store on, mean of two runs) |
| **Linux/TUI** | 4.3M | 9.5M | 13.4M | 27.1M | 27.6M | 27.6M | 27.7M | 27.7M | 3.6M | RES-SHR via `top` (memory the process holds exclusively; different metric from the Windows row); startup = UI + 5 plugins ready before any turn, 100K/200K = token history injected, 20M~2G = cumulative content bytes (session store on); from `agentxx_benchmark resource_real_tui` / `resource_tui_longctx` on a Release build (median of 3 runs / mean of 2 runs) |
| **macOS arm64/TUI** | 7.8M | 12.8M | 16.7M | 59.1M | 59.1M | 59.1M | 59.1M | 59.1M | 6.3M | Private pages: same metric as `top` RES-SHR, equal to `footprint`'s Physical footprint; Apple M1 |
| **macOS x86_64/TUI** | 8.1M | 14.7M | 20.5M | 79.9M | 85.3M | 85.3M | 103.9M | 103.9M | 7.5M | Same metric; run through Rosetta 2 on Apple Silicon, so translated code is included (native Intel would be lower) |
| **iOS arm64** | - | - | - | - | - | - | - | - | - | Library and plugins only (no TUI/tests/benchmark); no runtime measurements |

> Memory figures come from `agentxx_benchmark` sampling points: startup and 100K/200K from `resource_real_tui`, 20M~2G from `resource_tui_longctx` (turn by turn streaming plus injected view history, session store on, cumulative content includes the injected part). Those module names are the ones used at that time; the resource scenarios were later reworked into the six real-turn long-context modules listed in `docs/zh-cn/design/benchmark.md` §1. The macOS rows are sampled through Mach `task_info` (private pages = `TASK_VM_INFO.internal`); the older Windows/Linux rows keep their original metric, so absolute numbers are not directly comparable across systems.

- Executable & Shared Library Binary Sizes:

| System | agentxx | libagentxx | Compiler | Notes |
|---|---|---|---|---|
| **Windows** (2026/11/29) | 23.0 MB | 20.1 MB | MSVC 19.51.36260 / Visual Studio 18 2026 · x86_64 · /O2 + LTO | Recommend bundling MSVC runtime |
| **Linux** (2026/11/29) | 28.6 MB | 24.9 MB | GCC 16.1.0 · x86_64 · -O3 + LTO · --strip-all/--strip-unneeded | Recommend bundling libstdc++.so.6, libgcc_s.so.1 |
| **macOS arm64** (2026/11/30) | 24.9 MB | 19.9 MB | Clang 21.0.0 · arm64 · -O3 + LTO(thin) · strip -S -x | System libc++ is used; no extra runtime to bundle |
| **macOS x86_64** (2026/11/30) | 27.7 MB | 22.0 MB | Clang 21.0.0 · x86_64 · -O3 + LTO(thin) · strip -S -x | Cross build on Apple Silicon |
| **iOS arm64** (2026/11/30) | - | 19.8 MB | Clang 21.0.0 · ios-arm64 (minos 16.4, SDK 26.5) · -O3 + LTO(thin) · strip -S -x | Library and plugins only, linked into an app; the app's own signature applies on device |
| **Android** (2026/11/30) | 28.0 MB | 23.3 MB | NDK-r29 · Clang 21.0.0 · android-21-arm64-v8a · -O3 + LTO · --strip-all/--strip-unneeded | Recommend bundling libc++_shared.so (1.3 MB) |

- Built-in Plugin Shared Library Sizes (`-` indicates unsupported on this platform; the macOS/iOS columns were measured on 2026/11/30, the other columns on 2026/11/29~30):

| Plugin | Windows (.dll) | Linux (.so) | macOS arm64 (.dylib) | macOS x86_64 (.dylib) | iOS arm64 (.dylib) | Android (.so) | Notes |
|---|---|---|---|---|---|---|---|
| agentxx_chatbot | 7.2 MB | 7.9 MB | 7.3 MB | 8.1 MB | 7.3 MB | 6.6 MB | QQ private/group chat bridge (messages, images, files) plus a sidebar bot panel |
| agentxx_codegraph | 37.8 MB | 39.3 MB | 38.1 MB | 38.4 MB | - | 38.3 MB | Code analysis & navigation to quickly locate symbol definitions and references |
| agentxx_computer_use | 686 KB | - | - | - | - | - | Provides tools for mouse and keyboard control |
| agentxx_execute_command | 2.2 MB | 2.3 MB | 2.0 MB | 2.2 MB | - | 2.0 MB | Bash / PowerShell command-line execution |
| agentxx_filesystem | 2.8 MB | 3.1 MB | 2.6 MB | 2.8 MB | - | 2.7 MB | File I/O: List / Read / Write / Edit / Glob / Grep |
| agentxx_javascript_engine | 2.0 MB | 2.2 MB | 1.7 MB | 1.9 MB | 1.7 MB | 1.9 MB | JavaScript execution engine allowing custom JS plugins |
| agentxx_llm_uncensored | 585 KB | 580 KB | 410 KB | 532 KB | 389 KB | 381 KB | Adds an extra system-prompt section (asks the model not to refuse normal requests; text is configurable via args.text) |
| agentxx_math | 701 KB | 723 KB | 512 KB | 635 KB | 492 KB | 482 KB | Mathematical computation tools |
| agentxx_planning | 1016 KB | 1.2 MB | 799 KB | 963 KB | 799 KB | 769 KB | Strategic Roadmap + Tactical Task Details two-level planning + Memo |
| agentxx_rag_search | 1.9 MB | 2.0 MB | 1.7 MB | 1.9 MB | 1.7 MB | 1.7 MB | RAG retrieval |
| agentxx_screen_capture | 726 KB | - | - | - | - | - | Captures screen image frames |
| agentxx_string | 2.0 MB | 2.1 MB | 1.8 MB | 2.0 MB | 1.8 MB | 1.9 MB | String processing and HTML-to-Markdown conversion |
| agentxx_system | 783 KB | 785 KB | 521 KB | 666 KB | 522 KB | 507 KB | System tool: retrieves local datetime |
| agentxx_system_monitor | 1.0 MB | 1.4 MB | 891 KB | 1.1 MB | - | 875 KB | Reads system CPU, RAM, and GPU utilization |
| agentxx_text_selection_monitor | 724 KB | - | - | - | - | - | Listens to system-wide text selection event streams |
| agentxx_websearch | 1.9 MB | 2.0 MB | 1.8 MB | 1.9 MB | 1.8 MB | 1.8 MB | Web search, download, and webpage-to-Markdown conversion |

## Roadmap & Planned Features
### Core Modules
- **Toolcall**
    - ✅ Automatic character encoding conversion of return values to UTF-8
    - ✅ Repetitive loop call detection on selected tools
    - ✅ Output interception: automatically compresses and saves truncated summaries to `agentxx_share_store` when exceeding length limits
    - ✅ Automatic type coercion (interconverting String, Array, Number) to enhance LLM tolerance
    - ⬜ Asynchronous / chunked streaming result retrieval based on `Event Streams`
    - ✅ filesystem (`Synchronous` / `asio io_uring / IOCP coroutine async` file I/O with timeout enforcement)
        - list (file/dir/recursive-dir/limit)
        - read (full / offset-limit)
        - write
        - edit
        - glob
        - grep (multi text/regex + multi-filepath)
        - Automatic Windows path translation under WSL environment
        - Automatic UTF-8 conversion when reading file content
        - ⬜ Preserve original file encoding when writing files
    - ✅ execute_command (`Synchronous` / `Boost.Process coroutine async` execution with timeout enforcement)
        - execute_bash_command
        - execute_windows_command (automatically enabled under WSL/Linux to execute Windows commands directly)
        - Timeout enforcement
        - Distinguishes stdout and stderr, auto-converting output encoding to UTF-8
    - ✅ web_search (asio coroutine async network requests)
        - web_search (built-in HTML to Markdown conversion, supports regular web search APIs)
        - web_fetch_url_markdown (HTML to Markdown)
        - web_fetch_url (raw response body)
        - ⬜ Subagent integration with external LLM search APIs
    - ✅ planning
        - Strategic Roadmap + Tactical Task Details two-level planning + Memo
        - Mermaid / stateDiagram-v2 state machine diagrams describing macro task flow
        - todos describing immediate granular next steps
    - ✅ RAG
        - ✅ Text splitting and chunking with default 20% adjacent chunk overlap
        - ✅ Splitting strategies:
            - Fixed-length chunking
            - Character-based chunking
            - Structural chunking (recursive splitting for oversized chunks)
            - ⬜ Semantic chunking
    - ✅ Agent session tools (`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`: run a message on an independent agent session, cancel the current turn, query state and pending interrupts; the same session can be continued)
    - `tool_skill_search` logic inlined as a lazy-retrieval template (not a standalone tool)
    - ✅ get_current_datetime (retrieves system timestamp, local time, and UTC time)
- ✅ **Tree-Messages**
    - agentxx_share_store (allows storing and retrieving variables across LLM messages, skills, and tools)
        - Supports `offset` / `limit` paginated text reading (only for `opt` = `get`)
        - Automatically offloads pruned messages to `agentxx_share_store` during context compaction
        - Automatically intercepts tool/subagent outputs; large responses are stored in `agentxx_share_store` with summary and ID left in context
    - Message branching, supporting historical message edits and model regeneration
    - Multi-session management and session history
- ✅ **EventBus Event Stream**
    - Event registration and subscription mechanism notifying subscribers upon trigger
    - Preset features:
        - Interruption handling
        - Timed notifications
        - Periodic delayed loop notifications
    - ⬜ Asynchronous task completion notifications for LLM tasks
    - ⬜ Chunked streaming output for task results
    - ⬜ External application notifications and data insertion
- ✅ **Interruption and Recovery**
    - Powered by the `Event Stream`, supports initiating interruptions within Nodes or toolcalls, awaiting user response, and resuming execution. Reruns pre-interruption node logic without repeating successfully completed toolcalls.
    - Supports multiple simultaneous toolcall interruptions, and iterative `Interrupt - User Response` rounds.
    - Human-in-the-Loop (HITL) support with customizable handlers (built-in confirmation prompts, arbitrary user inputs, etc.).
    - Supports user-initiated execution cancellation.
- ✅ **Permission Control** (`PermissionMiddleware`)
    - Built atop `Interruption and Recovery`. Intercepts tool invocations before execution to allow, deny, or trigger an interactive user prompt.
    - Built-in file read/write permission rules.
    - ⬜ Sandboxed execution for Shell and File I/O.
- ✅ **Exception Handling and Auto-Retry**
    - Automatic parameter type conversion in Toolcalls (String, Array, Number).
    - Automatic retry on Toolcall / LLM nodes with configurable retry counts.
    - On node exceptions, automatically determines whether to retain generated messages and repairs context role sequence.
    - Validates and fixes role ordering and content at the start of each turn.
    - Ensures correct order of execution and error propagation across Middlewares.
- ✅ **Agent Session (Sub-Agent)**
    - The model uses `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` to start or continue an independent agent session (isolated context, template picked by `agent_type`, default registered `agent_task`).
    - Sessions are held by the host session registry: a running session accepts more messages (injected before the next model call), cancelling only stops the current turn without clearing the queue, idle sessions are reclaimed after 5 minutes and at most 5 are kept.
    - Concurrent toolcalls can drive several agent sessions at once; background runs go through `agentxx_async_run`.
- ✅ **Middleware**
    - Hierarchical stack interception: Executes `start` in order, pushes corresponding `end` onto stack, and unwinds stack upon completion: `agentCallStart`, `agentCallEnd`, `modelCallStart`, `modelCallEnd`, `toolCallStart`, `toolCallEnd`.
    - Actual stack: SubagentManager → Summarization → Permission → Skill → MemoryFile → LogPrint.
- ✅ **Context Compaction** (`SummarizationMiddleware`)
    - Token usage tracking / heuristic estimation; initiates automatic compaction at configured thresholds.
    - Tool-specific compaction handlers:
        - Prunes obsolete historical messages (filesystem I/O, planning state, share_store variables).
    - Offloads critical long messages to `agentxx_share_store` instead of lossy compression, retrievable on demand.
    - LLM-assisted summarization of the whole context: the request carries the full context (system + all messages) plus a compaction instruction, and the sub-agent decides what must be preserved (the template asks it to carry the latest turns, the in-flight action and the next step into the summary). The context is replaced by `system | user notice | assistant summary` — no verbatim tail is kept, and thinking beyond the newest message is dropped.
- ✅ **Memory and Context Management**
    - ✅ Custom YAML configuration for loading Memory files.
    - ✅ SQLite persistence for session context and recovery after process restarts.
    - Summarized shared memory.
- ✅ **Skill Support** (`SkillMiddleware`)
    - Directory scanning, metadata collection, file inspection via `filesystem`, and execution via `execute_command`.
- ✅ **MCP Support**
    - Broad protocol compatibility (2024-11-05 ~ 2026-07-28).
    - MCP Client:
        - Namespace isolation
        - Configurable timeout limits
        - HTTP / stdio transports
    - MCP Server:
        - ⬜ CodeGraph
        - ⬜ Websearch
- ⬜ **A2UI Support**
    - Unified client plugins utilizing A2UI data structures.
- ⬜ **Self-upgrade**
    - Autonomous loop to evaluate and refine system prompts and tool descriptions.
    - Automated testing.
    - Idle-time optimization of skills and prompts.
- ✅ **LLM API Integrations**
    - OpenAI API
    - OpenAI Responses API
    - Anthropic API
    - Captures reasoning/thinking tokens, echoes Thinking content, supports encrypted Thinking messaging.
    - Configurable `BaseUrl`, `ApiKey`, `ModelName`, and `ExtraConfig`.
    - Broad schema compatibility, empty response checks, and automatic retries.
- ✅ **Custom Configuration**
    - Loads configuration from `agentxx-config.yaml` and `.env` at startup.
    - YAML configuration supports configuring Memory, MCP, Skills, and Plugins.
    - Decoupled System / Tool Prompts into standalone configs to facilitate customization and `Self-upgrade` tuning.
- ✅ **Network Timeouts & SSL Verification**
    - Configurable connection timeouts and dynamic timeouts (dynamically calculated based on payload size and streaming chunk intervals).
    - Option to disable SSL verification.
- ✅ **Queued User Input**
    - Server-IO user input queue; automatically feeds pending inputs once the active turn completes. Client UI can trigger immediate interruptions to inject messages.

### UI
- ⬜ GUI
- ✅ TUI: `agentxx tui`
    - Client / plugin architecture.
    - Light and Dark themes.
    - Local pagination for message histories and session lists.
    - Displays thinking process, streaming text, Markdown formatting, and state diagrams.
    - Configurable streaming render modes for thinking blocks (single-line tail clipping vs. auto-expanded full view, folding upon completion).
    - Displays LLM token speeds, latency, and turn finish timestamps.
    - Configurable animation levels.
- ✅ CLI: `agentxx stdio`
    - Primarily intended for auxiliary debugging and testing.

### Server
- ✅ MCP Server
- ✅ ACP Server
- ✅ A2A Server

### Prompt Training
- System and tool prompts substantially impact LLM performance, especially for local small models. The `Prompt Training` module is tailored to optimize prompts for specific models.
- Through cyclical multi-turn `Generate -> Evaluate -> Refine` loops, custom prompts are trained for targeted models and dynamically loaded at runtime based on `ModelName`.
- ✅ Implemented cyclical prompt training workflow.
- ⬜ Train general-purpose prompt suites + model-specific prompt adaptations.
- ⬜ Dynamic loading based on `ModelName`, falling back to default prompts when unmatched.

### Plugin Support
- ✅ C/C++ plugin support allowing extensible modifications to both Agent and Client UI. See [Plugin Development Documentation](/docs/en/design/plugins.md); [Built-in Plugins](/agent/plugins/); [Example Plugin](/agent/plugins/example_plugin/).
    - Can be compiled either as standalone dynamic shared libraries or statically embedded into `libagentxx`.
    - High compatibility achieved via pure C APIs, COM-style querying, explicit 8-byte structure alignment, fixed-width integer types (`int32_t`, `int64_t`), unified calling conventions, and passing structs by pointer rather than value. This ensures runtime compatibility across different compilers, standard library implementations, and dependency versions; validated by mixing Debug/Release binaries of `agentxx` with plugin dynamic libraries.
    - Native asynchronous interfaces supporting cooperative non-blocking coroutine execution between host and plugins within a single thread without locking.
- Multi-Language Plugin Ecosystem:
    - Modelled after `agentxx_javascript_engine`, execution engines can be built as plugins. New plugins can depend on the engine to execute code snippets at runtime, or directly invoke host-installed `nodejs`, `python3`, etc.
    - ✅ `agentxx_javascript_engine`: C++ plugin offering JS plugin extensibility. [JS Plugin Example](/agent/plugins/example_js/).
    - ⬜ `agentxx_python_engine`
- ✅ `agentxx_codegraph`:
    - Code symbol parsing, indexing, and lookup.
    - Saves analysis indices to SQLite.
    - Configurable inclusion/exclusion directories.
    - Automatically respects `.gitignore` rules and `.gitmodules` submodules by default (`use_gitignore` configurable).
- ✅ `agentxx_system_monitor`: Reads CPU, RAM, GPU, and VRAM utilization on Windows, Linux, and macOS (PDH/DXGI, `/proc` + sysfs, and mach `host_statistics` + IOKit `IOAccelerator` respectively; on Apple Silicon unified memory the VRAM figures use the shared-memory view).
    - Tool: `get_system_core_info`.
- ✅ `agentxx_screen_capture`: Screen frame capture using DXGI / GDI.
- ⬜ `agentxx_audio_stream`: Captures system audio output, target process audio, and microphone input.
- ✅ `agentxx_text_selection_monitor`: Listens to system-wide text selection events across applications and browsers.
- ✅ `agentxx_computer_use`: Mouse and keyboard control on Windows.
- ⬜ PaddleOCR (image-to-text extraction).
- ⬜ SD.cpp (image and video generation).
- ⬜ FunASR (speech recognition).
- ⬜ Qwen3-TTS (text-to-speech).

### FFI Dynamic Library Interface
- ✅ [FFI C API Symbols Export](/agent/ffi/); [Design Document](/docs/en/design/ffi.md); [Examples](/agent/example/ffi/).
- Allows other programming languages to invoke `libagentxx` to create agents, run sessions, and manage tools via SDK wrappers or direct dynamic library loading (`dlopen` / `LoadLibrary`).
- Language SDKs:
    - ✅ Flutter / Dart; [SDK](/agent/ffi/dart/); [Example](/agent/example/ffi/dart/).
    - ⬜ JavaScript
    - ⬜ Python
- Difference between Plugins and FFI: With Plugins, Agentxx is the host process that loads third-party plugins and invokes them at specific lifecycle hooks. With FFI, the third-party application acts as host, embedding Agentxx as an AI engine library.

### Capabilities
- ✅ **Mouse & Keyboard Automation**
    - Implemented via `agentxx_computer_use` plugin.
- ⬜ **Translation / Selection Translation**
    - Screen text OCR, allowing copy, analysis, and translation.
- ⬜ **Visual Grounding & Content Annotation**
    - Generates interactive prompt points over images linking to annotations or expanded explanations.
- ⬜ **Commentary / Danmaku Generation for Media**
- ⬜ **Image & Video Generation**
    - Prompt enhancement via LLM, automated output verification, and prompt iterative refinement.
- ⬜ **ASR / TTS**
- ⬜ **Lyric Synchronization**
- ⬜ **Live2D / 3D Model Motion Control**
- ⬜ Compile selected extensions into standalone executables to support WSL integration.

### Testing
- Agent Core Reliability Tests:
    - ✅ Preserves context role ordering and message integrity across node interruptions and exceptions.
    - ✅ UTF-8 validation and auto-repair.
    - Crash recovery on sudden termination and restart:
        - ✅ Resumes interruption handlers and execution from interrupted nodes.
        - ✅ Automatically repairs role ordering in message history.

## Directory Structure
- For detailed architecture, see [design](/docs/en/design/index.md).
- `agent`:
    - C++ Agent implementation.
    - Modular extensions, AI inspection, and regression tests built on core framework.
- `agent/script`:
    - Build scripts for verified platforms. See [Build Guides](/docs/en/build/).
- `agent/lib`: libagentxx
    - Core library containing toolcalls, nodes, middlewares, etc., cleanly decoupled for embedding.
- `agent/client`: agentxx
    - Executable client powering CLI, TUI, and server initialization.
    - `agent/client/include/agentxx-client/io`: Implements stdio and TUI Agent invocation.
    - `agent/client/include/agentxx-client/train`: Prompt training module.
- `agent/plugins`:
    - Built-in plugins.
- `agent/ffi`:
    - FFI symbol exports for `libagentxx` shared library integration.
- `agent/example`:
    - Examples and demos.
- `agent/test`: agentxx_test
    - Test suites.
- `agent/third_party`:
    - `neograph`: Graph execution engine.
        - [Original Repository](https://github.com/fox1245/NeoGraph)
        - [Fork & Modifications](https://github.com/coolight7/NeoGraph):
            - Toolcall: Defaulted to asynchronous execution; enabled concurrent execution; added `thread_id` parameter; added async support to `McpTool`.
            - `NodeInput`: Allowed modifying state to manipulate message contexts.
            - `ChatMessage`: Added modification history tracking for message edits and model regeneration.
            - `LLMCallNode`: Skips injecting redundant system messages when one is already present.
            - `GraphState`: Added `overwrite` method for mandatory variable assignment.
    - `codegraph-cpp`: Code and Markdown relationship parser.
        - [Original Repository](https://github.com/plutoaac/codegraph-cpp)
        - [Fork & Modifications](https://github.com/coolight7/codegraph-cpp):
            - Expanded parsing from C++/Python to 20+ languages and formats including JS, TS, Dart, Rust, Go, Java, Kotlin, Bash, and Markdown.
            - Added Windows build and runtime support.
    - `Regex Engine Support`: Selectable via CMake configuration:
        - Hyperscan: Supported on x86 Windows / Linux.
        - std::regex: Fallback.

## Compilation
- C++ Standard: Requires C++26+.
- Recommended Compilers:
    - Linux: GCC 16.1. (Certain coroutine functions caused compiler ICE with GCC 13.2).
    - Windows: MSVC / Visual Studio 2026. (Older versions like VS 2022 unverified).
- For users in mainland China, using a proxy/VPN is recommended as some steps require downloading GitHub repositories.
- Clone repository and submodules:
```sh
git clone https://github.com/coolight7/agentxx
cd agentxx
git submodule update --init
```
- Verify dependencies in `{PROJECT_ROOT}/agent/third_party/`. If empty, rerun `git submodule update --init`.
- Install codegraph-cpp dependencies:
```sh
cd {PROJECT_ROOT}/agent/third_party/codegraph-cpp
npm install --legacy-peer-deps
```
- Select target build guide:
    - [Linux / WSL Executable / Shared Library (.so) / Static Library (.a)](/docs/en/build/linux.md)
    - [Android Shared Library (.so) / Static Library (.a)](/docs/en/build/android.md)
    - [Windows Executable (.exe) / Shared Library (.dll) / Static Library (.lib)](/docs/en/build/windows.md)
    - macOS: currently documented in Chinese only ([macOS 编译](/docs/zh-cn/build/macos.md))
- Developer docs: [Development Guide](/docs/en/develop.md) · [Architecture](/docs/en/design/index.md) · [Plugins](/docs/en/design/plugins.md)
- Generated Library Linking:
    - Shared library: `libagentxx` (Debug adds `d`: `libagentxxd`). Unified multi-platform naming, differing only in extensions (`.so`, `.dll`, `.dylib`).
    - Static library: `libagentxx_static` (Debug adds `d`: `libagentxx_staticd`). Unified naming across platforms (`.a`, `.lib`). Supports static linking of all dependencies to produce standalone executables like `agentxx` (verified on Linux and Windows). You can likewise statically link `libagentxx_static` and its static dependencies into your own application to eliminate dynamic library dependencies.
    - Builds default to shared `libagentxx` and static `libagentxx_static`, dynamically linking runtime libraries (libstdc++, libgcc, msvcrt `/MD` | `/MDd`).

## Configuration & Running
- Edit `agentxx-config.yaml` in `{PROJECT_ROOT}` to configure your model API credentials. Run `agentxx` from that directory.
- (Optional) Store API keys in `.env` in the same directory. Copy `.env.example` to `.env` and configure environment variables.
```sh
cd {PROJECT_ROOT}
# Edit agentxx-config.yaml
# Optional:
#       cp .env.example .env
#       Edit .env with your API keys

# client handles UI rendering and user I/O.
# server-io runs the agent-loop server, executing turns and invoking LLM APIs.
# agentxx can launch UI+server together, UI connecting to remote server, or server standalone.

# Single-process mode (Client + Server-IO in one process):
agentxx tui # Launches TUI interface + server-io
agentxx stdio # Launches CLI + server-io

# Separated processes via WebSocket:
# Useful for custom GUI clients connecting to the server.
agentxx server --host 0.0.0.0 --port 7007 --token passwd # Starts server-io
agentxx tui --agent ws://127.0.0.1:7007/agent --token passwd # Starts TUI client connecting to server-io
```

## LICENSE & THIRD_PARTY
- [MIT License](/LICENSE)
- Open source licenses of statically/dynamically linked third-party libraries apply according to their terms.
- Thanks to the following open source projects:
    - [boost](https://github.com/boostorg/boost)
        - asio
        - beast
        - process
        - exception
    - [codegraph-cpp](https://github.com/plutoaac/codegraph-cpp)
    - [curl](https://github.com/curl/curl)
    - [fmt](https://github.com/fmtlib/fmt)
    - [FTXUI](https://github.com/ArthurSonzogni/FTXUI)
    - [glob](https://github.com/p-ranav/glob)
    - [html2md](https://github.com/tim-gromeyer/html2md)
    - [hyperscan](https://github.com/intel/hyperscan)
    - [iconv](https://www.gnu.org/software/libiconv/) | [libiconv-native](https://github.com/hesphoros/libiconv-native)
    - [liburing](https://github.com/axboe/liburing)
    - [MarkdownFTXUI](https://github.com/coolight7/MarkdownFTXUI)
    - [NeoGraph](https://github.com/fox1245/NeoGraph)
    - [OpenSSL](https://www.openssl.org/)
    - [simdjson](https://github.com/simdjson/simdjson/)
    - [sqlite3](https://github.com/sqlite/sqlite) | [sqlite3-cmake](https://github.com/sjinks/sqlite3-cmake)
    - [uchardet](https://www.freedesktop.org/wiki/Software/uchardet/)
    - [yaml-cpp](https://github.com/jbeder/yaml-cpp)
    - [zlib](https://github.com/madler/zlib) | [zlib-ng](https://github.com/zlib-ng/zlib-ng)
