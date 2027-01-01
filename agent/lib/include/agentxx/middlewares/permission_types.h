#pragma once

#include "agentxx/verify/tool_module.h"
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

/// 工具权限目标来源 (工具权限声明的一部分; 见 [ToolPermissionSpec])
enum class ToolPermissionTargetKind {
    /// 无目标: 仅做工具级判定 (目标为空, 命中不到规则表, 由 noRuleOperator 决定)
    None,

    /// 路径: 参数值按会话工作目录规范化为绝对路径后匹配规则 (最长前缀匹配)
    Path,

    /// 文本: 参数值原样作为目标 (如命令/网址), 规则按精确或前缀文本匹配
    Text,
};

/// 工具权限声明: 由插件在注册工具后声明自身工具的权限限制, 主程序据此解析目标
/// 并执行统一规则判定 (白/黑名单、permission.mode 默认规则、记住的选择、
/// 工作区隔离、授权策略)
/// - 权限规则本身不在此结构内: 结构只描述"哪些参数是受约束目标", 判定规则
///   与内置一致 (见 [PermissionMiddlewareHandle::checkTargetPermission])
/// - 未声明权限的工具不参与权限判定 (直接放行): 无权限需求的工具无需任何声明
struct ToolPermissionSpec {
    /// 权限作用域 (规则表索引): [PermissionMiddlewareHandle::FilesystemPermissionREAD] /
    /// [PermissionMiddlewareHandle::FilesystemPermissionWRITE]
    size_t scope = 0;

    /// 权限目标来源
    ToolPermissionTargetKind targetKind = ToolPermissionTargetKind::None;

    /// 目标参数名 (工具 args 中的字段名; 依次判定, 任一目标被拒绝即拒绝)
    /// - 目标值按**参数实际 JSON 类型**处理: 字符串视为单个目标, 数组逐项判定
    ///   (如 glob 的 `file_patterns`), 无需额外声明形态
    std::vector<std::string> targetArgs{};

    /// 权限分类文本 (权限询问卡片上显示; 空 = 按作用域生成)
    std::string category{};
};

/// 目标权限判定结果 (三态)
/// - 与"工具调用权限检查"完全一致, 区别仅在于 [Ask] 不在判定阶段发起询问:
///   需要询问的场合由调用方决定 (工具调用检查会经总线询问用户, 路径查询接口
///   则把它作为"未获批准"返回, 不弹任何界面)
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

/// 一次权限判定的询问情况（需要询问时记下结果，喂给受检工具模块的 `resolve_ask`）
struct PermissionAskInfo {
    /// 这一次判定是否走了询问（包括没有 prompter 而不能问的场合）
    bool               asked   = false;
    /// 询问的结果
    verify::AskOutcome outcome = verify::AskOutcome::Unavailable;
};

} // namespace middleware
} // namespace agentxx
