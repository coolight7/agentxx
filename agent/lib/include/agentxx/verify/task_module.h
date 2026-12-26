#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>
#include <vector>

namespace agentxx::verify {

/// 任务的状态（与 Lean 模型 `AgentxxVerify.M3.TaskState` 对应）
enum class TaskState : uint8_t {
    Submitted = 0,
    Queued,
    Running,
    Finished,
    Canceled,
    Failed,
};

/// 是否终态（与 Lean `TaskState.isTerminal` 一致）
[[nodiscard]] bool isTerminalTaskState(TaskState st) noexcept;

/// 结果投递状态（与 Lean `AgentxxVerify.M3.Delivery` 对应）
enum class TaskDelivery : uint8_t {
    None = 0,
    Delivered,
};

/// 结果投递去向（与 Lean `AgentxxVerify.M3.Route` 对应）
enum class TaskRoute : uint8_t {
    /// 有等待者：只交给等待方
    ToWaiter = 0,
    /// 没人等：写回创建者会话
    ToSession,
    /// 结果已被取走：只发事件
    EventOnly,
};

/// 任务表里一条记录（字段与 Lean 模型 `AgentxxVerify.M3.State` 同名）
struct TaskRecord {
    uint64_t     id        = 0;
    /// 表项是否在用（表自己的簿记字段，不属于模型状态）
    bool         used      = false;
    TaskState    st        = TaskState::Submitted;
    bool         hasWaiter = false;
    TaskDelivery delivery  = TaskDelivery::None;
    bool         claimed   = false;
    bool         pruned    = false;
};

/// M3 任务模块：异步任务的状态迁移、结果投递与回收。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/M3Task.lean` 一一对应；模型是**单个
/// 任务**的状态机，这里是按任务编号索引的一张记录表（线性扫描，不分配内存）。
///
/// 主要保证（Lean 里机检）：
/// - 终态一次：完成/失败之后不能改结果，也不能取消（`finish_once`、`failed_terminal`）；
///   取消之后不能完成（`cancel_once`）——取消与完成谁先生效就作数；
/// - 结果只投递一次（`deliver_once`），没到终态不投递（`deliver_only_terminal`）；
/// - 投递去向：有等待者时交给等待方（`deliver_route_waiter`），写会话的场合一定
///   没有等待者、结果也没被取走（`deliver_route_session`）；
/// - 只回收终态任务（`prune_only_terminal`），回收只成功一次（`prune_once`）；
/// - 结果只能被取走一次（`claim_once`）。
///
/// 调用方负责加锁（后台任务表的锁仍然有效）：模块只管状态迁移与判定，不加锁、不做
/// I/O、不抛异常、不分配内存。
class TaskModule {
public:
    static constexpr uint32_t kDefaultCapacity = 64;
    static constexpr uint32_t kMaxCapacity     = 4096;

    explicit TaskModule(uint32_t capacity = kDefaultCapacity) noexcept;
    ~TaskModule();

    TaskModule(const TaskModule&)            = delete;
    TaskModule& operator=(const TaskModule&) = delete;

    [[nodiscard]] uint32_t capacity() const noexcept {
        return static_cast<uint32_t>(records_.size());
    }
    /// 查询任务记录（不存在返回 nullptr；诊断与测试用）
    [[nodiscard]] const TaskRecord* find(uint64_t id) const noexcept;

    /// 提交一个新任务（记录处于 `Submitted`）；编号重复或表满被拒
    [[nodiscard]] Code submit(uint64_t id) noexcept;
    /// 进入队列（只有刚提交的任务可以）
    [[nodiscard]] Code admit(uint64_t id) noexcept;
    /// 开始执行（只有排队中的任务可以）
    [[nodiscard]] Code start(uint64_t id) noexcept;
    /// 结束：执行中或排队中的任务可以（排队中是排队超时按失败收尾）；`ok` 决定完成还是失败
    [[nodiscard]] Code finish(uint64_t id, bool ok) noexcept;
    /// 取消：终态之后不能取消
    [[nodiscard]] Code cancel(uint64_t id) noexcept;
    /// 登记等待者
    [[nodiscard]] Code register_waiter(uint64_t id) noexcept;
    /// 投递结果：终态且没投递过才成功一次
    [[nodiscard]] Code deliver(uint64_t id) noexcept;
    /// 取走结果：完成的任务且只能一次
    [[nodiscard]] Code claim_result(uint64_t id) noexcept;
    /// 回收：只回收终态任务，只成功一次
    [[nodiscard]] Code prune(uint64_t id) noexcept;
    /// 丢弃已经回收的表项，让名额可以复用（表自己的记录管理，不是模型状态迁移）
    /// - 只对已经 `prune` 过的记录生效；`return` 是否释放
    [[nodiscard]] bool forget(uint64_t id) noexcept;
    /// 结果投递去向（纯查询）；任务不存在时返回 `TaskRoute::EventOnly`
    [[nodiscard]] TaskRoute deliver_route(uint64_t id) const noexcept;

private:
    [[nodiscard]] TaskRecord* locate(uint64_t id) noexcept;

    std::vector<TaskRecord> records_;
};

} // namespace agentxx::verify
