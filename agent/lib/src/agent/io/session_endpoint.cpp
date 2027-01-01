#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/event/naming.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/pending_interrupt.h"
#include "agentxx/agent/io/context_stats_wire.h"
#include "agentxx/agent/io/service_result.h"
#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/middlewares/permission_group.h"
#include "agentxx/control/identity.h"
#include "agentxx/event/events.h"
#include "agentxx/util/exception.h"
#include "agentxx/verify/runtime.h"
#include "asio/as_tuple.hpp"
#include "asio/bind_cancellation_slot.hpp"
#include "asio/cancel_after.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/dispatch.hpp"
#include "asio/post.hpp"
#include "asio/redirect_error.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <set>

namespace agentxx {
namespace agent {

namespace {

/// 增量补拉单次最多回补的展示消息条数
/// - 超过该值说明客户端离线时间很长, 回退完整/尾窗同步, 避免一次传输过大
constexpr size_t kIncrementalReplayMaxMessages = 512;

/// 后台任务状态变化后的合并窗口 (毫秒)
constexpr int64_t kAsyncWorksChangeDelayMs = 100;

/// 还有排队/运行中的任务时的续推间隔 (毫秒)
/// - 界面上的"已跑时长"由服务端当场算, 不续推就会停在最后一次推送的值
constexpr int64_t kAsyncWorksTickMs = 1000;

/// 给消息补上会话地址 (agentId + sessionId 为空时填)
void stampSessionAddress(WireMessage& msg, const std::string& agentId, const std::string& sessionId) {
    std::visit(
        [&](auto& m) {
            if constexpr (requires { m.agentId; }) {
                if (m.agentId.empty()) {
                    m.agentId = agentId;
                }
            }
            if constexpr (requires { m.sessionId; }) {
                if (m.sessionId.empty()) {
                    m.sessionId = sessionId;
                }
            }
        },
        msg
    );
}

} // namespace

// ---------------------------------------------------------------------------
// SessionRuntime
// ---------------------------------------------------------------------------

SessionRuntime::SessionRuntime(
    asio::any_io_executor        ex,
    std::weak_ptr<AgentEndpoint> agentEndpoint,
    std::string                  agentId,
    std::string                  sessionId,
    Config                       config,
    SessionRuntimeOptions        options
) :
    ex_(std::move(ex)),
    agentEndpoint_(std::move(agentEndpoint)),
    agentId_(std::move(agentId)),
    sessionId_(std::move(sessionId)),
    config_(config),
    ownAgent_(std::move(options.agent)),
    sessionKind_(options.sessionKind),
    agentType_(std::move(options.agentType)),
    creatorAgentId_(std::move(options.creatorAgentId)),
    creatorSessionId_(std::move(options.creatorSessionId)),
    deltaBuffer_(config_.deltaBufferCap),
    inbox_(sessionId_, config_.collectWindow, *this),
    graceTimer_(ex_, [this]() {
        onGraceExpired();
    }),
    ledger_(sessionId_),
    collectTimer_(std::make_shared<asio::steady_timer>(ex_)),
    wakeChannel_(std::make_shared<WakeChannel>(ex_, 64)),
    asyncWorksStatsTimer_(std::make_shared<asio::steady_timer>(ex_)) {}

SessionRuntime::~SessionRuntime() {
    // 析构本身不再调用 stopImpl(): 它可能发生在所属 io_context 的析构过程中
    // (驱动协程帧是最后一个强引用时), 那时 channel / 定时器的 asio 服务已经释放,
    // close/cancel 会访问已释放内存。收尾由 owner 负责: 先 stop() 并把 io_context
    // 推进到驱动循环退出, 再释放运行时 (见 HostEndpoint::shutdownSessionsAndDrain
    // 与 docs/zh-cn/design/implementation-notes.md §5)
    if (running_.load(std::memory_order_acquire)) {
        XX_LOGE(
            "[session] SessionRuntime destroyed before its driver loop exited (session={})",
            sessionId_
        );
    }
    assert(!running_.load(std::memory_order_acquire));
}

std::shared_ptr<BaseAgent> SessionRuntime::agent() const {
    // 派生会话用自带的 agent; 根会话用端点上的根 agent
    if (ownAgent_) {
        return ownAgent_;
    }
    auto ep = agentEndpoint_.lock();
    return ep ? ep->agent() : nullptr;
}

bool SessionRuntime::idle() const {
    return !turnActive_.load(std::memory_order_acquire) && inbox_.empty();
}

std::shared_ptr<Session> SessionRuntime::session() {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions) {
        return nullptr;
    }
    return agent->agentContext->sessions->get(sessionId_);
}

asio::awaitable<std::shared_ptr<Session>> SessionRuntime::awaitSessionLoaded() {
    // 已加载好 / 预加载已结束 / 运行已停: 直接返回当前会话 (可能为空)
    if (auto sess = session(); sess) {
        co_return sess;
    }
    if (sessionLoadedSignaled_ || stopped_.load(std::memory_order_acquire)) {
        co_return session();
    }
    auto waiter = std::make_shared<SessionLoadedWaiter>(ex_, 1);
    sessionLoadedWaiters_.push_back(waiter);
    utilxx_base::AsioErrorCode ec;
    co_await waiter->async_receive(asio::redirect_error(asio::use_awaitable, ec));
    co_return session();
}

void SessionRuntime::signalSessionLoaded() {
    if (sessionLoadedSignaled_) {
        return;
    }
    sessionLoadedSignaled_ = true;
    auto waiters           = std::move(sessionLoadedWaiters_);
    sessionLoadedWaiters_.clear();
    for (auto& waiter : waiters) {
        if (waiter) {
            waiter->try_send(utilxx_base::AsioErrorCode{}, true);
        }
    }
}

std::shared_ptr<SessionStore> SessionRuntime::sessionStore() const {
    auto agent = this->agent();
    if (agent && agent->agentContext && agent->agentContext->sessions) {
        return agent->agentContext->sessions->sessionStore;
    }
    return nullptr;
}

void SessionRuntime::ensureSessionKindMeta() {
    auto sess = session();
    if (!sess) {
        return;
    }
    if (!sess->metaText(session_store_detail::kMetaSessionKind).empty()) {
        return;
    }
    // 写 meta 会建出会话库: 调用方要先确认会话已经写库, 或者正处在首次写库之前
    sess->setMetaText(session_store_detail::kMetaSessionKind, sessionKindText(sessionKind_));
}

SyncQueueSnapshot SessionRuntime::queueSnapshot() const {
    return SyncQueueSnapshot{
        .items = inbox_.itemsSnapshot(),
        .state = inbox_.state(),
    };
}

// ---------------------------------------------------------------------------
// 发布
// ---------------------------------------------------------------------------

bool SessionRuntime::publish(WireMessage msg) {
    // SessionIO: 会话产出补上地址后交给会话发布路径
    stampSessionAddress(msg, agentId_, sessionId_);
    return publishFromSession(std::move(msg));
}

bool SessionRuntime::publishToConnections(WireMessage msg) {
    auto ep = agentEndpoint_.lock();
    if (!ep) {
        return false;
    }
    if (auto host = ep->endpoint()) {
        return host->publishSession(agentId_, sessionId_, std::move(msg));
    }
    return false;
}

// ---------------------------------------------------------------------------
// 受检订阅模块 (verify::SubscriberModule, 对应 Lean 模型 M6Subscriber)
// ---------------------------------------------------------------------------

namespace {

/// 受检会话模块与收件箱核对（中等）
/// - 认领之后认领开着且有未提交的条目；提交或放弃之后认领关上、没有未提交的条目
void verifySessionInbox(const verify::SessionModule& mod, bool claimOpen, std::string_view when) {
    if constexpr (verify::kRuntimeChecks) {
        const auto& rec = mod.record();
        const bool  ok  = rec.claimOpen == claimOpen
                         && (claimOpen ? rec.inboxClaimed > 0 : rec.inboxClaimed == 0);
        if (ok) {
            return;
        }
        verify::reportMismatch(
            verify::CheckLevel::Medium,
            "session model record",
            fmt::format("inbox at {}", when),
            fmt::format(
                "claimOpen model={} product={} inboxClaimed={}",
                rec.claimOpen,
                claimOpen,
                rec.inboxClaimed
            )
        );
    }
}

/// 受检订阅模块与连接核对（中等）: 刚发布的序号要写进模型记录
void verifySubscriberPublished(
    const verify::SubscriberModule& mod, uint64_t subId, uint64_t seq
) {
    if constexpr (verify::kRuntimeChecks) {
        const auto* rec = mod.find(subId);
        if (rec == nullptr) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} seq={}", subId, seq),
                "missing in model"
            );
            return;
        }
        if (rec->publishedSeq != seq) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} seq={}", subId, seq),
                fmt::format("model publishedSeq={}", rec->publishedSeq)
            );
        }
    }
}

/// 受检订阅模块与连接核对（中等）: 关注之后模型记录要在关注状态、确认起点为对方序号
void verifySubscriberAttached(
    const verify::SubscriberModule& mod, uint64_t subId, uint64_t lastSeq
) {
    if constexpr (verify::kRuntimeChecks) {
        const auto* rec = mod.find(subId);
        if (rec == nullptr) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} lastSeq={}", subId, lastSeq),
                "missing in model"
            );
            return;
        }
        if (!rec->attached || rec->watermark != lastSeq) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} lastSeq={}", subId, lastSeq),
                fmt::format(
                    "model attached={} watermark={}",
                    rec->attached,
                    rec->watermark
                )
            );
        }
    }
}

/// 受检订阅模块与连接核对（中等）: 确认进度要写进模型记录
void verifySubscriberAck(
    const verify::SubscriberModule& mod, uint64_t subId, uint64_t lastSeq
) {
    if constexpr (verify::kRuntimeChecks) {
        const auto* rec = mod.find(subId);
        if (rec == nullptr) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} lastSeq={}", subId, lastSeq),
                "missing in model"
            );
            return;
        }
        if (!rec->attached || rec->watermark != lastSeq) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "subscriber model record",
                fmt::format("conn={} lastSeq={}", subId, lastSeq),
                fmt::format(
                    "model attached={} watermark={}",
                    rec->attached,
                    rec->watermark
                )
            );
        }
    }
}

} // namespace

uint64_t SessionRuntime::subscriberIdFor(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto it = subscriberIds_.find(transport);
    if (it != subscriberIds_.end()) {
        return it->second;
    }
    const auto id = ++nextSubscriberId_;
    subscriberIds_.emplace(transport, id);
    return id;
}

void SessionRuntime::syncSubscriberRetainedFrom(uint64_t subId) {
    if constexpr (verify::kRuntimeChecks) {
        auto retained = deltaBuffer_.retainedFrom();
        if (retained == 0) {
            // 缓冲里没有可重放的内容: 窗口起点放在已发布序号之后, 重放一律要求全量同步
            const auto* rec = subscriberModule_.find(subId);
            retained        = (rec != nullptr ? rec->publishedSeq : 0) + 1;
        }
        const auto code = subscriberModule_.set_retained_from(subId, retained);
        verify::checkf(
            verify::CheckLevel::Low,
            "subscriber model retainedFrom",
            code,
            "conn={}",
            subId
        );
        if (code == verify::Code::Ok) {
            // 中等核对: 缓冲窗口起点要写进模型记录
            const auto* rec = subscriberModule_.find(subId);
            if (rec == nullptr || rec->retainedFrom != retained) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "subscriber model record",
                    fmt::format("conn={} retainedFrom", subId),
                    fmt::format("model retainedFrom={}", rec != nullptr ? rec->retainedFrom : 0)
                );
            }
        }
    }
}

