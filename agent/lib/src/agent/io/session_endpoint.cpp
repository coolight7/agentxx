#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/event/naming.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/context_stats_wire.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/control/identity.h"
#include "agentxx/event/events.h"
#include "agentxx/util/exception.h"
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

/// 单个消息级 op 进重放缓冲的字节上限 (超过则只发布, 不入缓冲)
constexpr size_t kDeltaBufferMaxMsgBytes = 64 * 1024;

/// 粗略估算一个 op 的载荷字节 (只用于判断要不要进重放缓冲)
bool deltaTooLargeForReplay(const WireDelta& delta) {
    size_t bytes = delta.text.size() + delta.msgId.size();
    if (delta.message) {
        bytes += delta.message->text.size();
        if (delta.message->tool) {
            bytes += delta.message->tool->toolResult.size();
        }
    }
    return bytes > kDeltaBufferMaxMsgBytes;
}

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
// SessionIOAdapter
// ---------------------------------------------------------------------------

SessionIOAdapter::SessionIOAdapter(asio::any_io_executor ex, std::weak_ptr<SessionRuntime> runtime) :
    ex_(std::move(ex)),
    runtime_(std::move(runtime)) {}

void SessionIOAdapter::sendToPeer(WireMessage msg) {
    auto rt = runtime_.lock();
    if (!rt) {
        return;
    }
    stampSessionAddress(msg, rt->agentId(), rt->sessionId());
    rt->publishFromSession(std::move(msg));
}

asio::awaitable<std::optional<std::string>> SessionIOAdapter::getInput() {
    co_return std::nullopt;
}

asio::awaitable<utilxx_base::Json> SessionIOAdapter::handleInterrupt(
    std::string_view /*sessionId*/,
    std::string_view interruptNode,
    std::string_view interruptValue,
    std::string_view interruptArgJson
) {
    auto rt = runtime_.lock();
    if (!rt) {
        co_return utilxx_base::Json::array();
    }
    co_return co_await rt->handleInterrupt(interruptNode, interruptValue, interruptArgJson);
}

void SessionIOAdapter::onViewMessagesReplaced() {
    if (auto rt = runtime_.lock()) {
        rt->onViewMessagesReplaced();
    }
}

std::chrono::milliseconds SessionIOAdapter::interruptTimeout() const {
    if (auto rt = runtime_.lock()) {
        return rt->interruptTimeout();
    }
    return std::chrono::milliseconds{0};
}

// ---------------------------------------------------------------------------
// SessionRuntime
// ---------------------------------------------------------------------------

SessionRuntime::SessionRuntime(
    asio::any_io_executor        ex,
    std::weak_ptr<AgentEndpoint> agentEndpoint,
    std::string                  agentId,
    std::string                  sessionId,
    Config                       config
) :
    ex_(std::move(ex)),
    agentEndpoint_(std::move(agentEndpoint)),
    agentId_(std::move(agentId)),
    sessionId_(std::move(sessionId)),
    config_(config),
    collectTimer_(std::make_shared<asio::steady_timer>(ex_)),
    wakeChannel_(std::make_shared<WakeChannel>(ex_, 64)),
    asyncWorksStatsTimer_(std::make_shared<asio::steady_timer>(ex_)) {}

SessionRuntime::~SessionRuntime() {
    stopImpl();
}

std::shared_ptr<SessionIOAdapter> SessionRuntime::ioAdapter() {
    if (!ioAdapter_) {
        ioAdapter_ = std::make_shared<SessionIOAdapter>(ex_, weak_from_this());
    }
    return ioAdapter_;
}

std::shared_ptr<BaseAgent> SessionRuntime::agent() const {
    auto ep = agentEndpoint_.lock();
    return ep ? ep->agent() : nullptr;
}

std::shared_ptr<Session> SessionRuntime::session() {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions) {
        return nullptr;
    }
    return agent->agentContext->sessions->get(sessionId_);
}

// ---------------------------------------------------------------------------
// 发布
// ---------------------------------------------------------------------------

void SessionRuntime::publish(WireMessage msg) {
    auto ep = agentEndpoint_.lock();
    if (!ep) {
        return;
    }
    if (auto host = ep->endpoint()) {
        host->publishSession(agentId_, sessionId_, std::move(msg));
    }
}

void SessionRuntime::publishFromSession(WireMessage msg) {
    // 新产出的 delta 写入重放缓冲, 供关注者按 seq 增量重放。
    // 以 seq 单调性区分两类 delta:
    // - 新 delta: seq 严格大于缓冲尾 seq → 入缓冲
    // - 重放 delta: seq <= 缓冲尾 seq → 不重复入缓冲
    if (const auto* d = std::get_if<WireDelta>(&msg)) {
        if (deltaTooLargeForReplay(*d)) {
            XX_LOGD(
                "[session] skip replay buffer for large delta (kind={}, seq={}, session={})",
                static_cast<int>(d->type),
                d->seq,
                sessionId_
            );
        } else if (deltaBuffer_.empty() || d->seq > deltaBuffer_.back().seq) {
            deltaBuffer_.push_back(*d);
            while (deltaBuffer_.size() > config_.deltaBufferCap) {
                deltaBuffer_.pop_front();
            }
        }
    }
    publish(std::move(msg));
}

void SessionRuntime::sendMessageQueueUpdate() {
    publish(WireMessageQueueUpdate{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .items     = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end()),
        .state     = std::string{sessionQueueStateText(queueState_)},
    });
}

