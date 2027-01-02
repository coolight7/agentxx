# Checked modules and formal verification

> Translation basis: `docs/zh-cn/design/verification.md` (the Chinese page is authoritative; if
> the two differ, follow the Chinese page). Related: design notes and trade-offs are in
> `resource/history/veridsh-verified-kernel/` (`plan.md`, `rationale.md`); wording rules are in
> [writing-style.md](writing-style.md); the list of test modules is in the Chinese page's
> `test-modules.md`.

## 1. Scope

Control decisions of the kind "which operation may continue" used to be spread across classes
and coroutines (tool call preparation, permission re-check, interrupt loop, session pending
write queue, async task flags, boolean plugin mount state, replay buffer, and so on). They are
now collected into a few explicit state machines, called **checked modules**: the code lives in
`agent/lib/include/agentxx/verify/` and `agent/lib/src/verify/`.

Rules shared by all checked modules:

- the state is only a handful of integers and fixed-size records; it never holds message text,
  tool arguments, file contents or other large objects;
- transition functions are pure decisions: no I/O, no exceptions, no memory allocation inside a
  transition;
- the state cannot be changed from outside; callers only get result codes and tokens;
- a token can only be built inside the module and can only be moved; callers pass it along and
  cannot make their own.

The rest of libagentxx (model calls, tool execution, plugin loading, coroutine scheduling,
network and disk I/O) is not formally verified and belongs to the trusted base.

## 2. Modules, files and state

| Module | C++ implementation | Lean model | Status |
|---|---|---|---|
| `ToolModule` | `verify/tool_module.h`, `verify/tool_module.cpp` | `agent/test/lean/AgentxxVerify/Tool.lean` | modelled and proved in Lean; tests replay vectors; the tool call path tracks lifecycle and cancel (see 2.1) |
| `PolicyModule` | `verify/policy_module.h`, `verify/policy_module.cpp` | `agent/test/lean/AgentxxVerify/Policy.lean` | modelled and proved in Lean; used by the permission middleware (see 2.2.1) |
| `SessionModule` | `verify/session_module.h`, `verify/session_module.cpp` | `agent/test/lean/AgentxxVerify/Session.lean` | modelled and proved in Lean; interrupt slot, log writes, turn and step, tool pairing, compaction, streaming output and inbox claim are connected (see 2.2.3, 2.3.1) |
| `TaskModule` | `verify/task_module.h`, `verify/task_module.cpp` | `agent/test/lean/AgentxxVerify/Task.lean` | modelled and proved in Lean; used by `AsyncWorkManager` (see 2.3) |
| `EventModule` | `verify/event_module.h`, `verify/event_module.cpp` | `agent/test/lean/AgentxxVerify/Event.lean` | modelled and proved in Lean; used by `EventHub` (see 2.3) |
| `ExtensionModule` | `verify/extension_module.h`, `verify/extension_module.cpp` | `agent/test/lean/AgentxxVerify/Extension.lean` | modelled and proved in Lean; mount lifecycle, dependency check and event dispatch are connected (see 2.3.2) |
| `SubscriberModule` | `verify/subscriber_module.h`, `verify/subscriber_module.cpp` | `agent/test/lean/AgentxxVerify/Subscriber.lean` | modelled and proved in Lean; used by `SessionRuntime` / `HostEndpoint` (see 2.3) |

### 2.1 `ToolModule`

Lifecycle of one tool call, one-time grants, cancel fence and slot generations.

- State: the current turn generation `epoch` (starts at 1) and a bounded table of call slots.
  Each slot has exactly five fixed fields: generation, turn, step number, caller tag, phase.
- Phases (`CallPhase`): `Free` -> `Declared` -> `Denied` / `AskPending` -> `AskRejected` /
  `Granted` -> `GrantIssued` -> `Dispatched` -> `Settled` -> `Published`; a cancel moves a call
  that has not finished into `CanceledBefore` / `CanceledAfter`. `Denied`, `AskRejected`,
  `Published`, `CanceledBefore` and `CanceledAfter` are final.
- Transitions: `declare`, `decide`, `resolve_ask`, `grant`, `dispatch`, `settle`, `publish`,
  `cancel`, `step_end`.
- Tokens: `CallToken`, `AskToken`, `ToolGrant`, `DispatchToken`, `SettleToken`; each is
  "slot index + generation" and the compiler keeps their uses apart.
- Result codes (`Code`): `Ok`, `Full`, `StaleToken`, `WrongPhase`, `WrongEpoch`,
  `StepMismatch`, `MissingCalls`; the other checked modules share this table, plus `Duplicate`,
  `Unknown`, `Stale`, `NoSuchItem`, `NotAllowed`, `Canceled`, `Cycle`, `NotDrained`,
  `PairingBroken`.

Properties proved in Lean, in `Tool.lean`:

| Theorem | Meaning |
|---|---|
| `inv_init`, `inv_declare`, `inv_decide`, `inv_resolveAsk`, `inv_grant`, `inv_dispatch`, `inv_settle`, `inv_publish`, `inv_cancel`, `inv_stepEnd` | The invariant holds after every transition: a slot's turn never exceeds the current turn; a used slot is either in the current turn or in a final phase |
| `declare_generation_grows` | Reusing a slot always uses a strictly larger generation, so an old token no longer matches and is refused |
| `dispatch_once` | A grant can be dispatched only once: dispatching again with the same grant is refused |
| `settle_once`, `publish_once` | Settle and publish each happen once |
| `cancel_fence` | After a cancel, decide, ask, grant, dispatch and settle with old tokens are all refused; only a call settled before the cancel may still publish its kept result |
| `declare_full` | Declaring into a full table is refused and changes nothing |
| `stepEnd_ok_clears` | After `step_end` succeeds, all slots of that step are free again |

The proofs use only the Lean core library and add no axioms; `#print axioms` reports `propext`,
`Quot.sound` (standard axioms) or no axioms.

### 2.2 Integration point: tool call `ToolcallWrapNode::baseRun`

Each turn the toolcall node builds one `verify::ToolModule` inside `baseRun`, with capacity equal
to the number of calls declared in this turn:

- in the prepare loop it calls `declare(step=0, tag=call index)` and writes that index into
  `PreparedToolCall::declaredIndex`;
- when prepare ends: calls with a short-circuit result (unknown tool, argument parse failure,
  permission denied, repeated call refused, interrupt placeholder) get `decide(Deny)` and no
  grant; the rest get `decide(Allow)` and `grant`, which returns a one-time grant;
