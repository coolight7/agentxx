/// agentxx_paddle_ocr 自检程序 (开发用)
///
/// 不依赖插件加载器: 直接编译插件的核心源码, 检查文本整理、配置解析、base64、
/// 工作线程与空闲释放, 并在模型存在时按 tiny / small / medium 三档各跑一次识别。
///
/// 用法:
///   agentxx_paddle_ocr_selftest [图片路径] [模型目录]
/// 模型目录默认取 AGENTXX_PADDLE_OCR_MODEL_DIR, 否则 resource/models/paddleocr。
#include "image_io.h"
#include "model_yaml.h"
#include "ocr_config.h"
#include "ocr_layout.h"
#include "ocr_service.h"
#include "ocr_worker.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace agentxx_paddle_ocr;

namespace {

int g_failed = 0;

void check(bool condition, std::string_view what) {
    if (condition) {
        std::cout << "[PASS] " << what << "\n";
    } else {
        std::cout << "[FAIL] " << what << "\n";
        ++g_failed;
    }
}

std::string findModelDir(std::string_view given) {
    if (!given.empty()) {
        return std::string{given};
    }
    if (std::string env = readEnvVar("AGENTXX_PADDLE_OCR_MODEL_DIR"); !env.empty()) {
        return env;
    }
    return "resource/models/paddleocr";
}

void testLayout() {
    std::vector<TextLine> lines;
    lines.push_back(TextLine{"First line", 0.9f, TextBox{50, 50, 400, 90}});
    lines.push_back(TextLine{"continues here", 0.9f, TextBox{50, 92, 300, 130}});
    lines.push_back(TextLine{"Second paragraph", 0.9f, TextBox{50, 220, 420, 260}});
    TextBuildOptions options;
    options.keepStructure = true;
    options.markdown      = true;
    const std::string markdown = renderText(lines, options);
    check(markdown.find("First line continues here") != std::string::npos, "同段落行合并");
    check(markdown.find("\n\nSecond paragraph") != std::string::npos, "段落之间空一行");

    options.keepStructure = false;
    const std::string flat = renderText(lines, options);
    check(flat.find('\n') == std::string::npos, "keep_structure=false 时没有换行");
    check(flat == "First line continues here Second paragraph", "keep_structure=false 拼接");

    std::vector<TextLine> listLines;
    listLines.push_back(TextLine{"\xE2\x80\xA2 item one", 0.9f, TextBox{60, 50, 300, 90}});
    options.keepStructure = true;
    const std::string listText = renderText(listLines, options);
    check(listText == "- item one", "项目符号转成 markdown 列表");

    check(joinLineText("hello", "world") == "hello world", "英文单词之间补空格");
    check(joinLineText("本地", "OCR") == "本地OCR", "中文与英文之间不补空格");
}

void testConfig() {
    std::string error;
    const std::string json
        = R"({"model_dir":"/tmp/models","det_limit_side_len":736,"det_thresh":0.3,
              "model_size":"small","idle_release_ms":0,
              "layout_model":"layout/inference.onnx"})";
    const OcrConfig config = parseConfig(json, error);
    check(error.empty(), "配置 JSON 解析成功");
    check(config.modelDir == "/tmp/models", "model_dir 生效");
    check(config.detLimitSideLen == 736, "检测边长生效");
    check(config.detThresh > 0.29f && config.detThresh < 0.31f, "检测阈值生效");
    check(config.recBatchSize == 1, "识别批量默认为 1");
    check(config.modelSize == "small", "模型档位生效");
    check(config.detModel == "ppocr_v6/small/det/inference.onnx", "档位补全检测模型路径");
    check(config.recKeys == "ppocr_v6/small/rec/keys.txt", "档位补全字典路径");
    check(config.idleReleaseMs == 0, "空闲释放配置生效");
    check(config.layoutModel == "layout/inference.onnx", "版面模型路径生效");

    OcrConfig defaults;
    fillDefaultModelPaths(defaults);
    check(defaults.modelSize == "medium", "默认档位为 medium");
    check(defaults.detModel == "ppocr_v6/medium/det/inference.onnx", "默认检测模型路径");

    OcrConfig bad = parseConfig(R"({"model_size":"huge"})", error);
    check(bad.modelSize == "medium", "未知档位回落到 medium");

    check(resolvePath("/data", "a/b") == "/data/a/b", "相对路径拼接");
    check(resolvePath("/data", "/abs") == "/abs", "绝对路径不变");
    check(isAbsolutePath("D:/models"), "识别 Windows 盘符路径");

    // 没配置 model_dir 时不应当静默失败, 要给出可读的错误
    OcrConfig   noDir;
    std::string prepareError;
    OcrPipeline pipeline;
    check(
        !pipeline.prepare(noDir, "", prepareError) && !prepareError.empty(),
        "model_dir 未配置时报错"
    );
}

