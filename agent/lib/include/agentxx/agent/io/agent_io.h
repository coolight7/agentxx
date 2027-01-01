#pragma once

#include "agentxx/agent/io/transport.h"
#include "agentxx/agent/io/client_event_sink.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// Agent 端点基类: 端点与它的对端之间的连接处理
///
/// 连接方式 (强制 transport: 两端点之间必须经 transport 连接, 进程内用 Channel):
///
///   client 端点 (ClientAgentIOBase 的子类) ◀── transport (Channel | WebSocket) ──▶ server 端点 (HostEndpoint)
///
/// 基类只放"一个端点与它的对端之间的连接处理":
/// - 收包循环 serveConnection(): 从 transport 读消息交给 onConnectionMessage(), 关闭后调 onConnectionClosed()
/// - 按连接发送 sendOnConnection(): 判空、判活、比较发送状态
/// - 请求序号 nextReqId()
///
/// 连接状态归各自子类: client 端点只连一个 server (ClientAgentIOBase 的 transport_),
/// server 端点 (HostEndpoint) 同时连接多个 client-io, 连接表在它自己那里。
///
/// 下文按接口角色标注:
/// - [双向]   client/server 端点都可用/需实现
/// - [client] 仅客户端端点应当实现或使用
/// - [server] 仅服务端端点 (被 BaseAgent 驱动的一侧) 应当实现或使用
/// - [client-io] 与 [server-io]:
///   - client 侧端点面对单个 server 端点 (或会话)
///   - server 侧端点 (HostEndpoint / AgentEndpoint) 支持连接多个 client-io (一对多 1:N),
///     使多个 UI (如终端 TUI/CLI、Web 界面等) 可同时连接查看并交互同一个 session
///   - 多 client-io 下的数据归属与转发规则:
///     - 会话状态 (当前模型/会话绑定/消息队列/上下文统计) 只由 server 端点持有并修改,
///       client-io 之间不直接通信; client-io 的操作都发给它执行
///     - 请求/应答只回发起方: 带 requestId 的应答、查询结果 (模型/上下文/会话列表/
///       历史分页/目录/组件清单)、增删模型结果
///     - 状态变更广播给所有 client-io: 实时增量、轮次结果、上下文统计、消息队列、
///       中断询问与结束、权限状态、模型变更 (WireModelInfo changed=true)、
///       会话重命名结果、会话切换后的同步 (WireSyncPayload 带 sessionId)
///     - 每个 client-io 自己的偏好 (如 WireHello.historyTail) 按连接记录, 互不影响
class AgentIOBase {
public:

    virtual ~AgentIOBase();

    /// 分配一个请求序号 (请求必须带 requestId 且必有一条应答; 不关心应答的调用方
    /// 用完丢弃即可, 应答会被应答分发器按 requestId 丢弃)
    uint64_t nextReqId() noexcept {
        return ++requestIdSeq_;
    }

    /// 经一条连接发送消息 (判空、判活、比较发送状态; 不依赖端点实例)
    /// - 返回 false = 未发送 (连接为空、连接已断开, 或传输队列满 / 已关闭)
    static bool sendOnConnection(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        WireMessage                                  msg
    );

    /// 收包循环: 从 transport 读消息交给 onConnectionMessage(), 循环结束后调 onConnectionClosed()
    /// - 应在协程中 co_await 调用; transport 关闭时自然退出
    /// - transport 为空时立即返回
    asio::awaitable<void> serveConnection(std::shared_ptr<AgentIOTransportBase> transport);

protected:

    /// 收到一条消息 (子类按连接分发)
    virtual void onConnectionMessage(
        const std::shared_ptr<AgentIOTransportBase>& from,
        WireMessage                                  msg
    ) = 0;

    /// 连接已结束 (transport 不再可读; 子类清理该连接的状态)
    virtual void onConnectionClosed(const std::shared_ptr<AgentIOTransportBase>& /*from*/) {}

    /// 请求序号: 连接上的请求共用这一套号 (定时器 / 界面 / FFI 调用), 可能跨线程分配
    std::atomic<uint64_t> requestIdSeq_{0};
};

