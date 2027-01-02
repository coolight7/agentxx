# 事件中心与异步挂起

> 相关文档: [index.md](index.md)（整体架构）· [plugins.md](plugins.md)（插件面与总线）·
> [config-keys.md](config-keys.md)（`event.*` 配置键，生成物）·
> [test-modules.md](test-modules.md)（`event_hub` / `event_tools` / `event_delivery` /
> `event_subagent` / `async_work`）

## 1. 要解决的问题

一次工具调用在架构上必须**同步**：工具的返回值就是 `tool` 消息的内容，模型下一步要读它。
于是"现在还没有结果，等有了再继续"这件事在没有额外机制时只能靠模型反复查询，或者靠人盯着。

事件中心把这件事拆开：

- **等待**：模型登记"我要 `X` 的值"后立刻拿到应答，本轮继续做别的事或直接结束；
- **投递**：值到达时由主程序把它变成一条会话输入：空闲就开新一轮，在跑就插到下一次
  模型调用之前；
- **发布**：任何来源都能往里放值，包括模型、插件、轮次/工具生命周期、子代理与定时器。

与 [EventBus](index.md) 的分工如下，两者不是替代关系：

| | `EventBus` | `EventHub`（本文） |
|---|---|---|
| 语义 | 通知，发了就完 | **有状态**：每个名字有一份记录，含历史值、是否已结束、等待数 |
| 名字 | 主题字符串，多方约定 | 事件名，与总线主题是**同一个字符串**，有三族前缀与 `agentxx.protect.*` 保留段校验 |
| 订阅 | 类型化模板订阅 / 前缀订阅 | 等待句柄（`w-3`），可查询、可取消、可回放 |
| 结果去处 | 订阅者自己处理 | 统一翻译成**会话输入**（`[Event] ...`） |
| 生命周期 | 无 | 记录可结束、可过期、可移除；等待可超时 |

hub 通过组合使用总线：它**只订阅 `plugin.` 前缀**，因此**插件往总线发一个
`plugin.<插件名>.<名字>` 就等于往事件中心发值**，不需要新接口表也能用（见第 12 节）；
内置源不走总线，直接调 `publishValue`，避免被强类型主题的高频发布拖慢。

命名规则只有一份实现，见 `agentxx/event/naming.h`；事件名与总线主题、功能埋点 id 共用：

| 族 | 形式 | 谁能写 |
|---|---|---|
| 内置 agent 端 | `agentxx.agent.<域>...` | 主程序 |
| 内置 client 端 | `agentxx.client.<域>...` | 客户端主程序 |
| 插件 | `plugin.<插件名>.<自由部分>` | 该插件自己 |

带值、可等待、可回放的值事件单独占段：模型自建的在 `agentxx.agent.event.` 段，与
`agentxx.agent.turn.start` 这类强类型主题分开，避免同一主题两种载荷；框架自己用的名字
放在 `agentxx.protect.*` 保留段（事件中心占 `agentxx.protect.event.`，后台任务完成事件
`agentxx.protect.event.async.done` 也在这里，见第 8 节）；插件直接用自己那一族。
**框架只校验不补前缀**：名字不在自己那一族里就报错；模型、插件与配置里的名字不能以
`agentxx.protect.` 开头。

## 2. 三个对象

```text
生产者：模型 agentxx_async_emit │ 插件（总线 plugin.<插件名>.*）│ 轮次/工具生命周期
        │ 子代理完成 │ 定时器
        ▼
EventHub（每个根一份；根与它的子代理共用，跨根隔离）
  ├── EventRecord  名字 → {kind: single|stream, state, 历史值[<=N], summary}
  └── EventWait    等待句柄 → {waitId=w-N, event, mode, groupKey, delivery, values}
        │          （登记时附带登记方给的目标回调 EventTarget）
        │ 值到达 → 匹配等待 → 满足条件（first / each / all）→ 渲染 EventDelivery
        ▼
EventTarget（登记方的回调；会话目标是 makeSessionEventTarget 生成的）
        │ 会话侧规则：找会话、关停判断、忙/积压、投递模式、无驱动端起轮
        ▼
SessionInputSink（当前驱动这个会话的端点实现）
  ├── 轮次在跑：Session::enqueuePendingInput（下一次模型调用前插入上下文）
  └── 轮次空闲：会话队列 + 唤醒驱动循环（等同一次用户输入，开新一轮）
```

职责边界：

- **生产者**只管"有个事件叫 X，现在有一个值 v"，以及"这条流结束了"；它不知道谁在等；
- **等待者**只管"要 name=X 的值，要几个，到了送到哪个会话"，拿 `waitId` 可查可取消；
  登记时一并给出目标回调 `EventTarget`，它只捕获弱引用；等待的分组标签 `groupKey`
  只用来按组查询与取消，`EventWaitSpec::groupKey` 为空时用 `EventTarget::groupKey`，
  **不参与投递路由**。主程序 agent 约定 `session:<sessionId>`，由 `sessionGroupKey(sessionId)`
  生成、`makeSessionEventTarget` 自动填；插件可用 `plugin:<插件名>:<子分组>`，或沿用同一格式
  管理自己的等待；
- **事件中心**只负责记录、匹配、渲染文本并统计回调返回的结果；不保存 `AgentContext`，
  也不按 sessionId 找会话；
- **会话目标回调** `agentxx::events::makeSessionEventTarget(ctx, sessionId)` 是唯一知道
  "会话现在忙不忙"的地方，投递决策只在它这一处，规则见第 4 节。

`SessionInputSink` 保证 **一个会话同一时刻只有一个驱动者**：目标回调不自己
`co_spawn` 一轮 `runTurnAsync`，因为那样会和会话运行时的驱动循环同时改同一个 `Session`；
它把输入交回给驱动者排队。当前实现是会话运行时 `SessionRuntime`，代码在 `host_endpoint.h`，
把弱引用登记在 `Session::inputSink` 上，停止时清空。

## 3. 状态机

事件记录：

```mermaid
stateDiagram-v2
    [*] --> Open: define() / publishValue()（自动定义）
    Open --> Open: publishValue（追加值，超出 historyLimit 丢最旧）
    Open --> Ended: endEvent(summary)
    Open --> Ended: kind=single 且首个值到达（自动结束）
    Ended --> Removed: removeEvent() / maxEvents 预算淘汰（先丢最旧的已结束记录）
    Removed --> [*]
```

等待句柄：

```mermaid
stateDiagram-v2
    [*] --> Armed: watch() 且没有可回放的值
    [*] --> Satisfied: watch() 且有可回放的值 / 流已结束（replay=true）
    Armed --> Armed: publishValue（mode=each/all 未达上限）
    Armed --> Delivering: 满足条件（first 首值 / each 每条 / all 流结束或达上限）
    Delivering --> Satisfied: 投递成功（mode=first/all）
    Delivering --> Armed: 投递成功（mode=each）
    Armed --> Cancelled: cancelWait / cancelWaitsOfGroup / closeAll
    Armed --> TimedOut: timeout 到点
    Satisfied --> [*]
    Cancelled --> [*]
    TimedOut --> [*]
```

