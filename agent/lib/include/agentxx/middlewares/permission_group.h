#pragma once

#include "agentxx/base/access_policy.h"
#include "agentxx/agent/config.h"
#include "agentxx/middlewares/permission_types.h"
#include "agentxx/verify/policy_module.h"
#include "asio/awaitable.hpp"
#include "utilxx/router.h"
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {
class AgentContext;
}
namespace events {
class EventBus;
}
namespace feature {
struct InterruptRequest;
}
} // namespace agentxx

namespace agentxx {
namespace middleware {

/// 一个根 agent 的权限状态, 同一根下的会话与派生 agent 共用一份
///
/// - 规则表 (白名单、黑名单、记住的选择)、权限模式、根默认授权策略、会话隔离边界
///   与判定代次都在这里; 派生 agent 直接引用创建者的组, 不再在创建时复制一份,
///   因此主会话的改动立即对派生会话生效
/// - 授权策略按会话解析: 会话有自己的覆盖就用它, 没有就沿创建者会话往上找,
///   一路都没有覆盖就用根默认
/// - 一个根一份, 独立权限控制就是另起一个根 agent (自带一份组状态)
/// - 只在所属 AgentContext 的 io 线程上访问, 不加锁
class PermissionGroupState {
public:
    /// 授权策略沿创建者会话继承时的最大层数, 防止误配成环
    static constexpr size_t kMaxCreatorDepth = 64;

    /// 一次注册过的文件系统规则 (按注册顺序保留; 判定与转发用)
    struct RuleRecord {
        std::string        path; ///< 已规范化路径
        PermissionOperator op   = PermissionOperator::ALLOW;
        size_t             index = 0;
    };

    explicit PermissionGroupState(std::weak_ptr<agentxx::agent::AgentContext> owner);
    ~PermissionGroupState();

    PermissionGroupState(const PermissionGroupState&)            = delete;
    PermissionGroupState& operator=(const PermissionGroupState&) = delete;

    /// 本组归属的根 agent 上下文 (根销毁后取不到)
    std::shared_ptr<agentxx::agent::AgentContext> ownerContext() const {
        return owner_.lock();
    }

    // ---------------- 授权策略 ----------------

    /// 根默认授权策略 (界面、命令与 FFI 显示的也是它)
    agentxx::base::AccessPolicy rootAccessPolicy() const noexcept {
        return rootAccessPolicy_;
    }

    /// 设置根默认授权策略
    /// - 同一根下没有会话覆盖的会话与派生 agent 立即跟着变
    /// - 值变化时推进策略代次, 并向根总线发布状态变化事件 (界面据此更新)
    void setRootAccessPolicy(agentxx::base::AccessPolicy policy);

    /// 会话自己的授权策略覆盖; 没有覆盖时返回 nullopt (即继承创建者)
    std::optional<agentxx::base::AccessPolicy> sessionAccessPolicy(std::string_view sessionId) const;

    /// 设置或清掉会话的授权策略覆盖 (nullopt = 清掉, 回到继承创建者)
    void setSessionAccessPolicy(
        std::string_view                            sessionId,
        std::optional<agentxx::base::AccessPolicy> policy
    );

    /// 会话的有效授权策略: 自己的覆盖 → 创建者会话的覆盖 → … → 根默认
    agentxx::base::AccessPolicy effectiveAccessPolicy(std::string_view sessionId) const;

    /// 登记会话由哪个会话创建 (派生会话创建时记; 根会话没有条目)
    void noteSessionCreator(std::string_view sessionId, std::string_view creatorSessionId);

    /// 会话移除: 清掉它的策略覆盖与创建者关系
    void forgetSession(std::string_view sessionId);

    // ---------------- 规则表 ----------------

    /// 未命中任何已注册规则时 (router 返回 nullptr) 的默认处理操作
    /// - 默认 ALLOW: 与历史行为一致 (无规则即放行)
    /// - CodeAgent 按配置的 permission.mode 设置:
    ///   ask/all_ask → INTERRUPT (询问), pass → ALLOW, deny → DENY
    PermissionOperator noRuleOperator = PermissionOperator::ALLOW;

    /// 延续最长路径匹配、支持 * 通配符的文件系统规则表
    XXRouter<PermissionOperator, 2> filesystemPermission{};

    /// 注册一条规则 (路径已规范化; 后注册的同路径规则覆盖先注册的)
    void registerRule(std::string_view normalizedPath, PermissionOperator op, size_t index);

    /// 添加配置文件显式拒绝的路径 (路径已规范化)
    /// - 同时记进配置拒绝路径表与常规规则表; 无论授权策略是什么都保持拒绝
    void addConfigDenyPath(std::string_view normalizedPath);

    /// 查询指定路径是否命中配置文件显式拒绝的规则 (最长前缀匹配, 支持 * 通配符)
    bool isConfigDenied(std::string_view path, size_t index) const;

    /// 按配置的权限模式设置「未命中规则时的默认动作」, 并把模式记进策略模块
    /// - 模式第一次用到时登记 (内置来源; ask / all_ask 的 requiresAsk 为真), 再切为当前模式
    /// - ask / all_ask 未命中规则时询问, pass 放行, deny 拒绝
    void applyPermissionMode(agentxx::agent::PermissionMode mode);

    /// 判定单个目标 (路径已规范化; 不发起询问、不改状态)
    /// - 依次: 工作区隔离写拒绝 → 配置拒绝路径 → 会话有效策略为 allow → 规则表命中
    ///   (ALLOW/DENY/INTERRUPT) → noRuleOperator → 需要询问且策略为 deny 时改判拒绝
    PermissionDecision
        explainTargetRaw(std::string_view path, size_t index, std::string_view sessionId) const;

