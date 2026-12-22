#pragma once

#include "agentxx/agent/session_db.h"
#include "agentxx/agent/session_store.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// view_message 表读写 (展示历史: 追加、写回、分页与增量读取)
///
/// 每个方法只写 SQL 与解析步骤; 连接、锁、事务与失败记录由 [SessionDb] 负责。
class ViewMessageTable {
public:

    explicit ViewMessageTable(SessionDb& db) : db_(db) {}

    /// 追加一条展示历史 (事务: 消息 + msgIdCounter + viewSeqCounter 一起提交)
    /// - [msgIdCounter] 为追加后会话的计数 (新消息 id 序号), 供重启恢复
    /// - [seq] 为该消息的展示历史持久化序号; 0 表示由库内自增 (老调用方)
    void append(
        std::string_view   sessionId,
        const ViewMessage& msg,
        uint64_t           msgIdCounter,
        uint64_t           seq = 0
    );

    /// 更新一条已持久化的展示历史消息 (按 msg.id 定位行)
    void update(std::string_view sessionId, const ViewMessage& msg);

    /// 查询一条展示历史是否还在会话库里 (按 msg_id 主键索引)
    bool exists(std::string_view sessionId, std::string_view msgId);

    /// 整段替换展示历史 (单事务: 清空后按顺序以 seq = 1..N 写回, 并写回两项计数)
    void rewrite(
        std::string_view                sessionId,
        const std::vector<ViewMessage>& msgs,
        uint64_t                        msgIdCounter,
        uint64_t                        viewSeqCounter
    );

    /// 读取展示历史页 `[startIndex, startIndex + count)` (绝对下标区间)
    std::vector<ViewMessage>
        loadPage(std::string_view sessionId, uint64_t startIndex, uint32_t count);

    /// 读取展示历史中序号大于 [afterSeq] 的消息 (断线增量补拉)
    std::vector<SequencedViewMessage>
        loadAfter(std::string_view sessionId, uint64_t afterSeq, size_t limit = 0);

    /// 在已打开的读连接上读取展示历史窗口与窗口首条绝对下标 (供 SessionStore::loadSession)
    /// - [tailCount] 为 0 读全量, 否则只读末尾这么多条
    /// - 单行 JSON 解析失败只跳过该行并记日志; 数据库错误抛出交给调用方
    static void readWindow(
        agentxx::util::SqliteDb& db,
        std::string_view         sessionId,
        size_t                   tailCount,
        std::vector<ViewMessage>& out,
        uint64_t&                 viewWindowBase
    );

    /// 老数据没有 msgIdCounter / viewSeqCounter 时按库内行数补算 (供 loadSession)
    static void fillMissingCounters(
        agentxx::util::SqliteDb& db,
        uint64_t&                msgIdCounter,
        uint64_t&                lastViewSeq
    );

private:

    SessionDb& db_;
};

/// llm_context 表读写 (每轮结束时整表保存单行上下文 JSON)
class LlmContextTable {
public:

    explicit LlmContextTable(SessionDb& db) : db_(db) {}

    /// 保存 LLM 上下文消息 (整表替换; 非法 UTF-8 按替换字符修复)
    void save(std::string_view sessionId, std::string_view llmMessagesJson);

    /// 在已打开的读连接上读取上下文 JSON; 解析失败抛出, 由调用方决定回退
    static void read(agentxx::util::SqliteDb& db, utilxx_base::Json& out);

private:

    SessionDb& db_;
};

/// session_input 表读写 (输入收件箱: 受理、投递、丢弃与恢复列表)
class SessionInputTable {
public:

    explicit SessionInputTable(SessionDb& db) : db_(db) {}

    /// 写入一条收件箱条目 (同 id 覆盖; 失败仅记日志)
    void add(std::string_view sessionId, const SessionStore::SessionInputRecord& record);

    /// 标记条目已投递 (status=promoted + promotedSeq)
    void markPromoted(std::string_view sessionId, std::string_view id, uint64_t promotedSeq);

    /// 标记条目终态 (dropped 等)
    void setStatus(std::string_view sessionId, std::string_view id, std::string_view status);

    /// 列出收件箱条目 (按受理顺序; statusFilter 为空时不过滤)
    std::vector<SessionStore::SessionInputRecord>
        list(std::string_view sessionId, std::string_view statusFilter = {});

private:

    SessionDb& db_;
};

/// usage 表读写 (每次模型调用的用量记录与聚合)
class UsageTable {
public:

    explicit UsageTable(SessionDb& db) : db_(db) {}

    /// 追加一条用量记录
    void add(std::string_view sessionId, const SessionStore::UsageRecord& record);

    /// 会话用量聚合; 无记录/读取失败返回全 0
    SessionStore::UsageSummary summary(std::string_view sessionId);

    /// 最近的用量记录 (按时间倒序, 至多 limit 条; limit == 0 返回空)
    std::vector<SessionStore::UsageRecord> recent(std::string_view sessionId, size_t limit);

    /// 在已打开的读连接上聚合用量; 失败抛出
    static SessionStore::UsageSummary readSummary(agentxx::util::SqliteDb& db);

private:

    SessionDb& db_;
};

/// store 表读写 (共享存储条目, 按命名空间与自增 id 存取)
class ShareStoreTable {
public:

    explicit ShareStoreTable(SessionDb& db) : db_(db) {}

    /// 读取条目; 不存在/打开失败返回 nullopt
    std::optional<std::string>
        get(std::string_view sessionId, std::string_view ns, size_t id);

    /// 覆盖/新增指定 id 条目
    void set(std::string_view sessionId, std::string_view ns, size_t id, std::string_view value);

    /// 覆盖已有条目 (不新建); 空 = 写失败, true = 已更新, false = 这一 id 没有条目
    std::optional<bool> update(
        std::string_view sessionId,
        std::string_view ns,
        size_t           id,
        std::string_view value
    );

    /// 插入新条目并返回分配的 id (该命名空间现有最大 id + 1); 失败返回 0
    size_t add(std::string_view sessionId, std::string_view ns, std::string_view value);

    /// 已分配 id 的最大值 (空存储/目录不存在/读取失败返回 0)
    size_t lastId(std::string_view sessionId, std::string_view ns);

private:

    SessionDb& db_;
};

} // namespace agent
} // namespace agentxx
