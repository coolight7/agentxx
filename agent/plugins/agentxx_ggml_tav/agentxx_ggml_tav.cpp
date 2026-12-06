/// agentxx_ggml_tav —— 本地文本 / 音频 / 图像推理插件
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
#include "engines/sd_engine.h"
#include "runtime/ggml_env.h"
#include "runtime/model_pool.h"
#include "runtime/path_util.h"
#include "runtime/task_queue.h"
#include "tav_config.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace agentxx::plugin;
using namespace agentxx_ggml_tav;

namespace {

constexpr std::string_view kPluginName = "agentxx_ggml_tav";
constexpr std::string_view kToolStatus = "ggml_tav_status";
constexpr std::string_view kToolLlm    = "llm_generate";
constexpr std::string_view kToolImage  = "image_generate";
constexpr std::string_view kToolAsr    = "audio_transcribe";
constexpr std::string_view kToolTts    = "audio_speak";

/// 插件实例上下文（多实例约定：可变状态只放这里）
struct TavPluginCtx : public PluginBase {
    std::mutex         mutex;
    TavConfig          config;
    std::string        dataDir;
    std::vector<std::string> configErrors;

    std::unique_ptr<GgmlEnv>     env;
    std::unique_ptr<LlamaEngine> llama;
    std::unique_ptr<SdEngine>    sd;
    std::unique_ptr<AudioEngine> audio;
    std::unique_ptr<ModelPool>   pool;
    std::unique_ptr<TaskQueue>   queue;

