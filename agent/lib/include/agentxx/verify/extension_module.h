#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace agentxx::verify {

/// 扩展实例的状态，与 Lean 模型 `AgentxxVerify.Extension.InstState` 对应
enum class InstState : uint8_t {
    Loading = 0,
    Running,
    Stopped,
    Destroyed,
};

/// 一次挂载的状态，与 Lean 模型 `AgentxxVerify.Extension.MountState` 对应
enum class MountState : uint8_t {
    Idle = 0,
    Mounting,
    /// 已冻结：不再接受登记，可以取租约
    Active,
    Unmounting,
    Released,
    /// 清理超时：资源保持隔离，直到收到清理应答
    Quarantined,
};

/// 扩展表里一条记录，字段与 Lean 模型 `AgentxxVerify.Extension.State` 同名
struct ExtensionRecord {
    uint64_t   id = 0;
    /// 表项是否在用。这是表自己的记录字段，不属于模型状态
    bool       used           = false;
    InstState  inst           = InstState::Loading;
    MountState mnt            = MountState::Idle;
    /// 最近一次挂载的代次，每次挂载递增
    uint64_t   gen            = 0;
    /// 已登记的条目数，条目内容在调用方的注册表里
    uint32_t   regs           = 0;
    /// 进行中的租约数
    uint32_t   leases         = 0;
    /// 隔离之后是否已经收到清理应答
    bool       cleanupReceipt = false;
};

/// 一次分发计划，字段与 Lean 模型 `AgentxxVerify.Extension.Plan` 同名
struct DispatchPlan {
    bool                  opened = false;
    std::vector<uint32_t> listeners;
    size_t                cursor    = 0;
    /// 已取出但还没离开的监听者
    bool                  hasActive = false;
    uint32_t              active    = 0;
};

/// ExtensionModule：扩展实例的加载、挂载代次、注册冻结、卸载吊销、租约与清理。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/Extension.lean` 一一对应。模型是一个
/// 实例的记录状态机，这里是按实例编号索引的一张记录表，查找用线性扫描，不分配内存。
/// 依赖图检查与分发计划是同一文件里的两小组纯函数。
///
/// 主要保证，Lean 里已证明：
/// - 冻结即 `seal` 之后，或开始卸载之后，不能再登记，见 `register_refused_after_seal`、
///   `register_refused_after_unmount`；
/// - 只有冻结中的挂载能取租约；`unmount_begin` 之后旧代次取租约被拒，
///   见 `lease_needs_active`、`lease_refused_after_unmount`；
/// - 租约没归零不能释放，见 `cleanup_needs_zero_leases`；清理超时进隔离只生效一次，
///   见 `cleanup_timeout_once`；
/// - 还没收到清理应答、处于隔离中时拒绝新代次挂载，见 `quarantine_blocks_generation`；
///   收到应答后允许更大代次的新挂载，见 `receipt_allows_new_generation`；
/// - 每次挂载的代次都比上次大，见 `begin_mount_generation`；上一代没结束时不能再开，
///   见 `begin_mount_not_while_open`；
/// - 依赖检查接受的边集没有环，见 `checkDependencies_acyclic`；
/// - 分发计划里取出的监听者要先离开才能取下一位，见 `next_listener_once`；名单在建立
///   计划时固定，见 `plan_listeners_fixed`；计划关闭之后不再派发，
///   见 `closed_plan_no_dispatch`。
///
/// 只在拥有它的线程上访问，即插件管理所在线程，不加锁；转移不做 I/O、不抛异常。
class ExtensionModule {
public:
    static constexpr uint32_t kDefaultCapacity = 64;
    static constexpr uint32_t kMaxCapacity     = 4096;

    explicit ExtensionModule(uint32_t capacity = kDefaultCapacity) noexcept;
    ~ExtensionModule();

    ExtensionModule(const ExtensionModule&)            = delete;
    ExtensionModule& operator=(const ExtensionModule&) = delete;

