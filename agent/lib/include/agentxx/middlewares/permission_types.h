#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace middleware {

/// 规则表作用域下标 (规则路由与规则记录的第二维)
/// - 读写各一份规则表, 判定时按作用域取对应那一份
inline constexpr size_t kPermissionScopeRead  = 0;
inline constexpr size_t kPermissionScopeWrite = 1;

enum class PermissionOperator {
    /// 允许
    ALLOW,

    /// 拒绝
    DENY,

    /// 中断,询问用户是否同意
    INTERRUPT,
};

/// 目标权限判定结果 (三态)
/// - 与权限询问用的规则同一套, 区别仅在于判定阶段不发起询问: 需要询问的场合由
///   调用方决定 (只读查询把 [Ask] 作为"未获批准"返回; 询问入口会真的弹权限卡片)
enum class PathDecision {
    /// 已明确拒绝: 配置黑名单 / 记住的拒绝规则 / 工作区隔离的写边界
    Deny,

    /// 已明确允许: 白名单 / 工作目录规则 / 授权策略 allow / 模式默认放行 (pass)
    Allow,

    /// 未获批准: 命中 INTERRUPT 规则, 或未命中任何规则且模式默认为询问 (ask/all_ask)
    Ask,
};

/// 权限判定理由 (为什么允许/拒绝/需要询问)
///
/// 判定理由与判定结果一起产生、一起使用: 日志、权限询问卡片与诊断信息共用同一份
/// 理由, 避免"同一路径在两处给出不同解释"。新增判定分支时必须同时给出理由。
enum class PermissionReason {
    /// 未解析 (空目标或规范化失败): 不能按"已批准"处理
    Unresolved,
    /// 工作区隔离 (worktree): 主检出子树的写操作被拒绝
    WorktreeIsolation,
    /// 配置文件显式拒绝的路径 (优先于授权策略, 且不询问)
    ConfigDeny,
    /// 授权策略为 allow: 除配置拒绝与工作区隔离之外一律允许
    AccessAllow,
    /// 命中已注册规则 (白名单/黑名单/记住的选择/工作目录规则)
    Rule,
    /// 未命中任何规则, 按模式默认动作决定
    NoRuleDefault,
    /// 需要询问但授权策略为 deny: 按拒绝处理
    AccessDeny,
};

/// 判定理由的可读文本 (日志与卡片显示用)
std::string_view permissionReasonText(PermissionReason reason) noexcept;

/// 单目标权限判定结果 (三态 + 理由 + 命中规则)
struct PermissionDecision {
    PathDecision decision = PathDecision::Allow;
    /// 判定理由 (见 PermissionReason)
    PermissionReason reason = PermissionReason::Unresolved;
    /// 命中的规则 (路径前缀; 未命中规则/按默认动作时为空)
    std::string rule;
    /// 判定目标 (已规范化; 空目标时为空)
    std::string target;

    /// 生成给人看的说明 (`reason text` + 命中规则/目标)
    std::string describe() const;
};

/// 每会话文件系统隔离边界 (worktree 模式; 见 setSessionIsolation)
struct SessionFsIsolation {
    /// worktree 根 (规范化目录路径, 尾斜杠): 该子树内读写不受隔离约束
    /// (即不会被下面的 denyWritePath 写拒绝命中; 读写本身仍按已注册规则处理)
    /// - 真实 worktree 位于主检出的 `.agentxx/agent/worktrees/` 下, 故本字段是
    ///   denyWritePath 之内的例外子树, 必须优先判定
    std::string allowPath;
    /// 主检出仓库根 (规范化目录路径, 尾斜杠): 该子树内写操作拒绝 (读不受限)
    std::string denyWritePath;
};

} // namespace middleware
} // namespace agentxx