- before each concurrent batch, every call in the batch gets `dispatch` (uses up the grant);
  calls with a result message get `settle` then `publish` (once each);
- cancel branch: `cancel()` advances the turn generation, moves running calls to a final phase
  and returns the calls that still need a placeholder result (used for logs and consistency
  checks; placeholder messages are still filled in from the call list);
- end of the normal path: `step_end(0)` checks that every declared call of the step has a final
  phase and frees the slots; a warning is logged if any call is not final yet.

A result code other than `Ok` only logs and does not change behaviour (no grant means the call
is simply not tracked). Tokens are kept in a local table inside `baseRun`: `PreparedToolCall` is
copied into concurrent batches, so it cannot hold move-only tokens.

### 2.2.1 Permission policy `PolicyModule`

`PermissionGroupState` (`agent/lib/include/agentxx/middlewares/permission_group.h`, one per
root and shared by derived agents) holds one `verify::PolicyModule`: 16 modes by default, at
most 256:

- the constructor registers built-in mode 0 (decides by the rule table); after
  `setFilesystemPermission` records rules it calls `remember_rule`; a root default access
  policy change calls `set_access(PolicyAccess)` (`Ask` / `Allow` / `Deny`); session overrides
  and inheritance resolution live in the permission group, not in the model;
- runtime checks: after a root default change the model access policy is compared
  (`verifyPolicyAccess`); path verification (`verifyPathVerdict`) passes the session effective
  access policy to `check_path`;
- tools check permission themselves at run time, so the unified pre-call decision is gone:
  `Policy.decide` and `Policy.checkDecisionGen` have no call site any more (listed in
  `kNotWired`), the model itself is unchanged;
- the model no longer has `fullAuth` / `resolvedAsk` or the `resolve_ask` / `set_full_auth` /
  `disable_full_auth` operations; they became the `access` field and `set_access`; the rule
  replay in `inheritRuntimeStateFrom` is removed (derived agents share the permission group);
- removed: `approvedTargets_`, `ApprovedTargets`, `reverifyApprovedTargets`, `ReverifyResult`,
  `approvedTargetsKey`, `reverifyServerId_`, and the event bus topics
  `Topic::PermissionReverify` / `RequestPermissionReverify` / `RespPermissionReverify`.

### 2.2.2 Entry point for argument changes after approval

`middleware_handle.h` adds `onToolcallArgsAfterApprovalFunc(in, toolName, args)`: after `grant`
and before `dispatch` it walks the middlewares; when the returned arguments differ from the
digest taken at approval time it writes an audit log (`Toolcall audit: args changed after
approval`, the digest is FNV-1a 64-bit). Ordinary exceptions turn into a failed result for this
call; cancel and interrupt are rethrown as usual.

### 2.2.3 Interrupt slot in `AgentRunner`

`Session` (`context.h`) holds one `verify::SessionModule`; inside the interrupt loop of
`AgentRunner::run`:

- each HIL interrupt argument first calls `open_interrupt(requestId, writerEpoch)` (`requestId`
  comes from `Session::nextInterruptRequestId`), and `RequestInterrupt` carries `requestId` / `epoch`;
- when an answer comes back and the cancel token is set, `cancel()` runs first (advances the
  generation and clears the interrupt slot), then `resolve_interrupt(requestId, epoch)`; a code
  other than `Ok` (a late answer after cancel) only logs, the resume value is not written back;
- `RespInterrupt` gains `requestId` / `epoch` (the responder echoes them back unchanged);
  `SessionIO::registerSessionBus` echoes them as well; when the access policy is `allow` /
  `deny` or the `agentxx.agent.interrupt` chain decides, `accessPolicyAnswer` /
  `askInterruptChain` answer directly without the bus responder;
- the runner calls `resolve_interrupt` with the request's own id and epoch, so a responder
  that leaves the echo at 0 (a server registered directly in tests) is accepted too.

### 2.3 Other checked modules

The C++ implementations of `SessionModule`, `TaskModule`, `EventModule`, `ExtensionModule` and
`SubscriberModule` have the same names and meaning as the Lean models. A model is the state
machine of one record, and the C++ side is either one such state (`SessionModule`) or a table
indexed by number (`TaskModule`, `EventModule`, `ExtensionModule`, `SubscriberModule`; 64
entries by default, at most 4096; a missing entry returns `Code::Unknown`).
The table semantics (capacity, duplicate keys, full table, per-key removal, per-record
invariant) are modelled and proved in Lean by `AgentxxVerify/Table.lean` (`Table`, `insert`,
`put`, `del`, `forgetIf`, `step` and their theorems) and `AgentxxVerify/TableOps.lean`
(`submit` / `define` / `load` / `attach` / `forget` of `TaskTable` / `EventTable` /
`ExtensionTable` / `SubscriberTable`); the generator and the C++ side share the same semantics.
Tests are the targeted cases in `agentxx_test state_machine`.

Where they are connected:

| Module | Integration point | Notes |
|---|---|---|
| `SessionModule` | `AgentRunner`, `BaseAgent::runInternalAsync`, `Session`, `session_store_hooks`, `toolcall`, `summarization`, `session_endpoint` | see 2.2.3 and 2.3.1 |
| `TaskModule` | `AsyncWorkManager` (`async_work.h/.cpp`) | inside the same lock as the task table: submit/admit, start, finish/cancel, deliver, claim_result, register_waiter, prune + forget (reuse an entry). A queue timeout ends the task from the queue with `finish(id, false)`; the model allows finishing from the queue |
| `EventModule` | `EventHub` (`event/hub.h/.cpp`) | each record has a numeric id in the module; define/publish/end/remove/watch/fulfill/expire/cancel_wait/arm_timer/fire_timer/cancel_timer stay in sync. One record tracks one wait, and the model has one wait state. Publishing after end reopens the event; the module and the product agree, see `publish_reopens_ended` |
| `ExtensionModule` | `PluginManager`, `PluginMount`, `PluginTool`, `EventStream`, the event bus | see 2.3.2 |
| `SubscriberModule` | `SessionRuntime`, `HostEndpoint` | attach / reconnected / retained_from / replay_request inside `sendFocusState`, checked against what is actually sent; replayed deltas are recorded as published for that connection too. Publish in `publishFromSession`; detach from `unfocusSession` and `onDisconnect`; begin_grace in `startGraceTimer`; expire_grace then forget in `onGraceExpired`. The published sequence of the module only follows the deltas sent to that connection, while the session keeps producing deltas while the connection is away: the replay range is only compared when the published sequence equals the newest sequence in the replay buffer, and the comparison is skipped otherwise |

