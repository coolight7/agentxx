#include "tav_config.h"

#include "runtime/path_util.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace agentxx_ggml {

using utilxx_base::Json;

std::string_view engineName(EngineKind kind) noexcept {
    switch (kind) {
        case EngineKind::LlamaCpp:
            return "llama-cpp";
        case EngineKind::StableDiffusionCpp:
            return "stable-diffusion-cpp";
        case EngineKind::AudioCpp:
            return "audio-cpp";
        case EngineKind::PaddleOcr:
            return "paddle-ocr";
    }
    return "llama-cpp";
}

bool parseEngineName(std::string_view text, EngineKind& out) noexcept {
    if (text == "llama-cpp") {
        out = EngineKind::LlamaCpp;
        return true;
    }
    if (text == "stable-diffusion-cpp") {
        out = EngineKind::StableDiffusionCpp;
        return true;
    }
    if (text == "audio-cpp") {
        out = EngineKind::AudioCpp;
        return true;
    }
    if (text == "paddle-ocr") {
        out = EngineKind::PaddleOcr;
        return true;
    }
    return false;
}

std::string_view modelKindName(ModelKind kind) noexcept {
    switch (kind) {
        case ModelKind::Text:
            return "text";
        case ModelKind::Image:
            return "image";
        case ModelKind::Video:
            return "video";
        case ModelKind::Asr:
            return "asr";
        case ModelKind::Tts:
            return "tts";
        case ModelKind::Ocr:
            return "ocr";
    }
    return "text";
}

bool parseModelKind(std::string_view text, ModelKind& out) noexcept {
    if (text == "text" || text == "chat" || text == "llm") {
        out = ModelKind::Text;
        return true;
    }
    if (text == "image" || text == "diffusion" || text == "sd") {
        out = ModelKind::Image;
        return true;
    }
    if (text == "video" || text == "vid") {
        out = ModelKind::Video;
        return true;
    }
    if (text == "asr" || text == "transcribe" || text == "speech") {
        out = ModelKind::Asr;
        return true;
    }
    if (text == "tts" || text == "speak" || text == "voice") {
        out = ModelKind::Tts;
        return true;
    }
    if (text == "ocr") {
        out = ModelKind::Ocr;
        return true;
    }
    return false;
}

