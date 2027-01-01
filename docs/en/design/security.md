# Security Responsibilities and Boundaries

> Related: [index.md](index.md) (architecture) · [plugins.md](plugins.md) (plugin system) ·
> [roadmap.md](../../zh-cn/design/roadmap.md) (implementation status)
>
> This page explains what the permission system of agentxx **can** and **cannot** enforce, and lists
> the known coverage boundaries. Review expectations for security-related changes are in
> `agent/lib/AGENTS.md`.

> Translation base: docs/zh-cn/design/security.md (2026-12-01).

## 1. Three Basic Statements

### 1.1 The Permission System Constrains Runtime Actions Started by the Model Through Tools

The permission middleware (`agent/lib/src/middlewares/permission.cpp`) checks the target before a
tool call actually runs:

- it only applies to **tool calls produced by the model** (the `ToolcallWrapNode` path);
- it checks the target arguments declared by the tool (path / text), not process behavior;
- operations a human performs in the terminal, internal paths called directly by the application,
  and direct calls from widgets or plugins do not go through it.

The permission system is therefore a **confirmation and reminder mechanism between the human and the
model**, not a process isolation mechanism.

### 1.2 Plugins Have the Same Rights as the Application and Bypass the Permission System

A plugin is native C++ code loaded into the **same process** as a dynamic library:

- loading a plugin means trusting all of its code; it has the same file, network and process rights
  as agentxx itself;
- a plugin can read any file, open any network connection and start any process; the permission
  middleware cannot stop it;
- the permission declaration a plugin registers for its own tools (`agentxx.agent.permission`
  interface table) is only a **convention** for "which arguments are constrained targets": declared
  tools go through the permission check, undeclared tools are allowed directly;
- plugin paths must therefore come **only** from explicit user configuration (`plugin.list[].path`).
  Do not load dynamic libraries from untrusted sources.

### 1.3 Permission Checking Is Not Isolation; Only a Sandbox or System Boundary Provides It

Path rules, workspace isolation and three-state path checks all operate on the "target string of a
tool call". They are **correctness** measures:

- they cannot limit the resources the process can actually reach (indirect access inside a tool, the
  behavior of a child process, ...);
- real isolation needs an operating-system boundary (Linux bubblewrap / Landlock, macOS Seatbelt,
  ...). Such optional execution backends are not implemented yet; see "future plans" in
  [roadmap.md](../../zh-cn/design/roadmap.md).

**Do not deploy these permission rules as a security boundary.** When running untrusted content or a
multi-user environment, use a container, a separate system account or a virtual machine around it.

## 2. Current Coverage of the Permission System

### 2.1 Decision Order

A single-target decision (`PermissionMiddlewareHandle::explainTarget`) runs in this order:

1. **worktree session isolation**: a session bound to a worktree rejects writes to the main checkout
   subtree (reads are not restricted);
2. **explicit configuration deny** (`permission.blacklist` / `permissionDenyPaths`): always denied and
   never asked, whatever the effective access policy of the session is;
3. **session effective access policy is `allow`**: allowed, the rule table does not take part;
4. **rule table match**: longest prefix match (`permission.whitelist`, remembered choices, working
   directory rules);
5. **fallback**: `noRuleOperator` (decided by `permission.mode`: `ask`/`all_ask` → ask, `pass` →
   allow, `deny` → deny);
6. **session effective access policy is `deny`**: when step 5 still asks, turn it into deny.

The access policy `AccessPolicy` is `ask` / `allow` / `deny`, resolved per session: the session's own
override → its creator session's override → ... → the root default. Permission state (rule tables,
permission mode, root default access policy and session overrides) is one copy per root agent and
shared by the sessions and derived agents under it (`PermissionGroupState`); independent permission
control means a separate root agent.

When the policy is `ask` and an ask is needed, the `agentxx.agent.interrupt` feature point chain is
consulted first: an implementation answering `allow` / `deny` decides the ask directly (no rule is
written, no bus request is sent); without a decision the ask goes through the session bus to the UI.

The default `permission.mode` is `ask`, which means "reads and writes inside the current session
working directory are allowed, other paths ask the user".

**Reason reporting** (`PermissionReason`): every step also produces a reason (workspace isolation /
configuration deny / access policy allow (`AccessAllow`) / access policy deny (`AccessDeny`) / rule hit /
default / unresolved) together with the matching
rule and target. Logs and denial text share the same explanation (a denial looks like
`[Permission denied] blocked by configuration deny rule [target: ...]`), so the same path is not
explained differently in two places.

