/// 控制面: 进程内由 agent 端一并启动的一组对外入口
///
/// 包含:
/// - HTTP 路由: 命令面 `/cli`、事件流 `/cli/stream`、MCP `/mcp`、设备信息 `/active`、
///   身份 `/info`、使用说明 `/help`
/// - 局域网发现 (mDNS) 与链接处理器注册
/// - 命令表: HTTP / MCP / 深链接 / FFI / 插件五个出口共用一份实现
///
/// 线程: 控制面在 agent 的 io 线程上运行 (HTTP 处理器、命令执行、事件分发都在那里),
/// 因此可以直接读写会话状态, 不加锁。代价是处理器里不能有阻塞调用: 文件、DNS、外部
/// HTTP 一律用异步接口或投递到别的线程。
///
/// 连接: 控制面在 host 端点 ([HostEndpoint]) 上开一条角色为 `Control` 的连接, 命令
/// 落到哪个会话就把那个会话加入这条连接的关注集合 (session_focus), 之后所有请求都
/// 走这条连接。会话运行时由 host 端点按需创建, 控制面不再自己建控制器。
#pragma once

#include "utilxx_base/asio_error.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/command.h"
#include "agentxx/control/command_registry.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/control_auth.h"
#include "agentxx/control/control_client_io.h"
#include "agentxx/control/identity.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx/http_server.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {
class AgentHost;
class AgentContext;
} // namespace agent

namespace control {

class RuntimeRegistry;
class PeerStore;
class Discovery;
class McpBridge;

/// 控制面
class ControlPlane : public std::enable_shared_from_this<ControlPlane> {
public:

    struct Config {
        /// 监听地址 (配置 `server.host` / `--host`)
        std::string host = "0.0.0.0";
        /// 监听端口 (0 = 系统分配)
        uint16_t port = 0;
        /// 运行形态 (`tui` / `stdio` / `server`); 只用于对外显示与日志
        std::string mode = "tui";
        /// 长期密码 (配置 `server.agentServer.password` / `--password`)
        /// - 空 = 启动时随机生成一枚, 只在日志里出现一次
        std::string password;
        /// 是否开 HTTP 监听 (FFI 运行时传 false: 只要命令表与端点)
        bool enableHttp = true;
        /// 是否开始局域网广播与浏览 (绑定回环地址时自动关闭)
        bool enableDiscovery = true;
        /// 是否注册 `agentxx://` 链接处理器 (启动时幂等写入)
        bool enableScheme = true;
        /// 数据目录 (远程令牌与手工设备文件都放这里; 空 = 只在内存里)
        std::string dataDir;
    };

    /// 创建 (不启动)
    static std::shared_ptr<ControlPlane>
        create(std::shared_ptr<agent::AgentHost> host, Config config);

    ~ControlPlane();

    ControlPlane(const ControlPlane&)            = delete;
    ControlPlane& operator=(const ControlPlane&) = delete;

    /// 把路由挂到一个已有的 HTTP 服务上 (server 形态与 `/agent` 共用一个端口)
    /// - 须在服务开始接受请求之前调用 (同一 io 线程上同步完成)
    /// - 调用之后 [start] 不再自己建服务, 只同步端口与启动其他入口
    void attachHttpServer(utilxx::HttpServer& server, std::string address, uint16_t port);

    /// 启动: 监听 HTTP → 写注册文件的端口 → 注册链接处理器 → 开始发现
    /// - 须在 agent io 线程调用 (或 callers 自己 post 过去)
    void start();

    /// 停止 (须在 agent io 线程调用; 会话端点与订阅表都只在那条线程上改)
    void stop();

    bool started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    /// 实际监听端口 (未启动时为 0)
    uint16_t port() const;

    const Config& config() const noexcept {
        return config_;
    }

    /// 本进程身份快照
    RuntimeIdentity identity() const;

    std::string runtimeId() const;

    /// 默认会话 (下一条不带 session 的命令去哪)
    std::string defaultSessionId() const;
    void        setDefaultSessionId(std::string id);

    CommandRegistry&       commands();
    const CommandRegistry& commands() const;

    /// 鉴权组件 (HTTP 处理器与插件接口共用)
    ControlAuth& auth() {
        return auth_;
    }

    /// 执行一条命令 (六个出口的共用入口)
    /// - 参数检查、安全级别、令牌范围、嵌套深度都在这里统一判断
    asio::awaitable<CommandOutcome> runCommand(std::string name, CommandCall call);

