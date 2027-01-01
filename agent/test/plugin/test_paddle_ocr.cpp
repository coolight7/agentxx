/// agentxx_paddle_ocr 插件测试 —— 文本整理、配置解析与结果 JSON 解析
///
/// 这些用例只依赖插件的纯逻辑部分, 不需要模型文件; 推理在 agentxx_ggml 插件里,
/// 由那边的自检程序与运行期能力调用验证。
#include "agentxx-test/plugin/test_paddle_ocr.h"

#include "agentxx_paddle_ocr/ocr_config.h"
#include "agentxx_paddle_ocr/ocr_layout.h"
#include "agentxx_paddle_ocr/ocr_service.h"
#include "agentxx_paddle_ocr/table_codec.h"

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
using agentxx_paddle_ocr::buildText;
using agentxx_paddle_ocr::formatOcrText;
using agentxx_paddle_ocr::isTableCellToken;
using agentxx_paddle_ocr::joinLineText;
using agentxx_paddle_ocr::legacyArgsHint;
using agentxx_paddle_ocr::OcrConfig;
using agentxx_paddle_ocr::OcrOutcome;
using agentxx_paddle_ocr::OcrRegion;
using agentxx_paddle_ocr::ocrOutcomeToJson;
using agentxx_paddle_ocr::OcrRequest;
using agentxx_paddle_ocr::orderRegions;
using agentxx_paddle_ocr::parseConfig;
using agentxx_paddle_ocr::parseOcrResultJson;
using agentxx_paddle_ocr::RegionKind;
using agentxx_paddle_ocr::renderRegions;
using agentxx_paddle_ocr::renderTableBlock;
using agentxx_paddle_ocr::renderTableHtml;
using agentxx_paddle_ocr::renderText;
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
    // 默认值: 不指定模型名 (由 ggml 挑唯一一个 OCR 模型), 等待上限 10 分钟
    OcrConfig defaults;
    XX_TEST_EXPECT_TRUE(defaults.model.empty());
    XX_TEST_EXPECT_EQ(defaults.taskTimeoutMs, 600000);

    std::string       error;
    const std::string json = R"({"model":"ppocr-medium","task_timeout_ms":1234})";
    const OcrConfig   config = parseConfig(json, error);
    XX_TEST_EXPECT_TRUE(error.empty());
    XX_TEST_EXPECT_EQ(config.model, std::string{"ppocr-medium"});
    XX_TEST_EXPECT_EQ(config.taskTimeoutMs, 1234);

    // 整体 JSON 非法或不是对象: 填错误信息并回落到默认值
    std::string     badError;
    const OcrConfig bad = parseConfig("not json", badError);
    XX_TEST_EXPECT_TRUE(!badError.empty());
    XX_TEST_EXPECT_TRUE(bad.model.empty());
    XX_TEST_EXPECT_EQ(bad.taskTimeoutMs, 600000);

    std::string       arrayError;
    const OcrConfig   arrayConfig = parseConfig(R"([1,2,3])", arrayError);
    XX_TEST_EXPECT_TRUE(!arrayError.empty());
    XX_TEST_EXPECT_EQ(arrayConfig.taskTimeoutMs, 600000);

    // 空参数就是默认配置
    std::string     emptyError;
    const OcrConfig empty = parseConfig("", emptyError);
    XX_TEST_EXPECT_TRUE(emptyError.empty());
    XX_TEST_EXPECT_TRUE(empty.model.empty());

    // 只覆盖出现的字段
    OcrConfig overridden;
    applyConfigJson(R"({"model":"small"})", overridden);
    XX_TEST_EXPECT_EQ(overridden.model, std::string{"small"});
    XX_TEST_EXPECT_EQ(overridden.taskTimeoutMs, 600000);
    applyConfigJson(R"({"task_timeout_ms":50})", overridden);
    XX_TEST_EXPECT_EQ(overridden.model, std::string{"small"});
    XX_TEST_EXPECT_EQ(overridden.taskTimeoutMs, 50);
    applyConfigJson("not json", overridden);
    XX_TEST_EXPECT_EQ(overridden.model, std::string{"small"});

    // 等待上限: 负数按 0 (不限), 超过 24 小时被截住, 小数也能读
    OcrConfig negativeTimeout;
    applyConfigJson(R"({"task_timeout_ms":-5})", negativeTimeout);
    XX_TEST_EXPECT_EQ(negativeTimeout.taskTimeoutMs, 0);
    OcrConfig bigTimeout;
    applyConfigJson(R"({"task_timeout_ms":999999999})", bigTimeout);
    XX_TEST_EXPECT_EQ(bigTimeout.taskTimeoutMs, 24 * 60 * 60 * 1000);
    OcrConfig floatTimeout;
    applyConfigJson(R"({"task_timeout_ms":640.0})", floatTimeout);
    XX_TEST_EXPECT_EQ(floatTimeout.taskTimeoutMs, 640);

    // 字段类型不对只忽略该字段
    OcrConfig mixed;
    applyConfigJson(R"({"model":7,"task_timeout_ms":"x"})", mixed);
    XX_TEST_EXPECT_TRUE(mixed.model.empty());
    XX_TEST_EXPECT_EQ(mixed.taskTimeoutMs, 600000);

    // 已经搬去 agentxx_ggml 的旧键: 列出名字给提示; 没有旧键或 JSON 非法时为空
    const std::string hint = legacyArgsHint(R"({"ppocr":{"dir":"/m"},"det_thresh":0.3})");
    XX_TEST_EXPECT_TRUE(hint.find("ppocr") != std::string::npos);
    XX_TEST_EXPECT_TRUE(hint.find("det_thresh") != std::string::npos);
    XX_TEST_EXPECT_TRUE(legacyArgsHint(R"({"model":"small"})").empty());
    XX_TEST_EXPECT_TRUE(legacyArgsHint("not json").empty());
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

