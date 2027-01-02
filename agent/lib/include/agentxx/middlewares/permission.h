#pragma once

#include "agentxx/base/access_policy.h"
#include "agentxx/agent/config.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission_group.h"
#include "agentxx/middlewares/permission_types.h"
#include "asio/io_context.hpp"
#include "utilxx/router.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace middleware {

class PermissionMiddlewareState : public BaseMiddlewareState {
public:

    PermissionMiddlewareState() {}
};

/// 权限中间件: 权限判定的对外入口与询问
///
/// - 规则表、权限模式、授权策略与会话隔离边界都在 [PermissionGroupState] 里:
///   同一根 agent 下的会话与派生 agent 共用一份, 所以主会话的改动立即对派生
///   会话生效; 本中间件只向总线注册会话隔离订阅
/// - 判定顺序见 [PermissionGroupState::explainTargetRaw]; 需要询问的场合经会话
///   总线问界面, 应答可以"记住本次选择"
/// - 工具访问路径前自己来查: 只读判定用 [decidePaths], 会弹卡片询问的用
///   [askPathPermissions]
class PermissionMiddlewareHandle : public BaseMiddlewareHandle<PermissionMiddlewareState> {
protected:
public:

    inline static constexpr size_t FilesystemPermissionREAD  = kPermissionScopeRead;
    inline static constexpr size_t FilesystemPermissionWRITE = kPermissionScopeWrite;

    PermissionMiddlewareHandle(std::weak_ptr<agentxx::agent::AgentContext> in_agentContext);

    /// 当前使用的权限组 (同一根 agent 下共享一份)
    PermissionGroupState& group() const noexcept {
        return *group_;
    }

    /// 权限分类文本: 未指定 category 时按作用域生成
    static std::string_view defaultCategory(size_t scope);

    /// 判定单个路径目标 (纯只读判定: 不发起询问、不产生中断、不修改任何状态)
    /// - 依次: 工作区隔离写拒绝 → 配置拒绝路径 → 会话有效授权策略 → 规则表命中
    ///   (ALLOW/DENY/INTERRUPT) → [noRuleOperator] 决定; 需要询问的场合返回
    ///   [PathDecision::Ask] 而不询问
    /// - `path` 须为已规范化的绝对路径 (见 [normalizePermissionPath])
    PathDecision
        decideTarget(std::string_view path, size_t scope, std::string_view sessionId) const;

    /// 同上, 但返回带理由的完整判定结果 (日志/卡片/诊断共用同一套规则)
    PermissionDecision
        explainTarget(std::string_view path, size_t scope, std::string_view sessionId) const;

    // ---------------- 批量路径判定 ----------------

    /// 批量判定路径 (相对路径按会话生效工作目录规范化; 空路径或规范化失败按
    /// [PathDecision::Ask] 返回: 无法判定时不按"已批准"处理)
    /// - 供插件路径查询接口 (agentxx.agent.permission 的 check_paths) 使用:
    ///   支持模式/前缀参数的插件工具在枚举出实际路径后逐项过滤
    std::vector<PathDecision>
        decidePaths(const std::vector<std::string>& paths, size_t scope, std::string_view sessionId)
            const;

    /// 批量判定并询问路径权限 (供插件接口 ask_paths 使用)
    /// - 逐条按规则判定: `Allow` / `Deny` 直接给结论; `Ask` 的（去重后）合并成一次询问
    ///   （一张权限卡片列出这批路径）, 应答覆盖整批
    /// - 返回与 `paths` 等长的判定: 不再含 `Ask`（允许记 `Allow`, 拒绝或无人应答记 `Deny`）
    /// - `toolName` / `category` / `argumentsJson` 随询问下行（卡片头行与中断处理链看它们）
    asio::awaitable<std::vector<PathDecision>> askPathPermissions(
        std::string_view                toolName,
        std::string_view                sessionId,
        size_t                          scope,
        std::string_view                category,
        std::string_view                argumentsJson,
        const std::vector<std::string>& paths
    );

    /// 注册一条文件系统规则 (路径先规范化)
    void setFilesystemPermission(std::string_view path, PermissionOperator op, size_t index);

    /// 把创建者会话的 worktree 隔离边界复制给新会话
    /// - 子代理派生时用: 隔离边界按会话 id 记在权限组里, 派生会话要带上创建者
    ///   会话那一条 (组是共享的, 上一次会话的边界不能跟着组一起被新会话继承)
    void copySessionIsolationFrom(std::string_view parentSessionId, std::string_view childSessionId);

    /// 添加配置文件显式拒绝的路径 (配置中的 permissionDenyPaths / blacklist;
    /// 无论授权策略是什么, 始终保持拒绝且不询问)
    /// - 内部同时向配置拒绝路由以及常规规则表注册 READ/WRITE 的 DENY
    void addConfigDenyPath(std::string_view path);

    /// 查询指定路径是否命中配置文件显式拒绝的规则 (最长前缀匹配, 支持 * 通配符)
    bool isConfigDenied(std::string_view path, size_t index) const;

    /// 根默认授权策略 (界面、命令与 FFI 显示的也是它)
    agentxx::base::AccessPolicy rootAccessPolicy() const noexcept {
        return group_->rootAccessPolicy();
    }

    /// 设置根默认授权策略
    /// - 同一根下没有会话覆盖的会话与派生 agent 立即跟着变
    /// - 变化时经根总线发布状态变化事件, 由会话服务端点广播给所有客户端
    void setRootAccessPolicy(agentxx::base::AccessPolicy policy);

