// 长上下文基准的进程内形态:
// - resource_tui_channel_server   : 真实 TUI (FTXUI 界面线程) + 进程内 Channel + agent
// - resource_stdio_channel_server : stdio 客户端 + 进程内 Channel + agent
// - resource_ffi                  : dlopen libagentxx_shared, C ABI 驱动
//
// 三个形态都在基准进程内跑完整运行时 (与本地 tui / stdio 模式、FFI 嵌入一致),
// 驱动与采样见 bench_resource_ctx.h

#include "bench_resource_ctx.h"

#include "bench_mem_logical.h"
#include "bench_resource.h"
#include "bench_resource_util.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/local_host_runtime.h"
#include "agentxx/ffi_api.h"
#include "agentxx/plugin/plugin_manager.h"

#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/post.hpp"

#include "fmt/format.h"
#include "utilxx_base/env.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef AGENTXX_BUILD_CLIENT
#include "agentxx-client/io/stdio/agent_stdio.h"
#include "agentxx-client/io/stdio/cli_plugin_adapter.h"
#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/tui_plugin_adapter.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#endif

#if XX_IS_WIN_D
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace agentxx {
namespace bench {

namespace {

// ---------------------------------------------------------------------------
// 进程内通道形态: TUI / stdio 客户端 + LocalHostRuntime (Channel) + CodeAgent
// ---------------------------------------------------------------------------

#ifdef AGENTXX_BUILD_CLIENT

/// 驱动文本: TUI 与 stdio 的公开发送入口相同 (sendUserInput)
template<typename IoT>
void sendOnEndpoint(const std::shared_ptr<IoT>& io, const std::string& sessionId,
                    const std::string& text) {
    if (io) {
        io->sendUserInput(sessionId, text);
    }
}

class ChannelCtxShape : public CtxShape {
public:
    explicit ChannelCtxShape(bool withTui) : withTui_(withTui) {}

    std::string mode() const override {
        return withTui_ ? "tui_channel_server" : "stdio_channel_server";
    }

    void open(const CtxOptions& opts) override {
        sim_ = startMockLlmServer({
            .mode         = MockLlmMode::LongReply,
            .streamChunks = opts.chunks,
            .replyBytes   = opts.replyBytes,
            .chunkDelayMs = opts.chunkDelayMs,
            .loopSteps    = opts.loopSteps,
        });
        tmpDir_ = createBenchTempDir(
            "bench_" + std::string{withTui_ ? "tui_channel_server" : "stdio_channel_server"}
        );
        phases_.mark("process_base", "仅 mock LLM 服务; agent/客户端未构建");

        initAgent(opts);
        initClient(opts);
        initRuntime(opts);
    }

    void warmup(const CtxOptions& opts) override {
        const auto before = observation_->snapshot();
        sendText("hello");
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::milliseconds(opts.stepTimeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snap = observation_->snapshot();
            if (snap.turnResults > before.turnResults
                && snap.contextStatsSeq > before.contextStatsSeq) {
                phases_.mark("warmup_turn_done", "首轮流式对话完成");
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        throw std::runtime_error(
            fmt::format("{} 预热轮超时 ({} ms)", mode(), opts.stepTimeoutMs)
        );
    }

    bool sendTurn(const CtxOptions& opts, size_t index) override {
        if (!runtime_ || !observing_ || !observing_->alive()) {
            return false;
        }
        const auto snap = observation_->snapshot();
        stepBase_       = snap.usageSteps;
        turnBase_       = snap.turnResults;
        deltaBase_      = snap.deltaEvents;
        sendText(makeCtxProbeText(index, opts.msgBytes));
        return true;
    }

    CtxStepWait waitStep(const CtxOptions& opts) override {
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::milliseconds(opts.stepTimeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto snap = observation_->snapshot();
            if (snap.usageSteps > stepBase_ || snap.turnResults > turnBase_) {
                CtxStepWait out;
                out.ok        = true;
                out.stepDone  = snap.usageSteps > stepBase_;
                out.turnEnded = snap.turnResults > turnBase_;
                if (out.stepDone && snap.deltaEvents <= deltaBase_) {
                    std::cerr << fmt::format(
                        "  {} 第 {} 步没有收到流式增量 (delta={})\n",
                        mode(),
                        snap.usageSteps,
                        snap.deltaEvents
                    ) << std::endl;
                }
                stepBase_  = snap.usageSteps;
                turnBase_  = snap.turnResults;
                deltaBase_ = snap.deltaEvents;
                return out;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const auto snap = observation_->snapshot();
        std::cerr << fmt::format(
            "  {} 等待下一步超时 ({} ms): usageSteps {} → {}, turnResults {} → {}, "
            "contextStatsSeq {}, 活上下文 {}, 累计消耗 {}\n",
            mode(),
            opts.stepTimeoutMs,
            stepBase_,
            snap.usageSteps,
            turnBase_,
            snap.turnResults,
            snap.contextStatsSeq,
            snap.contextTokens,
            snap.totalTokens
        ) << std::endl;
        return {};
    }

    CtxStats readStats() override {
        CtxStats stats;
        const auto obs       = observation_->snapshot();
        stats.valid          = obs.contextStatsSeq > 0;
        stats.contextTokens  = static_cast<size_t>(obs.contextTokens);
        stats.maxContextTokens = static_cast<size_t>(obs.maxContextTokens);
        stats.cumulativeTokens = obs.totalTokens;
        stats.deltaEvents    = obs.deltaEvents;
        stats.deltaBytes     = obs.deltaBytes;
        stats.compactions    = sim_.compactCount ? sim_.compactCount->load() : 0;
        if (withTui_ && tui_) {
            const auto fs      = tui_->frameStats();
            stats.frames       = fs.frames;
            stats.frameRenderMs = fs.totalRenderMs;
        }
        return stats;
    }

    void fillDetail(CtxStats& stats) override {
        // agent 侧的展示窗口与 LLM 上下文规模: 在 io 线程上读
        std::promise<void> p;
        asio::post(*agent_->ioCtx, [&]() {
            if (auto sess = agent_->agentContext->getSession(sessionId_)) {
                stats.viewCount = sess->viewWindow().size();
                stats.viewBytes = estimateViewMessagesBytes(sess->viewWindow());
                stats.llmCount  = sess->messagesCount();
                stats.llmBytes  = sess->llmMessagesJsonText().size();
            }
            p.set_value();
        });
        p.get_future().wait();

        if (withTui_ && tui_) {
            if (auto snap = tui_->sharedState().readSnapshot()) {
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
        return {{"self", 0}};
    }

    std::vector<LogicalMemRow> logicalRows(const CtxSide& /*side*/) override {
        std::vector<LogicalMemRow> rows;
        std::promise<void>         p;
        asio::post(*agent_->ioCtx, [&]() {
            auto agentRows = collectAgentLogicalMem(
                agent_->agentContext,
                AgentLogicalOptions{true, {sessionId_}}
            );
            rows.insert(rows.end(), agentRows.begin(), agentRows.end());
            p.set_value();
        });
        p.get_future().wait();
        if (withTui_ && tui_) {
            if (auto snap = tui_->sharedState().readSnapshot()) {
                auto tuiRows = collectTuiLogicalMem(*snap);
                rows.insert(rows.end(), tuiRows.begin(), tuiRows.end());
            }
        }
        auto storeRows = collectStoreLogicalMem(
            agentConfig_->dataDir,
            sessionId_
        );
        rows.insert(rows.end(), storeRows.begin(), storeRows.end());
        return rows;
    }

    std::string sideNote(const CtxSide& /*side*/, const CtxStats& stats) override {
        if (withTui_) {
            return fmt::format(
                "客户端 TUI 展示副本 {} 条/{} (尾窗); 界面线程渲染",
                stats.clientMsgs,
                fmtSize(stats.clientBytes)
            );
        }
        return "stdio 客户端 (逐字输出写入丢弃设备)";
    }

    bool hasTui() const override {
        return withTui_;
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
        return agent_ && agent_->agentContext->pluginManager
                   ? agent_->agentContext->pluginManager->list().size()
                   : 0;
    }
    size_t clientPluginCount() const override {
        return pluginMgr_ ? pluginMgr_->list().size() : 0;
    }

    MemPhaseTracker* phaseTracker(const std::string& side) override {
        return side == "self" ? &phases_ : nullptr;
    }

    void close() override {
        if (closed_) {
            return;
        }
        closed_ = true;

        if (withTui_ && tui_) {
            tui_->stop();
        }
        if (capture_) {
            capture_->restore();
            capture_.reset();
        }
        const bool runtimeReady = runtime_ != nullptr;
        if (runtime_) {
            runtime_->stop();
            for (int i = 0; i < 500 && !runtimeStopped_.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (clientWork_) {
            clientWork_->reset();
        }
        clientCtx_.stop();
        if (clientThread_.joinable()) {
            clientThread_.join();
        }
        if (runtimeReady) {
            if (host_) {
                host_->unmountRoot("root");
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
        }
        if (agentWork_) {
            agentWork_->reset();
        }
        if (agent_) {
            agent_->ioCtx->stop();
        }
        if (agentThread_.joinable()) {
            agentThread_.join();
        }
        // 收尾顺序: TUI 与两端传输都绑定在 clientCtx / agent->ioCtx 上, 必须在两个
        // io_context 析构之前释放 (asio 的 channel 析构要访问所属 io_context 的服务)
        tui_.reset();
        stdio_.reset();
        pluginMgr_.reset();
        observing_.reset();
        observation_.reset();
        runtime_.reset();
        host_.reset();
        agent_.reset();
        agentConfig_.reset();
        sim_.stop();
        if (!tmpDir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(tmpDir_, ec);
        }
    }

private:

    void initAgent(const CtxOptions& opts) {
        agentConfig_                     = std::make_shared<agent::AgentConfig>();
        agentConfig_->dataDir            = (tmpDir_ / "data").string();
        agentConfig_->workDir            = tmpDir_.string();
        agentConfig_->permissionMode     = agent::PermissionMode::Pass;
        agentConfig_->enableSessionStore = opts.useStore;
        agentConfig_->enableSubagent     = false;
        agentConfig_->enableWorktree     = false;
        // 关闭单条输入超长卸载: 每轮正文要完整进上下文, 否则上下文 token 对不上
        agentConfig_->userInputSummaryLimitLength = 0;

        agent::ModelConfig mc;
        mc.name                 = "bench-sim";
        mc.type                 = "openai";
        mc.baseUrl              = fmt::format("http://127.0.0.1:{}/v1", sim_.port);
        mc.apiKey               = "EMPTY";
        mc.modelName            = "bench-sim";
        mc.modelContextMaxToken = opts.modelMax;
        // 思考文本进请求体与 token 估算 (4 KB 输出里思考占 90%)
        mc.sendThinking         = true;
        agentConfig_->model     = mc;
        agentConfig_->availableModels[mc.name] = mc;
        agentConfig_->currentModelName         = mc.name;
        if (opts.usePlugins) {
            agentConfig_->plugins = bench5PluginConfigs();
        }

        agent_ = std::make_shared<agent::CodeAgent>(agentConfig_);
        agentWork_.emplace(asio::make_work_guard(*agent_->ioCtx));
        agentThread_ = std::thread([agent = agent_]() {
            agent->ioCtx->run();
        });
        agentThreadGuard_.thread      = &agentThread_;
        agentThreadGuard_.beforeJoin  = [this]() {
            if (agentWork_) {
                agentWork_->reset();
            }
            if (agent_) {
                agent_->ioCtx->stop();
            }
        };
        phases_.mark("agent_constructed", "CodeAgent + io_context 线程已创建");

        // 主程序容器: 插件只加载一次, 压缩经它起子代理 (没有它只能硬截断)
        host_ = agent::AgentHost::create({
            .ioCtx        = agent_->ioCtx,
            .pluginList   = agentConfig_->plugins,
            .primaryAgent = agent_->agentContext,
        });
    }

    void initClient(const CtxOptions& opts) {
        clientWork_.emplace(asio::make_work_guard(clientCtx_));
        const auto clientEx = clientCtx_.get_executor();
        sessionId_          = generateBenchSessionId();
        observation_        = std::make_shared<CtxObservation>();

        pluginMgr_ = std::make_shared<agentxx::plugin::ClientPluginManager>(clientEx);
        pluginMgr_->setSessionId(sessionId_);
        pluginMgr_->setDataDir((tmpDir_ / "data").string());

        if (withTui_) {
            tui_ = std::make_shared<agentxx::client::TUIClientAgentIO>(
                clientEx,
                sessionId_,
                agentxx::client::TUITheme::darkTheme()
            );
            tui_->setDataDir((tmpDir_ / "data").string());
            tui_->setWorkDir(tmpDir_.string());
            pluginMgr_->setUiAdapter(std::make_shared<agentxx::client::TuiPluginAdapter>(tui_));
            agentxx::plugin::registerBuiltinToolRows(*pluginMgr_);
            tui_->setPluginManager(pluginMgr_);
            tui_->setEventSink(pluginMgr_);

            // TUI 绘制到 fd 1: 本次只看内存/帧统计, 输出直接丢弃
            capture_ = std::make_unique<StdoutCapture>(false, "");
            tui_->start();
            const bool firstFrameOk = waitTuiFrames(tui_, 1, 5000);
            phases_.mark(
                "tui_started",
                fmt::format("FTXUI 界面线程启动, 首帧{}", firstFrameOk ? "已渲染" : "超时")
            );

            loadClientPlugins(clientEx, opts);
        } else {
            stdio_ = std::make_shared<agentxx::client::StdIOClientAgentIO>();
            stdio_->setSessionId(sessionId_);
            pluginMgr_->setUiAdapter(std::make_shared<agentxx::client::CliPluginAdapter>(stdio_));
            agentxx::plugin::registerBuiltinToolRows(*pluginMgr_);
            stdio_->setEventSink(pluginMgr_);

            loadClientPlugins(clientEx, opts);
            // stdio 端点把流式正文与消息写到 std::cout: 驱动期间输出丢弃
            capture_ = std::make_unique<StdoutCapture>(false, "");
            phases_.mark("client_endpoint_ready", "stdio 协议端点已建立");
        }
    }

    void loadClientPlugins(const asio::any_io_executor& clientEx, const CtxOptions& opts) {
        if (!opts.usePlugins) {
            return;
        }
        if (agentConfig_->plugins.empty()) {
            return;
        }
        std::atomic<bool> pluginsLoaded{false};
        asio::co_spawn(
            clientEx,
            [this, &pluginsLoaded]() -> asio::awaitable<void> {
                co_await pluginMgr_->loadConfiguredClientPlugins(agentConfig_->plugins);
                pluginsLoaded.store(true);
                co_return;
            },
            asio::detached
        );
        while (!pluginsLoaded.load()) {
            clientCtx_.poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void initRuntime(const CtxOptions& opts) {
        agent::LocalHostRuntime::Config rtCfg;
        rtCfg.host                  = host_;
        rtCfg.sessionId             = sessionId_;
        rtCfg.clientExecutor        = clientCtx_.get_executor();
        rtCfg.initialSyncTailCount  = withTui_ ? 100 : 0;
        rtCfg.historyTail           = withTui_ ? 100 : 0;
        rtCfg.language              = "en";
        rtCfg.autoRequestComponents = withTui_;
        rtCfg.onServerReady         = [this]() {
            serverReady_.store(true);
        };
        rtCfg.onStopped = [this]() {
            runtimeStopped_.store(true);
        };
        auto clientIO = withTui_ ? std::static_pointer_cast<agent::ClientAgentIOBase>(tui_)
                                 : std::static_pointer_cast<agent::ClientAgentIOBase>(stdio_);
        runtime_ = agent::LocalHostRuntime::create(agent_, clientIO, std::move(rtCfg));
        if (!runtime_) {
            throw std::runtime_error(fmt::format("{}: LocalHostRuntime::create failed", mode()));
        }
        // 运行壳建好传输对后, 在客户端一侧再包一层观测
        observing_ = std::make_shared<CtxObservingTransport>(clientIO->transport(), observation_);
        clientIO->setTransport(observing_);

        runtime_->start();
        clientThread_ = std::thread([this]() {
            clientCtx_.run();
        });
        clientThreadGuard_.thread = &clientThread_;
        clientThreadGuard_.beforeJoin = [this]() {
            if (clientWork_) {
                clientWork_->reset();
            }
            clientCtx_.stop();
        };
        for (int i = 0; i < 12000 && !serverReady_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!serverReady_.load()) {
            throw std::runtime_error(fmt::format("{}: server ready timeout", mode()));
        }
        phases_.mark(
            "agent_init_done",
            fmt::format("AgentHost + agent init + {} 插件挂载完成", opts.usePlugins ? 5 : 0)
        );
        // 等运行壳发完 hello + session_focus, 并收到首批推送
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            if (observation_->snapshot().recvs > 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    void sendText(const std::string& text) {
        if (withTui_) {
            sendOnEndpoint(tui_, sessionId_, text);
        } else {
            sendOnEndpoint(stdio_, sessionId_, text);
        }
    }

    bool withTui_ = false;

    MockLlmServer         sim_;
    std::filesystem::path tmpDir_;
    MemPhaseTracker       phases_{0, "self"};

    std::shared_ptr<agent::AgentConfig> agentConfig_;
    std::shared_ptr<agent::CodeAgent>   agent_;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> agentWork_;
    std::thread     agentThread_;
    ThreadExitGuard agentThreadGuard_;

    std::shared_ptr<agent::AgentHost> host_;

    asio::io_context clientCtx_;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> clientWork_;
    std::string                                       sessionId_;
    std::shared_ptr<agentxx::client::TUIClientAgentIO>   tui_;
    std::shared_ptr<agentxx::client::StdIOClientAgentIO> stdio_;
    std::shared_ptr<agentxx::plugin::ClientPluginManager> pluginMgr_;
    std::unique_ptr<StdoutCapture>                        capture_;
    std::shared_ptr<CtxObservation>                       observation_;
    std::shared_ptr<CtxObservingTransport>                observing_;
    std::shared_ptr<agent::LocalHostRuntime>              runtime_;
    std::thread                                           clientThread_;
    ThreadExitGuard                                       clientThreadGuard_;

    std::atomic<bool> serverReady_{false};
    std::atomic<bool> runtimeStopped_{false};

    uint64_t stepBase_  = 0;
    uint64_t turnBase_  = 0;
    uint64_t deltaBase_ = 0;

    bool closed_ = false;
};

#endif // AGENTXX_BUILD_CLIENT

// ---------------------------------------------------------------------------
// FFI 形态: dlopen libagentxx_shared + C ABI
// ---------------------------------------------------------------------------

#if XX_IS_WIN_D
using FfiHandleNative = HMODULE;
#else
using FfiHandleNative = void*;
#endif

/// dlopen 的 FFI 动态库与导出符号 (全部按导出面白名单解析)
struct FfiLib {
#if XX_IS_WIN_D
    HMODULE handle = nullptr;
#else
    void* handle = nullptr;
#endif
    decltype(&::agentxx_ffi_malloc)           fnMalloc       = nullptr;
    decltype(&::agentxx_ffi_free)             fnFree         = nullptr;
    void(AGENTXX_FFI_CALL* fnStringFree)(AgentxxString*) = nullptr;
    decltype(&::agentxx_ffi_strdup_n)         fnStrdup       = nullptr;
    decltype(&::agentxx_ffi_api_version)      fnApiVersion   = nullptr;
    decltype(&::agentxx_ffi_library_version)  fnLibVersion   = nullptr;
    decltype(&::agentxx_ffi_strerror)         fnStrError     = nullptr;
    decltype(&::agentxx_ffi_get_capabilities) fnCapabilities = nullptr;
    decltype(&::agentxx_ffi_create)           fnCreate       = nullptr;
    decltype(&::agentxx_ffi_start)            fnStart        = nullptr;
    decltype(&::agentxx_ffi_stop)             fnStop         = nullptr;
    decltype(&::agentxx_ffi_destroy)          fnDestroy      = nullptr;
    decltype(&::agentxx_ffi_call)             fnCall         = nullptr;
    decltype(&::agentxx_ffi_call_cancel)      fnCallCancel   = nullptr;
    decltype(&::agentxx_ffi_drain_logs)       fnDrainLogs    = nullptr;
    decltype(&::agentxx_ffi_cli_exec)         fnCliExec      = nullptr;
    decltype(&::agentxx_ffi_input_send)       fnInputSend    = nullptr;
    decltype(&::agentxx_ffi_host_tool_respond) fnHostToolRespond = nullptr;
    decltype(&::agentxx_ffi_client_ui_snapshot)     fnUiSnapshot     = nullptr;
    decltype(&::agentxx_ffi_client_ui_content)      fnUiContent      = nullptr;
    decltype(&::agentxx_ffi_client_ui_request)      fnUiRequest      = nullptr;
    decltype(&::agentxx_ffi_client_ui_action)       fnUiAction       = nullptr;
    decltype(&::agentxx_ffi_client_ui_command)      fnUiCommand      = nullptr;
    decltype(&::agentxx_ffi_client_ui_keybind)      fnUiKeybind      = nullptr;
    decltype(&::agentxx_ffi_client_ui_tool_row)     fnUiToolRow      = nullptr;
    decltype(&::agentxx_ffi_client_ui_region)       fnUiRegion       = nullptr;
    decltype(&::agentxx_ffi_client_ui_client_state) fnUiClientState  = nullptr;
    decltype(&::agentxx_ffi_client_ui_activate)     fnUiActivate     = nullptr;
    decltype(&::agentxx_ffi_client_ui_deactivate)   fnUiDeactivate   = nullptr;
    decltype(&::agentxx_ffi_client_ui_update_scope) fnUiUpdateScope  = nullptr;
    decltype(&::agentxx_ffi_client_ui_set_selected) fnUiSetSelected  = nullptr;
    decltype(&::agentxx_ffi_client_ui_set_route)    fnUiSetRoute     = nullptr;
    decltype(&::agentxx_ffi_client_ui_registrations) fnUiRegistrations = nullptr;

    FfiLib() = default;
    ~FfiLib() {
        close();
    }
    FfiLib(const FfiLib&)            = delete;
    FfiLib& operator=(const FfiLib&) = delete;

    bool load(const std::string& path);
    void close();

    void freeString(AgentxxString& s) const {
        if (s.data != nullptr && fnStringFree != nullptr) {
            fnStringFree(&s);
        }
        s.data = nullptr;
        s.size = 0;
    }
};

bool FfiLib::load(const std::string& path) {
#if XX_IS_WIN_D
    handle = ::LoadLibraryA(path.c_str());
    if (handle == nullptr) {
        std::cout << "  [resource][ffi] LoadLibrary failed: " << ::GetLastError() << std::endl;
        return false;
    }
#define BENCH_FFI_RESOLVE(field, sym) \
    field = reinterpret_cast<decltype(field)>(::GetProcAddress(handle, sym))
#else
    handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        std::cout << "  [resource][ffi] dlopen failed: " << dlerror() << std::endl;
        return false;
    }
#define BENCH_FFI_RESOLVE(field, sym) field = reinterpret_cast<decltype(field)>(dlsym(handle, sym))
#endif
    BENCH_FFI_RESOLVE(fnMalloc, "agentxx_ffi_malloc");
    BENCH_FFI_RESOLVE(fnFree, "agentxx_ffi_free");
    BENCH_FFI_RESOLVE(fnStringFree, "agentxx_ffi_string_free");
    BENCH_FFI_RESOLVE(fnStrdup, "agentxx_ffi_strdup_n");
    BENCH_FFI_RESOLVE(fnApiVersion, "agentxx_ffi_api_version");
    BENCH_FFI_RESOLVE(fnLibVersion, "agentxx_ffi_library_version");
    BENCH_FFI_RESOLVE(fnStrError, "agentxx_ffi_strerror");
    BENCH_FFI_RESOLVE(fnCapabilities, "agentxx_ffi_get_capabilities");
    BENCH_FFI_RESOLVE(fnCreate, "agentxx_ffi_create");
    BENCH_FFI_RESOLVE(fnStart, "agentxx_ffi_start");
    BENCH_FFI_RESOLVE(fnStop, "agentxx_ffi_stop");
    BENCH_FFI_RESOLVE(fnDestroy, "agentxx_ffi_destroy");
    BENCH_FFI_RESOLVE(fnCall, "agentxx_ffi_call");
    BENCH_FFI_RESOLVE(fnCallCancel, "agentxx_ffi_call_cancel");
    BENCH_FFI_RESOLVE(fnDrainLogs, "agentxx_ffi_drain_logs");
    BENCH_FFI_RESOLVE(fnCliExec, "agentxx_ffi_cli_exec");
    BENCH_FFI_RESOLVE(fnInputSend, "agentxx_ffi_input_send");
    BENCH_FFI_RESOLVE(fnHostToolRespond, "agentxx_ffi_host_tool_respond");
    BENCH_FFI_RESOLVE(fnUiSnapshot, "agentxx_ffi_client_ui_snapshot");
    BENCH_FFI_RESOLVE(fnUiContent, "agentxx_ffi_client_ui_content");
    BENCH_FFI_RESOLVE(fnUiRequest, "agentxx_ffi_client_ui_request");
    BENCH_FFI_RESOLVE(fnUiAction, "agentxx_ffi_client_ui_action");
    BENCH_FFI_RESOLVE(fnUiCommand, "agentxx_ffi_client_ui_command");
    BENCH_FFI_RESOLVE(fnUiKeybind, "agentxx_ffi_client_ui_keybind");
    BENCH_FFI_RESOLVE(fnUiToolRow, "agentxx_ffi_client_ui_tool_row");
    BENCH_FFI_RESOLVE(fnUiRegion, "agentxx_ffi_client_ui_region");
    BENCH_FFI_RESOLVE(fnUiClientState, "agentxx_ffi_client_ui_client_state");
    BENCH_FFI_RESOLVE(fnUiActivate, "agentxx_ffi_client_ui_activate");
    BENCH_FFI_RESOLVE(fnUiDeactivate, "agentxx_ffi_client_ui_deactivate");
    BENCH_FFI_RESOLVE(fnUiUpdateScope, "agentxx_ffi_client_ui_update_scope");
    BENCH_FFI_RESOLVE(fnUiSetSelected, "agentxx_ffi_client_ui_set_selected");
    BENCH_FFI_RESOLVE(fnUiSetRoute, "agentxx_ffi_client_ui_set_route");
    BENCH_FFI_RESOLVE(fnUiRegistrations, "agentxx_ffi_client_ui_registrations");
#undef BENCH_FFI_RESOLVE

    std::vector<std::string> missing;
    const auto               need = [&missing](const void* fn, const char* name) {
        if (fn == nullptr) {
            missing.emplace_back(name);
        }
    };
    need(reinterpret_cast<const void*>(fnMalloc), "agentxx_ffi_malloc");
    need(reinterpret_cast<const void*>(fnFree), "agentxx_ffi_free");
    need(reinterpret_cast<const void*>(fnStringFree), "agentxx_ffi_string_free");
    need(reinterpret_cast<const void*>(fnStrdup), "agentxx_ffi_strdup_n");
    need(reinterpret_cast<const void*>(fnApiVersion), "agentxx_ffi_api_version");
    need(reinterpret_cast<const void*>(fnLibVersion), "agentxx_ffi_library_version");
    need(reinterpret_cast<const void*>(fnStrError), "agentxx_ffi_strerror");
    need(reinterpret_cast<const void*>(fnCapabilities), "agentxx_ffi_get_capabilities");
    need(reinterpret_cast<const void*>(fnCreate), "agentxx_ffi_create");
    need(reinterpret_cast<const void*>(fnStart), "agentxx_ffi_start");
    need(reinterpret_cast<const void*>(fnStop), "agentxx_ffi_stop");
    need(reinterpret_cast<const void*>(fnDestroy), "agentxx_ffi_destroy");
    need(reinterpret_cast<const void*>(fnCall), "agentxx_ffi_call");
    need(reinterpret_cast<const void*>(fnCallCancel), "agentxx_ffi_call_cancel");
    need(reinterpret_cast<const void*>(fnDrainLogs), "agentxx_ffi_drain_logs");
    need(reinterpret_cast<const void*>(fnCliExec), "agentxx_ffi_cli_exec");
    need(reinterpret_cast<const void*>(fnInputSend), "agentxx_ffi_input_send");
    need(reinterpret_cast<const void*>(fnHostToolRespond), "agentxx_ffi_host_tool_respond");
    need(reinterpret_cast<const void*>(fnUiSnapshot), "agentxx_ffi_client_ui_snapshot");
    need(reinterpret_cast<const void*>(fnUiContent), "agentxx_ffi_client_ui_content");
    need(reinterpret_cast<const void*>(fnUiRequest), "agentxx_ffi_client_ui_request");
    need(reinterpret_cast<const void*>(fnUiAction), "agentxx_ffi_client_ui_action");
    need(reinterpret_cast<const void*>(fnUiCommand), "agentxx_ffi_client_ui_command");
    need(reinterpret_cast<const void*>(fnUiKeybind), "agentxx_ffi_client_ui_keybind");
    need(reinterpret_cast<const void*>(fnUiToolRow), "agentxx_ffi_client_ui_tool_row");
    need(reinterpret_cast<const void*>(fnUiRegion), "agentxx_ffi_client_ui_region");
    need(reinterpret_cast<const void*>(fnUiClientState), "agentxx_ffi_client_ui_client_state");
    need(reinterpret_cast<const void*>(fnUiActivate), "agentxx_ffi_client_ui_activate");
    need(reinterpret_cast<const void*>(fnUiDeactivate), "agentxx_ffi_client_ui_deactivate");
    need(reinterpret_cast<const void*>(fnUiUpdateScope), "agentxx_ffi_client_ui_update_scope");
    need(reinterpret_cast<const void*>(fnUiSetSelected), "agentxx_ffi_client_ui_set_selected");
    need(reinterpret_cast<const void*>(fnUiSetRoute), "agentxx_ffi_client_ui_set_route");
    need(reinterpret_cast<const void*>(fnUiRegistrations), "agentxx_ffi_client_ui_registrations");
    if (!missing.empty()) {
        std::cout << "  [resource][ffi] missing exported symbol(s):";
        for (const auto& name : missing) {
            std::cout << ' ' << name;
        }
        std::cout << std::endl;
        close();
        return false;
    }
    return true;
}

void FfiLib::close() {
    if (handle == nullptr) {
        return;
    }
#if XX_IS_WIN_D
    ::FreeLibrary(handle);
#else
    dlclose(handle);
#endif
    handle = nullptr;
}

/// FFI 事件接收: 回调里立即释放 payload, 只留下驱动需要的计数与应答
struct FfiEvents {
    void(AGENTXX_FFI_CALL* memFree)(const void*) = nullptr;

    std::mutex              mutex;
    std::condition_variable cv;

    bool   ready          = false;
    bool   stopped        = false;
    size_t turnEnd        = 0;
    size_t contextStatsSeq = 0;
    size_t usageSteps      = 0; ///< 累计用量变化的次数 (一次 assistant 响应一步)
    uint64_t lastStepTotal = 0; ///< 上一条 context_stats 的累计用量 (判定一步完成)
    std::string sessionId;

    // 最近一条 context_stats
    uint64_t contextTokens    = 0;
    uint64_t maxContextTokens = 0;
    uint64_t totalTokens      = 0;

    std::atomic<size_t> deltaEvents{0};
    std::atomic<size_t> deltaBytes{0};

    /// 应答: requestId → (ok, error.name, result JSON 文本)
    struct Reply {
        bool        ok = false;
        std::string errorName;
        std::string errorMessage;
        std::string resultJson;
    };
    std::map<uint64_t, Reply> replies;

    AgentxxFFICallbacks callbacks() {
        AgentxxFFICallbacks cb{};
        cb.struct_size = sizeof(AgentxxFFICallbacks);
        cb.reserved    = 0;
        cb.on_event    = &FfiEvents::onEvent;
        cb.user_data   = this;
        return cb;
    }

    bool waitReady(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this]() {
            return ready;
        });
    }

    bool waitStopped(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this]() {
            return stopped;
        });
    }

    bool waitTurnAndStats(
        size_t                    turnBase,
        size_t                    statsBase,
        std::chrono::milliseconds timeout
    ) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this, turnBase, statsBase]() {
            return turnEnd > turnBase && contextStatsSeq > statsBase;
        });
    }

    /// 等下一步 (usageSteps 推进) 或轮次结束 (turnEnd 推进); 超时返回 false
    /// - 命中时把 stepBase / turnBase 更新为本次看到的计数 (与 stepDone / turnEnded 一致)
    bool waitStep(
        size_t&                   stepBase,
        size_t&                   turnBase,
        std::chrono::milliseconds timeout,
        bool&                     stepDone,
        bool&                     turnEnded
    ) {
        std::unique_lock<std::mutex> lock(mutex);
        const bool                   hit = cv.wait_for(lock, timeout, [&]() {
            return usageSteps > stepBase || turnEnd > turnBase;
        });
        if (!hit) {
            return false;
        }
        stepDone  = usageSteps > stepBase;
        turnEnded = turnEnd > turnBase;
        stepBase  = usageSteps;
        turnBase  = turnEnd;
        return true;
    }

    bool waitReply(uint64_t requestId, std::chrono::milliseconds timeout, Reply& out) {
        std::unique_lock<std::mutex> lock(mutex);
        const bool                   hit = cv.wait_for(lock, timeout, [this, requestId]() {
            return replies.find(requestId) != replies.end();
        });
        if (!hit) {
            return false;
        }
        out = std::move(replies[requestId]);
        replies.erase(requestId);
        return true;
    }

    size_t turnEndCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return turnEnd;
    }

    size_t contextStatsCount() {
        std::lock_guard<std::mutex> lock(mutex);
        return contextStatsSeq;
    }

    struct Snapshot {
        size_t   contextTokens    = 0;
        size_t   maxContextTokens = 0;
        uint64_t totalTokens      = 0;
        size_t   turns            = 0;
        size_t   statsSeq         = 0;
        size_t   usageSteps       = 0;
    };
    Snapshot snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        Snapshot s;
        s.contextTokens    = static_cast<size_t>(contextTokens);
        s.maxContextTokens = static_cast<size_t>(maxContextTokens);
        s.totalTokens      = totalTokens;
        s.turns            = turnEnd;
        s.statsSeq         = contextStatsSeq;
        s.usageSteps       = usageSteps;
        return s;
    }

    static void AGENTXX_FFI_CALL onEvent(int32_t type, AgentxxString* payload, void* ud);
};

void AGENTXX_FFI_CALL FfiEvents::onEvent(
    int32_t        type,
    AgentxxString* payload,
    void*          ud
) {
    auto* ev = static_cast<FfiEvents*>(ud);
    if (ev == nullptr) {
        return;
    }
    std::string_view text{};
    if (payload != nullptr && payload->data != nullptr) {
        text = std::string_view{payload->data, static_cast<size_t>(payload->size)};
    }

    if (type == AGENTXX_FFI_EVENT_DELTA || type == AGENTXX_FFI_EVENT_DELTA_TEXT_BATCH) {
        ev->deltaEvents.fetch_add(1, std::memory_order_relaxed);
        ev->deltaBytes.fetch_add(text.size(), std::memory_order_relaxed);
    } else if (type == AGENTXX_FFI_EVENT_RESULT) {
        uint64_t requestId = 0;
        bool     ok        = false;
        Reply    reply;
        try {
            auto j = neograph::json::parse(text);
            requestId = j.value("requestId", uint64_t{0});
            ok        = j.value("ok", false);
            if (ok) {
                if (j.contains("result")) {
                    reply.resultJson = j.at("result").dump();
                }
            } else if (j.contains("error")) {
                const auto err     = j.at("error");
                reply.errorName    = err.value("name", std::string{});
                reply.errorMessage = err.value("message", std::string{});
            }
        } catch (...) {
        }
        reply.ok = ok;
        {
            std::lock_guard<std::mutex> lock(ev->mutex);
            ev->replies[requestId] = std::move(reply);
        }
        ev->cv.notify_all();
    } else if (type == AGENTXX_FFI_EVENT_READY) {
        std::string sid;
        try {
            auto j = neograph::json::parse(text);
            sid    = j.value("sessionId", std::string{});
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> lock(ev->mutex);
            ev->ready = true;
            if (!sid.empty()) {
                ev->sessionId = std::move(sid);
            }
        }
        ev->cv.notify_all();
    } else if (type == AGENTXX_FFI_EVENT_STOPPED) {
        {
            std::lock_guard<std::mutex> lock(ev->mutex);
            ev->stopped = true;
        }
        ev->cv.notify_all();
    } else if (type == AGENTXX_FFI_EVENT_TURN_END) {
        {
            std::lock_guard<std::mutex> lock(ev->mutex);
            ++ev->turnEnd;
        }
        ev->cv.notify_all();
    } else if (type == AGENTXX_FFI_EVENT_CONTEXT_STATISTICS) {
        try {
            auto        j     = neograph::json::parse(text);
            const auto  ctx   = j.value("contextTokens", uint64_t{0});
            const auto  maxc  = j.value("maxContextTokens", uint64_t{0});
            const auto  total = j.value("totalTokens", uint64_t{0});
            {
                std::lock_guard<std::mutex> lock(ev->mutex);
                ++ev->contextStatsSeq;
                ev->contextTokens    = ctx;
                ev->maxContextTokens = maxc;
                ev->totalTokens      = total;
                // 累计用量变化 = 又完成了一步 assistant 响应
                if (total != ev->lastStepTotal) {
                    ev->lastStepTotal = total;
                    ++ev->usageSteps;
                }
            }
            ev->cv.notify_all();
        } catch (...) {
        }
    }

    if (ev->memFree != nullptr) {
        ev->memFree(payload);
    }
}

/// 一次 FFI 句柄: 提交 + 等应答 + 停止/销毁
class FfiHandle {
public:
    FfiHandle(const FfiLib& lib, FfiEvents& events) :
        lib_(lib),
        events_(events) {}

    ~FfiHandle() {
        destroy();
    }

    FfiHandle(const FfiHandle&)            = delete;
    FfiHandle& operator=(const FfiHandle&) = delete;

    bool open(
        const std::string&        cfgJson,
        const std::string&        modelJson,
        std::chrono::milliseconds readyTimeout = std::chrono::seconds{60}
    ) {
        events_.memFree = lib_.fnFree;

        AgentxxStringView   cfgSv{cfgJson.data(), static_cast<uint64_t>(cfgJson.size())};
        AgentxxStringView   modelSv{modelJson.data(), static_cast<uint64_t>(modelJson.size())};
        AgentxxFFICallbacks cb = events_.callbacks();

        AgentxxString log{nullptr, 0};
        handle_ = lib_.fnCreate(&cfgSv, &modelSv, &cb, &log);
        noteLog(log);
        if (handle_ == nullptr) {
            return false;
        }
        AgentxxString startLog{nullptr, 0};
        const int32_t rc = lib_.fnStart(handle_, &startLog);
        noteLog(startLog);
        if (rc != AGENTXX_FFI_OK) {
            lastError_ = fmt::format("start failed: code {} ({})", rc, lastError_);
            return false;
        }
        if (!events_.waitReady(readyTimeout)) {
            lastError_ = "EVENT_READY timeout";
            return false;
        }
        return true;
    }

    bool callOp(
        std::string_view          op,
        const neograph::json&     args,
        FfiEvents::Reply&         reply,
        std::chrono::milliseconds timeout = std::chrono::seconds{60}
    ) {
        const std::string reqJson = fmt::format(
            "{{\"op\":\"{}\",\"args\":{}}}",
            op,
            args.dump()
        );
        AgentxxStringView reqSv{reqJson.data(), static_cast<uint64_t>(reqJson.size())};
        uint64_t          requestId = 0;
        AgentxxString     log{nullptr, 0};
        const int32_t     rc = lib_.fnCall(handle_, &reqSv, &requestId, &log);
        noteLog(log);
        if (rc != AGENTXX_FFI_OK || requestId == 0) {
            lastError_ = fmt::format("{}: submit failed: code {}", op, rc);
            return false;
        }
        if (!events_.waitReply(requestId, timeout, reply)) {
            lastError_ = fmt::format("{}: EVENT_RESULT timeout (requestId={})", op, requestId);
            return false;
        }
        return true;
    }

    bool close(std::chrono::milliseconds timeout = std::chrono::seconds{120}) {
        if (handle_ == nullptr) {
            return true;
        }
        AgentxxString log{nullptr, 0};
        const int32_t rc = lib_.fnStop(handle_, &log);
        noteLog(log);
        if (rc != AGENTXX_FFI_OK) {
            lastError_ = fmt::format("stop failed: code {}", rc);
            return false;
        }
        return events_.waitStopped(timeout);
    }

    void destroy() {
        if (handle_ == nullptr) {
            return;
        }
        AgentxxString log{nullptr, 0};
        const int32_t rc = lib_.fnDestroy(handle_, &log);
        noteLog(log);
        if (rc == AGENTXX_FFI_OK) {
            handle_ = nullptr;
        } else {
            XX_LOGW("[resource][ffi] destroy failed: code {}", rc);
        }
    }

    const std::string& lastError() const {
        return lastError_;
    }

private:
    void noteLog(AgentxxString& log) {
        if (log.data == nullptr) {
            return;
        }
        lastError_.assign(log.data, static_cast<size_t>(log.size));
        lib_.freeString(log);
    }

    const FfiLib&      lib_;
    FfiEvents&         events_;
    AgentxxFFIAgent*   handle_ = nullptr;
    std::string        lastError_;
};

/// FFI 形态 (mode `ffi`): 基准进程内嵌 libagentxx_shared, C ABI 驱动
class FfiCtxShape : public CtxShape {
public:
    std::string mode() const override {
        return "ffi";
    }

    void open(const CtxOptions& opts) override {
        usePlugins_ = opts.usePlugins;
        libPath_    = findSharedLibPath();
        lib_        = std::make_unique<FfiLib>();
        if (!lib_->load(libPath_)) {
            throw std::runtime_error("ffi: failed to load libagentxx shared library");
        }
        if (lib_->fnApiVersion() != AGENTXX_FFI_API_VERSION) {
            throw std::runtime_error(
                fmt::format(
                    "ffi: library api version {} != header {}",
                    lib_->fnApiVersion(),
                    AGENTXX_FFI_API_VERSION
                )
            );
        }

        sim_ = startMockLlmServer({
            .mode         = MockLlmMode::LongReply,
            .streamChunks = opts.chunks,
            .replyBytes   = opts.replyBytes,
            .chunkDelayMs = opts.chunkDelayMs,
            .loopSteps    = opts.loopSteps,
        });
        tmpDir_  = createBenchTempDir("bench_ffi");
        dataDir_ = (tmpDir_ / "data").string();

        neograph::json cfgJson          = neograph::json::object();
        cfgJson["dataDir"]              = dataDir_;
        cfgJson["workDir"]              = tmpDir_.string();
        cfgJson["permissionMode"]       = "pass";
        cfgJson["enableSessionStore"]   = opts.useStore;
        cfgJson["enableSubagent"]       = false;
        cfgJson["enableWorktree"]       = false;
        neograph::json pluginsArr       = neograph::json::array();
        if (opts.usePlugins) {
            for (const auto& name : getBench5PluginNames()) {
                neograph::json p;
                p["path"]    = resolveBenchPluginDir(name);
                p["enabled"] = true;
                p["sides"]   = neograph::json::array({"agent", "client"});
                pluginsArr.push_back(std::move(p));
            }
        }
        cfgJson["plugins"] = std::move(pluginsArr);

        neograph::json modelJson;
        modelJson["name"]                 = "bench-sim";
        modelJson["type"]                 = "openai";
        modelJson["baseUrl"]              = fmt::format("http://127.0.0.1:{}/v1", sim_.port);
        modelJson["apiKey"]               = "EMPTY";
        modelJson["modelName"]            = "bench-sim";
        modelJson["modelContextMaxToken"] = opts.modelMax;
        // 思考文本进请求体与 token 估算 (4 KB 输出里思考占 90%)
        modelJson["sendThinking"]         = true;

        events_ = std::make_unique<FfiEvents>();
        handle_ = std::make_unique<FfiHandle>(*lib_, *events_);
        if (!handle_->open(cfgJson.dump(), modelJson.dump())) {
            throw std::runtime_error(fmt::format("ffi: create/start failed: {}", handle_->lastError()));
        }
        sessionId_ = events_->sessionId;
        if (sessionId_.empty()) {
            throw std::runtime_error("ffi: EVENT_READY 缺少 sessionId");
        }
        phases_.mark("ready", "FFI agent 已就绪 (动态库已加载)");
    }

    void warmup(const CtxOptions& opts) override {
        const size_t baseTurns = events_->turnEndCount();
        const size_t baseStats = events_->contextStatsCount();
        runInput("hello");
        if (!events_->waitTurnAndStats(baseTurns, baseStats, std::chrono::milliseconds(opts.stepTimeoutMs))) {
            throw std::runtime_error(fmt::format("ffi 预热轮超时 ({} ms)", opts.stepTimeoutMs));
        }
        phases_.mark("warmup_turn_done", "首轮流式对话完成");
    }

    bool sendTurn(const CtxOptions& opts, size_t index) override {
        const auto snap = events_->snapshot();
        stepBase_       = snap.usageSteps;
        turnBase_       = snap.turns;
        return runInput(makeCtxProbeText(index, opts.msgBytes));
    }

    CtxStepWait waitStep(const CtxOptions& opts) override {
        CtxStepWait out;
        out.ok = events_->waitStep(
            stepBase_,
            turnBase_,
            std::chrono::milliseconds(opts.stepTimeoutMs),
            out.stepDone,
            out.turnEnded
        );
        if (!out.ok) {
            std::cerr << fmt::format(
                "  [ffi] 等待下一步超时 ({} ms): usageSteps {} → {}, turnEnd {} → {}\n",
                opts.stepTimeoutMs,
                stepBase_,
                events_->snapshot().usageSteps,
                turnBase_,
                events_->turnEndCount()
            ) << std::endl;
            return {};
        }
        return out;
    }

    CtxStats readStats() override {
        CtxStats stats;
        const auto snap        = events_->snapshot();
        stats.valid            = snap.statsSeq > 0;
        stats.contextTokens    = snap.contextTokens;
        stats.maxContextTokens = snap.maxContextTokens;
        stats.cumulativeTokens = snap.totalTokens;
        stats.deltaEvents      = events_->deltaEvents.load();
        stats.deltaBytes       = events_->deltaBytes.load();
        stats.compactions      = sim_.compactCount ? sim_.compactCount->load() : 0;
        return stats;
    }

    void fillDetail(CtxStats& stats) override {
        // LLM 上下文规模经 context.get 的应答取 (FFI 不能直接读服务端会话)
        FfiEvents::Reply reply;
        if (handle_->callOp("context.get", neograph::json::object(), reply)
            && reply.ok) {
            size_t count = 0;
            try {
                auto j = neograph::json::parse(reply.resultJson);
                if (j.contains("messages") && j.at("messages").is_array()) {
                    count = j.at("messages").size();
                }
            } catch (...) {
            }
            stats.llmCount  = count;
            stats.llmBytes  = reply.resultJson.size();
            // FFI 只能取 LLM 上下文, 展示窗口按同一份规模近似
            stats.viewCount = count;
            stats.viewBytes = stats.llmBytes;
        }
    }

    std::vector<CtxSide> sides() const override {
        return {{"self", 0}};
    }

    std::vector<LogicalMemRow> logicalRows(const CtxSide& /*side*/) override {
        return collectStoreLogicalMem(dataDir_, sessionId_);
    }

    std::string sideNote(const CtxSide& /*side*/, const CtxStats& /*stats*/) override {
        return "FFI 嵌入 (dlopen libagentxx_shared); 展示窗口按 LLM 上下文规模近似";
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
        return usePlugins_ ? 5 : 0;
    }
    size_t clientPluginCount() const override {
        return usePlugins_ ? 4 : 0;
    }
    bool hasTui() const override {
        return false;
    }
    MemPhaseTracker* phaseTracker(const std::string& side) override {
        return side == "self" ? &phases_ : nullptr;
    }

    void close() override {
        if (closed_) {
            return;
        }
        closed_ = true;
        if (handle_) {
            handle_->close();
            handle_.reset();
        }
        if (lib_) {
            lib_->close();
            lib_.reset();
        }
        events_.reset();
        sim_.stop();
        if (!tmpDir_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(tmpDir_, ec);
        }
    }

private:
    bool runInput(const std::string& text) {
        FfiEvents::Reply reply;
        if (!handle_->callOp("input.send", neograph::json{{"text", text}}, reply)) {
            std::cerr << fmt::format("  [ffi] input.send 失败: {}\n", handle_->lastError())
                      << std::endl;
            return false;
        }
        if (!reply.ok) {
            std::cerr << fmt::format(
                "  [ffi] input.send 被拒: {} ({})\n",
                reply.errorName,
                reply.errorMessage
            ) << std::endl;
            return false;
        }
        return true;
    }

    std::string                   libPath_;
    std::filesystem::path         tmpDir_;
    std::string                   dataDir_;
    std::string                   sessionId_;
    MockLlmServer                 sim_;
    std::unique_ptr<FfiLib>       lib_;
    std::unique_ptr<FfiEvents>    events_;
    std::unique_ptr<FfiHandle>    handle_;
    MemPhaseTracker               phases_{0, "self"};
    bool                          usePlugins_ = true;
    size_t                        stepBase_   = 0;
    size_t                        turnBase_   = 0;
    bool                          closed_     = false;
};

} // namespace

// ---------------------------------------------------------------------------
// 场景入口
// ---------------------------------------------------------------------------

void benchResourceTuiChannelServer(BenchReporter& reporter) {
#ifndef AGENTXX_BUILD_CLIENT
    std::cout << "  [resource][tui_channel_server] skipped: AGENTXX_BUILD_CLIENT not enabled"
              << std::endl;
    (void)reporter;
#else
    runCtxScene("tui_channel_server", reporter, std::make_unique<ChannelCtxShape>(true));
#endif
}

void benchResourceStdioChannelServer(BenchReporter& reporter) {
#ifndef AGENTXX_BUILD_CLIENT
    std::cout << "  [resource][stdio_channel_server] skipped: AGENTXX_BUILD_CLIENT not enabled"
              << std::endl;
    (void)reporter;
#else
    runCtxScene("stdio_channel_server", reporter, std::make_unique<ChannelCtxShape>(false));
#endif
}

void benchResourceFfi(BenchReporter& reporter) {
    runCtxScene("ffi", reporter, std::make_unique<FfiCtxShape>());
}

} // namespace bench
} // namespace agentxx