要点：

- `single` 事件收到第二个值会覆盖并计 `overwritten`；单值语义明确，不静默丢；
- 同名事件被定义成不同 `kind` 时保留先定义者，后到的 `define` 返回错误；
- 已 `end` 的事件再收到值会重新打开，流式事件允许"续上"；
- **记录不再按时间回收**，`ttl` / `linger` 已移除: 记录活到进程结束或被
  `event.max_events` 预算淘汰; 预算满时先丢 `endedAtMs` 最早的已结束记录，一条已结束的
  都没有时拒绝新建，统计见 `EventHubStats::eventsEvicted`；
- 终态等待保留一段时间供诊断查询，之后回收；这一条仍是时间规则，只针对等待句柄。

## 4. 投递决策

投递模式由等待的 `delivery` 决定：后台任务结果默认 `next-step`，来自 `agentxx_async_run` 的
`notify`；插件的等待可用 `event.delivery` 作默认。下表规则实现在会话目标回调
`makeSessionEventTarget`，代码在 `agentxx/agent/session_event_target.h`：事件中心只把
`EventDelivery` 交给目标回调，并按回调返回的 `{result, reason}` 在 `stats_` 里记
`delivered` / `deferred` / `dropped`，另加 `droppedByReason`：

| 会话状态 | `next-step` | `inject` | `next-turn` | `none` |
|---|---|---|---|---|
| 空闲（有驱动端） | 直接开新一轮 | 直接开新一轮 | 直接开新一轮 | 只留在事件中心 |
| 轮次在跑 | 写入待注入输入，下一次模型调用前插入上下文 | 写入待注入输入，只进下一次请求，不改写上下文 | 入会话队列，本轮结束后再跑一轮 | 只留在事件中心 |
| 空闲（无驱动端） | 写入待注入输入，记 `deferred`，不开轮 | 同左 | 同左 | 只留在事件中心 |
| 关停中 / 事件中心已关闭 | 丢弃 + 计数 | 同左 | 同左 | 只留在事件中心 |

补充规则：

- **暂停态**，即上一轮失败或中断留下的暂停，默认不自动解除：事件输入照常入队但不唤醒；
  等待显式要求 `unpause=true` 才解除，这与"积压消息不自动继续执行"是同一语义；
- **后台任务结果例外**：`agentxx.protect.event.async.*` 的投递一律按"结果必须进上下文"处理 ——
  空闲时即使队列停在暂停态也解除暂停开新一轮；轮次在跑时，若结果落在最后一次模型调用之后、
  轮末才被提升为下一轮输入，该条目带 `resumeRequested` 标记，轮末按"失败/中断"收尾时
  因此不置暂停。否则这类结果只能等用户下次发消息才被顺带执行，表现为"异步结果总是要等
  会话在跑或者发消息才进上下文"；
- **`dropIfBusy`**，即插件触发器的 `DROP_IF_BUSY` 语义，在轮次在跑时直接丢弃并计数；
- **轮末补入下一轮**：待注入输入只在模型调用开头被取用，落在最后一次模型调用之后的输入会在
  轮次结束时提升为下一轮输入，实现在 `BaseAgent::runTurnAsync` 的 `rolloverLeftoverNextStepInputs`，
  只在有驱动端时提升 —— 否则没人接，留在原处；
- **没有客户端时也跑完会话 (`event.allow_headless_turn`, 默认关闭)**: 只看有没有驱动端 ——
  没有任何驱动端时由 agent 自己起一轮，用于嵌入方自己调 `runTurnAsync` 的场景。客户端的
  断开默认不停止会话，开关是 `EndpointConfig::stopWhenAllClientsDisconnected`，默认关闭，
  由 `LocalHostRuntime::Config` 传入；该开关打开后，本项为 true
  时端点也不在宽限期满后取消正在跑的轮次，见 [host_endpoint.h]。默认关闭，避免没人看结果时
  白烧额度。
- **`inject` 的来源标记**：注入内容只在本请求可见、不进权威上下文，所以其他非 `user` 来源的
  注入消息正文前会加一层 `[<来源>]` 前缀，让模型知道这段一次性内容的来历；事件投递的
  正文首行已经是 `[Event] <名字>` + `[Info]`，自带来源，**不再额外加前缀**，
  由 `drainPendingSessionInputs` 按 `eventNameOfInputSource` 判定。

## 5. 投递文本：给模型看的稳定格式

```text
[Event] build.done
[Info]
mode: first
wait: w-3
status: value
ref: call_1
note: ...
label: ...
[Content]
{"ok":true,"url":"https://example.com/out.zip"}
```

三段结构由 `renderEventText` 生成, 实现见 `agent/lib/src/event/hub_text.cpp`:

- `[Event] <名字>`: 首行只放事件名, 模型据此识别“这是事件而不是用户说话”; 折叠预览与日志也靠它认事件
- `[Info]`: `mode` / `wait` / `status` 恒输出, `ref` / `label` / `note` 有值才写;
  `status` 取值 `value` / `values` / `stream-ended` / `stream-open` / `ended-empty` / `timeout`
- `[Content]`: **值本身**, 不做任何字段解释, 由 `renderEventValuesText` 生成:
  - 值可能是别人自定义的 JSON, 来源是插件或模型 `agentxx_async_emit`: 对象 / 数组一律给紧凑
    JSON, 由 `dump()` 生成, 键序 / 转义 / 数字格式与发布时一致, **不改字段、不改转义** ——
    否则 `"step":1` 会变成 `step: 1`、字符串 `"1"` 与数字 `1` 混为一谈
  - 字符串值给原文, 它本身就是文本而不是 JSON 结构, 多行就是多行
  - 多个值（`mode=all` 等）给 JSON 数组（`[1,2]`）
  - 本次投递没有值时, 段标记写 `[Content: empty]`, 不再留一个空的 `[Content]` 与 `(no value)` 占位;
    标记常量见 `agentxx/event/text_sections.h`, 展示端也按它跳过预览。这与命令工具的空段
    `[StdOut: empty]` / `[StdErr: empty]` 是同一种写法, 一眼看出“这一段为空”
  - **唯一例外**: 框架自己的后台任务结果事件, 即 `agentxx.protect.event.async.*`, 把产物正文放在
    `content` 字段里, 内容可能是工具输出或子代理回答, 本身也许就是 JSON 文本。该字段按原文单独
    给出, 写成 `content:` 一行加原文, 其余字段仍是同一个 JSON。原文即原文, 不经 JSON 转义,
    也不会把正文里的 JSON 重新排版, 见 [eventTextPayloadField]；
    其他事件一律不解释字段
- 末尾换行去掉, 投递文本作为一条 `user` 消息;
- 值的存放: 值本身就存在事件记录里 (`EventValue{value, bytes}`), 记录只活在进程内存;
  所有记录保留的正文总量有上限 (`EventHub::Config::maxRetainedBytes`, 默认 32 MB),
  超过时淘汰最旧的已结束记录;