void testTableCodec() {
    // 单元格 token 只有三种写法
    XX_TEST_EXPECT_TRUE(isTableCellToken("<td"));
    XX_TEST_EXPECT_TRUE(isTableCellToken("<td>"));
    XX_TEST_EXPECT_TRUE(isTableCellToken("<td></td>"));
    XX_TEST_EXPECT_TRUE(!isTableCellToken("<tr>"));
    XX_TEST_EXPECT_TRUE(!isTableCellToken("</td>"));

    // 结构 token 与单元格按顺序配对: 开标签带 colspan/rowspan, 正文做转义
    TableStructure structure;
    structure.tokens = {"<tr>", "<td", " colspan=\"2\"", ">", "</td>", "<td>", "</td>", "</tr>"};
    TableCell first;
    first.box     = TextBox{0, 0, 100, 100};
    first.text    = "A&B <x>";
    first.colspan = 2;
    TableCell second;
    second.box      = TextBox{100, 0, 200, 100};
    second.text     = "second";
    second.rowspan  = 3;
    structure.cells = {first, second};

    const std::string html = renderTableHtml(structure);
    XX_TEST_EXPECT_TRUE(html.find("<table>") == 0);
    XX_TEST_EXPECT_TRUE(html.find("<tr><td colspan=\"2\">A&amp;B &lt;x&gt;</td>") != std::string::npos);
    XX_TEST_EXPECT_TRUE(html.find("<td rowspan=\"3\">second</td>") != std::string::npos);
    XX_TEST_EXPECT_TRUE(html.find("</tr></table>") != std::string::npos);

    // token 比单元格多时, 缺的单元格按空内容输出; 空结构也要有表标签
    TableStructure sparse;
    sparse.tokens = {"<tr>", "<td>", "</td>", "<td>", "</td>", "</tr>"};
    const std::string sparseHtml = renderTableHtml(sparse);
    XX_TEST_EXPECT_EQ(
        sparseHtml,
        std::string{"<table><tr><td></td><td></td></tr></table>"}
    );
    XX_TEST_EXPECT_EQ(renderTableHtml(TableStructure{}), std::string{"<table></table>"});
}

