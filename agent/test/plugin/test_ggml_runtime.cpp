#include "agentxx-test/plugin/test_ggml_runtime.h"

#include "agentxx_ggml/runtime/ggml_env.h"
#include "agentxx_ggml/runtime/model_pool.h"
#include "agentxx_ggml/runtime/task_queue.h"
#include "agentxx_ggml/tav_config.h"
#include "agentxx_ggml/tav_panel.h"
#include "agentxx_ggml/tav_panel_source.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
int g_ggml_passed = 0;
int g_ggml_failed = 0;
} // namespace

#define XX_TEST_PASSED g_ggml_passed
#define XX_TEST_FAILED g_ggml_failed

// 测试替身：模型池与面板只用这几个内存数字，不链接真实 ggml
namespace agentxx_ggml {

GgmlEnv::~GgmlEnv() = default;

void GgmlEnv::ensureInitialized(const LogFn&) {}

std::vector<GgmlDevice> GgmlEnv::devices() const {
    return {};
}

bool GgmlEnv::hasGpu() const {
    return false;
}

int64_t GgmlEnv::hostTotalBytes() {
    return 8LL * 1024 * 1024 * 1024;
}

int64_t GgmlEnv::hostAvailableBytes() {
    return 6LL * 1024 * 1024 * 1024;
}

int64_t GgmlEnv::processResidentBytes() {
    return 256LL * 1024 * 1024;
}

std::string GgmlEnv::summary() const {
    return "stub";
}

} // namespace agentxx_ggml

namespace agentxx {
namespace test {

namespace {

using agentxx_ggml::AudioModel;
using agentxx_ggml::buildPanelSnapshot;
using agentxx_ggml::DevicePolicy;
using agentxx_ggml::EngineKind;
using agentxx_ggml::EngineSet;
using agentxx_ggml::ImageModel;
using agentxx_ggml::JobOutcome;
using agentxx_ggml::JobFn;
using agentxx_ggml::JobTicket;
using agentxx_ggml::LlmModel;
using agentxx_ggml::MemoryPolicy;
using agentxx_ggml::ModelKind;
using agentxx_ggml::ModelLoadMode;
using agentxx_ggml::ModelPool;
using agentxx_ggml::ModelSpec;
using agentxx_ggml::ModelState;
using agentxx_ggml::OcrModel;
using agentxx_ggml::OcrRequest;
using agentxx_ggml::OcrResult;
using agentxx_ggml::ocrStages;
using agentxx_ggml::PaddleOcrSpec;
using agentxx_ggml::PanelHardware;
using agentxx_ggml::PanelSnapshot;
using agentxx_ggml::parsePanelSnapshot;
using agentxx_ggml::parseTavConfig;
using agentxx_ggml::mergeTavConfig;
using agentxx_ggml::panelItemsOf;
using agentxx_ggml::panelSnapshotJson;
using agentxx_ggml::QueuePolicy;
using agentxx_ggml::QueueState;
using agentxx_ggml::resolveOcrStagePaths;
using agentxx_ggml::TaskQueue;
using agentxx_ggml::TavConfig;
using agentxx_ggml::TavConfigParse;
using agentxx_ggml::VideoModel;
using agentxx_ggml::estimateModelBytes;

/// 假引擎：记录每次加载拿到的声明，可让第一次加载停在等待条件上等另一个线程
struct FakeEngines {
    std::mutex              mutex;
    std::condition_variable cv;
    std::vector<int32_t>    llmContexts; ///< 每次 loadLlm 看到的 context 值
    bool                    gateEnabled = false;
    bool                    gateEntered = false;
    bool                    gateRelease = false;
    std::atomic<int>        activeLoads{0};
    std::atomic<int>        maxActiveLoads{0};
    std::vector<std::string> ocrDetModels; ///< 每次 loadOcr 看到的 det 模型路径 (已补全)

    struct StubLlm : LlmModel {
        bool generate(
            const agentxx_ggml::LlmRequest&,
            agentxx_ggml::LlmResult&,
            const agentxx_ggml::CancelCheck&,
            std::string&
        ) override {
            return true;
        }
    };
    struct StubImage : ImageModel {
        bool generate(
            const agentxx_ggml::ImageRequest&,
            agentxx_ggml::ImageResult&,
            const agentxx_ggml::CancelCheck&,
            std::string&
        ) override {
            return true;
        }
    };
    struct StubOcr : OcrModel {
        bool recognize(
            const OcrRequest&,
            OcrResult&          result,
            const agentxx_ggml::CancelCheck&,
            std::string&
        ) override {
            result.ok = true;
            return true;
        }
    };

    void enterLoad(const ModelSpec& spec) {
        const int now = activeLoads.fetch_add(1) + 1;
        int       expected = maxActiveLoads.load();
        while (now > expected && !maxActiveLoads.compare_exchange_weak(expected, now)) {
        }
        std::unique_lock<std::mutex> lock(mutex);
        llmContexts.push_back(spec.context);
        if (gateEnabled && !gateEntered) {
            gateEntered = true;
            cv.notify_all();
            cv.wait(lock, [this] { return gateRelease; });
        }
    }

