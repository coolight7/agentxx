#pragma once

#include "agentxx/agent/async_wake.h"
#include "agentxx/base/subagent_task.h"
#include "agentxx/event/events.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/store/store_types.h"
#include "agentxx/verify/task_module.h"
#include "asio/awaitable.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace asio = ::boost::asio;

namespace neograph::graph {
class CancelToken;
} // namespace neograph::graph

namespace agentxx {
namespace util {
class KeyMetrics;
} // namespace util

namespace agent {

class AgentConfig;
class AgentContext;
class AgentHost;

/// 等终态的等待登记: 任务进入终态时由管理器置位并叫醒一次
/// - 只做唤醒, **不带正文**: 等待方醒来后自己读任务表 (正文只有一份来源)
struct AsyncResultTicket {
    explicit AsyncResultTicket(asio::io_context::executor_type executor) :
        wake(std::make_shared<AsyncWake>(std::move(executor))) {}

    std::shared_ptr<AsyncWake> wake;
    /// 任务已进入终态 (或管理器已取走等待登记)
    std::atomic<bool>          ready{false};
};

/// 异步任务种类
/// - `Agent`: 启动一个 agent 跑任务 (子代理形态)
/// - `Tool`: 把一次工具调用放到后台跑 (创建者工具表里的同名工具; 结果同样走事件)
enum class AsyncWorkKind : int { Agent = 0, Tool = 1 };

/// 异步任务状态
enum class AsyncWorkState : uint8_t {
    Queued = 0,
    Running,
    Finished,
    Failed,
    Canceled,
};

/// 后台任务的中断 (权限询问/人工中断) 处理策略
/// - `Bubble`: 冒泡到创建者会话 (创建者已销毁时按拒绝)
/// - `Deny`:   一律拒绝
/// - `Allow`:  一律允许 (人工中断用空结果 resume)
enum class AsyncInterruptPolicy : uint8_t { Bubble = 0, Deny = 1, Allow = 2 };

/// 状态/种类/策略的稳定文本 (`queued`/`running`/... 用于 JSON 与日志)
std::string_view toString(AsyncWorkState state) noexcept;
std::string_view toString(AsyncWorkKind kind) noexcept;
std::string_view toString(AsyncInterruptPolicy policy) noexcept;

/// 中断策略解析 (`bubble`/`deny`/`allow`); 无法识别时返回 false
bool parseInterruptPolicy(std::string_view text, AsyncInterruptPolicy* out) noexcept;

/// 事件阶段 (提交方回调用; 与插件接口表的取值一一对应)
/// - 队列从排队到起跑才发 `Started`; 终态只有 `Finished` 或 `Canceled` 之一
/// - 回调都在容器 io 线程上、同一任务串行触发
enum class AsyncWorkEventPhase : uint8_t { Queued = 0, Started = 1, Finished = 2, Canceled = 3 };

/// 提交方的任务事件回调 (`Queued` / `Started` / `Finished` / `Canceled`)
/// - `payload` 带 `asyncId` / `kind` / `name` / `queueAhead` / `hasError` / `canceled` / `error`
/// - **在容器 io 线程调用, 必须快速返回**: 不得同步阻塞 (整个进程的会话都在这条线程)
using AsyncWorkEventFn = std::function<void(AsyncWorkEventPhase, const utilxx_base::Json&)>;

/// 提交参数: 自包含, 提交后不再回读创建者 (快照在手)
///
/// 派生配置清单默认全空 (= 现状子代理: 只有内置工具), 要什么就列什么。
/// 子代理任务参数 (名字 / 提示词 / 消息 / 工具策略 / 继承 / 结果标识 / 事件名)
/// 继承自 [SubagentTask], 与委派请求 `events::SubagentBatchItem` 共用同一份字段定义;
/// 这里只加后台任务自己的归属 / 队列 / 时限 / 回调 / 工具任务参数。
struct AsyncWorkSpec : SubagentTask {
    /// 名字默认 `async` (任务表的显示名; 模型工具提交时会被换成子代理名或工具名)
    AsyncWorkSpec() { name = "async"; }

