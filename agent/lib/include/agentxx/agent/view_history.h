#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io_thread_bound.h"
#include "agentxx/agent/persist_throttle.h"
#include "agentxx/agent/session_store_hooks.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace agentxx {
namespace util {
class KeyMetrics;
} // namespace util

namespace agent {

/// 会话的展示历史 (尾部窗口 + 淘汰 + 持久化队列; 仅 io 线程)
///
/// 展示历史只常驻**尾部窗口**: 更早的页按需从会话库读, 内存不再随历史长度线性
/// 增长。绝对下标 absIndex = 持久化序号 seq - 1: view_message 表不删行、seq 由
/// 会话单调分配, 两者永远一致。
/// - 内存里只保留尾部 [windowBase(), windowBase() + window().size()), 该区间的
///   右端恒等于总数 (最新一条总在内存);
/// - 持久化按节流窗口合并: 追加/更新先压入待写入磁盘队列, 队列非空时不淘汰窗口,
///   以免队列里的绝对下标失效。
///
/// 直播槽 (streamingView): 进行中的流式消息不在展示历史里, 不占持久化序号、不写入
/// 磁盘、不参与分页; 只用于把半截内容发给中途接入的客户端, 定稿 (finalizeStreaming)
/// 时才用预留 id 走正常 append。
class ViewHistory : public IoThreadBound {
public:
    ViewHistory();
    ~ViewHistory();

    ViewHistory(const ViewHistory&)            = delete;
    ViewHistory& operator=(const ViewHistory&) = delete;

    /// 进行中的流式消息 (直播槽)
    /// - 至多一条; 定稿时才用预留 id 走 [append]
    std::optional<ViewMessage> streamingView;

    // -------------------------------------------------------------------
    // 窗口与分页
    // -------------------------------------------------------------------

    /// 内存里的展示历史窗口 (只读借用; **不是**完整历史)
    /// - 需要完整历史时用 [collectRange]; 只需要"最近几条"时直接遍历这里
    /// - 仅 io 线程访问 (与其它可变状态同一约束, 此处不重复断言)
    const std::vector<ViewMessage>& window() const noexcept {
        return viewWindow_;
    }

    /// 窗口首条的绝对下标 (= 首条消息的 seq - 1)
    uint64_t windowBase() const noexcept {
        return viewWindowBase_;
    }

    /// 窗口条数上限 (0 = 不淘汰, 内存模式)
    size_t windowCap() const noexcept {
        return viewWindowCap_;
    }

    /// 展示历史**总条数** (绝对下标空间大小; 不是窗口条数)
    size_t messageCount() const {
        assertIoThread();
        return static_cast<size_t>(viewSeqCounter_);
    }

    /// 按绝对下标取窗口内的消息; 不在内存 (已淘汰或超范围) 时返回 nullptr
    /// - 仅 io 线程调用; 返回的指针在同一窗口区间内稳定 (写入会重新分配请勿跨调用持有)
    const ViewMessage* messageAt(uint64_t absIndex) const;

    /// 按消息 id 取窗口内的消息; 不在窗口内返回 nullptr
    const ViewMessage* messageById(std::string_view id) const;

    /// 取 [start, end) 区间 (绝对下标): 内存优先、缺口回库读
    /// - `return` false 表示有一段读不到 (无会话库/读失败); 此时 `out` 为空,
    ///   调用方应按"没有更早历史"降级 (不要把短页当成合法的连续页)
    bool collectRange(uint64_t start, uint64_t end, std::vector<ViewMessage>& out);

    /// 设置窗口条数上限 (0 = 不淘汰)
    /// - 由 SessionsManager 在会话创建/恢复前写入; 运行期不再改变
    void setWindowCap(size_t cap) noexcept {
        viewWindowCap_ = cap;
    }

    /// 注入关键指标 (可选; 分页/淘汰计数写进同一份)
    void setMetrics(std::weak_ptr<agentxx::util::KeyMetrics> metrics) noexcept {
        metrics_ = std::move(metrics);
    }

