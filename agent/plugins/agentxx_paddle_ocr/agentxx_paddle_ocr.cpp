/// agentxx_paddle_ocr —— 本地 PaddleOCR 文字识别插件
///
/// 提供:
/// - 工具 `paddle_ocr`: 识别本地图片文字, 可保留段落结构并按 markdown 输出;
/// - 能力 `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 供主程序或其他插件调用
///   (能力与端无关: agent / client 两端入口都登记它)。
///
/// 后端只有 PP-OCRv6 (检测 + 识别), 链接 ONNX Runtime 在本进程内推理。
/// 方向分类、版面、表格、公式、去扭曲都是可选阶段: 配置里给了对应模型路径才启用。
/// 识别在插件自己的线程上排队执行, 模型常驻, 空闲超时后释放内存。
///
/// 配置来自插件参数 (yaml `plugin.list[].args`), 每 agent 的挂载参数可覆盖。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "utilxx_base/json.h"

#include "ocr_config.h"
#include "ocr_service.h"
#include "ocr_worker.h"

#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

using namespace agentxx::plugin;
using namespace agentxx_paddle_ocr;

namespace {

constexpr std::string_view kPluginName = "agentxx_paddle_ocr";
constexpr std::string_view kToolName   = "paddle_ocr";
constexpr std::string_view kCapability = "ocr";

constexpr std::string_view kToolDepict
    = "OCR a local image file with PP-OCRv6 and return the text. Detects text lines, "
      "recognizes them, and keeps line/paragraph structure. Optional layout, table and "
      "formula stages start only when their model paths are configured.";

constexpr std::string_view kImageDesc
    = "Local image file (PNG/JPG/BMP/WebP/GIF). Relative paths are resolved against the "
      "session working directory. Download network images to a temporary file first.";

constexpr std::string_view kKeepStructureDesc
    = "Default `true`: keep line breaks and paragraphs. `false` joins all text in reading "
      "order into one paragraph.";

constexpr std::string_view kMarkdownDesc
    = "Default `true`: output Markdown (blank line between paragraphs, lists and headings "
      "normalized). `false` outputs plain text.";

constexpr std::string_view kWithBoxesDesc
    = "Default `false`. When `true`, append a JSON object with the detected regions and "
      "text lines (with pixel bounding boxes) for diagnostics.";

/// 插件实例状态 (多实例约定: 状态只放这里; agent / client 两端各有一份)
struct PaddleOcrInstance {
    std::mutex                 configMutex;
    OcrConfig                  config;
    std::unique_ptr<OcrWorker> worker;
};

/// agent 侧上下文: 除状态外还提供工具 / 权限注册
struct PaddleOcrCtx : public PluginBase, public PaddleOcrInstance {};

/// client 侧上下文: 只登记能力 (工具留在 agent 侧)
struct PaddleOcrClientCtx : public ClientPluginBase, public PaddleOcrInstance {};

CancelCheck makeCancelCheck(const PluginxxCancelToken* token) {
    return [token]() {
        return token != nullptr && token->is_requested != nullptr
               && token->is_requested(token) != 0;
    };
}

template<typename Ctx>
OcrConfig snapshotConfig(Ctx& ctx) {
    std::lock_guard<std::mutex> lock(ctx.configMutex);
    return ctx.config;
}

/// 把参数读成请求; 两种命名都接受 (工具用下划线, 能力用驼峰)
OcrRequest parseRequest(std::string_view argsJson) {
    ArgReader reader(argsJson);
    OcrRequest request;
    if (auto value = reader.get<std::string>("image"); value.has_value()) {
        request.image = *value;
    }
    if (auto value = reader.get<bool>("keep_structure"); value.has_value()) {
        request.keepStructure = *value;
    } else if (auto camel = reader.get<bool>("keepStructure"); camel.has_value()) {
        request.keepStructure = *camel;
    }
    if (auto value = reader.get<bool>("markdown"); value.has_value()) {
        request.markdown = *value;
    }
    if (auto value = reader.get<bool>("with_boxes"); value.has_value()) {
        request.withBoxes = *value;
    } else if (auto camel = reader.get<bool>("withBoxes"); camel.has_value()) {
        request.withBoxes = *camel;
    }
    if (auto value = reader.get<std::string>("work_dir"); value.has_value()) {
        request.workDir = *value;
    } else if (auto camel = reader.get<std::string>("workDir"); camel.has_value()) {
        request.workDir = *camel;
    }
    return request;
}

/// 把任务交给工作线程并等结果; 工作线程不在时返回错误
///
/// - 提交前已经取消: 不再交任务, 直接回 canceled;
/// - 等待时每 50ms 看一次取消与总超时 (`OcrConfig::taskTimeoutMs`, 0 = 不限),
///   取消 / 超时后不再等结果 (任务由工作线程自己收尾, 结果无人接收也不会出错)。
template<typename Ctx>
OcrOutcome runOnWorker(Ctx& ctx, OcrTask task, const PluginxxCancelToken* cancel) {
    OcrWorker* worker = ctx.worker.get();
    if (worker == nullptr) {
        OcrOutcome outcome;
        outcome.error = "OCR worker is not running";
        return outcome;
    }
    const CancelCheck isCanceled = makeCancelCheck(cancel);
    if (isCanceled()) {
        OcrOutcome outcome;
        outcome.error = "canceled";
        return outcome;
    }
    const int timeoutMs = task.config.taskTimeoutMs;
    auto      promise   = std::make_shared<std::promise<OcrOutcome>>();
    auto      future    = promise->get_future();
    const bool queued   = worker->submit(std::move(task), [promise](OcrOutcome outcome) {
        try {
            promise->set_value(std::move(outcome));
        } catch (...) {
        }
    });
    if (!queued) {
        OcrOutcome outcome;
        outcome.error = "OCR worker is not running";
        return outcome;
    }
    const auto startedAt = std::chrono::steady_clock::now();
    for (;;) {
        if (future.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready) {
            return future.get();
        }
        if (isCanceled()) {
            OcrOutcome outcome;
            outcome.error = "canceled";
            return outcome;
        }
        if (timeoutMs > 0
            && std::chrono::steady_clock::now() - startedAt
                   >= std::chrono::milliseconds(timeoutMs)) {
            OcrOutcome outcome;
            outcome.error = "OCR task did not finish within " + std::to_string(timeoutMs) + " ms";
            return outcome;
        }
    }
}

/// 组一个任务: 图片在提交前解码, 推理在工作线程里做
template<typename Ctx>
OcrOutcome runRequest(
    Ctx&                       ctx,
    const OcrRequest&          request,
    const PluginxxCancelToken* cancel
) {
    if (request.image.empty()) {
        OcrOutcome outcome;
        outcome.error = "image is required";
        return outcome;
    }
    const OcrConfig config   = snapshotConfig(ctx);
    const std::string modelDir = resolveModelDir(config);
    Image             image;
    std::string       error;
    if (!loadLocalImage(request.image, request.workDir, image, error)) {
        OcrOutcome outcome;
        outcome.error = error;
        return outcome;
    }
    OcrTask task;
    task.config   = config;
    task.modelDir = modelDir;
    task.run      = [image, request, config, modelDir, cancel](OcrPipeline& pipeline) {
        return pipeline.run(
            image,
            request,
            config,
            modelDir,
            makeCancelCheck(cancel)
        );
    };
    return runOnWorker(ctx, std::move(task), cancel);
}

std::string errorJson(std::string_view message) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = false;
    json["error"]          = std::string{message};
    return json.dump();
}