namespace {

/// 读字段的小工具：类型不对时回退默认值
std::string strOf(const Json& object, std::string_view key, std::string fallback = {}) {
    if (!object.is_object() || !object.contains(key)) {
        return fallback;
    }
    const Json& value = object[key];
    if (!value.is_string()) {
        return fallback;
    }
    return std::string{value.get_string_view()};
}

int64_t intOf(const Json& object, std::string_view key, int64_t fallback) {
    if (!object.is_object() || !object.contains(key)) {
        return fallback;
    }
    const Json& value = object[key];
    if (value.is_number_integer()) {
        return value.get<long long>();
    }
    if (value.is_number()) {
        return static_cast<int64_t>(value.get<double>());
    }
    return fallback;
}

double numOf(const Json& object, std::string_view key, double fallback) {
    if (!object.is_object() || !object.contains(key)) {
        return fallback;
    }
    const Json& value = object[key];
    if (value.is_number()) {
        return value.get<double>();
    }
    return fallback;
}

bool boolOf(const Json& object, std::string_view key, bool fallback) {
    if (!object.is_object() || !object.contains(key)) {
        return fallback;
    }
    const Json& value = object[key];
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    return fallback;
}

/// `estimated_mb` 是配置里最直观的写法，内部统一按字节记
int64_t mbToBytes(double mb) {
    if (mb <= 0.0) {
        return 0;
    }
    return static_cast<int64_t>(mb * 1024.0 * 1024.0);
}

bool isTtsTask(std::string_view task) {
    return task == "tts" || task == "clon" || task == "clone" || task == "vdes" ||
           task == "design" || task == "s2s" || task == "vc";
}

/// stable-diffusion.cpp 里的视频任务名（sd-cli 的 `-M vid_gen` 及包装脚本里的叫法）
bool isVideoSdTask(std::string_view task) {
    return task == "vid_gen" || task == "video" || task == "t2v" || task == "i2v" ||
           task == "t2av" || task == "i2av" || task == "ref2va" || task == "fl2va" ||
           task == "flf2v";
}

/// 参数值（不是参数名）统一小写，便于接受 auto / Auto 这类写法
std::string normalizeValue(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

/// 带点的键是上游的选项表键（如 `sample.steps`）或限定名（如
/// `sense_asr.vad_model_path`），原样交给上游。
bool isDottedKey(std::string_view key) {
    return key.find('.') != std::string_view::npos;
}

bool readInt(const Json& value, int64_t& out) {
    if (value.is_number_integer()) {
        out = value.get<long long>();
        return true;
    }
    if (value.is_number()) {
        out = static_cast<int64_t>(value.get<double>());
        return true;
    }
    if (value.is_string()) {
        const std::string text{value.get_string_view()};
        char*             end  = nullptr;
        const long long   parsed = std::strtoll(text.c_str(), &end, 10);
        if (end != nullptr && *end == '\0' && end != text.c_str()) {
            out = parsed;
            return true;
        }
    }
    return false;
}

bool readDouble(const Json& value, double& out) {
    if (value.is_number()) {
        out = value.get<double>();
        return true;
    }
    if (value.is_string()) {
        const std::string text{value.get_string_view()};
        char*             end    = nullptr;
        const double      parsed = std::strtod(text.c_str(), &end);
        if (end != nullptr && *end == '\0' && end != text.c_str()) {
            out = parsed;
            return true;
        }
    }
    return false;
}

bool readBool(const Json& value, bool& out) {
    if (value.is_boolean()) {
        out = value.get<bool>();
        return true;
    }
    if (value.is_number_integer()) {
        out = value.get<long long>() != 0;
        return true;
    }
    if (value.is_string()) {
        const std::string text = normalizeValue(value.get_string_view());
        if (text == "true" || text == "yes" || text == "on" || text == "1") {
            out = true;
            return true;
        }
        if (text == "false" || text == "no" || text == "off" || text == "0") {
            out = false;
            return true;
        }
    }
    return false;
}

bool readString(const Json& value, std::string& out) {
    if (!value.is_string()) {
        return false;
    }
    out = std::string{value.get_string_view()};
    return true;
}

/// 把一个值转成字符串，用于 audio.cpp 只收字符串的选项表
bool stringifyOption(const Json& value, std::string& out) {
    if (value.is_string()) {
        out = std::string{value.get_string_view()};
        return true;
    }
    if (value.is_boolean()) {
        out = value.get<bool>() ? "true" : "false";
        return true;
    }
    if (value.is_number_integer()) {
        out = std::to_string(value.get<long long>());
        return true;
    }
    if (value.is_number()) {
        out = std::to_string(value.get<double>());
        return true;
    }
    return false;
}

/// `--load-mode` 的取值
bool parseLoadMode(std::string_view text, ModelLoadMode& out) {
    const std::string key = normalizeValue(text);
    if (key == "auto") {
        out = ModelLoadMode::Auto;
        return true;
    }
    if (key == "mmap") {
        out = ModelLoadMode::Mmap;
        return true;
    }
    if (key == "mlock") {
        out = ModelLoadMode::Mlock;
        return true;
    }
    if (key == "mmap-mlock" || key == "mmap+mlock") {
        out = ModelLoadMode::MmapMlock;
        return true;
    }
    if (key == "direct-io" || key == "directio") {
        out = ModelLoadMode::DirectIo;
        return true;
    }
    if (key == "none" || key == "no-mmap") {
        out = ModelLoadMode::None;
        return true;
    }
    return false;
}

/// `--flash-attn` 的取值：auto / on / off
bool parseFlashAttn(const Json& value, int32_t& out) {
    if (value.is_boolean()) {
        out = value.get<bool>() ? 1 : 0;
        return true;
    }
    if (value.is_number_integer()) {
        const long long number = value.get<long long>();
        if (number < 0 || number > 1) {
            return false;
        }
        out = static_cast<int32_t>(number);
        return true;
    }
    if (value.is_string()) {
        const std::string key = normalizeValue(value.get_string_view());
        if (key == "auto") {
            out = -1;
            return true;
        }
        if (key == "on" || key == "true" || key == "enabled" || key == "1") {
            out = 1;
            return true;
        }
        if (key == "off" || key == "false" || key == "disabled" || key == "0") {
            out = 0;
            return true;
        }
    }
    return false;
}

void warnArg(std::vector<std::string>& warnings, std::string_view model, std::string_view key, std::string_view reason) {
    warnings.push_back(
        "model '" + std::string{model} + "': args." + std::string{key} + " " + std::string{reason}
    );
}

/// 数值/字符串字段的取值转换: 成功时写入 `out`
bool setIntValue(const Json& value, int32_t& out) {
    int64_t parsed = 0;
    if (!readInt(value, parsed)) {
        return false;
    }
    out = static_cast<int32_t>(parsed);
    return true;
}

bool setFloatValue(const Json& value, float& out) {
    double parsed = 0.0;
    if (!readDouble(value, parsed)) {
        return false;
    }
    out = static_cast<float>(parsed);
    return true;
}

bool setStringValue(const Json& value, std::string& out) {
    std::string parsed;
    if (!readString(value, parsed)) {
        return false;
    }
    out = std::move(parsed);
    return true;
}

/// 把 `{键: 值}` 对象并进上游选项表
bool mergeJsonObject(const Json& value, Json& target) {
    if (!value.is_object()) {
        return false;
    }
    if (!target.is_object()) {
        target = Json::object();
    }
    for (auto [optionKey, optionValue] : value.items()) {
        target[std::string{optionKey}] = optionValue;
    }
    return true;
}

/// 一条参数规则: 键名、取值不合法时的告警文字、写入模型字段的实现
struct ArgRule {
    std::string_view key;
    const char*      invalidReason;
    bool (*apply)(ModelSpec& model, const Json& value);
};

/// llama.cpp 的命令行参数；键名原样比较，不转换大小写与下划线
bool applyLlamaArg(
    ModelSpec&                model,
    std::string_view          key,
    const Json&               value,
    std::vector<std::string>& warnings
) {
    static const ArgRule kRules[] = {
        {"ctx-size",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.context); }},
        {"n-gpu-layers",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.gpuLayers); }},
        {"threads",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.threads); }},
        {"threads-batch",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.threadsBatch); }},
        {"batch-size",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.batchSize); }},
        {"ubatch-size",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.ubatchSize); }},
        {"n-predict",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.maxTokens); }},
        {"temp",
         "should be a number",
         [](ModelSpec& m, const Json& v) { return setFloatValue(v, m.temperature); }},
        {"top-k",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.topK); }},
        {"top-p",
         "should be a number",
         [](ModelSpec& m, const Json& v) { return setFloatValue(v, m.topP); }},
        {"seed",
         "should be a non-negative integer",
         [](ModelSpec& m, const Json& v) {
             int64_t parsed = 0;
             if (!readInt(v, parsed) || parsed < 0) {
                 return false;
             }
             m.seed = static_cast<uint32_t>(parsed);
             return true;
         }},
        {"chat-template",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.chatTemplate); }},
        {"load-mode",
         "should be auto|mmap|mlock|mmap-mlock|direct-io|none",
         [](ModelSpec& m, const Json& v) {
             return v.is_string() && parseLoadMode(v.get_string_view(), m.loadMode);
         }},
        {"mmap",
         "should be a boolean",
         [](ModelSpec& m, const Json& v) {
             bool enabled = false;
             if (!readBool(v, enabled)) {
                 return false;
             }
             m.loadMode = enabled ? ModelLoadMode::Mmap : ModelLoadMode::None;
             return true;
         }},
        {"mlock",
         "should be a boolean",
         [](ModelSpec& m, const Json& v) {
             bool enabled = false;
             if (!readBool(v, enabled)) {
                 return false;
             }
             if (!enabled) {
                 if (m.loadMode == ModelLoadMode::Mlock) {
                     m.loadMode = ModelLoadMode::Auto;
                 } else if (m.loadMode == ModelLoadMode::MmapMlock) {
                     m.loadMode = ModelLoadMode::Mmap;
                 }
                 return true;
             }
             m.loadMode = m.loadMode == ModelLoadMode::Mmap
                                  || m.loadMode == ModelLoadMode::MmapMlock
                              ? ModelLoadMode::MmapMlock
                              : ModelLoadMode::Mlock;
             return true;
         }},
        {"flash-attn",
         "should be auto|on|off",
         [](ModelSpec& m, const Json& v) { return parseFlashAttn(v, m.flashAttn); }},
    };
    for (const auto& rule : kRules) {
        if (rule.key != key) {
            continue;
        }
        if (!rule.apply(model, value)) {
            warnArg(warnings, model.name, key, rule.invalidReason);
        }
        return true;
    }
    return false;
}