    AsyncWorkKind kind = AsyncWorkKind::Agent;

    /// 任务 id (`async-<n>`; 由管理器分配, 同时是该任务 agent 的 sessionId)
    /// - 提交方不需要填; 内部使用
    std::string asyncId;

    /// 归属账本 (由提交入口填; C++ 调用方可留空 = 不使用创建者上下文)
    std::string creatorAgentId;
    /// 创建者会话: 结果事件与 HIL 的去处; 可空
    std::string creatorSessionId;
    /// 排队与额度的分组键; 空 = creatorAgentId
    std::string queueKey;

    /// 归属标记 (日志/诊断用; 插件提交时填 `plugin:<实例名>`)
    /// - 插件禁用/卸载按它整批取消 (`AsyncWorkService::cancelByOwner`)
    /// - 模型工具提交的任务为空 (归属看 creatorAgentId / creatorSessionId)
    std::string owner;

    /// 模型名; 空 = 创建者的 subagent 模型
    std::string model;

    /// 显式挂载清单 (空 = 不挂, 与现状子代理一致)
    /// - 与继承来的 [SubagentTask::inherit] 可共存: 显式清单在继承之后叠加
    std::optional<utilxx_base::Json> plugins; ///< 与 yaml `plugin.mount` 同构
    std::vector<std::string>         mcpServers;
    std::vector<std::string>         skills;
    std::vector<std::string>         memoryFiles;
    std::vector<std::string>         ragDocs;
    std::string                      workDir;  ///< 空 = 跟随创建者
    std::string                      language; ///< 空 = 跟随创建者
    std::vector<std::string>         permissionAllowPaths;
    std::vector<std::string>         permissionDenyPaths;

    /// 会话持久化: 目录 = {创建者会话目录}/agent/{asyncId}, sessionId = asyncId
    /// - 空 = 跟随创建者配置 `async_work.session_store`
    /// - 开启时任务自己的会话写入磁盘 (事后可回看; 不做重启后继续跑)
    std::optional<bool> sessionStore;
    std::string         sessionStoreDir; ///< 空 = {创建者会话目录}/agent
    /// 由提交入口算出的存储根 (内部使用; 也是会话独占的键)
    std::string sessionStoreRoot;

    /// 中断策略与时限
    /// - `中断策略` 为空 = 跟随创建者配置 `async_work.interrupt_policy` (默认 bubble);
    ///   单次提交可直接指定, 覆盖配置 (插件/内部调用用法)
    std::optional<AsyncInterruptPolicy> interruptPolicy;
    std::chrono::milliseconds           interruptTimeout{0};

    /// 排队超时 (毫秒; <= 0 = 不限制)
    /// - 计时起点是**延时结束那一刻** (没延时就是提交时刻): 延时本来就规定
    ///   "什么时候才允许跑", 不该再拿排队超时把它自己耗掉
    /// - 到点还没拿到名额: 任务出队并按 `failed` 收尾 (`error` 写明 queue timeout),
    ///   结果事件照发 (等它的人不会挂到自己的超时)
    std::chrono::milliseconds queueTimeout{0};

    /// 运行超时 (毫秒; <= 0 = 不限制)
    /// - 计时起点是**起跑那一刻**: 排队与延时都不算
    /// - `kind=tool`: 到点立即按 `failed` 收尾 (执行体继续跑, 结果丢弃)
    /// - `kind=agent`: 到点置取消令牌 (引擎在下一个检查点停), 同样按 `failed` 收尾
    std::chrono::milliseconds runTimeout{0};

    /// 起跑延时 (毫秒; <= 0 = 不延时)
    /// - 到点之前任务**一直算排队中** (`queued`), 只是不会被 `pump` 取出执行;
    ///   它也不挡后面排队的任务 —— 延时项留在队列里被跳过, 名额让给能跑的
    /// - 剩余延时可被 `AsyncWorkService::startNow` 提前抹掉 (模型侧用
    ///   `agentxx_async_manager {opt:"delay", delayMs:0}`)
    std::chrono::milliseconds delay{0};