/// 能力实现: 读参数 → 识别 → 结果 JSON
template<typename Ctx>
std::string runCapability(
    Ctx&                       ctx,
    std::string_view           payload,
    const PluginxxCancelToken* cancel
) {
    OcrRequest request = parseRequest(payload);
    if (request.image.empty()) {
        return errorJson("image is required");
    }
    const OcrOutcome outcome = runRequest(ctx, request, cancel);
    return ocrOutcomeToJson(outcome);
}

/// 启动阶段: 读参数、起工作线程、登记能力 (两端同形; client 侧只登记能力)
template<typename Ctx>
static asio::awaitable<void> startSetupAsync(Ctx& ctx) {
    std::string rawArgs = co_await ctx.argsJsonAsync();

    std::string parseError;
    OcrConfig   config = parseConfig(rawArgs, parseError);
    if (!parseError.empty()) {
        ctx.log.warn(std::string{kPluginName} + ": " + parseError);
    }
    // 旧版平铺写法不再生效, 启动时提示改成分组写法
    if (const std::string legacy = legacyFlatArgs(rawArgs); !legacy.empty()) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": plugin args still use flat keys, they are ignored; move them into groups: "
            + legacy
        );
    }
    {
        std::lock_guard<std::mutex> lock(ctx.configMutex);
        ctx.config = config;
    }

    ctx.worker = std::make_unique<OcrWorker>();
    std::string workerError;
    if (!ctx.worker->start(workerError)) {
        throw std::runtime_error(workerError);
    }
    ctx.worker->setLog([&ctx](std::string_view message) {
        ctx.log.info(std::string{kPluginName} + ": " + std::string{message});
    });

    // 只做提示: 模型在第一次调用时加载, 启动阶段不占内存也不阻塞
    if (config.ppocr.dir.empty()) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": ppocr.dir is not configured; set plugin args ppocr.dir to the folder "
              "that contains ppocr_v6/ (and the optional layout/)"
        );
    }
    std::string message = std::string{kPluginName} + ": model_dir="
                          + (config.ppocr.dir.empty() ? std::string{"<not set>"}
                                                      : config.ppocr.dir)
                          + ", model_size=" + config.ppocr.size;
    char        idle[64];
    std::snprintf(
        idle,
        sizeof(idle),
        ", idle_release_ms=%d",
        config.idleReleaseMs
    );
    message += idle;
    if (!config.layout.model.empty()) {
        message += ", layout enabled";
    }
    ctx.log.info(message);

    if (!ctx.iface.capabilities || !ctx.iface.capabilities->register_capability) {
        ctx.log.info(std::string{kPluginName} + ": capabilities iface unavailable");
    } else {
        co_await capabilityAsync(
            ctx,
            kCapability,
            [](Ctx& c,
               const PluginxxHost*,
               std::string_view,
               std::string_view payload) -> asio::awaitable<std::string> {
                std::string body{payload};
                co_return co_await offloadAsync(
                    c,
                    [&c, body](const PluginxxCancelToken* cancel) {
                        return runCapability(c, body, cancel);
                    }
                );
            }
        );
    }
    co_return;
}

