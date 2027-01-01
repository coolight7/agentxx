#include "agentxx/middlewares/permission.h"

#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/verify/runtime.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace agentxx {
namespace middleware {

void PermissionMiddlewareHandle::setRootAccessPolicy(agentxx::base::AccessPolicy policy) {
    group_->setRootAccessPolicy(policy);
}

void PermissionMiddlewareHandle::setSessionAccessPolicy(
    std::string_view                            sessionId,
    std::optional<agentxx::base::AccessPolicy> policy
) {
    group_->setSessionAccessPolicy(sessionId, policy);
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

/// 权限路径规范化: 绝对路径 + Unix 分隔符 (+ Windows 转小写)
/// - 目录路径 (在文件系统中实际存在且为目录, 或原路径以 '/' 或 '\\' 结尾) 追加/保留尾斜杠
/// - 文件路径 (在文件系统中实际存在且为普通文件, 或实际不存在且原路径未以斜杠结尾) 确保不带尾斜杠,
///   避免对普通文件请求权限时被错误添加末尾 '/'
/// - Windows 文件系统大小写不敏感, 统一转小写使注册规则 (来自配置/工作目录)
///   与请求路径 (模型可能传任意大小写, 如 `d:/...` 或 `D:\...`) 稳定匹配;
///   XXRouter 的树节点按字符串精确查找 (区分大小写), 不统一大小写会漏匹配,
///   表现为 mode: ask 时工作目录内的读写仍被询问
std::string PermissionMiddlewareHandle::normalizePermissionPath(std::string_view path) const {
    return normalizePermissionPath(path, {});
}

std::string PermissionMiddlewareHandle::normalizePermissionPath(
    std::string_view path,
    std::string_view sessionId
) const {
    if (path.empty()) {
        return {};
    }
    // 相对路径解析基准: 会话生效工作目录 (worktree 绑定 > 会话工作目录覆写,
    // 回退 AgentConfig::workDir / 进程 cwd), 与 filesystem 工具的解析基准
    // 保持一致, 使注册规则与工具实际访问路径稳定匹配
    std::string baseDir;
    if (auto ctx = agentContext.lock()) {
        baseDir = ctx->getSessionWorkDir(sessionId);
    }
    std::string absPath = utilxx_base::toCurrentSystemAbsolutePath(path, baseDir);
    std::string s       = utilxx_base::toUnixStandardPath(absPath);

    // 判断是否为目录:
    // 1. 在文件系统上实际存在且为目录
    // 2. 或文件系统上不存在, 但原路径末尾显式带有斜杠 (如 "dir/" 或 "dir\\") 表达目录意图
    // 对于普通文件 (或不存在且原路径无尾斜杠的文件路径), 绝不添加尾部 '/', 若有则去除
    std::error_code ec;
    auto            fsPath = utilxx_base::utf8ToPath(absPath);
    bool            exists = std::filesystem::exists(fsPath, ec);
    bool            isDir  = false;
    if (!ec && exists) {
        isDir = std::filesystem::is_directory(fsPath, ec);
    } else {
        isDir = (path.back() == '/' || path.back() == '\\');
    }

    if (isDir) {
        if (s.empty() || s.back() != '/') {
            s += '/';
        }
    } else {
        while (s.size() > 1 && s.back() == '/') {
            s.pop_back();
        }
    }

#if XX_IS_WIN_D
    utilxx_base::toLowerSelf(s);
#endif
    return s;
}

void PermissionMiddlewareHandle::setSessionIsolation(
    std::string_view   sessionId,
    SessionFsIsolation isolation
) {
    // 与 setFilesystemPermission 一致: 传入路径先规范化 (绝对化 + Unix 分隔符
    // + Windows 转小写) 再存储。判定时被检查路径已按同样方式规范化, 若这里保留
    // 原始大小写 (如盘符 `D:` 与目录名大小写不同), 前缀比较会失配, 表现为隔离
    // 边界不生效 (主检出内写操作未被拒绝)
    isolation.allowPath     = normalizePermissionPath(isolation.allowPath, sessionId);
    isolation.denyWritePath = normalizePermissionPath(isolation.denyWritePath, sessionId);
    group_->setSessionIsolation(sessionId, std::move(isolation));
}

void PermissionMiddlewareHandle::clearSessionIsolation(std::string_view sessionId) {
    group_->clearSessionIsolation(sessionId);
}

const SessionFsIsolation* PermissionMiddlewareHandle::sessionIsolation(std::string_view sessionId
) const {
    return group_->sessionIsolation(sessionId);
}

PermissionMiddlewareHandle::PermissionMiddlewareHandle(
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    BaseMiddlewareHandle<PermissionMiddlewareState>("PermissionMiddlewareHandle", in_agentContext) {
    // 派生 agent: 创建者已经把自己的权限组放进上下文, 直接沿用同一份
    // 根 agent (或单独构造的中间件): 新建一份组状态
    if (auto ctx = agentContext.lock()) {
        group_ = ctx->permissionGroup;
        if (!group_) {
            group_              = std::make_shared<PermissionGroupState>(ctx);
            ctx->permissionGroup = group_;
        }
    }
    if (!group_) {
        group_ = std::make_shared<PermissionGroupState>(std::weak_ptr<agentxx::agent::AgentContext>{});
    }
}

void PermissionMiddlewareHandle::applyPermissionMode(agentxx::agent::PermissionMode mode) {
    group_->applyPermissionMode(mode);
}

void PermissionMiddlewareHandle::setFilesystemPermission(
    std::string_view   path,
    PermissionOperator op,
    size_t             index
) {
    assert(index == 0 || index == 1);
    const auto norm = normalizePermissionPath(path);
    group_->registerRule(norm, op, index);
}

void PermissionMiddlewareHandle::copySessionIsolationFrom(
    std::string_view parentSessionId,
    std::string_view childSessionId
) {
    group_->copySessionIsolation(parentSessionId, childSessionId);
}

void PermissionMiddlewareHandle::addConfigDenyPath(std::string_view path) {
    if (path.empty()) {
        return;
    }
    const auto norm = normalizePermissionPath(path);
    group_->addConfigDenyPath(norm);
}

bool PermissionMiddlewareHandle::isConfigDenied(std::string_view path, size_t index) const {
    return group_->isConfigDenied(path, index);
}

/// 权限分类文本: 声明未指定 category 时按作用域生成
std::string_view PermissionMiddlewareHandle::defaultCategory(size_t scope) {
    return scope == FilesystemPermissionWRITE ? "filesystem_write" : "filesystem_read";
}

/// 声明工具权限限制 (插件在注册工具后调用; 见 plugin_api.h 的
/// agentxx.agent.permission 接口表)
void PermissionMiddlewareHandle::registerToolPermission(
    std::string_view   toolName,
    ToolPermissionSpec spec
) {
    if (toolName.empty()) {
        return;
    }
    toolPermissions_.insert_or_assign(std::string{toolName}, std::move(spec));
}

bool PermissionMiddlewareHandle::unregisterToolPermission(std::string_view toolName) {
    return toolPermissions_.erase(std::string{toolName}) > 0;
}

const ToolPermissionSpec* PermissionMiddlewareHandle::toolPermission(std::string_view toolName
) const {
    auto it = toolPermissions_.find(toolName);
    return it == toolPermissions_.end() ? nullptr : &it->second;
}

asio::awaitable<bool> PermissionMiddlewareHandle::checkToolPermission(
    std::string_view   toolName,
    utilxx_base::Json& args
) {
    std::string reason;
    co_return co_await checkToolPermission(toolName, args, &reason);
}

asio::awaitable<bool> PermissionMiddlewareHandle::checkToolPermission(
    std::string_view   toolName,
    utilxx_base::Json& args,
    std::string*       reasonOut,
    PermissionAskInfo* askOut
) {
    // 未声明权限的工具不参与权限判定 (直接放行): 权限限制随工具来源 (插件) 走,
    // 未加载/未声明的工具与无权限需求一致
    const auto* spec = toolPermission(toolName);
    if (!spec) {
        if (reasonOut) {
            *reasonOut = "tool declares no permission scope (unconstrained)";
        }
        co_return true;
    }
    co_return co_await checkToolPermission(toolName, args, *spec, reasonOut, askOut);
}

std::vector<std::string> PermissionMiddlewareHandle::resolveDeclaredTargets(
    const utilxx_base::Json&  args,
    const ToolPermissionSpec& spec
) const {
    std::vector<std::string> targets;
    if (spec.targetKind == ToolPermissionTargetKind::None || spec.targetArgs.empty()) {
        return targets;
    }
    const auto sessionId = args.value("sessionId", std::string{});
    for (const auto& argName : spec.targetArgs) {
        // 目标值按参数实际 JSON 类型处理: 数组逐项判定 (如 glob 的 file_patterns),
        // 字符串视为单个目标; 数组为空/参数缺省时该参数不参与判定
        std::vector<std::string> rawTargets;
        if (args.contains(argName) && args[argName].is_array()) {
            rawTargets = utilxx_base::jsonGetStringArray(args, argName);
        } else {
            auto raw = args.value(argName, std::string{});
            if (!raw.empty()) {
                rawTargets.push_back(std::move(raw));
            }
        }
        for (const auto& raw : rawTargets) {
            // 路径目标按会话生效工作目录规范化为绝对路径 (与工具实际访问路径
            // 一致, 使注册的绝对路径规则也能匹配相对路径访问); 文本目标原样使用
            std::string target;
            if (spec.targetKind == ToolPermissionTargetKind::Path) {
                target = normalizePermissionPath(raw, sessionId);
            } else {
                target = raw;
            }
            // 参数缺省/为空的目标不参与判定 (如可选路径参数未提供):
            // 空目标命中不到任何规则, 判定结果恒为 noRuleOperator, 无意义
            if (target.empty()) {
                continue;
            }
            targets.push_back(std::move(target));
        }
    }
    return targets;
}

asio::awaitable<bool> PermissionMiddlewareHandle::checkToolPermission(
    std::string_view          toolName,
    utilxx_base::Json&        args,
    const ToolPermissionSpec& spec,
    std::string*              reasonOut,
    PermissionAskInfo*        askOut
) {
    // 无目标声明的工具: 工具级判定 (目标为空, 命中不到规则表, 由 noRuleOperator 决定)
    if (spec.targetKind == ToolPermissionTargetKind::None || spec.targetArgs.empty()) {
        PermissionAskInfo localAsk;
        const bool        allow = co_await checkTargetPermission(
            toolName,
            args,
            spec.scope,
            {},
            spec.category,
            &localAsk
        );
        if (askOut) {
            *askOut = localAsk;
        }
        if (reasonOut) {
            *reasonOut = allow ? std::string{"allow"} : std::string{"denied"};
        }
        if (allow) {
            // 判定结论记入策略模块（绑定当前策略代次）
            group_->noteAllowedDecision(args.value("sessionId", std::string{}), toolName);
        }
        co_return allow;
    }

    // 按声明解析全部受约束目标 (判定与执行前复验同一套规则)
    const auto sessionId = args.value("sessionId", std::string{});
    const auto targets   = resolveDeclaredTargets(args, spec);
    for (const auto& target : targets) {
        const auto decision = explainTarget(target, spec.scope, sessionId);
        XX_LOGD(
            "Permission check: tool='{}' target='{}' session='{}' decision={} reason={}",
            toolName,
            target,
            sessionId,
            decision.decision == PathDecision::Allow
                ? "allow"
                : (decision.decision == PathDecision::Deny ? "deny" : "ask"),
            decision.describe()
        );
        if (decision.decision == PathDecision::Deny && reasonOut) {
            *reasonOut = decision.describe();
        }
        // 依次判定: 任一目标被拒绝即拒绝整个调用 (询问逐个进行)
        PermissionAskInfo localAsk;
        if (!co_await checkTargetPermission(
                toolName,
                args,
                spec.scope,
                target,
                spec.category,
                &localAsk
            )) {
            if (askOut) {
                *askOut = localAsk;
            }
            co_return false;
        }
        if (askOut && localAsk.asked) {
            *askOut = localAsk;
        }
    }

    // 判定通过: 结论记入策略模块 (绑定当前策略代次; 授权本身由一次性 grant 表示,
    // 不在这里保存已批准目标，判定之后改参数是预期行为)
    group_->noteAllowedDecision(sessionId, toolName);
    co_return true;
}

asio::awaitable<bool> PermissionMiddlewareHandle::checkTargetPermission(
    std::string_view   toolName,
    utilxx_base::Json& args,
    size_t             index,
    std::string_view   target,
    std::string_view   category,
    PermissionAskInfo* askOut
) {
    const auto sessionId = args.value("sessionId", std::string{});
    if (target.empty()) {
        // 工具级判定 (无目标): 规则表按空目标查询恒不命中, 直接按 noRuleOperator 处理
        switch (group_->noRuleOperator) {
            case PermissionOperator::ALLOW:
                co_return true;
            case PermissionOperator::DENY:
                co_return false;
            case PermissionOperator::INTERRUPT:
                co_return co_await requestPermission(
                    toolName,
                    args,
                    index,
                    std::string{},
                    category,
                    askOut
                );
        }
        co_return true;
    }
    switch (decideTarget(target, index, sessionId)) {
        case PathDecision::Allow:
            co_return true;
        case PathDecision::Deny:
            co_return false;
        case PathDecision::Ask:
            // 需要询问: 经总线询问外部授权者 (CLI/GUI/ACP 各注册自己的 prompter)
            // - 无 prompter 注册时 request 返回 nullopt, 默认拒绝以保安全
            co_return co_await requestPermission(
                toolName,
                args,
                index,
                std::string{target},
                category,
                askOut
            );
    }
    co_return true;
}

PathDecision PermissionMiddlewareHandle::decideTarget(
    std::string_view path,
    size_t           index,
    std::string_view sessionId
) const {
    return explainTarget(path, index, sessionId).decision;
}

PermissionDecision PermissionMiddlewareHandle::explainTarget(
    std::string_view path,
    size_t           index,
    std::string_view sessionId
) const {
    auto decision = group_->explainTargetRaw(path, index, sessionId);
    verifyPathVerdict(decision, path, sessionId);
    return decision;
}

void PermissionMiddlewareHandle::verifyPathVerdict(
    const PermissionDecision& decision,
    std::string_view          path,
    std::string_view          sessionId
) const {
    if constexpr (verify::kRuntimeChecks) {
        if (path.empty() || !verify::levelEnabled(verify::CheckLevel::Medium)) {
            return;
        }
        // 模块的路径判定顺序: 被拒目录 → 授权策略 → 根外拒绝 → 解析结果不一致
        // 要求批准 → 放行
        // - 被拒目录: 配置显式拒绝的路径, 或工作区隔离下对主检出的写操作 (产品一定判拒绝)
        // - 授权策略: allow 时除被拒目录之外一律放行, deny 时不会留下"要询问"的结果,
        //   两者都能与产品判定直接对上
        // - 根: 会话生效工作目录; 产品只按词法规范化路径判定、不解析符号链接,
        //   所以「解析结果一致」恒为真
        // - 产品的规则表与模式允许放行工作目录之外的路径, 模块的「根外」在这些规则之前
        //   生效, 所以只核对两种能对上的情形: 被拒目录必须拒绝; 策略为 ask 时
        //   根内且没被拒的路径放行
        const bool blocked = decision.decision == PathDecision::Deny
                             && (decision.reason == PermissionReason::ConfigDeny
                                 || decision.reason == PermissionReason::WorktreeIsolation);
        bool inRoot = false;
        if (auto ctx = agentContext.lock()) {
            const auto workDir = ctx->getSessionWorkDir(sessionId);
            if (!workDir.empty()) {
                const auto normRoot = normalizePermissionPath(workDir, sessionId);
                inRoot              = isUnderDir(normRoot, path);
            }
        }
        const auto access  = group_->effectiveAccessPolicy(sessionId);
        const auto verdict = group_->checkPath(sessionId, blocked, inRoot, true);
        if (blocked) {
            if (verdict != verify::PathVerdict::Deny) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "policy model path",
                    fmt::format("session={}", sessionId),
                    fmt::format("blocked: model={}", static_cast<int>(verdict))
                );
            }
            return;
        }
        if (access == agentxx::base::AccessPolicy::Allow) {
            // 完全授权: 没被拒的路径一律放行, 模型与产品都要给 Allow
            if (verdict != verify::PathVerdict::Allow
                || decision.decision != PathDecision::Allow) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "policy model path",
                    fmt::format("session={}", sessionId),
                    fmt::format(
                        "access=allow: model={} product={}",
                        static_cast<int>(verdict),
                        static_cast<int>(decision.decision)
                    )
                );
            }
            return;
        }
        if (access == agentxx::base::AccessPolicy::Deny) {
            // deny: 要询问的判定已经改判拒绝, 不能再留下 Ask
            if (decision.decision == PathDecision::Ask) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "policy model path",
                    fmt::format("session={}", sessionId),
                    fmt::format("access=deny: product=ask model={}", static_cast<int>(verdict))
                );
            }
            return;
        }
        if (!inRoot) {
            return; // 根外: 产品的规则与模式可以放行，模块的结论不适用
        }
        if (verdict != verify::PathVerdict::Allow) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model path",
                fmt::format("session={}", sessionId),
                fmt::format("inRoot: model={}", static_cast<int>(verdict))
            );
        }
    }
}

