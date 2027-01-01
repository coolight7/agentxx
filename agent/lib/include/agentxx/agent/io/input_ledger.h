#pragma once

#include "agentxx/agent/conversation_types.h"
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class SessionStore;
class Session;

/// 会话输入记录的持久化 (session.db 的 session_input 表)
///
/// - 输入受理 (admitted) / 投递 (promoted) / 丢弃 (dropped) 各写一条记录
/// - 同时记着本进程刚受理的条目 id: 重启恢复时据此跳过本进程写过的记录
/// - 没有会话库 (内存模式) 时只在进程内记本地集合, 不写库
class InputLedger {
public:
    explicit InputLedger(std::string sessionId);

    /// 写入一条已受理输入
    /// - `admittedSeq` 为受理时的会话 delta seq (0 = 当时没有会话)
    /// - `session` 非空时把这次写入算进受检会话模块的日志进度
    void persistAdmitted(
        const std::shared_ptr<SessionStore>& store,
        const std::shared_ptr<Session>&      session,
        const MessageQueueItem&              item,
        uint64_t                             requestId,
        int64_t                              admittedSeq
    );

    /// 写入输入状态 (promoted 带 promotedSeq; 其余如 dropped 传 0)
    void persistStatus(
        const std::shared_ptr<SessionStore>& store,
        const std::shared_ptr<Session>&      session,
        std::string_view                     id,
        std::string_view                     status,
        uint64_t                             promotedSeq = 0
    );

    /// 读出上次进程遗留的未投递输入 (status = admitted)
    /// - 跳过本进程刚受理的条目, 以及 `queuedIds` 里已经在队列中的条目
    /// - 载荷读不出或内容为空的条目标记为 dropped, 不返回
    /// - 有记录时清空本地集合 (与重启恢复一次性的语义对应)
    /// - `session` 非空时写入也计入受检会话模块的日志进度
    std::vector<MessageQueueItem> loadPending(
        const std::shared_ptr<SessionStore>& store,
        const std::shared_ptr<Session>&      session,
        const std::vector<std::string>&      queuedIds
    );

private:
    std::string                        sessionId_;
    std::set<std::string, std::less<>> locallyAdmitted_;
};

} // namespace agent
} // namespace agentxx
