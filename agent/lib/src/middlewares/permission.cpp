#include "agentxx/middlewares/permission.h"

#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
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

namespace {

/// 受检策略模块与完全授权状态核对（中等）
/// - 完全授权开着时，模块里要记着来源询问编号（`set_full_auth_needs_source`）
void verifyPolicyFullAuth(const verify::PolicyModule& mod, bool productFullAuth, std::string_view when) {
    if constexpr (verify::kRuntimeChecks) {
        if (mod.full_auth() != productFullAuth) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                std::string{when},
                fmt::format("fullAuth model={} product={}", mod.full_auth(), productFullAuth)
            );
        }
        if (productFullAuth && !mod.resolved_ask().has_value()) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                std::string{when},
                "fullAuth without resolvedAsk in model"
            );
        }
    }
}

/// 受检策略模块与一次判定核对（中等）
/// - 判定成立时绑定当前策略代次（`decide_binds_generation`）
void verifyPolicyDecision(const verify::PolicyModule& mod, verify::Code code, std::string_view when) {
    if constexpr (verify::kRuntimeChecks) {
        if (code != verify::Code::Ok) {
            return;
        }
        if (!mod.has_decision() || mod.decision_generation() != mod.policy_generation()) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "policy model record",
                std::string{when},
                fmt::format(
                    "decide: hasDecision={} decisionGen={} policyGen={}",
                    mod.has_decision(),
                    mod.decision_generation(),
                    mod.policy_generation()
                )
            );
        }
    }
}

} // namespace

void PermissionMiddlewareHandle::setFullAuthorized(bool authorized) noexcept {
    if (isFullAuthorized() == authorized) {
        return;
    }
    if (authorized) {
        // 完全授权保留，但置位要有来源：记下一次已处理的询问，再打开
        const uint64_t source = ++nextAskSource_;
        (void)policy_.resolve_ask(source);
        (void)policy_.set_full_auth(source);
    } else {
        // 随时可以关
        (void)policy_.disable_full_auth();
    }
    verifyPolicyFullAuth(policy_, authorized, authorized ? "set_full_auth" : "disable_full_auth");
    // 状态变更广播: 会话运行时 (SessionRuntime) 订阅本事件后向所有
    // 已连接客户端广播 WirePermissionState, 使多端界面的授权按钮保持一致
    // - 来源两条: 权限询问卡片勾选"完全授权所有权限", 客户端 (TUI) 切换请求
    auto bus = registeredBus_.lock();
    if (!bus) {
        return;
    }
    asio::co_spawn(
        bus->executor(),
        [bus, authorized]() -> asio::awaitable<void> {
            co_await bus->publish<events::EventPermissionFullAuthChanged>(
                events::Topic::PermissionFullAuth,
                events::EventPermissionFullAuthChanged{.fullAuth = authorized}
            );
            co_return;
        },
        asio::detached
    );
}

namespace {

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
    sessionIsolations_.insert_or_assign(std::string{sessionId}, std::move(isolation));
}

void PermissionMiddlewareHandle::clearSessionIsolation(std::string_view sessionId) {
    sessionIsolations_.erase(std::string(sessionId));
}

const SessionFsIsolation* PermissionMiddlewareHandle::sessionIsolation(std::string_view sessionId
) const {
    auto it = sessionIsolations_.find(std::string(sessionId));
    return it == sessionIsolations_.end() ? nullptr : &it->second;
}

PermissionMiddlewareHandle::PermissionMiddlewareHandle(
    std::weak_ptr<agentxx::agent::AgentContext> in_agentContext
) :
    BaseMiddlewareHandle<PermissionMiddlewareState>("PermissionMiddlewareHandle", in_agentContext) {
}

