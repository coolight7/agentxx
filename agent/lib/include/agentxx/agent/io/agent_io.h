#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/transport.h"
#include "agentxx/agent/io/client_event_sink.h"
#include "asio/awaitable.hpp"
#include "asio/this_coro.hpp"
#include "fmt/format.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace agentxx::middleware {
class EventBus;
} // namespace agentxx::middleware

namespace agentxx::events {
class EventBus;
} // namespace agentxx::events

namespace agentxx {
namespace agent {

/// Agent 端点基类: 定义 client/server 之间的操作约定
///
/// 连接方式 (强制 transport: 两端点之间必须经 transport 连接, 进程内用 Channel):
///
///   BaseAgent ──进程内直调──▶ server 端点 (HostEndpoint / AgentEndpoint / SessionRuntime)
///            sendToPeer(事件)/        │ transport (Channel | WebSocket)
///            getInput/handleInterrupt ▼
///                                client 端点 (TUIClientAgentIO / StdIOClientAgentIO)
///
/// 两端点之间为对称的消息传递模型:
/// - 发送: 本端调用 sendToPeer() 经 transport 发送 WireMessage 到对端
/// - 接收: runTransportLoop() 收对端消息 → onPeerMessage() 分发到 onXXX 被动回调
///
/// 子类:
/// - TUIClientAgentIO / StdIOClientAgentIO: 客户端渲染端点
/// - SessionRuntime: 服务端会话运行时 (被 BaseAgent 驱动; 由 AgentEndpoint 持有, 经 HostEndpoint 分发)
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
///     - 请求/应答只回发起方: 带 reqId 的应答、查询结果 (模型/上下文/会话列表/
///       历史分页/目录/组件清单)、增删模型结果
///     - 状态变更广播给所有 client-io: 实时增量、轮次结果、上下文统计、消息队列、
///       中断询问与结束、权限状态、模型变更 (WireModelInfo changed=true)、
///       会话重命名结果、会话切换后的同步 (WireSyncPayload 带 sessionId)
///     - 每个 client-io 自己的偏好 (如 WireHello.historyTail) 按连接记录, 互不影响
class AgentIOBase {
public:

    virtual ~AgentIOBase();

    // -----------------------------------------------------------------------
    // 主动发送 [双向] (唯一出站口)
    // -----------------------------------------------------------------------

    /// 向对端发送消息 (经 transport)
    /// - 必须先 setTransport; 未设置时记录错误日志并返回 false
    /// - 返回 false = 未发送 (未设置传输, 或传输队列满 / 已关闭)
    /// - virtual: 会话 IO 适配器 (SessionIOAdapter) 覆写以把消息交给所属的会话运行时
    virtual bool sendToPeer(WireMessage msg);

    /// 默认根 id (客户端在 hello_ack.agents 里取 primary 的那个; 缺省 `root`)
    /// - 各请求方法用它填消息的 `agentId`
    void               setAgentId(std::string agentId);
    const std::string& agentId() const noexcept {
        return agentId_;
    }

    /// 分配一个请求序号 (请求必须带 reqId 且必有一条应答; 不关心应答的调用方
    /// 用完丢弃即可, 应答会被应答分发器按 reqId 丢弃)
    uint64_t nextReqId() noexcept {
        return ++reqIdSeq_;
    }

    /// 请求取消指定会话当前轮次 [client]
    /// - 返回值是本次请求的 `reqId` (应答按它配对; 不关心应答的调用方忽略即可)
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
    virtual uint64_t requestSessionListPage(
        int64_t     beforeMs,
        std::string beforeId,
        uint32_t    count,
        std::string keyword = {}
    );

    /// 重命名会话 [client]
    /// - 服务端把标题持久化到会话库, 以 `reply.data = {title}` 回应成功/失败原因
    virtual uint64_t requestRenameSession(std::string sessionId, std::string title);

    /// 插件数据上行 [client]: 服务端把数据发布到对应根的事件总线
    /// - `topic` 必须是 `agentxx.client.*` (服务端校验, 不通过回 invalid_args)
    /// - 返回值是本次请求的 reqId (应答无人配对, 失败时客户端只记日志)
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

    /// 中断等待超时 (服务端会话端点覆写: 等待客户端应答的中断询问超时; <=0 = 不限)
    /// - 默认 0: 不是会话驱动端点的实现不提供超时
    virtual std::chrono::milliseconds interruptTimeout() const {
        return std::chrono::milliseconds{0};
    }