/// stable-diffusion.cpp 参数的处理方式
enum class SdArgAction {
    Option,         // 写进选项表 (optionKey 为空时用输入键原样写入)
    LlmModel,       // 文本编码器模型名 -> llmModel
    LlmVisionModel, // 视觉编码器模型名 -> llmVisionModel
    OffloadToCpu,   // 权重留内存 -> offloadToCpu
};

/// stable-diffusion.cpp 的参数表: 命令行风格键到选项表键的映射与三个引用键
struct SdArgRule {
    std::string_view key;
    SdArgAction      action;
    std::string_view optionKey;
};

constexpr SdArgRule kSdArgRules[] = {
    {"threads", SdArgAction::Option, "n_threads"},
    {"width", SdArgAction::Option, "width"},
    {"height", SdArgAction::Option, "height"},
    {"seed", SdArgAction::Option, "seed"},
    {"steps", SdArgAction::Option, "sample.steps"},
    {"fps", SdArgAction::Option, "fps"},
    {"video-frames", SdArgAction::Option, "video_frames"},
    {"max-vram", SdArgAction::Option, "max_vram"},
    {"llm", SdArgAction::Option, "llm_path"},
    {"llm-vision", SdArgAction::Option, "llm_vision_path"},
    {"embeddings-connectors", SdArgAction::Option, "embeddings_connectors_path"},
    {"cfg-scale", SdArgAction::Option, "sample.guidance.txt_cfg"},
    {"batch-count", SdArgAction::Option, "batch_count"},
    {"sampling-method", SdArgAction::Option, "sample.method"},
    {"scheduler", SdArgAction::Option, "sample.scheduler"},
    {"vae", SdArgAction::Option, "vae_path"},
    {"clip-l", SdArgAction::Option, "clip_l_path"},
    {"t5xxl", SdArgAction::Option, "t5xxl_path"},
    {"clip-g", SdArgAction::Option, "clip_g_path"},
    {"control-net", SdArgAction::Option, "control_net_path"},
    {"diffusion-model", SdArgAction::Option, "diffusion_model_path"},
    {"high-noise-diffusion-model", SdArgAction::Option, "high_noise_diffusion_model_path"},
    {"audio-vae", SdArgAction::Option, "audio_vae_path"},
    {"llm-model", SdArgAction::LlmModel, {}},
    {"llm_model", SdArgAction::LlmModel, {}},
    {"llm-vision-model", SdArgAction::LlmVisionModel, {}},
    {"llm_vision_model", SdArgAction::LlmVisionModel, {}},
    {"offload-to-cpu", SdArgAction::OffloadToCpu, {}},
    {"offload_to_cpu", SdArgAction::OffloadToCpu, {}},
};

