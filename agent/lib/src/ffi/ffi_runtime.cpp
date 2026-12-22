#include "ffi_runtime.h"

#include "ffi_client_plugin.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/io/host_endpoint.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/local_host_runtime.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/use_future.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <random>

#if XX_IS_WIN_D
#include <windows.h> // GetCurrentProcessId
#else
#include <unistd.h> // getpid
#endif

namespace agentxx {
namespace ffi {

using agentxx::agent::AgentConfig;
using agentxx::agent::ModelConfig;

namespace {

agentxx::agent::PermissionMode permissionModeFromString(const std::string& s) {
    if (s == "all_ask") {
        return agentxx::agent::PermissionMode::AllAsk;
    }
    if (s == "pass") {
        return agentxx::agent::PermissionMode::Pass;
    }
    if (s == "deny") {
        return agentxx::agent::PermissionMode::Deny;
    }
    return agentxx::agent::PermissionMode::Ask;
}

} // namespace

// ---------------------------------------------------------------------------
// 日志
// ---------------------------------------------------------------------------

void FfiAgentRuntime::FfiLogSink::onLog(const utilxx_base::LogEntry& entry) {
    owner_.pushLogItem(LogItem{
        static_cast<int>(entry.level),
        entry.message,
    });
}

void FfiAgentRuntime::pushLogItem(LogItem item) {
    std::lock_guard<std::mutex> lock(logMutex_);
    if (logRing_.size() >= kLogRingCap) {
        logRing_.pop_front();
    }
    logRing_.push_back(std::move(item));
}

void FfiAgentRuntime::scheduleLogPump() {
    if (!logPumpTimer_ || !clientIoCtx_ || clientIoCtx_->stopped()) {
        return;
    }
    logPumpTimer_->expires_after(std::chrono::seconds{1});
    auto self = shared_from_this();
    logPumpTimer_->async_wait([self](const std::error_code& ec) {
        if (ec) {
            return; // 已取消 (收尾)
        }
        if (self->logSink_) {
            self->logSink_->pump();
        }
        self->scheduleLogPump();
    });
}

std::string FfiAgentRuntime::drainLogs() {
    // LogSink 队列满时丢**新**条目: 取走前先搬运一次, 让队列里没有待处理的日志,
    // 否则高频日志会把队列尾部 (最新) 全部丢掉
    if (logSink_) {
        logSink_->pump();
    }
    std::deque<LogItem> drained;
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        drained.swap(logRing_);
    }
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& item : drained) {
        utilxx_base::Json entry;
        entry["level"]   = item.level;
        entry["message"] = item.message;
        arr.push_back(std::move(entry));
    }
    return arr.dump();
}

// ---------------------------------------------------------------------------
// 构造 / 创建
// ---------------------------------------------------------------------------

FfiAgentRuntime::FfiAgentRuntime() :
    logSink_(std::make_shared<FfiLogSink>(*this)) {}

std::string FfiAgentRuntime::generateSessionId() {
    const auto ts = std::chrono::high_resolution_clock::now().time_since_epoch().count();
#if XX_IS_WIN_D
    const long pid = static_cast<long>(::GetCurrentProcessId());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    static std::atomic<uint32_t> seq{0};
    const uint32_t               cnt  = seq.fetch_add(1, std::memory_order_relaxed);
    uint32_t                     seed = 0;
    try {
        std::random_device rd;
        seed = rd();
    } catch (...) {
        seed = static_cast<uint32_t>(ts);
    }
    return fmt::format("ffi-{:x}-{}-{:08x}-{:04x}", ts, pid, seed, cnt);
}

std::shared_ptr<FfiAgentRuntime> FfiAgentRuntime::create(
    const AgentxxStringView*   config_json,
    const AgentxxStringView*   model_json,
    const AgentxxFFICallbacks* cb,
    std::string&               err
) {
    auto rt = std::shared_ptr<FfiAgentRuntime>(new FfiAgentRuntime());
    if (cb != nullptr) {
        rt->callbacks_ = *cb;
    }
    rt->sessionId_ = generateSessionId();
    if (!rt->buildConfigs(config_json, model_json, err)) {
        return nullptr;
    }
    return rt;
}