std::string_view permissionReasonText(PermissionReason reason) noexcept {
    switch (reason) {
        case PermissionReason::Unresolved:
            return "target could not be resolved";
        case PermissionReason::WorktreeIsolation:
            return "blocked by workspace isolation (write outside the session worktree)";
        case PermissionReason::ConfigDeny:
            return "blocked by configuration deny rule";
        case PermissionReason::AccessAllow:
            return "allowed by the access policy (allow)";
        case PermissionReason::Rule:
            return "matched a registered permission rule";
        case PermissionReason::NoRuleDefault:
            return "no rule matched, using the configured default";
        case PermissionReason::AccessDeny:
            return "denied by the access policy (deny)";
    }
    return "unknown reason";
}

std::string PermissionDecision::describe() const {
    std::string out{permissionReasonText(reason)};
    if (!rule.empty()) {
        out += fmt::format(" [rule: {}]", rule);
    }
    if (!target.empty()) {
        out += fmt::format(" [target: {}]", target);
    }
    return out;
}

std::vector<PathDecision> PermissionMiddlewareHandle::decidePaths(
    const std::vector<std::string>& paths,
    size_t                          index,
    std::string_view                sessionId
) const {
    std::vector<PathDecision> decisions;
    decisions.reserve(paths.size());
    for (const auto& raw : paths) {
        // 相对路径按会话生效工作目录规范化为绝对路径 (与工具实际访问路径、
        // 与规则匹配时一致); 规范化失败 (空路径) 按未获批准处理
        const auto normalized = normalizePermissionPath(raw, sessionId);
        decisions.push_back(
            normalized.empty() ? PathDecision::Ask : decideTarget(normalized, index, sessionId)
        );
    }
    return decisions;
}