    /// 结果: 事件名固定 `agentxx.agent.async.done`, 此处只决定是否额外投递会话
    /// - 空 = 不投递; `next-step` / `inject` / `next-turn`
    std::string notifyDelivery;

    /// 任务事件回调 (空 = 不回调): 排队/起跑/终态各一次
    AsyncWorkEventFn onEvent;

    /// ---- 以下两项只在 `kind == Tool` 时使用 ----
    ///
    /// 要后台执行的工具名, 在**创建者**身上按名字查, 两个来源都算:
    /// - 内置 / 中间件工具 (share_store / 事件发布 / 后台任务族等) 由执行图引擎持有,
    ///   经 `AgentContext::builtinToolIndex` 拿到 (任务期间锁住 `AgentContext::engine`);
    /// - 插件与动态注册的工具在 `AgentContext::toolRegistry` 里。
    ///
    /// 两处都查不到 (或创建者已释放) 时任务直接失败。工具参数原样传给它 —— 与前台调用
    /// 同一套执行语义 (权限已在提交时问过, 结果压缩在事件/任务表侧按大小截断)。
    std::string       toolName;
    utilxx_base::Json toolArgs = utilxx_base::Json::object();

    /// 以下一项由提交入口按 `AgentConfig` 填入 (调用方可不管)
    size_t maxConcurrent = 3; ///< 本队列的并发额度

    /// 派生基准配置 (提交入口填: 创建者 `AgentContext::agentConfig` 的强引用)
    /// - 持有它即保证"创建者已销毁也能派生"; 为空时退回创建者上下文取
    std::shared_ptr<AgentConfig> baseConfig;
};

/// 在会话总线上注册固定的权限/中断应答器 (`deny` / `allow` 策略)
///
/// 后台任务不保证有前台界面, 不能把所有询问都冒泡给人 (`bubble`)。不冒泡时
/// 总得有人在会话总线上回答:
/// - 权限询问 (`Topic::Permission`, 权限中间件的 INTERRUPT 分支):
///   `allow` → 一律允许, `deny` → 一律拒绝; 两者都不"记住选择"、不切完全授权
/// - 其他 HIL 中断 (`Topic::Interrupt`, 如询问节点): `allow` 用空结果 (`{}`) 恢复
///   (等价跳过该询问), `deny` 应答 `handled=false` 并带 `__Canceled__` 标记
///   (AgentRunner 据此抛取消，不会 resume)
///
/// 响应器只拿策略拷贝, 不引用外部对象; 总线随子会话/上下文销毁, 不需要注销。
///
/// - `args`:
///     - [bus] 会话总线; 为空或 [policy] 为 `Bubble` 时什么都不做
///     - [policy] `Deny` / `Allow`
void installAsyncInterruptResponders(
    const std::shared_ptr<agentxx::events::EventBus>& bus,
    AsyncInterruptPolicy                              policy
);

/// 提交应答 (队列不限条数, 因此只有"受理/拒绝"两种)
struct AsyncWorkSubmitResult {
    bool           accepted = false;
    std::string    asyncId; ///< `async-<n>`; 同时是该任务 agent 的 sessionId
    AsyncWorkState state   = AsyncWorkState::Queued;
    size_t         queueAhead = 0;
    /// 实际生效的起跑延时 (毫秒; 0 = 不延时)
    int64_t        delayMs = 0;
    std::string    error; ///< accepted=false 时的原因
};

/// 任务条目的展示视图 (查询、列表与界面显示用; 不含调度与运行期对象)
struct AsyncWorkView {
    std::string    asyncId;
    AsyncWorkKind  kind  = AsyncWorkKind::Agent;
    AsyncWorkState state = AsyncWorkState::Queued;
    std::string    queueKey;
    std::string    creatorAgentId;
    std::string    creatorSessionId;
    /// 归属标记 (插件提交时为 `plugin:<实例名>`; 模型提交为空)
    std::string    owner;
    std::string    agentId; ///< 运行期 registry id (结束后仅用于日志关联)
    std::string    name;
    std::string    model;
    int64_t        createdAtMs  = 0;
    int64_t        startedAtMs  = 0;
    int64_t        finishedAtMs = 0;
    /// 提交时的起跑延时原值 (毫秒; 0 = 不延时; 任务表展示用)
    int64_t        delayMs = 0;
    /// 排队超时与运行超时 (毫秒; 0 = 不限制; 任务表展示用)
    int64_t        queueTimeoutMs = 0;
    int64_t        runTimeoutMs   = 0;
    std::string    error;
    bool           hasError  = false;
    bool           canceled  = false;
    bool           delivered = false; ///< 结果事件是否已发布到事件中心
    /// 结果正文 (任务项保留一份; 超过内存预算的旧任务会连同正文一起清理)
    /// - 投递到会话时才写入该会话的存储, 句柄由会话自己读回
    std::string    resultText;
    /// 结果正文的开头片段 (列表与插件展示用; 固定 200 个字符以内)
    std::string    resultPreview;
    /// 结果正文字节数
    size_t         resultBytes = 0;
    /// 提交序号 (单调递增; 列表按它倒序, 最近提交的排在前面)
    uint64_t       seq = 0;
};

/// 任务条目的内部状态 (调度、运行与收尾用; 查询与展示不读)
struct AsyncWorkInternal {
    /// 正在等这条任务终态的调用 (等待只在内存里, 终态时就清空)
    std::vector<std::weak_ptr<AsyncResultTicket>> waiters;
    /// 结果已被调用方接管: 收尾时不自动投递到创建者会话
    /// - 工具侧主动取消时置位 (`cancel` 的 `claimResult`), 与"有等待登记"同一效果
    bool sessionDeliverySuppressed = false;
    /// 受检任务模块 (`verify::TaskModule`) 里这条任务的记录编号 (与提交序号相同)
    uint64_t taskId = 0;
    /// 结果已被调用方取走（受检模块里登记过 `claim_result`；核对用）
    bool claimed = false;

