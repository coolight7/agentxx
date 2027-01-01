/// paddle-ocr 流水线的实现
#include "ocr_pipeline.h"

#include "ocr_image.h"
#include "ocr_table_codec.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace agentxx_ggml::ocr {

namespace {

/// 内部区域 → 对外的区域结果
OcrRegionResult toResult(const OcrRegion& region) {
    OcrRegionResult out;
    switch (region.kind) {
        case RegionKind::DocTitle:
            out.kind = OcrRegionKind::DocTitle;
            break;
        case RegionKind::ParagraphTitle:
            out.kind = OcrRegionKind::ParagraphTitle;
            break;
        case RegionKind::FigureTitle:
            out.kind = OcrRegionKind::FigureTitle;
            break;
        case RegionKind::Table:
            out.kind = OcrRegionKind::Table;
            break;
        case RegionKind::Formula:
            out.kind = OcrRegionKind::Formula;
            break;
        case RegionKind::Figure:
            out.kind = OcrRegionKind::Figure;
            break;
        case RegionKind::Header:
            out.kind = OcrRegionKind::Header;
            break;
        case RegionKind::Footer:
            out.kind = OcrRegionKind::Footer;
            break;
        case RegionKind::Other:
            out.kind = OcrRegionKind::Other;
            break;
        case RegionKind::Text:
        default:
            out.kind = OcrRegionKind::Text;
            break;
    }
    out.score = region.score;
    out.box[0] = region.box.x1;
    out.box[1] = region.box.y1;
    out.box[2] = region.box.x2;
    out.box[3] = region.box.y2;
    out.order = region.order;
    out.lines.reserve(region.lines.size());
    for (const auto& line : region.lines) {
        OcrLine item;
        item.text  = line.text;
        item.score = line.score;
        item.box[0] = line.box.x1;
        item.box[1] = line.box.y1;
        item.box[2] = line.box.x2;
        item.box[3] = line.box.y2;
        out.lines.push_back(std::move(item));
    }
    for (const auto& cell : region.table.cells) {
        OcrTableCell item;
        item.box[0] = cell.box.x1;
        item.box[1] = cell.box.y1;
        item.box[2] = cell.box.x2;
        item.box[3] = cell.box.y2;
        item.colspan = cell.colspan;
        item.rowspan = cell.rowspan;
        item.text    = cell.text;
        out.table.cells.push_back(std::move(item));
    }
    out.table.tokens = region.table.tokens;
    return out;
}

/// 内部表格结构 → 对外的表格结构
OcrTableStructure toTableStructure(const TableStructure& structure) {
    OcrTableStructure out;
    out.tokens = structure.tokens;
    out.cells.reserve(structure.cells.size());
    for (const auto& cell : structure.cells) {
        OcrTableCell item;
        item.box[0] = cell.box.x1;
        item.box[1] = cell.box.y1;
        item.box[2] = cell.box.x2;
        item.box[3] = cell.box.y2;
        item.colspan = cell.colspan;
        item.rowspan = cell.rowspan;
        item.text    = cell.text;
        out.cells.push_back(std::move(item));
    }
    return out;
}

} // namespace

PaddleOcrModel::PaddleOcrModel(const PaddleOcrSpec& spec, std::string device, int threads)
    : spec_(spec), device_(std::move(device)), threads_(threads) {}

bool PaddleOcrModel::load(std::string& error) {
    if (!ppocr_.load(spec_, device_, threads_, error)) {
        return false;
    }
    if (!spec_.docOri.model.empty() &&
        !docOri_.load(spec_.docOri.model, /*doc=*/true, device_, threads_, error)) {
        return false;
    }
    if (!spec_.unwarp.model.empty() &&
        !unwarp_.load(spec_.unwarp.model, device_, threads_, error)) {
        return false;
    }
    if (!spec_.layout.model.empty() &&
        !layout_.load(spec_.layout.model, device_, threads_, error)) {
        return false;
    }
    if (!spec_.table.model.empty() &&
        !table_.load(spec_.table.model, device_, threads_, error)) {
        return false;
    }
    return true;
}

