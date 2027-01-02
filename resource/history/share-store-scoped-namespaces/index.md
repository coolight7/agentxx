# 共享存储: 作用域 + 命名空间 + 去掉值的存活时间限制

## 基准

- 日期：2026-12-04
- 提交：`0b510131`
- 难度：A
- 分类：新功能

## 目标

1. share store 的键从"会话 + 单个自增 id"改成"作用域 + 命名空间 + id"：
   作用域在每次写入时单独指定，不与命名空间绑定，为以后跨 session、跨 agent、
   跨进程共享同一份 call / event / broadcast 留出位置。
2. 去掉后台任务条目与事件记录的存活时间限制（`async_work.linger_ms`、
   事件记录的 `ttl` / `linger`），值不再因为时间到了被丢掉。
3. 所有后台任务的结果正文都写入 share store，条目保留引用 id；条目只留
   状态、预览和引用，不再截断正文，也不再按时间清扫。
4. share store 改成每个 (作用域, 命名空间) 一份最近使用缓存（LRU，3 条），
   所有值写数据库；单值超过 8 KB 时不进内存缓存，避免几条大结果把内存占满。
5. 事件值默认写入 host 作用域（`StoreNamespace::Event`），任何会话、任何 agent
   都能按 id 取回；工具输出与用户输入保持现在的做法——超过阈值才写 share store。
6. 插件接口与 FFI 允许破坏性重构（最低兼容版本刚提升过，还没有发布 release），
   本次直接把共享存储相关接口改成带作用域与命名空间的形式。

## 状态

已实施完成（代码、测试、文档、插件与配置生成物均已更新）。实施记录见 `work.md`。

## 范围

涉及：

- 存储核心：`SessionStore`（会话库 `store` 表）、新增 `ValueStore` / `StoreRegistry`、
  `MiddlewareContext` 的共享存储成员（移除，改到 `AgentContext::store`）
- 写入方：`agentxx_share_store` 工具、工具输出压缩、用户输入压缩、注入输入压缩、
  事件值、后台任务结果
- 读回方：`agentxx_share_store` 工具、`agentxx_async_query` / `agentxx_async_await`、
  事件等待回放、插件会话接口、后台任务插件接口
- 配置与诊断：`AgentConfig`、运行期配置解析、`assembly_snapshot`、基准内存统计
- 测试与文档：见 `plan.md` 第 6 节与第 3.9 节

明确不做：

- 广播频道的值不转存。转存的目的是避免 LLM 上下文过大，广播的值不进上下文；
  频道当前值继续留在内存，随频道结束、删除或插件卸载回收。
- 事件记录的元信息不写数据库。去掉时限后，记录活到进程结束或被 256 条预算淘汰。
- 不做跨进程锁与共享库文件协商；`Host` 作用域目前是单进程内的一个库文件，
  以后需要跨进程时在同一条接口上扩展。

## 关键决策

- `StoreNs` 改名为 `StoreNamespace`；`Async` 与 `Event` 合并为 `Event`
  （后台任务结果本质上也是事件值，共用一份 id 空间）。保留 `Broadcast`
  作为预留命名空间，本次没有写入者。
- 作用域与命名空间正交：写入 API 形如 `put(scope, ns, value)`，调用方显式给
  作用域；命名空间只决定 id 空间与用途，不再隐含"一定存会话库"。
- 作用域取值 `Session` / `Agent` / `Host`；`Session` 带会话 id，`Agent` 带 agent id，
  `Host` 不带 id。对模型展示的句柄里，作用域与命名空间默认值一致时省略前缀。
- 事件值默认 `Host` 作用域；后台任务结果跟随事件，也用 `Host` 作用域。
- 工具输出用 `Call` 命名空间、用户输入与注入输入用 `Input` 命名空间，
  二者都在 `Session` 作用域，只有在超过现有阈值时才写 store。
- 单值超过 8 KB 不进内存缓存：读的时候直接查库。缓存按 (作用域, 命名空间) 分开，
  容量 3 条，命中即返回，未命中回库并填回缓存。
- 后台任务条目去掉正文与时限，只留 `resultRef`（引用）、`resultPreview`（开头片段）
  和 `resultBytes`；正文只有 store 一份。
- 提示文本从"纯数字 id"改成 `[作用域/]命名空间:id`，例如 `event:12`、`call:7`；
  旧消息里的纯数字提示按 `tool` 命名空间解析，历史内容仍可读。
- 插件会话接口表换新 IID（`agent_session2`，改签名按规则必须换 IID），共享存储
  两个成员直接增加 `scope` 与 `namespace` 参数；`agentxx_agent_runtime` 的后台任务
  查询返回增加 `resultRef` / `resultPreview` / `resultBytes`。

## 结论

- 存储键 = 作用域 + 命名空间 + id；作用域在每次读写时单独给出，命名空间只管 id 数列与用途。
- 事件值与后台任务结果写在主程序作用域的 `event` 命名空间，任何会话、任何 agent 都能按
  `event:<id>` 取回；工具输出与用户输入保持“超阈值才写”，分别写 `call` / `input`。
- 事件记录与后台任务条目不再按时间回收：记录活到进程结束或被 `maxEvents` 预算淘汰，
  任务条目活到进程结束。大值只存在库里，内存占用与小值无关。
- 会话库 schema v4 把旧行整体归入 `tool` 命名空间，历史提示里的纯数字 id 仍可读。
- 插件会话表换 IID `agentxx_agent_session2`，两个共享存储成员带 `scope` / `ns`。

长期保留的结论已搬进 `docs/zh-cn/design/index.md`（共享存储与句柄一节）、
`docs/zh-cn/design/events.md`（大值存放与任务表）与 `docs/zh-cn/design/plugins.md`
（§8.1.3 共享存储）。