/// audio.cpp 的命令行参数；键名已规范化
bool applyAudioArg(
    ModelSpec&                model,
    std::string_view          key,
    const Json&               value,
    std::vector<std::string>& warnings
) {
    static const ArgRule kRules[] = {
        {"family",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.family); }},
        {"task",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.task); }},
        {"mode",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.mode); }},
        {"backend",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.backend); }},
        {"device",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.device); }},
        {"threads",
         "should be an integer",
         [](ModelSpec& m, const Json& v) { return setIntValue(v, m.threads); }},
        {"language",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.language); }},
        {"voice-id",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.voiceId); }},
        {"voice-ref",
         "should be a string",
         [](ModelSpec& m, const Json& v) { return setStringValue(v, m.voiceRef); }},
        {"session-option",
         "should be an object of key: value",
         [](ModelSpec& m, const Json& v) { return mergeJsonObject(v, m.options); }},
        {"request-option",
         "should be an object of key: value",
         [](ModelSpec& m, const Json& v) { return mergeJsonObject(v, m.requestOptions); }},
        {"load-option",
         "should be an object of key: value",
         [](ModelSpec& m, const Json& v) { return mergeJsonObject(v, m.loadOptions); }},
    };
    for (const auto& rule : kRules) {
        if (rule.key != key) {
            continue;
        }
        if (!rule.apply(model, value)) {
            warnArg(warnings, model.name, key, rule.invalidReason);
        }
        return true;
    }
    return false;
}

/// 把 args 里剩下的上游选项并进 `options`
void putOption(ModelSpec& model, std::string_view key, const Json& value) {
    if (!model.options.is_object()) {
        model.options = Json::object();
    }
    model.options[std::string{key}] = value;
}

void parseModelArgs(const Json& args, ModelSpec& model, std::vector<std::string>& warnings) {
    if (!args.is_object()) {
        if (!args.is_null()) {
            warnings.push_back("model '" + model.name + "': args should be an object");
        }
        return;
    }
    for (auto [rawKey, value] : args.items()) {
        const std::string key    = std::string{rawKey};
        const bool        dotted = isDottedKey(key);

        switch (model.engine) {
            case EngineKind::LlamaCpp:
                if (!dotted && applyLlamaArg(model, key, value, warnings)) {
                    break;
                }
                warnArg(warnings, model.name, key, "is not a llama.cpp parameter");
                break;
            case EngineKind::StableDiffusionCpp: {
                if (dotted) {
                    putOption(model, key, value);
                    break;
                }
                const SdArgRule* rule = nullptr;
                for (const auto& candidate : kSdArgRules) {
                    if (candidate.key == key) {
                        rule = &candidate;
                        break;
                    }
                }
                if (rule != nullptr) {
                    switch (rule->action) {
                        case SdArgAction::Option:
                            putOption(model, rule->optionKey, value);
                            break;
                        case SdArgAction::LlmModel:
                        case SdArgAction::LlmVisionModel: {
                            // 引用同一份配置里另一个模型条目的名字（通常是 llama-cpp 的文本模型）
                            std::string text;
                            if (!readString(value, text)) {
                                warnArg(warnings, model.name, key, "should be a model name");
                            } else if (rule->action == SdArgAction::LlmModel) {
                                model.llmModel = std::move(text);
                            } else {
                                model.llmVisionModel = std::move(text);
                            }
                            break;
                        }
                        case SdArgAction::OffloadToCpu: {
                            bool enabled = false;
                            if (!readBool(value, enabled)) {
                                warnArg(warnings, model.name, key, "should be a boolean");
                            } else {
                                model.offloadToCpu = enabled;
                            }
                            break;
                        }
                    }
                    break;
                }
                if (key.find('-') != std::string::npos) {
                    // 连字符键是命令行风格: 不在表里就是写错了, 不能当作选项表键
                    warnArg(warnings, model.name, key, "is not a stable-diffusion-cpp parameter");
                    break;
                }
                // `sample.steps` / `params_backend` 这类选项表键原样交给上游
                putOption(model, key, value);
                break;
            }
            case EngineKind::AudioCpp:
                if (!dotted && applyAudioArg(model, key, value, warnings)) {
                    break;
                }
                if (dotted) {
                    putOption(model, key, value);
                    break;
                }
                warnArg(warnings, model.name, key, "is not an audio.cpp parameter");
                break;
            case EngineKind::PaddleOcr:
                // OCR 模型在 args 里只认 threads，其余选项都写在各阶段分段里
                if (key == "threads") {
                    if (!setIntValue(value, model.threads)) {
                        warnArg(warnings, model.name, key, "should be an integer");
                    }
                    break;
                }
                warnArg(warnings, model.name, key, "is not a paddle-ocr parameter (stages are det / rec / ...)");
                break;
        }
    }
}

