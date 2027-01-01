#include "agentxx/middlewares/permission_group.h"

#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/verify/runtime.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace middleware {

namespace {

/// 授权策略换算成受检模型里的同义枚举
verify::PolicyAccess toPolicyAccess(agentxx::base::AccessPolicy policy) noexcept {
    switch (policy) {
        case agentxx::base::AccessPolicy::Ask:
            return verify::PolicyAccess::Ask;
        case agentxx::base::AccessPolicy::Allow:
            return verify::PolicyAccess::Allow;
        case agentxx::base::AccessPolicy::Deny:
            return verify::PolicyAccess::Deny;
    }
    return verify::PolicyAccess::Ask;
}

/// 判断规范化路径 path 是否位于指定目录 dir 子树内 (或就是目录自身)
inline bool isUnderDir(std::string_view dir, std::string_view path) {
    if (dir.empty() || path.empty()) {
        return false;
    }
    while (dir.size() > 1 && dir.back() == '/') {
        dir.remove_suffix(1);
    }
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    if (path == dir) {
        return true; // 目录自身
    }
    if (dir == "/") {
        return path.starts_with('/');
    }
    return path.size() > dir.size() && path[dir.size()] == '/'
           && path.compare(0, dir.size(), dir) == 0;
}

} // namespace

PermissionGroupState::PermissionGroupState(std::weak_ptr<agentxx::agent::AgentContext> owner) :
    owner_(std::move(owner)) {}

PermissionGroupState::~PermissionGroupState() {
    if constexpr (verify::kRuntimeChecks) {
        if (registeredModeId_ != 0) {
            // 权限组销毁时撤销自己登记的模式（登记与撤销成对）
            verify::checkf(
                verify::CheckLevel::Low,
                "policy model unregister_mode",
                policy_.unregister_mode(registeredModeId_),
                "mode={}",
                registeredModeId_
            );
            registeredModeId_ = 0;
        }
    }
}

// ---------------------------------------------------------------------------
// 授权策略
// ---------------------------------------------------------------------------

void PermissionGroupState::setRootAccessPolicy(agentxx::base::AccessPolicy policy) {
    if (rootAccessPolicy_ == policy) {
        return;
    }
    rootAccessPolicy_ = policy;
    if constexpr (verify::kRuntimeChecks) {
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model set_access",
            policy_.set_access(toPolicyAccess(policy)),
            "access={}",
            agentxx::base::accessPolicyText(policy)
        );
    }
    verifyPolicyAccess("set_root_access_policy");
    publishAccessPolicy();
}

