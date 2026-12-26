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

/// 修正从会话库里读回的展示消息
///
/// - 提示消息的"运行中"标记 (`running`) 清掉: 它表示界面在折叠标记处显示加载
///   动画; 进程在结束前退出/被杀死时, 库里留下的是带 `running` 的副本
/// - 仍在等待操作的中断行改为已过期: 中断询问是进程内的活状态, 重启后没有
///   对应的等待
///
/// 读取投影表与按日志重放两条路径都用本函数整理消息。
void normalizeLoadedViewMessage(ViewMessage& msg);

/// view_message 表读写 (展示历史: 追加、写回、分页与增量读取)
///
/// 写方法 (applyAppend / applyUpdate / applyRewrite) 是日志投影：把日志事件
/// 应用到表里，由 SessionStore 的写路径与日志重放调用；连接、锁、事务与进度
/// 计数由调用方负责。读方法只写 SQL 与解析步骤。
class ViewMessageTable {
public:

    explicit ViewMessageTable(SessionDb& db) : db_(db) {}

    /// 把"追加一条展示历史"事件应用到表里
    /// - 同一条消息一起写入 msgIdCounter / viewSeqCounter、会话 id 与最近活动时间，
    ///   首条用户/事件消息顺带写入自动标题（已存在的标题不覆盖）
    /// - [viewSeq] 为这条消息的展示历史序号（日志事件里已经定好，必须大于 0）
    static void applyAppend(
        agentxx::util::SqliteDb& db,
        std::string_view         sessionId,
        const ViewMessage&       msg,
        uint64_t                 msgIdCounter,
        uint64_t                 viewSeq
    );

    /// 把"更新一条展示历史"事件应用到表里（按 msg.id 定位行）
    static void applyUpdate(agentxx::util::SqliteDb& db, const ViewMessage& msg);

    /// 把"整段替换展示历史"事件应用到表里（清空后按顺序以 seq = 1..N 写回）
    static void applyRewrite(
        agentxx::util::SqliteDb&        db,
        std::string_view                sessionId,
        const std::vector<ViewMessage>& msgs,
        uint64_t                        msgIdCounter,
        uint64_t                        viewSeqCounter
    );

    /// 查询一条展示历史是否还在会话库里 (按 msg_id 主键索引)
    bool exists(std::string_view sessionId, std::string_view msgId);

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

    /// 把"保存 LLM 上下文"事件应用到表里（整表替换; 非法 UTF-8 按替换字符修复）
    static void applySave(agentxx::util::SqliteDb& db, std::string_view llmMessagesJson);

    /// 在已打开的读连接上读取上下文 JSON; 解析失败抛出, 由调用方决定回退
    static void read(agentxx::util::SqliteDb& db, utilxx_base::Json& out);
};

/// session_input 表读写 (输入收件箱: 受理、投递、丢弃与恢复列表)
class SessionInputTable {
public:

    explicit SessionInputTable(SessionDb& db) : db_(db) {}

    /// 把"写入一条收件箱条目"事件应用到表里（同 id 覆盖）
    static void applyAdd(
        agentxx::util::SqliteDb&                db,
        const SessionStore::SessionInputRecord& record
    );

    /// 把"条目已投递"事件应用到表里 (status=promoted + promotedSeq)
    static void applyPromoted(
        agentxx::util::SqliteDb& db,
        std::string_view         id,
        uint64_t                 promotedSeq
    );

    /// 把"条目终态"事件应用到表里 (dropped 等)
    static void applyStatus(
        agentxx::util::SqliteDb& db,
        std::string_view         id,
        std::string_view         status
    );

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

    /// 把"追加一条用量记录"事件应用到表里
    static void applyAdd(
        agentxx::util::SqliteDb&              db,
        const SessionStore::UsageRecord& record
    );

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