    /// 设置或清掉会话的授权策略覆盖 (nullopt = 清掉, 回到继承创建者)
    void setSessionAccessPolicy(
        std::string_view                            sessionId,
        std::optional<agentxx::base::AccessPolicy> policy
    );

    /// 会话自己的授权策略覆盖 (没有覆盖返回 nullopt, 即继承创建者)
    std::optional<agentxx::base::AccessPolicy> sessionAccessPolicy(std::string_view sessionId) const {
        return group_->sessionAccessPolicy(sessionId);
    }

    /// 会话的有效授权策略 (自己的覆盖 → 创建者会话 → … → 根默认)
    agentxx::base::AccessPolicy effectiveAccessPolicy(std::string_view sessionId) const {
        return group_->effectiveAccessPolicy(sessionId);
    }

    /// 权限策略模块（模式表、判定代次、授权策略；诊断与测试用）
    const verify::PolicyModule& policy() const noexcept {
        return group_->policy();
    }

    /// 配置的权限模式在策略模块里的模式编号 (内置模式 0 留给模块的初始状态)
    static constexpr uint32_t policyModeId(agentxx::agent::PermissionMode mode) noexcept {
        return 1 + static_cast<uint32_t>(mode);
    }

    /// 按配置的权限模式设置「未命中规则时的默认动作」，并把模式记进策略模块
    /// - 模式第一次用到时登记（内置来源；ask / all_ask 的 requiresAsk 为真），再切为当前模式
    /// - ask / all_ask 未命中规则时询问，pass 放行，deny 拒绝
    void applyPermissionMode(agentxx::agent::PermissionMode mode);

    // ---------------- worktree 会话隔离边界 (仅 io 线程调用) ----------------

    /// 设置/更新指定会话的隔离边界 (worktree 绑定时由 agentxx_git_worktree 调用)
    /// - 生效规则: 命中 denyWritePath 的写操作直接拒绝 —— 隔离优先于白名单
    ///   与模式默认规则 (与 Claude Code "绑定 worktree 后阻止针对主检出的
    ///   文件编辑" 同语义); 命中 allowPath 的路径是该约束的例外 (worktree
    ///   本身位于主检出内), 按已注册规则照常处理; 读操作与其他路径完全不受影响
    /// - 两个路径在存储前统一经 [normalizePermissionPath] 规范化 (与注册规则、
    ///   被检查路径同一套规则), 调用方可直接传入原始路径
    void setSessionIsolation(std::string_view sessionId, SessionFsIsolation isolation);

    /// 清除指定会话的隔离边界 (解绑/删除 worktree 时)
    void clearSessionIsolation(std::string_view sessionId);

    /// 查询会话隔离边界 (未设置返回 nullptr; 测试用)
    const SessionFsIsolation* sessionIsolation(std::string_view sessionId) const;

    /// 权限路径规范化: 绝对路径 (基准 = AgentConfig::resolvedWorkDir, workDir
    /// 未配置时回退进程 cwd) + Unix 分隔符 (+ Windows 转小写)
    /// - 目录路径 (在文件系统中实际存在为目录, 或原路径显式以 '/' 或 '\\' 结尾) 追加/保留尾斜杠
    /// - 文件路径 (在文件系统中实际存在为普通文件, 或实际不存在且原路径未以斜杠结尾)
    /// 确保不带尾斜杠,
    ///   避免对文件请求权限时被错误添加末尾 '/'
    std::string normalizePermissionPath(std::string_view path) const;

    /// 同上, 但相对路径解析基准为会话生效工作目录 (worktree 绑定 > 会话
    /// 工作目录覆写, 经 AgentContext::getSessionWorkDir; sessionId 为空时
    /// 等价单参版本)
    std::string normalizePermissionPath(std::string_view path, std::string_view sessionId) const;

    ~PermissionMiddlewareHandle() override;

    /// 在 EventBus 上注册会话隔离订阅
    /// - 须传入 **agent 全局总线** (agentContext->bus): 会话隔离事件 (worktree) 订阅
    ///   注册在此总线上
    /// - 权限询问 (service.permission) 不同: 经**会话总线** (session->bus) 发起,
    ///   因为应答方是绑定到会话的 IO 端点
    /// - 重复调用会先注销上一次注册 (见 unregisterFromBus)
    void registerOnBus(const std::shared_ptr<agentxx::events::EventBus>& bus);

    /// 从 EventBus 注销
    void unregisterFromBus();

private:
    /// 一批目标共用一次询问 (askPathPermissions 的内部实现)
    /// - 目标为空列表时不行任何事, 直接按授权策略/规则作答不询问
    /// - 应答的 remember 给每个目标各注册一条规则; allowAll 切根默认授权策略
    asio::awaitable<bool> requestPermissionForTargets(
        std::string_view                toolName,
        std::string_view                sessionId,
        size_t                          scope,
        std::string_view                category,
        std::string_view                argumentsJson,
        const std::vector<std::string>& targets
    );

    /// 受检策略模块的路径判定 (PolicyModule::check_path) 与产品路径判定核对 (中等)
    void verifyPathVerdict(
        const PermissionDecision& decision,
        std::string_view          path,
        std::string_view          sessionId
    ) const;

    /// 本 agent 使用的权限组 (同一根下共享一份; 根 agent 建新组)
    std::shared_ptr<PermissionGroupState> group_;

    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t setIsolationSubId_   = 0;
    size_t clearIsolationSubId_ = 0;
};

} // namespace middleware
} // namespace agentxx