    EngineSet make() {
        EngineSet set;
        set.loadLlm = [this](const ModelSpec& spec, std::string&) -> std::unique_ptr<LlmModel> {
            enterLoad(spec);
            activeLoads.fetch_sub(1);
            return std::make_unique<StubLlm>();
        };
        set.loadImage = [this](const ModelSpec& spec, std::string&) -> std::unique_ptr<ImageModel> {
            enterLoad(spec);
            activeLoads.fetch_sub(1);
            return std::make_unique<StubImage>();
        };
        set.loadOcr = [this](const ModelSpec& spec, std::string&) -> std::unique_ptr<OcrModel> {
            std::lock_guard<std::mutex> lock(mutex);
            ocrDetModels.push_back(spec.ocr.det.model);
            return std::make_unique<StubOcr>();
        };
        return set;
    }
};

ModelSpec makeLlmSpec(const std::string& name, int32_t context = 1024) {
    ModelSpec spec;
    spec.name    = name;
    spec.engine  = EngineKind::LlamaCpp;
    spec.kind    = ModelKind::Text;
    spec.path    = "fake.gguf";
    spec.context = context;
    return spec;
}

bool waitUntil(const std::function<bool()>& pred, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return pred();
}

void testConfigParse() {
    // audio 模型没写 task: 按 kind 推断 (TTS 用 tts, 其余 asr)
    const std::string text = R"({
        "models": [
            {"name": "speaker", "engine": "audio-cpp", "kind": "tts", "path": "tts-dir"},
            {"name": "listener", "engine": "audio-cpp", "path": "asr-dir"},
            {"name": "writer", "engine": "llama-cpp", "path": "llm.gguf",
             "args": {"ctx-size": 4096, "temp": 0.5, "unknown-arg": 1}},
            {"name": "dup", "engine": "llama-cpp", "path": "a.gguf"},
            {"name": "dup", "engine": "llama-cpp", "path": "b.gguf", "estimated_mb": 12}
        ],
        "devices": {"threads": 4}
    })";
    const TavConfigParse parsed = parseTavConfig(text);
    XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{4});
    if (parsed.config.models.size() >= 4) {
        XX_TEST_EXPECT_EQ(parsed.config.models[0].task, std::string{"tts"});
        XX_TEST_EXPECT_EQ(parsed.config.models[1].task, std::string{"asr"});
        XX_TEST_EXPECT_EQ(parsed.config.models[2].context, 4096);
        XX_TEST_EXPECT_TRUE(parsed.config.models[2].temperature > 0.49f);
        // 同名条目后者胜出
        XX_TEST_EXPECT_EQ(parsed.config.models[3].path, std::string{"b.gguf"});
        XX_TEST_EXPECT_TRUE(parsed.config.models[3].estimatedBytes > 0);
    }
    bool sawUnknownArg = false;
    bool sawDuplicate = false;
    for (const auto& warning : parsed.errors) {
        if (warning.find("unknown-arg") != std::string::npos) {
            sawUnknownArg = true;
        }
        if (warning.find("declared twice") != std::string::npos) {
            sawDuplicate = true;
        }
    }
    XX_TEST_EXPECT_TRUE(sawUnknownArg);
    XX_TEST_EXPECT_TRUE(sawDuplicate);
    XX_TEST_EXPECT_EQ(parsed.config.devices.threads, 4);

    // 叠加挂载覆盖: 同名覆盖不告警，新模型追加
    const TavConfigParse merged = mergeTavConfig(
        parsed.config,
        R"({"models": [{"name": "writer", "engine": "llama-cpp", "path": "new.gguf"},
                       {"name": "extra", "engine": "llama-cpp", "path": "x.gguf"}]})"
    );
    XX_TEST_EXPECT_EQ(merged.config.models.size(), size_t{5});
    XX_TEST_EXPECT_EQ(merged.errors.size(), size_t{0});
    const ModelSpec* writer = merged.config.find("writer");
    XX_TEST_EXPECT_TRUE(writer != nullptr);
    if (writer != nullptr) {
        XX_TEST_EXPECT_EQ(writer->path, std::string{"new.gguf"});
    }
}

