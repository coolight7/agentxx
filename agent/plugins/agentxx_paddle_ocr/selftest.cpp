/// agentxx_paddle_ocr 自检程序 (开发用)
///
/// 不依赖插件加载器: 直接编译插件的核心源码, 检查文本整理、配置解析、
/// base64、VL 响应解析, 并在模型存在时对样例图片跑一次 PP-OCRv6。
///
/// 用法:
///   agentxx_paddle_ocr_selftest [图片路径] [模型目录]
/// 模型目录默认取 AGENTXX_PADDLE_OCR_MODEL_DIR, 否则 resource/models/paddleocr。
#include "image_io.h"
#include "ocr_config.h"
#include "ocr_layout.h"
#include "ocr_service.h"
#include "ppocr_engine.h"
#include "vl_client.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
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
              "vl":{"base_url":"http://127.0.0.1:8118/v1","timeout_ms":5000}})";
    const OcrConfig config = parseConfig(json, error);
    check(error.empty(), "配置 JSON 解析成功");
    check(config.modelDir == "/tmp/models", "model_dir 生效");
    check(config.detLimitSideLen == 736, "检测边长生效");
    check(config.detThresh > 0.29f && config.detThresh < 0.31f, "检测阈值生效");
    check(config.vl.baseUrl == "http://127.0.0.1:8118/v1", "VL 地址生效");
    check(config.vl.timeoutMs == 5000, "VL 超时生效");

    OcrConfig base;
    applyConfigJson(R"({"model_dir":"other"})", base);
    check(base.modelDir == "other", "挂载参数覆盖生效");

    check(resolvePath("/data", "a/b") == "/data/a/b", "相对路径拼接");
    check(resolvePath("/data", "/abs") == "/abs", "绝对路径不变");
    check(isAbsolutePath("D:/models"), "识别 Windows 盘符路径");
}

void testBase64AndVl() {
    const std::string source = "PaddleOCR";
    const std::string encoded = base64Encode(
        reinterpret_cast<const uint8_t*>(source.data()),
        source.size()
    );
    std::vector<uint8_t> decoded;
    check(base64Decode(encoded, decoded), "base64 解码成功");
    check(
        std::string(decoded.begin(), decoded.end()) == source,
        "base64 往返一致"
    );

    VlRequest request;
    request.baseUrl    = "http://127.0.0.1:8118/v1";
    request.model      = "PaddleOCR-VL-1.8-0.9B";
    request.prompt     = "Convert to markdown";
    request.mimeType   = "image/png";
    request.imageBase64 = "AAAA";
    const std::string body = buildVlRequestJson(request);
    check(body.find("data:image/png;base64,AAAA") != std::string::npos, "VL 请求带图片");

    std::string text;
    std::string error;
    check(
        parseVlResponse(
            R"({"choices":[{"message":{"content":"```markdown\n# Title\n```"}}]})",
            text,
            error
        ),
        "VL 响应解析成功"
    );
    check(text == "# Title", "VL 响应去掉代码围栏");
}

void testOcr(const std::string& imagePath, const std::string& modelDir) {
    Image image;
    std::string error;
    if (!loadImageFile(imagePath, image, error)) {
        std::cout << "[SKIP] 模型测试: " << error << "\n";
        return;
    }
    const std::string det = modelDir + "/ppocr_v6/det/inference.onnx";
    const std::string rec = modelDir + "/ppocr_v6/rec/inference.onnx";
    if (!std::filesystem::exists(det) || !std::filesystem::exists(rec)) {
        std::cout << "[SKIP] 模型测试: 模型文件不在 " << modelDir << "\n";
        return;
    }
    OcrConfig config;
    config.modelDir = modelDir;
    PpOcrEngine engine;
    std::vector<TextLine> lines;
    const auto begin = std::chrono::steady_clock::now();
    const bool ok    = engine.recognize(image, config, modelDir, lines, error);
    const auto ms    = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - begin
    )
                           .count();
    if (!ok) {
        std::cout << "[FAIL] OCR 执行失败: " << error << "\n";
        ++g_failed;
        return;
    }
    TextBuildOptions options;
    const std::string text = renderText(lines, options);
    std::cout << "---- OCR (" << ms << " ms, " << lines.size() << " lines) ----\n"
              << text << "\n---- end ----\n";
    check(text.find("PaddleOCR") != std::string::npos, "识别出英文标题");
    check(text.find("本地") != std::string::npos, "识别出中文");
    check(text.find("12345") != std::string::npos, "识别出数字");
}

} // namespace

int main(int argc, char** argv) {
    const std::string imagePath
        = argc > 1 ? argv[1] : "resource/testdata/paddle_ocr_sample.png";
    const std::string modelDir = findModelDir(argc > 2 ? argv[2] : "");

    testLayout();
    testConfig();
    testBase64AndVl();
    testOcr(imagePath, modelDir);

    std::cout << (g_failed == 0 ? "ALL PASSED" : "FAILED") << "\n";
    return g_failed == 0 ? 0 : 1;
}