void testBase64() {
    const std::string source  = "PaddleOCR";
    const std::string encoded = base64Encode(
        reinterpret_cast<const uint8_t*>(source.data()),
        source.size()
    );
    std::vector<uint8_t> decoded;
    check(base64Decode(encoded, decoded), "base64 解码成功");
    check(std::string(decoded.begin(), decoded.end()) == source, "base64 往返一致");
}

bool modelsReady(const std::string& modelDir, const std::string& size) {
    const std::string base = modelDir + "/ppocr_v6/" + size;
    return std::filesystem::exists(base + "/det/inference.onnx")
           && std::filesystem::exists(base + "/rec/inference.onnx");
}

/// 模型目录里的 inference.yml 能直接读出字符表, 不必先生成 keys.txt
void testModelYaml(const std::string& modelDir) {
    for (const char* size : {"tiny", "small", "medium"}) {
        const std::string yml = modelDir + "/ppocr_v6/" + size + "/rec/inference.yml";
        if (!std::filesystem::exists(yml)) {
            continue;
        }
        std::vector<std::string> chars;
        std::string              error;
        check(
            loadCharacterDictFromYamlFile(yml, chars, error),
            std::string{size} + ": 从 inference.yml 读出字典"
        );
        check(
            !chars.empty() && chars.front() == "!",
            std::string{size} + ": 字典首项正确"
        );
        std::cout << "  " << size << " dict=" << chars.size() << "\n";

        // 有 keys.txt 时两边条目数应当一致 (同一个字典的两种写法)
        const std::string keys = modelDir + "/ppocr_v6/" + size + "/rec/keys.txt";
        if (std::filesystem::exists(keys)) {
            std::ifstream file(keys, std::ios::binary);
            size_t        lines = 0;
            std::string   line;
            while (std::getline(file, line)) {
                ++lines;
            }
            check(
                lines == chars.size(),
                std::string{size} + ": keys.txt 与 inference.yml 条目数一致"
            );
        }
    }
}