void testArgTables() {
    // llama-cpp: 表驱动解析写入字段，不合法值给出告警并保留默认值
    {
        const TavConfigParse parsed = parseTavConfig(R"({
            "models": [
                {"name": "llm", "engine": "llama-cpp", "path": "a.gguf",
                 "args": {"ctx-size": 4096, "temp": 0.25, "load-mode": "mmap-mlock",
                          "flash-attn": "on", "seed": 7}}
            ]
        })");
        XX_TEST_EXPECT_TRUE(parsed.errors.empty());
        XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{1});
        if (!parsed.config.models.empty()) {
            const ModelSpec& m = parsed.config.models[0];
            XX_TEST_EXPECT_EQ(m.context, 4096);
            XX_TEST_EXPECT_TRUE(m.temperature > 0.24f && m.temperature < 0.26f);
            XX_TEST_EXPECT_TRUE(m.loadMode == ModelLoadMode::MmapMlock);
            XX_TEST_EXPECT_EQ(m.flashAttn, 1);
            XX_TEST_EXPECT_EQ(m.seed, 7u);
        }
    }
    {
        const TavConfigParse parsed = parseTavConfig(R"({
            "models": [
                {"name": "llm", "engine": "llama-cpp", "path": "a.gguf",
                 "args": {"ctx-size": "big", "seed": -1}}
            ]
        })");
        XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{1});
        if (!parsed.config.models.empty()) {
            XX_TEST_EXPECT_EQ(parsed.config.models[0].context, 32768);
            XX_TEST_EXPECT_EQ(parsed.config.models[0].seed, 0u);
        }
        bool sawType = false;
        bool sawSeed = false;
        for (const auto& warning : parsed.errors) {
            if (warning.find("ctx-size should be an integer") != std::string::npos) {
                sawType = true;
            }
            if (warning.find("seed should be a non-negative integer") != std::string::npos) {
                sawSeed = true;
            }
        }
        XX_TEST_EXPECT_TRUE(sawType);
        XX_TEST_EXPECT_TRUE(sawSeed);
    }
    // stable-diffusion-cpp: 映射表、引用键、选项表键与未知连字符键
    {
        const TavConfigParse parsed = parseTavConfig(R"({
            "models": [
                {"name": "sd", "engine": "stable-diffusion-cpp", "path": "m.safetensors",
                 "args": {"steps": 20, "vae": "vae.safetensors", "llm-model": "enc",
                          "sample.scheduler": "euler", "params_backend": "cuda",
                          "offload-to-cpu": true, "bogus-flag": 1}}
            ]
        })");
        XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{1});
        if (!parsed.config.models.empty()) {
            const ModelSpec& m = parsed.config.models[0];
            XX_TEST_EXPECT_EQ(m.llmModel, std::string{"enc"});
            XX_TEST_EXPECT_TRUE(m.offloadToCpu);
            const utilxx_base::Json& opts = m.options;
            XX_TEST_EXPECT_EQ(opts.value("sample.steps", 0), 20);
            XX_TEST_EXPECT_EQ(
                opts.value("vae_path", std::string{}),
                std::string{"vae.safetensors"}
            );
            XX_TEST_EXPECT_EQ(
                opts.value("sample.scheduler", std::string{}),
                std::string{"euler"}
            );
            XX_TEST_EXPECT_EQ(
                opts.value("params_backend", std::string{}),
                std::string{"*=cpu,cuda"}
            );
            XX_TEST_EXPECT_FALSE(opts.contains("bogus-flag"));
        }
        bool sawUnknown = false;
        for (const auto& warning : parsed.errors) {
            if (warning.find("bogus-flag") != std::string::npos
                && warning.find("not a stable-diffusion-cpp parameter") != std::string::npos) {
                sawUnknown = true;
            }
        }
        XX_TEST_EXPECT_TRUE(sawUnknown);
    }
    // audio-cpp: 字符串、整数与选项合并，未知键告警
    {
        const TavConfigParse parsed = parseTavConfig(R"({
            "models": [
                {"name": "voice", "engine": "audio-cpp", "path": "voice-dir",
                 "args": {"family": "cosyvoice3", "voice-id": "v1", "device": 1,
                          "session-option": {"a": 1}, "bad-key": true}}
            ]
        })");
        XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{1});
        if (!parsed.config.models.empty()) {
            const ModelSpec& m = parsed.config.models[0];
            XX_TEST_EXPECT_EQ(m.family, std::string{"cosyvoice3"});
            XX_TEST_EXPECT_EQ(m.voiceId, std::string{"v1"});
            XX_TEST_EXPECT_EQ(m.device, 1);
            XX_TEST_EXPECT_EQ(m.options.value("a", 0), 1);
        }
        bool sawUnknown = false;
        for (const auto& warning : parsed.errors) {
            if (warning.find("bad-key") != std::string::npos
                && warning.find("not an audio.cpp parameter") != std::string::npos) {
                sawUnknown = true;
            }
        }
        XX_TEST_EXPECT_TRUE(sawUnknown);
    }
}

