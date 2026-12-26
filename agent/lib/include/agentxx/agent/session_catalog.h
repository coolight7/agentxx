#pragma once

#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_store.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话目录的列举、检索与标题 (session.db 的 meta 表读取与写入)
///
/// - 列举与检索按目录扫描: 先取一份目录快照, 再逐个目录用临时只读连接读取,
///   扫描期间不加锁, 也不影响写连接的缓存
/// - 标题读写只经 meta 表的 title / titleSource 两个键
class SessionCatalog {
public:

    explicit SessionCatalog(SessionDb& db) : db_(db) {}

    /// 列举全部持久化会话的摘要, 按最近活动时间降序
    std::vector<SessionInfo> listSessions();

    /// 分页列举持久化会话摘要 (keyset 游标, 按最近活动时间降序)
    /// - 游标语义: 返回排序位置严格位于 (beforeMs, beforeId) 之后的至多 limit 条
    /// - beforeMs <= 0 表示从最新开始 (首页); limit == 0 等价 listSessions 全部
    SessionStore::SessionListPage
        listSessionsPage(int64_t beforeMs, std::string_view beforeId, uint32_t limit);

    /// 关键词检索会话 (标题或展示历史正文包含关键词, 大小写不敏感子串匹配)
    std::vector<SessionStore::SessionSearchHit> searchSessions(
        std::string_view keyword,
        size_t           limit = 0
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

    /// 读取 meta 表里的单个键 (只读临时连接)
    std::string readMetaValue(std::string_view sessionId, std::string_view key);

    SessionDb& db_;
};

} // namespace agent
} // namespace agentxx
