# Configuration and Settings Boundaries

> Related: [index.md](index.md) (configuration examples and load flow) · [config-keys.md](../../zh-cn/design/config-keys.md)
> (key catalogue, generated: type and default of every YAML key) · [security.md](security.md) ·
> [roadmap.md](../../zh-cn/design/roadmap.md)

> Translation base: docs/zh-cn/design/configuration.md (2026-12-01).

## 1. Two Stores, Three Kinds of Ownership

agentxx has two places where settings are persisted. Their responsibilities must stay separate so
that the same thing is not configurable in two places:

| Ownership | Location | What belongs there | Examples |
|---|---|---|---|
| **Distributable configuration** | YAML (`agentxx-config.yaml`, base + overlay) | Shared by a team or project, kept in version control, shipped with a deployment | model list and parameters, plugin list, permission mode and allow/deny lists, skill and memory file lists, session language (`language`), `data_dir` / `work_dir` |
| **Per-machine preference** | Settings database (`setting` table in `{data_dir}/sqlite/global.db`) | UI and experience items that only make sense for this machine or user | `tui.theme`, `tui.animationLevel`, `tui.logLevel`, `tui.tailThinking`, `tui.lang`, `tui.checkUpdateOnStartup` |
| **Runtime security state** | Memory (never persisted) | State that only lives until the process exits | access policy (root default and session overrides, toggled from the permission card, control commands, FFI or the client), remembered permission choices, queue pause state |

Rules:

- Same value needed on another machine → YAML; value that should differ per machine (UI, display
  habits) → settings database.
- Security authorization that must be confirmed again on every run → memory. Do **not** write it to
  the settings database, and do **not** write it to YAML as pre-authorized.
- Configuration that a plugin interprets itself → `plugin.list[].args` / `plugin.list[].config`; the
  plugin defines the meaning and the application forwards it unchanged.

Besides "where it is stored", there is a second dimension: **which process reads it** (the server
running the agent, or the client that only renders the UI) — see section 5.

## 2. Language: `language` vs `tui.lang`

They look similar but are different things; they were explicitly separated in 2026-10:

| Key | Location | Scope | Values |
|---|---|---|---|
| `language` | YAML | **Session and model prompt language** (agent side), process/session default | `zh-cn` / `en` (`auto` is not supported; empty or `auto` becomes `en`) |
| `tui.lang` | Settings database, `setting` table | **TUI display language** (per-machine preference) | `0=Auto` (follow the system) / `1=ZhCn` / `2=EnUs` |

Resolution order for the session language:

1. YAML sets `language` explicitly → it wins and the language sent by the client does not override
   it (`AgentConfig::languageExplicit`);
2. YAML does not set it → `WireHello.language` from the client (the TUI resolves it from `tui.lang`);
3. Neither → `en`.

The same rule applies to FFI: an explicit `language` in the configuration JSON counts as configured
(`FfiAgentRuntime::set_language` can still change it explicitly at runtime).

## 3. Merging and Overriding (base / overlay)

- Overlay: `agentxx-config.yaml` in the working directory (or the file given by `--config`) and the
  `.env` next to it;
- Base: the file with the same name in the overlay's `data_dir` directory (the system data directory
  `~/.agentxx/` when `data_dir` is not set);
- List sections always use `{overwrite: {mode: merge|replace, remove: [...]}, list: [...]}`:
  `merge` (default) merges by key and appends without duplicates, `replace` inherits nothing,
  `remove` drops base entries by identity;
- All other keys are scalar overrides or maps merged key by key; `.env` variables with the same name
  take the overlay value;
- Removed old keys (`models` / `plugins` / `use_model`) are no longer accepted: they are reported as
  unknown top-level keys and ignored; see the configuration chapter of [index.md](index.md).

**Never modify user files**: during loading, structural problems only produce warnings and in-memory
adaptation (unknown keys are reported, invalid values fall back to defaults). The loader does
not write a version number, does not migrate, does not rewrite the source file and does not create a
copy.

## 4. Validation

Validation results are reported as "key path + source file + severity (fatal / warning)":

- **Fatal**: the feature cannot work and the user cannot fix it at runtime (for example an explicit
  plugin path that does not exist, an explicit model without a usable API endpoint, an unparsable
  `--config` file, or persistence requested while `data_dir` is not writable);
- **Warning**: the value can fall back to a default and the process can keep running (unknown keys,
  invalid enum values taking the default, a missing directory when the feature can degrade).

Implementation details and the full list are in the configuration validation entries of
[roadmap.md](../../zh-cn/design/roadmap.md).

## 5. Configuration Ownership: Server / Client / Both

The same `agentxx-config.yaml` may be read by two processes: the **server** running the agent and
the **client** that only renders the UI. There is one rule:

> **Each setting is read only by the side that actually uses it.** Agent behavior (models, tools,
> permissions, resources, prompts) belongs entirely to the server; the client only reads its own UI
> preferences. The client does not decide which model is used and does not need a local model
> configuration just to connect.

| Run mode | Who runs | Which configuration it reads |
|---|---|---|
| `agentxx server` | server | everything (see 5.1) |
| `agentxx tui` / `cli` (no `--agent`) | one process, both sides | everything; UI preferences come from the local settings database |
| `agentxx jsonl` | server | everything (models + plugins + runtime resources) |
| `agentxx acp` | server | everything |
| `agentxx train` | server | only the model section (`model.use.train*`) |
| `agentxx tui` / `cli --agent <url>` | client | **only** `data_dir` (local UI preferences in `{data_dir}/sqlite/global.db`) and `plugin.list` entries whose `sides` allow client (`cli` reads no settings database, and ignores `data_dir` even when set) |