    // -------------------------------------------------------------------
    // 写入 (仅 io 线程)
    // -------------------------------------------------------------------

    /// 追加一条消息 (入窗口 + 压持久化队列) 并返回分配的 msgId
    /// - 已绑定持久化回调时按节流规则写入数据库 (失败仅记日志)
    /// - `reuseId` 非空时沿用它 (定稿路径复用直播槽预留的 id, 否则客户端那条
    ///   流式项无法并到正式行); 此时不推进 msgIdCounter_
    /// - 追加后可能触发窗口淘汰 (仅当待写入磁盘队列为空时)
    std::string append(ViewMessage msg, std::string_view reuseId = {});

    /// 更新一条已存在的历史消息 (按 msg.id 定位)
    /// - 已绑定持久化回调时按节流规则更新库内对应行 (失败仅记日志)
    /// - `announceDelta` false: 写入生效后不发 UpdateMessage 增量（流式文本追加这类
    ///   已有 token 增量的更新用）
    /// - 已在窗口外 (被淘汰) 时**不改内存、直接写库**: 调用方持有的副本可能已过期,
    ///   不能据此重建整行; 客户端最终以定稿的整条 upsert 为准
    void update(ViewMessage msg, bool announceDelta = true);

    /// 整段替换展示历史 (插件接口表 `set_view_messages`)
    /// - 丢弃待写入磁盘队列与直播槽, 重置窗口/计数器/索引, 逐条重新分配 id 与序号,
    ///   再经 [SessionStoreHooks::onRewriteViewMessages] 一次写库
    /// - 直播槽非空 (= 正在输出一段未定稿的内容) 时调用方应先拒绝: 覆盖会让
    ///   定稿的那一段接错位置; 本函数遇到该情况只记日志并返回空
    /// - `return` 与入参同序的 id (未写入时为空)
    std::vector<std::string> replaceAll(std::vector<ViewMessage> msgs);

    // -------------------------------------------------------------------
    // 直播槽 (进行中的流式消息; 仅 io 线程)
    // -------------------------------------------------------------------

    /// 开始一段流式消息: 分配 msgId (复用 msgIdCounter_, 不推进 viewSeqCounter_)
    /// - `skeleton` 带 role/startTimeMs/think, 正文从空开始
    /// - 已有打开的另一段时直接覆盖 (调用方负责先定稿上一段)
    /// - `return` 本段的消息 id
    std::string beginStreaming(ViewMessage skeleton);

    /// 往直播槽追加正文/思考文本 (无槽时忽略)
    void appendStreamingText(std::string_view text);

    /// 合并思考元数据 (加密标记取或, reasoning_tokens 取大)
    void mergeStreamingThink(const ViewMessage::ThinkData& data);

    /// 定稿: 用预留 id 走正常 append (序号/写入磁盘/分页照旧)
    /// - `finalMsg` 的 id 被直播槽的 id 覆盖; 无槽时按普通追加处理
    /// - `return` 写入数据库后的消息 id
    std::string finalizeStreaming(ViewMessage finalMsg);

    /// 放弃直播槽 (整段视觉为空): 不写历史, 由调用方发 stream_end 让客户端丢弃流式项
    void clearStreaming() {
        assertIoThread();
        streamingView.reset();
    }

    // -------------------------------------------------------------------
    // 持久化与恢复
    // -------------------------------------------------------------------

    /// 绑定持久化回调 (由 SessionsManager 创建 Session 时注入; 测试可不绑定)
    void setStoreHooks(SessionStoreHooks hooks);

    /// 展示增量回调: 一条消息的写入生效后回调（追加 / 更新）
    /// - 持久化模式: 写库成功（日志提交）之后回调；写失败不回调
    /// - 内存模式（没有持久化回调）: 写入内存窗口后立即回调
    /// - `isAppend` true = InsertMessage，false = UpdateMessage
    void setDeltaSink(std::function<void(const ViewMessage& msg, bool isAppend)> sink);