    /// 注册过的规则 (按注册顺序; 测试与诊断用)
    const std::vector<RuleRecord>& ruleHistory() const noexcept {
        return ruleHistory_;
    }

    // ---------------- worktree 会话隔离边界 ----------------

    /// 设置/更新指定会话的隔离边界 (两个路径须已规范化)
    void setSessionIsolation(std::string_view sessionId, SessionFsIsolation isolation);

    /// 清除指定会话的隔离边界 (解绑/删除 worktree 时)
    void clearSessionIsolation(std::string_view sessionId);

    /// 查询会话隔离边界 (未设置返回 nullptr)
    const SessionFsIsolation* sessionIsolation(std::string_view sessionId) const;

    /// 把一个会话的隔离边界抄给另一个会话 (派生会话时用; 来源没有边界时不做事)
    void copySessionIsolation(std::string_view fromSessionId, std::string_view toSessionId);

    // ---------------- 判定代次 ----------------

    /// 判定通过后把结论记进策略模块 (绑定当前策略代次)
    /// - `subject` 是日志里的主题 (工具名)
    void noteAllowedDecision(std::string_view sessionId, std::string_view subject);

    /// 授权派发前核对判定代次: 判定之后策略没有变过
    /// - 没经过判定的会话不核对
    void verifyDecisionGeneration(std::string_view sessionId, std::string_view subject) const;

    /// 受检模型的路径判定 (核对用): 按会话有效授权策略、是否被拒、是否在根内
    /// 与解析结果是否一致给出结论
    verify::PathVerdict
        checkPath(std::string_view sessionId, bool blocked, bool inRoot, bool resolvedSame) const;

    /// 权限策略模块 (模式表、策略代次、授权策略)
    const verify::PolicyModule& policy() const noexcept {
        return policy_;
    }

    /// 配置的权限模式在策略模块里的模式编号 (内置模式 0 留给模块的初始状态)
    static constexpr uint32_t policyModeId(agentxx::agent::PermissionMode mode) noexcept {
        return 1 + static_cast<uint32_t>(mode);
    }

private:
    /// 选用策略模块里的某个模式: 没登记就登记 (内置来源), 再切成当前模式
    /// - 本组只登记自己用到的那个模式; 换用别的模式时先撤销上一个 (登记与撤销成对)
    void selectPolicyMode(uint32_t modeId, bool requiresAsk);

    /// 受检策略模块与权限模式核对 (中等): 当前模式与模式记录的字段要跟产品一致
    void verifyPolicyMode(uint32_t modeId, bool requiresAsk, std::string_view when) const;

    /// 受检策略模块与授权策略核对 (中等): 模型里的授权策略要跟根默认一致
    void verifyPolicyAccess(std::string_view when) const;

    /// 向根总线发布授权策略变化 (没有总线时跳过)
    void publishAccessPolicy();

    std::weak_ptr<agentxx::agent::AgentContext> owner_;

    /// 经 [registerRule] 注册的全部规则 (含"记住本次选择")
    std::vector<RuleRecord> ruleHistory_;

    /// 经 [addConfigDenyPath] 添加的配置拒绝路径 (已规范化)
    std::vector<std::string> configDenyPaths_;

    /// 配置文件显式拒绝的路径路由 (优先判定, 无论授权策略是什么都保持拒绝)
    XXRouter<PermissionOperator, 2> configDenyPermission_{};

    /// 权限策略模块: 模式表、判定代次与授权策略 (仅 io 线程访问)
    verify::PolicyModule policy_{};

    /// 本组在策略模块里登记的模式编号 (0 = 还没登记过)
    uint32_t registeredModeId_ = 0;

    /// 根默认授权策略
    agentxx::base::AccessPolicy rootAccessPolicy_ = agentxx::base::AccessPolicy::Ask;

    /// <会话, 授权策略覆盖> (没有条目 = 继承创建者)
    std::map<std::string, agentxx::base::AccessPolicy, std::less<>> sessionPolicies_;

    /// <会话, 创建者会话>
    std::map<std::string, std::string, std::less<>> sessionCreators_;

    /// <会话, 最近一次判定绑定的策略代次> (授权派发前核对用)
    std::map<std::string, uint64_t, std::less<>> decisionGenBySession_;

    /// <sessionId, 隔离边界> (仅 io 线程读写)
    std::map<std::string, SessionFsIsolation, std::less<>> sessionIsolations_;
};

/// 按会话的有效授权策略直接回答一次询问 (不发总线请求, 也不写规则表)
/// - `Allow` → true: 权限询问按允许, 中断询问按已处理 (空结果) 处理
/// - `Deny` → false: 权限询问按拒绝, 中断询问按取消处理
/// - `Ask` → nullopt: 交给处理链与界面
/// - 上下文或权限组为空 → nullopt
std::optional<bool> accessPolicyAnswer(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    std::string_view                                     sessionId
);

/// 把一次询问交给功能埋点处理链 (`agentxx.agent.interrupt`) 求值
/// - 在根的注册表上求值: 根上挂载的插件实现行能看到同一根下派生会话的询问
///   (请求里带会话 id); 根已销毁或没声明这个点时返回 nullopt
/// - 只在会话有效授权策略为 ask 时由调用方调用
/// - 回答 `allow` / `deny` 时返回 true / false
/// - 没有实现给出可用决定 (没有实现 / 解码失败 / 未知取值) 时返回 nullopt
asio::awaitable<std::optional<bool>> askInterruptChain(
    const std::shared_ptr<agentxx::agent::AgentContext>& ctx,
    const feature::InterruptRequest&                     req
);

} // namespace middleware
} // namespace agentxx