/// client 端点基类: 只连接一个 server 的端点 (界面与嵌入式)
///
/// 两端点之间为对称的消息传递模型:
/// - 发送: 本端调用 sendToPeer() 经 transport 发送 WireMessage 到对端
/// - 接收: runTransportLoop() 收对端消息 → onPeerMessage() 分发到 onXXX 被动回调
///
/// 子类: TUIClientAgentIO / StdIOClientAgentIO / EmbeddedClientAgentIO
class ClientAgentIOBase : public AgentIOBase {
public:

    virtual ~ClientAgentIOBase();

    // -----------------------------------------------------------------------
    // 主动发送 [client] (唯一出站口)
    // -----------------------------------------------------------------------

    /// 向对端发送消息 (经 transport)
    /// - 必须先 setTransport; 未设置时记录错误日志并返回 false
    /// - 返回 false = 未发送 (未设置传输, 或传输队列满 / 已关闭)
    virtual bool sendToPeer(WireMessage msg);

    /// 默认根 id (客户端在 hello_ack.agents 里取 primary 的那个; 缺省 `root`)
    /// - 各请求方法用它填消息的 `agentId`
    void               setAgentId(std::string agentId);
    const std::string& agentId() const noexcept {
        return agentId_;
    }

    /// 请求取消指定会话当前轮次 [client]
    /// - 返回值是本次请求的 `requestId` (应答按它配对; 不关心应答的调用方忽略即可)
    virtual uint64_t requestCancel(std::string sessionId);

    /// 关注一个会话 [client]: 服务端回 `reply.data = {workDir, title}`, 随后推该会话的状态
    /// - `historyTail`: 展示历史尾窗条数 (-1 = 用服务端默认值, 0 = 完整同步, >0 = 只发末尾这么多条)
    /// - `language`: 界面语言 (空 = `en`; 配置显式指定语言时服务端忽略它)
    /// - `lastSeq` / `afterViewSeq`: 重连后续收的序号 (首次关注传 0)
    virtual uint64_t requestSessionFocus(
        std::string sessionId,
        int32_t     historyTail = -1,
        std::string language    = {},
        uint64_t    lastSeq      = 0,
        uint64_t    afterViewSeq = 0
    );

    /// 取消关注一个会话 [client]: 服务端不再向本连接推该会话的消息
    virtual uint64_t requestSessionUnfocus(std::string sessionId);

    /// 请求切换指定会话的模型 [client]
    virtual uint64_t requestSelectModel(std::string sessionId, std::string model);

    /// 请求拉取会话启动信息 (MCP/Skill/Memory) [client]
    /// - 客户端启动后调用一次; 服务端以 `reply.data = {notifications[]}` 回应
    virtual uint64_t requestAppendComponentInfo(std::string sessionId);

    /// 请求拉取 viewMessages 历史分页 [client]
    /// - 长会话恢复时服务端仅同步末尾窗口 (initialSyncTailCount), 客户端在
    ///   用户向上滚动到窗口顶部时分页拉取更早历史; 服务端以
    ///   `reply.data = {startIndex, totalCount, messages[]}` 回应
    ///   (绝对下标区间 [beforeIndex-count, beforeIndex))
    /// - beforeIndex == 0 表示"从末尾向前取 count 条"; count == 0 用服务端默认页大小
    virtual uint64_t
        requestViewMessagesPage(std::string sessionId, uint64_t beforeIndex, uint32_t count);

