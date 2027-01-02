/// agentxx_paddle_ocr —— 本地 OCR 的薄前端
///
/// 提供：
/// - 工具 `paddle_ocr`：识别本地图片文字，可保留段落结构并按 markdown 输出；
/// - 能力 `plugin.agentxx_paddle_ocr.ocr`：同一次识别，供主程序或其他插件调用。
///
/// 推理在 agentxx_ggml 插件里（模型与阈值都配在它的 OCR 模型分段里），
/// 本插件只经能力 `plugin.agentxx_ggml.paddle_ocr` 调它，再把结果整理成文字 / markdown。
/// 配置只留「传给 ggml 的模型名」与「等多久」，旧的模型 / 阈值参数会提示已搬走。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "utilxx_base/json.h"

#include "ocr_config.h"
#include "ocr_service.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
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

/// 真正做推理的能力（agentxx_ggml 插件的 OCR 能力）
constexpr std::string_view kGgmlOcrCapability = "plugin.agentxx_ggml.paddle_ocr";

constexpr std::string_view kToolDepict
    = "OCR a local image file and return the text. Detects text lines, recognizes them, and "
      "keeps line/paragraph structure. The inference runs in the agentxx_ggml plugin; layout, "
      "orientation, unwarp and table stages are used when they are configured there.";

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

/// 插件实例状态（多实例约定：状态只放这里；agent / client 两端各有一份）
struct PaddleOcrInstance {
    std::mutex configMutex;
    OcrConfig  config;
};

/// agent 侧上下文：除状态外还提供工具 / 权限注册
struct PaddleOcrCtx : public PluginBase, public PaddleOcrInstance {};

/// client 侧上下文：只登记能力（工具留在 agent 侧）
struct PaddleOcrClientCtx : public ClientPluginBase, public PaddleOcrInstance {};

bool tokenCanceled(const PluginxxCancelToken* token) {
    return token != nullptr && token->is_requested != nullptr && token->is_requested(token) != 0;
}

template<typename Ctx>
OcrConfig snapshotConfig(Ctx& ctx) {
    std::lock_guard<std::mutex> lock(ctx.configMutex);
    return ctx.config;
}

/// 把参数读成请求；两种命名都接受（工具用下划线，能力用驼峰）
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

std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

/// 图片路径按会话工作目录补全（相对路径才处理）
std::string resolveImagePath(const OcrRequest& request) {
    std::filesystem::path image = pathFromUtf8(request.image);
    if (image.is_absolute()) {
        return pathToUtf8(image);
    }
    std::filesystem::path base = pathFromUtf8(request.workDir);
    if (base.empty()) {
        std::error_code code;
        base = std::filesystem::current_path(code);
        if (code) {
            return pathToUtf8(image);
        }
    }
    return pathToUtf8((base / image).lexically_normal());
}

/// 一次能力调用的等待状态
struct PendingCapabilityCall {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done   = false;
    int32_t                 status = PLUGINXX_OPERATOR_FAILED;
    std::string             payload;
};

