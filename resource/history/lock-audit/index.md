# 锁审计（agentxx + cxx_*）

## 基准

- 日期：2026-12-01
- 提交：`43469799`
- 难度：B
- 分类：调研

| 项 | 内容 |
| --- | --- |
| 状态 | 分析完成，未改代码（待用户决定是否删/换） |
| 范围 | `cxx_utilxx_base`、`cxx_utilxx`、`cxx_pluginxx`、`agent/lib`、`agent/client`、`agent/plugins` |
| 产出 | `plan.md`（线程架构 + 约 130 处锁的逐项表）、`work.md`（排查过程与发现） |

## 目标

回答两个问题：agentxx 与三个自研库里的锁**是否必要**、**能否删**；顺带把线程架构写清楚，
作为以后判断"这里该不该加锁"的依据。

## 一句话结论

**约 130 处互斥量里，只有 2 处是确定的浪费（两处 `static` RNG），5 处疑似冗余但要先确认线程归属，
其余 ~115 处都是必要的** —— 它们几乎全部集中在三条线程边界上：
client io ↔ UI、插件执行线程 ↔ io、各根 io ↔ 协议 worker。
架构上"业务状态无锁、锁只在边界"的目标基本达成；真正的毛病不是锁多，而是
**若干处临界区里做了阻塞等待/IO**（`plan.md` §8.2 归为 4 组），以及**没有任何 strand 兜底**。

## 线程架构（摘要）

13 类线程：client io（主线程）、TUI UI、agent io、agent/client 插件执行线程、工作池、
NetHub 网络线程、HTTP 服务 worker、A2A/ACP/MCP 自有线程、FFI 双 io + 收尾、
stdin 读线程、插件自有线程（chatbot/JS/codegraph/audio/screen/tsm）。

串行化靠三件事，优先级从高到低：

1. **一条线程跑一个 io_context**（项目代码里 `asio::make_strand` 为 0，这是隐含约束）；
2. **跨线程只 post / 走表调用异步契约**（受理在调用线程、收尾在 io 线程）；
3. **边界上的小临界区**（跨线程注册表 + 原子/COW 快照）。

## 关键结论

- **已删（4）**：
  - `net_hub.cpp:282`、`a2a_server.cpp:808` 的 `static` RNG → `thread_local`；
  - 产品名改编译期宏时顺带删掉的 `version.cpp` 产品名锁与 `http_client` 默认头锁。
- **疑似可删（5）——复查后全部保留**：`CheckpointStore`（上游契约本就面向并发使用）、
  `JsonlIoTransport::writeMu_`（端点对外接口，删了收益为零）、
  `PluginGraphNode` 类型登记（**实为必要**：插件线程写 / io 线程读）、
  `PluginManager::busBridgeMutex_`（多挂载共享表）、`client_plugin_kit` 内容快照锁。
- **可换（剩 5 处）**：`env.h`、日志 sink 注册表、限流/防抖
  （`stream.h` 两处）、`observability` 错误串。已处理：`version.cpp` 产品名锁、
  `http_client` 默认头锁（随编译期标识）、`system.cpp` 的系统名 / WSL 判定
  （改 `std::call_once`）。PowerShell 探测缓存**故意保留互斥**（支持 `forceRefresh`）。
- **必留（~115）**：只有两类理由 —— 跨线程注册表（创建/查询/删除分处不同线程）、
  异步操作契约的提交点（"恰好一条结果"的判定需要临界区）。
- **风险（非"锁太多"，而是"锁里等太久"）**：
  1. `system_monitor::querySync` 锁内 `io.run()`；
  2. `rag_search::buildMutex` 持锁跨 embedding 网络等待；
  3. `filesystem::lockPathBlocking` 1 ms 自旋（异步版已存在）；
  4. NetHub `runSync`/`shutdownOwner`、chatbot `runOnIoBlocking`、`netCallWait` 这类
     阻塞握手，与"插件执行线程不得同步等"的规定冲突，靠超时兜底；
  5. 锁序只在两处注释里记录，没有集中文档。

## 关键决策

- **只出文档、不动代码**：删锁前提是"线程归属"成立，而其中有 5 处需要先加断言验证；
  一次性全删的风险收益比不划算。删的范围与验证步骤已写进 `plan.md` §7 / §9。
- **必留项按两类理由归纳**，不逐条写反例：逐条写 115 条反例读起来没有增量信息。
- **统计口径固定**：只算项目自己声明的 mutex / recursive_mutex / shared_mutex，
  平台分支各算一次；与 `plan.md` §10 的命令一致，便于复跑核对。

## 偏差

- 计划里没预料到"阻塞握手"会成为主要风险，实际审计后单独列为一类（`plan.md` §8.2 第 4 条）。
- 未做运行期验证（本次不改代码），因此"疑似可删"的 5 处保持待确认，而不是直接判可选删。
