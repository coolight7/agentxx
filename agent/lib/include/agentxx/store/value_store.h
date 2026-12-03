#pragma once

#include "agentxx/store/store_types.h"
#include "agentxx/util/sqlite.h"
#include "utilxx_base/lru_cache.h"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {
class SessionStore;
}
} // namespace agentxx

namespace agentxx {
namespace store {

/// 单值超过这个字节数时不放进内存缓存 (大值每次读取直接回库)
inline constexpr size_t kRecentMaxValueBytes = 8 * 1024;
/// 每个 (作用域, 命名空间) 保留的最近条目数
inline constexpr size_t kRecentCapacity = 3;

/// 一个库文件的 `store` 表 (agent 作用域与主程序作用域各一个文件)
///
/// 表结构与会话库一致 (`ns` + `id` 主键), 不保存正文副本以外的元信息。
/// 打开失败 (目录不可建/文件损坏) 时所有操作按"没有后端"处理, 由 [ValueStore]
/// 退回内存, 不打断调用方。
class SqliteStore {
public:
    /// - [path] 库文件路径; 空表示不持久化
    explicit SqliteStore(std::string path);

    /// 读取条目; 后端不可用或条目不存在返回 nullopt
    std::optional<std::string> get(std::string_view ns, size_t id);

    /// 覆盖写入 (id 由调用方分配); `return` false = 后端不可用或写失败
    bool put(std::string_view ns, size_t id, std::string_view value);

    /// 该命名空间已分配 id 的最大值 (没有条目或后端不可用返回 0)
    size_t lastId(std::string_view ns);

    const std::string& path() const noexcept {
        return path_;
    }

private:
    /// 首次使用时打开并建表; 调用方须持 [mutex_]
    bool ensureOpenLocked();

    mutable std::mutex mutex_;
    std::string        path_;
    /// 未打开时为空 (打开失败后不再重试)
    std::unique_ptr<agentxx::util::SqliteDb> db_;
    bool                                     openTried_ = false;
};

/// 进程级存储后端登记: 主程序库一份, 每个 agent 一份库文件
///
/// - 数据目录布局: `{dataDir}/sqlite/store/host.db` 与
///   `{dataDir}/sqlite/store/agent/{agentId}.db`
/// - `dataDir` 为空时 [hostStore] / [agentStore] 返回 nullptr: 调用方退回内存
/// - 获取后端可跨线程调用 (内部加锁, 同一路径只建一个实例)
class StoreRegistry {
public:
    explicit StoreRegistry(std::string dataDir);

    /// agent 作用域的库文件; 无法持久化时返回 nullptr
    std::shared_ptr<SqliteStore> agentStore(std::string_view agentId);

    /// 主程序 (整个进程) 作用域的库文件; 无法持久化时返回 nullptr
    std::shared_ptr<SqliteStore> hostStore();

    const std::string& dataDir() const noexcept {
        return dataDir_;
    }

private:
    std::mutex                                            mutex_;
    std::string                                           dataDir_;
    std::shared_ptr<SqliteStore>                          host_;
    std::map<std::string, std::shared_ptr<SqliteStore>, std::less<>> agent_;
};

/// 一个 (作用域, 命名空间) 的独立状态
struct NamespaceState {
    /// 最近使用的条目 (容量 [kRecentCapacity]); 单值超过 [kRecentMaxValueBytes] 不放入
    utilxx_base::LruCache<size_t, std::string> recent{kRecentCapacity};
    /// 已分配 id 的最大值; 首次访问时从后端读出
    size_t lastId = 0;
    /// 是否已从后端读出过 [lastId]
    bool loaded = false;
    /// 没有可用后端或写库失败时的内存副本
    std::map<size_t, std::string> memoryOnly;
    /// 只保护本命名空间的状态 (不同命名空间之间互不阻塞)
    std::mutex mutex;
};

/// 一个 agent 看到的存储入口
///
/// - 会话作用域写会话库 (`SessionStore`), agent / 主程序作用域写 [StoreRegistry]
///   管理的库文件; 都没有可用后端时退回内存
/// - 读取时 id 必须已被分配 (大于已分配最大值按参数错误抛 std::invalid_argument),
///   条目本身不存在返回 nullopt
/// - 每个 (作用域, 命名空间) 单独一份最近条目缓存, 未命中回库读取
class ValueStore {
public:
    /// - [registry] 进程级后端登记 (可为空 = 只用会话库/内存)
    /// - [sessionStore] 会话库 (可为空 = 会话作用域也退回内存)
    /// - [agentId] 本 agent 标识 (agent 作用域省略 id 时用它)
    ValueStore(
        std::shared_ptr<StoreRegistry>               registry,
        std::shared_ptr<agentxx::agent::SessionStore> sessionStore,
        std::string                                  agentId
    );