asio::awaitable<bool> PermissionMiddlewareHandle::requestPermission(
    std::string_view   toolName,
    utilxx_base::Json& args,
    size_t             index,
    std::string        target,
    std::string_view   category,
    PermissionAskInfo* askOut
) {
    // 询问结果写给受检工具模块的 resolve_ask（问不到人的场合记为不可用）
    auto noteAsk = [&](verify::AskOutcome outcome) {
        if (askOut != nullptr) {
            askOut->asked   = true;
            askOut->outcome = outcome;
        }
    };
    auto ctxPtr = agentContext.lock();
    if (!ctxPtr) {
        noteAsk(verify::AskOutcome::Unavailable);
        co_return false;
    }
    auto sessionId = args.value("sessionId", std::string{});
    // 授权策略为 allow / deny 时直接作答: 不问处理链, 也不发总线请求
    // - 自动应答也算处理过询问, 按结果记进受检工具模块
    if (auto decided = accessPolicyAnswer(ctxPtr, sessionId); decided.has_value()) {
        noteAsk(*decided ? verify::AskOutcome::AllowedOnce : verify::AskOutcome::Rejected);
        co_return *decided;
    }
    // 策略为 ask: 先问功能埋点处理链 (`agentxx.agent.interrupt`), 没人决定再发总线
    const std::string agentName
        = ctxPtr->agentConfig ? ctxPtr->agentConfig->agentName : std::string{};
    // 分类文本: 工具声明的优先级高于按作用域生成的默认值
    const std::string categoryText
        = std::string{category.empty() ? defaultCategory(index) : category};
    const std::string argumentsJson = args.dump();
    {
        feature::InterruptRequest chainReq;
        chainReq.sessionId     = sessionId;
        chainReq.agentName     = agentName;
        chainReq.toolName      = std::string{toolName};
        chainReq.category      = categoryText;
        chainReq.target        = target;
        chainReq.argumentsJson = argumentsJson;
        if (auto chainAnswer = co_await askInterruptChain(ctxPtr, chainReq);
            chainAnswer.has_value()) {
            noteAsk(*chainAnswer ? verify::AskOutcome::AllowedOnce
                                 : verify::AskOutcome::Rejected);
            co_return *chainAnswer;
        }
    }
    auto session   = ctxPtr->sessions->get(sessionId);
    auto bus       = session ? session->bus : nullptr;
    if (!bus) {
        // 无会话总线, 默认拒绝以保安全
        noteAsk(verify::AskOutcome::Unavailable);
        co_return false;
    }
    // 不限制等待时间: 用户可能长时间未响应权限询问,
    // 避免被总线默认 30s 超时截断导致权限被误判为拒绝
    auto resp = co_await bus->request<events::RequestPermission, events::RespPermission>(
        events::Topic::Permission,
        events::RequestPermission{
            .agentName = agentName,
            .sessionId = std::move(sessionId),
            .toolName  = std::string{toolName},
            .category      = categoryText,
            .target        = target,
            .argumentsJson = argumentsJson,
        },
        std::chrono::milliseconds{0} // 0 = 不限制
    );
    if (!resp.has_value()) {
        noteAsk(verify::AskOutcome::Unavailable);
        co_return false; // 无 prompter, 拒绝
    }
    const bool allow = resp->decision == events::RespPermission::Decision::Allow;
    noteAsk(allow ? verify::AskOutcome::AllowedOnce : verify::AskOutcome::Rejected);
    // 记住本次选择: 应答者只回传用户意图 (RespPermission.remember), 规则表归权限组
    // 所有, 因此在此注册 —— 目录规则按最长前缀匹配自动覆盖其全部子目录与
    // 文件 (如 /data/proj 的规则对 /data/proj/src/main.cpp 生效)
    // - 不能改由 IO 端点注册: 端点经会话总线 (session->bus) 发布规则事件, 而本
    //   中间件订阅的是 agent 全局总线 (agentContext->bus), 事件不会到达, 表现为
    //   "勾选记住后下次访问仍反复询问"
    // - 规则表按根共享: 任一会话记住的选择对同一根下的所有会话生效
    if (resp->remember && !target.empty()) {
        setFilesystemPermission(
            target,
            allow ? PermissionOperator::ALLOW : PermissionOperator::DENY,
            index
        );
        XX_LOGI(
            "Permission: remembered {} rule for {} (index={})",
            allow ? "ALLOW" : "DENY",
            target,
            index
        );
    }
    // 选择启用"完全授权所有权限"并确认允许后, 把根默认授权策略切成 allow,
    // 后续不再询问权限 (配置文件中拒绝的路径仍保持拒绝)
    if (resp->allowAll && allow) {
        setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        XX_LOGI("Permission: root access policy set to allow (config denied paths remain denied)");
    }
    co_return allow;
}