void PermissionMiddlewareHandle::verifyPolicyMode(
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

void PermissionMiddlewareHandle::selectPolicyMode(uint32_t modeId, bool requiresAsk) {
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

void PermissionMiddlewareHandle::applyPermissionMode(agentxx::agent::PermissionMode mode) {
    const uint32_t modeId = policyModeId(mode);
    const bool     requiresAsk
        = (mode == agentxx::agent::PermissionMode::Ask || mode == agentxx::agent::PermissionMode::AllAsk);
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

void PermissionMiddlewareHandle::setFilesystemPermission(
    std::string_view   path,
    PermissionOperator op,
    size_t             index
) {
    assert(index == 0 || index == 1);
    const auto norm = normalizePermissionPath(path);
    filesystemPermission.add(
        norm,
        static_cast<int>(index),
        std::make_shared<PermissionOperator>(op)
    );
    // 记录注册历史: 派生权限相同的子代理时按原顺序重放
    // (后注册覆盖先注册的语义保持一致)
    if (!norm.empty()) {
        ruleHistory_.push_back(RuleRecord{.path = norm, .op = op, .index = index});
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
}

void PermissionMiddlewareHandle::inheritRuntimeStateFrom(
    const PermissionMiddlewareHandle& parent,
    std::string_view                  parentSessionId,
    std::string_view                  childSessionId
) {
    // 规则历史: 按原注册顺序重放 (含配置规则与"记住本次选择"注册的规则);
    // 同时记进自己的注册历史, 让嵌套委派的下一层能继续沿同一份规则继承
    for (const auto& rule : parent.ruleHistory_) {
        filesystemPermission.add(
            rule.path,
            static_cast<int>(rule.index),
            std::make_shared<PermissionOperator>(rule.op)
        );
        ruleHistory_.push_back(rule);
    }
    // 配置拒绝路径: 同时补进拒绝表和常规规则表 (与 addConfigDenyPath 一致)
    for (const auto& path : parent.configDenyPaths_) {
        if (std::find(configDenyPaths_.begin(), configDenyPaths_.end(), path)
            == configDenyPaths_.end()) {
            configDenyPaths_.push_back(path);
        }
        configDenyPermission_.add(
            path,
            static_cast<int>(FilesystemPermissionREAD),
            std::make_shared<PermissionOperator>(PermissionOperator::DENY)
        );
        configDenyPermission_.add(
            path,
            static_cast<int>(FilesystemPermissionWRITE),
            std::make_shared<PermissionOperator>(PermissionOperator::DENY)
        );
        filesystemPermission.add(
            path,
            static_cast<int>(FilesystemPermissionREAD),
            std::make_shared<PermissionOperator>(PermissionOperator::DENY)
        );
        filesystemPermission.add(
            path,
            static_cast<int>(FilesystemPermissionWRITE),
            std::make_shared<PermissionOperator>(PermissionOperator::DENY)
        );
    }
    // 未命中规则时的默认动作: 与父代理保持一致
    noRuleOperator = parent.noRuleOperator;
    // 权限模式: 父代理当前用的那个模式也在自己的策略模块里登记并切过去
    // (内置模式 0 是模块的初始状态，不需要登记)
    {
        const uint32_t parentMode = parent.policy_.current_mode();
        const auto*    parentSlot = parent.policy_.find_mode(parentMode);
        if (parentSlot != nullptr && parentMode != verify::PolicyModule::kBuiltinRulesMode) {
            selectPolicyMode(parentMode, parentSlot->requiresAsk);
        }
    }
    // 规则表已重放：推进策略代次
    (void)policy_.remember_rule();
    // 完全授权状态: 父代理打开时用自己的询问来源重新置位（不走 setFullAuthorized，
    // 入口会向总线发布状态变更，子代理的授权状态不由客户端界面观察）
    if (parent.isFullAuthorized()) {
        const uint64_t source = ++nextAskSource_;
        (void)policy_.resolve_ask(source);
        (void)policy_.set_full_auth(source);
    }
    // worktree 会话隔离边界: 父会话的隔离复制给子会话 id
    if (auto it = parent.sessionIsolations_.find(std::string{parentSessionId});
        it != parent.sessionIsolations_.end()) {
        sessionIsolations_.insert_or_assign(std::string{childSessionId}, it->second);
    }
}

void PermissionMiddlewareHandle::addConfigDenyPath(std::string_view path) {
    if (path.empty()) {
        return;
    }
    const auto norm = normalizePermissionPath(path);
    if (norm.empty()) {
        return;
    }
    // 记录进配置拒绝路径表: 派生权限相同的子代理时补上 (保持不同于可被覆盖的规则)
    if (std::find(configDenyPaths_.begin(), configDenyPaths_.end(), norm)
        == configDenyPaths_.end()) {
        configDenyPaths_.push_back(norm);
    }
    configDenyPermission_.add(
        norm,
        static_cast<int>(FilesystemPermissionREAD),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    configDenyPermission_.add(
        norm,
        static_cast<int>(FilesystemPermissionWRITE),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    // 同时注册到常规 filesystemPermission 规则表 (保持统一)
    filesystemPermission.add(
        norm,
        static_cast<int>(FilesystemPermissionREAD),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
    filesystemPermission.add(
        norm,
        static_cast<int>(FilesystemPermissionWRITE),
        std::make_shared<PermissionOperator>(PermissionOperator::DENY)
    );
}

bool PermissionMiddlewareHandle::isConfigDenied(std::string_view path, size_t index) const {
    if (index >= 2 || path.empty()) {
        return false;
    }
    std::string re_path;
    auto        handle = const_cast<XXRouter<PermissionOperator, 2>&>(configDenyPermission_)
                      .get(std::string{path}, static_cast<int>(index), re_path, true);
    return handle != nullptr && *handle == PermissionOperator::DENY;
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
            if constexpr (verify::kRuntimeChecks) {
                const auto decision = policy_.decide(verify::PolicyVerdict::Allow);
                verify::checkf(
                    verify::CheckLevel::Low,
                    "policy model decide",
                    decision.code,
                    "tool={}",
                    toolName
                );
                verifyPolicyDecision(policy_, decision.code, toolName);
                if (decision.code == verify::Code::Ok) {
                    // 记下这次判定绑定的代次（授权派发前核对用）
                    decisionGenBySession_.insert_or_assign(
                        args.value("sessionId", std::string{}),
                        policy_.decision_generation()
                    );
                }
            }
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
    if constexpr (verify::kRuntimeChecks) {
        const auto decision = policy_.decide(verify::PolicyVerdict::Allow);
        verify::checkf(
            verify::CheckLevel::Low,
            "policy model decide",
            decision.code,
            "tool={}",
            toolName
        );
        verifyPolicyDecision(policy_, decision.code, toolName);
        if (decision.code == verify::Code::Ok) {
            // 记下这次判定绑定的代次（授权派发前核对用）
            decisionGenBySession_.insert_or_assign(sessionId, policy_.decision_generation());
        }
    }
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
        switch (noRuleOperator) {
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

PermissionDecision PermissionMiddlewareHandle::explainTargetRaw(
    std::string_view path,
    size_t           index,
    std::string_view sessionId
) const {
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
    if (index == FilesystemPermissionWRITE && !insideWorktree) {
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

    // 配置文件显式拒绝的路径: 无论后续是否完全授权, 始终保持拒绝且不询问
    if (isConfigDenied(path, index)) {
        XX_LOGD("Permission: path '{}' matches config deny rule, denied", path);
        out.decision = PathDecision::Deny;
        out.reason   = PermissionReason::ConfigDeny;
        return out;
    }

    // 若用户已完全授权所有权限: 允许任意权限访问, 不再询问
    if (isFullAuthorized()) {
        out.decision = PathDecision::Allow;
        out.reason   = PermissionReason::FullAuth;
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
                return out;
        }
    }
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
            return out;
    }
    out.decision = PathDecision::Allow;
    out.reason   = PermissionReason::NoRuleDefault;
    return out;
}

PermissionDecision PermissionMiddlewareHandle::explainTarget(
    std::string_view path,
    size_t           index,
    std::string_view sessionId
) const {
    auto decision = explainTargetRaw(path, index, sessionId);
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
        // 模块的路径判定顺序: 被拒目录 → 根外拒绝 → 解析结果不一致要求批准 → 放行
        // - 被拒目录: 配置显式拒绝的路径，或工作区隔离下对主检出的写操作（产品一定判拒绝）
        // - 根: 会话生效工作目录；产品只按词法规范化路径判定、不解析符号链接，
        //   所以「解析结果一致」恒为真
        // - 产品的规则表与模式允许放行工作目录之外的路径，模块的「根外」在这些规则之前
        //   生效，所以只核对两种能对上的情形：被拒目录必须拒绝；根内且没被拒的路径放行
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
        const auto verdict = policy_.check_path(blocked, inRoot, true);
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
        case PermissionReason::FullAuth:
            return "allowed by full authorization";
        case PermissionReason::Rule:
            return "matched a registered permission rule";
        case PermissionReason::NoRuleDefault:
            return "no rule matched, using the configured default";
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
            .agentName = ctxPtr->agentConfig ? ctxPtr->agentConfig->agentName : std::string{},
            .sessionId = std::move(sessionId),
            .toolName  = std::string{toolName},
            // 分类文本: 工具声明的优先级高于按作用域生成的默认值
            .category      = std::string{category.empty() ? defaultCategory(index) : category},
            .target        = target,
            .argumentsJson = args.dump(),
        },
        std::chrono::milliseconds{0} // 0 = 不限制
    );
    if (!resp.has_value()) {
        noteAsk(verify::AskOutcome::Unavailable);
        co_return false; // 无 prompter, 拒绝
    }
    const bool allow = resp->decision == events::RespPermission::Decision::Allow;
    noteAsk(allow ? verify::AskOutcome::AllowedOnce : verify::AskOutcome::Rejected);
    // 记住本次选择: 应答者只回传用户意图 (RespPermission.remember), 规则表归本
    // 中间件所有, 因此在此注册 —— 目录规则按最长前缀匹配自动覆盖其全部子目录与
    // 文件 (如 /data/proj 的规则对 /data/proj/src/main.cpp 生效)
    // - 不能改由 IO 端点注册: 端点经会话总线 (session->bus) 发布规则事件, 而本
    //   中间件订阅的是 agent 全局总线 (agentContext->bus), 事件不会到达, 表现为
    //   "勾选记住后下次访问仍反复询问"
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
    // 选择启用"完全授权所有权限"并确认允许后, 切换为全授权状态,
    // 后续不再询问权限, 允许任意权限访问 (配置文件中拒绝的路径仍然保持拒绝)
    if (resp->fullAuth && allow) {
        setFullAuthorized(true);
        XX_LOGI("Permission: fully authorized all permissions (config denied paths remain denied)");
    }
    co_return allow;
}

asio::awaitable<void> PermissionMiddlewareHandle::onToolcallArgsAfterApprovalFunc(
    const neograph::graph::NodeInput& /*in*/,
    std::string_view toolName,
    utilxx_base::Json& args
) {
    if constexpr (verify::kRuntimeChecks) {
        // 授权派发前核对判定代次: 判定之后策略（规则、模式、完全授权）不能变过
        // - 代次在判定时记下（见 checkToolPermission），之后任何变化都让它过期
        // - 没经过权限判定的工具（没声明权限）不核对
        const auto sessionId = args.value("sessionId", std::string{});
        const auto it        = decisionGenBySession_.find(sessionId);
        if (it != decisionGenBySession_.end()) {
            verify::checkf(
                verify::CheckLevel::Low,
                "policy model check_decision",
                policy_.check_decision(it->second),
                "tool={} session={}",
                toolName,
                sessionId
            );
        }
    }
    co_return;
}

PermissionMiddlewareHandle::~PermissionMiddlewareHandle() {
    if constexpr (verify::kRuntimeChecks) {
        if (registeredModeId_ != 0) {
            // 中间件销毁时撤销自己登记的模式（登记与撤销成对）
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