- 超长内容不在事件层处理: 投递的文本随输入进会话, 由会话的输入队列按
  `userInputSummaryLimitLength` 统一判断并转存共享存储, 见
  [agentxx::util::offloadShareStoreIfOversized], 提示里留 `[Store: ...]` 与开头片段,
  模型用 `agentxx_share_store` 按地址按行取回;
  - 一个值本身超过 1 MB 时仍然直接拒绝发布, 阈值是 `valueHardBytes`, 让生产者自己先切分;
  - 后台任务的正文由工具执行层按工具声明裁剪, 事件层与输入队列
    不再给它套第二层提示;
- 后台任务的结果正文留在任务项里, 投递时见下:
  - 工具结果: 事件值里带工具层给出的全文, 投递时原样给出, 长度由工具层决定;
  - 过长时由输入队列按同一阈值转存, 事件层不另存一份;
  - 创建者上下文已释放时结果仍在任务项里, 可以先查询再取回。

后台任务完成时的应答文本如下。`agentxx_async_run` 返回的只是受理信息, 结果由它自己投递:

```text
[Event] agentxx.protect.event.async.done
[Info]
mode: first
wait: -
ref: async-7
status: value
[Content]
{"asyncId":"async-7","name":"agentxx_filesystem_grep","content":"...","resultBytes":24576,"hasError":false,"canceled":false,...}
```

这条文本由 `AsyncWorkManager::finishEntry` 直接交给会话, 不再是事件等待的投递,
所以 `[Info]` 的 `wait` 行是 `-`；`[Event]` 首行与分段标记保持旧形态，界面与 wire 不变。

- 正文小于 `kInlineResultBytes`, 即 2 KB 时, 值里还有 `"content": "<正文>"`, 渲染成 `content:`
  一行加原文, 与旧形态一致；工具结果不看这个阈值: 工具层的输出总是整段给出；
- 大结果也把正文放进事件值, 例如工具输出超过 2 KB 时, 监视该事件的会话与插件拿到同一份文本;
  投递到会话时超过阈值的部分写入该会话的存储, 模型用 `agentxx_share_store` 取回,
  参数是 `opt=get` 与 `id=event:12`；查询任务时正文同样会写入请求方会话;
- 事件记录只活在内存, 所有记录保留的正文总量受 `maxRetainedBytes` 限制。
- 没有存储后端时退回：`content` 截断到 8 KB, 至少让读者拿到一部分, 任务表另外保留
  不超过 2 KB 的内存副本。

`agentxx_async_await` 的返回值是任务表的条目文本, 由 `renderEntryDetail` 生成, 不再复用事件渲染：
正文、错误、取消状态都只有任务表一份来源，任务没结束时它登记一次等待，而不是订阅事件。

两种文本的终态都是成功: 工具返回 `ToolResult::ok(...)`, 成败只看状态, 不看正文里有什么字样。
以前的实现靠首行前缀判定 (`[Error` / `[Permission denied` / `[Repeated call denied` /
`[Plugin tool timeout`), 那套清单与实现已经删除 (见 5.1)。

### 5.1 状态与正文的分工

工具结果是一个 `{text, status}` 对 (`agentxx/util/tool_result.h`):

- **成败只看 `status`** (`ok` / `failed` / `interrupted` / `canceled`), 由工具自己给 (或由
  执行层把异常 / 工具不存在 / 参数非法 / 权限拒绝 / 插件失败终态换算成 `failed`);
- **`text` 只给模型读**: 执行层 `util::toolResultTextForModel` 是唯一的排版处 —— 只有 `failed`
  会被套上 `[Error: ...]`, `canceled` / `interrupted` 无正文时补占位, `ok` 原样传递;
- 所以工具正文里出现 `[Error` 这类字样**不代表失败** (`event_tools` 专门断言过: 正文含
  `[Error: ...]` 但状态是 `ok` 时, 执行层不会再加一层包裹, 也不当成失败)。

限制只落在“工具的成败”上。事件投递产生的输入是一条 `user` 消息 (`[Event] ...`), 不经过
这套判定; 提示、日志、Wire 消息同样不涉及。

### 5.2 来源标记与展示角色：给界面看的，不参与判定

事件投递的输入进入 LLM 上下文时仍是 `user` 消息，模型只认 user/assistant/tool，但
展示历史里有专属角色，界面因此能把它折叠起来，不占满屏幕：

- `ViewMessage::Role::Event`：事件投递的输入的展示角色；普通用户输入仍为 `Role::User`。
  角色由来源推导, 见 `ViewMessage::roleOfInputSource`，服务端两处写入点
  `BaseAgent::runTurnAsync` 与 `nodes/session_context.cpp` 的 `appendUserViewMessage`
  与客户端 TurnStart 回显共用这一份判定；事件消息默认折叠, 折叠行由 `makeText` 生成
- `ViewMessage::source` 与 `WireDelta::source` 取值 `event:<事件名>`, 后者用于 TurnStart；
  用户自己输入时为空字符串
- 写入口：`BaseAgent::runTurnAsync(..., inputSource)` → 展示消息 + TurnStart 增量；
  常量与前缀解析在 `agent/lib/include/agentxx/base/input_types.h`, 即 `kInputSourceEventPrefix` 与
  `eventNameOfInputSource`, 与 `InputDelivery` 用的是同一份投递词汇；
  投递方与展示方共用一份，不各记一套字符串
- 客户端只拿它做展示，折叠头是 `+ [事件] <事件名> · <内容预览>`，i18n 键 `msg.eventPrefix`，
  **不解析正文**，唯一例外是折叠预览按固定分段标记 `[Content]` 取一行；空值不写进 JSON
- 只认 `Role::Event`：`fromJson` 按 JSON 里的角色原样解析，不做角色规范化 —— 早期把事件
  输入记成 `role=user` + `source=event:*` 的历史消息就按普通用户消息展示，
  User 行不画事件头，折叠默认值也走用户消息规则
- 历史消息经 Sync（`ViewMessage` JSON）与会话库重载后角色与来源都保留；
  界面细节见 [tui.md](tui.md) §2.17

## 6. 模型侧工具

后台任务与事件用一组小工具，各管一件事；`opt` 参数已删除，发布侧改用 `end` 布尔值：