bool FfiAgentRuntime::buildConfigs(
    const AgentxxStringView* config_json,
    const AgentxxStringView* model_json,
    std::string&             err
) {
    auto config = std::make_shared<AgentConfig>();

    // ---- 顶层配置 (config_json) ----
    utilxx_base::Json cfgJ;
    auto              cfgSv = toSv(config_json);
    if (!cfgSv.empty()) {
        try {
            cfgJ = utilxx_base::Json::parse(cfgSv);
        } catch (const std::exception& e) {
            err = fmt::format("config_json 非法 JSON: {}", e.what());
            return false;
        }
        config->dataDir = cfgJ.value("dataDir", "");
        // 会话工作目录: 相对路径/`~` 在此按进程 cwd 展开为绝对路径
        // (嵌入多实例场景下各句柄可绑定独立项目目录, 见 AgentConfig::workDir)
        {
            auto workDir = utilxx_base::expandUserHomePath(cfgJ.value("workDir", ""));
            if (!workDir.empty()) {
                std::filesystem::path wp{workDir};
                config->workDir = wp.is_absolute() ? wp.lexically_normal().generic_string()
                                                   : (std::filesystem::current_path() / wp)
                                                         .lexically_normal()
                                                         .generic_string();
            }
        }
        config->enableSessionStore    = cfgJ.value("enableSessionStore", false);
        config->sessionStoreDirectory = cfgJ.value("sessionStoreDirectory", "");
        config->agentName             = cfgJ.value("agentName", config->agentName);
        config->llmMaxRetry           = cfgJ.value("llmMaxRetry", config->llmMaxRetry);
        config->language              = agent::normalizeLanguage(cfgJ.value("language", "en"));
        // 配置 JSON 显式给出 language 时标记为显式: 连接客户端不再用界面语言覆盖
        config->languageExplicit = cfgJ.contains("language");
        // 开发者模式 (配置 JSON `devMode`): 只控制"记录数据"的收集
        config->devMode = cfgJ.value("devMode", false);
        {
            std::lock_guard<std::mutex> lock(langMutex_);
            language_ = config->language;
        }
        config->permissionMode = permissionModeFromString(cfgJ.value("permissionMode", "ask"));
        config->permissionAllowPaths
            = utilxx_base::jsonGetStringArray(cfgJ, "permissionAllowPaths");
        config->permissionDenyPaths = utilxx_base::jsonGetStringArray(cfgJ, "permissionDenyPaths");
        config->skillDirPaths       = utilxx_base::jsonGetStringArray(cfgJ, "skills");
        config->memoryFilePaths     = utilxx_base::jsonGetStringArray(cfgJ, "memoryFiles");

        // 首屏只同步尾窗 (默认 200 条): 更早历史由 `context.view_page` 按页拉
        // - 0 = 完整同步 (旧行为; 嵌入方自己按页拉时不需要)
        initialSyncTailCount_
            = static_cast<size_t>(std::max<int64_t>(0, cfgJ.value("syncTailCount", int64_t{200})));

        // MCP 服务器: {"ns": {"url": "...", "timeoutSec": 120}}
        if (cfgJ.contains("mcpServers") && cfgJ["mcpServers"].is_object()) {
            for (const auto& [ns, v] : cfgJ["mcpServers"].items()) {
                const std::string nsStr{ns};
                if (!v.is_object()) {
                    continue;
                }
                agentxx::agent::McpServerConfig mc;
                mc.url                       = v.value("url", "");
                const int timeoutSec         = v.value("timeoutSec", 120);
                mc.toolTimeout               = std::chrono::milliseconds(timeoutSec * 1000);
                config->mcpServerUrls[nsStr] = std::move(mc);
            }
        }

        // 插件: [{"path","enabled","sides","args"}]
        // - `sides`: 列表 (取值 agent / client); 不写 = 未声明, 两端都允许
        // - 生效端 = 当前主程序支持的端 ∩ 插件清单声明的端 ∩ 本配置声明的端
        if (cfgJ.contains("plugins") && cfgJ["plugins"].is_array()) {
            for (const auto& item : cfgJ["plugins"]) {
                if (!item.is_object()) {
                    continue;
                }
                agentxx::agent::PluginConfig pc;
                pc.path    = item.value("path", "");
                pc.enabled = item.value("enabled", true);
                if (item.contains("sides")) {
                    const auto& sidesNode = item["sides"];
                    if (!sidesNode.is_array()) {
                        XX_LOGW(
                            "[ffi] config_json `plugins[].sides` of `{}` must be an array of "
                            "`agent` / `client` (e.g. [\"agent\"]), ignored; mount all sides",
                            pc.path
                        );
                    } else {
                        std::vector<std::string> names;
                        for (const auto& v : sidesNode) {
                            if (v.is_string()) {
                                names.push_back(v.get<std::string>());
                            } else {
                                XX_LOGW(
                                    "[ffi] config_json `plugins[].sides` item of `{}` must be "
                                    "`agent` or `client`, ignored",
                                    pc.path
                                );
                            }
                        }
                        std::vector<std::string> unknown;
                        pc.sides = agent::parsePluginSides(names, &unknown);
                        for (const auto& bad : unknown) {
                            XX_LOGW(
                                "[ffi] config_json `plugins[].sides` of `{}` has unknown value "
                                "`{}` (expected agent / client), ignored",
                                pc.path,
                                bad
                            );
                        }
                    }
                }
                if (item.contains("args")) {
                    pc.args = item["args"];
                }
                if (!pc.path.empty()) {
                    config->plugins.push_back(std::move(pc));
                }
            }
        }

        // 客户端插件 (由本库加载并驱动界面; 缺省关闭 = 与旧版本行为一致)
        // - `clientPlugins`: 是否启用
        // - `clientUi`: 界面形态 / 动画等级 / 能力段 (加载后不可变, 见 ffi_api.h)
        clientPluginsEnabled_ = cfgJ.value("clientPlugins", false);
        clientDataDir_        = config->dataDir;
        clientPluginConfigs_  = config->plugins;
        if (cfgJ.contains("clientUi") && cfgJ["clientUi"].is_object()) {
            // 字段类型不对时按默认值处理: 界面配置不应阻断启动
            const auto& ui = cfgJ["clientUi"];
            if (ui.contains("kind") && ui["kind"].is_string()) {
                clientUiKind_ = ui["kind"].get<std::string>();
            }
            if (ui.contains("animationLevel") && ui["animationLevel"].is_string()) {
                clientUiAnimationLevel_ = ui["animationLevel"].get<std::string>();
            }
            if (ui.contains("capabilities") && ui["capabilities"].is_object()) {
                clientUiCapabilitiesJson_ = ui["capabilities"].dump();
            }
        }

        // HIL 中断等待嵌入方程序应答超时 (秒; 0=不限)
        interruptTimeout_
            = std::chrono::milliseconds(cfgJ.value("interruptTimeoutSec", int64_t{0}) * 1000);
    }

    // ---- 模型配置 (model_json 优先, 其次 config_json.model) ----
    utilxx_base::Json mj;
    auto              modelSv = toSv(model_json);
    if (!modelSv.empty()) {
        try {
            mj = utilxx_base::Json::parse(modelSv);
        } catch (const std::exception& e) {
            err = fmt::format("model_json 非法 JSON: {}", e.what());
            return false;
        }
    } else if (cfgJ.contains("model")) {
        mj = cfgJ["model"];
    }
    if (mj.is_null() || !mj.is_object()) {
        err = "缺少模型配置: 请传 model_json 或 config_json.model";
        return false;
    }
    ModelConfig mc;
    mc.name                     = mj.value("name", "");
    mc.type                     = mj.value("type", "openai");
    mc.baseUrl                  = mj.value("baseUrl", "");
    mc.apiKey                   = mj.value("apiKey", "EMPTY");
    mc.modelName                = mj.value("modelName", "");
    mc.apiPath                  = mj.value("apiPath", "");
    mc.connectTimeoutSeconds    = mj.value("connectTimeoutSeconds", 16);
    mc.readChunkTimeoutSeconds  = mj.value("readChunkTimeoutSeconds", 100);
    mc.maxConcurrentConnections = mj.value("maxConcurrentConnections", size_t{5});
    mc.anthropicVersion         = mj.value("anthropicVersion", "2023-06-01");
    mc.modelContextMaxToken     = mj.value("modelContextMaxToken", size_t{0});
    mc.sendThinking             = mj.value("sendThinking", false);
    // 多模态输入能力 (与 yaml 的 image_input/audio_input/video_input 同义):
    // 决定嵌入方程序能否上传图片/音频/视频, 经 WireModelInfo.capabilities 下发;
    // 字段名兼容驼峰与下划线
    mc.imageInput = mj.value("imageInput", mj.value("image_input", false));
    mc.audioInput = mj.value("audioInput", mj.value("audio_input", false));
    mc.videoInput = mj.value("videoInput", mj.value("video_input", false));
    if (mj.contains("sslVerify") && !mj["sslVerify"].is_null() && mj["sslVerify"].is_boolean()) {
        mc.sslVerify = mj["sslVerify"].get<bool>();
    }
    if (mj.contains("extraHeaders") && mj["extraHeaders"].is_object()) {
        for (const auto& [k, v] : mj["extraHeaders"].items()) {
            if (v.is_string()) {
                mc.extraHeaders[std::string{k}] = v.get<std::string>();
            }
        }
    }
    if (mj.contains("extraConfig") && mj["extraConfig"].is_object()) {
        mc.extraConfig = mj["extraConfig"];
    }
    if (mc.modelName.empty()) {
        mc.modelName = mc.name.empty() ? "Agentxx" : mc.name;
    }
    if (mc.name.empty()) {
        mc.name = mc.modelName;
    }
    if (!mc.isValid()) {
        err = "模型配置非法: 需 baseUrl 非空 或 apiKey != \"EMPTY\"";
        return false;
    }
    config->model                    = mc;
    config->availableModels[mc.name] = mc;
    config->currentModelName         = mc.name;

    try {
        agent_ = std::make_shared<agentxx::agent::CodeAgent>(config);
    } catch (const std::exception& e) {
        err = fmt::format("CodeAgent 构造失败: {}", e.what());
        return false;
    }
    // 复用 CodeAgent 自带的 io_context 作为 Server-IO 线程执行器
    serverIoCtx_ = agent_->ioCtx;
    // agent 节点容器: 控制面挂在它上面 (端点也在它上面), 运行壳启动时复用它
    {
        agent::AgentHost::Config hostCfg;
        hostCfg.ioCtx = agent_->ioCtx;
        if (agent_->agentContext) {
            hostCfg.primaryAgent = agent_->agentContext;
        }
        host_ = agent::AgentHost::create(std::move(hostCfg));
    }
    // 控制面: 只建命令表与端点 (不监听 HTTP、不广播、不注册链接), 供 `cli.exec` 使用
    // - 必须建在会话运行壳启动之前: 壳里的 runMain 会把它跟 host 端点接起来并 start
    if (agent_->agentContext && host_) {
        agentxx::control::ControlPlane::Config planeCfg;
        planeCfg.mode           = "ffi";
        planeCfg.enableHttp     = false;
        planeCfg.enableDiscovery = false;
        planeCfg.enableScheme   = false;
        planeCfg.dataDir        = config->dataDir;
        controlPlane_           = agentxx::control::ControlPlane::create(host_, std::move(planeCfg));
    }
    return true;
}

