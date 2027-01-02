/// agentxx_ggml —— 本地文本 / 音频 / 图像推理插件
///
/// 一个进程里只保留一套 llama.cpp 与 stable-diffusion.cpp（共用一份 ggml），
/// audio.cpp 因为依赖自己那份带扩展的 ggml，按它自带的 C ABI 独立编译成
/// audiocpp 动态库。三边的模型都由这里的模型池统一管理：按内存预算加载、
/// 空闲释放、任务串行排队。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/plugin_guard.h"

#include "utilxx_base/json.h"

#include "engines/audio_engine.h"
#include "engines/llama_engine.h"
#include "engines/paddle_ocr/ocr_pipeline.h"
#include "engines/sd_engine.h"
#include "runtime/ggml_env.h"
#include "runtime/model_pool.h"
#include "runtime/path_util.h"
#include "runtime/task_queue.h"
#include "tav_capability.h"
#include "tav_capability_register.h"
#include "tav_config.h"
#include "tav_panel.h"
#include "tav_panel_source.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace agentxx::plugin;
using namespace agentxx_ggml;

namespace {

constexpr std::string_view kPluginName = "agentxx_ggml";
constexpr std::string_view kToolStatus = "ggml_status";
constexpr std::string_view kToolLlm    = "llm_generate";
constexpr std::string_view kToolImage  = "image_generate";
constexpr std::string_view kToolVideo  = "video_generate";
constexpr std::string_view kToolAsr    = "audio_transcribe";
constexpr std::string_view kToolTts    = "audio_speak";

/// 主程序在有客户端接入/重连时发布的事件（总线主题 `agentxx.agent.host.client_attached`）
///
/// 晚接入的客户端据此立刻拿到一份当前快照，不用等下一次状态变化。
constexpr std::string_view kClientAttachedTopic = "agentxx.agent.host.client_attached";

/// 插件实例上下文（多实例约定：可变状态只放这里）
struct TavPluginCtx : public PluginBase {
    std::mutex         mutex;
    TavConfig          config;
    std::string        dataDir;
    std::vector<std::string> configErrors;
    /// 面板显示的模型表：基础配置 + 各次挂载按名字覆盖/追加的模型
    std::vector<ModelSpec>   panelModels;

    std::unique_ptr<GgmlEnv>     env;
    std::unique_ptr<LlamaEngine> llama;
#if AGENTXX_GGML_WITH_SD
    std::unique_ptr<SdEngine>    sd;
#endif
#if AGENTXX_GGML_WITH_AUDIO
    std::unique_ptr<AudioEngine> audio;
    bool audioReady = false;
#endif
    std::unique_ptr<ModelPool>   pool;
    std::unique_ptr<TaskQueue>   queue;
    /// 能力 `paddle_ocr` 查模型用的当前配置（挂载覆盖模型表时换新）
    std::shared_ptr<TavConfig>       liveConfig;
    std::shared_ptr<TavCapabilities> capabilities;

    /* ---------- 侧边栏「本地推理」栏 ---------- */

    /// 插件已启动（stop 后置 false，防止把回调落到已销毁的实例上）
    std::atomic<bool> started{false};
    /// 有一份新状态等着发布（多次变化合并成一次）
    std::atomic<bool> panelDirty{false};
    /// 已有一张驱动请求在路上
    std::atomic<bool> panelDriverPending{false};
    /// 进行中的驱动请求（stop 时取消）
    std::atomic<PluginxxDriver*> panelDriver{nullptr};
    /// 快照序号（只在主程序 IO 线程上递增）
    uint32_t panelTick = 0;
};

bool tokenCanceled(const PluginxxCancelToken* token) {
    return token != nullptr && token->is_requested != nullptr && token->is_requested(token) != 0;
}

std::string normalizePath(std::string_view workDir, std::string_view path) {
    if (path.empty()) {
        return {};
    }
    std::filesystem::path value = pathFromUtf8(path);
    if (!value.is_absolute() && !workDir.empty()) {
        value = pathFromUtf8(workDir) / value;
    }
    return pathToUtf8(value.lexically_normal());
}

/// 路径权限检查 (**协程形态**): 允许或拿不到权限结论时返回空串, 否则返回拒绝原因
/// - `paths` 是本次调用要访问的路径 (已按会话工作目录解析); 空路径不参与查询
///   (可选参数没给时不进权限询问);
/// - 未获批准的合并成一次权限询问 (ask_paths), 应答覆盖这批路径;
/// - 主程序未加载权限中间件时查询不可用 (返回空数组), 跳过检查保持原行为。
asio::awaitable<std::string> pathPermissionProblem(
    TavPluginCtx&                   ctx,
    const ScopeRef&                 agentRef,
    PermissionScope                 scope,
    std::string_view                toolName,
    std::string_view                argsJson,
    std::string_view                sessionId,
    const std::vector<std::string>& paths,
    std::string_view                what
) {
    std::vector<std::string> query;
    query.reserve(paths.size());
    for (const auto& path : paths) {
        if (!path.empty()) {
            query.push_back(path);
        }
    }
    if (query.empty()) {
        co_return std::string{};
    }
    auto decisions = co_await askPathPermissionsAsync(
        ctx,
        agentRef,
        scope,
        std::string{sessionId},
        std::string{toolName},
        std::string{argsJson},
        query
    );
    if (decisions.size() != query.size()) {
        co_return std::string{};
    }
    for (size_t i = 0; i < query.size(); ++i) {
        if (decisions[i] != PathDecision::Allow) {
            co_return "permission denied: the " + std::string{what}
                      + " is not permitted by the current permission rules: " + query[i]
                      + ". Choose a path the rules allow, or ask the user to allow it first.";
        }
    }
    co_return std::string{};
}

/// 按种类挑模型：给了名字就校验种类；没给时要求该种类只有一个候选
const ModelSpec* pickModel(
    const TavConfig&   config,
    ModelKind          kind,
    std::string_view   requested,
    std::string&       error
) {
    if (!requested.empty()) {
        const ModelSpec* spec = config.find(requested);
        if (spec == nullptr) {
            error = "unknown model '" + std::string{requested} + "'";
            return nullptr;
        }
        if (spec->kind != kind) {
            error = "model '" + std::string{requested} + "' is " + std::string{modelKindName(spec->kind)}
                    + ", not " + std::string{modelKindName(kind)};
            return nullptr;
        }
        return spec;
    }
    const auto candidates = config.byKind(kind);
    if (candidates.empty()) {
        error = "no " + std::string{modelKindName(kind)}
                + " model is configured; add one under models in the plugin args";
        return nullptr;
    }
    if (candidates.size() > 1) {
        error = "several " + std::string{modelKindName(kind)} + " models are configured (";
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (i != 0) {
                error += ", ";
            }
            error += candidates[i]->name;
        }
        error += "); pass model to choose one";
        return nullptr;
    }
    return candidates.front();
}

/// 把工具参数里的 true 取消标记与队列的取消标记合在一起
CancelCheck combineCancel(const CancelCheck& queued, const PluginxxCancelToken* token) {
    return [queued, token] { return queued() || tokenCanceled(token); };
}