/// 同步调一次 ggml 的 OCR 能力并等结果（在工作池线程上用，这里会阻塞）
///
/// 能力调用本身是异步的（结果经回调交回）；等待期间每 50ms 看一次取消，取消后
/// 不再等，回调稍后到达时只写进堆上的状态对象。结果与 `TableOpResult` 同形：
/// `startError` 非空 = 没受理；否则看 `status` 与 `payload`。
TableOpResult invokeGgmlOcr(
    const PluginxxHost*                  host,
    const PluginxxCapabilitiesInterface* caps,
    std::string_view                     argsJson,
    int                                  timeoutMs,
    const PluginxxCancelToken*           cancel
) {
    TableOpResult result;
    if (caps == nullptr || caps->invoke_capability == nullptr) {
        result.startError = "host lacks the capabilities interface";
        return result;
    }
    auto  state  = std::make_shared<PendingCapabilityCall>();
    auto* holder = new std::shared_ptr<PendingCapabilityCall>(state);
    PluginxxString err{nullptr, 0};
    auto idSv   = PluginStringView::from(kGgmlOcrCapability.data(), kGgmlOcrCapability.size());
    auto argsSv = PluginStringView::from(argsJson.data(), argsJson.size());
    auto* op    = caps->invoke_capability(
        host,
        nullptr,
        &idSv,
        &argsSv,
        0,
        timeoutMs,
        [](void* ud, int32_t status, const PluginxxStringView* payload) {
            auto* hp = static_cast<std::shared_ptr<PendingCapabilityCall>*>(ud);
            auto  s  = *hp;
            delete hp;
            std::lock_guard<std::mutex> lock(s->mutex);
            s->status = status;
            if (payload != nullptr && payload->data != nullptr && payload->size > 0) {
                s->payload.assign(payload->data, static_cast<size_t>(payload->size));
            }
            s->done = true;
            s->cv.notify_all();
        },
        holder,
        &err
    );
    if (op == nullptr) {
        delete holder;
        if (err.data != nullptr) {
            result.startError.assign(err.data, static_cast<size_t>(err.size));
        }
        if (result.startError.empty()) {
            result.startError = "capability invocation was not accepted";
        }
        if (err.data != nullptr) {
            PluginString::free(host, &err);
        }
        return result;
    }
    if (err.data != nullptr) {
        PluginString::free(host, &err);
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    while (!state->done) {
        if (tokenCanceled(cancel)) {
            result.status = PLUGINXX_OPERATOR_CANCELED;
            result.payload.clear();
            return result;
        }
        state->cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    result.status  = state->status;
    result.payload = state->payload;
    return result;
}

/// 跑一次识别：校验图片路径 → 调 ggml 的 OCR 能力 → 解析并渲染结果
template<typename Ctx>
OcrOutcome runRequest(Ctx& ctx, const OcrRequest& request, const PluginxxCancelToken* cancel) {
    OcrOutcome outcome;
    if (request.image.empty()) {
        outcome.error = "image is required";
        return outcome;
    }
    if (tokenCanceled(cancel)) {
        outcome.error = "canceled";
        return outcome;
    }
    const OcrConfig   config = snapshotConfig(ctx);
    const std::string image  = resolveImagePath(request);
    std::error_code   code;
    if (!std::filesystem::exists(pathFromUtf8(image), code)) {
        outcome.error = "image file not found: " + image;
        return outcome;
    }

    utilxx_base::Json args = utilxx_base::Json::object();
    args["image"]          = image;
    if (!config.model.empty()) {
        args["model"] = config.model;
    }
    const int timeoutMs = config.taskTimeoutMs > 0 ? config.taskTimeoutMs : 0;
    const TableOpResult call = invokeGgmlOcr(
        ctx.host,
        ctx.iface.capabilities,
        args.dump(),
        timeoutMs,
        cancel
    );
    if (!call.accepted()) {
        outcome.error = "cannot call " + std::string{kGgmlOcrCapability} + ": " + call.startError;
        return outcome;
    }
    if (!call.ok()) {
        if (call.canceled() || tokenCanceled(cancel)) {
            outcome.error = "canceled";
        } else {
            outcome.error = call.payload.empty() ? std::string{"OCR failed"} : call.payload;
        }
        return outcome;
    }
    if (!parseOcrResultJson(call.payload, request, outcome)) {
        return outcome;
    }
    return outcome;
}

std::string errorJson(std::string_view message) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = false;
    json["error"]          = std::string{message};
    return json.dump();
}

/// 能力实现：读参数 → 识别 → 结果 JSON
template<typename Ctx>
std::string runCapability(
    Ctx&                       ctx,
    std::string_view           payload,
    const PluginxxCancelToken* cancel
) {
    const OcrRequest request = parseRequest(payload);
    if (request.image.empty()) {
        return errorJson("image is required");
    }
    const OcrOutcome outcome = runRequest(ctx, request, cancel);
    return ocrOutcomeToJson(outcome);
}

/// 启动阶段：读参数、登记能力（两端同形；client 侧只登记能力）
template<typename Ctx>
static asio::awaitable<void> startSetupAsync(Ctx& ctx) {
    std::string rawArgs = co_await ctx.argsJsonAsync();

    std::string parseError;
    OcrConfig   config = parseConfig(rawArgs, parseError);
    if (!parseError.empty()) {
        ctx.log.warn(std::string{kPluginName} + ": " + parseError);
    }
    // 模型与阈值已经搬到 agentxx_ggml 的 OCR 模型分段，旧键只提示不生效
    if (const std::string legacy = legacyArgsHint(rawArgs); !legacy.empty()) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": these plugin args moved to the agentxx_ggml plugin's ocr model section and are "
              "ignored here: "
            + legacy
        );
    }
    {
        std::lock_guard<std::mutex> lock(ctx.configMutex);
        ctx.config = config;
    }

    std::string message = std::string{kPluginName} + ": inference runs in agentxx_ggml";
    if (!config.model.empty()) {
        message += ", model=" + config.model;
    }
    ctx.log.info(message);

    if (!ctx.iface.capabilities || !ctx.iface.capabilities->register_capability) {
        ctx.log.info(std::string{kPluginName} + ": capabilities iface unavailable");
    } else {
        co_await capabilityAsync(
            ctx,
            kCapability,
            [](Ctx& c, const PluginxxHost*, std::string_view, std::string_view payload)
                -> asio::awaitable<std::string> {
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

/// 挂载事务：注册工具（访问图片前自己查读权限）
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
        [config, ref](
            PaddleOcrCtx&              c,
            std::string_view           argsJson,
            std::string_view           tid,
            std::string_view           workDir,
            const PluginxxCancelToken* cancel
        ) -> asio::awaitable<ToolResult> {
            OcrRequest request = parseRequest(argsJson);
            if (request.image.empty()) {
                co_return ToolResult::fail("image is required");
            }
            if (request.workDir.empty()) {
                request.workDir = std::string{workDir};
            }
            // 图片读权限: 未获批准时询问 (主程序未加载权限中间件时跳过)
            const std::string image     = resolveImagePath(request);
            auto              decisions = co_await askPathPermissionsAsync(
                c,
                ref,
                PermissionScope::Read,
                std::string{tid},
                std::string{kToolName},
                std::string{argsJson},
                {image}
            );
            if (decisions.size() == 1 && decisions[0] != PathDecision::Allow) {
                co_return ToolResult::fail(
                    "permission denied: the image is not permitted by the current permission "
                    "rules: "
                    + image + ". Choose a path the rules allow, or ask the user to allow it first."
                );
            }
            co_return co_await offloadAsync(c, [&c, request, cancel]() {
                OcrOutcome outcome = runRequest(c, request, cancel);
                if (!outcome.ok) {
                    return ToolResult::fail(outcome.error);
                }
                return ToolResult::ok(formatOcrText(outcome, request.withBoxes));
            });
        }
    );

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

static void stopEntry(PaddleOcrCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 没有自管线程，注册项由主程序按实例撤销
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_AGENT_PLUGIN_EXPORT(
    PaddleOcrCtx,
    "agentxx_paddle_ocr",
    "1.1.0",
    "Local OCR front end: text detection and recognition with markdown output (tool paddle_ocr, "
    "capability ocr); inference runs in the agentxx_ggml plugin",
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
    PaddleOcrClientCtx&,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_CLIENT_PLUGIN_EXPORT(
    PaddleOcrClientCtx,
    "agentxx_paddle_ocr",
    "1.1.0",
    "Local OCR capability on the client side (capability ocr); inference runs in the "
    "agentxx_ggml plugin",
    paddleOcrClientStart,
    paddleOcrClientStop
)
