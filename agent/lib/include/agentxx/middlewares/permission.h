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
///   会话生效; 本中间件只保存工具权限声明与注册到总线的服务
/// - 判定顺序见 [PermissionGroupState::explainTargetRaw]; 需要询问的场合经会话
///   总线问界面, 应答可以"记住本次选择"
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

    /// 声明工具权限限制 (插件在注册工具后经 PluginManager 调用)
    /// - 同工具重复声明为覆盖 (插件重新 start 时按新声明生效)
    /// - 未声明的工具不参与权限判定 (权限检查直接放行), 与仅加载部分插件的
    ///   场景一致: 工具权限随工具来源 (插件) 走
    void registerToolPermission(std::string_view toolName, ToolPermissionSpec spec);

    /// 撤销工具权限声明 (工具注销/插件禁用卸载时由 PluginManager 调用)
    /// `return` 是否存在被撤销的声明
    bool unregisterToolPermission(std::string_view toolName);

    /// 查询工具权限声明 (未声明返回 nullptr)
    const ToolPermissionSpec* toolPermission(std::string_view toolName) const;

    /// 按已声明的权限判定工具调用是否允许 (未声明权限的工具直接放行)
    /// - 工具调用的统一权限入口: 权限检查服务 (service.permission.check) 与
    ///   直接判定的调用方都走这里
    asio::awaitable<bool> checkToolPermission(std::string_view toolName, utilxx_base::Json& args);

    /// 同上; [reasonOut] 非空时写入判定理由 (拒绝理由或放行说明);
    /// [askOut] 非空时写入这次判定有没有询问、结果如何
    asio::awaitable<bool> checkToolPermission(
        std::string_view   toolName,
        utilxx_base::Json& args,
        std::string*       reasonOut,
        PermissionAskInfo* askOut = nullptr
    );

    /// 按声明判定工具调用是否允许 (目标按声明从 args 解析, 依次判定全部目标)
    /// - 声明无目标或目标参数缺省/为空: 退化为工具级判定 (见 [checkTargetPermission])
    /// - [reasonOut] 非空时写入拒绝/放行理由 (来自最后参与判定的目标)
    /// - [askOut] 非空时写入这次判定有没有询问、结果如何
    /// - 判定通过时把结论记入策略模块（绑定当前策略代次）
    asio::awaitable<bool> checkToolPermission(
        std::string_view          toolName,
        utilxx_base::Json&        args,
        const ToolPermissionSpec& spec,
        std::string*              reasonOut = nullptr,
        PermissionAskInfo*        askOut    = nullptr
    );

    /// 判定单个目标是否允许 (权限规则统一入口)
    /// - 依次: 工作区隔离写拒绝 → 配置拒绝路径 → 会话有效授权策略 → 规则表命中
    ///   (ALLOW/DENY/INTERRUPT) → [noRuleOperator] 决定
    /// - 需要询问时经会话总线询问 (target 为空表示工具级询问)
    ///
    /// - `args`:
    ///     - [toolName] 被检查的工具名 (询问时下发给外部授权者)
    ///     - [args]     tool 调用参数 (取 sessionId 定位会话与总线; 原样下发)
    ///     - [scope]    规则作用域: [FilesystemPermissionREAD] / [FilesystemPermissionWRITE]
    ///     - [target]   受约束目标 (已规范化的绝对路径或文本, 与规则匹配时一致)
    ///     - [category] 权限分类文本 (询问卡片显示; 空 = 按作用域生成)
    ///     - [askOut]   非空时写入这一次有没有询问、结果如何
    asio::awaitable<bool> checkTargetPermission(
        std::string_view   toolName,
        utilxx_base::Json& args,
        size_t             scope,
        std::string_view   target,
        std::string_view   category = {},
        PermissionAskInfo* askOut   = nullptr
    );

    /// 权限分类文本: 声明未指定 category 时按作用域生成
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

    /// 批准之后、派发之前核对判定代次 (判定之后策略没有变过)
    /// - 判定绑定的代次记在权限组里（见 checkToolPermission），规则/模式/授权策略
    ///   任一变化都会推进代次；代次变了旧判定按过期处理，这里只上报，不改产品行为
    asio::awaitable<void> onToolcallArgsAfterApprovalFunc(
        const neograph::graph::NodeInput& in,
        std::string_view                  toolName,
        utilxx_base::Json&                args
    ) override;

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

    /// 经会话总线发起权限询问, 并按应答处理"记住本次选择"
    /// - 无 prompter (无 IO 端点注册应答) 或被拒绝时返回 false
    /// - 应答携带 [events::RespPermission::remember] 时, 为本目标注册允许/拒绝
    ///   规则 (作用域由 [scope] 决定), 后续同目标及其子路径不再询问
    ///
    /// - `args`:
    ///     - [toolName] 被检查的 tool 名 (询问时下发给外部授权者)
    ///     - [args]  tool 调用参数 (取 sessionId 定位会话总线; 原样下发)
    ///     - [scope] 规则作用域: [FilesystemPermissionREAD] / [FilesystemPermissionWRITE]
    ///     - [target] 受约束目标 (已规范化的绝对路径, 与规则匹配时一致)
    ///     - [category] 权限分类文本 (询问卡片显示; 空 = 按作用域生成)
    ///     - [askOut]  非空时写入这次询问的结果
    asio::awaitable<bool> requestPermission(
        std::string_view   toolName,
        utilxx_base::Json& args,
        size_t             scope,
        std::string        target,
        std::string_view   category = {},
        PermissionAskInfo* askOut   = nullptr
    );

    ~PermissionMiddlewareHandle() override;

    /// 在 EventBus 上注册权限检查服务与会话隔离订阅
    /// - 须传入 **agent 全局总线** (agentContext->bus): 工具权限检查服务
    ///   (service.permission.check) 与会话隔离事件 (worktree) 订阅都注册在此总线上
    /// - 权限询问 (service.permission) 不同: 由 [requestPermission] 经**会话总线**
    ///   (session->bus) 发起, 因为应答方是绑定到会话的 IO 端点
    /// - 重复调用会先注销上一次注册 (见 unregisterFromBus)
    void registerOnBus(const std::shared_ptr<agentxx::events::EventBus>& bus);

    /// 从 EventBus 注销
    void unregisterFromBus();

private:
    /// 受检策略模块的路径判定 (PolicyModule::check_path) 与产品路径判定核对 (中等)
    void verifyPathVerdict(
        const PermissionDecision& decision,
        std::string_view          path,
        std::string_view          sessionId
    ) const;

    /// 按声明从参数解析受约束目标 (判定与执行前复验共用同一套规则)
    /// - 路径目标按会话生效工作目录规范化为绝对路径; 文本目标原样; 空目标跳过
    std::vector<std::string>
        resolveDeclaredTargets(const utilxx_base::Json& args, const ToolPermissionSpec& spec) const;

    /// <工具名, 权限声明> (插件注册工具后声明; 仅 io 线程读写, 与中间件链同线程模型)
    std::map<std::string, ToolPermissionSpec, std::less<>> toolPermissions_{};

    /// 本 agent 使用的权限组 (同一根下共享一份; 根 agent 建新组)
    std::shared_ptr<PermissionGroupState> group_;

    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t                                   checkServerId_ = 0;
    size_t setIsolationSubId_   = 0;
    size_t clearIsolationSubId_ = 0;
};

} // namespace middleware
} // namespace agentxx
