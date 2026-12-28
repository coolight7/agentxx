#pragma once

#include "agentxx/verify/code.h"
#include <cstdint>

namespace agentxx::verify {

/// 一个会话的状态，字段与 Lean 模型 `AgentxxVerify.Session.State` 同名。
///
/// 只放纯状态：日志序号、写入代次、轮次与步骤、工具配对计数、压缩事务、流式输出、
/// 收件箱认领。消息内容、日志记录、规则表都在调用方那边。
struct SessionRecord {
    /// 已分配的日志序号上限
    uint64_t lastSeq = 0;
    /// 已提交的日志序号
    uint64_t committedSeq = 0;
    /// 是否有一个已经准备、还没提交的追加
    bool     pending = false;
    /// 已准备的追加条数
    uint32_t pendingCount = 0;
    /// 写入代次：取消时加一，旧代次的授权全部作废
    uint64_t writerEpoch = 0;
    /// 是否有一轮在进行
    bool     turnActive = false;
    /// 这一轮的代次
    uint64_t turnEpoch = 0;
    /// 这一轮的步骤号
    uint32_t turnStep = 0;
    /// 当前步骤是否开着
    bool     stepOpen = false;
    /// 本步已声明的工具调用数
    uint32_t callsDeclared = 0;
    /// 本步已有终态结果的工具调用数
    uint32_t callsSettled = 0;
    /// 是否有一个进行中的压缩事务
    bool     compacting = false;
    /// 压缩事务的 cut 位置
    uint64_t compactCut = 0;
    /// 压缩事务覆盖到的位置
    uint64_t compactSpan = 0;
    /// 日志里是否有一个还没配对的工具调用
    bool     hasOpenPair = false;
    /// 未配对调用的位置
    uint64_t openPairAt = 0;
    /// 当前记录的用量，压缩提交后改写
    uint64_t usage = 0;
    /// 是否有一个打开的流式输出
    bool     streamOpen = false;
    /// 已经收到的分块数
    uint32_t streamChunks = 0;
    /// 收件箱里等待认领的条目数
    uint32_t inboxQueued = 0;
    /// 已认领、还没提交的条目数
    uint32_t inboxClaimed = 0;
    /// 已提交的条目数，这些条目已经到终态
    uint32_t inboxPromoted = 0;
    /// 是否有一个还没提交的认领
    bool     claimOpen = false;
    /// 认领代次，每认领一次加一
    uint32_t claimGen = 0;
    /// 是否有一个等着应答的中断询问
    bool     interruptOpen = false;
    /// 这条询问的请求编号
    uint64_t interruptId = 0;
    /// 这条询问所属的写入代次；取消之后代次变了，旧应答对不上
    uint64_t interruptEpoch = 0;
};

/// SessionModule：日志序号与提交、写入代次、轮次与步骤的开闭顺序、工具配对、压缩事务、
/// 流式定稿与收件箱认领。
///
/// 与 Lean 模型 `agent/test/lean/AgentxxVerify/Session.lean` 一一对应。模型就是一个会话
/// 的状态机，所以这里持有一份 `SessionRecord`，没有记录表。
///
/// 主要保证，Lean 里已证明：
/// - 打开时采用库里记录的进度，见 `open_adopts`；代次倒退、已提交序号回退、最后序号
///   小于已提交序号都被拒，见 `open_refuses_stale_epoch`、`open_refuses_rewind`、
///   `open_refuses_bad_progress`；
/// - 日志序号只增，见 `prepare_last_seq_mono`；只有准备过的追加能提交，而且只提交一次，
///   见 `commit_needs_pending`、`commit_once`；提交让已提交序号前进，见 `commit_advances`；
/// - 取消推进写入代次，见 `cancel_advances_epoch`；旧代次的轮次、步骤与工具调用授权
///   全部返回 `Code::WrongEpoch`，见 `old_epoch_refused_*`；
/// - 同一时刻只有一轮、一步，见 `begin_turn_single_lane`、`start_step_needs_open_turn`；
///   步骤结束要求工具配对完整，见 `end_step_needs_pairing`；没声明的调用不能结算，
///   见 `settle_needs_declared`；
/// - 压缩提交要求 cut 没切开未配对的调用，见 `compaction_commit_needs_safe_cut`；
///   提交后改写用量，见 `compaction_commit_rewrites_usage`；同一时刻只有一个压缩事务，
///   见 `compaction_begin_single`；
/// - 流式分块不占日志序号，见 `stream_chunk_keeps_seq`；定稿只成功一次，
///   见 `stream_finalize_once`；
/// - 收件箱认领一次、提交一次，见 `claim_once`、`commit_claim_once`；认领不改已提交条数，
///   见 `claim_keeps_promoted`；提交才记入终态，见 `commit_promotes`；
/// - 中断询问占当前代次的一个位置，同时只有一个，见 `open_interrupt_needs_epoch`、
///   `open_interrupt_single`；应答要带编号与代次而且只成功一次，见 `resolve_interrupt_once`；
///   取消清掉位置并推进代次，迟到的应答被判 `Stale`，见 `cancel_stales_interrupt`。
///
/// 只在会话所在的 io 线程上访问，不加锁；转移不做 I/O、不抛异常。
class SessionModule {
public:
    SessionModule() noexcept = default;