void SessionRuntime::sendContextStats() {
    auto sess = session();
    if (!sess || !sess->contextStats) {
        return;
    }
    // 会话标题缓存尚未取得时向会话库要一次 (自动标题是会话写盘时写的)
    if (sess->contextStats->title.empty()) {
        auto agent = this->agent();
        if (agent && agent->agentContext && agent->agentContext->sessions) {
            if (auto store = agent->agentContext->sessions->sessionStore) {
                sess->contextStats->title = store->sessionTitle(sessionId_);
            }
        }
    }
    // 自动标题 (首条输入后的预览标题) 没有对应的请求: 在这里发现变化就推给
    // 关注该会话的连接 (改名经 publishTitle 已经同步更新 lastPublishedTitle_)
    if (!sess->contextStats->title.empty()
        && sess->contextStats->title != lastPublishedTitle_) {
        std::string title = sess->contextStats->title;
        publishTitle(title);
    }
    auto agent = this->agent();
    WireContextStats stats = io::makeWireContextStats(
        (agent && agent->agentContext) ? agent->agentContext : nullptr,
        sessionId_,
        *sess->contextStats
    );
    stats.agentId   = agentId_;
    stats.sessionId = sessionId_;
    publish(std::move(stats));
}

void SessionRuntime::publishModelInfo() {
    auto agent = this->agent();
    if (!agent) {
        return;
    }
    publish(WireModelInfo{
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
    publish(WireAsyncWorks{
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
        hostEndpoint->sendToConnection(transport, std::move(m));
    };

    cancelGraceTimer();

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
        auto deltas = deltasSince(focus.lastSeq);
        if (deltas.has_value()) {
            replayDeltas = std::move(deltas.value());
        } else {
            deltaBufferMissed = true;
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
                replaySync = buildIncrementalSync({}, focus.afterViewSeq);
            }
        } else if (store) {
            // 增量补拉前先刷展示历史: 刚定稿 (还在节流窗口) 的行不能丢
            sess->flushViewMessages();
            auto rows = store->loadViewMessagesAfter(sessionId_, focus.afterViewSeq);
            if (!rows.empty()) {
                if (rows.size() <= kIncrementalReplayMaxMessages) {
                    replaySync = buildIncrementalSync(std::move(rows), focus.afterViewSeq);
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
            replaySync = buildTailSync(helloTail);
        } else if (deltaBufferMissed) {
            replaySync = buildFullSync();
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
            .items     = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end()),
            .state     = std::string{sessionQueueStateText(queueState_)},
        });
    }

    if (firstOfAgent) {
        ep->sendAgentState(transport);
    }

    for (const auto& [id, p] : pending_) {
        send(WireInterruptRequest{
            .agentId   = agentId_,
            .sessionId = sessionId_,
            .id        = id,
            .node      = p.node,
            .value     = p.value,
            .argJson   = p.argJson,
        });
    }
}

std::string SessionRuntime::currentTitle() {
    if (auto sess = session(); sess && sess->contextStats && !sess->contextStats->title.empty()) {
        return sess->contextStats->title;
    }
    auto agent = this->agent();
    if (agent && agent->agentContext && agent->agentContext->sessions) {
        if (auto store = agent->agentContext->sessions->sessionStore) {
            return store->sessionTitle(sessionId_);
        }
    }
    return {};
}

void SessionRuntime::publishTitle(const std::string& title) {
    if (auto sess = session(); sess && sess->contextStats) {
        sess->contextStats->title = title;
    }
    lastPublishedTitle_ = title;
    publish(WireSessionTitle{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .title     = title,
    });
}

// ---------------------------------------------------------------------------
// 同步构建
// ---------------------------------------------------------------------------

std::optional<std::vector<WireDelta>> SessionRuntime::deltasSince(uint64_t seq) {
    if (deltaBuffer_.empty()) {
        return std::nullopt;
    }
    uint64_t oldest = deltaBuffer_.front().seq;
    uint64_t newest = deltaBuffer_.back().seq;
    if (seq + 1 < oldest) {
        return std::nullopt;
    }
    // 客户端序号超过服务端当前 seq: 服务端进程重启/会话重建后 seq 从 0 重新计数,
    // 按增量续传只能得到空列表, 故回退完整同步
    if (seq > newest) {
        XX_LOGI(
            "[session] delta seq regressed (client={}, server={}), fallback to full sync "
            "(session={})",
            seq,
            newest,
            sessionId_
        );
        return std::nullopt;
    }
    std::vector<WireDelta> out;
    for (const auto& d : deltaBuffer_) {
        if (d.seq > seq) {
            out.push_back(d);
        }
    }
    return out;
}

WireSyncPayload SessionRuntime::buildFullSync() {
    WireSyncPayload p;
    p.agentId   = agentId_;
    p.sessionId = sessionId_;
    p.fromIndex = 0;
    auto sess   = session();
    if (sess) {
        const auto total = static_cast<uint64_t>(sess->viewMessageCount());
        p.totalMessages  = total;
        if (total > 0) {
            (void)sess->collectViewRange(0, total, p.messages);
        }
        p.deltaSeq    = sess->meta().deltaSeq;
        p.lastViewSeq = sess->lastViewSeq();
        p.streaming   = sess->viewHistory().streamingView;
    }
    p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState   = std::string{sessionQueueStateText(queueState_)};
    return p;
}

WireSyncPayload SessionRuntime::buildTailSync(size_t tailCount) {
    if (tailCount == 0) {
        return buildFullSync();
    }
    WireSyncPayload p;
    p.agentId   = agentId_;
    p.sessionId = sessionId_;
    auto sess   = session();
    if (!sess) {
        p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
        p.queueState   = std::string{sessionQueueStateText(queueState_)};
        return p;
    }
    const uint64_t total = sess->viewMessageCount();
    const uint64_t start = (total > tailCount) ? (total - tailCount) : 0;
    p.fromIndex          = start;
    p.totalMessages      = total;
    if (total > start) {
        if (!sess->collectViewRange(start, total, p.messages)) {
            p.messages.clear();
        }
    }
    p.deltaSeq     = sess->meta().deltaSeq;
    p.lastViewSeq  = sess->lastViewSeq();
    p.streaming    = sess->viewHistory().streamingView;
    p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState   = std::string{sessionQueueStateText(queueState_)};
    return p;
}

WireSyncPayload SessionRuntime::buildIncrementalSync(
    std::vector<SequencedViewMessage> rows,
    uint64_t                          afterSeq
) {
    WireSyncPayload p;
    p.incremental = true;
    p.agentId     = agentId_;
    p.sessionId   = sessionId_;
    auto sess     = session();
    if (!sess) {
        return buildFullSync();
    }
    for (const auto& row : rows) {
        if (row.message.id.empty()) {
            XX_LOGD(
                "[session] incremental replay unavailable: message without id (seq={}, session={})",
                row.seq,
                sessionId_
            );
            return buildFullSync();
        }
    }
    const uint64_t total = sess->viewMessageCount();
    p.fromIndex          = rows.empty() ? total : (rows.front().seq - 1);
    p.messages.reserve(rows.size());
    for (auto& row : rows) {
        p.messages.push_back(std::move(row.message));
    }
    p.totalMessages = total;
    p.deltaSeq      = sess->meta().deltaSeq;
    p.lastViewSeq   = sess->lastViewSeq();
    p.messageQueue  = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState    = std::string{sessionQueueStateText(queueState_)};
    XX_LOGD(
        "[session] incremental replay {} message(s) after seq {} (fromIndex={}, session={})",
        p.messages.size(),
        afterSeq,
        p.fromIndex,
        sessionId_
    );
    return p;
}

// ---------------------------------------------------------------------------
// 消息队列
// ---------------------------------------------------------------------------

void SessionRuntime::setQueueState(SessionQueueState state, std::string_view reason) {
    if (queueState_ == state) {
        return;
    }
    XX_LOGD(
        "[session] queue state {} -> {} ({}; session={})",
        sessionQueueStateText(queueState_),
        sessionQueueStateText(state),
        reason,
        sessionId_
    );
    queueState_ = state;
}

std::string SessionRuntime::pushMessageQueueItem(
    std::string                  text,
    std::string                  model,
    std::vector<MediaAttachment> attachments,
    std::string                  delivery,
    bool                         recovered,
    std::string                  source,
    bool                         unpauseHalted,
    bool                         resumeIfPaused
) {
    if (text.empty() && attachments.empty()) {
        return {};
    }
    const auto nowMs = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::system_clock::now().time_since_epoch()
    )
                                                .count());
    MessageQueueItem item;
    item.id              = fmt::format("q-{}", nextQueueItemId_++);
    item.text            = std::move(text);
    item.model           = std::move(model);
    item.attachments     = std::move(attachments);
    item.createdAtMs     = nowMs;
    item.delivery        = std::move(delivery);
    item.recovered       = recovered;
    item.source          = std::move(source);
    item.resumeRequested = resumeIfPaused;

    const bool isIdle    = !turnActive_.load(std::memory_order_acquire);
    const bool wasEmpty  = messageQueue_.empty();
    const bool wasHalted = isQueueHalted();

    const std::string itemId = item.id;
    messageQueue_.push_back(std::move(item));

    if (isIdle) {
        if (wasHalted && unpauseHalted) {
            setQueueState(
                wasEmpty ? SessionQueueState::Idle : SessionQueueState::Draining,
                "user input"
            );
        }
        wakeChannel_->try_send(ErrorCode{}, 1);
        if (!wasEmpty) {
            sendMessageQueueUpdate();
        }
    } else {
        sendMessageQueueUpdate();
    }
    return itemId;
}

