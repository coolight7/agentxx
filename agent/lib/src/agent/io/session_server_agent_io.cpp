#include "agentxx/agent/io/session_server_agent_io.h"
#include "agentxx/event/naming.h"

#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/context_stats_wire.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/control/identity.h"
#include "agentxx/event/event_stream.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/tools/host_tool.h"
#include "agentxx/util/exception.h"
#include "asio/bind_cancellation_slot.hpp"
#include "asio/cancel_after.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/dispatch.hpp"
#include "asio/redirect_error.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx/async_offload.h"
#include "utilxx/crypto.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <set>

namespace agentxx {
namespace agent {

/// 增量补拉单次最多回补的展示消息条数
/// - 超过该值说明客户端离线时间很长, 回退完整/尾窗同步, 避免一次传输过大
static constexpr size_t kIncrementalReplayMaxMessages = 512;

/// 会话切换期间最多暂存的消息条数 (见 [SessionServerAgentIO::stashWhileSwitching])
/// - 切换窗口 = 目标会话历史加载耗时, 正常只有 1~2 条 (切换后紧随的模型选择/输入)
/// - 超过上限说明对端在切换尚未完成时持续发消息: 不再暂存, 照常分发让它拿到
///   明确的拒绝结果, 好过无上限堆积
static constexpr size_t kMaxStashedWhileSwitching = 64;

/// 后台任务状态变化后的合并窗口 (毫秒)
/// - 一批变化 (连续提交 / 批量取消) 只推一次统计; 再久用户就会觉得"没反应"
static constexpr int64_t kAsyncWorksChangeDelayMs = 100;

/// 还有排队/运行中的任务时的续推间隔 (毫秒)
/// - 界面上的"已跑时长"由服务端当场算, 不续推就会停在最后一次推送的值
static constexpr int64_t kAsyncWorksTickMs = 1000;

/// 单个消息级 op 进重放缓冲的字节上限 (超过则只广播, 不入缓冲)
/// - 缓冲按条数计 (config_.deltaBufferCap), 一条 MB 级的工具行会把整窗口挤掉;
///   丢掉的 token/行靠 afterViewSeq 增量补拉与定稿行的 upsert 补回来
static constexpr size_t kDeltaBufferMaxMsgBytes = 64 * 1024;

/// 粗略估算一个 op 的载荷字节 (不序列化: 这里只看量级, 不进缓存)
static bool deltaTooLargeForReplay(const WireDelta& delta) {
    size_t bytes = delta.text.size() + delta.msgId.size();
    if (delta.message) {
        bytes += delta.message->text.size();
        if (delta.message->tool) {
            bytes += delta.message->tool->toolResult.size();
        }
    }
    return bytes > kDeltaBufferMaxMsgBytes;
}

/// 会话标题规范化: 去首尾空白、换行/制表符折叠为空格、限长
/// - 标题是会话列表里的单行文本, 不是正文: 多行内容会被截断为一行
/// - 超长截断按 UTF-8 字符边界处理, 避免产生半个字符
static std::string normalizeSessionTitle(std::string_view raw) {
    static constexpr size_t kMaxTitleChars = 120;
    std::string             out;
    out.reserve(std::min(raw.size(), kMaxTitleChars * 4));
    bool   lastWasSpace = true; // 前导空白一并去掉
    size_t chars        = 0;
    for (size_t i = 0; i < raw.size();) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        const size_t len = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (i + len > raw.size()) {
            break; // 尾部不完整的多字节序列直接丢弃
        }
        const bool isSpace = (c == ' ' || c == '\t' || c == '\r' || c == '\n');
        if (isSpace) {
            lastWasSpace = true;
        } else {
            if (lastWasSpace && !out.empty()) {
                out.push_back(' ');
                ++chars;
            }
            if (chars >= kMaxTitleChars) {
                break;
            }
            out.append(raw.substr(i, len));
            ++chars;
            lastWasSpace = false;
        }
        i += len;
    }
    return out;
}

/// 会话列表/检索请求的统一取数实现
///
/// 三种形态共用同一条消息 (`WireListSessions`):
/// - 关键词非空: 按标题/展示历史正文检索 (忽略游标字段), 命中片段随条目回传
/// - limit > 0:  keyset 游标分页, 只返回一页 + 总数/续取标志
/// - 其余:        旧行为全部列举
///
/// 目录扫描与 SQLite 读取属阻塞 I/O, 调用方负责把它卸载到线程池执行。
static WireSessionList
    listSessionsFor(const WireListSessions& req, agentxx::agent::SessionStore& store) {
    // 占用总计: 汇总返回条目的字节数 (分页/检索时是这一页的量, 全部列举时是总量)
    auto sumBytes = [](const std::vector<SessionInfo>& sessions) -> uint64_t {
        uint64_t total = 0;
        for (const auto& item : sessions) {
            total += item.storeBytes;
        }
        return total;
    };
    if (!req.keyword.empty()) {
        auto                     hits = store.searchSessions(req.keyword, req.limit);
        std::vector<SessionInfo> sessions;
        sessions.reserve(hits.size());
        for (auto& hit : hits) {
            SessionInfo info = std::move(hit.info);
            // 正文命中时把命中片段带上, 客户端在列表第二行展示"命中的是哪一段"
            info.snippet = std::move(hit.snippet);
            sessions.push_back(std::move(info));
        }
        // 检索不做分页: 一次返回全部命中 (数量上限由 SessionStore::kSearchDefaultLimit
        // / 客户端传入的 limit 决定), hasMore 恒为 false
        const auto count = static_cast<uint64_t>(sessions.size());
        const auto bytes = sumBytes(sessions);
        return WireSessionList{std::move(sessions), count, false, bytes};
    }
    if (req.limit > 0) {
        const auto p     = store.listSessionsPage(req.beforeMs, req.beforeId, req.limit);
        const auto bytes = sumBytes(p.sessions);
        return WireSessionList{std::move(p.sessions), p.totalCount, p.hasMore, bytes};
    }
    // 旧行为全部列举 (totalCount/hasMore 旧客户端不处理)
    auto       sessions = store.listSessions();
    const auto bytes    = sumBytes(sessions);
    return WireSessionList{std::move(sessions), 0, false, bytes};
}

// ---------------------------------------------------------------------------
// 主程序约定事件 (host convention events)
//
// 主程序以 `agentxx.agent.host.*` 主题向总线发布约定事件, 经 subscribePluginEvents
// 的前缀订阅原样转发为 WirePluginData 到客户端, 同时可被 agent 侧插件直接订阅。
// 用于解决跨进程/分端部署时 "一次性状态事件先于订阅发布而丢失" 与
// "对端插件可用性不可知" 问题 (主题名见 `agentxx/event/events.h` 的 `Topic`):
//
// - `agentxx.agent.host.client_attached`: 载荷 {"sessionId":"..."}。端点就绪后发布
//   (subscribePluginEvents 注册成功时 + handleHello 握手完成时各一次; 重复
//   发布无害 —— 状态快照重发是幂等的)。双端插件约定: 收到后重发当前完整
//   状态快照 (如 codegraph 的 status/progress), 使晚接入/晚订阅的客户端
//   立即得到正确显示。
// - `agentxx.agent.host.server_plugins`: 载荷 {"plugins":[{"name","version",
//   "interfaces":[...]},...]} (服务端已加载的 agent 侧插件结构化信息), 随
//   handleHello 发布。client 插件经 EVT_PLUGIN_DATA 或 get_client_state
//   ("agentPlugins") 查询对端可用性与声明的接口, 缺失时可降级提示, 避免
//   静默丢弃造成"操作成功"假象。
// - `agentxx.client.host.client_interfaces`: 载荷 {"sessionId","interfaces":[...]}
//   (client 主程序支持的接口名集合)。由客户端在 READY 时经上行插件数据通道
//   上报 (ClientPluginManager::onReady); controller 与 client 是 1:N (同
//   会话可多 client 接入/重连), 服务端不存储, 仅在 WirePluginDataUp 分支
//   拦截并发布到 agent 总线 —— agent 侧插件订阅该主题按事件到达知道各 client
//   快照, 据此自适应 (如 emit_message_tip 在无 toast 接口的主程序上降级)。
static constexpr std::string_view kEvtClientAttached = agentxx::events::Topic::HostClientAttached;
static constexpr std::string_view kEvtServerPlugins = agentxx::events::Topic::HostServerPlugins;
/// 上行 WirePluginDataUp 对端缺失警告冷却 (同一插件名两次警告最小间隔)
static constexpr auto kUplinkWarnCooldown = std::chrono::seconds{30};

/// 向总线发布约定事件 (异步投递到总线 executor, 不阻塞调用方; 总线为空时跳过)
/// - 主题就是约定的全名, 不再拼接伪插件名
static void publishHostEvent(
    const std::shared_ptr<agentxx::events::EventBus>& bus,
    std::string_view                                  topic,
    std::string                                       dataJson
) {
    if (!bus) {
        return;
    }
    asio::co_spawn(
        bus->executor(),
        [bus, topic = std::string{topic}, data = std::move(dataJson)]() -> asio::awaitable<void> {
            co_await bus->publish(topic, data);
            co_return;
        },
        asio::detached
    );
}

SessionServerAgentIO::SessionServerAgentIO(
    asio::any_io_executor    ex,
    std::weak_ptr<BaseAgent> agent,
    Config                   config
) :
    ex_(std::move(ex)),
    agent_(std::move(agent)),
    config_(std::move(config)),
    collectTimer_(std::make_shared<asio::steady_timer>(ex_)),
    wakeChannel_(std::make_shared<WakeChannel>(ex_, 64)),
    asyncWorksStatsTimer_(std::make_shared<asio::steady_timer>(ex_)) {}

SessionServerAgentIO::~SessionServerAgentIO() {
    stopImpl();
}

// ---------------------------------------------------------------------------
// 多客户端 Transport 管理 (一对多 1:N)
// ---------------------------------------------------------------------------

void SessionServerAgentIO::setTransport(std::shared_ptr<AgentIOTransportBase> transport) {
    AgentIOBase::setTransport(transport);
    if (transport) {
        attachClient(std::move(transport));
    }
}

void SessionServerAgentIO::attachClient(
    std::shared_ptr<AgentIOTransportBase> transport,
    ClientOptions                         options
) {
    if (!transport) {
        return;
    }
    cancelGraceTimer();
    auto it = std::find(clients_.begin(), clients_.end(), transport);
    if (it == clients_.end()) {
        clients_.push_back(transport);
    }
    if (options.role == ClientOptions::Role::Control) {
        controlClients_.insert(transport);
    } else {
        controlClients_.erase(transport);
    }
    if (!transport_) {
        transport_ = transport;
    }
}

void SessionServerAgentIO::attachControlClient(std::shared_ptr<AgentIOTransportBase> transport) {
    attachClient(std::move(transport), ClientOptions{.role = ClientOptions::Role::Control});
}

bool SessionServerAgentIO::isControlClient(
    const std::shared_ptr<AgentIOTransportBase>& transport
) const {
    return transport && controlClients_.contains(transport);
}

void SessionServerAgentIO::cleanupClientResources(
    const std::shared_ptr<AgentIOTransportBase>& client
) {
    if (!client) {
        return;
    }
    // 这条连接要的广播不再转发 (订阅令牌逐条退)
    dropBroadcastWatch(client);
    controlClients_.erase(client);
    clientHistoryTail_.erase(client);
    // 该连接注册的 host tool 随连接一起消失, 否则工具列表里留下调不通的名字
    if (auto it = clientHostTools_.find(client); it != clientHostTools_.end()) {
        if (auto agent = agent_.lock();
            agent && agent->agentContext && agent->agentContext->toolRegistry) {
            for (const auto& name : it->second) {
                agent->agentContext->toolRegistry->unregisterTool(name);
            }
        }
        clientHostTools_.erase(it);
    }
}

void SessionServerAgentIO::detachClient(const std::shared_ptr<AgentIOTransportBase>& transport) {
    if (!transport) {
        return;
    }
    cleanupClientResources(transport);
    auto it = std::find(clients_.begin(), clients_.end(), transport);
    if (it != clients_.end()) {
        clients_.erase(it);
    }
    if (transport_ == transport) {
        transport_ = clients_.empty() ? nullptr : clients_.back();
    }
}

size_t SessionServerAgentIO::clientCount() const noexcept {
    return clients_.size();
}

bool SessionServerAgentIO::hasAliveClient() const noexcept {
    // 控制面端点不算: 它在命令执行完后才接入, 界面不在时不能因此阻止宽限期启动
    // (也用于判断是否需要推送中断过期通知与后台任务统计)
    for (const auto& t : clients_) {
        if (!t || controlClients_.contains(t)) {
            continue;
        }
        if (t->alive()) {
            return true;
        }
    }
    return false;
}

std::vector<std::shared_ptr<AgentIOTransportBase>> SessionServerAgentIO::clients() const {
    return clients_;
}

void SessionServerAgentIO::broadcastToClients(const WireMessage& msg) {
    for (auto it = clients_.begin(); it != clients_.end();) {
        auto& t = *it;
        if (!t || !t->alive()) {
            // 断开的连接同时清掉它在本端点上的记录 (广播订阅 / 历史尾窗 / host tool)
            cleanupClientResources(t);
            if (transport_ == t) {
                transport_.reset();
            }
            it = clients_.erase(it);
            continue;
        }
        t->send(msg);
        ++it;
    }
    if (!transport_ && !clients_.empty()) {
        transport_ = clients_.back();
    }
}

void SessionServerAgentIO::broadcastToClientsExcept(
    const std::shared_ptr<AgentIOTransportBase>& except,
    const WireMessage&                           msg
) {
    if (!except) {
        broadcastToClients(msg);
        return;
    }
    for (auto it = clients_.begin(); it != clients_.end();) {
        auto& t = *it;
        if (!t || !t->alive()) {
            cleanupClientResources(t);
            if (transport_ == t) {
                transport_.reset();
            }
            it = clients_.erase(it);
            continue;
        }
        if (t != except) {
            t->send(msg);
        }
        ++it;
    }
    if (!transport_ && !clients_.empty()) {
        transport_ = clients_.back();
    }
}

void SessionServerAgentIO::sendToClient(
    const std::shared_ptr<AgentIOTransportBase>& transport,
    WireMessage                                  msg
) {
    if (!transport) {
        // 未指定接收方 = 面向所有客户端
        sendToPeer(std::move(msg));
        return;
    }
    if (!transport->alive()) {
        // 指定的连接已经断开: 这条消息是发给它的应答, 不能漏给其他客户端
        XX_LOGD(
            "[session_ctrl] drop message to disconnected client (session={})",
            config_.sessionId
        );
        return;
    }
    transport->send(std::move(msg));
}

void SessionServerAgentIO::broadcastSync() {
    // 每个客户端在 hello 里声明的历史尾窗可能不同: 逐条按各自窗口构建快照
    for (auto it = clients_.begin(); it != clients_.end();) {
        auto& t = *it;
        if (!t || !t->alive()) {
            cleanupClientResources(t);
            if (transport_ == t) {
                transport_.reset();
            }
            it = clients_.erase(it);
            continue;
        }
        t->send(WireMessage{buildTailSync(effectiveSyncTailCount(t))});
        ++it;
    }
    if (!transport_ && !clients_.empty()) {
        transport_ = clients_.back();
    }
}

asio::awaitable<void> SessionServerAgentIO::runTransportLoop() {
    auto transport = transport_;
    if (!transport) {
        co_return;
    }
    co_await runTransportLoop(std::move(transport));
}

asio::awaitable<void>
    SessionServerAgentIO::runTransportLoop(std::shared_ptr<AgentIOTransportBase> transport) {
    if (!transport) {
        co_return;
    }
    while (transport->alive()) {
        auto msg = co_await transport->recv();
        if (!msg.has_value()) {
            break;
        }
        onPeerMessage(std::move(*msg), transport);
    }
}

// ---------------------------------------------------------------------------
// AgentIOBase: 主动发送 (BaseAgent 产出的事件经此广播给所有在线客户端)
// ---------------------------------------------------------------------------

void SessionServerAgentIO::sendBroadcastValue(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    const std::string&                          id,
    std::string_view                            payload
) {
    if (!sender) {
        return;
    }
    WirePluginData data;
    data.topic = id;
    data.data  = std::string{payload};
    sendToClient(sender, WireMessage{std::move(data)});
}

void SessionServerAgentIO::handleBroadcastWatch(
    const WireBroadcastWatch&                    req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->pluginManager) {
        XX_LOGD("[session_ctrl] broadcast_watch ignored: no plugin manager");
        return;
    }
    auto registry = agent->agentContext->pluginManager->broadcasts();
    if (!registry) {
        XX_LOGD("[session_ctrl] broadcast_watch ignored: no broadcast registry");
        return;
    }
    constexpr size_t kMaxWatchPerClient = 256;
    auto&            state              = broadcastWatch_[sender];

    // 退订
    for (const auto& id : req.unwatch) {
        state.pending.erase(id);
        const auto it = state.tokens.find(id);
        if (it != state.tokens.end()) {
            registry->unsubscribe(id, it->second);
            state.tokens.erase(it);
        }
    }

    // 订阅（幂等）
    std::weak_ptr<SessionServerAgentIO> weakSelf = shared_from_this();
    for (const auto& id : req.watch) {
        if (id.empty() || state.tokens.contains(id) || state.pending.contains(id)) {
            continue;
        }
        if (state.tokens.size() + state.pending.size() >= kMaxWatchPerClient) {
            XX_LOGW(
                "[session_ctrl] broadcast_watch limit reached ({}), ignoring `{}`",
                kMaxWatchPerClient,
                id
            );
            break;
        }
        if (const auto* decl = registry->declOf(id)) {
            if (decl->scope == pluginxx::BroadcastScope_e::System) {
                XX_LOGD("[session_ctrl] broadcast_watch skipped system broadcast `{}`", id);
                continue;
            }
        } else {
            // 还没声明: 等声明回调补上（对端插件可能稍后才 start）
            state.pending.insert(id);
            continue;
        }
        const uint64_t token = registry->subscribe(
            id,
            "client",
            [weakSelf, sender, id](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->ex_, [sp, sender, id, value]() {
                    sp->sendBroadcastValue(sender, id, value);
                });
            }
        );
        if (token == 0) {
            XX_LOGD("[session_ctrl] broadcast_watch could not subscribe `{}`", id);
            continue;
        }
        state.tokens.emplace(id, token);
        // 初值: 广播不重放, 订阅只能拿到之后的变化
        std::string value;
        if (registry->read(id, &value)) {
            sendBroadcastValue(sender, id, value);
        }
    }
}

