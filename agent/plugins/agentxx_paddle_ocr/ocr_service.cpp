/// 插件侧 OCR 结果的解析与渲染
#include "ocr_service.h"

#include "ocr_layout.h"

#include "utilxx_base/json.h"

#include <algorithm>

namespace agentxx_paddle_ocr {

namespace {

using utilxx_base::Json;

/// 读 [x1, y1, x2, y2]
void readBox(const Json& value, TextBox& box) {
    if (!value.is_array() || value.size() < 4) {
        return;
    }
    box.x1 = static_cast<float>(value[0].get<double>());
    box.y1 = static_cast<float>(value[1].get<double>());
    box.x2 = static_cast<float>(value[2].get<double>());
    box.y2 = static_cast<float>(value[3].get<double>());
}

/// 读文字行数组
std::vector<TextLine> readLines(const Json& array) {
    std::vector<TextLine> lines;
    if (!array.is_array()) {
        return lines;
    }
    for (const auto& item : array) {
        if (!item.is_object()) {
            continue;
        }
        TextLine line;
        line.text  = item.value("text", std::string{});
        line.score = static_cast<float>(item.value("score", 0.0));
        if (item.contains("box")) {
            readBox(item["box"], line.box);
        }
        if (!line.text.empty()) {
            lines.push_back(std::move(line));
        }
    }
    return lines;
}

/// 读表格结构（token 序列 + 单元格）
bool readTable(const Json& value, TableStructure& out) {
    if (!value.is_object()) {
        return false;
    }
    if (value.contains("tokens") && value["tokens"].is_array()) {
        for (const auto& token : value["tokens"]) {
            if (token.is_string()) {
                out.tokens.push_back(token.get<std::string>());
            }
        }
    }
    if (value.contains("cells") && value["cells"].is_array()) {
        for (const auto& item : value["cells"]) {
            if (!item.is_object()) {
                continue;
            }
            TableCell cell;
            if (item.contains("box")) {
                readBox(item["box"], cell.box);
            }
            cell.colspan = static_cast<int>(item.value("colspan", static_cast<int64_t>(1)));
            cell.rowspan = static_cast<int>(item.value("rowspan", static_cast<int64_t>(1)));
            cell.text    = item.value("text", std::string{});
            out.cells.push_back(std::move(cell));
        }
    }
    return !out.tokens.empty() || !out.cells.empty();
}

RegionKind regionKindFromName(std::string_view name) {
    if (name == "doc_title") {
        return RegionKind::DocTitle;
    }
    if (name == "paragraph_title") {
        return RegionKind::ParagraphTitle;
    }
    if (name == "figure_title") {
        return RegionKind::FigureTitle;
    }
    if (name == "table") {
        return RegionKind::Table;
    }
    if (name == "formula") {
        return RegionKind::Formula;
    }
    if (name == "figure") {
        return RegionKind::Figure;
    }
    if (name == "header") {
        return RegionKind::Header;
    }
    if (name == "footer") {
        return RegionKind::Footer;
    }
    if (name == "other") {
        return RegionKind::Other;
    }
    return RegionKind::Text;
}

const char* regionKindName(RegionKind kind) {
    switch (kind) {
        case RegionKind::DocTitle:
            return "doc_title";
        case RegionKind::ParagraphTitle:
            return "paragraph_title";
        case RegionKind::FigureTitle:
            return "figure_title";
        case RegionKind::Table:
            return "table";
        case RegionKind::Formula:
            return "formula";
        case RegionKind::Figure:
            return "figure";
        case RegionKind::Header:
            return "header";
        case RegionKind::Footer:
            return "footer";
        case RegionKind::Other:
            return "other";
        case RegionKind::Text:
        default:
            return "text";
    }
}

/// 结果里每一行文字与坐标（调试与能力接口共用）
Json linesToJson(const std::vector<TextLine>& lines) {
    Json array = Json::array();
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        Json item  = Json::object();
        item["text"]  = line.text;
        item["score"] = static_cast<double>(line.score);
        item["box"]   = Json::array({
            static_cast<double>(line.box.x1),
            static_cast<double>(line.box.y1),
            static_cast<double>(line.box.x2),
            static_cast<double>(line.box.y2),
        });
        array.push_back(std::move(item));
    }
    return array;
}

Json regionsToJson(const std::vector<OcrRegion>& regions) {
    Json array = Json::array();
    for (const auto& region : regions) {
        Json item    = Json::object();
        item["kind"] = regionKindName(region.kind);
        item["score"] = static_cast<double>(region.score);
        item["box"]   = Json::array({
            static_cast<double>(region.box.x1),
            static_cast<double>(region.box.y1),
            static_cast<double>(region.box.x2),
            static_cast<double>(region.box.y2),
        });
        if (!region.markdown.empty()) {
            item["markdown"] = region.markdown;
        }
        item["lines"] = linesToJson(region.lines);
        array.push_back(std::move(item));
    }
    return array;
}

} // namespace

