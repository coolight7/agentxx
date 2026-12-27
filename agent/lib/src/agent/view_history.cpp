#include "agentxx/agent/view_history.h"

#include "agentxx/agent/persist_throttle.h"
#include "agentxx/util/observability.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace agent {

ViewHistory::ViewHistory() = default;

ViewHistory::~ViewHistory() {
    // 析构线程安全守卫:
    // - pendingViewOps_ 与 hooks_ 严格约定仅在 bound io 线程访问
    // - 若在非 io 线程析构 (如 SessionsManager::remove 在其他线程释放最后引用),
    //   禁止跨线程触发 SQLite 写入数据库或并发读写 pendingViewOps_;
    //   此时主程序/进程正在拆卸, 直接丢弃待写入磁盘的操作并记录警告
    if (isIoThread()) {
        flushPendingViewOps();
    } else if (!pendingViewOps_.empty()) {
        XX_LOGW(
            "ViewHistory destructor called off io thread; discarding {} pending view ops",
            pendingViewOps_.size()
        );
        pendingViewOps_.clear();
    }
}

std::string ViewHistory::append(ViewMessage msg, std::string_view reuseId) {
    assertIoThread();

    std::string id;
    if (reuseId.empty()) {
        id = fmt::format("msg_{:06d}", ++msgIdCounter_);
    } else {
        // 定稿路径: 沿用直播槽预留的 id (计数器在 beginStreaming 已推进)
        id = std::string{reuseId};
    }
    msg.id = id;
    // 展示历史持久化序号: 会话内单调递增, 与库里 view_message.seq 一致
    // (绝对展示下标 = seq - 1)
    const auto viewSeq = ++viewSeqCounter_;
    viewWindow_.push_back(std::move(msg));
    // 维护 msgId → 绝对下标索引 (update 的 O(1) 定位用)
    msgIndex_.insert_or_assign(id, viewSeq - 1);
    // 持久化 (节流, 尽力而为): 压入待写入磁盘队列 — 首次立即写入数据库, 节流窗口内合并,
    // 待下次触发或轮末 flushPendingWrites() 补存 (消息 + 追加后计数同事务)
    if (hooks_.onAppendViewMessage) {
        enqueueViewPersist(PendingViewOp{
            .isAppend = true,
            .absIndex = viewSeq - 1,
            .counter  = msgIdCounter_,
            .seq      = viewSeq,
        });
    } else {
        // 内存模式 (没有会话库): 没有日志要写, 写入内存窗口即生效, 直接发增量
        emitViewDelta(viewWindow_.back(), true);
    }
    // 窗口淘汰 (只在待写入磁盘队列为空时真正删除, 见 maybeEvictViewWindow)
    maybeEvictViewWindow();
    return id;
}

std::string ViewHistory::beginStreaming(ViewMessage skeleton) {
    assertIoThread();
    // 预留 id (不推 viewSeqCounter_: 那段还没进历史)
    const auto id = fmt::format("msg_{:06d}", ++msgIdCounter_);
    skeleton.id   = id;
    streamingView = std::move(skeleton);
    return id;
}

void ViewHistory::appendStreamingText(std::string_view text) {
    assertIoThread();
    if (!streamingView.has_value() || text.empty()) {
        return;
    }
    streamingView->text.append(text);
}

void ViewHistory::mergeStreamingThink(const ViewMessage::ThinkData& data) {
    assertIoThread();
    if (!streamingView.has_value()) {
        return;
    }
    if (!streamingView->think.has_value()) {
        streamingView->think = data;
        return;
    }
    auto& think           = *streamingView->think;
    think.isEncrypted     = think.isEncrypted || data.isEncrypted;
    think.reasoningTokens = std::max(think.reasoningTokens, data.reasoningTokens);
}

std::string ViewHistory::finalizeStreaming(ViewMessage finalMsg) {
    assertIoThread();
    if (!streamingView.has_value()) {
        return append(std::move(finalMsg));
    }
    const auto id = streamingView->id;
    streamingView.reset();
    finalMsg.id = id;
    return append(std::move(finalMsg), id);
}