    /// 请求分页拉取持久化会话列表 [client] (会话选择弹窗数据源)
    /// - keyset 游标语义: 返回按最近活动时间降序排列中、排序位置严格位于游标
    ///   (beforeMs, beforeId) 之后的至多 count 条; beforeMs <= 0 表示从最新开始
    /// - 客户端先加载最新一页, 用户浏览到列表末尾时以上一页最后一条为游标续取,
    ///   避免一次性加载全部会话; 服务端以 `reply.data = {sessions[], totalCount,
    ///   hasMore, totalBytes}` 回应
    /// - `keyword` 非空时按关键词检索 (标题或正文子串): 服务端忽略
    ///   游标字段, 一次返回命中项 (含命中片段), 客户端按"检索结果"整体替换列表
    /// - [kinds] 会话种类过滤: 空 = 只列根会话 (`agent`); 带 `subagent` 时
    ///   一并列出派生会话
    virtual uint64_t requestSessionListPage(
        int64_t                         beforeMs,
        std::string                     beforeId,
        uint32_t                        count,
        std::string                     keyword = {},
        const std::vector<std::string>& kinds   = {}
    );

    /// 重命名会话 [client]
    /// - 服务端把标题持久化到会话库, 以 `reply.data = {title}` 回应成功/失败原因
    virtual uint64_t requestRenameSession(std::string sessionId, std::string title);

    /// 插件数据上行 [client]: 服务端把数据发布到对应根的事件总线
    /// - `topic` 必须是 `agentxx.client.*` (服务端校验, 不通过回 invalid_args)
    /// - 返回值是本次请求的 requestId (应答无人配对, 失败时客户端只记日志)
    virtual uint64_t requestPluginDataUp(std::string topic, std::string data);

    /// 发送用户输入到对端 [client]
    /// - 是否首轮由服务端自行管理; 模型切换经 requestSelectModel
    /// - 发送后通知事件接收器 (ClientEventSink::onUserInput)
    /// - 应答的 `data = {status, delivery, itemId, reason?, detail?}` (被拒绝时
    ///   `status = rejected`)
    virtual uint64_t sendUserInput(std::string sessionId, std::string text);

    /// 服务端就绪通知 [client] (默认空实现, 客户端端点按需覆写):
    /// - 本地模式: 本地运行壳 (LocalHostRuntime) 在会话驱动循环启动前调用,
    ///   表示 init() 等启动工作完成、可以开始处理用户输入
    /// - 远程模式: 连接握手完成后由连接协程调用
    /// 客户端 (TUI) 据此解除"启动中"输入限制并刷新待发送队列
    /// - 基类默认实现通知事件接收器 (ClientEventSink::onReady); 覆写方应调用
    ///   基类实现 (或自行 emitEventSink)
    virtual void onServerReady();

    /// 运行壳即将关闭 [client] (默认空实现, 客户端端点按需覆写):
    /// - 由启动壳 ([LocalHostRuntime]) 在发起关闭时、关闭 transport 之前调用
    /// - 客户端端点在此处理"还挂着的交互": 失败待应答的中断、冲刷增量合批、
    ///   通知上层不再有事件 —— 关掉 transport 之后这些动作都发不出去
    virtual void onRuntimeStopping() {}

    /// 服务端启动进度通知 [client] (默认空实现, 客户端端点按需覆写):
    /// - 本地模式: 启动阶段的各步 (加载 MCP/Skill/Memory/RAG/CodeGraph 等)
    ///   经 AgentContext::initNotifier → 本接口逐步上报,
    ///   客户端 (TUI) 据此在"启动中"banner 中展示当前正在执行的操作
    /// - 由 agent 线程同步调用, 实现须自行加锁同步
    virtual void onServerProgress(std::string_view /*step*/) {}

    // -----------------------------------------------------------------------
    // Transport 管理 [client]
    // -----------------------------------------------------------------------

    /// 设置传输层 (构造后注入; 端点间通信前必须设置)
    virtual void setTransport(std::shared_ptr<AgentIOTransportBase> transport);

    /// 获取传输层 (可能为 nullptr)
    virtual std::shared_ptr<AgentIOTransportBase> transport() const noexcept;

    /// 设置事件接收器 (client 插件系统等扩展点的被动回调入口)
    /// - 由模式启动时 (mode_runners) 注入; 端点是 sink 的持有方 (shared_ptr)
    void setEventSink(std::shared_ptr<ClientEventSink> sink);

    /// 获取事件接收器 (可能为 nullptr)
    std::shared_ptr<ClientEventSink> eventSink() const noexcept {
        return eventSink_;
    }