    SessionModule(const SessionModule&)            = delete;
    SessionModule& operator=(const SessionModule&) = delete;

    /// 只读查看当前状态，诊断与测试用
    [[nodiscard]] const SessionRecord& record() const noexcept {
        return rec_;
    }

    /// 打开会话：采用库里记录的写入代次、已分配序号与已提交序号
    /// - 代次比当前旧、已提交序号回退、或最后序号小于已提交序号时拒绝，返回 `Code::WrongEpoch`
    [[nodiscard]] Code open(uint64_t epoch, uint64_t lastSeq, uint64_t committedSeq) noexcept;

    /// 准备一段连续追加：条数必须大于零，而且不能有正在准备的追加
    [[nodiscard]] Code prepare_append(uint32_t count) noexcept;
    /// 提交准备过的追加：条数要对，而且只能提交一次
    [[nodiscard]] Code commit(uint32_t count) noexcept;
    /// 归还准备过但没有提交的追加
    [[nodiscard]] Code release() noexcept;
    /// 取消：推进写入代次，结束进行中的轮次与流式输出
    void cancel() noexcept;

    /// 开始一轮：代次要对，当前没有进行中的轮次
    [[nodiscard]] Code begin_turn(uint64_t epoch) noexcept;
    /// 开始一步：轮次进行中，上一步已经结束
    [[nodiscard]] Code start_step(uint64_t epoch) noexcept;
    /// 结束一步：步骤开着，并且本步声明的工具调用都已有终态结果
    [[nodiscard]] Code end_step(uint64_t epoch) noexcept;
    /// 结束一轮：没有开着的步骤
    [[nodiscard]] Code end_turn(uint64_t epoch) noexcept;
    /// 声明一个工具调用：步骤开着，代次要对；同时记录未配对调用的位置
    [[nodiscard]] Code declare_tool(uint64_t epoch) noexcept;
    /// 结算一个工具调用：只有声明过、还没结算的才能结算；全部结算后清除未配对标记
    [[nodiscard]] Code settle_tool(uint64_t epoch) noexcept;

    /// 开始一个压缩事务：同一时刻只有一个
    [[nodiscard]] Code compaction_begin(uint64_t cut, uint64_t spanEnd) noexcept;
    /// 提交压缩事务：cut 不能切开未配对的调用，提交后改写用量
    [[nodiscard]] Code compaction_commit(uint64_t cut, uint64_t spanEnd,
                                         uint64_t newUsage) noexcept;
    /// 放弃压缩事务
    [[nodiscard]] Code compaction_abort() noexcept;

    /// 打开流式输出：一次只能开一个
    [[nodiscard]] Code stream_begin() noexcept;
    /// 收到一个分块：只累计，不改日志序号
    [[nodiscard]] Code stream_chunk() noexcept;
    /// 定稿：结束流式输出，为整条消息准备一个日志序号
    [[nodiscard]] Code stream_finalize() noexcept;
    /// 放弃流式输出：不占日志序号
    [[nodiscard]] Code stream_abort() noexcept;

    /// 收件箱里新来一批等待认领的条目，条数必须大于零
    [[nodiscard]] Code enqueue_input(uint32_t count) noexcept;
    /// 认领收件箱里等待的条目：一次只能有一个进行中的认领
    [[nodiscard]] Code claim_input() noexcept;
    /// 提交认领：认领的条目进入已提交的终态
    [[nodiscard]] Code commit_claim() noexcept;
    /// 放弃认领：认领的条目被丢弃
    [[nodiscard]] Code drop_claim() noexcept;

    /// 开一个中断询问位置：代次要是当前的，同一时刻只有一个
    [[nodiscard]] Code open_interrupt(uint64_t requestId, uint64_t epoch) noexcept;
    /// 应答一个中断询问：编号与代次都要对，而且只成功一次；取消之后迟到的应答返回 `Stale`
    [[nodiscard]] Code resolve_interrupt(uint64_t requestId, uint64_t epoch) noexcept;

private:
    /// 压缩的 cut 是否安全：没有未配对调用，或者 cut 不晚于它的位置
    [[nodiscard]] bool cutSafe(uint64_t cut) const noexcept;

    SessionRecord rec_{};
};

} // namespace agentxx::verify
