/// 控制面: 进程内由 agent 端一并启动的一组对外入口
///
/// 由这些部分组成 (各自在独立文件里):
/// - 命令实现 (`ControlCommands`): 五个出口共用一份业务实现, 直接调用 host 端点与
///   会话运行时的服务方法
/// - 命令表与执行 (`CommandRouter`, command_router.*): 参数检查、安全级别、令牌范围、审计
/// - HTTP 出口 (`ControlHttp`, control_http.*): 服务器、路由 (control_routes.*, 含 `/agent`
///   的 WebSocket 路由, 见 agent_ws.*)、事件流 (control_stream.*)
/// - 鉴权与令牌 (control_auth.*)、发现 (discovery.*)、设备存储 (peer_store.*)、
///   深链接 (deeplink.*)、链接注册 (uri_scheme.*)、MCP 桥 (mcp_bridge.*)
///
/// 本类只留配置、生命周期与这些成员对象; 上表的组件经这里的转发方法使用。
///
/// 线程: 控制面在 agent 的 io 线程上运行 (HTTP 处理器、命令执行、事件分发都在那里),
/// 因此可以直接读写会话状态, 不加锁。代价是处理器里不能有阻塞调用: 文件、DNS、外部
/// HTTP 一律用异步接口或投递到别的线程。
///
/// 命令不经过连接: 会话运行时由 host 端点按需创建, 命令直接读写端点与运行时; 远程
/// 客户端仍走 Wire 协议 (`/agent`, 与控制面共用同一个 HTTP 服务与端口)。会话事件
/// 经 host 端点上的观察回调转给事件流订阅者。
#pragma once

#include "agentxx/control/command.h"
#include "agentxx/control/command_router.h"
#include "agentxx/control/constants.h"
#include "agentxx/control/control_auth.h"
#include "agentxx/control/control_http.h"
#include "agentxx/control/identity.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <cstdint>
#include <memory>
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
class ControlCommands;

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
        /// - 控制命令与 `/agent` 的远程连接共用这一枚
        std::string password;
        /// `/agent` 是否允许非本机连接 (配置 `server.agentServer.public`)
        /// - `false` (默认): 非本机连接直接拒绝, 与密码对不对无关
        /// - 控制面命令 (`/cli` / `/mcp` / `/active`) 不受它影响
        bool agentServerPublic = false;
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

    /// 启动: 监听 HTTP (含控制面路由与 `/agent` WS 路由) → 写注册文件的端口 →
    /// 注册链接处理器 → 开始发现 → 订会话事件
    /// - 须在 agent io 线程调用 (或 callers 自己 post 过去)
    void start();

    /// 停止 (须在 agent io 线程调用; 订阅表与连接都只在那条线程上改)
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

    /// 执行一条命令 (五个出口的共用入口)
    /// - 参数检查、安全级别、令牌范围、嵌套深度都在这里统一判断
    asio::awaitable<CommandOutcome> runCommand(std::string name, CommandCall call);

    /// 命令调用信封 (同一份耗时统计与 `{ok,cmd,runtimeId,elapsedMs,data|error}` 形状)
    /// - HTTP `/cli`、FFI `cli.exec`、插件 `call_command` 都用它
    asio::awaitable<utilxx_base::Json> runCommandEnvelope(
        std::string name,
        CommandCall call,
        uint64_t*   outHttpStatus = nullptr
    );

    /// 事件流订阅表与 SSE 出口 (`/cli/stream`)
    ControlEventStream& eventStream() {
        return http_.eventStream();
    }

    const ControlEventStream& eventStream() const {
        return http_.eventStream();
    }

    /// 事件中心 (为空表示这个 agent 没有事件中心)
    std::shared_ptr<agent::AgentContext> agentContext() const;

    /// 所在的容器 (创建时传入; 可能为空)
    std::shared_ptr<agent::AgentHost> host() const {
        return host_;
    }

    /// agent 侧的 io 线程执行器
    asio::any_io_executor executor() const;

    /// 局域网发现 (可能为空)
    std::shared_ptr<Discovery> discovery() const {
        return discovery_;
    }

    /// 手工设备与"别人签给我们的令牌"文件
    std::shared_ptr<PeerStore> peerStore() const {
        return peerStore_;
    }

    /// 远程令牌表
    std::shared_ptr<RemoteTokenStore> tokenStore() const {
        return tokenStore_;
    }

    /// MCP 桥 (工具即命令)
    std::shared_ptr<McpBridge> mcpBridge() const {
        return mcp_;
    }

    // ---------- 插件接口 (agentxx.agent.control) ----------
    /// 注册一条插件命令 (由 plugin_control_bridge 调用)
    /// - `return` 为空表示成功, 否则是失败原因
    std::string registerPluginCommand(CommandSpec spec);

    /// 注销插件命令 (按全名)
    bool unregisterPluginCommand(std::string_view name);

private:

    ControlPlane(std::shared_ptr<agent::AgentHost> host, Config config);

    /// 注册内置命令 (create 建好 shared_ptr 之后调用一次)
    void registerBuiltinCommands();

    /// 把自己登记到 host / 上下文 / 插件命令端口 (create 之后调用一次)
    void attach();
    /// 撤销 attach 的登记 (stop 与析构都调, 可重复)
    void detach();

    /// 所在的容器: 容器与上下文持有控制面, 控制面持有容器; stop 时互相断开
    std::shared_ptr<agent::AgentHost> host_;
    Config                            config_;

    /// 内置命令的实现 (生命周期跟本对象一致)
    std::unique_ptr<ControlCommands>   commandHandlers_;
    /// HTTP 出口与事件流
    ControlHttp                        http_;
    /// 命令表与执行
    CommandRouter                      router_;
    ControlAuth                        auth_;
    std::shared_ptr<RemoteTokenStore>  tokenStore_;
    std::shared_ptr<PeerStore>         peerStore_;
    std::shared_ptr<Discovery>         discovery_;
    std::shared_ptr<McpBridge>         mcp_;
    /// host 端点上的会话事件观察者编号 (0 = 没订)
    size_t                             sessionObserverId_ = 0;

    std::string       defaultSessionId_;
    /// 没有注册文件时的 runtime ID (FFI 形态): 应答里也要能标识自己
    std::string       fallbackRuntimeId_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
};

} // namespace control
} // namespace agentxx
