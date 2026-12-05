/// agentxx_paddle_ocr —— 本地 PaddleOCR 文字识别插件
///
/// 提供:
/// - 工具 `paddle_ocr`: 识别图片文字, 可保留段落结构并按 markdown 输出;
/// - 能力 `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 供主程序或其他插件调用。
///
/// 后端:
/// - PP-OCRv6 (检测 + 识别) 在插件进程内用 ONNX Runtime 执行;
/// - PaddleOCR-VL-1.8 经 llama.cpp 的 llama-server (OpenAI 兼容接口) 执行,
///   适合整页文档转 markdown。未配置时自动使用 PP-OCRv6。
///
/// 配置来自插件参数 (yaml `plugin.list[].args`), 每 agent 的挂载参数可覆盖。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "utilxx_base/json.h"

#include "ocr_config.h"
#include "ocr_service.h"
#include "ppocr_engine.h"
#include "vl_client.h"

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

constexpr std::string_view kToolDepict
    = "OCR an image with local PaddleOCR models and return the text. "
      "By default PP-OCRv6 detects and recognizes text lines and keeps line/paragraph "
      "structure; when PaddleOCR-VL is configured, it can convert a whole document image "
      "to Markdown. Accepts a local image path or an http(s) URL.";

constexpr std::string_view kImageDesc
    = "Image to read: a local file path (PNG/JPG/BMP/WebP/GIF) or an http(s) URL. "
      "Relative paths are resolved against the session working directory.";

constexpr std::string_view kKeepStructureDesc
    = "Default `true`: keep line breaks and paragraphs. `false` joins all text in reading "
      "order into one paragraph.";

constexpr std::string_view kMarkdownDesc
    = "Default `true`: output Markdown (blank line between paragraphs, lists and headings "
      "normalized). `false` outputs plain text. With `backend=auto`, Markdown prefers the "
      "PaddleOCR-VL backend when it is configured.";

constexpr std::string_view kBackendDesc
    = "`auto` (default) picks PaddleOCR-VL for Markdown when configured, otherwise "
      "PP-OCRv6. `ppocr` always uses PP-OCRv6. `vl` requires PaddleOCR-VL to be reachable.";

constexpr std::string_view kWithBoxesDesc
    = "Default `false`. When `true`, append a JSON list with each text line and its "
      "bounding box (pixel coordinates) for diagnostics.";

/// 插件实例上下文 (多实例约定: 状态只放这里)
struct PaddleOcrCtx : public PluginBase {
    std::mutex                   configMutex;
    OcrConfig                    config;
    std::shared_ptr<PpOcrEngine> engine = std::make_shared<PpOcrEngine>();
    VlServerProcess              vlServer;
    std::mutex                   vlMutex;
};

CancelCheck makeCancelCheck(const PluginxxCancelToken* token) {
    return [token]() {
        return token != nullptr && token->is_requested != nullptr
               && token->is_requested(token) != 0;
    };
}

OcrConfig snapshotConfig(PaddleOcrCtx& ctx) {
    std::lock_guard<std::mutex> lock(ctx.configMutex);
    return ctx.config;
}

OcrRuntime makeRuntime(PaddleOcrCtx& ctx, const OcrConfig& config) {
    OcrRuntime runtime;
    runtime.host      = ctx.host;
    runtime.net       = ctx.iface.net;
    runtime.scheduler = ctx.iface.scheduler;
    runtime.engine    = ctx.engine.get();
    runtime.vlServer  = &ctx.vlServer;
    runtime.vlMutex   = &ctx.vlMutex;
    runtime.config    = config;
    return runtime;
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
    if (auto value = reader.get<std::string>("backend"); value.has_value()) {
        request.backend = *value;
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

std::string errorJson(std::string_view message) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = false;
    json["error"]          = std::string{message};
    return json.dump();
}

/// 能力实现: 读参数 → 识别 → 结果 JSON
std::string runCapability(
    PaddleOcrCtx&              ctx,
    std::string_view           payload,
    const PluginxxCancelToken* cancel
) {
    OcrRequest request = parseRequest(payload);
    if (request.image.empty()) {
        return errorJson("image is required");
    }
    const OcrConfig config  = snapshotConfig(ctx);
    OcrRuntime      runtime = makeRuntime(ctx, config);
    const OcrOutcome outcome = runOcr(runtime, request, makeCancelCheck(cancel));
    return ocrOutcomeToJson(outcome);
}

/// 进程级启动: 读插件参数并登记能力
static asio::awaitable<void> startSetupAsync(PaddleOcrCtx& ctx) {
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
    } else {
        ctx.log.info(
            std::string{kPluginName}
            + ": pluginxx.config unavailable, using default model paths"
        );
    }

    std::string parseError;
    OcrConfig   config = parseConfig(rawArgs, parseError);
    if (!parseError.empty()) {
        ctx.log.warn(std::string{kPluginName} + ": " + parseError);
    }
    {
        std::lock_guard<std::mutex> lock(ctx.configMutex);
        ctx.config = config;
    }

    // 只做提示: 模型在第一次调用时加载, 启动阶段不占内存也不阻塞
    ctx.log.info(
        std::string{kPluginName} + ": model_dir=" + config.modelDir
        + (config.vl.autoStart || !config.vl.baseUrl.empty() ? ", VL backend configured"
                                                            : ", VL backend not configured")
    );

    if (!ctx.iface.capabilities || !ctx.iface.capabilities->register_capability) {
        ctx.log.info(std::string{kPluginName} + ": capabilities iface unavailable");
    } else {
        co_await capabilityAsync(
            ctx,
            kCapability,
            [](PaddleOcrCtx& c,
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
                      .enumString(
                          "backend",
                          kBackendDesc,
                          {"auto", "ppocr", "vl"},
                          false,
                          "auto"
                      )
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
                OcrRuntime runtime = makeRuntime(c, *config);
                OcrOutcome outcome = runOcr(runtime, request, makeCancelCheck(cancel));
                if (!outcome.ok) {
                    return ToolResult::fail(outcome.error);
                }
                if (!outcome.vlError.empty()) {
                    // auto 模式回落时给出原因, 便于判断是服务没起还是配置不对
                    c.log.warn(
                        std::string{kPluginName} + ": VL backend unavailable, used PP-OCRv6: "
                        + outcome.vlError
                    );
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

static void stopEntry(PaddleOcrCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 结束自己启动的 llama-server; 注册项由主程序按实例撤销
    ctx.vlServer.stop();
    ctx.engine->unload();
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
    "Local PaddleOCR OCR: PP-OCRv6 text detection/recognition in-process, optional "
    "PaddleOCR-VL-1.8 document markdown via llama.cpp (tool paddle_ocr, capability ocr)",
    startEntry,
    stopEntry,
    mountEntry,
    unmountEntry
)