    [[nodiscard]] uint32_t capacity() const noexcept {
        return static_cast<uint32_t>(records_.size());
    }
    /// 在用的记录条数，诊断与全表核对用
    [[nodiscard]] uint32_t used_count() const noexcept;
    /// 查询某条记录，不存在返回 nullptr；诊断与测试用
    [[nodiscard]] const ExtensionRecord* find(uint64_t id) const noexcept;

    /// 加载实例：新建一条记录并进入运行状态；重复加载被拒
    [[nodiscard]] Code load_instance(uint64_t id) noexcept;
    /// 停止实例：没有打开的挂载时才能停
    [[nodiscard]] Code stop_instance(uint64_t id) noexcept;
    /// 销毁实例：停止之后才能销毁
    [[nodiscard]] Code destroy_instance(uint64_t id) noexcept;
    /// 丢弃已经销毁的表项，让名额可以复用
    /// - 这是表自己的记录管理，不是模型状态迁移
    /// - 只对已经 `destroy_instance` 过的记录生效；`return` 是否释放
    [[nodiscard]] bool forget(uint64_t id) noexcept;

    /// 开始一代新挂载：实例在运行、代次比上次大、上一次挂载已结束或已清理
    [[nodiscard]] Code begin_mount(uint64_t id, uint64_t gen) noexcept;
    /// 登记一个条目：凭据代次要对，而且挂载还没冻结
    [[nodiscard]] Code register_item(uint64_t id, uint64_t tokGen) noexcept;
    /// 冻结登记：之后不再接受登记，挂载进入 `Active`
    [[nodiscard]] Code seal(uint64_t id, uint64_t tokGen) noexcept;
    /// 开始卸载：立刻吊销这一代
    [[nodiscard]] Code unmount_begin(uint64_t id, uint64_t tokGen) noexcept;

    /// 取一个租约：只有冻结中的挂载能取
    [[nodiscard]] Code acquire_lease(uint64_t id, uint64_t tokGen) noexcept;
    /// 归还一个租约
    [[nodiscard]] Code release_lease(uint64_t id) noexcept;

    /// 清理完成：租约归零才能释放；还有租约时返回 `Code::NotDrained`
    [[nodiscard]] Code cleanup_complete(uint64_t id) noexcept;
    /// 清理超时：进入隔离
    [[nodiscard]] Code cleanup_timeout(uint64_t id) noexcept;
    /// 隔离之后收到清理应答：进入已释放，允许开始新的一代
    [[nodiscard]] Code receive_receipt(uint64_t id) noexcept;

private:
    [[nodiscard]] ExtensionRecord* locate(uint64_t id) noexcept;

    std::vector<ExtensionRecord> records_;
};

/// 依赖检查：核对调用方给出的先后顺序。每条依赖写成 `(依赖方, 被依赖方)`，两端都要在
/// 顺序里，而且被依赖的一方排在前面；有一条不满足返回 `Code::Cycle`。
[[nodiscard]] Code check_dependencies(
    const std::vector<std::pair<uint32_t, uint32_t>>& edges,
    const std::vector<uint32_t>&                      order);

/// 建立分发计划，名单取快照；已有计划时返回 `Code::Duplicate`
[[nodiscard]] Code plan_dispatch(DispatchPlan& plan, std::vector<uint32_t> listeners);

/// 取下一位监听者：`out` 为空表示名单走完，此时返回 `Code::Ok` 且没有监听者。
/// 计划没打开或上一位还没离开时返回 `Code::WrongPhase`。
[[nodiscard]] Code next_listener(DispatchPlan& plan, std::optional<uint32_t>& out);

/// 离开监听者：只对当前已取出的那一位有效，其余返回 `Code::Unknown`
[[nodiscard]] Code leave_listener(DispatchPlan& plan, uint32_t listener);

/// 关闭计划：之后不再派发；重复关闭返回 `Code::Stale`
[[nodiscard]] Code close_plan(DispatchPlan& plan) noexcept;

} // namespace agentxx::verify
