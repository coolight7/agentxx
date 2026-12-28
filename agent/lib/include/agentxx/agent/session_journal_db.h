#pragma once

#include "agentxx/agent/session_journal.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/util/sqlite.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话日志与投影表的读写、校验与恢复，会话日志存在 `journal` 表
///
/// 日志是会话的权威记录：每条事件一帧，一帧包含序号、种类、载荷文本、长度与 CRC32。
/// 投影表包括 view_message / llm_context / session_input / usage 与 meta 里的计数、
/// 标题，都由 [applyProjection] 从事件得到。
///
/// - 写路径：[commitEvent] 在同一个事务里追加一帧、应用投影、推进进度计数
///   进度计数就是 `committed_seq` 与 `projection_seq`
/// - 读路径：[validate] 校验已提交前缀的每一帧；帧不完整或序号不连续时给出
///   裁断点表示尾部不完整，或判定中间损坏而拒绝打开
/// - 恢复：[recover] 在打开写连接时裁掉不完整的尾部并补一条恢复事件，然后重放或
///   重建落后的投影；[replay] 在内存里按日志重建会话状态，供只读路径在投影
///   落后时使用
///
/// 本类只做 SQL 与内存重放，不加锁也不打开连接：连接、锁与失败记录由
/// [SessionDb] 负责，事务由 [commitEvent] / [recover] 自己开。
class SessionJournalDb {
public:
    /// 日志校验结果
    enum class CheckStatus {
        /// 已提交前缀的每一帧都完整
        Ok,
        /// 尾部不完整：最后一帧损坏，或已提交序号之后缺少帧。可以裁掉后重放恢复
        TornTail,
        /// 中间损坏：不完整的帧后面还有帧，或序号不连续。调用方拒绝打开
        Corrupted,
    };

    struct CheckResult {
        CheckStatus status = CheckStatus::Ok;
        /// 最后一个完整帧的序号，Ok 时等于已提交序号
        uint64_t validSeq = 0;
        /// 第一帧出问题的序号，Ok 时为 0
        uint64_t badSeq = 0;
        /// 已提交前缀里完整的帧数
        uint64_t frameCount = 0;
    };

    /// 按日志重放出来的会话状态，只读，不写数据库
    struct ReplayedSession {
        std::vector<ViewMessage> viewMessages;
        /// 每条消息的展示历史序号，与 viewMessages 一一对应；ViewRewrite 之后为 1..N
        std::vector<uint64_t>    viewSeqs;
        utilxx_base::Json        llmMessages = utilxx_base::Json::array();
        uint64_t                 msgIdCounter = 0;
        /// 展示历史最后分配的序号，等于日志里最大的 viewSeq
        uint64_t lastViewSeq = 0;
        std::string title;
        SessionStore::UsageSummary usage;
        /// 重放到哪一条日志序号为止
        uint64_t appliedSeq = 0;
    };

    // ---- meta 里的进度计数与写入方代次 ----

    /// 读一个 meta 数字，没有该键时读成 0
    static uint64_t readMetaU64(agentxx::util::SqliteDb& db, std::string_view key);

    /// 写一个 meta 数字，用 UPSERT
    static void writeMetaU64(
        agentxx::util::SqliteDb& db,
        std::string_view         key,
        uint64_t                 value
    );

    /// 已提交的日志序号
    static uint64_t committedSeq(agentxx::util::SqliteDb& db);

    /// 投影表已应用到哪一条日志序号
    static uint64_t projectionSeq(agentxx::util::SqliteDb& db);

    /// 写入两项进度计数：日志已提交序号与投影已应用序号
    static void
        writeProgress(agentxx::util::SqliteDb& db, uint64_t committed, uint64_t projection);

    /// 领取一个新的写入方代次，每次打开写连接时加一
    static uint64_t claimWriterEpoch(agentxx::util::SqliteDb& db);

    // ---- 日志帧读写 ----

    /// 追加一条事件，序号为已提交序号 + 1，返回分配的序号
    /// - 调用方必须在事务里调用，并在同一事务里应用投影与推进进度，见 [commitEvent]
    static uint64_t appendEvent(agentxx::util::SqliteDb& db, const SessionEvent& event);

