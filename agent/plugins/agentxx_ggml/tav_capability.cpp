/// 能力 `paddle_ocr` 与 `queue_workers` 的实现
#include "tav_capability.h"

#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"

#include <utility>
#include <vector>

namespace agentxx_ggml {

using utilxx_base::Json;

namespace {

Json boxJson(const float box[4]) {
    Json array = Json::array();
    for (int i = 0; i < 4; ++i) {
        array.push_back(static_cast<double>(box[i]));
    }
    return array;
}

const char* regionKindName(OcrRegionKind kind) {
    switch (kind) {
        case OcrRegionKind::DocTitle:
            return "doc_title";
        case OcrRegionKind::ParagraphTitle:
            return "paragraph_title";
        case OcrRegionKind::FigureTitle:
            return "figure_title";
        case OcrRegionKind::Table:
            return "table";
        case OcrRegionKind::Formula:
            return "formula";
        case OcrRegionKind::Figure:
            return "figure";
        case OcrRegionKind::Header:
            return "header";
        case OcrRegionKind::Footer:
            return "footer";
        case OcrRegionKind::Other:
            return "other";
        case OcrRegionKind::Text:
        default:
            return "text";
    }
}

Json linesJson(const std::vector<OcrLine>& lines) {
    Json array = Json::array();
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        Json item  = Json::object();
        item["text"]  = line.text;
        item["score"] = static_cast<double>(line.score);
        item["box"]   = boxJson(line.box);
        array.push_back(std::move(item));
    }
    return array;
}

Json tableJson(const OcrTableStructure& table) {
    Json out = Json::object();
    Json tokens = Json::array();
    for (const auto& token : table.tokens) {
        tokens.push_back(token);
    }
    out["tokens"] = std::move(tokens);
    Json cells = Json::array();
    for (const auto& cell : table.cells) {
        Json item      = Json::object();
        item["box"]    = boxJson(cell.box);
        item["colspan"] = static_cast<int64_t>(cell.colspan);
        item["rowspan"] = static_cast<int64_t>(cell.rowspan);
        item["text"]   = cell.text;
        cells.push_back(std::move(item));
    }
    out["cells"] = std::move(cells);
    return out;
}

/// 结果 → 能力返回的 JSON 文本（薄前端按同一份结构渲染）
std::string ocrResultToJson(const OcrResult& result) {
    Json json       = Json::object();
    json["ok"]      = true;
    json["elapsedMs"] = static_cast<int64_t>(result.elapsedMs);
    if (result.docAngle != 0) {
        json["docAngle"] = static_cast<int64_t>(result.docAngle);
    }
    json["lines"] = linesJson(result.lines);
    if (!result.regions.empty()) {
        Json regions = Json::array();
        for (const auto& region : result.regions) {
            Json item      = Json::object();
            item["kind"]   = regionKindName(region.kind);
            item["score"]  = static_cast<double>(region.score);
            item["box"]    = boxJson(region.box);
            item["order"]  = static_cast<int64_t>(region.order);
            item["lines"]  = linesJson(region.lines);
            if (!region.table.tokens.empty() || !region.table.cells.empty()) {
                item["table"] = tableJson(region.table);
            }
            regions.push_back(std::move(item));
        }
        json["regions"] = std::move(regions);
    }
    if (!result.table.tokens.empty() || !result.table.cells.empty()) {
        json["table"] = tableJson(result.table);
    }
    return json.dump();
}

std::string errorJson(std::string_view message) {
    Json json      = Json::object();
    json["ok"]     = false;
    json["error"]  = std::string{message};
    return json.dump();
}

/// 去掉 base64 文本里的空白（解码函数不接受夹在中间的空白）
bool decodeBase64(std::string_view text, std::vector<uint8_t>& out) {
    std::string compact;
    compact.reserve(text.size());
    for (const char ch : text) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        compact.push_back(ch);
    }
    const auto decoded = utilxx_base::base64Decode(compact);
    if (!decoded.has_value()) {
        return false;
    }
    out.assign(decoded->begin(), decoded->end());
    return true;
}

