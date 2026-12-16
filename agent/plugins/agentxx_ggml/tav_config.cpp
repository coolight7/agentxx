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

/// llama.cpp 的命令行参数；键名原样比较，不转换大小写与下划线
bool applyLlamaArg(
    ModelSpec&                  model,
    std::string_view            key,
    const Json&                 value,
    std::vector<std::string>&   warnings
) {
    int64_t     intValue    = 0;
    double      doubleValue = 0.0;
    bool        boolValue   = false;
    std::string text;

    if (key == "ctx-size") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.context = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "n-gpu-layers") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.gpuLayers = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "threads") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.threads = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "threads-batch") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.threadsBatch = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "batch-size") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.batchSize = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "ubatch-size") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.ubatchSize = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "n-predict") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.maxTokens = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "temp") {
        if (!readDouble(value, doubleValue)) {
            warnArg(warnings, model.name, key, "should be a number");
            return true;
        }
        model.temperature = static_cast<float>(doubleValue);
        return true;
    }
    if (key == "top-k") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.topK = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "top-p") {
        if (!readDouble(value, doubleValue)) {
            warnArg(warnings, model.name, key, "should be a number");
            return true;
        }
        model.topP = static_cast<float>(doubleValue);
        return true;
    }
    if (key == "seed") {
        if (!readInt(value, intValue) || intValue < 0) {
            warnArg(warnings, model.name, key, "should be a non-negative integer");
            return true;
        }
        model.seed = static_cast<uint32_t>(intValue);
        return true;
    }
    if (key == "chat-template") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.chatTemplate = std::move(text);
        return true;
    }
    if (key == "load-mode") {
        if (!value.is_string() || !parseLoadMode(value.get_string_view(), model.loadMode)) {
            warnArg(warnings, model.name, key, "should be auto|mmap|mlock|mmap-mlock|direct-io|none");
            return true;
        }
        return true;
    }
    if (key == "mmap") {
        if (!readBool(value, boolValue)) {
            warnArg(warnings, model.name, key, "should be a boolean");
            return true;
        }
        model.loadMode = boolValue ? ModelLoadMode::Mmap : ModelLoadMode::None;
        return true;
    }
    if (key == "mlock") {
        if (!readBool(value, boolValue)) {
            warnArg(warnings, model.name, key, "should be a boolean");
            return true;
        }
        if (!boolValue) {
            if (model.loadMode == ModelLoadMode::Mlock) {
                model.loadMode = ModelLoadMode::Auto;
            } else if (model.loadMode == ModelLoadMode::MmapMlock) {
                model.loadMode = ModelLoadMode::Mmap;
            }
        } else {
            model.loadMode = model.loadMode == ModelLoadMode::Mmap || model.loadMode == ModelLoadMode::MmapMlock
                                 ? ModelLoadMode::MmapMlock
                                 : ModelLoadMode::Mlock;
        }
        return true;
    }
    if (key == "flash-attn") {
        if (!parseFlashAttn(value, model.flashAttn)) {
            warnArg(warnings, model.name, key, "should be auto|on|off");
            return true;
        }
        return true;
    }
    return false;
}

/// stable-diffusion.cpp 的命令行参数到选项表键的映射；返回 false 表示不认识
bool mapStableDiffusionArg(std::string_view key, std::string& optionKey) {
    if (key == "threads") {
        optionKey = "n_threads";
        return true;
    }
    if (key == "width" || key == "height" || key == "seed") {
        optionKey = std::string{key};
        return true;
    }
    if (key == "steps") {
        optionKey = "sample.steps";
        return true;
    }
    if (key == "fps") {
        optionKey = "fps";
        return true;
    }
    if (key == "video-frames") {
        optionKey = "video_frames";
        return true;
    }
    if (key == "max-vram") {
        optionKey = "max_vram";
        return true;
    }
    if (key == "llm") {
        optionKey = "llm_path";
        return true;
    }
    if (key == "llm-vision") {
        optionKey = "llm_vision_path";
        return true;
    }
    if (key == "embeddings-connectors") {
        optionKey = "embeddings_connectors_path";
        return true;
    }
    if (key == "cfg-scale") {
        optionKey = "sample.guidance.txt_cfg";
        return true;
    }
    if (key == "batch-count") {
        optionKey = "batch_count";
        return true;
    }
    if (key == "sampling-method") {
        optionKey = "sample.method";
        return true;
    }
    if (key == "scheduler") {
        optionKey = "sample.scheduler";
        return true;
    }
    if (key == "vae") {
        optionKey = "vae_path";
        return true;
    }
    if (key == "clip-l") {
        optionKey = "clip_l_path";
        return true;
    }
    if (key == "t5xxl") {
        optionKey = "t5xxl_path";
        return true;
    }
    if (key == "clip-g") {
        optionKey = "clip_g_path";
        return true;
    }
    if (key == "control-net") {
        optionKey = "control_net_path";
        return true;
    }
    if (key == "diffusion-model") {
        optionKey = "diffusion_model_path";
        return true;
    }
    if (key == "high-noise-diffusion-model") {
        optionKey = "high_noise_diffusion_model_path";
        return true;
    }
    if (key == "audio-vae") {
        optionKey = "audio_vae_path";
        return true;
    }
    return false;
}

