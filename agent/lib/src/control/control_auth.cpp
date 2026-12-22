#include "agentxx/control/control_auth.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "agentxx/util/settings_db.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace control {

namespace {

/// 令牌表在设置库里的键
constexpr std::string_view kTokenStoreKey = "control.peer.tokens";

std::string normalizeScope(std::string_view scope) {
    if (scope == "read" || scope == "chat" || scope == "full") {
        return std::string{scope};
    }
    return "chat";
}

} // namespace

std::string_view authKindName(AuthKind kind) {
    switch (kind) {
        case AuthKind::Local:
            return "local";
        case AuthKind::LocalToken:
            return "localToken";
        case AuthKind::Password:
            return "password";
        case AuthKind::RemoteToken:
            return "token";
        case AuthKind::Denied:
            break;
    }
    return "denied";
}

// ---------------------------------------------------------------------------
// RemoteTokenStore
// ---------------------------------------------------------------------------

void RemoteTokenStore::attach(std::shared_ptr<util::SettingsDb> db) {
    std::lock_guard<std::mutex> lock(mutex_);
    db_         = std::move(db);
    loaded_     = false;
    loadFailed_ = false;
    tokens_.clear();
}

bool RemoteTokenStore::ensureLoaded() const {
    if (loaded_) {
        return !loadFailed_;
    }
    loaded_     = true;
    loadFailed_ = false;
    tokens_.clear();
    if (!db_) {
        return true;
    }
    const auto text = db_->get(kTokenStoreKey);
    if (!text.has_value() || text->empty()) {
        return true;
    }
    auto parsed = parseJsonSafe(*text);
    if (!parsed.is_array()) {
        // 库里的内容坏了: 不当成空表覆盖写回, 读写都按失败处理
        loadFailed_ = true;
        XX_LOGW("[control] remote token table is not a JSON array, ignored");
        return false;
    }
    for (const auto& item : parsed) {
        if (!item.is_object()) {
            continue;
        }
        RemoteToken token;
        token.id         = item.value("id", std::string{});
        token.name       = item.value("name", std::string{});
        token.scope      = normalizeScope(item.value("scope", std::string{"chat"}));
        token.token      = item.value("token", std::string{});
        token.issuedAtMs = item.value("issuedAtMs", int64_t{0});
        if (!token.id.empty() && !token.token.empty()) {
            tokens_.push_back(std::move(token));
        }
    }
    return true;
}

bool RemoteTokenStore::persist() const {
    if (!db_) {
        return true;
    }
    utilxx_base::Json array = utilxx_base::Json::array();
    for (const auto& token : tokens_) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["id"]             = token.id;
        item["name"]           = token.name;
        item["scope"]          = token.scope;
        item["token"]          = token.token;
        item["issuedAtMs"]     = token.issuedAtMs;
        array.push_back(std::move(item));
    }
    if (!db_->set(kTokenStoreKey, array.dump())) {
        XX_LOGW("[control] failed to persist remote token table");
        return false;
    }
    return true;
}

std::vector<RemoteToken> RemoteTokenStore::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureLoaded()) {
        return {};
    }
    return tokens_;
}

std::optional<RemoteToken> RemoteTokenStore::findByToken(std::string_view token) const {
    if (token.empty()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureLoaded()) {
        return std::nullopt;
    }
    for (const auto& item : tokens_) {
        if (item.token == token) {
            return item;
        }
    }
    return std::nullopt;
}

RemoteToken RemoteTokenStore::issue(std::string_view name, std::string_view scope) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureLoaded()) {
        return {};
    }
    RemoteToken token;
    token.id         = "tk-" + generateHexToken(4);
    token.name       = std::string{name};
    if (token.name.empty()) {
        token.name = token.id;
    }
    token.scope      = normalizeScope(scope);
    token.token      = generateHexToken(kLocalTokenBytes);
    token.issuedAtMs = nowUnixMs();
    tokens_.push_back(token);
    if (!persist()) {
        tokens_.pop_back();
        return {};
    }
    return token;
}

