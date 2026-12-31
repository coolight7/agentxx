#pragma once

#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_list_db.h"
#include "agentxx/agent/session_store.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话目录的列举、检索与标题 (会话列表索引 list.db 与会话库 meta 的读写)
///
/// - 列举与检索只读会话存储根下的会话列表索引 `list.db` (SessionListDb), 不逐个打开
///   session.db, 也不再扫描会话目录重建索引: 索引缺失按空列表, 索引版本不符按不兼容报错
/// - 列表按种类过滤: 默认只列根会话 (`agent`), `kinds` 给定时按它列 (`subagent` 等)
/// - 标题读写只经 meta 表的 title / titleSource 两个键
class SessionCatalog {
public:

    explicit SessionCatalog(SessionDb& db) :
        db_(db),
        listDb_(db.rootDir()) {}

    /// 列举全部持久化会话的摘要, 按最近活动时间降序
    /// - [kinds] 会话种类过滤; 空 = 只列根会话 (`agent`)
    /// - [error] 读索引失败 (旧索引不兼容等) 时写入原因, 返回空列表
    std::vector<SessionInfo> listSessions(
        const std::vector<std::string>& kinds = {},
        std::string*                    error = nullptr
    );

    /// 分页列举持久化会话摘要 (keyset 游标, 按最近活动时间降序)
    /// - 游标语义: 返回排序位置严格位于 (beforeMs, beforeId) 之后的至多 limit 条
    /// - beforeMs <= 0 表示从最新开始 (首页); limit == 0 等价 listSessions 全部
    /// - [kinds] 会话种类过滤; 空 = 只列根会话 (`agent`)
    /// - [error] 读索引失败 (旧索引不兼容等) 时写入原因, 返回空页
    SessionStore::SessionListPage listSessionsPage(
        int64_t                         beforeMs,
        std::string_view                beforeId,
        uint32_t                        limit,
        const std::vector<std::string>& kinds = {},
        std::string*                    error = nullptr
    );

    /// 关键词检索会话 (标题或展示历史正文包含关键词, 大小写不敏感子串匹配)
    /// - [kinds] 会话种类过滤; 空 = 只检索根会话 (`agent`)
    std::vector<SessionStore::SessionSearchHit> searchSessions(
        std::string_view                keyword,
        size_t                          limit = 0,
        const std::vector<std::string>& kinds = {},
        std::string*                    error = nullptr
    );

    /// 会话标题 (meta.title; 无记录/读取失败返回空)
    std::string title(std::string_view sessionId);

    /// 会话标题来源: "user" (用户改名) / "auto" (首条用户消息预览) / 空 (未知)
    std::string titleSource(std::string_view sessionId);

    /// 把"设置会话标题"事件应用到 meta 表（title + titleSource 一起写）
    /// - 写路径是 SessionStore::setSessionTitle（先追加日志事件，再调本函数投影）
    static void applyTitle(
        agentxx::util::SqliteDb& db,
        std::string_view         title,
        std::string_view         source
    );

    /// 读取已打开读连接上的 meta 计数与标题 (供 SessionStore::loadSession)
    /// - 读取 msgIdCounter / viewSeqCounter / title; 数据库错误抛出交给调用方
    static void readLoadedMeta(agentxx::util::SqliteDb& db, SessionStore::LoadedSession& out);

private:

    /// 读索引的全部行; [error] 非空 = 索引不兼容或读不了 (不扫描目录重建)
    bool listRows(std::vector<SessionListDb::Row>& out, std::string& error) const;

    /// 把一行的会话目录占用字节数填进 SessionInfo
    void fillStoreBytes(const SessionListDb::Row& row, SessionInfo& info) const;

    /// 把一行索引填成列表条目 (含种类 / agent 类型 / 创建者会话 id / 存储占用)
    void fillInfo(const SessionListDb::Row& row, SessionInfo& info) const;

    /// 读取 meta 表里的单个键 (只读临时连接)
    std::string readMetaValue(std::string_view sessionId, std::string_view key);

    SessionDb&    db_;
    SessionListDb listDb_;
};

} // namespace agent
} // namespace agentxx