void SessionRuntime::pruneDetachedSubscribers() {
    if constexpr (verify::kRuntimeChecks) {
        for (const auto& [_, subId] : subscriberIds_) {
            (void)_;
            const auto* rec = subscriberModule_.find(subId);
            if (rec != nullptr && !rec->attached && !rec->graceActive) {
                (void)subscriberModule_.forget(subId);
            }
        }
    }
}

void SessionRuntime::onFocusDetached(const std::shared_ptr<AgentIOTransportBase>& transport) {
    auto it = subscriberIds_.find(transport);
    if (it == subscriberIds_.end()) {
        return;
    }
    const auto  subId = it->second;
    const auto* rec   = subscriberModule_.find(subId);
    if (rec == nullptr || !rec->attached) {
        return;
    }
    if constexpr (verify::kRuntimeChecks) {
        verify::checkf(
            verify::CheckLevel::Low,
            "subscriber model detach",
            subscriberModule_.detach(subId),
            "conn={}",
            subId
        );
    }
}

bool SessionRuntime::publishFromSession(WireMessage msg) {
    // 自动标题 (首条用户消息的预览标题) 在消息写入磁盘时同步到会话统计:
    // 这里在每条产出前检查, 使标题随首条插入消息一起推出, 不必等轮次结束
    publishTitleIfChanged();
    // 新产出的 delta 写入重放缓冲, 供关注者按 seq 增量重放。
    // 以 seq 单调性区分两类 delta: 新 delta (seq 严格大于缓冲尾) 入缓冲,
    // 重放路径重新发布的旧 seq 不重复入缓冲
    if (const auto* d = std::get_if<WireDelta>(&msg)) {
        deltaBuffer_.push(*d, sessionId_);
        // 拼出本轮流式正文 (直接调用方读最近一轮回复用; 思考片段不算正文)
        if (d->type == WireDelta::Type::TextToken && !d->text.empty()) {
            turnStreamText_ += d->text;
        }
        // 受检订阅模块: 新 delta 的序号公布给每条已关注的连接
        // - 只公布序号前进的 delta (重放路径重新发布的旧序号不重复公布)
        if constexpr (verify::kRuntimeChecks) {
            for (const auto& [_, subId] : subscriberIds_) {
                (void)_;
                const auto* sub = subscriberModule_.find(subId);
                if (sub == nullptr || !sub->attached || d->seq <= sub->publishedSeq) {
                    continue;
                }
                verify::checkf(
                    verify::CheckLevel::Low,
                    "subscriber model publish",
                    subscriberModule_.publish(subId, d->seq),
                    "conn={} seq={}",
                    subId,
                    d->seq
                );
                verifySubscriberPublished(subscriberModule_, subId, d->seq);
            }
        }
    }
    // 轮次结果留给直接调用方等本轮结束用 (见 waitTurnResult)
    if (const auto* result = std::get_if<WireTurnResult>(&msg)) {
        lastTurnResult_     = *result;
        lastTurnStreamText_ = turnStreamText_;
        ++turnResultSeq_;
        for (auto& waiter : turnWaiters_) {
            if (waiter) {
                waiter->try_send(ErrorCode{}, true);
            }
        }
    }
    return publishToConnections(std::move(msg));
}

void SessionRuntime::setTurnActiveForTest(bool v) noexcept {
    turnActive_.store(v, std::memory_order_release);
    if (auto sess = session()) {
        sess->setTurnActive(v);
    }
}

void SessionRuntime::wakeDriver() {
    if (wakeChannel_) {
        wakeChannel_->try_send(ErrorCode{}, 1);
    }
}

SessionQueue& SessionRuntime::inboxQueue() {
    // 队列本体在会话上下文里: 会话加载好后直接用它的; 还没加载好时先收在运行时
    // 自己的队列里, 加载完成后并进会话
    if (auto sess = session(); sess != nullptr) {
        if (pendingQueue_) {
            sess->adoptQueue(pendingQueue_);
            pendingQueue_.reset();
        }
        return *sess->queuePtr();
    }
    if (!pendingQueue_) {
        pendingQueue_ = std::make_shared<SessionQueue>();
    }
    return *pendingQueue_;
}

void SessionRuntime::notifyQueueChanged() {
    sendMessageQueueUpdate();
}

void SessionRuntime::sendMessageQueueUpdate() {
    publishToConnections(WireMessageQueueUpdate{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .items     = inbox_.itemsSnapshot(),
        .state     = std::string{sessionQueueStateText(inbox_.state())},
    });
}

std::optional<WireContextStats> SessionRuntime::contextStatsSnapshot() {
    auto sess = session();
    if (!sess || !sess->contextStats) {
        return std::nullopt;
    }
    // 会话标题缓存尚未取得时向会话库要一次 (自动标题是会话写盘时写的)
    if (sess->title().empty()) {
        auto agent = this->agent();
        if (agent && agent->agentContext && agent->agentContext->sessions) {
            if (auto store = agent->agentContext->sessions->sessionStore) {
                sess->setTitle(store->sessionTitle(sessionId_));
            }
        }
    }
    auto agent = this->agent();
    WireContextStats stats = io::makeWireContextStats(
        (agent && agent->agentContext) ? agent->agentContext : nullptr,
        sessionId_,
        *sess->contextStats
    );
    stats.agentId   = agentId_;
    stats.sessionId = sessionId_;
    return stats;
}

void SessionRuntime::sendContextStats() {
    auto stats = contextStatsSnapshot();
    if (!stats.has_value()) {
        return;
    }
    // contextStatsSnapshot 可能刚从会话库把标题补进统计: 这里有变化就推给关注者
    publishTitleIfChanged();
    publishToConnections(WireMessage{std::move(*stats)});
}

void SessionRuntime::publishModelInfo() {
    auto agent = this->agent();
    if (!agent) {
        return;
    }
    publishToConnections(WireModelInfo{
        .agentId      = agentId_,
        .sessionId    = sessionId_,
        .currentModel = agent->getCurrentModelName(sessionId_),
    });
}

std::vector<WireAsyncWorkItem> SessionRuntime::asyncWorksSnapshot() const {
    auto agent = this->agent();
    if (!agent || !agent->agentContext) {
        return {};
    }
    return io::makeWireAsyncWorks(agent->agentContext, sessionId_);
}

void SessionRuntime::publishAsyncWorks() {
    publishToConnections(WireAsyncWorks{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .items     = asyncWorksSnapshot(),
    });
}

// ---------------------------------------------------------------------------
// 关注: 向一条连接补发当前状态
// ---------------------------------------------------------------------------

size_t SessionRuntime::effectiveSyncTailCount(int32_t historyTail) const noexcept {
    if (historyTail >= 0) {
        return static_cast<size_t>(historyTail);
    }
    return config_.initialSyncTailCount;
}

