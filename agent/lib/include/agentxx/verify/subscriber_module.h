#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>
#include <vector>

namespace agentxx::verify {

/// 重放请求的结果类型，与 Lean 模型 `AgentxxVerify.Subscriber.Replay` 对应
enum class ReplayKind : uint8_t {
    /// 补发区间 [lo, hi]
    Range = 0,
    /// 请求的位置早于缓冲窗口：要全量同步
    FullSync,
    /// 没有可重放的内容，或者连接当前不关注这个会话
    Stale,
};

/// 重放请求的结果：`kind` 为 `Range` 时 `lo` / `hi` 有效
struct ReplayResult {
    ReplayKind kind = ReplayKind::Stale;
    uint64_t   lo   = 0;
    uint64_t   hi   = 0;
};

/// 订阅表里一条记录，字段与 Lean 模型 `AgentxxVerify.Subscriber.State` 同名
struct SubscriberRecord {
    uint64_t id = 0;
    /// 表项是否在用。这是表自己的记录字段，不属于模型状态
    bool     used         = false;
    bool     attached     = false;
    /// 对方已确认收到的序号
    uint64_t watermark    = 0;
    /// 已经发出去的序号
    uint64_t publishedSeq = 0;
    /// 缓冲窗口里还留着的最早序号，由调用方告知
    uint64_t retainedFrom = 0;
    bool     graceActive  = false;
    bool     graceDone    = false;
};

/// SubscriberModule：一个连接对一个会话的关注、进度确认、重放范围与断线宽限。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/Subscriber.lean` 一一对应。模型是一个连接
/// 的状态机，这里是按连接编号索引的一张记录表，查找用线性扫描，不分配内存。
///
/// 主要保证，Lean 里已证明：
/// - 重放区间落在已经发布、且还在缓冲窗口内的范围里，见 `replay_range_bounds`；
/// - 断开之后不再发布增量，见 `publish_refused_after_detach`；
/// - 确认进度不倒退，见 `ack_no_backwards`；也不能超过已发布序号，见 `ack_not_past_published`；
/// - 宽限到点只取消一次，见 `grace_once`；而且只有全部连接都断开时才取消，
///   见 `grace_needs_all_detached`；重连之后宽限作废，见 `reconnected_clears_grace`。
///
/// 只在拥有它的线程上访问，即会话所在线程，不加锁；转移不做 I/O、不抛异常。
class SubscriberModule {
public:
    static constexpr uint32_t kDefaultCapacity = 64;
    static constexpr uint32_t kMaxCapacity     = 4096;

    explicit SubscriberModule(uint32_t capacity = kDefaultCapacity) noexcept;
    ~SubscriberModule();

    SubscriberModule(const SubscriberModule&)            = delete;
    SubscriberModule& operator=(const SubscriberModule&) = delete;

    [[nodiscard]] uint32_t capacity() const noexcept {
        return static_cast<uint32_t>(records_.size());
    }
    /// 查询某条记录，不存在返回 nullptr；诊断与测试用
    [[nodiscard]] const SubscriberRecord* find(uint64_t id) const noexcept;

    /// 关注会话：`seq` 是对方已经收到的位置，作为确认进度的起点；重复关注被拒
    [[nodiscard]] Code attach(uint64_t id, uint64_t seq) noexcept;
    /// 断开关注：本来就没关注时返回 `Code::Unknown`
    [[nodiscard]] Code detach(uint64_t id) noexcept;
    /// 丢弃已经断开的表项，让名额可以复用。这是表自己的记录管理，不是模型状态迁移
    /// - 只对已经 `detach` 过的记录生效；`return` 是否释放
    [[nodiscard]] bool forget(uint64_t id) noexcept;

    /// 发布一条增量：序号必须比上一条大；断开之后不再发布
    [[nodiscard]] Code publish(uint64_t id, uint64_t seq) noexcept;
    /// 确认进度：不能倒退，也不能超过已发布序号
    [[nodiscard]] Code ack(uint64_t id, uint64_t seq) noexcept;

    /// 重放请求：给出要补发的区间，或者要求全量同步
    [[nodiscard]] ReplayResult replay_request(uint64_t id, uint64_t afterSeq) const noexcept;

    /// 告知缓冲窗口里还留着的最早序号，调用方裁掉旧增量后更新
    [[nodiscard]] Code set_retained_from(uint64_t id, uint64_t seq) noexcept;

    /// 开始断线宽限
    [[nodiscard]] Code begin_grace(uint64_t id) noexcept;
    /// 宽限到点：只有全部连接都断开时才取消，而且只取消一次
    [[nodiscard]] Code expire_grace(uint64_t id, bool allDetached) noexcept;
    /// 重连：宽限作废，不算取消
    [[nodiscard]] Code reconnected(uint64_t id) noexcept;

private:
    [[nodiscard]] SubscriberRecord* locate(uint64_t id) noexcept;
    [[nodiscard]] SubscriberRecord* obtain(uint64_t id) noexcept;

    std::vector<SubscriberRecord> records_;
};

} // namespace agentxx::verify