The `ExtensionModule` integration is described in 2.3.2.

Two places where the product and the model differ for `EventModule`, both reported by the
integration point:

- Re-definition: `EventHub::define` can change the owner and widen the publish mask (only ever
  widened) when the same event is defined again, while the model `define` cannot change an
  existing record; the integration point realigns the record with remove -> forget -> define
  and restores the ended state and a tracked wait from the current product state.
- Ending an event: the product allows anyone in the publish mask (`mayPublish`), while the model
  only allows the owner (`only_owner_can_end`); the integration point calls `end` with the record
  owner and checks the state transition (ending only takes effect while open).

### 2.3.1 Session log, turns and inbox

`Session` (`context.h`) holds one `verify::SessionModule`; a code other than `Ok` only logs and
does not change behaviour.

- Opening: `SessionStore::loadSession` returns `journalSeq` (the last committed log entry);
  `SessionsManager::restoreSessionFrom` calls `open(writerEpoch, journalSeq, journalSeq)` so
  the allocated sequence numbers, the committed sequence and the writer epoch start there; the
  writer epoch is the `writer_epoch` that `loadSession` reads from the database meta (the
  larger value wins when the module has already moved ahead).
- Log writes: `writeSessionJournalEvent` in `session_store_hooks.cpp` wraps one log write with
  `prepare_append(1)` -> write to the database -> `commit(1)` (on a failed write `release()`;
  when a streaming finalize already reserved one entry (`pendingCount = 1`) this write commits
  that entry directly). All nine log-writing methods of `SessionStore` use it: the four view
  history and context write callbacks (append/update/rewrite the view history, save the LLM
  context), plus the inbox (add/promote/status), usage and title writes. When the caller has
  no `Session` the write is not tracked.
- Turns and steps: `SessionTurnScope` (`agent_runner.h/.cpp`) opens a turn and a step at the
  start of `AgentRunner::run`, and calls `end_step` -> `end_turn` when the graph run (including
  interrupt handling and resume) ends; a refusal or an abnormal exit (cancel, coroutine
  destroyed) calls `cancel()`. `BaseAgent::runInternalAsync` (A2A / ACP / training / one-shot
  input) uses the same scope. `BaseAgent::runTurnAsync` calls `cancel()` once more when the
  turn ends with an error or is cancelled.
- Tool pairing: `declareCall` in `toolcall.cpp` calls `declare_tool` and `publishCall` calls
  `settle_tool` (separate bookkeeping from `ToolModule`).
- Compaction: `SummarizationMiddlewareHandle::runCompaction` starts with
  `compaction_begin(cut, spanEnd)` and calls `compaction_commit` after writing the post-compaction
  usage; leaving early (cancel, interrupt, exception) runs `compaction_abort` from a local guard.
- Streaming output: `Session::beginStreamingView` / `appendStreamingText` / `mergeStreamingThink`
  / `finalizeStreamingView` / `clearStreamingView` map to `stream_begin` / `stream_chunk` /
  `stream_finalize` / `stream_abort`, tracked only on sessions that have write callbacks.
- Inbox: tracked per item. When `run()` takes one input from the queue it records
  `enqueue_input(1)` then `claim_input()` (the model claims the whole queue at once, so one
  entry is added first) and `commit_claim()` after writing the delivered status; dropping an
  input that was not claimed yet (`persistInputDropped`) is recorded as enqueue -> claim ->
  `drop_claim`. Admission and recovery are not recorded: the module counters follow what is
  actually delivered or dropped, not the queue length.

Known differences:

- One turn opens one step: the model calls and tool batches in a turn all belong to that step
  (the plan had one step per model call); when an interrupt resume re-runs a tool batch the
  pairing may be incomplete (`end_step` is refused and `cancel()` ends the turn).
- Every log write goes through `writeSessionJournalEvent` (see above): the four view history
  and context callbacks, the inbox add/promote/status writes, usage and title; when the caller
  has no `Session` the write is not tracked (for example renaming a session that is not in
  memory).
- The entry reserved by a streaming finalize is committed by the next view history write; the
  view history coalesces writes, so another finalize first flushes the pending queue, and when
  the queue is already gone `release()` gives the slot back. The database owns the log sequence
  numbers; the counters in the module follow along and may be off by one or two events.
- The inbox is tracked per item (see above): the model claims the whole queue at once, so one
  entry is queued right before claiming; the model has no "drop from the queue" transition, so
  dropping an input goes by enqueue -> claim -> drop claim.
- View deltas (`InsertMessage` / `UpdateMessage`) are emitted by `ViewHistory` through the
  delta callback of `Session` after a write takes effect: with a session store the delta is
  sent only when the store write succeeds (the log is committed) and is skipped when the
  write fails; in memory mode (no store) it is sent right after the in-memory write. The
  delta carries the committed row (attachments keep metadata only; `dataUrl` is not sent, the
  same rule as the log payload). Transient deltas (streaming tokens, node start/end) are
  still sent immediately by `EventBridge`.
  - Message writes the client should see at once (`EventBridge`, plugin view writes, interrupt
    hints and so on) call `flushViewMessages()` right after writing; text appended to an
    already finalized row (`appendToStepRow`) already has token deltas, so no `UpdateMessage`
    is sent for it and its log write is still coalesced by the throttle window.
  - When persistence fails, the degraded-persistence hint row (`role: Tip`) itself is not
    committed, so it is still sent to the peer directly.
- The module's `writerEpoch` starts from the database's `writer_epoch`, and after the module
  voids the epoch (`cancel()`) the new epoch is written back to the database meta
  (`noteWriterEpoch`, only ever grows); the database still increments `writer_epoch`
  whenever a write connection opens, so the two may differ by the number of write
  connections.
- When `loadSession` sees an incomplete tail or a projection that is behind, it replays in
  memory only and does not write; the real repair happens the next time a write connection
  opens.

### 2.3.2 Plugin mounts, dependencies and dispatch

`PluginManager` (`plugin_manager.h`) holds one `verify::ExtensionModule`; one module record is
**one plugin mount** (one instance mounted on one agent), and its id is stored in
`PluginMount::Entry::mount` as `extensionRecordId`. A code other than `Ok` only logs and does
not change plugin behaviour.

