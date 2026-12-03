#include "agentxx/store/value_store.h"

#include "agentxx/agent/session_store.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/path_sanitize.h"
#include "utilxx_base/string_util.h"
#include <filesystem>
#include <stdexcept>

namespace agentxx {
namespace store {

namespace fs = std::filesystem;

namespace {

/// 命名空间与作用域拼成的状态键 (`session:<id>|call`)
std::string stateKeyOf(const StoreScope& scope, StoreNamespace ns) {
    std::string key;
    key.reserve(scope.id.size() + 24);
    key += toText(scope.kind);
    key += ':';
    key += scope.id;
    key += '|';
    key += toText(ns);
    return key;
}

/// agent id -> 库文件名 (与库内其它按 id 建目录/文件的地方同一套清洗规则)
std::string storePathSegment(std::string_view id) {
    std::string seg = utilxx_base::sanitizeFsSegment(id);
    if (seg.empty()) {
        seg = "default";
    }
    seg = utilxx_base::truncateFsSegmentWithHash(seg, 96, id);
    if (utilxx_base::isWindowsReservedName(seg)) {
        seg.insert(0, "agent_");
    }
    return seg;
}

/// 库文件的 `store` 表结构 (与 `SessionStore` 的会话库一致; 幂等)
constexpr const char* kStoreSchema = R"sql(
CREATE TABLE IF NOT EXISTS store (
    ns    TEXT    NOT NULL,
    id    INTEGER NOT NULL,
    value TEXT    NOT NULL,
    PRIMARY KEY (ns, id)
);
)sql";

} // namespace

SqliteStore::SqliteStore(std::string path) : path_(std::move(path)) {}

bool SqliteStore::ensureOpenLocked() {
    if (db_) {
        return true;
    }
    if (openTried_) {
        return false;
    }
    openTried_ = true;
    if (path_.empty()) {
        return false;
    }
    auto db = std::make_unique<agentxx::util::SqliteDb>();
    try {
        const auto path = utilxx_base::utf8ToPath(path_);
        if (path.has_parent_path()) {
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            if (ec) {
                XX_LOGW(
                    "Share store: create directory {} failed: {} (falling back to memory)",
                    path.parent_path().string(),
                    ec.message()
                );
                return false;
            }
        }
        db->open(path_);
        db->exec(kStoreSchema);
    } catch (const std::exception& e) {
        // 打不开就退回内存: 共享存储只是省内存的优化, 不能让一次写库失败打断轮次
        XX_LOGW("Share store: open {} failed: {} (falling back to memory)", path_, e.what());
        return false;
    }
    db_ = std::move(db);
    return true;
}

std::optional<std::string> SqliteStore::get(std::string_view ns, size_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureOpenLocked()) {
        return std::nullopt;
    }
    return agentxx::util::catchError<std::optional<std::string>>(
        [&]() -> std::optional<std::string> {
            auto stmt = db_->prepare("SELECT value FROM store WHERE ns = ? AND id = ?");
            stmt.bindText(1, ns);
            stmt.bindInt64(2, static_cast<int64_t>(id));
            if (stmt.step()) {
                return stmt.columnText(0);
            }
            return std::nullopt;
        },
        [&](std::string errmsg) -> std::optional<std::string> {
            XX_LOGE("Share store: read {} (ns={}, id={}) failed: {}", path_, ns, id, errmsg);
            return std::nullopt;
        }
    );
}

bool SqliteStore::put(std::string_view ns, size_t id, std::string_view value) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureOpenLocked()) {
        return false;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            auto stmt = db_->prepare("INSERT INTO store(ns, id, value) VALUES (?, ?, ?) "
                                     "ON CONFLICT(ns, id) DO UPDATE SET value = excluded.value");
            stmt.bindText(1, ns);
            stmt.bindInt64(2, static_cast<int64_t>(id));
            stmt.bindText(3, value);
            stmt.step();
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGE("Share store: write {} (ns={}, id={}) failed: {}", path_, ns, id, errmsg);
            return false;
        }
    );
}

size_t SqliteStore::lastId(std::string_view ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureOpenLocked()) {
        return 0;
    }
    return agentxx::util::catchError<size_t>(
        [&]() -> size_t {
            auto stmt = db_->prepare("SELECT COALESCE(MAX(id), 0) FROM store WHERE ns = ?");
            stmt.bindText(1, ns);
            if (stmt.step()) {
                const auto maxId = stmt.columnInt64(0);
                return maxId > 0 ? static_cast<size_t>(maxId) : size_t{0};
            }
            return 0;
        },
        [&](std::string errmsg) -> size_t {
            XX_LOGE("Share store: read last id of {} (ns={}) failed: {}", path_, ns, errmsg);
            return 0;
        }
    );
}

StoreRegistry::StoreRegistry(std::string dataDir) : dataDir_(std::move(dataDir)) {}

