/// OCR 调用流程的实现
#include "ocr_service.h"

#include "image_io.h"
#include "image_ops.h"
#include "layout_engine.h"
#include "ocr_layout.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <filesystem>

namespace agentxx_paddle_ocr {

namespace {

std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

std::string currentDirectory() {
    std::error_code code;
    const auto      path = std::filesystem::current_path(code);
    if (code) {
        return {};
    }
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

/// 结果里每一行文字与坐标 (调试与能力接口共用)
utilxx_base::Json linesToJson(const std::vector<TextLine>& lines) {
    utilxx_base::Json array = utilxx_base::Json::array();
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        utilxx_base::Json item = utilxx_base::Json::object();
        item["text"]  = line.text;
        item["score"] = static_cast<double>(line.score);
        item["box"]   = utilxx_base::Json::array({
            static_cast<double>(line.box.x1),
            static_cast<double>(line.box.y1),
            static_cast<double>(line.box.x2),
            static_cast<double>(line.box.y2),
        });
        array.push_back(std::move(item));
    }
    return array;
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

utilxx_base::Json regionsToJson(const std::vector<OcrRegion>& regions) {
    utilxx_base::Json array = utilxx_base::Json::array();
    for (const auto& region : regions) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["kind"]  = regionKindName(region.kind);
        item["score"] = static_cast<double>(region.score);
        item["box"]   = utilxx_base::Json::array({
            static_cast<double>(region.box.x1),
            static_cast<double>(region.box.y1),
            static_cast<double>(region.box.x2),
            static_cast<double>(region.box.y2),
        });
        if (!region.markdown.empty()) {
            item["markdown"] = region.markdown;
        } else {
            item["lines"] = linesToJson(region.lines);
        }
        array.push_back(std::move(item));
    }
    return array;
}

} // namespace

std::string resolveModelDir(const OcrConfig& config) {
    if (isAbsolutePath(config.ppocr.dir)) {
        return config.ppocr.dir;
    }
    return resolvePath(currentDirectory(), config.ppocr.dir);
}

bool loadLocalImage(
    const std::string& path,
    const std::string& workDir,
    Image&             image,
    std::string&       error
) {
    if (path.empty()) {
        error = "image is required";
        return false;
    }
    std::string resolved = path;
    if (!isAbsolutePath(resolved)) {
        const std::string base = workDir.empty() ? currentDirectory() : workDir;
        resolved               = resolvePath(base, resolved);
    }
    if (!std::filesystem::exists(pathFromUtf8(resolved))) {
        error = "image file not found: " + resolved;
        return false;
    }
    if (!loadImageFile(resolved, image, error)) {
        return false;
    }
    return true;
}

OcrPipeline::OcrPipeline()
    : runtime_(std::make_shared<OrtRuntime>()) {
    ppocr_.useRuntime(runtime_);
    layout_.useRuntime(runtime_);
    docOri_.useRuntime(runtime_);
    unwarp_.useRuntime(runtime_);
    table_.useRuntime(runtime_);
}

bool OcrPipeline::prepare(
    const OcrConfig&   config,
    const std::string& modelDir,
    std::string&       error
) {
    if (!ppocr_.ensureModels(config, modelDir, error)) {
        return false;
    }
    if (!config.docOri.model.empty()
        && !docOri_.ensureModel(
            resolvePath(modelDir, config.docOri.model),
            OrientKind::Doc,
            error
        )) {
        return false;
    }
    if (!config.unwarp.model.empty()
        && !unwarp_.ensureModel(resolvePath(modelDir, config.unwarp.model), error)) {
        return false;
    }
    if (!config.table.model.empty()
        && !table_.ensureModel(resolvePath(modelDir, config.table.model), error)) {
        return false;
    }
    return layout_.ensureModel(config, modelDir, error);
}

void OcrPipeline::unload() {
    ppocr_.unload();
    layout_.unload();
    docOri_.unload();
    unwarp_.unload();
    table_.unload();
}

bool OcrPipeline::loaded() const {
    return ppocr_.loaded() || layout_.loaded() || docOri_.loaded() || unwarp_.loaded()
           || table_.loaded();
}

OcrOutcome OcrPipeline::run(
    const Image&       image,
    const OcrRequest&  request,
    const OcrConfig&   config,
    const std::string& modelDir,
    const CancelCheck& canceled
) {
    const auto begin = std::chrono::steady_clock::now();
    OcrOutcome out;
    auto finish = [&out, begin]() {
        out.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - begin
        )
                            .count();
        return out;
    };

    std::string error;
    auto        canceledNow = [&canceled]() { return canceled && canceled(); };
    auto        stopIfCanceled = [&]() {
        if (!canceledNow()) {
            return false;
        }
        out.error = "canceled";
        return true;
    };
    if (stopIfCanceled()) {
        return finish();
    }

    // 整页方向: 先转正, 后面的版面与识别都在转正后的图上做
    Image upright = image;
    if (!config.docOri.model.empty()) {
        int   classIndex = 0;
        float score      = 0.0f;
        if (!docOri_.classify(image, classIndex, score, error)) {
            out.error = error;
            return finish();
        }
        if (score >= config.docOri.threshold) {
            const int times = OrientEngine::docRotateTimes(classIndex);
            if (times != 0) {
                upright      = rotate90(image, times);
                out.docAngle = times * 90;
            }
        }
        if (stopIfCanceled()) {
            return finish();
        }
    }