    /// 命令调用信封 (同一份耗时统计与 `{ok,cmd,runtimeId,elapsedMs,data|error}` 形状)
    /// - HTTP `/cli`、FFI `cli.exec`、插件 `call_command` 都用它
    asio::awaitable<utilxx_base::Json> runCommandEnvelope(
        std::string name,
        CommandCall call,
        uint64_t*   outHttpStatus = nullptr
    );

    /// 事件流订阅 (SSE 用)
    /// - 订阅后控制面端点的增量/轮次结果/中断都会经队列转给订阅方
    /// - `sessionId` 非空时只看该会话; `types` 非空时只转发这些事件名
    /// - `return` 订阅 id (0 = 订阅失败)
    size_t subscribeStream(
        std::string               sessionId,
        std::set<std::string>     types,
        std::shared_ptr<asio::experimental::concurrent_channel<
            void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>> queue
    );

    void unsubscribeStream(size_t id);

    /// 是否有事件流订阅者 (没有时中断询问按超时拒绝)
    bool hasStreamSubscriber() const;

    /// 把一条事件推给订阅者 (own = 会话 id 过滤; 空 = 广播给全部)
    void publishStreamEvent(std::string_view event, std::string data, std::string_view session);

    /// 控制面连接端点 (未启动时为空)
    const std::shared_ptr<ControlClientAgentIO>& control() const {
        return control_;
    }

    /// 可寻址的根清单 (来自 hello_ack 与 agent_list 推送)
    const std::vector<agent::WireAgentInfo>& agents() const;

    /// 事件中心 (为空表示这个 agent 没有事件中心)
    std::shared_ptr<agent::AgentContext> agentContext() const;