/// 挂载事务: 注册工具与权限声明
static asio::awaitable<void>
    mountSetupAsync(PaddleOcrCtx& ctx, ScopeRef ref, std::shared_ptr<OcrConfig> config) {
    auto schema = (co_await schemaOfAsync(ctx, kToolName))
                      .string("image", kImageDesc, /*required=*/true)
                      .boolean("keep_structure", kKeepStructureDesc, false, true)
                      .boolean("markdown", kMarkdownDesc, false, true)
                      .boolean("with_boxes", kWithBoxesDesc, false, false)
                      .build();

    co_await toolAsync(
        ctx,
        ref,
        kToolName,
        kToolDepict,
        schema,
        onWorkerAsync(
            [config](
                PaddleOcrCtx&              c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view           workDir,
                const PluginxxCancelToken* cancel
            ) -> ToolResult {
                OcrRequest request = parseRequest(argsJson);
                if (request.image.empty()) {
                    return ToolResult::fail("image is required");
                }
                if (request.workDir.empty()) {
                    request.workDir = std::string{workDir};
                }
                OcrOutcome outcome = runRequest(c, request, cancel);
                if (!outcome.ok) {
                    return ToolResult::fail(outcome.error);
                }
                return ToolResult::ok(formatOcrText(outcome, request.withBoxes));
            }
        )
    );

    // 工具读取本地图片路径: 声明读作用域, 由主程序权限中间件决定是否询问
    auto permission = co_await registerReadPathPermissionAsync(ctx, ref, kToolName, "image");
    if (!permission.ok()) {
        ctx.log.info(
            std::string{kPluginName} + ": path permission not registered ("
            + (permission.accepted() ? std::string(permission.text())
                                     : permission.startError)
            + ")"
        );
    }
    co_return;
}