    // 文档去扭曲: 把拍歪的页面展平, 后面的检测、版面与识别都用展平后的图
    if (!config.unwarp.model.empty()) {
        Image unwarped;
        if (!unwarp_.unwarp(upright, config.unwarp.maxSide, unwarped, error)) {
            out.error = error;
            return finish();
        }
        if (!unwarped.empty()) {
            upright = std::move(unwarped);
        }
        if (stopIfCanceled()) {
            return finish();
        }
    }

    // 版面检测: 先分区, 再把识别出的行按位置归到区域里
    std::vector<OcrRegion> regions;
    if (!config.layout.model.empty()) {
        if (!layout_.detect(upright, config, regions, error)) {
            out.error = error;
            return finish();
        }
        if (stopIfCanceled()) {
            return finish();
        }
    }

    if (!ppocr_.recognize(upright, config, modelDir, out.lines, error, canceled)) {
        out.error = error;
        return finish();
    }

    TextBuildOptions options;
    options.keepStructure = request.keepStructure;
    options.markdown      = request.markdown;

    // 没有版面结果时, 配了表格模型就把整张图当成一块表格
    if (regions.empty() && !config.table.model.empty() && !out.lines.empty()) {
        if (stopIfCanceled()) {
            return finish();
        }
        TableStructure structure;
        std::string    tableError;
        if (table_.run(upright, structure, tableError)) {
            assignCellText(structure.cells, out.lines);
            out.text = renderTableBlock(renderTableHtml(structure), out.lines, options);
            out.ok   = true;
            return finish();
        }
    }

    if (regions.empty()) {
        out.text = renderText(out.lines, options);
        out.ok   = true;
        return finish();
    }

    // 每行按中心点归到包含它的区域; 不落在任何区域里的行不丢, 单独成一个文字区域
    std::vector<TextLine> outsideLines;
    for (auto& line : out.lines) {
        OcrRegion* target = nullptr;
        for (auto& region : regions) {
            const float cx = (line.box.x1 + line.box.x2) * 0.5f;
            const float cy = (line.box.y1 + line.box.y2) * 0.5f;
            if (cx >= region.box.x1 && cx <= region.box.x2 && cy >= region.box.y1
                && cy <= region.box.y2) {
                target = &region;
                break;
            }
        }
        if (target != nullptr) {
            target->lines.push_back(line);
        } else {
            outsideLines.push_back(line);
        }
    }
    if (!outsideLines.empty()) {
        OcrRegion loose;
        loose.kind   = RegionKind::Text;
        loose.box    = outsideLines.front().box;
        for (const auto& line : outsideLines) {
            loose.box.x1 = std::min(loose.box.x1, line.box.x1);
            loose.box.y1 = std::min(loose.box.y1, line.box.y1);
            loose.box.x2 = std::max(loose.box.x2, line.box.x2);
            loose.box.y2 = std::max(loose.box.y2, line.box.y2);
        }
        loose.lines = std::move(outsideLines);
        regions.push_back(std::move(loose));
        // 后加的区域按几何位置排回阅读顺序
        orderRegions(regions);
    }
    out.regions = regions;

    // 表格结构: 对每个表格区域单独跑 SLANet_plus, 再把区域内的文字填进单元格
    if (!config.table.model.empty()) {
        for (auto& region : regions) {
            if (region.kind != RegionKind::Table) {
                continue;
            }
            if (stopIfCanceled()) {
                return finish();
            }
            const int x = std::max(0, static_cast<int>(std::floor(region.box.x1)));
            const int y = std::max(0, static_cast<int>(std::floor(region.box.y1)));
            const int w = std::max(1, static_cast<int>(std::ceil(region.box.width())));
            const int h = std::max(1, static_cast<int>(std::ceil(region.box.height())));
            TableStructure structure;
            std::string    tableError;
            // 表格识别失败不影响整页结果, 保留区域内的文字行
            if (!table_.run(cropImage(upright, x, y, w, h), structure, tableError)) {
                continue;
            }
            const float offsetX = static_cast<float>(x);
            const float offsetY = static_cast<float>(y);
            for (auto& cell : structure.cells) {
                cell.box.x1 += offsetX;
                cell.box.x2 += offsetX;
                cell.box.y1 += offsetY;
                cell.box.y2 += offsetY;
            }
            assignCellText(structure.cells, region.lines);
            region.markdown = renderTableHtml(structure);
        }
    }

    if (stopIfCanceled()) {
        return finish();
    }
    out.text = renderRegions(out.regions, options);
    out.ok   = true;
    return finish();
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
        utilxx_base::Json boxes = utilxx_base::Json::object();
        if (!outcome.regions.empty()) {
            boxes["regions"] = regionsToJson(outcome.regions);
        }
        boxes["lines"] = linesToJson(outcome.lines);
        text += "\n\n[text boxes]\n" + boxes.dump();
    }
    return text;
}

std::string ocrOutcomeToJson(const OcrOutcome& outcome) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = outcome.ok;
    if (!outcome.ok) {
        json["error"] = outcome.error;
        return json.dump();
    }
    json["text"]      = outcome.text;
    json["elapsedMs"] = outcome.elapsedMs;
    if (outcome.docAngle != 0) {
        json["docAngle"] = outcome.docAngle;
    }
    json["lines"]     = linesToJson(outcome.lines);
    if (!outcome.regions.empty()) {
        json["regions"] = regionsToJson(outcome.regions);
    }
    return json.dump();
}

} // namespace agentxx_paddle_ocr