void ViewHistory::update(ViewMessage msg, bool announceDelta) {
    assertIoThread();

    if (msg.id.empty()) {
        XX_LOGW("ViewHistory::update: empty msg id, skipped");
        return;
    }
    // 定位同 id 消息: 先走 msgId 索引 (O(1)); 索引缺失或指向的消息已变
    // 则回退线性扫描并修复索引 (窗口/索引仅本类维护, 回退属防御)
    const auto absIndex = absoluteIndexOfId(msg.id);
    if (absIndex.has_value()) {
        const auto pos = static_cast<size_t>(*absIndex - viewWindowBase_);
        viewWindow_[pos] = std::move(msg);
        // 持久化 (节流, 尽力而为): 覆盖库内对应行, 供重启恢复
        if (hooks_.onUpdateViewMessage) {
            enqueueViewPersist(PendingViewOp{
                .isAppend = false,
                .absIndex = *absIndex,
                .counter  = 0,
                .seq      = 0,
                .announce = announceDelta,
            });
        } else if (announceDelta) {
            emitViewDelta(viewWindow_[pos], false);
        }
        return;
    }
    // 已淘汰 (不在内存窗口): 只写库, 不改内存
    // - 调用方持有的是淘汰前读到的副本, 不能据此重建整行;
    //   客户端的显示以定稿的整条 upsert 为准
    XX_LOGD("ViewHistory::update: msg id {} is outside the window, write to store only", msg.id);
    if (hooks_.onUpdateViewMessage) {
        if (hooks_.onUpdateViewMessage(msg) && announceDelta) {
            emitViewDelta(msg, false);
        }
    } else if (announceDelta) {
        emitViewDelta(msg, false);
    }
}

std::vector<std::string> ViewHistory::replaceAll(std::vector<ViewMessage> msgs) {
    assertIoThread();
    std::vector<std::string> ids;
    // 直播槽非空 = 正在输出一段未定稿的内容: 覆写会让定稿那段接错位置, 调用方应先拒绝
    if (streamingView.has_value()) {
        XX_LOGW("ViewHistory::replaceAll ignored: a streaming segment is still open");
        return ids;
    }
    // 待写入磁盘的操作按绝对下标引用旧窗口, 替换后下标全变: 直接丢弃 (与 restoreWindow 同)
    pendingViewOps_.clear();
    viewEvictPending_ = false;

    viewWindow_.clear();
    viewWindowBase_ = 0;
    viewSeqCounter_ = 0;
    msgIndex_.clear();
    viewWindow_.reserve(msgs.size());
    msgIndex_.reserve(msgs.size());
    ids.reserve(msgs.size());
    // id 与序号全部重新分配: 旧行已被删掉, 复用旧 id 只会让客户端副本对不上
    for (auto& msg : msgs) {
        msg.id = fmt::format("msg_{:06d}", ++msgIdCounter_);
        const auto viewSeq = ++viewSeqCounter_;
        msgIndex_.insert_or_assign(msg.id, viewSeq - 1);
        ids.push_back(msg.id);
        viewWindow_.push_back(std::move(msg));
    }
    if (hooks_.onRewriteViewMessages) {
        hooks_.onRewriteViewMessages(viewWindow_, msgIdCounter_, viewSeqCounter_);
    }
    // 一次性写入后仍按窗口上限淘汰 (行已在库里, 删内存不丢数据)
    maybeEvictViewWindow();
    return ids;
}

void ViewHistory::setStoreHooks(SessionStoreHooks hooks) {
    assertIoThread();
    hooks_ = std::move(hooks);
}

void ViewHistory::setDeltaSink(std::function<void(const ViewMessage& msg, bool isAppend)> sink) {
    deltaSink_ = std::move(sink);
}

void ViewHistory::emitViewDelta(const ViewMessage& msg, bool isAppend) {
    if (deltaSink_) {
        deltaSink_(msg, isAppend);
    }
}

void ViewHistory::restore(
    std::vector<ViewMessage> messages,
    uint64_t                 msgIdCounter,
    uint64_t                 lastViewSeq
) {
    const auto total
        = std::max<uint64_t>(lastViewSeq, static_cast<uint64_t>(messages.size()));
    restoreWindow(std::move(messages), 0, total, msgIdCounter);
}

void ViewHistory::restoreWindow(
    std::vector<ViewMessage> messages,
    uint64_t                 base,
    uint64_t                 total,
    uint64_t                 msgIdCounter
) {
    assertIoThread();

    // 整体替换窗口前丢弃待写入磁盘队列: 队列按绝对下标引用消息, 替换后
    // 旧下标不再有效; 恢复发生在会话加载阶段, 此时不应有未写入磁盘增量
    pendingViewOps_.clear();
    viewEvictPending_ = false;

    // 进程重启/切会话后没有半截行: 直播槽一并清空
    streamingView.reset();

    viewWindow_     = std::move(messages);
    viewWindowBase_ = base;
    msgIdCounter_   = msgIdCounter;
    // 总数: 库内记录的优先; 老数据无记录时按"窗口首条下标 + 窗口条数"推算,
    // 保证后续追加的序号严格大于已存在的历史 (重连增量补拉不会漏消息)
    viewSeqCounter_ = std::max<uint64_t>(total, base + viewWindow_.size());
    // 重建 msgId → 绝对下标索引 (只含窗口内的 id)
    msgIndex_.clear();
    msgIndex_.reserve(viewWindow_.size());
    for (size_t i = 0; i < viewWindow_.size(); ++i) {
        if (false == viewWindow_[i].id.empty()) {
            msgIndex_.insert_or_assign(viewWindow_[i].id, base + i);
        }
    }
}

