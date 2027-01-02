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
#include <unordered_map>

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

/// 权限分类文本: 未指定 category 时按作用域生成
std::string_view PermissionMiddlewareHandle::defaultCategory(size_t scope) {
    return scope == FilesystemPermissionWRITE ? "filesystem_write" : "filesystem_read";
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

asio::awaitable<bool> PermissionMiddlewareHandle::requestPermissionForTargets(
    std::string_view                toolName,
    std::string_view                sessionIdSv,
    size_t                          scope,
    std::string_view                category,
    std::string_view                argumentsJsonSv,
    const std::vector<std::string>& targets
) {
    auto ctxPtr = agentContext.lock();
    if (!ctxPtr) {
        co_return false;
    }
    std::string sessionId{sessionIdSv};
    // 授权策略为 allow / deny 时直接作答: 不问处理链, 也不发总线请求
    if (auto decided = accessPolicyAnswer(ctxPtr, sessionId); decided.has_value()) {
        co_return *decided;
    }
    // 策略为 ask: 先问功能埋点处理链 (`agentxx.agent.interrupt`), 没人决定再发总线
    const std::string agentName
        = ctxPtr->agentConfig ? ctxPtr->agentConfig->agentName : std::string{};
    // 分类文本: 未指定时按作用域生成默认值
    const std::string categoryText
        = std::string{category.empty() ? defaultCategory(scope) : category};
    const std::string argumentsJson{argumentsJsonSv};
    // 单个目标沿用 `target` 字段 (与旧行为一致), 多个目标填 `targets`
    const bool batch = targets.size() > 1;
    {
        feature::InterruptRequest chainReq;
        chainReq.sessionId     = sessionId;
        chainReq.agentName     = agentName;
        chainReq.toolName      = std::string{toolName};
        chainReq.category      = categoryText;
        chainReq.target        = (batch || targets.empty()) ? std::string{} : targets.front();
        chainReq.targets       = batch ? targets : std::vector<std::string>{};
        chainReq.argumentsJson = argumentsJson;
        if (auto chainAnswer = co_await askInterruptChain(ctxPtr, chainReq);
            chainAnswer.has_value()) {
            co_return *chainAnswer;
        }
    }
    auto session   = ctxPtr->sessions->get(sessionId);
    auto bus       = session ? session->bus : nullptr;
    if (!bus) {
        // 无会话总线, 默认拒绝以保安全
        co_return false;
    }
    // 不限制等待时间: 用户可能长时间未响应权限询问,
    // 避免被总线默认 30s 超时截断导致权限被误判为拒绝
    auto resp = co_await bus->request<events::RequestPermission, events::RespPermission>(
        events::Topic::Permission,
        events::RequestPermission{
            .agentName     = agentName,
            .sessionId     = std::move(sessionId),
            .toolName      = std::string{toolName},
            .category      = categoryText,
            .target        = (batch || targets.empty()) ? std::string{} : targets.front(),
            .argumentsJson = argumentsJson,
            .targets       = batch ? targets : std::vector<std::string>{},
        },
        std::chrono::milliseconds{0} // 0 = 不限制
    );
    if (!resp.has_value()) {
        co_return false; // 无 prompter, 拒绝
    }
    const bool allow = resp->decision == events::RespPermission::Decision::Allow;
    // 记住本次选择: 应答者只回传用户意图 (RespPermission.remember), 规则表归权限组
    // 所有, 因此在此注册 —— 目录规则按最长前缀匹配自动覆盖其全部子目录与
    // 文件 (如 /data/proj 的规则对 /data/proj/src/main.cpp 生效)
    // - 不能改由 IO 端点注册: 端点经会话总线 (session->bus) 发布规则事件, 而本
    //   中间件订阅的是 agent 全局总线 (agentContext->bus), 事件不会到达, 表现为
    //   "勾选记住后下次访问仍反复询问"
    // - 规则表按根共享: 任一会话记住的选择对同一根下的所有会话生效
    // - 批量询问时给每个目标各注册一条规则
    if (resp->remember) {
        for (const auto& target : targets) {
            if (target.empty()) {
                continue;
            }
            setFilesystemPermission(
                target,
                allow ? PermissionOperator::ALLOW : PermissionOperator::DENY,
                scope
            );
            XX_LOGI(
                "Permission: remembered {} rule for {} (index={})",
                allow ? "ALLOW" : "DENY",
                target,
                scope
            );
        }
    }
    // 选择启用"完全授权所有权限"并确认允许后, 把根默认授权策略切成 allow,
    // 后续不再询问权限 (配置文件中拒绝的路径仍保持拒绝)
    if (resp->allowAll && allow) {
        setRootAccessPolicy(agentxx::base::AccessPolicy::Allow);
        XX_LOGI("Permission: root access policy set to allow (config denied paths remain denied)");
    }
    co_return allow;
}

asio::awaitable<std::vector<PathDecision>> PermissionMiddlewareHandle::askPathPermissions(
    std::string_view                toolName,
    std::string_view                sessionId,
    size_t                          scope,
    std::string_view                category,
    std::string_view                argumentsJson,
    const std::vector<std::string>& paths
) {
    std::vector<PathDecision> decisions;
    decisions.reserve(paths.size());
    std::vector<std::string> askTargets;
    std::vector<size_t>      askIndexes;
    std::unordered_map<std::string, size_t> askSeen;
    for (const auto& raw : paths) {
        const auto normalized = normalizePermissionPath(raw, sessionId);
        if (normalized.empty()) {
            // 无法规范化: 不按已批准处理
            decisions.push_back(PathDecision::Deny);
            continue;
        }
        const auto decision = decideTarget(normalized, scope, sessionId);
        decisions.push_back(decision);
        if (decision != PathDecision::Ask) {
            continue;
        }
        // 同一条路径只进一次询问 (重复条目共用一次回答)
        if (askSeen.emplace(normalized, askTargets.size()).second) {
            askTargets.push_back(normalized);
        }
        askIndexes.push_back(decisions.size() - 1);
    }
    if (askTargets.empty()) {
        co_return decisions;
    }
    // 未获批准的路径合并成一次询问; 拒绝或问不到人时这些都按拒绝返回
    const bool allowed = co_await requestPermissionForTargets(
        toolName,
        sessionId,
        scope,
        category,
        argumentsJson,
        askTargets
    );
    for (const auto index : askIndexes) {
        decisions[index] = allowed ? PathDecision::Allow : PathDecision::Deny;
    }
    co_return decisions;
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

    // 1. 订阅会话隔离设置事件 (EventSetSessionIsolation)
    // - 发布方: agentxx_git_worktree (工具, 经 ctx->bus 即本总线发布)
    // - 注意: 文件系统规则 ("记住本次选择"/白黑名单) 不经总线注入 —— 记住选择由
    //   询问应答 (RespPermission.remember) 在 [requestPermissionForTargets] 内直接
    //   注册, 配置规则由 BaseAgent 启动时直接注册; 二者都在本中间件内完成, 无需事件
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

    // 2. 订阅会话隔离清除事件 (EventClearSessionIsolation)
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