| 工具 | 参数 | 作用 |
|---|---|---|
| `agentxx_async_run` | `tool`, `args`, `notify`（默认 `true`）, `label`, `delayMs`, `queueTimeoutMs`, `runTimeoutMs` | 把一次工具调用放到后台（`agentxx_agent_run` 也是普通工具之一，没有单独的任务种类）；`notify=true` 时结果自动插回会话；`queueTimeoutMs`/`runTimeoutMs` 是排队与运行的时限（默认 0 = 不限） |
| `agentxx_async_query` | `group`（`all`/`queued`/`running`/`done`/`failed`/`canceled`, 默认 `all`）, `id` | 按分组列本会话的后台任务；给 `id` 查单条（含结果正文）；还在延时里的排队项列表项开头带 `*` |
| `agentxx_async_await` | `id`, `timeoutMs`（默认 30000，上限 300000） | 等该任务结束并返回结果：`timeoutMs` 是整段等待的超时，延时、排队与运行全算；已结束的直接读任务表返回。运行中等待时自动通知那一份不再插入会话，见下方“结果怎么回到会话” |
| `agentxx_async_manager` | `opt`（`cancel` / `delay`）, `id`（**数组**）, `delayMs` | 对已存在的任务动手：`cancel` 取消、`delay` 改起跑延时，`delayMs:0` 表示去掉延时；`group` 批量入口已删除，模型给单个 id 时由执行层按 schema 转成数组 |
| `agentxx_async_emit` | `event`, `value`, `end`, `public_publish`, `label` | 发布值 / 结束事件流，只管写侧，见 6.1 |

`id` 是后台任务的 `asyncId`（`async-7`）。

**结果怎么回到会话**：只有一条路径 —— 任务收尾时由 `AsyncWorkManager::finishEntry`
直接交给会话, 调用的是 `makeSessionEventTarget` 生成的投递回调, 规则同第 4 节；事件
`agentxx.protect.event.async.done` 仍然发布, 但只是广播给插件与外部订阅者, 不再负责投递。

- `notify`（默认 `true`）：收尾时直接投递一条 `[Event] ... / [Content] ...` 输入，
  与旧行为同一形态, 界面、协议、轮末提升的 source 前缀判断都不变；
- `agentxx_async_await` 在任务还没结束时先在条目上做一次**等待登记**
  `AsyncResultTicket`，见 `AsyncWorkManager::waitTerminal`，等终态，醒来后读任务表；
  任务收尾时看到有等待登记，就**把正文交给等待方、本次不再自动投递** ——
  等待登记只在内存里，终态即清空，不是持久状态；
- `agentxx_async_manager {opt:"cancel"}` 同理**接管结果**, 即 `cancel(..., claimResult=true)`
  在条目上置一次标记）：取消说明已经在该工具结果里逐条给出，收尾时不再往会话插一条
  `[Event] agentxx.protect.event.async.done`；广播事件照发，插件与外部订阅者不受影响；
- await 是“读”不是“消费”：任务已结束时再 await 会再返回一份正文, 这是工具语义,
  与模型重复调用其他读取类工具一致）；`notify:false` 的任务没有自动投递，await 照常给；
- 投递失败时, 无论是会话关停、背压丢弃还是无驱动端, 都只记 WARN 与 `dropped` 计数, 不重试；
  正文仍在任务表，`agentxx_async_query` / `agentxx_async_await` 都能取回；
- 正文只有任务表一份：等待登记不带正文，事件值里的 `content` 只用于广播与旧文本渲染。

工具开关：事件中心**常驻**, 早期版本的 `event.enable` 已删除, `agentxx_async_emit` 总是注册；
`agentxx_async_*` 需要 `async_work.enable`, 容器在 init 之后才挂上也行, 工具内部取不到时
给明确错误。`repeatCallCheck` 全为 false，`agentxx_async_query` 声明 `supportsParallel=true`
（只读），其余独占（`supportsParallel=false`）。

模型侧不再提供“等任意事件”与定时器：早期版本的 `watch` / `await` / `status` /
`list` / `works` / `cancel` 与 `after_ms` / `every_ms` 已删除。等结果用 `agentxx_async_await`,
后台任务默认会把结果主动送回来。

### 6.1 `agentxx_async_emit`：发布值、收尾、发布权限

一次调用做两件事, 也可以只做一件：

- 给了 `value` → 发布一个值；
- `end: true` → 收尾这条流；两个都没给是参数错误。

事件不存在时，只有**有创建资格**的调用方才能同时建出来，建出来的是流式事件，归属 `tool`：
模型只能在 `agentxx.agent.event.<名字>` 里建，不能用 `agentxx.protect.*`；插件只能在 `plugin.*` 里建。

发布权限由**创建它的那一方**决定，参数是一个布尔值：

| 创建时的参数 | 谁能发 |
|---|---|
| 不写（默认） | 只有创建者能发、能收尾 |
| `public_publish: true` | 插件、内置源与其它模型调用都能发 |

补充规则：`agentxx.protect.event.*` 段（框架自己的事件）内置源始终可以发,
同一段被轮次、工具结束、定时器与后台任务共用；插件族记录不受这条照顾。
`public_publish` 与 `label` 只在**创建**那一次生效，事件已存在时按它自己的定义来。

结果文本只给这次调用带来的新信息，不回显参数：`created a new stream (publishing allowed to: …)` /
`N value(s) published so far` / `delivered to M waiter(s): w-3 next-step, …` /
`K waiter(s) still attached` / `stream closed after N value(s); K waiter(s) finished without a value`。

## 7. 内置事件源

| 事件名 | 何时有值 | 值 |
|---|---|---|
| `agentxx.protect.event.turn.start` | 轮次开始 | `sessionId` |
| `agentxx.protect.event.turn.end` | 轮次结束 | `sessionId`, `hasError`, `interrupted`, `durationMs`, `reason` |
| `agentxx.protect.event.tool.end.<工具名>` | 一次工具调用结束 | 工具名、是否有错、结果字节数 |
| `agentxx.protect.event.async.done` | 一条后台任务结束, 含成功、失败与取消 | `asyncId`, `name`, `content`, `hasError`, `canceled`, `errorMessage`, `creatorSessionId`, `startedAtMs`, `finishedAtMs` |
| `agentxx.protect.event.timer.<名字>` | 定时源, 来自插件 `register_timer` 或内部安排 | `timer` 与触发时间 |

框架自己用的名字都在 `agentxx.protect.*` 保留段：模型与插件建自己的事件时不能以它开头,
订阅侧不受限。

内置源**只在有人等时**才发布, 先问 `hub->wants(名字)`, 因此没人用时不产生记录与开销。
生命周期事件同时仍按原样发布到类型化总线 `Topic::AgentTurnStart/End`、`ToolCallStart/End`,
两条路互不影响。

## 8. 后台任务 async work

模型侧“开始即提交”：任何可以后台启动的工具调用都可以通过
`agentxx_async_run {tool, args, notify, delayMs, queueTimeoutMs, runTimeoutMs}` 放到后台跑，
`agentxx_agent_run` 也一样（它本身只能经 `agentxx_async_run` 启动，直接调用会被拒绝）；
唯一不允许放后台的是 `agentxx_async_run` 自己（工具的启动方式属性，见 [index.md](index.md)
的工具一节）。`notify` 默认 `true`, 结果完成时
**主动插回上下文**, 轮次在跑就插到下一次 `ModelCallNode` 之前, 轮次已结束就入队开新一轮。
到点没跑上、跑得太久、或者不要了，都用一个入口 `agentxx_async_manager` 处理（见 8.2）。