std::optional<uint64_t> ViewHistory::absoluteIndexOfId(std::string_view id) const {
    if (id.empty()) {
        return std::nullopt;
    }
    const auto windowEnd = viewWindowBase_ + viewWindow_.size();
    // 异构查找未开 (std::hash<std::string> 不是透明哈希): 一次 string 构造换 O(1) 定位
    const std::string key{id};
    if (auto idxIt = msgIndex_.find(key); idxIt != msgIndex_.end()) {
        const auto absIndex = idxIt->second;
        if (absIndex >= viewWindowBase_ && absIndex < windowEnd
            && viewWindow_[static_cast<size_t>(absIndex - viewWindowBase_)].id == id) {
            return absIndex;
        }
    }
    // 索引缺失/不一致: 线性扫描窗口并修复索引 (旧下标可能因淘汰而失效)
    for (size_t i = 0; i < viewWindow_.size(); ++i) {
        if (viewWindow_[i].id == id) {
            msgIndex_.insert_or_assign(key, viewWindowBase_ + i);
            return viewWindowBase_ + i;
        }
    }
    return std::nullopt;
}

const ViewMessage* ViewHistory::messageAt(uint64_t absIndex) const {
    if (absIndex < viewWindowBase_) {
        return nullptr;
    }
    const auto offset = absIndex - viewWindowBase_;
    if (offset >= viewWindow_.size()) {
        return nullptr;
    }
    return &viewWindow_[static_cast<size_t>(offset)];
}

const ViewMessage* ViewHistory::messageById(std::string_view id) const {
    const auto absIndex = absoluteIndexOfId(id);
    return absIndex.has_value() ? messageAt(*absIndex) : nullptr;
}

bool ViewHistory::collectRange(uint64_t start, uint64_t end, std::vector<ViewMessage>& out) {
    assertIoThread();
    out.clear();
    if (end > viewSeqCounter_) {
        end = viewSeqCounter_;
    }
    if (start >= end) {
        return true;
    }
    const auto memBase = viewWindowBase_;
    const auto memEnd  = viewWindowBase_ + viewWindow_.size();
    if (start < memBase) {
        // 前半段不在内存: 回库读 (页区间与 seq 一一对应)
        const uint64_t           headEnd = std::min(end, memBase);
        const uint64_t           want    = headEnd - start;
        std::vector<ViewMessage> page;
        if (hooks_.onLoadViewPage) {
            page = hooks_.onLoadViewPage(start, static_cast<uint32_t>(want));
            if (auto m = metrics_.lock(); m) {
                m->noteViewPageRead(true);
            }
        }
        if (page.size() != want) {
            // 库不可用/短页: 不能把不连续的内容当成合法页返回 (客户端会按
            // startIndex 对账), 直接回空页由调用方降级
            XX_LOGW(
                "ViewHistory::collectRange: page [{}, {}) from store is incomplete ({} of {}); "
                "older history unavailable",
                start,
                headEnd,
                page.size(),
                want
            );
            if (auto m = metrics_.lock(); m) {
                m->noteViewCollectPartial();
            }
            return false;
        }
        out = std::move(page);
    } else if (auto m = metrics_.lock(); m) {
        // 整段命中内存 (尾窗/追加快照的常规路径)
        m->noteViewPageRead(false);
    }
    // 内存覆盖的部分 (窗口比库新: tool 结果写回只在内存里)
    const uint64_t from = std::max(start, memBase);
    if (from < end && from < memEnd) {
        const uint64_t to = std::min(end, memEnd);
        out.insert(
            out.end(),
            viewWindow_.begin() + static_cast<ptrdiff_t>(from - memBase),
            viewWindow_.begin() + static_cast<ptrdiff_t>(to - memBase)
        );
    }
    return true;
}

