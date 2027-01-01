#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>
#include <optional>
#include <vector>

namespace agentxx::verify {

/// 权限模式的来源，与 Lean 的 `ModeSlot.source` 取值一致：0 = 内置，1 = 插件
enum class ModeSource : uint8_t {
    Builtin = 0,
    Plugin  = 1,
};

/// 授权策略，与 Lean 的 `AgentxxVerify.Policy.PolicyAccess` 同名同义
/// - `Ask`：按规则表与权限模式判定
/// - `Allow`：除配置拒绝与工作区隔离之外一律允许，规则表不参与
/// - `Deny`：要询问的目标按拒绝处理，已有允许规则仍有效
enum class PolicyAccess : uint8_t {
    Ask   = 0,
    Allow = 1,
    Deny  = 2,
};

/// 权限模式表里的一项，字段与 Lean 模型 `AgentxxVerify.Policy.ModeSlot` 同名
struct ModeSlot {
    uint32_t   id          = 0;
    bool       used        = false;
    ModeSource source      = ModeSource::Builtin;
    /// 这个模式下未命中规则时是否需要询问
    bool       requiresAsk = false;
};

/// 一次判定的结论，与 Lean `AgentxxVerify.Policy.Verdict` 对应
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

/// 路径判定的结论，与 Lean `AgentxxVerify.Policy.PathVerdict` 对应
enum class PathVerdict : uint8_t {
    Allow = 0,
    RequiresApproval,
    Deny,
};

/// PolicyModule：权限模式登记与切换、判定代次、授权策略与路径判定规则。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/Policy.lean` 一一对应。规则表本体
/// 在调用方，即权限组的 `PermissionGroupState`；模块只保存当前模式、模式表、
/// 代次与授权策略。
///
/// 主要保证，Lean 里已证明：
/// - 判定记录绑定当前策略代次，见 `decide_binds_generation`；
/// - 模式登记与移除、模式切换、规则变更、授权策略设置都推进代次，见
///   `register_mode_advances`、`unregister_mode_advances`、`set_mode_advances`、
///   `remember_rule_advances`、`set_access_advances`；代次推进后旧代次上的判定
///   按过期处理，见 `*_stales_old_decision`；
/// - 当前模式被移除之后判定返回 `Code::Stale` 并按拒绝处理，
///   见 `decide_stale_when_mode_removed`；
/// - 授权策略决定判定结论：`allow` 直接允许（`decide_access_allow`）、
///   `ask` 按调用方给的事实（`decide_access_ask`）、`deny` 把询问改判为拒绝
///   （`decide_access_deny_ask`）；
/// - 路径判定顺序：被拒目录、授权策略、根外、解析结果不一致要求批准、放行，
///   见 `check_path_*`。
///
/// 只在拥有它的线程上访问，即权限中间件所在线程，不加锁；转移不做 I/O、不抛异常。
class PolicyModule {
public:
    static constexpr uint32_t kBuiltinRulesMode    = 0;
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
    [[nodiscard]] PolicyAccess access() const noexcept {
        return access_;
    }
    /// 最近一次判定绑定的策略代次，没判定过是 0
    [[nodiscard]] uint64_t decision_generation() const noexcept {
        return decisionGen_;
    }
    /// 是否做过判定
    [[nodiscard]] bool has_decision() const noexcept {
        return hasDecision_;
    }
    /// 查询模式，未登记返回 nullptr
    [[nodiscard]] const ModeSlot* find_mode(uint32_t id) const noexcept;

    /// 登记一个权限模式；同编号已登记返回 `Code::Duplicate`，模式表满返回 `Code::Full`
    [[nodiscard]] Code register_mode(uint32_t id, ModeSource source, bool requiresAsk) noexcept;
    /// 移除一个权限模式；没登记过返回 `Code::Unknown`
    [[nodiscard]] Code unregister_mode(uint32_t id) noexcept;
    /// 切换当前模式；没登记过返回 `Code::Unknown`
    [[nodiscard]] Code set_mode(uint32_t id) noexcept;

    /// 设置授权策略，每次调用都推进策略代次
    [[nodiscard]] Code set_access(PolicyAccess access) noexcept;
    /// 规则变更：记住或忘掉一条规则
    [[nodiscard]] Code remember_rule() noexcept;

    /// 判定一个目标：当前模式已被移除时返回 `Code::Stale` 并按拒绝处理
    [[nodiscard]] PolicyDecision decide(PolicyVerdict fact) noexcept;
    /// 判定代次是否还是当前代次，授权派发前校验
    [[nodiscard]] Code check_decision(uint64_t generation) const noexcept;

    /// 路径判定：被拒目录优先，其次按授权策略，再其次根外拒绝，再其次解析结果
    /// 不一致要求批准，最后放行
    [[nodiscard]] static PathVerdict check_path(PolicyAccess access, bool blocked, bool inRoot,
                                                bool resolvedSame) noexcept;

private:
    [[nodiscard]] ModeSlot* locate(uint32_t id) noexcept;

    std::vector<ModeSlot> modes_;
    uint64_t              policyGen_   = 0;
    uint64_t              modeGen_     = 0;
    uint32_t              currentMode_ = kBuiltinRulesMode;
    PolicyAccess          access_      = PolicyAccess::Ask;
    uint64_t              decisionGen_ = 0;
    bool                  hasDecision_ = false;
};

} // namespace agentxx::verify
