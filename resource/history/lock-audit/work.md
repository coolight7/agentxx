# 实施记录：锁审计

## 进度

- [x] 梳理线程清单（创建点、职责、数量）
- [x] 全量枚举锁（三个自研库 + `agent/lib` + `agent/client` + `agent/plugins`）
- [x] 逐模块判定（必要 / 必要(握手) / 可换 / 可删 / 可优化）
- [x] 汇总可删、可换、必留清单与风险项
- [x] 写入 `plan.md`（逐项表）与 `index.md`（结论卡片）
- [ ] 待用户决定：是否按 §7.1/§7.2 实际删锁；若删，按 `plan.md` §9 验证

本次**没有改动任何代码**，只有文档。原因：任务是"分析并记录"，
且"删锁"属于高风险改动，需要先确认线程归属（见 §7.2 的 5 处）。

## 覆盖情况

| 范围 | 扫描文件数 | 互斥量 | 条件变量 | 备注 |
| --- | --- | --- | --- | --- |
| `cxx_utilxx_base` | `include/` + `src/` 全部 | 14 | 1 | 含平台互斥的两套（Linux/Windows 各一份 `system.cpp` 分支） |
| `cxx_utilxx` | `include/` + `src/` 全部 | 8 | 1 | HTTP 客户端/服务端、NetHub、TCP |
| `cxx_pluginxx` | `include/` + `src/` 全部 | 21 | 0 | 集中在 runtime / op_driver / instance_base / kit |
| `agent/lib` | `include/` + `src/` 全部 | 48 | 1 | 协议服务端占 18 |
| `agent/client` | `include/` + `src/` 全部 | 5 | 0 | 全部在 client io ↔ UI 边界 |
| `agent/plugins` | 26 个插件目标（其中 10 个带锁） | 36 | 11 | 与插件自有线程数量直接相关 |
| 合计 | — | **约 130** | **14** | 不含第三方库自带的锁 |

统计口径：只算项目自己声明的锁（`std::mutex` / `std::recursive_mutex` /
`std::shared_mutex`），不算 `std::lock_guard` 等使用点；`mutable` 修饰同一处只算一次；
Linux/Windows 分支各一份的实现分别计数（因此 `system.cpp` 出现 5 行）。

## 排查方式

1. 先按目录 grep 声明行（`plan.md` §10 的命令），拿到"位置 → 变量名"的原始清单。
2. 对每处读声明附近的注释与使用点，判断：
   - 这块状态由哪条线程写、哪条线程读；
   - 是否存在 post/表调用/握手把它跨过去；
   - 若只有一条线程，是否只是在"防御未来"。
3. 交叉验证线程归属：用 `std::thread` 创建点（13 类线程）与 `io_context::run()` 调用点
   确认"一个 io_context 只有一条线程跑"，这是绝大多数"无锁状态"的前提。
4. 对存疑项（§7.2 的 5 处）不直接判"可删"，而是写成"需加断言确认"，
   避免把"当前恰好单线程"当成"永远单线程"。

## 关键发现

1. **锁的分布正好等于线程边界**：`agent/client` 5 把全在 io↔UI；`cxx_pluginxx` 21 把
   全在"插件执行线程↔io"；`agent/lib` 大半在"各根 io↔插件线程/协议 worker"。
   没有为了吞吐而设的锁，也没有保护大块业务状态的锁。
2. **没有 strand**：全仓 `asio::make_strand` 为 0，串行化完全依赖"一 io_context 一线程"。
   这是隐含约束，`plan.md` §8.1 已把它写成风险。
3. **阻塞握手集中在 5 类**：NetHub `runSync`/`shutdownOwner`（5 s）、
   `filesystem::lockPathBlocking`（1 ms 轮询）、`netCallWait`（websearch/rag/chatbot）、
   chatbot `runOnIoBlocking`（25 s）、`system_monitor::querySync`（锁内 `io.run()`）。
   它们与"插件执行线程不得同步等"的规定相冲突，目前靠超时兜底。
4. **两处 `static` RNG 加锁是纯浪费**：`net_hub.cpp:282`、`a2a_server.cpp:808`，
   改 `thread_local` 即可删。
5. **临界区过大 3 处**：`rag_search::buildMutex`（跨网络等待）、
   `system_monitor::queryMutex`（跨 `io.run()` + 文件 IO）、
   `SessionStore::mutex_`（覆盖整段 sqlite 调用）。
6. **两处平台差异**：`cxx_utilxx_base/include/utilxx_base/log.h:174` 的锁只在
   libc++/Android 下编译（标准库有 `std::atomic<std::shared_ptr>` 时不存在）；
   `system.cpp` 的探测缓存 Linux/Windows 各一份。
7. **`SessionStore::mutex_` 不是防御锁**：插件表 `agentxx.agent.session` 的查询/写入在
   插件执行线程上执行（`plugin_manager_vtable.cpp:3634` 调 `viewMessageExists`），
   与会话 io 线程并发，共用同一个 sqlite 连接。这是"必须留"里最容易被误判的一条。

## 后续变更（审计之后动的锁）

2026-12 的"产品名改编译期宏"改动顺带删了审计里列为"可换"的两把锁:

1. `cxx_utilxx_base/src/version.cpp` 的产品名读写锁 —— 产品名改为编译期宏
   `XX_PRODUCT_NAME` (构建时由使用方声明), `productName()` / `productToken()`
   直接返回常量, 不再有运行期存储与互斥量。
2. `cxx_utilxx/src/http_client.cpp` 的默认请求头缓存锁 —— 产品名不可变后,
   默认头用函数内 `static` 一次性构造 (magic static), 原本"标识变了就换快照"
   的堆上快照也不再需要 (顺带少了一处从不释放的内存)。

其余结论不变。

## 与计划不一致的地方

- 原计划想给每把锁标"删了之后谁会崩"，实际只能对**可删候选**给出确定结论；
  对 115 处必留项改成按"两类理由"归纳（跨线程注册表 / 异步契约提交点），
  逐条写反例意义不大。这在 `plan.md` §7.4 里写明了。
- 计划里没有列"阻塞握手"这一类，实际审计发现它是风险最高的一组，单独加成 §8.2 的第 4 条。

## 留给后续的注意事项

- 真删 `plan.md` §7.2 的 5 处前，先按那里的"确认方式"加临时断言跑一遍测试；
  确认后建议保留注释说明"此处依赖单线程假设"。
- 若要动 `SessionStore::mutex_`（把 DB 收进一条线程），会牵动 TUI 分页、
  共享存储工具与 `agentxx_share_store`，是一次结构改动，不宜和删锁混在一起做。
- `PluginHostControlRegistry` 只增不减是内存问题（每实例约 100 字节），不是锁问题，
  已记在 `plan.md` §8.2 第 6 条，本次未处理。
- 复跑审计用 `plan.md` §10 的三条 grep；统计口径与本文一致时数字应当稳定。