bool parseOcrResultJson(std::string_view json, const OcrRequest& request, OcrOutcome& outcome) {
    outcome = OcrOutcome{};
    Json root;
    try {
        root = Json::parse(std::string{json});
    } catch (const std::exception& e) {
        outcome.error = std::string{"OCR result is not valid JSON: "} + e.what();
        return false;
    }
    if (!root.is_object()) {
        outcome.error = "OCR result must be a JSON object";
        return false;
    }
    if (!root.value("ok", false)) {
        outcome.error = root.value("error", std::string{"OCR failed"});
        return false;
    }
    outcome.elapsedMs = root.value("elapsedMs", static_cast<int64_t>(0));
    outcome.docAngle  = static_cast<int>(root.value("docAngle", static_cast<int64_t>(0)));
    if (root.contains("lines")) {
        outcome.lines = readLines(root["lines"]);
    }

    if (root.contains("regions") && root["regions"].is_array()) {
        for (const auto& item : root["regions"]) {
            if (!item.is_object()) {
                continue;
            }
            OcrRegion region;
            region.kind  = regionKindFromName(item.value("kind", std::string{}));
            region.score = static_cast<float>(item.value("score", 0.0));
            region.order = static_cast<int>(item.value("order", static_cast<int64_t>(0)));
            if (item.contains("box")) {
                readBox(item["box"], region.box);
            }
            if (item.contains("lines")) {
                region.lines = readLines(item["lines"]);
            }
            if (item.contains("table")) {
                TableStructure structure;
                if (readTable(item["table"], structure)) {
                    region.markdown = renderTableHtml(structure);
                }
            }
            outcome.regions.push_back(std::move(region));
        }
    }

    // 没有版面区域时，整页可能是一块表格
    TableStructure wholeTable;
    const bool     hasWholeTable = root.contains("table") && readTable(root["table"], wholeTable);

    TextBuildOptions options;
    options.keepStructure = request.keepStructure;
    options.markdown      = request.markdown;

    if (!outcome.regions.empty()) {
        outcome.text = renderRegions(outcome.regions, options);
    } else if (hasWholeTable) {
        outcome.text = renderTableBlock(renderTableHtml(wholeTable), outcome.lines, options);
    } else {
        outcome.text = renderText(outcome.lines, options);
    }
    outcome.ok = true;
    return true;
}

std::string formatOcrText(const OcrOutcome& outcome, bool withBoxes) {
    if (!outcome.ok) {
        return outcome.error;
    }
    std::string text = outcome.text;
    if (text.empty()) {
        text = "No text detected in the image.";
    }
    if (withBoxes) {
        Json boxes = Json::object();
        if (!outcome.regions.empty()) {
            boxes["regions"] = regionsToJson(outcome.regions);
        }
        boxes["lines"] = linesToJson(outcome.lines);
        text += "\n\n[text boxes]\n" + boxes.dump();
    }
    return text;
}

std::string ocrOutcomeToJson(const OcrOutcome& outcome) {
    Json json = Json::object();
    json["ok"] = outcome.ok;
    if (!outcome.ok) {
        json["error"] = outcome.error;
        return json.dump();
    }
    json["text"]      = outcome.text;
    json["elapsedMs"] = outcome.elapsedMs;
    if (outcome.docAngle != 0) {
        json["docAngle"] = outcome.docAngle;
    }
    json["lines"] = linesToJson(outcome.lines);
    if (!outcome.regions.empty()) {
        json["regions"] = regionsToJson(outcome.regions);
    }
    return json.dump();
}

} // namespace agentxx_paddle_ocr