void SessionServerAgentIO::onBroadcastDeclared(std::string_view id) {
    if (broadcastWatch_.empty()) {
        return;
    }
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->pluginManager) {
        return;
    }
    auto registry = agent->agentContext->pluginManager->broadcasts();
    if (!registry) {
        return;
    }
    std::weak_ptr<SessionServerAgentIO> weakSelf = shared_from_this();
    for (auto& [sender, state] : broadcastWatch_) {
        const auto pending = state.pending.find(id);
        if (pending == state.pending.end()) {
            continue;
        }
        state.pending.erase(pending);
        if (state.tokens.contains(id)) {
            continue;
        }
        const std::string name{id};
        const uint64_t    token = registry->subscribe(
            name,
            "client",
            [weakSelf, sender, name](std::string_view payload) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                const std::string value{payload};
                asio::post(sp->ex_, [sp, sender, name, value]() {
                    sp->sendBroadcastValue(sender, name, value);
                });
            }
        );
        if (token == 0) {
            continue;
        }
        state.tokens.emplace(name, token);
        std::string value;
        if (registry->read(name, &value)) {
            sendBroadcastValue(sender, name, value);
        }
    }
}

void SessionServerAgentIO::dropBroadcastWatch(
    const std::shared_ptr<AgentIOTransportBase>& transport
) {
    const auto it = broadcastWatch_.find(transport);
    if (it == broadcastWatch_.end()) {
        return;
    }
    if (auto agent = agent_.lock(); agent && agent->agentContext
        && agent->agentContext->pluginManager) {
        if (auto registry = agent->agentContext->pluginManager->broadcasts()) {
            for (const auto& [id, token] : it->second.tokens) {
                registry->unsubscribe(id, token);
            }
        }
    }
    broadcastWatch_.erase(it);
}

void SessionServerAgentIO::sendToPeer(WireMessage msg) {
    // 新产出的 delta 写入重放缓冲, 供断线重连 hello 时按 seq 增量重放。
    // 以 seq 单调性区分两类 delta:
    // - 新 delta: seq 由 BaseAgent deltaSeq 单调递增分配, 严格大于缓冲尾 seq → 入缓冲
    // - 重放 delta: 来自缓冲内部 (handleHello 重放), seq <= 缓冲尾 seq → 不重复入缓冲
    // 由此重放路径无需特殊发送通道, 也不会污染缓冲
    if (const auto* d = std::get_if<WireDelta>(&msg)) {
        // 大消息 op (工具行的参数 + 结果整条下发) 不入重放缓冲: 缓冲按条数计,
        // 一条 MB 级的 op 会把整窗口挤出去。断线重连靠 afterViewSeq 增量补拉
        // 补齐 (库里的已定稿行本来就在, 且 upsert 幂等)
        if (deltaTooLargeForReplay(*d)) {
            XX_LOGD(
                "[session_ctrl] skip replay buffer for large delta (kind={}, seq={})",
                static_cast<int>(d->type),
                d->seq
            );
        } else if (deltaBuffer_.empty() || d->seq > deltaBuffer_.back().seq) {
            deltaBuffer_.push_back(*d);
            while (deltaBuffer_.size() > config_.deltaBufferCap) {
                deltaBuffer_.pop_front();
            }
        }
    }
    broadcastToClients(msg);
}

// ---------------------------------------------------------------------------
// AgentIOBase: 被动接收回调 (server 端点不会从 client 收到这些消息)
// ---------------------------------------------------------------------------

void SessionServerAgentIO::onDelta(const WireDelta& /*delta*/) {
    // 空实现仅满足纯虚约定; client→server 协议不包含 WireDelta
}

void SessionServerAgentIO::onSync(const WireSyncPayload& /*payload*/) {
    // 空实现仅满足纯虚约定; client→server 协议不包含 WireSyncPayload
}

asio::awaitable<std::optional<std::string>> SessionServerAgentIO::getInput() {
    co_return std::nullopt;
}

asio::awaitable<utilxx_base::Json> SessionServerAgentIO::handleInterrupt(
    std::string_view /*sessionId*/,
    std::string_view interruptNode,
    std::string_view interruptValue,
    std::string_view interruptArgJson
) {
    auto timeout = config_.interruptTimeout;
    if (!hasAliveClient() && timeout.count() <= 0) {
        // 没有客户端且未设超时: 这次询问要等到客户端重新接入或端点停止/取消
        XX_LOGW(
            "[session_ctrl] interrupt requested with no connected client and no timeout; "
            "it waits until a client reconnects or the endpoint stops (session={})",
            config_.sessionId
        );
    }

    auto    ch   = std::make_shared<RespChannel>(ex_, 1);
    int64_t id   = nextReqId_++;
    pending_[id] = PendingInterrupt{
        ch,
        std::string{interruptNode},
        std::string{interruptValue},
        std::string{interruptArgJson}
    };

    sendToPeer(WireInterruptRequest{
        .id        = id,
        .sessionId = config_.sessionId,
        .node      = std::string{interruptNode},
        .value     = std::string{interruptValue},
        .argJson   = std::string{interruptArgJson},
    });

    utilxx_base::Json result      = utilxx_base::Json::array();
    bool              gotResponse = false;
    bool              Canceled   = false;
    // HIL 等待必须可取消: 取当前会话 token 的 fork 子并绑定 slot,
    // WireCancel 到达 (onCancel 置旗级联) 时打断 async_receive,
    // 返回 {"__Canceled__":true} 使 AgentRunner 不 resume 而抛取消
    // (fork 子随本协程帧持有, 生命周期安全; 父 S 由 Session 持有)
    auto                                          sessForCancel = session();
    std::shared_ptr<neograph::graph::CancelToken> waitOp;
    if (sessForCancel) {
        if (auto sessToken = sessForCancel->getCancelToken()) {
            waitOp = sessToken->fork();
            // 只需要把 fork 子的取消信号投递到 ex_, 不需要在返回的 strand 上启动
            // 协程, 因此显式丢弃返回值 (绑定本身已把内部执行器设为该 strand)
            static_cast<void>(waitOp->bind_executor(ex_));
            if (waitOp->is_cancelled()) {
                Canceled = true;
            }
        }
    }
    if (!Canceled) {
        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                // timeout <= 0 表示不限制: 不启用 cancel_after, 无限等待客户端响应
                // (由 resolveInterrupt / failAllPending 正常结束等待)
                if (timeout.count() > 0) {
                    if (waitOp) {
                        result = co_await ch->async_receive(asio::bind_cancellation_slot(
                            waitOp->slot(),
                            asio::cancel_after(timeout, asio::use_awaitable)
                        ));
                    } else {
                        result = co_await ch->async_receive(
                            asio::cancel_after(timeout, asio::use_awaitable)
                        );
                    }
                } else {
                    if (waitOp) {
                        result = co_await ch->async_receive(
                            asio::bind_cancellation_slot(waitOp->slot(), asio::use_awaitable)
                        );
                    } else {
                        result = co_await ch->async_receive(asio::use_awaitable);
                    }
                }
                gotResponse = true;
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                // 取消信号打断的等待按取消处理, 不按超时/过期处理
                if (waitOp && waitOp->is_cancelled()) {
                    Canceled = true;
                    co_return false;
                }
                XX_LOGW("[session_ctrl] interrupt #{} ended early: {}", id, errmsg);
                co_return false;
            },
            nullptr,
            waitOp
        );
    }
    pending_.erase(id);
    if (Canceled) {
        // 被取消: 不发过期通知 (客户端的取消已由 WireCancel 驱动本地收尾),
        // 返回取消标记, 调用方不 resume
        co_return utilxx_base::Json{
            {"__Canceled__", true}
        };
    }
    if (!gotResponse) {
        // 超时/异常结束 (用户未响应): 通知客户端该中断已过期,
        // 使客户端将对应未操作的中断消息标记为过期并结束等待
        if (hasAliveClient()) {
            sendToPeer(WireInterruptExpired{id, config_.sessionId});
        }
    }
    co_return result;
}

// ---------------------------------------------------------------------------
// 消息队列管理 (ex_ 线程)
// ---------------------------------------------------------------------------

void SessionServerAgentIO::sendMessageQueueUpdate() {
    sendToPeer(WireMessageQueueUpdate{
        .sessionId = config_.sessionId,
        .items     = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end()),
        .state     = std::string{sessionQueueStateText(queueState_)},
    });
}

void SessionServerAgentIO::setQueueState(SessionQueueState state, std::string_view reason) {
    if (queueState_ == state) {
        return;
    }
    XX_LOGD(
        "[session_ctrl] queue state {} -> {} ({}; session={})",
        sessionQueueStateText(queueState_),
        sessionQueueStateText(state),
        reason,
        config_.sessionId
    );
    queueState_ = state;
}

std::string SessionServerAgentIO::pushMessageQueueItem(
    std::string                  text,
    std::string                  model,
    std::vector<MediaAttachment> attachments,
    std::string                  delivery,
    bool                         recovered,
    std::string                  source,
    bool                         unpauseHalted,
    bool                         resumeIfPaused
) {
    if (text.empty() && attachments.empty()) {
        return {};
    }
    const auto nowMs = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::system_clock::now().time_since_epoch()
    )
                                                .count());
    MessageQueueItem item;
    item.id          = fmt::format("q-{}", nextQueueItemId_++);
    item.text        = std::move(text);
    item.model       = std::move(model);
    item.attachments = std::move(attachments);
    item.createdAtMs = nowMs;
    item.delivery    = std::move(delivery);
    item.recovered   = recovered;
    item.source      = std::move(source);
    // 轮次还在跑时只能记下"结果必须进上下文"的意向: 那一刻队列还没进入暂停态
    // (暂停由轮末按结果置位), 轮末据此决定不置暂停 (见 run() 的轮次收尾)
    item.resumeRequested = resumeIfPaused;

    // 注意: 空闲状态下收到用户新输入时, 无论队列是否已有积压消息, 均解除暂停并唤醒执行:
    // - 暂停态来自上一轮的异常/取消/中断 (run() 轮末按结果置位), 用于阻止
    //   "积压消息"自动继续执行; 此刻用户主动发送了新输入, 视为明确的新轮次指令
    // - 若空闲且队列为空: 本条消息会被驱动循环立即弹出执行, 此时不向客户端推送中间的
    //   1->0 队列状态, 避免 UI 闪烁
    // - 若空闲且队列已有积压消息: 解除暂停并唤醒驱动循环, 驱动循环从队首依次恢复执行,
    //   同时向客户端推送包含全部排队项的最新队列状态
    const bool isIdle    = !turnActive_.load(std::memory_order_acquire);
    const bool wasEmpty  = messageQueue_.empty();
    const bool wasHalted = isQueueHalted();

    const std::string itemId = item.id;
    messageQueue_.push_back(std::move(item));

    if (isIdle) {
        if (wasHalted && unpauseHalted) {
            setQueueState(
                wasEmpty ? SessionQueueState::Idle : SessionQueueState::Draining,
                "user input"
            );
        }
        wakeChannel_->try_send(ErrorCode{}, 1);
        if (!wasEmpty) {
            sendMessageQueueUpdate();
        }
    } else {
        // 真正进入排队等待 (前有进行中轮次)，同步队列给客户端
        sendMessageQueueUpdate();
    }
    return itemId;
}

bool SessionServerAgentIO::submitTurnInput(
    std::string_view text,
    std::string_view source,
    bool             unpausePaused
) {
    if (stopped_.load(std::memory_order_acquire) || text.empty()) {
        return false;
    }
    // 与用户输入同一条队列, 但带来源标记; 暂停态默认不解除
    // (与"积压消息不自动继续"同一语义: 需要唤醒的场景由调用方显式要求)
    const auto itemId = pushMessageQueueItem(
        std::string{text},
        "",
        {},
        std::string{InputDelivery::NextTurn},
        false,
        std::string{source},
        unpausePaused,
        /*resumeIfPaused=*/unpausePaused
    );
    if (itemId.empty()) {
        return false;
    }
    XX_LOGI(
        "[session_ctrl] event input queued: item={} source={} session={}",
        itemId,
        source,
        config_.sessionId
    );
    return true;
}

void SessionServerAgentIO::interruptAndRunNext() {
    if (messageQueue_.empty()) {
        return;
    }
    setQueueState(
        turnActive_.load(std::memory_order_acquire) ? SessionQueueState::Draining
                                                    : SessionQueueState::Idle,
        "interrupt and run next"
    );
    if (turnActive_.load(std::memory_order_acquire)) {
        pendingInsert_ = true;
        onCancel("interrupt_and_run_next");
    } else {
        wakeChannel_->try_send(ErrorCode{}, 1);
    }
}

void SessionServerAgentIO::clearMessageQueue() {
    // 清空的条目在收件箱中标记终态: 重启后不再作为"待确认"重新出现
    for (const auto& item : messageQueue_) {
        persistInputStatus(item.id, SessionStore::SessionInputStatus::Dropped);
    }
    // 待合并的 collect 输入一并丢弃: 必须应答, 否则对应客户端会一直等受理结果
    for (auto& entry : collectPending_) {
        sendInputAck(
            entry.sender,
            entry.requestId,
            InputDelivery::Collect,
            InputStatus::Rejected,
            InputRejectReason::QueueCleared,
            "message queue cleared before the input was submitted"
        );
    }
    collectPending_.clear();
    messageQueue_.clear();
    sendMessageQueueUpdate();
}

/// 删除消息队列条目
/// - `return` true = 找到并删除; false = 条目不存在 (调用方据此回 `MessageNotFound`,
///   让客户端能区分"删掉了"与"条目已经不在"而不是静默成功)
bool SessionServerAgentIO::removeQueueItem(std::string_view itemId) {
    auto it = std::find_if(
        messageQueue_.begin(),
        messageQueue_.end(),
        [&](const MessageQueueItem& item) {
            return item.id == itemId;
        }
    );
    if (it == messageQueue_.end()) {
        return false;
    }
    persistInputStatus(itemId, SessionStore::SessionInputStatus::Dropped);
    messageQueue_.erase(it);
    sendMessageQueueUpdate();
    return true;
}

// ---------------------------------------------------------------------------
// AgentIOBase: 对端 (客户端) 发来的消息分发
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 输入投递
// ---------------------------------------------------------------------------

void SessionServerAgentIO::sendInputAck(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     requestId,
    std::string_view                             delivery,
    std::string_view                             status,
    std::string_view                             reason,
    std::string                                  detail,
    std::string_view                             itemId
) {
    // 旧客户端没有 requestId (也不认识 InputAck 消息类型): 不应答, 保持旧行为
    if (requestId == 0) {
        return;
    }
    WireInputAck ack;
    ack.requestId = requestId;
    ack.sessionId = config_.sessionId;
    ack.delivery  = std::string{delivery};
    ack.status    = std::string{status};
    ack.reason    = std::string{reason};
    ack.detail    = std::move(detail);
    ack.itemId    = std::string{itemId};
    sendToClient(sender, std::move(ack));
}

void SessionServerAgentIO::sendAck(
    const std::shared_ptr<AgentIOTransportBase>& sender,
    uint64_t                                     reqId,
    bool                                         ok,
    std::string_view                             reason,
    std::string                                  error,
    utilxx_base::Json                            data
) {
    // 没带 reqId 的请求 (旧客户端/TUI) 不回: 对端不认识该消息类型, 也无从匹配
    if (reqId == 0) {
        return;
    }
    WireAck ack;
    ack.reqId  = reqId;
    ack.ok     = ok;
    ack.reason = std::string{reason};
    ack.error  = std::move(error);
    ack.data   = std::move(data);
    sendToClient(sender, std::move(ack));
}