/// 按引擎补默认值：audio 的 mode、sd 的 task
void applyEngineDefaults(ModelSpec& model) {
    switch (model.engine) {
        case EngineKind::AudioCpp:
            if (model.mode.empty()) {
                model.mode = "offline";
            }
            break;
        case EngineKind::StableDiffusionCpp:
            if (model.task.empty()) {
                model.task = "txt2img";
            }
            break;
        case EngineKind::LlamaCpp:
            break;
        case EngineKind::PaddleOcr:
            break;
    }
}

ModelKind inferKind(const ModelSpec& model) {
    switch (model.engine) {
        case EngineKind::StableDiffusionCpp:
            // 视频模型：task 写了视频任务，或带了只管视频的选项
            if (isVideoSdTask(model.task)) {
                return ModelKind::Video;
            }
            if (model.options.is_object() &&
                (model.options.contains("video_frames") || model.options.contains("fps") ||
                 model.options.contains("audio_vae_path"))) {
                return ModelKind::Video;
            }
            return ModelKind::Image;
        case EngineKind::AudioCpp:
            return isTtsTask(model.task) ? ModelKind::Tts : ModelKind::Asr;
        case EngineKind::PaddleOcr:
            return ModelKind::Ocr;
        case EngineKind::LlamaCpp:
        default:
            return ModelKind::Text;
    }
}

/// 读 paddle-ocr 的分段配置：det / rec / layout / cls / doc_ori / unwarp / table
///
/// 每段是 `{model: 文件路径, ...}`，选项名按阶段区分；det 与 rec 必须给 model。
/// 未知的顶层键与段内键都给提示。
bool parseOcrSpec(
    const Json&               item,
    ModelSpec&                model,
    std::vector<std::string>& warnings,
    std::string&              error
) {
    const std::string& name = model.name;
    const auto         readStage = [&](std::string_view key, OcrStageConfig& stage) -> const Json* {
        if (!item.contains(key)) {
            return nullptr;
        }
        const Json& section = item[std::string{key}];
        if (!section.is_object()) {
            warnings.push_back("model '" + name + "': " + std::string{key} + " should be an object");
            return nullptr;
        }
        stage.model = strOf(section, "model");
        return &section;
    };
    const auto checkKeys = [&](const Json& section, std::string_view key,
                               std::initializer_list<std::string_view> known) {
        for (const auto& [rawKey, value] : section.items()) {
            const std::string text{rawKey};
            bool              ok = text == "model";
            for (const auto allowed : known) {
                if (text == allowed) {
                    ok = true;
                }
            }
            if (!ok) {
                warnings.push_back("model '" + name + "': " + std::string{key} + "." + text
                                   + " is not a paddle-ocr parameter");
            }
        }
    };

    if (const Json* section = readStage("det", model.ocr.det); section != nullptr) {
        checkKeys(*section, "det", {"limit_side_len", "thresh", "box_thresh", "unclip_ratio"});
        model.ocr.detLimitSideLen = static_cast<int32_t>(std::clamp<int64_t>(
            intOf(*section, "limit_side_len", model.ocr.detLimitSideLen), 32, 8192));
        model.ocr.detThresh = static_cast<float>(numOf(*section, "thresh", model.ocr.detThresh));
        model.ocr.detBoxThresh =
            static_cast<float>(numOf(*section, "box_thresh", model.ocr.detBoxThresh));
        model.ocr.detUnclipRatio =
            static_cast<float>(numOf(*section, "unclip_ratio", model.ocr.detUnclipRatio));
    }
    if (const Json* section = readStage("rec", model.ocr.rec); section != nullptr) {
        checkKeys(*section, "rec", {"max_width", "batch_size"});
        model.ocr.recMaxWidth = static_cast<int32_t>(
            std::clamp<int64_t>(intOf(*section, "max_width", model.ocr.recMaxWidth), 32, 8192));
        model.ocr.recBatchSize = static_cast<int32_t>(
            std::clamp<int64_t>(intOf(*section, "batch_size", model.ocr.recBatchSize), 1, 32));
    }
    if (const Json* section = readStage("layout", model.ocr.layout); section != nullptr) {
        checkKeys(*section, "layout", {"threshold"});
        model.ocr.layoutThreshold =
            static_cast<float>(numOf(*section, "threshold", model.ocr.layoutThreshold));
    }
    if (const Json* section = readStage("cls", model.ocr.cls); section != nullptr) {
        checkKeys(*section, "cls", {"threshold"});
        model.ocr.clsThreshold =
            static_cast<float>(numOf(*section, "threshold", model.ocr.clsThreshold));
    }
    if (const Json* section = readStage("doc_ori", model.ocr.docOri); section != nullptr) {
        checkKeys(*section, "doc_ori", {"threshold"});
        model.ocr.docOriThreshold =
            static_cast<float>(numOf(*section, "threshold", model.ocr.docOriThreshold));
    }
    if (const Json* section = readStage("unwarp", model.ocr.unwarp); section != nullptr) {
        checkKeys(*section, "unwarp", {"max_side"});
        model.ocr.unwarpMaxSide = static_cast<int32_t>(
            std::clamp<int64_t>(intOf(*section, "max_side", model.ocr.unwarpMaxSide), 320, 4096));
    }
    if (const Json* section = readStage("table", model.ocr.table); section != nullptr) {
        checkKeys(*section, "table", {});
    }
    if (model.ocr.det.model.empty() || model.ocr.rec.model.empty()) {
        error = "paddle-ocr model '" + name + "' needs det.model and rec.model";
        return false;
    }
    // 顶层只认上面那些键与模型池字段，其余提示
    for (const auto& [rawKey, value] : item.items()) {
        const std::string text{rawKey};
        if (text == "name" || text == "engine" || text == "kind" || text == "keep_resident" ||
            text == "idle_release_ms" || text == "estimated_mb" || text == "path" ||
            text == "args" || text == "det" || text == "rec" || text == "layout" ||
            text == "cls" || text == "doc_ori" || text == "unwarp" || text == "table") {
            continue;
        }
        warnings.push_back("model '" + name + "': " + text + " is not a paddle-ocr parameter");
    }
    return true;
}