void testParseResultJson() {
    // 失败应答: 把 error 原样带回
    OcrRequest request;
    OcrOutcome outcome;
    XX_TEST_EXPECT_TRUE(
        !parseOcrResultJson(R"({"ok":false,"error":"no ocr model"})", request, outcome)
    );
    XX_TEST_EXPECT_EQ(outcome.error, std::string{"no ocr model"});
    XX_TEST_EXPECT_TRUE(!outcome.ok);

    // 非法 JSON / 不是对象
    XX_TEST_EXPECT_TRUE(!parseOcrResultJson("broken", request, outcome));
    XX_TEST_EXPECT_TRUE(outcome.error.find("not valid JSON") != std::string::npos);
    XX_TEST_EXPECT_TRUE(!parseOcrResultJson("[1,2]", request, outcome));

    // 成功应答 (只有文字行): 渲染正文, 记下耗时与角度
    const std::string linesOnly = R"({
        "ok": true,
        "elapsedMs": 42,
        "docAngle": 90,
        "lines": [
            {"text": "Hello", "score": 0.9, "box": [10, 10, 60, 30]},
            {"text": "World", "score": 0.8, "box": [70, 10, 120, 30]},
            {"text": "Next block", "score": 0.7, "box": [10, 120, 120, 140]}
        ]
    })";
    OcrRequest textRequest;
    OcrOutcome textOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(linesOnly, textRequest, textOutcome));
    XX_TEST_EXPECT_TRUE(textOutcome.ok);
    XX_TEST_EXPECT_EQ(textOutcome.elapsedMs, 42);
    XX_TEST_EXPECT_EQ(textOutcome.docAngle, 90);
    XX_TEST_EXPECT_EQ(static_cast<int>(textOutcome.lines.size()), 3);
    XX_TEST_EXPECT_TRUE(textOutcome.regions.empty());
    XX_TEST_EXPECT_TRUE(textOutcome.text.find("Hello World") != std::string::npos);
    XX_TEST_EXPECT_TRUE(textOutcome.text.find("Next block") != std::string::npos);

    // 不保留结构时正文连成一行
    OcrRequest flatRequest;
    flatRequest.keepStructure = false;
    OcrOutcome flatOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(linesOnly, flatRequest, flatOutcome));
    XX_TEST_EXPECT_TRUE(flatOutcome.text.find('\n') == std::string::npos);

    // 只有整页表格 (没有版面区域): 表格转成 HTML, 关了 markdown 就按行渲染
    const std::string tableOnly = R"({
        "ok": true,
        "lines": [{"text": "cell A", "score": 0.9, "box": [10, 10, 80, 30]}],
        "table": {
            "tokens": ["<tr>", "<td", ">", "</td>", "</tr>"],
            "cells": [{"box": [0, 0, 100, 40], "colspan": 1, "rowspan": 1, "text": "cell A"}]
        }
    })";
    OcrRequest tableRequest;
    OcrOutcome tableOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(tableOnly, tableRequest, tableOutcome));
    XX_TEST_EXPECT_TRUE(tableOutcome.regions.empty());
    XX_TEST_EXPECT_TRUE(tableOutcome.text.find("<table>") != std::string::npos);
    XX_TEST_EXPECT_TRUE(tableOutcome.text.find("cell A") != std::string::npos);

    OcrRequest plainRequest;
    plainRequest.markdown = false;
    OcrOutcome plainOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(tableOnly, plainRequest, plainOutcome));
    XX_TEST_EXPECT_TRUE(plainOutcome.text.find("<table>") == std::string::npos);
    XX_TEST_EXPECT_TRUE(plainOutcome.text.find("cell A") != std::string::npos);

    // 有版面区域时按区域渲染: 标题加 #, 表格区域用自己的结构
    const std::string withRegions = R"({
        "ok": true,
        "elapsedMs": 7,
        "lines": [{"text": "Title", "score": 0.95, "box": [10, 10, 100, 30]}],
        "regions": [
            {"kind": "doc_title", "score": 0.95, "box": [10, 10, 100, 30], "order": 0,
             "lines": [{"text": "Title", "score": 0.95, "box": [10, 10, 100, 30]}]},
            {"kind": "table", "score": 0.8, "box": [10, 60, 200, 160], "order": 1,
             "lines": [{"text": "cell A", "score": 0.9, "box": [20, 70, 80, 90]}],
             "table": {
                "tokens": ["<tr>", "<td", ">", "</td>", "</tr>"],
                "cells": [{"box": [10, 60, 200, 160], "colspan": 1, "rowspan": 1, "text": "cell A"}]
             }},
            {"kind": "unknown_kind", "score": 0.5, "box": [10, 200, 200, 240], "order": 2,
             "lines": [{"text": "Body", "score": 0.6, "box": [10, 200, 200, 240]}]}
        ]
    })";
    OcrRequest regionRequest;
    OcrOutcome regionOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(withRegions, regionRequest, regionOutcome));
    XX_TEST_EXPECT_EQ(static_cast<int>(regionOutcome.regions.size()), 3);
    if (regionOutcome.regions.size() == 3) {
        XX_TEST_EXPECT_EQ(regionOutcome.regions[0].kind, RegionKind::DocTitle);
        XX_TEST_EXPECT_EQ(regionOutcome.regions[1].kind, RegionKind::Table);
        XX_TEST_EXPECT_TRUE(
            regionOutcome.regions[1].markdown.find("<table>") != std::string::npos
        );
        XX_TEST_EXPECT_EQ(regionOutcome.regions[2].kind, RegionKind::Text);
    }
    XX_TEST_EXPECT_TRUE(regionOutcome.text.find("# Title") != std::string::npos);
    XX_TEST_EXPECT_TRUE(regionOutcome.text.find("<table>") != std::string::npos);
    XX_TEST_EXPECT_TRUE(regionOutcome.text.find("Body") != std::string::npos);

    // 带框输出: 正文末尾追加 JSON
    const std::string boxed = formatOcrText(regionOutcome, true);
    XX_TEST_EXPECT_TRUE(boxed.find("[text boxes]") != std::string::npos);
    XX_TEST_EXPECT_TRUE(boxed.find("\"regions\"") != std::string::npos);
    const std::string plainText = formatOcrText(regionOutcome, false);
    XX_TEST_EXPECT_TRUE(plainText.find("[text boxes]") == std::string::npos);
    XX_TEST_EXPECT_EQ(plainText, regionOutcome.text);

    // 没有文字时给出占位正文
    OcrRequest emptyRequest;
    OcrOutcome emptyOutcome;
    XX_TEST_EXPECT_TRUE(parseOcrResultJson(R"({"ok":true,"lines":[]})", emptyRequest, emptyOutcome));
    XX_TEST_EXPECT_EQ(formatOcrText(emptyOutcome, false), std::string{"No text detected in the image."});

    // 能力接口的 JSON 输出: 成功带正文 / 行 / 区域, 失败只带错误
    const std::string encoded = ocrOutcomeToJson(regionOutcome);
    XX_TEST_EXPECT_TRUE(encoded.find("\"ok\":true") != std::string::npos);
    XX_TEST_EXPECT_TRUE(encoded.find("\"lines\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(encoded.find("\"regions\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(encoded.find("\"text\"") != std::string::npos);

    OcrOutcome failed;
    failed.error = "image file not found";
    const std::string failedJson = ocrOutcomeToJson(failed);
    XX_TEST_EXPECT_TRUE(failedJson.find("\"ok\":false") != std::string::npos);
    XX_TEST_EXPECT_TRUE(failedJson.find("image file not found") != std::string::npos);
}

} // namespace

asio::awaitable<TestResult> run_paddle_ocr_tests() {
    g_ocr_passed = 0;
    g_ocr_failed = 0;

    testParagraphsAndMarkdown();
    testListItems();
    testJoinRules();
    testConfig();
    testTableCodec();
    testRegions();
    testTableRenderOptions();
    testParseResultJson();
    co_return TestResult{g_ocr_passed, g_ocr_failed};
}

} // namespace test
} // namespace agentxx