void testEstimateModelBytes() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "agentxx-ggml-runtime-test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path    weightPath = dir / "weights.gguf";
    const std::string payload(2048, 'x');
    {
        std::ofstream out(weightPath, std::ios::binary);
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }

    ModelSpec spec = makeLlmSpec("relative");
    spec.path      = "weights.gguf";
    // 相对路径按 baseDir 补全后才量得到大小
    XX_TEST_EXPECT_EQ(estimateModelBytes(spec, dir.string()), int64_t{2048});

    // estimated_mb 优先于文件大小
    spec.estimatedBytes = 5LL * 1024 * 1024;
    XX_TEST_EXPECT_EQ(estimateModelBytes(spec, dir.string()), int64_t{5 * 1024 * 1024});

    // OCR 模型: 各阶段的模型文件大小相加, 缺文件的阶段不计
    {
        const fs::path ocrDir = dir / "ocr";
        fs::create_directories(ocrDir, ec);
        auto write = [&](const char* name, size_t size) {
            std::ofstream out(ocrDir / name, std::ios::binary);
            out.write(std::string(size, 'x').data(), static_cast<std::streamsize>(size));
        };
        write("det.gguf", 1024);
        write("rec.gguf", 2048);
        ModelSpec ocr;
        ocr.name             = "ocr";
        ocr.engine           = EngineKind::PaddleOcr;
        ocr.kind             = ModelKind::Ocr;
        ocr.ocr.det.model    = "det.gguf";
        ocr.ocr.rec.model    = "rec.gguf";
        ocr.ocr.layout.model = "missing.gguf";
        XX_TEST_EXPECT_EQ(estimateModelBytes(ocr, ocrDir.string()), int64_t{3072});
    }

    fs::remove_all(dir, ec);
}

void testOcrConfig() {
    const TavConfigParse parsed = parseTavConfig(R"({
        "models": [
            {"name": "ocr", "engine": "paddle-ocr", "kind": "ocr", "keep_resident": true,
             "det": {"model": "det.gguf", "limit_side_len": 736, "thresh": 0.3,
                     "box_thresh": 0.5, "unclip_ratio": 1.6},
             "rec": {"model": "rec.gguf", "max_width": 1600, "batch_size": 4},
             "layout": {"model": "layout.gguf", "threshold": 0.42},
             "cls": {"model": "cls.gguf", "threshold": 0.8},
             "doc_ori": {"model": "doc_ori.gguf", "threshold": 0.3},
             "unwarp": {"model": "unwarp.gguf", "max_side": 1200},
             "table": {"model": "table.gguf"}},
            {"name": "ocr-plain", "engine": "paddle-ocr", "path": "ignored-dir",
             "args": {"threads": 6, "bogus": 1},
             "det": {"model": "d.gguf"}, "rec": {"model": "r.gguf"}, "mystery": 1},
            {"name": "ocr-incomplete", "engine": "paddle-ocr", "det": {"model": "d.gguf"}}
        ],
        "queue": {"workers": 3, "max_parallel": 2}
    })");
    XX_TEST_EXPECT_EQ(parsed.config.models.size(), size_t{2});
    if (parsed.config.models.size() >= 2) {
        const ModelSpec& ocr = parsed.config.models[0];
        XX_TEST_EXPECT_TRUE(ocr.engine == EngineKind::PaddleOcr);
        XX_TEST_EXPECT_TRUE(ocr.kind == ModelKind::Ocr);
        XX_TEST_EXPECT_TRUE(ocr.keepResident);
        XX_TEST_EXPECT_EQ(ocr.ocr.det.model, std::string{"det.gguf"});
        XX_TEST_EXPECT_EQ(ocr.ocr.detLimitSideLen, 736);
        XX_TEST_EXPECT_TRUE(ocr.ocr.detThresh > 0.29f && ocr.ocr.detThresh < 0.31f);
        XX_TEST_EXPECT_TRUE(ocr.ocr.detBoxThresh > 0.49f && ocr.ocr.detBoxThresh < 0.51f);
        XX_TEST_EXPECT_TRUE(ocr.ocr.detUnclipRatio > 1.59f && ocr.ocr.detUnclipRatio < 1.61f);
        XX_TEST_EXPECT_EQ(ocr.ocr.rec.model, std::string{"rec.gguf"});
        XX_TEST_EXPECT_EQ(ocr.ocr.recMaxWidth, 1600);
        XX_TEST_EXPECT_EQ(ocr.ocr.recBatchSize, 4);
        XX_TEST_EXPECT_EQ(ocr.ocr.layout.model, std::string{"layout.gguf"});
        XX_TEST_EXPECT_TRUE(ocr.ocr.layoutThreshold > 0.41f && ocr.ocr.layoutThreshold < 0.43f);
        XX_TEST_EXPECT_EQ(ocr.ocr.cls.model, std::string{"cls.gguf"});
        XX_TEST_EXPECT_TRUE(ocr.ocr.clsThreshold > 0.79f && ocr.ocr.clsThreshold < 0.81f);
        XX_TEST_EXPECT_EQ(ocr.ocr.docOri.model, std::string{"doc_ori.gguf"});
        XX_TEST_EXPECT_TRUE(ocr.ocr.docOriThreshold > 0.29f && ocr.ocr.docOriThreshold < 0.31f);
        XX_TEST_EXPECT_EQ(ocr.ocr.unwarp.model, std::string{"unwarp.gguf"});
        XX_TEST_EXPECT_EQ(ocr.ocr.unwarpMaxSide, 1200);
        XX_TEST_EXPECT_EQ(ocr.ocr.table.model, std::string{"table.gguf"});

        // 只写 det / rec: 其余阶段关闭, 选项用默认值, 顶层 path 被忽略
        const ModelSpec& plain = parsed.config.models[1];
        XX_TEST_EXPECT_TRUE(plain.path.empty());
        XX_TEST_EXPECT_TRUE(plain.kind == ModelKind::Ocr);
        XX_TEST_EXPECT_EQ(plain.ocr.det.model, std::string{"d.gguf"});
        XX_TEST_EXPECT_TRUE(plain.ocr.layout.model.empty());
        XX_TEST_EXPECT_EQ(plain.threads, 6);
        XX_TEST_EXPECT_EQ(plain.ocr.detLimitSideLen, 960);
        XX_TEST_EXPECT_EQ(plain.ocr.recMaxWidth, 3200);
        XX_TEST_EXPECT_EQ(plain.ocr.recBatchSize, 1);
        XX_TEST_EXPECT_TRUE(plain.ocr.layoutThreshold > 0.49f && plain.ocr.layoutThreshold < 0.51f);
        XX_TEST_EXPECT_EQ(plain.ocr.unwarpMaxSide, 1600);
    }
    bool sawPath = false;
    bool sawUnknown = false;
    bool sawBogusArg = false;
    bool sawMissing = false;
    bool sawOldWorkers = false;
    for (const auto& warning : parsed.errors) {
        if (warning.find("ignores the top-level path") != std::string::npos) {
            sawPath = true;
        }
        if (warning.find("mystery") != std::string::npos) {
            sawUnknown = true;
        }
        if (warning.find("args.bogus") != std::string::npos) {
            sawBogusArg = true;
        }
        if (warning.find("needs det.model and rec.model") != std::string::npos) {
            sawMissing = true;
        }
        if (warning.find("max_parallel") != std::string::npos) {
            sawOldWorkers = true;
        }
    }
    XX_TEST_EXPECT_TRUE(sawPath);
    XX_TEST_EXPECT_TRUE(sawUnknown);
    XX_TEST_EXPECT_TRUE(sawBogusArg);
    XX_TEST_EXPECT_TRUE(sawMissing);
    XX_TEST_EXPECT_TRUE(sawOldWorkers);
    XX_TEST_EXPECT_EQ(parsed.config.queue.workers, 3);

    // 阶段表固定顺序; 相对路径按 baseDir 补全, 绝对路径不动, 空阶段保持空
    namespace fs = std::filesystem;
    PaddleOcrSpec spec;
    spec.det.model    = "det.gguf";
    spec.rec.model    = "sub/rec.gguf";
    spec.table.model  = (fs::temp_directory_path() / "table.gguf").string();
    const auto stages = ocrStages(spec);
    XX_TEST_EXPECT_EQ(stages.size(), size_t{7});
    if (!stages.empty()) {
        XX_TEST_EXPECT_EQ(std::string{stages.front().first}, std::string{"det"});
        XX_TEST_EXPECT_EQ(std::string{stages.back().first}, std::string{"table"});
    }
    const std::string absoluteTable = spec.table.model;
    resolveOcrStagePaths(spec, "base/dir");
    XX_TEST_EXPECT_TRUE(
        fs::path(spec.det.model) == (fs::path("base/dir") / "det.gguf").lexically_normal()
    );
    XX_TEST_EXPECT_TRUE(
        fs::path(spec.rec.model) == (fs::path("base/dir") / "sub/rec.gguf").lexically_normal()
    );
    XX_TEST_EXPECT_EQ(spec.table.model, absoluteTable);
    XX_TEST_EXPECT_TRUE(spec.layout.model.empty());
}