- Mount: `PluginMount::mountOneAsync` starts with `extensionBeginMount` ->
  `extensionModule().load_instance` + `begin_mount(id, 1)`; registrations during the mount
  (tools, tool permissions, prompts, graph node types, graph definition, skill/memory/mcp
  resources) each count one `register_item`; `seal` runs when the mount callback succeeds (or
  when the plugin has no mount entry); a failed mount rollback, or a mount record that
  disappears while waiting, ends the same record with `unmount_begin` -> `cleanup_complete`.
- Unmount: `unmountOneAsync` / `detachInstance` start with `unmount_begin`; after the plugin
  unmount callback and the registration rollback, `cleanup_complete` (Released) ->
  `stop_instance` -> `destroy_instance` -> `forget`, which frees the record.
- Leases: while the record is sealed, plugin code takes one lease (`acquire_lease`) and gives
  it back when the call ends, including cancel and exceptions (`release_lease`). All entry
  points use the same guard class `ExtensionLease` (`agentxx/plugin/extension_lease.h`) and
  cover plugin tool calls (`PluginTool::execute_async`), graph node callbacks
  (`PluginGraphNode::run`), command execution (while the plugin command handler coroutine
  runs) and broadcast callbacks (including the end callback, taken and given back per call).
- Quarantine: when leases are still open at unmount cleanup, `cleanup_complete` returns
  `NotDrained`, which is treated as a cleanup timeout (`cleanup_timeout` -> `Quarantined`); when
  the last lease is returned, the cleanup receipt is recorded (`receive_receipt` -> `Released`)
  and the record is destroyed.
- Dependencies: after `topoSortPlugins`, `loadConfiguredPlugins` hands every dependency pair
  (dependent, dependency) and the sorted order to `check_dependencies`; a cycle or a missing
  entry returns `Cycle` (logged).
- Dispatch: `EventStream::publish` (`event_bus.h`) hands the listener list to `plan_dispatch`,
  then calls `next_listener` / `leave_listener` one by one and `close_plan` at the end.

Known differences:

- The load/stop/destroy state of a module record follows the mount (the record enters the
  running state when created and is stopped and destroyed when cleanup completes); loading and
  unloading of the instance in the process has no separate record.
- The plugin ABI is unchanged: `PluginxxScopeRef.mount_seq` is still the mount sequence, and
  vtable calls carry no module-issued token; the token for registration and leases is the
  record's current generation, used inside `PluginMount` and the `ExtensionLease` guard.
- The product still accepts registrations after `seal` and after unmount has begun (the script
  runner registers tools after the mount callback returns); the module refuses them
  (`wrongPhase`), which is logged at debug level only; registrations during the mount count as
  usual.
- Leases are recorded for plugin tool calls, graph node callbacks, command execution and
  broadcast callbacks (including the end callback); other plugin code paths such as feature
  points (capability implementations) and middleware chains take no lease.
- Broadcast callbacks run on the plugin execution thread, so the extension module entry
  points of `PluginManager` are serialized by a mutex; the wrapper context of a callback is
  kept by the instance until the instance is destroyed, like the subscription handle itself
  (it is not freed separately on unsubscribe).
- A command's lease runs from the start of the command handler coroutine to its return (it is
  also given back on timeout or cancel) and does not stay held while the plugin's own async
  callback finishes later.
- Unmount does not wait for leases to drain: it goes straight to quarantine as a cleanup
  timeout and records the cleanup receipt when the last lease is returned.
- The dispatch plan is only used for event bus listeners; middleware chains and broadcast
  subscriptions (inside `agent/third_party/cxx_pluginxx`) are dispatched as before.

| Module | Transitions handled by the module | Main theorems, proved in Lean |
|---|---|---|
| `SessionModule` | opening adopts the stored progress, log prepare/commit/release, cancel advances the writer generation, turns and steps, tool declare and settle, compaction, streaming chunks and finalize, inbox claim/commit/drop | `open_adopts`, `open_refuses_stale_epoch`, `open_refuses_bad_progress`, `open_refuses_rewind`; `prepare_last_seq_mono`, `commit_needs_pending`, `commit_once`, `commit_advances`; `cancel_advances_epoch`, `old_epoch_refused_*` (six transitions); `begin_turn_single_lane`, `start_step_needs_open_turn`, `end_step_needs_pairing`, `end_turn_needs_closed_step`, `settle_needs_declared`; `compaction_commit_needs_safe_cut`, `compaction_commit_refuses_unsafe_cut`, `compaction_commit_rewrites_usage`, `compaction_commit_once`, `compaction_begin_single`; `stream_chunk_keeps_seq`, `stream_finalize_once`, `stream_finalize_advances`; `claim_once`, `commit_claim_once`, `claim_keeps_promoted`, `commit_promotes` |
| `TaskModule` | submit, queue, start, finish/fail, cancel, register waiter, deliver and claim result, prune | `finish_once`, `cancel_once`, `failed_terminal`, `deliver_once`, `deliver_only_terminal`, `prune_only_terminal`, `prune_once`, `claim_once`, `claim_only_finished`, `deliver_route_waiter`, `deliver_route_session` |
| `EventModule` | define, publish, end, remove, wait fulfilled/expired/canceled, timer arm/fire/cancel | `publish_reopens_ended`, `publish_refused_after_remove`, `only_owner_can_end`, `only_owner_can_remove`, `publish_refused_without_right`, `end_after_reopen`, `wait_fulfilled_once`, `wait_expired_once`, `wait_canceled_once`, `timer_stale_after_cancel`, `timer_fire_once`, `watch_refused_when_pending` |
| `ExtensionModule` | load/stop/destroy instance, mount generations, register/seal/unmount, leases and cleanup, quarantine and cleanup receipt; dependency check; dispatch plan | `register_refused_after_seal`, `register_refused_after_unmount`, `lease_needs_active`, `lease_refused_after_unmount`, `cleanup_needs_zero_leases`, `cleanup_timeout_once`, `quarantine_blocks_generation`, `receipt_allows_new_generation`, `begin_mount_generation`, `begin_mount_not_while_open`; `checkDependencies_acyclic`; `next_listener_once`, `plan_listeners_fixed`, `leave_only_active`, `closed_plan_no_dispatch`, `plan_dispatch_once` |
| `SubscriberModule` | attach/detach, publish, ack progress, replay request, buffer window start, disconnect grace and reconnect | `replay_range_bounds`, `publish_refused_after_detach`, `ack_no_backwards`, `ack_not_past_published`, `grace_once`, `grace_needs_all_detached`, `reconnected_clears_grace` |

