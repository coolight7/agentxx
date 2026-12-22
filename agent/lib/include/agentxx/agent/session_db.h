#pragma once

#include "agentxx/agent/writer_lease.h"
#include "agentxx/util/sqlite.h"
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// 会话库 schema 版本与 meta 键名 (SessionDb / 各表读写 / 会话目录检索共用)
namespace session_store_detail {

/// 当前支持的最新 schema 版本 (新增结构变更时递增并追加迁移步骤)
/// - v4: `store` 表增加命名空间列 (`ns`, `id`), 旧行全部落在 `tool` 命名空间
inline constexpr int kSchemaVersion = 4;

/// meta 键名
inline constexpr std::string_view kMetaMsgIdCounter   = "msgIdCounter";
/// schema 结构版本 (迁移步骤见 SessionDb::applyMigrationStep)
inline constexpr std::string_view kMetaSchemaVersion  = "schema_version";
/// 会话元数据 (供会话列表展示): 原始 sessionId / 会话名称 / 最近活动时间
inline constexpr std::string_view kMetaSessionId      = "sessionId";
inline constexpr std::string_view kMetaTitle          = "title";
inline constexpr std::string_view kMetaLastActiveMs   = "lastActiveMs";
/// 标题来源: "auto" (首条用户消息预览) / "user" (用户改名)
inline constexpr std::string_view kMetaTitleSource    = "titleSource";
/// 展示历史持久化序号计数
inline constexpr std::string_view kMetaViewSeqCounter = "viewSeqCounter";

} // namespace session_store_detail

/// 会话数据库的连接缓存、写租约与 schema 迁移 (SessionStore 的持久化部分)
///
/// 目录结构: {root}/{sanitizedSessionId}/session.db
///   - 写路径取写连接并持有跨进程写租约 (同一目录同时只允许一个进程写入)
///   - 读路径每次打开临时连接, 不取写租约, 也不创建目录/空库
///   - 写连接按最近使用顺序缓存, 超过上限时关闭最久未用的连接
///   - 打开旧版本库时按相邻步骤迁移 (每步独立事务, 迁移前备份)
///
/// 本类集中提供读/写操作的公共流程 (加锁、取连接、异常捕获与日志、写失败记录),
/// 各张表的读写对象与 SessionCatalog 只写 SQL 与业务步骤。
/// 线程安全: writeOp / accessOp / existingOp / lastWriteError 内部加锁;
/// readOp / openRead 使用独立临时连接, 不加锁。
class SessionDb {
public:

    static constexpr int kSchemaVersion = session_store_detail::kSchemaVersion;

    /// - [rootDir] 数据根目录; 为空时使用默认 {dataDir}/sqlite/sessions/
    /// - [enableWriterLease] 是否对写连接启用跨进程写租约 (默认开启)
    SessionDb(std::string rootDir, bool enableWriterLease);

    const std::string& rootDir() const noexcept {
        return rootDir_;
    }

    bool writerLeaseEnabled() const noexcept {
        return enableWriterLease_;
    }

    /// 将 sessionId 清洗为安全目录名 (非法字符替换/超长截断/保留名规避,
    /// 发生改写时附加哈希尾缀保证唯一性)
    static std::string sanitizeSessionId(std::string_view sessionId);

    /// 该会话是否已存在数据目录 (未创建过 = 无数据)
    bool sessionDataDirExists(std::string_view sessionId) const;

    /// 打开指定会话的临时只读连接
    /// - 文件不存在 / 打开失败 / schema 版本高于本程序支持时返回 nullopt
    /// - 不取写租约, 不创建目录与空库
    std::optional<agentxx::util::SqliteDb>
        openRead(std::string_view sessionId, std::string_view opName) const;

    /// 只读操作: 打开临时连接后执行 fn, 失败记日志并返回 false
    /// - fn 抛出的异常由本方法捕获; 会话文件不存在时静默返回 false
    bool readOp(
        std::string_view                                       sessionId,
        std::string_view                                       opName,
        const std::function<void(agentxx::util::SqliteDb&)>& fn
    ) const;

    /// 写操作: 加锁并取得 (或建立) 写连接后执行 fn
    /// - 失败记日志并把原因记到该会话的写失败记录 (见 lastWriteError)
    bool writeOp(
        std::string_view                                      sessionId,
        std::string_view                                      opName,
        const std::function<void(agentxx::util::SqliteDb&)>& fn
    );