static void startEntry(
    PaddleOcrCtx&                ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_paddle_ocr start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_paddle_ocr start: host has no pluginxx.tasks"
            );
        }
        return;
    }
    auto later = finishLater(notify);
    ctx.spawn([later](PaddleOcrCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await startSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
    return;
}

static void* mountEntry(
    PaddleOcrCtx&                      ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_paddle_ocr mount: notify required");
        }
        return nullptr;
    }
    if (!spec) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_paddle_ocr mount: spec is null");
        }
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_paddle_ocr mount: host has no pluginxx.tasks"
            );
        }
        return nullptr;
    }
    auto        later  = finishLater(notify);
    auto        config = std::make_shared<OcrConfig>(snapshotConfig(ctx));
    if (spec != nullptr && spec->config_json.data != nullptr && spec->config_json.size > 0) {
        applyConfigJson(
            std::string_view(spec->config_json.data, static_cast<size_t>(spec->config_json.size)),
            *config
        );
        fillDefaultModelPaths(*config);
    }
    const AgentRef agentRef(*spec);
    ctx.spawn([later, agentRef, config](PaddleOcrCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await mountSetupAsync(c, agentRef, config);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

static void unmountEntry(
    PaddleOcrCtx&,
    void*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

/// 停止工作线程 (它会释放模型; 两端 stop 共用)
template<typename Ctx>
static void stopOcrWorker(Ctx& ctx) {
    if (ctx.worker) {
        ctx.worker->stop();
        ctx.worker.reset();
    }
}

static void stopEntry(PaddleOcrCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 先停工作线程 (它会释放模型), 注册项由主程序按实例撤销
    stopOcrWorker(ctx);
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_AGENT_PLUGIN_EXPORT(
    PaddleOcrCtx,
    "agentxx_paddle_ocr",
    "1.0.0",
    "Local PaddleOCR OCR with PP-OCRv6: text detection and recognition in-process "
    "(tool paddle_ocr, capability ocr)",
    startEntry,
    stopEntry,
    mountEntry,
    unmountEntry
)

// =====================================================================
// client 侧入口: 只登记 `ocr` 能力 (工具留在 agent 侧)
// =====================================================================

namespace {

static void paddleOcrClientStart(
    PaddleOcrClientCtx&           ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_paddle_ocr client start: notify required"
            );
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_paddle_ocr client start: host has no pluginxx.tasks"
            );
        }
        return;
    }
    auto later = finishLater(notify);
    ctx.spawn([later](PaddleOcrClientCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await startSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
    return;
}

static void paddleOcrClientStop(
    PaddleOcrClientCtx&           ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    stopOcrWorker(ctx);
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_CLIENT_PLUGIN_EXPORT(
    PaddleOcrClientCtx,
    "agentxx_paddle_ocr",
    "1.0.0",
    "Local PaddleOCR OCR capability on the client side: PP-OCRv6 text detection and "
    "recognition (capability ocr)",
    paddleOcrClientStart,
    paddleOcrClientStop
)