JobOutcome runJob(
    TavPluginCtx&              ctx,
    std::string                label,
    const std::string&         model,
    JobFn                      fn,
    int64_t                    timeoutMs,
    const PluginxxCancelToken* token,
    std::string&               error
) {
    if (!ctx.queue) {
        error = "inference queue is not available";
        return {};
    }
    JobFn wrapped = [fn = std::move(fn), token](
                        ResidentModel&     resident,
                        const CancelCheck& queued,
                        JobOutcome&        outcome
                    ) {
        fn(resident, combineCancel(queued, token), outcome);
    };
    JobTicket ticket = ctx.queue->submit(std::move(label), model, std::move(wrapped), error);
    if (!ticket.future.valid()) {
        JobOutcome failed;
        failed.error = error;
        return failed;
    }
    return ctx.queue->wait(ticket, timeoutMs);
}

ToolResult toToolResult(const JobOutcome& outcome, const PluginxxCancelToken* token) {
    if (outcome.ok) {
        return ToolResult::ok(outcome.output);
    }
    if (outcome.canceled || tokenCanceled(token)) {
        return ToolResult::canceled(outcome.error);
    }
    return ToolResult::fail(outcome.error.empty() ? "inference failed" : outcome.error);
}

std::shared_ptr<TavConfig> snapshotConfig(TavPluginCtx& ctx) {
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return std::make_shared<TavConfig>(ctx.config);
}

LogFn makeLogFn(TavPluginCtx& ctx) {
    return [&ctx](std::string_view text) {
        ctx.log.info(std::string{kPluginName} + ": " + std::string{text});
    };
}

/* ==================== 侧边栏「本地推理」栏 ==================== *
 *
 * 数据只有一条来源：模型池与队列的当前状态。快照在**主程序 IO 线程**上生成并
 * 发布——插件接口表的 `publish` 是"投到主程序 IO 线程并等它执行"的同步调用，
 * 在工具线程上直接调会与正在等工具结果的主程序互等。
 *
 * 状态变化（提交任务 / 模型加载 / 任务结束 / 空闲换出）发生在队列线程上，那里
 * 只把脏标记打上，再向调度表要一张驱动请求（任意线程可调、不阻塞），由主程序在
 * 自己的 IO 线程上回调这里发布。多次变化合并成一次推送。
 */

/// 设备名 → 后端名：ggml 的设备名形如 `Vulkan1` / `CPU`
std::string backendFromDeviceName(std::string_view name) {
    size_t split = 0;
    while (split < name.size()
           && !std::isdigit(static_cast<unsigned char>(name[split]))) {
        ++split;
    }
    std::string backend{name.substr(0, split)};
    for (char& ch : backend) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return backend;
}

/// 设备名 → 同后端下的序号：`Vulkan1` → 1，`CPU` → 0
int32_t indexFromDeviceName(std::string_view name) {
    size_t digits = name.size();
    while (digits > 0 && std::isdigit(static_cast<unsigned char>(name[digits - 1]))) {
        --digits;
    }
    if (digits == name.size()) {
        return 0;
    }
    try {
        return static_cast<int32_t>(std::stoi(std::string{name.substr(digits)}));
    } catch (const std::exception&) {
        return 0;
    }
}

/// 在 IO 线程上生成一份快照并发布
void publishPanelSnapshot(TavPluginCtx& ctx) {
    if (!ctx.pool || !ctx.queue || !ctx.iface.broadcasts) {
        return;
    }
    std::vector<ModelSpec>   models;
    MemoryPolicy             memory;
    DevicePolicy             devices;
    PanelHardware            hardware;
    std::vector<std::string> errors;
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        models  = ctx.panelModels;
        memory  = ctx.config.memory;
        devices = ctx.config.devices;
        errors  = ctx.configErrors;
    }
    // 可选设备：先放配置里写死的（devices.options），再接自动探测到的那些。
    // 自动探测到的只到插件自己那份 ggml；语音真正能用的是 audiocpp 那份，它的 C 接口又
    // 没有“列设备”，所以能不能换到显卡最终靠配置里写清楚。
    hardware.backend = devices.backend;
    hardware.device  = devices.device;
    for (const auto& option : devices.options) {
        hardware.options.push_back(PanelDeviceOption{option.backend, option.device, option.name});
    }
    if (ctx.env) {
        for (const auto& device : ctx.env->devices()) {
            PanelDeviceOption option;
            option.backend = backendFromDeviceName(device.name);
            option.device  = indexFromDeviceName(device.name);
            option.name    = device.description.empty() ? device.name : device.description;
            const bool known = std::any_of(
                hardware.options.begin(),
                hardware.options.end(),
                [&option](const PanelDeviceOption& existing) {
                    return existing.backend == option.backend
                           && existing.device == option.device;
                }
            );
            if (!known) {
                hardware.options.push_back(std::move(option));
            }
        }
    }
#if AGENTXX_GGML_WITH_AUDIO
    if (ctx.audio) {
        for (const auto& device : ctx.audio->devices()) {
            const bool known = std::any_of(
                hardware.options.begin(),
                hardware.options.end(),
                [&device](const PanelDeviceOption& option) {
                    return option.backend == device.backend && option.device == device.device;
                }
            );
            if (!known) {
                PanelDeviceOption option;
                option.backend = device.backend;
                option.device  = device.device;
                option.name    = device.name;
                hardware.options.push_back(std::move(option));
            }
        }
    }
#endif
    // 名字最后再取：同一个后端与序号可能来自 ggml，也可能来自 audiocpp
    if (!hardware.backend.empty()) {
        for (const auto& option : hardware.options) {
            if (option.backend == hardware.backend && option.device == hardware.device) {
                hardware.name = option.name;
                break;
            }
        }
    }
    PanelSnapshot snapshot = buildPanelSnapshot(
        models,
        memory,
        devices,
        hardware,
        *ctx.pool,
        *ctx.queue,
        errors
    );
    snapshot.tick          = ++ctx.panelTick;
    const std::string json = panelSnapshotJson(snapshot);

    auto topicSv = PluginStringView::from(kPanelTopic.data(), kPanelTopic.size());
    auto jsonSv  = PluginStringView::from(json.data(), json.size());
    publishPluginBroadcastNoWait(ctx.host, ctx.iface.broadcasts, topicSv, jsonSv);
    ctx.log.debug(
        std::string{kPluginName} + ": panel snapshot published, models="
        + std::to_string(snapshot.models.size())
    );
}

void PLUGINXX_CALL onPanelDriveTicket(void* userData);

