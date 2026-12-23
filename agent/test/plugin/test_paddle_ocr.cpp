/// agentxx_paddle_ocr 插件测试 —— 文本整理与配置解析
///
/// 这些用例只依赖插件源码, 不需要模型文件; 真实推理由
/// `agent/plugins/agentxx_paddle_ocr/selftest.cpp` 单独检查。
#include "agentxx-test/plugin/test_paddle_ocr.h"

#include "agentxx_paddle_ocr/image_io.h"
#include "agentxx_paddle_ocr/model_yaml.h"
#include "agentxx_paddle_ocr/ocr_config.h"
#include "agentxx_paddle_ocr/ocr_layout.h"
#include "agentxx_paddle_ocr/table_codec.h"

#include <algorithm>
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

using agentxx_paddle_ocr::applyConfigJson;
using agentxx_paddle_ocr::assignCellText;
using agentxx_paddle_ocr::base64Decode;
using agentxx_paddle_ocr::base64Encode;
using agentxx_paddle_ocr::buildTableDict;
using agentxx_paddle_ocr::buildText;
using agentxx_paddle_ocr::decodeTableStructure;
using agentxx_paddle_ocr::fillDefaultModelPaths;
using agentxx_paddle_ocr::isAbsolutePath;
using agentxx_paddle_ocr::isTableCellToken;
using agentxx_paddle_ocr::joinLineText;
using agentxx_paddle_ocr::legacyFlatArgs;
using agentxx_paddle_ocr::OcrConfig;
using agentxx_paddle_ocr::OcrRegion;
using agentxx_paddle_ocr::orderRegions;
using agentxx_paddle_ocr::parseConfig;
using agentxx_paddle_ocr::readCharacterDictFromYaml;
using agentxx_paddle_ocr::RegionKind;
using agentxx_paddle_ocr::renderRegions;
using agentxx_paddle_ocr::renderTableBlock;
using agentxx_paddle_ocr::renderTableHtml;
using agentxx_paddle_ocr::renderText;
using agentxx_paddle_ocr::resolvePath;
using agentxx_paddle_ocr::TableCell;
using agentxx_paddle_ocr::TableStructure;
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
        = R"({"ppocr":{"dir":"/tmp/models","size":"tiny"},
              "det":{"limit_side_len":736,"thresh":0.3},
              "rec":{"batch_size":1},
              "layout":{"model":"layout/inference.onnx"},
              "idle_release_ms":0})";
    const OcrConfig config = parseConfig(json, error);
    XX_TEST_EXPECT_TRUE(error.empty());
    XX_TEST_EXPECT_EQ(config.ppocr.dir, std::string{"/tmp/models"});
    XX_TEST_EXPECT_EQ(config.det.limitSideLen, 736);
    XX_TEST_EXPECT_TRUE(config.det.thresh > 0.29f && config.det.thresh < 0.31f);
    XX_TEST_EXPECT_EQ(config.rec.batchSize, 1);
    XX_TEST_EXPECT_EQ(config.ppocr.size, std::string{"tiny"});
    XX_TEST_EXPECT_EQ(config.det.model, std::string{"ppocr_v6/tiny/det/inference.onnx"});
    XX_TEST_EXPECT_EQ(config.rec.keys, std::string{"ppocr_v6/tiny/rec/keys.txt"});
    XX_TEST_EXPECT_EQ(config.idleReleaseMs, 0);
    XX_TEST_EXPECT_EQ(config.layout.model, std::string{"layout/inference.onnx"});

    OcrConfig defaults;
    fillDefaultModelPaths(defaults);
    XX_TEST_EXPECT_EQ(defaults.ppocr.size, std::string{"medium"});
    XX_TEST_EXPECT_EQ(
        defaults.rec.model,
        std::string{"ppocr_v6/medium/rec/inference.onnx"}
    );

    // 只覆盖出现的字段, 分组里的其他项保持原值
    OcrConfig overridden;
    applyConfigJson(R"({"ppocr":{"dir":"other"}})", overridden);
    XX_TEST_EXPECT_EQ(overridden.ppocr.dir, std::string{"other"});
    XX_TEST_EXPECT_EQ(overridden.ppocr.size, std::string{"medium"});

    // 可选阶段: 模型路径给了才启用, 阈值可调
    std::string       stageError;
    const OcrConfig   stages = parseConfig(
        R"({"ppocr":{"dir":"/m"},
              "layout":{"model":"layout/inference.onnx","threshold":0.42},
              "cls":{"model":"textline_ori/inference.onnx","threshold":0.8},
              "doc_ori":{"model":"doc_ori/inference.onnx","threshold":0.3},
              "unwarp":{"model":"unwarp/inference.onnx","max_side":1200},
              "table":{"model":"table_onnx/inference.onnx"}})",
        stageError
    );
    XX_TEST_EXPECT_TRUE(stageError.empty());
    XX_TEST_EXPECT_EQ(stages.cls.model, std::string{"textline_ori/inference.onnx"});
    XX_TEST_EXPECT_EQ(stages.docOri.model, std::string{"doc_ori/inference.onnx"});
    XX_TEST_EXPECT_TRUE(stages.cls.threshold > 0.79f && stages.cls.threshold < 0.81f);
    XX_TEST_EXPECT_TRUE(
        stages.docOri.threshold > 0.29f && stages.docOri.threshold < 0.31f
    );
    XX_TEST_EXPECT_EQ(stages.unwarp.model, std::string{"unwarp/inference.onnx"});
    XX_TEST_EXPECT_EQ(stages.unwarp.maxSide, 1200);
    XX_TEST_EXPECT_TRUE(
        stages.layout.threshold > 0.41f && stages.layout.threshold < 0.43f
    );
    XX_TEST_EXPECT_EQ(stages.table.model, std::string{"table_onnx/inference.onnx"});

    // 默认不启用方向分类, 整页方向默认总是按 top1 转正
    OcrConfig plain;
    XX_TEST_EXPECT_TRUE(plain.cls.model.empty());
    XX_TEST_EXPECT_TRUE(plain.docOri.model.empty());
    XX_TEST_EXPECT_TRUE(plain.unwarp.model.empty());
    XX_TEST_EXPECT_EQ(plain.unwarp.maxSide, 1600);
    XX_TEST_EXPECT_TRUE(plain.cls.threshold > 0.89f && plain.cls.threshold < 0.91f);
    XX_TEST_EXPECT_TRUE(plain.docOri.threshold == 0.0f);

    // 单次调用等待上限: 缺省 10 分钟, 负数作 0 (不限), 超过 24 小时被截住
    XX_TEST_EXPECT_EQ(plain.taskTimeoutMs, 600000);
    OcrConfig timeoutConfig;
    applyConfigJson(R"({"task_timeout_ms":1234})", timeoutConfig);
    XX_TEST_EXPECT_EQ(timeoutConfig.taskTimeoutMs, 1234);
    OcrConfig negativeTimeout;
    applyConfigJson(R"({"task_timeout_ms":-5})", negativeTimeout);
    XX_TEST_EXPECT_EQ(negativeTimeout.taskTimeoutMs, 0);
    OcrConfig bigTimeout;
    applyConfigJson(R"({"task_timeout_ms":999999999})", bigTimeout);
    XX_TEST_EXPECT_EQ(bigTimeout.taskTimeoutMs, 24 * 60 * 60 * 1000);

    // 单个字段类型不对只忽略该字段; 整数写成小数也能读
    OcrConfig mixed;
    applyConfigJson(
        R"({"idle_release_ms":"x","det":{"limit_side_len":640.0,"thresh":"y"},
            "ppocr":{"size":7}})",
        mixed
    );
    XX_TEST_EXPECT_EQ(mixed.idleReleaseMs, 300000);
    XX_TEST_EXPECT_EQ(mixed.det.limitSideLen, 640);
    XX_TEST_EXPECT_TRUE(mixed.det.thresh > 0.19f && mixed.det.thresh < 0.21f);
    XX_TEST_EXPECT_EQ(mixed.ppocr.size, std::string{"medium"});

    // 默认不预设模型目录: 放哪由使用方在配置里选, 各平台一致
    OcrConfig blank;
    XX_TEST_EXPECT_TRUE(blank.ppocr.dir.empty());
    XX_TEST_EXPECT_TRUE(blank.rec.keys.empty());

    // 旧版平铺写法不再生效, 只给出新位置提示
    const std::string hint = legacyFlatArgs(R"({"model_dir":"/m","det_thresh":0.3})");
    XX_TEST_EXPECT_TRUE(hint.find("model_dir -> ppocr.dir") != std::string::npos);
    XX_TEST_EXPECT_TRUE(hint.find("det_thresh -> det.thresh") != std::string::npos);
    XX_TEST_EXPECT_TRUE(legacyFlatArgs(R"({"ppocr":{"dir":"/m"}})").empty());
    XX_TEST_EXPECT_TRUE(legacyFlatArgs("not json").empty());

    XX_TEST_EXPECT_EQ(resolvePath("/data", "a/b"), std::string{"/data/a/b"});
    XX_TEST_EXPECT_EQ(resolvePath("/data", "/abs"), std::string{"/abs"});
    XX_TEST_EXPECT_TRUE(isAbsolutePath("D:/models"));
}

