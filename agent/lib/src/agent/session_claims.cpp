#include "agentxx/agent/session_claims.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/session_store.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace agentxx {
namespace agent {

namespace {

/// 规范化会话存储根 (比较用): 绝对路径 + 消解符号链接; Windows 统一小写
std::string normalizeStoreRoot(std::string_view root) {
    namespace fs = std::filesystem;
    if (root.empty()) {
        return {};
    }
    std::error_code ec;
    fs::path        path = utilxx_base::utf8ToPath(std::string{root});
    fs::path        abs  = fs::absolute(path, ec);
    if (ec) {
        abs = path;
    }
    ec.clear();
    fs::path canon = fs::weakly_canonical(abs, ec);
    if (ec) {
        canon = abs.lexically_normal();
    }
    std::string out = utilxx_base::pathToUtf8Generic(canon);
    // 去掉末尾分隔符: `weakly_canonical` 会保留输入里的结尾分隔符,
    // 否则 `.../a` 与 `.../a/` 会变成两个不同的键
    while (out.size() > 1 && (out.back() == '/' || out.back() == '\\')) {
        out.pop_back();
    }
#if XX_IS_WIN_D
    // Windows 路径不区分大小写: 统一小写后再比较
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
#endif
    return out;
}

} // namespace

bool SessionClaims::claimStoreRoot(
    AgentContext&    ctx,
    std::string_view agentId,
    std::string_view sessionId
) {
    if (!ctx.sessions || !ctx.sessions->sessionStore) {
        // 没有会话存储 (子代理默认): 不占用存储根, 也就不用比较
        return true;
    }
    const std::string root = normalizeStoreRoot(ctx.sessions->sessionStore->rootDir());
    if (root.empty()) {
        return true;
    }
    const std::string id{agentId.empty() ? std::string_view{"root"} : agentId};
    const std::string scope{sessionId};
    std::lock_guard<std::mutex> lock(storeMutex_);
    auto&                       scopes = storeRoots_[root];
    // 冲突规则:
    // - 新占整根: 与别人在这个根下的任何占用都冲突 (根 agent 会陆续打开根下任意会话)
    // - 新占某个会话: 只与别人占用的同名会话冲突; 同一个存储根下
    //   agent 会话与一次性子代理各占自己的会话 id (与主会话平级存放), 不与
    //   创建者对整根的占用冲突
    for (const auto& [scopeKey, owner] : scopes) {
        if (owner == id) {
            continue;
        }
        if (scope.empty() || scopeKey == scope) {
            XX_LOGE(
                "session store root '{}' (session '{}') is already open by agent '{}', rejecting "
                "agent '{}' opening the same store (one on-disk session can only be written by "
                "one agent)",
                root,
                scopeKey.empty() ? std::string_view{"<whole root>"} : std::string_view{scopeKey},
                owner,
                id
            );
            return false;
        }
    }
    scopes[scope] = id;
    return true;
}

void SessionClaims::releaseStoreRoot(std::string_view agentId) {
    std::lock_guard<std::mutex> lock(storeMutex_);
    for (auto it = storeRoots_.begin(); it != storeRoots_.end();) {
        std::erase_if(it->second, [agentId](const auto& item) {
            return item.second == agentId;
        });
        if (it->second.empty()) {
            it = storeRoots_.erase(it);
        } else {
            ++it;
        }
    }
}

utilxx_base::Json SessionClaims::storeOwnersJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    std::lock_guard<std::mutex> lock(storeMutex_);
    for (const auto& [root, scopes] : storeRoots_) {
        for (const auto& [scope, agentId] : scopes) {
            out[scope.empty() ? root : root + "|" + scope] = agentId;
        }
    }
    return out;
}

bool SessionClaims::claim(
    std::string_view storeRoot,
    std::string_view sessionId,
    std::string_view owner
) {
    if (sessionId.empty()) {
        return false;
    }
    const std::string key = normalizeStoreRoot(storeRoot) + "|" + std::string{sessionId};
    std::lock_guard<std::mutex> lock(sessionMutex_);
    auto                        it = sessionOccupancy_.find(key);
    if (it != sessionOccupancy_.end()) {
        if (it->second == owner) {
            return true; // 同一归属者重复占用: 幂等
        }
        XX_LOGE(
            "SessionClaims::claim: session '{}' (store root '{}') is already owned by '{}', refusing '{}' driving the same session",
            sessionId,
            storeRoot,
            it->second,
            owner
        );
        return false;
    }
    sessionOccupancy_.emplace(key, std::string{owner});
    return true;
}

void SessionClaims::release(
    std::string_view storeRoot,
    std::string_view sessionId,
    std::string_view owner
) {
    if (sessionId.empty()) {
        return;
    }
    const std::string           key = normalizeStoreRoot(storeRoot) + "|" + std::string{sessionId};
    std::lock_guard<std::mutex> lock(sessionMutex_);
    auto                        it = sessionOccupancy_.find(key);
    if (it == sessionOccupancy_.end()) {
        return;
    }
    if (it->second != owner) {
        XX_LOGW(
            "SessionClaims::release: session '{}' belongs to '{}', refusing release by '{}' (guards against releasing someone else's session)",
            sessionId,
            it->second,
            owner
        );
        return;
    }
    sessionOccupancy_.erase(it);
}

utilxx_base::Json SessionClaims::occupancyJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    std::lock_guard<std::mutex> lock(sessionMutex_);
    for (const auto& [key, owner] : sessionOccupancy_) {
        out[key] = owner;
    }
    return out;
}

} // namespace agent
} // namespace agentxx