/// 向主程序要一张驱动请求（非阻塞；已有一张在路上时不重复要）
void requestPanelDrive(TavPluginCtx& ctx) {
    if (!ctx.started.load(std::memory_order_acquire)) {
        return;
    }
    if (!ctx.host || !ctx.iface.scheduler || !ctx.iface.scheduler->request_driver) {
        return;
    }
    if (ctx.panelDriverPending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    PluginxxString err{nullptr, 0};
    auto*          driver =
        ctx.iface.scheduler->request_driver(ctx.host, &onPanelDriveTicket, &ctx, &err);
    if (err.data != nullptr) {
        // 实例正在关闭 / 启动尚未完成时会被拒绝：丢掉这一次就行，下一次状态变化
        // 或客户端请求会重新申请，不必在日志里连篇累牍
        ctx.log.debug(
            std::string{kPluginName} + ": panel publish ticket rejected: "
            + std::string{err.data, static_cast<size_t>(err.size)}
        );
        PluginString::free(ctx.host, &err);
    }
    if (driver == nullptr) {
        ctx.panelDriverPending.store(false, std::memory_order_release);
        return;
    }
    ctx.panelDriver.store(driver, std::memory_order_release);
}

/// 驱动回调（主程序 IO 线程）：发布待发快照
void PLUGINXX_CALL onPanelDriveTicket(void* userData) {
    auto* ctx = static_cast<TavPluginCtx*>(userData);
    if (ctx == nullptr) {
        return;
    }
    ctx->panelDriver.store(nullptr, std::memory_order_release);
    ctx->panelDriverPending.store(false, std::memory_order_release);
    if (!ctx->started.load(std::memory_order_acquire)) {
        return;
    }
    // 先清脏标记再发布：发布期间新来的变化会重新申请一张 ticket
    ctx->panelDirty.store(false, std::memory_order_release);
    try {
        publishPanelSnapshot(*ctx);
    } catch (const std::exception& e) {
        ctx->log.warn(std::string{kPluginName} + ": panel snapshot failed: " + e.what());
    } catch (...) {
        ctx->log.warn(std::string{kPluginName} + ": panel snapshot failed");
    }
    if (ctx->panelDirty.load(std::memory_order_acquire)) {
        requestPanelDrive(*ctx);
    }
}

/// 状态变了：推一份快照（短时间内多次变化合并成一次）
void markPanelDirty(TavPluginCtx& ctx) {
    if (!ctx.started.load(std::memory_order_acquire)) {
        return;
    }
    ctx.panelDirty.store(true, std::memory_order_release);
    requestPanelDrive(ctx);
}

/// 客户端请求刷新 / 有客户端接入（回调在主程序 IO 线程）
void PLUGINXX_CALL onPanelRefreshEvent(const PluginxxStringView*, void* userData) {
    if (auto* ctx = static_cast<TavPluginCtx*>(userData); ctx != nullptr) {
        markPanelDirty(*ctx);
    }
}

/// 客户端在面板上换了某个模型的运行设备（回调在主程序 IO 线程）
///
/// 两种形式：
/// - 带 `model`：只改这个模型的 `backend` / `device`（写到模型声明里，与配置里的
///   `args.backend` / `args.device` 同一个字段），再把它卸掉，下次用到时按新设备加载；
/// - 不带 `model`：改插件级默认值（`devices.backend` / `devices.device`）。
/// 不碰正在被任务使用的实例（`unloadIfIdle`），避免把使用中的模型拆掉。
void PLUGINXX_CALL onDeviceControlEvent(const PluginxxStringView* payload, void* userData) {
    auto* ctx = static_cast<TavPluginCtx*>(userData);
    if (ctx == nullptr || payload == nullptr || payload->data == nullptr || payload->size <= 0) {
        return;
    }
    try {
        const auto json = utilxx_base::Json::parse(
            std::string_view{payload->data, static_cast<size_t>(payload->size)}
        );
        const std::string backend = json.value("backend", std::string{});
        const std::string model   = json.value("model", std::string{});
        const int32_t     device =
            static_cast<int32_t>(json.value("device", static_cast<int64_t>(0)));
        if (backend.empty()) {
            return;
        }

        if (model.empty()) {
            // 插件级默认值：所有没写死 backend / device 的模型都跟着变
#if AGENTXX_GGML_WITH_AUDIO
            if (ctx->audio) {
                // 先换默认值，再卸空闲实例：中间若刚好要加载，也会用到新设备
                ctx->audio->setDefaultDevice(backend, device);
            }
#endif
            size_t affected = 0;
            {
                std::lock_guard<std::mutex> lock(ctx->mutex);
                ctx->config.devices.backend = backend;
                ctx->config.devices.device  = device;
                if (ctx->pool) {
                    for (const auto& spec : ctx->config.models) {
                        if (spec.backend.empty() && spec.device < 0) {
                            (void)ctx->pool->unloadIfIdle(spec.name);
                            ++affected;
                        }
                    }
                }
            }
            ctx->log.info(
                std::string{kPluginName} + ": default audio device -> " + backend + " "
                + std::to_string(device) + " (models " + std::to_string(affected) + ")"
            );
            markPanelDirty(*ctx);
            return;
        }

        // 单个模型：改声明 + 卸掉空闲实例。声明要写两次：addModels 对已加载的条目不改
        // 声明，卸载前后的顺序不同，两次都写才能确保无论哪步先生效都落到新设备上。
        ModelSpec updated;
        bool      found = false;
        {
            std::lock_guard<std::mutex> lock(ctx->mutex);
            for (auto* list : {&ctx->config.models, &ctx->panelModels}) {
                for (auto& spec : *list) {
                    if (spec.name != model) {
                        continue;
                    }
                    spec.backend = backend;
                    spec.device  = device;
                    updated      = spec;
                    found        = true;
                }
            }
        }
        if (!found) {
            ctx->log.warn(
                std::string{kPluginName} + ": device switch for unknown model '" + model + "'"
            );
            return;
        }
        if (ctx->pool) {
            // 一次带锁完成：记新声明（含已驻留的情形）+ 空闲时立即卸载
            const bool unloaded = ctx->pool->replaceModelSpec(updated);
            ctx->log.info(
                std::string{kPluginName} + ": model '" + model + "' device -> " + backend + " "
                + std::to_string(device) + (unloaded ? " (unloaded)" : " (idle keep)")
            );
        }
        markPanelDirty(*ctx);
    } catch (const std::exception& e) {
        ctx->log.warn(std::string{kPluginName} + ": bad device control payload: " + e.what());
    }
}

/// 订阅与面板有关的两条事件：客户端刷新请求、客户端接入
asio::awaitable<void> subscribePanelEvents(TavPluginCtx& ctx) {
    if (!ctx.host || !ctx.iface.broadcasts) {
        co_return;
    }
    for (const std::string_view topic : {kPanelRefreshTopic, kClientAttachedTopic}) {
        auto result = co_await subscribePluginBroadcastAsync(
            ctx,
            nullptr,
            topic,
            &onPanelRefreshEvent,
            &ctx
        );
        if (!result.ok()) {
            ctx.log.warn(
                std::string{kPluginName} + ": subscribe '" + std::string{topic} + "' failed: "
                + (result.accepted() ? std::string{result.text()} : result.startError)
            );
        }
    }
    co_return;
}

/// 订阅设备切换频道（面板上的“更换”按钮发到这里）
asio::awaitable<void> subscribeDeviceControl(TavPluginCtx& ctx) {
    if (!ctx.host || !ctx.iface.broadcasts) {
        co_return;
    }
    auto result = co_await subscribePluginBroadcastAsync(
        ctx,
        nullptr,
        kDeviceControlTopic,
        &onDeviceControlEvent,
        &ctx
    );
    if (!result.ok()) {
        ctx.log.warn(
            std::string{kPluginName} + ": subscribe '" + std::string{kDeviceControlTopic}
            + "' failed: " + (result.accepted() ? std::string{result.text()} : result.startError)
        );
    }
    co_return;
}

} // namespace