    /// 运行接收循环: 从 transport 读消息并 dispatch 到 onPeerMessage
    /// - 应在协程中 co_await 调用; transport 关闭时自然退出
    /// - 未设置 transport 时立即返回
    virtual asio::awaitable<void> runTransportLoop();

protected:

    // -----------------------------------------------------------------------
    // 事件接收器辅助 [client] (子类在关键路径调用; 空 sink 时为 no-op)
    // -----------------------------------------------------------------------

    /// 转发事件到接收器 (sink 为空时跳过; 调用方线程即回调线程 —— 须为
    /// client io 线程, 符合 ClientEventSink 线程约定)
    template<typename Fn>
    void emitEventSink(Fn fn) const {
        if (eventSink_) {
            fn(*eventSink_);
        }
    }

    // -----------------------------------------------------------------------
    // 被动接收回调 [client] (仅由 onPeerMessage 分发调用, 外部不应直接调用)
    // -----------------------------------------------------------------------

    /// 增量事件推送 (流式 token、tool 生命周期、轮次边界)
    virtual void onDelta(const WireDelta& delta) = 0;

    /// 完整/部分同步 (从 viewMessages 校准 client 状态)
    virtual void onSync(const WireSyncPayload& payload) = 0;

    /// 轮次结束通知
    virtual void onTurnResult(const WireTurnResult& /*result*/) {}

    /// 上下文统计更新
    virtual void onContextStats(const WireContextStats& /*stats*/) {}

    /// 处理从 transport 收到的对端消息 [client] (子类覆写以分发到具体处理器)
    /// - 默认实现: 按消息类型分发到 onDelta/onSync/onTurnResult/onContextStats
    /// - 客户端子类额外处理 InterruptRequest 等消息
    virtual void onPeerMessage(WireMessage msg);

    /// 收到一条连接消息: client 端点只有一个对端, 直接交给 onPeerMessage
    void onConnectionMessage(
        const std::shared_ptr<AgentIOTransportBase>& from,
        WireMessage                                  msg
    ) override;

    // -----------------------------------------------------------------------
    // 握手与待处理中断 (子类收到对应消息时调这两个入口; 对比新旧与重发在这里)
    // -----------------------------------------------------------------------

    /// 收到一次握手应答 (子类在处理 WireHelloAck 时调用)
    /// - 首次只记下; 传输层重连后再收到时, 按上次关注的参数给每个会话重发关注
    ///   (带 transport 记着的 delta / 展示历史序号续传)
    void handleHelloAck(const WireHelloAck& ack);

    /// 收到待处理中断全量列表 (子类在处理 WirePendingInterrupts 时调用)
    /// - 与上一份比较: 新出现的条目调 onInterruptAppeared, 消失的调 onInterruptDisappeared
    void handlePendingInterrupts(const WirePendingInterrupts& list);

    /// 新出现一条待处理中断 (子类实现怎么问用户; 默认不处理)
    virtual void onInterruptAppeared(const WirePendingInterrupt& /*item*/) {}

    /// 一条待处理中断已消失 (超时 / 取消 / 别的连接答了; 默认不处理)
    virtual void onInterruptDisappeared(const WirePendingInterrupt& /*item*/) {}

    std::string                           agentId_ = "root";
    std::shared_ptr<AgentIOTransportBase> transport_;
    std::shared_ptr<ClientEventSink>      eventSink_;

private:

    /// 关注过的会话及当时的关注参数 (重连后按它重新关注)
    struct FocusRequest {
        int32_t     historyTail = -1;
        std::string language;
    };

    /// 已经收到过成功的 hello_ack (再次收到 = 传输层自动重连后的重新握手)
    bool helloAckSeen_ = false;
    /// 关注过的会话 (会话 id -> 关注参数)
    std::map<std::string, FocusRequest, std::less<>> focusRequests_;
    /// 最近一份待处理中断全量列表 (按 interruptId; 用来对比新增与消失)
    std::map<int64_t, WirePendingInterrupt> pendingInterrupts_;
};

} // namespace agent
} // namespace agentxx
