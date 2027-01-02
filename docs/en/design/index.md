# Agentxx Comprehensive Architecture Design Document

> Translation base: docs/zh-cn/design/index.md (2026-12-19; Remote Communication section updated 2027-01-01 from the Chinese page).
> The Chinese page is authoritative; sections that changed after the base date are being synchronized.
> Not yet synchronized from the later Chinese revisions: the event hub / background work section and the agent session / internal delegation flow sections.


> Related docs: [design](index.md) (Architecture) · [plugins.md](plugins.md) (Pure C ABI Plugin Paradigm) · [ffi.md](ffi.md) (FFI Interface Design)
> (TUI and benchmark design docs are currently maintained in Chinese only: `docs/zh-cn/design/tui.md`, `docs/zh-cn/design/benchmark.md`.)
> (The control plane doc is currently maintained in Chinese only: `docs/zh-cn/design/control-plane.md`.)
> Translation status: the Chinese pages under `docs/zh-cn/design/` are the reference; this page
> may lag behind them (for example the memory / allocator section in `docs/zh-cn/design/index.md`).

## Table of Contents

- [Overview](#overview)
- [Features & Capabilities](#features--capabilities)
    - [Core Conversational Capabilities](#core-conversational-capabilities)
    - [Tool Invocations (ToolCall)](#tool-invocations-toolcall)
    - [Middleware System](#middleware-system)
    - [Event System](#event-system)
    - [Multi-Session & Concurrency](#multi-session--concurrency)
    - [Remote Communication](#remote-communication)
    - [Protocol Support](#protocol-support)
    - [Client UI](#client-ui)
    - [Training System](#training-system)
    - [Extension Capabilities](#extension-capabilities)
- [Usage Guide](#usage-guide)
    - [Compilation](#compilation)
    - [Running Tests](#running-tests)
    - [Configuration File](#configuration-file)
    - [Command-Line Usage](#command-line-usage)
    - [Using as a Library](#using-as-a-library)
- [Architectural Design](#architectural-design)
    - [Overall Architecture](#overall-architecture)
    - [Data Flow](#data-flow)
    - [Core Design Patterns](#core-design-patterns)
    - [Connection & Reconnection Mechanism](#connection--reconnection-mechanism)
- [Code Structure](#code-structure)
    - [Key Dependencies](#key-dependencies)
- [Appendix A: Core Data Models (conversation_types.h)](#appendix-a-core-data-models-conversation_typesh)
- [Appendix B: Plugin System v1 Key Concepts (See plugins.md)](#appendix-b-plugin-system-v1-key-concepts-see-pluginsmd)
- [Appendix C: Session Working Directory Multi-Source Fallback (AgentContext::getSessionWorkDir)](#appendix-c-session-working-directory-multi-source-fallback-agentcontextgetsessionworkdir)

---

## Overview

Agentxx is an AI Agent framework implemented in C++23, compiled with C++26/C17 standard options enabled. Core design objectives:

- **Cross-Platform**: Supports Linux x86_64 (including WSL extensions), Windows 10+ x86_64, and Android 5.0+.
- **Multi-Form Compilation**: Can be compiled as a standalone executable, dynamic shared library, or static library, depending only on basic system libraries.
- **High Concurrency**: Single-threaded / multi-coroutine interleaved execution across multiple sessions, requiring no thread locks.
- **Layered Decoupling**: Client handles UI rendering and user interaction; Agent (BaseAgent / CodeAgent) manages session execution, LLM API calls, and ToolCall execution.
- **Multi-Connection Modes**: Supports single-process client+agent (in-process Channel direct connection) and remote client connecting to an agent server over WebSocket.

---

## Features & Capabilities

### Core Conversational Capabilities

- **Multi-Turn Conversations**: Comprehensive multi-turn conversation management, maintaining dual message sets: `viewMessages` (append-only complete historical log) and `llmMessages` (compressible LLM context).
- **Streaming Output**: LLM responses are streamed as incremental Delta events (stream_begin / text_token / thinking_token / insert_message / update_message / stream_end plus the UI-state ops turn_start / turn_end / node_start / node_end / gen_status), with each Delta bearing a monotonically increasing `seq` for replay and synchronization. **The agent is the only writer of the view history**: message boundaries, text grouping, durations, default collapsed state and ids are all decided on the agent side; a client only keeps a copy (append text by id / upsert a whole row / drop the streaming item) and has no grouping or write-back heuristics left; tip rows and interrupt form rows are also written by the server and sent as insert_message / update_message, the client never builds local rows (see "Delta" below).
- **Multi-Model Support**: Dynamic per-session (`sessionId`) model switching at runtime, supporting OpenAI Chat Completions, Anthropic Messages, and OpenAI Responses (Codex) provider protocols.
- **Context Compaction**: `SummarizationMiddleware` automatically compresses historical messages when context approaches the model token limit, supporting tool call deduplication and truncation. The compaction result is written back to the session `llmMessages` immediately (and persisted during the next throttled flush), so a killed process does not lose it and does not re-compact in a loop after restart; compaction is mutually exclusive per session (manual vs. in-turn); the "Summarizing…" tip message is reused by its pending id, so an interrupt/resume does not append duplicates; once compaction ends the tip text is the result line (`Summarized LLM Context old->new/max · duration`) followed by a blank-line separated `[Result]` section holding the summary text written back to the context (only when an LLM compaction actually ran; the hard-truncate fallback appends nothing); the blank lines make `[Result]` its own line when the TUI renders the expanded tip as markdown (adjacent single newlines are merged into a space). Failure and cooldown handling: consecutive LLM failures are counted per turn (`graphDataKey_summarizationFailCount`) and fall back to a **hard truncation** (dropping the oldest messages by token budget) after 2 failures or at >= 95% token usage; "less than 2 new messages since the last compaction" is treated as a cooldown (`graphDataKey_summarizationLastMsgCount`) that skips redundant LLM compaction (avoiding a useless compaction subagent every turn); a manual compaction waits at most 2 minutes (so a stuck subagent cannot occupy the io thread forever — the timeout falls back to hard truncation); a single queued input (user message), as well as a next-step/inject injected input, reaching `userInputSummaryLimitLength` (default 8K characters, 0=disabled) is offloaded to share_store — the LLM context/request keeps only the leading excerpt plus a fetch hint (**the hint carries a handle such as `input:3`**; the model pages the rest back with `agentxx_share_store`), while display history and the turn echo keep the full original text; the judgement and hint format are shared with tool output compaction (`agentxx::util::offloadShareStoreIfOversized`).
- **Chain-of-Thought (CoT) Display**: Streams and renders LLM reasoning/thinking content in real time.
- **Node-Level Events**: `NodeStart`/`NodeEnd` events delineate execution lifecycles of Graph nodes, making progress tracking intuitive on the UI.

### Tool Invocations (ToolCall)

Rich suite of tools organized by functional categories. Core programming utilities (filesystem, command execution, web search, RAG retrieval, strings, system time, planning writes) have been refactored from library internals into **standalone plugins** (identical names and behaviors; see `agent/plugins/agentxx_*`), loaded dynamically via the YAML `plugins` section or compiled directly into `libagentxx` via `AGENTXX_PLUGIN_BUILTIN_LIST` (not embedded by default). The core library retains only `share_store`, `subagent`, `git_worktree`, and lazy-loading wiring (`ToolSkillSearchSubAgentTask` template, currently not registered as a standalone tool):

| Category | Tool | Description |
|---|---|---|
| **Filesystem** | `agentxx_filesystem_list` | Lists file and directory metadata (size, type, modification time), supporting recursive traversal and shell wildcards (`*`, `?`, `[...]`, `**`) in `path`: matched entries themselves are listed, and `recursive` expands matched directories as well. |
| | `agentxx_filesystem_read` | Reads text files line by line, supporting `offset`/`limit`; one call returns at most 2000 lines / 256 KiB (a larger result is refused with an error instead of being truncated — read in parts, or locate the wanted lines with grep first). |
| | `agentxx_filesystem_write` | Creates or overwrites text files. |
| | `agentxx_filesystem_edit` | Performs exact string replacement edits on text files (several places in one call via the `edits` array, applied in order; each item replaces the first match, and when any item does not match, nothing is written). |
| | `agentxx_filesystem_glob` | Searches files matching glob patterns (`type` filters by file type and accepts a string or an array of strings). |
| | `agentxx_filesystem_grep` | Searches file contents via literal text (`text_patterns`) or regular expressions (`regex_patterns`) (can search both simultaneously); `output_mode` is `files_with_matches` / `content` / `count` (count reports only the matched file and match totals). |
| | `agentxx_filesystem_move` | Moves or renames a file or directory (a move on the same filesystem, falling back to copy-then-delete across devices; an existing target needs `overwrite`). |
| | `agentxx_filesystem_copy` | Copies a file or directory (directories are copied recursively; an existing target needs `overwrite`). |
| | `agentxx_filesystem_remove` | Deletes a file or directory (deleting a directory requires `recursive`). |
| **Command Execution** | `agentxx_execute_bash_command` | Executes Linux shell commands with timeout enforcement (Linux / macOS); the plugin probes python/node availability + version at start and writes them into the tool prompt. |
| | `agentxx_execute_windows_command` | Executes Windows commands, defaulting to PowerShell (the plugin auto-probes pwsh/powershell at start and injects the executable name + version into the tool prompt), falling back to cmd.exe (Windows / callable under WSL). |
| | `example_js_execute_command` | Executes JavaScript code via the QuickJS interpreter (the JS equivalent of execute_bash_command; depends on `agentxx_javascript_engine` plugin). |
| **Mathematics** | `agentxx_math_calculate` | Mathematical expression parsing and evaluation (arithmetic, exponentiation, factorials, bitwise, logic, constants, trigonometric/hyperbolic/logarithmic/combinatorial functions, implicit multiplication). |
| **Network** | `agentxx_web_search` | Web search (DuckDuckGo / Model Search). |
| | `agentxx_web_fetch` | HTTP GET a page: `format` = `markdown` (default) converts it to Markdown, `raw` returns the response body as-is. |
| **Knowledge Retrieval** | `agentxx_rag_search` | Vector semantic similarity search across knowledge bases. |
| **Code Analysis** | `agentxx_codegraph_search` | Searches code symbols by name. |
| | `agentxx_codegraph_context` | Retrieves symbol definitions, callers, and callees. |
| | `agentxx_codegraph_callers` / `agentxx_codegraph_callees` | Forward and reverse call-graph tracing. |
| | `agentxx_codegraph_path` | Finds call-chain paths connecting two symbols. |
| | | 5 tools actually registered (search/context/callers/callees/path; the 6th count in the `loaded (6 tools)` log covers the client-side Info section, not an agent tool); registered only when configured in the YAML `plugins` section and compiled with `AGENTXX_ENABLE_PLUGIN_CODEGRAPH`. |
| **Planning** | `agentxx_planning` | Two-layer task planning (Mermaid state diagrams + Todo lists + Memo notes; dual-sided plugin: plans persisted to `{dataDir}/plans/{thread}.json`, publishes `plugin.agentxx_planning.planning` events, renders on the client via a type-level tool renderer (live + replayed history) plus runtime decor and an Info section, resubscribes to `agentxx.agent.host.client_attached` for re-attach self-healing). |
| **Agent Session** | `agentxx_agent_run` | Runs one user message on a new or existing agent session (empty `agentSessionId` = new; non-empty = continue on that session, loading it from the session store when it is not in memory); `agent_type` picks the template (built-in default `agentxx.agent_task`; templates come from the `AgentTypeRegistry`, built-in / code names are `agentxx.<name>`, plugin names are `plugin.<plugin name>.<name>`); `attachments` sends media files (paths or URLs, at most 5) with the message; waits for the turn containing the message to end and returns its result ending with `[agent session: <id>]`; sessions are held by the host session registry, idle ones are reclaimed after 5 minutes and at most 5 are kept |
| | `agentxx_agent_cancel` | Cancels the turn currently running on the agent session (only the current turn; the queue is set to paused and not cleared; the next `run` clears the pause) |
| | `agentxx_agent_query` | Queries an agent session (`opt` = info / interrupt / result): state, pending interrupt list, last turn result |
| | `tool_skill_search` logic | Lazy tool/skill search: `ToolSkillSearchSubAgentTask` is only a system-prompt template (currently not registered as a standalone tool; retrieval logic is inlined by subagents on demand). |
| **Data** | `agentxx_share_store` | Text storage for context economy. An entry is addressed by the handle `[scope/]namespace:id` (`tool:` manual storage / `call:` tool output / `input:` user and injected input live in the session scope; `event:` event values and background task results live in the host scope); each namespace numbers its ids independently. |
| | `agentxx_string_html_to_markdown` | Converts HTML to Markdown. |
| | `agentxx_string_regexp` | Regular expression matching, replacement, and extraction. |
| **System** | `agentxx_get_current_datetime` | Obtains current system date and time. |
| | `agentxx_get_system_core_info` | Retrieves CPU (utilization and logical core count), memory, and GPU utilization metrics (Windows / Linux / Android / macOS). |
| **UI Control** | `agentxx_ui_control_keyboard_mouse` | Mouse and keyboard automation on Windows (Windows only; provided by the `agentxx_computer_use` plugin, depends: screen_capture). |
| **Screen Capture** | `agentxx_screen_capture` | Screen capture and streaming (Windows only). |
| **Audio Stream** | `agentxx_audio_stream` | System/application/microphone audio capture (**skipped on all platforms**: WASAPI implementation not enabled, stub only; see platform support in plugins.md). |
| **Text Selection Monitor** | `agentxx_text_selection_monitor` | System-wide text selection event stream (Windows UIAutomation only). |
| **JS Execution** | `example_js_execute_command` | Executes JS code via QuickJS (depends: `interpreter.js` capability of `agentxx_javascript_engine`). |

Tool Characteristics:
- **Automatic Compaction**: Compresses summaries when tool outputs exceed `toolcallSummaryLimitOutputLength` (default 2K) and the tool enables `autoSummaryOutput` (original text offloaded via share_store); tools that come with their own pagination parameters do not enable it (e.g. `agentxx_filesystem_read` with `offset`/`limit`: the caller decides how many lines to read, the result is returned as-is); tools that crop their own output do not enable it either (the command tools crop stdout/stderr separately to 30k characters so the `[ExitCode]`/`[StdOut]`/`[StdErr]` structure stays intact).
- **Lazy Loading**: Plugin tools register on demand; `XXToolBase::canDelayLoad` flags deferrable tools (default true), injecting only names into the system prompt initially.
- **Name Compatibility**: A tool name from the model is matched exactly first, then case-insensitively when that misses (`Read_File` finds `read_file`; only case is ignored for tool names, not underscores; when two names differ only in case the lookup does not guess and reports the tool as not found). Lookups go through `agentxx::util::findByNameIgnoreCase` and cover `ToolRegistry` (`find`/`contains`/`parametersOf`), the `ToolcallWrapNode` static tool list and `AgentContext::builtinToolIndex` (foreground calls, background tool tasks, control-plane `tool.call`); once the tool is resolved, the `tool_name` of the result message and tool events uses the tool's own spelling. Registration rejects names that differ only in case from an existing tool, so lookups stay unambiguous.
- **Argument Self-Healing**: `agentxx::util::autoFixToolArgsTypes` corrects argument names and types against the JSON Schema, improving model compatibility. Argument names ignore case and underscores: with `delayMs`/`TIMEOUT`/`target_ARGS` declared, `delayms`/`timeout`/`targetArgs` are renamed to the declared spelling (only when the declared name was not passed exactly and the comparison spelling matches exactly one passed key; only top-level `properties` are handled, and the injected `sessionId`/`tool_call_id` are left alone). Type correction covers string↔array/number/boolean coercion, single object↔object array, and enum case. Numbers are strict: a string is converted only when the **whole** string is numeric (`"100 lines"` is not), and decimal spellings / floating-point values are rounded to the nearest integer (ceil when it is within 1e-6 of the next integer, otherwise floor: `3.7` → 3, `4.999999999` → 5, `-3.7` → -4); boolean strings ignore surrounding whitespace and case, `true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` are true and `false`/`no`/`n`/`off`/`disable`/`disabled`/`0` are false (other text is left as-is). **Every place that hands arguments to a tool uses this one implementation**: foreground tool calls (`ToolcallWrapNode::autoFixArgsType`, before the tool receives them), background tool tasks (`AsyncWorkManager`'s `kind=tool`, after submission and before execution) and the control-plane `tool.call`; the tool-row argument text in the display history (written live / history window load / paginated read) is self-healed with the same rules — built-in and plugin tools are treated alike, so specialized renderers and expanded bodies see the argument names and shapes the tool actually received and need no compatibility branches (the schema comes from the tool's own definition; on the display side from `ToolRegistry::parametersOf`: the static tool table plus plugin tool definitions).
- **Repeat-Call Guard**: Tools enabling the check prompt the user via the interrupt channel when identical calls repeat consecutively within one LLM↔tool chain up to `toolcallRepeatCheckThreshold` (default 5, 0=disabled) to prevent infinite loops; the chain resets on a new user turn. Built-in tools opt in via the `XXToolBase::repeatCallCheck` constructor argument; plugin tools opt in via the registration flag `AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK` (off by default; currently enabled for `agentxx_filesystem` read/list/glob/grep/write, `agentxx_planning`, `agentxx_string_html_to_markdown`, and `agentxx_get_current_datetime`).
- **Deduplication**: Filesystem tools integrate with `SummarizationToolHandle`, pruning older duplicate call results.
- **Context Repair Optimization**: `ModelCallWrapNode::repairMessages` automatically validates and fixes message structure (coalescing consecutive same-role messages, normalizing tool_call/tool_result pairing) with minimal copying overhead.
- **Event-Driven Cancellation**: Subprocess tools (e.g. `agentxx_execute_command`) integrate with the framework's centralized `CancelRegistry`, delivering millisecond-level instant termination of process groups and IO pipes rather than relying solely on polling loops.
- **MCP Extensibility & Resilience**: Connects to external MCP Servers via MCP Client, dynamically registering remote tools over HTTP SSE and stdio transports (namespace-prefix isolation; whole tool-call timeout defaults to 120s and can be set through yaml `mcp.list[].timeout`, while internal fixed timeouts are 60s per request and 10s for initialization); failed components are uniformly recorded in `appendComponentInfo.failedComponents` for client UI diagnostics.

### Git Worktree Mode (YAML `worktree.enable`, Disabled by Default)

Enabling registers the `agentxx_git_worktree` tool (`agentxx::tools::GitWorktreeTool`). Design goal: Multiple agent sessions started within the same repository directory develop in isolated worktrees simultaneously without mutual interference (inspired by Claude Code `--worktree` / `EnterWorktree` layered isolation design).

- **Tool Operations**: `create` (create + bind) / `info` (list + current binding) / `status` (uncommitted changes & unmerged commits summary) / `remove` (delete; the sole deletion entry under the default retention policy).
- **Bind on Creation**: A successful `create` writes directly to `WorktreeBinding` (`session_meta.h`; `{repoRoot}/.agentxx/agent/worktrees/{name}`, branch `agentxx/wt-{name}`, based on `base_ref` defaulting to current HEAD). All subsequent relative path resolutions and child process working directories for the session automatically switch to the worktree—ensuring correct behavior is platform-enforced rather than model-dependent. Simultaneously appends `.agentxx/` to `.git/info/exclude` (effective locally without polluting tracked files).
- **Permission Boundary Enforcement** (Code-level constraint): Binds per-session isolation (`SessionFsIsolation`) into `PermissionMiddleware`: write operations in the main checkout tree are DENIED (reads remain unrestricted), with isolation taking precedence over whitelists and mode defaults. Filesystem tool relative paths resolve against the worktree via `normalizePermissionPath(path, sessionId)`, ensuring stable path-permission synchronization.
- **Plugin Chain Propagation**: The `agentxx_agent_session` interface table (IID `agentxx_agent_session3`)'s `get_session_work_dir(host, agent, session_id)` prioritizes worktree bindings (empty falls back to the default session workdir); before v3 it lived on the framework table `pluginxx.config`. Filesystem and execute_command plugins resolve paths dynamically per invocation using injected session IDs rather than static initialization caches.
- **Subagent Inheritance**: When `AgentHost` derives subagents, they inherit parent session worktree bindings (subagent `config.workDir` is preset to the worktree path with the `overrides.inheritedWorktreePath` flag set). Permission Ask default rules and all toolchains automatically target the inherited worktree.
- **Lifecycle Management**: Worktrees are preserved under a keep policy and do not auto-delete on session termination. Deletion via `remove` runs dual-layer safety checks (uncommitted changes, untracked files, unmerged commits); if work artifacts exist, deletion is rejected with instructions to commit first, requiring `force=true` to override.
- Git underlying encapsulation: See `agent/lib/include/agentxx/tools/worktree.h` (direct argv execution bypassing shells, terminating entire process group on timeout; tested in `worktree`). Requires `AGENTXX_ENABLE_BOOST_PROCESS=ON`.

### Middleware System

Stacked middleware architecture intercepting execution before and after Graph node runs:

| Middleware | Function |
|---|---|
| **PermissionMiddleware** | Tool execution authorization (access policy, permission group ownership and session inheritance are described in the next subsection), via EventBus requesting user decisions (HITL). Filesystem rules use longest-prefix matching with `*` wildcard support: rules on `/data/projects` apply to all nested children with fallback to parent chain rules (see `XXRouter::get`'s `prefix_fallback`). Default behavior governed by YAML `permission.mode` (Ask = ALLOW in workDir + INTERRUPT elsewhere / AllAsk = all INTERRUPT / Pass = all ALLOW / Deny = all DENY). Whitelists always allow; blacklists always deny (blacklists take priority on collision); `noRuleOperator` provides final fallback. Clients can select "remember this choice": the permission card is rendered from a declarative UI descriptor (see [interrupt_ui.h](/agent/lib/include/agentxx/ui_desc/interrupt_ui.h) and the preset template `preset::permissionCard`); the checkbox value is returned as `values.remember` in the interrupt result and the permission handler registers the path rule on the agent side (the client holds no permission semantics). |
| **SkillMiddleware** | Progressive discovery and loading of skill definitions (`SKILL.md`). |
| **MemoryFileMiddleware** | Reads and caches context memory files; content is appended to the end of the system message (stable prefix, so upstream KV/prefix caching can hit it). |
| **SummarizationMiddleware** | Token tracking and automatic context compaction, preventing model window overflow. |
| **SubagentManagerMiddleware** | Agent session management: owns the `SubAgentManagerTool` singleton (`service.subagent.execute` execution service, stays registered for internal paths like context compaction), and per YAML `subagent.enable` decides whether to inject the three tools `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` for models. |
| **AgentHost** | Process-level agent host: Registers root agent and subagents as equal peers (`AgentNode`), spawning independent agents for subagent execution, serving `service.subagent` on both root and child global buses (flattening nested and root delegations into identical paths), routing inter-agent messages via `HostBus`, and handling lifecycle cleanup. It holds three process-wide services: `AsyncWorkService` (`async_work_service.h`, owns `AsyncWorkManager` in `async_work.h`: per-queue FIFO + quota; no global or nesting-depth limit), `SessionClaims` (`session_claims.h`: session store root and per-session exclusivity) and `HostMessaging` (`host_messaging.h`: local mailboxes and the A2A bridge). |
| **EventBridge** | Translates internal GraphEngine events into strongly-typed EventBus events. |
| **LogPrint** | Debug logging middleware (conditionally compiled, log levels controlled by configuration). |

#### Permission Decision and Access Policy (`AccessPolicy`)

Permission state belongs to the **root agent**: one `PermissionGroupState`
(`agentxx/middlewares/permission_group.h`) per root, shared by all sessions and derived agents under it.
It holds the rule tables (whitelist, blacklist, remembered choices), permission mode, root default
access policy, session isolation boundaries and decision generations. A derived agent attaches to the
creator's group before `init` instead of copying it, so a rule remembered in any session or a change of
the root default takes effect for the whole root immediately. Independent permission control means a
separate root agent with its own group.

The access policy is `ask` (default) / `allow` / `deny`, resolved per session: the session's own
override → its creator session's override → ... → the root default. A subagent starts without an
override (inherits the creator session); the request field `access_policy` writes an override, and at
runtime the control command `permission.set_access_policy`, FFI `permission.set_access_policy` or the
wire message `permission_set` (with `sessionId`) sets or clears (`inherit`) a session override.

- `ask`: evaluate the rule tables and `permission.mode`; when an ask is needed, first ask the
  `agentxx.agent.interrupt` feature point chain (implementations answer
  `{decision: "allow"|"deny", reason?}`); without a decision the ask goes to the session bus and UI;
- `allow`: allow everything after the config deny paths and worktree isolation checks (the rule tables
  do not take part); permission asks are allowed and interrupt asks resume with an empty result (the
  former full authorization);
- `deny`: any ask is denied directly while existing allow rules still allow; interrupt asks are canceled.

Path decision order: worktree isolation write deny → config deny path → session effective policy
`allow` → rule table → `noRuleOperator` when nothing matched → when the result is still an ask and the
session effective policy is `deny`, turn it into deny. Clients only show and toggle the root default
(sidebar button with the three states); session overrides have no UI. When a session is removed (idle
reclaim, destroy, root unmount, one-off derived session finish, training evaluation cleanup), its
effective-policy entry, creator relation, isolation boundary and decision generation are cleared. The
old `AsyncInterruptPolicy`, `installAsyncInterruptResponders` and config key
`async_work.interrupt_policy` are removed.

A permission ask can carry several targets at once: `RequestPermission.targets` (a single target
still uses `target`). The plugin interface `agentxx_agent_permission` member `ask_paths` merges
the unapproved paths enumerated by one tool call (after removing duplicates) into **one** ask
(one permission card lists the batch, at most 20 lines); the answer covers the whole batch —
allowed entries stay allowed, denied or unanswered ones are treated as denied; `remember`
registers one rule per target. The filesystem `list` / `glob` / `grep` tools ask for their
entries this way: `check_paths` first (three states), then `ask_paths` once for the unapproved
ones.

### Event System

- **EventBus**: Strongly-typed event bus supporting unidirectional event streams (`EventStream<T>`) and request-response streams (`RequestResponseStream<Req, Resp>`).
- **Event Topics**: Organized under `Topic` namespace constants covering `agent.*`, `service.*`, and `io.*`.
- **Subscription Model**: Supports permanent subscriptions and self-expiring subscriptions with hit limits (`execHit`).
- **HITL (Human-in-the-Loop)**: Interrupt and permission requests are dispatched to client UI via `RequestResponseStream`, supporting configurable timeouts.
- **Timers**: EventBus provides built-in timer streams supporting both one-shot (`once`) and periodic (`repeat`) modes.

### Multi-Session & Concurrency

- **Session Isolation**: Each `sessionId` maintains an isolated `Session` (mapped to `thread_id` in Graph context), encapsulating IO, EventBus, ContextStats, CancelToken, model selection, and message history.
  - `Session` is an aggregation facade: presentation history lives in `ViewHistory` (`view_history.h`), LLM context in `LlmContext` (`llm_context.h`), metadata (cancel token / model name / language / worktree / deltaSeq) in `SessionMeta` (`session_meta.h`); the old accessors remain and forward to those parts (`viewHistory()` / `llmContext()` / `meta()`).
- **SessionsManager**: Manages sessions by `sessionId` (accessed exclusively by the agent `io_context` thread, lock-free); `SessionStore` specifically refers to the attached SQLite persistence backend.
- **Single Checkpoint Storage**: Engine utilizes `InMemorySingleCheckpointStore` (inheriting from `SingleCheckpointStore` strategy base class, with template method `save = saveImpl` persisting latest and `evictImpl` pruning history). Agentxx relies only on `load_latest` checkpoints and attached pending writes for resume/interrupt recovery, eschewing forks or historical travel (`get_state_history`). Retaining only the latest checkpoint per thread drops storage overhead from O(super-steps) to O(threads) with zero turn-end pruning needed.
- **Activity States**: `Idle`, `Streaming`, `ExecutingTool`, `WaitingInput` (currently `ExecutingTool` and `Idle` are logged by `LogPrint`, while `Streaming` and `WaitingInput` are reserved; client activity awareness is driven via Delta event streams).
- **Chained Hashing**: `viewMessages` consistency is verified using FNV-1a chained hashes.
- **Thread Binding (Single-Thread Read/Write)**: `Session` and its three parts inherit `IoThreadBound` (`io_thread_bound.h`): `bindIoThread()` binds the IO thread and `assertIoThread()` enforces that mutable state is accessed solely on it (`Session::bindIoThread` binds all three parts as well). Clients and UI never read this memory directly, receiving wire-transferred copies (Sync / Delta) instead, obviating snapshot locks.
- **Cancellation & Model Switching**: Client-initiated cancellations and model switches are dispatched to the agent thread via Wire messages (`WireCancel`, `WireSelectModel`), preventing cross-thread race conditions.
- **Asynchronous Mutex**: `AsyncMutex` provides coroutine-aware mutual exclusion using asio `concurrent_channel`, suspending without thread blocking across `co_await` boundaries.

#### Session SQLite Persistence (Messages Context / viewMessages / share_store)

- Toggle: `AgentConfig::enableSessionStore` (disabled by default; enabled by `agentxx` in `buildDefaultConfig`). When enabled, `BaseAgent` instantiates `SessionStore` and injects it into `AgentContext` (`AgentContext::sessions->sessionStore`; requires non-empty `dataDir` or explicit `sessionStoreDirectory`, otherwise falls back to memory-only with startup warning):
  - Recovers and persists session message state (attached via `SessionsManager` when creating a Session).
  - Holds the session-scoped shared store entries (the `store` table, see below).
- Data Directory: `{dataDir}/sqlite/sessions/{sessionId}/` (`sessionId` is sanitized via `sanitizeSessionId` to replace illegal characters, truncate length, and avoid Windows reserved names, appending an FNV hash suffix on collision; `dataDir` configured by YAML `data_dir`; **if neither dataDir nor sessionStoreDirectory is set, persistence is disabled** and settings, sessions, and codegraph indices remain in-memory only).
- Global session list table `{sessions root}/list.db`: one `sessions` table holds the list info of every session (session id / title / title source / last active time / kind / agent type); the session list, paging and search read only this table instead of opening each `session.db`. An empty kind is a normal session; `agent` (agent sessions) and `subagent` (one-shot subagent sessions) are recorded but stay out of the session list and search results. Writing list fields of a session (title / auto title / last active time etc.) also updates its row (failures only log a warning); when the table is missing or unreadable it is rebuilt by scanning the session directories and written back when possible.
- All session databases sit at the same level under the sessions root: `{sessions root}/{sanitized session id}/session.db` (main sessions, agent sessions and one-shot subagents share the root; nothing nests under the parent session directory).
- Single-Database Design (single `session.db`, WAL + `busy_timeout`), schema version `kSchemaVersion=5`:
  - `journal` table: the session log (the authoritative record), one frame per event (`seq` primary key / `kind` / `payload` text / `length` / `crc32`). Each write appends a frame, applies the projection and advances the progress counters (`meta.committed_seq` / `meta.projection_seq`) in one transaction.
  - Projection tables (derived from log events): `view_message` (`viewMessages`, one JSON line per message; loading parses only the tail window, earlier rows are read by `seq` range; window eviction only frees memory and never deletes rows), `llm_context` (`llmMessages`, single-row whole-table replacement), `session_input` (input inbox), `usage` (usage records), plus the counters and title in `meta` (viewSeqCounter / msgIdCounter / title / titleSource / lastActiveMs / sessionId).
  - Other `meta` keys: schema_version / generation / writer_epoch (increased each time a write connection is opened).
  - `store` table: session-scoped shared store entries, primary key `(ns, id)` with `ns` one of `tool` / `call` / `input` / `event`; each namespace auto-increments from its own max id and continues across restarts. Values are read back by id from the database (stored once, no in-process copy). Same lifetime as the message history (created/removed with the session); the store belongs to the session only, there is no agent or host database.
  - Recovery: opening a write connection validates the committed prefix (contiguous seq, matching length and CRC32). An incomplete tail (last frame damaged, or frames missing after the committed seq) is cut back to the last complete frame, the projection is cleared and replayed from the log, and a `Recovery` event is appended. A projection behind the log replays the missing frames; a projection ahead of the log is rebuilt from scratch. Middle damage (a damaged frame followed by more frames, or a gap in seq) refuses to open and records a write failure reason. Read-only loads (`loadSession` / paging / incremental pull) replay the log in memory when the tail is incomplete or the projection is behind, and refuse to open (return empty) on middle damage.
  - Both older databases (schema_version other than 5) and newer ones are refused: no migration is performed; old session directories are left for the user to remove.
- Integration Points:
  - `SessionsManager::getOrCreate`: Recovers `viewMessages`/`llmMessages`, rebuilds chained hashes, restores `msgIdCounter`, and binds `SessionStoreHooks` (`std::function` callbacks decoupled from SQLite headers).
  - `Session::appendViewMessage` / `updateViewMessage`: Appends and write-backs are persisted via a throttler (messages + counter committed transactionally; updates modify matching rows by `msg.id`, such as `toolFinished`/`toolResult`/`collapsed`, keeping on-disk history aligned with memory).
  - **Persistence Throttling** (`kPersistThrottleMs` = 3s, see `agent/persist_throttle.h`): First trigger flushes immediately; subsequent triggers within the window are coalesced (view operations are queued in order, while LLM context updates memory only), converging on the next trigger or turn end. If a process is terminated mid-turn (e.g. killed via taskkill), at most one throttling window (<3s) of settled messages is lost, avoiding empty LLM context anomalies.
  - `EventBridge::handleChannelWrite`: Channel writes signify settled LLM context batches (completed assistant turns / tool outputs, rather than streaming tokens), appended via `Session::appendSettledLlmMessages` and triggering throttled persistence.
  - `BaseAgent::runSessionTurnAsync`: writes the authoritative final `llmMessages` at turn end (`Session::persistNow("turn-end")`) and flushes unwritten `viewMessages`; the main turn, internal paths and subagents share this step.
  - `AgentContext::store` (`ValueStore`): the single read/write entry for the shared store, see "Shared Store and Handles" below.
- Fault Tolerance: Database write failures log errors without interrupting conversational flow (best-effort persistence). Reads against non-existent directories return empty results without creating empty directories or files.
- Composition: `SessionStore` is the public entry; it is built from `SessionDb` (`session_db.h/.cpp`: connection cache, write lease, schema version check and recovery entry, transactions and the shared read/write flow), the session log and projection (`session_journal.h/.cpp`: log frames and CRC32; `session_journal_db.h/.cpp`: validation, replay, recovery, projection application, event payloads), table read/projection objects (`session_tables.h/.cpp`: `ViewMessageTable` / `LlmContextTable` / `SessionInputTable` / `UsageTable` / `ShareStoreTable`), the session list index (`session_list_db.h/.cpp`: `SessionListDb`, `{sessions root}/list.db`) and session catalogue queries (`session_catalog.h/.cpp`: `SessionCatalog` for listing / search / title).
- Read paths open a temporary read-only connection each time (no write lease, no empty directory or database). Listing, paging and search read `list.db` instead of opening each session database; rebuilding the index scans the session directories without holding a lock.
- Write failure marks: `SessionDb` keeps the latest write failure and the latest failure per session.
- Thread Safety: write paths are protected by `SessionDb`'s internal mutex; under standard usage, invocations occur on the agent IO thread.

#### Shared Store and Handles

Large texts that do not fit in the context (tool output, user input, event values, background
task results) are kept by `AgentContext::store` (`agentxx::store::ValueStore`); the context keeps
only the leading excerpt plus a handle.

**The store belongs to the session**: everything is written to the current session's database
(`store` table); there is no separate agent or host database. One session database has exactly one
writing process (the session write lease), so several processes sharing a `data_dir` never
overwrite each other.

- **Namespaces** (`StoreNamespace`): every namespace has its own id sequence starting at 1 —
  `tool` (manual `agentxx_share_store` writes), `call` (tool output), `input` (user and injected
  input), `event` (event values and background task results), `broadcast` (reserved).
- **Handles** (`StoreRef`): `namespace:id` (`call:7` / `tool:3` / `input:2` / `event:12`).
  A bare number (`7`) parses as `tool`, which keeps old hints readable; handles with a
  `session/` / `agent/` / `host/` prefix are rejected with a clear error.
- **Id allocation**: done inside the session database (`SessionStore::addShareStoreItem`), so ids
  keep increasing and continue after a restart; there is no in-memory counter.
- **Without a session database**: a process-local copy is used (visible in this process only);
  ids start at 1 there too. With a session database but a failed write (disk full, write lease held
  by another process) `put` returns 0 and the caller keeps the original text; there is no
  fall-back to memory, because one id must not resolve to two different values.
- **Session tree**: a sub-agent shares the parent session's store (`ValueStore::forSessionTree`),
  so a handle written by the sub-agent also resolves in the parent session.
- **Lifetime**: entries are removed together with the session database; event values and task
  results are written only when they are delivered to (or queried by) a session.
- **Writers**: `agentxx::util::offloadShareStoreIfOversized` / `offloadToolResultIfOversized`.
- **Events and background tasks**: event values stay in process memory (byte budget) and are
  written to the receiving session's `event` namespace at delivery time; task results stay in the
  task entry and are written to the requesting session on delivery or query.

#### Session Switching (TUI Session Selector Modal)

Connections belong to the process (host endpoint) and are not bound to a session: one connection
can focus several sessions at once (across roots). Switching sessions means the client changes
what it focuses; nothing is rebound and no transport is recreated:

```
TUI [F3] opens the session selector modal → list_sessions request (blocking I/O offloaded to the thread pool)
  → server replies (data = {sessions[], totalCount, hasMore, totalBytes}; newest activity first)
  → user confirms → session_unfocus{old session} + session_focus{new session, historyTail, language}
  → HostEndpoint::handleSessionFocus → AgentEndpoint::getOrCreateSession (creates SessionRuntime on demand)
      → replies first (data = {workDir, title})
      → then pushes this session's state to that connection only: sync (tail window per historyTail; 0 = full)
        + model_info + context_stats + async_works + queue_update (when the capability allows)
        + unresolved interrupt requests; when this is the first session of the root focused by this
          connection, model_list + permission_state too
  → client (TUI) updates its current session id; message history / model name / context stats are
    replaced by the pushes
```

- Switching is allowed only while no turn is active (checked by the client).
- There is no "one client switches, the others follow": each connection decides which sessions it
  focuses; the server does not broadcast a post-switch sync and there is no session binding to
  follow (`WireSyncPayload.sessionId` and `followServerSession` are gone).
- New session history is restored from `SessionStore` by id (created empty if non-existent).
- Data source: the session list index `list.db` under the sessions root (normal sessions carry
  sessionId / title / lastActiveMs; agent sessions and one-shot subagents are recorded but stay out
  of the list) plus the session directory size (`storeBytes`; the list total is `totalBytes`); the
  index is rebuilt by scanning the session directories when missing.
- The model list is pushed per root via `model_list` (each model carries its multimodal
  `capabilities`), the session's current model via `model_info`; the client uses them to decide
  whether to show the attach button. The client's model capability table is per agent configuration
  and survives syncs.

#### Unified Turn Flow (Main Turn / Internal Paths / Subagents)

Every entry point that drives one session turn calls `BaseAgent::runSessionTurnAsync(TurnRequest)`:
the main turn `runTurnAsync`, the internal message turn `runInternalAsync` (A2A, ACP, training,
one-shot input) and the subagent `AgentHost::spawnOneTask`. The core runs the same steps in order:

- get the session and bind the io thread; plugin turn boundary (`flushPendingCleanup` / `onTurnBegin` / `onTurnEnd`)
- session bus: reuse it when it already exists (a subagent may have set the parent session bus or its own fixed responders for the HIL policy), otherwise create one; when the request carries an `io`, register the endpoint on the bus; an empty `session->io` means headless
- metrics `noteTurnStart`, turn start time, `agentxx.protect.event.turn.start` (event hub and `EventAgentTurnStart`)
- `EventBridge`: translates graph events into view history rows, tps statistics and bus events; the extra callback in the request is forwarded first as `origCb` (internal paths collect the reply text, subagents publish progress)
- `selectModel`; check leftover `savedGraphData` and rebuild the recovered interrupt result
- input: `UserText` converts the text to UTF-8, moves oversized text to the share store, checks and prepares attachments, writes the user view row and the session context, then `persistNow("user-input")`; `Messages` optionally writes user messages as view rows and then replaces the session context with `replaceMessages`
- `EventBridge::handleTurnStart`, `emitDelta(TurnStart)`, cancel token registration (reuse the caller's token if given, otherwise create one for the turn, then bind the session and the cross-thread snapshot)
- `AgentRunner::run` drives the run, interrupt handling and resume; `max_steps` is 1<<30 and `stream_mode` is EVENTS/TOKENS/UPDATES
- errors and cancellation go into `TurnResult` and a tip row; at turn end clear `savedGraphData`, compute tps and duration, write the turn statistics tip, `turn.end`, roll leftover next-step inputs, `persistNow("turn-end")`, `emitDelta(TurnEnd)`, metrics and the writer epoch cancel of the verified session module

Paths without an IO endpoint (`io == nullptr`) still write view history, persistence and turn
events. `EventBridge` does not open a live stream segment and pushes neither live deltas nor tps
statistics (`Session::emitViewDelta` returns directly). Internal paths and subagents write tip rows
(error, cancel, interrupt, turn statistics) and the `message_tip` channel into view history as well;
the headless main call `runTurnAsync(io=nullptr)` keeps its old behavior and writes no tip rows
(user, assistant and tool rows are still written). A subagent's view history stays in its own
session (written to disk when the creator's session storage is on, in the shared sessions root
next to main sessions; an existing subagent session can be continued by passing
its id as `agentSessionId`). Reading it later for a viewer can therefore use the session view history
directly without a second record. After the core returns, `runInternalAsync` still throws
cancellation or errors as before; `AgentHost::spawnOneTask` runs subagents through the same core and
maps cancellation or an unresolved interrupt into the response fields.

#### Agent Session Pipeline (agentxx_agent_run → session registry → independent agent)

The model-facing tools are injected by `SubagentManagerMiddlewareHandle` (per
`AgentConfig::enableSubagent`): `agentxx_agent_run` / `agentxx_agent_cancel` /
`agentxx_agent_query`. They only send a request on the local bus to the host's agent session
service (`agentxx.agent.service.agent.run` / `.cancel` / `.query`); `SubAgentManagerTool` only serves `service.subagent.execute` for internal paths (context
compaction, background `kind=agent` tasks, etc.).

`agent_type` comes from the caller context's `AgentTypeRegistry`
(`agentxx/agent/agent_type.h`, one per agent): the built-in `agentxx.agent_task` is registered at
construction, and plugins register `plugin.<plugin name>.<name>` in their own mount through the
`agentxx.agent_type` interface table. The registering side writes the full name; the host only
validates it and never adds a prefix. An unknown type fails and lists the available names.

```
Parent Agent LLM calls agentxx_agent_run {agent_type?, agentSessionId?, message, attachments?}
  → AgentRunTool::execute_async → bus request agentxx.agent.service.agent.run
  → AgentHost::runAgentSession
      → empty agentSessionId: createAgentSession registers a new session (agent node + session)
      → non-empty: reuse the in-memory record; otherwise loadAgentSession reads it from the session store
        (returns an error when the session does not exist)
      → target idle: push the message into the Session queue, clear the pause, start the driver loop
      → target running / waiting for an interrupt: record it as a next-step pending input (injected at the
        next model call), no new turn is started; with attachments it is queued as the next turn instead
        (same rule as the main session)
      → waits until the turn containing this message finishes (driver loop exits); a normal result ends with
        [agent session: <id>]
  → driveAgentSession (one driver loop per session)
      → pops messages from the Session queue and runs each turn through runSessionTurnAsync
      → progress is published on hostBus agent.progress: streaming chunks use kind "token" /
        "thinking", each turn end uses "turn_end"
      → clean end: Idle when the queue is empty, otherwise keep running; error / cancel / unresolved
        interrupt set the queue to Paused
      → on exit it wakes waiters and publishes one agent.done (parentAgentId is the creator agent);
        Session::inputSink points at the host entry so event deliveries and
        leftover next-step inputs at turn end are promoted into queue items (same path as the main session)
  → derived config makeSubagentConfig(full()): inherits creator plugins / tools / MCP / Skill / Memory,
      toolWhitelist = creator tools, summarization on, session storage follows the creator session's
      store switch (shared sessions root, session files sit next to main sessions), work dir and worktree follow the
      creator session, the derived agent shares the creator's permission group (rule tables, permission
      mode and root default access policy are one copy; the access policy is inherited along the creator
      session and the worktree session isolation is copied by session id), model pinned per model.use.subagent
  → interrupts and permissions: responders are registered on the session's own bus; asks go to the
      AgentHost pending interrupt table (same table as the main session: writes the Tip into the source
      session, pushes the full pending list, the client answers by agentId + sessionId + interruptId;
      entries expire on timeout or when the source session ends)
  → cancel: cancels the current turn token and sets the queue to Paused (not cleared, no automatic next
      turn); pending interrupts of the session end as canceled; the next run clears the pause
  → query: info (state / queue size / last result) / interrupt (pending interrupts) / result (last
      assistant reply); a cold session (only in the session store) is read without loading the agent
  → reclaim: idle for 5 minutes (agentSessionIdleTimeout) or more than 5 sessions (maxAgentSessions)
      destroys the least recently used idle session; running sessions are never reclaimed; destroying
      the creator agent destroys its sessions immediately
```

- A new agent session id is `agent_<agent_type>_<agentId>_<seq>`. Results end with
  `[agent session: <id>]`; passing that id as `agentSessionId` to `agentxx_agent_run` continues the
  same session (loaded from the session store when not in memory; an unknown session returns not found).
- Session storage follows the creator session's `enableSessionStore`: when on it writes to
  `{sessions root}/{agent session id}`, next to main sessions (removing the parent session does not
  touch it); with storage off the session stays in memory and disappears on reclaim.
- Loading from disk restores only what the session store holds (LLM context, view history, title,
  pending interrupt records and graph checkpoint); event records, the background task table,
  remembered permission rules and in-memory graph state are not restored.
- Pending interrupt records (meta `pending_interrupts`) and the graph checkpoint (meta
  `graph_checkpoint` / `graph_pending_writes`) are written into the session store: after a restart or
  reload the interrupts are restored with their original `deadlineMs`, and answering one continues
  execution from the interrupted node.
- A template's non-empty `system_prompt` becomes the system prompt of a new session (kept as is);
  empty keeps the caller session's system prompt (the built-in `agentxx.agent_task` leaves it empty).

#### Internal Delegation Pipeline (NodeInterrupt → Bus Dispatch → Host Spawns Independent Agent)

The pipeline below is the internal path (context compaction and other internal callers) and the old
subagent delegation: it dispatches through `RequestSubagentBatch` / `service.subagent.execute` and
reclaims the node as soon as the run ends.

```
Internal caller (context compaction, ...) sends RequestSubagentBatch / service.subagent.execute
  → SubAgentManagerTool (singleton; service.subagent.execute is always registered)
      → validates parameters (valid subagent name + message/messages provided)
      → MiddlewareContext::requestInterrupt: saves interrupt args ({tasks: [...]})
        into graphData, throws NodeInterrupt → engine checkpoint pauses the parent graph
  → AgentRunner (unified interrupt loop shared by root agent and subagents):
      → parses interrupt args in graphData, dispatching by handle name:
        - "subagent" interrupt: parses RequestSubagentBatch (shared
          parseSubagentBatchFromInterrupt), requests delegation via the local bus service.subagent
        - other interrupts (permission prompts, etc.): requested via session bus service.interrupt,
          timing out per IO endpoint interruptTimeout; waiting and listing live in the pending
          interrupt table
  → AgentHost::spawnBatch → spawnOneTask:
      → spawns an "independent agent" per task (isolated AgentContext / engine / SessionStore /
        middleware stack), an equal peer (AgentNode); configured via
        `makeSubagentConfig(parentConfig, SubagentInherit)`:
        - **default (inherit all off)** = lightweight subagent: no MCP connections / no plugins /
          no RAG / no CodeGraph, no parent Skill/Memory; session storage follows the creator
          session's `enableSessionStore`; the model is pinned at creation per `model.use.subagent`
        - **inherit all on** = same plugins / tools / MCP / Skill / Memory as the main session:
          inherits `pluginMountPolicy` / lists / excludes / mount args; pure-text runs
          (`tools: []` / `toolExecutionDisabled`) skip plugin mounting even then
      → work dir and permission inheritance: the subagent work dir takes the parent session's
        effective work dir (worktree binding > session work dir override > agent config;
        background tasks use the spec.workDir snapshot taken at submit); the derived agent shares
        the creator's permission group (rule tables, permission mode and root default access
        policy are one copy; the access policy is inherited along the creator session and the
        worktree session isolation is copied under the child session id)
      → after construction the host serves service.subagent on the subagent's global bus
        (mirroring attachRoot on a root bus): nested delegations use the same path
      → HITL bubbling: the subagent session shares the parent session bus (not the parent IO
        endpoint); permission/interrupt asks reach the parent session IO endpoint through the bus
        (the main session routes them through its SessionRuntime responder into the pending
        interrupt table); the HIL timeout follows the parent IO endpoint
      → the whole subagent turn runs through the unified turn core `runSessionTurnAsync`; without
        an IO endpoint view history goes to its own session only; same-context mode shares the
        parent sessionId and full prompt prefix
      → session storage: written to `{sessions root}/{subagent session id}` next to main sessions
        when the creator has session storage on, claimed per (store root, session id)
        while running and released on reclaim
      → resume (`resumeSessionId` set): validates the target session exists, restores its history
        and appends only this message; new and resumed runs both return the subagent session id
      → cancellation propagation: parent cancellation cascades to the subagent
      → progress published on hostBus agent.progress; completion notified via agent.done
      → on completion (success/error/cancel) the host immediately reclaims the AgentNode
  → results written back to graphData via the interruptResult channel
  → AgentRunner resume_async resumes the parent graph; execute_async extracts results keyed by
    (tool_call_id + "_") + (result_id | task_index) (plain text for a single task, JSON array for batch)
```

- Subagent session storage follows the creator session's `enableSessionStore`: when on, sessions
  are written to `{sessions root}/{subagent session id}` (the same level as main sessions, in the
  shared sessions root that agent sessions and subagents use); with storage off nothing is
  written and no session id is returned.
- Continuation: the task field `resumeSessionId` names an existing subagent session, restores its
  history and appends only this message; `session_id` requires `message` and cannot be combined
  with `messages`.
- Subagents are fully independent agents: isomorphic to the root agent (`AgentNode`), message
  contexts are completely isolated.
- Single unified interrupt implementation (`AgentRunner`): shared between root and subagents,
  differences parameterized through hooks (checkpoint persistence / event callbacks / pre- and
  post-resume logic); delegation timeout stays unlimited so long tasks are not cut off.
- Shared resume key generation: `(tool_call_id + "_") + (result_id | task_index)` is centralized
  in `makeSubagentResumeKey` / `buildSubagentResumeValues`.
- The subagent middleware (`SubagentManagerMiddlewareHandle`) also injects the three agent session
  tools for models, decoupled from context compaction (which calls `service.subagent.execute`).
- Cleans up interrupt args in `graphData` once resolved, preventing redundant processing.
- Cross-agent messaging (`agent.message`): routed via local mailboxes or forwarded to remote agents
  via the A2A bridge (`HostMessaging::registerRemoteAgent`); an unregistered target returns an
  explicit not-implemented error.

### Remote Communication

- **WebSocket Service**: the control plane's HTTP server carries the `/agent` WS route (`control/agent_ws.*`, present in every form that enables HTTP with token authentication); after the token is accepted the connection is handed to `host->endpoint()->serveTransport(transport)` (in-process connections take the same path).
- **Connections belong to the process (`HostEndpoint`)**: every `AgentHost` has one `HostEndpoint` (host io thread, single-threaded, lock-free); a connection is not bound to a session. Each root has an `AgentEndpoint` (created/removed when the root is mounted/unmounted); each session gets a `SessionRuntime` created on demand (turn driver, publishing and focus state; its parts live in `SessionInbox` for the message queue and collect window, `DeltaReplayBuffer` for delta replay, `sync_builder` for sync payloads, `InterruptBroker` for interrupts and compact acks, `GraceTimer` for the disconnect grace period and `InputLedger` for input records). The endpoint keeps its state in member objects: `HostEndpoint` owns the connection table (`ConnectionTable`, each connection's focus set and broadcast subscriptions live on that record) and outbound dispatch / session observers (`SessionEventFanout`); `AgentEndpoint` owns the session directory (`AgentSessionDirectory`), model and permission state (`AgentModelPermissions`) and host tool bridge (`AgentHostToolBridge`). Data ownership is unchanged: permission middleware, session tables, session bus and event hub stay in `AgentContext`.
- **Addressing**: a session address is `(agentId, sessionId)`; agent-level messages carry `agentId`, connection-level messages carry no address. `agentId` is the id of the root the session belongs to, taken from `MountedRoot::agentId` in `AgentHost::roots()` (the built-in root is `root`, plugin roots use the `rootId` given by the plugin). **Every session belongs to a root**: root sessions and derived sessions (`subagent`) share one address space; a derived session also carries its root's `agentId` and gets the same routing for focus, sync, incremental pushes, cancel and interrupts as a root session. The client takes the root with `primary=true` from `hello_ack.agents` as its default root; mounting, unmounting or renaming a root broadcasts `agent_list` to every connection.
- **Session kinds and visibility**: there are two session kinds: `agent` (root sessions: the main session, plugin root sessions, root sessions created by code) and `subagent` (derived sessions: agent sessions created by `agentxx_agent_run`, plugins or code; they carry `agentType` and `creatorSessionId`). The kind is stored in the session store meta `session_kind` (written before the first store write) and the list index filters by it: `list_sessions` with an empty `kinds` lists root sessions only, an explicit `subagent` includes derived sessions. One-time subagents (`acceptExternalInput=false`, used by context compaction and other internal paths) run a single turn in memory only: no session store, no registration, not in the list, and they can be neither focused nor given external input.
- **Session reclamation**: when a derived session exceeds the idle timeout (`AgentHost::Config::agentSessionIdleTimeout`) or the session limit (`maxAgentSessions`), its runtime is stopped and the history stays in the session store: `query_session` still answers `idle`, submitting more input fails with "not running", and resuming goes through `agentxx_agent_run` / `run_agent_session` (with `agent_session_id`). A session focused by any connection or plugin is not reclaimed; above the limit the least recently used unfocused idle session is dropped first; destroying the creator destroys its sessions with it.
- **Focus set (`session_focus` / `session_unfocus`)**: one connection can focus several sessions at once (across roots). `session_focus{agentId, sessionId, lastSeq, afterViewSeq, historyTail, language}` adds the session to the focus set (or refreshes its parameters): it replies `reply` (`data: {workDir, title}`) first, then pushes this session's state to that connection only — `sync` (full / tail window / incremental backfill / delta replay), `model_info`, `context_stats`, `async_works` and `queue_update` (when the capability is declared); pending interrupts are not re-sent per focus (the full list arrives after the handshake and every change broadcasts a new list from the host); when this is the first session of the root that this connection focuses, `model_list` and `permission_state` are sent as well. A session whose object is not loaded yet is loaded from the session store first and its state is pushed after that ("not read yet" must not pass for an empty session). A session with no view history yet (a new session, or one that has not written any message) still gets a full sync with zero messages: a client switching sessions uses it to replace the previous session's view history as a whole. Focus only decides which session messages are received; requests are routed by address regardless of focus (the reply goes to the requesting connection). `session_unfocus` removes the session from the focus set; its pushes stop.
- **Wire Protocol (v7)**: bidirectional JSON message protocol. **The full message catalogue and field table live in [wire-protocol-fields.md](../../zh-cn/design/wire-protocol-fields.md)** (generated; the `wire_schema` test compares it byte for byte). Conventions: `{"type": "<type>", "requestId"?, "agentId"?, "sessionId"?, ...payload}`; every request carries a `requestId` and always gets exactly one `reply{requestId, ok, reason?, error?, data?}` (failure reasons come from `WireReplyReason`, e.g. `agent_not_found` / `invalid_args` / `invalid_state` / `io_error`; connection-level errors use `error{code, message}`); pushes carry no `requestId`. Message groups:
  - Connection level: `hello` / `hello_ack` / `reply` / `error` / `log` / `broadcast_watch` / `broadcast_value` / `agent_list`
  - Focus: `session_focus` / `session_unfocus`
  - Agent level: `list_sessions` / `rename_session` / `model_add` / `model_remove` / `permission_set` / `host_tool_register` / `host_tool_unregister` / `get_append_component_info` / `plugin_data_up`; pushes `model_list` / `permission_state` / `plugin_data`
  - Session level: `user_input` / `cancel` / `select_model` / `interrupt_response` / `interrupt_and_run_next` / `clear_message_queue` / `remove_queue_item` / `get_context` / `compact_context` / `get_view_messages` / `list_dir`; pushes `delta` / `sync` / `turn_result` / `context_stats` / `model_info` / `queue_update` / `session_title` / `async_works`; server-initiated request `host_tool_call`
- Host level: the `pending_interrupts` push (the full list of pending interrupts of all sessions, with a revision number; sent first after the handshake and broadcast to every connection on any change); the `interrupt_response` request is addressed by `agentId` + `sessionId` + `interruptId` in the pending interrupt table
  - Queue management: the active turn's queue is kept per session by the server and synced via `queue_update`. Clients can remove one item (`remove_queue_item`), clear the queue (`clear_message_queue`) or interrupt the current turn to run the queue head immediately (`interrupt_and_run_next`). Plugin events are forwarded as-is via `plugin_data` (agent→client downlink) / `plugin_data_up` (client→agent uplink).
  - Request data lives in `reply.data` (codec: `replyData*ToJson` / `replyData*FromJson`): `session_focus` → `{workDir, title}`; `select_model` → `{model}`; `user_input` → `{status, delivery, itemId?, reason?, detail?}` (`status=rejected` makes `ok=false`, `reason` is an `InputRejectReason`); `list_sessions` → `{sessions[], totalCount, hasMore, totalBytes}` (the request carries `kinds`; each item carries `kind` / `agentType` / `creatorSessionId`); `rename_session` → `{title}`; `model_add` / `model_remove` → `{name}`; `permission_set` → `{accessPolicy}`; `host_tool_register` → `{registered[], failed[]}`; `host_tool_unregister` → `{removed[]}`; `get_append_component_info` → `{notifications[]}`; `get_context` → `{messages[]}`; `get_view_messages` → `{startIndex, totalCount, messages[]}`; `list_dir` → `{currentDir, parentDir, entries[]}`.
- **Client-registered tools (reverse calls)**: the client registers/unregisters local tools via `host_tool_register` / `host_tool_unregister` (name/description/JSON Schema/timeout). When the model calls such a tool, the server picks a connection that registered it and sends `host_tool_call{agentId, sessionId, name, argsJson, timeoutSec, requestId}`; the client executes it and answers `reply{requestId, ok, data: {result}}` or `ok=false` (`reason=tool_failed`). On the server side it joins the tool dispatcher as a `HostTool` (`agentxx/tools/host_tool.h`). FFI external tools use the same structures (see [ffi.md](ffi.md)).
- **Uplink Multimodal Attachments**: `user_input.attachments` carries the attachment list (fields in [wire-protocol-fields.md](../../zh-cn/design/wire-protocol-fields.md)); the server validates size (image 10MB / audio 25MB / video 50MB) and count (<=5 per message) before accepting, and rejects oversize input with a `reply` (`ok=false`, `data.status="rejected"`, `data.reason="attachment_too_large"|"too_many_attachments"`, `reason=invalid_args`). An attachment's `dataUrl` is used as-is; when only `pathOrUrl` is given (a server-side file picked on another device) the server reads and encodes it itself.
- **Attachment format handling lives in plugins**: the core only reads a local file into Base64, filters by the model switches (`image_input` and friends) and writes the reason for a skipped attachment into the text the model sees. Format checks and conversions belong to the plugin implementation of the `agentxx.agent.media.prepare` point (`agentxx_mediaxx` uses ffmpeg to turn bmp/tiff into png and ogg/flac/m4a into mp3). Without a plugin the attachment is sent as-is with the type and MIME derived from its extension (the upstream may reject it; see [implementation-notes.md](implementation-notes.md) section 12). Attachments already stored in old sessions are no longer repaired automatically.
- **Attachment type detection**: when the MIME is missing (unknown extension) the core asks `agentxx.agent.media.detect` once; a plugin reports the type and MIME from the content. Without a plugin the attachment is skipped as "cannot tell the file type".
- **Automatic Reconnection**: clients reconnect automatically; after the transport reconnects it resends `hello` (auth, version and capabilities only) and session continuation is done by the client endpoint re-sending `session_focus` after `hello_ack`: `lastSeq` drives incremental delta replay (falls back to a full `sync` when the seq is discontinuous, `lastSeq` is older than the replay buffer, or the client's seq is ahead of the server's — the seq restarts at 0 after a server process restart / session rebuild), `afterViewSeq` drives incremental view backfill; `sync.deltaSeq` carries the snapshot seq (the snapshot already contains all deltas with seq <= deltaSeq) and the client resets its dedup seq from it. To the endpoint a reconnected connection is a new connection: the old connection's focus set, broadcast subscriptions and host tool registrations are cleared on disconnect, so the session has to be focused again.
- **History Pagination (viewMessages Tail-Window Sync)**: On long session recovery, the server initially syncs only a trailing window; the count comes from `session_focus.historyTail` (remote TUI declares 100 = the local TUI's `kTuiInitialSyncTailCount`, remote CLI declares 0 = full sync; when omitted (-1) `EndpointConfig::initialSyncTailCount` is used, passed by `LocalHostRuntime::Config`). `sync.fromIndex` specifies the window's starting absolute index, and `sync.totalMessages` reports the total session message count. When the client (TUI) scrolls up toward the top of the loaded window, it sends `get_view_messages(beforeIndex, count)` to paginate older history, which the server answers with `reply` (`data: {startIndex, totalCount, messages[]}`). Only upward scrolling triggers a page; scrolling down is leaving the top. Wheel events are dropped while a request is in flight and for a short time (300 ms) after it finishes, because rows accumulated in those windows are measured against a list whose newly prepended area has no measured height yet, so replaying them would jump straight across the part that was just loaded. Since `viewMessages` is append-only, absolute indices (`seq - 1`) are immutable and race-free. The server's own memory window (default 400 messages) and this sync window are two different sizes: segments are always read through `Session::collectViewRange` — when the memory window does not hold them, the page is read from the store, and an incomplete page reads as an empty page. On the TUI side, prepended items invoke `LazyScrollable::notifyPrepended` for scroll anchoring (existing item layout caches/heights shift seamlessly, compensating view offsets by the prepended height so the visible viewport remains completely stable).
- **Grace Period**: By default a client disconnect does not affect the session (turns keep running). With `EndpointConfig::stopWhenAllClientsDisconnected` turned on (passed from `LocalHostRuntime::Config`), when every UI connection (role `Ui`; the control plane opens no connection and takes no part in this check) is disconnected while a turn is active, a `gracePeriod` wait for a reconnect starts; if no UI connection is back when it expires, the turn is cancelled and pending interrupts fail.
- **Multiple client-io Connections per Host Endpoint (1:N)**: `HostEndpoint` can serve several client-io connections at once (TUI/CLI UI, plugin channels, FFI, ...; the control plane calls the host endpoint directly and opens no connection), but a connection is no longer bound to a session: the connection table and per-connection focus set (`agentId` + `sessionId` → history tail window), broadcast subscriptions and host tool registrations are recorded per connection in the host endpoint. Session state (message queue / current model / context stats / interrupt waits) is owned and changed by that session's `SessionRuntime`; client-io endpoints never talk to each other:
  - To the requester only: every request's `reply` (paired by `requestId`; the caller allocates `requestId`, so one connection can have several requests in flight).
  - To the connections focusing the given session: live deltas (`delta`), `sync`, turn results (`turn_result`), `context_stats`, `queue_update`, interrupt requests and expiry, `model_info`, `session_title`, `async_works`.
  - To every connection: agent-level pushes (`model_list` / `permission_state` / `plugin_data`), the root list `agent_list` and connection-level `broadcast_value`.
  - Each connection declares its own `historyTail` in `session_focus`; when a connection disconnects, its records on the endpoint (focus entries / broadcast subscriptions / host tools) are cleaned up.
- **In-Process Direct Connection**: `ChannelAgentIOTransport` provides zero-serialization Channel transmission, directly linking client and agent in single-process mode.
- **Transport Layer Abstraction**: `AgentIOTransportBase` offers a unified `connect/recv/send/close/alive` interface, hiding network transmission details.

### Protocol Support

| Protocol | Role | Description |
|---|---|---|
| **OpenAI API** | Client | Compatible with OpenAI Chat Completions API (streaming / non-streaming), supporting thinking / reasoning_content. |
| **Anthropic API** | Client | Anthropic Messages API, supporting extended thinking and tool_use. |
| **MCP** | Client + Server | Model Context Protocol, supporting multi-version negotiation (2024-11-05 to 2026-07-28) over HTTP SSE + stdio transports. |
| **A2A** | Client + Server | Agent-to-Agent protocol v1.0, managing tasks (SendMessage, GetTask, CancelTask, ListTasks). |
| **ACP** | Server | Agent Communication Protocol in stdio service mode. |

### Client UI

- **TUI Mode**: FTXUI-based terminal interface featuring:
  - Message list supporting User, Event, Assistant, Thinking, Tool, System, and Tip roles.
  - Foldable message blocks (user messages, event inputs, Thinking/Tool/System/Tip) toggle on click: a user message starts with `-` (expanded) or `+` (folded, one-line preview); event inputs start folded and render as a `+ [Event] <name>` header with tool-like colors.
  - Automatic folding/expansion of Thinking and Tool blocks (expanded while executing, folded upon completion; a Thinking stream the user manually expanded stays expanded when committed).
  - Interactive click-to-fold/expand: Clicking finalized messages toggles `msg.collapsed`; clicking the tail Thinking block during active streaming toggles the shared override state (`TUIRenderState::streamThinkOverride`, cycling: unset follows TailThinkingMode / folded / expanded). The override is scoped to the current stream: a manually expanded thinking stream stays expanded once committed (`pushCurrentTokenLocked` derives `msg.collapsed` from it, so the end of thinking no longer folds it back), and it resets to -1 on commit / new stream start so the next thinking round follows the configured default (it lives in the shared state because the commit happens on the client thread and has to read the UI thread's click). Hit areas are mapped from the previous frame's `visibleBoxes` (`collapsibleBoxes_` + `collapsibleIsStream_`).
  - Real-time streaming token rendering with Copy-on-Write (COW) semantics, preventing O(n²) string accumulation.
  - Declarative interrupt-prompt rendering (generic mechanism; the TUI holds no specialization for any prompt type, including permission): the agent side declares the header segments and an **ordered block list** in `InterruptHandleArg.ui` (schema: [interrupt_ui.h](/agent/lib/include/agentxx/ui_desc/interrupt_ui.h)); the client `InterruptOverlay` (a dialog) reuses the declarative component layer for rendering, hit areas, interaction and result assembly:
    - **No clickable form in the message list any more**: the server collects pending interrupts in the host pending interrupt table and pushes the full list to all connected clients (`WirePendingInterrupts`, with a revision number); the client shows `· Pending interrupts (n)   Handle` above the input bar, and clicking "Handle" opens a dialog listing the interrupts of all sessions; picking one opens its form (`InterruptOverlay` renders the descriptor). The descriptor may contain multiple control blocks and the user submits all values at once; the descriptor is **self-contained** (no other message fields are read by the client).
    - **Content blocks compose freely** (custom rendering): `text` (style/indent/hard-wrap) / `markdown` (rich text rendered with the client markdown renderer; line-based front-ends print the source) / `diff` / `separator` / `gap`; the reserved `custom` block (component + props) renders its `fallback` text until client-side component renderers exist.
    - **Control blocks declare their interaction form** (`control`): `buttons` (option buttons; `commitOnPick` submits on click) / `select` (vertical single-choice list) / `checkbox` / `text` / `number` (`integer`/`min`/`max`/`step`). Validation failures show a tip under that control and block submission; the keyboard acts on the most recently clicked control. **There is no "parameter type" (bool/int/enum…) concept in the protocol** — producers that want a "typed inputs + confirm" form generate the descriptor with the preset templates ([interrupt_presets.h](/agent/lib/include/agentxx/ui_desc/interrupt_presets.h): `preset::inputForm` / `permissionCard` / `confirmCard`).
    - The result is **always an object** `{"values": {"<control id>": value}}` (checkbox=bool / number=number / buttons & select=raw option value / text=string); an empty object means "not answered"/cancelled. Permission's "remember this choice" is a checkbox control (id `remember`); the **rule is registered agent-side** (the permission handler consumes `values.remember`), the client holds no permission semantics.
    - **The waiting tip is written by the server**: when an interrupt is created the server inserts a non-clickable `Role::Tip` row in the source session view history (`TipData::interrupt`: `interruptId` / `status` (pending / handled / canceled / timeout / invalid) / `node` / `handle` / `resultText`); on submit / cancel / timeout / invalidation the server overwrites that same row with `update_message`. The client only sends the form values or a cancel through `WireInterruptResponse` (addressed by `agentId` + `sessionId` + `interruptId`, with a `canceled` flag for cancel).
    - The descriptor is **required** for interrupts routed to a client (producers build it with presets or builders); interrupts that never enter the client rendering path may keep it empty. A missing/invalid descriptor is a contract error (diagnostic line, non-interactive); unknown block kinds are ignored/degraded (forward compatible); **no backward compatibility is retained**.
    - Hit areas are keyed by **block index** + control id + sub index; rendering and estimation are single-sourced: one layout pass (row model) yields both the elements and the row count, avoiding layout/estimate drift (see [interrupt_view.h](/agent/client/include/agentxx-client/io/tui/components/interrupt_view.h)); content blocks share one implementation with the plugin tool-decor items ([ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)).
  - Permission card with "Remember this choice" (declarative interrupt UI descriptor; the checkbox value is returned as `values.remember` and the rule is registered agent-side).
  - Runtime model selector dialog.
  - Right-hand sidebar (Log console, Information panels, Planning visualization).
  - Pending user input queue: Inputs submitted during active turns queue up and dispatch automatically when the turn finishes. The queue is kept per session by the server and pushed via `MessageQueueUpdate`; the client only shows the server-pushed queue, does not insert into the local queue when sending a message, and waits for the server push after delete/clear so that multiple clients see the same queue. Supports single item removal, full clear, and immediate interruption execution ("insert" button via `WireInterruptAndRunNext`).
  - Deferred model application: Confirming a model change in the selector dialog does not switch immediately; it attaches to the next user message (`WireUserInput.model`), applying automatically when the agent starts the next turn (mirroring remote `--model` parameter behavior); immediate switching remains available via `WireSelectModel`.
  - Multimodal file input (yaml `models[].image_input/audio_input/video_input`):
    the `[+ Attach]` button appears at the input bar only when the current model supports
    any multimodal input (no hotkey; mouse click opens FilePickerOverlay via `modal_->pushModal`);
    the picker filters by model capability (images png/jpg/jpeg/webp/gif/bmp; audio
    wav/mp3/ogg/m4a/aac/flac; video mp4/mov/webm/mkv; non-media hidden,
    unsupported types dimmed and unselectable) with directory navigation
    (Up/Down + Enter + Esc + mouse; the picker is a pure navigation list without
    a filename filter input).
    - **Same device**: the client reads the file and Base64-encodes it as an RFC 2397 Data URL,
      mounts it to the attachment tray after size pre-check (image <=10MB / audio <=25MB /
      video <=50MB / <=5 per message, oversize rejected via toast), and sends it with text via
      `WireUserInput.attachments`; the server queues attachments and assembles them into
      ChatMessage image/audio/video_urls for providers; the message list renders attachment
      cards (click opens via system viewer, remote dataUrl is spooled to a temp dir first);
      SQLite persistence strips dataUrl keeping only metadata; context compaction downgrades
      old attachments to plain-text tags.
    - **Cross device** (remote mode and client/server run on different devices): the picker adds
      "local / server" tabs on top (Tab key or click; the tabs are not rendered on the same
      device, so they cannot be hit there). The server tab lists **server-side** directories via
      `list_dir` (reply `data: {currentDir, parentDir, entries[]}`; paths are UTF-8 on both sides;
      the scan runs on the server thread pool and never blocks the agent io thread; the initial
      directory is the server session work dir carried by the `session_focus` reply). Picking a server file builds an attachment
      with `pathOrUrl` only (no base64), so large files are not relayed through the client:
      the server reads and encodes the file itself before calling the provider. Device identity
      comes from HelloAck's `serverDeviceId` (32-char MD5) compared with the client's own id;
      the in-process direct mode is always "same device".
  - File edit diff comparison rendering.
  - Mermaid stateDiagram-v2 state machine rendering (renders ```mermaid blocks in messages, and Plan dialog roadmap state diagrams).
  - Context token utilization status bar.
  - Theme switching (persisted to `{dataDir}/sqlite/global.db`).
  - Flat (surface-based) modal style: No borders or divider lines - title bar, content
    area and bottom hint bar are told apart purely by background colors
    (`surfaceHeaderColor` / `surfaceColor` / `surfaceFooterColor`; error modals use
    `surfaceErrorHeaderColor` with error-colored title text), while `surfaceScrimColor`
    fills the screen behind an open modal.
  - Flat (+ corner) modal frame with built-in padding: A modal is a filled rectangle whose four
    corners are drawn with "+" markers (the marker cell takes the body color as foreground and the
    outside color as background; each marker spans 2 columns - the "+" plus its adjacent blank) and the
    frame itself provides all spacing - 2 cells of padding on every side plus 1 blank row between
    the title bar, content area and bottom hint bar, so titles and content rows carry no padding
    of their own (translation entries no longer include decorative spaces either). Modals are
    centered at their natural size; when the height is constrained the content area absorbs the
    extra rows. Frame helpers live in
    [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h)
    (`TuiSurfaceStyle` + `tuiSurfacePopup`/`tuiSurfaceFrame`), palette tokens in
    [tui_theme.h](/agent/client/include/agentxx-client/io/tui/tui_theme.h).
  - Session selector modal (F3): Lists persisted sessions (`list_sessions`, keyset cursor pagination ordered by most recent activity), switching via `session_unfocus` + `session_focus`, with the server pushing the new session's sync (tail-window paginated), model info, and context statistics to this connection.
  - Settings modal: Items are grouped (Interface / Display / Update / Other) and the content area is height-capped and scrollable
    when the terminal is too short (the selected item scrolls into view automatically; the wheel moves the selection).
    The "Update" group holds the "check on startup" switch and a "check now" item; the "Other" group holds a "keybinds"
    item showing the number of registered keybinds and opening a read-only list modal.
  - Info sidebar footer (three lines): work directory line (`{dir} [ authorization button ] {abs path}` — the button shows and
    toggles the root default access policy `ask` / `allow` / `deny`; the state belongs to the agent-side permission group and the
    client only mirrors it: initial value from the handshake/query, corrected by server broadcasts), an
    `Agentxx <version> · connection` line, and (when a newer release exists) an update notice line that copies the release URL.
  - Update check (optional): queries the GitHub Release three seconds after startup (`/releases/latest`, reading the 302
    `Location` or JSON `tag_name`, 8-second timeouts, failures only logged) and only reports when the latest version is
    greater than the compiled version; controlled by the `tui.checkUpdateOnStartup` setting. A manual check from the settings
    item reports through a modal (new version) or a toast (already latest / failed).
  - Paginated history loading: Restoring long sessions initially renders only the server's trailing window (100 items locally). Scrolling upward automatically paginates older history via `get_view_messages`, anchoring scroll position stably until reaching session beginning (`historyWindowStart=0`).
  - Connection status banner: Displays connection states (Connecting / Failed with clickable [Retry] button / Connected). Sending input while Connecting is rejected with a not-ready toast. Local mode is set ready by `LocalHostRuntime` (server-ready callback / `onServerReady`); remote mode is driven via `mode_runners` connection coroutines (`TUIRenderState::connState`).
  - Step-by-step startup progress banner: Initialization phases of `agent init()` (model registry, middlewares, loading MCP/RAG/plugins — plugin loading includes runtime environment probing for python/node and PowerShell) report via `AgentContext::initNotifier` → `ClientAgentIOBase::onServerProgress`. The banner dynamically reflects the active startup task, switching to keyboard shortcuts once ready.
  - Top-of-screen toast notifications.
  - Mouse drag-selection copying: Left-click drag and release copies text to the system clipboard (Win32 API on Windows, OSC 52 escape sequences on Linux/macOS subject to terminal support, confirmed via toast).
  - Auto-scroll lock to bottom (`Scrollable` component).
  - System resource metrics (CPU/RAM) & CodeGraph indexing status: Rendered via client-side plugin extensions (`agentxx_system_monitor` sidebar Info section + `/sysinfo` command / `agentxx_codegraph` Info section). Sampling and scheduling occur within plugins (`agentxx_system_monitor` samples periodically on agent side, publishing usage events forwarded to client plugins via `WirePluginData`). TUI core never initiates resource requests or parses plugin-specific payloads.
  - Info panel Context section: the first section of the sidebar Info tab content area shows the
  session's **cumulative** token usage (used / cached / input / output + cache hit rate); the
  Append section (loaded components) and plugin Info sections follow it. The numbers arrive with
  `WireContextStats` (the server sends the running totals each time, the client overwrites its
  copy). This is not the same quantity as the status bar's context occupancy — the latter falls
  back after compaction; the client shows "( no data )" until the server has reported any usage.
- Plugin Info section injection: Client plugins register content on the `info` slot (a title plus `{"blocks":[…]}`) and it is rendered into the sidebar Info tab below the component list, straight from the client plugin content snapshot.
- **Modular TUI Rendering**: Message list, sidebar, overlays, and diff tools are cleanly split into dedicated source files.
- **LazyScrollable (Flutter ListView.builder Paradigm)**: Message lists use a lazy virtual rendering architecture—describing lists via `itemCount`, `itemKey`, `estimateHeight`, and `buildItem` callbacks. Only viewport-intersecting children are constructed, laid out, and painted. Constructed children are cached in a bounded LRU cache (budgeted by both item count and source byte size), purging off-screen messages to decouple memory consumption from conversation length. Off-screen items utilize estimated heights, updated with measured heights upon entering view. Cache invalidation keys use message pointers combined with cheap O(1) mutations (`TUISharedState::mutableMessage`), avoiding expensive per-frame full-text hashing. Two-phase layout: builds and measures visible children (correcting estimated total heights) before calculating unified positioning, eliminating 1-line layout jitter during token streaming.
- **TUILogSink**: Diverts `XX_LOG` output directly into the TUI right-hand log panel.
- **CLI Mode**: Streamlined stdin/stdout terminal interaction.

### Training System

- **Evolutionary Training**: `EvolutionTrainingAgent` powers autonomous prompt optimization:
  - Mutation Strategies: Character-level random mutations (UTF-8 codepoint safe) + LLM-generated mutations; pre-deduplication before offspring evaluation.
  - Evaluation: Evaluates test suites supporting exact matching and LLM-assisted grading; test cases are randomized to avoid early-termination bias; single-case failures score 0 without halting training; evaluation sessions are immediately cleared (preventing memory/SQLite accumulation).
  - Optimization: Feedback-driven LLM prompt patch generation; patches normalize and filter empty fields ("" indicates keep unchanged), preventing accidental prompt clearing.
  - Elite Re-evaluation: Top N elites are re-evaluated each generation with Exponential Moving Average (EMA) smoothing (`PromptVariant.smoothedScore`), mitigating LLM grading noise in ranking and convergence checks.
  - Convergence Detection & Deduplication: Hash checks followed by full field comparisons prevent collision misdeletions.
  - Cancellation Support: Inspects `cancelToken` across generation and test case boundaries, saving progress for graceful termination (train mode handles SIGINT/SIGTERM via `asio::signal_set`, with repeated Ctrl+C triggering hard exits).
  - Persistence: Atomic saving (temporary file + rename) with backup rotation; empty population archives are rejected.
- **Training Configuration**: Supports independent models for training, scoring, and optimization; scorers and optimizers utilize lightweight `BaseAgent` instances (no toolchains), while the training agent runs full `CodeAgent`.

### Extension Capabilities

The following capabilities have been decoupled from the core library into standalone plugins under `agent/plugins/` (configured via YAML `plugins`; see `plugins.md`):

| Module | Description |
|---|---|
| **ScreenCapture** | Screen capture and streaming (multi-monitor support; plugin `agentxx_screen_capture`, Windows only). |
| **AudioStream** | System audio, microphone, and application audio stream capture (plugin `agentxx_audio_stream`, skipped on all platforms: implementation not enabled). |
| **TextSelectionMonitor** | System-wide text selection event listener (plugin `agentxx_text_selection_monitor`, Windows UI Automation only). |
| **CpuGpuMonitor** | CPU, RAM, and GPU utilization inspection (plugin `agentxx_system_monitor`: PDH/DXGI on Windows, `/proc` + sysfs on Linux/Android, mach `host_statistics` + IOKit `IOAccelerator` on macOS; tool + periodic sampling + client rendering; capability `agentxx.system_usage` returns the current system load - CPU/GPU usage plus memory and VRAM usage with total and available amounts). |
| **CodeGraphManager** | Code indexing and symbol analysis based on `codegraph-cpp` (plugin `agentxx_codegraph`): Indexing scope configured via plugin args in YAML `plugins` (`paths` directory list, defaulting to current working directory if empty; `ignore_paths` with wildcard support; `use_gitignore` respecting `.gitignore` rules, `.gitmodules`, and `.git`). Traversal prunes ignored subtrees immediately, and filesystem watchers apply identical filters. SQLite indices reside at `{dataDir}/sqlite/codegraph/<hashed_path>/index.db`; skipped if `dataDir` is unconfigured. |

---

## Usage Guide

### Compilation

```bash
# Linux Debug
bash agent/script/linux_debug_build.sh

# Linux Release
bash agent/script/linux_release_build.sh

# Windows Debug
agent\script\windows_debug_build.bat

# Windows Release
agent\script\windows_release_build.bat

# Windows Release (Cross-compilation on Linux)
bash agent/script/cross_windows_release_build.sh

# Android (Cross-compilation on Linux)
bash agent/script/cross_android_release_build.sh
```

Compilation artifacts output to the `agent/build/{platform}-{mode}/exec/` directory.

Build profiles: platform build scripts pass only `-DAGENTXX_BUILD_PROFILE=<name>` plus platform-specific
arguments (toolchain, dependency paths, generator). Shared switch defaults live in
`agent/cmake/agentxx_build_profile.cmake`: `linux-debug`, `linux-release`, `macos-debug`,
`macos-release`, `macos-x64-release`, `ios-release`, `android-release`, `cross-windows-release`,
`windows-debug`, `windows-release`. Explicit `-D` arguments (or values already in the build cache)
take precedence over the profile; `agent/script/deps/build_common.sh` holds the shell scripts'
shared version lookup, ccache setup, environment checks, CMake argument generation and macOS
strip/resign steps. Dependency versions, download URLs, sha256 values and pinned commits are
centralized in `agent/script/deps/deps.list`, read by `libbuild.sh`, `build_common.sh`,
`prepare_windows_deps.ps1` and `cross_windows_release_build.sh`; downloads are checked against
the manifest and fail on missing or mismatched checksums.

The test and benchmark programs no longer compile `client/src` or plugin sources directly. They
link static libraries installed into the install prefix during the build (tests and benchmarks use
the install prefix as include root instead of `plugins/` as a source include root):
- `agentxx_client_static` (`agent/client/CMakeLists.txt`, exported package `agentxx_client`):
  client implementation; the `agentxx` executable and tests/benchmarks link the same copy. The
  test-only `AGENTXX_TUI_TEST_ACCESS` helpers are defined in
  `agent/client/src/io/tui/tui_test_access.cpp`, and the macro is enabled for that file only; the
  production program does not reference these symbols, so its object file is not pulled from the
  static library.
- `agentxx_chatbot_logic` / `agentxx_paddle_ocr_logic` / `agentxx_ggml_logic`
  (`agent/plugins/CMakeLists.txt`, exported package `agentxx_plugin_logic`): pure logic of the
  three plugins; plugin dynamic libraries and tests link the same copy.
- Plugin `*_impl.h` and pure logic headers used directly by tests (`filesystem` /
  `execute_command` / `system` / `websearch` / `rag_search` / `string` / `math` / `chatbot` /
  `paddle_ocr` / `ggml`) are installed under `include/` of the install prefix by the lib build.

### Running Tests

```bash
# Run all tests
path/to/agentxx_test

# Stop immediately upon first failure (fail-fast)
path/to/agentxx_test --fail-fast

# Run specified test modules only
path/to/agentxx_test string_util regex agent
```

Available test modules (matching the module list in
`agent/test/include/agentxx-test/test_module_list.h`, from which `test.cpp` expands the
registration):
- Synchronous modules: `string_util`, `regex`, `json`, `json_view`, `json_reflection`, `diff_util`, `events`, `concurrency`, `misc_fixes`, `aho_corasick`, `util_misc`, `training`, `settings_db`, `toolcall_args`, `interrupt_ui`, `ui_items`, `ui_kit`, `ffi_c_api`, `plugin_runtime`, `plugin_sdk`, `plugin_bridge`.
- Synchronous modules (client side, only with `AGENTXX_BUILD_CLIENT`): `config_loader`, `tui_settings`, `update_check`, `tui_input`, `tui_interrupt`, `tui_scroll`, `tui_sidebar`, `tui_context_overlay`, `tui_form`, `tui_stream`, `tui_surface`, `tui_theme`, `tui_tool_header`, `tui_ui_items`, `tui_widget`, `sessionId`, `mermaid_state`.
- Asynchronous modules: `event_stream`, `event_bridge`, `interrupt_bus`, `subagent_bus`, `subagent_tool`, `agent_host`, `string_tools`, `math_tools`, `share_store`, `session_persistence`, `rag_search`, `datetime`, `filesystem`, `command`, `worktree`, `web_search`, `codegraph`, `screen_capture`, `cpu_gpu`, `text_selection`, `http`, `network_timeout`, `websocket`, `remote_agent`, `mcp`, `acp`, `a2a`, `openai_provider`, `anthropic_provider`, `plugins`, `plugin_resources`, `plugin_multi_instance`, `client_plugins`, `cancel`, `message_supplement`, `summarization`, `checkpoint_store`, `agent`, `memgrowth`.
- Platform modules: `screen_capture`, `text_selection`.

Test source directory layout: Root (entry `test.cpp`) / `core/` (lib core) / `plugin/` (plugin system & integrations) / `client/` (TUI/CLI, compiled only under `AGENTXX_BUILD_CLIENT`) / `fixtures/` (shared fixture implementations).
Test headers live under `include/agentxx-test/` in the sub-directory matching their source group (`core/`, `plugin/`, `client/`, `fixtures/`) and sources include them as `#include "agentxx-test/<group>/test_xxx.h"`—the source directories are no longer include roots, so headers can never clash with same-named files from other libraries.
Shared fixture headers live in `fixtures/` (`http_recorder.h` / `endpoint_fixture.h` / `fake_provider.h` / `llm_simulator.h`, etc.; longer implementations live in `agent/test/fixtures/*.cpp`); `core/`, `plugin/` and `client/` hold only module declaration headers.
Conventions for adding new test modules: Headers contain only function declarations; assertion counters are defined in anonymous namespaces within the module's `.cpp`, with `#define XX_TEST_PASSED g_xxx_passed` / `#define XX_TEST_FAILED g_xxx_failed` mapping assertion macros from `test_framework.h`, returning `TestResult{g_xxx_passed, g_xxx_failed}` at function end—macro overrides or `extern` exports in headers are strictly forbidden to prevent cross-TU macro contamination.

### Configuration File

Configuration files use YAML format (defaults to `{program_cwd}/agentxx-config.yaml`, overrideable via `agentxx --config <path>`). Selected values support `${VAR}` environment variable expansion:

```yaml
model:
  list:
    - name: "my-model"
      type: "openai"              # "openai" / "anthropic" / "openai-responses"
      base_url: "https://api.example.com"
      api_key: "${MY_API_KEY}"    # Resolved from .env or system environment
      model_name: "gpt-4"
      api_path: ""                # Custom API endpoint path (e.g. "/v1/chat/completions"); empty uses default
      send_thinking: false        # Whether to echo thinking/reasoning_content back in context to the model
      request_reasoning_summary: true # When send_thinking is true, requests reasoning summary from upstream
                                  # (Responses API include parameter). Gateways like opencode-muse-spark do not
                                  # support the reasoning.summary_text variant and require this to be false
                                  # to avoid HTTP 400 errors; can also be overridden via extra_api_config include array
      ssl_verify: null            # Explicitly toggle TLS certificate verification (true/false); omitted uses default
      connect_timeout: 16
      read_chunk_timeout: 60
      output_idle_timeout: 600    # Abort (and retry) when no real output (content / thinking /
                                  # tool-argument fragments) arrives for this many seconds
                                  # (0 = disabled, default 600). The chunk timeout above resets on
                                  # any byte, so upstream keep-alive heartbeats (`: ping` comments,
                                  # `{"type":"ping"}`, empty deltas) can hold a request open forever;
                                  # this limit catches that and logs one WARN per 60 s while waiting
      max_concurrent_connections: 5   # Maximum concurrent HTTP connections for this model endpoint (default 5, 0=unlimited)
                                      # LLM requests use an HTTP keep-alive connection pool: idle connections are reused;
                                      # excess concurrent requests queue for available connections
      image_input: false              # Whether image input is supported (multimodal; default false)
      audio_input: false              # Whether audio input is supported (multimodal; default false)
      video_input: false              # Whether video input is supported (multimodal; default false)
                                      # When any is true, the TUI input bar shows a [+ Attach] button;
                                      # the file picker filters by these types (images png/jpg/jpeg/webp/gif/bmp
                                      # <=10MB; audio wav/mp3/ogg/m4a/aac/flac <=25MB;
                                      # video mp4/mov/webm/mkv <=50MB; <=5 attachments per message).
                                      # image_input/audio_input/video_input are also enforced server-side:
                                      # an attachment whose type is not declared is not sent to the model
                                      # (most endpoints reject e.g. a `video_url` part with HTTP 400), the
                                      # user message instead carries a `[附件未传给模型] 1 个图片
                                      # (模型配置 image_input = false)...` note with the file name and path;
                                      # such URLs already stored in the context are dropped before the request.
                                      # The client reads files and transmits them as RFC 2397 Data URL (Base64);
                                      # on cross-device setups (remote client+server on different devices) the picker
                                      # additionally offers a "server" tab; picking a server file sends only its path,
                                      # the server reads and encodes it itself (see "Client UI / multimodal file input");
                                      # SQLite persistence strips dataUrl keeping only metadata; during context
                                      # compaction old attachments downgrade to plain-text tags
      model_context_max_token: 128000
      extra_headers:              # Additional HTTP request headers (e.g. custom authentication/gateway headers)
        x-custom-header: "value"
      extra_api_config:           # Extended configuration merged into request body
        temperature: 0.7
      # Max output tokens automatically selects parameter name: standard models send max_tokens,
      # newer reasoning models (o1/o3/o4/gpt-5) automatically map to max_completion_tokens

  use:
    default: "my-model"           # Primary model
    subagent: "my-model"          # Subagent model (pinned to the subagent session at creation;
                                  # primary model when unspecified)
    acp: "my-model"               # ACP service mode model
    train: "my-model"             # Training agent model
    train_scorer: "my-model"      # Training scoring model
    train_optimizer: "my-model"   # Training prompt optimizer model

mcp:
  list:
    - namespace: "agentxx.my_mcp"    # Namespace is always written as agentxx.<name>: the prefix is
                                       # added when missing; agentxx.protect.* is rejected (entry skipped)
      url: "http://localhost:3000/mcp"
      timeout: 120                     # Whole tool-call timeout in seconds (0=unlimited, default 120);
                                       # internal fixed timeouts: single request 60s / initialization 10s

  # Unified data root directory (leave empty/unconfigured = no persistence: settings/sessions/codegraph
  # remain strictly in memory and will not survive restarts; supports ~ and ${VAR} expansion, relative
  # paths resolve against working directory)
  # Special keyword `default` (tui/cli modes only): uses the system data directory
  #   - Linux/macOS: ~/.agentxx/
  #   - Windows: %APPDATA%/agentxx/
  # Sub-paths created under data_dir:
  #   - {data_dir}/sqlite/global.db                     Global settings (TUI settings, themes, etc.)
  #   - {data_dir}/sqlite/sessions/{sessionId}/          Session data (session.db, including store table)
  #   - {data_dir}/sqlite/sessions/list.db               Global session table (session list basic info)
  #   - {data_dir}/plugins/data/{plugin id}/              Plugin-owned data (plans/index/captures/media/downloads)
  #   - {data_dir}/plugins/installed/                     Installed plugins (reserved)
  # data_dir: ~/.agentxx

  # Session working directory (leave empty/unconfigured = uses current process working directory)
  # - Supports ~ and ${VAR} expansion, relative paths resolve against startup directory
  # - Effective scope: default approval boundary for permission.mode=ask / base directory for filesystem
  #   tools and permission checks / initial working directory for spawned child processes /
  #   plugin projectRoot (get_config; e.g. codegraph indexes this path by default if paths is unconfigured)
  # - Use case: In server deployments and multi-instance FFI embeddings, binds agent execution to a specific
  #   directory independent of process launch path (empty behaves identically to default cwd)
  # work_dir: ${AGENTXX_WORK_DIR}

  # Skill directory list (progressive discovery and loading of SKILL.md; relative paths resolve to work_dir)
skill:
  list:
    - "./skills"

  # Context file list (Memory; content is appended to the system message,
  # which is part of the stable prefix and can hit upstream KV/prefix caching)
memory:
  list:
    - "./AGENT.md"

  # Agent session delegation toggle (default true; when false, SubagentManagerMiddleware does not
  # inject the `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` tools, preventing
  # model-initiated delegations; event bus service service.subagent.execute remains registered for
  # internal uses like context compaction)
subagent:
  enable: true

# Git worktree mode (default false)
# - When enabled, registers `agentxx_git_worktree` tool + injects worktree behavior prompts each turn:
#   instructs models to create dedicated worktrees and bind sessions when starting code modification tasks,
#   enabling concurrent multi-session development in a shared repository (see "Git Worktree Mode" below)
worktree:
  enable: false

# Plugin configuration (all plugins loaded dynamically via path; relative paths resolve to absolute
# against process working directory; build artifacts reside under exec/plugins/<plugin_name>/;
# CodeGraph loaded here: requires AGENTXX_ENABLE_PLUGIN_CODEGRAPH at compile time)
plugin:
  list:
    - path: "./plugins/agentxx_codegraph"  # Path to plugin shared library or directory (with plugin.yaml)
      enabled: true                        # Default true
      sides: [agent, client]              # Served-side list (agent / client; omitted = both sides; only listed sides are mounted)
      config: ""                           # Optional plugin configuration file or directory (supports ~ and ${VAR};
                                           # resolved to an absolute path and passed to the plugin via
                                           # get_plugin_config_path)
      args:                                # Plugin arguments (passed verbatim to plugin, schema defined by plugin)
        # ---- agentxx_codegraph args ----
        paths:                             # Indexing paths list (optional, multiple directories)
          - "/path/to/proj_a"
        ignore_paths:                      # Ignore patterns (supports * wildcards; skipped on match)
          - "**/third_party/**"
        load_cwd: true                     # Indexes current working directory if paths is omitted
        use_gitignore: true                # Respects .gitignore rules, .gitmodules submodules, and .git
                                           # Index database: {data_dir}/plugins/data/agentxx_codegraph/sqlite/codegraph/<hashed_path>/index.db
                                           # (plugin data directory comes from the host; skipped if data_dir is unconfigured)
    - path: "./plugins/agentxx_websearch"
      args:
        # ---- agentxx_websearch args (all search settings live here) ----
        api_url: "https://duckduckgo.com/html/?q={}"  # Traditional search API, `{}` is the query
        convert_html2markdown: true                   # Convert HTML responses to Markdown
        # model:                                      # Configures model-driven search instead
        #   base_url: "https://api.example.com/v1"
        #   api_key: "${WEBSEARCH_API_KEY}"
        #   model_name: "speaker-1"
        #   read_chunk_timeout: 100

  # Permission prompt mode (default ask; see PermissionMode)
  # - ask:     Allows reads/writes within working directory, prompts user for external paths (default)
  # - all_ask: Prompts user for all file reads and writes
  # - pass:    Allows all operations without prompt
  # - deny:    Denies all operations without prompt
permission:
  mode: ask
  whitelist:      # Always allowed paths (longest prefix matching with * wildcard; overrides mode default)
    list: []
  blacklist:      # Always denied paths (blacklists take precedence over whitelists on collision)
    list: []
```

> **Codex (Responses API) Configuration Example**:
> ```yaml
> model:
>   list:
>     - name: "openai-responses"
>       type: "openai-responses"          # OpenAI Responses API (/responses)
>       base_url: "https://api.openai.com"  # Or ChatGPT Codex compatible gateway
>       api_key: "${CODEX_API_KEY}"
>       model_name: "gpt-5-codex"
>       extra_api_config:                 # Optional overrides: reasoning effort, persistence, etc.
>         reasoning:
>           effort: "high"
> ```

Environment variable precedence: `Built-in variables` > `--env override file` > `.env file` > `System environment variables` > Retain `${VAR}` literal.
Built-in variables (injected by `main` at startup for YAML expansion):
- `${AGENTXX_WORK_DIR}`: Process working directory after launch (forward slash format).
- `${AGENTXX_EXEC_DIR}`: Directory containing the `agentxx` binary (forward slash format).

**Layered configuration (base + overlay)**:

| Layer | Config file | .env |
|-------|-------------|------|
| overlay | `--config` path (default `{cwd}/agentxx-config.yaml`) | `{cwd}/.env`, then `<config dir>/.env` |
| base | `{data_dir}/agentxx-config.yaml` | `{data_dir}/.env` |

- The base directory comes from the overlay's `data_dir` (`~` / `${VAR}` / relative paths /
  keyword `default` supported); when the overlay has no `data_dir` (or no overlay config
  exists) the system data directory is used (`~/.agentxx/`, Windows `%APPDATA%/agentxx/`),
  i.e. a working directory without a config file loads the data directory config directly.
- Only one base layer is loaded (the base's own `data_dir` is not followed further).
- When base and overlay resolve to the same file (e.g. `--config <data_dir>/agentxx-config.yaml`)
  it is loaded once, so items are not duplicated.
- A missing/broken base only logs and is skipped; a broken overlay aborts startup.
- `.env` precedence: built-ins > `--env` > overlay `.env` > base `.env` > system environment.
  Merged variables expand `${VAR}` in both layers.

**List sections** (`model` / `plugin` / `mcp` / `skill` / `memory` /
`permission.whitelist` / `permission.blacklist`) use a fixed structure:

```yaml
model:
    overwrite:                 # merge policy (optional; defaults to mode: merge)
        mode: merge            # merge (default: inherit and stack base) | replace (only this layer)
        remove:                # optional: drop entries from the merged result (matched by identity)
            - old-model
    list:                      # entries provided by this layer (omitted = empty list)
        - name: my-model
    use:                       # model section only: model per purpose (formerly top-level use_model)
        default: my-model
plugin:
    overwrite: {mode: merge, remove: [agentxx_codegraph]}
    list:
        - path: builtin://agentxx_filesystem
```

- Identity used by `remove` (and by keyed merging): `model` by `name`, `plugin` by `path`
  (`name` / `builtin://<name>` also match), `mcp` by `namespace`, `skill` / `memory` /
  permission lists by the string itself.
- `remove` applies in both modes (also to entries of this layer's own `list`); unmatched
  entries produce a warning. Policies come from the overlay only.
- Clear an inherited list: `overwrite: {mode: replace}` without `list`.
- The old keys `models` / `plugins` / `use_model` have been removed: use
  `model.list` / `plugin.list` / `model.use`; they are reported as unknown top-level keys and ignored.
- Other sections: scalars are overridden by the overlay, mappings merge key by key,
  and lists inside mappings replace wholesale.

### Command-Line Usage

```bash
agentxx [mode] [options]
```

**Modes:**

| Mode | Description |
|---|---|
| `tui` | Interactive TUI mode (default). |
| `cli` | Interactive stdio command-line mode. |
| `server` | Launches WebSocket agent service. |
| `acp` | ACP stdio service mode. |
| `train` | Evolutionary prompt training mode. |

**Options:**

| Option | Description |
|---|---|
| `-h, --help` | Displays help message. |
| `-v, --version` | Prints the version (`Agentxx v<version>`; constant in `agentxx/version.h`). |
| `--config <path>` | Configuration file path (default: `agentxx-config.yaml`). |
| `--env <path>` | Path to override environment variables file. |
| `--agent <url>` | Remote agent server address (`ws://host:port/agent`). |
| `--token <token>` | Authentication token. |
| `--model <model>` | Remote model name. |
| `--host <host>` | Server bind address (default: `127.0.0.1`). |
| `--port <port>` | Server bind port (default: `7007`). |

**Typical Invocations:**

```bash
# Local TUI mode (Client + Agent in single process)
agentxx tui --config agentxx-config.yaml

# Local CLI mode
agentxx stdio --config agentxx-config.yaml

# Launch WebSocket Server
agentxx server --host 0.0.0.0 --port 17000 --config agentxx-config.yaml

# Connect to remote agent (TUI)
agentxx tui --agent ws://192.168.1.100:17000/agent --token xxx

# Connect to remote agent (CLI)
agentxx stdio --agent ws://192.168.1.100:17000/agent?token=xxx

# ACP stdio service
agentxx acp --config agentxx-config.yaml

# Prompt training mode
agentxx train --config agentxx-config.yaml
```

### JSONL Mode (Script-Driven)

`jsonl` mode shares the same Wire protocol, endpoint and session runtime with `server` mode and
only replaces the transport with line-delimited JSON on stdin/stdout. External scripts or
processes written in other languages can drive a session directly, without WebSocket and without a
C++ client:

```
stdin  : one client -> server message per line (hello / session_focus / user_input / cancel / select_model ...)
stdout : one server -> client message per line (hello_ack / reply / delta / turn_result ...)
stderr : logs and diagnostics (never mixed into stdout, so stdout stays line-parseable)
```

Messages have exactly the same format as the WebSocket transport (the same `WireMessage` definition,
see [wire-protocol-fields.md](../../zh-cn/design/wire-protocol-fields.md)); only the framing differs.

Conventions:

- **The peer fills in the address**: messages carry `agentId` (the built-in root is `root`) and
  `sessionId` (any string; the session runtime is created on demand at the first `session_focus`).
  After the handshake send `session_focus{agentId, sessionId, historyTail: 0}` to focus the session
  to use (`historyTail: 0` = full sync); the server replies `reply` (`data` carries `workDir` /
  `title`) and pushes the session's `sync` and other state.
- **A response is not turn completion**: the `user_input` reply (`reply`, `data.status` =
  `started` / `queued` / `steered` ...) only says the input was accepted; completion is reported
  by `turn_result` (`hasError` / `interrupted` / `errorMessage`). The process exit code only says
  whether the process ran normally, not how the turn ended.
- **One-shot runs**: after stdin reaches EOF no new input is accepted, but the connection stays
  open (pushes for running turns and queued input keep being written) until they finish (300
  seconds by default) before the process exits. `SIGINT` / `SIGTERM` also shut down, with a short
  deadline (5 seconds; a long turn is not waited for).
- Invalid lines do not end the session: the endpoint replies with
  `{"type":"error","code":"bad_frame","message":...}` and keeps reading. Empty lines are ignored.
- **Multimodal attachments are supported**: `user_input` may carry an attachment list (each item
  has `type`: image|audio|video, `display_name`, `mime_type`, `size_bytes`, and `data_url` or
  `path_or_url`). The server validates before accepting: oversized files (images 10MB, audio 25MB,
  video 50MB) are rejected with `attachment_too_large`, more than 5 attachments in one message
  with `too_many_attachments` (the `reply` has `ok=false`, `data.status="rejected"`,
  `data.reason` set to the reason above).
- The connection phase matches WebSocket: before the handshake only `hello` is accepted (other
  requests with a `requestId` get a `reply` with `reason="invalid_state"` plus an
  `error{code:"not_handshaken"}` push).

Minimal example:

```bash
printf '%s\n' '{"type":"hello"}' \
              '{"type":"session_focus","agentId":"root","sessionId":"s1","historyTail":0,"requestId":1}' \
              '{"type":"user_input","agentId":"root","sessionId":"s1","text":"hi","requestId":2}' \
  | agentxx jsonl --config agentxx-config.yaml \
  | jq -c 'select(.type=="reply" or .type=="turn_result")'
```

Implementation: transport in
`agent/lib/{include/agentxx/agent/io,src/agent/io}/jsonl_io_transport.*` (`JsonlAgentIOTransport` plus
the single-line codec `jsonlEncodeMessage` / `jsonlDecodeLine`), run mode in
`agent/client/src/io/jsonl/jsonl_mode.cpp`. Test modules: `jsonl_mode` (framing and transport) and
`jsonl_runner` (one-shot shutdown and stdout discipline).

### Using as a Library

```cpp
#include "agentxx/agent/code_agent.h"

auto config = std::make_shared<agentxx::agent::AgentConfig>();
config->model.baseUrl   = "https://api.openai.com";
config->model.apiKey    = "sk-...";
config->model.modelName = "gpt-4";

agentxx::agent::CodeAgent agent(config);

asio::co_spawn(*agent.ioCtx, [&]() -> asio::awaitable<void> {
    co_await agent.init();

    // Single-turn conversation (non-streaming, returns full output text)
    auto result = co_await agent.runSingleInputAsync("session_1", "Hello!");

    // Session-based conversational turn (streaming deltas pushed via IO endpoint; nullptr for headless)
    auto turn1 = co_await agent.runTurnAsync("session_1", "Hi", io);
    auto turn2 = co_await agent.runTurnAsync("session_1", "Tell me more", io);

    // Custom message turn (can supply custom system prompt, returns complete output)
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "system", .content = "You are helpful."},
        {.role = "user", .content = "Hello"},
    };
    auto output = co_await agent.runOverMsgsTurnAsync("session_2", msgs);
}, asio::detached);

agent.ioCtx->run();
```

---

## Architectural Design

### Overall Architecture

```
┌────────────────────────────────────────────────────────────────────────┐
│                              Client Layer                              │
│  ┌────────────────────┐  ┌────────────────────┐  ┌──────────────────┐  │
│  │ TUIClientAgentIO   │  │ StdIOClientAgentIO │  │ Remote Client(WS)│  │
│  │     (FTXUI)        │  │     (stdio)        │  │WsAgentIOTransport│  │
│  └─────────┬──────────┘  └─────────┬──────────┘  └────────┬─────────┘  │
│            │                       │                      │            │
│            └───────────────────────┼──────────────────────┘            │
│                                    ▼                                   │
│                        ClientAgentIOBase                          │
│                     (sendToPeer / onPeerMessage /                      │
│                      onDelta / requestSessionFocus)                   │
├────────────────────────────────────┬───────────────────────────────────┤
│                     Transport Layer (AgentIOTransportBase)             │
│  ┌─────────────────────────────────┴────────────────────────────────┐  │
│  │  ChannelAgentIOTransport (In-process, zero-serialization Channel)│  │
│  │  WsAgentIOTransport (Cross-process/network, JSON over WebSocket) │  │
│  │  connect() / recv() / send() / close() / alive()                 │  │
│  └─────────────────────────────────┬────────────────────────────────┘  │
├────────────────────────────────────┼───────────────────────────────────┤
│                               Agent Layer                              │
│  ┌─────────────────────────────────┴────────────────────────────────┐  │
│  │  Control HTTP (/agent WS) / HostEndpoint (host-level endpoint)   │  │
│  │  HostEndpoint: connections / focus set / routing → AgentEndpoint │  │
│  │  SessionRuntime (per session): queue / delta buffer / replay /   │  │
│  │  grace period                                                    │  │
│  └─────────────────────────────────┬────────────────────────────────┘  │
│                                    ▼                                   │
│  ┌──────────────────────────────────────────────────────────────────┐  │
│  │                      BaseAgent / CodeAgent                       │  │
│  │  ┌────────────────────────────────────────────────────────────┐  │  │
│  │  │                    GraphEngine (ReAct Loop)                │  │  │
│  │  │                                                            │  │  │
│  │  │  __start__ → agent_start → llm → [has_tools?]              │  │  │
│  │  │                             ↑         │                    │  │  │
│  │  │                             └── tools ┘                    │  │  │
│  │  │                                  │                         │  │  │
│  │  │                              agent_end                     │  │  │
│  │  │                                  │                         │  │  │
│  │  │                               __end__                      │  │  │
│  │  └────────────────────────────────────────────────────────────┘  │  │
│  │                                                                  │  │
│  │  BaseAgent: Core infrastructure + ReAct loop + Session execution │  │
│  │  CodeAgent: Inherits BaseAgent, adds programming tools/middleware│  │
│  │                                                                  │  │
│  │  ┌──────────────┐ ┌──────────────┐ ┌──────────────────────────┐  │  │
│  │  │  ModelCall   │ │   Toolcall   │ │     AgentStart/End       │  │  │
│  │  │  WrapNode    │ │   WrapNode   │ │        WrapNode          │  │  │
│  │  └──────┬───────┘ └──────┬───────┘ └────────────┬─────────────┘  │  │
│  │         └────────────────┼──────────────────────┘                │  │
│  │                          ▼                                       │  │
│  │  ┌────────────────────────────────────────────────────────────┐  │  │
│  │  │                     Middleware Stack                       │  │  │
│  │  │  SubagentManager → Summarization → Permission              │  │  │
│  │  │  → Skill → MemoryFile → LogPrint                           │  │  │
│  │  │  (planning/worktree are plugin+tool forms, not middleware) │  │  │
│  │  └────────────────────────────────────────────────────────────┘  │  │
│  │                                                                  │  │
│  │  ┌────────────────────────────────────────────────────────────┐  │  │
│  │  │                          Tools                             │  │  │
│  │  │  Filesystem | Command | Web | RAG | CodeGraph              │  │  │
│  │  │  Planning | SubAgent | ShareStore | MCP | ...              │  │  │
│  │  └────────────────────────────────────────────────────────────┘  │  │
│  │                                                                  │  │
│  │  ┌────────────────────────────────────────────────────────────┐  │  │
│  │  │                        Providers                           │  │  │
│  │  │  OpenAIProvider | AnthropicProvider                        │  │  │
│  │  │  ModelProviderRegistry (Runtime dynamic switching)         │  │  │
│  │  └────────────────────────────────────────────────────────────┘  │  │
│  └──────────────────────────────────────────────────────────────────┘  │
│                                                                        │
│  ┌──────────────────────────────────────────────────────────────────┐  │
│  │                       EventBus (Event Bus)                       │  │
│  │  EventStream<T> (Unidirectional) | RequestResponseStream<Req,Resp│  │
│  │  Topics: Token / ToolCall / Interrupt / Permission / Subagent... │  │
│  └──────────────────────────────────────────────────────────────────┘  │
│                                                                        │
│  ┌──────────────────────────────────────────────────────────────────┐  │
│  │                       Protocol Servers                           │  │
│  │  McpServer | A2aServer | StdioAcpServer                          │  │
│  └──────────────────────────────────────────────────────────────────┘  │
│                                                                        │
└────────────────────────────────────────────────────────────────────────┘
```

### Data Flow

#### Local Mode (Direct In-Process Channel)

```
User Input → TUIClientAgentIO / StdIOClientAgentIO
    → ClientAgentIOBase.sendUserInput() (WireUserInput with agentId + sessionId + requestId)
    → ChannelAgentIOTransport::send() (client side, zero serialization)
    → ChannelAgentIOTransport::recv() (server side)
    → HostEndpoint::serveTransport → onConnectionMessage (routed by address)
    → AgentEndpoint::routeSessionMessage → SessionRuntime::handleUserInput
    → SessionRuntime::run() → BaseAgent.runTurnAsync(…, io = the session runtime itself, which implements SessionIO)
        → GraphEngine (ReAct Loop)
            → ModelCallWrapNode → OpenAI/Anthropic Provider → LLM API
            → ToolcallWrapNode → Tools (filesystem/command/web/...)
        → Delta Event Stream
    → SessionIO::publish() → SessionRuntime::publishFromSession()
        (new deltas are recorded to the replay buffer, then HostEndpoint::publishSession sends them
         only to connections focusing this session)
    → ChannelAgentIOTransport::send() (server side)
    → ChannelAgentIOTransport::recv() (client side)
    → TUIClientAgentIO / StdIOClientAgentIO.onPeerMessage() → onDelta() (protected passive callback)
    → UI Rendering
```

#### Remote Mode (WebSocket)

```
User Input → TUIClientAgentIO / StdIOClientAgentIO
    → ClientAgentIOBase.sendUserInput()
    → WsAgentIOTransport::send() (client, JSON serialization)
    → WebSocket Network Transmission
    → control plane /agent WS route → auth → serveTransport (connection goes to the host endpoint)
    → HostEndpoint::serveTransport (WsAgentIOTransport, JSON deserialization)
    → onConnectionMessage → AgentEndpoint → SessionRuntime (same as local mode)
    → HostEndpoint::publishSession (new deltas recorded to replay buffer and forwarded)
    → WsAgentIOTransport::send() (server, JSON serialization)
    → WebSocket Network Transmission
    → WsAgentIOTransport::recv() (client, JSON deserialization)
    → TUIClientAgentIO / StdIOClientAgentIO.onPeerMessage() → onDelta() (protected passive callback)
    → UI Rendering
```

> The topology in both modes is identical (client endpoint + `HostEndpoint`/`AgentEndpoint`/`SessionRuntime` + transport), differing only in transport implementation. **Mandatory Transport Policy**: All communication between endpoints must pass through a transport; direct connection without transport does not exist, except in headless `runTurnAsync(io=nullptr)` execution (where no IO means no live delta output; view history is still written to the session). `HostEndpoint` can also run with no client connection at all (when the local runtime has no client endpoint it delivers through `submitLocalMessage`): there is no event output, input enters through the session runtime's `submitTurnInput` / local delivery, and a client disconnect does not stop the session by default (opt-in switch: `EndpointConfig::stopWhenAllClientsDisconnected`).

### Core Design Patterns

#### 1. Graph Engine + ReAct Loop

BaseAgent's core execution pipeline is built on the NeoGraph engine, implementing a ReAct (Reasoning + Acting) loop:

```
__start__ → agent_start → llm → [conditional: has_tool_calls?]
                                  ├─ yes → tools → llm (loop)
                                  └─ no  → agent_end → __end__
```

- **agent_start**: Initializes session state, injects system prompt, flushes ephemeral scratchpads.
- **llm (ModelCallWrapNode)**: Dispatches LLM API calls with dynamic model switching, message repair, and retries.
- **tools (ToolcallWrapNode)**: Dispatches tool executions, automatically compressing verbose outputs.
- **agent_end**: Cleans up ephemeral state and persists finalized outputs.
- **Node events**: Each node execution emits `NodeStart`/`NodeEnd` events carrying node names.

#### 2. Stacked Middleware (WrapHandleBaseNode)

Middlewares execute in an interceptor stack similar to HTTP middleware:

```
start1 → start2 → start3
            ↓         ↓
          error     baseRun
            ↓         ↓
end1  ←   end2  ←   end3
```

- Each middleware implements `onHandleStart` / `onHandleEnd` hooks (mountable to `agent_start`, `modelcall`, or `toolcall`).
- On exceptions during `start`, `baseRun` is bypassed, jumping directly to unwind corresponding `end` handlers.
- Explicitly rethrows `neograph::graph::CancelledException` and `NodeInterrupt`.
- Middlewares maintain isolated `State` per session (`sessionId`).
- Actual registration order (push order into `handles`; BaseAgent pushes SubagentManager/Summarization/Permission first, CodeAgent then pushes Skill/MemoryFile/LogPrint): SubagentManager → Summarization → Permission → Skill → MemoryFile → LogPrint. Planning (`agentxx_planning` plugin, injected via the prompt table `appendSystemPrompts[plugin.planning]`) and worktree (static system-prompt append at CodeAgent init + `agentxx_git_worktree` tool) are plugin/tool forms, no longer standalone middlewares (historical `PlanningMiddleware` / `WorktreeMiddleware` have been removed).

#### Cancellation Design (CancelToken Dual Channels)

Cancellation relies on `neograph::graph::CancelToken` (created per turn, stored in `Session`) with two propagation channels:

1. **Polling Checks (Primary Path)**: Explicit calls to `throw_if_cancelled()` / `is_cancelled()` at logical boundaries provide deterministic cancellation points and expected exception paths:
   - Between graph super-steps (engine).
   - Before toolcall dispatch and before/after each tool execution (`ToolcallWrapNode`).
   - Before LLM invocations and after retry delays (`ModelCallWrapNode`).
2. **asio Signal Interruption (For safely abortable long-running IO)**: `CancelToken::cancel()` emits a `cancellation_signal` via the bound executor, interrupting in-flight LLM HTTP streams, socket IO, and timers. This manifests at `co_await` points as `system_error(operation_aborted)`. This is the only context where `operation_aborted` is expected.

Boundary conversion rules (`exception.h` `isCancelAbort` / `wrap_handle.h`):

- `operation_aborted` + token is cancelled ⇒ converted to `neograph::graph::CancelledException` propagating upward (cancellation semantics); `catchError/catchErrorAsync` with `cancelToken` enables this conversion.
- `operation_aborted` + token not cancelled/missing ⇒ treated as timeout error ("timeout: ...").
- All catch-all / `catch(std::exception&)` blocks must rethrow `neograph::graph::CancelledException` and `NodeInterrupt`, never swallowing cancellation signals (`EventStream::publish`, `WrapHandleBaseNode`, `catchError`, etc.).
- Tools implement `ContextualAsyncTool` to receive `ToolExecutionContext{cancel_token}`, allowing them to poll cancellation or propagate it to underlying transports. On cancellation, completed tool results are preserved in `graphData` (`interruptToolcallCache`) before rethrowing.
- Thread-pool offloading (`offloadCancellableAsync`): Worker threads execute synchronously without suspending, immune to asio signals. Overloads accepting `CancelToken` spawn a watcher coroutine polling the token, asserting `cancelFlag` upon cancellation to notify worker threads to exit (integrated in `filesystem_list`/`glob`/`grep`).

Critical cleanup/persistence phases must explicitly guard against cancellations using `asio::this_coro::reset_cancellation_state` or `catch(neograph::graph::CancelledException) -> finalize -> rethrow`.

#### 3. AgentIOBase / ClientAgentIOBase Endpoint Model + Transport Layer

Both endpoints communicate via `AgentIOTransportBase`: the server endpoint is `HostEndpoint` (inherits `AgentIOBase`), a client endpoint is a subclass of `ClientAgentIOBase` (`TUIClientAgentIO` / `StdIOClientAgentIO` / `EmbeddedClientAgentIO`). `AgentIOBase` only covers the connection handling between one endpoint and its peer (receive loop and per-connection send); connection state belongs to the subclass: a client endpoint talks to a single peer, the server endpoint keeps its connection table in `HostEndpoint`. Communication between endpoints is symmetrical: **Outbound via `sendToPeer()` (sole outbound entry), Inbound via `runTransportLoop()` → `onPeerMessage()` dispatching to protected passive callbacks**.
Interface methods categorized by role: [Bidirectional] / [Client] / [Server]:

```
AgentIOBase (connection handling: receive loop and per-connection send)
    ├── nextReqId() [Bidirectional]    → Allocates a request seq (requests carry requestId and get one reply)
    ├── sendOnConnection() [Bidirectional] → Sends a WireMessage over one connection (static; checks empty,
    │                                       alive and send status)
    ├── serveConnection() [Bidirectional] → Receive loop: reads messages and hands them to
    │                                       onConnectionMessage, calls onConnectionClosed when done
    │                                       (awaited by subclasses)
    └── (protected)
        ├── onConnectionMessage() [Bidirectional] → One message received (subclasses dispatch per connection)
        └── onConnectionClosed() [Bidirectional]  → Connection ended (subclasses clean up its state)

ClientAgentIOBase : AgentIOBase (client endpoints: TUIClientAgentIO / StdIOClientAgentIO / EmbeddedClientAgentIO)
    ├── sendToPeer() [Client]          → Sends WireMessage to peer (virtual, sole outbound port;
    │                                     requires configured transport, otherwise logs error and drops)
    ├── setTransport() / transport() / setEventSink() [Client] → transport and event sink injection
    ├── runTransportLoop() [Client]    → Receive loop: reads via serveConnection and hands to onPeerMessage
    ├── requestCancel() [Client]       → Requests cancellation (returns requestId)
    ├── requestSessionFocus() / requestSessionUnfocus() [Client] → Focus / unfocus a session
    │                                     (the focus parameters are remembered per session for refocus after reconnect)
    ├── requestSelectModel() [Client]  → Switches the session model
    ├── requestAppendComponentInfo() [Client] → Queries startup info (Plugin/MCP/Skill/Memory)
    ├── requestViewMessagesPage() / requestSessionListPage() / requestRenameSession() [Client]
    ├── requestPluginDataUp() [Client] → Plugin data uplink
    ├── sendUserInput() [Client]       → Sends user input
    ├── setAgentId() / agentId() [Client] → Default root id (the primary root from hello_ack)
    ├── onServerReady() / onRuntimeStopping() / onServerProgress() [Client] → Runtime shell notifications
    └── (protected)
        ├── onPeerMessage() [Client]   → Inbound dispatch (routes to the callbacks below; overrideable)
        ├── onDelta() / onSync() [Client] → Incremental event / full sync (dispatched only by onPeerMessage)
        ├── onTurnResult() / onContextStats() [Client] → Turn completion / context token stats update
        ├── handleHelloAck() [Client]  → Records the first ack; on a later ack (transport reconnect) it
        │                                  refocuses every remembered session with the last received seqs
        ├── handlePendingInterrupts() [Client] → Compares the new pending interrupt list with the previous
        │                                  one and calls the two callbacks below
        └── onInterruptAppeared() / onInterruptDisappeared() [Client] → One interrupt appeared / disappeared
                                           (subclasses decide how to ask the user: dialog, CLI Q&A, plugin event)

SessionRuntime implements SessionIO (session runtime and the output port handed to BaseAgent)
    ├── SessionIO::publish() → SessionRuntime::publishFromSession():
    │      newly produced deltas (monotonic seq guard) are written to the replay buffer first, then
    │      HostEndpoint::publishSession sends them only to connections focusing this session;
    │      replayed deltas (seq <= buffer tail) are not buffered again; the buffer is trimmed by
    │      count (deltaBufferCap=4096), dropping the oldest -> clients fall back to a full sync
    ├── SessionIO::requestInterrupt() → registers in the host pending interrupt table (writes the Tip in the
    │                        source session, pushes the full list to every connection and waits
    │                        for a WireInterruptResponse; timeout or session end settles it as
    │                        invalid/canceled)
    ├── SessionIO::interruptTimeout() / onViewMessagesReplaced() / hasConfirmedValues()
    ├── SessionIO::registerSessionBus() / unregisterSessionBus() → bind / unbind the session EventBus
    ├── SessionRuntime::run() → driver loop: take input → execute turn → push results
    ├── SessionRuntime::stop() → stops the driver loop (closes the input channel / cancels the turn / fails pending)
    └── SessionRuntime::handleGetViewMessages() → history page request: slices [before-count, before)
           by absolute index (via Session::collectViewRange: reads the store page when the memory
           window lacks it), replying reply.data = {startIndex, totalCount, messages[]} (append-only
           indices are immutable and race-free; incomplete page / session mismatch returns an empty
           page, count=0 uses the default page size 100)

HostEndpoint / AgentEndpoint (server connections and routing; one endpoint per AgentHost)
    ├── connections_ (ConnectionTable) → one record per connection: role (Ui / Control), capabilities,
    │                    handshaken, timeout/buffer overrides, host tool names, focus set
    │                    (SessionKey{agentId, sessionId} → FocusState{historyTail}) and process broadcast
    │                    subscriptions (tokens / pending); dropping the record on disconnect clears all of it
    ├── fanout_ (SessionEventFanout) → outbound dispatch (publishSession / publishAll / replyOk / replyFail)
    │                    and session event observers
    ├── agents_ → agentId → AgentEndpoint
    │      ├── sessions_ (AgentSessionDirectory) → sessionId → SessionRuntime (+ retired list)
    │      ├── modelPermissions_ (AgentModelPermissions) → model list/add/remove, permission state and events
    │      ├── hostTools_ (AgentHostToolBridge) → host tool calls / replies / registry sync
    │      └── routeSessionMessage() → finds/creates SessionRuntime by sessionId and forwards;
    │             handleListSessions / RenameSession / ModelAdd / ModelRemove / PermissionSet /
    │             HostToolRegister / HostToolUnregister / GetAppendComponentInfo / PluginDataUp
    ├── onConnectionMessage(): hello / broadcast_watch / reply are handled at host level;
    │      agent-level messages look up AgentEndpoint by agentId; session-level messages go
    │      to SessionRuntime by (agentId, sessionId)
    ├── outbound: publishSession (only connections focusing the session) / publishAgent / publishHost
    ├── replyOk / replyFail → uniform WireReply (matched by requestId, only to the requesting connection)
    └── root mount/unmount → updates agents_, broadcasts agent_list, clears all focus entries and host tools of the root

AgentIOTransportBase (Transport Layer Abstraction)
    ├── connect(hello)     → Establishes transport connection and sends initial handshake
    ├── recv()             → Receives WireMessage (coroutine blocking)
    ├── send(msg)          → Sends WireMessage
    ├── close()            → Shuts down transport
    ├── alive()            → Checks transport vitality
    └── lastDeltaSeq() / lastViewSeq() → seqs already received; used by the client endpoint to
                                           refocus after a reconnect (session_focus.lastSeq / afterViewSeq)
```

Event Emission Flow: `BaseAgent` invokes its turn output port (`SessionIO`, implemented by `SessionRuntime`) in-process — incremental events push via `io->publish(delta)` (the session runtime buffers them and the host endpoint forwards them to the connections focusing the session), context stats push via `io->publish(context_stats)`; `BaseAgent` remains agnostic of transport specifics. Headless `runTurnAsync(io=nullptr)` produces no live deltas; view history and turn statistics are still written to the session. Internal paths (`runInternalAsync`) and subagents also have no IO endpoint and go through the same unified turn core.

##### EventBridge: GraphEvent → Incremental Delta + EventBus Adapter

`EventBridge` serves as the sole event translator between BaseAgent and the NeoGraph engine:

```
NeoGraph GraphEngine (run_stream_async)
    └── GraphStreamCallback (invoked per event)
          └── EventBridge::operator()(GraphEvent)
                ├── 1. Forwards original callback origCb (if present)
                ├── 2. Dispatches by event type:
                │     ├── LLM_TOKEN     → publishModelToken (bus event, zero-cost if no subscribers)
                │     │                   + emitDelta(TextToken/ThinkToken, with intra-node timing)
                │     ├── CHANNEL_WRITE → handleChannelWrite:
                │     │                   - "message_tip" channel → the server writes a Role::Tip
                │     │                       row + insert_message (headless skips the delta
                │     │                       but still writes the view row)
                │     │                   - "messages" channel:
                │     │                     assistant → reconcileSegment: create a row
                │     │                       when the step has no segment yet, replace
                │     │                       the single segment by id (no delta when the
                │     │                       text matches), else merge metadata only;
                │     │                       each tool_call becomes an insert_message
                │     │                       (a tool row is an ordinary history row)
                │     │                     tool → write back to that row by tool_call_id and
                │     │                       send a whole update_message (status and
                │     │                       duration live on the row)
                │     │                   - Pushes WireContextStats when LLM output is present
                │     ├── NODE_START/END → Node timing + Delta::NodeStart/NodeEnd
                │     └── ERROR          → publishError (bus event; reported via WireTurnResult)
                └── emitDelta: Allocates monotonic seq per session (via Session::nextDeltaSeq,
                       shared by EventBridge and SessionRuntime), pushing via io->publish
```

- Stateful: Tracks active chunk types (content/thinking transitions) and node start timestamps.
- Lifetime: `makeCallback()` captures `shared_from_this()`; `AgentContext` holds a `weak_ptr`, locking prior to bus publishing.
- New GraphEvent types can be supported purely by extending `EventBridge` without modifying `BaseAgent`.
- State is split into three small objects: step row table (`StepRowTable` / `ToolRowMap`, `stream/event_bridge_rows.h`), TPS statistics (`EventBridgeTps`, `stream/event_bridge_tps.h`) and the bus publisher (`EventBridgePublisher`, `stream/event_bridge_publisher.h`); `EventBridge` only dispatches events and sends deltas.
- Message-level deltas (`InsertMessage` / `UpdateMessage`) are not sent from here directly: once a view history write takes effect, `ViewHistory` emits the delta through the delta callback of `Session` (with a session store, only after the store write succeeds); writes the client should see at once call `flushViewMessages()` right after writing. Transient deltas such as streaming tokens and node start/end are still sent immediately by `EventBridge::emitDelta`.

**TPS (Token/s) Generation Rate Tracking** (`EventBridge` owns an `EventBridgeTps`; dual-level statistics):
- Stream Level (Windowed Pushing): Timed from the start of each ModelCall stream (first token after node start), pushing the average rate of the **most recent window** every `tpsPushIntervalSec_` (default 1s) (tokens in window / window duration, reflecting real-time speed rather than cumulative average).
- The current rate lives in `ContextStats::tps` (the single source for the UI): a window without new tokens keeps the previous value, and it is cleared only when the stream ends (node end / error / next turn). Every other stats push (per-second background-task refresh, tool results, compression, rename) carries that value, so the status bar speed does not blink during a model call.
- Turn Level (TurnEnd Reporting): Cumulative estimated tokens across all ModelCalls in a turn divided by cumulative streaming duration, embedded in the TurnEnd Delta and written into the structured fields of the turn summary tip (`TipData::turnStats`). The same data also carries the turn's token usage (total / cached / input / output, accumulated in `ContextStats::turnUsage` and reset at each turn start) and context compaction count (`ContextStats::turnCompactionCount`); the tip's `text` keeps the single-line summary (`model · tps · duration · time`) as a fallback for peers that do not know the structured fields.
- Token estimation uses `countTokensForUtf8Str` (matching `SummarizationMiddleware`: ASCII ≈ 4 chars/token, non-ASCII ≈ 1.1 chars/token; internal fallback if summarization is absent).

#### 4. EventBus Strongly-Typed Events

```cpp
// Unidirectional event stream
auto& stream = bus.get<EventModelToken>("agent.model.token");
stream.subscribe([](const EventModelToken& e) -> asio::awaitable<void> {
    // Process token
});
co_await stream.publish(EventModelToken{.token = "hello"});

// Request-Response stream (HITL)
auto& rr = bus.getRR<RequestPermission, RespPermission>("service.permission");
rr.serve([](const RequestPermission& req, size_t corrId) -> asio::awaitable<RespPermission> {
    co_return RespPermission{.decision = RespPermission::Decision::Allow};
});
auto resp = co_await rr.request(RequestPermission{.category = "filesystem_write"});
```

Topic Naming Convention: `<scope>.<subject>[.<detail>]`

| Topic | Event Type | Direction | Description |
|---|---|---|---|
| `agent.turn.start` | EventAgentTurnStart | Unidirectional | Conversational turn begins |
| `agent.turn.end` | EventAgentTurnEnd | Unidirectional | Conversational turn ends |
| `agent.model.start` | EventModelCallStart | Unidirectional | Model invocation begins |
| `agent.model.token` | EventModelToken | Unidirectional | Model output token |
| `agent.model.end` | EventModelCallEnd | Unidirectional | Model invocation ends |
| `agent.tool.start` | EventToolCallStart | Unidirectional | Tool invocation begins |
| `agent.tool.end` | EventToolCallEnd | Unidirectional | Tool invocation ends |
| `subagent.progress` | EventSubagentProgress | Unidirectional | Subagent progress update |
| `io.display` | EventDisplay | Unidirectional | Generic display output |
| `io.user_input` | EventUserInput | Unidirectional | User input |
| `io.cancel` | EventCancel | Unidirectional | Cancellation signal |
| `agent.error` | EventError | Unidirectional | Error notification |
| `service.interrupt` | RequestInterrupt / RespInterrupt | Req/Resp | HITL Interrupt |
| `service.permission` | RequestPermission / RespPermission | Req/Resp | Permission check |
| `service.subagent` | RequestSubagentBatch / RespSubagentBatch | Req/Resp | Subagent delegation (batch semantics; single task = 1 item) |
| `service.crossagent` | RequestCrossAgent / RespCrossAgent | Req/Resp | Cross-agent query |

Host Bus (`HostBus`, owned by `AgentHost` for inter-agent routing):

| Topic | Type | Direction | Description |
|---|---|---|---|
| `agent.spawn` | RequestHostSpawn / RespHostSpawn | Req/Resp | Spawns subagents (nesting depth is not limited) |
| `agent.message` | RequestHostMessage / RespHostMessage | Req/Resp | Inter-agent messaging (mailbox / A2A bridge) |
| `agent.progress` | EventHostProgress | Unidirectional | Progress events from any agent (published by spawned subagents and by agent sessions) |
| `agent.done` | EventHostDone | Unidirectional | Agent completion (the host reclaims the AgentNode for spawned subagents; an agent session publishes it when its driver loop exits) |

#### 5. Session Isolation & Lock-Free Design

```
AgentHost (Process-Level Host)
    ├── ioCtx                (Shared io_context, single-threaded interleaved multi-agent coroutines)
    ├── blockingPool         (Shared thread pool for blocking operations, avoiding per-agent redundancy)
    ├── hostBus              (Host bus: agent.spawn / message / progress / done)
    └── AgentRegistry        (AgentNode registry: root agent and subagents are equal peers)
         ├── "root" → AgentNode (Root agent, dedicated BaseAgent)
         └── "agent_N" → AgentNode (Subagent, dedicated BaseAgent)

AgentContext
    ├── agentConfig          (Global shared configuration)
    ├── middlewareHandleContext (Middleware handles)
    ├── bus                  (Global event bus)
    ├── modelRegistry        (Model registry)
    ├── host                 (Host reference injected during attachRoot or spawning)
    └── sessions (SessionsManager)
         ├── "session_1" → Session (aggregation facade)
         │     ├── io                    (SessionIO)
         │     ├── bus                   (Session-level event bus)
         │     ├── contextStats          (std::atomic fields, cross-thread safe)
         │     ├── activity              (Activity)
         │     ├── viewHistory()         (ViewHistory: tail window / eviction / persist queue / live slot)
         │     ├── llmContext()          (LlmContext: context messages + message ids + JSON cache + throttled save)
         │     └── meta()                (SessionMeta: deltaSeq / cancelToken / modelName / language / worktree)
         └── "session_2" → Session
               └── ...

Thread-Safety Policy:
  - IO Thread: Reads and writes the three Session parts ViewHistory / LlmContext / SessionMeta (assertIoThread enforced).
  - Client / UI: Never reads internal memory directly, receiving wire copies (Sync / Delta).
  - Cancellation & Model Switching: Dispatched via Wire messages to the agent thread.
  - SessionsManager: Accessed strictly on the agent io_context thread, requiring no locks.
  - contextStats: std::atomic fields, safe for cross-thread reads (written by Summarization, pushed by IO).
  - AsyncMutex: Coroutine-aware mutex protecting critical sections across co_await suspensions.
```

### Connection & Reconnection Mechanism

#### WsAgentIOTransport Internal Architecture (Client Mode)

```
Client (WsAgentIOTransport)
  ├── establishConnection(): wsConnect + backoff retry (reconnectBackoff, cancellable)
  ├── writeLoop():    writeQueue (concurrent_channel, cap=4096) → ws send
  ├── readLoop():     ws recv → deserialization → recvQueue (concurrent_channel, cap=256)
  │                     → consumed by recv(); on disconnect, enters auto-reconnect loop:
  │                       reconnect → rebuild writeQueue → resend hello (auth, version and
  │                       capabilities only; the session address and sync parameters live
  │                       in session_focus, resent by the client endpoint after hello_ack)
  ├── heartbeatLoop(): sends Ping every heartbeatInterval
  └── Delta deduplication: updates lastDeltaSeq_ on receipt, dropping replayed
      deltas where seq <= last to prevent duplicate UI rendering;
      on sync it OVERWRITES the recorded seq with sync.deltaSeq (the snapshot
      already contains all deltas with seq <= deltaSeq): after a server restart /
      session rebuild the seq restarts at 0, and keeping an old seq (e.g. 100)
      would treat every new delta as a duplicate and drop it — reconnecting works
      and the snapshot arrives, yet the screen never refreshes again
```

- Write and read queues use bounded `concurrent_channel` buffers: `send` returns `TransportSendStatus` (`Sent` / `QueueFull` / `Closed`), counts and rate-limits a warning when full or closed, and reports the failure to callers (`ClientAgentIOBase::sendToPeer` and endpoint publish helpers return false). Closing channels causes pending `async_receive` calls to throw exceptions, terminating loops cleanly.
- `hello_ack` is consumed during the `connect()` handshake and does not enter the `runTransportLoop` message stream; the `hello_ack` that arrives after an internal auto-reconnect does enter the stream, and the client endpoint refocuses the session from it.
- Server mode (WsClient injected by the control plane `/agent` WS route): does not send `hello` or initiate reconnects; the handshake is completed by the host endpoint (`HostEndpoint::serveTransport` reads `hello`).

Handshake and addressing: `hello` / `hello_ack` are connection level (no address); the session address `(agentId, sessionId)` is carried by `session_focus` and the session-level messages. Typical order on one connection:

```
Client                              Server (HostEndpoint / AgentEndpoint / SessionRuntime)
  │                                    │
  │──── hello {token, protocolVersion, capabilities} ────────→│ Verifies token / version
  │←── hello_ack {ok, protocolVersion, capabilities, deviceId, plugins, agents[]} ──│
  │                                    │
  │──── session_focus {agentId, sessionId, historyTail, lastSeq, afterViewSeq, language, requestId=1} →│
  │←── reply {requestId=1, ok, data:{workDir, title}} ──│
  │←── sync {fromIndex, totalMessages, deltaSeq, …} ─│ full / tail-window sync
  │←── model_list / model_info / permission_state / context_stats / async_works / queue_update …
  │                                    │
  │──── user_input {agentId, sessionId, text, requestId=2} ──→│ SessionRuntime::handleUserInput
  │←── reply {requestId=2, ok, data:{status:"started", delivery}} ──│ acceptance (not turn completion)
  │                                    │ runTurnAsync()
  │←── delta (stream_begin, seq=1) ────│ segment start (role + thinking metadata + id)
  │←── delta (text_token, seq=2) ──────│
  │←── delta (text_token, seq=3) ──────│
  │←── delta (insert_message, seq=4) ─│ segment finalized into a row (same id)
  │←── delta (insert_message, seq=5) ─│ tool row (not finished yet)
  │←── delta (update_message, seq=6) ─│ tool result written back (whole row)
  │←── context_stats ─────────────────│ token usage push (incl. windowed average tps while streaming)
  │←── turn_result ───────────────────│ turn finished
  │                                    │
  │  [Connection Severed]              │ Connection removed from the table (focus set / broadcast
  │                                    │ subscriptions / host tools cleaned with it); a grace timer
  │                                    │ starts when every UI connection is gone and
  │                                    │ stopWhenAllClientsDisconnected is on
  │                                    │
  │──── hello ────────────────────────→│ Re-handshake (new connection, no focus yet)
  │←── hello_ack ──────────────────────│
  │──── session_focus {…, lastSeq=3, afterViewSeq, historyTail} ──→│ Refocus
  │←── reply + sync / delta replay ────│ lastSeq inside the buffer: replay deltas with seq > lastSeq;
  │                                    │ afterViewSeq backfills view history incrementally;
  │                                    │ discontinuous seq / buffer missed / server restart (seq from 0)
  │                                    │ falls back to a full sync; client resets its dedup seq
  │                                    │ from sync.deltaSeq
  │                                    │
  │──── cancel {…, requestId} ────────────→│ Cancels the active turn → reply
  │──── select_model {model, requestId} ──→│ Switches session model → reply (data:{model}) + model_info push
  │                                    │
  │←── model_list {models[], capabilities[]} ─│ Per root (re-pushed on select/add/remove; sent when the root is first focused)
  │←── model_info {currentModel} ──────│ Per session (when the current model changes)
  │←── permission_state {agentId, accessPolicy} ─│ Per root (broadcast on change; sent when the root is first focused)
  │──── permission_set {agentId, sessionId?, accessPolicy, requestId} →│ Sets the root default or a session override, broadcasts the new state → reply (data:{accessPolicy})
  │                                    │
  │──── get_append_component_info {agentId, requestId} →│ Queries Plugin/MCP/Skill/Memory component info
  │←── reply {data:{notifications[]}} ─│
  │                                    │
  │──── get_context {agentId, sessionId, tail?, requestId} →│ Queries the active session context
  │←── reply {data:{messages[]}} ──────│
  │                                    │
  │ (Optional) Log Forwarding          │
  │←── log (level, message) ──────────│ Real-time server log streaming
  │                                    │
  │ No upstream permission-rule        │
  │ messages: "remember this choice"   │
  │ rides on the interrupt result      │
  │ values.remember (answered via      │
  │ interrupt_response); the server    │
  │ permission handler registers it    │
  │                                    │
  │ (Optional) Session Modal (TUI F3)  │
  │──── list_sessions {beforeMs, beforeId, limit, keyword, requestId} →│ Lists persisted sessions (blocking I/O offloaded to the thread pool)
  │←── reply {data:{sessions[], totalCount, hasMore, totalBytes}} ─│
  │──── session_unfocus{old} + session_focus{new, historyTail, language} →│ Changes the focused session (no reconnect)
  │←── reply {data:{workDir, title}} + sync / model_info / context_stats … │
  │                                    │
  │ (Optional) History Pagination (TUI scrolled to the top of the window)
  │──── get_view_messages {beforeIndex, count, requestId} →│ slices [max(0,before-count), before)
  │←── reply {data:{startIndex, totalCount, messages[]}} ─│ client prepends + scroll anchoring, viewport stays stable
  │                                    │
  │ (Optional) Cross-Device Attachment Picking
  │            (only when client and server run on different devices: the file picker
  │             then shows a "server" tab in addition to the local one)
  │──── list_dir {path, allowedExtensions, requestId} →│ Server scans the directory on its thread pool (UTF-8 paths);
  │←── reply {data:{currentDir, parentDir, entries[]}} ─│ returns directories and media files, each entry flagged `supported`.
  │                                    │ Picking a server-side file sends only pathOrUrl (no base64);
  │                                    │ the server reads and encodes it itself
  │                                    │
  │ (Optional) Interrupt Expiration    │
  │←── interrupt_expired {agentId, sessionId, id} ─│ On timeout, grace expiry (when the switch is on),
  │                                    │ or session cancel, the client closes the form channel and
  │                                    │ stops waiting; the row state comes from the server's
  │                                    │ update_message (Expired + collapsed)
  │                                    │ and ends the waiting state
```

### Memory Usage and Allocator Tuning

- **Optional mimalloc allocator** (`AGENTXX_ENABLE_MIMALLOC` in `agent/CMakeLists.txt`, **OFF by
default**; `AGENTXX_MIMALLOC_LINK=STATIC|SHARED`, STATIC by default):
  - Why it is off by default: it keeps freed memory in its own page queue (lazy return). With long
    contexts that serialize and render the whole context every turn, resident memory is 2-4 times that
    of the system allocator (commit 5-6 times; measured on Windows release, see
    [benchmark/2026-09-26_88fee6e0-linux-windows.md](../../zh-cn/design/benchmark/2026-09-26_88fee6e0-linux-windows.md) section 10
    and [benchmark/2026-09-28_c957b504-windows.md](../../zh-cn/design/benchmark/2026-09-28_c957b504-windows.md) section 12). Five TUI long-session sizes
    (20M-2G accumulated content) show the same direction: default settings cost +22-31 MB RSS,
    x4.4-6.2 commit and +31-33 MB peak; runtime tuning (`MIMALLOC_PURGE_DELAY=0` plus
    `MIMALLOC_PAGE_COMMIT_ON_DEMAND=1`) brings the 2 GB case down to +1.5 MB, but the peak is still
    +11-13 MB (section 20.9 of [benchmark/2026-11-28_tui-longctx-gb.md](../../zh-cn/design/benchmark/2026-11-28_tui-longctx-gb.md)).
  - It only applies to **final programs** (`agentxx` / `agentxx_test` / `agentxx_benchmark`). The
    wiring lives in `agent/cmake/agentxx_mimalloc.cmake` (the allocator is the third-party
    [mimalloc](https://github.com/microsoft/mimalloc), sources in `agent/third_party/mimalloc`).
    Static linking merges the allocator into the program (its `malloc/free` definitions end up in the
    dynamic symbol table, so `libstdc++` and dlopen'ed plugins in the same process use mimalloc too,
    with one allocator and no cross-module free mismatch). Dynamic linking loads
    `libmimalloc.so` / `mimalloc.dll` before libc.
  - Not affected: `libagentxx.so` (FFI/embedding) and plugin dynamic libraries under
    `exec/plugins/*.so` do not link the allocator themselves and follow the host process. Plugins
    compiled into libagentxx use mimalloc with the final program.
  - Key trade-off: **transparent huge pages are disabled** (`-DMI_ALLOW_THP=OFF`; upstream defaults to
    FULL on Linux). With THP, mimalloc reserves memory in 2 MB units and pages are not split after
    small objects are freed; the same scenario measured ~19.6 MB RSS versus ~37.4 MB. When THP is
    worth the TLB gain, enable it at runtime with `MIMALLOC_ALLOW_THP=1`.
  - Mutually exclusive with sanitizers: ASan needs to own `malloc`. When
    `AGENTXX_ENABLE_SANITIZER` is on (default in non-Release builds), the top level turns mimalloc
    off automatically (enabling both crashes at startup). Use `-DAGENTXX_ENABLE_SANITIZER=OFF` to
    verify mimalloc in Debug.
  - With the dynamic CRT (`/MD`) on Windows/MSVC the **static override does not take effect** (upstream
    checks `_DLL` to avoid mixing with the CRT allocator). Use
    `-DAGENTXX_MIMALLOC_LINK=SHARED` to really take over (deploy `mimalloc.dll` and
    `mimalloc-redirect.dll` with the program).
  - **Not available on macOS/iOS; the top level turns it off automatically** (`XX_IS_MACOS_D` /
    `XX_IS_IOS_D` force `AGENTXX_ENABLE_MIMALLOC=OFF`). Mach-O uses two-level namespaces: `libc++` and
    system frameworks bind `malloc/free` references to libSystem at link time, so a static override in
    the main executable only affects itself (and `_malloc` is not exported); freeing across modules
    crashes in `mi_free` (measured: Release `agentxx` crashes at startup). ELF is different: GNU ld
    puts the `malloc` referenced by shared libraries into `.dynsym`, so symbol interposition makes the
    whole process use mimalloc. Forcing it on macOS requires `DYLD_INSERT_LIBRARIES` and a non
    self-contained distribution.
  - Measured (Release, same machine and scenario, against a tuned glibc): slightly higher resident
    memory (200K context server +5.5-6.6 MB, startup +0.4 MB) and clearly lower CPU (real server,
    705 turns: user 2280→1670 ms, sys 1120→370 ms, wall 3611→2700 ms). See "mimalloc measurements" in
    [benchmark/2026-09-26_88fee6e0-linux-windows.md](../../zh-cn/design/benchmark/2026-09-26_88fee6e0-linux-windows.md) (section 9 Linux, section 10 Windows long context,
    the latter being the reason for turning it off by default).
  - To confirm it really took over, the startup log prints `[Allocator] mimalloc <major.minor.patch>`
    (only when enabled, see `agent/client/main.cpp`); at runtime `MIMALLOC_SHOW_STATS=1` shows the
    allocator's own page/arena statistics. No test module covers "linked but not active" yet.
- **Process-wide allocator parameters** (`agentxx/util/allocator_tuning.h`, called from the `BaseAgent`
  constructor):
  - glibc: `M_ARENA_MAX=1`, one arena only. By default glibc creates one arena per contending thread
    and reserves 64 MB of address space each, which pushed process VmSize to 400 MB - 1.3 GB in
    measurements; with a single arena it drops to ~135 MB, and private dirty pages stay in the main
    heap where they are easier to return.
  - Windows: the CRT heap (NT heap / segment heap) has no arena parameter, so the call is a **no-op**;
    free pages are returned with `_heapmin`.
  - A user-provided `MALLOC_ARENA_MAX` is never overridden.
  - At the end of a turn (`BaseAgent::runTurnAsync`) `releaseFreeHeapPages()` is called (glibc
    `malloc_trim(0)` / Windows `_heapmin`), returning pages left in the heap after large temporary
    buffers (LLM request/response bodies, tool output) were freed.
  - Neither has any effect when mimalloc is the allocator (it does not use the glibc heap and returns
    free pages on its own purge delay, 1 s by default, adjustable with `MIMALLOC_PURGE_DELAY`). They
    stay so that glibc/CRT still has the same tuning when mimalloc is off.
  - `M_MMAP_THRESHOLD` / `M_TRIM_THRESHOLD` are not pinned: benchmarks showed that fixing them
    increases mmap/munmap system calls noticeably (server sys time +60%, scenario duration +15%),
    while the memory gain mostly overlaps with returning pages at the end of a turn.
- **The session persistence queue holds no message copies**: see "persistence throttling"
  (`PendingViewOp.index`) above.
- **Replay buffer limit on the server**: trimmed by count only (`deltaBufferCap` = 4096), dropping the
  oldest on overflow (a byte limit is not implemented, see [roadmap.md](../../zh-cn/design/roadmap.md)).
- Before/after benchmark data (RSS/VmSize/size) is in
  [benchmark/2026-09_memory-volume.md](../../zh-cn/design/benchmark/2026-09_memory-volume.md) section 8.

---

## Code Structure

```
agent/
├── lib/                          # libagentxx core library
│   ├── include/agentxx/
│   │   ├── agentxx.h             # Umbrella library header
│   │   ├── ffi_api.h             # FFI pure C ABI export contract (sole cross-language stable interface; see ffi.md)
│   │   ├── version.h             # Version constant (agentxx::kVersion; used by --version and the TUI update check)
│   │   ├── base/                 # Shared base types (only depend on utilxx_base, not on agent)
│   │   │   ├── input_types.h     # InputDelivery / kInputSourceEventPrefix (input delivery vocabulary)
│   │   │   ├── data_paths.h      # dataDir / sqlite / sessions path resolution
│   │   │   ├── runtime_flags.h   # devMode (process-wide switch read by both feature points and config; keeps feature from depending on agent)
│   │   │   ├── media_attachment.h # Media attachment data structures
│   │   │   ├── subagent_inherit.h # SubagentInherit (subagent inheritance switches)
│   │   │   └── subagent_task.h    # SubagentTask (subagent task params shared by delegation requests and background tasks)
│   │   ├── agent/                # Agent Core
│   │   │   ├── base_agent.h      # BaseAgent base class (core infrastructure + ReAct loop + session execution)
│   │   │   ├── code_agent.h      # CodeAgent (inherits BaseAgent, programming tools/middlewares)
│   │   │   ├── agent_host.h      # AgentHost process-level host (primary agent & subagents register/derive/reclaim peer-to-peer)
│   │   │   │                     #   AgentNode / AgentRegistry / spawnBatch / HostBus / endpoint and control-plane anchors
│   │   │   ├── async_work_service.h # AsyncWorkService (background-task service: owns AsyncWorkManager queues/quota/task table)
│   │   │   ├── session_claims.h  # SessionClaims (session store root exclusivity and per-session occupancy)
│   │   │   ├── host_messaging.h  # HostMessaging (cross-agent messages: local mailbox / A2A bridge)
│   │   │   ├── agent_runner.h    # AgentRunner unified "engine run + interrupt handle + resume" loop (shared by primary & subagents)
│   │   │   ├── resource_applier.h # Applies and freezes plugin session resources (Skill/Memory/MCP)
│   │   │   ├── config.h          # AgentConfig (AgentSettings + SubagentOverrides)
│   │   │   │                     #   / ModelConfig (ModelConnectionConfig + ModelRequestOptions + ModelCapabilities)
│   │   │   ├── config_static.h   # Static paths configuration
│   │   │   ├── context.h         # AgentContext / Session / SessionsManager / ContextStats
│   │   │   │                     #   Session: aggregation facade forwarding to ViewHistory / LlmContext / SessionMeta
│   │   │   ├── view_history.h    # ViewHistory: presentation history tail window + eviction + persist queue + live slot
│   │   │   ├── llm_context.h     # LlmContext: LLM context messages + message ids + JSON cache + throttled save
│   │   │   ├── session_meta.h    # SessionMeta: language/modelName/worktree/cancel token/deltaSeq/stable prefix hash
│   │   │   ├── session_store_hooks.h # SessionStoreHooks (session persistence callbacks) + makeSessionStoreHooks
│   │   │   ├── io_thread_bound.h # IoThreadBound (single-thread state guard: bindIoThread/isIoThread/assertIoThread)
│   │   │   ├── persist_throttle.h # kPersistThrottleMs / persistClockMs (persistence throttle window)
│   │   │   ├── checkpoint_store.h # Single checkpoint store: SingleCheckpointStore policy base class +
│   │   │   │                     #   InMemorySingleCheckpointStore (only newest per thread, auto-prunes history on save: O(super-steps) -> O(threads))
│   │   │   ├── conversation_types.h # Delta (NodeStart/End/seq/timing) / SyncPayload /
│   │   │   │                     #   ViewMessage (UI presentation message with role-specific substructures) /
│   │   │   │                     #   ChainHash / AppendComponentNotification
│   │   │   ├── model_registry.h  # ModelProviderRegistry (runtime model switching)
│   │   │   ├── session_store.h   # Session SQLite persistence public entry (SessionStore; built from three layers)
│   │   │   │                     #   (view_message/llm_context/meta/store/usage/session_input tables),
│   │   │   │                     #   partitioned by sessionId directory, read paths never create empty directories
│   │   │   ├── session_db.h      # SessionDb (connection cache / write lease / schema migration / transactions and op flow)
│   │   │   ├── session_tables.h  # table read/write objects (ViewMessageTable / LlmContextTable /
│   │   │   │                     #   SessionInputTable / UsageTable / ShareStoreTable)
│   │   │   ├── session_catalog.h # SessionCatalog (session directory listing / paging / search / title and meta)
│   │   │   ├── prompt.h          # AgentPrompt / ToolPrompt declarations (prompt text lives in
│   │   │   │                     #   src/agent/prompt.cpp, with session placeholders
│   │   │   │                     #   ${work_dir}/${temp_dir}/${session_id})
│   │   │   ├── training.h        # EvolutionTrainingAgent evolutionary training (mutate/evaluate/optimize/convergence checks)
│   │   │   ├── diagnostics.h     # Diagnostics export (AgentHost/Context/SessionStore summary)
│   │   │   ├── share_store_offload.h # Offload of over-long single texts to share_store
│   │   │   ├── tool_access.h     # The two dynamic tool table entry points for nodes
│   │   │   │                     #   (appendDynamicToolDefinitions / findDynamicTool); nodes do not include the plugin tool registry
│   │   │   ├── stream/             # Streaming event projection
│   │   │   │   ├── event_bridge.h  # EventBridge (GraphEvent -> WireDelta / view history / bus events)
│   │   │   │   ├── event_bridge_rows.h  # step row table / tool row map
│   │   │   │   ├── event_bridge_tps.h  # TPS statistics (window + turn average)
│   │   │   │   └── event_bridge_publisher.h  # bus event publisher
│   │   │   └── io/               # Remote Communication
│   │   │       ├── host_endpoint.h   # HostEndpoint (host-level connection endpoint: connections / routing) +
│   │   │       │                    #   AgentEndpoint (per root) + SessionRuntime (per session: turn driver, publishing,
│   │   │       │                    #   focus state, implements SessionIO; its parts are listed below)
│   │   │       ├── connection_table.h    # ConnectionTable (one record per connection: connection / role / capabilities /
│   │   │       │                         #   handshake / overrides / host tools / focus set / broadcast subscriptions)
│   │   │       ├── session_io.h      # SessionIO (the session output port handed to BaseAgent)
│   │   │       ├── session_event_fanout.h  # SessionEventFanout (outbound dispatch and session event observers)
│   │   │       ├── agent_session_directory.h # AgentSessionDirectory (per-root session runtimes and retired list)
│   │   │       ├── agent_model_permissions.h # AgentModelPermissions (per-root model configuration and permission state)
│   │   │       ├── agent_host_tool_bridge.h  # AgentHostToolBridge (per-root host tool calls and replies)
│   │   │       ├── session_inbox.h   # SessionInbox (message queue / queue state / collect merge)
│   │   │       ├── delta_replay_buffer.h # DeltaReplayBuffer (monotonic delta replay buffer)
│   │   │       ├── sync_builder.h    # sync_builder (full / tail / incremental sync payloads)
│   │   │       ├── interrupt_broker.h # InterruptBroker (pending interrupts / timeout + compact acks)
│   │   │       ├── grace_timer.h     # GraceTimer (disconnect grace timer)
│   │   │       ├── input_ledger.h    # InputLedger (input record persistence: session_input table)
│   │   │       ├── local_host_runtime.h # LocalHostRuntime (local run shell: host + channel connection + lifecycle)
│   │   │       ├── wire_protocol.h   # Wire Protocol message types and serialization
│   │   │       ├── agent_io.h        # AgentIOBase (connection handling) and ClientAgentIOBase (client endpoint contract)
│   │   │       ├── client_event_sink.h # Client event sink (forwards endpoint events to client plugin system)
│   │   │       ├── plugin_channel_agent_io.h # Client endpoint of a plugin channel (turns server events into channel callbacks)
│   │   │       ├── wire_messages.h   # Wire protocol data structures (WireMessage and Wire* messages)
│   │   │       ├── transport.h       # Transport layer abstract base class (connect/recv/send/close/alive)
│   │   │       ├── model_wire.h      # ModelConfig <-> WireModelAdd conversion (only for callers that need it)
│   │   │       ├── channel_io_transport.h # In-process Channel transport (zero-copy / zero-serialization)
│   │   │       └── ws_io_transport.h  # WebSocket transport (JSON codec / heartbeats / reconnection)
│   │   ├── event/                # Strongly-typed Event System
│   │   │   ├── events.h          # Event type definitions (Topic namespace / Event structs)
│   │   │   ├── event_bus.h       # EventBus / EventStream / RequestResponseStream / TimerEventStream
│   │   │   └── event_host.h      # HostBus event types (agent.spawn/message/progress/done)
│   │   ├── nodes/                # Graph Nodes
│   │   │   ├── wrap_handle.h     # WrapHandleBaseNode stacked middleware base class
│   │   │   ├── modelcall.h       # ModelCallWrapNode (LLM invocation, dynamic model switching)
│   │   │   ├── toolcall.h        # ToolcallWrapNode (tool dispatch, automatic output compaction)
│   │   │   └── agentcall.h       # AgentStart/EndCallWrapNode (session lifecycle hooks)
│   │   ├── plugin/               # Plugin System (hot-swappable native C++ plugins, pure C ABI, API v1 — frozen core vtable + 18 agent tables + 9 client tables)
│   │   │   ├── api/              # Plugin API headers (shared C ABI contract + plugin SDK; host references use api/ prefix)
│   │   │   │   ├── plugin_api.h      # Pure C ABI contract (sole cross-version stable interface; see plugins.md) — frozen core vtable + COM QueryInterface
│   │   │   │   ├── client_plugin_api.h # Client-side plugin pure C ABI contract (UI-agnostic semantic layer)
│   │   │   │   ├── plugin_kit.h      # C++ SDK header-only (PluginBase/Task/awaiters/tool/hook/capability/spawn under namespace agentxx::plugin; includes interface table aggregation & sync tool adapters)
│   │   │   │   └── plugin_guard.h    # Exception boundary handling header-only for C ABI (namespace agentxx::plugin)
│   │   │   ├── op_driver.h       # Async operation driver (AgentxxOpNotify Done protocol)
│   │   │   ├── builtin_plugins.h # Exported built-in plugin table (get_builtin_plugins / get_builtin_manifests; query-only header, no plugin_manager.h)
│   │   │   ├── plugin_manager.h  # PluginManager lifecycle (load/enable/disable/unload) /
│   │   │   │                     #   PluginTool (C callback -> thread pool offload execution) /
│   │   │   │                     #   PluginHookDispatchHandle (host-wide single dispatcher, 7 hooks) /
│   │   │   │                     #   CapabilityRegistry / NativeLoader (dlopen <-> LoadLibraryW)
│   │   │   ├── plugin_manager_base.h # Common base class for plugin managers (shared by agent/client: instance base, IO posting, waiting, memory management pair)
│   │   │   ├── plugin_common.h   # Host-side common plugin utilities
│   │   │   ├── plugin_command_port.h # Hand-off port of the plugin command table (agentxx.agent.control):
│   │   │   │                     #   implemented by the control plane and installed on PluginManager; the plugin module does not include control headers
│   │   │   ├── client/           # Client-side plugin manager and UI description runtime (stays in libagentxx: the FFI runtime loads and drives client plugins)
│   │   │   │   ├── client_plugin_manager.h # ClientPluginManager (client-side loading, UI registry, command pipeline)
│   │   │   │   ├── client_ui_content.h # Declarative UI content runtime (installAgentxxUiDefinition etc.)
│   │   │   │   ├── ui_variables.h # UI variable scopes (the three scope names built with pluginxx::ui::ScopeBuilder)
│   │   │   │   └── builtin_tool_renderers.h # Built-in tool renderers (client-side display)
│   │   │   └── tool_registry.h   # Dynamic plugin tool lookup table (shared_ptr keepalive, static tool name conflict detection)
│   │   ├── middlewares/          # Middlewares
│   │   │   ├── middleware.h      # MiddlewareContext (middleware context + graph state scratch data) / State base class
│   │   │   │                     #   scratch data keys are MiddlewareGraphDataKey<T>: the key name is the storage name, the value type comes from the key
│   │   │   ├── interrupt_handle_arg.h # InterruptHandleArg (interrupt arg + interrupt UI description; parsed by clients without middleware.h)
│   │   │   ├── middleware_handle.h # BaseMiddlewareHandleInterface / BaseMiddlewareHandle / MiddlewareWrapHandle / MiddlewareHooks
│   │   │   ├── middleware_chain.h # snapshotMiddlewareHandles (how nodes take the handle snapshot without the full context header)
│   │   │   ├── permission.h      # PermissionMiddleware (tool invocation permission HITL)
│   │   │   ├── skill.h           # SkillMiddleware (skill discovery and execution)
│   │   │   ├── memory_file.h     # MemoryFileMiddleware (context memory files injection)
│   │   │   ├── subagent_manager.h # SubagentManagerMiddleware (agent session tool injection + internal delegation, owns SubAgentManagerTool)
│   │   │   └── summarization.h   # SummarizationMiddleware (context compaction)
│   │   ├── tools/                # Tools (lib only retains share_store / subagent / tool_skill_search template / git_worktree;
│   │   │                         #   filesystem, command, websearch, RAG, string, system datetime, and planning migrated to independent plugins under agent/plugins/)
│   │   │   ├── tool.h            # XXToolBase / XXToolWrap tool base classes
│   │   │   ├── share_store.h     # Session-level variable storage (agentxx_share_store)
│   │   │   ├── subagent.h        # Agent session tools (agentxx_agent_run / cancel / query) and internal subagent management tool
│   │   │   ├── tool_skill_search.h # Tool/skill lazy-retrieval search subagent task (logic inlined; currently not registered as standalone tool)
│   │   │   └── git_worktree.h    # Git Worktree tool (create/info/status/remove; enabled via YAML worktree.enable)
│   │   ├── protocol/             # Protocol Implementations
│   │   │   ├── openai_provider.h  # OpenAI Chat Completions API (streaming / non-streaming / SSE)
│   │   │   ├── anthropic_provider.h # Anthropic Messages API (thinking / tool_use)
│   │   │   ├── mcp_client.h      # MCP Client (HTTP SSE + stdio, multi-version negotiation)
│   │   │   ├── mcp_server.h      # MCP Server (HTTP + stdio, tool/resource/prompt)
│   │   │   ├── a2a_client.h      # A2A Client (Agent Card / SendMessage / Task management)
│   │   │   ├── a2a_server.h      # A2A Server (JSON-RPC, task state machine)
│   │   │   ├── acp_server.h      # ACP Server (stdio mode)
│   │   │   ├── provider_common.h # Shared helpers for LLM providers / model-call node
│   │   │   │                     #   (unique tool_call id, empty-response check)
│   │   │   ├── provider_http.h   # Shared HTTP request and SSE stream runner for LLM providers
│   │   │   └── protocol_base.h   # Shared JSON-RPC helpers (JsonRpcSession)
│   │   ├── ui_desc/              # Shared UI description (interrupt forms; only depends on pluginxx::ui)
│   │   │   ├── interrupt_ui.h    # Interrupt descriptor blocks / controls / result contract
│   │   │   └── interrupt_presets.h # Preset templates (permissionCard / inputForm / confirmCard)
│   │   ├── ui/                  # (removed) the descriptor layer moved into the standalone
│   │   │   │                     #   cxx_pluginxx_ui library (agent/third_party/, namespace pluginxx::ui;
│   │   │   │                     #   see docs/zh-cn/design/ui-layer.md for integration and the GUI guide)
│   │   └── util/                 # Utilities — graph-engine/host coupled headers + host-only database helpers
│   │       ├── exception.h       # Exception classification & unified catching (neograph cancel/interrupt semantics + utilxx_base::catchError*)
│   │       ├── neograph_json_bridge.h # utilxx_base::Json <-> neograph::json bridge
│   │       ├── cancel_adapter.h  # neograph::graph::CancelToken -> utilxx::CancelToken adapter
│   │       ├── sqlite.h          # Lightweight RAII sqlite3 wrapper (SqliteDb/Stmt, WAL + busy_timeout)
│   │       └── settings_db.h     # Global settings KV store ({dataDir}/sqlite/global.db)
│   │       (note: all other general utilities were split into the standalone projects under
│   │        third_party/cxx_utilxx*; sqlite/settings_db stay host-side)
│   └── src/                      # Source files (mirrors include directory structure;
│                                 #   util/ holds sqlite.cpp / settings_db.cpp, ui/ holds item.cpp / text_width.cpp)
│
├── client/                       # agentxx executable and client implementation static library (agentxx_client_static)
│   ├── main.cpp                  # Entry point: argument parsing -> config loading -> mode dispatch
│   ├── cmake/agentxx_clientConfig.cmake.in # Config template for the exported agentxx_client package
│   ├── include/agentxx-client/
│   │   ├── config_loader.h       # YAML configuration loading / .env parsing / environment variable expansion
│   │   ├── mode_runners.h        # Execution mode runners (local/remote × tui/cli unified invocation)
│   │   ├── update_check.h        # GitHub Release update check (302 Location / JSON paths, version comparison)
│   │   ├── io/
│   │   │   ├── stdio/
│   │   │   │   ├── agent_stdio.h # StdIOClientAgentIO (stdin/stdout interaction)
│   │   │   │   ├── cli_plugin_adapter.h # CLI plugin adapter (command pipeline / client event forwarding)
│   │   │   │   └── stdin_reader.h # Asynchronous stdin reader
│   │   │   └── tui/
│   │   │       ├── agent_tui.h   # TUIClientAgentIO (FTXUI terminal UI: reception/rendering/queues/permissions/logging)
│   │   │       ├── tui_plugin_ui_state.h # TuiPluginUiState (plugin UI adaptation state: collapse states/content cache/forms/panels and overlay)
│   │   │       ├── tui_plugin_ui_adapter.h # TuiPluginUiAdapter (plugin UI adaptation: content render/forms/sidebar panels/overlay visibility/animation ticker; host abilities via TuiPluginUiHost)
│   │   │       ├── tui_plugin_adapter.h # TUI plugin adapter (UI registry / command pipeline / client event forwarding)
│   │   │       ├── scrollable.h  # Scrollable (fully-constructed scrollable container for short lists such as sidebars)
│   │   │       ├── lazy_scrollable.h # LazyScrollable (lazy construction + bounded LRU cache + viewport partial rendering)
│   │   │       ├── scroll_common.h # Logic shared by both scroll containers (measure / wheel events)
│   │   │       ├── markdown_block.h # Markdown block render cache (per-block caching for LazyScrollable)
│   │   │       ├── plugin_ui_items.h # Client plugin UI descriptor registry snapshot (panels/Info/status items/decors/overlays)
│   │   │       ├── ui_components.h   # The single renderer of agentxx.ui.item descriptors (render + measure + intra-element hit regions)
│   │   │       ├── tui_keybind.h  # Key normalization and FTXUI event -> key string (plugin keybind matching)
│   │   │       ├── tui_theme.h   # TUI theme styling and palettes
│   │   │       ├── framework/    # TUI Framework Layer
│   │   │       │   ├── tui_state.h       # Aggregated TUI state (messages, sidebar, pending input queue, etc.)
│   │   │       │   ├── tui_context.h     # TUI rendering context (theme / state / terminal dimensions / server info)
│   │   │       │   ├── tui_settings.h    # Global TUI settings singleton (theme / animation / log level / update-check switch)
│   │   │       │   ├── modal_container.h # Modal container (blocks events and rendering for the covered UI)
│   │   │       │   ├── ui_hit.h          # Hit registry UiHitRegistry (cleared per frame + registered while rendering + coordinate lookup)
│   │   │       │   ├── ui_action_list.h  # Declarative item list (keyboard/mouse/selection/group headers in one place)
│   │   │       │   ├── owned_reflect.h   # Element-owned reflect box (keeps Box alive when elements are cached across frames)
│   │   │       │   └── tui_i18n.h       # UI translation table (en/zh columns, fallback for missing keys)
│   │   │       └── components/   # TUI Render Components
│   │   │           ├── message_list.h # Message list rendering
│   │   │           ├── interrupt_view.h # Generic interrupt form view (render/measure/interaction driven by descriptor data)
│   │   │           ├── sidebar.h      # Right-hand sidebar (Log / Info / Planning tabs)
│   │   │           ├── overlays.h     # umbrella header (includes the per-popup headers under overlays/:
│   │   │           │                  #   model/session/settings/about/update notice/queue/context/
│   │   │           │                  #   mermaid/text/diff/custom/file picker; the file picker implementation lives in
│   │   │           │                  #   src/io/tui/components/file_picker_overlay.cpp)
│   │   │           ├── overlays/      # one header per popup plus overlay_common.h (shared includes and
│   │   │           │                  #   forward declarations), overlay_options.h (size / appearance options)
│   │   │           │                  #   and overlay_factory.h (createUniversalOverlay / overlayBlocksOf)
│   │   │           ├── input_bar.h    # Input entry bar
│   │   │           ├── status_bar.h   # Status bar (token context utilization / activity status / plugin status items)
│   │   │           └── spinner.h      # Loading spinner animations
│   │   ├── train/                # Training mode (train.h: EvolutionTrainingAgent wiring / test case loading / evolutionary loop entry)
│   │   └── util/                 # Client utilities (util.h helpers / clipboard.h clipboard / open_url.h open-in-browser)
│   └── src/                      # Source files
│       ├── main.cpp
│       ├── config_loader.cpp      # Layered config loading / yaml section merge / yaml root to YamlAppConfig
│       ├── config_loader_yaml.h, config_loader_yaml.cpp # .env and yaml low-level helpers (file read, built-in ${VAR}, YAML to JSON, read-only node access)
│       ├── config_loader_sections.h, config_loader_sections.cpp # per-section yaml parsing (model / mcp / skill+memory / top-level options / server / event / session / async_work / dev_mode / permission / plugin)
│       ├── mode_runners.cpp
│       ├── io/
│       │   ├── stdio/agent_stdio.cpp, stdin_reader.cpp
│       │   └── tui/
│       │       ├── agent_tui.cpp        # Threads and component tree lifecycle (ctor/dtor, start/stop, UI context and component setup, frame loop, global key/mouse handling, frame stats)
│       │       ├── agent_tui_endpoint.cpp # Client endpoint and request/reply (protocol, reply pairing, paging/input/retry)
│       │       ├── agent_tui_ui_actions.cpp # UI state and action dispatch (modals/menus/sidebar tabs/language/toast/redraw)
│       │       ├── tui_plugin_ui_adapter.cpp # Plugin UI adapter TuiPluginUiAdapter (content render cache, form state and submit, panels/visibility)
│       │       ├── agent_tui_update.cpp  # Update check UI (result display and notice)
│       │       ├── agent_tui_internal.h  # Small helpers shared by the files above (local row id / folding / animation tick)
│       │       ├── tui_theme.cpp
│       │       ├── scrollable.cpp
│       │       ├── lazy_scrollable.cpp  # LazyScrollable virtual rendering implementation
│       │       ├── markdown_block.cpp, plugin_ui_items.cpp
│       │       ├── tui_theme.cpp, tui_settings.cpp, tui_i18n.cpp
│       │       ├── text_layout.cpp          # Text layout (wrapping / line estimation)
│       │       ├── ui_components.cpp        # Single renderer entry of component descriptors (capabilities/adapt/render+measure entry, row dispatch and shared render helpers)
│       │       ├── ui_components_base.cpp   # Base helpers (sizes, text, wrapping, row model, spinner)
│       │       ├── ui_components_blocks.cpp # Block renderers (diff / diagram / button / table / key-value / tree / progress / sparkline)
│       │       ├── ui_components_form.cpp   # Interactive controls and forms (control rows, form init/hit/key input/values)
│       │       ├── ui_components_item_blocks.cpp # Leaf block renderers (text/button/badge/icon/spinner/collapse/structured blocks)
│       │       ├── ui_components_item_containers.cpp # Container block renderers (Row/Column/SizedBox/Padding/Align/Block etc.)
│       │       ├── ui_components_list_block.cpp # List block (ListViewBase / ListView) with list rows and button rows
│       │       ├── ui_components_internal.h # Internal parts shared by the files above (ui_detail namespace)
│       │       ├── tui_sidebar_content.cpp # Sidebar content (Log / Info / Planning)
│       │       ├── tui_log_sink.cpp        # TUI log sink
│       │       ├── tui_test_access.cpp     # TUI test helpers (only this file defines AGENTXX_TUI_TEST_ACCESS; not referenced by the production program)
│       │       ├── framework/              # TUI framework implementation (ui_action_list/tui_settings/...)
│       │       └── components/             # Render components implementation: message_list / sidebar / overlays /
│       │                                   #   file_picker_overlay / input_bar / status_bar / interrupt_view / spinner
│       │                                   #   dialogs are split by category: overlays.cpp (generic text/diff/custom +
│       │                                   #   mermaid, with the shared helper overlays_internal.h), overlays_model.cpp
│       │                                   #   (model/session selectors), overlays_settings.cpp (settings),
│       │                                   #   overlays_log_menu.cpp (Logs menu), overlays_update_notice.cpp /
│       │                                   #   overlays_keybind_list.cpp / overlays_about.cpp /
│       │                                   #   overlays_failed_components.cpp (one file per popup), overlays_panels.cpp
│       │                                   #   (pending inputs/context); interrupt_view is split by responsibility into
│       │                                   #   interrupt_view.cpp (render + interaction), interrupt_view_layout.cpp
│       │                                   #   (descriptor parsing and layout) and interrupt_view_state.cpp (form state
│       │                                   #   and submit channels), with shared helpers in interrupt_view_internal.h
│       ├── train/train.cpp        # Training implementation
│       └── util/                  # util.cpp / clipboard.cpp / open_url.cpp
│
├── test/                         # agentxx_test test executable (links agentxx_client_static and agentxx_plugin_logic from the install prefix)
│   ├── test.cpp                  # Test entry point: module registration and scheduling (synchronous/asynchronous grouping)
│   ├── core/                     # Core library test implementations (*.cpp)
│   ├── plugin/                   # Plugin test implementations (*.cpp; dso_plugins/ and negative_compile/ hold separately built fixtures)
│   ├── client/                   # Client-side test implementations (*.cpp; compiled only with AGENTXX_BUILD_CLIENT)
│   ├── fixtures/                 # Shared fixture implementations (*.cpp; matching include/agentxx-test/fixtures/)
│   └── include/agentxx-test/     # Single test-header root (sources include them as "agentxx-test/<group>/<module>.h"; kept apart from sources to avoid name clashes)
│       ├── test_framework.h                   # Test framework (assertion macros / TestResult)
│       ├── test_module_list.h                 # Module list (single source: name / kind / build / function)
│       ├── test_toolcall_args.h               # Tool argument automatic type coercion tests
│       ├── test_ffi_c_api.h                   # FFI C API tests (lifecycle / interaction / HITL / event queue)
│       ├── fixtures/                          # Shared fixture headers (declarations or short inline code; long implementations live in agent/test/fixtures/*.cpp)
│       │   ├── fake_provider.h                # Fake provider (scripted responses / errors / delays / tool calls + request log)
│       │   ├── http_recorder.h                # HTTP record/replay fixture (HttpRecorder / HttpPlayer / HttpFixture)
│       │   ├── llm_simulator.h                # Local LLM simulator (DaSimServer / startDaSimServer, shared by many modules)
│       │   ├── endpoint_fixture.h             # Host endpoint fixture (EndpointFixture / EndpointIoScope)
│       │   ├── schema_artifact.h              # Generated-artifact comparison framework (wire_schema / config_keys / test_modules)
│       │   ├── table_op.h                     # Synchronous wait for plugin table calls (tableOpWait / tableOpSubmit)
│       │   ├── plugin_thread_fixture.h        # Plugin executor thread + worker pool fixture
│       │   ├── coroutine_runner.h             # Run a coroutine to completion on the plugin executor
│       │   ├── coro_util.h                    # Keeps detached coroutine closures alive (keepAliveRun)
│       │   ├── foreign_writer_lock.h          # Simulates another process holding the session directory write lock
│       │   └── ui_snapshot.h                  # UI snapshot comparison fixture
│       ├── core/                              # Core library test headers (module names match core/*.cpp)
│       │   ├── test_agent.h                   # CodeAgent integration tests (tool calls / multi-turn / permissions / retry exhaustion / exception handling)
│       │   ├── test_agent_host.h              # AgentHost host tests (subagent derivation / reclamation / agent sessions)
│       │   ├── test_training.h                # Evolutionary training tests (mutation / evaluation / optimization / convergence / persistence)
│       │   ├── test_events.h                  # Event type tests
│       │   ├── test_event_stream.h            # EventBus / EventStream / RequestResponseStream tests
│       │   ├── test_json.h                    # In-house Json parsing/serialization tests
│       │   ├── test_json_view.h               # JsonView read-only view tests
│       │   ├── test_json_reflection.h         # JSON reflection (struct <-> Json) tests
│       │   ├── test_interrupt_ui.h            # Interrupt descriptor schema (blocks/controls/result contract) tests
│       │   ├── test_ui_items.h                # Component descriptor parsing/validation/plain-text fallback tests
│       │   ├── test_event_bridge.h            # EventBridge event translation tests
│       │   ├── test_interrupt_bus.h           # Interrupt bus HITL tests
│       │   ├── test_subagent_bus.h            # Subagent bus tests (including batch delegation / cross-agent routing)
│       │   ├── test_concurrency.h             # Concurrency tests
│       │   ├── test_cancel.h                  # Cancellation semantics tests (CancelToken dual channels / operation_aborted translation)
│       │   ├── test_message_supplement.h      # Message completion and repair tests
│       │   ├── test_summarization.h           # Context compaction tests (token accounting / deduplication / LLM summarization)
│       │   ├── test_checkpoint_store.h        # Single checkpoint store tests (InMemorySingleCheckpointStore)
│       │   ├── test_memgrowth.h               # Multi-turn memory growth tests (leak detection)
│       │   ├── test_session_persistence.h     # Session SQLite persistence tests (messages / context / share store persistence and recovery)
│       │   ├── test_remote_agent.h            # Remote Agent tests (WebSocket transport / HostEndpoint + SessionRuntime)
│       │   ├── test_mcp.h                     # MCP protocol tests (multi-version / HTTP / stdio)
│       │   ├── test_a2a.h                     # A2A protocol tests
│       │   ├── test_acp.h                     # ACP protocol tests
│       │   ├── test_websocket.h               # WebSocket tests
│       │   ├── test_http.h                    # HTTP client and server tests
│       │   ├── test_network_timeout.h         # Network timeout behavior tests
│       │   ├── test_openai_provider.h         # OpenAI Provider tests (SSE / thinking / tool_calls / rate limits)
│       │   ├── test_anthropic_provider.h      # Anthropic Provider tests
│       │   ├── test_string_util.h             # String utility tests
│       │   ├── test_regex.h                   # Regex engine tests
│       │   ├── test_diff_util.h               # Diff utility tests
│       │   ├── test_aho_corasick.h            # Aho-Corasick multi-pattern search tests
│       │   ├── test_util_misc.h               # Miscellaneous utility tests
│       │   ├── test_settings_db.h             # Global settings SQLite database tests
│       │   ├── test_misc_fixes.h              # Miscellaneous bug fix regressions
│       │   ├── test_share_store.h             # ShareStore tests
│       │   ├── test_subagent_tool.h           # Subagent tool argument validation and recovery tests
│       │   ├── test_worktree.h                # Git worktree wrapper and filesystem isolation tests
│       │   ├── test_filesystem_tools.h        # Filesystem tool tests (directly testing shared *_impl.h implementation)
│       │   ├── test_command_tools.h           # Command execution tool tests (directly testing shared implementation)
│       │   ├── test_math_tools.h              # Mathematical computation tool tests (directly testing shared implementation)
│       │   ├── test_web_search_tools.h        # Web search tool tests (directly testing shared implementation)
│       │   ├── test_rag_search_tools.h        # RAG search tests (directly testing shared implementation)
│       │   ├── test_string_tools.h            # String tool tests (html2md / regexp; directly testing shared implementation)
│       │   └── test_datetime_tool.h           # Datetime tool tests (directly testing shared implementation)
│       ├── plugin/                            # Plugin test headers (module names match plugin/*.cpp)
│       │   ├── test_plugins.h                 # Plugin system tests (loading / tools / hooks / events / hot-reloading; module name `plugins`)
│       │   ├── test_plugin_runtime.h          # Plugin runtime tests (lifecycle / retry / cancellation / multi-instance handles)
│       │   ├── test_plugin_sdk.h              # Plugin SDK tests (kit tools / forms / components / timers & keybinds + legacy-host degradation)
│       │   ├── test_plugin_bridge.h           # Plugin bridge tests (coroutine driver bridge / controlled polling / cross-plugin calls)
│       │   ├── test_plugin_resources.h        # Plugin session resource extension tests (Skills / Memory / MCP declarative + runtime)
│       │   ├── test_plugin_multi_instance.h   # Plugin multi-instance isolation tests (Three Hard Rules)
│       │   ├── test_client_plugins.h          # Client-side plugin tests (skipped during monolithic built-in compilation)
│       │   ├── test_codegraph_tools.h         # CodeGraph plugin integration tests (5 tools: search/context/callers/callees/path)
│       │   ├── test_cpu_gpu_use.h             # system_monitor plugin integration tests (system resource monitoring)
│       │   ├── test_screen_capture.h          # screen_capture plugin integration tests (Windows only)
│       │   └── test_text_selection_monitor.h  # text_selection_monitor plugin integration tests (Windows only)
│       └── client/                            # Client-side test headers (module names match client/*.cpp)
│           ├── test_config_loader.h           # YAML configuration loading tests
│           ├── test_mermaid_state.h           # Mermaid state machine parser tests
│           ├── test_thread_id.h               # sessionId uniqueness tests (module name `sessionId`)
│           ├── test_update_check.h            # GitHub Release version parse/compare and failure paths
│           ├── test_tui_input.h               # TUI input handling tests
│           ├── test_tui_interrupt.h           # TUI interrupt interaction tests
│           ├── test_tui_scroll.h              # TUI scrolling tests
│           ├── test_tui_settings.h            # TUI settings persistence / update entries / notice dialog tests
│           ├── test_tui_sidebar.h             # TUI sidebar content and section tests
│           ├── test_tui_context_overlay.h     # Context overlay hit-testing tests
│           ├── test_tui_form.h                # Plugin/interrupt form interaction tests
│           ├── test_tui_stream.h              # TUI token streaming tests
│           ├── test_tui_surface.h             # Popup surface frame / padding / corner marker tests
│           ├── test_tui_theme.h               # Theme palette and dim-routing tests
│           ├── test_tui_ui_items.h            # Component descriptor render/measure/hit-region tests
│           ├── test_tui_widget.h              # Overlay/status bar/input bar hit-testing and event consumption tests
│           └── test_tui_tool_header.h         # TUI tool header rendering tests
│
├── benchmark/                    # Benchmark tests (typically compiled only in Release mode)
│
├── third_party/                  # Third-party dependencies
│   ├── boost/                    # asio / beast / process / exception
│   ├── codegraph-cpp/            # Code graph analysis
│   ├── curl/                     # HTTP
│   ├── fmt/                      # Formatting
│   ├── FTXUI/                    # Terminal UI
│   ├── glob/                     # File globbing
│   ├── html2md/                  # HTML to Markdown
│   ├── hyperscan/                # Regex engine
│   ├── iconv/                    # Character encoding conversion
│   ├── liburing/                 # io_uring
│   ├── markdown_ftxui/           # markdown-ui: Markdown rendering (cmark-gfm parser + FTXUI DOM),
│   │                            #   includes Mermaid stateDiagram-v2 rendering (state_diagram.*)
│   ├── NeoGraph/                 # Graph execution engine (LLM calls / tool dispatch)
│   ├── OpenSSL/                  # TLS/SSL
│   ├── quickjs/                  # QuickJS (JavaScript plugin engine; submodule quickjs-ng, AGENTXX_ENABLE_PLUGIN_JS)
│   ├── simdjson/                 # JSON parsing
│   ├── sqlite3/                  # Database
│   ├── uchardet/                 # Character encoding detection
│   ├── yaml-cpp/                 # YAML parser
│   └── zlib/                     # Compression
│
├── ffi/                          # Language binding generation configs & client packages
│   ├── dart/                     # Dart FFI bindings (ffigen.yaml generates
│   │                             #   agentxx_ffi_bindings.dart from ffi_api.h; dart pub get + ffigen)
│   └── dart_wire/                # Pure Dart wire client package (message models + JSON codecs +
│                                 #   WebSocket connection management; no FFI or native dependency)
│
├── example/                      # Embedding and binding examples
│   └── ffi/dart/                 # Dart CLI example (drives libagentxx via FFI:
│                                 #   streaming rendering, HITL permissions, session switching, mock LLM smoke checks)
│
├── plugins/                      # Plugins (standalone dynamic libraries/directories, depends only on plugin_api.h;
│                                 #   artifacts output to exec/plugins/<plugin_name>/; CMakeLists.txt also builds
│                                 #   the pure logic static libraries agentxx_*_logic and installs test headers,
│                                 #   exported as package agentxx_plugin_logic)
│   ├── cmake/agentxx_plugin_logicConfig.cmake.in # Config template for the exported agentxx_plugin_logic package
│   ├── example_plugin/           # Example C++ plugin (dual-sided): tools, hooks, events, capabilities, client entry
│   ├── example_graph_node/       # Graph extension sample plugin (custom node types + set_graph_json graph modification; depends on agent.graph)
│   ├── example_js/               # Example JavaScript plugin (C++ shell wrapper + plugin.js; depends: javascript_engine)
│   ├── example_js_execute_command/ # JS code execution tool plugin (example_js_execute_command; depends: javascript_engine)
│   ├── example_resources/        # Session resource contribution example (declarative & programmatic MCP/Skills/rules)
│   ├── agentxx_javascript_engine/ # QuickJS engine plugin (exports capability interpreter.js; dedicated JS thread + sandbox)
│   ├── agentxx_codegraph/        # CodeGraph code analysis plugin (search/context/callers/callees/path, 5 tools + client Info section)
│   ├── agentxx_filesystem/       # Filesystem tools plugin (6 tools: list/read/write/edit/glob/grep)
│   ├── agentxx_execute_command/  # Command execution plugin (2 tools: bash/windows; prompt templates in prompts/*.txt)
│   ├── agentxx_math/             # Math computation plugin (agentxx_math_calculate)
│   ├── agentxx_websearch/        # Web search plugin (2 tools: web_search / web_fetch)
│   ├── agentxx_rag_search/       # Vector semantic search plugin
│   ├── agentxx_string/           # String processing plugin (2 tools: html_to_markdown/regexp)
│   ├── agentxx_system/           # System clock plugin (get_current_datetime)
│   ├── agentxx_planning/         # Task planning plugin + client-side Plan rendering (type-level renderer / runtime decor / Info section)
│   ├── agentxx_screen_capture/   # Screen capture plugin (Windows only)
│   ├── agentxx_computer_use/     # Mouse and keyboard automation plugin (Windows only; depends: screen_capture)
│   ├── agentxx_system_monitor/   # System resource monitoring plugin (tools + background periodic sampling + client Info section rendering)
│   ├── agentxx_audio_stream/     # Audio stream capture plugin (skipped on all platforms: implementation not enabled)
│   └── agentxx_text_selection_monitor/ # Text selection event listener plugin (Windows UI Automation only)
│
└── script/                       # Build and test scripts
    ├── deps/
    │   ├── build_common.sh       # Shared shell build steps (version / ccache / env checks / CMake args / strip)
    │   ├── deps.list             # Dependency versions, URLs, sha256 values and pinned commits
    │   └── libbuild.sh           # Boost / OpenSSL / ragel download and self-build
    ├── linux_debug_build.sh
    ├── linux_release_build.sh
    ├── macos_debug_build.sh
    ├── macos_release_build.sh
    ├── macos_x64_release_build.sh
    ├── ios_release_build.sh
    ├── windows_debug_build.bat
    ├── windows_release_build.bat
    ├── cross_windows_release_build.sh
    └── cross_android_release_build.sh
```

### File Encoding and Line Endings

- **Every file we write is UTF-8 (no BOM) with LF line endings**: code (`.h`/`.cpp`), scripts
  (`.sh`/`.bat`/`.ps1`/`.py`), documents (`.md`), configuration (`.yaml`/`.json`/`.env`), schemas and
  generated files.
  - Why: the same file is used on Linux, Windows and macOS. CRLF breaks the shebang of shell scripts,
    turns a one-line change into a whole-file diff, and adds a `\r` to string and hash comparisons.
  - Chinese is stored as UTF-8 directly, without escaping and without GBK. Files carry no BOM (a BOM
    ends up inside string literals and breaks checks such as `starts_with`).
- `agent/third_party/` contains upstream repositories (including submodules) and keeps their line
  endings and encoding; only files we add or modify must be LF.
- On Windows, `Out-File` / `Set-Content` / `Add-Content` and Notepad write CRLF by default, and some
  IDEs do the same for new files; select LF explicitly.
- Check: `git ls-files --eol`; the target state is `w/lf`.

### Key Dependencies

```
BaseAgent (Base Class)
  ├── GraphEngine (NeoGraph) + per-agent GraphRegistry
  │     ├── ModelCallWrapNode → OpenAIProvider / AnthropicProvider
  │     ├── ToolcallWrapNode → XXToolBase tool collection
  │     └── AgentStart/EndCallWrapNode
  ├── AgentRunner (Unified interrupt loop, shared by primary & subagents)
  ├── MiddlewareContext → Middleware stack
  ├── AgentContext
  │     ├── sessions (SessionsManager) → Session (per sessionId)
  │     │     ├── viewMessages + chainHash (single IO thread read/write; transferred to client via Wire copies)
  │     │     ├── llmMessages (IO thread read/write)
  │     │     ├── cancelToken / modelName (IO thread read/write)
  │     │     ├── activity / contextStats (atomic, cross-thread safe)
  │     │     ├── deltaSeq (plain uint64_t, incremented strictly on IO thread)
  │     │     └── io / bus (session level)
  │     ├── sessions->sessionStore (SessionStore, SQLite persistence; nullable)
  │     ├── ModelProviderRegistry
  │     └── EventBus
  └── AgentConfig (serializable AgentSettings + transient subagent overrides SubagentOverrides)
        ├── ModelConfig = ModelConnectionConfig + ModelRequestOptions + ModelCapabilities
        └── AgentPrompt

CodeAgent (Inherits BaseAgent)
  ├── Tools: lib only retains share_store / subagent / git_worktree (+ lazy-loading wiring);
  │   Filesystem, command execution, websearch, RAG, string utilities, system clock,
  │   planning, CodeGraph, etc., are all injected as plugins (via YAML plugins section)
  └── Middlewares: SubagentManager → Summarization → Permission → Skill → MemoryFile → LogPrint
      (planning/worktree exist as plugins + tools rather than middlewares)

HostEndpoint / AgentEndpoint / SessionRuntime (Remote session endpoint; one endpoint per AgentHost)
  ├── HostEndpoint: connection table (ConnectionTable: connections / focus set / broadcast subscriptions) /
  │     outbound dispatch and session observers (SessionEventFanout)
  ├── AgentEndpoint: session directory (AgentSessionDirectory) / model and permission state
  │     (AgentModelPermissions) / host tool bridge (AgentHostToolBridge)
  ├── SessionRuntime: per session (turn driver, publishing, focus state)
  │     ├── inbox_ (SessionInbox: message queue / queue state / collect merge window)
  │     ├── deltaBuffer_ (DeltaReplayBuffer: replay ring, capped by message count)
  │     ├── interruptBroker_ (pending interrupts / timeout + compact acks)
  │     └── graceTimer_ (disconnect grace timer) / ledger_ (InputLedger: input record persistence)
  ├── BaseAgent.runTurnAsync() (through SessionIO, implemented by SessionRuntime itself)
  └── AgentIOTransportBase (Supplied from the control plane /agent route or the local runtime; optional)

Client (agentxx)
  ├── TUIClientAgentIO / StdIOClientAgentIO → ClientAgentIOBase
  ├── ChannelAgentIOTransport / WsAgentIOTransport → AgentIOTransportBase
  ├── ConfigLoader → YAML + .env
  └── ModeRunners → local/remote × tui/cli combinations
     ├── runLocalTuiUnified / runLocalCliUnified
     └── runRemoteTui / runRemoteCli

EventBus (Event Bus)
  ├── EventStream<T> (Unidirectional: publish / subscribe / unsubscribe)
  ├── RequestResponseStream<Req, Resp> (Bidirectional: request / serve)
  └── Topic table (Topic namespace constants)
```

---


## Appendix A: Core Data Models (conversation_types.h)

### ViewMessage (UI Presentation Message)
- Common fields: `id` (`msgId`, allocated by `appendViewMessage`), `role`, `text`, `startTimeMs`/`durationMs`, `collapsed`.
- Role enumeration (`Role`): `User` / `Assistant` / `Think` / `System` / `Tool` / `Tip`.
- Role-specific optional sub-structures:
  - Tool: `ToolData` (`toolName`, `toolCallId`, `toolResult`, `diff`, `toolFinished`).
  - Think: `ThinkData` (`reasoningTokens`, `isEncrypted`).
  - Tip: `TipData` (`tipLevel`: `Info`/`Warning`/`Error`, `running`, `interrupt` optional, `turnStats` optional)
    - `TipInterrupt {interruptId, status (pending / handled / canceled / timeout / invalid), node, handle, resultText}`: waiting tip for an interrupt (not clickable); later status changes only update this row
    - `TurnStats {modelName, tps, promptTokens, completionTokens, totalTokens, cachedPromptTokens, compactionCount}`: structured data of the turn summary tip (JSON `tip.turn_stats` with fields `model` / `tps` / `prompt_tokens` / `completion_tokens` / `total_tokens` / `cached_prompt_tokens` / `compaction_count`); the UI renders it specially while older peers still read the `text` single-line summary
  - Removed: `Role::Interrupt` / `InterruptData` / `InterruptStatus` (replaced by the pending interrupt table + Tip)
- Serialization: `toJson`/`fromJson` shared between Wire Sync and chained hashing.

### Delta (Streaming Incremental Event, Unified seq)
- Type: six message-level ops (`stream_begin` / `text_token` / `thinking_token` / `insert_message` / `update_message` / `stream_end`) and five UI-state ops (`turn_start` / `turn_end` / `node_start` / `node_end` / `gen_status`).
- Fields: `seq` (monotonically increasing per session, shared by `EventBridge` and `SessionRuntime` via `Session::nextDeltaSeq`), `msgId` (every message-level op is addressed by id), `text` (appended stream text), `message` (full `ViewMessage` for insert/update), `streamRole` + `think` (for `stream_begin`), `nodeName`/`startTimeMs`/`durationMs`, `tps` (turn-level average rate for `turn_end`), `genPhase` + `toolName` (for `gen_status`).
- **A tool call is an ordinary history row**: there is no tool_start/tool_end op — the call inserts a `role=tool` row whose text is the argument JSON, and the result arrives as a whole-row `update_message` (`toolResult` / `toolFinished` / `status` / `durationMs` on the row). Success is expressed only by the row's `status` (`ok`/`failed`/`interrupted`/`canceled`, decided by the execution layer); clients never parse the result text.
- **Tips are ordinary view rows too**: the server writes a `role=tip` row and sends it by id (insert = `insert_message`, status update = `update_message`); there is no separate tip delta and the client no longer creates local rows (every row in the copy comes from the server).
- `gen_status`: placeholder for the generation phase (Waiting / ToolCall / Done), UI only.

### View History (viewMessages) and the Client Copy
- **The agent is the single writer**: `EventBridge` decides when a segment starts/ends, how long it took, the default collapsed state and the message id; a client (`ViewReplica`) only appends text by id, upserts a whole row, or drops the streaming item.
- **One segment per row**: think → text → think becomes three rows (a role switch ends the previous segment), so the undecided segment is always at the list tail and a client never needs to append into a middle row.
- **Live slot**: `ViewHistory::streamingView` holds the segment being produced (not in `viewMessages`, not part of the chain hash, no persistence sequence, not paginated). Finalizing goes through the normal `appendViewMessage` with the reserved id, and `WireSyncPayload.streaming` ships the slot to a client that attaches mid-stream.
- **Appending after finalization**: the retry tip (`message_tip`) and the abort message (`messages`) are channel writes, which finalize the open stream segment first, so the output of a retry after a network failure is appended by id to that finalized row instead of opening a new segment (row order: thinking row → tip row → text row). A client records that "finalized row still receiving text" in `TUIRenderState::liveRowId` and keeps showing the loading mark in its header (see [tui.md](../../zh-cn/design/tui.md) §2.19); it is cleared when a new stream starts, a generation wait begins, or the node / turn ends.
  - Text appended to a row after its body has become a finalized message (`messages` write) belongs to the next message (the retry after an interrupt), so a paragraph break is inserted (an empty line) before it: a tip such as `[Exception aborted]` keeps a line of its own instead of sharing one with the text around it (`StepRow::messageBoundary`).
- **Finalization check**: a `messages` write replaces the single segment's row by id when the text/duration/thinking metadata differ (no delta when the text matches), and merges metadata only for multi-segment steps.
  - An abort message puts its tip on its own paragraph (`\n\n`, skipped when the body is empty): a single newline is a markdown soft break and would keep the tip on the same line as the body.
- **Cancel/error**: the half-produced text is still finalized into a row and persisted (the view history then holds one more message than the LLM context).
- Invisible rows (whitespace / zero-width placeholders only) are filtered both on the agent side and in the client copy.
- Old-version compatibility is not provided: wire `kVersion`/`kMinVersion` are both 6, FFI API is 7 (33 exported symbols).

### SyncPayload / MessageQueueItem
- `SyncPayload`: `{agentId, sessionId, fromIndex, messages[], streaming (live slot, optional), totalMessages, deltaSeq, queueState, messageQueue[], lastViewSeq, incremental}`
  - Full Sync: `fromIndex=0`, `totalMessages == messages.size()`.
  - Tail-window Sync: `fromIndex > 0` (indicating older unrendered messages exist upstream), `totalMessages` reflects full conversation count; client paginates older messages via `get_view_messages`.
  - `deltaSeq` is the snapshot seq (the snapshot already contains all deltas with seq <= deltaSeq); the client resets its dedup seq from it. `lastViewSeq` is the seq of the last persisted view message in the snapshot (used as `session_focus.afterViewSeq` on reconnect).
- `MessageQueueItem`: `{id, text, model, createdAtMs}`.
- `ChainHash` is gone since v5.

### Wire Protocol Pagination Semantics
- `list_sessions`: Keyset cursor `{agentId, beforeMs, beforeId, limit, keyword}` paginates descending by `lastActiveMs`; the server replies `reply` with `data = {sessions[], totalCount, hasMore, totalBytes}` (a non-empty `keyword` searches titles and view history text).
- `get_view_messages`: Requests slice `[max(0, before-count), before)` via `{agentId, sessionId, beforeIndex, count}`; the server replies `reply` with `data = {startIndex, totalCount, messages[]}` (append-only indices are immutable and race-free).
- `get_context`: Requests `{agentId, sessionId, tail?}`; the server replies `reply` with `data = {messages[]}`.

---

## Appendix B: Plugin System v1 Key Concepts (See plugins.md)

- COM-style interface table query: Frozen core vtable (`alloc`/`free` + `query_interface`; the former `strdup` slot was removed from the vtable in favor of the header-inline `pluginxx_strdup` built on `alloc`), querying dedicated interface tables via string `IID`s (with independent table version fields, all currently 1); loading performs `>=` version compatibility checks.
- Agent side: 20 interface tables: 9 common tables (`agentxx.*`: log / json / config / plugins / broadcasts / capabilities / scheduler / tasks / cancel; `agentxx_plugin_net` is provided on both sides and not counted) + 11 business tables (`agentxx.agent.*`: tools / control / permission / session / model / prompt / resources / graph / mount / runtime / agent_type); session messages (five members each for view history and the LLM context) live in the `session` table, the old `context` table was merged into it and removed; the `control` table lets plugins register and call control-plane commands; the `agent_type` table lets plugins register agent templates named `plugin.<plugin name>.<name>` (built-in / code registrations use `agentxx.<name>`).
- Client side: 17 interface tables: 9 common tables (the same set as the agent side) + 1 network table `agentxx_plugin_net` + 7 business tables (the shared declarative UI table `agentxx.client.ui_content` plus six `agentxx.client.*`: ui / session / wire / self / timer / keybind; see `client_plugin_api.h`). Client events use broadcast channels; the `events` / `json` / `log` tables are gone.
- Modern SDK (`plugin_kit.h`):
  - `AGENTXX_AGENT_PLUGIN_EXPORT` / `AGENTXX_CLIENT_PLUGIN_EXPORT` declarative macros wrapping C ABI exception boundaries and context management.
  - `ToolSchemaBuilder` fluent schema generator auto-merged with host `toolPrompt`.
  - `ArgReader` typed parameter reader (whole-string numeric parsing with range checks, floating-point to integer rounding toward the nearest integer, case-insensitive booleans: `true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` and `false`/`no`/`n`/`off`/`disable`/`disabled`/`0`).
  - `CancelRegistry` centralized event-driven cancellation manager with `ScopedRegistration` RAII protection.
  - `PluginBase` state base + `Task<T>` coroutines + awaiters (`sleep`/`yield`/`offload`/`call_tool`/`invoke_cap`) + registration family (`tool`/`hook`/`capability`/`spawn`).
- Three Hard Rules for Multi-Instance Safety: No mutable global statics / State recovered via `user_data` closures / Cache interface tables in instance contexts.
- Export control: `-fvisibility=hidden` + version script whitelist (`PLUGINXX_EXPORT`).
- Platform support: Evaluated at the start of each plugin's `CMakeLists.txt` via `plugin_platform_support.cmake`.
- Utility reuse: Built-in plugins link statically against `cxx_utilxx_base` / `cxx_utilxx` (symbols hidden without conflict); the host-only `sqlite` / `settings_db` helpers stayed in `agentxx/util/`.

---

## Appendix C: Session Working Directory Multi-Source Fallback (AgentContext::getSessionWorkDir)

Fallback precedence (highest to lowest):
1. `WorktreeBinding.path` (Worktree mode active and bound).
2. `AgentContext::sessionWorkDirs_[sessionId]` (Session-level override, e.g. client cwd passed in ACP `session/new`, thread-safe via mutex).
3. `AgentConfig::resolvedWorkDir()` (YAML `work_dir` / process cwd).
- Callers uniformly retrieve paths via `getSessionWorkDir(sessionId)` rather than querying process `cwd` or `workDir` directly.
- Returns an empty string on invalidation, prompting caller-defined fallback (e.g. Permission Ask mode registers no default allow rules if workDir is empty).

`AgentContext::getSessionBaseWorkDir(sessionId)` returns the same fallback chain without item 1
(worktree binding), i.e. the session's "real" directory (session override > agent config /
process cwd), for display purposes: the worktree binding is a temporary state toggled at runtime
by the `agentxx_git_worktree` tool (whose result already tells the model that relative paths
resolve there), so the system prompt's working-directory placeholder uses the base value —
entering or leaving a worktree never changes the system prompt.

### Session Temp Directory and Prompt Placeholders

- Session temp directory: `AgentContext::sessionTempDir(sessionId)` = `{system temp dir}/agentxx/{session id}/`
  (`std::filesystem::temp_directory_path` plus a path segment sanitized by
  `SessionStore::sanitizeSessionId` — same rules as session data directories: invalid
  characters replaced, over-long names truncated with a hash suffix, empty id becomes `default`)
  - Path assembly only, no directory creation (the write tool creates parent directories);
    returns an empty string when the system temp directory is unavailable
- System prompt placeholders (written in the prompt text, substituted by
  `AgentPrompt::renderVars`; see the substitution at the end of `AgentContext::buildSystemPrompt`):
  | token | value |
  |-------|-------|
  | `${work_dir}` | session working directory base value (no worktree binding, see above) |
  | `${temp_dir}` | session temp directory (previous item) |
  | `${session_id}` | session id (empty session id becomes `default`) |
  - Plain token replacement, no fmt template parsing: `{` `}` in a custom prompt (JSON
    fragments, paths) never triggers a parse error; a value that cannot be resolved becomes `unknown`
  - Substitution runs once after assembly, so a custom `systemPrompt` and every appended
    section (`appendSystemPrompts`) are covered
- All prompt text lives in `agent/lib/src/agent/prompt.cpp` (initialized in the constructor):
  `prompt.h` only declares members and the substitution API, so editing prompt text no longer
  rebuilds every translation unit that includes the header
  - The table holds **built-in tools only** (share_store / subagent / git_worktree); plugin tool
    prompts live inside the plugins themselves (a few inject them via the `agentxx_agent_prompt`
    interface, e.g. execute_command / codegraph / planning). An entry with the same tool name still
    overrides the plugin prompt (useful for customization/localization).