/* ==================== 生命周期 ==================== */

namespace {

asio::awaitable<void> startSetupAsync(TavPluginCtx& ctx) {
    std::string rawArgs;
    if (ctx.iface.config && ctx.iface.config->get_plugin_args) {
        auto result = co_await tableOpAsync(
            ctx,
            [&ctx](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return ctx.iface.config->get_plugin_args(ctx.host, cb, ud, err);
            }
        );
        if (result.ok()) {
            rawArgs.assign(result.text());
        } else {
            ctx.log.warn(std::string{kPluginName} + ": cannot read plugin args, using defaults");
        }
    }

    TavConfigParse parsed = parseTavConfig(rawArgs);
    ctx.dataDir           = co_await ctx.dataDirAsync();
    for (const auto& warning : parsed.errors) {
        ctx.log.warn(std::string{kPluginName} + ": " + warning);
    }

    const uint32_t hardwareThreads = std::thread::hardware_concurrency();
    int32_t        threads         = parsed.config.devices.threads;
    if (threads <= 0) {
        threads = static_cast<int32_t>(std::max<uint32_t>(1, std::min<uint32_t>(hardwareThreads, 32)));
    }
    const std::string prefer  = parsed.config.devices.prefer;
    const std::string backend = (prefer.empty() || prefer == "auto") ? std::string{} : prefer;
#if AGENTXX_GGML_WITH_AUDIO
    // audio-cpp 的后端：devices.backend 优先，其次 devices.prefer；都空/auto 用 best
    std::string audioBackend = parsed.config.devices.backend;
    if (audioBackend.empty()) {
        audioBackend = (prefer.empty() || prefer == "auto") ? "best" : prefer;
    }
    const int32_t audioDevice = parsed.config.devices.device;
#endif

    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        ctx.config       = parsed.config;
        ctx.configErrors = parsed.errors;
        ctx.panelModels  = parsed.config.models;
    }

    ctx.env = std::make_unique<GgmlEnv>();
    // 先建好日志出口再初始化 ggml：后端注册的日志要走插件日志，不能直接写 stderr
    LogFn log = makeLogFn(ctx);
    ctx.env->ensureInitialized(log);

    ctx.llama = std::make_unique<LlamaEngine>(threads, log);
#if AGENTXX_GGML_WITH_SD
    ctx.sd = std::make_unique<SdEngine>(threads, backend, log);
#endif
#if AGENTXX_GGML_WITH_AUDIO
    ctx.audio = std::make_unique<AudioEngine>(audioBackend, audioDevice, threads, log);
    std::string audioError;
    if (!ctx.audio->initialize(audioError)) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": audio engine is unavailable: " + audioError
        );
        ctx.audio.reset();
    } else {
        ctx.audioReady = true;
    }
#endif

    EngineSet engines;
    engines.loadLlm = [&ctx](const ModelSpec& spec, std::string& error) {
        return ctx.llama->load(spec, error);
    };
#if AGENTXX_GGML_WITH_SD
    engines.loadImage = [&ctx](const ModelSpec& spec, std::string& error) {
        return ctx.sd->load(spec, error);
    };
    engines.loadVideo = [&ctx](const ModelSpec& spec, std::string& error) {
        return ctx.sd->loadVideo(spec, error);
    };
#endif
#if AGENTXX_GGML_WITH_AUDIO
    if (ctx.audio) {
        engines.loadAudio = [&ctx](const ModelSpec& spec, std::string& error) {
            return ctx.audio->load(spec, error);
        };
    }
#endif
    // OCR：设备用 devices.prefer（auto / 空 = 优先 GPU），线程数优先用模型条目自己的
    const std::string ocrDevice = (prefer.empty() || prefer == "auto") ? std::string{} : prefer;
    engines.loadOcr = [threads, ocrDevice](const ModelSpec& spec, std::string& error) {
        const int modelThreads = spec.threads > 0 ? spec.threads : threads;
        return ocr::loadPaddleOcrModel(spec, ocrDevice, modelThreads, error);
    };

    const TavConfig& config = parsed.config;
    ctx.pool = std::make_unique<ModelPool>(config, std::move(engines), ctx.dataDir);
    ctx.queue = std::make_unique<TaskQueue>(
        *ctx.pool,
        config.queue,
        [&ctx](std::string_view text) {
            ctx.log.warn(std::string{kPluginName} + ": " + std::string{text});
        }
    );
    // 队列里每次变化（排队 / 开始跑 / 模型加载完 / 空闲换出）都刷一次面板
    //
    // 行首动画由客户端渲染（`Collapse.loading`），插件不再按帧推快照。
    ctx.queue->setChangeHook([&ctx] { markPanelDirty(ctx); });
    ctx.queue->start();

    // 能力：paddle_ocr（薄前端 agentxx_paddle_ocr 经它调推理）与 queue_workers
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        ctx.liveConfig = std::make_shared<TavConfig>(parsed.config);
    }
    ctx.capabilities = std::make_shared<TavCapabilities>(
        *ctx.pool,
        *ctx.queue,
        [&ctx]() -> std::shared_ptr<TavConfig> {
            std::lock_guard<std::mutex> lock(ctx.mutex);
            return ctx.liveConfig;
        }
    );
    co_await registerTavCapabilitiesAsync(ctx, ctx.capabilities);

    std::string summary = "started: models=";
    summary += std::to_string(config.models.size());
    summary += ", budget=";
    char budgetText[64];
    std::snprintf(
        budgetText,
        sizeof(budgetText),
        "%.0fMB",
        static_cast<double>(ctx.pool->budgetBytes()) / (1024.0 * 1024.0)
    );
    summary += budgetText;
    summary += ", threads=" + std::to_string(threads);
    summary += ", devices=" + ctx.env->summary();
    summary += ", llama=" + LlamaEngine::version();
#if AGENTXX_GGML_WITH_SD
    summary += ", sd=" + SdEngine::version();
#else
    summary += ", sd=disabled";
#endif
#if AGENTXX_GGML_WITH_AUDIO
    if (ctx.audio) {
        summary += ", audio=" + AudioEngine::version();
    } else {
        summary += ", audio=unavailable";
    }
#else
    summary += ", audio=disabled";
#endif
    ctx.log.info(std::string{kPluginName} + ": " + summary);
    if (config.models.empty()) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": no model is configured; set plugin args models in the yaml plugin list"
        );
    }

    // 侧边栏面板: 先订阅客户端的刷新请求与接入事件，再推第一份快照
    ctx.started.store(true, std::memory_order_release);
    co_await subscribePanelEvents(ctx);
    co_await subscribeDeviceControl(ctx);
    markPanelDirty(ctx);
    co_return;
}