void testModelPoolAcquireAndReplace() {
    FakeEngines fake;
    TavConfig   config;
    config.memory.ramBudgetBytes = 4LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    config.models.push_back(makeLlmSpec("m", 111));
    ModelPool  pool(config, fake.make(), "");
    std::string error;

    auto* first = pool.acquire("m", error);
    XX_TEST_EXPECT_TRUE(first != nullptr);
    if (first == nullptr) {
        return;
    }
    pool.release(first);
    XX_TEST_EXPECT_EQ(fake.llmContexts.size(), size_t{1});

    // 空闲时换声明：立即卸载，下次加载用新声明
    const bool unloaded = pool.replaceModelSpec(makeLlmSpec("m", 222));
    XX_TEST_EXPECT_TRUE(unloaded);
    auto* second = pool.acquire("m", error);
    XX_TEST_EXPECT_TRUE(second != nullptr);
    if (second != nullptr) {
        pool.release(second);
    }
    XX_TEST_EXPECT_EQ(fake.llmContexts.size(), size_t{2});
    if (fake.llmContexts.size() >= 2) {
        XX_TEST_EXPECT_EQ(fake.llmContexts[1], 222);
    }

    // 正在被任务使用时：保留旧实例，新声明等释放后生效
    auto* busy = pool.acquire("m", error);
    XX_TEST_EXPECT_TRUE(busy != nullptr);
    const bool unloadedBusy = pool.replaceModelSpec(makeLlmSpec("m", 333));
    XX_TEST_EXPECT_FALSE(unloadedBusy);
    const std::vector<ModelState> states = pool.states();
    XX_TEST_EXPECT_EQ(states.size(), size_t{1});
    if (!states.empty()) {
        XX_TEST_EXPECT_TRUE(states[0].resident);
        XX_TEST_EXPECT_EQ(states[0].refs, 1);
    }
    pool.release(busy);
    XX_TEST_EXPECT_TRUE(pool.unloadIfIdle("m"));
    auto* third = pool.acquire("m", error);
    XX_TEST_EXPECT_TRUE(third != nullptr);
    if (third != nullptr) {
        pool.release(third);
    }
    XX_TEST_EXPECT_EQ(fake.llmContexts.size(), size_t{3});
    if (fake.llmContexts.size() >= 3) {
        XX_TEST_EXPECT_EQ(fake.llmContexts[2], 333);
    }
    pool.unloadAll();
}

