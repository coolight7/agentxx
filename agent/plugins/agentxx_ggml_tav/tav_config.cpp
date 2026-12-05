#include "tav_config.h"

#include "runtime/path_util.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <system_error>

namespace agentxx_ggml_tav {

using utilxx_base::Json;

std::string_view engineName(EngineKind kind) noexcept {
    switch (kind) {
        case EngineKind::Llama:
            return "llama";
        case EngineKind::Diffusion:
            return "sd";
        case EngineKind::Audio:
            return "audio";
    }
    return "llama";
}

bool parseEngineName(std::string_view text, EngineKind& out) noexcept {
    if (text.empty()) {
        return false;
    }
    if (text == "llama" || text == "llm" || text == "text") {
        out = EngineKind::Llama;
        return true;
    }
    if (text == "sd" || text == "diffusion" || text == "image" || text == "video") {
        out = EngineKind::Diffusion;
        return true;
    }
    if (text == "audio" || text == "audiocpp" || text == "asr" || text == "tts") {
        out = EngineKind::Audio;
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
    if (text == "image" || text == "video" || text == "diffusion" || text == "sd") {
        out = ModelKind::Image;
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

/// 读字符串字段；类型不对时返回默认值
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

/// 按字段推断引擎：给了 audio 家族说明就是 audio；给了图片生成方式就是 sd
EngineKind inferEngine(const Json& item) {
    if (!strOf(item, "family").empty()) {
        return EngineKind::Audio;
    }
    const std::string task = strOf(item, "task");
    if (task == "txt2img" || task == "img2img" || task == "edit" || task == "txt2vid" ||
        task == "img2vid" || task == "vid2vid") {
        return EngineKind::Diffusion;
    }
    return EngineKind::Llama;
}

ModelKind inferKind(EngineKind engine, std::string_view task) {
    switch (engine) {
        case EngineKind::Diffusion:
            return ModelKind::Image;
        case EngineKind::Audio:
            return isTtsTask(task) ? ModelKind::Tts : ModelKind::Asr;
        case EngineKind::Llama:
        default:
            return ModelKind::Text;
    }
}

/// 解析单条模型配置；失败时写 `error` 并返回 false
bool parseModel(const Json& item, ModelSpec& model, std::string& error) {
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
    if (!engineText.empty() && !parseEngineName(engineText, model.engine)) {
        error = "model '" + model.name + "' has unknown engine '" + engineText + "'";
        return false;
    }
    if (engineText.empty()) {
        model.engine = inferEngine(item);
    }

    model.task   = strOf(item, "task");
    model.family = strOf(item, "family");
    if (model.engine == EngineKind::Audio && model.task.empty()) {
        model.task = "asr";
    }
    if (model.engine == EngineKind::Diffusion && model.task.empty()) {
        model.task = "txt2img";
    }

    const std::string kindText = strOf(item, "kind");
    if (!kindText.empty()) {
        if (!parseModelKind(kindText, model.kind)) {
            error = "model '" + model.name + "' has unknown kind '" + kindText + "'";
            return false;
        }
    } else {
        model.kind = inferKind(model.engine, model.task);
    }

    model.context        = static_cast<int32_t>(intOf(item, "context", 0));
    model.gpuLayers      = static_cast<int32_t>(intOf(item, "gpu_layers", -1));
    model.threads        = static_cast<int32_t>(intOf(item, "threads", 0));
    model.keepResident   = boolOf(item, "keep_resident", false);
    model.idleReleaseMs  = intOf(item, "idle_release_ms", -1);
    model.estimatedBytes = mbToBytes(numOf(item, "estimated_mb", 0.0));

    if (item.contains("params") && item["params"].is_object()) {
        model.params = item["params"];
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
    const int64_t threads = intOf(object, "threads", 0);
    if (threads > 0) {
        devices.threads = static_cast<int32_t>(threads);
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
        if (!parseModel(list[i], model, error)) {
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
            if (!parseModel(list[i], model, error)) {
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

} // namespace agentxx_ggml_tav
