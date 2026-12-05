/// agentxx_paddle_ocr 自检程序 (开发用)
///
/// 不依赖插件加载器: 直接编译插件的核心源码, 检查文本整理、配置解析、base64、
/// 工作线程与空闲释放, 并在模型存在时按 tiny / small / medium 三档各跑一次识别。
///
/// 用法:
///   agentxx_paddle_ocr_selftest [图片路径] [模型目录]
/// 模型目录默认取 AGENTXX_PADDLE_OCR_MODEL_DIR, 否则 resource/models/paddleocr。
#include "image_io.h"
#include "image_ops.h"
#include "model_yaml.h"
#include "ocr_config.h"
#include "ocr_layout.h"
#include "ocr_service.h"
#include "ocr_worker.h"
#include "table_engine.h"
#include "unwarp_engine.h"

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
        = R"({"ppocr":{"dir":"/tmp/models","size":"small"},
              "det":{"limit_side_len":736,"thresh":0.3},
              "rec":{"batch_size":1},
              "layout":{"model":"layout/inference.onnx"},
              "idle_release_ms":0})";
    const OcrConfig config = parseConfig(json, error);
    check(error.empty(), "配置 JSON 解析成功");
    check(config.ppocr.dir == "/tmp/models", "ppocr.dir 生效");
    check(config.det.limitSideLen == 736, "检测边长生效");
    check(config.det.thresh > 0.29f && config.det.thresh < 0.31f, "检测阈值生效");
    check(config.rec.batchSize == 1, "识别批量默认为 1");
    check(config.ppocr.size == "small", "模型档位生效");
    check(config.det.model == "ppocr_v6/small/det/inference.onnx", "档位补全检测模型路径");
    check(config.rec.keys == "ppocr_v6/small/rec/keys.txt", "档位补全字典路径");
    check(config.idleReleaseMs == 0, "空闲释放配置生效");
    check(config.layout.model == "layout/inference.onnx", "版面模型路径生效");

    OcrConfig defaults;
    fillDefaultModelPaths(defaults);
    check(defaults.ppocr.size == "medium", "默认档位为 medium");
    check(defaults.det.model == "ppocr_v6/medium/det/inference.onnx", "默认检测模型路径");

    OcrConfig bad = parseConfig(R"({"ppocr":{"size":"huge"}})", error);
    check(bad.ppocr.size == "medium", "未知档位回落到 medium");

    // 旧的平铺写法不再生效, 只给出新位置提示
    const std::string hint = legacyFlatArgs(R"({"model_dir":"/m","det_thresh":0.3})");
    check(
        hint.find("model_dir -> ppocr.dir") != std::string::npos
            && hint.find("det_thresh -> det.thresh") != std::string::npos,
        "旧平铺写法提示新位置"
    );
    check(legacyFlatArgs(R"({"ppocr":{"dir":"/m"}})").empty(), "分组写法不报旧键");

    check(resolvePath("/data", "a/b") == "/data/a/b", "相对路径拼接");
    check(resolvePath("/data", "/abs") == "/abs", "绝对路径不变");
    check(isAbsolutePath("D:/models"), "识别 Windows 盘符路径");

    // 没配置模型目录时不应当静默失败, 要给出可读的错误
    OcrConfig   noDir;
    std::string prepareError;
    OcrPipeline pipeline;
    check(
        !pipeline.prepare(noDir, "", prepareError) && !prepareError.empty(),
        "ppocr.dir 未配置时报错"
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
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "small";
    config.idleReleaseMs = -1;
    fillDefaultModelPaths(config);
    // 故意指向不存在的 keys.txt, 让引擎改用 inference.yml
    config.rec.keys = "ppocr_v6/small/rec/keys.absent.txt";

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
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "medium";
    config.idleReleaseMs = -1;
    config.layout.model  = "layout/inference.onnx";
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
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = size;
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

/// 方向分类: 文本行 0/180 度与整页 0/90/180/270 度
void testOrientation(const std::string& imagePath, const std::string& modelDir) {
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 方向分类测试: " << error << "\n";
        return;
    }

    const std::string lineModel = modelDir + "/textline_ori/inference.onnx";
    if (std::filesystem::exists(lineModel)) {
        // 取标题所在的一行 (样例图上标题在左上角), 尽量贴紧文字
        const Image line    = cropImage(image, 40, 40, 440, 50);
        const Image flipped = rotate90(line, 2);
        OrientEngine engine;
        check(
            engine.ensureModel(lineModel, OrientKind::TextLine, error),
            "文本行方向模型加载"
        );
        int   classIndex = 0;
        float score      = 0.0f;
        std::vector<float> logits;
        check(
            engine.classify(line, classIndex, score, error, &logits) && classIndex == 0,
            "文本行正向判为 0 度"
        );
        std::cout << "  line forward class=" << classIndex << " score=" << score
                  << " logits=";
        for (float value : logits) {
            std::cout << value << " ";
        }
        std::cout << "\n";
        check(
            engine.classify(flipped, classIndex, score, error, &logits) && classIndex == 1,
            "文本行倒置判为 180 度"
        );
        std::cout << "  line flipped class=" << classIndex << " score=" << score
                  << " logits=";
        for (float value : logits) {
            std::cout << value << " ";
        }
        std::cout << "\n";
        engine.unload();
    } else {
        std::cout << "[SKIP] 文本行方向模型不在 " << lineModel << "\n";
    }

    const std::string docModel = modelDir + "/doc_ori/inference.onnx";
    if (std::filesystem::exists(docModel)) {
        OrientEngine engine;
        check(engine.ensureModel(docModel, OrientKind::Doc, error), "整页方向模型加载");
        int   classIndex = 0;
        float score      = 0.0f;
        check(
            engine.classify(image, classIndex, score, error) && classIndex == 0,
            "整页正向判为 0 度"
        );
        // 图片顺时针转 90 度后再分类: 模型给出当前倾角 90, 转正要顺时针转 270
        const Image rotated = rotate90(image, 1);
        check(
            engine.classify(rotated, classIndex, score, error),
            "整页旋转后分类成功"
        );
        std::cout << "  doc class=" << classIndex << " score=" << score
                  << " rotateTimes=" << OrientEngine::docRotateTimes(classIndex) << "\n";
        check(classIndex == 1, "整页顺时针 90 度判为 90 度");
        check(OrientEngine::docRotateTimes(classIndex) == 3, "转正需要顺时针 270 度");
        engine.unload();
    } else {
        std::cout << "[SKIP] 整页方向模型不在 " << docModel << "\n";
    }
}