void SessionServerAgentIO::handleUserInput(
    WireUserInput                                input,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    const std::string_view delivery = InputDelivery::normalize(input.delivery);

    // 界面送来输入 = 这个进程有人在用: 刷新 uiActiveMs, 深链接据此挑“最近活跃的终端”。
    // 控制面端点不算进来: 脚本发的命令不代表有人坐在界面前。
    if (!isControlClient(sender)) {
        if (auto agent = agent_.lock();
            agent && agent->agentContext && agent->agentContext->runtimeRegistry) {
            agent->agentContext->runtimeRegistry->touchUiActive();
        }
    }

    // 会话范围校验: 不匹配时除了既有 WireError, 再回一条结构化拒绝 (客户端据此展示)
    if (!acceptSessionScope(input.sessionId, sender, "user_input")) {
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::SessionMismatch,
            fmt::format(
                "request session '{}' does not match the bound session '{}'",
                input.sessionId,
                config_.sessionId
            )
        );
        return;
    }
    if (stopped_.load(std::memory_order_acquire)) {
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::ServerStopped,
            "session controller is stopping"
        );
        return;
    }
    // agent 侧分阶段关闭: agent 已进入关闭阶段时同样不受理新输入
    // - 与上面的端点停止相互独立: 端点在进程退出时由调用方 stop, agent 可能
    //   更早开始关闭 (例如主程序先关 agent 再停端点)
    if (auto agent = agent_.lock();
        agent && agent->agentContext && agent->agentContext->isShuttingDown()) {
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::ServerStopped,
            "agent is shutting down"
        );
        return;
    }
    if (!InputDelivery::known(delivery)) {
        XX_LOGW(
            "[session_ctrl] user_input rejected: unknown delivery '{}' (session={})",
            input.delivery,
            config_.sessionId
        );
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::BadDelivery,
            fmt::format("unknown delivery mode '{}'", input.delivery)
        );
        return;
    }
    if (input.text.empty() && input.attachments.empty()) {
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::EmptyContent,
            "input has neither text nor attachments"
        );
        return;
    }

    if (input.attachments.size() > kMaxAttachmentsPerMessage) {
        auto errMsg = fmt::format(
            "too many attachments: {} > {} (single message limit)",
            input.attachments.size(),
            kMaxAttachmentsPerMessage
        );
        XX_LOGW("[session_ctrl] user_input rejected: {} (session={})", errMsg, config_.sessionId);
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            InputStatus::Rejected,
            InputRejectReason::TooManyAttachments,
            errMsg
        );
        sendToPeer(WireError{
            .code    = WireErrorCode::InvalidArgs,
            .message = errMsg,
        });
        return;
    }

    for (const auto& att : input.attachments) {
        uint64_t maxSize = maxBytesForMediaType(att.type);
        uint64_t estSize = estimateAttachmentSizeBytes(att);
        if (estSize > maxSize) {
            std::string name   = !att.displayName.empty()
                                     ? att.displayName
                                     : (!att.pathOrUrl.empty() ? att.pathOrUrl : "attachment");
            std::string errMsg = fmt::format(
                "attachment '{}' exceeds maximum allowed size for {} ({} bytes > {} bytes)",
                name,
                mediaTypeToString(att.type),
                estSize,
                maxSize
            );
            XX_LOGW(
                "[session_ctrl] user_input rejected: {} (session={})",
                errMsg,
                config_.sessionId
            );
            sendInputAck(
                sender,
                input.requestId,
                delivery,
                InputStatus::Rejected,
                InputRejectReason::AttachmentTooLarge,
                errMsg
            );
            sendToPeer(WireError{
                .code    = WireErrorCode::InvalidArgs,
                .message = errMsg,
            });
            return;
        }
    }

    cancelGraceTimer();

    // `collect`: 进入静默合并窗口 (窗口内同一客户端的连续输入合并为一条)
    if (delivery == InputDelivery::Collect && config_.collectWindow.count() > 0) {
        collectPending_.push_back(CollectEntry{
            .requestId   = input.requestId,
            .text        = std::move(input.text),
            .model       = std::move(input.model),
            .attachments = std::move(input.attachments),
            .sender      = sender,
        });
        if (collectTimer_) {
            collectTimer_->expires_after(config_.collectWindow);
            collectTimer_->async_wait([self = shared_from_this()](ErrorCode ec) {
                if (!ec) {
                    self->flushCollectWindow();
                }
            });
        }
        XX_LOGD(
            "[session_ctrl] input collected ({} pending, session={})",
            collectPending_.size(),
            config_.sessionId
        );
        return;
    }

    const bool turnActive = turnActive_.load(std::memory_order_acquire);

    // `inject` / `next-step`: 登记为待注入输入 (由 modelcall 的请求加载边界取用)
    // - inject:    只进入下一次请求 (不改写上下文, 不唤醒会话)
    // - next-step: 轮次进行中才注入 (空闲时按 next-turn 立即开轮, 否则用户会
    //              发现"发了消息却没有任何反应")
    const bool steerAtStep = (delivery == InputDelivery::Inject)
                             || (delivery == InputDelivery::NextStep && turnActive);
    if (steerAtStep) {
        auto sess = session();
        if (!sess) {
            sendInputAck(
                sender,
                input.requestId,
                delivery,
                InputStatus::Rejected,
                InputRejectReason::SessionNotFound,
                fmt::format("session '{}' is not available", config_.sessionId)
            );
            return;
        }
        // 带附件的输入无法在请求加载边界处理 (附件需要服务端加载并转 Base64,
        // 只在轮次启动路径实现): 按 next-turn 排队, 保证内容不丢失
        if (!input.attachments.empty()) {
            // 收件箱载荷 (元数据) 需在 move 前构造
            MessageQueueItem inboxItem;
            inboxItem.text        = input.text;
            inboxItem.model       = input.model;
            inboxItem.attachments = input.attachments;
            inboxItem.delivery    = std::string{InputDelivery::NextTurn};
            const auto itemId     = pushMessageQueueItem(
                std::move(input.text),
                std::move(input.model),
                std::move(input.attachments),
                std::string{InputDelivery::NextTurn}
            );
            inboxItem.id = itemId;
            persistInputAdmitted(inboxItem, input.requestId);
            sendInputAck(
                sender,
                input.requestId,
                delivery,
                turnActive ? InputStatus::Queued : InputStatus::Started,
                {},
                "input carries attachments: queued as a new turn",
                itemId
            );
            return;
        }

        SessionPendingInput pending;
        pending.id       = fmt::format("i-{}", nextInboxId_++);
        pending.text     = std::move(input.text);
        pending.model    = std::move(input.model);
        pending.source   = "user";
        pending.delivery = std::string{delivery};
        pending.createdAtMs
            = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch()
            )
                                       .count());
        // 收件箱载荷需要在 move 进会话前拷贝 (move 后 input.text 为空)
        MessageQueueItem inboxItem{
            .id          = pending.id,
            .text        = pending.text,
            .model       = pending.model,
            .attachments = {},
            .createdAtMs = pending.createdAtMs,
            .delivery    = pending.delivery,
            .recovered   = false,
        };
        const auto pendingId = pending.id;
        sess->enqueuePendingInput(std::move(pending));
        // 收件箱: 受理即写入数据库 (真正进入上下文/请求时标记 promoted)
        persistInputAdmitted(inboxItem, input.requestId);
        XX_LOGI(
            "[session_ctrl] input steered as {} (turn_active={}, session={})",
            delivery,
            turnActive,
            config_.sessionId
        );
        sendInputAck(
            sender,
            input.requestId,
            delivery,
            turnActive ? InputStatus::Steered : InputStatus::Queued,
            {},
            turnActive ? "input will join the running turn at the next request"
                       : "input will join the next request",
            pendingId
        );
        return;
    }

    // `next-turn` (以及空闲时的 next-step): 进入消息队列
    const bool startsNow = !turnActive && messageQueue_.empty();
    // 队列写入数据库需要文本/模型副本 (pushMessageQueueItem 会 move 走)
    const std::string textCopy  = input.text;
    const std::string modelCopy = input.model;
    const auto        itemId    = pushMessageQueueItem(
        std::move(input.text),
        std::move(input.model),
        std::move(input.attachments),
        std::string{delivery}
    );
    persistInputAdmitted(
        MessageQueueItem{
            .id          = itemId,
            .text        = textCopy,
            .model       = modelCopy,
            .attachments = {},
            .createdAtMs = 0,
            .delivery    = std::string{delivery},
            .recovered   = false,
        },
        input.requestId
    );
    sendInputAck(
        sender,
        input.requestId,
        delivery,
        startsNow ? InputStatus::Started : InputStatus::Queued,
        {},
        startsNow ? "turn started" : "queued behind the running turn",
        itemId
    );
}

void SessionServerAgentIO::flushCollectWindow() {
    if (collectPending_.empty()) {
        return;
    }
    auto pending = std::move(collectPending_);
    collectPending_.clear();

    // 合并: 文本按输入顺序用换行拼接, 附件累加, 模型取最后一个非空
    std::string                  mergedText;
    std::string                  mergedModel;
    std::vector<MediaAttachment> mergedAttachments;
    for (auto& entry : pending) {
        if (!mergedText.empty()) {
            mergedText += "\n";
        }
        mergedText += entry.text;
        if (!entry.model.empty()) {
            mergedModel = entry.model;
        }
        for (auto& att : entry.attachments) {
            mergedAttachments.push_back(std::move(att));
        }
    }
    const bool turnActive = turnActive_.load(std::memory_order_acquire);
    const bool startsNow  = !turnActive && messageQueue_.empty();
    // 收件箱写入数据库需要文本副本 (pushMessageQueueItem 会 move 走)
    const std::string mergedTextCopy = mergedText;

    const auto itemId = pushMessageQueueItem(
        std::move(mergedText),
        std::move(mergedModel),
        std::move(mergedAttachments),
        std::string{InputDelivery::NextTurn}
    );
    persistInputAdmitted(
        MessageQueueItem{
            .id          = itemId,
            .text        = mergedTextCopy,
            .model       = {},
            .attachments = {},
            .createdAtMs = 0,
            .delivery    = std::string{InputDelivery::NextTurn},
            .recovered   = false,
        },
        pending.empty() ? 0 : pending.front().requestId
    );

    // 合并结果按条目逐条应答: 每个请求都能得到"已开始/已排队 + 合并条目 id"
    for (auto& entry : pending) {
        sendInputAck(
            entry.sender,
            entry.requestId,
            InputDelivery::Collect,
            startsNow ? InputStatus::Started : InputStatus::Queued,
            {},
            fmt::format("merged with {} other collected input(s)", pending.size() - 1),
            itemId
        );
    }
    XX_LOGI(
        "[session_ctrl] collected {} input(s) merged into one turn (session={})",
        pending.size(),
        config_.sessionId
    );
}

void SessionServerAgentIO::persistInputAdmitted(const MessageQueueItem& item, uint64_t requestId) {
    if (!item.id.empty()) {
        // 记录"本实例已受理": 启动恢复时据此跳过本进程刚受理、尚未轮到执行的条目
        // (它们不是上个进程的遗留, 不该被当成待确认项而暂停队列)
        locallyAdmittedInputs_.insert(item.id);
    }
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore || item.id.empty()) {
        XX_LOGD(
            "[session_ctrl] inbox disabled for input {} (persistence off or invalid id)",
            item.id
        );
        return;
    }
    auto                             store = agent->agentContext->sessions->sessionStore;
    SessionStore::SessionInputRecord record;
    record.id       = item.id;
    record.delivery = item.delivery;
    record.status   = std::string{SessionStore::SessionInputStatus::Admitted};
    record.createdMs
        = item.createdAtMs > 0
              ? item.createdAtMs
              : static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch()
              )
                                         .count());
    // 载荷只保留元数据 (文本/模型/投递模式/附件元数据): 附件 Base64 不进库,
    // 恢复后由服务端按 pathOrUrl 重新读取, 避免会话库被大块 Base64 撑大
    utilxx_base::Json payload{
        {"text",     item.text    },
        {"model",    item.model   },
        {"delivery", item.delivery},
    };
    if (requestId != 0) {
        payload["requestId"] = requestId;
    }
    if (!item.attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : item.attachments) {
            auto meta = att;
            meta.dataUrl.clear();
            arr.push_back(meta.toJson());
        }
        payload["attachments"] = std::move(arr);
    }
    record.payload     = utilxx_base::Json(payload).dump();
    auto sess          = session();
    record.admittedSeq = sess ? static_cast<int64_t>(sess->deltaSeq) : 0;
    store->addSessionInput(config_.sessionId, record);
    XX_LOGD(
        "[session_ctrl] inbox admitted input {} (session={}, delivery={})",
        record.id,
        config_.sessionId,
        record.delivery
    );
}

void SessionServerAgentIO::persistInputStatus(
    std::string_view id,
    std::string_view status,
    uint64_t         promotedSeq
) {
    if (id.empty()) {
        return;
    }
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore) {
        return;
    }
    auto store = agent->agentContext->sessions->sessionStore;
    if (status == SessionStore::SessionInputStatus::Promoted) {
        store->markSessionInputPromoted(config_.sessionId, id, promotedSeq);
    } else {
        store->setSessionInputStatus(config_.sessionId, id, status);
    }
}

void SessionServerAgentIO::recoverPendingInputs() {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->sessions
        || !agent->agentContext->sessions->sessionStore) {
        return;
    }
    auto store = agent->agentContext->sessions->sessionStore;
    auto rows
        = store->listSessionInputs(config_.sessionId, SessionStore::SessionInputStatus::Admitted);
    if (rows.empty()) {
        return;
    }
    size_t recoveredCount = 0;
    for (auto& row : rows) {
        // 跳过"本进程已受理"的条目: 它们可能只是还没轮到执行 (启动恢复与
        // 客户端首次输入可能交错), 不应被当成待确认项而暂停队列
        if (locallyAdmittedInputs_.count(row.id) != 0) {
            continue;
        }
        {
            // 队列里已在等待的条目同理 (防御: 恢复只在启动时执行一次)
            const bool queued = std::any_of(
                messageQueue_.begin(),
                messageQueue_.end(),
                [&](const MessageQueueItem& it) {
                    return it.id == row.id;
                }
            );
            if (queued) {
                continue;
            }
        }
        MessageQueueItem item;
        item.id        = row.id;
        item.delivery  = row.delivery.empty() ? std::string{InputDelivery::NextTurn} : row.delivery;
        item.recovered = true;
        item.createdAtMs = row.createdMs;
        // 载荷解析失败只跳过该条 (历史脏数据不应阻断会话启动)
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                auto payload = utilxx_base::Json::parse(row.payload);
                item.text    = payload.value("text", std::string{});
                item.model   = payload.value("model", std::string{});
                if (payload.contains("attachments") && payload["attachments"].is_array()) {
                    for (const auto& att : payload["attachments"]) {
                        item.attachments.push_back(MediaAttachment::fromJson(att));
                    }
                }
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGW(
                    "[session_ctrl] recovered input {} payload unreadable ({}): {}",
                    row.id,
                    config_.sessionId,
                    errmsg
                );
                return false;
            }
        );
        if (item.text.empty() && item.attachments.empty()) {
            store->setSessionInputStatus(
                config_.sessionId,
                row.id,
                SessionStore::SessionInputStatus::Dropped
            );
            continue;
        }
        messageQueue_.push_back(std::move(item));
        ++recoveredCount;
    }
    // 恢复只在本端点启动时执行一次: 之后不再需要"本进程已受理"的记录 (有界内存)
    locallyAdmittedInputs_.clear();
    if (recoveredCount == 0) {
        return;
    }
    // 恢复的输入不自动执行: 置暂停由用户确认 (发新输入解除暂停, 或删除条目),
    // 避免进程重启后重放副作用
    setQueueState(SessionQueueState::Paused, "recovered pending inputs");
    XX_LOGW(
        "[session_ctrl] recovered {} pending input(s) after restart; queue paused until user "
        "confirms (session={})",
        recoveredCount,
        config_.sessionId
    );
    sendMessageQueueUpdate();
}

// ---------------------------------------------------------------------------
// AgentIOBase: 对端 (客户端) 发来的消息分发
// ---------------------------------------------------------------------------

void SessionServerAgentIO::onPeerMessage(WireMessage msg) {
    onPeerMessage(std::move(msg), nullptr);
}

/// 取消息携带的会话 id (消息没有该字段时返回空)
///
/// 切换会话期间用它判断"这条请求是不是发给正在切换过去的那个会话"
/// (见 [SessionServerAgentIO::stashWhileSwitching])。
static std::string_view wireSessionIdOf(const WireMessage& msg) {
    return std::visit(
        [](const auto& m) -> std::string_view {
            if constexpr (requires { m.sessionId; }) {
                return m.sessionId;
            } else {
                return {};
            }
        },
        msg
    );
}

/// 取消息携带的请求序号 (消息没有该字段或未填写时返回 0)
static uint64_t wireReqIdOf(const WireMessage& msg) {
    return std::visit(
        [](const auto& m) -> uint64_t {
            if constexpr (requires { m.reqId; }) {
                return static_cast<uint64_t>(m.reqId);
            } else {
                return 0;
            }
        },
        msg
    );
}