一次后台执行叫一个 async work，只有一种：把**一次工具调用**放到后台跑。后台任务不再按
种类分岔：要起带自定义配置的 agent 会话，用会话入口（模型侧经 `agentxx_async_run` 调
`agentxx_agent_run`，插件用 `agentxx.agent.session` 表的 `run_agent_session`），没有
`kind=agent` 的后台任务。
```text
父会话 toolcall: agentxx_async_run {tool:"agentxx_agent_run", args:{agent_type:"agent_task", message:"..."}}
  或:          agentxx_async_run {tool:"agentxx_execute_bash_command", args:{command:"...", timeout:0}}
  -> AsyncWorkService::submit 立即受理: 入队, 返回 {started:true, asyncId:"async-7"}
  -> 工具结果文本: Async started, id=async-7 / tool=<工具名>
     后续还有通知/时限说明 (结果默认自己回来, 也可 query/await/manager)
  -> 队列 (默认按创建者) 有名额时后台跑; 失败/取消同样发布
  -> 结果值发到固定事件名 agentxx.protect.event.async.done, 值里用 asyncId 区分是哪一条
  -> 提交时就替会话登记了一条 next-step 定向等待: 轮次在跑 -> 下一次模型调用前插入;
     轮次已结束 -> 入队并开新一轮
```

要点：

- **单一事件名**：结果统一发 `agentxx.protect.event.async.done`, 值事件族在
  `agentxx.protect.event.async.` 段, 不再按任务名/序号生成事件名。等待靠
  `EventWaitSpec::match` 过滤, 值形如 `{"asyncId":"async-7"}`, 不匹配的值**不消耗**等待,
  带过滤的等待也不随事件结束收尾（别人的任务结束不代表我那条有结果）；
- **结果值形状**：`{asyncId, name, content, hasError, canceled, errorMessage,
  creatorSessionId, startedAtMs, finishedAtMs}`, 单一标识是 `asyncId`；
- **任务参数只有一份定义**：后台任务提交的 `AsyncWorkSpec` 只描述工具任务: `toolName` /
  `toolArgs` 与归属 / 队列 / 时限 / 回调。内部委派请求 `events::SubagentBatchItem` 是
  `agentxx::base::SubagentTask`, 仅供 `spawnBatch` 走一次性子代理（不进任务表）。任务条目把
  展示字段与内部状态分开：展示字段是 `AsyncWorkView`, 含状态 / 名字 / 结果正文 …；
  内部状态是 `AsyncWorkInternal`, 含提交快照 / 取消令牌 / 唤醒器 / 等待登记 …。
  查询与界面只读展示部分；
- **排队与额度**：每队列一条 FIFO, 队列默认按创建者 agentId 划分；额度是
  `async_work.max_concurrent`, 默认 3；不设排队条数上限、不设嵌套深度上限、
  也没有全局并发上限；
- **起跑延时**：参数是 `agentxx_async_run` 的 `delayMs`, 大于 0 才生效。延时未到的条目
  **状态仍是 `queued`**，`pump` 扫队列时跳过它 —— 它留在队里、不占名额，也不挡住
  后面能跑的任务；到期由管理器的一条共享 `asio::steady_timer` 唤醒后重新 `pump`
  拿不到就绪名额时继续排队。任务表额外字段：`delayMs` 存提交时的原值,
  `delayRemainingMs` 只在还在延时中时带。`agentxx_async_query` 的列表项用开头字符区分：
  `-` 是普通排队、`*` 是还在延时里, 后面再跟 `delay=<剩余> left`, 一眼看出“为什么它还没跑”。
  `agentxx_async_manager {opt:"delay", id:["async-7"], delayMs}` 改延时, `0` 表示去掉,
  `AsyncWorkService::startNow` 是内部 API，模型侧不暴露, 直接抹掉剩余延时让它即时起跑；
  排队中取消仍直接出队；
- **`asyncId` 是任务自己的 id**（`async-<n>`）: 任务把一次工具调用放到后台，不派生 agent，
  也没有自己的会话；
- **取消与改延时**：`agentxx_async_manager {opt:"cancel", id}` 与
  `{opt:"delay", id, delayMs}`，`id` 是 **id 数组**, 去重后逐条处理、逐条一行结果；模型给单个
  id 时由执行层按 schema 转成数组），只能动本会话启动的任务；`group` 批量入口已删除。
  `cancel` 会同时**接管结果**, 即置 `claimResult`：取消说明在工具结果里逐条给出，收尾时不再
  往会话插一条 `[Event]` 消息, 广播事件照发。
  插件侧另有 `agentxx_agent_runtime` 的 `cancel_async_work`，agent 关停走
  `AsyncWorkService::cancelByCreator(ctx)`：排队中的直接出队并立即发终态，运行中的置取消令牌；
  被取消同样发终态，等待方不会挂到超时, 机制见 8.2；
- **查询**：`agentxx_async_query {group}` / `{id}`；没开 `notify` 或错过投递时靠它拿结果；
- **结果怎么回到会话**：`agentxx_async_run` 的 `notify`（默认 `true`）在任务收尾时
  由 `AsyncWorkManager::finishEntry` 直接交给会话, 不经过事件等待：轮次在跑 → 插到
  下一次模型调用前；轮次已结束 → 入队并开新一轮；会话没有驱动端 → 写入待注入输入,
  计数 `deferred`。`notify:false` 只留任务表。
  **有人等着就不重复投**：`agentxx_async_await` 在任务未结束时登记了等待，收尾时正文直接
  交给等待方，本次不再插入会话；任务早就结束、已经投过时再 await 会再给一份，
  这是工具语义。规则与并发边界见 §6 的“结果怎么回到会话”。
  **插件提交的任务不能用这条路**：投递用的是创建者会话的驱动端点，插件自己开的会话
  不属于创建者时报 `session not found` —— 那种场景由插件在 `on_event` 里自己投
  参考 `agent/plugins/agentxx_chatbot/chatbot_task.cpp`。
- **根与它的子代理共用一份事件中心**：`spawnOneTask` 在子代理 `init` 前把父/根的
  `eventHub` 写入子上下文，`initEventHub` 发现已有 hub 只标记借用, 即 `eventHubOwned=false`,
  不新建、不覆盖；关停/回滚只关闭自己创建的 hub。于是子代理 `agentxx_async_emit` 发的值
  父会话能等, 嵌套沿用最外层那一份；不同根各自一份, 内置根与外部挂载根都是, 事件名与
  记录按根隔离；
- **授权策略**：后台工具任务没有自己的会话，权限只在**提交时**按目标工具判定一次，
  执行层带入创建者会话 id，判定按该会话的有效授权策略（`AccessPolicy`）走；
  运行中的 HIL 中断不回弹给界面。会话询问的处理链与授权策略见第 15 节；
- **后台任务不写会话库**：任务没有自己的会话；要跑 agent 会话用 `agentxx_agent_run`
  （结果带会话 id，把它作为 `agentSessionId` 再传就是同一个会话的下一轮）或插件的
  `run_agent_session`。一次性子代理（上下文压缩等内部委派，`spawnBatch` → `spawnOneTask`）
  用统一创建实现的一次性预设：不写会话库、不登记、不对外可寻址，跑一轮后释放；