bool SessionRuntime::submitTurnInput(
    std::string_view text,
    std::string_view source,
    bool             unpausePaused
) {
    if (stopped_.load(std::memory_order_acquire) || text.empty()) {
        return false;
    }
    const auto itemId = pushMessageQueueItem(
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
    return true;
}

void SessionRuntime::interruptAndRunNext() {
    if (messageQueue_.empty()) {
        return;
    }
    setQueueState(
        turnActive_.load(std::memory_order_acquire) ? SessionQueueState::Draining
                                                    : SessionQueueState::Idle,
        "interrupt and run next"
    );
    if (turnActive_.load(std::memory_order_acquire)) {
        pendingInsert_ = true;
        onCancel("interrupt_and_run_next");
    } else {
        wakeChannel_->try_send(ErrorCode{}, 1);
    }
}

void SessionRuntime::clearMessageQueue() {
    for (const auto& item : messageQueue_) {
        persistInputStatus(item.id, SessionStore::SessionInputStatus::Dropped);
    }
    // 待合并的 collect 输入一并丢弃: 必须应答, 否则对应客户端会一直等受理结果
    for (auto& entry : collectPending_) {
        replyUserInput(
            entry.sender,
            entry.reqId,
            InputDelivery::Collect,
            InputStatus::Rejected,
            InputRejectReason::QueueCleared,
            "message queue cleared before the input was submitted"
        );
    }
    collectPending_.clear();
    messageQueue_.clear();
    sendMessageQueueUpdate();
}

bool SessionRuntime::removeQueueItem(std::string_view itemId) {
    auto it = std::find_if(
        messageQueue_.begin(),
        messageQueue_.end(),
        [&](const MessageQueueItem& item) {
            return item.id == itemId;
        }
    );
    if (it == messageQueue_.end()) {
        return false;
    }
    persistInputStatus(itemId, SessionStore::SessionInputStatus::Dropped);
    messageQueue_.erase(it);
    sendMessageQueueUpdate();
    return true;
}

void SessionRuntime::flushCollectWindow() {
    if (collectPending_.empty()) {
        return;
    }
    auto pending = std::move(collectPending_);
    collectPending_.clear();

    std::string                  mergedText;
    std::string                  mergedModel;
    std::vector<MediaAttachment> mergedAttachments;
    for (auto& entry : pending) {
        if (!mergedText.empty()) {
            mergedText += "\n";
        }
        mergedText += entry.text;
        if (!entry.model.empty()) {
            mergedModel = entry.model;
        }
        for (auto& att : entry.attachments) {
            mergedAttachments.push_back(std::move(att));
        }
    }
    const bool turnActive = turnActive_.load(std::memory_order_acquire);
    const bool startsNow  = !turnActive && messageQueue_.empty();
    const std::string mergedTextCopy = mergedText;

    const auto itemId = pushMessageQueueItem(
        std::move(mergedText),
        std::move(mergedModel),
        std::move(mergedAttachments),
        std::string{InputDelivery::NextTurn}
    );
    persistInputAdmitted(
        MessageQueueItem{
            .id          = itemId,
            .text        = mergedTextCopy,
            .model       = {},
            .attachments = {},
            .createdAtMs = 0,
            .delivery    = std::string{InputDelivery::NextTurn},
            .recovered   = false,
        },
        pending.empty() ? 0 : pending.front().reqId
    );

    for (auto& entry : pending) {
        replyUserInput(
            entry.sender,
            entry.reqId,
            InputDelivery::Collect,
            startsNow ? InputStatus::Started : InputStatus::Queued,
            {},
            fmt::format("merged with {} other collected input(s)", pending.size() - 1),
            itemId
        );
    }
    XX_LOGI(
        "[session] collected {} input(s) merged into one turn (session={})",
        pending.size(),
        sessionId_
    );
}

// ---------------------------------------------------------------------------
// 输入记录持久化
// ---------------------------------------------------------------------------

void SessionRuntime::persistInputAdmitted(const MessageQueueItem& item, uint64_t reqId) {
    if (!item.id.empty()) {
        locallyAdmittedInputs_.insert(item.id);
    }
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore || item.id.empty()) {
        XX_LOGD("[session] inbox disabled for input {} (persistence off or invalid id)", item.id);
        return;
    }
    auto                             store = agent->agentContext->sessions->sessionStore;
    SessionStore::SessionInputRecord record;
    record.id       = item.id;
    record.delivery = item.delivery;
    record.status   = std::string{SessionStore::SessionInputStatus::Admitted};
    record.createdMs
        = item.createdAtMs > 0
              ? item.createdAtMs
              : static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch()
              )
                                         .count());
    utilxx_base::Json payload{
        {"text",     item.text    },
        {"model",    item.model   },
        {"delivery", item.delivery},
    };
    if (reqId != 0) {
        payload["requestId"] = reqId;
    }
    if (!item.attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : item.attachments) {
            auto meta = att;
            meta.dataUrl.clear();
            arr.push_back(meta.toJson());
        }
        payload["attachments"] = std::move(arr);
    }
    record.payload     = utilxx_base::Json(payload).dump();
    auto sess          = session();
    record.admittedSeq = sess ? static_cast<int64_t>(sess->meta().deltaSeq) : 0;
    store->addSessionInput(sessionId_, record);
    XX_LOGD(
        "[session] inbox admitted input {} (session={}, delivery={})",
        record.id,
        sessionId_,
        record.delivery
    );
}