    /// 在单个事务里提交一条事件：追加日志帧 → 应用投影 → 推进进度计数
    /// - 调用方已持有写连接，在 [SessionDb::writeOp] 的回调里调用；失败回滚并抛异常
    static uint64_t commitEvent(
        agentxx::util::SqliteDb& db,
        std::string_view         sessionId,
        const SessionEvent&      event
    );

    /// 读序号在 `(afterSeq, upToSeq]` 的帧，按序号升序
    static std::vector<SessionJournalFrame>
        readFrames(agentxx::util::SqliteDb& db, uint64_t afterSeq, uint64_t upToSeq);

    /// 删掉序号大于等于 [fromSeq] 的帧
    static void deleteFrom(agentxx::util::SqliteDb& db, uint64_t fromSeq);

    /// 校验已提交前缀，序号 1..committed
    /// - 帧长度/CRC 不对的帧，后面还有帧 → Corrupted；是最后一帧 → TornTail
    /// - 序号不连续 → Corrupted；已提交序号之后缺帧 → TornTail
    static CheckResult validate(agentxx::util::SqliteDb& db, uint64_t committed);

    // ---- 投影 ----

    /// 把一条事件应用到投影表，不改进度计数；调用方负责事务
    static void applyProjection(
        agentxx::util::SqliteDb& db,
        std::string_view         sessionId,
        const SessionEvent&      event
    );

    /// 清空全部投影表与相关 meta 键，重建投影前调用
    static void clearProjection(agentxx::util::SqliteDb& db);

    /// 下一条展示历史的序号，即投影表里最大的 seq + 1
    static uint64_t nextViewSeq(agentxx::util::SqliteDb& db);

    /// 按日志 1..upToSeq 在内存里重放出会话状态，不写数据库
    static ReplayedSession replay(agentxx::util::SqliteDb& db, uint64_t upToSeq);

    /// 打开写连接时调用：校验日志与投影
    /// - 尾部不完整：裁掉坏帧、按日志重建投影、补一条恢复事件
    /// - 投影落后：按日志补齐缺的帧；投影超前：整份重建
    /// - 中间损坏：抛 std::runtime_error 拒绝打开
    static void recover(agentxx::util::SqliteDb& db, std::string_view sessionId);

    // ---- 事件载荷构造：字段名只在这里写一次，投影与重放按同样的字段读取 ----

    /// 追加一条展示历史 { msg, msgIdCounter, viewSeq }
    static SessionEvent
        makeViewAppendEvent(const ViewMessage& msg, uint64_t msgIdCounter, uint64_t viewSeq);

    /// 更新一条展示历史 { msg }
    static SessionEvent makeViewUpdateEvent(const ViewMessage& msg);

    /// 整段替换展示历史 { msgs, msgIdCounter, viewSeqCounter }
    static SessionEvent makeViewRewriteEvent(
        const std::vector<ViewMessage>& msgs,
        uint64_t                        msgIdCounter,
        uint64_t                        viewSeqCounter
    );

    /// 保存 LLM 上下文 { json }
    static SessionEvent makeLlmContextSaveEvent(std::string_view llmMessagesJson);

    /// 写入一条收件箱条目 { record }
    static SessionEvent
        makeInputAddEvent(const SessionStore::SessionInputRecord& record);

    /// 收件箱条目已投递 { id, promotedSeq }
    static SessionEvent makeInputPromoteEvent(std::string_view id, uint64_t promotedSeq);

    /// 收件箱条目终态 { id, status }
    static SessionEvent makeInputStatusEvent(std::string_view id, std::string_view status);

    /// 追加一条用量记录 { record }
    static SessionEvent makeUsageAddEvent(const SessionStore::UsageRecord& record);

    /// 设置会话标题 { title, source }
    static SessionEvent makeTitleSetEvent(std::string_view title, std::string_view source);

    /// 恢复事件 { note, validSeq, previousCommitted }，不改投影
    static SessionEvent makeRecoveryEvent(
        std::string_view note,
        uint64_t         validSeq,
        uint64_t         previousCommitted
    );
};

} // namespace agent
} // namespace agentxx