void SessionServerAgentIO::onPeerMessage(
    WireMessage                                  msg,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    // 连接阶段校验: 传输报告"尚未握手"时, 除 hello 之外的业务消息
    // 一律按 InvalidState 拒绝并给出原因, 而不是按正常流程处理或静默丢弃。
    // - 进程内 Channel 传输恒为 ready, 因此同进程主程序的行为不变
    // - WS 传输在对端 hello 被接受之前为 unhandshaken
    if (sender && !std::holds_alternative<WireHello>(msg)
        && sender->stage() == WireConnectionStage::Unhandshaken) {
        XX_LOGW(
            "[session_ctrl] reject business message before handshake (session={})",
            config_.sessionId
        );
        // 带 reqId 的调用方还要一条确定失败的应答, 否则只能等到超时
        sendAck(
            sender,
            wireReqIdOf(msg),
            false,
            "invalid_state",
            "handshake not completed for this connection; send hello first"
        );
        sendToClient(
            sender,
            WireError{
                .code    = WireErrorCode::InvalidState,
                .message = "handshake not completed for this connection; send hello first",
            }
        );
        return;
    }

    // 切换会话进行中: 发给目标会话的请求先暂存, 等切换提交后按原顺序重新分发
    // (见 [stashWhileSwitching])
    if (stashWhileSwitching(msg, sender)) {
        return;
    }

    std::visit(
        [this, &sender](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, WireHello>) {
                handleHello(m, {}, sender);
            } else if constexpr (std::is_same_v<T, WireUserInput>) {
                // 输入受理 (投递模式分发 + 应答 + 收件箱写入数据库)
                handleUserInput(std::move(m), sender);
            } else if constexpr (std::is_same_v<T, WireCancel>) {
                if (!acceptSessionScope(m.sessionId, sender, "cancel", m.reqId)) {
                    return;
                }
                // 仅在轮次进行中时暂停队列: 空闲时收到取消 (无轮次可取消) 不应
                // 置位暂停, 否则后续所有新输入都会因队列被误暂停而永远等待执行
                if (turnActive_.load(std::memory_order_acquire)) {
                    setQueueState(SessionQueueState::Paused, "cancel");
                }
                onCancel("wire_cancel");
                // 应答表示"取消请求已处理" (置取消标记); 不保证轮次已停下
                sendAck(sender, m.reqId, true);
            } else if constexpr (std::is_same_v<T, WireInterruptAndRunNext>) {
                if (!acceptSessionScope(m.sessionId, sender, "interrupt_and_run_next", m.reqId)) {
                    return;
                }
                interruptAndRunNext();
                sendAck(sender, m.reqId, true);
            } else if constexpr (std::is_same_v<T, WireGetViewMessages>) {
                // 客户端历史分页请求: 切片 [max(0, before-count), before) 回应。
                // viewMessages 为 append-only, 绝对下标恒定, 轮次进行中追加
                // 新消息不影响既有下标, 无竞态; 全程 ex_ 线程 (= Session io 线程)
                // (会话不匹配由 handleGetViewMessages 回空页处理: 客户端按页解析,
                //  回错误会打断其分页状态机)
                handleGetViewMessages(m, sender);
            } else if constexpr (std::is_same_v<T, WireClearMessageQueue>) {
                if (!acceptSessionScope(m.sessionId, sender, "clear_message_queue", m.reqId)) {
                    return;
                }
                clearMessageQueue();
                sendAck(sender, m.reqId, true);
            } else if constexpr (std::is_same_v<T, WireRemoveQueueItem>) {
                if (!acceptSessionScope(m.sessionId, sender, "remove_queue_item", m.reqId)) {
                    return;
                }
                const bool removed = removeQueueItem(m.itemId);
                if (!removed) {
                    // 条目已不在 (被清空/已受理/重复删除): 明确告知对端, 不静默成功
                    auto err = WireError{
                        .code    = WireErrorCode::MessageNotFound,
                        .message = fmt::format(
                            "queue item '{}' not found (already removed or submitted)",
                            m.itemId
                        ),
                    };
                    if (sender) {
                        sendToClient(sender, std::move(err));
                    } else {
                        sendToPeer(std::move(err));
                    }
                }
                sendAck(
                    sender,
                    m.reqId,
                    removed,
                    removed ? std::string_view{} : std::string_view{"item_not_found"},
                    removed ? std::string{} : fmt::format("queue item '{}' not found", m.itemId)
                );
            } else if constexpr (std::is_same_v<T, WireSelectModel>) {
                if (!acceptSessionScope(m.sessionId, sender, "select_model", m.reqId)) {
                    return;
                }
                auto agent = agent_.lock();
                if (!agent) {
                    sendAck(sender, m.reqId, false, "invalid_state", "agent is not available");
                    return;
                }
                // 空模型名 = 沿用当前选择 (TUI 切换会话后重发当前选择走这条)
                const std::string target = m.model.empty()
                                               ? agent->getCurrentModelName(m.sessionId)
                                               : m.model;
                // 选错模型名以前被静默忽略 (调用方以为什么都没发生), 现在给确定失败
                bool known = false;
                if (agent->agentContext && agent->agentContext->agentConfig) {
                    known = agent->agentContext->agentConfig->availableModels.contains(target);
                }
                if (!known && agent->agentContext && agent->agentContext->modelRegistry) {
                    known = agent->agentContext->modelRegistry->hasModel(target);
                }
                if (!known) {
                    sendAck(
                        sender,
                        m.reqId,
                        false,
                        "model_not_found",
                        fmt::format("model '{}' is not registered", target)
                    );
                    return;
                }
                agent->selectModel(m.sessionId, target);
                utilxx_base::Json data = utilxx_base::Json::object();
                data["model"]          = target;
                sendAck(sender, m.reqId, true, {}, {}, std::move(data));
                // 模型选择是会话级状态: 其它已接入的 client-io 也要跟着更新
                broadcastModelInfo(true);
            } else if constexpr (std::is_same_v<T, WireInterruptResponse>) {
                const bool found = resolveInterrupt(m.id, std::move(m.result));
                sendAck(
                    sender,
                    m.reqId,
                    found,
                    found ? std::string_view{} : std::string_view{"interrupt_not_found"},
                    found ? std::string{}
                          : fmt::format("interrupt #{} is unknown or already answered", m.id)
                );
            } else if constexpr (std::is_same_v<T, WireGetModel>) {
                if (!acceptSessionScope(m.sessionId, sender, "get_model", m.reqId)) {
                    return;
                }
                if (!agent_.lock()) {
                    sendAck(sender, m.reqId, false, "invalid_state", "agent is not available");
                    return;
                }
                auto info  = buildModelInfo(m.sessionId);
                info.reqId = m.reqId;
                sendToClient(sender, std::move(info));
            } else if constexpr (std::is_same_v<T, WireAddModel>) {
                handleAddModel(m, sender);
            } else if constexpr (std::is_same_v<T, WireRemoveModel>) {
                handleRemoveModel(m, sender);
            } else if constexpr (std::is_same_v<T, WireHostToolRegister>) {
                handleHostToolRegister(m, sender);
            } else if constexpr (std::is_same_v<T, WireHostToolUnregister>) {
                handleHostToolUnregister(m, sender);
            } else if constexpr (std::is_same_v<T, WireHostToolResult>) {
                handleHostToolResult(m, sender);
            } else if constexpr (std::is_same_v<T, WireGetAppendComponentInfo>) {
                if (!acceptSessionScope(
                        m.sessionId,
                        sender,
                        "get_append_component_info",
                        m.reqId
                    )) {
                    return;
                }
                auto agent = agent_.lock();
                if (!agent) {
                    sendAck(sender, m.reqId, false, "invalid_state", "agent is not available");
                    return;
                }
                // 客户端拉取加载的组件信息: 收集已加载的 MCP/Skill/Memory 并写回
                std::vector<AppendComponentNotification> notifications;
                agent->collectAppendComponentInfo(notifications);
                sendToClient(
                    sender,
                    WireAppendComponentInfo{std::move(notifications), m.reqId}
                );
            } else if constexpr (std::is_same_v<T, WireGetContext>) {
                if (!acceptSessionScope(m.sessionId, sender, "get_context", m.reqId)) {
                    return;
                }
                auto agent = agent_.lock();
                auto sess  = session();
                // 上下文取自会话 (唯一权威); llmMessagesJson() 为惰性生成的 Json 形态
                utilxx_base::Json msgs = utilxx_base::Json::array();
                if (sess) {
                    msgs = sess->llmMessagesJson();
                }
                // 确保包含 systemPrompt:
                // 若上下文首条不是 system 消息, 补充当前会话拼接的 systemPrompt
                bool hasSystem = false;
                if (!msgs.empty() && msgs.front().is_object()
                    && msgs.front().value("role", std::string{}) == "system") {
                    hasSystem = true;
                }
                if (!hasSystem && agent) {
                    std::string sysPrompt = agent->buildSystemPrompt(m.sessionId);
                    if (!sysPrompt.empty()) {
                        utilxx_base::Json sysMsg  = utilxx_base::Json::object();
                        sysMsg["role"]            = "system";
                        sysMsg["content"]         = std::move(sysPrompt);
                        utilxx_base::Json newMsgs = utilxx_base::Json::array();
                        newMsgs.push_back(std::move(sysMsg));
                        for (auto item : msgs.items()) {
                            newMsgs.push_back(std::move(item.second));
                        }
                        msgs = std::move(newMsgs);
                    }
                }
                // 只要尾部 N 条: 调用方常常只看最近几条, 不必回传整份上下文
                if (m.tail > 0 && msgs.is_array() && msgs.size() > m.tail) {
                    utilxx_base::Json window = utilxx_base::Json::array();
                    const size_t       begin  = msgs.size() - m.tail;
                    for (size_t i = begin; i < msgs.size(); ++i) {
                        window.push_back(msgs[i]);
                    }
                    msgs = std::move(window);
                }
                sendToClient(sender, WireContextMessages{std::move(msgs), m.reqId});            } else if constexpr (std::is_same_v<T, WireCompactContext>) {
                if (!acceptSessionScope(m.sessionId, sender, "compact_context", m.reqId)) {
                    return;
                }
                auto agent = agent_.lock();
                if (!agent || !agent->agentContext || !agent->agentContext->bus) {
                    sendAck(
                        sender,
                        m.reqId,
                        false,
                        "invalid_state",
                        "agent is not ready for compaction"
                    );
                    return;
                }
                // 应答只能等压缩真的结束 (订阅 SummarizationCompactDone): 先登记,
                // 同一会话排队多个压缩时按 FIFO 逐个应答
                if (m.reqId != 0) {
                    pendingCompactAcks_[m.sessionId].push_back(PendingCompactAck{m.reqId, sender});
                }
                auto bus = agent->agentContext->bus;
                auto sid = std::string{m.sessionId};
                // 发布失败也要回一帧: 压缩完成依赖 SummarizationCompactDone 事件,
                // 发布没成功时那条事件永远不会来, 调用方 (session.compact 无超时) 会一直等
                auto self           = shared_from_this();
                const auto compactReq = m.reqId;
                asio::co_spawn(
                    bus->executor(),
                    [bus, sid, self, sender, compactReq]() -> asio::awaitable<void> {
                        co_await agentxx::util::catchErrorAsync(
                            [bus, sid]() -> asio::awaitable<void> {
                                co_await bus->publish<events::EventCompactContext>(
                                    events::Topic::SummarizationCompact,
                                    events::EventCompactContext{.sessionId = sid}
                                );
                                co_return;
                            },
                            [sid, self, sender, compactReq](std::string errmsg
                            ) -> asio::awaitable<void> {
                                XX_LOGW(
                                    "[session_ctrl] compact publish failed (session={}): {}",
                                    sid,
                                    errmsg
                                );
                                if (compactReq == 0) {
                                    co_return;
                                }
                                // 回到 io 线程操作 pendingCompactAcks_: 先摘掉自己那一项,
                                // 已经被告知完成事件应答过就不补第二条 (恰好一条应答)
                                asio::post(
                                    self->ex_,
                                    [self, sid, errmsg, sender, compactReq] {
                                        auto it = self->pendingCompactAcks_.find(sid);
                                        if (it == self->pendingCompactAcks_.end()) {
                                            return;
                                        }
                                        auto& queue = it->second;
                                        auto  pos   = std::find_if(
                                            queue.begin(),
                                            queue.end(),
                                            [compactReq](const PendingCompactAck& ack) {
                                                return ack.reqId == compactReq;
                                            }
                                        );
                                        if (pos == queue.end()) {
                                            return; // 已被完成事件应答
                                        }
                                        queue.erase(pos);
                                        if (queue.empty()) {
                                            self->pendingCompactAcks_.erase(it);
                                        }
                                        self->sendAck(
                                            sender,
                                            compactReq,
                                            false,
                                            "compact_failed",
                                            errmsg
                                        );
                                    }
                                );
                                co_return;
                            }
                        );
                    },
                    asio::detached
                );
            } else if constexpr (std::is_same_v<T, WireListSessions>) {
                // 客户端请求持久化会话列表 (会话选择弹窗数据源):
                // 目录扫描 + SQLite 读取属阻塞 I/O, 卸载到 threadPool 执行,
                // 避免阻塞 agent io 线程; 完成后经 shared_from_this 写回响应。
                // 分页: limit > 0 时走 keyset 游标分页查询 (仅返回一页),
                // limit == 0 为全部列举
                auto agent = agent_.lock();
                if (!agent || !agent->agentContext) {
                    // agent 已不可用: 明确告诉调用方没取到, 而不是给一个“空列表”
                    sendToClient(
                        sender,
                        WireSessionList{.error = "agent is not available", .reqId = m.reqId}
                    );
                    return;
                }
                if (!agent->agentContext->sessions->sessionStore) {
                    // 会话持久化没开: 确实没有可列出的会话, 不算取数失败
                    sendToClient(sender, WireSessionList{.reqId = m.reqId});
                    return;
                }
                auto sessionStore = agent->agentContext->sessions->sessionStore;
                auto self         = shared_from_this();
                asio::co_spawn(
                    ex_,
                    [self, sessionStore, agent, req = std::move(m), sender](
                    ) -> asio::awaitable<void> {
                        // 取数结果本身不带 reqId: 应答 id 在取数之后补上 (先设再赋值会被覆盖)
                        // 取数抛异常也要回一帧空列表: 不回包时调用方只能一直等到超时,
                        // 也看不出是库打不开还是目录读不了
                        WireSessionList resp = co_await agentxx::util::catchErrorAsync<WireSessionList>(
                            [agent, req, sessionStore]() -> asio::awaitable<WireSessionList> {
                                if (agent->agentContext->threadPool) {
                                    co_return co_await utilxx::offloadAsync<WireSessionList>(
                                        *agent->agentContext->threadPool,
                                        [sessionStore, req]() -> asio::awaitable<WireSessionList> {
                                            co_return listSessionsFor(req, *sessionStore);
                                        }
                                    );
                                }
                                co_return listSessionsFor(req, *sessionStore);
                            },
                            [req](std::string errmsg) -> asio::awaitable<WireSessionList> {
                                XX_LOGW(
                                    "[session_ctrl] list sessions failed (limit={} keyword='{}'): {}",
                                    req.limit,
                                    req.keyword,
                                    errmsg
                                );
                                WireSessionList failed;
                                failed.error = std::move(errmsg);
                                co_return failed;
                            }
                        );
                        resp.reqId = req.reqId;
                        self->sendToClient(sender, std::move(resp));
                    },
                    asio::detached
                );
            } else if constexpr (std::is_same_v<T, WireRenameSession>) {
                // 会话重命名: 标题写入会话库 meta.title 并把来源标为
                // 用户命名 (此后不再被自动标题覆盖); 结果应答让客户端区分成功与原因
                handleRenameSession(m, sender);
            } else if constexpr (std::is_same_v<T, WireListDir>) {
                // 目录列举不带 sessionId (只读服务端文件系统, 与会话无关)
                // 客户端请求服务端目录列举 (跨设备附件选择):
                // 目录扫描属阻塞 I/O, 卸载到 threadPool 执行, 避免阻塞 agent io 线程
                auto agent = agent_.lock();
                auto self  = shared_from_this();
                asio::co_spawn(
                    ex_,
                    [self, agent, req = std::move(m), sender]() -> asio::awaitable<void> {
                        auto scanDir = [self, agent, req]() -> WireListDirResult {
                            WireListDirResult result;
                            result.reqId = req.reqId;

                            // 路径字符串在客户端/服务端之间一律以 UTF-8 传递
                            // (Windows 下 path::string() 为本地代码页): 访问文件
                            // 系统前经 [utf8ToPath] 转换
                            std::string targetDir = req.path;
                            if (targetDir.empty()) {
                                if (agent && agent->agentContext) {
                                    targetDir = agent->agentContext->getSessionWorkDir(
                                        self->config_.sessionId
                                    );
                                }
                                if (targetDir.empty()) {
                                    std::error_code ec;
                                    targetDir = utilxx_base::pathToUtf8Generic(
                                        std::filesystem::current_path(ec)
                                    );
                                }
                            }

                            std::error_code ec;
                            auto            canonical = std::filesystem::canonical(
                                utilxx_base::utf8ToPath(targetDir),
                                ec
                            );
                            if (ec) {
                                result.ok    = false;
                                result.error = ec.message();
                                return result;
                            }
                            result.currentDir = utilxx_base::pathToUtf8Generic(canonical);
                            if (canonical.has_parent_path()
                                && canonical.parent_path() != canonical) {
                                result.parentDir
                                    = utilxx_base::pathToUtf8Generic(canonical.parent_path());
                            }

                            std::set<std::string> allowedSet(
                                req.allowedExtensions.begin(),
                                req.allowedExtensions.end()
                            );

                            std::vector<WireDirEntry> dirs;
                            std::vector<WireDirEntry> files;

                            auto iter = std::filesystem::directory_iterator(canonical, ec);
                            if (ec) {
                                result.ok    = false;
                                result.error = ec.message();
                                return result;
                            }

                            for (const auto& entry : iter) {
                                std::error_code ec2;
                                auto            status = entry.status(ec2);
                                if (ec2) {
                                    continue;
                                }
                                std::string filename
                                    = utilxx_base::pathToUtf8Generic(entry.path().filename());
                                if (!filename.empty() && filename[0] == '.') {
                                    continue;
                                }

                                if (std::filesystem::is_directory(status)) {
                                    WireDirEntry de;
                                    de.name      = filename;
                                    de.fullPath  = utilxx_base::pathToUtf8Generic(entry.path());
                                    de.isDir     = true;
                                    de.supported = true;
                                    dirs.push_back(std::move(de));
                                } else if (std::filesystem::is_regular_file(status)) {
                                    auto ext = utilxx_base::toLower(
                                        utilxx_base::pathToUtf8Generic(entry.path().extension())
                                    );
                                    auto mt = agentxx::agent::mediaTypeFromExtension(ext);
                                    if (!mt.has_value()) {
                                        continue;
                                    }
                                    WireDirEntry de;
                                    de.name      = filename;
                                    de.fullPath  = utilxx_base::pathToUtf8Generic(entry.path());
                                    de.isDir     = false;
                                    de.sizeBytes = std::filesystem::file_size(entry.path(), ec2);
                                    de.mediaType = *mt;
                                    de.supported
                                        = (allowedSet.empty() || allowedSet.count(ext) > 0);
                                    files.push_back(std::move(de));
                                }
                            }

                            std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
                                return a.fullPath < b.fullPath;
                            });
                            std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
                                return a.fullPath < b.fullPath;
                            });

                            for (auto& d : dirs) {
                                result.entries.push_back(std::move(d));
                            }
                            for (auto& f : files) {
                                result.entries.push_back(std::move(f));
                            }
                            result.ok = true;
                            return result;
                        };

                        // 扫描抛异常也要回一帧 (ok=false + 原因): 不回包时客户端只能等到超时
                        WireListDirResult res
                            = co_await agentxx::util::catchErrorAsync<WireListDirResult>(
                                [agent, scanDir]() -> asio::awaitable<WireListDirResult> {
                                    if (agent && agent->agentContext
                                        && agent->agentContext->threadPool) {
                                        co_return co_await utilxx::offloadAsync<WireListDirResult>(
                                            *agent->agentContext->threadPool,
                                            [scanDir]() -> asio::awaitable<WireListDirResult> {
                                                co_return scanDir();
                                            }
                                        );
                                    }
                                    co_return scanDir();
                                },
                                [req](std::string errmsg) -> asio::awaitable<WireListDirResult> {
                                    XX_LOGW(
                                        "[session_ctrl] list dir failed (path='{}'): {}",
                                        req.path,
                                        errmsg
                                    );
                                    WireListDirResult failed;
                                    failed.reqId = req.reqId;
                                    failed.error = std::move(errmsg);
                                    co_return failed;
                                }
                            );
                        if (sender) {
                            self->sendToClient(sender, std::move(res));
                        } else {
                            self->sendToPeer(std::move(res));
                        }
                    },
                    asio::detached
                );
            } else if constexpr (std::is_same_v<T, WireGetPermissionState>) {
                // 客户端查询权限状态 (TUI Info 侧边栏的授权按钮初值/刷新)
                WirePermissionState state;
                state.fullAuth = fullAuthorized();
                state.reqId    = m.reqId;
                sendToClient(sender, std::move(state));
            } else if constexpr (std::is_same_v<T, WireSetFullAuth>) {
                // 客户端切换"完全授权所有权限":
                // - 发起方拿带 reqId 的应答 (生效后的状态), 不必靠广播去猜
                // - 其余客户端收广播, 多端界面保持一致; 权限中间件同时发布状态变更
                //   事件 (见 subscribePermissionEvents), 供其他会话端点同步
                if (!setFullAuthorized(m.fullAuth)) {
                    sendAck(
                        sender,
                        m.reqId,
                        false,
                        "no_permission_middleware",
                        "permission middleware is not assembled"
                    );
                    return;
                }
                if (m.reqId != 0) {
                    sendToClient(
                        sender,
                        WirePermissionState{.fullAuth = m.fullAuth, .reqId = m.reqId}
                    );
                    broadcastToClientsExcept(
                        sender,
                        WireMessage{WirePermissionState{.fullAuth = m.fullAuth}}
                    );
                } else {
                    sendToPeer(WirePermissionState{m.fullAuth});
                }
            } else if constexpr (std::is_same_v<T, WireSwitchSession>) {
                // 客户端请求切换会话 (弹窗选择后); 运行态拦截由客户端前置完成
                // 先在线程池中异步预热加载目标会话历史, 避免在 io 线程产生阻塞 SQLite 读
                //
                // 加载期间端点仍绑定在旧会话上: 客户端切换后紧接着发出的请求
                // (如"沿用当前模型"的 WireSelectModel) 不能按旧绑定校验, 否则会被
                // 误判为会话不匹配而丢弃 —— 先暂存 (见 [stashWhileSwitching]),
                // 切换提交后按到达顺序重放
                const uint64_t switchSeq = ++switchSeq_;
                switchTargetId_          = m.sessionId;
                const uint64_t switchReqId = m.reqId;
                asio::co_spawn(
                    ex_,
                    [self = shared_from_this(),
                     newId = std::move(m.sessionId),
                     switchSeq,
                     switchReqId,
                     sender]() -> asio::awaitable<void> {
                        if (auto agent = self->agent_.lock(); agent && agent->agentContext) {
                            // 加载失败 (如会话库损坏) 不阻断切换: 记录原因后按空历史提交,
                            // 保证暂存的请求仍会被重放
                            co_await agentxx::util::catchErrorAsync(
                                [agent, newId]() -> asio::awaitable<void> {
                                    co_await agent->agentContext->getSessionAsync(newId);
                                    co_return;
                                },
                                [newId](std::string errmsg) -> asio::awaitable<void> {
                                    XX_LOGW(
                                        "[session_ctrl] load session '{}' before switch failed: {}",
                                        newId,
                                        errmsg
                                    );
                                    co_return;
                                }
                            );
                        }
                        // 已有更新的切换请求: 本次作废 (新请求自己提交并重放暂存请求)
                        if (self->switchSeq_ != switchSeq) {
                            self->sendAck(
                                sender,
                                switchReqId,
                                false,
                                "superseded",
                                "a newer switch request replaced this one"
                            );
                            co_return;
                        }
                        self->switchTargetId_.clear();
                        // 提交切换与应答整体纳入异常保护: 这条回包协程是 detached 的,
                        // 异常逃出去就等于"这一帧永远不回" (session.switch 的默认超时是 60s),
                        // 暂存请求也会一起丢掉
                        const bool committed = co_await agentxx::util::catchErrorAsync<bool>(
                            [self, newId = std::string{newId}, switchReqId, sender](
                            ) mutable -> asio::awaitable<bool> {
                                self->switchSession(std::move(newId));
                                // 应答在切换提交后、历史/模型/统计回推之后发出 (同一连接按序投递)
                                utilxx_base::Json data = utilxx_base::Json::object();
                                data["sessionId"]      = self->config_.sessionId;
                                self->sendAck(sender, switchReqId, true, {}, {}, std::move(data));
                                // 暂存请求按到达顺序重新分发: 此时端点已绑定新会话,
                                // 它们的会话校验与平时一致
                                self->replayStashedWhileSwitching();
                                co_return true;
                            },
                            [self, switchReqId, sender](std::string errmsg
                            ) -> asio::awaitable<bool> {
                                XX_LOGE("[session_ctrl] switch session failed: {}", errmsg);
                                // 切换可能已经改写了一部分绑定 (switchSession 先写
                                // config_.sessionId 再回推状态): 按当前绑定回一条确定失败,
                                // 并把暂存的请求放出去 —— 它们会按当前绑定各自得到确切结论,
                                // 不用等到超时
                                self->sendAck(
                                    sender,
                                    switchReqId,
                                    false,
                                    "switch_failed",
                                    errmsg
                                );
                                self->replayStashedWhileSwitching();
                                co_return false;
                            }
                        );
                        (void)committed;
                    },
                    asio::detached
                );
            } else if constexpr (std::is_same_v<T, WireBroadcastWatch>) {
                // 客户端要 / 不要 agent 端广播: 读初值 + 订阅, 之后的值经 plugin_data 转发
                handleBroadcastWatch(m, sender);
            } else if constexpr (std::is_same_v<T, WirePluginDataUp>) {
                // client 上行插件数据: 主题由 client 侧写全名 (client 族), 服务端原样
                // 发布到 agent 总线, agent 侧插件按同一主题名订阅 (读侧可跨族)
                // - `agentxx.client.host.*`: 主程序约定事件 (如 client_interfaces,
                //   client 主程序接口集上报); controller 与 client 是 1:N (同会话可
                //   多 client 接入/重连), 不做单值存储, 仅向 agent 总线转发
                // - `agentxx.client.plugin.<插件名>.<事件>`: client 插件数据
                // 两族都不以 `plugin.` 开头, 因此不会被 subscribePluginEvents 转发
                // 回客户端 (无环回)
                std::string topicErr;
                if (!agentxx::events::naming::validateReadableTopic(m.topic, &topicErr)
                    || !agentxx::events::naming::isClientTopic(m.topic)) {
                    XX_LOGW(
                        "[session_ctrl] WirePluginDataUp rejected: topic `{}` must be "
                        "`agentxx.client.*` ({})",
                        m.topic,
                        topicErr
                    );
                    sendAck(
                        sender,
                        m.reqId,
                        false,
                        "bad_topic",
                        fmt::format(
                            "topic `{}` must be `agentxx.client.*` ({})",
                            m.topic,
                            topicErr
                        )
                    );
                    return;
                }
                auto agent = agent_.lock();
                if (!agent || !agent->agentContext || !agent->agentContext->bus) {
                    XX_LOGW("[session_ctrl] WirePluginDataUp dropped (no agent bus): {}", m.topic);
                    sendAck(sender, m.reqId, false, "invalid_state", "agent bus is not available");
                    return;
                }
                // 对端缺失检测: client 插件数据在 agent 侧无同名插件时, 发布后将
                // 无订阅者而静默丢弃 —— 按插件名冷却限频警告, 避免静默丢数据造成
                // "操作成功"假象 (如 client /sysinfo 开关同步)
                if (m.topic.starts_with(agentxx::events::naming::kClientPluginDataPrefix)) {
                    const auto rest = std::string_view{m.topic}.substr(
                        agentxx::events::naming::kClientPluginDataPrefix.size()
                    );
                    const auto pluginName = rest.substr(0, rest.find('.'));
                    if (agent->agentContext->pluginManager && !pluginName.empty()
                        && !agent->agentContext->pluginManager->find(std::string{pluginName})) {
                        auto  now = std::chrono::steady_clock::now();
                        auto& at  = uplinkWarnAt_[std::string{pluginName}];
                        if (at < now - kUplinkWarnCooldown) {
                            at = now;
                            XX_LOGW(
                                "[session_ctrl] WirePluginDataUp from client: agent-side plugin "
                                "`{}` not loaded on server (topic `{}`, data will be dropped)",
                                pluginName,
                                m.topic
                            );
                        }
                    }
                }
                auto bus   = agent->agentContext->bus;
                auto topic = std::move(m.topic);
                auto data  = std::move(m.data);
                // EventBus::publish 为协程; 投递到总线 executor 执行
                // 带 reqId 时在 publish 之后应答: "已发布到总线"才是这一步真的完成
                const uint64_t pubReqId = m.reqId;
                asio::co_spawn(
                    bus->executor(),
                    [bus, topic = std::move(topic), data = std::move(data), self = shared_from_this(), sender, pubReqId](
                    ) -> asio::awaitable<void> {
                        // 发布抛异常也要回一帧 (带 reqId 的客户端在等结果, 不能只记日志)
                        co_await agentxx::util::catchErrorAsync(
                            [bus, topic, data]() -> asio::awaitable<void> {
                                co_await bus->publish(topic, data);
                                co_return;
                            },
                            [self, sender, pubReqId, topic](std::string errmsg
                            ) -> asio::awaitable<void> {
                                XX_LOGW(
                                    "[session_ctrl] publish client data to `{}` failed: {}",
                                    topic,
                                    errmsg
                                );
                                if (pubReqId != 0) {
                                    asio::post(
                                        self->ex_,
                                        [self, sender, pubReqId, errmsg] {
                                            self->sendAck(
                                                sender,
                                                pubReqId,
                                                false,
                                                "publish_failed",
                                                errmsg
                                            );
                                        }
                                    );
                                }
                                co_return;
                            }
                        );
                        if (pubReqId != 0) {
                            asio::post(self->ex_, [self, sender, pubReqId] {
                                self->sendAck(sender, pubReqId, true);
                            });
                        }
                        co_return;
                    },
                    asio::detached
                );
            }
        },
        std::move(msg)
    );
}