asio::awaitable<void> mountSetupAsync(
    TavPluginCtx&          ctx,
    ScopeRef               agentRef,
    std::shared_ptr<TavConfig> config
) {
    const int64_t timeoutMs = config->queue.defaultTimeoutMs;

    // ---- 状态 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolStatus)).build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolStatus,
            "Show the local inference runtime state: configured models, which are resident, "
            "memory budget and usage, queue depth and recent errors. Call this before choosing "
            "a model name or when a model load fails.",
            schema,
            onWorkerAsync([config](TavPluginCtx& c, std::string_view, std::string_view, std::string_view, const PluginxxCancelToken*) -> ToolResult {
                utilxx_base::Json root = utilxx_base::Json::object();
                root["plugin"] = std::string{kPluginName};
                root["llama_version"] = LlamaEngine::version();
#if AGENTXX_GGML_WITH_SD
                root["sd_version"] = SdEngine::version();
#else
                root["sd_version"] = "disabled";
#endif
#if AGENTXX_GGML_WITH_AUDIO
                root["audio_version"] = c.audio ? AudioEngine::version() : "unavailable";
#else
                root["audio_version"] = "disabled";
#endif
                root["devices"]       = c.env ? c.env->summary() : "not initialized";
                if (c.pool) {
                    root["models"] = utilxx_base::Json::parse(c.pool->statusJson());
                }
                if (c.queue) {
                    root["queue"] = utilxx_base::Json::parse(c.queue->statusJson());
                }
                root["configured_models"] = static_cast<int64_t>(config->models.size());
                utilxx_base::Json errors = utilxx_base::Json::array();
                for (const auto& message : c.configErrors) {
                    errors.push_back(message);
                }
                root["config_warnings"] = std::move(errors);
                return ToolResult::ok(root.dump(2));
            })
        );
    }

    // ---- 文本生成 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolLlm))
                          .string("prompt", "The user message to answer.", true)
                          .string("system", "Optional system instruction.")
                          .string("model", "Model name from the plugin config; optional when only one text model is configured.")
                          .integer("n_predict", "Maximum tokens to generate (-n); 0 uses the model setting.", false, 0)
                          .number("temp", "Sampling temperature (--temp); negative uses the model setting.", false, -1.0)
                          .number("top_p", "Nucleus sampling probability (--top-p).", false, -1.0)
                          .integer("top_k", "Top-k sampling cutoff (--top-k).", false, 0)
                          .integer("seed", "Random seed (--seed); 0 picks a random seed.", false, 0)
                          .string("chat_template", "Chat template override (--chat-template); empty uses the model template.")
                          .stringArray("stop", "Strings that stop generation when they appear.")
                          .build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolLlm,
            "Generate text with a local llama.cpp model. Use this for chat, rewriting, and reasoning "
            "that must stay on this machine. The answer is returned as plain text.",
            schema,
            onWorkerAsync([config, timeoutMs](TavPluginCtx& c, std::string_view argsJson, std::string_view, std::string_view, const PluginxxCancelToken* cancel) -> ToolResult {
                ArgReader   reader(argsJson);
                std::string prompt = reader.get<std::string>("prompt").value_or("");
                if (prompt.empty()) {
                    return ToolResult::fail("prompt is required");
                }
                std::string      error;
                const ModelSpec* spec = pickModel(*config, ModelKind::Text, reader.get<std::string>("model").value_or(""), error);
                if (spec == nullptr) {
                    return ToolResult::fail(error);
                }

                // 工具参数覆盖模型 args；没给就用模型配置
                LlmRequest request;
                request.prompt = std::move(prompt);
                request.system = reader.get<std::string>("system").value_or("");
                request.maxTokens = static_cast<int32_t>(reader.get<int64_t>("n_predict").value_or(0));
                if (request.maxTokens <= 0) {
                    request.maxTokens = spec->maxTokens;
                }
                if (request.maxTokens <= 0) {
                    request.maxTokens = 512;
                }
                const double temperature = reader.get<double>("temp").value_or(-1.0);
                request.temperature = temperature >= 0.0
                                          ? static_cast<float>(temperature)
                                          : (spec->temperature >= 0.0f ? spec->temperature : 0.8f);
                const double topP = reader.get<double>("top_p").value_or(-1.0);
                request.topP      = topP >= 0.0
                                        ? static_cast<float>(topP)
                                        : (spec->topP >= 0.0f ? spec->topP : 0.95f);
                const int64_t topK = reader.get<int64_t>("top_k").value_or(0);
                request.topK       = static_cast<int32_t>(topK > 0 ? topK : spec->topK);
                if (request.topK <= 0) {
                    request.topK = 40;
                }
                request.seed = static_cast<uint32_t>(
                    std::max<int64_t>(0, reader.get<int64_t>("seed").value_or(spec->seed))
                );
                request.chatTemplate = reader.get<std::string>("chat_template").value_or(spec->chatTemplate);
                request.stop         = reader.get<std::vector<std::string>>("stop").value_or(std::vector<std::string>{});
                JobOutcome outcome = runJob(
                    c,
                    std::string{kToolLlm},
                    spec->name,
                    [request](ResidentModel& resident, const CancelCheck& jobCancel, JobOutcome& out) {
                        if (!resident.llm) {
                            out.error = "model is not a text model";
                            return;
                        }
                        LlmResult   result;
                        std::string generateError;
                        if (!resident.llm->generate(request, result, jobCancel, generateError)) {
                            out.error    = generateError;
                            out.canceled = jobCancel();
                            return;
                        }
                        out.ok     = true;
                        out.output = result.text;
                    },
                    timeoutMs,
                    cancel,
                    error
                );
                return toToolResult(outcome, cancel);
            })
        );
    }