void SessionRuntime::sendFocusState(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    const WireSessionFocus&                      focus,
    bool                                         firstOfAgent
) {
    auto ep = agentEndpoint_.lock();
    if (!ep || !transport) {
        return;
    }
    auto hostEndpoint = ep->endpoint();
    if (!hostEndpoint) {
        return;
    }
    auto send = [&](WireMessage m) {
        hostEndpoint->sendOnConnection(transport, std::move(m));
    };

    cancelGraceTimer();

    // 受检订阅模块: 这条连接关注本会话 (第一次) 或重新关注 (宽限期里回来算重连)
    const auto subId = subscriberIdFor(transport);
    if constexpr (verify::kRuntimeChecks) {
        const auto* subRec = subscriberModule_.find(subId);
        if (subRec != nullptr && subRec->attached) {
            if (subRec->graceActive) {
                verify::checkf(
                    verify::CheckLevel::Low,
                    "subscriber model reconnected",
                    subscriberModule_.reconnected(subId),
                    "conn={}",
                    subId
                );
            }
            // 已关注的连接再次关注: 客户端报的 lastSeq 是它已经收到的位置 (确认进度)
            // - 只在模块的已发布序号之内时记: 重连后模块的已发布序号从 0 起算, 客户端
            //   带着上个连接的位置进来, 这一段模型里没有发布过, 确认不了
            if (focus.lastSeq > 0 && focus.lastSeq <= subRec->publishedSeq) {
                const auto code = subscriberModule_.ack(subId, focus.lastSeq);
                verify::checkf(
                    verify::CheckLevel::Low,
                    "subscriber model ack",
                    code,
                    "conn={} lastSeq={}",
                    subId,
                    focus.lastSeq
                );
                if (code == verify::Code::Ok) {
                    verifySubscriberAck(subscriberModule_, subId, focus.lastSeq);
                }
            }
        } else {
            const bool rejoining = subRec != nullptr && subRec->graceActive;
            auto       code      = subscriberModule_.attach(subId, focus.lastSeq);
            if (code == verify::Code::Full) {
                // 表满: 先放掉已断开又不在宽限里的记录, 再试一次
                pruneDetachedSubscribers();
                code = subscriberModule_.attach(subId, focus.lastSeq);
            }
            verify::checkf(
                verify::CheckLevel::Low,
                "subscriber model attach",
                code,
                "conn={} lastSeq={}",
                subId,
                focus.lastSeq
            );
            if (code == verify::Code::Ok) {
                if (rejoining) {
                    verify::checkf(
                        verify::CheckLevel::Low,
                        "subscriber model reconnected",
                        subscriberModule_.reconnected(subId),
                        "conn={}",
                        subId
                    );
                }
                syncSubscriberRetainedFrom(subId);
                verifySubscriberAttached(subscriberModule_, subId, focus.lastSeq);
            }
        }
    }

    // 关注应答已把当前标题带给这条连接: 记下已推值, 后续增量不重复推同一标题
    if (auto title = currentTitle(); !title.empty()) {
        lastPublishedTitle_ = std::move(title);
    }

    // 界面语言: 配置显式指定时不被客户端界面语言覆盖
    if (!focus.language.empty()) {
        auto agent = this->agent();
        if (agent) {
            if (agent->isLanguageExplicit()) {
                XX_LOGD(
                    "[session] session language '{}' from config, ignore client language '{}'",
                    agent->getLanguage(sessionId_),
                    focus.language
                );
            } else {
                agent->setLanguage(focus.language, sessionId_);
            }
        }
    }

    const size_t helloTail = effectiveSyncTailCount(focus.historyTail);

    std::vector<WireDelta>         replayDeltas;
    std::optional<WireSyncPayload> replaySync;
    bool                           deltaBufferMissed = false;
    auto                           sess               = session();

    // 同步策略 (按代价从低到高, 先满足者胜出):
    // ① delta 重放: 实时重连 (lastSeq 仍在缓冲内) 时传输量最小
    // ② 增量补拉: 给出已持有的展示历史序号时只补差量
    // ③ 完整/尾窗同步: 首次关注或序列不匹配时的回退
    if (focus.lastSeq > 0) {
        auto deltas = deltaBuffer_.since(focus.lastSeq, sessionId_);
        if (deltas.has_value()) {
            replayDeltas = std::move(deltas.value());
        } else {
            deltaBufferMissed = true;
        }
        if constexpr (verify::kRuntimeChecks) {
            // 受检订阅模块: 重放范围由模块判定 (与实际补发对账, 不一致只上报)
            // - 模块的已发布序号只跟着发给这条连接的 delta 走: 连接断开期间会话照常
            //   产出 delta, 重连后两边会差一截
            // - 所以只在两边对齐 (已发布序号 = 缓冲最新序号) 时模块的判定才适用于
            //   这次重放, 其余情况不做比对
            if (const auto* sub = subscriberModule_.find(subId); sub != nullptr && sub->attached) {
                syncSubscriberRetainedFrom(subId);
                const auto* rec = subscriberModule_.find(subId);
                if (rec != nullptr && rec->publishedSeq == deltaBuffer_.newestSeq()) {
                    const auto modelReplay = subscriberModule_.replay_request(subId, focus.lastSeq);
                    const bool modelRange  = modelReplay.kind == verify::ReplayKind::Range;
                    const bool actualRange = !replayDeltas.empty();
                    const bool matches
                        = modelRange == actualRange
                          && (!modelRange
                              || (replayDeltas.front().seq == modelReplay.lo
                                  && replayDeltas.back().seq == modelReplay.hi));
                    if (!matches) {
                        const auto* modelKind
                            = modelReplay.kind == verify::ReplayKind::Range ? "range"
                              : modelReplay.kind == verify::ReplayKind::FullSync ? "fullSync"
                                                                                  : "stale";
                        verify::reportMismatch(
                            verify::CheckLevel::Medium,
                            "subscriber model replay",
                            fmt::format("conn={} afterSeq={}", subId, focus.lastSeq),
                            fmt::format(
                                "model={} lo={} hi={} actualDeltas={} session={}",
                                modelKind,
                                modelReplay.lo,
                                modelReplay.hi,
                                replayDeltas.size(),
                                sessionId_
                            )
                        );
                    }
                }
                // 重放出去的 delta 也算发给了这条连接: 记到模块的已发布序号上
                if (!replayDeltas.empty() && rec != nullptr
                    && rec->publishedSeq < replayDeltas.back().seq) {
                    verify::checkf(
                        verify::CheckLevel::Low,
                        "subscriber model publish",
                        subscriberModule_.publish(subId, replayDeltas.back().seq),
                        "conn={} seq={}",
                        subId,
                        replayDeltas.back().seq
                    );
                    verifySubscriberPublished(subscriberModule_, subId, replayDeltas.back().seq);
                }
            }
        }
    }

    if (replayDeltas.empty() && focus.afterViewSeq > 0 && sess
        && focus.afterViewSeq <= sess->lastViewSeq()) {
        auto agent = this->agent();
        auto store = (agent && agent->agentContext && agent->agentContext->sessions)
                         ? agent->agentContext->sessions->sessionStore
                         : nullptr;
        if (focus.afterViewSeq == sess->lastViewSeq()) {
            // 客户端已经是最新 (没有要补的差量): 回空增量保持增量语义,
            // 客户端据此不整体替换历史; 没有会话库时也一样 (本来就不缺)
            // - 声明了 delta 序号 (lastSeq) 的不回: 那种客户端按 delta 对齐
            if (focus.lastSeq == 0) {
                replaySync = sync_builder::buildIncrementalSync(
                    agentId_,
                    sessionId_,
                    sess,
                    queueSnapshot(),
                    {},
                    focus.afterViewSeq
                );
            }
        } else if (store) {
            // 增量补拉前先刷展示历史: 刚定稿 (还在节流窗口) 的行不能丢
            sess->flushViewMessages();
            auto rows = store->loadViewMessagesAfter(sessionId_, focus.afterViewSeq);
            if (!rows.empty()) {
                if (rows.size() <= kIncrementalReplayMaxMessages) {
                    replaySync = sync_builder::buildIncrementalSync(
                        agentId_,
                        sessionId_,
                        sess,
                        queueSnapshot(),
                        std::move(rows),
                        focus.afterViewSeq
                    );
                } else {
                    XX_LOGD(
                        "[session] incremental replay too large ({} rows > {}), fall back to "
                        "full/tail sync (session={})",
                        rows.size(),
                        kIncrementalReplayMaxMessages,
                        sessionId_
                    );
                }
            }
        }
    }

    if (!replaySync.has_value() && replayDeltas.empty()
        && (deltaBufferMissed || focus.lastSeq == 0)) {
        if (sess && sess->viewMessageCount() > 0) {
            replaySync = sync_builder::buildTailSync(
                agentId_,
                sessionId_,
                sess,
                queueSnapshot(),
                helloTail
            );
        } else {
            // 没有展示历史也要回一份同步 (空快照): 客户端切到空会话 (新建会话, 或会话
            // 还没写入任何消息) 时, 靠这份快照把上一条会话的展示历史整体替换掉
            replaySync = sync_builder::buildFullSync(
                agentId_,
                sessionId_,
                sess,
                queueSnapshot()
            );
        }
    }

    // 推送顺序: 关注应答之后依次是 同步 → 模型 → 上下文统计 → 后台任务 →
    // 队列快照 → 权限状态 (该根首次关注) → 未解决的中断询问
    for (const auto& d : replayDeltas) {
        send(d);
    }
    if (replaySync.has_value()) {
        send(std::move(replaySync.value()));
    }
    if (auto agent = this->agent()) {
        send(WireModelInfo{
            .agentId      = agentId_,
            .sessionId    = sessionId_,
            .currentModel = agent->getCurrentModelName(sessionId_),
        });
    }
    if (sess && sess->contextStats) {
        auto agent = this->agent();
        WireContextStats stats = io::makeWireContextStats(
            (agent && agent->agentContext) ? agent->agentContext : nullptr,
            sessionId_,
            *sess->contextStats
        );
        stats.agentId   = agentId_;
        stats.sessionId = sessionId_;
        send(std::move(stats));
    }
    send(WireAsyncWorks{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .items     = asyncWorksSnapshot(),
    });

    // 队列快照: 只在连接声明了能力时下发 (控制面要它; 界面没有声明, 之后的推送足够)
    const auto connCaps = hostEndpoint->capabilitiesOf(transport);
    if (std::find(
            connCaps.begin(),
            connCaps.end(),
            std::string{WireProtocol::kCapQueueSnapshot}
        )
        != connCaps.end()) {
        send(WireMessageQueueUpdate{
            .agentId   = agentId_,
            .sessionId = sessionId_,
            .items     = inbox_.itemsSnapshot(),
            .state     = std::string{sessionQueueStateText(inbox_.state())},
        });
    }

    // 模型清单与权限状态是根级的: 只在没有自带 agent 的根会话首次关注时补发
    if (firstOfAgent && !hasOwnAgent()) {
        ep->sendAgentState(transport);
    }

    // 待处理中断由容器级全量列表推送 (WirePendingInterrupts), 关注会话时不单独补发
}

std::string SessionRuntime::currentTitle() {
    if (auto sess = session(); sess && !sess->title().empty()) {
        return sess->title();
    }
    auto agent = this->agent();
    if (agent && agent->agentContext && agent->agentContext->sessions) {
        if (auto store = agent->agentContext->sessions->sessionStore) {
            return store->sessionTitle(sessionId_);
        }
    }
    return {};
}

void SessionRuntime::publishTitleIfChanged() {
    auto sess = session();
    if (!sess) {
        return;
    }
    // 先复制一份: publishTitle 会把标题写回会话
    const std::string title = sess->title();
    if (!title.empty() && title != lastPublishedTitle_) {
        publishTitle(title);
    }
}

void SessionRuntime::publishTitle(const std::string& title) {
    if (auto sess = session(); sess) {
        sess->setTitle(title);
    }
    lastPublishedTitle_ = title;
    publishToConnections(WireSessionTitle{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .title     = title,
    });
}

// ---------------------------------------------------------------------------
// 消息队列与输入投递
// ---------------------------------------------------------------------------

bool SessionRuntime::submitTurnInput(
    std::string_view text,
    std::string_view source,
    bool             unpausePaused
) {
    if (stopped_.load(std::memory_order_acquire) || text.empty()) {
        return false;
    }
    const auto itemId = inbox_.pushMessageQueueItem(
        std::string{text},
        "",
        {},
        std::string{InputDelivery::NextTurn},
        false,
        std::string{source},
        unpausePaused,
        /*resumeIfPaused=*/unpausePaused
    );
    if (itemId.empty()) {
        return false;
    }
    XX_LOGI(
        "[session] event input queued: item={} source={} session={}",
        itemId,
        source,
        sessionId_
    );
    touchActive();
    return true;
}

bool SessionRuntime::submitInterruptResume() {
    if (stopped_.load(std::memory_order_acquire)) {
        return false;
    }
    // 驱动循环在空闲时会处理这个标记 (正忙时等本轮结束回到循环开头)
    resumeRequested_.store(true, std::memory_order_release);
    asio::dispatch(ex_, [self = shared_from_this()]() {
        self->wakeDriver();
    });
    return true;
}