- 任务表是纯内存记录，**不按时间清扫**, `async_work.linger_ms` 已移除:
  运行中一直在，结束后也保留供查询; 已结束项超过 100 条或结果正文超过 32 MB 时
  从最旧的开始丢弃;
- 结果正文留在任务项里 (`resultText` / `resultPreview` / `resultBytes`), 投递或查询时
  直接给出正文, 不再写进接收会话的共享存储; 过长时由会话的输入队列按
  `userInputSummaryLimitLength` 转存; 广播值超过 2 KB 时只给预览。
- **界面可见**：TUI Info 侧边栏的「后台任务」段经 `WireContextStats.asyncWorks`
  展示本会话创建的运行/排队/最近完成项, 这个字段是追加的, 最多 10 条, 为空不带；
  任务表状态变化, 包括提交 / 起跑 / 终态 / 排队中被取消, 经
  `SessionInputSink::onAsyncWorksChanged` 通知创建者会话的驱动端点，端点合并后重推一次统计；
  还有排队或运行中的条目时按秒续推，已跑时长跟着走；**只有延时中的排队项不续推** ——
  它的已跑时长不走，一个 1 小时的延时不该每秒推一次，到期时由管理器主动通知一次。
  只展示不给取消入口，取消走 `agentxx_async_manager`，详见 [tui.md](tui.md) §2.7。
- **异步工具**：`agentxx_async_run` 把**一次工具调用**放到后台,
  提交的规格是 `AsyncWorkSpec{toolName, toolArgs}`。工具在**创建者**身上按名字查，两个来源都算：
  内置与中间件工具由执行图引擎持有，经 `AgentContext::builtinToolIndex` 拿到，例如
  `share_store` / 事件发布 / 后台任务族 / `agentxx_agent_run` 这些中间件贡献的工具；
  工具对象归引擎所有，任务期间先锁住 `AgentContext::engine` 再解引用，引擎没了按失败收尾。
  插件与动态注册的工具在 `AgentContext::toolRegistry` 里，用 shared_ptr 保活。两处都没有时
  运行期按失败收尾。参数原样转交，执行层补 `sessionId` / `tool_call_id` 与 `async_work_id`；
  前两个与前台调用一致，下游工具会读它们，`async_work_id` 是内部键，工具取取消令牌时
  据此改用任务自己的令牌。**权限在提交时按目标工具问一次**，走 `Topic::ToolPermissionCheck`
  这套与前台相同的中间件 —— 否则模型只要拿到 `agentxx_async_run` 的调用权就能绕过目标工具
  自己的限制；后台执行期间不再问人。
  **取消范围是任务自己**：`getSessionCancelToken` 在后台任务里返回任务令牌，而不是
  创建者会话的轮次令牌。因此打断轮次, 例如取消正在等的 `agentxx_async_await`, 只停止
  前台等待，后台任务继续跑；`agentxx_async_manager {opt:"cancel"}` / 运行超时 / 关停
  置位的也是这枚令牌，会顺带通知工具体：支持取消的工具会尽快收尾，其余可能跑到自己的
  超时，结果丢弃，见 8.2。
  执行体是发起方 `co_spawn` 出去的一具**独立后台协程**，发起方返回后它还在跑，
  `co_spawn` 必须传**可调用对象**而不是内联调用的临时闭包 —— lambda 协程帧只存闭包
  指针，临时闭包在语句结束即析构，后台协程恢复后访问它捕获的 `args` / `tool` 就是
  use-after-free, 测试 `async_tools` 的 `test_tool_closure_lifetime` 覆盖这条路径。
  **唯一不给异步启动的工具是 `agentxx_async_run` 自己**（启动方式为 `synchronous_only`,
  套自己只是递归地再提交一条同样的任务）；`agentxx_async_query` / `_await` / `_manager` /
  `_emit` 等其余后台任务工具都允许，等同于"在后台跑一次这个工具调用"。启动方式为
  `asynchronous_only` 的工具（`agentxx_agent_run`）不能直接调用，只能经 `agentxx_async_run`
  启动，直接调用按失败结果交回并写明原因。
  插件侧同一能力走 `submit_async_work` 的 `tool_name` / `tool_args_json`,
  旧布局填不出来时按 `ERROR_ARG` 拒。
  `agentxx_agent_run` 也在这一条路径上：后台执行时它经创建者总线请求 agent 会话服务
  （与会话表 `run_agent_session` 同一份实现）, 等这一轮跑完，结果文本带会话 id。

自动压缩这类内部委派没有 `tool_call_id`，一律同步等结果，不受开关影响。

### 8.1 三个时限各管一段

默认都是 0 = 不限，三者互不代替：

| 时限 | 从什么时候算 | 到什么时候为止 | 到点后 |
|---|---|---|---|
| `agentxx_async_run` 的 `queueTimeoutMs` | 延时结束那一刻（无延时 = 受理时） | 真正起跑前一刻 | 出队，终态 `failed`，`error` 写 `queue timeout: ... after N ms` |
| `agentxx_async_run` 的 `runTimeoutMs` | 真正起跑那一刻 | 任务结束 | 置任务取消令牌并叫醒等待方，终态 `canceled`，`error` 写 `run timeout: canceled after N ms (async_work run limit)`；工具体能取消就尽快停，否则继续跑、结果丢弃（与手动取消同一套，见 8.2） |
| `agentxx_async_await` 的 `timeoutMs` | 开始等那一刻 | 拿到结果 | 只结束这次等待, 返回 `timeout` 文本, **不改任务状态**，任务照旧在后台跑 |

- **延时不算排队时间**：`delayMs` 只是让条目留在队里等，排队计时从**延时结束那一刻**才开始
  无延时就从受理时开始。所以“延时 5 分钟 + 排队时限 1 分钟”不会因为延时而失败，
  只有延时结束后 1 分钟还没拿到名额才算超时；
- **改延时会重算排队起点**：`agentxx_async_manager {opt:"delay"}` 把排队计时改成
  “新延时结束 + `queueTimeoutMs`”。延时与排队时限的起点始终是同一个，不会出现
  “还在延时里就被判排队超时”；
- 任务表里 `queueRemainingMs` 与 `delayRemainingMs` 分别是排队与延时的剩余，
  前者还没起跑才带，后者还在延时中才带；两者都不带时说明正在跑或已经结束；
- 两条超时走同一个收尾函数, 依次发结果事件、通知界面、归还名额、队列补位,
  所以 `notify` 的自动投递与 `agentxx_async_await` 都能立刻拿到终态，不会挂到自己的超时；
- **`runTimeoutMs` 到点置任务令牌并通知工具体**，能不能停取决于工具是否检查这个令牌
  （命令类工具会轮询并杀进程）；不检查的会继续跑到自己的超时，结果丢弃。收尾按取消：
  结果事件、回调与通知照常发出，正文里写明运行超时；

### 8.2 取消是怎么做的

