#include "agentxx-client/mode_runners.h"

#include "agentxx-client/io/stdio/agent_stdio.h"
#include "agentxx-client/io/stdio/cli_plugin_adapter.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/tui_plugin_adapter.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/io/agent_server.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/agent/local_host_runtime.h"
#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/ws_client.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <thread>

// 获取当前进程 PID: 标准库与 asio 均无公开接口 (asio 内部实现也直接调用
// ::getpid()/::GetCurrentProcessId(), 如 connect_pipe.ipp), 无更通用的替代;
// 此为跨平台标准做法, 与 boost.process 内部实现一致。
#if XX_IS_WIN_D
#include <windows.h> // GetCurrentProcessId
#else
#include <unistd.h> // getpid
#endif

namespace agentxx {
namespace client {

// ---------------------------------------------------------------------------
// 会话 sessionId 生成
// ---------------------------------------------------------------------------

/// 随机数的备用方案: random_device 在极端环境 (部分旧 Android/嵌入式) 可能抛异常,
/// 退回以时钟为种子, 保证生成函数绝不失败
static uint32_t randomSeed() {
    return agentxx::util::catchError<uint32_t>(
        []() -> uint32_t {
            std::random_device rd;
            return rd();
        },
        [](std::string) -> uint32_t {
            return static_cast<uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()
            );
        }
    );
}

/// 生成尽量唯一的会话 sessionId:
/// - 高精度时间戳: 区分不同时刻启动的会话 (纳秒级)
/// - 进程 PID:     区分同一主机上的不同进程 (多次启动 agentxx)
/// - 随机数:       增加不可预测性, 避免并发启动碰撞
/// - 自增序号:     同进程内极端同纳秒多次调用亦唯一
std::string generateUniqueSessionId() {
    const auto ts = std::chrono::high_resolution_clock::now().time_since_epoch().count();
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    static std::atomic<uint32_t> seq{0};
    const uint32_t               cnt = seq.fetch_add(1, std::memory_order_relaxed);
    return fmt::format("sess-{:x}-{}-{:08x}-{:04x}", ts, pid, randomSeed(), cnt);
}

// ---------------------------------------------------------------------------
// client 插件系统加载辅助 (TUI/CLI/本地/远程共用)
// ---------------------------------------------------------------------------

/// 创建 ClientPluginManager 并加载到端点 (同步; 加载由调用方 co_await
/// loadConfiguredClientPlugins):
/// - 端点经 setEventSink 注入 (AgentIOBase 关键路径事件 → 插件订阅分发)
/// - TUI 额外经 setPluginManager 注入 (组件渲染/命令管线读取)
/// - 注册 lib 内置工具 (agentxx_share_store/agentxx_subagent 等, 无对应插件)
///   的特化渲染器: 与插件渲染器同路径 (client io 线程执行 + 语义缓存),
///   须在任何工具消息渲染前完成
template<typename IoT, typename AdapterT>
static std::shared_ptr<agentxx::plugin::ClientPluginManager> setupClientPlugins(
    asio::any_io_executor      ex,
    std::shared_ptr<IoT>       io,
    const std::string&         sessionId,
    const ClientPluginConfigs& plugins,
    size_t                     workerThreads,
    const std::string&         dataDir = {}
) {
    auto mgr = std::make_shared<agentxx::plugin::ClientPluginManager>(ex, workerThreads);
    mgr->setUiAdapter(std::make_shared<AdapterT>(io));
    mgr->setSessionId(sessionId);
    // 插件数据目录 `{data_dir}/plugins/data/{插件 id}/` (见 plugin_paths.h);
    // 空 dataDir = 本进程没有持久化目录, 插件拿到的 dataDir 为空 (不写入磁盘)
    mgr->setDataDir(dataDir);
    agentxx::plugin::registerBuiltinToolRows(*mgr);
    // TUI 端点: 组件上下文 (ctx_.pluginManager) 在 start() 的 UI 线程构建时
    // 读取, 故 setPluginManager 必须在 start() 之前调用 (见各模式加载顺序)
    if constexpr (std::is_same_v<IoT, TUIClientAgentIO>) {
        io->setPluginManager(mgr);
    }
    io->setEventSink(mgr);
    if (!plugins.empty()) {
        XX_LOGI("[client_plugin] {} configured plugin(s) for client side", plugins.size());
    }
    return mgr;
}

/// 插件命令拦截 (CLI 输入循环 / 任意 io 线程调用):
/// 输入以 "/" 开头且匹配插件注册命令时执行命令回调并返回 true (已处理);
/// 未命中命令返回 false (按普通消息发送)
static bool
    tryInvokePluginCommand(agentxx::plugin::ClientPluginManager* mgr, const std::string& input) {
    if (!mgr || input.empty() || input[0] != '/') {
        return false;
    }
    const auto spacePos = input.find(' ');
    const auto cmdName
        = input.substr(1, spacePos == std::string::npos ? std::string::npos : spacePos - 1);
    if (cmdName.empty() || !mgr->hasCommand(cmdName)) {
        return false;
    }
    // 参数: 剩余部分整体放入 {"text": "..."} (语义由插件定义)
    utilxx_base::Json args = utilxx_base::Json::object();
    args["text"] = spacePos == std::string::npos ? std::string{} : input.substr(spacePos + 1);
    mgr->invokeCommand(cmdName, args.dump()); // io 线程同步调用 (快速返回约定)
    return true;
}

/// 启动时解析 TUI 主题: 从全局设置恢复上次保存的主题 (tui.theme),
/// 未设置/库不可用时默认 Dark。须在 main 中 attachDb() 之后调用。
static TUITheme resolveTuiTheme() {
    return TUISettings::instance().themeKind() == TUISettings::kThemeLight ? TUITheme::lightTheme()
                                                                           : TUITheme::darkTheme();
}

/// agent 侧插件关闭必须先于 agent io_context 停止: 派发到 agent IO executor
/// 等待 stop → lease 归零 → destroy/dlclose 全部完成。失败只记录日志 ——
/// 未完成的实例会保持 CloseFailed 并保留上下文/动态库，越权 dlclose 更危险。
static asio::awaitable<void> shutdownAgentPlugins(std::shared_ptr<agent::CodeAgent> agent) {
    if (!agent || !agent->ioCtx) {
        co_return;
    }
    try {
        if (!co_await asio::co_spawn(
                agent->ioCtx->get_executor(),
                agent->shutdownAsync(),
                asio::use_awaitable
            )) {
            XX_LOGW("[local] agent plugin shutdown incomplete; instances marked CloseFailed");
        }
    } catch (const std::exception& e) {
        XX_LOGW("[local] agent plugin shutdown threw: {}", e.what());
    }
}

// ---------------------------------------------------------------------------
// Local unified DIRECT (ChannelAgentIOTransport 直连 TUI ↔ HostEndpoint / SessionRuntime)
// ---------------------------------------------------------------------------

/// TUI 历史分页尾窗大小: 首次接入/切换会话时服务端仅同步末尾 N 条消息
/// (与向上滚动分页的页大小是同一个值: TUIClientAgentIO::kHistoryPageSize)
static constexpr uint32_t kTuiInitialSyncTailCount = TUIClientAgentIO::historyPageSize();

/// 把客户端端点与 agent 接起来并启动会话 (两端经 Channel 直连, 无中间包装层)
/// - 创建顺序 (建传输对 / 建服务端点 / init / 挂根 / 就绪 / 驱动循环 / hello) 全部
///   在 [agent::LocalHostRuntime] 里, 这里只给出本模式的差异参数
static std::shared_ptr<agent::LocalHostRuntime> setupLocalUnifiedDirect(
    asio::any_io_executor               clientEx,
    std::shared_ptr<agent::CodeAgent>   agent,
    std::shared_ptr<agent::AgentHost>   host,
    std::shared_ptr<agent::AgentIOBase> clientIO,
    const std::string&                  sessionId
) {
    const bool isTui = dynamic_cast<TUIClientAgentIO*>(clientIO.get()) != nullptr;

    agent::LocalHostRuntime::Config cfg;
    cfg.host              = std::move(host);
    cfg.sessionId         = sessionId;
    cfg.clientExecutor    = clientEx;
    cfg.loadPluginsInHost = true; // 主程序代劳加载插件 (进程一份), 各 agent 只在 init 里挂载
    cfg.deltaBufferCap    = 4096; // 终端界面支持断线重连重放
    // 历史分页尾窗: 仅对 TUI 客户端启用 —— 恢复长会话时服务端只回推末尾 100 条,
    // 用户向上滚动到窗口顶部时经 WireGetViewMessages 分页拉取更早历史;
    // stdio 客户端无滚动交互, 保持完整同步 (initialSyncTailCount=0)
    if (isTui) {
        cfg.initialSyncTailCount = kTuiInitialSyncTailCount;
        // hello 里也声明同一个值 (客户端偏好), 与远程 TUI 的声明保持一致
        cfg.historyTail = static_cast<int32_t>(kTuiInitialSyncTailCount);
        // 客户端界面语言: hello 带它与会话语言一致 (配置已显式指定语言时不生效)
        cfg.language = TUISettings::instance().languageCode();
    }

    auto runtime = agent::LocalHostRuntime::create(agent, clientIO, std::move(cfg));
    if (runtime) {
        runtime->start();
    }
    return runtime;
}

/// 顶层协程入口包装: asio::detached 会丢弃异常, 这里记录后结束
/// - 普通错误与取消/中断都会写日志, 进程不因未捕获异常被终止
template<typename Coro>
static asio::awaitable<void> guardedTopLevel(Coro coro, const char* tag) {
    co_await agentxx::util::catchErrorAsync<void>(
        [coro = std::move(coro)]() mutable -> asio::awaitable<void> {
            co_await std::move(coro);
        },
        [tag](std::string err) -> asio::awaitable<void> {
            XX_LOGE("[client] {} failed: {}", tag, err);
            co_return;
        },
        [tag](std::string err) { XX_LOGW("[client] {} stopped: {}", tag, err); }
    );
}

/// 输入结束后等进行中轮次跑完的上限 (与 jsonl 模式同值) 与轮询间隔
static constexpr std::chrono::milliseconds kInputEndDrainTimeout{300 * 1000};
static constexpr std::chrono::milliseconds kDrainPollInterval{50};

/// 轮询等待条件成立; 超时返回 false (调用方据此决定是否强制收尾)
template<typename Cond>
static asio::awaitable<bool>
    waitUntil(asio::any_io_executor ex, Cond cond, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(kDrainPollInterval);
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 关闭流程的轮询等待: 等到条件成立为止 (不设上限), 每 poll 查一次
/// - 定时器出错 (已取消) 也立即返回, 不会卡在循环里
template<typename Cond>
static asio::awaitable<void>
    waitFor(asio::any_io_executor ex, Cond cond, std::chrono::milliseconds poll) {
    while (!cond()) {
        asio::steady_timer timer(ex);
        timer.expires_after(poll);
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) {
            co_return;
        }
    }
}

/// 关闭等待的轮询间隔: 驱动循环退出用 20 毫秒, TUI 退出用 200 毫秒
static constexpr std::chrono::milliseconds kStopPollInterval{20};
static constexpr std::chrono::milliseconds kTuiStopPollInterval{200};

/// 客户端握手消息 (远程 stdio / TUI 共用一份 capability 列表; 带界面的模式多声明 UI 能力)
static agent::WireHello makeClientHello(std::string_view token, bool withUi) {
    agent::WireHello hello;
    hello.token           = std::string{token};
    hello.protocolVersion = agent::WireProtocol::kVersion;
    hello.capabilities    = {
        std::string{agent::WireProtocol::kCapInputDelivery},
        std::string{agent::WireProtocol::kCapQueueSnapshot},
        std::string{agent::WireProtocol::kCapViewAfterSeq},
    };
    if (withUi) {
        hello.capabilities.push_back(std::string{agent::WireProtocol::kCapUiItems});
        hello.capabilities.push_back(std::string{agent::WireProtocol::kCapUiForm});
        hello.capabilities.push_back(std::string{agent::WireProtocol::kCapUiPanels});
    }
    return hello;
}

/// 关注会话消息 (远程 stdio / TUI 共用: 序号与已看位置都从 0 起, 尾窗与语言由调用方给)
static agent::WireSessionFocus makeSessionFocus(
    agent::AgentIOBase& io,
    std::string         sessionId,
    int32_t             historyTail,
    std::string         language
) {
    return agent::WireSessionFocus{
        .agentId      = io.agentId(),
        .sessionId    = std::move(sessionId),
        .reqId        = io.nextReqId(),
        .lastSeq      = 0,
        .afterViewSeq = 0,
        .historyTail  = historyTail,
        .language     = std::move(language),
    };
}

/// 一次性运行壳: 在独立 io_context 上跑一个顶层协程并等它结束
/// - 异常由 guardedTopLevel 记日志, 不会静默丢弃
template<typename Coro>
static void runOneShotCoro(Coro coro, const char* tag) {
    asio::io_context ctx;
    asio::co_spawn(ctx, guardedTopLevel(std::move(coro), tag), asio::detached);
    ctx.run();
}

template<typename Coro>
static void runLocalUnifiedMain(std::shared_ptr<agent::CodeAgent> agent, Coro coro) {
    auto        work = asio::make_work_guard(*agent->ioCtx);
    std::thread agentThread([&agent]() {
        agent->ioCtx->run();
    });

    asio::io_context clientCtx;
    asio::co_spawn(
        clientCtx,
        guardedTopLevel(std::move(coro), "local client"),
        asio::detached
    );
    clientCtx.run();

    work.reset();
    agent->ioCtx->stop();
    if (agentThread.joinable()) {
        agentThread.join();
    }
}

static asio::awaitable<void>
    runLocalStdioUnifiedAsync(
        std::shared_ptr<agent::CodeAgent> agent,
        std::shared_ptr<agent::AgentHost> host,
        ClientPluginConfigs               plugins
    ) {
    auto clientEx = co_await asio::this_coro::executor;
    auto io       = std::make_shared<StdIOClientAgentIO>();
    // 每次启动生成唯一会话 id, 避免多实例/多次启动共用 "session" 导致会话串扰
    const std::string sessionId = generateUniqueSessionId();
    io->setSessionId(sessionId);
    // client 插件系统: 加载 (事件接收器) + 加载 (sides 过滤在管理器内完成)
    auto pluginMgr = setupClientPlugins<StdIOClientAgentIO, CliPluginAdapter>(
        clientEx,
        io,
        sessionId,
        plugins,
        agent->getContext()->agentConfig->pluginThreadPoolWorkers,
        agent->getContext()->agentConfig->dataDir
    );
    co_await pluginMgr->loadConfiguredClientPlugins(plugins);

    XX_LOGI("======= Agentxx Client (stdio, in-process unified) =======");
    auto runtime = setupLocalUnifiedDirect(clientEx, agent, std::move(host), io, sessionId);
    // CLI 输入循环: 从 stdin 读取并发送 (插件命令先拦截)
    std::cout << "\n>>> " << std::flush;
    for (;;) {
        auto input = co_await io->getInput();
        if (!input.has_value()) {
            break;
        }
        if (input->empty()) {
            continue;
        }
        if (tryInvokePluginCommand(pluginMgr.get(), *input)) {
            std::cout << ">>> " << std::flush;
            continue;
        }
        io->sendUserInput(sessionId, *input);
    }
    // 输入结束 (EOF / Ctrl+D): 先等进行中的轮次与排队输入跑完 (上限 5 分钟),
    // 再停会话; 不等的话正在输出的回答会被截断且没有提示
    if (runtime) {
        if (auto endpoint = runtime->endpoint()) {
            const bool drained = co_await waitUntil(
                clientEx,
                [endpoint]() { return !endpoint->hasActiveWork(); },
                kInputEndDrainTimeout
            );
            if (drained) {
                XX_LOGI("[stdio] input ended and no pending turn, exiting");
            } else {
                XX_LOGW(
                    "[stdio] drain timeout ({} ms) with work still pending, stopping anyway",
                    kInputEndDrainTimeout.count()
                );
            }
        }
        runtime->stop();
        co_await waitFor(
            clientEx,
            [runtime]() { return !runtime->running(); },
            kStopPollInterval
        );
    }
    co_await shutdownAgentPlugins(agent);
    co_await pluginMgr->shutdownAsync();
}

void runLocalStdioUnified(
    std::shared_ptr<agent::CodeAgent> agent,
    std::shared_ptr<agent::AgentHost> host,
    ClientPluginConfigs               plugins
) {
    runLocalUnifiedMain(agent, runLocalStdioUnifiedAsync(agent, std::move(host), std::move(plugins)));
}

static asio::awaitable<void>
    runLocalTuiUnifiedAsync(
        std::shared_ptr<agent::CodeAgent> agent,
        std::shared_ptr<agent::AgentHost> host,
        ClientPluginConfigs               plugins
    ) {
    auto clientEx = co_await asio::this_coro::executor;
    // 每次启动生成唯一会话 id, 避免多实例/多次启动共用 "session" 导致会话串扰
    const std::string sessionId = generateUniqueSessionId();

    // 注意: TUI 不持有 AgentContext/Session (属于 server-io 线程), 所有
    // agent 侧信息 (模型列表/上下文统计/LLM 上下文) 均经 Wire 消息由服务端获取
    auto tui = std::make_shared<TUIClientAgentIO>(clientEx, sessionId, resolveTuiTheme());
    if (agent && agent->agentContext && agent->agentContext->agentConfig) {
        tui->setDataDir(
            agentxx::agent::AgentConfigStatic::getDataDir(agent->agentContext->agentConfig->dataDir)
        );
        tui->setWorkDir(agent->agentContext->agentConfig->resolvedWorkDir());
    }
    // client 插件系统: 加载须在 start() 之前 (ctx_.pluginManager 在 UI 线程
    // 构建组件时读取); 加载 (协程) 在 start() 之后进行, 期间注册的面板经
    // postToUi 排队, UI 线程启动后正常挂载
    auto pluginMgr
        = setupClientPlugins<TUIClientAgentIO, TuiPluginAdapter>(
            clientEx,
            tui,
            sessionId,
            plugins,
            agent->getContext()->agentConfig->pluginThreadPoolWorkers,
            agent->getContext()->agentConfig->dataDir
        );
    tui->start();
    co_await pluginMgr->loadConfiguredClientPlugins(plugins);

    auto runtime = setupLocalUnifiedDirect(clientEx, agent, std::move(host), tui, sessionId);

    // TUI 模式下输入由 FTXUI 事件循环驱动 (sendUserInputLocked 经 transport 发送)
    // 此处等待 TUI 停止
    co_await waitFor(clientEx, [tui]() { return !tui->running(); }, kTuiStopPollInterval);
    tui->stop();

    // 停止会话并等待其驱动循环退出, 使协程释放对服务端点的持有,
    // 避免服务端点(及其 channel transport) 在 agent io_context 析构时才被销毁
    // 而触发 channel 的 use-after-free
    if (runtime) {
        runtime->stop();
        co_await waitFor(
            clientEx,
            [runtime]() { return !runtime->running(); },
            kStopPollInterval
        );
    }
    co_await shutdownAgentPlugins(agent);
    co_await pluginMgr->shutdownAsync();
}

void runLocalTuiUnified(
    std::shared_ptr<agent::CodeAgent> agent,
    std::shared_ptr<agent::AgentHost> host,
    ClientPluginConfigs               plugins
) {
    runLocalUnifiedMain(agent, runLocalTuiUnifiedAsync(agent, std::move(host), std::move(plugins)));
}

// ---------------------------------------------------------------------------
// Remote client (WS connection to agent server, WsAgentIOTransport 直连)
// ---------------------------------------------------------------------------

static asio::awaitable<void> runRemoteStdioAsync(
    std::string         url,
    std::string         token,
    std::string         model,
    ClientPluginConfigs plugins,
    size_t              workerThreads,
    std::string         dataDir,
    std::string         language
) {
    auto ex = co_await asio::this_coro::executor;
    auto io = std::make_shared<StdIOClientAgentIO>();

    // 每次启动生成唯一会话 id: 服务端按 sessionId 区分会话,
    // 共用 "session" 会使多个客户端实例挂到同一会话上互相串扰
    const std::string sessionId = generateUniqueSessionId();
    io->setSessionId(sessionId);
    // client 插件系统: 加载 + 加载 (远程 client 进程只加载 client 侧插件;
    // 与 agent 侧条目的 sides 过滤由管理器完成)
    auto pluginMgr = setupClientPlugins<StdIOClientAgentIO, CliPluginAdapter>(
        ex,
        io,
        sessionId,
        plugins,
        workerThreads,
        dataDir
    );
    co_await pluginMgr->loadConfiguredClientPlugins(plugins);

    agent::WsAgentIOTransport::Config transportCfg;
    utilxx::WsClientConfig            wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{60};

    auto transport
        = std::make_shared<agent::WsAgentIOTransport>(ex, url, token, transportCfg, wsCfg);
    io->setTransport(transport);

    XX_LOGI("======= Agentxx Remote Client (stdio, auto-reconnect) =======");

    // 连接并握手 (v6: 连接属于 host, 会话在握手后用 session_focus 声明)
    agent::WireHello hello = makeClientHello(token, false);
    bool ok = co_await transport->connect(hello);
    if (!ok) {
        XX_LOGE("[remote_cli] connection failed");
        co_await pluginMgr->shutdownAsync();
        co_return;
    }

    // 指定模型 (经独立的模型选择通道, 而非随每条输入发送)
    if (!model.empty()) {
        io->requestSelectModel(sessionId, model);
    }

    // 启动接收循环
    asio::co_spawn(
        ex,
        guardedTopLevel(io->runTransportLoop(), "transport loop"),
        asio::detached
    );

    // 关注会话: 远程 CLI 没有滚动翻页界面, historyTail = 0 即完整同步
    io->sendToPeer(makeSessionFocus(
        *io,
        sessionId,
        0,
        language.empty() ? std::string{"en"} : std::move(language)
    ));

    // 客户端启动后拉取一次启动信息 (MCP/Skill/Memory)
    io->requestAppendComponentInfo(sessionId);

    // 输入循环 (插件命令先拦截)
    std::cout << "\n>>> " << std::flush;
    for (;;) {
        auto input = co_await io->getInput();
        if (!input.has_value()) {
            break;
        }
        if (input->empty()) {
            continue;
        }
        if (tryInvokePluginCommand(pluginMgr.get(), *input)) {
            std::cout << ">>> " << std::flush;
            continue;
        }
        io->sendUserInput(sessionId, *input);
    }
    // 输入结束 (EOF / Ctrl+D): 等已受理的轮次收尾 (TurnEnd) 再关传输,
    // 上限 5 分钟; 连接已断时不再等 (旧连接的轮次可能没有 TurnEnd 了)
    if (io->hasPendingTurns()) {
        const bool drained = co_await waitUntil(
            ex,
            [io, transport]() { return !io->hasPendingTurns() || !transport->alive(); },
            kInputEndDrainTimeout
        );
        if (drained) {
            XX_LOGI("[remote_cli] input ended and pending turns finished");
        } else {
            XX_LOGW(
                "[remote_cli] drain timeout ({} ms) with turns still pending, closing anyway",
                kInputEndDrainTimeout.count()
            );
        }
    }
    transport->close();
    co_await pluginMgr->shutdownAsync();
}

void runRemoteStdio(
    std::string_view    url,
    std::string_view    token,
    std::string_view    model,
    ClientPluginConfigs plugins,
    size_t              workerThreads,
    std::string         dataDir,
    std::string         language
) {
    runOneShotCoro(
        runRemoteStdioAsync(
            std::string{url},
            std::string{token},
            std::string{model},
            std::move(plugins),
            workerThreads,
            std::move(dataDir),
            std::move(language)
        ),
        "remote stdio"
    );
}

static asio::awaitable<void> runRemoteTuiAsync(
    std::string         url,
    std::string         token,
    std::string         model,
    ClientPluginConfigs plugins,
    size_t              workerThreads,
    std::string         dataDir
) {
    auto ex = co_await asio::this_coro::executor;

    // 每次启动生成唯一会话 id: 服务端按 sessionId 区分会话,
    // 共用 "session" 会使多个客户端实例挂到同一会话上互相串扰
    const std::string sessionId = generateUniqueSessionId();
    // 注意: TUI 不持有 AgentContext/Session (属于 server-io 线程),
    // 模型名/上下文统计等均经 Wire 消息由服务端获取
    auto io = std::make_shared<TUIClientAgentIO>(ex, sessionId, resolveTuiTheme());
    io->setRemoteUrl(url);
    // client 插件系统: 加载须在 start() 之前 (ctx_.pluginManager 在 UI 线程
    // 构建组件时读取); 加载在 start() 后进行 (面板经 postToUi 排队挂载)
    auto pluginMgr = setupClientPlugins<TUIClientAgentIO, TuiPluginAdapter>(
        ex,
        io,
        sessionId,
        plugins,
        workerThreads,
        dataDir
    );
    io->start();
    co_await pluginMgr->loadConfiguredClientPlugins(plugins);

    // TUI 立即启动: 初始 connState=Connecting, banner 显示"server-io 正在
    // 启动中", 用户输入进入待发送队列 (不发送); 连接成败均不阻塞 TUI 界面

    // 连接流程 (失败可重试, 不退出 TUI):
    // - 每次尝试创建全新 transport (失败后的 transport 已 stopped/半初始化,
    //   复用会出现握手/写队列状态残留; 新建更干净)
    // - transport->connect 内部有限次重试 (maxReconnectAttempts=2), 均失败则
    //   返回 false → banner 显示"连接失败 + [重试]"等待用户点击
    // - 用户点击重试 → requestRetry() 置 Connecting 并唤醒 waitRetry 重新循环
    // - TUI 退出 (running_=false) 时流程尽快终止
    agent::WireHello hello = makeClientHello(token, true);
    bool                                       connected = false;
    std::shared_ptr<agent::WsAgentIOTransport> transport;
    while (!connected) {
        agent::WsAgentIOTransport::Config transportCfg;
        // 有限次尝试后返回失败 (默认 0=无限内部重连, 用户永远等不到失败提示)
        transportCfg.maxReconnectAttempts = 2;
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{60};

        transport
            = std::make_shared<agent::WsAgentIOTransport>(ex, url, token, transportCfg, wsCfg);
        io->setTransport(transport);

        connected = co_await transport->connect(hello);
        if (connected) {
            break;
        }

        XX_LOGE("[remote_tui] connection failed, waiting for user retry");
        transport->close();
        if (!io->running()) {
            break;
        }
        io->setConnState(ConnState::Failed);
        // 等待用户点击 banner 上的"重试" (TUI 退出时尽快返回, 见 waitRetry)
        co_await io->waitRetry();
        if (!io->running()) {
            break;
        }
        io->setConnState(ConnState::Connecting);
    }

    if (!connected) {
        // 用户在连接失败 (或等待重试) 期间退出了 TUI: 停止并退出, 不进入会话
        XX_LOGW("[remote_tui] quit before connection established");
        io->stop();
        co_await pluginMgr->shutdownAsync();
        co_return;
    }

    io->setConnState(ConnState::Connected);
    if (auto ack = transport->lastHelloAck()) {
        io->onHelloAck(*ack);
    }
    // 通知事件接收器: 服务端就绪 (远程模式无 onServerReady 调用路径;
    // TUI 覆写版同时置 Connected + flushPendingInput, 幂等)
    io->onServerReady();

    // 指定模型: 记录为待应用选择 (setPendingModel), 随第一条用户消息
    // (WireUserInput.model) 携带, BaseAgent 执行新一轮会话时自动切换;
    // 不即时发送 WireSelectModel (与弹窗选择同一机制, 见 setPendingModel 注释)
    if (!model.empty()) {
        io->setPendingModel(model);
    }

    // 关注会话: 远程 TUI 与本地 TUI 一致, 首屏只要末尾 N 条, 其余向上滚动时按页拉
    io->sendToPeer(makeSessionFocus(
        *io,
        sessionId,
        static_cast<int32_t>(kTuiInitialSyncTailCount),
        TUISettings::instance().languageCode()
    ));

    // 客户端启动后拉取一次启动信息 (MCP/Skill/Memory)
    io->requestAppendComponentInfo(sessionId);

    // 启动接收循环
    asio::co_spawn(
        ex,
        guardedTopLevel(io->runTransportLoop(), "transport loop"),
        asio::detached
    );

    // 等待 TUI 退出
    co_await waitFor(ex, [io]() { return !io->running(); }, kTuiStopPollInterval);
    io->transport()->close();
    io->stop();
    co_await pluginMgr->shutdownAsync();
}

void runRemoteTui(
    std::string_view    url,
    std::string_view    token,
    std::string_view    model,
    ClientPluginConfigs plugins,
    size_t              workerThreads,
    std::string         dataDir
) {
    runOneShotCoro(
        runRemoteTuiAsync(
            std::string{url},
            std::string{token},
            std::string{model},
            std::move(plugins),
            workerThreads,
            std::move(dataDir)
        ),
        "remote tui"
    );
}

} // namespace client
} // namespace agentxx