asio::awaitable<void> SessionRuntime::runInterruptResumeTurn() {
    auto agent = this->agent();
    if (!agent) {
        co_return;
    }
    if (!agent->hasInterruptedTurn(sessionId_)) {
        // 答案已被上一轮的中断询问取用 (或已没有可恢复的状态): 不另开空轮
        XX_LOGD(
            "[session] interrupt resume skipped: no saved interrupt state (session={})",
            sessionId_
        );
        co_return;
    }
    turnActive_.store(true, std::memory_order_release);
    touchActive();
    turnStreamText_.clear();
    if (auto sess = session()) {
        sess->setTurnActive(true);
    }
    inbox_.setState(
        inbox_.state() == SessionQueueState::Draining ? SessionQueueState::Draining
                                                      : SessionQueueState::Running,
        "interrupt resume turn started"
    );

    auto sendErrorTip = [&](std::string_view errmsg) {
        auto sess = session();
        if (!sess) {
            return;
        }
        auto vm          = ViewMessage::makeText(ViewMessage::Role::Tip, std::string{errmsg});
        vm.tip->tipLevel = ViewMessage::TipLevel::Error;
        vm.collapsed     = true;
        vm.id            = sess->appendViewMessage(vm);
        // 展示增量由提交后的日志派生：把这一条写出去，写成功才会发 InsertMessage
        sess->flushViewMessages();
    };

    const auto nowMs = []() -> int64_t {
        return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::system_clock::now().time_since_epoch()
        )
                                        .count());
    };
    const auto turnStartMs = nowMs();
    auto       sendTurnResult = [&](bool hasError, std::string errorMessage, bool interrupted) {
        const auto endMs = nowMs();
        publishFromSession(WireTurnResult{
            .agentId      = agentId_,
            .sessionId    = sessionId_,
            .errorMessage = std::move(errorMessage),
            .startTimeMs  = turnStartMs,
            .durationMs   = endMs > turnStartMs ? endMs - turnStartMs : 0,
            .hasError     = hasError,
            .interrupted  = interrupted,
        });
    };

    BaseAgent::TurnOutcome outcome;
    co_await agentxx::util::catchErrorAsync<bool>(
        [&]() -> asio::awaitable<bool> {
            outcome = co_await agent->resumeInterruptedTurnAsync(sessionId_, shared_from_this());
            sendTurnResult(
                outcome.result.hasError,
                outcome.result.errorMessage,
                outcome.result.interrupted
            );
            sendContextStats();
            co_return true;
        },
        [&](std::string errmsg) -> asio::awaitable<bool> {
            XX_LOGE("[session] interrupt resume turn error: {}", errmsg);
            sendErrorTip(errmsg);
            outcome.result.hasError     = true;
            outcome.result.errorMessage = errmsg;
            outcome.result.interrupted  = false;
            sendTurnResult(true, std::move(errmsg), false);
            co_return false;
        },
        [&](std::string& errmsg) -> std::optional<bool> {
            XX_LOGE("[session] interrupt resume turn canceled: {}", errmsg);
            outcome.result.hasError     = true;
            outcome.result.canceled     = true;
            outcome.result.errorMessage = "Canceled by user";
            outcome.result.interrupted  = false;
            sendTurnResult(true, std::string{"Canceled by user"}, false);
            return false;
        }
    );

    if (auto sess = session()) {
        sess->noteTurnOutcome(outcome.result.hasError, outcome.result.canceled, outcome.result.errorMessage);
        sess->setTurnActive(false);
    }
    // 队列状态与普通轮次同一套规则: 恢复轮次正常跑完才自动继续排队的输入
    if (!outcome.result.hasError && !outcome.result.interrupted) {
        inbox_.setState(
            inbox_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
            "turn completed"
        );
    } else if (inbox_.hasResumeRequested()) {
        inbox_.setState(
            inbox_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
            "event input asked to resume"
        );
    } else {
        inbox_.setState(SessionQueueState::Paused, "turn failed or interrupted");
        if (!inbox_.empty()) {
            sendMessageQueueUpdate();
        }
    }
    turnActive_.store(false, std::memory_order_release);
    touchActive();
}

void SessionRuntime::interruptAndRunNext() {
    if (inbox_.empty()) {
        return;
    }
    const bool turnActive = turnActive_.load(std::memory_order_acquire);
    inbox_.setState(
        turnActive ? SessionQueueState::Draining : SessionQueueState::Idle,
        "interrupt and run next"
    );
    if (turnActive) {
        inbox_.requestPendingInsert();
        onCancel("interrupt_and_run_next");
    } else {
        wakeDriver();
    }
}

// ---------------------------------------------------------------------------
// 输入记录持久化
// ---------------------------------------------------------------------------

void SessionRuntime::persistInputAdmitted(const MessageQueueItem& item, uint64_t requestId) {
    auto sess = session();
    // 首次输入就要写会话库: 写之前先把会话种类记进 meta, 列表索引与第一条记录同时到位
    ensureSessionKindMeta();
    ledger_.persistAdmitted(
        sessionStore(),
        sess,
        item,
        requestId,
        sess ? static_cast<int64_t>(sess->meta().deltaSeq) : 0
    );
    // 受检会话模块不记“受理”这一步: 模型一次认领整个队列, 而产品是一条一条取的,
    // 要等取到这一条时才能记一次入队加一次认领 (见 run 里的认领处)
}

void SessionRuntime::persistInputDropped(std::string_view id) {
    ledger_.persistStatus(
        sessionStore(),
        session(),
        id,
        SessionStore::SessionInputStatus::Dropped
    );
    // 受检会话模块: 放弃的是一条还没认领的输入
    // - 模型没有“从队列直接丢弃”的转移, 也没有单条入队的计数, 所以记成
    //   「一条入队 → 认领 → 放弃认领」, 与认领后丢弃的语义一致
    if constexpr (verify::kRuntimeChecks) {
        if (auto sess = session(); sess) {
            auto&      model = sess->sessionModule();
            const auto rec   = model.record();
            if (!rec.claimOpen) {
                verify::check(
                    verify::CheckLevel::Low,
                    "session model enqueue_input",
                    "inbox",
                    model.enqueue_input(1)
                );
                verify::check(
                    verify::CheckLevel::Low,
                    "session model claim_input",
                    "inbox",
                    model.claim_input()
                );
                const auto dropCode = model.drop_claim();
                verify::check(
                    verify::CheckLevel::Low,
                    "session model drop_claim",
                    "inbox",
                    dropCode
                );
                if (dropCode == verify::Code::Ok) {
                    verifySessionInbox(model, false, "drop_claim");
                }
            }
        }
    }
}

void SessionRuntime::persistInputStatus(
    std::string_view id,
    std::string_view status,
    uint64_t         promotedSeq
) {
    ledger_.persistStatus(sessionStore(), session(), id, status, promotedSeq);
}

void SessionRuntime::recoverPendingInputs() {
    auto store = sessionStore();
    if (!store) {
        return;
    }
    auto items = ledger_.loadPending(store, session(), inbox_.itemIds());
    if (items.empty()) {
        return;
    }
    for (auto& item : items) {
        inbox_.appendRecovered(std::move(item));
    }
    // 受检会话模块: 恢复出来的条目在取到它们时同样记一次入队加认领 (见认领处)
    inbox_.setState(SessionQueueState::Paused, "recovered pending inputs");
    XX_LOGW(
        "[session] recovered {} pending input(s) after restart; queue paused until user confirms "
        "(session={})",
        items.size(),
        sessionId_
    );
    sendMessageQueueUpdate();
}

// ---------------------------------------------------------------------------
// 直接调用的应答等待
// ---------------------------------------------------------------------------

SessionRuntime::LocalReplyTicket SessionRuntime::openLocalReply() {
    // 编号带高位标记: 与连接上的请求序号分开, 压缩应答按编号匹配时不会撞号
    LocalReplyTicket ticket;
    ticket.id = (uint64_t{1} << 62) | nextLocalReplyId_++;
    if (nextLocalReplyId_ >= (uint64_t{1} << 62)) {
        nextLocalReplyId_ = 1;
    }
    ticket.channel = std::make_shared<LocalReplyChannel>(ex_, 1);
    localReplies_.emplace(ticket.id, ticket.channel);
    return ticket;
}

void SessionRuntime::completeLocalReply(uint64_t id, ServiceResult result) {
    auto it = localReplies_.find(id);
    if (it == localReplies_.end()) {
        return;
    }
    auto channel = it->second;
    localReplies_.erase(it);
    if (channel) {
        channel->try_send(ErrorCode{}, std::move(result));
    }
}

asio::awaitable<ServiceResult> SessionRuntime::waitLocalReply(const LocalReplyTicket& ticket) {
    if (!ticket.channel) {
        co_return ServiceResult::failure(
            WireReplyReason::Internal,
            "local reply has no waiting channel"
        );
    }
    auto [ec, result]
        = co_await ticket.channel->async_receive(asio::as_tuple(asio::use_awaitable));
    if (ec) {
        // 等待被取消: 从表里去掉, 之后的应答不会再有人收
        localReplies_.erase(ticket.id);
        co_return ServiceResult::failure(WireReplyReason::Internal, "reply wait canceled");
    }
    co_return std::move(result);
}

void SessionRuntime::failAllLocalReplies(std::string_view error) {
    if (localReplies_.empty()) {
        return;
    }
    auto pending = std::move(localReplies_);
    localReplies_.clear();
    for (auto& [id, channel] : pending) {
        (void)id;
        if (channel) {
            channel->try_send(
                ErrorCode{},
                ServiceResult::failure(WireReplyReason::InvalidState, std::string{error})
            );
        }
    }
}

void SessionRuntime::completeRequest(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId,
    ServiceResult                                result
) {
    if (!sender) {
        completeLocalReply(requestId, std::move(result));
        return;
    }
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    if (result.ok) {
        host->replyOk(sender, requestId, std::move(result.data));
    } else {
        host->replyFail(
            sender,
            requestId,
            result.reason,
            std::move(result.error),
            std::move(result.data)
        );
    }
}

// ---------------------------------------------------------------------------
// 输入受理应答
// ---------------------------------------------------------------------------

void SessionRuntime::replyUserInput(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t         requestId,
    std::string_view delivery,
    std::string_view status,
    std::string_view reason,
    std::string      detail,
    std::string_view itemId
) {
    WireDataUserInput data;
    data.status   = std::string{status};
    data.delivery = std::string{delivery};
    data.itemId   = std::string{itemId};
    data.reason   = std::string{reason};
    data.detail   = detail;
    utilxx_base::Json j = io::replyDataUserInputToJson(data);
    // 被拒绝: 结构化原因进 data.reason, 应答本身按参数/状态错误分类
    const bool rejected = std::string_view{status} == InputStatus::Rejected;
    const bool badArgs  = std::string_view{reason} == InputRejectReason::EmptyContent
                         || std::string_view{reason} == InputRejectReason::BadDelivery
                         || std::string_view{reason} == InputRejectReason::AttachmentTooLarge
                         || std::string_view{reason} == InputRejectReason::TooManyAttachments;
    auto       result   = rejected
                              ? ServiceResult::failure(
                                    badArgs ? WireReplyReason::InvalidArgs
                                            : WireReplyReason::InvalidState,
                                    std::move(detail),
                                    std::move(j)
                                )
                              : ServiceResult::success(std::move(j));
    completeRequest(sender, requestId, std::move(result));
}

// ---------------------------------------------------------------------------
// 输入投递
// ---------------------------------------------------------------------------