### 5.1 Keys by Side

| Owner | Keys | Note |
|---|---|---|
| server | `model.list`, `model.use.*`, `model.overwrite.*` | Models belong to the agent; the client neither knows nor sends them |
| server | `mcp.list` | MCP connections are opened by the agent |
| server | `skill.list`, `memory.list` | Prompt resources; relative paths resolve against the server working directory |
| server | `permission.mode`, `permission.whitelist`, `permission.blacklist` | Permission decisions happen on the agent side; the client only shows the request and mirrors the root default access policy |
| server | `subagent.enable`, `worktree.enable` | Tool assembly |
| server | `dev_mode` | Statistics and diagnostics collection, frozen at startup |
| server | `event.*`, `async_work.*` | Switches, budgets and concurrency limits of the event hub and background work; the client does not take part and does not know background work exists |
| server | `verify.check_level`, `verify.on_fail` | Level and failure handling of the checked-module runtime checks; see [verification.md](verification.md) §3. Only effective in builds with the compile switch on |
| server | `plugin.mount.policy` / `.list` / `.args` | Which plugins are mounted for the session |
| server | `work_dir` | Base for relative tool paths, child process working directory and permission lists; a remote client shows and picks files using `hello_ack.workDir` reported by the server |
| server | `language` | Session and prompt language; a remote client's UI language is `tui.lang` in its settings database |
| both | `data_dir` | Each process reads its own: the server stores session databases and indexes, the client only stores UI preferences in `sqlite/global.db` |
| both | `plugin.list` (with `sides` / `args` / `config`) | The same list; each process loads the entries its `sides` allow |

The plugin's own `plugin.yaml` also carries a `sides` list (see [plugins.md](plugins.md) §7): it
lists the sides the plugin itself serves. The config `plugin.list[].sides` is a list too (left
out = both sides are allowed), and the effective sides are the intersection of what the current
host supports, what the manifest declares and what the config declares: the config `sides` can
only narrow the set; it cannot load a plugin on a side the manifest does not list.

`.env` and `${VAR}` are expanded by each process from **its own** file (built-in variables
`AGENTXX_WORK_DIR` / `AGENTXX_EXEC_DIR` are also computed per process), so the same key may resolve to
different values on the two sides. Only `data_dir` and `plugin.list` really apply to both.

This table and the "owner" column of [config-keys.md](../../zh-cn/design/config-keys.md) share one source: the column is
generated and checked by the `config_keys` module (`keyOwnerOf` in
`agent/test/core/test_config_keys.cpp`); a new key without an owner makes that module fail.

### 5.2 Everything the Client Shows Comes from the Server

In remote mode (`--agent`), every display item that depends on server capabilities comes from Wire
messages, never from the local YAML:

| Display item | Source message |
|---|---|
| Model list / current model name | `hello_ack.models`, `model_info` (reply to `get_model`) |
| Session working directory / device id / peer plugin list | `workDir` / `deviceId` / `plugins` of `hello_ack` |
| MCP / skill / memory file lists | `append_component_info` (reply to `get_append_component_info`) |
| Access policy state | `permission_state` (root default `accessPolicy`), requests `permission.get_state` / `permission.set_access_policy` (with `sessionId` it queries or sets a session override) |
| Context usage | `context_stats` |

Switching models only happens on an explicit user action: the selection dialog sends `select_model`,
or `--model` is stored in `setPendingModel` and carried by the next `user_input.model`. The server
decides whether to accept it. Adding a model configuration (dialog) also asks the server to write the
**server's** YAML (`add_model`); the client writes nothing to disk.

### 5.3 Where a New Setting Goes

1. Affects agent behavior (models, tools, prompts, permissions, resource paths) → server only: put it
   in YAML, assemble it in `applyServerRuntimeConfig` in `agent/client/main.cpp`; client code must
   not read it.
2. Only affects the UI (theme, animation, log level, UI language, update check) → client only: put it
   in the settings database `{data_dir}/sqlite/global.db` under a `tui.*` key (see section 1).
3. Needed on both sides → either use an explicit routing field (`plugin.list[].sides`) or split it
   into two keys (session language `language` and UI language `tui.lang`). Do **not** give one key two
   meanings.

Implementation constraints for the remote client (`clientOnlyMode` in `agent/client/main.cpp`):

- it does not assemble models / MCP / skills / memory / permissions / subagents / worktree and does
  not set `work_dir`;
- it does not call `validateStartupConfig` — there is no server configuration to validate, so a remote
  client needs no local model configuration;
- `--dump-config` / `--dump-diagnostics` export only what this process really reads and state that the
  rest is on the server.

### 5.4 FFI Configuration Keys Share One Mapping

The `config_json` / `model_json` passed to `agentxx_ffi_create` by an embedding application read the
same agent-side settings (data directory, working directory, language, permissions, skills, memory,
MCP, plugins, model entries). Their key names and value rules live in one table in
`agent/lib/include/agentxx/agent/config_map.h`:

- yaml: snake_case keys plus sections (`permission.mode`, `skill.list`, `model.list[].base_url`);
- FFI: camelCase aliases and a flat shape (`permissionMode`, `skills`, `model_json.baseUrl`).

To add or rename a key both sides accept, change that table first, then wire it into
`client/src/config_loader_sections.cpp` (yaml) and `ffi_runtime.cpp` (FFI) in each format. Keys that
belong to FFI only (`clientPlugins`, `syncTailCount`, `interruptTimeoutSec`, ...) stay in
`ffi_runtime.cpp`.