void testRegions() {
    std::vector<OcrRegion> regions;
    OcrRegion              second;
    second.box    = TextBox{60, 200, 400, 240};
    second.kind   = RegionKind::Text;
    second.lines  = {TextLine{"Body text", 0.9f, second.box}};
    OcrRegion          first;
    first.box          = TextBox{60, 40, 400, 80};
    first.kind         = RegionKind::DocTitle;
    first.lines        = {TextLine{"Doc title", 0.9f, first.box}};
    OcrRegion          table;
    table.box          = TextBox{60, 400, 400, 500};
    table.kind         = RegionKind::Table;
    table.markdown     = "| a | b |\n| --- | --- |\n| 1 | 2 |";
    regions            = {second, table, first};
    orderRegions(regions);
    XX_TEST_EXPECT_EQ(regions[0].kind, RegionKind::DocTitle);
    XX_TEST_EXPECT_EQ(regions[1].kind, RegionKind::Text);
    XX_TEST_EXPECT_EQ(regions[2].kind, RegionKind::Table);

    TextBuildOptions options;
    const std::string text = renderRegions(regions, options);
    XX_TEST_EXPECT_TRUE(text.find("# Doc title") != std::string::npos);
    XX_TEST_EXPECT_TRUE(text.find("| a | b |") != std::string::npos);
}