/// 文本行方向分类接进识别: 整张图倒置时仍然能识别出正确文字
void testTextLineClsPipeline(const std::string& imagePath, const std::string& modelDir) {
    if (!modelsReady(modelDir, "small")) {
        std::cout << "[SKIP] small 档模型不在 " << modelDir << "\n";
        return;
    }
    if (!std::filesystem::exists(modelDir + "/textline_ori/inference.onnx")) {
        std::cout << "[SKIP] 文本行方向模型不在 " << modelDir << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 文本行方向测试: " << error << "\n";
        return;
    }
    const Image upsideDown = rotate90(image, 2);

    OcrConfig config;
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "small";
    config.idleReleaseMs = -1;
    config.cls.model     = "textline_ori/inference.onnx";
    fillDefaultModelPaths(config);

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 文本行方向模型加载失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(upsideDown, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 倒置图片识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    // 小模型在倒置后可能把一个字母识别成相近字符, 这里只要求标题文字回来
    check(
        outcome.text.find("OCR Test") != std::string::npos,
        "倒置的图片经文本行方向分类后仍识别正确"
    );
    std::cout << "---- 倒置图片识别结果 (" << outcome.lines.size() << " lines) ----\n"
              << outcome.text << "\n---- end ----\n";
}

/// 整页方向分类接进流水线: 顺时针转 90 度的图片先转正再识别
void testDocOriPipeline(const std::string& imagePath, const std::string& modelDir) {
    if (!modelsReady(modelDir, "small")) {
        std::cout << "[SKIP] small 档模型不在 " << modelDir << "\n";
        return;
    }
    if (!std::filesystem::exists(modelDir + "/doc_ori/inference.onnx")) {
        std::cout << "[SKIP] 整页方向模型不在 " << modelDir << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 整页方向测试: " << error << "\n";
        return;
    }
    const Image rotated = rotate90(image, 1);

    OcrConfig config;
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "small";
    config.idleReleaseMs = -1;
    config.docOri.model  = "doc_ori/inference.onnx";
    fillDefaultModelPaths(config);

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 整页方向模型加载失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(rotated, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 旋转图片识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    std::cout << "  docAngle=" << outcome.docAngle << "\n";
    check(outcome.docAngle != 0, "整页方向分类给出了转正角度");
    check(
        outcome.text.find("PaddleOCR") != std::string::npos,
        "旋转 90 度的图片转正后仍识别出文字"
    );
}

/// 打印模型的输入/输出信息 (开发用): `selftest --probe <模型>...`
void probeModel(const std::string& path) {
    std::cout << "=== " << path << "\n";
    OrtModel    model;
    std::string error;
    if (!model.load(path, error)) {
        std::cout << "  load failed: " << error << "\n";
        return;
    }
    for (size_t i = 0; i < model.inputNames().size(); ++i) {
        std::cout << "  in[" << i << "] " << model.inputNames()[i] << " shape=";
        for (int64_t dim : model.inputShape(i)) {
            std::cout << dim << ",";
        }
        std::cout << " type=" << static_cast<int>(model.inputType(i)) << "\n";
    }
    for (const auto& name : model.outputNames()) {
        std::cout << "  out " << name << "\n";
    }

    // 用 1 填一个合法形状的输入跑一次, 看输出的形状与取值范围
    std::vector<int64_t> shape = model.inputShape(0);
    for (size_t i = 0; i < shape.size(); ++i) {
        if (shape[i] <= 0) {
            shape[i] = i == 0 ? 1 : 488;
        }
    }
    size_t count = 1;
    for (int64_t dim : shape) {
        count *= static_cast<size_t>(dim);
    }
    OrtTensor input;
    input.shape = shape;
    if (model.inputType(0) == TensorDtype::Int64) {
        input.ints.assign(count, 1);
    } else {
        input.floats.assign(count, 0.5f);
    }
    std::vector<OrtTensor> outputs;
    if (!model.run(input, outputs, error)) {
        std::cout << "  run failed: " << error << "\n";
        return;
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        float minValue = 0.0f;
        float maxValue = 0.0f;
        if (!outputs[i].floats.empty()) {
            minValue = outputs[i].floats.front();
            maxValue = minValue;
            for (float value : outputs[i].floats) {
                minValue = std::min(minValue, value);
                maxValue = std::max(maxValue, value);
            }
        }
        std::cout << "  result[" << i << "] shape=";
        for (int64_t dim : outputs[i].shape) {
            std::cout << dim << ",";
        }
        std::cout << " floats=" << outputs[i].floats.size()
                  << " ints=" << outputs[i].ints.size() << " range=[" << minValue << ", "
                  << maxValue << "]\n";
    }
}

/// 文档去扭曲: 样例图应当被原尺寸展平, 并且展平后仍能识别
void testUnwarp(const std::string& imagePath, const std::string& modelDir) {
    const std::string model = modelDir + "/unwarp/inference.onnx";
    if (!std::filesystem::exists(model)) {
        std::cout << "[SKIP] 去扭曲模型不在 " << model << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 去扭曲测试: " << error << "\n";
        return;
    }

    UnwarpEngine engine;
    check(engine.ensureModel(model, error), "去扭曲模型加载");
    Image      unwarped;
    const auto begin = std::chrono::steady_clock::now();
    const bool ok     = engine.unwarp(image, 1600, unwarped, error);
    const auto ms     = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - begin
    )
                        .count();
    if (!ok) {
        std::cout << "[FAIL] 去扭曲失败: " << error << "\n";
        ++g_failed;
        engine.unload();
        return;
    }
    double sum = 0.0;
    for (uint8_t value : unwarped.rgb) {
        sum += value;
    }
    const double mean = unwarped.rgb.empty() ? 0.0 : sum / static_cast<double>(unwarped.rgb.size());
    std::cout << "  unwarp " << unwarped.width << "x" << unwarped.height << " in " << ms
              << " ms, mean=" << mean << "\n";
    check(unwarped.width == image.width && unwarped.height == image.height, "去扭曲输出尺寸不变");
    check(mean > 8.0, "去扭曲输出不是全黑");
    engine.unload();

    // 接进流水线: 展平后仍能识别
    if (!modelsReady(modelDir, "small")) {
        std::cout << "[SKIP] small 档模型不在 " << modelDir << "\n";
        return;
    }
    OcrConfig config;
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "small";
    config.idleReleaseMs = -1;
    config.unwarp.model  = "unwarp/inference.onnx";
    fillDefaultModelPaths(config);

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 去扭曲流水线准备失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(image, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 去扭曲后识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    std::cout << "---- 去扭曲后识别 ----\n" << outcome.text << "\n---- end ----\n";
    check(
        outcome.text.find("OCR Test") != std::string::npos,
        "去扭曲后仍能识别出文字"
    );
}

/// 表格结构: 在样例表格图上解出结构, 并把单元格文字拼成 HTML
void testTable(const std::string& modelDir, const std::string& tableImagePath) {
    const std::string model = modelDir + "/table_onnx/inference.onnx";
    if (!std::filesystem::exists(model)) {
        std::cout << "[SKIP] 表格结构模型不在 " << model << "\n";
        return;
    }
    Image       image;
    std::string error;
    if (!loadImageFile(tableImagePath, image, error)) {
        std::cout << "[SKIP] 表格测试: " << error << "\n";
        return;
    }

    TableEngine engine;
    if (!engine.ensureModel(model, error)) {
        std::cout << "[FAIL] 表格模型加载失败: " << error << "\n";
        ++g_failed;
        return;
    }
    TableStructure structure;
    if (!engine.run(image, structure, error)) {
        std::cout << "[FAIL] 表格结构推理失败: " << error << "\n";
        ++g_failed;
        engine.unload();
        return;
    }
    std::cout << "  tokens:";
    for (const auto& token : structure.tokens) {
        std::cout << token;
    }
    std::cout << "\n  cells=" << structure.cells.size() << "\n";
    for (const auto& cell : structure.cells) {
        std::cout << "   cell (" << cell.box.x1 << "," << cell.box.y1 << ")-(" << cell.box.x2
                  << "," << cell.box.y2 << ") colspan=" << cell.colspan << "\n";
    }
    check(structure.cells.size() >= 6, "表格解出至少 6 个单元格");
    engine.unload();

    if (!modelsReady(modelDir, "small")) {
        std::cout << "[SKIP] small 档模型不在 " << modelDir << "\n";
        return;
    }
    OcrConfig config;
    config.ppocr.dir     = modelDir;
    config.ppocr.size    = "small";
    config.idleReleaseMs = -1;
    config.table.model   = "table_onnx/inference.onnx";
    fillDefaultModelPaths(config);

    OcrPipeline pipeline;
    if (!pipeline.prepare(config, modelDir, error)) {
        std::cout << "[FAIL] 表格流水线准备失败: " << error << "\n";
        ++g_failed;
        return;
    }
    OcrRequest request;
    const auto outcome = pipeline.run(image, request, config, modelDir, CancelCheck{});
    pipeline.unload();
    if (!outcome.ok) {
        std::cout << "[FAIL] 表格识别失败: " << outcome.error << "\n";
        ++g_failed;
        return;
    }
    std::cout << "---- 表格 HTML ----\n" << outcome.text << "\n---- end ----\n";
    check(outcome.text.find("<table>") != std::string::npos, "输出是 HTML 表格");
    check(outcome.text.find("Alice") != std::string::npos, "单元格里填上了识别文字");
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::string{argv[1]} == "--probe") {
        for (int i = 2; i < argc; ++i) {
            probeModel(argv[i]);
        }
        return 0;
    }
    const std::string imagePath
        = argc > 1 ? argv[1] : "resource/testdata/paddle_ocr_sample.png";
    const std::string modelDir = findModelDir(argc > 2 ? argv[2] : "");
    const std::string tableImagePath
        = argc > 3 ? argv[3] : "resource/testdata/paddle_ocr_table.png";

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
    testOrientation(imagePath, modelDir);
    testTextLineClsPipeline(imagePath, modelDir);
    testDocOriPipeline(imagePath, modelDir);
    testUnwarp(imagePath, modelDir);
    testTable(modelDir, tableImagePath);

    std::cout << (g_failed == 0 ? "ALL PASSED" : "FAILED") << "\n";
    return g_failed == 0 ? 0 : 1;
}