void SessionRuntime::persistInputStatus(
    std::string_view id,
    std::string_view status,
    uint64_t         promotedSeq
) {
    if (id.empty()) {
        return;
    }
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore) {
        return;
    }
    auto store = agent->agentContext->sessions->sessionStore;
    if (status == SessionStore::SessionInputStatus::Promoted) {
        store->markSessionInputPromoted(sessionId_, id, promotedSeq);
    } else {
        store->setSessionInputStatus(sessionId_, id, status);
    }
}

void SessionRuntime::recoverPendingInputs() {
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore) {
        return;
    }
    auto store = agent->agentContext->sessions->sessionStore;
    auto rows  = store->listSessionInputs(sessionId_, SessionStore::SessionInputStatus::Admitted);
    if (rows.empty()) {
        return;
    }
    size_t recoveredCount = 0;
    for (auto& row : rows) {
        if (locallyAdmittedInputs_.count(row.id) != 0) {
            continue;
        }
        {
            const bool queued = std::any_of(
                messageQueue_.begin(),
                messageQueue_.end(),
                [&](const MessageQueueItem& it) {
                    return it.id == row.id;
                }
            );
            if (queued) {
                continue;
            }
        }
        MessageQueueItem item;
        item.id        = row.id;
        item.delivery  = row.delivery.empty() ? std::string{InputDelivery::NextTurn} : row.delivery;
        item.recovered = true;
        item.createdAtMs = row.createdMs;
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                auto payload = utilxx_base::Json::parse(row.payload);
                item.text    = payload.value("text", std::string{});
                item.model   = payload.value("model", std::string{});
                if (payload.contains("attachments") && payload["attachments"].is_array()) {
                    for (const auto& att : payload["attachments"]) {
                        item.attachments.push_back(MediaAttachment::fromJson(att));
                    }
                }
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGW(
                    "[session] recovered input {} payload unreadable ({}): {}",
                    row.id,
                    sessionId_,
                    errmsg
                );
                return false;
            }
        );
        if (item.text.empty() && item.attachments.empty()) {
            store->setSessionInputStatus(
                sessionId_,
                row.id,
                SessionStore::SessionInputStatus::Dropped
            );
            continue;
        }
        messageQueue_.push_back(std::move(item));
        ++recoveredCount;
    }
    locallyAdmittedInputs_.clear();
    if (recoveredCount == 0) {
        return;
    }
    setQueueState(SessionQueueState::Paused, "recovered pending inputs");
    XX_LOGW(
        "[session] recovered {} pending input(s) after restart; queue paused until user confirms "
        "(session={})",
        recoveredCount,
        sessionId_
    );
    sendMessageQueueUpdate();
}