bool RemoteTokenStore::revoke(std::string_view id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureLoaded()) {
        return false;
    }
    auto it = std::remove_if(tokens_.begin(), tokens_.end(), [&](const RemoteToken& token) {
        return token.id == id;
    });
    if (it == tokens_.end()) {
        return false;
    }
    const auto removed = *it;
    tokens_.erase(it, tokens_.end());
    if (!persist()) {
        tokens_.push_back(removed);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// ControlAuth
// ---------------------------------------------------------------------------

ControlAuth::ControlAuth() = default;

void ControlAuth::setLocalToken(std::string token) {
    std::lock_guard<std::mutex> lock(mutex_);
    localToken_ = std::move(token);
}

void ControlAuth::setPassword(std::string password) {
    std::lock_guard<std::mutex> lock(mutex_);
    password_ = std::move(password);
}

void ControlAuth::setTokenStore(std::shared_ptr<RemoteTokenStore> store) {
    std::lock_guard<std::mutex> lock(mutex_);
    tokenStore_ = std::move(store);
}

AuthResult ControlAuth::authorize(const AuthRequest& request) const {
    AuthResult result;
    if (request.local) {
        result.ok   = true;
        result.kind = AuthKind::Local;
        return result;
    }

    std::string localToken;
    std::string password;
    std::shared_ptr<RemoteTokenStore> store;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        localToken = localToken_;
        password   = password_;
        store      = tokenStore_;
    }

    if (!request.credential.empty()) {
        if (!localToken.empty() && request.credential == localToken) {
            result.ok   = true;
            result.kind = AuthKind::LocalToken;
            return result;
        }
        if (!password.empty() && request.credential == password) {
            result.ok   = true;
            result.kind = AuthKind::Password;
            return result;
        }
        if (store) {
            if (auto token = store->findByToken(request.credential); token.has_value()) {
                if (scopeAllows(token->scope, request.safety)) {
                    result.ok      = true;
                    result.kind    = AuthKind::RemoteToken;
                    result.tokenId = token->id;
                    result.scope   = token->scope;
                    return result;
                }
                // 令牌有效但范围不够: 归到"权限不足", 与"没有令牌"区分开
                result.reason = "scopeInsufficient";
                return result;
            }
        }
        result.reason = "badToken";
        return result;
    }

    // 没带凭据: 有界面才能问, 没界面直接拒
    result.reason = request.allowAsk ? "askDenied" : "askUnavailable";
    return result;
}

bool ControlAuth::scopeAllows(std::string_view scope, CommandSafety safety) {
    if (safety == CommandSafety::Local) {
        // `local` 命令只接受本机来源, 与令牌范围无关
        return false;
    }
    if (scope == "full" || scope == "chat") {
        return true;
    }
    if (scope == "read") {
        // read 只管只读命令: 非只读命令由调用方按命令名另外拒绝
        return safety == CommandSafety::RemoteSafe;
    }
    return false;
}

bool ControlAuth::allowRateLimited(
    std::string_view key,
    int              limitPerMinute,
    int64_t*         retryAfterMs
) {
    if (limitPerMinute <= 0) {
        return true;
    }
    const auto now    = std::chrono::steady_clock::now();
    const auto window = std::chrono::seconds{60};
    std::lock_guard<std::mutex> lock(mutex_);
    auto&                       hits = rateLimit_[std::string{key}];
    while (!hits.empty() && now - hits.front() > window) {
        hits.erase(hits.begin());
    }
    if (static_cast<int>(hits.size()) >= limitPerMinute) {
        if (retryAfterMs != nullptr) {
            const auto oldest = hits.front();
            const auto wait   = window - (now - oldest);
            *retryAfterMs     = std::chrono::duration_cast<std::chrono::milliseconds>(wait).count();
            if (*retryAfterMs < 0) {
                *retryAfterMs = 1000;
            }
        }
        return false;
    }
    hits.push_back(now);
    return true;
}

void ControlAuth::pruneRateLimit() {
    const auto now    = std::chrono::steady_clock::now();
    const auto window = std::chrono::seconds{60};
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = rateLimit_.begin(); it != rateLimit_.end();) {
        auto& hits = it->second;
        while (!hits.empty() && now - hits.front() > window) {
            hits.erase(hits.begin());
        }
        if (hits.empty()) {
            it = rateLimit_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace control
} // namespace agentxx