#if AGENTXX_GGML_WITH_SD
    // ---- 图片生成 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolImage))
                          .string("prompt", "What the image should show.", true)
                          .string("negative_prompt", "What to avoid in the image (--negative-prompt).")
                          .string("model", "Model name from the plugin config; optional when only one image model is configured.")
                          .integer("width", "Image width (--width); 0 uses the model setting.", false, 0)
                          .integer("height", "Image height (--height); 0 uses the model setting.", false, 0)
                          .integer("steps", "Diffusion steps (--steps); 0 uses the model setting.", false, 0)
                          .number("cfg_scale", "Classifier-free guidance scale (--cfg-scale); negative uses the model setting.", false, -1.0)
                          .integer("seed", "Random seed (--seed); -1 picks a random seed.", false, -1)
                          .integer("batch_count", "Images per run (--batch-count); 0 uses the model setting.", false, 0)
                          .string("sampling_method", "Sampler name (--sampling-method), e.g. euler; empty uses the model setting.")
                          .string("output_path", "File path for the PNG output. Relative paths are resolved against the session working directory.", true)
                          .build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolImage,
            "Generate an image with a local stable-diffusion.cpp model and save it as PNG. "
            "Returns the written file paths as JSON.",
            schema,
            [config, timeoutMs, agentRef](TavPluginCtx& c, std::string_view argsJson, std::string_view tid, std::string_view workDir, const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader pathReader(argsJson);
                // 输出文件写权限: 未获批准时询问
                auto problem = co_await pathPermissionProblem(
                    c,
                    agentRef,
                    PermissionScope::Write,
                    kToolImage,
                    argsJson,
                    tid,
                    {normalizePath(workDir, pathReader.get<std::string>("output_path").value_or(""))},
                    "output file"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                std::string argsCopy{argsJson};
                std::string workDirCopy{workDir};
                co_return co_await offloadAsync(c, [&c, config, timeoutMs, argsCopy, workDirCopy, cancel]() -> ToolResult {
                    ArgReader    reader(argsCopy);
                    ImageRequest request;
                    request.prompt         = reader.get<std::string>("prompt").value_or("");
                    request.negativePrompt = reader.get<std::string>("negative_prompt").value_or("");
                    request.outputPath     = normalizePath(workDirCopy, reader.get<std::string>("output_path").value_or(""));
                    if (request.prompt.empty()) {
                        return ToolResult::fail("prompt is required");
                    }
                    if (request.outputPath.empty()) {
                        return ToolResult::fail("output_path is required");
                    }
                    // 0 / 负数表示没指定，让模型 args 里的选项表键决定
                    request.width      = static_cast<int32_t>(reader.get<int64_t>("width").value_or(0));
                    request.height     = static_cast<int32_t>(reader.get<int64_t>("height").value_or(0));
                    request.steps      = static_cast<int32_t>(reader.get<int64_t>("steps").value_or(0));
                    request.batchCount = static_cast<int32_t>(reader.get<int64_t>("batch_count").value_or(0));
                    request.cfgScale   = static_cast<float>(reader.get<double>("cfg_scale").value_or(-1.0));
                    if (const auto seed = reader.get<int64_t>("seed"); seed) {
                        request.seed = *seed;
                    }
                    request.sampler = reader.get<std::string>("sampling_method").value_or("");

                    std::string      error;
                    const ModelSpec* spec = pickModel(*config, ModelKind::Image, reader.get<std::string>("model").value_or(""), error);
                    if (spec == nullptr) {
                        return ToolResult::fail(error);
                    }
                    JobOutcome outcome = runJob(
                        c,
                        std::string{kToolImage},
                        spec->name,
                        [request](ResidentModel& resident, const CancelCheck& jobCancel, JobOutcome& out) {
                            if (!resident.image) {
                                out.error = "model is not an image model";
                                return;
                            }
                            ImageResult result;
                            std::string generateError;
                            if (!resident.image->generate(request, result, jobCancel, generateError)) {
                                out.error    = generateError;
                                out.canceled = jobCancel();
                                return;
                            }
                            utilxx_base::Json json = utilxx_base::Json::object();
                            utilxx_base::Json paths = utilxx_base::Json::array();
                            for (const auto& path : result.paths) {
                                paths.push_back(path);
                            }
                            json["paths"]  = std::move(paths);
                            json["width"]  = result.width;
                            json["height"] = result.height;
                            out.ok         = true;
                            out.output     = json.dump(2);
                        },
                        timeoutMs,
                        cancel,
                        error
                    );
                    return toToolResult(outcome, cancel);
                });
            }
        );
    }

    // ---- 视频生成 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolVideo))
                          .string("prompt", "What the video should show and sound like.", true)
                          .string("negative_prompt", "What to avoid in the video (negative_prompt).")
                          .string("model", "Model name from the plugin config; optional when only one video model is configured.")
                          .integer("width", "Video width (width); 0 uses the model setting.", false, 0)
                          .integer("height", "Video height (height); 0 uses the model setting.", false, 0)
                          .number("seconds", "Clip length in seconds; 0 uses the model setting or video_frames.", false, 0.0)
                          .integer("fps", "Frames per second (fps); 0 uses the model setting.", false, 0)
                          .integer("video_frames", "Frames to generate; 0 uses seconds x fps or the model setting.", false, 0)
                          .integer("steps", "Diffusion steps (sample.steps); 0 uses the model setting.", false, 0)
                          .number("cfg_scale", "Classifier-free guidance scale; negative uses the model setting.", false, -1.0)
                          .integer("seed", "Random seed; -1 picks a random seed.", false, -1)
                          .string("sampling_method", "Sampler name (sample.method), e.g. euler; empty uses the model setting.")
                          .string("output_path", "File path for the video output (AVI / WebM / WebP / MP4 by extension). Relative paths are resolved against the session working directory.", true)
                          .build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolVideo,
            "Generate a video (with its soundtrack when the model produces one) with a local stable-diffusion.cpp model "
            "and save it to a file. Returns the written file path, size, frame rate, frame count and audio info as JSON.",
            schema,
            [config, timeoutMs, agentRef](TavPluginCtx& c, std::string_view argsJson, std::string_view tid, std::string_view workDir, const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader pathReader(argsJson);
                // 输出文件写权限: 未获批准时询问
                auto problem = co_await pathPermissionProblem(
                    c,
                    agentRef,
                    PermissionScope::Write,
                    kToolVideo,
                    argsJson,
                    tid,
                    {normalizePath(workDir, pathReader.get<std::string>("output_path").value_or(""))},
                    "output file"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                std::string argsCopy{argsJson};
                std::string workDirCopy{workDir};
                co_return co_await offloadAsync(c, [&c, config, timeoutMs, argsCopy, workDirCopy, cancel]() -> ToolResult {
                    ArgReader    reader(argsCopy);
                    VideoRequest request;
                    request.prompt         = reader.get<std::string>("prompt").value_or("");
                    request.negativePrompt = reader.get<std::string>("negative_prompt").value_or("");
                    request.outputPath     = normalizePath(workDirCopy, reader.get<std::string>("output_path").value_or(""));
                    if (request.prompt.empty()) {
                        return ToolResult::fail("prompt is required");
                    }
                    if (request.outputPath.empty()) {
                        return ToolResult::fail("output_path is required");
                    }
                    request.width       = static_cast<int32_t>(reader.get<int64_t>("width").value_or(0));
                    request.height      = static_cast<int32_t>(reader.get<int64_t>("height").value_or(0));
                    request.fps         = static_cast<int32_t>(reader.get<int64_t>("fps").value_or(0));
                    request.videoFrames = static_cast<int32_t>(reader.get<int64_t>("video_frames").value_or(0));
                    request.steps       = static_cast<int32_t>(reader.get<int64_t>("steps").value_or(0));
                    request.cfgScale    = static_cast<float>(reader.get<double>("cfg_scale").value_or(-1.0));
                    if (const auto seed = reader.get<int64_t>("seed"); seed) {
                        request.seed = *seed;
                    }
                    request.sampler = reader.get<std::string>("sampling_method").value_or("");
                    // 没直接给帧数时用时长算：秒数 x 帧率（模型会再按自家网格对齐）
                    const double seconds = reader.get<double>("seconds").value_or(0.0);
                    if (request.videoFrames <= 0 && seconds > 0.0 && request.fps > 0) {
                        request.videoFrames = static_cast<int32_t>(seconds * static_cast<double>(request.fps) + 0.5);
                    }

                    std::string      error;
                    const ModelSpec* spec = pickModel(*config, ModelKind::Video, reader.get<std::string>("model").value_or(""), error);
                    if (spec == nullptr) {
                        return ToolResult::fail(error);
                    }
                    JobOutcome outcome = runJob(
                        c,
                        std::string{kToolVideo},
                        spec->name,
                        [request](ResidentModel& resident, const CancelCheck& jobCancel, JobOutcome& out) {
                            if (!resident.video) {
                                out.error = "model is not a video model";
                                return;
                            }
                            VideoResult result;
                            std::string generateError;
                            if (!resident.video->generate(request, result, jobCancel, generateError)) {
                                out.error    = generateError;
                                out.canceled = jobCancel();
                                return;
                            }
                            utilxx_base::Json json = utilxx_base::Json::object();
                            json["path"]    = result.path;
                            json["width"]   = result.width;
                            json["height"]  = result.height;
                            json["fps"]     = result.fps;
                            json["frames"]  = result.frames;
                            json["seconds"] = result.seconds;
                            if (result.hasAudio) {
                                utilxx_base::Json audio = utilxx_base::Json::object();
                                audio["sample_rate"] = result.audioSampleRate;
                                audio["channels"]    = result.audioChannels;
                                audio["seconds"]     = result.audioSeconds;
                                json["audio"]        = std::move(audio);
                            }
                            out.ok     = true;
                            out.output = json.dump(2);
                        },
                        timeoutMs,
                        cancel,
                        error
                    );
                    return toToolResult(outcome, cancel);
                });
            }
        );
    }