    AsyncWorkSpec                                 spec;
    std::shared_ptr<neograph::graph::CancelToken> token;
    std::weak_ptr<AgentContext>                   creatorCtx;
    /// 创建者的关键指标 (提交时取得; 任务收尾时记账)
    std::shared_ptr<agentxx::util::KeyMetrics> metrics;
    /// 起跑到期时刻 (steady 毫秒; 0 = 不延时; 到期后 `pump` 才会取出执行它)
    int64_t                                    delayUntilSteadyMs = 0;
    /// 排队超时到期时刻 (steady 毫秒; 0 = 不限制; 到点仍未起跑按失败收尾)
    int64_t                                    queueDeadlineSteadyMs = 0;
    /// 运行期唤醒器 (起跑时创建; 完成/取消/到期都经它叫醒等待方)
    std::shared_ptr<AsyncWake>                 wake;
};

/// 任务条目 (任务表: 查询与界面展示用; 不含上下文正文)
/// - 展示字段继承自 [AsyncWorkView], 可直接写 `entry.state` / `entry.name`
/// - 调度与运行期对象在 [internal] (`entry.internal.spec` 等), 展示代码不读
struct AsyncWorkEntry : AsyncWorkView {
    AsyncWorkInternal internal;
};

/// 异步任务管理器 (进程一份, 挂在 [AgentHost] 上)
///
/// 一次任务 = 一次后台执行 (`kind` = agent / tool), 提交即可, 结果统一走事件。
/// 每队列 (默认按创建者) 一条 FIFO + 额度, 队列只在内存 (进程退出即丢)。
///
/// 线程模型: 提交/取消/查询可在任意线程 (内部加锁); 队列推进与任务运行在容器
/// io 线程上。
class AsyncWorkManager : public std::enable_shared_from_this<AsyncWorkManager> {
public:

    explicit AsyncWorkManager(std::weak_ptr<AgentHost> host);
    ~AsyncWorkManager();

    AsyncWorkManager(const AsyncWorkManager&)            = delete;
    AsyncWorkManager& operator=(const AsyncWorkManager&) = delete;

    /// 提交一个后台任务 (任意线程)
    /// - 只做校验 + 入队, 立即返回; 只有"未启用"与"参数非法"会被拒,
    ///   **不会因额度/排队条数被拒**
    AsyncWorkSubmitResult submit(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator);