    bool audioReady = false;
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

/// 工具参数读值：同一含义同时支持上游写法的名字与旧名字，先读前者。
std::optional<int64_t> argInt(ArgReader& reader, const char* primary, const char* alias = nullptr) {
    if (auto value = reader.get<int64_t>(primary); value) {
        return value;
    }
    if (alias != nullptr) {
        if (auto value = reader.get<int64_t>(alias); value) {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<double> argNumber(ArgReader& reader, const char* primary, const char* alias = nullptr) {
    if (auto value = reader.get<double>(primary); value) {
        return value;
    }
    if (alias != nullptr) {
        if (auto value = reader.get<double>(alias); value) {
            return value;
        }
    }
    return std::nullopt;
}

std::optional<std::string> argString(ArgReader& reader, const char* primary, const char* alias = nullptr) {
    auto value = reader.get<std::string>(primary);
    if (!value && alias != nullptr) {
        value = reader.get<std::string>(alias);
    }
    return value;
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
    const std::string audioBackend = (prefer.empty() || prefer == "auto") ? "best" : prefer;

    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        ctx.config       = parsed.config;
        ctx.configErrors = parsed.errors;
    }

    ctx.env = std::make_unique<GgmlEnv>();
    ctx.env->ensureInitialized();

    LogFn log = makeLogFn(ctx);
    ctx.llama = std::make_unique<LlamaEngine>(threads, log);
    ctx.sd    = std::make_unique<SdEngine>(threads, backend, log);
    ctx.audio = std::make_unique<AudioEngine>(audioBackend, 0, threads, log);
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

    EngineSet engines;
    engines.loadLlm = [&ctx](const ModelSpec& spec, std::string& error) {
        return ctx.llama->load(spec, error);
    };
    engines.loadImage = [&ctx](const ModelSpec& spec, std::string& error) {
        return ctx.sd->load(spec, error);
    };
    if (ctx.audio) {
        engines.loadAudio = [&ctx](const ModelSpec& spec, std::string& error) {
            return ctx.audio->load(spec, error);
        };
    }

    const TavConfig& config = parsed.config;
    ctx.pool = std::make_unique<ModelPool>(config, std::move(engines), ctx.dataDir);
    ctx.queue = std::make_unique<TaskQueue>(
        *ctx.pool,
        config.queue,
        [&ctx](std::string_view text) {
            ctx.log.warn(std::string{kPluginName} + ": " + std::string{text});
        }
    );
    ctx.queue->start();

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
    summary += ", sd=" + SdEngine::version();
    if (ctx.audio) {
        summary += ", audio=" + AudioEngine::version();
    } else {
        summary += ", audio=unavailable";
    }
    ctx.log.info(std::string{kPluginName} + ": " + summary);
    if (config.models.empty()) {
        ctx.log.warn(
            std::string{kPluginName}
            + ": no model is configured; set plugin args models in the yaml plugin list"
        );
    }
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
                root["sd_version"]    = SdEngine::version();
                root["audio_version"] = c.audio ? AudioEngine::version() : "unavailable";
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
                const ModelSpec* spec = pickModel(*config, ModelKind::Text, argString(reader, "model").value_or(""), error);
                if (spec == nullptr) {
                    return ToolResult::fail(error);
                }

                // 工具参数覆盖模型 args；没给就用模型配置
                LlmRequest request;
                request.prompt = std::move(prompt);
                request.system = argString(reader, "system").value_or("");
                request.maxTokens = static_cast<int32_t>(argInt(reader, "n_predict", "max_tokens").value_or(0));
                if (request.maxTokens <= 0) {
                    request.maxTokens = spec->maxTokens;
                }
                if (request.maxTokens <= 0) {
                    request.maxTokens = 512;
                }
                const double temperature = argNumber(reader, "temp", "temperature").value_or(-1.0);
                request.temperature = temperature >= 0.0
                                          ? static_cast<float>(temperature)
                                          : (spec->temperature >= 0.0f ? spec->temperature : 0.8f);
                const double topP = argNumber(reader, "top_p").value_or(-1.0);
                request.topP      = topP >= 0.0
                                        ? static_cast<float>(topP)
                                        : (spec->topP >= 0.0f ? spec->topP : 0.95f);
                const int64_t topK = argInt(reader, "top_k").value_or(0);
                request.topK       = static_cast<int32_t>(topK > 0 ? topK : spec->topK);
                if (request.topK <= 0) {
                    request.topK = 40;
                }
                request.seed = static_cast<uint32_t>(
                    std::max<int64_t>(0, argInt(reader, "seed").value_or(spec->seed))
                );
                request.chatTemplate = argString(reader, "chat_template").value_or(spec->chatTemplate);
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
            onWorkerAsync([config, timeoutMs](TavPluginCtx& c, std::string_view argsJson, std::string_view, std::string_view workDir, const PluginxxCancelToken* cancel) -> ToolResult {
                ArgReader    reader(argsJson);
                ImageRequest request;
                request.prompt         = reader.get<std::string>("prompt").value_or("");
                request.negativePrompt = reader.get<std::string>("negative_prompt").value_or("");
                request.outputPath     = normalizePath(workDir, reader.get<std::string>("output_path").value_or(""));
                if (request.prompt.empty()) {
                    return ToolResult::fail("prompt is required");
                }
                if (request.outputPath.empty()) {
                    return ToolResult::fail("output_path is required");
                }
                // 0 / 负数表示没指定，让模型 args 里的选项表键决定
                request.width      = static_cast<int32_t>(argInt(reader, "width").value_or(0));
                request.height     = static_cast<int32_t>(argInt(reader, "height").value_or(0));
                request.steps      = static_cast<int32_t>(argInt(reader, "steps").value_or(0));
                request.batchCount = static_cast<int32_t>(argInt(reader, "batch_count").value_or(0));
                request.cfgScale   = static_cast<float>(argNumber(reader, "cfg_scale").value_or(-1.0));
                if (const auto seed = argInt(reader, "seed"); seed) {
                    request.seed = *seed;
                }
                request.sampler = argString(reader, "sampling_method", "sampler").value_or("");

                std::string      error;
                const ModelSpec* spec = pickModel(*config, ModelKind::Image, argString(reader, "model").value_or(""), error);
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
            })
        );
        co_await registerWritePathPermissionAsync(ctx, agentRef, kToolImage, "output_path");
    }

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
            onWorkerAsync([config, timeoutMs](TavPluginCtx& c, std::string_view argsJson, std::string_view, std::string_view workDir, const PluginxxCancelToken* cancel) -> ToolResult {
                ArgReader  reader(argsJson);
                AsrRequest request;
                request.audioPath = normalizePath(
                    workDir,
                    argString(reader, "audio_path", "audio").value_or("")
                );
                request.language  = argString(reader, "language").value_or("");
                if (request.audioPath.empty()) {
                    return ToolResult::fail("audio_path is required");
                }
                std::string      error;
                const ModelSpec* spec = pickModel(*config, ModelKind::Asr, argString(reader, "model").value_or(""), error);
                if (spec == nullptr) {
                    return ToolResult::fail(error);
                }
                // 模型 args 里的会话选项由引擎合并；这里只处理工具级覆盖
                const std::string vadPath = normalizePath(workDir, reader.get<std::string>("vad_path").value_or(""));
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
                        out.ok     = true;
                        out.output = json.dump(2);
                    },
                    timeoutMs,
                    cancel,
                    error
                );
                return toToolResult(outcome, cancel);
            })
        );
        co_await registerReadPathPermissionAsync(ctx, agentRef, kToolAsr, "audio_path");
        co_await registerReadPathPermissionAsync(ctx, agentRef, kToolAsr, "vad_path");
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
            "Models that need a voice accept voice_id (built-in name) or voice_path (reference WAV).",
            schema,
            onWorkerAsync([config, timeoutMs](TavPluginCtx& c, std::string_view argsJson, std::string_view, std::string_view workDir, const PluginxxCancelToken* cancel) -> ToolResult {
                ArgReader    reader(argsJson);
                TtsRequest   request;
                request.text       = reader.get<std::string>("text").value_or("");
                request.language   = argString(reader, "language").value_or("");
                request.voiceId    = argString(reader, "voice_id").value_or("");
                request.voicePath  = normalizePath(
                    workDir,
                    argString(reader, "voice_ref", "voice_path").value_or("")
                );
                request.outputPath = normalizePath(workDir, reader.get<std::string>("output_path").value_or(""));
                if (request.text.empty()) {
                    return ToolResult::fail("text is required");
                }
                if (request.outputPath.empty()) {
                    return ToolResult::fail("output_path is required");
                }
                std::string      error;
                const ModelSpec* spec = pickModel(*config, ModelKind::Tts, argString(reader, "model").value_or(""), error);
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
            })
        );
        co_await registerWritePathPermissionAsync(ctx, agentRef, kToolTts, "output_path");
        co_await registerReadPathPermissionAsync(ctx, agentRef, kToolTts, "voice_ref");
    }

    co_return;
}