/// 解析单条模型配置；失败时写 `error` 并返回 false
bool parseModel(
    const Json&               item,
    ModelSpec&                model,
    std::vector<std::string>& warnings,
    std::string&              error
) {
    if (!item.is_object()) {
        error = "model entry is not an object";
        return false;
    }
    model.name = strOf(item, "name");
    if (model.name.empty()) {
        error = "model entry has no name";
        return false;
    }

    const std::string engineText = strOf(item, "engine");
    if (engineText.empty()) {
        error = "model '" + model.name
                + "' has no engine (llama-cpp / stable-diffusion-cpp / audio-cpp / paddle-ocr)";
        return false;
    }
    if (!parseEngineName(engineText, model.engine)) {
        error = "model '" + model.name + "' has unknown engine '" + engineText
                + "' (use llama-cpp / stable-diffusion-cpp / audio-cpp / paddle-ocr)";
        return false;
    }

    model.path = strOf(item, "path");
    if (model.engine == EngineKind::PaddleOcr) {
        if (!model.path.empty()) {
            warnings.push_back("model '" + model.name
                               + "': paddle-ocr ignores the top-level path, each stage has its own model");
            model.path.clear();
        }
        if (!parseOcrSpec(item, model, warnings, error)) {
            return false;
        }
    } else if (model.path.empty()) {
        error = "model '" + model.name + "' has no path";
        return false;
    }

    // 顶层保留的池参数；其余参数一律走 args
    model.keepResident   = boolOf(item, "keep_resident", false);
    model.idleReleaseMs  = intOf(item, "idle_release_ms", -1);
    model.estimatedBytes = mbToBytes(numOf(item, "estimated_mb", 0.0));

    if (item.contains("args")) {
        parseModelArgs(item["args"], model, warnings);
    }
    // offload-to-cpu：在 params_backend 前面加上 `*=cpu`（未配置时就是 `*=cpu`）
    if (model.offloadToCpu) {
        const std::string existing = strOf(model.options, "params_backend");
        putOption(
            model,
            "params_backend",
            existing.empty() ? std::string{"*=cpu"} : std::string{"*=cpu,"} + existing
        );
    }
    applyEngineDefaults(model);

    const std::string kindText = strOf(item, "kind");
    if (!kindText.empty()) {
        if (!parseModelKind(kindText, model.kind)) {
            error = "model '" + model.name + "' has unknown kind '" + kindText + "'";
            return false;
        }
    } else {
        model.kind = inferKind(model);
    }
    // audio 的 task 缺省按模型种类推断：TTS 模型忘写 task 时不能按 asr 跑
    if (model.engine == EngineKind::AudioCpp && model.task.empty()) {
        model.task = model.kind == ModelKind::Tts ? "tts" : "asr";
    }
    return true;
}