// ---------------------------------------------------------------------------
// 连接管理
// ---------------------------------------------------------------------------

void SessionServerAgentIO::handleHello(
    const WireHello&                             hello,
    std::vector<std::string>                     models,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    cancelGraceTimer();

    // 协议版本协商: 两侧都可能过时, 都要明确拒绝, 不静默降级
    // - 高于本服务端版本: 新客户端可能依赖本端不认识的消息/字段
    // - 低于最低兼容版本 (`kMinVersion`): 老对端按旧规则理解数据 (例如只看结果文本
    //   前缀判断工具成败), 继续跑会得到错误结论
    // - 判定与原因文案和客户端侧共用一份 (`WireProtocol::checkVersion` /
    //   `versionRejectReason`), 避免一边放行一边拒绝
    // - 拒绝时回 ok=false + 可读原因, 并记日志便于排查
    const auto versionCheck = agentxx::agent::WireProtocol::checkVersion(hello.protocolVersion);
    if (versionCheck != agentxx::agent::WireProtocol::VersionCheck::Ok) {
        const std::string reason = agentxx::agent::WireProtocol::versionRejectReason(
            versionCheck,
            hello.protocolVersion
        );
        XX_LOGW(
            "[session_ctrl] hello rejected: client protocol version {} out of server range "
            "[{}, {}] ({})",
            hello.protocolVersion,
            agentxx::agent::WireProtocol::kMinVersion,
            agentxx::agent::WireProtocol::kVersion,
            reason
        );
        WireHelloAck reject;
        reject.ok              = false;
        reject.sessionId       = config_.sessionId;
        reject.error           = reason;
        reject.protocolVersion = agentxx::agent::WireProtocol::kVersion;
        reject.capabilities    = agentxx::agent::serverWireCapabilities();
        if (sender) {
            // 连接阶段保持"未握手": 该对端不能发业务消息 (见 onPeerMessage 的阶段校验)
            sender->setStage(
                agentxx::agent::WireConnectionStage::Unhandshaken,
                "hello rejected: protocol version out of range"
            );
            sendToClient(sender, WireMessage{std::move(reject)});
        } else {
            sendToPeer(WireMessage{std::move(reject)});
        }
        return;
    }
    if (hello.protocolVersion == 0) {
        // 0 = 极老客户端 (未声明版本): kMinVersion > 0 时上面已拒绝, 这里只是防御
        XX_LOGD("[session_ctrl] hello without protocol version: treating as legacy client");
    } else {
        XX_LOGD(
            "[session_ctrl] hello protocol version {} capabilities={}",
            hello.protocolVersion,
            hello.capabilities.size()
        );
    }

    if (!hello.language.empty()) {
        auto agent = agent_.lock();
        if (agent) {
            // 配置显式指定会话语言时不被客户端界面语言覆盖 (客户端界面语言属
            // 各端本机偏好, 会话语言属可分发配置; 见 AgentContext::isLanguageExplicit)
            if (agent->isLanguageExplicit()) {
                XX_LOGD(
                    "SessionServerAgentIO: session language '{}' from config, ignore client "
                    "language '{}'",
                    agent->getLanguage(config_.sessionId),
                    hello.language
                );
            } else {
                agent->setLanguage(hello.language, config_.sessionId);
            }
        }
    }

    std::vector<WireDelta>         replayDeltas;
    std::optional<WireSyncPayload> replaySync;
    /// 客户端 lastSeq 已超出 delta 缓冲: 必须下发一份快照 (全部或增量补拉)
    bool                              deltaBufferMissed = false;
    std::vector<WireInterruptRequest> pendingInterrupts;

    auto sess = session();

    // 客户端声明的展示历史尾窗条数: 按连接记住, 该客户端之后的 Sync/切换会话
    // 都用它 (-1 = 未声明, 用服务端默认值 initialSyncTailCount, 已声明过的
    // 连接沿用上次的值)
    // - 没有 sender 的进程内调用 (直接调 handleHello) 不写入任何连接, 本次按
    //   hello 里的值同步
    size_t helloTail = config_.initialSyncTailCount;
    if (hello.historyTail >= 0) {
        helloTail = static_cast<size_t>(hello.historyTail);
        if (sender) {
            clientHistoryTail_[sender] = hello.historyTail;
        }
    } else if (sender) {
        helloTail = effectiveSyncTailCount(sender);
    }

    // 同步策略 (按代价从低到高, 先满足者胜出):
    // ① delta 重放: 实时重连 (客户端 lastSeq 仍在缓冲内) 时传输量最小
    // ② 增量补拉: 客户端给出已持有的展示历史序号时只补差量
    // ③ 完整/尾窗同步: 首次接入或序列不匹配时的回退
    if (hello.lastSeq > 0) {
        auto deltas = deltasSince(hello.lastSeq);
        if (deltas.has_value()) {
            replayDeltas = std::move(deltas.value());
        } else {
            deltaBufferMissed = true;
        }
        // 缓冲溢出 (客户端离线过久): 落到 ②/③ 处理, 不再无条件下发全部
        // 但必须给出快照 (客户端在等): 由下方的处理保证
    }

    // 增量补拉: 客户端给出已持有的展示历史序号时只补差量
    // - 优先于完整/尾窗同步, 但只有在序号落在服务端历史范围内时可用
    //   (序号超前说明客户端持有的是另一份历史, 如服务端会话被重建/换会话)
    // - 差量条数超过 [kIncrementalReplayMaxMessages] 时回退常规同步,
    //   避免长时间离线后一次传输过大
    // - 需要会话库可读 (序号是持久化序号): 内存模式 (无 SessionStore) 回退常规同步
    if (replayDeltas.empty() && hello.afterViewSeq > 0 && sess
        && hello.afterViewSeq <= sess->lastViewSeq()) {
        auto agent = agent_.lock();
        auto store = (agent && agent->agentContext && agent->agentContext->sessions)
                         ? agent->agentContext->sessions->sessionStore
                         : nullptr;
        if (store) {
            // 读库前先把节流窗口里未写入磁盘的展示历史刷出去:
            // 刚定稿的行 (≤3s) 只在内存里, 若它们既不在 delta 缓冲、又没写入数据库,
            // 增量补拉会静默少一两条 (客户端却据此认为已收全)
            sess->flushViewMessages();
            auto rows = store->loadViewMessagesAfter(
                config_.sessionId,
                hello.afterViewSeq,
                kIncrementalReplayMaxMessages + 1
            );
            if (rows.size() <= kIncrementalReplayMaxMessages) {
                replaySync = buildIncrementalSync(
                    std::move(rows),
                    static_cast<uint64_t>(hello.afterViewSeq)
                );
            } else {
                XX_LOGD(
                    "[session_ctrl] incremental replay too large ({} rows > {}), fall back to "
                    "full/tail sync (session={})",
                    rows.size(),
                    kIncrementalReplayMaxMessages,
                    config_.sessionId
                );
            }
        }
    }

    // 回退: 首次接入或 ①/② 均不可用 → 按 initialSyncTailCount 决定全部或尾窗同步。
    // 尾窗同步时客户端仅持有末尾窗口, 上方更早历史由其分页拉取
    // (WireGetViewMessages), 避免长会话恢复时整份传输
    // - delta 缓冲溢出 (deltaBufferMissed) 时客户端在等一份快照, 即使当前没有
    //   消息也必须下发 (空快照), 否则客户端握手后一直等不到同步
    if (!replaySync.has_value() && replayDeltas.empty()
        && (deltaBufferMissed || hello.lastSeq == 0)) {
        if (sess && sess->viewMessageCount() > 0) {
            replaySync = buildTailSync(helloTail);
        } else if (deltaBufferMissed) {
            replaySync = buildFullSync();
        }
    }

    for (const auto& [id, p] : pending_) {
        pendingInterrupts.push_back(WireInterruptRequest{
            .id        = id,
            .sessionId = config_.sessionId,
            .node      = p.node,
            .value     = p.value,
            .argJson   = p.argJson,
        });
    }

    // 先发送 HelloAck 再重放: 客户端 connect() 握手循环会丢弃 HelloAck 之前的消息,
    // 若先重放后 HelloAck, 完整 Sync/增量 WireDelta 会被客户端丢弃 → 重连后历史丢失。
    // HelloAck 之后发送的重放消息经客户端 recvQueue 缓冲, 由 runTransportLoop 正常处理。
    // ack.plugins: 服务端已加载 agent 侧插件结构化信息 (名字+版本+声明接口;
    // client 插件判断对端可用性与能力的正式通道; 与下方 server_plugins 约定
    // 事件二选一处理均可)
    std::vector<WireHelloAck::PluginInfo> loadedPlugins;
    if (auto agent = agent_.lock();
        agent && agent->agentContext && agent->agentContext->pluginManager) {
        for (const auto& p : agent->agentContext->pluginManager->list()) {
            WireHelloAck::PluginInfo info{.name = p.name, .version = p.version};
            info.interfaces = p.requiredInterfaces;
            for (const auto& n : p.optionalInterfaces) {
                info.interfaces.push_back(n);
            }
            loadedPlugins.push_back(std::move(info));
        }
    }
    WireHelloAck helloAck;
    helloAck.ok        = true;
    helloAck.sessionId = config_.sessionId;
    helloAck.models    = std::move(models);
    helloAck.plugins   = std::move(loadedPlugins);
    helloAck.deviceId  = utilxx::getDeviceId();
    // 协议版本与能力声明: 客户端据此判断可用功能 (如 afterViewSeq 补拉)
    helloAck.protocolVersion = agentxx::agent::WireProtocol::kVersion;
    helloAck.capabilities    = agentxx::agent::serverWireCapabilities();
    if (std::find(hello.capabilities.begin(), hello.capabilities.end(), "host_tools")
        != hello.capabilities.end()) {
        if (std::find(helloAck.capabilities.begin(), helloAck.capabilities.end(), "host_tools")
            == helloAck.capabilities.end()) {
            helloAck.capabilities.push_back("host_tools");
        }
    }
    if (auto agent = agent_.lock(); agent && agent->agentContext) {
        helloAck.workDir = agent->agentContext->getSessionWorkDir(config_.sessionId);
    }

    auto doSend = [&](WireMessage m) {
        if (sender) {
            sendToClient(sender, std::move(m));
        } else {
            sendToPeer(std::move(m));
        }
    };

    doSend(std::move(helloAck));

    // 握手完成: 该传输进入可收发业务消息的阶段
    if (sender) {
        sender->setStage(agentxx::agent::WireConnectionStage::Ready, "hello accepted");
    }

    for (const auto& d : replayDeltas) {
        doSend(d);
    }
    if (replaySync.has_value()) {
        doSend(std::move(replaySync.value()));
    }

    if (sender) {
        sendContextStats(sender);
    } else {
        sendContextStats();
    }

    // 队列快照: 只在接入方声明了能力时下发 (控制面要它; 界面没有声明, 之后的推送足够),
    // 否则“握手后按序读消息”的对端会多收一条
    if (std::find(
            hello.capabilities.begin(),
            hello.capabilities.end(),
            agentxx::agent::WireProtocol::kCapQueueSnapshot
        )
        != hello.capabilities.end()) {
        doSend(WireMessageQueueUpdate{
            .sessionId = config_.sessionId,
            .items     = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end()),
            .state     = std::string{sessionQueueStateText(queueState_)},
        });
    }

    // 权限状态随握手下发: 客户端接入即知道当前是否已完全授权 (Info 侧边栏
    // 授权按钮的初值; 后续变更由权限状态事件广播保持同步)
    // - 仅在 agent 加载了权限中间件时下发: 该状态本就由权限中间件持有, 未加载
    //   (如无 agent 的纯协议端点) 时下发一个恒 false 的状态没有意义, 且会让
    //   "握手后按序读消息" 的对端多收一条
    if (permissionMiddleware() != nullptr) {
        WirePermissionState permState;
        permState.fullAuth = fullAuthorized();
        doSend(std::move(permState));
    }

    for (auto& req : pendingInterrupts) {
        doSend(std::move(req));
    }

    // 主程序约定事件 (见文件头 kHostPluginName 注释):
    // - server_plugins: 同 ack.plugins 的约定事件形态 (结构化对象数组, 供
    //   已运行的 client 插件经 EVT_PLUGIN_DATA 订阅处理, 不依赖握手字段)
    // - client_attached: 每次连接握手后重发一次 (重连/同会话新客户端也能
    //   获得状态快照; 与 subscribePluginEvents 处的发布重复无害)
    if (auto agent = agent_.lock(); agent && agent->agentContext) {
        auto pluginInfos = utilxx_base::Json::array();
        if (agent->agentContext->pluginManager) {
            for (const auto& p : agent->agentContext->pluginManager->list()) {
                auto interfaces = p.requiredInterfaces;
                for (const auto& n : p.optionalInterfaces) {
                    interfaces.push_back(n);
                }
                pluginInfos.push_back({
                    {"name",       p.name    },
                    {"version",    p.version },
                    {"interfaces", interfaces}
                });
            }
        }
        publishHostEvent(
            agent->agentContext->bus,
            kEvtServerPlugins,
            utilxx_base::Json{
                {"plugins", pluginInfos}
        }.dump()
        );
        publishHostEvent(
            agent->agentContext->bus,
            kEvtClientAttached,
            fmt::format(R"_({{"sessionId":"{}"}})_", config_.sessionId)
        );
    }
}