std::optional<agentxx::base::AccessPolicy>
    PermissionGroupState::sessionAccessPolicy(std::string_view sessionId) const {
    auto it = sessionPolicies_.find(sessionId);
    if (it == sessionPolicies_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void PermissionGroupState::setSessionAccessPolicy(
    std::string_view                            sessionId,
    std::optional<agentxx::base::AccessPolicy> policy
) {
    if (sessionId.empty()) {
        return;
    }
    if (!policy.has_value()) {
        sessionPolicies_.erase(std::string{sessionId});
        return;
    }
    sessionPolicies_.insert_or_assign(std::string{sessionId}, *policy);
}

agentxx::base::AccessPolicy
    PermissionGroupState::effectiveAccessPolicy(std::string_view sessionId) const {
    // 会话覆盖 → 创建者会话的覆盖 → … → 根默认; 最多走 kMaxCreatorDepth 层
    std::string_view cursor = sessionId;
    for (size_t depth = 0; depth < kMaxCreatorDepth && !cursor.empty(); ++depth) {
        auto own = sessionPolicies_.find(cursor);
        if (own != sessionPolicies_.end()) {
            return own->second;
        }
        auto creator = sessionCreators_.find(cursor);
        if (creator == sessionCreators_.end()) {
            break;
        }
        cursor = creator->second;
    }
    return rootAccessPolicy_;
}

std::optional<bool> accessPolicyAnswer(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    std::string_view                                     sessionId
) {
    if (!ctx || !ctx->permissionGroup) {
        return std::nullopt;
    }
    switch (ctx->permissionGroup->effectiveAccessPolicy(sessionId)) {
        case agentxx::base::AccessPolicy::Allow:
            return true;
        case agentxx::base::AccessPolicy::Deny:
            return false;
        case agentxx::base::AccessPolicy::Ask:
            return std::nullopt;
    }
    return std::nullopt;
}

asio::awaitable<std::optional<bool>> askInterruptChain(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    const feature::InterruptRequest&                     req
) {
    if (!ctx || !ctx->permissionGroup) {
        co_return std::nullopt;
    }
    // 处理链挂在根的注册表上: 根挂载的插件实现行能看到同一根下所有会话的询问
    auto owner = ctx->permissionGroup->ownerContext();
    if (!owner || !owner->features || owner->interruptPoint == nullptr) {
        co_return std::nullopt;
    }
    auto answer = co_await owner->interruptPoint->ask(
        req,
        feature::AskOptions{.sessionId = req.sessionId}
    );
    if (!answer.ok() || !answer.value.has_value()) {
        // 没有实现给出值 / 解码失败: 交给下一个环节 (界面询问)
        co_return std::nullopt;
    }
    const auto& decision = answer.value->decision;
    if (decision == "allow") {
        co_return true;
    }
    if (decision == "deny") {
        co_return false;
    }
    XX_LOGW(
        "interrupt chain: implementation `{}` returned unknown decision `{}`, continuing with the interface",
        answer.by,
        decision
    );
    co_return std::nullopt;
}

void PermissionGroupState::noteSessionCreator(
    std::string_view sessionId,
    std::string_view creatorSessionId
) {
    if (sessionId.empty() || creatorSessionId.empty() || sessionId == creatorSessionId) {
        return;
    }
    sessionCreators_.insert_or_assign(std::string{sessionId}, std::string{creatorSessionId});
}

void PermissionGroupState::forgetSession(std::string_view sessionId) {
    if (sessionId.empty()) {
        return;
    }
    sessionPolicies_.erase(std::string{sessionId});
    sessionCreators_.erase(std::string{sessionId});
    sessionIsolations_.erase(std::string{sessionId});
    decisionGenBySession_.erase(std::string{sessionId});
}

void PermissionGroupState::publishAccessPolicy() {
    auto ctx = owner_.lock();
    auto bus = ctx ? ctx->bus : nullptr;
    if (!bus) {
        return;
    }
    const auto policy = rootAccessPolicy_;
    // 状态变更广播: 会话运行时订阅本事件后向所有已连接客户端广播
    // WirePermissionState, 使多端界面的授权策略显示保持一致
    asio::co_spawn(
        bus->executor(),
        [bus, policy]() -> asio::awaitable<void> {
            co_await bus->publish<events::EventAccessPolicyChanged>(
                events::Topic::PermissionAccessPolicy,
                events::EventAccessPolicyChanged{.accessPolicy = policy}
            );
            co_return;
        },
        asio::detached
    );
}

void PermissionGroupState::verifyPolicyAccess(std::string_view when) const {
    if constexpr (verify::kRuntimeChecks) {
        const auto model = policy_.access();
        if (toPolicyAccess(rootAccessPolicy_) != model) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                std::string{when},
                fmt::format(
                    "access model={} product={}",
                    static_cast<int>(model),
                    static_cast<int>(toPolicyAccess(rootAccessPolicy_))
                )
            );
        }
    }
}

// ---------------------------------------------------------------------------
// 规则表
// ---------------------------------------------------------------------------

void PermissionGroupState::registerRule(
    std::string_view   normalizedPath,
    PermissionOperator op,
    size_t             index
) {
    filesystemPermission.add(
        std::string{normalizedPath},
        static_cast<int>(index),
        std::make_shared<PermissionOperator>(op)
    );
    if (normalizedPath.empty()) {
        return;
    }
    // 记录注册历史: 诊断与测试按注册顺序查看规则
    ruleHistory_.push_back(RuleRecord{.path = std::string{normalizedPath}, .op = op, .index = index});
    // 规则变更推进策略代次（旧代次上的判定按过期处理）
    if constexpr (verify::kRuntimeChecks) {
        const auto genBefore = policy_.policy_generation();
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model remember_rule",
            policy_.remember_rule(),
            "scope={}",
            index
        );
        if (policy_.policy_generation() <= genBefore) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                fmt::format("scope={} at remember_rule", index),
                fmt::format(
                    "policyGen did not advance: {} -> {}",
                    genBefore,
                    policy_.policy_generation()
                )
            );
        }
    }
}