bool PaddleOcrModel::recognize(
    const OcrRequest&  request,
    OcrResult&         result,
    const CancelCheck& cancel,
    std::string&       error
) {
    const auto begin = std::chrono::steady_clock::now();
    result           = OcrResult{};
    auto finish      = [&result, begin]() {
        result.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - begin
        )
                               .count();
        return result.ok;
    };
    auto fail = [&](const std::string& message) {
        result.ok    = false;
        result.error = message;
        error        = message;
        return finish();
    };
    auto canceledNow   = [&cancel]() { return cancel && cancel(); };
    auto stopIfCanceled = [&]() { return canceledNow(); };

    Image image;
    if (!request.imageBytes.empty()) {
        std::string decodeError;
        if (!decodeImage(request.imageBytes.data(), request.imageBytes.size(), image, decodeError)) {
            return fail(decodeError);
        }
    } else if (!loadImageFile(request.imagePath, image, error)) {
        return fail(error);
    }
    if (image.empty()) {
        return fail("image is empty");
    }
    if (stopIfCanceled()) {
        return fail("canceled");
    }

    // 整页方向：先转正，后面的版面与识别都在转正后的图上做
    Image upright = image;
    if (docOri_.loaded()) {
        int         classIndex = 0;
        float       score      = 0.0f;
        std::string docError;
        if (!docOri_.classify(image, classIndex, score, docError)) {
            return fail(docError);
        }
        if (score >= spec_.docOriThreshold) {
            const int times = OrientModel::docRotateTimes(classIndex);
            if (times != 0) {
                upright                = rotate90(image, times);
                result.docAngle        = times * 90;
            }
        }
        if (stopIfCanceled()) {
            return fail("canceled");
        }
    }

    // 文档去扭曲：把拍歪的页面展平，后面的检测、版面与识别都用展平后的图
    if (unwarp_.loaded()) {
        Image       unwarped;
        std::string unwarpError;
        if (!unwarp_.unwarp(upright, spec_.unwarpMaxSide, unwarped, unwarpError)) {
            return fail(unwarpError);
        }
        if (!unwarped.empty()) {
            upright = std::move(unwarped);
        }
        if (stopIfCanceled()) {
            return fail("canceled");
        }
    }

    // 版面检测：先分区，再把识别出的行按位置归到区域里
    std::vector<OcrRegion> regions;
    if (layout_.loaded()) {
        std::string layoutError;
        if (!layout_.detect(upright, spec_.layoutThreshold, regions, layoutError)) {
            return fail(layoutError);
        }
        if (stopIfCanceled()) {
            return fail("canceled");
        }
    }

    std::vector<TextLine> lines;
    if (!ppocr_.recognize(upright, lines, cancel, error)) {
        return fail(error);
    }
    for (const auto& line : lines) {
        OcrLine item;
        item.text   = line.text;
        item.score  = line.score;
        item.box[0] = line.box.x1;
        item.box[1] = line.box.y1;
        item.box[2] = line.box.x2;
        item.box[3] = line.box.y2;
        result.lines.push_back(std::move(item));
    }

    // 没有版面结果时，配了表格模型就把整张图当成一块表格
    if (regions.empty() && table_.loaded() && !lines.empty()) {
        if (stopIfCanceled()) {
            return fail("canceled");
        }
        TableStructure structure;
        std::string    tableError;
        if (table_.run(upright, structure, tableError)) {
            assignCellText(structure.cells, lines);
            result.table = toTableStructure(structure);
            result.ok    = true;
            return finish();
        }
    }

    if (regions.empty()) {
        result.ok = true;
        return finish();
    }

    // 每行按中心点归到包含它的区域；不落在任何区域里的行不丢，单独成一个文字区域
    std::vector<TextLine> outsideLines;
    for (const auto& line : lines) {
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
        loose.kind = RegionKind::Text;
        loose.box  = outsideLines.front().box;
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

    // 表格结构：对每个表格区域单独跑，再把区域内的文字填进单元格
    if (table_.loaded()) {
        for (auto& region : regions) {
            if (region.kind != RegionKind::Table) {
                continue;
            }
            if (stopIfCanceled()) {
                return fail("canceled");
            }
            const int x = std::max(0, static_cast<int>(std::floor(region.box.x1)));
            const int y = std::max(0, static_cast<int>(std::floor(region.box.y1)));
            const int w = std::max(1, static_cast<int>(std::ceil(region.box.width())));
            const int h = std::max(1, static_cast<int>(std::ceil(region.box.height())));
            TableStructure structure;
            std::string    tableError;
            // 表格识别失败不影响整页结果，保留区域内的文字行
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
            region.table = std::move(structure);
        }
    }

    if (stopIfCanceled()) {
        return fail("canceled");
    }
    result.regions.reserve(regions.size());
    for (const auto& region : regions) {
        result.regions.push_back(toResult(region));
    }
    result.ok = true;
    return finish();
}

std::unique_ptr<OcrModel> loadPaddleOcrModel(
    const ModelSpec&   spec,
    const std::string& device,
    int                threads,
    std::string&       error
) {
    auto model = std::make_unique<PaddleOcrModel>(spec.ocr, device, threads);
    if (!model->load(error)) {
        return nullptr;
    }
    return model;
}

} // namespace agentxx_ggml::ocr