void ViewHistory::maybeEvictViewWindow() {
    assertIoThread();
    if (viewWindowCap_ == 0 || viewWindow_.size() <= viewWindowCap_) {
        viewEvictPending_ = false;
        return;
    }
    // 待写入磁盘队列按下标引用内存: 队列非空时不删, 等 flush 后再试
    // (既不在 io 线程强做批量写库, 也不会出现"窗口里删了、库里还没写")
    if (!pendingViewOps_.empty()) {
        viewEvictPending_ = true;
        return;
    }
    viewEvictPending_ = false;
    // 成批删除: 至少清到 cap 以下, 且一次至少删 cap/4 条 —— 逐条 erase(begin())
    // 在长会话里是 O(n) 搬移, 分批后摊还成本可忽略
    const size_t batch = std::max<size_t>(viewWindowCap_ / 4, 1);
    size_t       drop  = viewWindow_.size() - viewWindowCap_;
    drop               = std::max(drop, batch);
    drop               = std::min(drop, viewWindow_.size());
    if (drop == 0) {
        return;
    }
    for (size_t i = 0; i < drop; ++i) {
        if (!viewWindow_[i].id.empty()) {
            msgIndex_.erase(viewWindow_[i].id);
        }
    }
    viewWindow_.erase(
        viewWindow_.begin(),
        viewWindow_.begin() + static_cast<ptrdiff_t>(drop)
    );
    viewWindowBase_ += drop;
    if (auto m = metrics_.lock(); m) {
        m->noteViewEvict(drop);
    }
    XX_LOGD(
        "ViewHistory: view window evicted {} message(s), window=[{}, {}) cap={}",
        drop,
        viewWindowBase_,
        viewWindowBase_ + viewWindow_.size(),
        viewWindowCap_
    );
}

void ViewHistory::enqueueViewPersist(PendingViewOp op) {
    // 同一条行的连续覆盖只留一条: PendingViewOp 只记绝对下标, 回放时读的是行
    // 当前内容, 中间状态没有写入数据库价值 (流式文本反复追加到同一条行时会调用很多次)
    if (false == op.isAppend) {
        for (auto& pending : pendingViewOps_) {
            if (false == pending.isAppend && pending.absIndex == op.absIndex) {
                // 同一行的多个更新合并成一条: 有一次要发增量就发
                pending.announce = pending.announce || op.announce;
                return;
            }
        }
    }
    pendingViewOps_.push_back(std::move(op));
    if (persist_.due()) {
        // 首次触发 / 距上次写入磁盘已超窗口: 立即回放全部待写入磁盘的操作 (含本条)
        flushPendingViewOps();
    }
}

void ViewHistory::flushPendingViewOps() {
    if (pendingViewOps_.empty() && !flushing_) {
        return;
    }
    if (flushing_) {
        // 写库回调里再次请求刷出 (例如写失败时追加了一条降级提示行): 记下来,
        // 等本轮流完后接着刷, 避免在遍历待写入队列的过程中改动它
        flushAgain_ = true;
        return;
    }
    flushing_ = true;
    // 最多连续刷若干轮: 每轮写库回调都可能因写失败追加提示行, 不能无限循环
    for (int round = 0; round < 8; ++round) {
        // 先整段取走待写入队列再遍历: 回调里新入队的操作留在 pendingViewOps_,
        // 下一轮处理 (遍历中直接 push 会让迭代器失效)
        auto ops = std::move(pendingViewOps_);
        pendingViewOps_.clear();
        const auto windowEnd = viewWindowBase_ + viewWindow_.size();
        for (const auto& op : ops) {
            // 绝对下标越界防御: restore 整体替换窗口时会先清空队列, 且淘汰只在队列
            // 为空时发生, 正常路径不会命中; 此处先做一次判断, 避免异常路径把错误数据写库
            if (op.absIndex < viewWindowBase_ || op.absIndex >= windowEnd) {
                XX_LOGW(
                    "ViewHistory::flushPendingViewOps: stale view index {} (window=[{}, {}))",
                    op.absIndex,
                    viewWindowBase_,
                    windowEnd
                );
                continue;
            }
            const auto& msg = viewWindow_[static_cast<size_t>(op.absIndex - viewWindowBase_)];
            // 展示增量由写库结果驱动: 写成功（日志已提交）才发
            if (op.isAppend) {
                if (hooks_.onAppendViewMessage
                    && hooks_.onAppendViewMessage(msg, op.counter, op.seq)) {
                    emitViewDelta(msg, true);
                }
            } else {
                if (hooks_.onUpdateViewMessage && hooks_.onUpdateViewMessage(msg)
                    && op.announce) {
                    emitViewDelta(msg, false);
                }
            }
        }
        persist_.markSaved();
        if (!flushAgain_ || pendingViewOps_.empty()) {
            break;
        }
        flushAgain_ = false;
    }
    flushAgain_ = false;
    flushing_ = false;
    // 队列表清空了: 之前因"待写入磁盘不为空"而推迟的淘汰现在可以做
    if (viewEvictPending_) {
        maybeEvictViewWindow();
    }
}

void ViewHistory::flushPendingWrites() {
    assertIoThread();
    flushPendingViewOps();
}

void ViewHistory::flushThrottled() {
    assertIoThread();
    if (!pendingViewOps_.empty() && persist_.windowElapsed()) {
        flushPendingViewOps();
    }
}

} // namespace agent
} // namespace agentxx