void PermissionGroupState::addConfigDenyPath(std::string_view normalizedPath) {
    if (normalizedPath.empty()) {
        return;
    }
    // 记录进配置拒绝路径表 (保持不同于可被覆盖的规则)
    if (std::find(configDenyPaths_.begin(), configDenyPaths_.end(), normalizedPath)
        == configDenyPaths_.end()) {
        configDenyPaths_.emplace_back(normalizedPath);
    }
    configDenyPermission_.add(
        std::string{normalizedPath},
        static_cast<int>(kPermissionScopeWrite),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    configDenyPermission_.add(
        std::string{normalizedPath},
        static_cast<int>(kPermissionScopeRead),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    // 同时注册到常规规则表 (与规则表保持同一份)
    filesystemPermission.add(
        std::string{normalizedPath},
        static_cast<int>(kPermissionScopeWrite),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    filesystemPermission.add(
        std::string{normalizedPath},
        static_cast<int>(kPermissionScopeRead),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
}

bool PermissionGroupState::isConfigDenied(std::string_view path, size_t index) const {
    if (index >= 2 || path.empty()) {
        return false;
    }
    std::string re_path;
    auto        handle = const_cast<XXRouter<PermissionOperator, 2>&>(configDenyPermission_)
                      .get(std::string{path}, static_cast<int>(index), re_path, true);
    return handle != nullptr && *handle == PermissionOperator::DENY;
}

void PermissionGroupState::applyPermissionMode(agentxx::agent::PermissionMode mode) {
    const uint32_t modeId      = PermissionGroupState::policyModeId(mode);
    const bool     requiresAsk = (mode == agentxx::agent::PermissionMode::Ask
                              || mode == agentxx::agent::PermissionMode::AllAsk);
    selectPolicyMode(modeId, requiresAsk);
    switch (mode) {
        case agentxx::agent::PermissionMode::Pass:
            noRuleOperator = PermissionOperator::ALLOW;
            break;
        case agentxx::agent::PermissionMode::Deny:
            noRuleOperator = PermissionOperator::DENY;
            break;
        case agentxx::agent::PermissionMode::AllAsk:
        case agentxx::agent::PermissionMode::Ask:
        default:
            noRuleOperator = PermissionOperator::INTERRUPT;
            break;
    }
}

void PermissionGroupState::selectPolicyMode(uint32_t modeId, bool requiresAsk) {
    if constexpr (verify::kRuntimeChecks) {
        if (registeredModeId_ != 0 && registeredModeId_ != modeId) {
            // 换用另一个模式：先撤销上一个登记的模式（登记与撤销成对）
            const auto before = policy_.mode_generation();
            const auto code   = policy_.unregister_mode(registeredModeId_);
            verify::checkf(
                verify::CheckLevel::Low,
                "policy model unregister_mode",
                code,
                "mode={}",
                registeredModeId_
            );
            if (code == verify::Code::Ok && policy_.mode_generation() <= before) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "policy model record",
                    fmt::format("mode={} at unregister_mode", registeredModeId_),
                    fmt::format(
                        "modeGen did not advance: {} -> {}",
                        before,
                        policy_.mode_generation()
                    )
                );
            }
            registeredModeId_ = 0;
        }
        if (registeredModeId_ == 0 && policy_.find_mode(modeId) == nullptr) {
            const auto before = policy_.mode_generation();
            const auto code
                = policy_.register_mode(modeId, verify::ModeSource::Builtin, requiresAsk);
            verify::checkf(
                verify::CheckLevel::Low,
                "policy model register_mode",
                code,
                "mode={}",
                modeId
            );
            if (code == verify::Code::Ok) {
                registeredModeId_ = modeId;
                if (policy_.mode_generation() <= before) {
                    verify::reportMismatch(
                        verify::CheckLevel::Medium,
                        "policy model record",
                        fmt::format("mode={} at register_mode", modeId),
                        fmt::format(
                            "modeGen did not advance: {} -> {}",
                            before,
                            policy_.mode_generation()
                        )
                    );
                }
            }
        }
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model set_mode",
            policy_.set_mode(modeId),
            "mode={}",
            modeId
        );
        verifyPolicyMode(modeId, requiresAsk, "select");
    }
}

void PermissionGroupState::verifyPolicyMode(
    uint32_t modeId, bool requiresAsk, std::string_view when
) const {
    if constexpr (verify::kRuntimeChecks) {
        if (policy_.current_mode() != modeId) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                fmt::format("mode={} at {}", modeId, when),
                fmt::format("currentMode model={} product={}", policy_.current_mode(), modeId)
            );
        }
        const auto* slot = policy_.find_mode(modeId);
        if (slot == nullptr) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                fmt::format("mode={} at {}", modeId, when),
                "missing mode in model"
            );
            return;
        }
        if (slot->requiresAsk != requiresAsk || slot->source != verify::ModeSource::Builtin) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                fmt::format("mode={} at {}", modeId, when),
                fmt::format(
                    "requiresAsk model={} product={} source={}",
                    slot->requiresAsk,
                    requiresAsk,
                    slot->source == verify::ModeSource::Builtin ? "builtin" : "plugin"
                )
            );
        }
    }
}