    /// 读取条目
    /// - id 为 0 或大于该 (作用域, 命名空间) 已分配的最大 id 时抛 std::invalid_argument
    /// - 条目不存在返回 nullopt
    std::optional<std::string> get(const StoreScope& scope, StoreNamespace ns, size_t id);

    /// 分配新 id 并写入; `return` 新 id (写库失败时内容留在内存副本里, id 照常返回)
    size_t put(const StoreScope& scope, StoreNamespace ns, std::string_view value);

    /// 覆盖已有条目的内容 (id 必须已分配)
    /// - `return` false = 后端写失败 (内容已写入内存副本)
    bool replace(const StoreScope& scope, StoreNamespace ns, size_t id, std::string_view value);

    /// 该 (作用域, 命名空间) 已分配 id 的最大值
    size_t lastId(const StoreScope& scope, StoreNamespace ns);

    /// 清理某个会话的缓存 (会话删除时调用; 库里的内容不动)
    void forgetSession(std::string_view sessionId);

    /// 本 agent 标识 (agent 作用域的默认 id)
    const std::string& agentId() const noexcept {
        return agentId_;
    }

    /// 该 (作用域, 命名空间) 的最近条目缓存 (诊断/基准统计用)
    /// - 返回的是拷贝值, 避免调用方跨线程长期持有内部状态
    struct RecentSnapshot {
        size_t entries = 0;
        size_t bytes   = 0;
    };
    RecentSnapshot recentSnapshot() const;

private:
    /// 取 (或新建) 某个 (作用域, 命名空间) 的状态
    std::shared_ptr<NamespaceState> stateFor(const StoreScope& scope, StoreNamespace ns);

    /// 会话作用域时用的会话 id; 非会话作用域返回空
    std::string sessionIdOf(const StoreScope& scope) const;

    /// agent 作用域时用的 agent id; 空 id 回退 [agentId_]
    std::string agentIdOf(const StoreScope& scope) const;

    /// 该作用域对应的库文件后端 (会话作用域返回空, 由会话库承担)
    std::shared_ptr<SqliteStore> fileStoreFor(const StoreScope& scope) const;

    /// 首次访问时从后端读出已分配 id 的最大值 (调用方持状态锁)
    void loadLastIdLocked(const StoreScope& scope, StoreNamespace ns, NamespaceState& state);

    /// 校验 id 已分配; 非法时抛 std::invalid_argument
    void checkIdLocked(NamespaceState& state, const StoreScope& scope, StoreNamespace ns, size_t id)
        const;

    /// 读后端 (不含内存副本); 后端不可用返回 nullopt
    std::optional<std::string>
        readBackend(const StoreScope& scope, StoreNamespace ns, size_t id) const;

    /// 写后端的三种结果: 成功 / 没有后端 / 写失败
    enum class WriteResult : uint8_t { Ok = 0, NoBackend, Failed };
    WriteResult
        writeBackend(const StoreScope& scope, StoreNamespace ns, size_t id, std::string_view value)
            const;

    std::shared_ptr<StoreRegistry>                registry_;
    std::shared_ptr<agentxx::agent::SessionStore> sessionStore_;
    std::string                                   agentId_;

    mutable std::mutex                                              statesMutex_;
    std::map<std::string, std::shared_ptr<NamespaceState>, std::less<>> states_;
};

} // namespace store
} // namespace agentxx