void applyMemory(const Json& object, MemoryPolicy& memory, std::vector<std::string>& errors) {
    if (!object.is_object()) {
        return;
    }
    const int64_t ramMb = intOf(object, "ram_budget_mb", 0);
    if (ramMb > 0) {
        memory.ramBudgetBytes = ramMb * 1024LL * 1024LL;
    }
    const int64_t vramMb = intOf(object, "vram_budget_mb", 0);
    if (vramMb > 0) {
        memory.vramBudgetBytes = vramMb * 1024LL * 1024LL;
    }
    const int64_t reserveMb = intOf(object, "reserve_mb", 0);
    if (reserveMb > 0) {
        memory.reserveBytes = reserveMb * 1024LL * 1024LL;
    }
    const double ratio = numOf(object, "ram_budget_ratio", 0.0);
    if (ratio > 0.0 && ratio <= 1.0) {
        memory.ramBudgetRatio = ratio;
    }
    const int64_t idleMs = intOf(object, "idle_release_ms", -1);
    if (idleMs >= 0) {
        memory.idleReleaseMs = idleMs;
    }
    const std::string policy = strOf(object, "policy");
    if (!policy.empty()) {
        if (policy == "lru" || policy == "fifo" || policy == "none") {
            memory.policy = policy;
        } else {
            errors.push_back("memory.policy '" + policy + "' is unknown, using lru");
        }
    }
    memory.allowOverBudget = boolOf(object, "allow_over_budget", memory.allowOverBudget);
}

void applyQueue(const Json& object, QueuePolicy& queue, std::vector<std::string>& errors) {
    if (!object.is_object()) {
        return;
    }
    const int64_t maxPending = intOf(object, "max_pending", 0);
    if (maxPending > 0) {
        queue.maxPending = static_cast<int32_t>(std::min<int64_t>(maxPending, 1024));
    }
    const int64_t timeoutMs = intOf(object, "default_timeout_ms", 0);
    if (timeoutMs > 0) {
        queue.defaultTimeoutMs = timeoutMs;
    }
    // 工作线程数：1 = 重任务串行；同时只有同一模型的多个任务会互相排队
    const int64_t workers = intOf(object, "workers", 0);
    if (workers > 0) {
        queue.workers = static_cast<int32_t>(std::clamp<int64_t>(workers, 1, 64));
    }
    if (object.contains("max_parallel")) {
        errors.push_back("queue.max_parallel was replaced by queue.workers and is ignored");
    }
}

void applyDevices(const Json& object, DevicePolicy& devices) {
    if (!object.is_object()) {
        return;
    }
    const std::string prefer = strOf(object, "prefer");
    if (!prefer.empty()) {
        devices.prefer = prefer;
    }
    // 具体后端与设备序号：audio-cpp 模型的默认值，模型条目可以各自覆盖
    const std::string backend = strOf(object, "backend");
    if (!backend.empty()) {
        devices.backend = backend;
    }
    const int64_t device = intOf(object, "device", -1);
    if (device >= 0) {
        devices.device = static_cast<int32_t>(device);
    }
    const int64_t threads = intOf(object, "threads", 0);
    if (threads > 0) {
        devices.threads = static_cast<int32_t>(threads);
    }
    // 面板可选设备：`options: [{backend, device, name}]`
    if (object.contains("options") && object["options"].is_array()) {
        for (const auto& entry : object["options"]) {
            if (!entry.is_object()) {
                continue;
            }
            DeviceOption option;
            option.backend = strOf(entry, "backend");
            const int64_t index = intOf(entry, "device", 0);
            option.device       = static_cast<int32_t>(index < 0 ? 0 : index);
            option.name         = strOf(entry, "name");
            if (option.backend.empty()) {
                continue;
            }
            devices.options.push_back(std::move(option));
        }
    }
}

/// 把一份模型数组解析后并入 `models`：同名条目覆盖旧的
void mergeModelList(
    const Json&               list,
    std::vector<ModelSpec>&   models,
    std::vector<std::string>& errors,
    bool                      warnOnDuplicate
) {
    for (size_t i = 0; i < list.size(); ++i) {
        ModelSpec   model;
        std::string error;
        if (!parseModel(list[i], model, errors, error)) {
            errors.push_back(std::move(error));
            continue;
        }
        const auto existing = std::find_if(
            models.begin(),
            models.end(),
            [&model](const ModelSpec& item) { return item.name == model.name; }
        );
        if (existing != models.end()) {
            if (warnOnDuplicate) {
                errors.push_back("model '" + model.name + "' is declared twice, keeping the later one");
            }
            *existing = std::move(model);
        } else {
            models.push_back(std::move(model));
        }
    }
}

void parseModels(const Json& root, std::vector<ModelSpec>& models, std::vector<std::string>& errors) {
    if (!root.contains("models")) {
        return;
    }
    const Json& list = root["models"];
    if (!list.is_array()) {
        errors.push_back("models must be an array");
        return;
    }
    mergeModelList(list, models, errors, /*warnOnDuplicate=*/true);
}

bool readRoot(std::string_view json, Json& root, std::vector<std::string>& errors) {
    if (json.empty()) {
        root = Json::object();
        return true;
    }
    try {
        root = Json::parse(json);
    } catch (const std::exception& e) {
        errors.push_back(std::string{"plugin args are not valid JSON: "} + e.what());
        return false;
    }
    if (!root.is_object()) {
        errors.push_back("plugin args must be a JSON object");
        return false;
    }
    return true;
}

} // namespace