**排队中**, 含延时中：锁内把条目从队列里移除，然后立刻按终态收尾 —— 状态 `canceled`、
发 `agentxx.protect.event.async.done`、通知界面、给队列补位。等待方立即拿到结果，
不会有“取消了但 `await` 还在等”的空窗。

**运行中**：置这个任务的 `neograph::graph::CancelToken`，同时叫醒等待方。工具是从创建者身上
取出来、独立 `co_spawn` 出去跑的一具协程, 入口 `neograph::Tool::execute_async` 没有取消参数。
执行体在工具参数里注入内部键 `async_work_id`，工具经 `getSessionCancelToken(args)` 拿到的就是
**本任务的令牌**（限定创建者会话，见 `AsyncWorkManager::cancelTokenFor`）。所以：

- 取消任务 → 工具体能看到的取消源就是你置位的那枚令牌，支持取消的工具会尽快收尾；
- 打断轮次 → 只动会话轮次令牌，后台任务不受影响，继续跑完并照常投递结果。

仍然不保证立刻停下：不查令牌的工具会跑到自己的超时，任务层不再等它，结果丢弃。
运行超时到点走的是同一套动作（置令牌、按取消收尾），区别只在 `error` 写的是运行超时。

**等待本身不再轮询**：异步工具的执行方要同时等“工具跑完”“令牌置位”“运行超时”三件事，
以前是每 50 ms 醒一次看两个标志, 因为 `asio` 没有等待普通条件的原语，只能用定时器轮询。
现在改成一个 `AsyncWake`, 即共享的 `asio::steady_timer` 加原子计数：完成、取消、超时三条路径
都调 `signal()` —— 它在定时器还睡着时就 `cancel()` 掉，让 `wait()` 立刻返回并重新判断。
于是取消息是零延迟, 以前最坏 50 ms；空闲时不产生 wakeup, 以前每个在跑的工具任务
每秒 20 次空转。同一个原语同时把 `runTimeoutMs` 做到了毫秒级精度。

还剩下的限制, **未做**：

1. `neograph::Tool::execute_async` 没有“带取消令牌”的重载 —— 现在靠工具参数里的
   `async_work_id` 让 `getSessionCancelToken` 返回任务令牌，工具自己得在长循环里
   检查它才有协作取消；不查的工具仍会跑到自己的超时, 结果丢弃；
2. 取消目前是“立即终态”，没有中间的 `canceling` 状态 —— 需要工具真的停下并回报时才有意义。

## 9. 预算与背压

| 项 | 默认 | 配置键 |
|---|---|---|
| 事件记录数 | 256 | — |
| 等待数 | 256 | — |
| 单会话"待运行的事件输入" | 64 | — |
| 事件值随输入转存共享存储的阈值 | 8 K 字符, 与用户输入队列同一阈值 | `userInputSummaryLimitLength`, 在 `AgentConfig` 里 |
| 单值硬上限 | 1 MB | — |
| `await` 默认超时 | 30 s, 硬上限 5 min | — |
| 插件/内部等待默认投递模式 | `next-step` | `event.delivery` |
| 无客户端时照常跑完会话 | 关闭 | `event.allow_headless_turn` |

超预算的处理一律是"明确报错或丢弃 + 计数"，不静默排队：事件/等待超限时 `define`/`watch`
这两个内部入口返回错误文本；丢弃按原因分桶记在 `statsJson()` 的 `droppedByReason` 里。

## 10. 线程与生命周期

- 每个**根**一份 hub, 内置根与每个外部挂载根各一份，事件名在根内唯一；根与它的子代理
  共用这一份, 子代理上下文继承父或根的 `eventHub`, `eventHubOwned=false`；
- hub 状态只在它自己的 executor 线程上改；其他线程用 `postValue` / `postEnd`；
- 投递时会话不在 io 线程时 post 回所属 agent 的执行器再投, 这是防御路径,
  `makeSessionEventTarget` 里按 `host->ioCtx()` / `context->bus` 取；
- `BaseAgent` 关停：先取消本 agent 上的后台任务, 即 `AsyncWorkService::cancelByCreator`；自有
  `eventHubOwned` 的 hub 直接 `closeAll("shutdown")`, 取消全部等待与定时源，之后的投递
  一律丢弃并计数；借用父或根 hub 的根与子代理只按本上下文各会话的
  `session:<sessionId>` 分组取消自己登记的等待，不关闭共享 hub；关停回滚也不关闭共享 hub；
- 事件与等待**不持久化**, 生产者都绑在进程上；排队输入按"待确认"恢复的规则不变。
- **值**的正文与记录同生命周期: 值就在记录里, 记录被预算淘汰时正文一起释放;
  投递到会话的文本超过阈值时已写入该会话的库, 那个句柄随会话库一起删除。

相关代码：`agent/lib/include/agentxx/event/{naming,hub}.h`、
`agent/lib/src/event/{hub,hub_text}.cpp`、`agent/lib/include/agentxx/tools/event.h`、
`agent/lib/include/agentxx/agent/session_input_sink.h`、
`agent/lib/include/agentxx/agent/session_event_target.h` 与
`agent/lib/src/agent/session_event_target.cpp`。

## 11. 诊断

- `KeyMetrics`：`events.delivered` / `events.dropped` / `events.wait_timeouts`
  只看总体趋势；按原因分桶在事件中心自己的统计里；
- 加载快照, 由 `agentxx_test assembly_snapshot` / `--dump-diagnostics` 生成：新增 `event_hub` 段,
  含事件数/等待数/投递/丢弃/按原因分桶，不含值正文；
- `--dump-diagnostics` 另有 `## event hub` 段直接给整份 JSON；
- 日志前缀统一 `[event_hub]`，丢帧原因如 `no-session` / `busy` / `backlog` / `shutting-down` …
  原样写在日志里。

## 12. 插件侧

插件面**没有**事件中心的接口表, `agentxx.agent.event` 已删除。事件中心是主程序内部机制，
插件与它打交道的只有两处：

| 需求 | 用法 |
|---|---|
| 只把一条消息插入会话, 不需要值或状态 | `agentxx_agent_runtime` 的 `register_trigger` / `register_timer` |
| 通知别人"某频道的值变了" / 拿别人的当前值 | 广播表 `agentxx.broadcasts`, 含声明 / 发布 / 订阅 / 读 / 结束 |

### 12.1 插件发值：广播

```text
插件 publish_broadcast("plugin.chat.group42.progress", payload)   // 或 SDK publishPluginBroadcast
  -> 插件管理器按实例名补全属主 (短名 `progress` -> `plugin.<本实例>.<名字>`)
  -> BroadcastRegistry 写缓存并通知全部订阅者
  -> 事件中心若正为某个名字登记等待, 它的按名订阅同时收到这份值 (内部机制, 插件不参与)
```

写侧只能落在 `plugin.*` 里, 即 `plugin.<名>.*`, 框架**不补前缀**；读侧包括订阅、读当前值与
触发器，可以用全名指向主程序频道，如 `agentxx.agent.round.start`。

