/// 不依赖主程序的命令行自检：直接调用三个引擎适配器，用来确认链接与推理调用路径。
///
///   agentxx_ggml_selftest --status
///   agentxx_ggml_selftest --devices [model.gguf]
///   agentxx_ggml_selftest --config <args.json>
///   agentxx_ggml_selftest --panel <args.json>
///   agentxx_ggml_selftest --panel-items <args.json>
///   agentxx_ggml_selftest --llm <model.gguf> [prompt]
///   agentxx_ggml_selftest --image <model.safetensors> <output.png> [prompt]
///   agentxx_ggml_selftest --asr <model-dir> <audio.wav>
///   agentxx_ggml_selftest --tts <model-dir> <output.wav> <text>
///   agentxx_ggml_selftest --ocr-graph <model.gguf> <inputs.txt> <out-prefix>
///   agentxx_ggml_selftest --ocr <args.json|file> <image> [out.json]
///
/// 可选环境变量：
///   GGML_SELFTEST_FAMILY   audio.cpp 模型族（默认 sense_asr / pocket_tts）
///   GGML_SELFTEST_TASK     audio.cpp 任务名（默认按命令取 asr / tts）
///   GGML_SELFTEST_VOICE    TTS 内置声音名（例如 alba）
///   GGML_SELFTEST_VOICE_REF  TTS 参考音频（需要参考音频的族，例如 cosyvoice3）
///   GGML_SELFTEST_REQUEST_OPTION  请求选项，`键=值,键=值`（例如 template_name=cross_lingual）
///   GGML_SELFTEST_VAD      ASR 用的 VAD 权重文件（默认用插件目录的内置 silero_vad）
#include "engines/audio_engine.h"
#include "engines/llama_engine.h"
#include "engines/paddle_ocr/ocr_graph.h"
#include "engines/paddle_ocr/ocr_pipeline.h"
#include "engines/sd_engine.h"
#include "runtime/ggml_env.h"
#include "runtime/model_pool.h"
#include "runtime/path_util.h"
#include "runtime/task_queue.h"
#include "tav_capability.h"
#include "tav_config.h"
#include "tav_panel.h"
#include "tav_panel_source.h"

#include "pluginxx/ui/parse.h"

#include "utilxx_base/json.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>

using namespace agentxx_ggml;

