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
/// - v5: 会话日志 `journal` 表 + 进度计数（`committed_seq` / `projection_seq`）、
///   写入方代次（`writer_epoch`）与 `generation`; 旧库直接丢弃，不做迁移
inline constexpr int kSchemaVersion = 5;

/// meta 键名
inline constexpr std::string_view kMetaMsgIdCounter   = "msgIdCounter";
/// schema 结构版本
inline constexpr std::string_view kMetaSchemaVersion  = "schema_version";
/// 会话元数据 (供会话列表展示): 原始 sessionId / 会话名称 / 最近活动时间
inline constexpr std::string_view kMetaSessionId      = "sessionId";
inline constexpr std::string_view kMetaTitle          = "title";
inline constexpr std::string_view kMetaLastActiveMs   = "lastActiveMs";
/// 标题来源: "auto" (首条用户消息预览) / "user" (用户改名)
inline constexpr std::string_view kMetaTitleSource    = "titleSource";
/// 展示历史持久化序号计数
inline constexpr std::string_view kMetaViewSeqCounter = "viewSeqCounter";
/// 已提交的日志序号（会话日志是权威记录）
inline constexpr std::string_view kMetaCommittedSeq   = "committed_seq";
/// 投影表已应用到哪一条日志序号
inline constexpr std::string_view kMetaProjectionSeq  = "projection_seq";
/// 会话库的代次（新建库时为 1）
inline constexpr std::string_view kMetaGeneration     = "generation";
/// 写入方代次（每次打开写连接加一）
inline constexpr std::string_view kMetaWriterEpoch    = "writer_epoch";
/// 会话库数据格式版本 (重构过的会话数据写 1; 加载时缺失或不等于它 = 不兼容, 不迁移)
inline constexpr int kFormatVersion = 1;
/// 数据格式版本 meta 键
inline constexpr std::string_view kMetaFormatVersion   = "session_format_version";
/// agent 会话的模板名（非空 = 该会话是 agent 会话）
inline constexpr std::string_view kMetaAgentType       = "agent_type";
/// 会话种类（根会话写 `agent`, 派生会话写 `subagent`）
inline constexpr std::string_view kMetaSessionKind     = "session_kind";
/// 派生会话的创建者会话 id（根会话为空）
inline constexpr std::string_view kMetaCreatorSessionId = "creator_session_id";

} // namespace session_store_detail

/// 会话数据库的连接缓存、写租约与 schema 迁移 (SessionStore 的持久化部分)
///
/// 目录结构: {root}/{sanitizedSessionId}/session.db (所有会话同层; {root}/list.db 是列表索引)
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

    /// 会话存在但数据格式不是当前版本时返回不兼容原因 (可直接展示给用户)
    /// - 会话不存在或格式正常时返回空串
    std::string sessionFormatError(std::string_view sessionId) const;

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
        /// 本次写连接领取的写入方代次（每次打开写连接加一）
        uint64_t                            writerEpoch = 0;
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

    /// 建表 + 校验 schema 版本 (幂等); 版本不是当前版本时抛异常拒绝打开
    static void ensureSchema(agentxx::util::SqliteDb& sessionDb, const std::string& dbFilePath);

    /// 读取 meta.schema_version (无该表/无该键时返回 0)
    static int readSchemaVersion(agentxx::util::SqliteDb& sessionDb);

    /// 写入 meta.schema_version (UPSERT)
    static void writeSchemaVersion(agentxx::util::SqliteDb& sessionDb, int version);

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