PermissionDecision
    PermissionGroupState::explainTargetRaw(std::string_view path, size_t index, std::string_view sessionId)
        const {
    // TODO(符号链接跟随): 本判定基于词法规范化路径, 不解析符号链接 —— 允许范围
    // 内的链接 (如 <root>/link -> <root>/deny) 被读取/写入时会跟随链接进入被拒目录,
    // 逐路径过滤接口也看不到链接目标 (枚举出的只是链接自身路径)。彻底处理需对
    // 已存在路径取 std::filesystem::weakly_canonical 后再判定一次 (影响所有工具
    // 与查询接口, 需评估性能与 Windows 语义), 暂不处理。
    PermissionDecision out;
    out.target = std::string{path};
    if (path.empty()) {
        // 空目标无法判定: 不按"已批准"处理 (调用方按未获批准丢弃)
        out.decision = PathDecision::Ask;
        out.reason   = PermissionReason::Unresolved;
        return out;
    }
    // worktree 会话隔离边界 (优先于一切已注册规则):
    // - worktree 子树 (allowPath) 内读写照常处理 (不参与下面的主检出写拒绝):
    //   该子树是本会话自己的工作区, 而真实 worktree 位于主检出的
    //   `.agentxx/agent/worktrees/` 下 (见 agentxx::tools::worktree::worktreesRoot),
    //   即 allowPath 本身就在 denyWritePath 子树内 —— 必须先于 denyWritePath
    //   判定, 否则会话对自身工作区的写操作也会被命中, 表现为绑定 worktree 后
    //   无法写任何文件
    // - 主检出子树 (denyWritePath) 内其余位置的写操作直接拒绝 (读不受限),
    //   保证多会话并行开发互不干扰; 拒绝以 tool 结果形式反馈给模型
    const SessionFsIsolation* iso = sessionIsolation(sessionId);
    const bool insideWorktree = iso && !iso->allowPath.empty() && isUnderDir(iso->allowPath, path);
    if (index == kPermissionScopeWrite && !insideWorktree) {
        if (iso && !iso->denyWritePath.empty() && isUnderDir(iso->denyWritePath, path)) {
            XX_LOGD(
                "Permission: session '{}' isolated by worktree, deny write to main checkout: {}",
                sessionId,
                path
            );
            out.decision = PathDecision::Deny;
            out.reason   = PermissionReason::WorktreeIsolation;
            out.rule     = iso->denyWritePath;
            return out;
        }
    }

    // 配置文件显式拒绝的路径: 无论授权策略是什么, 始终保持拒绝且不询问
    if (isConfigDenied(path, index)) {
        XX_LOGD("Permission: path '{}' matches config deny rule, denied", path);
        out.decision = PathDecision::Deny;
        out.reason   = PermissionReason::ConfigDeny;
        return out;
    }

    // 会话的有效授权策略: allow 时除上面两种拒绝之外一律允许, 规则表不参与
    const auto access = effectiveAccessPolicy(sessionId);
    if (access == agentxx::base::AccessPolicy::Allow) {
        out.decision = PathDecision::Allow;
        out.reason   = PermissionReason::AccessAllow;
        return out;
    }

    std::string re_path;
    // 最长前缀匹配: 注册的文件夹规则 (如 /data/projects) 对其下任意子路径生效
    auto handle = const_cast<XXRouter<PermissionOperator, 2>&>(filesystemPermission)
                      .get(std::string{path}, static_cast<int>(index), re_path, true);
    if (nullptr != handle) {
        out.rule = re_path;
        switch (*handle) {
            case PermissionOperator::ALLOW:
                out.decision = PathDecision::Allow;
                out.reason   = PermissionReason::Rule;
                return out;
            case PermissionOperator::DENY:
                out.decision = PathDecision::Deny;
                out.reason   = PermissionReason::Rule;
                return out;
            case PermissionOperator::INTERRUPT:
                out.decision = PathDecision::Ask;
                out.reason   = PermissionReason::Rule;
                break;
        }
    } else {
        // 未命中任何规则: 按 noRuleOperator 处理 (CodeAgent 按 permission.mode 设置;
        // 默认 ALLOW 与历史行为一致, 无规则即放行)
        out.reason = PermissionReason::NoRuleDefault;
        switch (noRuleOperator) {
            case PermissionOperator::ALLOW:
                out.decision = PathDecision::Allow;
                return out;
            case PermissionOperator::DENY:
                out.decision = PathDecision::Deny;
                return out;
            case PermissionOperator::INTERRUPT:
                out.decision = PathDecision::Ask;
                break;
        }
    }
    // 需要询问: 授权策略为 deny 时改判拒绝 (规则表里明确允许的仍按允许)
    if (access == agentxx::base::AccessPolicy::Deny) {
        out.decision = PathDecision::Deny;
        out.reason   = PermissionReason::AccessDeny;
        return out;
    }
    out.decision = PathDecision::Ask;
    return out;
}

