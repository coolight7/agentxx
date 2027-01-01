// 长上下文基准的跨进程形态:
// - resource_tui_ws_server    : 基准进程内真实 TUI (FTXUI 界面线程) + agentxx server 子进程
// - resource_stdio_ws_server  : 基准进程内 stdio 客户端 + agentxx server 子进程
// - resource_only_server      : 仅 agentxx server 子进程 (WS 协议端点驱动, 无界面)
//
// server 侧是真实程序 (agentxx server 读生成的配置), 客户端一侧走与远程 tui / stdio
// 模式一致的握手、会话关注与接收循环; 驱动与采样见 bench_resource_ctx.h

#include "bench_resource_ctx.h"

#include "bench_mem_logical.h"
#include "bench_resource.h"
#include "bench_resource_util.h"

#include "agentxx/agent/io/wire_messages.h"

#include "fmt/format.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef AGENTXX_BUILD_CLIENT
#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx-client/io/stdio/agent_stdio.h"
#include "agentxx-client/io/stdio/cli_plugin_adapter.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/tui_plugin_adapter.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#endif

namespace agentxx {
namespace bench {

namespace {

// ---------------------------------------------------------------------------
// server 子进程
// ---------------------------------------------------------------------------

/// server 子进程的配置文本 (真实 agentxx server 读取的 yaml)
///
/// - 会话持久化在真实 server 进程里始终开启 (主程序默认配置打开它), 不受
///   `AGENTXX_CTX_SESSION_STORE` 控制; 该选项只影响进程内形态
/// - 模型上限与进程内形态同一个值 (压缩触发点 = 上限的 75%)
/// - 插件段只在 `usePlugins` 为真时写, 插件目录按名称探测
std::string buildCtxServerYaml(
    const CtxOptions&  opts,
    const std::string& dataDir,
    const std::string& workDir,
    const std::string& baseUrl
) {
    std::ostringstream os;
    os << "# 由 agentxx_benchmark 生成 (长上下文基准): agentxx server 子进程配置\n";
    os << "data_dir: " << dataDir << "\n";
    os << "work_dir: " << workDir << "\n";
    os << "permission:\n  mode: pass\n";
    os << "subagent:\n  enable: false\n";
    os << "worktree:\n  enable: false\n";
    os << "model:\n  list:\n";
    os << "    - name: bench-sim\n";
    os << "      type: openai\n";
    os << "      base_url: " << baseUrl << "\n";
    os << "      api_key: EMPTY\n";
    os << "      model_name: bench-sim\n";
    os << "      model_context_max_token: " << opts.modelMax << "\n";
    // 思考文本进请求体与 token 估算 (4 KB 输出里思考占 90%)
    os << "      send_thinking: true\n";
    os << "  use:\n    default: bench-sim\n";
    if (opts.usePlugins) {
        os << "plugin:\n  list:\n";
        for (const auto& name : getBench5PluginNames()) {
            os << "    - path: " << resolveBenchPluginDir(name) << "\n      enabled: true\n";
        }
    }
    return os.str();
}

/// 已启动的 server 子进程
struct CtxServerProc {
    ProcessHandle proc;
    uint16_t      port    = 0;
    std::string   token;
    std::string   wsUrl;
    std::string   dataDir;
    std::string   logPath;
};

/// 启动真实 agentxx server 子进程并等它监听端口; 失败抛 std::runtime_error
///
/// 子进程的 stdout/stderr 重定向到临时目录下的日志文件: 长跑期间终端输出不混进来,
/// 启动失败时也能从日志查原因
CtxServerProc startCtxServer(
    const CtxOptions&            opts,
    const std::filesystem::path& tmpDir,
    uint16_t                     mockPort
) {
    CtxServerProc     out;
    const std::string exePath = findAgentxxExePath();
    out.port                  = findFreeTcpPort();
    if (out.port == 0) {
        throw std::runtime_error("server 子进程: 找不到空闲端口");
    }
    out.token   = fmt::format("bench_ctx_token_{}", out.port);
    out.dataDir = (tmpDir / "server_data").generic_string();
    out.logPath = (tmpDir / "server_stdout.log").generic_string();
    const std::string yamlPath = (tmpDir / "server.yaml").generic_string();
    {
        std::ofstream ofs(yamlPath, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            throw std::runtime_error(fmt::format("server 子进程: 写不了配置 {}", yamlPath));
        }
        ofs << buildCtxServerYaml(
            opts,
            out.dataDir,
            tmpDir.generic_string(),
            fmt::format("http://127.0.0.1:{}/v1", mockPort)
        );
    }

    const std::vector<std::string> args = {
        "server",
        "--config",
        yamlPath,
        "--host",
        "127.0.0.1",
        "--port",
        std::to_string(out.port),
        "--password",
        out.token,
    };
    SpawnOptions spawn;
    spawn.workingDir      = tmpDir.string();
    spawn.outputRedirect  = out.logPath;
    spawn.createStdinPipe = false;
    out.proc              = spawnChildProcess(exePath, args, spawn);
    if (!out.proc.running) {
        throw std::runtime_error(fmt::format("server 子进程: 启动失败 ({})", exePath));
    }
    if (!waitForTcpPort("127.0.0.1", out.port, 60000)) {
        stopChildProcess(out.proc);
        throw std::runtime_error(
            fmt::format("server 子进程 60s 内没有监听端口, 日志见 {}", out.logPath)
        );
    }
    out.wsUrl = fmt::format("ws://127.0.0.1:{}/agent", out.port);
    return out;
}

#ifdef AGENTXX_BUILD_CLIENT

// ---------------------------------------------------------------------------
// 基准进程内的 WS 客户端
// ---------------------------------------------------------------------------

/// 客户端形态
enum class WsClientKind : uint8_t {
    Tui,      ///< 真实 TUI (FTXUI 界面线程运行, 终端输出丢弃)
    Stdio,    ///< stdio 端点 (流式正文逐字写往被丢弃的 stdout)
    Headless, ///< 只作协议端点 (不启动界面, 不加载客户端插件)
};

/// 基准进程内的 WS 客户端: 端点 + 插件管理器 + io 线程 + 观测代理
///
/// 成员声明顺序: `ctx` 在最前, 保证它在其它 asio 对象之后析构
struct WsClient {
    asio::io_context                                                          ctx;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work;
    std::thread                                                               thread;
    ThreadExitGuard                                                           threadGuard;