void SessionServerAgentIO::onDisconnect(const std::shared_ptr<AgentIOTransportBase>& transport) {
    if (transport) {
        // cleanupClientResources 由 detachClient 调用
        // (退订广播 / 清历史尾窗 / 注销 host tool)
        detachClient(transport);
    } else {
        for (auto it = clients_.begin(); it != clients_.end();) {
            if (!(*it) || !(*it)->alive()) {
                cleanupClientResources(*it);
                if (transport_ == *it) {
                    transport_.reset();
                }
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
        if (!transport_ && !clients_.empty()) {
            transport_ = clients_.back();
        }
    }
    // 客户端全部断开默认不影响会话 (轮次继续执行, 挂起的中断等重连后再应答);
    // 只有显式打开 stopWhenAllClientsDisconnected 才按宽限期停止运行
    if (config_.stopWhenAllClientsDisconnected && !hasAliveClient()
        && turnActive_.load(std::memory_order_acquire)) {
        startGraceTimer();
    }
}

void SessionServerAgentIO::switchSession(std::string newThreadId) {
    if (newThreadId.empty() || newThreadId == config_.sessionId) {
        // 空 id 非法; 同一会话无需切换 (历史已同步, 重复完整 Sync 反而闪烁)
        if (newThreadId == config_.sessionId) {
            // 仍回推一次 Sync 校准客户端 (本地状态异常时); 与首次接入一致
            // 按各客户端的尾窗声明同步, 客户端整体重置窗口后可再分页拉取更早历史
            broadcastSync();
            sendContextStats();
        }
        return;
    }
    if (turnActive_.load(std::memory_order_acquire)) {
        // 双重保护: 客户端已拦截运行态切换, 此处再拦一次,
        // 避免轮次进行中被换走导致 WireDelta/输入错投到新会话
        XX_LOGW(
            "[session_ctrl] switchSession rejected: turn active (thread={})",
            config_.sessionId
        );
        return;
    }

    auto agent = agent_.lock();
    if (!agent || !agent->agentContext) {
        return;
    }

    const std::string oldThreadId = config_.sessionId;
    // 事件投递入口跟随会话: 旧会话不再指向本端点 (否则事件会被投给切走的会话)
    if (auto oldSession = session(); oldSession) {
        auto bound = oldSession->inputSink.lock();
        if (bound && bound.get() == static_cast<SessionInputSink*>(this)) {
            oldSession->inputSink.reset();
        }
    }
    config_.sessionId             = newThreadId;
    // delta 重放缓冲属于旧会话的 seq 空间, 新会话 seq 独立编号, 清空避免错配重放
    deltaBuffer_.clear();
    // 消息队列与待合并输入重置 (旧会话的排队输入不再适用于新会话)
    messageQueue_.clear();
    collectPending_.clear();
    setQueueState(SessionQueueState::Idle, "session switched");
    pendingInsert_ = false;

    XX_LOGI("[session_ctrl] switched session: {} -> {}", oldThreadId, config_.sessionId);

    // 新会话同样以本端点为驱动者 (仅在当前线程缓存命中, 切换前已校验过)
    if (auto newSession = session(); newSession) {
        newSession->inputSink = weak_from_this();
    }

    // 回推新会话状态: Sync (历史消息, 按每个客户端的尾窗声明天构建;
    // 载荷带 sessionId, 客户端据此跟随绑定会话) + 模型信息 + 上下文统计
    broadcastSync();

    // 模型信息必须与客户端接入路径 (WireGetModel) 同构: 除当前模型名与可用
    // 模型列表外还要带上各模型的多模态能力 —— 客户端切换会话后收到的
    // WireModelInfo 若缺 capabilities, 其能力表将为空, 输入栏的附件按钮消失
    broadcastModelInfo(true);

    sendContextStats();
}

bool SessionServerAgentIO::resolveInterrupt(int64_t id, utilxx_base::Json result) {
    auto it = pending_.find(id);
    if (it == pending_.end()) {
        return false;
    }
    it->second.ch->try_send(ErrorCode{}, std::move(result));
    // 该中断已被某一客户端处理解决, 广播通知所有客户端此中断已结束
    sendToPeer(WireInterruptExpired{id, config_.sessionId});
    return true;
}

void SessionServerAgentIO::onCancel(std::string_view reason) {
    auto sess = session();
    if (sess) {
        auto token = sess->getCancelToken();
        if (token && !token->is_cancelled()) {
            // 排查"没有用户操作但轮次被取消"时直接看出发起方
            XX_LOGI(
                "[session_ctrl] session cancel requested ({}; session={})",
                reason,
                config_.sessionId
            );
        }
        if (token) {
            token->cancel();
        }
    }
}

// ---------------------------------------------------------------------------
// 插件事件转发
// ---------------------------------------------------------------------------

void SessionServerAgentIO::subscribePluginEvents() {
    if (pluginSubscribed_) {
        return;
    }
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->bus) {
        return;
    }
    auto bus  = agent->agentContext->bus;
    auto self = shared_from_this();
    // 订阅需要下发给客户端的主题, 逐个原样转发为 WirePluginData:
    // - `plugin.` 段: agent 侧插件发布的事件 (载荷均为 std::string (JSON),
    //   类型不匹配跳过); 主程序不解析语义, 频率由插件控制
    // - `agentxx.agent.host.` 段: 主程序约定事件 (client_attached / server_plugins)
    // client 上行数据走 `agentxx.client.*`, 不在这两个前缀里, 因此不会环回
    auto forward = [weakSelf = std::weak_ptr<SessionServerAgentIO>{self}](std::string_view topic,
                                                                        const std::any& payload) {
        auto sp = weakSelf.lock();
        if (!sp) {
            return;
        }
        if (payload.type() != typeid(std::string)) {
            return;
        }
        WirePluginData wpd;
        wpd.topic = std::string{topic};
        wpd.data  = std::any_cast<const std::string&>(payload);
        // 回调运行在 bus executor (与 ex_ 同一 ioCtx); 仍 post 到 ex_
        // 统一串行化端点状态访问 (与插件侧线程解耦)
        asio::post(sp->ex_, [sp, w = std::move(wpd)]() mutable {
            sp->sendToPeer(std::move(w));
        });
    };
    pluginSubId_ = bus->listenPrefix("plugin.", forward);
    hostSubId_   = bus->listenPrefix("agentxx.agent.host.", std::move(forward));
    pluginSubscribed_ = true;
    // 音播声明回调: 客户端的 `broadcast_watch` 可能先于插件声明到达, 名字一出现
    // 就给它补上订阅与初值（回调可能在任意线程, 投递回 ex_）
    if (agent->agentContext->pluginManager) {
        if (auto registry = agent->agentContext->pluginManager->broadcasts()) {
            std::weak_ptr<SessionServerAgentIO> weakSelf = self;
            registry->setDeclareCallback([weakSelf](std::string_view id) {
                auto sp = weakSelf.lock();
                if (!sp) {
                    return;
                }
                std::string name{id};
                asio::post(sp->ex_, [sp, name = std::move(name)]() {
                    sp->onBroadcastDeclared(name);
                });
            });
        }
    }
    // 权限状态变更订阅 (完全授权切换广播)
    subscribePermissionEvents(bus);
    // 上下文压缩完成订阅 (命令应答只在压缩真的结束后发出)
    subscribeSummarizationDone(bus);
    // 发布主程序约定事件 client_attached: 双端插件据此重发当前状态快照,
    // 修复"status 等一次性事件先于本订阅发布而丢失 → 客户端滞留初始占位"
    // 的问题 (晚创建的控制器/晚接入的客户端由此获得快照)
    publishHostEvent(
        bus,
        kEvtClientAttached,
        fmt::format(R"_({{"sessionId":"{}"}})_", config_.sessionId)
    );
}

void SessionServerAgentIO::subscribePermissionEvents(
    const std::shared_ptr<agentxx::events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    auto self = shared_from_this();
    fullAuthSubId_
        = bus->get<events::EventPermissionFullAuthChanged>(events::Topic::PermissionFullAuth)
              .subscribe(
                  [weakSelf = std::weak_ptr<SessionServerAgentIO>{self
                   }](const events::EventPermissionFullAuthChanged& evt) -> asio::awaitable<void> {
                      auto sp = weakSelf.lock();
                      if (!sp) {
                          co_return;
                      }
                      // 回调运行在 bus executor; post 到 ex_ 统一串行化端点状态
                      // 访问 (与插件事件转发同一处理方式)
                      asio::post(sp->ex_, [sp, fullAuth = evt.fullAuth] {
                          sp->sendToPeer(WirePermissionState{fullAuth});
                      });
                      co_return;
                  }
              );
}

void SessionServerAgentIO::subscribeSummarizationDone(
    const std::shared_ptr<agentxx::events::EventBus>& bus
) {
    if (!bus) {
        return;
    }
    auto self     = shared_from_this();
    compactDoneSubId_
        = bus->get<events::EventCompactContextDone>(events::Topic::SummarizationCompactDone)
              .subscribe(
                  [weakSelf = std::weak_ptr<SessionServerAgentIO>{self
                   }](const events::EventCompactContextDone& evt) -> asio::awaitable<void> {
                      auto sp = weakSelf.lock();
                      if (!sp) {
                          co_return;
                      }
                      // 回调运行在 bus executor; post 到 ex_ 统一串行化端点状态
                      asio::post(sp->ex_, [sp, sid = evt.sessionId, ok = evt.ok] {
                          auto it = sp->pendingCompactAcks_.find(sid);
                          if (it == sp->pendingCompactAcks_.end() || it->second.empty()) {
                              return;
                          }
                          // 同一会话可能先后提交多次压缩: 完成事件按次发布, 逐个 FIFO 应答
                          auto pending = it->second.front();
                          it->second.pop_front();
                          if (it->second.empty()) {
                              sp->pendingCompactAcks_.erase(it);
                          }
                          utilxx_base::Json data = utilxx_base::Json::object();
                          data["ok"]            = ok;
                          sp->sendAck(
                              pending.sender,
                              pending.reqId,
                              ok,
                              ok ? std::string_view{} : std::string_view{"compaction_failed"},
                              ok ? std::string{}
                                 : std::string{"context compaction did not complete"},
                              std::move(data)
                          );
                      });
                      co_return;
                  }
              );
}

agentxx::middleware::PermissionMiddlewareHandle*
    SessionServerAgentIO::permissionMiddleware() const {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : agent->agentContext->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

bool SessionServerAgentIO::fullAuthorized() const {
    auto* permission = permissionMiddleware();
    return permission != nullptr && permission->isFullAuthorized();
}

bool SessionServerAgentIO::setFullAuthorized(bool authorized) {
    auto* permission = permissionMiddleware();
    if (permission == nullptr) {
        XX_LOGW("[session_ctrl] set full-auth ignored: permission middleware not assembled");
        return false;
    }
    // 权限中间件为 agent 级 (跨会话共享): 状态变更会发布事件, 由本端点
    // (以及其他会话端点) 的订阅广播给各自客户端
    permission->setFullAuthorized(authorized);
    XX_LOGI("[session_ctrl] full authorization set to {}", authorized ? "true" : "false");
    return true;
}

// ---------------------------------------------------------------------------
// 驱动循环
// ---------------------------------------------------------------------------

asio::awaitable<void> SessionServerAgentIO::run() {
    running_.store(true, std::memory_order_release);
    // 订阅插件事件 (转发 WirePluginData 供客户端展示插件状态)
    subscribePluginEvents();
    // 预热会话: 会话历史从 SQLite 加载是阻塞操作, 若留到首个请求 (hello/分页/
    // 用户输入) 才做, 会同步卡住 io 线程 (长历史会话可达数百毫秒), 期间所有
    // 会话的 LLM 流/工具执行全部停摆。此处先异步预热一次 (loadSession 卸载到
    // 线程池), 之后的 session() 都是缓存命中
    if (auto agent = agent_.lock(); agent && agent->agentContext) {
        co_await agent->agentContext->getSessionAsync(config_.sessionId);
    }
    // 持久化收件箱恢复: 未投递的输入作为"待确认"回到队列并暂停,
    // 不自动执行 —— 进程重启后重放副作用的代价高于"少跑一轮"
    recoverPendingInputs();
    // 事件投递入口: 登记本端点作为该会话的驱动者 (事件中心据此选路:
    // 轮次在跑 → 待注入输入, 空闲 → 开新轮)
    if (auto sess = session()) {
        sess->inputSink = weak_from_this();
    }
    while (!stopped_.load(std::memory_order_acquire)) {
        if (pendingInsert_) {
            pendingInsert_ = false;
            setQueueState(SessionQueueState::Draining, "insert after interrupt");
        }

        if (isQueueHalted() || messageQueue_.empty()) {
            turnActive_.store(false, std::memory_order_release);
            auto [ec, val]
                = co_await wakeChannel_->async_receive(asio::as_tuple(asio::use_awaitable));
            if (ec || stopped_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }

        // 取出队首消息
        auto currentItem = std::move(messageQueue_.front());
        messageQueue_.pop_front();
        sendMessageQueueUpdate();

        turnActive_.store(true, std::memory_order_release);
        setQueueState(
            queueState_ == SessionQueueState::Draining ? SessionQueueState::Draining
                                                       : SessionQueueState::Running,
            "turn started"
        );
        // 收件箱: 该条目已进入执行路径 (重启后不再作为"待确认"恢复)
        persistInputStatus(
            currentItem.id,
            SessionStore::SessionInputStatus::Promoted,
            session() ? session()->deltaSeq : 0
        );

        auto agent = agent_.lock();
        if (!agent) {
            turnActive_.store(false, std::memory_order_release);
            break;
        }

        std::string turnModel = std::move(currentItem.model);

        // 轮次携带的模型 (输入入队时指定的): 先切到会话上并广播给所有 client-io,
        // 让各端看到的当前模型跟着变 (runTurnAsync 开头还会再选一次, 无副作用)
        if (!turnModel.empty()) {
            const std::string modelBefore = agent->getCurrentModelName(config_.sessionId);
            agent->selectModel(config_.sessionId, turnModel);
            if (agent->getCurrentModelName(config_.sessionId) != modelBefore) {
                broadcastModelInfo(true);
            }
        }

        // catchErrorAsync: 取消类异常 (CanceledException/NodeInterrupt) 与普通异常
        // 一致转为错误消息通知客户端 (onRethrow), 避免异常逃逸 co_spawn 完成处理器;
        // 其余异常同样转为错误消息
        // 错误提示: agent 线程插入会话历史并发送 MessageTip WireDelta (覆盖
        // runTurnAsync 自身抛异常的回退路径, 与主路径提示一致)
        auto sendErrorTip = [&](std::string_view errmsg) {
            auto sess = session();
            if (!sess) {
                return;
            }
            auto vm          = ViewMessage::makeText(ViewMessage::Role::Tip, std::string{errmsg});
            vm.tip->tipLevel = ViewMessage::TipLevel::Error;
            vm.collapsed     = true;
            vm.id            = sess->appendViewMessage(vm);
            // 新产出的 WireDelta 必须分配会话级 seq (统一经 Session::nextDeltaSeq):
            // 重放缓冲依赖 seq 单调性, 未分配 seq (=0) 的 WireDelta 不会入缓冲,
            // 断线重连增量重放时该消息会丢失, 导致客户端历史与服务端不一致
            auto d = WireDelta{
                .message = std::make_shared<ViewMessage>(std::move(vm)),
                .type    = WireDelta::Type::InsertMessage,
            };
            d.seq = sess->nextDeltaSeq();
            sendToPeer(std::move(d));
            sess->flushViewMessages();
        };

        BaseAgent::TurnResult turnResult;
        // 本轮开始时间: 控制面靠它分辨“这条 turn_result 是不是我等到的那一轮”;
        // 不填时字段为 0, `cli send` 会一直等到超时
        const auto turnStartMs = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()
            )
                .count()
        );

        // 本轮结果统一在这里组: startTimeMs 用同一份基准, durationMs 当场算好,
        // 三条结束路径 (正常/异常/重抛) 的字段规则才能一致
        auto sendTurnResult = [&](bool hasError, std::string errorMessage, bool interrupted) {
            const auto nowMs = static_cast<int64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()
                )
                    .count()
            );
            sendToPeer(WireTurnResult{
                .sessionId    = config_.sessionId,
                .errorMessage = std::move(errorMessage),
                .startTimeMs  = turnStartMs,
                .durationMs   = nowMs > turnStartMs ? nowMs - turnStartMs : 0,
                .hasError     = hasError,
                .interrupted  = interrupted,
            });
        };

        co_await agentxx::util::catchErrorAsync<bool>(
            [&]() -> asio::awaitable<bool> {
                turnResult = co_await agent->runTurnAsync(
                    config_.sessionId,
                    currentItem.text,
                    shared_from_this(),
                    turnModel,
                    std::move(currentItem.attachments),
                    // 来源标记 (事件投递/用户输入): 传给展示消息与 TurnStart 增量
                    currentItem.source
                );
                sendTurnResult(turnResult.hasError, turnResult.errorMessage, turnResult.interrupted);
                sendContextStats();
                co_return true;
            },
            [&](std::string errmsg) -> asio::awaitable<bool> {
                XX_LOGE("[session_ctrl] turn error: {}", errmsg);
                sendErrorTip(errmsg);
                turnResult.hasError     = true;
                turnResult.errorMessage = errmsg;
                turnResult.interrupted  = false;
                sendTurnResult(true, std::move(errmsg), false);
                co_return false;
            },
            [&](std::string& errmsg) -> std::optional<bool> {
                XX_LOGE("[session_ctrl] turn error: {}", errmsg);
                sendErrorTip(errmsg);
                turnResult.hasError     = true;
                turnResult.errorMessage = errmsg;
                turnResult.interrupted  = false;
                sendTurnResult(true, std::move(errmsg), false);
                return false;
            }
        );

        // 仅当正常执行成功一轮后，才继续自动发送消息队列中的消息
        if (!turnResult.hasError && !turnResult.interrupted) {
            setQueueState(
                messageQueue_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "turn completed"
            );
        } else if (std::any_of(
                       messageQueue_.begin(),
                       messageQueue_.end(),
                       [](const MessageQueueItem& item) { return item.resumeRequested; }
                   )) {
            // 队列里有事件输入要求"结果必须进上下文" (后台任务结果等): 不置暂停,
            // 否则它只能等到用户下次发消息才被顺带执行
            setQueueState(
                messageQueue_.empty() ? SessionQueueState::Idle : SessionQueueState::Running,
                "event input asked to resume"
            );
        } else {
            setQueueState(SessionQueueState::Paused, "turn failed or interrupted");
            if (!messageQueue_.empty()) {
                sendMessageQueueUpdate();
            }
        }
        turnActive_.store(false, std::memory_order_release);
    }
    running_.store(false, std::memory_order_release);
}