// ---------------------------------------------------------------------------
// 输入受理应答
// ---------------------------------------------------------------------------

void SessionRuntime::replyOkTo(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     reqId
) {
    auto ep = agentEndpoint_.lock();
    if (!ep) {
        return;
    }
    if (auto hostEndpoint = ep->endpoint()) {
        hostEndpoint->replyOk(sender, reqId);
    }
}

void SessionRuntime::replyUserInput(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t         reqId,
    std::string_view delivery,
    std::string_view status,
    std::string_view reason,
    std::string      detail,
    std::string_view itemId
) {
    auto ep = agentEndpoint_.lock();
    if (!ep) {
        return;
    }
    auto hostEndpoint = ep->endpoint();
    if (!hostEndpoint) {
        return;
    }
    WireDataUserInput data;
    data.status   = std::string{status};
    data.delivery = std::string{delivery};
    data.itemId   = std::string{itemId};
    data.reason   = std::string{reason};
    data.detail   = std::move(detail);
    utilxx_base::Json j = io::replyDataUserInputToJson(data);
    if (std::string_view{status} == InputStatus::Rejected) {
        // 被拒绝: 结构化原因进 data.reason, 应答本身按参数/状态错误分类
        const bool badArgs = std::string_view{reason} == InputRejectReason::EmptyContent
                             || std::string_view{reason} == InputRejectReason::BadDelivery
                             || std::string_view{reason} == InputRejectReason::AttachmentTooLarge
                             || std::string_view{reason} == InputRejectReason::TooManyAttachments;
        hostEndpoint->replyFail(
            sender,
            reqId,
            badArgs ? WireReplyReason::InvalidArgs : WireReplyReason::InvalidState,
            std::string{detail},
            std::move(j)
        );
        return;
    }
    hostEndpoint->replyOk(sender, reqId, std::move(j));
}

// ---------------------------------------------------------------------------
// 输入投递
// ---------------------------------------------------------------------------

void SessionRuntime::handleUserInput(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    WireUserInput                                input,
    uint64_t                                     reqId
) {
    const std::string_view delivery = InputDelivery::normalize(input.delivery);
    auto                   ep       = agentEndpoint_.lock();
    if (!ep) {
        return;
    }
    auto hostEndpoint = ep->endpoint();

    // 界面送来输入 = 这个进程有人在用: 刷新 uiActiveMs (控制面端点不算)
    if (hostEndpoint && !hostEndpoint->isControlConnection(sender)) {
        if (auto agent = this->agent();
            agent && agent->agentContext && agent->agentContext->runtimeRegistry) {
            agent->agentContext->runtimeRegistry->touchUiActive();
        }
    }

    auto reject = [&](std::string_view reason, std::string detail) {
        replyUserInput(sender, reqId, delivery, InputStatus::Rejected, reason, std::move(detail));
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

    // `collect`: 进入静默合并窗口 (窗口内同一客户端的连续输入合并为一条)
    if (delivery == InputDelivery::Collect && config_.collectWindow.count() > 0) {
        collectPending_.push_back(CollectEntry{
            .sender      = sender,
            .reqId       = reqId,
            .text        = std::move(input.text),
            .model       = std::move(input.model),
            .attachments = std::move(input.attachments),
        });
        if (collectTimer_) {
            collectTimer_->expires_after(config_.collectWindow);
            collectTimer_->async_wait([self = shared_from_this()](ErrorCode ec) {
                if (!ec) {
                    self->flushCollectWindow();
                }
            });
        }
        XX_LOGD(
            "[session] input collected ({} pending, session={})",
            collectPending_.size(),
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
            const auto itemId     = pushMessageQueueItem(
                std::move(input.text),
                std::move(input.model),
                std::move(input.attachments),
                std::string{InputDelivery::NextTurn}
            );
            inboxItem.id = itemId;
            persistInputAdmitted(inboxItem, reqId);
            replyUserInput(
                sender,
                reqId,
                delivery,
                turnActive ? InputStatus::Queued : InputStatus::Started,
                {},
                "input carries attachments: queued as a new turn",
                itemId
            );
            return;
        }

        SessionPendingInput pending;
        pending.id       = fmt::format("i-{}", nextInboxId_++);
        pending.text     = std::move(input.text);
        pending.model    = std::move(input.model);
        pending.source   = "user";
        pending.delivery = std::string{delivery};
        pending.createdAtMs
            = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()
            )
                                       .count());
        MessageQueueItem inboxItem{
            .id          = pending.id,
            .text        = pending.text,
            .model       = pending.model,
            .attachments = {},
            .createdAtMs = pending.createdAtMs,
            .delivery    = pending.delivery,
            .recovered   = false,
        };
        const auto pendingId = pending.id;
        sess->enqueuePendingInput(std::move(pending));
        persistInputAdmitted(inboxItem, reqId);
        XX_LOGI(
            "[session] input steered as {} (turn_active={}, session={})",
            delivery,
            turnActive,
            sessionId_
        );
        replyUserInput(
            sender,
            reqId,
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
    const bool        startsNow = !turnActive && messageQueue_.empty();
    const std::string textCopy  = input.text;
    const std::string modelCopy = input.model;
    const auto        itemId    = pushMessageQueueItem(
        std::move(input.text),
        std::move(input.model),
        std::move(input.attachments),
        std::string{delivery},
        /*recovered=*/false,
        /*source=*/{},
        /*unpauseHalted=*/true
    );
    persistInputAdmitted(
        MessageQueueItem{
            .id          = itemId,
            .text        = textCopy,
            .model       = modelCopy,
            .attachments = {},
            .createdAtMs = 0,
            .delivery    = std::string{delivery},
            .recovered   = false,
        },
        reqId
    );
    replyUserInput(
        sender,
        reqId,
        delivery,
        startsNow ? InputStatus::Started : InputStatus::Queued,
        {},
        startsNow ? "turn started" : "queued behind the running turn",
        itemId
    );
}

// ---------------------------------------------------------------------------
// 其余会话级请求
// ---------------------------------------------------------------------------

void SessionRuntime::handleCancel(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     reqId
) {
    // 仅在轮次进行中时暂停队列: 空闲时收到取消不应置位暂停
    if (turnActive_.load(std::memory_order_acquire)) {
        setQueueState(SessionQueueState::Paused, "cancel");
    }
    onCancel("wire_cancel");
    replyOkTo(sender, reqId);
}

void SessionRuntime::handleInterruptAndRunNext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     reqId
) {
    interruptAndRunNext();
    replyOkTo(sender, reqId);
}