    /// 从持久化状态恢复: 加载尾部窗口 + 总数 + msgIdCounter
    /// - 不触发持久化回调 (恢复本身不产生新的写入)
    /// - [lastViewSeq] 为历史总条数 (库内最大展示消息序号), 供重连增量补拉继续编号;
    ///   0 = 老数据未记录 (按窗口条数起算)
    /// - 等价于 `restoreWindow(messages, /*base=*/0, max(lastViewSeq, size), msgIdCounter)`,
    ///   供测试与内存模式使用
    void restore(
        std::vector<ViewMessage> messages,
        uint64_t                 msgIdCounter,
        uint64_t                 lastViewSeq = 0
    );

    /// 从持久化状态恢复尾部窗口 (窗口化加载路径)
    /// - `base` 为窗口首条的绝对下标, `total` 为历史总条数
    /// - 整体替换前先清空待写入磁盘队列 (旧下标失效); 加载阶段不应有未写入磁盘增量
    void restoreWindow(
        std::vector<ViewMessage> messages,
        uint64_t                 base,
        uint64_t                 total,
        uint64_t                 msgIdCounter
    );

    /// 展示历史持久化序号 (单调递增, 每条消息一个)
    /// - 与 deltaSeq (WireDelta 流序号) 相互独立: 本序号标识"持久化历史里的第几条"
    /// - 同时就是历史**总条数**: `absIndex = lastViewSeq() - 1` 是最后一条的绝对下标
    /// - 客户端在 Sync 里记录它, 重连时经 WriteHello.afterViewSeq 请求增量补拉
    uint64_t lastViewSeq() const {
        assertIoThread();
        return viewSeqCounter_;
    }

    /// 立即补存节流窗口内未写入磁盘的操作 (轮末统一调用)
    /// - 保证正常结束的轮次其 view 消息全部写入数据库;
    ///   仅进程异常退出时才可能丢失窗口内 (<3s) 的尾部消息
    void flushPendingWrites();

    /// 节流窗口已过时补刷一次待写入磁盘的操作 (会话的节流持久化触发)
    /// - 窗口内的增量继续留在队列里, 等下次触发或轮末 [flushPendingWrites]
    void flushThrottled();

    /// 是否有待写入磁盘的操作
    bool hasPendingWrites() const noexcept {
        return !pendingViewOps_.empty();
    }

    /// 是否绑定了追加/更新回调 (内存模式为 false)
    bool hasStoreHooks() const noexcept {
        return static_cast<bool>(hooks_.onAppendViewMessage)
               || static_cast<bool>(hooks_.onUpdateViewMessage);
    }

    /// 窗口与待写入磁盘队列都为空 (空会话不写盘的判定)
    bool empty() const noexcept {
        return viewWindow_.empty() && pendingViewOps_.empty();
    }

private:
    /// 待写入磁盘的展示历史操作 (保持 append/update 混合顺序, 回放即重放写序列)
    /// - 只记**绝对下标** (窗口基准会移动, 绝对下标才稳定), 不持有消息副本:
    ///   节流窗口内可能有成百上千条消息待写入磁盘, 逐条深拷贝会让消息在内存中存在
    ///   两份
    /// - 回放时按当下内容写入数据库: 同一消息在窗口内被多次更新只写最新内容, 最终
    ///   写入数据库结果与逐条拷贝一致 (append 先于其 update 入队)
    struct PendingViewOp {
        bool     isAppend = false;
        uint64_t absIndex = 0; ///< 该条消息的绝对下标 (= seq - 1)
        uint64_t counter  = 0; ///< isAppend 时的 msgIdCounter (与消息同事务提交)
        uint64_t seq      = 0; ///< isAppend 时的展示历史持久化序号 (见 [lastViewSeq])
        /// 提交后是否发 UpdateMessage 增量（同一行的多个更新合并时取或）
        bool     announce = true;
    };

