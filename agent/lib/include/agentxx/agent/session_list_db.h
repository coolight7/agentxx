#pragma once

#include "agentxx/util/sqlite.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话列表索引库 ({会话存储根}/list.db)
///
/// 一张 `sessions` 表记每个会话的列表信息 (会话 id / 标题 / 标题来源 / 最近活动时间 /
/// 种类 / agent 类型 / 创建者会话 id)。会话列表、分页与检索直接查这张表, 不再逐个打开会话的
/// session.db 读 meta。
/// - `kind` 取会话库 meta `session_kind` (`agent` 根会话 / `subagent` 派生会话)
/// - 索引格式用 SQLite `PRAGMA user_version` 标记 (`kIndexVersion`); 版本对不上的旧索引
///   不升级、不重建, 读时返回不兼容错误
/// - 每次操作各自打开临时连接, 不在内存里留连接; 失败只记日志、不抛异常
class SessionListDb {
public:

    /// 会话种类取值 (sessions.kind)
    inline static constexpr std::string_view kKindAgent{"agent"};
    inline static constexpr std::string_view kKindSubagent{"subagent"};

    /// 当前索引格式版本 (list.db 的 PRAGMA user_version)
    inline static constexpr int kIndexVersion = 1;

    /// 表里的一行
    struct Row {
        std::string sessionId;
        std::string title;
        std::string titleSource;
        int64_t     lastActiveMs = 0;
        std::string kind;
        std::string agentType;
        std::string creatorSessionId;
    };

    /// 读全部行的结果状态
    enum class LoadStatus : uint8_t {
        Ok = 0,      ///< 读到索引内容 (可能是空表)
        Missing = 1, ///< list.db 不存在 (索引还没建过)
        Incompatible = 2, ///< 索引存在但格式版本不符或读不了
    };

    struct LoadResult {
        LoadStatus       status = LoadStatus::Missing;
        std::vector<Row> rows;
        std::string      error; ///< status != Ok 时的原因 (可展示给用户)
    };

    /// - [rootDir] 会话存储根 (list.db 放在它下面)
    explicit SessionListDb(std::string rootDir);

    /// list.db 的完整路径 `{rootDir}/list.db`
    const std::string& path() const noexcept {
        return path_;
    }

    /// list.db 文件是否存在 (不存在 = 索引还没建过)
    bool exists() const;

    /// 读全部行 (按最近活动时间降序, 同毫秒按会话 id 升序)
    /// - 文件不存在时返回 Missing (不创建文件); 索引版本不符或读不了返回 Incompatible
    LoadResult loadAll() const;

    /// 写一行 (按 session_id 覆盖更新); 失败记日志并返回 false
    bool upsert(const Row& row);

private:

    /// 打开连接并建表 (不存在则新建文件并写索引版本); 已有文件版本不符时抛异常
    void openOrCreate(agentxx::util::SqliteDb& db) const;

    std::string rootDir_;
    std::string path_;
};

/// 从会话库 meta 读列表字段并写入索引行 (标题 / 标题来源 / 最近活动时间 / 种类 / agent 类型 /
/// 创建者会话 id)
/// - 供写会话库的路径与写连接打开时同步索引, 内容与 meta 一致
/// - 种类只读 meta `session_kind` (缺失 = 空, 不靠其他字段推测)
/// - 失败只记日志 (列表索引不是权威数据, 下次同步会补上)
void syncSessionListRow(
    SessionListDb&           listDb,
    std::string_view         sessionId,
    agentxx::util::SqliteDb& sessionDb
);

} // namespace agent
} // namespace agentxx