void SessionRuntime::handleUserInput(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    WireUserInput                                input,
    uint64_t                                     requestId
) {
    const std::string_view delivery = InputDelivery::normalize(input.delivery);
    auto                   ep       = agentEndpoint_.lock();
    if (!ep) {
        return;
    }
    auto hostEndpoint = ep->endpoint();

    // 界面送来输入 = 这个进程有人在用: 刷新 uiActiveMs (直接调用与控制面端点不算)
    if (sender && hostEndpoint && !hostEndpoint->isControlConnection(sender)) {
        if (auto agent = this->agent();
            agent && agent->agentContext && agent->agentContext->runtimeRegistry) {
            agent->agentContext->runtimeRegistry->touchUiActive();
        }
    }

    auto reject = [&](std::string_view reason, std::string detail) {
        replyUserInput(sender, requestId, delivery, InputStatus::Rejected, reason, std::move(detail));
    };

    if (stopped_.load(std::memory_order_acquire)) {
        reject(InputRejectReason::ServerStopped, "session controller is stopping");
        return;
    }
    if (auto agent = this->agent();
        agent && agent->agentContext && agent->agentContext->isShuttingDown()) {
        reject(InputRejectReason::ServerStopped, "agent is shutting down");
        return;
    }
    if (!InputDelivery::known(delivery)) {
        XX_LOGW(
            "[session] user_input rejected: unknown delivery '{}' (session={})",
            input.delivery,
            sessionId_
        );
        reject(
            InputRejectReason::BadDelivery,
            fmt::format("unknown delivery mode '{}'", input.delivery)
        );
        return;
    }
    if (input.text.empty() && input.attachments.empty()) {
        reject(InputRejectReason::EmptyContent, "input has neither text nor attachments");
        return;
    }
    if (input.attachments.size() > kMaxAttachmentsPerMessage) {
        reject(
            InputRejectReason::TooManyAttachments,
            fmt::format(
                "too many attachments: {} > {} (single message limit)",
                input.attachments.size(),
                kMaxAttachmentsPerMessage
            )
        );
        return;
    }
    for (const auto& att : input.attachments) {
        const uint64_t maxSize = maxBytesForMediaType(att.type);
        const uint64_t estSize = estimateAttachmentSizeBytes(att);
        if (estSize > maxSize) {
            std::string name = !att.displayName.empty()
                                   ? att.displayName
                                   : (!att.pathOrUrl.empty() ? att.pathOrUrl : "attachment");
            reject(
                InputRejectReason::AttachmentTooLarge,
                fmt::format(
                    "attachment '{}' exceeds maximum allowed size for {} ({} bytes > {} bytes)",
                    name,
                    mediaTypeToString(att.type),
                    estSize,
                    maxSize
                )
            );
            return;
        }
    }

    cancelGraceTimer();
    touchActive();

    // `collect`: 进入静默合并窗口 (窗口内同一客户端的连续输入合并为一条)
    if (delivery == InputDelivery::Collect && inbox_.collectEnabled()) {
        inbox_.addCollectEntry(SessionInbox::CollectEntry{
            .sender      = sender,
            .requestId       = requestId,
            .text        = std::move(input.text),
            .model       = std::move(input.model),
            .attachments = std::move(input.attachments),
        });
        if (collectTimer_) {
            collectTimer_->expires_after(inbox_.collectWindow());
            collectTimer_->async_wait([self = shared_from_this()](ErrorCode ec) {
                if (!ec) {
                    self->inbox_.flushCollectWindow();
                }
            });
        }
        XX_LOGD(
            "[session] input collected ({} pending, session={})",
            inbox_.collectPendingCount(),
            sessionId_
        );
        return;
    }

    const bool turnActive = turnActive_.load(std::memory_order_acquire);

    // `inject` / `next-step`: 登记为待注入输入
    const bool steerAtStep = (delivery == InputDelivery::Inject)
                             || (delivery == InputDelivery::NextStep && turnActive);
    if (steerAtStep) {
        auto sess = session();
        if (!sess) {
            reject(
                InputRejectReason::SessionNotFound,
                fmt::format("session '{}' is not available", sessionId_)
            );
            return;
        }
        if (!input.attachments.empty()) {
            MessageQueueItem inboxItem;
            inboxItem.text        = input.text;
            inboxItem.model       = input.model;
            inboxItem.attachments = input.attachments;
            inboxItem.delivery    = std::string{InputDelivery::NextTurn};
            const auto itemId     = inbox_.pushMessageQueueItem(
                std::move(input.text),
                std::move(input.model),
                std::move(input.attachments),
                std::string{InputDelivery::NextTurn}
            );
            inboxItem.id = itemId;
            persistInputAdmitted(inboxItem, requestId);
            replyUserInput(
                sender,
                requestId,
                delivery,
                turnActive ? InputStatus::Queued : InputStatus::Started,
                {},
                "input carries attachments: queued as a new turn",
                itemId
            );
            return;
        }

        MessageQueueItem pending;
        pending.id          = inbox_.allocatePendingInputId();
        pending.text        = std::move(input.text);
        pending.model       = std::move(input.model);
        pending.source      = "user";
        pending.delivery    = std::string{delivery};
        pending.createdAtMs
            = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()
            )
                                       .count());
        const auto pendingId = pending.id;
        persistInputAdmitted(pending, requestId);
        sess->enqueuePendingInput(std::move(pending));
        XX_LOGI(
            "[session] input steered as {} (turn_active={}, session={})",
            delivery,
            turnActive,
            sessionId_
        );
        replyUserInput(
            sender,
            requestId,
            delivery,
            turnActive ? InputStatus::Steered : InputStatus::Queued,
            {},
            turnActive ? "input will join the running turn at the next request"
                       : "input will join the next request",
            pendingId
        );
        return;
    }

    // `next-turn` (以及空闲时的 next-step): 进入消息队列
    // - 空闲时解除暂停: 取消/失败留下的暂停只阻止积压消息自动继续, 用户此时主动
    //   发的新输入是明确的新轮次要求; 不解除的话积压会一直停着
    const bool startsNow = !turnActive && inbox_.empty();
    const auto itemId    = inbox_.pushMessageQueueItem(
        std::move(input.text),
        std::move(input.model),
        std::move(input.attachments),
        std::string{delivery},
        /*recovered=*/false,
        /*source=*/{},
        /*unpauseHalted=*/true
    );
    if (!itemId.empty() && !inbox_.empty() && inbox_.items().back().id == itemId) {
        // 写库直接用刚入队的完整条目: 模型、附件与创建时间都跟队列项一致
        persistInputAdmitted(inbox_.items().back(), requestId);
    }
    replyUserInput(
        sender,
        requestId,
        delivery,
        startsNow ? InputStatus::Started : InputStatus::Queued,
        {},
        startsNow ? "turn started" : "queued behind the running turn",
        itemId
    );
}

// ---------------------------------------------------------------------------
// 直接服务接口 (控制面命令直接调用)
// ---------------------------------------------------------------------------

asio::awaitable<ServiceResult> SessionRuntime::submitUserInput(
    std::string                  text,
    std::string                  model,
    std::string                  delivery,
    std::vector<MediaAttachment> attachments
) {
    auto ep = agentEndpoint_.lock();
    if (!ep || !ep->endpoint()) {
        co_return ServiceResult::failure(
            WireReplyReason::InvalidState,
            "session controller is not available"
        );
    }
    auto           ticket = openLocalReply();
    WireUserInput  input;
    input.agentId     = agentId_;
    input.sessionId   = sessionId_;
    input.text        = std::move(text);
    input.model       = std::move(model);
    input.attachments = std::move(attachments);
    input.delivery    = std::move(delivery);
    input.requestId       = ticket.id;
    // 走同一条输入处理路径, 受理结果经本地等待项交给调用方 (不经连接)
    handleUserInput(nullptr, std::move(input), ticket.id);
    co_return co_await waitLocalReply(ticket);
}

asio::awaitable<std::optional<WireTurnResult>>
    SessionRuntime::waitTurnResult(int64_t afterStartMs, int64_t timeoutMs) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (lastTurnResult_.has_value()
            && (lastTurnResult_->startTimeMs == 0
                || lastTurnResult_->startTimeMs >= afterStartMs)) {
            co_return lastTurnResult_;
        }
        if (stopped_.load(std::memory_order_acquire)) {
            co_return std::nullopt;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            co_return std::nullopt;
        }
        // 等一次轮次结果 (或超时/停止): 结果在 publishFromSession 里唤醒等待者
        auto waiter = std::make_shared<TurnWaiter>(ex_, 1);
        turnWaiters_.push_back(waiter);
        std::shared_ptr<asio::steady_timer> timer;
        if (timeoutMs > 0) {
            timer = std::make_shared<asio::steady_timer>(ex_);
            timer->expires_after(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            );
            timer->async_wait([waiter](const ErrorCode& ec) {
                if (!ec) {
                    waiter->try_send(ErrorCode{}, false);
                }
            });
        }
        auto [ec, changed] = co_await waiter->async_receive(asio::as_tuple(asio::use_awaitable));
        if (timer) {
            timer->cancel();
        }
        turnWaiters_.erase(
            std::remove(turnWaiters_.begin(), turnWaiters_.end(), waiter),
            turnWaiters_.end()
        );
        if (ec || !changed) {
            co_return std::nullopt;
        }
    }
}

asio::awaitable<std::optional<WireTurnResult>>
    SessionRuntime::waitNextTurnResult(uint64_t afterSeq, int64_t timeoutMs) {
    const auto deadline = timeoutMs > 0
                              ? std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds{timeoutMs}
                              : std::chrono::steady_clock::time_point::max();
    for (;;) {
        if (turnResultSeq_ > afterSeq && lastTurnResult_.has_value()) {
            co_return lastTurnResult_;
        }
        if (stopped_.load(std::memory_order_acquire)) {
            co_return std::nullopt;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            co_return std::nullopt;
        }
        auto waiter = std::make_shared<TurnWaiter>(ex_, 1);
        turnWaiters_.push_back(waiter);
        std::shared_ptr<asio::steady_timer> timer;
        if (timeoutMs > 0) {
            timer = std::make_shared<asio::steady_timer>(ex_);
            timer->expires_after(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            );
            timer->async_wait([waiter](const ErrorCode& ec) {
                if (!ec) {
                    waiter->try_send(ErrorCode{}, false);
                }
            });
        }
        auto [ec, changed] = co_await waiter->async_receive(asio::as_tuple(asio::use_awaitable));
        if (timer) {
            timer->cancel();
        }
        turnWaiters_.erase(
            std::remove(turnWaiters_.begin(), turnWaiters_.end(), waiter),
            turnWaiters_.end()
        );
        if (ec || !changed) {
            co_return std::nullopt;
        }
    }
}

asio::awaitable<void> SessionRuntime::waitDriverExit() {
    if (!running_.load(std::memory_order_acquire)) {
        co_return;
    }
    auto waiter = std::make_shared<DriverExitWaiter>(ex_, 1);
    driverExitWaiters_.push_back(waiter);
    co_await waiter->async_receive(asio::as_tuple(asio::use_awaitable));
}

WireMessageQueueUpdate SessionRuntime::queueUpdateSnapshot() const {
    return WireMessageQueueUpdate{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .items     = inbox_.itemsSnapshot(),
        .state     = std::string{sessionQueueStateText(inbox_.state())},
    };
}