void testTableRenderOptions() {
    // 表格正文: 保留结构且要 markdown 时才用表格文本, 否则同一批行按普通渲染
    std::vector<TextLine> lines;
    lines.push_back(TextLine{"cell A", 0.9f, TextBox{10, 10, 80, 30}});
    lines.push_back(TextLine{"cell B", 0.9f, TextBox{100, 10, 180, 30}});
    TextBuildOptions options;
    const std::string html = "<table><tr><td>cell A</td><td>cell B</td></tr></table>";
    XX_TEST_EXPECT_EQ(renderTableBlock(html, lines, options), html);

    options.markdown = false;
    const std::string plain = renderTableBlock(html, lines, options);
    XX_TEST_EXPECT_TRUE(plain.find("<table>") == std::string::npos);
    XX_TEST_EXPECT_TRUE(plain.find("cell A") != std::string::npos);

    options.markdown      = true;
    options.keepStructure = false;
    const std::string flat = renderTableBlock(html, lines, options);
    XX_TEST_EXPECT_TRUE(flat.find("<table>") == std::string::npos);
    XX_TEST_EXPECT_TRUE(flat.find('\n') == std::string::npos);

    // 没有行文本时退回表格文本
    std::vector<TextLine> none;
    XX_TEST_EXPECT_EQ(renderTableBlock(html, none, options), html);

    // 表格区域也遵守同样的选项
    std::vector<OcrRegion> regions;
    OcrRegion              table;
    table.kind     = RegionKind::Table;
    table.box      = TextBox{0, 0, 200, 60};
    table.lines    = lines;
    table.markdown = html;
    regions.push_back(table);
    TextBuildOptions markdownOptions;
    XX_TEST_EXPECT_TRUE(renderRegions(regions, markdownOptions).find("<table>") != std::string::npos);
    TextBuildOptions plainOptions;
    plainOptions.markdown = false;
    const std::string renderedPlain = renderRegions(regions, plainOptions);
    XX_TEST_EXPECT_TRUE(renderedPlain.find("<table>") == std::string::npos);
    XX_TEST_EXPECT_TRUE(renderedPlain.find("cell A") != std::string::npos);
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

void testYamlDictionary() {
    // 模型自带的写法: 块状列表, 条目带引号或不带, 由 yaml-cpp 负责解码
    const std::string block
        = "PostProcess:\n"
          "  name: CTCLabelDecode\n"
          "  character_dict:\n"
          "  - '!'\n"
          "  - '\"'\n"
          "  - ''''\n"
          "  - $\n"
          "  - ' '\n"
          "  - \xE4\xB8\xAD\n"
          "  - C#\n"
          "  - \"x\\\"y\"\n"
          "  use_space_char: true\n";
    std::vector<std::string> chars;
    std::string              error;
    XX_TEST_EXPECT_TRUE(readCharacterDictFromYaml(block, chars, error));
    XX_TEST_EXPECT_EQ(static_cast<int>(chars.size()), 8);
    if (chars.size() == 8) {
        XX_TEST_EXPECT_EQ(chars[0], std::string{"!"});
        XX_TEST_EXPECT_EQ(chars[1], std::string{"\""});
        XX_TEST_EXPECT_EQ(chars[2], std::string{"'"});
        XX_TEST_EXPECT_EQ(chars[3], std::string{"$"});
        XX_TEST_EXPECT_EQ(chars[4], std::string{" "});
        XX_TEST_EXPECT_EQ(chars[5], std::string{"\xE4\xB8\xAD"});
        XX_TEST_EXPECT_EQ(chars[6], std::string{"C#"});
        XX_TEST_EXPECT_EQ(chars[7], std::string{"x\"y"});
    }

    // 行内列表也要认
    const std::string flow
        = "PostProcess:\n  character_dict: ['a', 'b', \"c\", d]\n  use_space_char: false\n";
    chars.clear();
    XX_TEST_EXPECT_TRUE(readCharacterDictFromYaml(flow, chars, error));
    XX_TEST_EXPECT_EQ(static_cast<int>(chars.size()), 4);
    if (chars.size() == 4) {
        XX_TEST_EXPECT_EQ(chars[2], std::string{"c"});
        XX_TEST_EXPECT_EQ(chars[3], std::string{"d"});
    }

    // 取不到字典时给出错误, 不能当成功
    chars.clear();
    XX_TEST_EXPECT_TRUE(!readCharacterDictFromYaml("Global:\n  model_name: x\n", chars, error));
    XX_TEST_EXPECT_TRUE(!error.empty());
    XX_TEST_EXPECT_TRUE(
        !readCharacterDictFromYaml("PostProcess:\n  name: DBPostProcess\n", chars, error)
    );
}

void testTableCodec() {
    // 字典: merge_no_span_structure 时去掉 <td>、补 <td></td>, 前后加 sos/eos
    const auto dict = buildTableDict({"<tr>", "<td>", "</td>"}, true);
    XX_TEST_EXPECT_EQ(static_cast<int>(dict.size()), 5);
    XX_TEST_EXPECT_EQ(dict.front(), std::string{"sos"});
    XX_TEST_EXPECT_EQ(dict.back(), std::string{"eos"});
    XX_TEST_EXPECT_TRUE(
        std::find(dict.begin(), dict.end(), std::string{"<td></td>"}) != dict.end()
    );
    XX_TEST_EXPECT_TRUE(
        std::find(dict.begin(), dict.end(), std::string{"<td>"}) == dict.end()
    );
    XX_TEST_EXPECT_TRUE(isTableCellToken("<td"));
    XX_TEST_EXPECT_TRUE(isTableCellToken("<td></td>"));
    XX_TEST_EXPECT_TRUE(!isTableCellToken("<tr>"));

    // 解码: sos 跳过, eos 截断, td token 取对应位置的框
    const std::vector<std::string> codecDict
        = {"sos", "<tr>", "<td", "</td>", "</tr>", " colspan=\"2\"", "eos"};
    const int          classes = static_cast<int>(codecDict.size());
    const int          tokens  = 6;
    std::vector<float> scores(static_cast<size_t>(tokens) * classes, 0.0f);
    const int          picks[tokens] = {0, 1, 2, 5, 3, 6};
    for (int t = 0; t < tokens; ++t) {
        scores[static_cast<size_t>(t) * classes + picks[t]] = 1.0f;
    }
    std::vector<float> boxes(static_cast<size_t>(tokens) * 8, 0.0f);
    const float        quad[8] = {0.1f, 0.1f, 0.2f, 0.1f, 0.2f, 0.2f, 0.1f, 0.2f};
    for (int t = 0; t < tokens; ++t) {
        for (int k = 0; k < 8; ++k) {
            boxes[static_cast<size_t>(t) * 8 + k] = quad[k];
        }
    }
    const auto structure
        = decodeTableStructure(scores, tokens, classes, codecDict, boxes, 100.0f);
    XX_TEST_EXPECT_EQ(static_cast<int>(structure.cells.size()), 1);
    XX_TEST_EXPECT_EQ(static_cast<int>(structure.tokens.size()), 4);
    if (!structure.cells.empty()) {
        XX_TEST_EXPECT_EQ(structure.cells[0].colspan, 2);
        XX_TEST_EXPECT_TRUE(
            structure.cells[0].box.x1 > 9.9f && structure.cells[0].box.x1 < 10.1f
        );
        XX_TEST_EXPECT_TRUE(
            structure.cells[0].box.y2 > 19.9f && structure.cells[0].box.y2 < 20.1f
        );
    }

    // 文字按中心点入格, HTML 里转义
    std::vector<TableCell> cells(1);
    cells[0].box     = TextBox{0, 0, 100, 100};
    cells[0].text    = "A&B";
    cells[0].colspan = 2;
    std::vector<TextLine> lines;
    lines.push_back(TextLine{"inside", 0.9f, TextBox{10, 10, 50, 30}});
    lines.push_back(TextLine{"outside", 0.9f, TextBox{200, 200, 260, 230}});
    assignCellText(cells, lines);
    XX_TEST_EXPECT_EQ(cells[0].text, std::string{"A&B inside"});

    TableStructure rendered;
    rendered.cells  = cells;
    rendered.tokens = {"<tr>", "<td", " colspan=\"2\"", ">", "</td>", "</tr>"};
    const std::string html = renderTableHtml(rendered);
    XX_TEST_EXPECT_TRUE(html.find("<table>") == 0);
    XX_TEST_EXPECT_TRUE(html.find("<td colspan=\"2\">") != std::string::npos);
    XX_TEST_EXPECT_TRUE(html.find("A&amp;B inside") != std::string::npos);
    XX_TEST_EXPECT_TRUE(html.find("</table>") != std::string::npos);
}

} // namespace

asio::awaitable<TestResult> run_paddle_ocr_tests() {
    g_ocr_passed = 0;
    g_ocr_failed = 0;

    testParagraphsAndMarkdown();
    testListItems();
    testJoinRules();
    testConfig();
    testYamlDictionary();
    testTableCodec();
    testRegions();
    testTableRenderOptions();
    testBase64();
    co_return TestResult{g_ocr_passed, g_ocr_failed};
}

} // namespace test
} // namespace agentxx