    /// 取消单条 (运行中 → 置取消令牌并叫醒等待方; 排队中 → 直接出队并按终态收尾)
    /// - 两种情形都发结果事件 (`agentxx.agent.async.done`), 等它的人不会挂到自己的超时
    /// - `claimResult` 为真时接管结果: 收尾仍发广播事件, 但**不再投递给创建者会话**
    ///   (调用方已经在自己的工具结果里写清了取消, 再插一条事件消息就是重复)
    bool cancel(std::string_view asyncId, bool claimResult = false);

    /// 抹掉一条排队中任务的剩余延时, 让它在本次 pump 里就能起跑
    /// - 只对 `Queued` 条目有效 (运行中/终态/不存在返回 false)
    /// - 原本就没有延时也返回 true (调用方语义是"让它立刻排队起跑")
    bool startNow(std::string_view asyncId);

    /// 调整一条排队中任务的起跑延时 (毫秒; 0 = 移除延时, 立即排队起跑)
    /// - 只对 `Queued` 条目有效; 排队超时的计时起点跟着延时重算
    /// - `return`: `true` = 已应用; `false` = 不存在或不在排队中
    bool setDelay(std::string_view asyncId, int64_t delayMs);

    /// 按创建者批量取消 (`creator` 为空 = 全部)
    size_t cancelByCreator(const std::shared_ptr<AgentContext>& creator);

    /// 按创建者会话批量取消
    size_t cancelBySession(std::string_view creatorSessionId);

    /// 按归属标记批量取消 (插件禁用/卸载; 只置取消令牌, 终态照常记录)
    size_t cancelByOwner(std::string_view owner);

    /// 单条任务 JSON (不存在返回空对象)
    utilxx_base::Json entryJson(std::string_view asyncId) const;

    /// 单条任务自己的取消令牌
    /// - 给在后台任务里执行的工具用 ([agentxx::tools::getSessionCancelToken]): 工具的
    ///   取消范围是任务, 不是创建者会话的轮次
    /// - 只给创建者会话: `creatorSessionId` 不匹配或任务不存在时返回空
    std::shared_ptr<neograph::graph::CancelToken>
        cancelTokenFor(std::string_view asyncId, std::string_view creatorSessionId) const;

    /// 等一条任务进入终态 ([agentxx_async_await] 用)
    ///
    /// 只负责"等": 任务到自己就返回, 超时/取消也返回; 正文由调用方读任务表。
    /// 等待期间在条目上登记一次等待; 任务收尾时看到有等待登记就把正文交给等待方,
    /// **本次自动通知不再插入会话** (运行中调用时正文只出现一份)。
    /// 任务已终态/已回收时直接返回 [WaitOutcome::AlreadyTerminal]。
    ///
    /// - `timeoutMs` <= 0 = 不限
    /// - 必须在容器 io 线程调 (等待的定时器挂在那条 io_context 上)
    enum class WaitOutcome { Filled, AlreadyTerminal, TimedOut, Canceled };
    asio::awaitable<WaitOutcome> waitTerminal(
        std::string_view                               asyncId,
        int64_t                                        timeoutMs,
        std::shared_ptr<neograph::graph::CancelToken>  token
    );

    /// 任务清单 JSON
    /// - `creatorAgentId` 为空 = 全部
    /// - `includeFinished` 为 false 时只给排队 + 运行中
    utilxx_base::Json listJson(
        std::string_view creatorAgentId,
        std::string_view creatorSessionId = {},
        bool             includeFinished  = true,
        size_t           limit            = 20
    ) const;

    /// 运行中的任务数 / 排队中的任务数 (诊断与测试用)
    size_t runningCount() const;
    size_t queuedCount(std::string_view queueKey = {}) const;

    /// 关停: 取消全部在跑与排队项 (`return` 处理条数)
    size_t shutdown(std::string_view reason);

private:

    /// 调度一条队列 (在容器 io 线程上执行)
    /// - 一次把名额允许的条目都取出执行; **跳过延时未到的条目** (它们留在队列里)
    void pump(std::string_view queueKey);

