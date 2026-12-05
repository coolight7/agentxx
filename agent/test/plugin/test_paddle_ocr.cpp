/// agentxx_paddle_ocr 插件测试 —— 文本整理与配置解析
///
/// 这些用例只依赖插件源码, 不需要模型文件; 真实推理由
/// `agent/plugins/agentxx_paddle_ocr/selftest.cpp` 单独检查。
#include "agentxx-test/plugin/test_paddle_ocr.h"

#include "agentxx_paddle_ocr/image_io.h"
#include "agentxx_paddle_ocr/ocr_config.h"
#include "agentxx_paddle_ocr/ocr_layout.h"

#include <string>
#include <vector>

namespace {
int g_ocr_passed = 0;
int g_ocr_failed = 0;
} // namespace

#define XX_TEST_PASSED g_ocr_passed
#define XX_TEST_FAILED g_ocr_failed

namespace agentxx {
namespace test {

namespace {

using agentxx_paddle_ocr::base64Decode;
using agentxx_paddle_ocr::base64Encode;
using agentxx_paddle_ocr::buildText;
using agentxx_paddle_ocr::isAbsolutePath;
using agentxx_paddle_ocr::joinLineText;
using agentxx_paddle_ocr::OcrConfig;
using agentxx_paddle_ocr::parseConfig;
using agentxx_paddle_ocr::renderText;
using agentxx_paddle_ocr::resolvePath;
using agentxx_paddle_ocr::TextBox;
using agentxx_paddle_ocr::TextBuildOptions;
using agentxx_paddle_ocr::TextLine;

void testParagraphsAndMarkdown() {
    std::vector<TextLine> lines;
    lines.push_back(TextLine{"First line", 0.9f, TextBox{50, 50, 400, 90}});
    lines.push_back(TextLine{"continues here", 0.9f, TextBox{50, 92, 300, 130}});
    lines.push_back(TextLine{"Second paragraph", 0.9f, TextBox{50, 220, 420, 260}});
    TextBuildOptions options;
    options.keepStructure = true;
    options.markdown      = true;
    const std::string markdown = renderText(lines, options);
    XX_TEST_EXPECT_TRUE(markdown.find("First line continues here") != std::string::npos);
    XX_TEST_EXPECT_TRUE(markdown.find("\n\nSecond paragraph") != std::string::npos);

    options.keepStructure = false;
    const std::string flat = renderText(lines, options);
    XX_TEST_EXPECT_TRUE(flat.find('\n') == std::string::npos);
    XX_TEST_EXPECT_EQ(flat, std::string{"First line continues here Second paragraph"});
}

void testListItems() {
    std::vector<TextLine> lines;
    lines.push_back(TextLine{"List:", 0.9f, TextBox{50, 50, 200, 88}});
    lines.push_back(TextLine{"\xE2\x80\xA2 first", 0.9f, TextBox{60, 100, 300, 136}});
    lines.push_back(TextLine{"\xE2\x80\xA2 second", 0.9f, TextBox{60, 140, 300, 176}});
    TextBuildOptions options;
    options.keepStructure = true;
    options.markdown      = true;
    const std::string text = renderText(lines, options);
    XX_TEST_EXPECT_TRUE(text.find("- first\n- second") != std::string::npos);
}

void testJoinRules() {
    XX_TEST_EXPECT_EQ(joinLineText("hello", "world"), std::string{"hello world"});
    XX_TEST_EXPECT_EQ(joinLineText("本地", "OCR"), std::string{"本地OCR"});
    XX_TEST_EXPECT_EQ(joinLineText("数字12345", "。"), std::string{"数字12345。"});
}

void testConfig() {
    std::string       error;
    const std::string json
        = R"({"model_dir":"/tmp/models","det_limit_side_len":736,"det_thresh":0.3,
              "vl":{"base_url":"http://127.0.0.1:8118/v1","timeout_ms":5000}})";
    const OcrConfig config = parseConfig(json, error);
    XX_TEST_EXPECT_TRUE(error.empty());
    XX_TEST_EXPECT_EQ(config.modelDir, std::string{"/tmp/models"});
    XX_TEST_EXPECT_EQ(config.detLimitSideLen, 736);
    XX_TEST_EXPECT_TRUE(config.detThresh > 0.29f && config.detThresh < 0.31f);
    XX_TEST_EXPECT_EQ(config.vl.baseUrl, std::string{"http://127.0.0.1:8118/v1"});
    XX_TEST_EXPECT_EQ(config.vl.timeoutMs, 5000);

    OcrConfig overridden;
    applyConfigJson(R"({"model_dir":"other"})", overridden);
    XX_TEST_EXPECT_EQ(overridden.modelDir, std::string{"other"});

    XX_TEST_EXPECT_EQ(resolvePath("/data", "a/b"), std::string{"/data/a/b"});
    XX_TEST_EXPECT_EQ(resolvePath("/data", "/abs"), std::string{"/abs"});
    XX_TEST_EXPECT_TRUE(isAbsolutePath("D:/models"));
}

void testBase64() {
    const std::string source  = "PaddleOCR";
    const std::string encoded = base64Encode(
        reinterpret_cast<const uint8_t*>(source.data()),
        source.size()
    );
    std::vector<uint8_t> decoded;
    XX_TEST_EXPECT_TRUE(base64Decode(encoded, decoded));
    XX_TEST_EXPECT_EQ(std::string(decoded.begin(), decoded.end()), source);
}

} // namespace

asio::awaitable<TestResult> run_paddle_ocr_tests() {
    g_ocr_passed = 0;
    g_ocr_failed = 0;

    testParagraphsAndMarkdown();
    testListItems();
    testJoinRules();
    testConfig();
    testBase64();
    co_return TestResult{g_ocr_passed, g_ocr_failed};
}

} // namespace test
} // namespace agentxx