std::shared_ptr<SqliteStore> StoreRegistry::hostStore() {
    if (dataDir_.empty()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!host_) {
        host_ = std::make_shared<SqliteStore>(
            (fs::path{utilxx_base::utf8ToPath(dataDir_)} / "sqlite" / "store" / "host.db").string()
        );
    }
    return host_;
}

std::shared_ptr<SqliteStore> StoreRegistry::agentStore(std::string_view agentId) {
    if (dataDir_.empty()) {
        return nullptr;
    }
    const std::string key{agentId};
    std::lock_guard   lock(mutex_);
    if (auto it = agent_.find(key); it != agent_.end()) {
        return it->second;
    }
    auto store = std::make_shared<SqliteStore>(
        (fs::path{utilxx_base::utf8ToPath(dataDir_)} / "sqlite" / "store" / "agent"
         / (storePathSegment(key) + ".db"))
            .string()
    );
    agent_.emplace(key, store);
    return store;
}

ValueStore::ValueStore(
    std::shared_ptr<StoreRegistry>                registry,
    std::shared_ptr<agentxx::agent::SessionStore> sessionStore,
    std::string                                   agentId
) :
    registry_(std::move(registry)),
    sessionStore_(std::move(sessionStore)),
    agentId_(std::move(agentId)) {}

std::string ValueStore::sessionIdOf(const StoreScope& scope) const {
    if (scope.kind != StoreScope::Kind::Session) {
        return {};
    }
    return scope.id;
}

std::string ValueStore::agentIdOf(const StoreScope& scope) const {
    if (scope.kind != StoreScope::Kind::Agent) {
        return {};
    }
    return scope.id.empty() ? agentId_ : scope.id;
}

std::shared_ptr<SqliteStore> ValueStore::fileStoreFor(const StoreScope& scope) const {
    if (!registry_) {
        return nullptr;
    }
    switch (scope.kind) {
        case StoreScope::Kind::Session:
            // 会话作用域由会话库承担
            return nullptr;
        case StoreScope::Kind::Agent:
            return registry_->agentStore(agentIdOf(scope));
        case StoreScope::Kind::Host:
            return registry_->hostStore();
    }
    return nullptr;
}

std::shared_ptr<NamespaceState> ValueStore::stateFor(const StoreScope& scope, StoreNamespace ns) {
    auto key = stateKeyOf(scope, ns);
    std::lock_guard<std::mutex> lock(statesMutex_);
    auto                        it = states_.find(key);
    if (it != states_.end()) {
        return it->second;
    }
    auto state = std::make_shared<NamespaceState>();
    states_.emplace(std::move(key), state);
    return state;
}

void ValueStore::loadLastIdLocked(
    const StoreScope& scope,
    StoreNamespace    ns,
    NamespaceState&   state
) {
    if (state.loaded) {
        return;
    }
    state.loaded = true;
    const auto nsText = toText(ns);
    switch (scope.kind) {
        case StoreScope::Kind::Session: {
            const auto sid = sessionIdOf(scope);
            if (sessionStore_ && !sid.empty()) {
                state.lastId = sessionStore_->shareStoreLastId(sid, nsText);
            }
            break;
        }
        case StoreScope::Kind::Agent:
        case StoreScope::Kind::Host:
            if (auto file = fileStoreFor(scope); file) {
                state.lastId = file->lastId(nsText);
            }
            break;
    }
}

void ValueStore::checkIdLocked(
    NamespaceState&   state,
    const StoreScope& scope,
    StoreNamespace    ns,
    size_t            id
) const {
    if (0 != id && id <= state.lastId) {
        return;
    }
    XX_LOGD(
        "ValueStore: id out of range (scope={}:{}, ns={}, id={}, max={})",
        toText(scope.kind),
        scope.id,
        toText(ns),
        id,
        state.lastId
    );
    throw std::invalid_argument{fmt::format(
        "Share store id({}) is out of range, max allocated id is {}",
        id,
        state.lastId
    )};
}

std::optional<std::string>
    ValueStore::readBackend(const StoreScope& scope, StoreNamespace ns, size_t id) const {
    const auto nsText = toText(ns);
    switch (scope.kind) {
        case StoreScope::Kind::Session: {
            const auto sid = sessionIdOf(scope);
            if (sessionStore_ && !sid.empty()) {
                return sessionStore_->getShareStoreItem(sid, nsText, id);
            }
            return std::nullopt;
        }
        case StoreScope::Kind::Agent:
        case StoreScope::Kind::Host:
            if (auto file = fileStoreFor(scope); file) {
                return file->get(nsText, id);
            }
            return std::nullopt;
    }
    return std::nullopt;
}