    /// 所有队列各推一次 (延时唤醒定时器到点时用)
    void pumpAllQueues();

    /// 排定下一次超时唤醒 (容器 io 线程; 没有待唤醒项时取消定时器)
    /// - 取"最早的延时到期"与"最早的排队超时"两者的最小值
    void armDeadlineTimer();

    /// 超时唤醒定时器到点 (容器 io 线程)
    void onDeadlineTimerFired();

    /// 当前有排队条目的队列键快照
    std::vector<std::string> queueKeysSnapshot() const;

    /// 等待协程本体: 第一个参数是管理器自身的强引用, 挂起期间由协程帧持有
    /// - 入口 [waitTerminal] 先拿到 `shared_from_this()` 再创建协程, 不依赖调用方维持寿命
    asio::awaitable<WaitOutcome> waitTerminalImpl(
        std::shared_ptr<AsyncWorkManager>             self,
        std::string_view                               asyncId,
        int64_t                                        timeoutMs,
        std::shared_ptr<neograph::graph::CancelToken>  token
    );

    /// 摘掉一次等待登记 (等待结束/超时/取消时调; 已终态被取走时不必摘)
    void removeWaiter(std::string_view asyncId, const std::shared_ptr<AsyncResultTicket>& ticket);

    /// 清理过旧的已完成任务 (按提交序号从旧到新丢, 连同结果正文)
    /// - 任务表以前只增不减, 长跑的进程会一直占着结果正文
    /// - 正在等终态的调用不受影响: 只清理已终态的条目
    /// - 调用方必须已持有 mutex_
    void pruneFinishedEntriesLocked();

    /// 任务主体: 跑子代理 / 工具, 结果发事件 + 回任务表 (容器 io 线程)
    /// - 协程帧持有容器强引用: 容器 (含本管理器) 在任务结束前不会被释放
    asio::awaitable<void> runner(std::shared_ptr<AgentHost> host, std::string entryId);

    /// 任务收尾 (唯一入口): 任务表 + 结果事件 + 界面通知 + 提交方回调 + 队列补位
    /// - `runner` (正常/失败/取消)、排队中被取消、排队超时三条路径都走它
    /// - 只有它发 `agentxx.agent.async.done`: 否则等它的人 (await / notify) 会挂到超时
    /// - `releaseClaim`: 释放提交时占用的会话存储根 (排队期终态也要释放)
    void finishEntry(
        std::string_view entryId,
        bool             hasError,
        bool             canceled,
        std::string      content,
        std::string      error,
        int64_t          startedAtMs,
        int64_t          finishedAtMs,
        std::string      agentId,
        bool             releaseClaim
    );

    std::weak_ptr<AgentHost> host_;
    mutable std::mutex       mutex_;
    /// 任务表 (asyncId -> 条目)
    std::map<std::string, AsyncWorkEntry, std::less<>> entries_;
    /// 每队列的排队 id (FIFO)
    std::map<std::string, std::vector<std::string>, std::less<>> queues_;
    /// 每队列运行中的条数
    std::map<std::string, size_t, std::less<>> runningPerQueue_;
    /// 每队列的并发额度 (提交时按配置确定; 同队列已有额度时取较小值)
    std::map<std::string, size_t, std::less<>> queueQuota_;
    uint64_t                                   seq_ = 0;
    /// 受检任务模块: 任务状态、结果投递与回收 (verify::TaskModule, 对应 Lean 模型 M3Task)
    /// - 和任务表用同一把 mutex_ 保护; 容量大于终态任务表的保留上限, 表满后只记日志
    verify::TaskModule taskModule_{512};

    /// ---- 以下两项只在容器 io 线程访问 (pump 的调用点都是 post 过来的) ----

    /// 超时唤醒定时器 (共用一条: 到点后按需重排)
    /// - 句柄只持容器弱引用, 不让 host → manager → timer → handler → host 成环
    std::unique_ptr<asio::steady_timer> deadlineTimer_;
    /// 已排定的唤醒时刻 (steady 毫秒; 0 = 未排)
    int64_t                             deadlineTimerAtMs_ = 0;
};

} // namespace agent
} // namespace agentxx