void SessionServerAgentIO::stop() {
    if (stopped_.load(std::memory_order_acquire)) {
        return;
    }
    asio::dispatch(ex_, [self = shared_from_this()]() {
        self->stopImpl();
    });
}

void SessionServerAgentIO::stopImpl() {
    bool expected = false;
    if (!stopped_.compare_exchange_strong(expected, true)) {
        return;
    }
    // 事件投递入口解绑: 停止后不再接事件输入 (投递方会看到 sink 已失效)
    if (auto agent = agent_.lock(); agent && agent->agentContext && agent->agentContext->sessions) {
        if (auto sess = agent->agentContext->sessions->get(config_.sessionId); sess) {
            auto bound = sess->inputSink.lock();
            if (bound && bound.get() == static_cast<SessionInputSink*>(this)) {
                sess->inputSink.reset();
            }
        }
    }
    cancelGraceTimer();
    failAllPending();
    wakeChannel_->close();
    // 待合并输入丢弃 (端点已停止, 无需应答)
    collectPending_.clear();
    collectTimer_->cancel();
    // 后台任务段刷新定时器同样停掉 (回调会把快照推给已断开的客户端)
    asyncWorksStatsTimer_->cancel();
    // 切换会话期间暂存的消息一并丢弃 (端点已停止, 不再重放)
    switchTargetId_.clear();
    stashedWhileSwitching_.clear();
    onCancel("endpoint_stop");
    // 退订插件事件前缀 (防止端点析构后回调悬垂)
    if (pluginSubId_ != 0) {
        if (auto agent = agent_.lock(); agent && agent->agentContext && agent->agentContext->bus) {
            agent->agentContext->bus->unlistenPrefix(pluginSubId_);
        }
        pluginSubId_ = 0;
    }
    if (hostSubId_ != 0) {
        if (auto agent = agent_.lock(); agent && agent->agentContext && agent->agentContext->bus) {
            agent->agentContext->bus->unlistenPrefix(hostSubId_);
        }
        hostSubId_ = 0;
    }
    // 退订权限状态变更事件 (同上)
    if (fullAuthSubId_ != 0) {
        if (auto agent = agent_.lock(); agent && agent->agentContext && agent->agentContext->bus) {
            agent->agentContext->bus
                ->get<events::EventPermissionFullAuthChanged>(events::Topic::PermissionFullAuth)
                .unsubscribe(fullAuthSubId_);
        }
        fullAuthSubId_ = 0;
    }
    // 退订上下文压缩完成事件 (未完成的应答随端点一起丢弃: 对端已断开)
    if (compactDoneSubId_ != 0) {
        if (auto agent = agent_.lock(); agent && agent->agentContext && agent->agentContext->bus) {
            agent->agentContext->bus
                ->get<events::EventCompactContextDone>(events::Topic::SummarizationCompactDone)
                .unsubscribe(compactDoneSubId_);
        }
        compactDoneSubId_ = 0;
    }
    pendingCompactAcks_.clear();
    // 每条连接在本端点上的记录 (广播订阅 / 控制面标记 / 历史尾窗 / host tool) 一并清掉
    for (auto& t : clients_) {
        cleanupClientResources(t);
    }
    while (!broadcastWatch_.empty()) {
        dropBroadcastWatch(broadcastWatch_.begin()->first);
    }
    controlClients_.clear();
    clientHistoryTail_.clear();
    clientHostTools_.clear();
    for (auto& t : clients_) {
        if (t) {
            t->close();
        }
    }
    clients_.clear();
    if (transport_) {
        transport_->close();
        transport_.reset();
    }
}

// ---------------------------------------------------------------------------
// 推送 / 缓冲
// ---------------------------------------------------------------------------

std::optional<std::vector<WireDelta>> SessionServerAgentIO::deltasSince(uint64_t seq) {
    if (deltaBuffer_.empty()) {
        return std::nullopt;
    }
    uint64_t oldest = deltaBuffer_.front().seq;
    uint64_t newest = deltaBuffer_.back().seq;
    if (seq + 1 < oldest) {
        return std::nullopt;
    }
    // 客户端记录的序号超过服务端当前 seq: 服务端进程重启/会话重建后 seq 从 0 重新
    // 计数, 按增量续传只能得到空列表 (客户端将永远收不到新增量, 界面不再刷新),
    // 故回退完整 Sync (客户端据 sync 的 deltaSeq 重置序号)
    if (seq > newest) {
        XX_LOGI(
            "[session_ctrl] delta seq regressed (client={}, server={}), fallback to full sync "
            "(thread={})",
            seq,
            newest,
            config_.sessionId
        );
        return std::nullopt;
    }
    std::vector<WireDelta> out;
    for (const auto& d : deltaBuffer_) {
        if (d.seq > seq) {
            out.push_back(d);
        }
    }
    return out;
}

WireSyncPayload SessionServerAgentIO::buildFullSync() {
    WireSyncPayload p;
    // 快照所属会话: 客户端据此发现服务端已换会话并跟随切换
    p.sessionId = config_.sessionId;
    p.fromIndex = 0;
    auto sess   = session();
    if (sess) {
        const auto total = static_cast<uint64_t>(sess->viewMessageCount());
        p.totalMessages  = total;
        // 完整同步 = 取整个下标空间; 窗口化后内存里只有尾部, 这段必然回库读一次
        // (stdio / jsonl / FFI 这类没有"向上翻页"的界面才走这里)
        if (total > 0) {
            (void)sess->collectViewRange(0, total, p.messages);
        }
        // 快照序号: 客户端据此重置去重用的序号 (服务端 seq 可能已重新计数)
        p.deltaSeq    = sess->deltaSeq;
        p.lastViewSeq = sess->lastViewSeq();
        // 直播槽 (进行中的流式消息): 中途接入的客户端据此补上这半截内容
        p.streaming = sess->streamingView;
    }
    p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState   = std::string{sessionQueueStateText(queueState_)};
    return p;
}

size_t SessionServerAgentIO::effectiveSyncTailCount(
    const std::shared_ptr<AgentIOTransportBase>& transport
) const noexcept {
    // 该客户端声明的优先 (-1 = 未声明); 负数一律当"未声明"处理
    if (transport) {
        if (const auto it = clientHistoryTail_.find(transport);
            it != clientHistoryTail_.end() && it->second >= 0) {
            return static_cast<size_t>(it->second);
        }
    }
    return config_.initialSyncTailCount;
}

WireSyncPayload SessionServerAgentIO::buildTailSync(size_t tailCount) {
    if (tailCount == 0) {
        return buildFullSync();
    }
    WireSyncPayload p;
    p.sessionId = config_.sessionId;
    auto sess   = session();
    if (!sess) {
        p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
        p.queueState   = std::string{sessionQueueStateText(queueState_)};
        return p;
    }
    const uint64_t total = sess->viewMessageCount();
    // 窗口起始下标: 总数不足窗口大小时从 0 开始 (此时等同于完整同步)
    const uint64_t start = (total > tailCount) ? (total - tailCount) : 0;
    p.fromIndex          = start;
    p.totalMessages      = total;
    if (total > start) {
        // 尾窗一定落在内存窗口里 (窗口右端就是最新一条), 通常不需要读库;
        // 万一会话窗口比尾窗还小 (cap < tail), collectViewRange 会自己回库补
        if (!sess->collectViewRange(start, total, p.messages)) {
            p.messages.clear();
        }
    }
    // 快照序号: 客户端据此重置去重用的序号 (服务端 seq 可能已重新计数)
    p.deltaSeq     = sess->deltaSeq;
    p.lastViewSeq  = sess->lastViewSeq();
    p.streaming    = sess->streamingView;
    p.messageQueue = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState   = std::string{sessionQueueStateText(queueState_)};
    return p;
}

WireSyncPayload SessionServerAgentIO::buildIncrementalSync(
    std::vector<SequencedViewMessage> rows,
    uint64_t                          afterSeq
) {
    WireSyncPayload p;
    p.incremental = true;
    p.sessionId   = config_.sessionId;
    auto sess     = session();
    if (!sess) {
        // 会话不可用 (已释放): 回退完整同步语义 (客户端整体重置)
        return buildFullSync();
    }
    // 老数据 (无 msg id) 无法在客户端去重: 回退完整同步
    for (const auto& row : rows) {
        if (row.message.id.empty()) {
            XX_LOGD(
                "[session_ctrl] incremental replay unavailable: message without id (seq={}, session={})",
                row.seq,
                config_.sessionId
            );
            return buildFullSync();
        }
    }
    const uint64_t total = sess->viewMessageCount();
    // 追加位置: 本批消息的起始绝对下标 (= 首行 seq - 1)
    // - 老实现用 `total - rows.size()`, 依赖"补拉永远到末尾"这个前提;
    //   现在可以精确算, 与真实下标空间一一对应
    p.fromIndex = rows.empty() ? total : (rows.front().seq - 1);
    p.messages.reserve(rows.size());
    for (auto& row : rows) {
        p.messages.push_back(std::move(row.message));
    }
    p.totalMessages = total;
    p.deltaSeq      = sess->deltaSeq;
    p.lastViewSeq   = sess->lastViewSeq();
    p.messageQueue  = std::vector<MessageQueueItem>(messageQueue_.begin(), messageQueue_.end());
    p.queueState    = std::string{sessionQueueStateText(queueState_)};
    XX_LOGD(
        "[session_ctrl] incremental replay {} message(s) after seq {} (fromIndex={}, session={})",
        p.messages.size(),
        afterSeq,
        p.fromIndex,
        config_.sessionId
    );
    return p;
}

void SessionServerAgentIO::handleRenameSession(
    const WireRenameSession&                     req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    auto reply = [this, &sender](WireRenameSessionResult result) {
        if (sender) {
            sendToClient(sender, WireMessage{std::move(result)});
        } else {
            sendToPeer(WireMessage{std::move(result)});
        }
    };

    // 会话 id 为空 = 当前绑定会话 (与其它请求一致); 非空时允许改列表里的任意会话
    const std::string sessionId = req.sessionId.empty() ? config_.sessionId : req.sessionId;
    const std::string title     = normalizeSessionTitle(req.title);

    WireRenameSessionResult result;
    result.sessionId = sessionId;
    result.reqId     = req.reqId;

    if (title.empty()) {
        result.error = "session title must not be empty";
        reply(std::move(result));
        return;
    }

    auto agent = agent_.lock();
    auto store = (agent && agent->agentContext && agent->agentContext->sessions)
                     ? agent->agentContext->sessions->sessionStore
                     : nullptr;
    if (!store) {
        result.error = "session store is not available (persistence disabled)";
        reply(std::move(result));
        return;
    }
    // 不存在的会话不建目录: 改名是"给已有会话起名", 不是新建会话的入口
    if (!store->sessionDataDirExists(sessionId)) {
        result.error = fmt::format("session '{}' does not exist", sessionId);
        reply(std::move(result));
        return;
    }
    if (!store->setSessionTitle(sessionId, title)) {
        result.error = "failed to persist the session title";
        reply(std::move(result));
        return;
    }

    XX_LOGI("[session_ctrl] session '{}' renamed to '{}'", sessionId, title);
    result.ok    = true;
    result.title = title;
    // 其余已接入的 client-io 收到一条 reqId=0 的成功结果作广播通知
    // (发起方先拿到带 reqId 的应答)
    WireRenameSessionResult notice;
    notice.sessionId = sessionId;
    notice.title     = title;
    notice.ok        = true;
    reply(std::move(result));
    if (sender) {
        broadcastToClientsExcept(sender, WireMessage{std::move(notice)});
    }

    // 当前会话的标题缓存同步: 界面 (信息侧边栏) 从上下文统计里的标题显示
    // (改其他会话时本项不变)
    if (sessionId == config_.sessionId) {
        if (auto sess = session(); sess && sess->contextStats) {
            sess->contextStats->title = title;
        }
        sendContextStats();
    }
}

bool SessionServerAgentIO::acceptSessionScope(
    std::string_view                             sessionId,
    const std::shared_ptr<AgentIOTransportBase>& sender,
    std::string_view                             what,
    uint64_t                                     reqId
) {
    // 空 sessionId = 未指定: 按当前绑定会话处理 (旧客户端兼容, 语义与拆分前一致)
    if (sessionId.empty() || sessionId == config_.sessionId) {
        return true;
    }
    XX_LOGW(
        "SessionServerAgentIO: reject '{}' for session '{}' (endpoint bound to '{}')",
        what,
        sessionId,
        config_.sessionId
    );
    const std::string detail = fmt::format(
        "request '{}' targets session '{}' but this endpoint serves '{}'",
        what,
        sessionId,
        config_.sessionId
    );
    if (reqId != 0) {
        // 带 reqId 的调用方拿确定失败 (不必等超时); 旧对端仍只收 WireError
        sendAck(sender, reqId, false, "session_mismatch", detail);
        return false;
    }
    sendToClient(
        sender,
        WireError{
            .code    = WireErrorCode::SessionMismatch,
            .message = detail,
        }
    );
    return false;
}

bool SessionServerAgentIO::stashWhileSwitching(
    const WireMessage&                           msg,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    if (switchTargetId_.empty()) {
        return false;
    }
    // 握手与切换请求本身不暂存: 前者属于连接建立流程 (重连后客户端要立刻拿到
    // hello_ack), 后者要马上登记为最新的切换目标
    if (std::holds_alternative<WireHello>(msg) || std::holds_alternative<WireSwitchSession>(msg)) {
        return false;
    }
    // 只暂存发给"正在切换过去的那个会话"的请求; 发给其他会话的照常按当前绑定
    // 校验, 切换后迟到的旧会话请求仍按既有规则拒绝
    if (wireSessionIdOf(msg) != switchTargetId_) {
        return false;
    }
    if (stashedWhileSwitching_.size() >= kMaxStashedWhileSwitching) {
        XX_LOGW(
            "SessionServerAgentIO: too many requests while switching to session '{}' "
            "(more than {}); stop deferring them",
            switchTargetId_,
            kMaxStashedWhileSwitching
        );
        return false;
    }
    stashedWhileSwitching_.emplace_back(msg, sender);
    return true;
}

void SessionServerAgentIO::replayStashedWhileSwitching() {
    if (stashedWhileSwitching_.empty()) {
        return;
    }
    // 先整体移出: 重放中的请求可能再次触发切换, 不能让它改写正在遍历的容器
    auto stashed = std::move(stashedWhileSwitching_);
    stashedWhileSwitching_.clear();
    for (auto& [msg, sender] : stashed) {
        onPeerMessage(std::move(msg), sender);
    }
}

void SessionServerAgentIO::handleGetViewMessages(
    const WireGetViewMessages&                   req,
    const std::shared_ptr<AgentIOTransportBase>& target
) {
    // 默认页大小: 客户端 count==0 时的回退 (与 TUI 端请求页大小一致)
    static constexpr uint32_t kDefaultHistoryPageSize = 100;

    WireViewMessagesPage page;
    page.sessionId = config_.sessionId;
    page.reqId     = req.reqId;
    // 会话校验: 端点绑定单一会话; 不匹配的请求按错投处理回空页
    // (切换会话后迟到的旧请求 / 客户端状态异常), 避免泄漏其他会话内容
    if (!req.sessionId.empty() && req.sessionId != config_.sessionId) {
        sendToClient(target, std::move(page));
        return;
    }
    auto sess = session();
    if (!sess) {
        // 会话不存在 (已清理/未创建): 回空页, totalMessages=0 使客户端
        // 判定无更早历史并复位加载状态
        sendToClient(target, std::move(page));
        return;
    }
    const uint64_t total = sess->viewMessageCount();
    page.totalCount      = total;
    // beforeIndex == 0 视为"从末尾向前取" (客户端首次加载时的默认请求);
    // 正常分页流程窗口顶部为 0 时客户端不应再发起请求
    const uint64_t before
        = (req.beforeIndex == 0) ? total : std::min<uint64_t>(req.beforeIndex, total);
    const uint32_t count
        = (req.count == 0) ? kDefaultHistoryPageSize : std::min(req.count, kDefaultHistoryPageSize);
    const uint64_t cnt = std::min<uint64_t>(count, before);
    page.startIndex    = before - cnt;
    if (cnt > 0) {
        // 页从内存/库拼接 (窗口化后更早的页只能回库读)
        // - 取不到 (库不可用): 回空页, 客户端据 startIndex+条数对账后停止上拉,
        //   不会把不连续的内容当成合法页
        if (!sess->collectViewRange(page.startIndex, before, page.messages)) {
            page.messages.clear();
        }
    }
    sendToClient(target, std::move(page));
}

void SessionServerAgentIO::sendContextStats(const std::shared_ptr<AgentIOTransportBase>& target) {
    auto sess = session();
    if (!sess || !sess->contextStats) {
        return;
    }
    // 会话标题缓存尚未取得时向会话库要一次: 自动标题 (首条用户消息预览) 是
    // 会话写入磁盘时写的, 本端的缓存无法提前知道; 拿到即缓存, 之后不再读库
    // (改名路径由 handleRenameSession 直接写入缓存)
    if (sess->contextStats->title.empty()) {
        auto agent = agent_.lock();
        if (agent && agent->agentContext && agent->agentContext->sessions) {
            if (auto store = agent->agentContext->sessions->sessionStore) {
                sess->contextStats->title = store->sessionTitle(config_.sessionId);
            }
        }
    }
    // 上下文占用 + 会话累计用量 + 后台任务段统一拼接 (界面显示已消耗/输入/输出/缓存
    // token 与信息侧边栏「后台任务」段); 任何一处统计推送都不能只带一部分字段 ——
    // 客户端按整份覆盖, 少填的字段等于把它清空
    auto agent = agent_.lock();
    WireContextStats stats = io::makeWireContextStats(
        (agent && agent->agentContext) ? agent->agentContext : nullptr,
        config_.sessionId,
        *sess->contextStats
    );
    if (target) {
        sendToClient(target, stats);
    } else {
        sendToPeer(stats);
    }
}

void SessionServerAgentIO::onViewMessagesReplaced() {
    // 展示历史被整段替换 (插件接口表 set_view_messages): 旧行与 id 全换, 没有可用
    // 增量, 直接重推一次同步载荷 (客户端 ViewReplica::reset 整体重建)。
    // 调用方通常已在 io 线程; 不在时 dispatch 回来, 与其它被动入口一致。
    asio::dispatch(ex_, [self = weak_from_this()]() {
        auto io = self.lock();
        if (!io) {
            return;
        }
        io->broadcastSync();
    });
}

