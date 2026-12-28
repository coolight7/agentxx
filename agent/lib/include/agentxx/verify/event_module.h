#pragma once

#include "agentxx/verify/code.h"
#include "agentxx/verify/token.h"
#include <cstdint>
#include <optional>
#include <vector>

namespace agentxx::verify {

/// 事件的生命周期，与 Lean 模型 `AgentxxVerify.Event.EvState` 对应
enum class EventState : uint8_t {
    Open = 0,
    Ended,
    Removed,
};

/// 一次等待的状态，与 Lean 模型 `AgentxxVerify.Event.WaitState` 对应
enum class WaitState : uint8_t {
    None = 0,
    Pending,
    Fulfilled,
    Expired,
    Canceled,
};

/// 事件表里一条记录，字段与 Lean 模型 `AgentxxVerify.Event.State` 同名
struct EventRecord {
    uint64_t   key         = 0;
    bool       defined     = false;
    EventState ev          = EventState::Open;
    uint32_t   owner       = 0;
    /// 位掩码：第 i 位为 1 表示 i 号订阅者可以发布，owner 总是可以
    uint32_t publishMask = 0;
    WaitState wait        = WaitState::None;
    bool      timerArmed  = false;
};

/// EventModule：事件的生命周期、等待与定时器。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/Event.lean` 一一对应。模型是单个事件的
/// 记录状态机，这里是按事件键索引的一张记录表，每条记录的转移与模型相同；查找用线性
/// 扫描，不分配内存。
///
/// 主要保证，Lean 里已证明：
/// - 事件结束后再发布会重新打开事件，见 `publish_reopens_ended`；移除之后不能再发布，
///   见 `publish_refused_after_remove`；
/// - 只有 owner 能结束或移除事件，见 `only_owner_can_end`、`only_owner_can_remove`；
/// - 发起到不在发布名单里的订阅者被拒，见 `publish_refused_without_right`；
/// - 一个等待最多完成一次，见 `wait_fulfilled_once`、`wait_expired_once`、`wait_canceled_once`；
/// - 定时器取消之后触发无效，见 `timer_stale_after_cancel`；触发一次之后不再触发，
///   见 `timer_fire_once`。
///
/// 只在拥有它的线程上访问，即事件中心所在线程，不加锁；转移不做 I/O、不抛异常。
class EventModule {
public:
    /// 默认事件表容量
    static constexpr uint32_t kDefaultCapacity = 64;
    static constexpr uint32_t kMaxCapacity     = 4096;

    explicit EventModule(uint32_t capacity = kDefaultCapacity) noexcept;
    ~EventModule();

    EventModule(const EventModule&)            = delete;
    EventModule& operator=(const EventModule&) = delete;

    [[nodiscard]] uint32_t capacity() const noexcept {
        return static_cast<uint32_t>(records_.size());
    }
    /// 查询某条记录，不存在返回 nullptr；诊断与测试用
    [[nodiscard]] const EventRecord* find(uint64_t key) const noexcept;

    /// 登记事件；重复登记返回 `Code::Duplicate`，表满返回 `Code::Full`
    [[nodiscard]] Code define(uint64_t key, uint32_t owner, uint32_t publishMask) noexcept;

    /// 发布一个值：事件要已登记、没有被移除、发布者有权限；已结束的事件再发布会重新打开
    [[nodiscard]] Code publish(uint64_t key, uint32_t who) noexcept;

    /// 结束事件：只有 owner，事件要还在开着
    [[nodiscard]] Code end(uint64_t key, uint32_t who) noexcept;

    /// 移除事件：只有 owner；已移除的事件只生效一次
    [[nodiscard]] Code remove(uint64_t key, uint32_t who) noexcept;
    /// 丢弃已经移除的表项，让名额可以复用。这是表自己的记录管理，不是模型状态迁移
    /// - 只对已经 `remove` 过的记录生效；`return` 是否释放
    [[nodiscard]] bool forget(uint64_t key) noexcept;

    /// 登记等待：同一时刻只有一个等待，已有等待时被拒
    [[nodiscard]] Code watch(uint64_t key) noexcept;
    /// 等待完成，只能一次
    [[nodiscard]] Code fulfill(uint64_t key) noexcept;
    /// 等待过期，只能一次
    [[nodiscard]] Code expire(uint64_t key) noexcept;
    /// 取消等待，只能一次
    [[nodiscard]] Code cancel_wait(uint64_t key) noexcept;

    /// 装定时器
    [[nodiscard]] Code arm_timer(uint64_t key) noexcept;
    /// 定时器到点：取消或已触发过之后返回 `Code::Stale`
    [[nodiscard]] Code fire_timer(uint64_t key) noexcept;
    /// 取消定时器
    [[nodiscard]] Code cancel_timer(uint64_t key) noexcept;

private:
    [[nodiscard]] EventRecord* locate(uint64_t key) noexcept;

    std::vector<EventRecord> records_;
};

} // namespace agentxx::verify