asio::awaitable<void> PermissionMiddlewareHandle::onToolcallArgsAfterApprovalFunc(
    const neograph::graph::NodeInput& /*in*/,
    std::string_view toolName,
    utilxx_base::Json& args
) {
    if constexpr (verify::kRuntimeChecks) {
        // 授权派发前核对判定代次: 判定之后策略（规则、模式、授权策略）不能变过
        // - 代次在判定时记下（见 noteAllowedDecision），之后任何变化都让它过期
        // - 没经过权限判定的工具（没声明权限）不核对
        group_->verifyDecisionGeneration(args.value("sessionId", std::string{}), toolName);
    }
    co_return;
}

PermissionMiddlewareHandle::~PermissionMiddlewareHandle() {
    unregisterFromBus();
}

void PermissionMiddlewareHandle::registerOnBus(const std::shared_ptr<agentxx::events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    unregisterFromBus();
    registeredBus_ = bus;

    // 1. 注册权限检查服务端 (RequestToolPermissionCheck -> RespToolPermissionCheck)
    // - 工具权限限制由工具来源方声明: 插件在注册工具后经 agentxx.agent.permission
    //   接口表声明 (见 PluginManager::registerToolPermission), 本中间件据此判定
    // - 未声明权限的工具不参与权限判定 (直接放行)
    // - 判定理由 (decision/reason/rule/target) 随响应回给调用方, 供工具结果文本、
    //   日志与诊断共用
    checkServerId_
        = bus->getRR<events::RequestToolPermissionCheck, events::RespToolPermissionCheck>(
                 events::Topic::ToolPermissionCheck
        )
              .registerServer(
                  [this](const events::RequestToolPermissionCheck& req, size_t)
                      -> asio::awaitable<events::RespToolPermissionCheck> {
                      utilxx_base::Json argsCopy = req.arguments;
                      std::string       reason;
                      PermissionAskInfo ask;
                      auto allow
                          = co_await checkToolPermission(req.toolName, argsCopy, &reason, &ask);
                      co_return events::RespToolPermissionCheck{
                          .allow      = allow,
                          .reason     = std::move(reason),
                          .asked      = ask.asked,
                          .askOutcome = ask.outcome,
                      };
                  }
              );

    // 1b. 执行前目标复验服务已删除: 授权由一次性 grant 表示, 不存在
    //     "批准目标 = 执行目标" 的比对（判定之后改参数由受检模块的授权语义涵盖）

    // 2. 订阅会话隔离设置事件 (EventSetSessionIsolation)
    // - 发布方: agentxx_git_worktree (工具, 经 ctx->bus 即本总线发布)
    // - 注意: 文件系统规则 ("记住本次选择"/白黑名单) 不经总线注入 —— 记住选择由
    //   询问应答 (RespPermission.remember) 在 [requestPermission] 内直接注册,
    //   配置规则由 BaseAgent 启动时直接注册; 二者都在本中间件内完成, 无需事件
    setIsolationSubId_
        = bus->get<events::EventSetSessionIsolation>(events::Topic::PermissionSetIsolation)
              .subscribe(
                  [this](const events::EventSetSessionIsolation& evt) -> asio::awaitable<void> {
                      // 路径规范化由 setSessionIsolation 统一完成 (相对路径基准 =
                      // 该会话的工作目录, 避免在事件处理器里重复做一遍规范化)
                      SessionFsIsolation iso;
                      iso.allowPath     = evt.allowPath;
                      iso.denyWritePath = evt.denyWritePath;
                      setSessionIsolation(evt.sessionId, std::move(iso));
                      co_return;
                  }
              );

    // 3. 订阅会话隔离清除事件 (EventClearSessionIsolation)
    clearIsolationSubId_
        = bus->get<events::EventClearSessionIsolation>(events::Topic::PermissionClearIsolation)
              .subscribe(
                  [this](const events::EventClearSessionIsolation& evt) -> asio::awaitable<void> {
                      clearSessionIsolation(evt.sessionId);
                      co_return;
                  }
              );
}

void PermissionMiddlewareHandle::unregisterFromBus() {
    if (auto bus = registeredBus_.lock()) {
        if (checkServerId_ != 0) {
            bus->getRR<events::RequestToolPermissionCheck, events::RespToolPermissionCheck>(
                   events::Topic::ToolPermissionCheck
            )
                .unregisterServer(checkServerId_);
            checkServerId_ = 0;
        }
        if (setIsolationSubId_ != 0) {
            bus->get<events::EventSetSessionIsolation>(events::Topic::PermissionSetIsolation)
                .unsubscribe(setIsolationSubId_);
            setIsolationSubId_ = 0;
        }
        if (clearIsolationSubId_ != 0) {
            bus->get<events::EventClearSessionIsolation>(events::Topic::PermissionClearIsolation)
                .unsubscribe(clearIsolationSubId_);
            clearIsolationSubId_ = 0;
        }
    }
    registeredBus_.reset();
}

} // namespace middleware
} // namespace agentxx
