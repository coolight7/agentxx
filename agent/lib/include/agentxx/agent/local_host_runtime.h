#pragma once

#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace agentxx {
namespace agent {

class BaseAgent;
class AgentHost;

/// 一次本地运行的启动壳: 把"host + 端点 <-> 客户端端点"接起来并跑完整个生命周期
///
/// ```
/// 1. 建 host (或复用传入的) → 加载插件 → agent->init() → attachRoot
/// 2. clientIO 经一条进程内 channel 接到 host 端点 (一条连接属于进程)
/// 3. 客户端发 hello + session_focus{root, sessionId} (启动后自动关注的会话)
/// 4. 就绪通知 → 控制面启动 (host 级) → 等关闭请求
/// 5. 关闭: 通知客户端端点 → 关传输 → 停会话运行时 → 收尾插件
/// ```
///
/// 客户端端点可以不给 (create 的 `clientIO` 为空): 此时只建连接的一端, 不建传输对、
/// 不起客户端接收循环; 输入经 [sendInput] 等命令直接投递到 host 端点。
///
/// 线程: [start] / [stop] 与各控制命令可在任意线程调用, 内部一律投递到对应
/// io 线程, 不等待收尾; 要确认"确实关完了"就轮询 [running] 或订阅自己的
/// 关闭通知 (见 [Config::onStopped])。
class LocalHostRuntime : public std::enable_shared_from_this<LocalHostRuntime> {
public:

    struct Config {
        /// 启动后自动关注的会话 id (会话地址的另一半是根 id, 见 [agentId])
        std::string sessionId;

        /// 会话地址的根 id (默认内置根 `root`)
        /// - 插件通道挂的根用挂载时分配的 id, 不是 `root`
        std::string agentId = "root";

        /// 客户端 transport 的执行器 (两端接起来的 client 一侧)
        asio::any_io_executor clientExecutor;

        /// 中断/权限等待客户端应答的超时; <=0 表示不限制
        std::chrono::milliseconds interruptTimeout{0};

        /// 全部客户端断开后是否停止运行 (默认关闭, 传给 host 端点配置)
        bool stopWhenAllClientsDisconnected = false;

        /// delta 重放缓冲容量 (按条数; 0 = 不保留重放)
        size_t deltaBufferCap = 0;

        /// 首次关注会话时同步的历史消息窗口大小 (0 = 完整同步)
        size_t initialSyncTailCount = 0;

        /// `collect` 投递模式的静默合并窗口
        std::chrono::milliseconds collectWindow{std::chrono::milliseconds{400}};

        /// 是否在就绪后自动拉取启动信息 (插件/MCP/Skill/Memory 清单)
        bool autoRequestComponents = true;

        /// 是否由本类把 agent 的 init 进度转给客户端端点
        bool forwardInitProgress = true;

        /// agent 节点容器 (进程级容器: 共享 ioCtx / 线程池 / 事件总线)
        /// - 空 = 由本类新建一个 (本地直连 / FFI)
        /// - 非空 = 复用它 (插件通道: 复用建根时所在的那一个)
        std::shared_ptr<AgentHost> host;

        /// 是否主运行壳
        /// - true (默认): 设置 host 端点配置、设置控制面默认会话并启动控制面,
        ///   关闭时也停控制面
        /// - false: 插件通道这类附在已有主程序上的运行壳, 不改主程序已有的端点配置与
        ///   默认会话, 也不启停控制面
        bool primaryRuntime = true;

        /// agent 是否已经初始化
        bool skipInit = false;

        /// 是否由本类在容器上加载插件 (create/start 各一次)
        bool loadPluginsInHost = true;

        /// 客户端关注会话时携带的界面语言
        std::string language = "en";

        /// 断线重放参数 (0 = 从头同步) 与展示历史尾窗声明
        uint64_t lastSeq     = 0;
        int32_t  historyTail = -1;

        /// 客户端接收循环就绪后回调 (client io 线程)
        std::function<void()> onTransportStarted;