std::string SessionRuntime::lastAssistantText() {
    auto sess = session();
    if (!sess) {
        return {};
    }
    const uint64_t           total = sess->viewMessageCount();
    const uint64_t           count = std::min<uint64_t>(20, total);
    std::vector<ViewMessage> messages;
    if (count == 0 || !sess->collectViewRange(total - count, total, messages)) {
        return {};
    }
    for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
        if (it->role == ViewMessage::Role::Assistant && !it->text.empty()) {
            return it->text;
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// 其余会话级请求
// ---------------------------------------------------------------------------

void SessionRuntime::cancelTurn() {
    // 仅在轮次进行中时暂停队列: 空闲时收到取消不应置位暂停
    if (turnActive_.load(std::memory_order_acquire)) {
        inbox_.setState(SessionQueueState::Paused, "cancel");
    }
    onCancel("wire_cancel");
}

void SessionRuntime::handleCancel(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId
) {
    cancelTurn();
    completeRequest(sender, requestId, ServiceResult::success());
}

void SessionRuntime::handleInterruptAndRunNext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId
) {
    interruptAndRunNext();
    completeRequest(sender, requestId, ServiceResult::success());
}

ServiceResult SessionRuntime::selectModel(std::string_view requested) {
    auto agent = this->agent();
    if (!agent) {
        return ServiceResult::failure(WireReplyReason::InvalidState, "agent is not available");
    }
    const std::string target = requested.empty() ? agent->getCurrentModelName(sessionId_)
                                                 : std::string{requested};
    bool              known  = false;
    if (agent->agentContext && agent->agentContext->agentConfig) {
        known = agent->agentContext->agentConfig->availableModels.contains(target);
    }
    if (!known && agent->agentContext && agent->agentContext->modelRegistry) {
        known = agent->agentContext->modelRegistry->hasModel(target);
    }
    if (!known) {
        return ServiceResult::failure(
            WireReplyReason::ModelNotFound,
            fmt::format("model '{}' is not registered", target)
        );
    }
    agent->selectModel(sessionId_, target);
    publishModelInfo();
    return ServiceResult::success(io::replyDataModelToJson(WireDataModel{.model = target}));
}

void SessionRuntime::handleSelectModel(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireSelectModel&                       req,
    uint64_t                                     requestId
) {
    completeRequest(sender, requestId, selectModel(req.model));
}

utilxx_base::Json SessionRuntime::contextMessages(uint32_t tail) {
    auto agent = this->agent();
    auto sess  = session();
    utilxx_base::Json msgs = utilxx_base::Json::array();
    if (sess) {
        msgs = sess->llmMessagesJson();
    }
    // 确保包含 systemPrompt
    bool hasSystem = false;
    if (!msgs.empty() && msgs.is_array() && msgs[0].is_object()
        && msgs[0].value("role", std::string{}) == "system") {
        hasSystem = true;
    }
    if (!hasSystem && agent) {
        std::string sysPrompt = agent->buildSystemPrompt(sessionId_);
        if (!sysPrompt.empty()) {
            utilxx_base::Json sysMsg  = utilxx_base::Json::object();
            sysMsg["role"]            = "system";
            sysMsg["content"]         = std::move(sysPrompt);
            utilxx_base::Json newMsgs = utilxx_base::Json::array();
            newMsgs.push_back(std::move(sysMsg));
            for (auto item : msgs.items()) {
                newMsgs.push_back(std::move(item.second));
            }
            msgs = std::move(newMsgs);
        }
    }
    if (tail > 0 && msgs.is_array() && msgs.size() > tail) {
        utilxx_base::Json window = utilxx_base::Json::array();
        const size_t      begin  = msgs.size() - tail;
        for (size_t i = begin; i < msgs.size(); ++i) {
            window.push_back(msgs[i]);
        }
        msgs = std::move(window);
    }
    return msgs;
}

void SessionRuntime::handleGetContext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetContext&                        req,
    uint64_t                                     requestId
) {
    completeRequest(
        sender,
        requestId,
        ServiceResult::success(io::replyDataContextMessagesToJson(
            WireDataContextMessages{.messages = contextMessages(req.tail)}
        ))
    );
}

void SessionRuntime::publishCompactRequest(uint64_t requestId) {
    auto agent = this->agent();
    auto bus   = (agent && agent->agentContext) ? agent->agentContext->bus : nullptr;
    if (!bus) {
        return;
    }
    auto sid  = sessionId_;
    auto self = shared_from_this();
    asio::co_spawn(
        bus->executor(),
        [bus, sid, self, requestId]() -> asio::awaitable<void> {
            co_await agentxx::util::catchErrorAsync(
                [bus, sid]() -> asio::awaitable<void> {
                    co_await bus->publish<events::EventCompactContext>(
                        events::Topic::SummarizationCompact,
                        events::EventCompactContext{.sessionId = sid}
                    );
                    co_return;
                },
                [sid, self, requestId](std::string errmsg) -> asio::awaitable<void> {
                    XX_LOGW("[session] compact publish failed (session={}): {}", sid, errmsg);
                    asio::post(self->ex_, [self, requestId, errmsg] {
                        auto ack = self->interruptBroker_.takeCompactAck(requestId);
                        if (!ack.has_value()) {
                            return; // 已被完成事件应答
                        }
                        self->completeRequest(
                            ack->sender,
                            ack->requestId,
                            ServiceResult::failure(
                                WireReplyReason::Internal,
                                fmt::format("compact publish failed: {}", errmsg)
                            )
                        );
                    });
                    co_return;
                }
            );
        },
        asio::detached
    );
}

asio::awaitable<ServiceResult> SessionRuntime::compactContext() {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->bus) {
        co_return ServiceResult::failure(
            WireReplyReason::InvalidState,
            "agent is not ready for compaction"
        );
    }
    // 应答只能等压缩真的结束 (订阅 SummarizationCompactDone): 按 FIFO 逐个应答
    auto ticket = openLocalReply();
    interruptBroker_.addCompactAck(ticket.id, nullptr);
    publishCompactRequest(ticket.id);
    co_return co_await waitLocalReply(ticket);
}

void SessionRuntime::handleCompactContext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireCompactContext&                    /*req*/,
    uint64_t                                     requestId
) {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->bus) {
        completeRequest(
            sender,
            requestId,
            ServiceResult::failure(
                WireReplyReason::InvalidState,
                "agent is not ready for compaction"
            )
        );
        return;
    }
    // 应答只能等压缩真的结束 (订阅 SummarizationCompactDone): 按 FIFO 逐个应答
    interruptBroker_.addCompactAck(requestId, sender);
    publishCompactRequest(requestId);
}

void SessionRuntime::handleGetViewMessages(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetViewMessages&                   req,
    uint64_t                                     requestId
) {
    static constexpr uint32_t kDefaultHistoryPageSize = 100;
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    WireDataViewMessages page;
    auto                sess = session();
    if (!sess) {
        host->replyOk(sender, requestId, io::replyDataViewMessagesToJson(page));
        return;
    }
    const uint64_t total = sess->viewMessageCount();
    page.totalCount      = total;
    const uint64_t before
        = (req.beforeIndex == 0) ? total : std::min<uint64_t>(req.beforeIndex, total);
    const uint32_t count
        = (req.count == 0) ? kDefaultHistoryPageSize : std::min(req.count, kDefaultHistoryPageSize);
    const uint64_t cnt = std::min<uint64_t>(count, before);
    page.startIndex    = before - cnt;
    if (cnt > 0) {
        if (!sess->collectViewRange(page.startIndex, before, page.messages)) {
            page.messages.clear();
        }
    }
    host->replyOk(sender, requestId, io::replyDataViewMessagesToJson(page));
}

void SessionRuntime::clearMessageQueue() {
    inbox_.clearAll();
}

void SessionRuntime::handleClearMessageQueue(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId
) {
    clearMessageQueue();
    completeRequest(sender, requestId, ServiceResult::success());
}

bool SessionRuntime::removeQueueItem(std::string_view itemId) {
    return inbox_.removeItem(itemId);
}

void SessionRuntime::handleRemoveQueueItem(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireRemoveQueueItem&                   req,
    uint64_t                                     requestId
) {
    if (removeQueueItem(req.itemId)) {
        completeRequest(sender, requestId, ServiceResult::success());
        return;
    }
    completeRequest(
        sender,
        requestId,
        ServiceResult::failure(
            WireReplyReason::ItemNotFound,
            fmt::format("queue item '{}' not found", req.itemId)
        )
    );
}

void SessionRuntime::handleListDir(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireListDir&                           req,
    uint64_t                                     requestId
) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    auto agent = this->agent();
    auto self  = shared_from_this();
    asio::co_spawn(
        ex_,
        [self, host, agent, req, requestId, sender]() -> asio::awaitable<void> {
            auto scanDir = [self, agent, req]() -> WireDataListDir {
                WireDataListDir result;
                std::string     targetDir = req.path;
                if (targetDir.empty()) {
                    if (agent && agent->agentContext) {
                        targetDir = agent->agentContext->getSessionWorkDir(self->sessionId_);
                    }
                    if (targetDir.empty()) {
                        std::error_code ec;
                        targetDir = utilxx_base::pathToUtf8Generic(
                            std::filesystem::current_path(ec)
                        );
                    }
                }
                std::error_code ec;
                auto            canonical = std::filesystem::canonical(
                    utilxx_base::utf8ToPath(targetDir),
                    ec
                );
                if (ec) {
                    throw std::runtime_error(ec.message());
                }
                result.currentDir = utilxx_base::pathToUtf8Generic(canonical);
                if (canonical.has_parent_path() && canonical.parent_path() != canonical) {
                    result.parentDir = utilxx_base::pathToUtf8Generic(canonical.parent_path());
                }
                std::set<std::string> allowedSet(
                    req.allowedExtensions.begin(),
                    req.allowedExtensions.end()
                );
                std::vector<WireDirEntry> dirs;
                std::vector<WireDirEntry> files;
                auto iter = std::filesystem::directory_iterator(canonical, ec);
                if (ec) {
                    throw std::runtime_error(ec.message());
                }
                for (const auto& entry : iter) {
                    std::error_code ec2;
                    auto            status = entry.status(ec2);
                    if (ec2) {
                        continue;
                    }
                    std::string filename
                        = utilxx_base::pathToUtf8Generic(entry.path().filename());
                    if (!filename.empty() && filename[0] == '.') {
                        continue;
                    }
                    if (std::filesystem::is_directory(status)) {
                        WireDirEntry de;
                        de.name      = filename;
                        de.fullPath  = utilxx_base::pathToUtf8Generic(entry.path());
                        de.isDir     = true;
                        de.supported = true;
                        dirs.push_back(std::move(de));
                    } else if (std::filesystem::is_regular_file(status)) {
                        auto ext = utilxx_base::toLower(
                            utilxx_base::pathToUtf8Generic(entry.path().extension())
                        );
                        auto mt = agentxx::agent::mediaTypeFromExtension(ext);
                        if (!mt.has_value()) {
                            continue;
                        }
                        WireDirEntry de;
                        de.name      = filename;
                        de.fullPath  = utilxx_base::pathToUtf8Generic(entry.path());
                        de.isDir     = false;
                        de.sizeBytes = std::filesystem::file_size(entry.path(), ec2);
                        de.mediaType = *mt;
                        de.supported = (allowedSet.empty() || allowedSet.count(ext) > 0);
                        files.push_back(std::move(de));
                    }
                }
                std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
                    return a.fullPath < b.fullPath;
                });
                std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
                    return a.fullPath < b.fullPath;
                });
                for (auto& d : dirs) {
                    result.entries.push_back(std::move(d));
                }
                for (auto& f : files) {
                    result.entries.push_back(std::move(f));
                }
                return result;
            };

            bool ok = false;
            WireDataListDir data;
            std::string errmsg;
            co_await agentxx::util::catchErrorAsync(
                [&]() -> asio::awaitable<void> {
                    if (agent && agent->agentContext && agent->agentContext->threadPool) {
                        data = co_await utilxx::offloadAsync<WireDataListDir>(
                            *agent->agentContext->threadPool,
                            [scanDir]() -> asio::awaitable<WireDataListDir> {
                                co_return scanDir();
                            }
                        );
                    } else {
                        data = scanDir();
                    }
                    ok = true;
                    co_return;
                },
                [&](std::string err) -> asio::awaitable<void> {
                    errmsg = std::move(err);
                    co_return;
                }
            );
            if (ok) {
                host->replyOk(sender, requestId, io::replyDataListDirToJson(data));
            } else {
                host->replyFail(sender, requestId, WireReplyReason::Internal, errmsg);
            }
        },
        asio::detached
    );
}