void SessionRuntime::handleSelectModel(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireSelectModel&                       req,
    uint64_t                                     reqId
) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    auto agent = this->agent();
    if (!agent) {
        if (host) {
            host->replyFail(sender, reqId, WireReplyReason::InvalidState, "agent is not available");
        }
        return;
    }
    const std::string target
        = req.model.empty() ? agent->getCurrentModelName(sessionId_) : req.model;
    bool known = false;
    if (agent->agentContext && agent->agentContext->agentConfig) {
        known = agent->agentContext->agentConfig->availableModels.contains(target);
    }
    if (!known && agent->agentContext && agent->agentContext->modelRegistry) {
        known = agent->agentContext->modelRegistry->hasModel(target);
    }
    if (!known) {
        if (host) {
            host->replyFail(
                sender,
                reqId,
                WireReplyReason::ModelNotFound,
                fmt::format("model '{}' is not registered", target)
            );
        }
        return;
    }
    agent->selectModel(sessionId_, target);
    if (host) {
        host->replyOk(sender, reqId, io::replyDataModelToJson(WireDataModel{.model = target}));
    }
    publishModelInfo();
}

void SessionRuntime::handleInterruptResponse(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireInterruptResponse&                 req,
    uint64_t                                     reqId
) {
    const bool found = resolveInterrupt(req.id, utilxx_base::Json{req.result});
    auto       ep    = agentEndpoint_.lock();
    auto       host  = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    if (found) {
        host->replyOk(sender, reqId);
    } else {
        host->replyFail(
            sender,
            reqId,
            WireReplyReason::InterruptNotFound,
            fmt::format("interrupt #{} is unknown or already answered", req.id)
        );
    }
}

void SessionRuntime::handleGetContext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetContext&                        req,
    uint64_t                                     reqId
) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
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
    if (req.tail > 0 && msgs.is_array() && msgs.size() > req.tail) {
        utilxx_base::Json window = utilxx_base::Json::array();
        const size_t      begin  = msgs.size() - req.tail;
        for (size_t i = begin; i < msgs.size(); ++i) {
            window.push_back(msgs[i]);
        }
        msgs = std::move(window);
    }
    host->replyOk(
        sender,
        reqId,
        io::replyDataContextMessagesToJson(WireDataContextMessages{.messages = std::move(msgs)})
    );
}

void SessionRuntime::handleCompactContext(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireCompactContext&                    /*req*/,
    uint64_t                                     reqId
) {
    auto ep   = agentEndpoint_.lock();
    auto host = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    auto agent = this->agent();
    if (!agent || !agent->agentContext || !agent->agentContext->bus) {
        host->replyFail(sender, reqId, WireReplyReason::InvalidState, "agent is not ready for compaction");
        return;
    }
    // 应答只能等压缩真的结束 (订阅 SummarizationCompactDone): 按 FIFO 逐个应答
    pendingCompactAcks_.push_back(PendingCompactAck{reqId, sender});
    auto bus   = agent->agentContext->bus;
    auto sid   = sessionId_;
    auto self  = shared_from_this();
    asio::co_spawn(
        bus->executor(),
        [bus, sid, self, reqId, sender]() -> asio::awaitable<void> {
            co_await agentxx::util::catchErrorAsync(
                [bus, sid]() -> asio::awaitable<void> {
                    co_await bus->publish<events::EventCompactContext>(
                        events::Topic::SummarizationCompact,
                        events::EventCompactContext{.sessionId = sid}
                    );
                    co_return;
                },
                [sid, self, reqId, sender](std::string errmsg) -> asio::awaitable<void> {
                    XX_LOGW("[session] compact publish failed (session={}): {}", sid, errmsg);
                    asio::post(self->ex_, [self, reqId, errmsg, sender] {
                        auto& queue = self->pendingCompactAcks_;
                        auto  pos   = std::find_if(
                            queue.begin(),
                            queue.end(),
                            [reqId](const PendingCompactAck& ack) {
                                return ack.reqId == reqId;
                            }
                        );
                        if (pos == queue.end()) {
                            return; // 已被完成事件应答
                        }
                        queue.erase(pos);
                        auto ep2   = self->agentEndpoint_.lock();
                        auto host2 = ep2 ? ep2->endpoint() : nullptr;
                        if (host2) {
                            host2->replyFail(
                                sender,
                                reqId,
                                WireReplyReason::Internal,
                                fmt::format("compact publish failed: {}", errmsg)
                            );
                        }
                    });
                    co_return;
                }
            );
        },
        asio::detached
    );
}