    /// 展示历史被整段替换后通知 [server] (默认空实现, 服务端端点按需覆写)
    /// - 插件接口表的 `set_view_messages` 改写展示历史后调用: 旧行已全部删掉重写,
    ///   id 也重新分配过, 客户端副本没有可用的增量, 只能整段重建
    /// - 实现见 [SessionRuntime::onViewMessagesReplaced] (重推一次尾部同步)
    virtual void onViewMessagesReplaced() {}

    /// 服务端启动进度通知 [client] (默认空实现, 客户端端点按需覆写):
    /// - 本地模式: server-io 的 init() 各启动阶段 (加载 MCP/Skill/Memory/
    ///   RAG/CodeGraph 等) 经 AgentContext::initNotifier → 本接口逐步上报,
    ///   客户端 (TUI) 据此在"启动中"banner 中展示当前正在执行的操作
    /// - 由 agent 线程同步调用, 实现须自行加锁同步
    virtual void onServerProgress(std::string_view /*step*/) {}

    // -----------------------------------------------------------------------
    // 拉取接口 [双向] (调用方: server 侧由 BaseAgent 驱动循环调用,
    //                   client 侧由本端输入循环/onPeerMessage 调用)
    // -----------------------------------------------------------------------

    /// 获取用户输入 (协程阻塞直到有输入; nullopt 表示输入结束)
    virtual asio::awaitable<std::optional<std::string>> getInput() = 0;

    /// 统一的 HIL 处理: 用于权限询问、中断输入收集等所有用户交互场景
    /// - server 侧: 经会话总线 (registerOnBus) 被 BaseAgent 的中断流程调用, 由容器
    ///   待处理中断表汇总并等待界面应答
    /// - client 侧: 由 onPeerMessage 按服务端推送的待处理中断列表调用
    virtual asio::awaitable<utilxx_base::Json> handleInterrupt(
        std::string_view sessionId,
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    ) = 0;

    // -----------------------------------------------------------------------
    // Transport 管理 [双向]
    // -----------------------------------------------------------------------

    /// 设置传输层 (构造后注入; 端点间通信前必须设置)
    virtual void setTransport(std::shared_ptr<AgentIOTransportBase> transport);

    /// 获取传输层 (可能为 nullptr; 服务端支持多客户端时返回当前/首个传输层)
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

    // -----------------------------------------------------------------------
    // 事件总线 [server] (仅被 BaseAgent 驱动的端点使用)
    // -----------------------------------------------------------------------

    /// 在会话总线上注册本 IO 的事件处理器 (interrupt / permission)
    /// - 由 BaseAgent::runTurnAsync 调用
    /// - 重复调用会先移除上一次注册的处理器, 避免 handler 累积、泄漏与悬空 this
    virtual void registerOnBus(std::shared_ptr<agentxx::events::EventBus> sessionBus);

    /// 中断结果是否包含已确认的输入值 (空对象 = 取消/过期, 不注册规则)
    /// - 权限应答据此判定用户是否真的提交了表单: 结果为已确认的输入值时,
    ///   应答中的 remember (是否"记住本次选择") 才有效
    static bool confirmedValues(const utilxx_base::Json& values);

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
    // - server 端点不会从 client 收到这些消息, 以空实现满足纯虚约定即可
    // -----------------------------------------------------------------------

    /// 增量事件推送 (流式 token、tool 生命周期、轮次边界)
    virtual void onDelta(const WireDelta& delta) = 0;

    /// 完整/部分同步 (从 viewMessages 校准 client 状态)
    virtual void onSync(const WireSyncPayload& payload) = 0;

    /// 轮次结束通知
    virtual void onTurnResult(const WireTurnResult& /*result*/) {}

    /// 上下文统计更新
    virtual void onContextStats(const WireContextStats& /*stats*/) {}

    /// 处理从 transport 收到的对端消息 [双向] (子类覆写以分发到具体处理器)
    /// - 默认实现: 按消息类型分发到 onDelta/onSync/onTurnResult/onContextStats
    /// - 客户端子类额外处理 InterruptRequest; 服务端子类额外处理 UserInput/Cancel 等
    virtual void onPeerMessage(WireMessage msg);

    /// 从已注册的总线上移除本 IO 的处理器 (若总线仍存活)
    void unregisterFromBus();

    std::string                              agentId_ = "root";
    /// 请求序号: 连接上的请求共用这一套号 (定时器 / 界面 / FFI 调用), 可能跨线程分配
    std::atomic<uint64_t>                    reqIdSeq_{0};
    std::shared_ptr<AgentIOTransportBase>    transport_;
    std::shared_ptr<ClientEventSink>         eventSink_;
    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t                                   interruptServerId_  = 0;
    size_t                                   permissionServerId_ = 0;
};

} // namespace agent
} // namespace agentxx