#endif

#if AGENTXX_GGML_WITH_AUDIO
    // ---- 语音识别 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolAsr))
                          .string("audio_path", "Local WAV file to transcribe. Relative paths are resolved against the session working directory.", true)
                          .string("model", "Model name from the plugin config; optional when only one ASR model is configured.")
                          .string("language", "Optional language hint, e.g. zh or en.")
                          .string("vad_path", "Optional VAD model file used to split the audio before recognition; empty uses the bundled silero_vad.")
                          .build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolAsr,
            "Transcribe a local WAV file to text with a local audio.cpp model (speech recognition).",
            schema,
            [config, timeoutMs, agentRef](TavPluginCtx& c, std::string_view argsJson, std::string_view tid, std::string_view workDir, const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader pathReader(argsJson);
                // 输入文件读权限: 未获批准的合并成一次询问 (vad_path 可空, 空的不进查询)
                auto problem = co_await pathPermissionProblem(
                    c,
                    agentRef,
                    PermissionScope::Read,
                    kToolAsr,
                    argsJson,
                    tid,
                    {normalizePath(workDir, pathReader.get<std::string>("audio_path").value_or("")),
                     normalizePath(workDir, pathReader.get<std::string>("vad_path").value_or(""))},
                    "input file"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                std::string argsCopy{argsJson};
                std::string workDirCopy{workDir};
                co_return co_await offloadAsync(c, [&c, config, timeoutMs, argsCopy, workDirCopy, cancel]() -> ToolResult {
                    ArgReader  reader(argsCopy);
                    AsrRequest request;
                    request.audioPath = normalizePath(
                        workDirCopy,
                        reader.get<std::string>("audio_path").value_or("")
                    );
                    request.language  = reader.get<std::string>("language").value_or("");
                    if (request.audioPath.empty()) {
                        return ToolResult::fail("audio_path is required");
                    }
                    std::string      error;
                    const ModelSpec* spec = pickModel(*config, ModelKind::Asr, reader.get<std::string>("model").value_or(""), error);
                    if (spec == nullptr) {
                        return ToolResult::fail(error);
                    }
                    // 模型 args 里的会话选项由引擎合并；这里只处理工具级覆盖
                    const std::string vadPath = normalizePath(workDirCopy, reader.get<std::string>("vad_path").value_or(""));
                    if (!vadPath.empty()) {
                        const std::string family = spec->family.empty() ? "sense_asr" : spec->family;
                        request.options.emplace_back(family + ".vad_model_path", vadPath);
                    }
                    JobOutcome outcome = runJob(
                        c,
                        std::string{kToolAsr},
                        spec->name,
                        [request](ResidentModel& resident, const CancelCheck& jobCancel, JobOutcome& out) {
                            if (!resident.audio) {
                                out.error = "model is not an audio model";
                                return;
                            }
                            AsrResult   result;
                            std::string runError;
                            if (!resident.audio->transcribe(request, result, jobCancel, runError)) {
                                out.error    = runError;
                                out.canceled = jobCancel();
                                return;
                            }
                            utilxx_base::Json json = utilxx_base::Json::object();
                            json["text"] = result.text;
                            if (!result.language.empty()) {
                                json["language"] = result.language;
                            }
                            if (result.seconds > 0.0) {
                                json["seconds"] = result.seconds;
                            }
                            out.ok     = true;
                            out.output = json.dump(2);
                        },
                        timeoutMs,
                        cancel,
                        error
                    );
                    return toToolResult(outcome, cancel);
                });
            }
        );
    }

    // ---- 语音合成 ----
    {
        auto schema = (co_await schemaOfAsync(ctx, kToolTts))
                          .string("text", "Text to speak.", true)
                          .string("model", "Model name from the plugin config; optional when only one TTS model is configured.")
                          .string("language", "Optional language hint, e.g. zh or en.")
                          .string("voice_id", "Built-in voice name of the model (--voice-id), e.g. alba; empty uses the model setting.")
                          .string("voice_ref", "Reference WAV for voice cloning (--voice-ref); empty uses the model setting.")
                          .string("output_path", "File path for the WAV output. Relative paths are resolved against the session working directory.", true)
                          .build();
        co_await toolAsync(
            ctx,
            agentRef,
            kToolTts,
            "Synthesize speech from text with a local audio.cpp model (text to speech) and save it as WAV. "
            "Models that need a voice accept voice_id (built-in name) or voice_ref (reference WAV).",
            schema,
            [config, timeoutMs, agentRef](TavPluginCtx& c, std::string_view argsJson, std::string_view tid, std::string_view workDir, const PluginxxCancelToken* cancel) -> asio::awaitable<ToolResult> {
                ArgReader pathReader(argsJson);
                // 输出文件写权限: 未获批准时询问
                auto problem = co_await pathPermissionProblem(
                    c,
                    agentRef,
                    PermissionScope::Write,
                    kToolTts,
                    argsJson,
                    tid,
                    {normalizePath(workDir, pathReader.get<std::string>("output_path").value_or(""))},
                    "output file"
                );
                if (!problem.empty()) {
                    co_return ToolResult::fail(std::move(problem));
                }
                // 参考音频读权限: 未获批准时询问 (voice_ref 可空, 空的不进查询)
                auto inputProblem = co_await pathPermissionProblem(
                    c,
                    agentRef,
                    PermissionScope::Read,
                    kToolTts,
                    argsJson,
                    tid,
                    {normalizePath(workDir, pathReader.get<std::string>("voice_ref").value_or(""))},
                    "reference audio file"
                );
                if (!inputProblem.empty()) {
                    co_return ToolResult::fail(std::move(inputProblem));
                }
                std::string argsCopy{argsJson};
                std::string workDirCopy{workDir};
                co_return co_await offloadAsync(c, [&c, config, timeoutMs, argsCopy, workDirCopy, cancel]() -> ToolResult {
                    ArgReader    reader(argsCopy);
                    TtsRequest   request;
                    request.text       = reader.get<std::string>("text").value_or("");
                    request.language   = reader.get<std::string>("language").value_or("");
                    request.voiceId    = reader.get<std::string>("voice_id").value_or("");
                    request.voicePath  = normalizePath(
                        workDirCopy,
                        reader.get<std::string>("voice_ref").value_or("")
                    );
                    request.outputPath = normalizePath(workDirCopy, reader.get<std::string>("output_path").value_or(""));
                    if (request.text.empty()) {
                        return ToolResult::fail("text is required");
                    }
                    if (request.outputPath.empty()) {
                        return ToolResult::fail("output_path is required");
                    }
                    std::string      error;
                    const ModelSpec* spec = pickModel(*config, ModelKind::Tts, reader.get<std::string>("model").value_or(""), error);
                    if (spec == nullptr) {
                        return ToolResult::fail(error);
                    }
                    JobOutcome outcome = runJob(
                        c,
                        std::string{kToolTts},
                        spec->name,
                        [request](ResidentModel& resident, const CancelCheck& jobCancel, JobOutcome& out) {
                            if (!resident.audio) {
                                out.error = "model is not an audio model";
                                return;
                            }
                            TtsResult   result;
                            std::string runError;
                            if (!resident.audio->speak(request, result, jobCancel, runError)) {
                                out.error    = runError;
                                out.canceled = jobCancel();
                                return;
                            }
                            utilxx_base::Json json = utilxx_base::Json::object();
                            json["path"]        = result.path;
                            json["sample_rate"] = result.sampleRate;
                            json["channels"]    = result.channels;
                            json["seconds"]     = result.seconds;
                            out.ok     = true;
                            out.output = json.dump(2);
                        },
                        timeoutMs,
                        cancel,
                        error
                    );
                    return toToolResult(outcome, cancel);
                });
            }
        );
    }