插件族只校验 `plugin.` 根，不限定后面的名字是不是本实例的：同一组织的多个插件可能复用
代码、同一功能由不同插件包提供实现，共用一段是正当需求。建议仍用自己的插件名
`plugin.<本实例插件名>.xxx`，这样频道属主记录与禁用或卸载时的整批回收
都清楚，但框架不强制。

### 12.2 事件中心的值事件与模型侧

- 事件中心自己发布的内置值事件都在 `agentxx.protect.event.*` 段, 含轮次 / 工具结束 / 定时器
  与后台任务结果; 插件可以订阅同名的广播频道观察它们；
- 模型侧发布用 `agentxx_async_emit`：可以指向任意合法事件名, 如 `agentxx.agent.event.*`、
  `agentxx.protect.event.*`、`plugin.<名>.*`, 能不能发由该事件的 `publishMask` 决定, 见 6.1；
  模型**自建**事件仍限在 `agentxx.agent.event.*` 且不能用 `agentxx.protect.*`；
  等待的分组标签 `groupKey`
  约定：主程序 agent 用 `session:<sessionId>`，插件可用 `plugin:<插件名>:<子分组>`
  或沿用同一格式；`listWaits` / `cancelWaitsOfGroup` 按标签精确过滤，标签不参与投递路由；
- 模型不再自己挂等待：后台任务结果由 `agentxx_async_run` 主动送回，要单拿一条用
  `agentxx_async_await {id}`；
- 一段时间内仍保留的能力：`register_wait` 这类"把值投递成会话输入"的动作只由主程序内部
  使用, 例如触发器与定时器、后台任务通知；插件要影响会话就让会话自己说, 用工具或用触发器。

尚未做的部分见第 13 节。

## 13. 已知取舍与未做的事项

- **触发器/定时器还没有并入事件中心**：`agentxx_agent_runtime` 的 `register_trigger` /
  `register_timer` 仍然自带一份合并、忙时丢弃与输入拼接，与事件中心的投递规则并存；
  原计划把它们改成"spec → `EventWaitSpec`"的参数转换，本轮没做, C ABI 与插件写法不变,
  纯内部调整，需要单独一轮改动加回归；
- **后台任务没有自己的会话，人工介入只在提交时**：权限只在**提交时**按目标工具判定一次,
  运行中的 HIL 中断不回弹；授权策略与询问处理链按会话生效，详见第 15 节；
- **模型侧不再能等任意事件/建定时器**：早期 `watch` 与 `after_ms`/`every_ms` 已删。
  插件订阅走接口表，模型只需要 `agentxx_async_await {id}`；以后需要“事件订阅”类异步内容时，
  在 `agentxx_async_run` 上扩展目标, 用工具名指代, 如子代理、事件订阅等；
- **事件不持久化**：刷新/重启后事件记录与等待都清空, 生产者都绑在进程上。

## 14. 测试

| 模块 | 覆盖 |
|---|---|
| `event_hub` | 记录状态机、回放、三种 `mode`、预算、名字校验、取消、`awaitOnce` 三种退出、定时源、记录不按时间回收、预算淘汰最旧的已结束记录 |
| `event_tools` | `agentxx_async_emit`：定义字段 `event`/`value`/`end`/`public_publish`/`label`、创建与计数、投递统计、收尾与幂等、发布权限, 默认只有创建者、`public_publish` 后公开、插件族拒绝内置源、失败形态 |
| `event_delivery` | 空闲/在跑/无驱动端/暂停态四种投递路径、轮末补入下一轮、端点停止后解绑、关停丢弃、展示消息的来源标记 |
| `event_subagent` | 后台任务立即受理、单一事件名与值里的 `asyncId`、经 `agentxx_async_run` 的受理文本、结果自动投递, 走驱动端或待注入、非法事件名拒绝、取消后仍发终态 |
| `async_work` | 任务表与状态机、每队列 FIFO 与额度、排队/运行的取消、任务表不按时间清扫、已结束项按条数与字节清理、结果留在任务项并在投递/查询时写入会话、指标计数、`listJson` 的 `queueAhead` 与提交序号倒序、工具任务的执行/失败/取消、运行超时按取消收尾与通知订阅者、`agentxx_async_await` 等待超时不取消任务 |
| `async_tools` | `agentxx_async_run`, 工具目标（含 `agentxx_agent_run`，按普通工具处理）、notify 默认与关闭、权限与参数; `_query`, 六档 group、单条 id、归属隔离; `_await`, 已完成/运行中/超时、运行中等待时自动通知不再插一份、结束后再 await 再给一份、`notify:false` 仍给正文; `_manager`, cancel / delay、id 数组、排队与运行超时、`*` 延时标记、终态与归属 |
| `plugin_broadcast` | 插件通知面, 含广播表与示例插件 `example_event`：声明与发布、发布权限、订阅与读当前值、结束流、禁用/启用/卸载的可逆性 |

`event_delivery` / `event_subagent` 每个用例都起一次本地模拟 LLM 服务，单模块耗时十几秒，
属预期。

## 15. 询问类总线事件 (权限与中断)

权限询问与中断询问走 `EventBus` 的请求-应答主题, 不经过事件中心; 两者共用同一套判定入口
(`permission_group.h` 的 `accessPolicyAnswer` 与 `askInterruptChain`):

1. **按会话取有效授权策略** (`AccessPolicy`: `ask` / `allow` / `deny`):
   - `allow`: 权限询问按允许作答; 中断询问按已处理、空结果 `{}` 继续;
   - `deny`: 权限询问按拒绝作答; 中断询问按取消作答 (`{"__Canceled__":true}`);
   - 两者都不向总线发请求。
2. **策略为 `ask` 时问功能埋点 `agentxx.agent.interrupt`**: 在根的注册表上求值, 请求字段见
   [plugins.md](plugins.md) §21.4; 回答 `{decision:"allow"|"deny"}` 时直接按该结果作答
   (不写规则表, 不发总线)。
3. **仍没有决定时发会话总线请求**: 权限询问走 `Topic::Permission`
   (`service.permission`, `RequestPermission` / `RespPermission`), 中断询问走
   `Topic::Interrupt` (`service.interrupt`, `RequestInterrupt` / `RespInterrupt`);
   会话运行时注册的应答器 (SessionIO) 把它变成界面上的待处理中断。

`RespPermission` 字段: `decision` (`Allow` / `Deny`)、`remember` (把这次选择记成规则)、
`allowAll` (把根默认授权策略切成 `allow`, 原 `fullAuth`)。`RequestAgentRun.accessPolicy`
(空 = 继承创建者会话) 与线协议 `WireSetAccessPolicy{agentId, sessionId?, accessPolicy}`
使用同一份 `AccessPolicy` 取值; 会话覆盖存在根共享的 `PermissionGroupState` 里, 会话移除时
清掉。

授权策略变化事件: 根默认变化时向根总线发 `Topic::PermissionAccessPolicy`
(`agentxx.agent.service.permission.access_policy`), 载荷 `EventAccessPolicyChanged{accessPolicy}`;
`AgentEndpoint` 订阅后向所有连接广播 `permission_state{agentId, accessPolicy}`。