    /// 窗口内某条消息的绝对下标; 不在窗口 (已淘汰) 时为空
    /// - 走 [msgIndex_]; 索引缺失或失效时线性扫描窗口并修复索引 (防御)
    std::optional<uint64_t> absoluteIndexOfId(std::string_view id) const;

    /// 标记: 有淘汰待做 (待写入磁盘队列非空时不能删内存, 否则队列里的下标失效)
    void maybeEvictViewWindow();

    /// 压入一条待写入磁盘 view 操作并按节流规则决定是否立即刷出
    void enqueueViewPersist(PendingViewOp op);

    /// 发一条展示增量（未绑定回调时忽略）
    void emitViewDelta(const ViewMessage& msg, bool isAppend);

    /// 回放并清空待写入磁盘队列 (更新节流时间戳)
    /// - 写库回调里可能追加新行 (如持久化降级提示写一条 Tip 行) 并再次请求刷出,
    ///   用 flushing_ / flushAgain_ 把重入的请求放到本轮结束后再刷
    void flushPendingViewOps();

    /// 持久化回调 (与会话共用同一份 SessionStoreHooks; 本类只用其中四个)
    SessionStoreHooks hooks_;

    /// 展示增量回调（见 [setDeltaSink]）
    std::function<void(const ViewMessage& msg, bool isAppend)> deltaSink_;

    /// 窗口内消息 id → 绝对下标索引 (仅 ioContext 线程读写)
    /// - 供 update 的 O(1) 定位: tool 结果写回按 msgId 更新消息,
    ///   长会话 (数千条) + 大量工具调用时, 每条结果都线性重扫一遍历史开销明显
    /// - 只含窗口内的 id (淘汰时同步移除, 内存随之下降); 索引未命中或与窗口
    ///   不一致时回退线性扫描并修复索引 (防御其他直接改动)
    /// - mutable: 只读查询路径 (messageById) 命中索引不一致时也会修它
    mutable std::unordered_map<std::string, uint64_t, std::hash<std::string>, std::equal_to<>>
        msgIndex_;

    /// 展示历史尾部窗口 (仅保留尾部若干条; 窗口内绝对下标连续)
    /// - 不变量: `viewWindowBase_ + viewWindow_.size() == viewSeqCounter_`
    ///   (最新一条总在内存, 所以尾窗/追加快照永远不需要读库)
    std::vector<ViewMessage> viewWindow_;

    std::vector<PendingViewOp> pendingViewOps_;

    /// 正在回放待写入磁盘队列 (写库回调内再次调用 flushPendingViewOps 时只置 flushAgain_)
    bool flushing_ = false;
    /// 回放期间又收到刷出请求 (本轮流完后继续)
    bool flushAgain_ = false;

    /// 标记: 有淘汰待做 (待写入磁盘队列非空时不能删内存, 否则队列里的下标失效)
    bool viewEvictPending_ = false;

    /// 展示历史消息 id 计数器 (`msg_000001` 递增; 含直播槽预留的 id)
    uint64_t msgIdCounter_ = 0;

    /// 展示历史持久化序号计数 (每次 append 递增; = 历史总条数)
    uint64_t viewSeqCounter_ = 0;

    /// 窗口首条的绝对下标 (= 窗口内首条消息的 seq - 1)
    uint64_t viewWindowBase_ = 0;

    /// 窗口条数上限 (0 = 不淘汰; 内存模式或没有会话库时恒为 0)
    size_t viewWindowCap_ = 0;

    /// 关键指标 (弱引用; 为空时不计数)
    std::weak_ptr<agentxx::util::KeyMetrics> metrics_;

    /// 节流写盘状态 (与 LLM 上下文共用同一套判定)
    ThrottledPersist persist_;
};

} // namespace agent
} // namespace agentxx
