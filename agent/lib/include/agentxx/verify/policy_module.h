#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>
#include <optional>
#include <vector>

namespace agentxx::verify {

/// 权限模式的来源（与 Lean 的 `ModeSlot.source` 起点一致：0 = 内置，1 = 插件）
enum class ModeSource : uint8_t {
    Builtin = 0,
    Plugin = 1,
};

/// 权限模式表里的一项（字段与 Lean 模型 `AgentxxVerify.M2Policy.ModeSlot` 同名）
struct ModeSlot {
    uint32_t   id          = 0;
    bool       used        = false;
    ModeSource source      = ModeSource::Builtin;
    /// 这个模式下未命中规则时是否需要询问
    bool       requiresAsk = false;
};

/// 一次判定的结论（与 Lean `AgentxxVerify.M2Policy.Verdict` 对应）
enum class PolicyVerdict : uint8_t {
    Allow = 0,
    Deny,
    Ask,
};

/// 判定结果：判定码 + 结论
struct PolicyDecision {
    Code          code    = Code::Stale;
    PolicyVerdict verdict = PolicyVerdict::Deny;
};

/// 路径判定的结论（与 Lean `AgentxxVerify.M2Policy.PathVerdict` 对应）
enum class PathVerdict : uint8_t {
    Allow = 0,
    RequiresApproval,
    Deny,
};

/// M2 权限策略模块：权限模式登记与切换、判定代次、完全授权与路径判定规则。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/M2Policy.lean` 一一对应。规则表本体
/// 在调用方（`PermissionMiddlewareHandle` 的 `XXRouter`），模块只保存当前模式、
/// 模式表、代次与完全授权状态。
///
/// 主要保证（Lean 里机检）：
/// - 判定记录绑定当前策略代次（`decide_binds_generation`）；
/// - 模式登记/移除、模式切换、规则变更都推进代次（`register_mode_advances`、
///   `unregister_mode_advances`、`set_mode_advances`、`remember_rule_advances`），
///   代次推进后旧代次上的判定按过期处理（`*_stales_old_decision`）；
/// - 当前模式被移除之后判定返回 `Code::Stale` 并按拒绝处理
///   （`decide_stale_when_mode_removed`）；
/// - 完全授权保留：打开要引用一次已处理的询问（`set_full_auth_needs_source`），
///   引错编号被拒（`set_full_auth_other_refused`），随时可以关闭
///   （`disable_full_auth_advances`）；
/// - 路径判定顺序：被拒目录 → 根外 → 解析结果不一致要求批准 → 放行
///   （`check_path_*`）。
///
/// 只在拥有它的线程上访问（权限中间件所在线程），不加锁；转移不做 I/O、不抛异常。
class PolicyModule {
public:
    static constexpr uint32_t kBuiltinRulesMode  = 0;
    static constexpr uint32_t kDefaultModeCapacity = 16;
    static constexpr uint32_t kMaxModeCapacity     = 256;

    explicit PolicyModule(uint32_t modeCapacity = kDefaultModeCapacity) noexcept;
    ~PolicyModule();

    PolicyModule(const PolicyModule&)            = delete;
    PolicyModule& operator=(const PolicyModule&) = delete;

    [[nodiscard]] uint64_t policy_generation() const noexcept {
        return policyGen_;
    }
    [[nodiscard]] uint64_t mode_generation() const noexcept {
        return modeGen_;
    }
    [[nodiscard]] uint32_t current_mode() const noexcept {
        return currentMode_;
    }
    [[nodiscard]] bool full_auth() const noexcept {
        return fullAuth_;
    }
    /// 最近一次已处理的询问编号（没处理过返回 nullopt）
    [[nodiscard]] std::optional<uint64_t> resolved_ask() const noexcept {
        return hasResolved_ ? std::optional<uint64_t>{resolvedAsk_} : std::nullopt;
    }
    /// 最近一次判定绑定的策略代次（没判定过是 0）
    [[nodiscard]] uint64_t decision_generation() const noexcept {
        return decisionGen_;
    }
    /// 是否做过判定
    [[nodiscard]] bool has_decision() const noexcept {
        return hasDecision_;
    }
    /// 查询模式（未登记返回 nullptr）
    [[nodiscard]] const ModeSlot* find_mode(uint32_t id) const noexcept;

    /// 登记一个权限模式；同编号已登记返回 `Code::Duplicate`，模式表满返回 `Code::Full`
    [[nodiscard]] Code register_mode(uint32_t id, ModeSource source, bool requiresAsk) noexcept;
    /// 移除一个权限模式；没登记过返回 `Code::Unknown`
    [[nodiscard]] Code unregister_mode(uint32_t id) noexcept;
    /// 切换当前模式；没登记过返回 `Code::Unknown`
    [[nodiscard]] Code set_mode(uint32_t id) noexcept;

    /// 记下一次已经处理完的询问（完全授权的来源）
    [[nodiscard]] Code resolve_ask(uint64_t askId) noexcept;
    /// 打开完全授权：必须引用最近一次已处理的询问，否则返回 `Code::Stale`
    [[nodiscard]] Code set_full_auth(uint64_t askId) noexcept;
    /// 关闭完全授权（随时可以关）
    [[nodiscard]] Code disable_full_auth() noexcept;
    /// 规则变更（记住或忘掉一条规则）
    [[nodiscard]] Code remember_rule() noexcept;

    /// 判定一个目标：当前模式已被移除时返回 `Code::Stale` 并按拒绝处理
    [[nodiscard]] PolicyDecision decide(PolicyVerdict fact) noexcept;
    /// 判定代次是否还是当前代次（授权派发前校验）
    [[nodiscard]] Code check_decision(uint64_t generation) const noexcept;

    /// 路径判定：被拒目录优先，其次根外拒绝，再其次解析结果不一致要求批准，最后放行
    [[nodiscard]] static PathVerdict check_path(bool blocked, bool inRoot,
                                                bool resolvedSame) noexcept;

private:
    [[nodiscard]] ModeSlot* locate(uint32_t id) noexcept;

    std::vector<ModeSlot> modes_;
    uint64_t              policyGen_   = 0;
    uint64_t              modeGen_     = 0;
    uint32_t              currentMode_ = kBuiltinRulesMode;
    bool                  fullAuth_    = false;
    bool                  hasResolved_ = false;
    uint64_t              resolvedAsk_ = 0;
    uint64_t              decisionGen_ = 0;
    bool                  hasDecision_ = false;
};

} // namespace agentxx::verify