    std::string                                           sessionId;
    std::shared_ptr<agent::ClientAgentIOBase>             io;
    std::shared_ptr<agentxx::client::TUIClientAgentIO>    tui;
    std::shared_ptr<agentxx::client::StdIOClientAgentIO>  stdio;
    std::shared_ptr<agentxx::plugin::ClientPluginManager> pluginMgr;
    std::shared_ptr<CtxObservation>                       observation;
    std::shared_ptr<agent::WsAgentIOTransport>            ws;
    std::shared_ptr<CtxObservingTransport>                observing;
    std::unique_ptr<StdoutCapture>                        capture;

    /// 连接进度: 0 = 握手未完成, 1 = 已连接, 2 = 握手失败
    std::atomic<int>    connectState{0};
    /// 服务端握手应答里的已加载插件数
    std::atomic<size_t> serverPlugins{0};

    void sendText(const std::string& text) {
        if (io) {
            io->sendUserInput(sessionId, text);
        }
    }

    void close();
};

void WsClient::close() {
    if (tui) {
        tui->stop();
    }
    if (capture) {
        capture->restore();
        capture.reset();
    }
    if (ws) {
        ws->close();
    }
    // 客户端插件收尾要在 io 线程停之前做 (用得到端点与插件实例)
    if (pluginMgr && thread.joinable()) {
        auto done = std::make_shared<std::promise<void>>();
        auto fut  = done->get_future();
        auto mgr  = pluginMgr;
        asio::co_spawn(
            ctx,
            [mgr, done]() -> asio::awaitable<void> {
                co_await mgr->shutdownAsync();
                done->set_value();
                co_return;
            },
            asio::detached
        );
        if (fut.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
            std::cerr << "  [ws client] 插件关闭等待超时 (10s), 继续收尾" << std::endl;
        }
    }
    if (work) {
        work->reset();
    }
    ctx.stop();
    if (thread.joinable()) {
        thread.join();
    }
    // io_context 析构之前释放绑定在它上面的对象
    observing.reset();
    ws.reset();
    pluginMgr.reset();
    stdio.reset();
    tui.reset();
    io.reset();
    observation.reset();
}

/// 客户端握手消息 (与远程 tui / stdio 模式同一份能力列表)
agent::WireHello makeCtxClientHello(const std::string& token, bool withUi) {
    agent::WireHello hello;
    hello.token           = token;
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

/// 建立 WS 客户端 (端点 + 插件 + io 线程 + 握手 + 会话关注 + 接收循环)
///
/// 返回 nullptr 表示失败 (调用方负责收尾); 失败原因已写到 std::cerr
std::shared_ptr<WsClient> startWsClient(
    WsClientKind                 kind,
    const CtxOptions&            opts,
    const std::string&           wsUrl,
    const std::string&           token,
    const std::filesystem::path& tmpDir
) {
    auto              c       = std::make_shared<WsClient>();
    const auto        ex      = c->ctx.get_executor();
    const std::string dataDir = (tmpDir / "client_data").generic_string();
    const std::string workDir = tmpDir.generic_string();
    c->sessionId              = generateBenchSessionId();
    c->observation            = std::make_shared<CtxObservation>();

    if (kind == WsClientKind::Tui) {
        c->tui = std::make_shared<agentxx::client::TUIClientAgentIO>(
            ex,
            c->sessionId,
            agentxx::client::TUITheme::darkTheme()
        );
        c->tui->setDataDir(dataDir);
        c->tui->setWorkDir(workDir);
        c->tui->setRemoteUrl(wsUrl);
        c->pluginMgr = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        c->pluginMgr->setUiAdapter(std::make_shared<agentxx::client::TuiPluginAdapter>(c->tui));
        c->pluginMgr->setSessionId(c->sessionId);
        c->pluginMgr->setDataDir(dataDir);
        agentxx::plugin::registerBuiltinToolRows(*c->pluginMgr);
        c->tui->setPluginManager(c->pluginMgr);
        c->tui->setEventSink(c->pluginMgr);
        // TUI 与 FTXUI 都写 fd 1: 本次只看内存与帧统计, 终端输出丢弃
        c->capture = std::make_unique<StdoutCapture>(false, "");
        c->tui->start();
        waitTuiFrames(c->tui, 1, 5000);
        c->io = c->tui;
    } else if (kind == WsClientKind::Stdio) {
        c->stdio = std::make_shared<agentxx::client::StdIOClientAgentIO>();
        c->stdio->setSessionId(c->sessionId);
        c->pluginMgr = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        c->pluginMgr->setUiAdapter(std::make_shared<agentxx::client::CliPluginAdapter>(c->stdio));
        c->pluginMgr->setSessionId(c->sessionId);
        c->pluginMgr->setDataDir(dataDir);
        agentxx::plugin::registerBuiltinToolRows(*c->pluginMgr);
        c->stdio->setEventSink(c->pluginMgr);
        // stdio 端点把流式正文与消息写到 std::cout: 输出丢弃
        c->capture = std::make_unique<StdoutCapture>(false, "");
        c->io      = c->stdio;
    } else {
        // 只作协议端点: 不启动 FTXUI, 不加载客户端插件 (界面与客户端插件不算 server 的代价)
        c->tui = std::make_shared<agentxx::client::TUIClientAgentIO>(
            ex,
            c->sessionId,
            agentxx::client::TUITheme::darkTheme()
        );
        c->pluginMgr = std::make_shared<agentxx::plugin::ClientPluginManager>(ex);
        c->pluginMgr->setUiAdapter(std::make_shared<agentxx::client::TuiPluginAdapter>(c->tui));
        c->pluginMgr->setSessionId(c->sessionId);
        c->tui->setPluginManager(c->pluginMgr);
        c->tui->setEventSink(c->pluginMgr);
        c->io = c->tui;
    }

    // io 线程先起来: 插件加载与握手协程都在它上面跑
    c->work.emplace(asio::make_work_guard(c->ctx));
    c->thread = std::thread([client = c]() {
        client->ctx.run();
    });
    c->threadGuard.thread     = &c->thread;
    c->threadGuard.beforeJoin = [client = c]() {
        if (client->work) {
            client->work->reset();
        }
        client->ctx.stop();
    };

    if (c->pluginMgr && opts.usePlugins && kind != WsClientKind::Headless) {
        auto plugins = bench5PluginConfigs();
        auto done    = std::make_shared<std::promise<void>>();
        auto fut     = done->get_future();
        asio::co_spawn(
            ex,
            [mgr = c->pluginMgr, plugins, done]() -> asio::awaitable<void> {
                co_await mgr->loadConfiguredClientPlugins(plugins);
                done->set_value();
                co_return;
            },
            asio::detached
        );
        if (fut.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
            std::cerr << "  [ws client] 客户端插件加载超时 (60s)" << std::endl;
            c->close();
            return nullptr;
        }
    }

    agent::WsAgentIOTransport::Config transportCfg;
    // 握手失败有限次重试 (默认 0 = 无限重连, 连接失败会一直等下去)
    transportCfg.maxReconnectAttempts = 2;
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{60};
    c->ws = std::make_shared<agent::WsAgentIOTransport>(ex, wsUrl, token, transportCfg, wsCfg);
    // 观测代理包在 WS 传输外: 握手走传输自身, 不影响连接
    c->observing = std::make_shared<CtxObservingTransport>(c->ws, c->observation);
    c->io->setTransport(c->observing);

    const bool                withUi = kind == WsClientKind::Tui;
    const agent::WireHello    hello  = makeCtxClientHello(token, withUi);
    const std::string         sid    = c->sessionId;
    asio::co_spawn(
        ex,
        [c, hello, withUi, sid]() -> asio::awaitable<void> {
            const bool ok = co_await c->ws->connect(hello);
            if (!ok) {
                c->connectState.store(2);
                co_return;
            }
            if (auto ack = c->ws->lastHelloAck()) {
                c->serverPlugins.store(ack->plugins.size());
                if (withUi && c->tui) {
                    c->tui->onHelloAck(*ack);
                }
            }
            if (withUi && c->tui) {
                // 与远程 TUI 一致: 置 Connected 并刷新待发送队列
                c->tui->onServerReady();
            }
            // 关注会话: TUI 首屏只取末尾一页, stdio 要完整同步
            (void)c->io->requestSessionFocus(
                sid,
                withUi ? static_cast<int32_t>(agentxx::client::TUIClientAgentIO::historyPageSize())
                       : 0,
                "en"
            );
            // 客户端启动后拉取一次启动信息 (MCP/Skill/Memory)
            (void)c->io->requestAppendComponentInfo(sid);
            c->connectState.store(1);
            co_await c->io->runTransportLoop();
            co_return;
        },
        asio::detached
    );

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        const int state = c->connectState.load();
        if (state == 1) {
            break;
        }
        if (state == 2) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (c->connectState.load() != 1) {
        std::cerr << fmt::format(
            "  [ws client] 连接 {} 失败或超时 (state={})",
            wsUrl,
            c->connectState.load()
        ) << std::endl;
        c->close();
        return nullptr;
    }

    // 等运行壳发完 hello + session_focus 并收到首批推送 (同步/模型信息)
    const auto recvDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < recvDeadline
           && c->observation->snapshot().recvs == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return c;
}

#endif // AGENTXX_BUILD_CLIENT

// ---------------------------------------------------------------------------
// 轮次等待 (三个形态共用; 都基于客户端侧收到的 wire 消息)
// ---------------------------------------------------------------------------

/// 等预热轮走完: 轮次终态与上下文统计都比之前多; 超时抛 std::runtime_error
void waitCtxWarmup(
    const std::string&                     mode,
    const std::shared_ptr<CtxObservation>& observation,
    const CtxObservationSnapshot&          before,
    int                                    timeoutMs
) {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snap = observation->snapshot();
        if (snap.turnResults > before.turnResults
            && snap.contextStatsSeq > before.contextStatsSeq) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    throw std::runtime_error(fmt::format("{} 预热轮超时 ({} ms)", mode, timeoutMs));
}

/// 等下一步或轮次结束: usageSteps (一次 assistant 响应) 或 turnResults 推进;
/// 命中时把基线更新为本次看到的计数; 超时写 stderr 并返回 false
CtxStepWait waitCtxStep(
    const std::string&                     mode,
    const std::shared_ptr<CtxObservation>& observation,
    uint64_t&                              stepBase,
    uint64_t&                              turnBase,
    uint64_t&                              deltaBase,
    int                                    timeoutMs
) {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snap = observation->snapshot();
        if (snap.usageSteps > stepBase || snap.turnResults > turnBase) {
            CtxStepWait out;
            out.ok        = true;
            out.stepDone  = snap.usageSteps > stepBase;
            out.turnEnded = snap.turnResults > turnBase;
            if (out.stepDone && snap.deltaEvents <= deltaBase) {
                std::cerr << fmt::format(
                    "  {} 第 {} 步没有收到流式增量 (delta={})\n",
                    mode,
                    snap.usageSteps,
                    snap.deltaEvents
                ) << std::endl;
            }
            stepBase  = snap.usageSteps;
            turnBase  = snap.turnResults;
            deltaBase = snap.deltaEvents;
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto snap = observation->snapshot();
    std::cerr << fmt::format(
        "  {} 等待下一步超时 ({} ms): usageSteps {} → {}, turnResults {} → {}, contextStatsSeq {}, "
        "活上下文 {}, 累计消耗 {}\n",
        mode,
        timeoutMs,
        stepBase,
        snap.usageSteps,
        turnBase,
        snap.turnResults,
        snap.contextStatsSeq,
        snap.contextTokens,
        snap.totalTokens
    ) << std::endl;
    return {};
}

// ---------------------------------------------------------------------------
// 形态 1/2: 基准进程内客户端 (TUI / stdio) + server 子进程
// ---------------------------------------------------------------------------

#ifdef AGENTXX_BUILD_CLIENT

class WsCtxShape : public CtxShape {
public:
    explicit WsCtxShape(WsClientKind kind) : kind_(kind) {}

    std::string mode() const override {
        return kind_ == WsClientKind::Tui ? "tui_ws_server" : "stdio_ws_server";
    }

    void open(const CtxOptions& opts) override {
        sim_ = startMockLlmServer({
            .mode         = MockLlmMode::LongReply,
            .streamChunks = opts.chunks,
            .replyBytes   = opts.replyBytes,
            .chunkDelayMs = opts.chunkDelayMs,
            .loopSteps    = opts.loopSteps,
        });
        tmpDir_ = createBenchTempDir("bench_" + mode());
        phaseClient_.mark("process_base", "仅 mock LLM 服务; server 子进程与客户端未建立");

        server_ = startCtxServer(opts, tmpDir_, sim_.port);
        phaseServer_ = std::make_unique<MemPhaseTracker>(server_.proc.pid, "server");
        phaseServer_->mark("listening", "agentxx server 子进程已监听端口 (WS)");

        client_ = startWsClient(kind_, opts, server_.wsUrl, server_.token, tmpDir_);
        if (!client_) {
            throw std::runtime_error(fmt::format("{}: 连接 server 子进程失败", mode()));
        }
        phaseClient_.mark(
            "client_ready",
            kind_ == WsClientKind::Tui
                ? "TUI 界面线程运行中, 握手 + 会话关注完成"
                : "stdio 端点握手 + 会话关注完成"
        );
    }

    void warmup(const CtxOptions& opts) override {
        const auto before = client_->observation->snapshot();
        client_->sendText("hello");
        waitCtxWarmup(mode(), client_->observation, before, opts.stepTimeoutMs);
        phaseClient_.mark("warmup_turn_done", "首轮流式对话完成");
    }

    bool sendTurn(const CtxOptions& opts, size_t index) override {
        if (!client_ || !client_->observing || !client_->observing->alive()) {
            return false;
        }
        const auto snap = client_->observation->snapshot();
        stepBase_       = snap.usageSteps;
        turnBase_       = snap.turnResults;
        deltaBase_      = snap.deltaEvents;
        client_->sendText(makeCtxProbeText(index, opts.msgBytes));
        return true;
    }

    CtxStepWait waitStep(const CtxOptions& opts) override {
        return waitCtxStep(
            mode(),
            client_->observation,
            stepBase_,
            turnBase_,
            deltaBase_,
            opts.stepTimeoutMs
        );
    }

    CtxStats readStats() override {
        CtxStats   stats;
        const auto obs         = client_->observation->snapshot();
        stats.valid            = obs.contextStatsSeq > 0;
        stats.contextTokens    = static_cast<size_t>(obs.contextTokens);
        stats.maxContextTokens = static_cast<size_t>(obs.maxContextTokens);
        stats.cumulativeTokens = obs.totalTokens;
        stats.deltaEvents      = obs.deltaEvents;
        stats.deltaBytes       = obs.deltaBytes;
        stats.compactions      = sim_.compactCount ? sim_.compactCount->load() : 0;
        if (kind_ == WsClientKind::Tui && client_->tui) {
            const auto fs       = client_->tui->frameStats();
            stats.frames        = fs.frames;
            stats.frameRenderMs = fs.totalRenderMs;
        }
        return stats;
    }

    void fillDetail(CtxStats& stats) override {
        // 服务端会话对象在子进程里读不到; 这里只补客户端 TUI 的展示副本
        if (kind_ == WsClientKind::Tui && client_->tui) {
            if (auto snap = client_->tui->sharedState().readSnapshot()) {
                stats.clientMsgs = snap->messages().size();
                size_t bytes     = 0;
                for (const auto& m : snap->messages()) {
                    if (m) {
                        bytes += estimateViewMessageBytes(*m);
                    }
                }
                stats.clientBytes = bytes;
            }
        }
    }

    std::vector<CtxSide> sides() const override {
        return {{"client", 0}, {"server", server_.proc.pid}};
    }

    std::vector<LogicalMemRow> logicalRows(const CtxSide& side) override {
        if (side.side == "server") {
            return collectStoreLogicalMem(
                server_.dataDir,
                client_ ? client_->sessionId : std::string{}
            );
        }
        if (kind_ == WsClientKind::Tui && client_ && client_->tui) {
            if (auto snap = client_->tui->sharedState().readSnapshot()) {
                return collectTuiLogicalMem(*snap);
            }
        }
        return {};
    }

    std::string sideNote(const CtxSide& side, const CtxStats& stats) override {
        if (side.side == "server") {
            return fmt::format(
                "真实 agentxx server 子进程 pid={}; 会话库/插件/会话端点都在子进程; 会话对象在"
                "子进程内, 展示窗口与 LLM 上下文规模不采 (看活上下文/累计消耗)",
                server_.proc.pid
            );
        }
        if (kind_ == WsClientKind::Tui) {
            return fmt::format(
                "客户端 TUI 展示副本 {} 条/{} (尾窗); 界面线程渲染; 本进程含 mock LLM 服务",
                stats.clientMsgs,
                fmtSize(stats.clientBytes)
            );
        }
        return "stdio 客户端 (流式输出写入丢弃设备); 本进程含 mock LLM 服务";
    }

    bool hasTui() const override {
        return kind_ == WsClientKind::Tui;
    }

    size_t mockTurnCount() const override {
        return sim_.turnCount ? sim_.turnCount->load() : 0;
    }
    size_t mockToolCount() const override {
        return sim_.toolCalls ? sim_.toolCalls->load() : 0;
    }
    size_t mockCompactCount() const override {
        return sim_.compactCount ? sim_.compactCount->load() : 0;
    }
    size_t agentPluginCount() const override {
        return client_ ? client_->serverPlugins.load() : 0;
    }
    size_t clientPluginCount() const override {
        return client_ && client_->pluginMgr ? client_->pluginMgr->list().size() : 0;
    }

    MemPhaseTracker* phaseTracker(const std::string& side) override {
        if (side == "client") {
            return &phaseClient_;
        }
        if (side == "server") {
            return phaseServer_.get();
        }
        return nullptr;
    }

    void close() override {
        if (closed_) {
            return;
        }
        closed_ = true;
        if (client_) {
            client_->close();
            client_.reset();
        }
        if (server_.proc.running) {
            stopChildProcess(server_.proc);
        }
        // 阶段表在收尾后由驱动打印 (printSummary), 追踪器要留到那时
        sim_.stop();
        if (!tmpDir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(tmpDir_, ec);
        }
    }

private:
    WsClientKind                 kind_ = WsClientKind::Tui;
    MockLlmServer                sim_;
    std::filesystem::path        tmpDir_;
    CtxServerProc                server_;
    std::shared_ptr<WsClient>    client_;
    MemPhaseTracker              phaseClient_{0, "client"};
    std::unique_ptr<MemPhaseTracker> phaseServer_;

    uint64_t stepBase_  = 0;
    uint64_t turnBase_  = 0;
    uint64_t deltaBase_ = 0;
    bool     closed_    = false;
};

// ---------------------------------------------------------------------------
// 形态 3: 仅 server 子进程 (无界面、无客户端插件)
// ---------------------------------------------------------------------------

class OnlyServerShape : public CtxShape {
public:
    std::string mode() const override {
        return "only_server";
    }

    void open(const CtxOptions& opts) override {
        sim_ = startMockLlmServer({
            .mode         = MockLlmMode::LongReply,
            .streamChunks = opts.chunks,
            .replyBytes   = opts.replyBytes,
            .chunkDelayMs = opts.chunkDelayMs,
            .loopSteps    = opts.loopSteps,
        });
        tmpDir_ = createBenchTempDir("bench_only_server");
        server_ = startCtxServer(opts, tmpDir_, sim_.port);
        phases_ = std::make_unique<MemPhaseTracker>(server_.proc.pid, "server");
        phases_->mark("listening", "agentxx server 子进程已监听端口 (无客户端)");

        // 基准进程内只作 WS 协议端点: 驱动轮次、读上下文统计; 不测它的内存
        client_ = startWsClient(WsClientKind::Headless, opts, server_.wsUrl, server_.token, tmpDir_);
        if (!client_) {
            throw std::runtime_error("only_server: 连接 server 子进程失败");
        }
        phases_->mark("client_attached", "基准进程内 WS 协议端点已接入 (无界面, 无客户端插件)");
    }

    void warmup(const CtxOptions& opts) override {
        const auto before = client_->observation->snapshot();
        client_->sendText("hello");
        waitCtxWarmup(mode(), client_->observation, before, opts.stepTimeoutMs);
        phases_->mark("warmup_turn_done", "首轮流式对话完成");
    }

    bool sendTurn(const CtxOptions& opts, size_t index) override {
        if (!client_ || !client_->observing || !client_->observing->alive()) {
            return false;
        }
        const auto snap = client_->observation->snapshot();
        stepBase_       = snap.usageSteps;
        turnBase_       = snap.turnResults;
        deltaBase_      = snap.deltaEvents;
        client_->sendText(makeCtxProbeText(index, opts.msgBytes));
        return true;
    }

    CtxStepWait waitStep(const CtxOptions& opts) override {
        return waitCtxStep(
            mode(),
            client_->observation,
            stepBase_,
            turnBase_,
            deltaBase_,
            opts.stepTimeoutMs
        );
    }

    CtxStats readStats() override {
        CtxStats   stats;
        const auto obs         = client_->observation->snapshot();
        stats.valid            = obs.contextStatsSeq > 0;
        stats.contextTokens    = static_cast<size_t>(obs.contextTokens);
        stats.maxContextTokens = static_cast<size_t>(obs.maxContextTokens);
        stats.cumulativeTokens = obs.totalTokens;
        stats.deltaEvents      = obs.deltaEvents;
        stats.deltaBytes       = obs.deltaBytes;
        stats.compactions      = sim_.compactCount ? sim_.compactCount->load() : 0;
        return stats;
    }

    void fillDetail(CtxStats& /*stats*/) override {
        // server 会话对象在子进程里, 展示窗口/LLM 上下文规模不采
    }

    std::vector<CtxSide> sides() const override {
        return {{"server", server_.proc.pid}};
    }

    std::vector<LogicalMemRow> logicalRows(const CtxSide& side) override {
        if (side.side != "server") {
            return {};
        }
        return collectStoreLogicalMem(
            server_.dataDir,
            client_ ? client_->sessionId : std::string{}
        );
    }

    std::string sideNote(const CtxSide& /*side*/, const CtxStats& /*stats*/) override {
        return fmt::format(
            "真实 agentxx server 子进程 pid={} + WS 协议端点驱动 (无界面、无客户端插件); 会话对象在"
            "子进程内, 展示窗口与 LLM 上下文规模不采 (看活上下文/累计消耗)",
            server_.proc.pid
        );
    }

    size_t mockTurnCount() const override {
        return sim_.turnCount ? sim_.turnCount->load() : 0;
    }
    size_t mockToolCount() const override {
        return sim_.toolCalls ? sim_.toolCalls->load() : 0;
    }
    size_t mockCompactCount() const override {
        return sim_.compactCount ? sim_.compactCount->load() : 0;
    }
    size_t agentPluginCount() const override {
        return client_ ? client_->serverPlugins.load() : 0;
    }
    size_t clientPluginCount() const override {
        return 0;
    }

    MemPhaseTracker* phaseTracker(const std::string& side) override {
        return side == "server" ? phases_.get() : nullptr;
    }

    void close() override {
        if (closed_) {
            return;
        }
        closed_ = true;
        if (client_) {
            client_->close();
            client_.reset();
        }
        if (server_.proc.running) {
            stopChildProcess(server_.proc);
        }
        // 阶段表在收尾后由驱动打印 (printSummary), 追踪器要留到那时
        sim_.stop();
        if (!tmpDir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(tmpDir_, ec);
        }
    }

private:
    MockLlmServer                    sim_;
    std::filesystem::path            tmpDir_;
    CtxServerProc                    server_;
    std::shared_ptr<WsClient>        client_;
    std::unique_ptr<MemPhaseTracker> phases_;

    uint64_t stepBase_  = 0;
    uint64_t turnBase_  = 0;
    uint64_t deltaBase_ = 0;
    bool     closed_    = false;
};

#endif // AGENTXX_BUILD_CLIENT

} // namespace

// ---------------------------------------------------------------------------
// 场景入口
// ---------------------------------------------------------------------------

void benchResourceTuiWsServer(BenchReporter& reporter) {
#ifndef AGENTXX_BUILD_CLIENT
    std::cout << "  [resource][tui_ws_server] skipped: AGENTXX_BUILD_CLIENT not enabled"
              << std::endl;
    (void)reporter;
#else
    runCtxScene("tui_ws_server", reporter, std::make_unique<WsCtxShape>(WsClientKind::Tui));
#endif
}

void benchResourceStdioWsServer(BenchReporter& reporter) {
#ifndef AGENTXX_BUILD_CLIENT
    std::cout << "  [resource][stdio_ws_server] skipped: AGENTXX_BUILD_CLIENT not enabled"
              << std::endl;
    (void)reporter;
#else
    runCtxScene("stdio_ws_server", reporter, std::make_unique<WsCtxShape>(WsClientKind::Stdio));
#endif
}

void benchResourceOnlyServer(BenchReporter& reporter) {
#ifndef AGENTXX_BUILD_CLIENT
    std::cout << "  [resource][only_server] skipped: AGENTXX_BUILD_CLIENT not enabled"
              << std::endl;
    (void)reporter;
#else
    runCtxScene("only_server", reporter, std::make_unique<OnlyServerShape>());
#endif
}

} // namespace bench
} // namespace agentxx