void SessionRuntime::handleGetViewMessages(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireGetViewMessages&                   req,
    uint64_t                                     reqId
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
        host->replyOk(sender, reqId, io::replyDataViewMessagesToJson(page));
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
    host->replyOk(sender, reqId, io::replyDataViewMessagesToJson(page));
}

void SessionRuntime::handleClearMessageQueue(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     reqId
) {
    clearMessageQueue();
    replyOkTo(sender, reqId);
}

void SessionRuntime::handleRemoveQueueItem(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireRemoveQueueItem&                   req,
    uint64_t                                     reqId
) {
    const bool removed = removeQueueItem(req.itemId);
    auto       ep      = agentEndpoint_.lock();
    auto       host    = ep ? ep->endpoint() : nullptr;
    if (!host) {
        return;
    }
    if (removed) {
        host->replyOk(sender, reqId);
    } else {
        host->replyFail(
            sender,
            reqId,
            WireReplyReason::ItemNotFound,
            fmt::format("queue item '{}' not found", req.itemId)
        );
    }
}

void SessionRuntime::handleListDir(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const WireListDir&                           req,
    uint64_t                                     reqId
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
        [self, host, agent, req, reqId, sender]() -> asio::awaitable<void> {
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
                host->replyOk(sender, reqId, io::replyDataListDirToJson(data));
            } else {
                host->replyFail(sender, reqId, WireReplyReason::Internal, errmsg);
            }
        },
        asio::detached
    );
}

// ---------------------------------------------------------------------------
// 中断
// ---------------------------------------------------------------------------

asio::awaitable<utilxx_base::Json> SessionRuntime::handleInterrupt(
    std::string_view interruptNode,
    std::string_view interruptValue,
    std::string_view interruptArgJson
) {
    const auto timeout = config_.interruptTimeout;
    auto       ep      = agentEndpoint_.lock();
    auto       host    = ep ? ep->endpoint() : nullptr;
    if (!host || !host->hasAliveUiConnection()) {
        // 没有界面连接且未设超时: 这次询问要等到客户端重新接入或端点停止/取消
        if (timeout.count() <= 0) {
            XX_LOGW(
                "[session] interrupt requested with no connected ui client and no timeout; "
                "it waits until a client reconnects or the runtime stops (session={})",
                sessionId_
            );
        }
    }

    auto    ch   = std::make_shared<RespChannel>(ex_, 1);
    int64_t id   = nextReqId_++;
    pending_[id] = PendingInterrupt{
        ch,
        std::string{interruptNode},
        std::string{interruptValue},
        std::string{interruptArgJson}
    };

    publish(WireInterruptRequest{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .id        = id,
        .node      = std::string{interruptNode},
        .value     = std::string{interruptValue},
        .argJson   = std::string{interruptArgJson},
    });

    utilxx_base::Json result      = utilxx_base::Json::array();
    bool              gotResponse = false;
    bool              canceled    = false;
    auto              sessForCancel = session();
    std::shared_ptr<neograph::graph::CancelToken> waitOp;
    if (sessForCancel) {
        if (auto sessToken = sessForCancel->getCancelToken()) {
            waitOp = sessToken->fork();
            static_cast<void>(waitOp->bind_executor(ex_));
            if (waitOp->is_cancelled()) {
                canceled = true;
            }
        }
    }
    if (!canceled) {
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                if (timeout.count() > 0) {
                    if (waitOp) {
                        result = co_await ch->async_receive(asio::bind_cancellation_slot(
                            waitOp->slot(),
                            asio::cancel_after(timeout, asio::use_awaitable)
                        ));
                    } else {
                        result = co_await ch->async_receive(
                            asio::cancel_after(timeout, asio::use_awaitable)
                        );
                    }
                } else {
                    if (waitOp) {
                        result = co_await ch->async_receive(
                            asio::bind_cancellation_slot(waitOp->slot(), asio::use_awaitable)
                        );
                    } else {
                        result = co_await ch->async_receive(asio::use_awaitable);
                    }
                }
                gotResponse = true;
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                if (waitOp && waitOp->is_cancelled()) {
                    canceled = true;
                    co_return false;
                }
                XX_LOGW("[session] interrupt #{} ended early: {}", id, errmsg);
                co_return false;
            },
            nullptr,
            waitOp
        );
    }
    pending_.erase(id);
    if (canceled) {
        co_return utilxx_base::Json{
            {"__Canceled__", true}
        };
    }
    if (!gotResponse) {
        // 超时/异常结束 (用户未响应): 通知客户端该中断已过期
        if (host && host->hasAliveUiConnection()) {
            publish(WireInterruptExpired{
                .agentId   = agentId_,
                .sessionId = sessionId_,
                .id        = id,
            });
        }
    }
    co_return result;
}

bool SessionRuntime::resolveInterrupt(int64_t id, utilxx_base::Json result) {
    auto it = pending_.find(id);
    if (it == pending_.end()) {
        return false;
    }
    it->second.ch->try_send(ErrorCode{}, std::move(result));
    // 该中断已被某一客户端处理解决, 通知所有关注者此中断已结束
    publish(WireInterruptExpired{
        .agentId   = agentId_,
        .sessionId = sessionId_,
        .id        = id,
    });
    return true;
}