void testModelPoolConcurrentAcquire() {
    FakeEngines fake;
    fake.gateEnabled = true;
    TavConfig config;
    config.memory.ramBudgetBytes = 4LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    config.models.push_back(makeLlmSpec("shared", 100));
    ModelPool  pool(config, fake.make(), "");
    std::string error1;
    std::string error2;
    agentxx_ggml::ResidentModel* first  = nullptr;
    agentxx_ggml::ResidentModel* second = nullptr;

    std::thread t1([&] { first = pool.acquire("shared", error1); });
    {
        std::unique_lock<std::mutex> lock(fake.mutex);
        fake.cv.wait(lock, [&] { return fake.gateEntered; });
    }
    std::thread t2([&] { second = pool.acquire("shared", error2); });
    // 第二个 acquire 应当等第一次加载完成，而不是自己再加载一份
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    XX_TEST_EXPECT_EQ(fake.llmContexts.size(), size_t{1});
    {
        std::lock_guard<std::mutex> lock(fake.mutex);
        fake.gateRelease = true;
    }
    fake.cv.notify_all();
    t1.join();
    t2.join();
    XX_TEST_EXPECT_TRUE(first != nullptr);
    XX_TEST_EXPECT_TRUE(second != nullptr);
    if (first != nullptr && second != nullptr) {
        XX_TEST_EXPECT_TRUE(first == second);
    }
    XX_TEST_EXPECT_EQ(fake.llmContexts.size(), size_t{1});
    XX_TEST_EXPECT_EQ(fake.maxActiveLoads.load(), 1);
    const std::vector<ModelState> states = pool.states();
    if (!states.empty()) {
        XX_TEST_EXPECT_EQ(states[0].refs, 2);
    }
    if (first != nullptr) {
        pool.release(first);
    }
    if (second != nullptr) {
        pool.release(second);
    }
    pool.unloadAll();
}