        /// 初始化失败回调 (agent io 线程)
        std::function<void(std::string_view)> onInitError;

        /// 服务端就绪回调 (agent io 线程, 在通知客户端端点之前)
        std::function<void()> onServerReady;

        /// 驱动循环退出后回调 (agent io 线程, 最后一个通知点)
        std::function<void()> onStopped;
    };

    /// 创建运行壳 (建传输对、设 transport); 不启动任何协程
    static std::shared_ptr<LocalHostRuntime> create(
        std::shared_ptr<BaseAgent>   agent,
        std::shared_ptr<ClientAgentIOBase> clientIO,
        Config                       cfg
    );

    ~LocalHostRuntime();

    LocalHostRuntime(const LocalHostRuntime&)            = delete;
    LocalHostRuntime& operator=(const LocalHostRuntime&) = delete;

    /// 启动 (幂等): 启动接收循环、连接端点与 init/驱动主协程
    void start();

    /// 发起关闭 (不等待)
    void stop();

    /// 是否仍在运行 (关闭完成前为 true)
    bool running() const;

    bool stopping() const noexcept {
        return stopping_.load(std::memory_order_acquire);
    }

    bool started() const noexcept {
        return started_.load(std::memory_order_acquire);
    }

    bool failed() const noexcept {
        return failed_.load(std::memory_order_acquire);
    }

    // ----- 控制命令 (任意线程; 内部投递到 client io 线程后发 wire 消息) -----

    /// 投递一条用户输入 (没填的地址与 requestId 自动补齐)
    void sendInput(WireUserInput input);

    /// 请求取消当前轮次
    void cancel();

    /// 请求切换会话模型
    void selectModel(std::string modelName);

    /// 请求当前会话的 LLM 上下文
    void requestContextMessages();

    /// 会话地址的另一半 (内置根)
    const std::string& agentId() const noexcept {
        return agentId_;
    }

    std::shared_ptr<ClientAgentIOBase> clientIO() const {
        return clientIO_;
    }

    std::shared_ptr<BaseAgent> agent() const {
        return agent_;
    }

    /// agent 节点容器 (start 之后才有; skipInit 时返回传入的那一个)
    std::shared_ptr<AgentHost> host() const {
        return host_;
    }

    /// host 端点 (start 之后才有)
    std::shared_ptr<HostEndpoint> endpoint() const;

    const std::string& sessionId() const noexcept {
        return cfg_.sessionId;
    }

    /// 最近一次分配的输入请求序号 (诊断用)
    uint64_t lastInputRequestId() const noexcept {
        return inputRequestId_.load(std::memory_order_relaxed);
    }

private:

    LocalHostRuntime(std::shared_ptr<BaseAgent> agent, std::shared_ptr<ClientAgentIOBase> clientIO, Config cfg);

    using StopChannel
        = asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, int)>;

    /// agent io 线程: 创建容器 → init → 登记根 → 就绪通知 → 等关闭
    asio::awaitable<void> runMain();

    /// 收尾 (置状态 + 回调)
    void finishMain();

    Config cfg_;

    std::shared_ptr<BaseAgent>            agent_;
    std::shared_ptr<ClientAgentIOBase>          clientIO_;
    /// 进程内连接的服务端一侧 (建好连接时就在这里, 端点就绪后交给它服务)
    std::shared_ptr<AgentIOTransportBase> serverTransport_;
    std::shared_ptr<asio::experimental::concurrent_channel<void(utilxx_base::AsioErrorCode, int)>>
        stopChannel_;
    std::shared_ptr<HostEndpoint>         endpoint_;
    std::shared_ptr<AgentHost>            host_;

    std::string agentId_ = "root";

    /// 容器是本次运行自建的 (调用方没传 `cfg.host`) —— 收尾时由本对象等插件停完
    bool ownsHost_ = false;

    std::atomic<uint64_t> inputRequestId_{0};

    std::atomic<bool> started_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> finished_{false};
};

} // namespace agent
} // namespace agentxx