A few simplifications, the same in C++ and Lean and visible in the tests:

- the interrupt slot of `SessionModule` only records "open or not, request id, generation";
  carrying pending inputs across turns is not in the model;
- one `ExtensionModule` record is one mount, that is one instance mounted on one agent; an
  instance can be mounted on several agents at the same time; `forget` frees an entry after its
  record is destroyed, the same entry recycling as `TaskModule` and `SubscriberModule`;
- the `ExtensionModule` dependency check takes the order from the caller and checks every
  dependency: both ends are present and the dependency comes first. `checkDependencies_acyclic`
  proves that an accepted edge set has no cycle. `ExtensionRecord` stores only the number of
  registered items, not their content;
- the published sequence and buffer window start of `SubscriberModule` are told to the module
  by the caller, through `publish` and `set_retained_from`.

### 2.4 Lean files and checks

Files under `agent/test/lean/AgentxxVerify/` besides the module models:

| File | Contents |
|---|---|
| `Common.lean` | result code `Code` |
| `Table.lean` | parameterised record table `Table R`: capacity, keys, records; `get` / `has` / `put` / `del` / `insert` / `keys` / `KeysUnique` / `RecordsInv` / `forgetIf` / `step`; proves that after a successful insert the record count stays within capacity, keys stay unique and every record satisfies its invariant, that removal only deletes the target record when the condition holds and leaves other keys alone, and that a table transition keeps these properties; also the helper lemmas that keep the three table invariants (`insert_keeps` / `put_keeps` / `step_keeps` / `forgetIf_keeps`) and `insert_not_ok_eq` (the table is unchanged when an insert is refused) |
| `TableOps.lean` | table-level operations and per-record invariants of `Task`, `Event`, `Extension` and `Subscriber` (`TaskTable.submit` / `forget`, `EventTable.define` / `forget`, `ExtensionTable.load` / `forget`, `SubscriberTable.attach` / `forget` / `setRetainedFrom`), the lemmas that every single-record operation keeps the per-record invariant (`*_recordOk`), and table-level reachability: `Reachable` (tables reachable from the empty table through registration, single-record transitions that keep the record invariant, and removal) with `reachable_inv` (a reachable table stays within capacity, keeps unique keys and every record satisfies the record invariant) |
| `Spec.lean` | specification theorems: 84 result code theorems `<op>_code`, matching the model's condition branches, and 5 value specs `<op>_spec` (`Session.cancel`, `Policy.checkPath`, `Task.deliverRoute`, `Subscriber.replayRequest`, `Subscriber.setRetainedFrom`); the 8 `Tool` operations also have a full outcome spec `*_outcome` (result code, newly issued token, tag, missing list, cancel route); `Tool.cancel` has no single result code and is specified by the group `cancel_state` / `cancel_outs` / `cancel_outs_ok` / `cancel_outs_route_ne_none`, where each entry of the returned list matches a slot still in an active phase, with its token, tag and cancel route |
| `Reach.lean` | `Reachable` (states reachable from the initial state through model operations) and the invariants of each module, `reachable_inv : Reachable s → Inv s`; also a second group of invariants `Inv2`, monotonicity (`writerEpoch` in `Session`, `epoch` in `Tool`, the `Policy` generations, `gen` in `Extension`, `publishedSeq` and `graceDone` in `Subscriber`), unreachable conclusions and counterexamples showing that some field relations are not invariants; see the table below |
| `Schema.lean` | exports result codes, enum constructors, struct fields and defaults, model operation names and specification theorem names from the Lean environment (`spec` lines: every operation has an `<op>_code` or `<op>_spec` theorem, operations without one are listed in `specExemptions` with a group of theorems; export fails when neither exists); `gen_vectors` writes `agent/test/fixtures/state_machine/schema.txt` |

Invariants and monotonicity (`Reach.lean`):

| Module | `Inv` | Notes |
|---|---|---|
| `Session` | while `stepOpen` is true a turn is active; while `inboxClaimed > 0` a claim is open. Second group `Inv2`: `turnEpoch ≤ writerEpoch`; `pending = true` iff `0 < pendingCount`; `callsSettled ≤ callsDeclared`; while a claim is open the claim generation is greater than 0 | also `openSession` never lowers `writerEpoch` when it succeeds and `cancel` does not lower `writerEpoch`; unreachable conclusions `unreachable_step_open_without_turn`, `unreachable_claim_without_gen`, `unreachable_turnEpoch_gt`, `unreachable_pending_mismatch`; the counterexample `reachable_committed_gt_last_exists` shows that `committedSeq ≤ lastSeq` is not an invariant |
| `Tool` | reuses `Inv` from `Tool.lean`: a slot's turn never exceeds the current turn, used slots satisfy `SlotInv` | `reachable_inv` applies `inv_*` per operation; `epoch` starts at 1 and only grows: `cancel_epoch_advances`, `cancel_epoch_mono`, the other 8 operations keep it (`*_epoch`), `reachable_epoch_ge_one`, unreachable conclusion `unreachable_epoch_zero` |
| `Policy` | `decisionGen ≤ policyGen` | generations only grow: `registerMode_gen_mono`, `unregisterMode_gen_mono`, `setMode_policyGen_mono`, `setAccess_policyGen_mono`, `rememberRule_policyGen_mono`, `decide_policyGen`; unreachable conclusion `unreachable_decisionGen_gt` |
| `Task` | a pruned task is in a final state (`TaskTable.RecordOk`) | reuses `*_recordOk` from `TableOps.lean` |
| `Event` | `wait = .none` or `defined = true`; a record never defined stays at `ev = open`, `owner = 0`, `publishMask = 0` | unreachable conclusions `unreachable_wait_without_defined`, `unreachable_owner_of_undefined` |
| `Extension` | after the cleanup receipt the mount is released (`cleanupReceipt = true → mnt = .released`); a mount that is not idle has a generation greater than 0; leases never exist on an idle mount | also `beginMount_gen_mono`: `gen` only grows; unreachable conclusions `unreachable_mount_without_gen`, `unreachable_leases_on_idle` |
| `Subscriber` | `True`: the caller may set published sequence and buffer start freely, so no field relation holds for every operation | `publish_publishedSeq_mono` grows, the other operations (including `setRetainedFrom`) keep `publishedSeq` unchanged (`*_publishedSeq`); `graceDone` only grows (`*_graceDone`, `expireGrace_graceDone`), and once the grace was canceled a new grace round is not canceled again (`grace_once_after_restart`); two counterexamples show that `watermark ≤ publishedSeq` and `graceDone → ¬graceActive` are not invariants (`counterexample_watermark_gt_published`, `counterexample_grace_active_after_done`) |

