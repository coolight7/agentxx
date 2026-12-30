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
/// 种类 / agent 类型)。会话列表、分页与检索直接查这张表, 不再逐个打开会话的
/// session.db 读 meta。
/// - `kind` 为空: 普通会话, 出现在会话列表里
/// - `kind` 为 `agent` / `subagent`: agent 会话 / 一次性子代理会话, 只登记不显示
/// - 每次操作各自打开临时连接, 不在内存里留连接; 失败只记日志、不抛异常
///   (表里的内容可由会话目录扫描重建)
class SessionListDb {
public:

    /// 会话种类取值 (sessions.kind)
    inline static constexpr std::string_view kKindAgent{"agent"};
    inline static constexpr std::string_view kKindSubagent{"subagent"};

    /// 表里的一行
    struct Row {
        std::string sessionId;
        std::string title;
        std::string titleSource;
        int64_t     lastActiveMs = 0;
        std::string kind;
        std::string agentType;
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
    /// - 文件不存在或读取失败时返回 nullopt (不创建文件)
    std::optional<std::vector<Row>> loadAll() const;

    /// 写一行 (按 session_id 覆盖更新); 失败记日志并返回 false
    bool upsert(const Row& row);

    /// 整表替换 (重建索引用, 单事务); 失败记日志并返回 false
    bool replaceAll(const std::vector<Row>& rows);

private:

    /// 打开连接并建表 (不存在则新建文件); 失败抛异常
    void openOrCreate(agentxx::util::SqliteDb& db) const;

    std::string rootDir_;
    std::string path_;
};

/// 从会话库 meta 读列表字段并写入索引行 (标题 / 标题来源 / 最近活动时间 / 种类 / agent 类型)
/// - 供写会话库的路径与写连接打开时同步索引, 内容与 meta 一致
/// - 种类: meta `session_kind` 优先 (一次性子代理写 subagent); 空的再看 `agent_type`
///   (非空 = agent 会话)
/// - 失败只记日志 (列表索引不是权威数据, 下次同步会补上)
void syncSessionListRow(
    SessionListDb&           listDb,
    std::string_view         sessionId,
    agentxx::util::SqliteDb& sessionDb
);

} // namespace agent
} // namespace agentxx