void startEntry(TavPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString* error) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml_tav start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml_tav start: host has no pluginxx.tasks");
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
            PluginString::set(ctx.host, error, "agentxx_ggml_tav mount: notify and spec are required");
        }
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_ggml_tav mount: host has no pluginxx.tasks");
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
    }

    auto        later    = finishLater(notify);
    const AgentRef agentRef(*spec);
    ctx.spawn([later, agentRef, config](TavPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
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

void unmountEntry(TavPluginCtx&, void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

void stopEntry(TavPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 先停队列（它可能正在跑一次推理），再释放模型，最后释放引擎。
    if (ctx.queue) {
        ctx.queue->stop();
        ctx.queue.reset();
    }
    if (ctx.pool) {
        ctx.pool->unloadAll();
        ctx.pool.reset();
    }
    ctx.audio.reset();
    ctx.sd.reset();
    ctx.llama.reset();
    ctx.env.reset();
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

} // namespace

AGENTXX_AGENT_PLUGIN_EXPORT(
    TavPluginCtx,
    "agentxx_ggml_tav",
    "0.1.0",
    "Local text / audio / image inference: llama.cpp (text), audio.cpp (ASR/TTS), "
    "stable-diffusion.cpp (images), one shared model pool and task queue "
    "(tools ggml_tav_status, llm_generate, image_generate, audio_transcribe, audio_speak)",
    startEntry,
    stopEntry,
    mountEntry,
    unmountEntry
)