void FfiAgentRuntime::joinFinishThreadIfNeeded() {
    if (!finishThread_.joinable()) {
        return;
    }
    if (finishThread_.get_id() == std::this_thread::get_id()) {
        // 自我 join 会 std::terminate; 收尾线程自己不负责回收自己
        finishThread_.detach();
        return;
    }
    finishThread_.join();
}

FfiAgentRuntime::~FfiAgentRuntime() {
    // 析构时若收尾线程还在跑, 先等它结束 (它负责发 EVT_STOPPED)
    joinFinishThreadIfNeeded();

    // 保护: 若未显式 stop, 保证内部线程与所有资源安全退出与释放
    const State st = state();
    if (st != State::Stopped && st != State::Created && !isOnAnyInternalThread()) {
        stopRequested_.store(true, std::memory_order_release);
        stopInternal();
        state_.store(State::Stopped, std::memory_order_release);
    }

    // 显式释放所有持有 transport/channel 的对象, 确保它们在 ioCtx 析构前完成清理
    if (agent_ && agent_->agentContext) {
        agent_->agentContext->initNotifier = std::function<void(std::string_view)>{};
    }
    clientIO_.reset();
    runtime_.reset();
    agent_.reset();
    calls_.reset();
    logPumpTimer_.reset();
}

bool FfiAgentRuntime::isOnAgentThread() const {
    const auto tid = serverThread_.get_id();
    return tid != std::thread::id{} && std::this_thread::get_id() == tid;
}