/// 没有 keys.txt 时靠 inference.yml 也能完成一次识别
void testDictionaryFallback(const std::string& imagePath, const std::string& modelDir) {
    if (!modelsReady(modelDir, "small")) {
        std::cout << "[SKIP] small 档模型不在 " << modelDir << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 字典回落测试: " << error << "\n";
        return;
    }
    OcrConfig config;
    config.modelDir      = modelDir;
    config.modelSize     = "small";
    config.idleReleaseMs = -1;
    fillDefaultModelPaths(config);
    // 故意指向不存在的 keys.txt, 让引擎改用 inference.yml
    config.recKeys = "ppocr_v6/small/rec/keys.absent.txt";

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 没有 keys.txt 时加载失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(image, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 没有 keys.txt 时识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    check(outcome.text.find("PaddleOCR") != std::string::npos, "没有 keys.txt 时用 inference.yml 识别");
}

/// 版面阶段: 有模型时跑一次, 看区域分类与按区域拼出的文本
void testLayoutStage(const std::string& imagePath, const std::string& modelDir) {
    if (!std::filesystem::exists(modelDir + "/layout/inference.onnx")) {
        std::cout << "[SKIP] 版面模型不在 " << modelDir << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 版面测试: " << error << "\n";
        return;
    }
    OcrConfig config;
    config.modelDir      = modelDir;
    config.modelSize     = "medium";
    config.idleReleaseMs = -1;
    config.layoutModel   = "layout/inference.onnx";
    fillDefaultModelPaths(config);

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 版面模型加载失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(image, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 版面识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    std::cout << "---- layout (" << outcome.regions.size() << " regions) ----\n";
    for (const auto& region : outcome.regions) {
        int kind = static_cast<int>(region.kind);
        std::cout << "  kind=" << kind << " box=(" << region.box.x1 << "," << region.box.y1
                  << ")-(" << region.box.x2 << "," << region.box.y2 << ") score=" << region.score
                  << " lines=" << region.lines.size() << "\n";
    }
    std::cout << outcome.text << "\n---- end ----\n";
    check(!outcome.regions.empty(), "版面检出区域");
    check(outcome.text.find("PaddleOCR") != std::string::npos, "版面识别出标题文字");
}

void testOcrWithSize(
    const std::string& imagePath,
    const std::string& modelDir,
    const std::string& size,
    int                idleReleaseMs,
    bool               expectRelease
) {
    if (!modelsReady(modelDir, size)) {
        std::cout << "[SKIP] " << size << " 档模型不在 " << modelDir << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 模型测试: " << error << "\n";
        return;
    }

    OcrConfig config;
    config.modelDir      = modelDir;
    config.modelSize     = size;
    config.idleReleaseMs = idleReleaseMs;
    fillDefaultModelPaths(config);

    std::mutex            logMutex;
    std::string           released;
    OcrWorker             worker;
    check(worker.start(error), std::string{size} + ": 工作线程启动");
    worker.setLog([&logMutex, &released](std::string_view message) {
        std::lock_guard<std::mutex> lock(logMutex);
        released.assign(message);
    });

    OcrRequest request;
    OcrTask    task;
    task.config   = config;
    task.modelDir = modelDir;
    task.run      = [image, request, config, modelDir](OcrPipeline& pipeline) {
        return pipeline.run(image, request, config, modelDir, CancelCheck{});
    };

    auto promise = std::make_shared<std::promise<OcrOutcome>>();
    auto future  = promise->get_future();
    const auto begin = std::chrono::steady_clock::now();
    check(
        worker.submit(std::move(task), [promise](OcrOutcome outcome) {
            promise->set_value(std::move(outcome));
        }),
        std::string{size} + ": 任务入队"
    );
    OcrOutcome outcome = future.get();
    const auto ms      = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - begin
    )
                             .count();
    if (!outcome.ok) {
        std::cout << "[FAIL] " << size << " OCR 失败: " << outcome.error << "\n";
        ++g_failed;
        worker.stop();
        return;
    }
    std::cout << "---- " << size << " (" << ms << " ms, " << outcome.lines.size()
              << " lines) ----\n"
              << outcome.text << "\n---- end ----\n";
    check(outcome.text.find("PaddleOCR") != std::string::npos, size + ": 识别出英文标题");
    check(outcome.text.find("本地") != std::string::npos, size + ": 识别出中文");
    check(outcome.text.find("12345") != std::string::npos, size + ": 识别出数字");

    if (expectRelease) {
        // 空闲释放设为 0: 队列空后应当马上释放, 等一小会再看日志
        for (int i = 0; i < 40; ++i) {
            {
                std::lock_guard<std::mutex> lock(logMutex);
                if (!released.empty()) {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::lock_guard<std::mutex> lock(logMutex);
        check(!released.empty(), size + ": 空闲后释放模型");
    }
    worker.stop();
}

} // namespace

int main(int argc, char** argv) {
    const std::string imagePath
        = argc > 1 ? argv[1] : "resource/testdata/paddle_ocr_sample.png";
    const std::string modelDir = findModelDir(argc > 2 ? argv[2] : "");

    testLayout();
    testConfig();
    testBase64();
    testModelYaml(modelDir);

    // 三档各跑一次: tiny / small 用空闲释放 0 验证释放, medium 常驻
    testOcrWithSize(imagePath, modelDir, "tiny", 0, true);
    testOcrWithSize(imagePath, modelDir, "small", 0, true);
    testOcrWithSize(imagePath, modelDir, "medium", -1, false);
    testLayoutStage(imagePath, modelDir);
    testDictionaryFallback(imagePath, modelDir);

    std::cout << (g_failed == 0 ? "ALL PASSED" : "FAILED") << "\n";
    return g_failed == 0 ? 0 : 1;
}