ValueStore::WriteResult ValueStore::writeBackend(
    const StoreScope& scope,
    StoreNamespace    ns,
    size_t            id,
    std::string_view  value
) const {
    const auto nsText = toText(ns);
    switch (scope.kind) {
        case StoreScope::Kind::Session: {
            const auto sid = sessionIdOf(scope);
            if (sessionStore_ && !sid.empty()) {
                sessionStore_->setShareStoreItem(sid, nsText, id, value);
                return WriteResult::Ok;
            }
            return WriteResult::NoBackend;
        }
        case StoreScope::Kind::Agent:
        case StoreScope::Kind::Host:
            if (auto file = fileStoreFor(scope); file) {
                return file->put(nsText, id, value) ? WriteResult::Ok : WriteResult::Failed;
            }
            return WriteResult::NoBackend;
    }
    return WriteResult::NoBackend;
}

std::optional<std::string>
    ValueStore::get(const StoreScope& scope, StoreNamespace ns, size_t id) {
    auto            state = stateFor(scope, ns);
    std::lock_guard lock(state->mutex);
    loadLastIdLocked(scope, ns, *state);
    checkIdLocked(*state, scope, ns, id);
    if (auto cached = state->recent.get(id); cached.has_value()) {
        return cached;
    }
    // 写库失败的内容只存在内存副本里, 先查它 (它比库里的更新)
    if (auto it = state->memoryOnly.find(id); it != state->memoryOnly.end()) {
        return it->second;
    }
    auto value = readBackend(scope, ns, id);
    if (value.has_value() && value->size() <= kRecentMaxValueBytes) {
        state->recent.put(id, *value);
    }
    return value;
}

size_t ValueStore::put(const StoreScope& scope, StoreNamespace ns, std::string_view value) {
    auto            state = stateFor(scope, ns);
    std::lock_guard lock(state->mutex);
    loadLastIdLocked(scope, ns, *state);
    const size_t id = state->lastId + 1;
    state->lastId   = id;
    const auto result = writeBackend(scope, ns, id, value);
    if (result == WriteResult::Ok) {
        state->memoryOnly.erase(id);
    } else {
        state->memoryOnly[id] = std::string{value};
        if (result == WriteResult::Failed) {
            XX_LOGW(
                "ValueStore: write failed, keeping {} bytes in memory (scope={}:{}, ns={}, id={})",
                value.size(),
                toText(scope.kind),
                scope.id,
                toText(ns),
                id
            );
        }
    }
    if (value.size() <= kRecentMaxValueBytes) {
        state->recent.put(id, std::string{value});
    } else {
        // 大值不进缓存: 清掉同 id 的旧缓存, 避免读到替换前的内容
        state->recent.erase(id);
    }
    return id;
}

bool ValueStore::replace(
    const StoreScope& scope,
    StoreNamespace    ns,
    size_t            id,
    std::string_view  value
) {
    auto            state = stateFor(scope, ns);
    std::lock_guard lock(state->mutex);
    loadLastIdLocked(scope, ns, *state);
    checkIdLocked(*state, scope, ns, id);
    const auto result = writeBackend(scope, ns, id, value);
    if (result != WriteResult::Ok) {
        state->memoryOnly[id] = std::string{value};
        if (result == WriteResult::Failed) {
            XX_LOGW(
                "ValueStore: overwrite failed, keeping {} bytes in memory (scope={}:{}, ns={}, "
                "id={})",
                value.size(),
                toText(scope.kind),
                scope.id,
                toText(ns),
                id
            );
        }
    } else {
        state->memoryOnly.erase(id);
    }
    if (value.size() <= kRecentMaxValueBytes) {
        state->recent.put(id, std::string{value});
    } else {
        state->recent.erase(id);
    }
    return result != WriteResult::Failed;
}

size_t ValueStore::lastId(const StoreScope& scope, StoreNamespace ns) {
    auto            state = stateFor(scope, ns);
    std::lock_guard lock(state->mutex);
    loadLastIdLocked(scope, ns, *state);
    return state->lastId;
}

void ValueStore::forgetSession(std::string_view sessionId) {
    if (sessionId.empty()) {
        return;
    }
    std::string prefix = "session:";
    prefix += sessionId;
    prefix += '|';
    std::lock_guard<std::mutex> lock(statesMutex_);
    for (auto it = states_.begin(); it != states_.end();) {
        it = std::string_view{it->first}.starts_with(prefix) ? states_.erase(it) : std::next(it);
    }
}

ValueStore::RecentSnapshot ValueStore::recentSnapshot() const {
    RecentSnapshot                  out;
    std::vector<std::shared_ptr<NamespaceState>> states;
    {
        std::lock_guard<std::mutex> lock(statesMutex_);
        states.reserve(states_.size());
        for (const auto& [_, state] : states_) {
            states.push_back(state);
        }
    }
    for (const auto& state : states) {
        std::lock_guard<std::mutex> lock(state->mutex);
        out.entries += state->recent.size() + state->memoryOnly.size();
        // 缓存条目只按节点开销估算 (LruCache 没有遍历接口, 拿不到内容长度)
        out.bytes += state->recent.size() * 48;
        for (const auto& [_, value] : state->memoryOnly) {
            out.bytes += value.size() + 48;
        }
    }
    return out;
}

} // namespace store
} // namespace agentxx
