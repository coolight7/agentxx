# 共享存储支持多进程访问

## 基准

- 日期：2026-12-04
- 提交：`abc0534a`
- 难度：B
- 分类：新功能

> **方向已变**: 讨论后确定“存储只属于会话”, 不再建 `host.db` / `agent/*.db`,
> 多进程问题由“不共享”解决。本目录只保留当时的问题分析与方案调查,
> 实际实施见 [../store-session-only/index.md](../store-session-only/index.md)。

## 目标

同时启动多个 agentxx 进程（同一份 `data_dir`）是常见用法。现在共享存储的
`Host` 作用域（`sqlite/store/host.db`）与 `Agent` 作用域（`sqlite/store/agent/{id}.db`）
在多进程下会互相覆盖，需要在不改变现有接口（插件 `scope` / `ns` 参数、工具句柄、
FFI）的前提下做到：

1. 多个进程并发写入不丢数据、不产生重复 id。
2. 一个进程写入的内容，另一个进程能读到（含 `update` 后的新内容）。
3. 竞争、崩溃、版本不一致时不把整个进程带坏：能降级就降级，不能写就明确报错。
4. 单进程路径的性能不下降（缓存命中率、写入次数、读放大都要看住）。
5. 旧库文件与旧会话库继续可用，插件与配置的兼容面尽量小。

## 状态

设计完成，等待确认 `plan.md` 第 15 节的四个决策点后开始实施。

## 范围

涉及：

- 存储核心：`agentxx::store::SqliteStore` / `StoreRegistry` / `ValueStore`
  （`agent/lib/include/agentxx/store/value_store.h`、`agent/lib/src/store/value_store.cpp`）
- 会话作用域取号：`SessionStore::addShareStoreItem` / `shareStoreLastId`
- 进程身份与库路径：`AgentHost::storeRegistry`、`BaseAgent::init` 的 `value_store` 步骤
- 配置与生成物：`config-keys.md`、`agent/schema/config-keys.json`
- 测试：新增多进程集成测试模块；现有单进程测试保持通过
- 文档：`docs/zh-cn/design/index.md`（共享存储与句柄一节）、`events.md`、`plugins.md`

明确不做：

- 不做跨机器共享（网络文件系统上的 SQLite 行为不可靠，文档写明不支持）。
- 不改 `agentxx_share_store` 的句柄格式与 `agentxx_agent_session2` 的表结构。
- 不为跨进程共享新增服务端进程或消息队列（只依赖 SQLite 与文件锁）。
- 不做自动清理与容量上限（沿用现有"条目只增不删"的结论，另立任务）。

## 关键决策（待确认）

1. `Host` 作用域定义为**数据目录级**（跨进程共享），而不是"整个进程"。
2. `Agent` 作用域默认**按进程实例隔离**（库文件名带实例标识），需要跨进程共享时
   由配置或插件显式选择共享命名。
3. 库版本高于本程序时**只读降级**（能读则读，写操作报错），不像会话库那样直接拒绝打开。
4. 新增 `share_store.*` 四个配置键（作用域模式 / 实例标识 / busy 重试预算 /
   `data_version` 缓存窗口）。

详细取舍见 `plan.md` 第 3、4、8 节。