const ModelSpec* TavConfig::find(std::string_view name) const {
    for (const auto& model : models) {
        if (model.name == name) {
            return &model;
        }
    }
    return nullptr;
}

std::vector<const ModelSpec*> TavConfig::byKind(ModelKind kind) const {
    std::vector<const ModelSpec*> result;
    for (const auto& model : models) {
        if (model.kind == kind) {
            result.push_back(&model);
        }
    }
    return result;
}

TavConfigParse parseTavConfig(std::string_view json) {
    TavConfigParse parsed;
    Json           root;
    if (!readRoot(json, root, parsed.errors)) {
        return parsed;
    }
    applyDevices(root.contains("devices") ? root["devices"] : Json{}, parsed.config.devices);
    applyMemory(root.contains("memory") ? root["memory"] : Json{}, parsed.config.memory, parsed.errors);
    applyQueue(root.contains("queue") ? root["queue"] : Json{}, parsed.config.queue, parsed.errors);
    parseModels(root, parsed.config.models, parsed.errors);
    return parsed;
}

TavConfigParse mergeTavConfig(const TavConfig& base, std::string_view overrideJson) {
    TavConfigParse parsed;
    parsed.config = base;
    if (overrideJson.empty()) {
        return parsed;
    }
    Json root;
    if (!readRoot(overrideJson, root, parsed.errors)) {
        return parsed;
    }
    applyDevices(root.contains("devices") ? root["devices"] : Json{}, parsed.config.devices);
    applyMemory(root.contains("memory") ? root["memory"] : Json{}, parsed.config.memory, parsed.errors);
    applyQueue(root.contains("queue") ? root["queue"] : Json{}, parsed.config.queue, parsed.errors);

    if (root.contains("models")) {
        const Json& list = root["models"];
        if (!list.is_array()) {
            parsed.errors.push_back("models must be an array");
            return parsed;
        }
        mergeModelList(list, parsed.config.models, parsed.errors, /*warnOnDuplicate=*/false);
    }
    return parsed;
}

int64_t estimateModelBytes(const ModelSpec& spec, std::string_view baseDir) {
    if (spec.estimatedBytes > 0) {
        return spec.estimatedBytes;
    }
    namespace fs = std::filesystem;
    if (spec.engine == EngineKind::PaddleOcr) {
        // 一个 OCR 模型由多个阶段文件组成：每个启用的阶段都算进去
        int64_t total = 0;
        for (const auto& [key, stage] : ocrStages(spec.ocr)) {
            if (stage->model.empty()) {
                continue;
            }
            ModelSpec file;
            file.path = stage->model;
            total += estimateModelBytes(file, baseDir);
        }
        return total;
    }
    std::error_code ec;
    const fs::path  path = pathFromUtf8(resolveModelPath(spec, baseDir));
    if (!fs::exists(path, ec)) {
        return 0;
    }
    if (fs::is_regular_file(path, ec)) {
        const auto size = fs::file_size(path, ec);
        return ec ? 0 : static_cast<int64_t>(size);
    }
    if (!fs::is_directory(path, ec)) {
        return 0;
    }
    /// 目录形式的模型（audio.cpp）通常带若干权重与配置；只统计像权重的文件，
    /// 避免把示例音频、文档算进预算。
    int64_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(path, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string ext = pathToUtf8(entry.path().extension());
        if (ext == ".gguf" || ext == ".safetensors" || ext == ".bin" || ext == ".onnx" ||
            ext == ".pt" || ext == ".pth" || ext == ".npz" || ext == ".model") {
            const auto size = entry.file_size(ec);
            if (!ec) {
                total += static_cast<int64_t>(size);
            }
        }
    }
    return total;
}

std::string resolveModelPath(const ModelSpec& spec, std::string_view baseDir) {
    namespace fs = std::filesystem;
    const fs::path path = pathFromUtf8(spec.path);
    if (path.is_absolute() || baseDir.empty()) {
        return spec.path;
    }
    return pathToUtf8((pathFromUtf8(baseDir) / path).lexically_normal());
}

std::vector<std::pair<std::string_view, const OcrStageConfig*>> ocrStages(const PaddleOcrSpec& spec) {
    return {
        {"det", &spec.det},
        {"rec", &spec.rec},
        {"layout", &spec.layout},
        {"cls", &spec.cls},
        {"doc_ori", &spec.docOri},
        {"unwarp", &spec.unwarp},
        {"table", &spec.table},
    };
}

void resolveOcrStagePaths(PaddleOcrSpec& spec, std::string_view baseDir) {
    OcrStageConfig* stages[] = {&spec.det,  &spec.rec,   &spec.layout, &spec.cls,
                                &spec.docOri, &spec.unwarp, &spec.table};
    for (OcrStageConfig* stage : stages) {
        if (stage->model.empty()) {
            continue;
        }
        ModelSpec file;
        file.path    = stage->model;
        stage->model = resolveModelPath(file, baseDir);
    }
}

} // namespace agentxx_ggml