    /// 写连接上的辅助操作 (收件箱、用量、共享存储、标题等)
    /// - 失败只记日志; 连接建立失败时仍由 [dbs] 记写失败原因
    bool accessOp(
        std::string_view                                      sessionId,
        std::string_view                                      opName,
        const std::function<void(agentxx::util::SqliteDb&)>& fn
    );

    /// 同 [accessOp], 但会话目录不存在时直接返回 false 且不创建目录/空库
    bool existingOp(
        std::string_view                                      sessionId,
        std::string_view                                      opName,
        const std::function<void(agentxx::util::SqliteDb&)>& fn
    );

    /// 在单个 IMMEDIATE 事务里执行 body; body 抛异常时回滚并重抛
    static void runTransaction(agentxx::util::SqliteDb& db, const std::function<void()>& body);

    /// 最近一次写路径失败原因 (空 = 无失败)
    /// - `sessionId` 非空: 只返回这个会话最近一次写失败原因
    /// - 空: 返回整个存储最近一次写失败原因
    std::string lastWriteError(std::string_view sessionId = {}) const;

private:

    struct SessionConnection {
        agentxx::util::SqliteDb             sessionDb;
        /// 会话目录写租约 (跨进程互斥; 随连接一同释放)
        std::shared_ptr<SessionWriterLease> writerLease;
    };

    /// 连接缓存条目 (含最近使用序号, 供 LRU 淘汰)
    struct DbsEntry {
        std::shared_ptr<SessionConnection> conn;
        uint64_t                           lastUseSeq = 0;
    };

    /// 同时保持打开的会话数据库连接数上限
    static constexpr size_t kMaxOpenSessionDbs = 32;

    /// 获取 (或懒创建) 指定会话的写连接; 失败抛异常
    /// - 仅写路径调用: 读路径用 [openRead]
    /// - 调用方必须持有 [mutex_]
    SessionConnection& dbs(std::string_view sessionId);

    /// LRU 淘汰: 连接数超出 [kMaxOpenSessionDbs] 时关闭最久未使用的连接
    /// - 调用方必须持有 [mutex_]
    void evictLruDbs();

    /// 建表 + schema 迁移 (幂等); 版本过高时抛异常拒绝打开
    static void ensureSchema(agentxx::util::SqliteDb& sessionDb, const std::string& dbFilePath);

    /// 读取 meta.schema_version (无该表/无该键时返回 0)
    static int readSchemaVersion(agentxx::util::SqliteDb& sessionDb);

    /// 写入 meta.schema_version (UPSERT)
    static void writeSchemaVersion(agentxx::util::SqliteDb& sessionDb, int version);

    /// 执行单个迁移步骤 (幂等; 由 [ensureSchema] 按顺序调用)
    static void applyMigrationStep(agentxx::util::SqliteDb& sessionDb, int step);

    /// 迁移前备份库文件 (仅库内已有表时执行; 失败只记日志, 不阻断迁移)
    static void backupDbFile(
        agentxx::util::SqliteDb& sessionDb,
        const std::string&       dbFilePath,
        int                      fromVersion
    );

    /// 迁移 view_message 的 msg_id 列与索引 (幂等; 老库 ALTER + 写回)
    static void ensureViewMessageMsgIdColumn(agentxx::util::SqliteDb& sessionDb);

    /// 迁移 usage 的 cache_write_prompt_tokens 列 (幂等; 老库 ALTER 补列)
    static void ensureUsageCacheWriteColumn(agentxx::util::SqliteDb& sessionDb);

    /// 迁移 share store 表的命名空间列 (幂等; 老表整份搬进 `tool` 命名空间)
    static void ensureShareStoreNamespace(agentxx::util::SqliteDb& sessionDb);

    /// 记录某会话最近一次写失败原因 (调用方已持有 mutex_)
    void noteWriteError(std::string_view sessionId, std::string error);

    std::string rootDir_;
    /// 是否启用跨进程写租约
    bool enableWriterLease_ = true;
    /// 最近一次写路径失败原因 (空 = 无失败)
    std::string lastWriteError_;
    /// 每个会话最近一次写失败原因 (读写成功打开时清掉该会话的记录)
    std::map<std::string, std::string, std::less<>> sessionWriteErrors_;
    mutable std::mutex mutex_;
    /// key: 原始 sessionId (未清洗, 清洗仅用于目录名)
    std::map<std::string, DbsEntry, std::less<>> dbs_;
    /// 连接使用序号 (每次取用连接时自增, 值越大越新; 仅 [mutex_] 内访问)
    uint64_t dbsUseSeq_ = 0;
};

} // namespace agent
} // namespace agentxx