void testTaskQueueWaitRemovesPending() {
    FakeEngines fake;
    TavConfig   config;
    config.memory.ramBudgetBytes = 4LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    config.models.push_back(makeLlmSpec("m"));
    ModelPool pool(config, fake.make(), "");
    QueuePolicy policy;
    policy.maxPending       = 4;
    policy.defaultTimeoutMs = 600000;
    TaskQueue queue(pool, policy, agentxx_ggml::LogFn{});
    queue.start();

    std::string error;
    std::atomic<bool> firstStarted{false};
    std::atomic<bool> firstRelease{false};
    auto firstFn = [&](agentxx_ggml::ResidentModel&, const agentxx_ggml::CancelCheck&, JobOutcome& out) {
        firstStarted.store(true);
        while (!firstRelease.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        out.ok     = true;
        out.output = "first";
    };
    const JobTicket firstTicket = queue.submit("first", "m", firstFn, error);
    XX_TEST_EXPECT_TRUE(firstTicket.future.valid());
    XX_TEST_EXPECT_TRUE(waitUntil([&] { return firstStarted.load(); }));

    // 等超时的排队任务：超时后立即从队列摘掉，不再占位置也不执行任务体
    std::atomic<bool> pendingRan{false};
    auto pendingFn = [&](agentxx_ggml::ResidentModel&, const agentxx_ggml::CancelCheck&, JobOutcome& out) {
        pendingRan.store(true);
        out.ok = true;
    };
    const JobTicket pendingTicket = queue.submit("pending", "m", pendingFn, error);
    XX_TEST_EXPECT_TRUE(pendingTicket.future.valid());
    XX_TEST_EXPECT_TRUE(waitUntil([&] { return queue.state().pending == 1; }));

    const JobOutcome timedOut = queue.wait(pendingTicket, 30);
    XX_TEST_EXPECT_TRUE(timedOut.canceled);
    XX_TEST_EXPECT_TRUE(timedOut.error.find("timed out") != std::string::npos);
    XX_TEST_EXPECT_EQ(queue.state().pending, 0);
    XX_TEST_EXPECT_FALSE(pendingRan.load());
    const JobOutcome promised = pendingTicket.future.get();
    XX_TEST_EXPECT_TRUE(promised.canceled);

    firstRelease.store(true, std::memory_order_release);
    const JobOutcome firstDone = firstTicket.future.get();
    XX_TEST_EXPECT_TRUE(firstDone.ok);

    // 已置位取消的排队任务：轮到它时直接按取消结束，不执行任务体
    std::atomic<bool> secondStarted{false};
    std::atomic<bool> secondRelease{false};
    auto secondFn = [&](agentxx_ggml::ResidentModel&, const agentxx_ggml::CancelCheck&, JobOutcome& out) {
        secondStarted.store(true);
        while (!secondRelease.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        out.ok = true;
    };
    const JobTicket secondTicket = queue.submit("second", "m", secondFn, error);
    XX_TEST_EXPECT_TRUE(waitUntil([&] { return secondStarted.load(); }));
    std::atomic<bool> droppedRan{false};
    auto droppedFn = [&](agentxx_ggml::ResidentModel&, const agentxx_ggml::CancelCheck&, JobOutcome& out) {
        droppedRan.store(true);
        out.ok = true;
    };
    const JobTicket droppedTicket = queue.submit("dropped", "m", droppedFn, error);
    XX_TEST_EXPECT_TRUE(waitUntil([&] { return queue.state().pending == 1; }));
    droppedTicket.cancel->store(true);
    secondRelease.store(true, std::memory_order_release);
    const JobOutcome droppedOutcome = droppedTicket.future.get();
    XX_TEST_EXPECT_TRUE(droppedOutcome.canceled);
    XX_TEST_EXPECT_FALSE(droppedRan.load());
    const JobOutcome secondDone = secondTicket.future.get();
    XX_TEST_EXPECT_TRUE(secondDone.ok);
    queue.stop();
}

void testPanelSnapshotRoundTrip() {
    FakeEngines fake;
    TavConfig   config;
    config.memory.ramBudgetBytes = 2LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    ModelSpec spec               = makeLlmSpec("panel-model", 2048);
    spec.estimatedBytes          = 12LL * 1024 * 1024;
    spec.path                    = "panel.gguf";
    config.models.push_back(spec);
    ModelPool pool(config, fake.make(), "");
    QueuePolicy policy;
    TaskQueue queue(pool, policy, agentxx_ggml::LogFn{});
    PanelHardware hardware;
    hardware.backend = "cpu";
    hardware.device  = 0;
    hardware.options.push_back(agentxx_ggml::PanelDeviceOption{"cpu", 0, "CPU"});
    const std::vector<std::string> errors = {"model 'x': ignored"};
    const PanelSnapshot snapshot = buildPanelSnapshot(
        config.models,
        config.memory,
        config.devices,
        hardware,
        pool,
        queue,
        errors
    );
    XX_TEST_EXPECT_EQ(snapshot.models.size(), size_t{1});
    if (!snapshot.models.empty()) {
        XX_TEST_EXPECT_EQ(snapshot.models[0].name, std::string{"panel-model"});
        XX_TEST_EXPECT_TRUE(snapshot.models[0].estimatedMb > 11.9);
        XX_TEST_EXPECT_EQ(snapshot.models[0].state, std::string{"unloaded"});
    }
    XX_TEST_EXPECT_EQ(snapshot.configErrors.size(), size_t{1});

    const std::string json = panelSnapshotJson(snapshot);
    PanelSnapshot     parsed;
    XX_TEST_EXPECT_TRUE(parsePanelSnapshot(json, parsed));
    XX_TEST_EXPECT_EQ(parsed.models.size(), size_t{1});
    if (!parsed.models.empty()) {
        XX_TEST_EXPECT_EQ(parsed.models[0].name, std::string{"panel-model"});
        XX_TEST_EXPECT_EQ(parsed.models[0].engine, std::string{"llama-cpp"});
        XX_TEST_EXPECT_TRUE(parsed.models[0].estimatedMb > 11.9);
    }
    XX_TEST_EXPECT_EQ(parsed.configErrors.size(), size_t{1});
    const auto items = panelItemsOf(parsed, true);
    XX_TEST_EXPECT_TRUE(!items.empty());
    XX_TEST_EXPECT_TRUE(!panelItemsOf(parsed, false).empty());
}

void testOcrModelPool() {
    FakeEngines fake;
    TavConfig   config;
    config.memory.ramBudgetBytes = 4LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    ModelSpec spec;
    spec.name          = "ocr";
    spec.engine        = EngineKind::PaddleOcr;
    spec.kind          = ModelKind::Ocr;
    spec.ocr.det.model = "det.gguf";
    spec.ocr.rec.model = "rec.gguf";
    config.models.push_back(spec);
    ModelPool   pool(config, fake.make(), "base/dir");
    std::string error;

    // 加载时各阶段路径已按 baseDir 补全, 任务拿到的模型能直接调
    auto* model = pool.acquire("ocr", error);
    XX_TEST_EXPECT_TRUE(model != nullptr);
    if (model == nullptr) {
        return;
    }
    XX_TEST_EXPECT_TRUE(model->ocr != nullptr);
    if (model->ocr != nullptr) {
        OcrRequest  request;
        OcrResult   result;
        std::string recognizeError;
        request.imagePath = "sample.png";
        XX_TEST_EXPECT_TRUE(
            model->ocr->recognize(request, result, [] { return false; }, recognizeError)
        );
        XX_TEST_EXPECT_TRUE(result.ok);
    }
    pool.release(model);
    pool.unloadAll();

    namespace fs = std::filesystem;
    XX_TEST_EXPECT_EQ(fake.ocrDetModels.size(), size_t{1});
    if (!fake.ocrDetModels.empty()) {
        XX_TEST_EXPECT_TRUE(
            fs::path(fake.ocrDetModels[0]) == (fs::path("base/dir") / "det.gguf").lexically_normal()
        );
    }
}

void testTaskQueueWorkers() {
    FakeEngines fake;
    TavConfig   config;
    config.memory.ramBudgetBytes = 4LL * 1024 * 1024 * 1024;
    config.memory.reserveBytes   = 1;
    config.models.push_back(makeLlmSpec("m1"));
    config.models.push_back(makeLlmSpec("m2"));
    ModelPool pool(config, fake.make(), "");
    QueuePolicy policy;
    policy.workers = 1;
    TaskQueue queue(pool, policy, agentxx_ggml::LogFn{});

    // 没启动时改线程数只记下数字, start 时按它建线程
    queue.setWorkers(2);
    XX_TEST_EXPECT_EQ(queue.workers(), 0);
    queue.start();
    XX_TEST_EXPECT_EQ(queue.workers(), 2);
    XX_TEST_EXPECT_EQ(queue.state().workers, 2);

    // 两个不同模型的任务同时跑起来 (同一模型的任务会排队)
    std::mutex              mutex;
    std::condition_variable cv;
    int                     active    = 0;
    int                     maxActive = 0;
    std::atomic<bool>       release{false};
    auto fn = [&](agentxx_ggml::ResidentModel&, const agentxx_ggml::CancelCheck&, JobOutcome& out) {
        std::unique_lock<std::mutex> lock(mutex);
        ++active;
        maxActive = std::max(maxActive, active);
        cv.notify_all();
        cv.wait(lock, [&] { return release.load(std::memory_order_acquire); });
        --active;
        out.ok = true;
    };
    std::string     error;
    const JobTicket first  = queue.submit("first", "m1", fn, error);
    const JobTicket second = queue.submit("second", "m2", fn, error);
    XX_TEST_EXPECT_TRUE(first.future.valid());
    XX_TEST_EXPECT_TRUE(second.future.valid());
    {
        std::unique_lock<std::mutex> lock(mutex);
        XX_TEST_EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return active == 2; }));
    }
    const QueueState runningState = queue.state();
    XX_TEST_EXPECT_EQ(runningState.busy, 2);
    XX_TEST_EXPECT_TRUE(runningState.current.find("first") != std::string::npos);
    XX_TEST_EXPECT_TRUE(runningState.current.find("second") != std::string::npos);
    {
        std::lock_guard<std::mutex> lock(mutex);
        release.store(true, std::memory_order_release);
    }
    cv.notify_all();
    XX_TEST_EXPECT_TRUE(first.future.get().ok);
    XX_TEST_EXPECT_TRUE(second.future.get().ok);
    XX_TEST_EXPECT_EQ(maxActive, 2);

    // 运行中增减线程; 状态 JSON 带线程数与正在执行的任务数
    queue.setWorkers(4);
    XX_TEST_EXPECT_EQ(queue.workers(), 4);
    XX_TEST_EXPECT_EQ(queue.state().workers, 4);
    queue.setWorkers(1);
    XX_TEST_EXPECT_EQ(queue.workers(), 1);
    XX_TEST_EXPECT_EQ(queue.state().workers, 1);
    const std::string json = queue.statusJson();
    XX_TEST_EXPECT_TRUE(json.find("\"workers\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(json.find("\"busy\"") != std::string::npos);

    queue.stop();
    XX_TEST_EXPECT_EQ(queue.workers(), 0);
}

} // namespace

asio::awaitable<TestResult> run_ggml_runtime_tests() {
    g_ggml_passed = 0;
    g_ggml_failed = 0;

    testConfigParse();
    testArgTables();
    testEstimateModelBytes();
    testOcrConfig();
    testModelPoolAcquireAndReplace();
    testModelPoolConcurrentAcquire();
    testOcrModelPool();
    testTaskQueueWaitRemovesPending();
    testTaskQueueWorkers();
    testPanelSnapshotRoundTrip();

    co_return TestResult{g_ggml_passed, g_ggml_failed};
}

} // namespace test
} // namespace agentxx