Model schema and call-site coverage tests (`agentxx_test state_machine`):

- `testVerifySchema`: reads `schema.txt` and compares result codes, enum items, struct fields
  and operation names both ways against the C++ declaration tables (fields are checked at
  compile time through `offsetof`, operations through member pointers); the field count and
  order of a struct must match the model; the defaults exported by the model must equal the
  values of a default-constructed C++ record (fields whose two sides use different
  representations are listed in `kFieldDefaultSkips` with a reason; currently only
  `Extension.Plan.active`); every model operation needs at least one specification theorem: exactly
  one for normal operations, a group for operations listed in the exemption list `kSpecExempt`
  (which corresponds to `specExemptions` on the Lean side; currently only `Tool.cancel`);
- `testVerifyCoverage`: scans `agent/lib/{src,include}` (skipping `verify/`) for a call site
  of every model operation; operations without one must be listed in the explicit `kNotWired`
  list, and the list must match the scan result exactly. The list now has 3 entries
  (`std::array<NotWiredDecl, 3>`): `Tool.resolveAsk` (the unified pre-call permission decision
  was removed; tools check permission at run time), `Policy.decide` and `Policy.checkDecisionGen`
  (the decision is no longer recorded and checked before a call), each with a reason; a new
  model operation is connected first, or registered here with a reason before it is connected.

## 3. Runtime checks

The Lean proofs constrain the model; the implementation checks itself against the same model
at run time and reports any divergence on the spot. This layer can be compiled out, and in a
build that has it the configuration decides how much is checked and what happens on a report.

### 3.1 Compile switch

- CMake option `AGENTXX_VERIFY_RUNTIME_CHECKS` (`agent/CMakeLists.txt`): on by default for
  non-Release builds (Debug included), off by default for Release;
  `-DAGENTXX_VERIFY_RUNTIME_CHECKS=ON/OFF` overrides it. The top level passes it on to the three
  nested projects (lib / client / test).
- The library (`agent/lib/CMakeLists.txt`) turns it into the compile definition
  `AGENTXX_VERIFY_RUNTIME=1/0`, marked PUBLIC so the installed `agentxx_static` /
  `agentxx_shared` carry it to consumers: library, tests and client see the same value. When
  the macro is undefined it counts as 0 (`verify/runtime.h`).
- With the switch off the integration blocks are not compiled at all: the module calls and
  reports inside `if constexpr (verify::kRuntimeChecks)` disappear, leaving the code path as it
  was before the checks, with no shadow state and no checking cost.

### 3.2 The two configuration keys

```yaml
verify:
  check_level: medium   # low | medium | high, default medium
  on_fail: warn         # warn | assert, default warn
```

- The keys `verify.check_level` and `verify.on_fail` are server configuration keys
  (`agentxx/agent/config_map.h`; see [config-keys.md](config-keys.md) and
  [configuration.md](configuration.md) §5.1).
- `applyServerRuntimeConfig` in `agent/client/main.cpp` reads both values and calls
  `verify::setRuntimeOptions`; it takes effect once at process start. An invalid value logs a
  warning in the parser and keeps the default.
- The keys only matter in a build with the compile switch on: with the switch off they do not
  change any behaviour.
- The diagnostics pack (`buildDiagnosticsText`) has a `## verify checks` section:
  `compiled_in=yes/no`, the current level and action, and the two totals `refused` (a result
  code other than `Ok`) and `mismatches` (reconciliation mismatches); after that one line per
  module with a non-zero count, `- module <name>: refused=… mismatches=…` (module names
  `session` / `toolcall` / `policy` / `task` / `event` / `extension` / `subscriber` / `other`,
  chosen by the first word of `what`, with `toolcall` belonging to the tool call model). The
  counters come from `verify::runtimeStats()` / `resetRuntimeStats()` (`RuntimeStats::byModule`
  and `verify::moduleRuntimeStats()`); both stay 0 with the compile switch off.
- The test entry point (`agent/test/test.cpp`) reads two environment variables that override
  the runtime options: `AGENTXX_VERIFY_CHECK_LEVEL` (`low` / `medium` / `high`) and
  `AGENTXX_VERIFY_ON_FAIL` (`warn` / `assert`); an invalid value exits with code 2. The assert
  mode regression is a test run with these two variables: every level runs, and the first
  refusal or mismatch fails an assertion.
- The cost benchmark is `agentxx_benchmark verify_runtime`
  (`agent/benchmark/bench_verify_runtime.h`): it measures the fixed cost of a call site (the
  fast return of `check` for code `Ok`, a high-level check filtered out by the level) and the
  cost of a few module transitions (a session streaming and an inbox cycle, the whole
  lifecycle of one tool call, one policy decision). One sample on a Debug build (other
  processes were using about a third of the CPU while it ran, so read it as an order of
  magnitude): `Ok` fast return about 120 ns per call, level filtering about 128 ns, session
  streaming cycle about 60 ns, inbox cycle about 40 ns, tool call lifecycle about 761 ns,
  policy decision plus generation check about 50 ns.

### 3.3 Check levels

`verify::CheckLevel` splits checks by the effort one check takes; a check runs only when its
level is not above the configured one:

| Level | What it checks | Cost |
|---|---|---|
| `low` | the result code of one transition (the module call itself) | one module call, no allocation, no scanning |
| `medium` | one record right after a transition: the event state, wait, `defined` / `owner` / `publishMask` and timer flag in `EventHub`; the replay range, publish/attach fields, buffer start and the matching product focus entry in the subscriber module; `st` / `delivery` / `claimed` / `pruned` / `hasWaiter` of a task record; the mount state, registration count, `inst` and cleanup receipt flag of an extension record; the phase of a tool call slot; the mode generation after a permission mode is registered or unregistered; the streaming slot, turn and step flags, compaction transaction, inbox claim, restore progress and the pending-append state after commit or release of a session | a few field comparisons |
| `high` | all records: `sweepExpired` in `EventHub` checks the state and wait of every record, the timer sources against the timer flags in the module, and which records are missing from the module; the task table checks every task record and missing entries at finish time; when the grace timer expires all subscriber records are compared against the product focus set; after a step ends all tool call slots are back to free; the plugin mount table is compared against the module including missing entries | grows with the number of records, run by a periodic task or at finish time |