// ---------------------------------------------------------------------------
// 中断
// ---------------------------------------------------------------------------

asio::awaitable<utilxx_base::Json> SessionRuntime::requestInterrupt(
    std::string_view /*sessionId*/,
    std::string_view interruptNode,
    std::string_view /*interruptValue*/,
    std::string_view interruptArgJson
) {
    // 中断统一登记到容器级待处理中断表: 由它写源会话的等待提示、推全量列表并等应答
    auto agent = this->agent();
    auto host  = (agent && agent->agentContext) ? agent->agentContext->host.lock() : nullptr;
    if (!agent || !agent->agentContext || !host) {
        XX_LOGW(
            "[session] interrupt requested without an agent host, treated as unanswered "
            "(session={} node={})",
            sessionId_,
            interruptNode
        );
        co_return utilxx_base::Json::array();
    }
    // 中断的显示类型: 派生会话用自己的 agent 类型名, 根会话用 agent 配置名
    std::string agentType = !agentType_.empty() ? agentType_ : agentId_;
    if (agentType_.empty() && agent->agentContext->agentConfig
        && !agent->agentContext->agentConfig->agentName.empty()) {
        agentType = agent->agentContext->agentConfig->agentName;
    }
    auto sess = session();
    co_return co_await host->interrupts().ask(
        PendingInterruptAsk{
            .agentId   = agentId_,
            .sessionId = sessionId_,
            .agentType = std::move(agentType),
            .node      = std::string{interruptNode},
            .handle    = {},
            .argJson   = std::string{interruptArgJson},
            .timeout   = config_.interruptTimeout,
        },
        sess,
        sess ? sess->getCancelToken() : nullptr
    );
}

void SessionRuntime::onCancel(std::string_view reason) {
    auto sess = session();
    if (sess) {
        auto token = sess->getCancelToken();
        if (token && !token->is_cancelled()) {
            XX_LOGI("[session] session cancel requested ({}; session={})", reason, sessionId_);
        }
        if (token) {
            token->cancel();
        }
    }
    // 本会话名下等待应答的中断跟着本轮一起结束: 轮次取消后它们不会再有用户回答
    if (auto agent = this->agent(); agent && agent->agentContext) {
        if (auto host = agent->agentContext->host.lock(); host) {
            host->interrupts().cancelSession(sessionId_);
        }
    }
}

// ---------------------------------------------------------------------------
// 后台任务推送
// ---------------------------------------------------------------------------

void SessionRuntime::onAsyncWorksChanged() {
    asio::dispatch(ex_, [self = weak_from_this()]() {
        auto rt = self.lock();
        if (!rt) {
            return;
        }
        rt->scheduleAsyncWorksStatsPush(std::chrono::milliseconds{kAsyncWorksChangeDelayMs});
    });
}

void SessionRuntime::scheduleAsyncWorksStatsPush(std::chrono::milliseconds delay) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (stopped_.load(std::memory_order_acquire) || !host || !host->hasAliveUiConnection()) {
        return; // 没人看着: 不推也不轮询
    }
    if (asyncWorksStatsPending_) {
        return;
    }
    asyncWorksStatsPending_ = true;
    asyncWorksStatsTimer_->expires_after(delay);
    asyncWorksStatsTimer_->async_wait([self = shared_from_this()](ErrorCode ec) {
        if (ec) {
            return;
        }
        self->asyncWorksStatsPending_ = false;
        self->publishAsyncWorks();
        if (self->hasActiveAsyncWorks()) {
            self->scheduleAsyncWorksStatsPush(std::chrono::milliseconds{kAsyncWorksTickMs});
        }
    });
}

bool SessionRuntime::hasActiveAsyncWorks() const {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || sessionId_.empty()) {
        return false;
    }
    auto host = agent->agentContext->host.lock();
    if (!host) {
        return false;
    }
    const auto works
        = host->asyncWork().listJson({}, sessionId_, /*includeFinished=*/false, 50);
    for (const auto& item : works) {
        if (item.value("state", std::string{}) == "running") {
            return true;
        }
        if (item.value("delayRemainingMs", int64_t{0}) <= 0) {
            return true;
        }
    }
    return false;
}

void SessionRuntime::onViewMessagesReplaced() {
    asio::dispatch(ex_, [self = weak_from_this()]() {
        auto rt = self.lock();
        if (!rt) {
            return;
        }
        // 展示历史被整段替换 (插件接口表 set_view_messages): 旧行与 id 全换,
        // 没有可用增量, 直接重推一次同步载荷
        auto ep = rt->agentEndpoint_.lock();
        if (!ep) {
            return;
        }
        auto host = ep->endpoint();
        if (!host) {
            return;
        }
        host->publishSessionSyncAll(rt->agentId_, rt->sessionId_);
    });
}

// ---------------------------------------------------------------------------
// 宽限 (断线停止)
// ---------------------------------------------------------------------------

bool SessionRuntime::agentConfigAllowsHeadlessTurn() const {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->agentConfig) {
        return false;
    }
    return agent->agentContext->agentConfig->eventAllowHeadlessTurn;
}

void SessionRuntime::startGraceTimer() {
    if (graceTimer_.armed() || stopped_.load(std::memory_order_acquire)) {
        return;
    }
    if (!config_.stopWhenAllClientsDisconnected) {
        return;
    }
    if (agentConfigAllowsHeadlessTurn()) {
        return;
    }
    graceTimer_.start(config_.gracePeriod);
    // 受检订阅模块: 宽限期开始 (断线时这些连接已经不在关注状态)
    if constexpr (verify::kRuntimeChecks) {
        for (const auto& [_, subId] : subscriberIds_) {
            (void)_;
            if (subscriberModule_.find(subId) != nullptr) {
                verify::checkf(
                    verify::CheckLevel::Low,
                    "subscriber model beginGrace",
                    subscriberModule_.begin_grace(subId),
                    "conn={}",
                    subId
                );
            }
        }
    }
}

void SessionRuntime::onGraceExpired() {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (host && host->hasAliveUiConnection()) {
        return; // 宽限期内有客户端接入
    }
    // 受检订阅模块: 宽限到点 (没有连接回来), 每条记录各取消一次; 之后释放这些记录
    if constexpr (verify::kRuntimeChecks) {
        for (const auto& [_, subId] : subscriberIds_) {
            (void)_;
            const auto* rec = subscriberModule_.find(subId);
            if (rec == nullptr || !rec->graceActive) {
                continue;
            }
            const auto modelCode = subscriberModule_.expire_grace(subId, true);
            verify::checkf(
                verify::CheckLevel::Low,
                "subscriber model expireGrace",
                modelCode,
                "conn={}",
                subId
            );
            if (modelCode == verify::Code::Ok) {
                (void)subscriberModule_.forget(subId);
            }
        }
        // 高等级核对: 关注状态与关注集合过一遍 (宽限到点时全部连接都已断开)
        if (verify::levelEnabled(verify::CheckLevel::High) && host) {
            for (const auto& [transport, subId] : subscriberIds_) {
                const auto* rec = subscriberModule_.find(subId);
                if (rec == nullptr) {
                    continue;
                }
                const bool productAttached = host->isFocused(transport, agentId_, sessionId_);
                if (rec->attached != productAttached) {
                    verify::reportMismatch(
                        verify::CheckLevel::High,
                        "subscriber model record",
                        fmt::format("conn={}", subId),
                        fmt::format(
                            "model attached={} product focused={}",
                            rec->attached,
                            productAttached
                        )
                    );
                }
            }
        }
    }
    XX_LOGW(
        "[session] no client reconnected within grace period; canceling turn (session={})",
        sessionId_
    );
    if (turnActive_.load(std::memory_order_acquire)) {
        inbox_.setState(SessionQueueState::Paused, "grace period expired");
        onCancel("grace_period_expired");
    }
}

void SessionRuntime::cancelGraceTimer() {
    graceTimer_.cancel();
}

// ---------------------------------------------------------------------------
// 驱动循环
// ---------------------------------------------------------------------------

void SessionRuntime::subscribeSessionEvents() {
    if (sessionSubscribed_) {
        return;
    }
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->bus) {
        return;
    }
    auto bus  = agent->agentContext->bus;
    auto self = shared_from_this();
    compactDoneSubId_
        = bus->get<events::EventCompactContextDone>(events::Topic::SummarizationCompactDone)
              .subscribe(
                  [weakSelf = std::weak_ptr<SessionRuntime>{self}](
                      const events::EventCompactContextDone& evt
                  ) -> asio::awaitable<void> {
                      auto sp = weakSelf.lock();
                      if (!sp) {
                          co_return;
                      }
                      asio::post(
                          sp->ex_,
                          [sp, sid = evt.sessionId, ok = evt.ok] {
                              if (sid != sp->sessionId_) {
                                  return;
                              }
                              auto pending = sp->interruptBroker_.popCompactAck();
                              if (!pending.has_value()) {
                                  return;
                              }
                              if (ok) {
                                  sp->completeRequest(
                                      pending->sender,
                                      pending->requestId,
                                      ServiceResult::success()
                                  );
                              } else {
                                  sp->completeRequest(
                                      pending->sender,
                                      pending->requestId,
                                      ServiceResult::failure(
                                          WireReplyReason::Internal,
                                          "context compaction did not complete"
                                      )
                                  );
                              }
                          }
                      );
                      co_return;
                  }
              );
    sessionSubscribed_ = true;
}

