#include "tav_panel_source.h"

#include "runtime/ggml_env.h"
#include "runtime/model_pool.h"
#include "runtime/path_util.h"
#include "runtime/task_queue.h"

#include "utilxx_base/json.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace agentxx_ggml {

namespace {

using utilxx_base::Json;

constexpr double kBytesPerMb = 1024.0 * 1024.0;

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/// 占用显示：小于 1GB 用 MB，否则 GB（保留一位小数）
std::string formatSize(int64_t bytes) {
    if (bytes <= 0) {
        return "—";
    }
    char buffer[32];
    const double mb = static_cast<double>(bytes) / kBytesPerMb;
    if (mb < 1024.0) {
        std::snprintf(buffer, sizeof(buffer), "%.0fMB", mb);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1fGB", mb / 1024.0);
    }
    return buffer;
}

/// 时长（毫秒）→ 人能读的文本；0 表示不释放
std::string formatDuration(int64_t ms) {
    if (ms <= 0) {
        return "不自动释放";
    }
    if (ms < 1000) {
        return std::to_string(ms) + "ms";
    }
    if (ms < 60 * 1000) {
        return std::to_string(ms / 1000) + " 秒";
    }
    if (ms < 60 * 60 * 1000) {
        return std::to_string(ms / (60 * 1000)) + " 分钟";
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1f 小时", static_cast<double>(ms) / (60.0 * 60.0 * 1000.0));
    return buffer;
}

/// "多久以前"（用于最近使用 / 已加载）
std::string formatAgo(int64_t agoMs) {
    if (agoMs < 0) {
        return "—";
    }
    if (agoMs < 1000) {
        return "刚刚";
    }
    return formatDuration(agoMs) + "前";
}

std::string fileNameOf(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    const std::filesystem::path value = pathFromUtf8(path);
    const std::string           name  = pathToUtf8(value.filename());
    return name.empty() ? std::string{path} : name;
}

std::string parentOf(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    return pathToUtf8(pathFromUtf8(path).parent_path());
}

std::string_view flashAttnText(int32_t value) {
    if (value > 0) {
        return "开";
    }
    if (value == 0) {
        return "关";
    }
    return "auto";
}

std::string_view loadModeText(ModelLoadMode mode) {
    switch (mode) {
        case ModelLoadMode::Auto:
            return "auto";
        case ModelLoadMode::Mmap:
            return "mmap";
        case ModelLoadMode::Mlock:
            return "mlock";
        case ModelLoadMode::MmapMlock:
            return "mmap + mlock";
        case ModelLoadMode::DirectIo:
            return "direct-io";
        case ModelLoadMode::None:
            return "no-mmap";
    }
    return "auto";
}

bool numberOption(const Json& options, std::string_view key, double& out) {
    if (!options.is_object()) {
        return false;
    }
    const auto it = options.find(key);
    if (it == options.end() || !it->is_number()) {
        return false;
    }
    out = it->get<double>();
    return true;
}

std::string textOption(const Json& options, std::string_view key) {
    if (!options.is_object()) {
        return {};
    }
    const auto it = options.find(key);
    if (it == options.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

/// 数字 → 不带多余小数的文本（7.0 显示成 7）
std::string numberText(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.4g", value);
    return buffer;
}

void addDetail(std::vector<PanelDetail>& out, std::string label, std::string value) {
    if (value.empty()) {
        return;
    }
    out.push_back(PanelDetail{std::move(label), std::move(value)});
}

/// llama.cpp 的参数行
void appendLlamaDetails(std::vector<PanelDetail>& out, const ModelSpec& spec, int32_t deviceThreads) {
    addDetail(out, "上下文", std::to_string(spec.context));
    std::string batch = std::to_string(spec.batchSize);
    if (spec.ubatchSize > 0 && spec.ubatchSize != spec.batchSize) {
        batch += " / 微批 " + std::to_string(spec.ubatchSize);
    }
    addDetail(out, "批大小", std::move(batch));

    const int32_t threads = spec.threads > 0 ? spec.threads : deviceThreads;
    std::string   threadText = threads > 0 ? std::to_string(threads) : std::string{"自动"};
    if (spec.threadsBatch > 0 && spec.threadsBatch != threads) {
        threadText += " · 批线程 " + std::to_string(spec.threadsBatch);
    }
    addDetail(out, "线程", std::move(threadText));

    addDetail(out, "GPU 层", spec.gpuLayers < 0 ? std::string{"全部"} : std::to_string(spec.gpuLayers));
    addDetail(out, "加载方式", std::string{loadModeText(spec.loadMode)});
    addDetail(out, "Flash Attn", std::string{flashAttnText(spec.flashAttn)});
    if (spec.maxTokens > 0) {
        addDetail(out, "输出上限", std::to_string(spec.maxTokens));
    }

    std::string sampling;
    if (spec.temperature >= 0.0f) {
        sampling += "temp " + numberText(static_cast<double>(spec.temperature));
    }
    if (spec.topK > 0) {
        sampling += sampling.empty() ? "" : " · ";
        sampling += "top-k " + std::to_string(spec.topK);
    }
    if (spec.topP >= 0.0f) {
        sampling += sampling.empty() ? "" : " · ";
        sampling += "top-p " + numberText(static_cast<double>(spec.topP));
    }
    if (spec.seed != 0) {
        sampling += sampling.empty() ? "" : " · ";
        sampling += "seed " + std::to_string(spec.seed);
    }
    addDetail(out, "采样", std::move(sampling));
    if (!spec.chatTemplate.empty()) {
        addDetail(out, "聊天模板", spec.chatTemplate);
    }
}

/// stable-diffusion.cpp 的生成默认值（选项表键）
void appendImageDetails(std::vector<PanelDetail>& out, const ModelSpec& spec) {
    double width = 0.0;
    double height = 0.0;
    if (numberOption(spec.options, "width", width) && numberOption(spec.options, "height", height)) {
        addDetail(
            out,
            "尺寸",
            std::to_string(static_cast<int>(width)) + "x" + std::to_string(static_cast<int>(height))
        );
    } else if (numberOption(spec.options, "width", width)) {
        addDetail(out, "宽度", std::to_string(static_cast<int>(width)));
    } else if (numberOption(spec.options, "height", height)) {
        addDetail(out, "高度", std::to_string(static_cast<int>(height)));
    }

    double steps = 0.0;
    if (numberOption(spec.options, "sample.steps", steps)) {
        addDetail(out, "步数", numberText(steps));
    }
    double cfg = 0.0;
    if (numberOption(spec.options, "sample.guidance.txt_cfg", cfg)) {
        addDetail(out, "CFG", numberText(cfg));
    }
    addDetail(out, "采样方法", textOption(spec.options, "sample.method"));
    addDetail(out, "调度器", textOption(spec.options, "sample.scheduler"));
    double seed = 0.0;
    if (numberOption(spec.options, "seed", seed)) {
        addDetail(out, "种子", seed < 0 ? std::string{"随机"} : numberText(seed));
    }
    double batch = 0.0;
    if (numberOption(spec.options, "batch_count", batch)) {
        addDetail(out, "批量", numberText(batch));
    }
    // 视频模型：帧率、帧数，以及文本编码器（引用的模型名或直接给的路径）
    double fps = 0.0;
    if (numberOption(spec.options, "fps", fps)) {
        addDetail(out, "帧率", numberText(fps));
    }
    double frames = 0.0;
    if (numberOption(spec.options, "video_frames", frames)) {
        addDetail(out, "帧数", numberText(frames));
    }
    if (!spec.llmModel.empty()) {
        addDetail(out, "文本编码器", "模型 " + spec.llmModel);
    } else {
        const std::string llmPath = textOption(spec.options, "llm_path");
        if (!llmPath.empty()) {
            addDetail(out, "文本编码器", fileNameOf(llmPath));
        }
    }
    if (!spec.llmVisionModel.empty()) {
        addDetail(out, "视觉编码器", "模型 " + spec.llmVisionModel);
    } else {
        const std::string visionPath = textOption(spec.options, "llm_vision_path");
        if (!visionPath.empty()) {
            addDetail(out, "视觉编码器", fileNameOf(visionPath));
        }
    }
}

/// audio.cpp 的参数行
void appendAudioDetails(std::vector<PanelDetail>& out, const ModelSpec& spec) {
    addDetail(out, "模型族", spec.family);
    addDetail(out, "任务", spec.task);
    addDetail(out, "模式", spec.mode);
    addDetail(out, "声音", spec.voiceId);
    if (!spec.voiceRef.empty()) {
        addDetail(out, "参考音频", fileNameOf(spec.voiceRef));
    }
    // 后端与设备单独一行（带“更换”按钮），这里不再重复
    if (spec.options.is_object() && !spec.options.empty()) {
        addDetail(out, "会话选项", std::to_string(spec.options.size()) + " 项");
    }
    if (spec.loadOptions.is_object() && !spec.loadOptions.empty()) {
        addDetail(out, "加载选项", std::to_string(spec.loadOptions.size()) + " 项");
    }
}

/// paddle-ocr 的参数行：每个启用的阶段一行，再列两级阈值
void appendOcrDetails(std::vector<PanelDetail>& out, const ModelSpec& spec) {
    for (const auto& [key, stage] : ocrStages(spec.ocr)) {
        if (stage->model.empty()) {
            continue;
        }
        addDetail(out, std::string{key} + " 模型", fileNameOf(stage->model));
    }
    char text[96];
    std::snprintf(text, sizeof(text), "%.2f / %.2f / %.2f", static_cast<double>(spec.ocr.detThresh),
                  static_cast<double>(spec.ocr.detBoxThresh),
                  static_cast<double>(spec.ocr.detUnclipRatio));
    addDetail(out, "检测阈值", text);
    std::snprintf(text, sizeof(text), "%.2f / %.2f / %.2f", static_cast<double>(spec.ocr.layoutThreshold),
                  static_cast<double>(spec.ocr.clsThreshold),
                  static_cast<double>(spec.ocr.docOriThreshold));
    addDetail(out, "版面与方向阈值", text);
}

std::string stateOf(const ModelState& state) {
    if (state.resident) {
        return "resident";
    }
    if (state.loading) {
        return "loading";
    }
    return state.error.empty() ? "unloaded" : "error";
}

/// 这个模型自己的运行设备
///
/// 模型条目写了 `args.backend` / `args.device` 就用它，否则用插件的默认值；
/// 设备名从可选表里按后端 + 序号取，取不到就空着（面板只写后端与序号）。
PanelHardware deviceOf(const ModelSpec& spec, const PanelHardware& defaults) {
    PanelHardware device;
    device.backend = spec.backend.empty() ? defaults.backend : spec.backend;
    device.device  = spec.device >= 0 ? spec.device : defaults.device;
    if (!device.backend.empty()) {
        for (const auto& option : defaults.options) {
            if (option.backend == device.backend && option.device == device.device) {
                device.name = option.name;
                break;
            }
        }
    }
    return device;
}

} // namespace

PanelSnapshot buildPanelSnapshot(
    const std::vector<ModelSpec>&   models,
    const MemoryPolicy&             memory,
    const DevicePolicy&             devices,
    const PanelHardware&            hardware,
    const ModelPool&                pool,
    const TaskQueue&                queue,
    const std::vector<std::string>& configErrors
) {
    PanelSnapshot snapshot;
    snapshot.hardware        = hardware;
    snapshot.budgetMb        = static_cast<double>(pool.budgetBytes()) / kBytesPerMb;
    snapshot.residentMb      = static_cast<double>(pool.residentBytes()) / kBytesPerMb;
    snapshot.hostAvailableMb = static_cast<double>(GgmlEnv::hostAvailableBytes()) / kBytesPerMb;
    snapshot.processRssMb    = static_cast<double>(GgmlEnv::processResidentBytes()) / kBytesPerMb;
    snapshot.policy          = memory.policy;
    snapshot.configErrors    = configErrors;

    const QueueState queueState = queue.state();
    snapshot.queueRunning       = queueState.running;
    snapshot.queuePending       = queueState.pending;
    snapshot.queueMaxPending    = queueState.maxPending;
    snapshot.queueCurrent       = queueState.current;
    snapshot.completed          = queueState.completed;
    snapshot.failed             = queueState.failed;
    snapshot.lastError          = queueState.lastError;

    const std::vector<ModelState> states = pool.states();
    // 配置没写线程（0 = 用硬件线程数）时，按插件启动时的算法展示实际线程数
    const int32_t hardwareThreads = static_cast<int32_t>(std::thread::hardware_concurrency());
    const int32_t threads         = devices.threads > 0 ? devices.threads : hardwareThreads;

    for (const auto& spec : models) {
        PanelModelView model;
        model.name   = spec.name;
        model.engine = std::string{engineName(spec.engine)};
        model.kind   = std::string{modelKindName(spec.kind)};
        model.path   = spec.path;

        const ModelState* state = nullptr;
        for (const auto& candidate : states) {
            if (candidate.name == spec.name) {
                state = &candidate;
                break;
            }
        }

        const int64_t estimatedBytes = state != nullptr ? state->estimatedBytes
                                                        : estimateModelBytes(spec);
        model.estimatedMb = static_cast<double>(estimatedBytes) / kBytesPerMb;
        model.state       = state != nullptr ? stateOf(*state) : std::string{"unloaded"};
        model.hardware    = deviceOf(spec, hardware);
        if (state != nullptr) {
            model.error   = state->error;
            // 加载中或正在被任务使用：面板行首换成加载动画
            model.running = state->loading || state->refs > 0;
        }

        // 展开后的参数：先文件位置与引擎，再各引擎自己的参数，最后是池里的运行信息
        if (spec.engine == EngineKind::PaddleOcr) {
            // OCR 模型的路径按阶段分段，没有共同的模型文件
            addDetail(model.details, "引擎", model.engine);
            addDetail(model.details, "类型", model.kind);
            appendOcrDetails(model.details, spec);
        } else {
            addDetail(model.details, "模型文件", fileNameOf(spec.path));
            addDetail(model.details, "目录", parentOf(spec.path));
            addDetail(model.details, "引擎", model.engine);
            addDetail(model.details, "类型", model.kind);
        }

        switch (spec.engine) {
            case EngineKind::LlamaCpp:
                appendLlamaDetails(model.details, spec, threads);
                break;
            case EngineKind::StableDiffusionCpp:
                appendImageDetails(model.details, spec);
                break;
            case EngineKind::AudioCpp:
                appendAudioDetails(model.details, spec);
                break;
            case EngineKind::PaddleOcr:
                break;
        }

        addDetail(model.details, "估算占用", formatSize(estimatedBytes));
        addDetail(model.details, "常驻", spec.keepResident ? "是" : "否");
        const int64_t idleMs = spec.idleReleaseMs >= 0 ? spec.idleReleaseMs : memory.idleReleaseMs;
        addDetail(model.details, "空闲释放", formatDuration(idleMs));

        if (state != nullptr && state->resident) {
            model.details.push_back(PanelDetail{
                "已加载",
                formatAgo(nowMs() - state->loadedAtMs),
            });
            model.details.push_back(PanelDetail{
                "最近使用",
                formatAgo(nowMs() - state->lastUsedMs),
            });
            if (state->refs > 0) {
                addDetail(model.details, "正在使用", std::to_string(state->refs) + " 个任务");
            }
        }

        snapshot.models.push_back(std::move(model));
    }

    return snapshot;
}

} // namespace agentxx_ggml