`low` runs at every level, `medium` at medium and high, `high` only at high.

### 3.4 What happens on a report

| Value | Effect |
|---|---|
| `warn` (default) | one warning log line (`[verify] <operation> refused: <subject> code=<code>` or `[verify] <check> mismatch: <subject> (<detail>)`); behaviour unchanged |
| `assert` | one error log line, then an assertion failure: tests swap in a callback (`verify::setAssertHandler`), the product calls `std::abort()` |

The entry points are `verify::check` (result code other than `Ok`) and `verify::reportMismatch`
(a reconciliation mismatch); integration points use the formatting variant
`verify::checkf(level, what, code, "id={}", id)`, which formats the subject only when a report
is actually made.

### 3.5 Naming in reports

- Result codes: `what` reads `"<module> model <operation>"`, e.g. `event model publish`,
  `task model deliver`, `session model open`, `subscriber model attach`,
  `extension model begin_mount`, `toolcall verify declare`.
- Reconciliation mismatches: `what` reads `"<module> model <field or check>"`, e.g.
  `event model state`, `event model wait`, `event model timer`, `event model records`,
  `subscriber model replay`, `subscriber model record`, `subscriber model retainedFrom`,
  `task model record`, `extension model record`, `session model record`.
- A refusal that is expected is not a mismatch and is compared against the expected code (for
  example an interrupt response that arrives after cancel must return `Stale`).

## 4. C++ and Lean correspondence

The types of `verify/tool_module.h` have the same names and meaning as the definitions in
`Tool.lean`:

| Lean | C++ |
|---|---|
| `Phase` | `verify::CallPhase` |
| `State` | the call slot table and `epoch_` of `verify::ToolModule` |
| `Token` (one struct; C++ uses separate types) | `verify::CallToken` / `AskToken` / `ToolGrant` / `DispatchToken` / `SettleToken` |
| `declare`, `decide`, `resolveAsk`, `grant`, `dispatch`, `settle`, `publish`, `cancel`, `stepEnd` | the same functions of `ToolModule` (`resolveAsk` is `resolve_ask`) |
| `Code` | `verify::Code` |

Two known differences in spelling:

- the model's capacity `Cap` is fixed at 4 (the proofs check each slot one by one); the C++
  capacity comes from the constructor, 32 by default and at most 256. The conclusions about a
  full table and growing generations do not depend on the exact capacity.
- in the model all tokens are one `Token` struct and the phase check separates their uses; C++
  uses separate types so the compiler checks the use.

When changing the state or a transition of a checked module, change the Lean model and proofs
too, and regenerate the test vectors with the script below.

## 5. How to run the checks

The checks are run by standalone scripts under `agent/script/`; they are not part of the
normal build or of CI.

```powershell
# Windows: Lean proofs + regenerate the test vectors
pwsh -NoProfile -File agent/script/lean_check.ps1
# Only check that the vectors in the repo match the model (does not overwrite files)
pwsh -NoProfile -File agent/script/lean_check.ps1 -Check
# Regenerate with other seeds and step counts (-Seed may be repeated)
pwsh -NoProfile -File agent/script/lean_check.ps1 -Seed 7 -Seed 99 -Steps 400 -ToolSteps 300
# Multi-seed random scan: each seed yields one operation sequence, which the Lean model and the
# C++ implementation both run and compare line by line
pwsh -NoProfile -File agent/script/verify_scan.ps1
pwsh -NoProfile -File agent/script/verify_scan.ps1 -Seed 1,2,3 -Steps 300 -ToolSteps 200
# ESBMC bounded check (exit code 2 when ESBMC is not installed)
pwsh -NoProfile -File agent/script/esbmc_check.ps1
# Run both; when ESBMC is missing it only reports a skip
pwsh -NoProfile -File agent/script/verify_check.ps1
```

```bash
# Same script names on Linux / macOS (same arguments)
agent/script/lean_check.sh [--check] [--seed N]... [--steps N] [--tool-steps N]
agent/script/verify_scan.sh [--seed 1,2,3] [--steps N] [--tool-steps N] [--test-exe <path>] [--out <dir>]
agent/script/esbmc_check.sh
agent/script/verify_check.sh [--check]
```

Toolchain lookup order: environment variable `AGENTXX_LEAN_BIN` (the directory holding `lake`)
-> known local toolchain directories -> `PATH`. The Lean version is pinned in
`agent/test/lean/lean-toolchain` (`leanprover/lean4:v4.36.0`); the project only depends on the
core library, without Mathlib and without network access.

CI: the only workflow in the repository is `.github/workflows/release.yml`, which packages the
release artefacts when a tag is pushed; it does not run the Lean proofs or the vector replay
(the runner used for releases has no Lean toolchain and does not build the test program). All
checks above are run locally by hand. To hook them into CI, a job would need the Lean 4.36.0
toolchain (or a cache of `agent/test/lean/.lake`), build `agentxx_test`, then run
`agentxx_test state_machine`, `lean_check --check`, and optionally `verify_scan`.

### 5.1 Test vectors

`agent/test/lean/GenVectors.lean` generates transition sequences with a fixed-seed pseudo
random generator and writes "operation -> expected result" as text into
`agent/test/fixtures/state_machine/`:

```
declare 0 0 | ok 0:1
decide 0 1 ask 0 | ok 0:1
cancel | ok 0:0:1:abortedBefore
```

There is one file per checked module:

| File | Module replayed | What each line compares |
|---|---|---|
| `session_vectors.txt` | `verify::SessionModule` | result codes: open, log writes, turns and steps, compaction, streaming, inbox, interrupt |
| `tool_vectors.txt` | `verify::ToolModule` | result codes, newly issued tokens written as slot:generation, missing lists, cancel routes |
| `task_vectors.txt` | `verify::TaskModule` | result codes, `forget` result, delivery route |
| `event_vectors.txt` | `verify::EventModule` | result codes, `forget` result |
| `extension_vectors.txt` | `verify::ExtensionModule` and the dispatch plan | result codes, `forget` result, the listener taken |
| `subscriber_vectors.txt` | `verify::SubscriberModule` | result codes, `forget` result, replay result: `range lo hi`, `fullSync` or `stale` |