void SessionServerAgentIO::onAsyncWorksChanged() {
    // 调用方可能在任意线程 (后台任务管理器 / 插件): 统一回到本端点的执行器处理
    asio::dispatch(ex_, [self = weak_from_this()]() {
        auto io = self.lock();
        if (!io) {
            return;
        }
        io->scheduleAsyncWorksStatsPush(std::chrono::milliseconds{kAsyncWorksChangeDelayMs});
    });
}

void SessionServerAgentIO::scheduleAsyncWorksStatsPush(std::chrono::milliseconds delay) {
    if (stopped_.load(std::memory_order_acquire) || !hasAliveClient()) {
        return; // 没人看着: 不推也不轮询 (下一次握手自然会拿到快照)
    }
    if (asyncWorksStatsPending_) {
        return; // 已排定: 那次推送读到的就是此刻的最新快照, 不必重置计时
    }
    asyncWorksStatsPending_ = true;
    asyncWorksStatsTimer_->expires_after(delay);
    asyncWorksStatsTimer_->async_wait([self = shared_from_this()](ErrorCode ec) {
        if (ec) {
            return; // 端点停止 (定时器被取消)
        }
        self->asyncWorksStatsPending_ = false;
        self->sendContextStats();
        // 还有排队/运行中的任务: 继续按秒推送, 让界面上的已跑时长跟着走;
        // 全部终态后这次就是最后一次 (完成态留在任务表里供回看)
        if (self->hasActiveAsyncWorks()) {
            self->scheduleAsyncWorksStatsPush(std::chrono::milliseconds{kAsyncWorksTickMs});
        }
    });
}

bool SessionServerAgentIO::hasActiveAsyncWorks() const {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || config_.sessionId.empty()) {
        return false;
    }
    auto host = agent->agentContext->host.lock();
    if (!host) {
        return false;
    }
    // 只数排队与运行中的条目 (includeFinished=false): 完成态不再变化, 不必续推
    // - 还在延时中的排队项不算"活动": 它的已跑时长不会走, 一个 1 小时的延时
    //   不该让端点每秒推一次 (延时到期时任务管理器会主动通知一次)
    const auto works
        = host->asyncWorksJson({}, config_.sessionId, /*includeFinished=*/false, 50);
    for (const auto& item : works) {
        if (item.value("state", std::string{}) == "running") {
            return true;
        }
        if (item.value("delayRemainingMs", int64_t{0}) <= 0) {
            return true;
        }
    }
    return false;
}

WireModelInfo SessionServerAgentIO::buildModelInfo(std::string_view sessionId) {
    WireModelInfo info;
    auto          agent = agent_.lock();
    if (!agent) {
        return info;
    }
    info.currentModel = agent->getCurrentModelName(sessionId);
    if (!agent->agentContext || !agent->agentContext->agentConfig) {
        return info;
    }
    // 可用模型与各模型多模态能力均取自 agent 配置 (与会话无关的静态配置),
    // 供客户端填充模型选择弹窗与判断是否展示附件按钮
    for (const auto& [name, mc] : agent->agentContext->agentConfig->availableModels) {
        info.models.push_back(name);
        info.capabilities.push_back(ModelCapabilityInfo{
            .name       = name,
            .imageInput = mc.imageInput,
            .audioInput = mc.audioInput,
            .videoInput = mc.videoInput,
        });
    }
    return info;
}

void SessionServerAgentIO::broadcastModelInfo(bool changed) {
    // 模型信息是会话级状态: 发送给所有已接入的 client-io
    // (changed=true 时客户端采用 currentModel, 见 WireModelInfo::changed)
    auto info    = buildModelInfo(config_.sessionId);
    info.changed = changed;
    sendToPeer(WireMessage{std::move(info)});
}

void SessionServerAgentIO::handleAddModel(
    const WireAddModel&                          req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    WireAddModelResult result;
    result.name  = req.name;
    result.reqId = req.reqId;

    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->agentConfig) {
        result.error = "agent 尚未就绪, 无法添加模型";
        sendToClient(sender, std::move(result));
        return;
    }
    auto              cfg = agent->agentContext->agentConfig;
    const ModelConfig mc  = agentxx::agent::io::addModelToConfig(req);

    // 校验: 与客户端表单同一套规则 (客户端已先校验一次, 此处是权威校验)
    std::set<std::string, std::less<>> existing;
    for (const auto& entry : cfg->availableModels) {
        existing.insert(entry.first);
    }
    if (auto check = validateNewModelConfig(mc, existing); !check.has_value()) {
        result.error = check.error();
        sendToClient(sender, std::move(result));
        return;
    }

    // 先写入磁盘再注册: 写盘失败时不注册, 避免"本次可用、重启后消失"的半生效状态
    // (配置文件为几 KB 级同步写, 直接在本线程完成, 不卸载到线程池)
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    if (auto written = appendModelConfigToYamlFile(configPath, mc); !written.has_value()) {
        XX_LOGE("[model] add model '{}' failed: {}", mc.name, written.error());
        result.error = written.error();
        sendToClient(sender, std::move(result));
        return;
    }

    // 注册到运行时 (模型选择弹窗列表 + 切换模型都取自这里)
    cfg->availableModels[mc.name] = mc;
    if (agent->agentContext->modelRegistry) {
        agent->agentContext->modelRegistry->registerModel(mc.name, mc);
    }
    // 保存成功即使用: 发起请求的会话立即切换为新模型
    agent->selectModel(req.sessionId, mc.name);

    result.ok = true;
    sendToClient(sender, std::move(result));
    // 模型列表已变化: 广播模型信息刷新所有客户端的弹窗列表 (发起方先收到应答)
    broadcastModelInfo(true);
    XX_LOGI(
        "[model] added model '{}' (config: {}), session '{}' switched to it",
        mc.name,
        configPath,
        req.sessionId
    );
}

void SessionServerAgentIO::handleRemoveModel(
    const WireRemoveModel&                       req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    WireRemoveModelResult result;
    result.name  = req.name;
    result.reqId = req.reqId;

    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->agentConfig) {
        result.error = "agent 尚未就绪, 无法删除模型";
        sendToClient(sender, std::move(result));
        return;
    }

    auto cfg = agent->agentContext->agentConfig;
    if (!cfg->availableModels.contains(req.name)) {
        result.error = fmt::format("模型不存在: {}", req.name);
        sendToClient(sender, std::move(result));
        return;
    }

    // 不能删除当前正在使用的模型 (含会话级选择与配置默认模型两种情况)
    const std::string curModel = agent->getCurrentModelName(req.sessionId);
    if (curModel == req.name || cfg->currentModelName == req.name
        || (!cfg->model.name.empty() && cfg->model.name == req.name)) {
        result.error = fmt::format("无法删除当前正在使用的模型: {}", req.name);
        sendToClient(sender, std::move(result));
        return;
    }

    // 先写入磁盘再移除运行时: 与 handleAddModel 对称。写入磁盘失败时不移除, 避免
    // "本次列表里消失、重启后又回来"的半生效状态。
    // - 文件里没有该条目 (模型来自 overlay 层配置或运行时注入) 返回 false,
    //   不算失败: 此时只需移除运行时注册
    const std::string configPath = modelConfigYamlPath(cfg->dataDir);
    auto              removed    = removeModelConfigFromYamlFile(configPath, req.name);
    if (!removed.has_value()) {
        XX_LOGE("[model] remove model '{}' failed: {}", req.name, removed.error());
        result.error = removed.error();
        sendToClient(sender, std::move(result));
        return;
    }
    const bool removedFromYaml = removed.value();
    if (!removedFromYaml) {
        XX_LOGD(
            "[model] model '{}' not in yaml config ({}), removing runtime registration only",
            req.name,
            configPath
        );
    }

    cfg->availableModels.erase(req.name);
    if (agent->agentContext->modelRegistry) {
        agent->agentContext->modelRegistry->removeModel(req.name);
    }

    result.ok = true;
    sendToClient(sender, std::move(result));
    // 模型列表已变化: 广播模型信息刷新所有客户端的弹窗列表 (发起方先收到应答)
    broadcastModelInfo(true);
    XX_LOGI(
        "[model] removed model '{}' from session '{}' (yaml: {}, config: {})",
        req.name,
        req.sessionId,
        removedFromYaml ? "updated" : "unchanged",
        configPath
    );
}

asio::awaitable<std::string> SessionServerAgentIO::callHostToolAsync(
    std::shared_ptr<AgentIOTransportBase> client,
    std::string_view                      name,
    const utilxx_base::Json&              args,
    uint32_t                              timeoutSec
) {
    if (!client || !client->alive()) {
        throw std::runtime_error(fmt::format("host tool client is not connected for tool: {}", name)
        );
    }

    const int64_t callId          = nextHostToolCallId_++;
    auto          ch              = std::make_shared<HostToolRespChannel>(ex_, 1);
    pendingHostToolCalls_[callId] = PendingHostToolCall{ch, std::string(name)};

    WireHostToolCall call;
    call.callId     = callId;
    call.sessionId  = config_.sessionId;
    call.name       = std::string(name);
    call.argsJson   = args.is_string() ? args.get<std::string>() : args.dump();
    call.timeoutSec = timeoutSec;

    sendToClient(client, std::move(call));

    std::shared_ptr<asio::steady_timer> timer;
    if (timeoutSec > 0) {
        timer = std::make_shared<asio::steady_timer>(ex_, std::chrono::seconds(timeoutSec));
        timer->async_wait([ch, callId](const utilxx_base::AsioErrorCode& ec) {
            if (!ec) {
                WireHostToolResult timeoutRes;
                timeoutRes.callId       = callId;
                timeoutRes.ok           = false;
                timeoutRes.errorMessage = "host tool execution timed out";
                ch->try_send(utilxx_base::AsioErrorCode{}, std::move(timeoutRes));
            }
        });
    }

    struct ScopeGuard {
        std::map<int64_t, PendingHostToolCall>& map;
        int64_t                                 id;
        std::shared_ptr<asio::steady_timer>     t;

        ~ScopeGuard() {
            map.erase(id);
            if (t) {
                t->cancel();
            }
        }
    } guard{pendingHostToolCalls_, callId, timer};

    utilxx_base::AsioErrorCode ec;
    WireHostToolResult         res;
    std::tie(ec, res) = co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));

    if (ec) {
        throw std::runtime_error("host tool response channel closed");
    }

    if (!res.ok) {
        throw std::runtime_error(
            res.errorMessage.empty() ? "host tool returned error" : res.errorMessage
        );
    }

    co_return res.resultJson;
}

void SessionServerAgentIO::handleHostToolRegister(
    const WireHostToolRegister&                  req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    utilxx_base::Json registered = utilxx_base::Json::array();
    utilxx_base::Json failed     = utilxx_base::Json::array();
    const uint64_t    reqId      = req.reqId;
    auto              reply      = [this, reqId, &registered, &failed, sender]() {
        // 注册结果以前只落日志: 同名冲突/非法 schema 时嵌入方毫不知情, 模型也永远
        // 看不到这些工具。带 reqId 的请求拿一条确定应答 (成功/失败名单)
        if (reqId == 0) {
            return;
        }
        utilxx_base::Json data = utilxx_base::Json::object();
        data["registered"]     = std::move(registered);
        data["failed"]         = std::move(failed);
        sendAck(sender, reqId, true, {}, {}, std::move(data));
    };

    if (!sender) {
        return;
    }
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->toolRegistry) {
        XX_LOGW("[host_tool] agent toolRegistry not ready for host tool register");
        if (reqId != 0) {
            sendAck(
                sender,
                reqId,
                false,
                "invalid_state",
                "agent tool registry is not ready"
            );
        }
        return;
    }

    auto  toolRegistry    = agent->agentContext->toolRegistry;
    auto& registeredNames = clientHostTools_[sender];

    for (const auto& toolInfo : req.tools) {
        if (toolInfo.name.empty()) {
            continue;
        }

        toolRegistry->unregisterTool(toolInfo.name);

        auto weakSender = std::weak_ptr<AgentIOTransportBase>{sender};
        auto weakSelf   = std::weak_ptr<SessionServerAgentIO>{shared_from_this()};

        auto handler = [weakSelf, weakSender](
                           std::string_view         name,
                           const utilxx_base::Json& args,
                           uint32_t                 timeoutSec
                       ) -> asio::awaitable<std::string> {
            auto self   = weakSelf.lock();
            auto client = weakSender.lock();
            if (!self || !client) {
                throw std::runtime_error("host tool server or client no longer valid");
            }
            co_return co_await self->callHostToolAsync(client, name, args, timeoutSec);
        };

        auto hostTool
            = std::make_shared<tools::HostTool>(toolInfo, agent->agentContext, std::move(handler));

        if (toolRegistry->registerTool(toolInfo.name, hostTool)) {
            if (std::find(registeredNames.begin(), registeredNames.end(), toolInfo.name)
                == registeredNames.end()) {
                registeredNames.push_back(toolInfo.name);
            }
            registered.push_back(toolInfo.name);
            XX_LOGI("[host_tool] registered host tool '{}'", toolInfo.name);
        } else {
            XX_LOGW("[host_tool] failed to register host tool '{}' (conflict)", toolInfo.name);
            failed.push_back({
                {"name",  toolInfo.name      },
                {"error", "name_conflict"    }
            });
        }
    }
    reply();
}

void SessionServerAgentIO::handleHostToolUnregister(
    const WireHostToolUnregister&                req,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->toolRegistry) {
        sendAck(sender, req.reqId, false, "invalid_state", "agent tool registry is not ready");
        return;
    }
    auto                      toolRegistry    = agent->agentContext->toolRegistry;
    std::vector<std::string>* registeredNames = nullptr;
    if (sender) {
        auto it = clientHostTools_.find(sender);
        if (it != clientHostTools_.end()) {
            registeredNames = &it->second;
        }
    }

    utilxx_base::Json removed = utilxx_base::Json::array();
    for (const auto& name : req.names) {
        toolRegistry->unregisterTool(name);
        if (registeredNames) {
            registeredNames->erase(
                std::remove(registeredNames->begin(), registeredNames->end(), name),
                registeredNames->end()
            );
        }
        removed.push_back(name);
        XX_LOGI("[host_tool] unregistered host tool '{}'", name);
    }
    utilxx_base::Json data = utilxx_base::Json::object();
    data["removed"]        = std::move(removed);
    sendAck(sender, req.reqId, true, {}, {}, std::move(data));
}

void SessionServerAgentIO::handleHostToolResult(
    const WireHostToolResult&                    resp,
    const std::shared_ptr<AgentIOTransportBase>& sender
) {
    auto it = pendingHostToolCalls_.find(resp.callId);
    if (it != pendingHostToolCalls_.end()) {
        it->second.ch->try_send(utilxx_base::AsioErrorCode{}, resp);
        sendAck(sender, resp.reqId, true);
    } else {
        XX_LOGW("[host_tool] received result for unknown callId {}", resp.callId);
        sendAck(
            sender,
            resp.reqId,
            false,
            "call_not_found",
            fmt::format("host tool call #{} is unknown or already answered", resp.callId)
        );
    }
}

std::shared_ptr<Session> SessionServerAgentIO::session() {
    auto agent = agent_.lock();
    if (agent && agent->agentContext) {
        // 缓存命中 (绝大多数调用): 零开销直接返回
        if (agent->agentContext->sessions) {
            if (auto cached = agent->agentContext->sessions->get(config_.sessionId)) {
                return cached;
            }
        }
        // 未命中 (首次接入/切换会话): 此处会同步从 SQLite 加载会话历史,
        // 记录耗时便于发现 io 线程被阻塞的情况 (正常路径已由 run() 预热)
        auto begin = std::chrono::steady_clock::now();
        auto sess  = agent->agentContext->getSession(config_.sessionId);
        XX_LOGD(
            "[session_ctrl] session '{}' loaded synchronously in {} ms (cache miss)",
            config_.sessionId,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - begin
            )
                .count()
        );
        return sess;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// grace / pending
// ---------------------------------------------------------------------------

bool SessionServerAgentIO::agentConfigAllowsHeadlessTurn() const {
    auto agent = agent_.lock();
    if (!agent || !agent->agentContext || !agent->agentContext->agentConfig) {
        return false;
    }
    return agent->agentContext->agentConfig->eventAllowHeadlessTurn;
}

void SessionServerAgentIO::startGraceTimer() {
    // 未打开"全部客户端断开后停止运行"时不进入宽限期 (调用方已有判断, 这里防御)
    if (!config_.stopWhenAllClientsDisconnected) {
        return;
    }
    // 允许没有客户端时也跑完会话 (`event.allow_headless_turn`): 不起宽限定时器,
    // 也不取消正在跑的轮次 —— 输入来自用户还是事件都一样对待
    if (agentConfigAllowsHeadlessTurn()) {
        XX_LOGD(
            "[session_ctrl] no client left, turn keeps running "
            "(event.allow_headless_turn=true, thread={})",
            config_.sessionId
        );
        return;
    }
    if (config_.gracePeriod.count() <= 0) {
        onCancel("grace_period_disabled");
        failAllPending();
        return;
    }
    // 先取消上一个宽限定时器: 1:N 模式下多个客户端相继断开会对同一轮次重复触发
    // 本函数, 旧定时器若不取消仍会在自己的到期时刻执行, 使宽限期被"最早创建的
    // 定时器"提前结束 (实际宽限期短于配置), 并让旧协程多持有一份 self 引用
    cancelGraceTimer();
    auto timer = std::make_shared<asio::steady_timer>(ex_);
    timer->expires_after(config_.gracePeriod);
    graceTimer_ = timer;
    auto self   = shared_from_this();
    asio::co_spawn(
        ex_,
        [self, timer]() -> asio::awaitable<void> {
            ErrorCode ec;
            co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
            bool hasTransport = self->hasAliveClient();
            if (!hasTransport && self->turnActive_.load(std::memory_order_acquire)) {
                XX_LOGW(
                    "[session_ctrl] grace period expired, cancelling turn (thread={})",
                    self->config_.sessionId
                );
                self->onCancel("grace_period_expired");
                self->failAllPending();
            }
            co_return;
        },
        asio::detached
    );
}

void SessionServerAgentIO::cancelGraceTimer() {
    auto t = std::move(graceTimer_);
    graceTimer_.reset();
    if (t) {
        t->cancel();
    }
}

void SessionServerAgentIO::failAllPending() {
    for (auto& [id, p] : pending_) {
        // 通知客户端该中断已过期 (停止/断线宽限期满/会话取消), 使客户端
        // 将对应未操作的中断消息标记为过期并结束等待
        // - 没有存活客户端时跳过: 断开默认不结束会话, 重新接入的客户端会在 hello 时收到挂起的询问
        if (hasAliveClient()) {
            sendToPeer(WireInterruptExpired{id, config_.sessionId});
        }
        p.ch->close();
    }
    pending_.clear();
}

} // namespace agent
} // namespace agentxx