    // ---------- app.* ----------
    asio::awaitable<CommandOutcome> cmdAppPing(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppInfo(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppCommands(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppStop(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppLog(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAppPlugins(CommandCall& call);

    // ---------- session.* / input.* / interrupt.* / permission.* / ui.* ----------
    asio::awaitable<CommandOutcome> cmdSessionList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionCurrent(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionNew(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionSelect(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionRename(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionCompact(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionContext(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdSessionStats(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputSend(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputCancel(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueClear(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueRemove(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInputQueueRunNext(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdPermissionGetState(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdPermissionSetFullAuth(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInterruptList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdInterruptRespond(CommandCall& call);

    // ---------- agent.* ----------
    asio::awaitable<CommandOutcome> cmdAgentList(CommandCall& call);

    // ---------- model.* ----------
    asio::awaitable<CommandOutcome> cmdModelList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelSelect(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelAdd(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdModelRemove(CommandCall& call);

    // ---------- tool.* / async.* / event.* ----------
    asio::awaitable<CommandOutcome> cmdToolList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdToolCall(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAsyncList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdAsyncCancel(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdEventRead(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdEventPublish(CommandCall& call);

    // ---------- lan.* ----------
    asio::awaitable<CommandOutcome> cmdLanDevices(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanStatus(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanSend(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanInfo(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanHelp(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenList(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenIssue(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanTokenRevoke(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanPeersAdd(CommandCall& call);
    asio::awaitable<CommandOutcome> cmdLanPeersRemove(CommandCall& call);

    // ---------- 插件接口 (agentxx.agent.control) ----------
    /// 注册一条插件命令 (由 plugin_control_bridge 调用)
    /// - `return` 为空表示成功, 否则是失败原因
    std::string registerPluginCommand(CommandSpec spec);

    /// 注销插件命令 (按全名)
    bool unregisterPluginCommand(std::string_view name);

    /// 局域网发现 (可能为空)
    std::shared_ptr<Discovery> discovery() const {
        return discovery_;
    }

    /// 手工设备与"别人签给我们的令牌"文件
    std::shared_ptr<PeerStore> peerStore() const {
        return peerStore_;
    }

private:

    ControlPlane(std::shared_ptr<agent::AgentHost> host, Config config);

    asio::any_io_executor executor() const;

    /// 注册内置命令 (create 建好 shared_ptr 之后调用一次)
    void registerBuiltinCommands();

    /// 把路由挂到给定 HTTP 服务上 (自己建服务与挂到已有服务都走这里)
    void installRoutes(utilxx::HttpServer& server);

    /// 建控制面连接: 进程内 channel 对接到 host 端点, 发 hello 并等 hello_ack
    void startControlConnection();

    /// 等控制面连接握手完成 (已经握手时立即返回 true)
    asio::awaitable<bool> ensureControlReady();

    /// 控制面端点收到的事件转给事件流订阅者
    void forwardControlEvent(const agent::WireMessage& msg);

    /// 会话上下文 (command 处理用; 失败时直接给 `session_not_found`)
    struct SessionTarget {
        std::string agentId;
        std::string sessionId;
    };
    asio::awaitable<std::optional<SessionTarget>>
        resolveSession(const CommandCall& call, bool createIfEmpty = false);

    /// 生效的根 id: 命令里指定的, 否则控制面的默认根 (内置根)
    std::string effectiveAgentId(const CommandCall& call) const;

    /// 生效的会话 id: 命令里指定的, 否则控制面的默认会话
    std::string effectiveSessionId(const CommandCall& call) const;

    /// 命令的安全级别与来源是否匹配 (令牌范围单独判断)
    bool allowsBySource(const CommandSpec& spec, const CommandCall& call) const;

    /// 需要本机确认时的询问 (没有界面直接拒绝)
    asio::awaitable<bool> askLocalUser(std::string_view what);

    /// 记录一条审计日志 (非本机来源与深链接)
    void auditCommand(
        const CommandSpec&      spec,
        const CommandCall&      call,
        const CommandOutcome&   outcome,
        int64_t                 elapsedMs
    );

    /// HTTP 兜底处理: 按路径与方法分发 (`/active`、`/help`、`/cli`、`/cli/ping`、
    /// `/cli/list`、`/auth/token`)
    ///
    /// 用兜底而不是逐个注册路由的原因: 处理函数需要拿到对端地址 (本机免密与审计),
    /// 而普通路由处理函数的签名里没有它。
    asio::awaitable<void> handleFallback(
        utilxx::HttpServer::Request&  req,
        utilxx::HttpServer::Response& resp,
        std::string_view              path,
        std::string_view              peer
    );

    /// 事件流 (`/cli/stream`, SSE)
    asio::awaitable<void> handleStream(
        utilxx::HttpServer::Request&                   req,
        std::shared_ptr<utilxx::HttpServer::SseWriter> writer
    );

    /// 解析一次请求的凭据与来源
    struct PeerAuth {
        bool        local = false;
        std::string peer;
        std::string credential;
    };
    PeerAuth parsePeerAuth(
        const utilxx::HttpServer::Request& req,
        std::string_view                   peer
    ) const;

    /// 统一写 JSON 响应
    static void writeJsonResponse(
        utilxx::HttpServer::Response& resp,
        int                          status,
        const utilxx_base::Json&     body,
        std::string_view             extraHeaderName  = {},
        std::string_view             extraHeaderValue = {}
    );

    std::shared_ptr<agent::AgentHost> host_;
    Config                            config_;

    std::unique_ptr<utilxx::HttpServer> http_;
    /// 外部提供的 HTTP 服务 (server 形态与 `/agent` 共用一个端口)
    utilxx::HttpServer*                externalHttp_ = nullptr;
    CommandRegistry                   commands_;
    ControlAuth                       auth_;
    std::shared_ptr<RemoteTokenStore> tokenStore_;
    std::shared_ptr<PeerStore>        peerStore_;
    std::shared_ptr<Discovery>        discovery_;
    std::shared_ptr<McpBridge>        mcp_;

    /// 控制面连接 (一条连接服务全部根与全部会话)
    std::shared_ptr<ControlClientAgentIO>        control_;
    std::shared_ptr<agent::AgentIOTransportBase> clientTransport_;
    std::shared_ptr<agent::AgentIOTransportBase> serverTransport_;

    /// 事件流订阅
    /// - 订阅表会被 HTTP 工作线程 (订阅/退订) 与 agent io 线程 (发布) 同时访问,
    ///   因此读写都要经 [streamsMutex_]
    struct StreamSubscriber {
        std::string session;
        std::set<std::string> types;
        std::shared_ptr<asio::experimental::concurrent_channel<
            void(utilxx_base::AsioErrorCode, std::pair<std::string, std::string>)>>
            queue;
    };
    std::map<size_t, StreamSubscriber> streams_;
    mutable std::mutex                 streamsMutex_;
    size_t                             nextStreamId_ = 1;

    std::string       defaultSessionId_;
    /// 默认根 id (hello_ack 里的 primary; 未握手时为 `root`)
    std::string       defaultAgentId_ = "root";
    /// 没有注册文件时的 runtime ID (FFI 形态): 应答里也要能标识自己
    std::string       fallbackRuntimeId_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
};

} // namespace control
} // namespace agentxx