namespace {

int32_t defaultThreads() {
    const uint32_t hardware = std::thread::hardware_concurrency();
    return static_cast<int32_t>(hardware == 0 ? 4 : std::min<uint32_t>(hardware, 16));
}

LogFn consoleLog() {
    return [](std::string_view text) {
        std::printf("[engine] %.*s\n", static_cast<int>(text.size()), text.data());
        std::fflush(stdout);
    };
}

ModelSpec baseSpec(std::string name, const std::string& path) {
    ModelSpec spec;
    spec.name = std::move(name);
    spec.path = path;
    spec.gpuLayers = -1;
    return spec;
}

/// 参数可以是一段 JSON 文本，也可以是包含 JSON 的文件路径
bool readConfigText(const std::string& argument, std::string& text) {
    text = argument;
    if (!text.empty() && text.front() != '{') {
        std::ifstream file(pathFromUtf8(text), std::ios::binary);
        if (!file) {
            std::printf("cannot open config file: %s\n", argument.c_str());
            return false;
        }
        text.assign(
            (std::istreambuf_iterator<char>(file)),
            std::istreambuf_iterator<char>()
        );
    }
    return true;
}

int runStatus() {
    GgmlEnv env;
    env.ensureInitialized();
    std::printf("llama   : %s\n", LlamaEngine::version().c_str());
    std::printf("sd      : %s\n", SdEngine::version().c_str());
    std::printf("audio   : %s\n", AudioEngine::version().c_str());
    std::printf("devices : %s\n", env.summary().c_str());
    std::printf(
        "memory  : host available %.0fMB / total %.0fMB, process rss %.0fMB\n",
        static_cast<double>(GgmlEnv::hostAvailableBytes()) / (1024.0 * 1024.0),
        static_cast<double>(GgmlEnv::hostTotalBytes()) / (1024.0 * 1024.0),
        static_cast<double>(GgmlEnv::processResidentBytes()) / (1024.0 * 1024.0)
    );
    return 0;
}

int runConfig(const std::string& argument) {
    std::string text;
    if (!readConfigText(argument, text)) {
        return 1;
    }
    const TavConfigParse parsed = parseTavConfig(text);
    for (const auto& warning : parsed.errors) {
        std::printf("warning: %s\n", warning.c_str());
    }
    std::printf("models=%zu policy=%s budget_ratio=%.2f reserve_mb=%lld threads=%d\n",
                parsed.config.models.size(),
                parsed.config.memory.policy.c_str(),
                parsed.config.memory.ramBudgetRatio,
                static_cast<long long>(parsed.config.memory.reserveBytes / (1024 * 1024)),
                parsed.config.devices.threads);
    for (const auto& model : parsed.config.models) {
        std::printf(
            "  %s: engine=%s kind=%s path=%s family=%s task=%s mode=%s context=%d batch=%d threads=%d n_predict=%d temp=%.2f options=%zu request_options=%zu load_options=%zu estimated_mb=%.0f\n",
            model.name.c_str(),
            std::string{engineName(model.engine)}.c_str(),
            std::string{modelKindName(model.kind)}.c_str(),
            model.path.c_str(),
            model.family.c_str(),
            model.task.c_str(),
            model.mode.c_str(),
            model.context,
            model.batchSize,
            model.threads,
            model.maxTokens,
            static_cast<double>(model.temperature),
            model.options.is_object() ? model.options.size() : 0,
            model.requestOptions.is_object() ? model.requestOptions.size() : 0,
            model.loadOptions.is_object() ? model.loadOptions.size() : 0,
            static_cast<double>(estimateModelBytes(model)) / (1024.0 * 1024.0)
        );
    }
    return 0;
}

/// 侧边栏面板的快照（agent 侧发给客户端的那份 JSON）：只看配置与内存估算，不加载模型
///
/// `items` 为真时再打印一份组件树（`panelItemsOf` 的结果）：看的不是数字，而是面板上
/// 到底摆成了什么样子（`|- 名字: …` 行与末尾的运行设备行）。
int runPanel(const std::string& argument, bool items) {
    std::string text;
    if (!readConfigText(argument, text)) {
        return 1;
    }
    const TavConfigParse parsed = parseTavConfig(text);
    for (const auto& warning : parsed.errors) {
        std::printf("warning: %s\n", warning.c_str());
    }

    EngineSet engines; // 空实现：这里只需要模型池的预算与逐条运行态
    ModelPool pool(parsed.config, std::move(engines), "");
    TaskQueue queue(pool, parsed.config.queue, LogFn{});
    // 自检程序不起 ggml，没有设备表可报：把配置里的默认值与可选设备写在硬件行上
    PanelHardware hardware;
    hardware.backend = parsed.config.devices.backend;
    hardware.device  = parsed.config.devices.device;
    for (const auto& option : parsed.config.devices.options) {
        hardware.options.push_back(PanelDeviceOption{option.backend, option.device, option.name});
    }
    PanelSnapshot snapshot = buildPanelSnapshot(
        parsed.config.models,
        parsed.config.memory,
        parsed.config.devices,
        hardware,
        pool,
        queue,
        parsed.errors
    );
    snapshot.tick = 1;
    std::printf("%s\n", panelSnapshotJson(snapshot).c_str());
    if (items) {
        std::printf(
            "%s\n",
            pluginxx::ui::dumpBlocks(panelItemsOf(snapshot, true)).dump().c_str()
        );
    }
    return 0;
}

/// audiocpp 报上来的设备（插件面板的可选设备里就有这些）
///
/// audiocpp 没有列设备的 C 接口，设备名是从它初始化后端时打印的日志里认出来的；
/// 后端在第一次加载模型时才注册，所以可以传一个模型路径把这条路跑一遍。
int runDevices(const std::string& modelPath) {
    AudioEngine engine("best", 0, defaultThreads(), consoleLog());
    std::string error;
    if (!engine.initialize(error)) {
        std::printf("audio engine is unavailable: %s\n", error.c_str());
        return 1;
    }
    if (!modelPath.empty()) {
        ModelSpec spec = baseSpec("probe", modelPath);
        const char* family = std::getenv("GGML_SELFTEST_FAMILY");
        spec.family        = family != nullptr ? family : "sense_asr";
        auto model         = engine.load(spec, error);
        if (!model) {
            std::printf("load failed: %s\n", error.c_str());
            return 1;
        }
    }
    // 日志回调是同步的，但后端注册可能发生在加载收尾阶段：轮询等设备出现，最多 5 秒
    std::vector<AudioDevice> devices;
    const auto               deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        devices = engine.devices();
        if (!devices.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (devices.empty()) {
        std::printf("audiocpp reported no device beyond CPU\n");
        return 1;
    }
    for (const auto& device : devices) {
        std::printf("%s %d \"%s\"\n", device.backend.c_str(), device.device, device.name.c_str());
    }
    return 0;
}

int runLlm(const std::string& modelPath, const std::string& prompt) {
    GgmlEnv env;
    env.ensureInitialized();
    LlamaEngine engine(defaultThreads(), consoleLog());
    std::string error;
    ModelSpec   spec = baseSpec("llm", modelPath);
    spec.engine      = EngineKind::LlamaCpp;
    spec.kind        = ModelKind::Text;
    auto model       = engine.load(spec, error);
    if (!model) {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }
    LlmRequest request;
    request.prompt      = prompt;
    request.maxTokens   = 128;
    request.temperature = 0.2f;
    LlmResult result;
    if (!model->generate(request, result, [] { return false; }, error)) {
        std::printf("generate failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("--- text (%d prompt tokens, %d output tokens) ---\n%s\n",
                result.promptTokens,
                result.outputTokens,
                result.text.c_str());
    return 0;
}

int runImage(const std::string& modelPath, const std::string& outputPath, const std::string& prompt) {
    GgmlEnv  env;
    env.ensureInitialized();
    SdEngine engine(defaultThreads(), "", consoleLog());
    std::string error;
    ModelSpec   spec = baseSpec("sd", modelPath);
    spec.engine      = EngineKind::StableDiffusionCpp;
    spec.kind        = ModelKind::Image;
    auto model       = engine.load(spec, error);
    if (!model) {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }
    ImageRequest request;
    request.prompt     = prompt;
    request.outputPath = outputPath;
    request.width      = 256;
    request.height     = 256;
    request.steps      = 4;
    ImageResult result;
    if (!model->generate(request, result, [] { return false; }, error)) {
        std::printf("generate failed: %s\n", error.c_str());
        return 1;
    }
    for (const auto& path : result.paths) {
        std::printf("image written: %s (%dx%d)\n", path.c_str(), result.width, result.height);
    }
    return 0;
}

/// 视频生成自检：用插件同样的模型池路径跑一条视频模型
///
///   agentxx_ggml_selftest --video <args.json|file> <output.avi> [prompt]
///
/// 配置文本与 `--config` / `--panel` 同一份（`models` 里第一条 `kind: video` 的
/// 模型拿去跑）；用 `GGML_SELFTEST_MODEL=名字` 指定另一条。
int runVideo(const std::string& configArg, const std::string& outputPath, const std::string& prompt) {
    std::string text;
    if (!readConfigText(configArg, text)) {
        return 1;
    }
    const TavConfigParse parsed = parseTavConfig(text);
    for (const auto& warning : parsed.errors) {
        std::printf("warning: %s\n", warning.c_str());
    }
    std::string wanted = std::getenv("GGML_SELFTEST_MODEL") ? std::getenv("GGML_SELFTEST_MODEL") : "";
    if (wanted.empty()) {
        for (const auto& model : parsed.config.models) {
            if (model.kind == ModelKind::Video) {
                wanted = model.name;
                break;
            }
        }
    }
    if (wanted.empty()) {
        std::printf("no video model in the config (set kind: video or GGML_SELFTEST_MODEL)\n");
        return 1;
    }

    GgmlEnv env;
    env.ensureInitialized();
    const int32_t threads = defaultThreads();
    LogFn         log     = consoleLog();
    LlamaEngine   llama(threads, log);
    SdEngine      sd(threads, "", log);

    EngineSet engines;
    engines.loadLlm = [&llama](const ModelSpec& spec, std::string& error) {
        return llama.load(spec, error);
    };
    engines.loadImage = [&sd](const ModelSpec& spec, std::string& error) {
        return sd.load(spec, error);
    };
    engines.loadVideo = [&sd](const ModelSpec& spec, std::string& error) {
        return sd.loadVideo(spec, error);
    };

    ModelPool pool(parsed.config, std::move(engines), "");
    std::string error;
    ResidentModel* resident = pool.acquire(wanted, error);
    if (resident == nullptr) {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }
    if (!resident->video) {
        std::printf("model '%s' is not a video model\n", wanted.c_str());
        pool.release(resident);
        return 1;
    }

    VideoRequest request;
    request.prompt     = prompt;
    request.outputPath = outputPath;
    // 环境变量里可以临时改几个常用值（不改配置也能试别的时长 / 尺寸）
    if (const char* v = std::getenv("GGML_SELFTEST_WIDTH"); v != nullptr && *v != '\0') {
        request.width = std::atoi(v);
    }
    if (const char* v = std::getenv("GGML_SELFTEST_HEIGHT"); v != nullptr && *v != '\0') {
        request.height = std::atoi(v);
    }
    if (const char* v = std::getenv("GGML_SELFTEST_FPS"); v != nullptr && *v != '\0') {
        request.fps = std::atoi(v);
    }
    if (const char* v = std::getenv("GGML_SELFTEST_FRAMES"); v != nullptr && *v != '\0') {
        request.videoFrames = std::atoi(v);
    }
    if (const char* v = std::getenv("GGML_SELFTEST_STEPS"); v != nullptr && *v != '\0') {
        request.steps = std::atoi(v);
    }

    VideoResult result;
    const bool  ok = resident->video->generate(request, result, [] { return false; }, error);
    pool.release(resident);
    if (!ok) {
        std::printf("generate failed: %s\n", error.c_str());
        return 1;
    }
    std::printf(
        "video written: %s (%dx%d, %d fps, %d frames, %.2fs%s)\n",
        result.path.c_str(),
        result.width,
        result.height,
        result.fps,
        result.frames,
        result.seconds,
        result.hasAudio ? ", with audio" : ""
    );
    if (result.hasAudio) {
        std::printf(
            "audio: %d Hz, %d channels, %.2fs\n",
            result.audioSampleRate,
            result.audioChannels,
            result.audioSeconds
        );
    }
    return 0;
}

int runAudio(bool tts, const std::string& modelPath, const std::string& inputOrOutput, const std::string& text) {
    GgmlEnv     env;
    env.ensureInitialized();
    // 默认还是 CPU；要试显卡就设 GGML_SELFTEST_BACKEND=vulkan（配 GGML_SELFTEST_DEVICE=1）
    const char* backendEnv = std::getenv("GGML_SELFTEST_BACKEND");
    const std::string backend = (backendEnv != nullptr && *backendEnv != '\0') ? backendEnv : "cpu";
    int32_t     device = 0;
    if (const char* deviceEnv = std::getenv("GGML_SELFTEST_DEVICE"); deviceEnv != nullptr && *deviceEnv != '\0') {
        device = std::atoi(deviceEnv);
    }
    std::printf("audio backend: %s %d\n", backend.c_str(), device);
    AudioEngine engine(backend, device, defaultThreads(), consoleLog());
    std::string error;
    if (!engine.initialize(error)) {
        std::printf("audio engine unavailable: %s\n", error.c_str());
        return 1;
    }
    ModelSpec spec = baseSpec("audio", modelPath);
    spec.engine    = EngineKind::AudioCpp;
    // 族、参考音频、请求选项都能用环境变量改，方便直接试别的族（例如 cosyvoice3）
    const char* familyEnv = std::getenv("GGML_SELFTEST_FAMILY");
    spec.family    = (familyEnv != nullptr && *familyEnv != '\0')
                         ? familyEnv
                         : (tts ? "pocket_tts" : "sense_asr");
    spec.task      = tts ? "tts" : "asr";
    spec.kind      = tts ? ModelKind::Tts : ModelKind::Asr;
    if (const char* voiceRef = std::getenv("GGML_SELFTEST_VOICE_REF"); voiceRef != nullptr && *voiceRef != '\0') {
        spec.voiceRef = voiceRef;
    }
    if (const char* requestOptions = std::getenv("GGML_SELFTEST_REQUEST_OPTION");
        requestOptions != nullptr && *requestOptions != '\0') {
        spec.requestOptions = utilxx_base::Json::object();
        std::string text{requestOptions};
        size_t      start = 0;
        while (start <= text.size()) {
            const size_t comma = text.find(',', start);
            const std::string entry = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            const size_t equal = entry.find('=');
            if (equal != std::string::npos) {
                spec.requestOptions[entry.substr(0, equal)] = entry.substr(equal + 1);
            }
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
    }
    if (const char* vad = std::getenv("GGML_SELFTEST_VAD"); vad != nullptr && *vad != '\0') {
        spec.options = utilxx_base::Json::object();
        spec.options["sense_asr.vad_model_path"] = std::string{vad};
    }
    auto model     = engine.load(spec, error);
    if (!model) {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }
    const auto noCancel = [] { return false; };
    if (!tts) {
        AsrRequest request;
        request.audioPath = inputOrOutput;
        AsrResult result;
        if (!model->transcribe(request, result, noCancel, error)) {
            std::printf("transcribe failed: %s\n", error.c_str());
            return 1;
        }
        std::printf("--- transcript ---\n%s\n", result.text.c_str());
        return 0;
    }
    TtsRequest request;
    request.text       = text;
    request.voiceId    = std::getenv("GGML_SELFTEST_VOICE") ? std::getenv("GGML_SELFTEST_VOICE") : "";
    request.outputPath = inputOrOutput;
    TtsResult result;
    if (!model->speak(request, result, noCancel, error)) {
        std::printf("speak failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("audio written: %s (%d Hz, %d ch, %.2fs)\n",
                result.path.c_str(),
                result.sampleRate,
                result.channels,
                result.seconds);
    return 0;
}

/// 直接跑一次图模型：输入描述文件每行`名字 f|i 维度1,维度2,... 二进制文件路径`
/// [device] 为空时用环境变量 GGML_OCR_DEVICE，再没有就 auto
int runOcrGraph(const std::string& modelPath, const std::string& specPath, const std::string& outPrefix,
                const std::string& device, int threads) {
    ocr::GraphModel model;
    std::string     error;
    std::string     wantDevice = device;
    if (wantDevice.empty()) {
        if (const char* env = std::getenv("GGML_OCR_DEVICE"); env != nullptr) {
            wantDevice = env;
        }
    }
    if (!model.load(modelPath, wantDevice, threads, error)) {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("loaded %s arch=%s device=%s ops=%zu\n", modelPath.c_str(),
                model.arch().c_str(), model.deviceName().c_str(), model.program().ops.size());

    std::ifstream spec(pathFromUtf8(specPath));
    if (!spec) {
        std::printf("cannot open %s\n", specPath.c_str());
        return 1;
    }
    std::vector<ocr::GraphInput> inputs;
    std::string line;
    while (std::getline(spec, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::string name, kind, dims, path;
        std::istringstream iss(line);
        if (!(iss >> name >> kind >> dims >> path)) {
            std::printf("bad input line: %s\n", line.c_str());
            return 1;
        }
        ocr::GraphInput input;
        input.name = name;
        size_t pos = 0;
        while (pos <= dims.size()) {
            const size_t comma = dims.find(',', pos);
            const std::string token = comma == std::string::npos ? dims.substr(pos) : dims.substr(pos, comma - pos);
            if (!token.empty()) {
                input.shape.push_back(std::stoll(token));
            }
            if (comma == std::string::npos) {
                break;
            }
            pos = comma + 1;
        }
        std::ifstream data(pathFromUtf8(path), std::ios::binary);
        if (!data) {
            std::printf("cannot open %s\n", path.c_str());
            return 1;
        }
        if (kind == "f") {
            data.seekg(0, std::ios::end);
            const size_t bytes = static_cast<size_t>(data.tellg());
            data.seekg(0, std::ios::beg);
            input.floats.resize(bytes / sizeof(float));
            data.read(reinterpret_cast<char*>(input.floats.data()), static_cast<std::streamsize>(bytes));
        } else {
            data.seekg(0, std::ios::end);
            const size_t bytes = static_cast<size_t>(data.tellg());
            data.seekg(0, std::ios::beg);
            input.ints.resize(bytes / sizeof(int64_t));
            data.read(reinterpret_cast<char*>(input.ints.data()), static_cast<std::streamsize>(bytes));
        }
        inputs.push_back(std::move(input));
    }

    std::vector<ocr::GraphOutput> outputs;
    const auto t0 = std::chrono::steady_clock::now();
    if (!model.run(inputs, outputs, error)) {
        std::printf("run failed: %s\n", error.c_str());
        return 1;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("run ok in %lld ms, %zu outputs\n", static_cast<long long>(ms), outputs.size());
    for (const auto& out : outputs) {
        std::string shapeText;
        for (size_t i = 0; i < out.shape.size(); ++i) {
            if (i > 0) {
                shapeText += ',';
            }
            shapeText += std::to_string(out.shape[i]);
        }
        std::printf("output %s shape=[%s] %s\n", out.name.c_str(), shapeText.c_str(),
                    out.isFloat ? "float" : "int");
        const std::string suffix = out.isFloat ? ".f32" : ".i64";
        std::ofstream file(pathFromUtf8(outPrefix + "." + out.name + suffix), std::ios::binary);
        if (out.isFloat) {
            file.write(reinterpret_cast<const char*>(out.floats.data()),
                       static_cast<std::streamsize>(out.floats.size() * sizeof(float)));
        } else {
            file.write(reinterpret_cast<const char*>(out.ints.data()),
                       static_cast<std::streamsize>(out.ints.size() * sizeof(int64_t)));
        }
        std::ofstream shapeFile(pathFromUtf8(outPrefix + "." + out.name + ".shape"));
        shapeFile << shapeText << "\n";
    }
    return 0;
}

/// 跑一次完整的 OCR 流水线：配置里要有 paddle-ocr 模型（可只含 det / rec）
///
/// 走的是插件能力同一条路（模型池 + 队列 + TavCapabilities::runOcr），
/// 打印能力返回的 JSON；给了 [out.json] 时再写一份到文件。
int runOcr(const std::string& configArg, const std::string& image, const std::string& outPath) {
    std::string text;
    if (!readConfigText(configArg, text)) {
        return 1;
    }
    const TavConfigParse parsed = parseTavConfig(text);
    for (const auto& warning : parsed.errors) {
        std::printf("warning: %s\n", warning.c_str());
    }
    if (parsed.config.byKind(ModelKind::Ocr).empty()) {
        std::printf("no paddle-ocr model in the config\n");
        return 1;
    }

    const int32_t threads = parsed.config.devices.threads > 0 ? parsed.config.devices.threads
                                                              : defaultThreads();
    const std::string prefer = parsed.config.devices.prefer;
    const std::string device = (prefer.empty() || prefer == "auto") ? std::string{} : prefer;

    EngineSet engines;
    engines.loadOcr = [device, threads](const ModelSpec& spec, std::string& error) {
        const int modelThreads = spec.threads > 0 ? spec.threads : threads;
        return ocr::loadPaddleOcrModel(spec, device, modelThreads, error);
    };

    ModelPool pool(parsed.config, std::move(engines), "");
    TaskQueue queue(pool, parsed.config.queue, consoleLog());
    queue.start();

    auto            config = std::make_shared<TavConfig>(parsed.config);
    TavCapabilities capabilities(pool, queue, [config] { return config; });
    utilxx_base::Json argsJson = utilxx_base::Json::object();
    argsJson["image"]         = image;
    const std::string result = capabilities.runOcr(argsJson.dump(), [] { return false; });
    std::printf("%s\n", result.c_str());
    if (!outPath.empty()) {
        std::ofstream out(pathFromUtf8(outPath), std::ios::binary);
        out << result;
    }
    queue.stop();
    return result.find("\"ok\":true") != std::string::npos ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: %s --status | --devices | --config <args.json|file> | "
                    "--panel <args.json|file> | "
                    "--panel-items <args.json|file> | "
                    "--llm <model.gguf> [prompt] | "
                    "--image <model> <out.png> [prompt] | "
                    "--video <args.json|file> <out.avi> [prompt] | "
                    "--asr <model-dir> <audio.wav> | "
                    "--tts <model-dir> <out.wav> <text> | "
                    "--ocr-graph <model.gguf> <inputs.txt> <out-prefix> | "
                    "--ocr <args.json|file> <image> [out.json]\n",
                    argv[0]);
        return 2;
    }
    const std::string command = argv[1];
    if (command == "--status") {
        return runStatus();
    }
    if (command == "--devices") {
        return runDevices(argc >= 3 ? std::string{argv[2]} : std::string{});
    }
    if (command == "--config" && argc >= 3) {
        return runConfig(argv[2]);
    }
    if (command == "--panel" && argc >= 3) {
        return runPanel(argv[2], false);
    }
    if (command == "--panel-items" && argc >= 3) {
        return runPanel(argv[2], true);
    }
    if (command == "--llm" && argc >= 3) {
        return runLlm(argv[2], argc >= 4 ? argv[3] : "Hello, reply in one short sentence.");
    }
    if (command == "--image" && argc >= 4) {
        return runImage(argv[2], argv[3], argc >= 5 ? argv[4] : "a red cube on a table");
    }
    if (command == "--video" && argc >= 4) {
        return runVideo(
            argv[2],
            argv[3],
            argc >= 5 ? argv[4] : "a red cube on a table, slow camera push in"
        );
    }
    if (command == "--asr" && argc >= 4) {
        return runAudio(false, argv[2], argv[3], "");
    }
    if (command == "--tts" && argc >= 5) {
        return runAudio(true, argv[2], argv[3], argv[4]);
    }
    if (command == "--ocr-graph" && argc >= 5) {
        return runOcrGraph(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : "",
                           argc >= 7 ? std::atoi(argv[6]) : 0);
    }
    if (command == "--ocr" && argc >= 4) {
        return runOcr(argv[2], argv[3], argc >= 5 ? argv[4] : "");
    }
    std::printf("unknown command or missing arguments\n");
    return 2;
}