asio::awaitable<void> SessionRuntime::run() {
    running_.store(true, std::memory_order_release);
    subscribeSessionEvents();
    // 预热会话: 历史从 SQLite 加载是阻塞操作, 先异步预热一次
    // 预热结束 (成功、失败或驱动循环提前结束) 都要唤醒等加载的关注者,
    // 否则关注方会一直等下去 (见 awaitSessionLoaded)
    {
        struct WarmUpGuard {
            SessionRuntime* self;
            ~WarmUpGuard() {
                self->signalSessionLoaded();
            }
        } warmUpGuard{this};
        if (auto agent = this->agent(); agent && agent->agentContext) {
            co_await agent->agentContext->getSessionAsync(sessionId_);
        }
    }
    // 会话种类写进会话库 meta: 列表索引按它区分根会话与派生会话
    // - 已有会话库时补上 (还没有会话库的新会话不在这里建库, 等首次输入写库前再写)
    // - 旧程序写的会话数据不兼容: 记错误, 之后的读写都按不兼容处理 (不迁移)
    if (auto store = sessionStore(); store && store->sessionDataDirExists(sessionId_)) {
        const auto formatError = store->sessionFormatError(sessionId_);
        if (!formatError.empty()) {
            XX_LOGE("[session] {} is not usable: {}", sessionId_, formatError);
        } else {
            ensureSessionKindMeta();
        }
    }
    // 重启恢复: 会话库里留着上次未完的待处理中断记录时恢复回表 (按原截止时间计时)
    // - Tip 消息已在展示历史里; 答完由 submitInterruptResume 驱动一轮恢复轮次
    if (auto sess = session()) {
        if (auto agent = this->agent(); agent && agent->agentContext) {
            if (auto host = agent->agentContext->host.lock(); host) {
                host->interrupts().restoreSession(sess);
            }
        }
    }
    recoverPendingInputs();
    // 事件投递入口: 登记本运行时作为该会话的驱动者
    if (auto sess = session()) {
        sess->inputSink = weak_from_this();
    }
    while (!stopped_.load(std::memory_order_acquire)) {
        if (inbox_.takePendingInsert()) {
            inbox_.setState(SessionQueueState::Draining, "insert after interrupt");
        }

        if (inbox_.isHalted() || inbox_.empty()) {
            turnActive_.store(false, std::memory_order_release);
            if (auto sess = session()) {
                sess->setTurnActive(false);
            }
            // 端点已释放: 不会再有人关注本会话, 退出驱动循环
            if (!agentEndpoint_.lock()) {
                break;
            }
            // 恢复中断的轮次: 重启恢复出来的待处理中断被应答后, 从这里开始续跑
            if (resumeRequested_.exchange(false, std::memory_order_acq_rel)) {
                co_await runInterruptResumeTurn();
                continue;
            }
            auto [ec, val]
                = co_await wakeChannel_->async_receive(asio::as_tuple(asio::use_awaitable));
            if (ec || stopped_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        auto currentItem = inbox_.popFront();
        sendMessageQueueUpdate();

        // 受检会话模块: 从收件箱认领一条输入, 认领之后才能开始这一轮
        // - 模型一次认领整个队列, 所以先记一条入队, 再记认领
        if constexpr (verify::kRuntimeChecks) {
            if (auto claimedSession = session(); claimedSession && !currentItem.id.empty()) {
                auto& model = claimedSession->sessionModule();
                verify::check(
                    verify::CheckLevel::Low,
                    "session model enqueue_input",
                    "inbox",
                    model.enqueue_input(1)
                );
                verify::check(
                    verify::CheckLevel::Low,
                    "session model claim_input",
                    "inbox",
                    model.claim_input()
                );
                verifySessionInbox(model, true, "claim_input");
            }
        }

        turnActive_.store(true, std::memory_order_release);
        touchActive();
        turnStreamText_.clear();
        if (auto sess = session()) {
            sess->setTurnActive(true);
        }
        inbox_.setState(
            inbox_.state() == SessionQueueState::Draining ? SessionQueueState::Draining
                                                          : SessionQueueState::Running,
            "turn started"
        );
        persistInputStatus(
            currentItem.id,
            SessionStore::SessionInputStatus::Promoted,
            session() ? session()->meta().deltaSeq : 0
        );
        // 受检会话模块: 认领的条目已投递并进入终态
        if constexpr (verify::kRuntimeChecks) {
            if (auto claimedSession = session(); claimedSession && !currentItem.id.empty()) {
                auto&      model      = claimedSession->sessionModule();
                const auto commitCode = model.commit_claim();
                verify::check(
                    verify::CheckLevel::Low,
                    "session model commit_claim",
                    "inbox",
                    commitCode
                );
                if (commitCode == verify::Code::Ok) {
                    verifySessionInbox(model, false, "commit_claim");
                }
            }
        }

        auto agent = this->agent();
        if (!agent) {
            turnActive_.store(false, std::memory_order_release);
            if (auto sess = session()) {
                sess->setTurnActive(false);
            }
            break;
        }

        std::string turnModel = std::move(currentItem.model);

        // 轮次携带的模型: 先切到会话上并广播, 让各端看到的当前模型跟着变
        if (!turnModel.empty()) {
            const std::string modelBefore = agent->getCurrentModelName(sessionId_);
            agent->selectModel(sessionId_, turnModel);
            if (agent->getCurrentModelName(sessionId_) != modelBefore) {
                publishModelInfo();
            }
        }

        auto sendErrorTip = [&](std::string_view errmsg) {
            auto sess = session();
            if (!sess) {
                return;
            }
            auto vm          = ViewMessage::makeText(ViewMessage::Role::Tip, std::string{errmsg});
            vm.tip->tipLevel = ViewMessage::TipLevel::Error;
            vm.collapsed     = true;
            vm.id            = sess->appendViewMessage(vm);
            // 展示增量由提交后的日志派生：把这一条写出去，写成功才会发 InsertMessage
            sess->flushViewMessages();
        };

        BaseAgent::TurnResult turnResult;
        const auto             turnStartMs = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()
            )
                .count()
        );

        auto sendTurnResult = [&](bool hasError, std::string errorMessage, bool interrupted) {
            const auto nowMs = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()
                )
                    .count()
            );
            publishFromSession(WireTurnResult{
                .agentId      = agentId_,
                .sessionId    = sessionId_,
                .errorMessage = std::move(errorMessage),
                .startTimeMs  = turnStartMs,
                .durationMs   = nowMs > turnStartMs ? nowMs - turnStartMs : 0,
                .hasError     = hasError,
                .interrupted  = interrupted,
            });
        };

        auto io = std::shared_ptr<SessionIO>(shared_from_this());
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                turnResult = co_await agent->runTurnAsync(
                    sessionId_,
                    currentItem.text,
                    io,
                    turnModel,
                    std::move(currentItem.attachments),
                    currentItem.source
                );
                sendTurnResult(turnResult.hasError, turnResult.errorMessage, turnResult.interrupted);
                sendContextStats();
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                XX_LOGE("[session] turn error: {}", errmsg);
                sendErrorTip(errmsg);
                turnResult.hasError     = true;
                turnResult.errorMessage = errmsg;
                turnResult.interrupted  = false;
                sendTurnResult(true, std::move(errmsg), false);
                co_return false;
            },
            [&](std::string& errmsg) -> std::optional<bool> {
                XX_LOGE("[session] turn error: {}", errmsg);
                sendErrorTip(errmsg);
                turnResult.hasError     = true;
                turnResult.errorMessage = errmsg;
                turnResult.interrupted  = false;
                sendTurnResult(true, std::move(errmsg), false);
                return false;
            }
        );

        // 仅当正常执行成功一轮后, 才继续自动发送消息队列中的消息
        if (auto sess = session()) {
            sess->noteTurnOutcome(
                turnResult.hasError,
                turnResult.canceled,
                turnResult.errorMessage
            );
            sess->setTurnActive(false);
        }
        if (!turnResult.hasError && !turnResult.interrupted) {
            inbox_.setState(
                inbox_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "turn completed"
            );
        } else if (inbox_.hasResumeRequested()) {
            inbox_.setState(
                inbox_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "event input asked to resume"
            );
        } else {
            inbox_.setState(SessionQueueState::Paused, "turn failed or interrupted");
            if (!inbox_.empty()) {
                sendMessageQueueUpdate();
            }
        }
        turnActive_.store(false, std::memory_order_release);
        touchActive();
    }
    running_.store(false, std::memory_order_release);
    // 唤醒等驱动循环退出的调用 (会话回收先等这里退出, 再销毁 agent 节点)
    auto exitWaiters = std::move(driverExitWaiters_);
    driverExitWaiters_.clear();
    for (auto& waiter : exitWaiters) {
        if (waiter) {
            waiter->try_send(ErrorCode{}, true);
        }
    }
}

void SessionRuntime::stop() {
    if (stopped_.load(std::memory_order_acquire)) {
        return;
    }
    auto self = shared_from_this();
    asio::dispatch(ex_, [self]() {
        self->stopImpl();
    });
}

void SessionRuntime::stopImpl() {
    bool expected = false;
    if (!stopped_.compare_exchange_strong(expected, true)) {
        return;
    }
    // 事件投递入口解绑: 停止后不再接事件输入
    if (auto agent = this->agent();
        agent && agent->agentContext && agent->agentContext->sessions) {
        if (auto sess = agent->agentContext->sessions->get(sessionId_); sess) {
            auto bound = sess->inputSink.lock();
            if (bound && bound.get() == static_cast<SessionInputSink*>(this)) {
                sess->inputSink.reset();
            }
            // 会话对输出口的引用指向本运行时: 停止后清掉, 运行时不会晚于 io_context 析构
            if (sess->io.get() == static_cast<SessionIO*>(this)) {
                sess->io.reset();
            }
        }
    }
    cancelGraceTimer();
    // 运行时停止: 本会话名下等待应答的中断标为失效 (等待方按未应答返回)
    if (auto agent = this->agent(); agent && agent->agentContext) {
        if (auto host = agent->agentContext->host.lock(); host) {
            host->interrupts().invalidateSession(sessionId_);
        }
        // 会话运行时销毁: 它在权限组里的策略覆盖与创建者关系一并清掉
        if (agent->agentContext->permissionGroup) {
            agent->agentContext->permissionGroup->forgetSession(sessionId_);
        }
    }
    if (wakeChannel_) {
        wakeChannel_->close();
    }
    // 等本轮结束的等待者: 关通道让它们立刻返回空
    for (auto& waiter : turnWaiters_) {
        if (waiter) {
            waiter->close();
        }
    }
    turnWaiters_.clear();
    // 等会话预加载的等待者: 不再等下去 (关注状态照当前会话推)
    signalSessionLoaded();
    inbox_.clearCollectEntries();
    if (collectTimer_) {
        collectTimer_->cancel();
    }
    if (asyncWorksStatsTimer_) {
        asyncWorksStatsTimer_->cancel();
    }
    onCancel("runtime_stop");
    if (compactDoneSubId_ != 0) {
        if (auto agent = this->agent();
            agent && agent->agentContext && agent->agentContext->bus) {
            agent->agentContext->bus
                ->get<events::EventCompactContextDone>(events::Topic::SummarizationCompactDone)
                .unsubscribe(compactDoneSubId_);
        }
        compactDoneSubId_ = 0;
    }
    auto pendingAcks = interruptBroker_.takeAllCompactAcks();
    for (const auto& ack : pendingAcks) {
        completeRequest(
            ack.sender,
            ack.requestId,
            ServiceResult::failure(WireReplyReason::InvalidState, "session runtime stopped")
        );
    }
    // 还在等受理结果的直接调用方: 统一回失败, 不能一直等下去
    failAllLocalReplies("session runtime stopped");
}

// ---------------------------------------------------------------------------
// 展示历史整段替换后重推 / 模型变化 / 界面断线
// ---------------------------------------------------------------------------

void SessionRuntime::sendSyncTo(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    int32_t                                      historyTail
) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host || !transport) {
        return;
    }
    host->sendOnConnection(
        transport,
        WireMessage{sync_builder::buildTailSync(
            agentId_,
            sessionId_,
            session(),
            queueSnapshot(),
            effectiveSyncTailCount(historyTail)
        )}
    );
}

void SessionRuntime::handleModelChanged() {
    publishModelInfo();
}

void SessionRuntime::onUiConnectionsLost() {
    // 宽限期只对 agent 种类的会话生效: 派生会话不因没有界面连接而取消轮次
    if (sessionKind_ != SessionKind::Agent) {
        return;
    }
    if (!turnActive_.load(std::memory_order_acquire)) {
        return;
    }
    startGraceTimer();
}
} // namespace agent
} // namespace agentxx