bool FfiAgentRuntime::isOnClientThread() const {
    const auto tid = clientThread_.get_id();
    return tid != std::thread::id{} && std::this_thread::get_id() == tid;
}

bool FfiAgentRuntime::isOnFinishThread() const {
    const auto tid = finishThread_.get_id();
    return tid != std::thread::id{} && std::this_thread::get_id() == tid;
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

int FfiAgentRuntime::start(std::string& err) {
    State expected = State::Created;
    if (!state_.compare_exchange_strong(expected, State::Starting)) {
        err = "状态错误: 仅 Created 状态可 start";
        return AGENTXX_FFI_ERR_STATE;
    }

    clientIoCtx_ = std::make_shared<asio::io_context>();
    logPumpTimer_ = std::make_shared<asio::steady_timer>(*clientIoCtx_);

    // FFI client 端点 (绑定 client io 线程; 端点自带合批/中断等待)
    clientIO_ = std::make_shared<FfiClientAgentIO>(clientIoCtx_->get_executor(), callbacks_);
    clientIO_->setSessionId(sessionId_);
    clientIO_->initSelf(clientIO_);

    // 启动进度 → 日志环形缓冲 (FFI 不用端点进度通道, 自己接管)
    // 弱引用: initNotifier 挂在 agent 上下文上, 不能强持有本对象 (注释见
    // AgentContext::initNotifier 与 docs/zh-cn/design/implementation-notes.md §5)
    auto weakSelfForInit = std::weak_ptr<FfiAgentRuntime>{shared_from_this()};
    agent_->agentContext->initNotifier = [weakSelfForInit](std::string_view step) {
        if (auto sp = weakSelfForInit.lock()) {
            sp->pushLogItem(LogItem{2, fmt::format("[startup] {}", step)});
        }
    };

    // 待完成调用表: 应答统一经 deliverResult (已在 client io 线程时同步发出)
    // 请求号与连接上的其它请求 (focus / components 等) 共用一套号: 否则两边都从 1 起,
    // 服务端对 focus 的应答会被结算到同号的 FFI 调用上
    auto weakSelf = std::weak_ptr<FfiAgentRuntime>{shared_from_this()};
    calls_        = std::make_shared<CallRegistry>(
        *clientIoCtx_,
        [weakSelf](uint64_t reqId, std::string_view op, const CallOutcome& outcome) {
            if (auto sp = weakSelf.lock()) {
                sp->deliverResult(reqId, op, outcome);
            }
        },
        [clientIO = clientIO_]() {
            return clientIO->nextReqId();
        }
    );

    // 应答分流: client io 线程收到带 reqId 的应答 → 结算对应调用
    clientIO_->onCallReply
        = [weakSelf](
              uint64_t          reqId,
              utilxx_base::Json result,
              bool              ok,
              std::string       reason,
              std::string       message
          ) {
              if (auto sp = weakSelf.lock()) {
                  sp->onCallReply(reqId, std::move(result), ok, std::move(reason), std::move(message));
              }
          };
    // 端点收尾: 仍未完成的调用按取消收尾 (在 join 之前, 因此排在 EVT_STOPPED 之前)
    clientIO_->onStopping = [weakSelf]() {
        if (auto sp = weakSelf.lock()) {
            sp->onRuntimeStopping();
        }
    };

    // 接入日志分发器
    utilxx_base::LogDispatcher::instance().addSink(logSink_);

    // 创建 work guards
    serverWorkGuard_.emplace(asio::make_work_guard(*serverIoCtx_));
    clientWorkGuard_.emplace(asio::make_work_guard(*clientIoCtx_));

    // 启动两条工作线程
    serverThread_ = std::thread([this]() {
        serverIoCtx_->run();
    });
    clientThread_ = std::thread([this]() {
        clientIoCtx_->run();
    });

    clientIO_->setAgentThreadId(serverThread_.get_id());
    clientIO_->setClientThreadId(clientThread_.get_id());

    // 客户端插件: 管理器挂在 client io 线程上, 插件加载投成协程
    // - 不等加载完成就发 EVT_READY: 插件加载可能拖很久, 嵌入方程序可以先画自己的界面;
    //   加载完成后有 plugins_loaded 事件, 嵌入方程序那时候重取快照
    {
        FfiClientPluginOptions pluginOptions;
        pluginOptions.enabled          = clientPluginsEnabled_;
        pluginOptions.capabilitiesJson = clientUiCapabilitiesJson_;
        pluginOptions.kind             = clientUiKind_;
        pluginOptions.animationLevel   = clientUiAnimationLevel_;
        pluginOptions.dataDir          = clientDataDir_;
        pluginOptions.sessionId        = sessionId_;
        pluginOptions.language         = language();
        pluginOptions.plugins          = clientPluginConfigs_;
        clientPlugins_                 = FfiClientPluginService::create(
            clientIoCtx_->get_executor(),
            clientIO_,
            std::move(pluginOptions)
        );
        if (clientPlugins_) {
            clientPlugins_->start();
        }
    }

    // 统一启动壳: 两端接起来 + init/驱动/关闭的顺序全部交给它
    // - loadPluginsInHost=false: FFI 不让主程序代劳加载插件 (加载要 co_await 插件的
    //   start/挂载事务, 这里交给 agent 自己在 init 里加载, 与单 agent 模式同一路径)
    // - forwardInitProgress=false: 进度已经写进本类的日志环形缓冲
    agent::LocalHostRuntime::Config rtCfg;
    rtCfg.host                 = host_;
    rtCfg.sessionId            = sessionId_;
    rtCfg.clientExecutor       = clientIoCtx_->get_executor();
    rtCfg.interruptTimeout     = interruptTimeout_;
    rtCfg.deltaBufferCap       = 0; // 嵌入方程序不重连重放: 不占缓冲内存
    rtCfg.initialSyncTailCount = initialSyncTailCount_;
    rtCfg.loadPluginsInHost    = false;
    rtCfg.forwardInitProgress  = false;
    rtCfg.autoRequestComponents = true;
    {
        std::lock_guard<std::mutex> lock(langMutex_);
        rtCfg.language = language_;
    }
    rtCfg.onInitError = [self = shared_from_this()](std::string_view errmsg) {
        self->clientIO_->notifyError(
            AGENTXX_FFI_ERR_INIT,
            "init_failed",
            fmt::format("agent init failed: {}", errmsg)
        );
        State expected = State::Starting;
        self->state_.compare_exchange_strong(expected, State::Failed);
    };
    rtCfg.onServerReady = [self = shared_from_this()]() {
        // 先置 Ready 再通知: 就绪回调里嵌入方程序可能立刻操作, 不能遇到 ERR_STATE
        // - 只允许 Starting -> Ready: stop() 已经把状态推进到 Stopping 后, 迟到的
        //   就绪回调不能把句柄"复活"成可受理状态 (那样新调用会登记进已停止的表,
        //   既拿不到应答也不会超时)
        State expected = State::Starting;
        self->state_.compare_exchange_strong(
            expected,
            State::Ready,
            std::memory_order_acq_rel,
            std::memory_order_acquire
        );
    };

    runtime_ = agent::LocalHostRuntime::create(agent_, clientIO_, std::move(rtCfg));
    if (!runtime_) {
        err = "启动壳创建失败 (参数不完整)";
        state_.store(State::Failed, std::memory_order_release);
        return AGENTXX_FFI_ERR_INTERNAL;
    }
    runtime_->start();

    // 日志搬运: client io 上每秒一次 (LogSink 队列满时丢新条目, 必须低频持续搬运)
    asio::post(*clientIoCtx_, [self = shared_from_this()] {
        self->scheduleLogPump();
    });

    return AGENTXX_FFI_OK;
}

void FfiAgentRuntime::stopInternal() {
    // 0) 启动进度回调清掉: 它注册在 agent 上下文上, 不随本对象生命周期自动消失
    if (agent_ && agent_->agentContext) {
        agent_->agentContext->initNotifier = std::function<void(std::string_view)>{};
    }

    // 1) 通知端点收尾 (失败挂起中断 + 未完成调用按取消结算) 并关传输, 再停服务端点
    if (runtime_) {
        runtime_->stop();
    }

    // 2) 等端点把"未完成调用按取消收尾"跑完: 那些应答必须排在 EVT_STOPPED 之前,
    //    而它们可能是在收尾线程上投递进 client io 的, 因此在停 client io 之前
    //    投一个屏障并等它执行 (超时只记日志, 不让收尾卡死)
    if (clientIoCtx_ && !clientIoCtx_->stopped()) {
        auto promise = std::make_shared<std::promise<void>>();
        auto future  = promise->get_future();
        asio::post(*clientIoCtx_, [this, promise] {
            onRuntimeStopping();
            try {
                promise->set_value();
            } catch (...) {
            }
        });
        if (future.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
            XX_LOGW("[ffi] stop: pending calls were not canceled within 5s");
        }
    } else {
        onRuntimeStopping();
    }

    // 2.5) 客户端插件收尾: 卸载回调要跑在 client io 线程上, 因此必须在停 io 之前
    //      拿到卸载的 future 并在这里等它
    if (clientPlugins_) {
        auto shutdown = clientPlugins_->stop();
        if (shutdown.valid()) {
            if (shutdown.wait_for(std::chrono::seconds{25}) != std::future_status::ready) {
                XX_LOGW("[ffi] stop: client plugin shutdown did not finish within 25s");
            } else {
                try {
                    if (!shutdown.get()) {
                        XX_LOGW(
                            "[ffi] stop: client plugin shutdown incomplete; instances kept as "
                            "CloseFailed"
                        );
                    }
                } catch (const std::exception& e) {
                    XX_LOGW("[ffi] stop: client plugin shutdown threw: {}", e.what());
                }
            }
        }
    }

    // 3) 等待会话运行壳退出 (最长 20s)
    if (runtime_) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (runtime_->running() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (runtime_->running()) {
            XX_LOGW("[ffi] stop: server runtime did not exit within 20s, forcing stop");
        }
    }

    // 4) 移除日志 sink
    utilxx_base::LogDispatcher::instance().removeSink(logSink_);

    // 5) 插件关闭 (必须先于 server io 停止): shutdownAsync 在 agent IO 线程上 stop →
    //    等 lease 归零 → destroy/dlclose。executor 一旦停止就只能走同步析构保护
    //    (实例保留 CloseFailed, 动态库不卸载)。
    if (agent_ && serverIoCtx_ && !serverIoCtx_->stopped()) {
        try {
            auto closed = asio::co_spawn(
                serverIoCtx_->get_executor(),
                agent_->shutdownAsync(std::chrono::seconds{20}),
                asio::use_future
            );
            if (closed.wait_for(std::chrono::seconds{25}) != std::future_status::ready) {
                XX_LOGW("[ffi] stop: plugin shutdown did not finish within 25s");
            } else if (!closed.get()) {
                XX_LOGW("[ffi] stop: plugin shutdown incomplete; instances kept as CloseFailed");
            }
        } catch (const std::exception& e) {
            XX_LOGW("[ffi] stop: plugin shutdown threw: {}", e.what());
        }
    }
    if (serverIoCtx_) {
        serverWorkGuard_.reset();
        serverIoCtx_->stop();
    }
    if (serverThread_.joinable()) {
        serverThread_.join();
    }

    // 6) 停止并 join Client-IO 线程
    if (logPumpTimer_) {
        logPumpTimer_->cancel();
    }
    if (clientIoCtx_) {
        clientWorkGuard_.reset();
        clientIoCtx_->stop();
    }
    if (clientThread_.joinable()) {
        clientThread_.join();
    }

    // 7) 显式释放所有持有 transport/channel 的对象, 确保它们在 ioCtx 析构前完成清理
    clientIO_.reset();
    runtime_.reset();
    agent_.reset();
    calls_.reset();
    logPumpTimer_.reset();
    clientPlugins_.reset();
}

void FfiAgentRuntime::finishStop() {
    state_.store(State::Stopped, std::memory_order_release);
    // EVT_STOPPED 是最后一个事件: 发完之后不会再有任何回调
    if (callbacks_.on_event != nullptr) {
        emitOwnedEvent(callbacks_, AGENTXX_FFI_EVT_STOPPED, "{}");
    }
}

int FfiAgentRuntime::stop(std::string& /*err*/) {
    // 幂等: 只有第一次受理负责发 EVT_STOPPED
    if (stopRequested_.exchange(true, std::memory_order_acq_rel)) {
        return AGENTXX_FFI_OK;
    }

    const State st = state();
    if (st == State::Stopped) {
        return AGENTXX_FFI_OK;
    }
    if (st == State::Created) {
        // 还没启动任何内部线程: 直接在调用线程收尾并发 EVT_STOPPED
        // (此时不可能与其它事件并发)
        state_.store(State::Stopping, std::memory_order_release);
        clientIO_.reset();
        runtime_.reset();
        agent_.reset();
        clientPlugins_.reset();
        finishStop();
        return AGENTXX_FFI_OK;
    }

    state_.store(State::Stopping, std::memory_order_release);
    try {
        finishThread_ = std::thread([self = shared_from_this()] {
            self->stopInternal();
            self->finishStop();
        });
    } catch (const std::exception& e) {
        // 起不了收尾线程: 退回同步收尾 (调用方可能被阻塞, 但总比不收尾好)
        XX_LOGE("[ffi] stop: cannot start finish thread ({}); stopping synchronously", e.what());
        stopInternal();
        finishStop();
    }
    return AGENTXX_FFI_OK;
}

int FfiAgentRuntime::destroy(std::string& err) {
    if (isOnAnyInternalThread()) {
        err = "不能在内部线程 (事件回调/收尾线程) 内调用 destroy; "
              "请在等到 EVT_STOPPED 的线程上调用";
        return AGENTXX_FFI_ERR_STATE;
    }
    const State st = state();
    if (st != State::Created && st != State::Stopped) {
        err = fmt::format(
            "状态错误: 当前状态 {} 不能 destroy; 先 stop 并等 EVT_STOPPED",
            static_cast<int>(st)
        );
        return AGENTXX_FFI_ERR_STATE;
    }
    // 纯释放: 收尾线程早在发 EVT_STOPPED 之前就做完了业务, 这里只回收线程
    joinFinishThreadIfNeeded();
    return AGENTXX_FFI_OK;
}

// ---------------------------------------------------------------------------
// 调用 (提交 + 应答)
// ---------------------------------------------------------------------------

void FfiAgentRuntime::deliverResult(
    uint64_t          reqId,
    std::string_view  op,
    const CallOutcome& outcome
) {
    // EVT_STOPPED 之后不再有事件 (收尾已走完, 迟到的应答直接丢弃)
    if (state() == State::Stopped) {
        XX_LOGD("[ffi] result for call #{} dropped (handle stopped)", reqId);
        return;
    }
    auto emit = [this, reqId, opName = std::string{op}, outcome] {
        if (!clientIO_) {
            return;
        }
        clientIO_->emitCallResult(
            reqId,
            opName,
            outcome.ok,
            outcome.code,
            outcome.errorName,
            outcome.message,
            outcome.result
        );
    };
    // 已在 client io 线程 (服务端应答 / 超时 / 收尾) 就同步发, 保证"每个 reqId 恰好
    // 一条应答且排在 EVT_STOPPED 之前"; 其余线程 (call_cancel / 本地 op) 投递过去
    if (isOnClientThread() || !clientIoCtx_ || clientIoCtx_->stopped()) {
        emit();
        return;
    }
    asio::post(*clientIoCtx_, std::move(emit));
}

void FfiAgentRuntime::onCallReply(
    uint64_t          reqId,
    utilxx_base::Json result,
    bool              ok,
    std::string       reason,
    std::string       message
) {
    if (!calls_) {
        return;
    }
    CallOutcome outcome;
    outcome.ok        = ok;
    outcome.result    = std::move(result);
    outcome.errorName = std::move(reason);
    outcome.message   = std::move(message);
    if (!calls_->settle(reqId, std::move(outcome))) {
        // 迟到应答 (已超时/已取消/已收尾): 丢弃, 不产生第二条应答
        XX_LOGD("[ffi] late reply for call #{} dropped", reqId);
    }
}

void FfiAgentRuntime::onRuntimeStopping() {
    if (!calls_) {
        return;
    }
    // 先停止受理再清表: 顺序反过来时, 两次之间的 begin() 会漏网 —— 它既不在 failAll
    // 的快照里, 之后也不会排超时 (onTimeout 看到 stopping_ 直接返回), 调用方就永远
    // 等不到应答。stop() 之后 begin() 一律返回 0, 调用方按状态错误返回。
    calls_->stop();
    const size_t canceled
        = calls_->failAll(AGENTXX_FFI_ERR_CANCELED, "canceled", "runtime is stopping");
    if (canceled > 0) {
        XX_LOGD("[ffi] {} pending call(s) canceled by runtime stop", canceled);
    }
}

void FfiAgentRuntime::notifyError(int code, std::string name, std::string message) {
    if (clientIO_) {
        clientIO_->notifyError(code, std::move(name), std::move(message));
    }
}

int FfiAgentRuntime::call(std::string_view requestJson, uint64_t* outReqId, std::string& err) {
    if (outReqId == nullptr) {
        err = "out_req_id 不能为空";
        return AGENTXX_FFI_ERR_INVALID;
    }
    *outReqId = 0;
    if (!acceptsCalls()) {
        err = "状态错误: 句柄未启动或已停止";
        return AGENTXX_FFI_ERR_STATE;
    }
    if (!calls_ || !clientIO_ || !clientIoCtx_) {
        err = "状态错误: 调用通道尚未就绪";
        return AGENTXX_FFI_ERR_STATE;
    }

    utilxx_base::Json req;
    try {
        req = utilxx_base::Json::parse(requestJson);
    } catch (const std::exception& e) {
        err = fmt::format("request_json 非法 JSON: {}", e.what());
        return AGENTXX_FFI_ERR_JSON;
    }
    if (!req.is_object()) {
        err = "request_json 必须是 JSON 对象, 形如 {\"op\":\"model.list\",\"args\":{}}";
        return AGENTXX_FFI_ERR_INVALID;
    }

    std::string op;
    if (req.contains("op") && !req["op"].is_null()) {
        if (!req["op"].is_string()) {
            err = "request_json.op 必须是字符串";
            return AGENTXX_FFI_ERR_INVALID;
        }
        op = req["op"].get<std::string>();
    }
    if (op.empty()) {
        err = "request_json 缺少 op";
        return AGENTXX_FFI_ERR_INVALID;
    }
    const FfiOpDef* def = findOp(op);
    if (def == nullptr) {
        err = fmt::format("未知 op '{}' (用 get_capabilities 取可用 op 清单)", op);
        return AGENTXX_FFI_ERR_INVALID;
    }

    utilxx_base::Json args = utilxx_base::Json::object();
    if (req.contains("args") && !req["args"].is_null()) {
        if (!req["args"].is_object()) {
            err = "request_json.args 必须是对象";
            return AGENTXX_FFI_ERR_INVALID;
        }
        args = req["args"];
    }

    int32_t timeoutMs = def->defaultTimeoutMs;
    if (req.contains("timeoutMs") && !req["timeoutMs"].is_null()) {
        if (!req["timeoutMs"].is_number_integer()) {
            err = "request_json.timeoutMs 必须是整数 (毫秒)";
            return AGENTXX_FFI_ERR_INVALID;
        }
        const int64_t v = req["timeoutMs"].get<int64_t>();
        if (v < 0) {
            err = "request_json.timeoutMs 不能为负数 (0 = 不超时)";
            return AGENTXX_FFI_ERR_INVALID;
        }
        timeoutMs = static_cast<int32_t>(std::min<int64_t>(v, INT32_MAX));
    }
    // 本地 op 不进 wire: 不登记超时
    if (def->completion == FfiCompletion::Local) {
        timeoutMs = 0;
    }

    return submitPrepared(
        *def,
        timeoutMs,
        outReqId,
        err,
        [this, def, a = std::move(args)](CallContext& ctx, std::string& opErr) mutable {
            return def->run(*this, a, ctx, opErr);
        }
    );
}

int FfiAgentRuntime::submitArgs(
    std::string_view op,
    utilxx_base::Json args,
    int64_t          timeoutMs,
    uint64_t*        outReqId,
    std::string&     err
) {
    if (outReqId == nullptr) {
        err = "out_req_id 不能为空";
        return AGENTXX_FFI_ERR_INVALID;
    }
    *outReqId = 0;
    const FfiOpDef* def = findOp(op);
    if (def == nullptr) {
        err = fmt::format("未知 op '{}' (用 get_capabilities 取可用 op 清单)", op);
        return AGENTXX_FFI_ERR_INVALID;
    }
    if (!args.is_object()) {
        err = "op 参数必须是对象";
        return AGENTXX_FFI_ERR_INVALID;
    }
    return submitPrepared(
        *def,
        timeoutMs,
        outReqId,
        err,
        [this, def, a = std::move(args)](CallContext& ctx, std::string& opErr) mutable {
            return def->run(*this, a, ctx, opErr);
        }
    );
}

int FfiAgentRuntime::submitBody(
    std::string_view op,
    int64_t          timeoutMs,
    uint64_t*        outReqId,
    std::string&     err,
    std::function<int32_t(CallContext&, std::string&)> body
) {
    if (outReqId == nullptr) {
        err = "out_req_id 不能为空";
        return AGENTXX_FFI_ERR_INVALID;
    }
    *outReqId = 0;
    const FfiOpDef* def = findOp(op);
    if (def == nullptr) {
        err = fmt::format("未知 op '{}' (用 get_capabilities 取可用 op 清单)", op);
        return AGENTXX_FFI_ERR_INVALID;
    }
    return submitPrepared(*def, timeoutMs, outReqId, err, body);
}

int FfiAgentRuntime::submitPrepared(
    const FfiOpDef&                                           def,
    int64_t                                                   timeoutMs,
    uint64_t*                                                 outReqId,
    std::string&                                              err,
    const std::function<int32_t(CallContext&, std::string&)>& body
) {
    if (outReqId == nullptr) {
        err = "out_req_id 不能为空";
        return AGENTXX_FFI_ERR_INVALID;
    }
    *outReqId = 0;
    if (!acceptsCalls()) {
        err = "状态错误: 句柄未启动或已停止";
        return AGENTXX_FFI_ERR_STATE;
    }
    if (!calls_ || !clientIO_ || !clientIoCtx_) {
        err = "状态错误: 调用通道尚未就绪";
        return AGENTXX_FFI_ERR_STATE;
    }

    int32_t effectiveTimeoutMs = timeoutMs < 0 ? def.defaultTimeoutMs : static_cast<int32_t>(timeoutMs);
    // 本地 op 不进 wire: 不登记超时
    if (def.completion == FfiCompletion::Local) {
        effectiveTimeoutMs = 0;
    }

    const uint64_t reqId = calls_->begin(def, effectiveTimeoutMs);
    if (reqId == 0) {
        // 收尾已经开始 (stop 已把未完成的调用按取消结算过): 这条调用没有入表,
        // 既不会收到服务端应答也不会超时, 按状态错误当场返回 (不发应答)
        err = "状态错误: 句柄正在停止, 不再受理新调用";
        return AGENTXX_FFI_ERR_STATE;
    }

    CallContext ctx;
    ctx.reqId       = reqId;
    ctx.def         = &def;
    ctx.agentId     = agentId_;
    ctx.sessionId   = currentSessionId();
    ctx.clientIO    = clientIO_;
    ctx.clientIoCtx = clientIoCtx_.get();
    // 本地 op 的完成回调可能被异步调用 (挂起的中断等), 只持弱引用
    const std::weak_ptr<FfiAgentRuntime> weakSelf = weak_from_this();
    ctx.completeLocal
        = [weakSelf, reqId](utilxx_base::Json result) {
              auto sp = weakSelf.lock();
              if (!sp || !sp->calls_) {
                  return;
              }
              CallOutcome outcome;
              outcome.ok     = true;
              outcome.result = std::move(result);
              sp->calls_->settle(reqId, std::move(outcome));
          };
    // 本地 op 自己判定失败时用 (如 hosttool.respond 的 callId 不在待应答表里):
    // 同样走一条 EVT_RESULT 应答, 不是同步错误
    ctx.completeFailure
        = [weakSelf, reqId](int32_t code, std::string errorName, std::string message) {
              auto sp = weakSelf.lock();
              if (!sp || !sp->calls_) {
                  return;
              }
              CallOutcome outcome;
              outcome.ok        = false;
              outcome.code      = code;
              outcome.errorName = std::move(errorName);
              outcome.message   = std::move(message);
              sp->calls_->settle(reqId, std::move(outcome));
          };

    std::string opErr;
    int32_t     rc = 0;
    try {
        rc = body(ctx, opErr);
    } catch (const std::exception& e) {
        rc    = AGENTXX_FFI_ERR_INTERNAL;
        opErr = fmt::format("op '{}' threw: {}", def.name, e.what());
    } catch (...) {
        rc    = AGENTXX_FFI_ERR_INTERNAL;
        opErr = fmt::format("op '{}' threw an unknown exception", def.name);
    }
    if (rc != 0) {
        // 同步失败: 撤销登记, 不写 out_req_id, 也就没有应答
        calls_->abort(reqId);
        err = opErr.empty() ? fmt::format("op '{}' failed synchronously", def.name) : opErr;
        return rc;
    }

    *outReqId = reqId;
    return AGENTXX_FFI_OK;
}

int FfiAgentRuntime::callCancel(uint64_t reqId, std::string& err) {
    if (reqId == 0) {
        err = "req_id 不能为 0";
        return AGENTXX_FFI_ERR_INVALID;
    }
    if (!calls_) {
        err = fmt::format("call #{} already completed (nothing to cancel)", reqId);
        return AGENTXX_FFI_OK;
    }
    if (calls_->cancel(reqId)) {
        return AGENTXX_FFI_OK;
    }
    // 幂等: 已完成/从未发出 —— 给一条说明但不当作错误 (避免竞态里出现伪错误)
    err = fmt::format("call #{} already completed (nothing to cancel)", reqId);
    return AGENTXX_FFI_OK;
}

// ---------------------------------------------------------------------------
// 本地同步信息
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 语言与合批
// ---------------------------------------------------------------------------

std::string FfiAgentRuntime::currentSessionId() const {
    std::lock_guard<std::mutex> lock(sessionMutex_);
    return sessionId_;
}

void FfiAgentRuntime::setSessionBinding(std::string newSessionId) {
    {
        std::lock_guard<std::mutex> lock(sessionMutex_);
        sessionId_ = newSessionId;
    }
    if (clientPlugins_) {
        clientPlugins_->setSessionId(newSessionId);
    }
    if (clientIO_ && clientIoCtx_) {
        auto client = clientIO_;
        asio::post(*clientIoCtx_, [client, newSessionId = std::move(newSessionId)]() mutable {
            client->setSessionId(std::move(newSessionId));
        });
    }
}

std::string FfiAgentRuntime::language() const {
    std::lock_guard<std::mutex> lock(langMutex_);
    return language_.empty() ? "en" : language_;
}

void FfiAgentRuntime::applyLanguage(std::string normalized) {
    {
        std::lock_guard<std::mutex> lock(langMutex_);
        language_ = normalized;
    }
    if (clientPlugins_) {
        clientPlugins_->setLanguage(normalized);
    }
    if (agent_ && serverIoCtx_) {
        auto ag  = agent_;
        auto sid = currentSessionId();
        asio::post(*serverIoCtx_, [ag, sid, normalized]() {
            ag->setLanguage(normalized, sid);
        });
    }
}

void FfiAgentRuntime::applyDeltaBatch(int32_t maxDelayMs) {
    if (!clientIO_ || !clientIoCtx_) {
        return;
    }
    auto clientIO = clientIO_;
    asio::post(*clientIoCtx_, [clientIO, maxDelayMs]() {
        clientIO->setDeltaBatch(maxDelayMs);
    });
}

bool FfiAgentRuntime::hasPendingInterrupt(int64_t interruptId) const {
    if (!clientIO_) {
        return false;
    }
    return clientIO_->hasPendingInterrupt(interruptId);
}

} // namespace ffi
} // namespace agentxx