#endif

    co_return;
}

void startEntry(TavPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString* error) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml start: host has no pluginxx.tasks");
        }
        return;
    }
    auto later = finishLater(notify);
    ctx.spawn([later](TavPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await startSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
}

void* mountEntry(
    TavPluginCtx&                      ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify || spec == nullptr) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml mount: notify and spec are required");
        }
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml mount: host has no pluginxx.tasks");
        }
        return nullptr;
    }
    auto config = snapshotConfig(ctx);
    if (spec != nullptr && spec->config_json.data != nullptr && spec->config_json.size > 0) {
        const std::string_view overrideJson(
            spec->config_json.data,
            static_cast<size_t>(spec->config_json.size)
        );
        TavConfigParse merged = mergeTavConfig(*config, overrideJson);
        for (const auto& warning : merged.errors) {
            ctx.log.warn(std::string{kPluginName} + ": " + warning);
        }
        config = std::make_shared<TavConfig>(std::move(merged.config));
        if (ctx.pool) {
            ctx.pool->addModels(config->models);
        }
        // 面板要能看到这次挂载新增/覆盖的模型
        {
            std::lock_guard<std::mutex> lock(ctx.mutex);
            for (const auto& model : config->models) {
                auto existing = std::find_if(
                    ctx.panelModels.begin(),
                    ctx.panelModels.end(),
                    [&model](const ModelSpec& item) { return item.name == model.name; }
                );
                if (existing == ctx.panelModels.end()) {
                    ctx.panelModels.push_back(model);
                } else {
                    *existing = model;
                }
            }
            // 能力 paddle_ocr 也跟着这份配置走
            ctx.liveConfig = config;
        }
        markPanelDirty(ctx);
    }

    auto        later    = finishLater(notify);
    const AgentRef agentRef(*spec);
    ctx.spawn([later, agentRef, config](TavPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await mountSetupAsync(c, agentRef, config);
            // 挂载完成时插件已经是运行状态：这时推一份，晚接入的客户端能立刻看到模型
            markPanelDirty(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

void unmountEntry(TavPluginCtx&, void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

void stopEntry(TavPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 先关面板：之后不再发布，已申请的驱动请求也不再落到本实例上
    ctx.started.store(false, std::memory_order_release);
    if (auto* driver = ctx.panelDriver.exchange(nullptr, std::memory_order_acq_rel);
        driver != nullptr && ctx.iface.scheduler && ctx.iface.scheduler->cancel_driver) {
        ctx.iface.scheduler->cancel_driver(driver);
    }
    ctx.panelDriverPending.store(false, std::memory_order_release);

    // 再停队列（它可能正在跑一次推理），然后释放模型，最后释放引擎。
    if (ctx.queue) {
        ctx.queue->stop();
        ctx.queue.reset();
    }
    if (ctx.pool) {
        ctx.pool->unloadAll();
        ctx.pool.reset();
    }
#if AGENTXX_GGML_WITH_SD
    ctx.sd.reset();
#endif
#if AGENTXX_GGML_WITH_AUDIO
    ctx.audio.reset();
#endif
    ctx.llama.reset();
    ctx.env.reset();
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

} // namespace

/// 插件描述：按编进来的引擎写工具名（移动端只编 llama.cpp 与 OCR）
#if AGENTXX_GGML_WITH_SD && AGENTXX_GGML_WITH_AUDIO
constexpr std::string_view kPluginDescription =
    "Local text / audio / image / video inference: llama.cpp (text), audio.cpp (ASR/TTS), "
    "stable-diffusion.cpp (images and video), paddle-ocr (OCR), one shared model pool and task queue "
    "(tools ggml_status, llm_generate, image_generate, video_generate, audio_transcribe, audio_speak; "
    "capabilities paddle_ocr, queue_workers); client side adds a sidebar panel listing each model's state";
#elif AGENTXX_GGML_WITH_SD
constexpr std::string_view kPluginDescription =
    "Local text and image inference: llama.cpp (text), stable-diffusion.cpp (images and video), "
    "paddle-ocr (OCR), one shared model pool and task queue "
    "(tools ggml_status, llm_generate, image_generate, video_generate; "
    "capabilities paddle_ocr, queue_workers); client side adds a sidebar panel listing each model's state";
#elif AGENTXX_GGML_WITH_AUDIO
constexpr std::string_view kPluginDescription =
    "Local text and speech inference: llama.cpp (text), audio.cpp (ASR/TTS), paddle-ocr (OCR), "
    "one shared model pool and task queue "
    "(tools ggml_status, llm_generate, audio_transcribe, audio_speak; "
    "capabilities paddle_ocr, queue_workers); client side adds a sidebar panel listing each model's state";
#else
constexpr std::string_view kPluginDescription =
    "Local text and OCR inference: llama.cpp (text), paddle-ocr (OCR), "
    "one shared model pool and task queue (tools ggml_status, llm_generate; "
    "capabilities paddle_ocr, queue_workers); client side adds a sidebar panel listing each model's state";
#endif

AGENTXX_AGENT_PLUGIN_EXPORT(
    TavPluginCtx,
    "agentxx_ggml",
    "0.3.0",
    kPluginDescription,
    startEntry,
    stopEntry,
    mountEntry,
    unmountEntry
)