**Target re-check before execution** (`service.permission.reverify`): during the decision the
middleware records the approved target set per (tool name, `tool_call_id`). Before the tool body
starts, the final arguments are resolved again with the same rules and compared; a mismatch refuses
execution (`[Permission denied] permission target changed between check and execution (...)`). This
is a pure check and does not ask the user again; it guarantees "what was approved is what runs".

### 2.2 Known Coverage Boundaries

| Boundary | Current state | Note |
|---|---|---|
| Symbolic links | Link targets are not resolved | Decisions use the lexically normalized path; a link inside an allowed directory that points to a denied directory is followed on access. There is a TODO in the code; see "future plans" in roadmap. |
| Command execution | No path targets declared | `agentxx_execute_bash_command` / `agentxx_execute_windows_command` do not ask for permission (a command cannot be mapped reliably to a single path target). A command can read and write files, use the network and start any process. |
| Outbound network | No unified policy | There is no outbound category and no blocking of private networks; plugins (websearch, MCP, RAG) connect to addresses from their own configuration. Treat URLs in configuration as trusted input. |
| Device capture | No target declaration | Screen capture / desktop control plugins run as soon as they are called. |
| Attachments | URLs are not fetched proactively | The application only reads **local path** attachments (with size limits); `http(s)://` URLs are passed to the model provider unchanged and fetched by the provider. |
| Plugins | No restriction at all | See §1.2. |

### 2.3 Current Tool Permission Declarations

Tools that declare permission targets (and therefore go through the check):

- the 9 tools of the `agentxx_filesystem` plugin (path targets):
  - read scope: `list` / `read` (target `path`), `glob` / `grep` (target `file_patterns`; the
    declared target is the pattern argument, and the resulting paths are checked one by one before
    reading)
  - write scope: `write` / `edit` / `remove` (target `path`), `move` / `copy` (target `src`; the other
    target `dst` is checked one by one in read-only mode inside the tool before anything moves)

Tools without a declaration (allowed directly):

- `agentxx_execute_command` (command execution, see the table above);
- `agentxx_websearch`, `agentxx_rag_search` (no text target declared);
- device plugins such as screen capture / desktop control / system monitor;
- other third-party plugin tools.

Batched queries across the boundary: plugin tools with pattern or prefix arguments (glob / grep /
list, ...) can call `check_paths` of `agentxx.agent.permission` to check the **enumerated actual
paths** one by one with three states (`DENY` / `ALLOW` / `ASK`), keeping only paths that are
explicitly allowed or already approved. This prevents patterns such as `**` from bypassing deny rules
on nested directories.

## 3. Semantics of Security-Related Configuration

| Setting | Location | Meaning |
|---|---|---|
| `permission.mode` | YAML | Default action when no rule matches (ask / all_ask / pass / deny). |
| `permission.whitelist.list` | YAML | Paths that are always allowed (longest prefix match, `*` supported). |
| `permission.blacklist.list` | YAML | Paths that are always denied; it **takes priority over access policy `allow`** and is meant for directories that must never be touched. |
| `worktree.enable` | YAML | When enabled the model can create git worktrees; once bound, writes are limited to that worktree subtree. |
| `plugin.list[].path` | YAML | Plugin dynamic library path: **loading means trusting**. Configure only plugins you verified yourself. |
| Access policy | runtime (memory) | Root default (permission card, client or command) and session overrides (creation request, command or FFI); it disappears when the process exits and is never persisted. |
| Remembered choices | runtime (memory) | The same target is not asked again during this run; nothing is written to disk, so a restart asks again. |

The working directory (`work_dir`) is both the default allowed range for permission decisions and the
base for resolving relative paths, so it defines "which paths belong to the normal workspace of this
session".

## 4. Recommendations

1. Run the agent in a restricted account or a container. Treat it as a "developer assistant with local
   rights", not as a process inside a sandbox.
2. Use `permission.blacklist` to exclude credential directories explicitly (`~/.ssh`, `~/.aws`, cloud
   provider configuration directories, ...).
3. Load only plugins you compiled or reviewed yourself; keep the paths in `plugin.list` inside a
   controlled directory.
4. Use worktree mode for long tasks so that writes from multiple sessions stay isolated.
5. Do not put long-lived keys into prompts, context files or skills: they end up in model requests.
6. Outbound network access is decided by the tool and plugin that is called. If the deployment needs
   restrictions, enforce them in the network layer (proxy, firewall, container network policy).
