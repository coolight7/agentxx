#pragma once

#include "agentxx/verify/token.h"
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace agentxx::verify {

/// 一次工具调用的阶段（与 Lean 模型 `AgentxxVerify.M2.Phase` 一一对应）。
enum class CallPhase : uint8_t {
    /// 位置空闲
    Free = 0,
    /// 已声明，等待参数修正之后的权限判定
    Declared,
    /// 判定拒绝（终态）
    Denied,
    /// 已发起询问，等待用户应答
    AskPending,
    /// 询问被拒 / 取消 / 不可用（终态）
    AskRejected,
    /// 判定允许，授权尚未签发
    Granted,
    /// 授权已签发，等待派发
    GrantIssued,
    /// 执行体已启动
    Dispatched,
    /// 结果已知，等待发布
    Settled,
    /// 结果已发布（终态）
    Published,
    /// 取消发生在派发之前（终态）
    CanceledBefore,
    /// 取消发生在派发之后（终态）
    CanceledAfter,
};

/// 终态：不再接受任何带凭据的转移。
[[nodiscard]] bool isTerminalPhase(CallPhase phase) noexcept;

/// 判定码（与 Lean 模型 `AgentxxVerify.Code` 同名同义）。
enum class Code : uint8_t {
    Ok = 0,
    /// 位置表已满，声明被拒
    Full,
    /// 位置空闲 / 代次不符 / 下标越界
    StaleToken,
    /// 当前阶段不接受该转移
    WrongPhase,
    /// 轮次代次不符（取消之后拿旧凭据来用）
    WrongEpoch,
    /// 步骤号不符
    StepMismatch,
    /// 还有未到终态的调用（见 `ToolModule::step_end` 的缺失列表）
    MissingCalls,
};

/// 判定码的短名（日志与测试用）
[[nodiscard]] std::string_view codeName(Code code) noexcept;

/// 权限判定的三种结果
enum class ToolDecision : uint8_t {
    Allow = 0,
    Deny,
    Ask,
};

/// 询问的结果
enum class AskOutcome : uint8_t {
    AllowedOnce = 0,
    Rejected,
    Canceled,
    Unavailable,
};

/// 取消时对一次调用的处理方式
enum class CancelRoute : uint8_t {
    /// 未派发：直接写取消占位
    AbortedBeforeDispatch = 0,
    /// 已派发未结算：写取消信封
    Aborted,
    /// 结果已结算：保留结果
    Keep,
};

/// 取消时返回的一条待处理调用（调用方用自己的 `tag` 记录对应到 `tool_call_id`）
struct CanceledCall {
    uint32_t    tag        = 0;
    uint32_t    slot       = 0;
    uint32_t    generation = 0;
    CancelRoute route      = CancelRoute::AbortedBeforeDispatch;
};

/// `step_end` 返回的一条未到终态的调用
struct MissingCall {
    uint32_t tag        = 0;
    uint32_t slot       = 0;
    uint32_t generation = 0;
};

/// M2 工具调用模块：一次工具调用的生命周期、一次性授权、取消围栏与位置代次。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/M2Tool.lean` 一一对应（函数名与判定码
/// 同名；证明见该文件）。模型说明：
/// - 状态只有轮次代次 `epoch` 与有界位置表（每格定长：代次、轮次、步骤、调用方标记、
///   阶段）。消息正文、工具参数、文件内容都不进状态；
/// - 转移不做 I/O、不抛异常、不分配内存（位置表在构造时按容量分配）；
/// - 调用身份由 [declare] 签发（位置下标 + 代次）；凭据类型（[CallToken] /
///   [AskToken] / [ToolGrant] / [DispatchToken] / [SettleToken]）由编译器区分用途；
/// - 只在拥有它的线程上访问（工具调用批次在 agent 的 io 线程上运行），不加锁。
///
/// 主要保证（Lean 里机检）：
/// - 位置复用时新代次严格更大，旧凭据被拒（`declare_generation_grows`）；
/// - 一次授权只能派发一次（`dispatch_once`），结算与发布各一次（`settle_once` /
///   `publish_once`）；
/// - 取消之后进行中调用转终态，旧凭据的决定 / 询问 / 签发 / 派发 / 结算一律被拒
///   （`cancel_fence`）；只有取消前已结算的调用还能发布结果；
/// - 位置满时声明被拒（`declare_full`）。
class ToolModule {
public:
    /// 默认位置容量
    static constexpr uint32_t kDefaultCapacity = 32;
    /// 位置容量上限
    static constexpr uint32_t kMaxCapacity = 256;

    /// `capacity` 夹到 [1, kMaxCapacity]
    explicit ToolModule(uint32_t capacity = kDefaultCapacity) noexcept;
    ~ToolModule();

    ToolModule(const ToolModule&)            = delete;
    ToolModule& operator=(const ToolModule&) = delete;

    /// 当前轮次代次（初始为 1，每次 [cancel] 加一）
    [[nodiscard]] uint32_t epoch() const noexcept {
        return epoch_;
    }
    /// 位置容量
    [[nodiscard]] uint32_t capacity() const noexcept {
        return static_cast<uint32_t>(slots_.size());
    }
    /// 位置当前阶段（诊断与测试用；判定只走下面这些转移函数）
    [[nodiscard]] CallPhase phase_of(uint32_t slot) const noexcept;

    /// 声明一次工具调用：占用一个空闲位置，代次加一，签发 [CallToken]。
    /// - `step` 步骤号；`tag` 调用方自己的标记（原样随取消/缺失列表返回）
    /// - 位置满时返回 `Code::Full`，不改状态
    [[nodiscard]] Code declare(uint32_t step, uint32_t tag, std::optional<CallToken>* out = nullptr) noexcept;

    /// 权限判定（参数修正之后调用）。`decision == Ask` 时把询问凭据写进 [askOut]。
    [[nodiscard]] Code decide(
        const CallToken&         tok,
        ToolDecision             decision,
        uint32_t                 step,
        std::optional<AskToken>* askOut = nullptr
    ) noexcept;

    /// 询问应答（一次）：`AllowedOnce` 签发一次性授权 [ToolGrant]。
    [[nodiscard]] Code resolve_ask(
        const AskToken&           tok,
        AskOutcome                outcome,
        std::optional<ToolGrant>* grantOut = nullptr
    ) noexcept;

    /// 允许路径签发一次性授权
    [[nodiscard]] Code grant(const CallToken& tok, std::optional<ToolGrant>* out = nullptr) noexcept;

    /// 派发：只有已签发且未用过的授权能派发一次，签发 [DispatchToken]
    [[nodiscard]] Code
        dispatch(const ToolGrant& grant, std::optional<DispatchToken>* out = nullptr) noexcept;

    /// 结算：对已派发的调用记一次结果，签发 [SettleToken]
    [[nodiscard]] Code
        settle(const DispatchToken& tok, std::optional<SettleToken>* out = nullptr) noexcept;

    /// 发布：结果只能发布一次（发布后该调用结束，位置等 `step_end` 回收）
    [[nodiscard]] Code publish(const SettleToken& tok) noexcept;

    /// 取消当前轮次：代次加一，进行中调用转终态。
    /// - 需要写占位结果的调用写进 `out`（最多 `outCap` 条）；返回实际条数
    /// - 未派发的调用 route = AbortedBeforeDispatch，已派发未结算 = Aborted，
    ///   已结算 = Keep（保留结果，仍可 [publish]）
    /// - `outTruncated` 非空时写入是否还有没放下的条目（容量给够就不会截断）
    uint32_t cancel(CanceledCall* out, uint32_t outCap, bool* outTruncated = nullptr) noexcept;

    /// 步骤结束：该步的调用全部到终态才通过；通过后回收该步的位置。
    /// - 通过返回 `Code::Ok`；此时 `*missingCount` 为 0
    /// - 还有未到终态的调用时返回 `Code::MissingCalls`，把它们写进 `missing`
    ///   （最多 `missingCap` 条，`*missingCount` 给出总条数）；调用方补齐后重试
    [[nodiscard]] Code step_end(
        uint32_t    step,
        MissingCall* missing,
        uint32_t    missingCap,
        uint32_t*   missingCount
    ) noexcept;

private:
    struct Slot {
        uint32_t  generation = 0;
        uint32_t  epoch      = 0;
        uint32_t  step       = 0;
        uint32_t  tag        = 0;
        CallPhase phase      = CallPhase::Free;
    };

    /// 按凭据找位置；失败时返回判定码（`Ok` 表示找到了）
    [[nodiscard]] Code find(const CallToken& tok, uint32_t* slotOut) const noexcept;
    [[nodiscard]] Code find(uint32_t slot, uint32_t generation, uint32_t* slotOut) const noexcept;

    std::vector<Slot> slots_;
    uint32_t          epoch_ = 1;
};

} // namespace agentxx::verify