The `TaskModule`, `EventModule`, `ExtensionModule` and `SubscriberModule` models describe a
single record while the C++ side is a table of capacity 4: the table semantics and
table-level operations are defined and proved in Lean (`Table.lean`, `TableOps.lean`), and the
generator only picks keys and writes results. Each file has two fixed seeds, 12345 and
987654321, of 600 steps each, 400 for tool calls; seeds and step counts can be changed with the
script arguments or the `gen_vectors` options `--seed` / `--steps` / `--tool-steps`. Every
segment starts with `reset | ok`, which makes the C++ side build a fresh module.

`gen_vectors <out dir> --expects <ops file>` runs the Lean model over the given operation
sequence and writes `expects.txt`; `agentxx_test --verify-eval <ops file>` (hidden mode) runs the
C++ modules over the same sequence and prints the actual results;
`agent/script/verify_shrink.ps1` (and `.sh`) repeatedly drops operations and recomputes both
sides, keeping a shorter sequence as long as a mismatch remains.

`agent/script/verify_scan.ps1` (and `.sh`) chains the two into a multi-seed scan: for every
seed it runs `gen_vectors` to produce the vector files, strips the expected result from every
line to get an operation sequence, then runs the Lean model (`--expects`) and the C++
implementation (`--verify-eval`) over it and compares the results line by line. A mismatching
sequence is stored in the output directory and shortened with `verify_shrink`. By default it
scans 5 seeds, 1 to 5, with 600 steps, 400 for tool calls.

`agentxx_test state_machine` replays these vectors line by line (calling the matching C++ module
in the same order) and compares the expected result on the right of `|`. Any line that differs
means the C++ implementation has drifted from the Lean model.

### 5.2 ESBMC bounded check

`agent/test/lean/esbmc/tool_bmc.cpp` is a copy of the `ToolModule` transition rules without the
standard library (fixed-size arrays and integer state), with assertions for invariants and
semantic properties. The script runs ESBMC with
`--function main --unwind 10 --ir --quiet`; the main loop is unrolled for 4 steps. It checks
the copy of the rules for a bounded number of steps and does not replace the Lean proof.

- Verified with ESBMC 8.9 (Windows x86_64 release package, bundled Z3 v4.13.3):
  `esbmc_check.ps1` exits with 0, `0 of 103 properties failed`, about 55 seconds.
  It has not been run on Linux yet.
- The 103 properties include the assertions written in the harness (invariants, one dispatch
  per grant, one settle and one publish, old tokens rejected after cancel) and the array
  bounds and alignment checks ESBMC adds by itself.
- Why 4 steps: solving time grows fast with the unroll depth (about 4 s for 2 steps, about 55 s
  for 4 steps, 6 steps did not finish within 10 minutes). 4 steps already reach the
  declare -> decide -> grant -> dispatch -> settle -> publish and cancel sequences.
- Solving uses `--ir` (integer arithmetic): the values in the harness are small (epoch,
  generation, step), and integer and bit-vector arithmetic agree on them; the default
  bit-vector encoding is much slower: 2 steps did not finish within 5 minutes (stopped by hand).
  `--parallel-solving` was tried too and took 174 s for 4 steps, so it is not used.
- Non-deterministic values come from `pick` (bounded with `__ESBMC_assume` under ESBMC) instead
  of modulo: modulo was slower at the same depth (82 s for 4 steps).
- Whether the frontend runs under ESBMC is decided by `__ESBMC_execution` (8.x defines it, not
  `__ESBMC__`). The non-ESBMC branch replaces `nondet_uint` with fixed-seed pseudo random
  numbers; `clang++ tool_bmc.cpp` builds and runs with all assertions holding.

## 6. Proof coverage and trusted base

- **Proved**: the state machines and invariants in the Lean models are checked by
  `lake build`, including the record table semantics and table-level reachable invariants
  (`Table.lean` / `TableOps.lean`), the specification of every operation (`Spec.lean`: the
  `<op>_code` / `<op>_spec` theorems, the full outcome specs of `Tool` and the cancel result list
  spec), and the reachable-state invariant, second invariant group, monotonicity, unreachable
  conclusions and counterexamples of every module (`Reach.lean`).
- **Model versus C++**: the two-way check of `schema.txt` against the C++ declaration tables
  (`testVerifySchema`: result codes, enum items, struct fields and their order, field
  defaults, operation names, specification theorem coverage), the call-site coverage check of
  model operations in C++ (`testVerifyCoverage`, operations without a call site go into the
  `kNotWired` list, which currently has 3 entries: `Tool.resolveAsk`, `Policy.decide` and
  `Policy.checkDecisionGen`; reasons are in section 2.2.1 and in the test registry), plus the
  vector replay of section 5.1 and the
  multi-seed scan of section 5.1 (Lean model, C++ implementation and vectors agree).
- **Not proved**: the C++ implementations themselves, the compiler and toolchain, the rest of
  libagentxx, plugins, the operating system, the models. The C++ implementation is consistent
  with the model through the correspondence in section 4, the vector replay tests in 5.1, the
  runtime checks in section 3 and code review; the C++ code is not called "proved".
- **Not integrated yet**: tokens for the plugin ABI (`PluginxxScopeRef` and vtable calls carrying
  a module-issued token); dispatch plans for middleware chains and broadcast subscriptions
  (inside the third-party `cxx_pluginxx`). All six checked modules are connected to product
  paths; their differences are listed in 2.3.1 and 2.3.2; the theorems at the integration points
  only constrain the modules themselves and do not change the rest of the code.

## 7. Identification and checks

- Checked modules live in the `verify` sub-module of `agent/lib`; it does not include other
  sub-modules of libagentxx (in the list of `boundaries` rule 18 it is registered as
  `{"verify", ""}`).
- Tokens can only be issued by the checked modules. The token factory needed by the test replay
  is `agentxx::verify::TokenReplay` (defined in
  `agent/test/include/agentxx-test/core/token_replay.h`); product code must not use it, and the
  module boundary rule of `boundaries` checks this.
- The state of a checked module is accessed only on the thread that owns it (tool call batches
  run on the agent's io thread), without a lock; a call from another thread first hops back to
  the owner thread.