/// audio.cpp 的命令行参数；键名已规范化
bool applyAudioArg(ModelSpec& model, std::string_view key, const Json& value, std::vector<std::string>& warnings) {
    int64_t     intValue = 0;
    bool        boolValue = false;
    std::string text;

    if (key == "family") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.family = std::move(text);
        return true;
    }
    if (key == "task") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.task = std::move(text);
        return true;
    }
    if (key == "mode") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.mode = std::move(text);
        return true;
    }
    if (key == "backend") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.backend = std::move(text);
        return true;
    }
    if (key == "device") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.device = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "threads") {
        if (!readInt(value, intValue)) {
            warnArg(warnings, model.name, key, "should be an integer");
            return true;
        }
        model.threads = static_cast<int32_t>(intValue);
        return true;
    }
    if (key == "language") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.language = std::move(text);
        return true;
    }
    if (key == "voice-id") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.voiceId = std::move(text);
        return true;
    }
    if (key == "voice-ref") {
        if (!readString(value, text)) {
            warnArg(warnings, model.name, key, "should be a string");
            return true;
        }
        model.voiceRef = std::move(text);
        return true;
    }
    if (key == "session-option") {
        if (!value.is_object()) {
            warnArg(warnings, model.name, key, "should be an object of key: value");
            return true;
        }
        for (auto [optionKey, optionValue] : value.items()) {
            if (!model.options.is_object()) {
                model.options = Json::object();
            }
            model.options[std::string{optionKey}] = optionValue;
        }
        return true;
    }
    if (key == "request-option") {
        if (!value.is_object()) {
            warnArg(warnings, model.name, key, "should be an object of key: value");
            return true;
        }
        for (auto [optionKey, optionValue] : value.items()) {
            if (!model.requestOptions.is_object()) {
                model.requestOptions = Json::object();
            }
            model.requestOptions[std::string{optionKey}] = optionValue;
        }
        return true;
    }
    if (key == "load-option") {
        if (!value.is_object()) {
            warnArg(warnings, model.name, key, "should be an object of key: value");
            return true;
        }
        for (auto [optionKey, optionValue] : value.items()) {
            if (!model.loadOptions.is_object()) {
                model.loadOptions = Json::object();
            }
            model.loadOptions[std::string{optionKey}] = optionValue;
        }
        return true;
    }
    (void) boolValue;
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
                std::string optionKey;
                if (dotted) {
                    putOption(model, key, value);
                } else if (key == "llm-model" || key == "llm_model") {
                    // 引用同一份配置里另一个模型条目的名字（通常是 llama-cpp 的文本模型）
                    std::string text;
                    if (!readString(value, text)) {
                        warnArg(warnings, model.name, key, "should be a model name");
                    } else {
                        model.llmModel = std::move(text);
                    }
                } else if (key == "llm-vision-model" || key == "llm_vision_model") {
                    std::string text;
                    if (!readString(value, text)) {
                        warnArg(warnings, model.name, key, "should be a model name");
                    } else {
                        model.llmVisionModel = std::move(text);
                    }
                } else if (key == "offload-to-cpu" || key == "offload_to_cpu") {
                    bool enabled = false;
                    if (!readBool(value, enabled)) {
                        warnArg(warnings, model.name, key, "should be a boolean");
                    } else {
                        model.offloadToCpu = enabled;
                    }
                } else if (mapStableDiffusionArg(key, optionKey)) {
                    putOption(model, optionKey, value);
                } else {
                    // 其余按 stable-diffusion.cpp 选项表的键原样交给上游
                    putOption(model, key, value);
                }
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
        }
    }
}

/// 按引擎补默认值：audio 的 task/mode、sd 的 task
void applyEngineDefaults(ModelSpec& model) {
    switch (model.engine) {
        case EngineKind::AudioCpp:
            if (model.task.empty()) {
                model.task = "asr";
            }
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
        case EngineKind::LlamaCpp:
        default:
            return ModelKind::Text;
    }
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
    model.path = strOf(item, "path");
    if (model.path.empty()) {
        error = "model '" + model.name + "' has no path";
        return false;
    }

    const std::string engineText = strOf(item, "engine");
    if (engineText.empty()) {
        error = "model '" + model.name + "' has no engine (llama-cpp / stable-diffusion-cpp / audio-cpp)";
        return false;
    }
    if (!parseEngineName(engineText, model.engine)) {
        error = "model '" + model.name + "' has unknown engine '" + engineText
                + "' (use llama-cpp / stable-diffusion-cpp / audio-cpp)";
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

void applyQueue(const Json& object, QueuePolicy& queue) {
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

void parseModels(const Json& root, std::vector<ModelSpec>& models, std::vector<std::string>& errors) {
    if (!root.contains("models")) {
        return;
    }
    const Json& list = root["models"];
    if (!list.is_array()) {
        errors.push_back("models must be an array");
        return;
    }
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
            errors.push_back("model '" + model.name + "' is declared twice, keeping the later one");
            *existing = std::move(model);
        } else {
            models.push_back(std::move(model));
        }
    }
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
    applyQueue(root.contains("queue") ? root["queue"] : Json{}, parsed.config.queue);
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
    applyQueue(root.contains("queue") ? root["queue"] : Json{}, parsed.config.queue);

    if (root.contains("models")) {
        const Json& list = root["models"];
        if (!list.is_array()) {
            parsed.errors.push_back("models must be an array");
            return parsed;
        }
        for (size_t i = 0; i < list.size(); ++i) {
            ModelSpec   model;
            std::string error;
            if (!parseModel(list[i], model, parsed.errors, error)) {
                parsed.errors.push_back(std::move(error));
                continue;
            }
            auto existing = std::find_if(
                parsed.config.models.begin(),
                parsed.config.models.end(),
                [&model](const ModelSpec& item) { return item.name == model.name; }
            );
            if (existing != parsed.config.models.end()) {
                *existing = std::move(model);
            } else {
                parsed.config.models.push_back(std::move(model));
            }
        }
    }
    return parsed;
}

int64_t estimateModelBytes(const ModelSpec& spec) {
    if (spec.estimatedBytes > 0) {
        return spec.estimatedBytes;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path  path = pathFromUtf8(spec.path);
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

} // namespace agentxx_ggml