// ---------------------------------------------------------------------------
// worktree 会话隔离边界
// ---------------------------------------------------------------------------

void PermissionGroupState::setSessionIsolation(
    std::string_view   sessionId,
    SessionFsIsolation isolation
) {
    sessionIsolations_.insert_or_assign(std::string{sessionId}, std::move(isolation));
}

void PermissionGroupState::clearSessionIsolation(std::string_view sessionId) {
    sessionIsolations_.erase(std::string(sessionId));
}

const SessionFsIsolation* PermissionGroupState::sessionIsolation(std::string_view sessionId) const {
    auto it = sessionIsolations_.find(std::string(sessionId));
    return it == sessionIsolations_.end() ? nullptr : &it->second;
}

void PermissionGroupState::copySessionIsolation(
    std::string_view fromSessionId,
    std::string_view toSessionId
) {
    if (auto it = sessionIsolations_.find(std::string{fromSessionId});
        it != sessionIsolations_.end()) {
        sessionIsolations_.insert_or_assign(std::string{toSessionId}, it->second);
    }
}

// ---------------------------------------------------------------------------
// 判定代次
// ---------------------------------------------------------------------------

void PermissionGroupState::noteAllowedDecision(std::string_view sessionId, std::string_view subject) {
    if constexpr (verify::kRuntimeChecks) {
        const auto decision = policy_.decide(verify::PolicyVerdict::Allow);
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model decide",
            decision.code,
            "tool={}",
            subject
        );
        if (decision.code == verify::Code::Ok) {
            if (!policy_.has_decision()
                || policy_.decision_generation() != policy_.policy_generation()) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "policy model record",
                    std::string{subject},
                    fmt::format(
                        "decide: hasDecision={} decisionGen={} policyGen={}",
                        policy_.has_decision(),
                        policy_.decision_generation(),
                        policy_.policy_generation()
                    )
                );
            }
            // 记下这次判定绑定的代次 (授权派发前核对用)
            decisionGenBySession_.insert_or_assign(
                std::string{sessionId},
                policy_.decision_generation()
            );
        }
    }
}

verify::PathVerdict PermissionGroupState::checkPath(
    std::string_view sessionId,
    bool             blocked,
    bool             inRoot,
    bool             resolvedSame
) const {
    return policy_.check_path(
        toPolicyAccess(effectiveAccessPolicy(sessionId)),
        blocked,
        inRoot,
        resolvedSame
    );
}

void PermissionGroupState::verifyDecisionGeneration(
    std::string_view sessionId,
    std::string_view subject
) const {
    if constexpr (verify::kRuntimeChecks) {
        auto it = decisionGenBySession_.find(sessionId);
        if (it == decisionGenBySession_.end()) {
            return;
        }
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model check_decision",
            policy_.check_decision(it->second),
            "tool={} session={}",
            subject,
            sessionId
        );
    }
}

} // namespace middleware
} // namespace agentxx