void SessionRuntime::failAllPending() {
    // 端点停止: 把还在等的中断全部结束掉, 避免 BaseAgent 的协程一直卡在等待上
    for (auto& [id, p] : pending_) {
        p.ch->try_send(ErrorCode{}, utilxx_base::Json::array());
    }
    pending_.clear();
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
    if (graceTimer_ || stopped_.load(std::memory_order_acquire)) {
        return;
    }
    if (!config_.stopWhenAllClientsDisconnected) {
        return;
    }
    if (agentConfigAllowsHeadlessTurn()) {
        return;
    }
    auto self = shared_from_this();
    graceTimer_ = std::make_shared<asio::steady_timer>(ex_);
    graceTimer_->expires_after(config_.gracePeriod);
    graceTimer_->async_wait([self](ErrorCode ec) {
        if (ec) {
            return;
        }
        auto ep   = self->agentEndpoint_.lock();
        auto host = ep ? ep->endpoint() : nullptr;
        if (host && host->hasAliveUiConnection()) {
            return; // 宽限期内有客户端接入
        }
        XX_LOGW(
            "[session] no client reconnected within grace period; canceling turn (session={})",
            self->sessionId_
        );
        if (self->turnActive_.load(std::memory_order_acquire)) {
            self->setQueueState(SessionQueueState::Paused, "grace period expired");
            self->onCancel("grace_period_expired");
            // 宽限期满: 挂起的中断询问一并结束 (否则调用方要等到自己超时)
            self->failAllPending();
        }
    });
}

void SessionRuntime::cancelGraceTimer() {
    auto t = std::move(graceTimer_);
    if (t) {
        t->cancel();
    }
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
                              if (sp->pendingCompactAcks_.empty()) {
                                  return;
                              }
                              auto pending = sp->pendingCompactAcks_.front();
                              sp->pendingCompactAcks_.pop_front();
                              auto ep   = sp->agentEndpoint_.lock();
                              auto host = ep ? ep->endpoint() : nullptr;
                              if (!host) {
                                  return;
                              }
                              if (ok) {
                                  host->replyOk(pending.sender, pending.reqId);
                              } else {
                                  host->replyFail(
                                      pending.sender,
                                      pending.reqId,
                                      WireReplyReason::Internal,
                                      "context compaction did not complete"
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
    if (auto agent = this->agent(); agent && agent->agentContext) {
        co_await agent->agentContext->getSessionAsync(sessionId_);
    }
    recoverPendingInputs();
    // 事件投递入口: 登记本运行时作为该会话的驱动者
    if (auto sess = session()) {
        sess->inputSink = weak_from_this();
    }
    while (!stopped_.load(std::memory_order_acquire)) {
        if (pendingInsert_) {
            pendingInsert_ = false;
            setQueueState(SessionQueueState::Draining, "insert after interrupt");
        }

        if (isQueueHalted() || messageQueue_.empty()) {
            turnActive_.store(false, std::memory_order_release);
            // 端点已释放: 不会再有人关注本会话, 退出驱动循环
            if (!agentEndpoint_.lock()) {
                break;
            }
            auto [ec, val]
                = co_await wakeChannel_->async_receive(asio::as_tuple(asio::use_awaitable));
            if (ec || stopped_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        auto currentItem = std::move(messageQueue_.front());
        messageQueue_.pop_front();
        sendMessageQueueUpdate();

        turnActive_.store(true, std::memory_order_release);
        setQueueState(
            queueState_ == SessionQueueState::Draining ? SessionQueueState::Draining
                                                       : SessionQueueState::Running,
            "turn started"
        );
        persistInputStatus(
            currentItem.id,
            SessionStore::SessionInputStatus::Promoted,
            session() ? session()->meta().deltaSeq : 0
        );

        auto agent = this->agent();
        if (!agent) {
            turnActive_.store(false, std::memory_order_release);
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
            auto d = WireDelta{
                .message = std::make_shared<ViewMessage>(std::move(vm)),
                .type    = WireDelta::Type::InsertMessage,
            };
            d.seq = sess->nextDeltaSeq();
            publishFromSession(WireMessage{std::move(d)});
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

        auto io = ioAdapter();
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
        if (!turnResult.hasError && !turnResult.interrupted) {
            setQueueState(
                messageQueue_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "turn completed"
            );
        } else if (std::any_of(
                       messageQueue_.begin(),
                       messageQueue_.end(),
                       [](const MessageQueueItem& item) {
                           return item.resumeRequested;
                       }
                   )) {
            setQueueState(
                messageQueue_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "event input asked to resume"
            );
        } else {
            setQueueState(SessionQueueState::Paused, "turn failed or interrupted");
            if (!messageQueue_.empty()) {
                sendMessageQueueUpdate();
            }
        }
        turnActive_.store(false, std::memory_order_release);
    }
    running_.store(false, std::memory_order_release);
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
        }
    }
    cancelGraceTimer();
    failAllPending();
    if (wakeChannel_) {
        wakeChannel_->close();
    }
    collectPending_.clear();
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
    auto pendingAcks = std::move(pendingCompactAcks_);
    pendingCompactAcks_.clear();
    if (auto ep = agentEndpoint_.lock()) {
        auto host = ep->endpoint();
        if (host) {
            for (const auto& ack : pendingAcks) {
                host->replyFail(
                    ack.sender,
                    ack.reqId,
                    WireReplyReason::InvalidState,
                    "session runtime stopped"
                );
            }
        }
    }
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
    host->sendToConnection(
        transport,
        WireMessage{buildTailSync(effectiveSyncTailCount(historyTail))}
    );
}

void SessionRuntime::handleModelChanged() {
    publishModelInfo();
}

void SessionRuntime::onUiConnectionsLost() {
    if (!turnActive_.load(std::memory_order_acquire)) {
        return;
    }
    startGraceTimer();
}
} // namespace agent
} // namespace agentxx
