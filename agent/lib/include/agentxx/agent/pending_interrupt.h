#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "asio/steady_timer.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::graph {
class CancelToken;
}

namespace agentxx {
namespace agent {

class AgentHost;
class Session;

/// 待处理中断的当前状态
enum class PendingInterruptStatus : uint8_t {
    Pending = 0, ///< 等待用户处理
    Handled,     ///< 已提交 (有结果)
    Canceled,    ///< 用户取消
    Timeout,     ///< 等待超时
    Invalid,     ///< 失效 (源会话终止/回收)
};

/// 状态文本 (应答失败时回给客户端; 待处理时为空串)
std::string_view pendingInterruptStatusText(PendingInterruptStatus status) noexcept;

/// 发起一次中断询问的参数
struct PendingInterruptAsk {
    std::string               agentId;   ///< 源会话所在 agent 的 id
    std::string               sessionId; ///< 源会话 id
    std::string               agentType; ///< agent 类型 (显示用)
    std::string               node;      ///< 中断源节点名
    std::string               handle;    ///< 中断 handle 名 (空时从 argJson 里取)
    std::string               argJson;   ///< 中断参数 JSON (含 ui 描述)
    std::chrono::milliseconds timeout{0}; ///< 等待超时; <=0 表示不限
};

/// 待处理中断表 (进程级; 仅容器 io 线程访问)
///
/// - 任何会话的中断询问都在这里登记: 往源会话展示历史写一条带中断信息的提示
///   (Role::Tip + TipInterrupt), 并把全量待处理列表推给所有已连接客户端
/// - 客户端的应答按 (agentId, sessionId, interruptId) 定位到这里 (先到先得),
///   再交给等待方
/// - 超时 / 源会话终止 / 容器关闭时把条目从列表移除并更新提示状态
class PendingInterruptCenter {
public:
    /// 等应答用的通道载荷
    struct Answer {
        utilxx_base::Json values   = utilxx_base::Json::object();
        bool              canceled = false;
        /// false = 没等到答案 (条目已失效/被移除)
        bool matched = false;
    };

    explicit PendingInterruptCenter(AgentHost& host);
    ~PendingInterruptCenter();

    PendingInterruptCenter(const PendingInterruptCenter&)            = delete;
    PendingInterruptCenter& operator=(const PendingInterruptCenter&) = delete;

    /// 发起一次中断询问并等应答
    /// - 返回 `{"values": {...}}` (有结果)、`{"__Canceled__": true}` (取消)
    ///   或空数组 (超时/没人回答)
    asio::awaitable<utilxx_base::Json> ask(
        PendingInterruptAsk                           ask,
        std::shared_ptr<Session>                      session,
        std::shared_ptr<neograph::graph::CancelToken> cancelToken
    );

    /// 客户端提交一条应答
    /// - 成功叫醒等待方并返回 true; 找不到 (已处理/已失效/不存在) 返回 false,
    ///   并在 outStatus 给出当前状态
    /// - 重启恢复出来的条目 (还没有轮次在等) 记下答案后经会话的输入入口请求一轮恢复轮次
    bool resolve(
        std::string_view        agentId,
        std::string_view        sessionId,
        int64_t                 interruptId,
        utilxx_base::Json       values,
        bool                    canceled,
        PendingInterruptStatus* outStatus = nullptr
    );

    /// 源会话终止 / 被回收: 该会话名下未结束的中断标为失效
    void invalidateSession(std::string_view sessionId);

    /// 源会话的轮次被取消: 该会话名下待处理的中断按"已取消"结束
    /// - 等待方收到取消结果 (与轮次取消同一结论)
    void cancelSession(std::string_view sessionId);

    /// 某会话名下是否有待处理中断
    bool hasPendingForSession(std::string_view sessionId) const;

    /// 待处理列表 (pending 条目, 按创建顺序)
    std::vector<WirePendingInterrupt> pendingList() const;

    /// 全量列表消息 (含修订号)
    WirePendingInterrupts listMessage() const;

    /// 修订号加一并把全量列表推给所有已连接客户端
    void publishList();

    /// 从会话库读回该会话留下的待处理中断 (加载会话后调用)
    /// - 条目按原 interruptId / deadlineMs 恢复, 等着对应轮次重新询问时接上
    /// - Tip 消息已在展示历史里 (保持等待态)
    /// - 按原截止时间重新计时; 已经过了截止时间的直接按超时结束
    void restoreSession(const std::shared_ptr<Session>& session);

private:
    using ErrorCode = utilxx_base::AsioErrorCode;
    using Channel   = asio::experimental::concurrent_channel<void(ErrorCode, Answer)>;

    struct Entry {
        WirePendingInterrupt     info;
        std::string              tipMsgId; ///< 源会话展示历史里那条提示的消息 id
        std::shared_ptr<Session> session;  ///< 源会话 (写展示历史里的提示)
        std::shared_ptr<Channel> channel;
        utilxx_base::Json        ui; ///< 中断 ui 描述 (生成结果文本)
        /// 截止时间定时器 (有 deadlineMs 时建立; 条目结束时取消)
        std::shared_ptr<asio::steady_timer> timer;
    };

    /// 给条目挂截止时间定时器: 取消旧定时器, deadlineMs <= 0 时不再挂
    /// - 到点结束条目 (超时)、推列表并唤醒等待中的询问
    void armTimeoutTimer(int64_t interruptId, int64_t deadlineMs);

    /// 结束一条待处理中断: 从表里移除、更新提示状态、推全量列表
    /// - 条目已不在表里时忽略
    /// - 条目带了截止时间定时器时一并取消
    void finish(
        int64_t                            interruptId,
        PendingInterruptStatus             status,
        ViewMessage::TipInterruptStatus    tipStatus,
        const std::string&                 resultText
    );

    /// 把提示状态写进源会话展示历史并下发增量
    void writeTip(
        const std::shared_ptr<Session>& session,
        const std::string&              tipMsgId,
        int64_t                         interruptId,
        ViewMessage::TipInterruptStatus status,
        std::string_view                node,
        std::string_view                handle,
        std::string_view                resultText
    );

    /// 提示正文 (等待中断处理 + 来源)
    static std::string tipText(std::string_view node, std::string_view handle);

    AgentHost&                   host_;
    std::map<int64_t, Entry>     entries_;
    std::deque<int64_t>          order_;
    int64_t                      nextId_   = 1;
    uint64_t                     revision_ = 0;

    /// 恢复后还没人询问、但用户已经先答复了的中断结果
    /// - 键 = 会话 + 节点 + handle; 下次询问同名中断时直接取用
    struct StoredAnswer {
        utilxx_base::Json values;
        bool              canceled = false;
    };
    std::map<std::string, StoredAnswer, std::less<>> storedAnswers_;

    /// 把某会话的待处理条目写回会话库 meta (空时删掉该键)
    void persistSession(std::string_view sessionId, const std::shared_ptr<Session>& session);
};

} // namespace agent
} // namespace agentxx