/// 按名字挑一个 OCR 模型：给了名字就校验种类，没给时要求只有一个候选
const ModelSpec* pickOcrModel(
    const TavConfig& config,
    std::string_view requested,
    std::string&     error
) {
    if (!requested.empty()) {
        const ModelSpec* spec = config.find(requested);
        if (spec == nullptr) {
            error = "unknown model '" + std::string{requested} + "'";
            return nullptr;
        }
        if (spec->kind != ModelKind::Ocr) {
            error = "model '" + std::string{requested} + "' is "
                    + std::string{modelKindName(spec->kind)} + ", not "
                    + std::string{modelKindName(ModelKind::Ocr)};
            return nullptr;
        }
        return spec;
    }
    const auto candidates = config.byKind(ModelKind::Ocr);
    if (candidates.empty()) {
        error = "no ocr model is configured; add one under models in the agentxx_ggml plugin args";
        return nullptr;
    }
    if (candidates.size() > 1) {
        error = "several ocr models are configured (";
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (i != 0) {
                error += ", ";
            }
            error += candidates[i]->name;
        }
        error += "); pass model to choose one";
        return nullptr;
    }
    return candidates.front();
}

} // namespace

TavCapabilities::TavCapabilities(ModelPool& pool, TaskQueue& queue, OcrConfigProvider config)
    : pool_(pool), queue_(queue), config_(std::move(config)) {}

std::string TavCapabilities::runOcr(std::string_view argsJson, const CancelCheck& cancel) {
    Json args;
    try {
        args = argsJson.empty() ? Json::object() : Json::parse(argsJson);
    } catch (const std::exception& e) {
        return errorJson(std::string{"paddle_ocr args are not valid JSON: "} + e.what());
    }
    if (!args.is_object()) {
        return errorJson("paddle_ocr args must be an object");
    }
    const std::string imagePath = args.value("image", std::string{});
    const std::string imageBase64 = args.value("imageBase64", std::string{});
    if (imagePath.empty() && imageBase64.empty()) {
        return errorJson("image or imageBase64 is required");
    }
    const std::string requested = args.value("model", std::string{});
    const std::shared_ptr<TavConfig> config = config_ ? config_() : nullptr;
    if (!config) {
        return errorJson("plugin configuration is not available");
    }
    std::string       error;
    const ModelSpec*  spec = pickOcrModel(*config, requested, error);
    if (spec == nullptr) {
        return errorJson(error);
    }

    OcrRequest request;
    if (!imageBase64.empty()) {
        if (!decodeBase64(imageBase64, request.imageBytes)) {
            return errorJson("imageBase64 is not valid base64");
        }
    } else {
        request.imagePath = imagePath;
    }

    JobTicket ticket = queue_.submit(
        "paddle_ocr",
        spec->name,
        [request = std::move(request)](ResidentModel& resident, const CancelCheck& jobCancel,
                                       JobOutcome& outcome) {
            if (!resident.ocr) {
                outcome.error = "model is not an OCR model";
                return;
            }
            OcrResult   result;
            std::string recognizeError;
            if (!resident.ocr->recognize(request, result, jobCancel, recognizeError)) {
                outcome.error    = recognizeError.empty() ? "paddle-ocr failed" : recognizeError;
                outcome.canceled = jobCancel();
                return;
            }
            outcome.ok     = true;
            outcome.output = ocrResultToJson(result);
        },
        error
    );
    if (!ticket.future.valid()) {
        return errorJson(error.empty() ? "inference queue did not accept the task" : error);
    }
    const JobOutcome outcome = queue_.wait(ticket, 0);
    if (outcome.ok) {
        return outcome.output;
    }
    if (outcome.canceled || (cancel && cancel())) {
        return errorJson("canceled");
    }
    return errorJson(outcome.error.empty() ? "paddle-ocr failed" : outcome.error);
}

std::string TavCapabilities::queueWorkers(std::string_view argsJson) {
    Json args;
    try {
        args = argsJson.empty() ? Json::object() : Json::parse(argsJson);
    } catch (const std::exception& e) {
        return errorJson(std::string{"queue_workers args are not valid JSON: "} + e.what());
    }
    if (!args.is_object()) {
        return errorJson("queue_workers args must be an object");
    }
    const int64_t workers = args.value("workers", static_cast<int64_t>(0));
    const int64_t add     = args.value("add", static_cast<int64_t>(0));
    if (workers > 0) {
        queue_.setWorkers(static_cast<int32_t>(workers));
    } else if (add != 0) {
        queue_.setWorkers(queue_.workers() + static_cast<int32_t>(add));
    }
    Json out     = Json::object();
    out["ok"]    = true;
    out["workers"] = static_cast<int64_t>(queue_.workers());
    return out.dump();
}

} // namespace agentxx_ggml
