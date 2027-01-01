/// 版面检测模型的实现
#include "ocr_layout_model.h"

#include "ocr_image.h"

#include <algorithm>
#include <cmath>

namespace agentxx_ggml::ocr {

namespace {

constexpr int kInputSide = 800;

/// 由输出坐标范围决定回原图的缩放比例
void scaleFactors(float maxCoord, const Image& image, float& scaleX, float& scaleY) {
    scaleX = 1.0f;
    scaleY = 1.0f;
    if (maxCoord <= 1.5f) {
        scaleX = static_cast<float>(image.width);
        scaleY = static_cast<float>(image.height);
    } else if (maxCoord <= static_cast<float>(kInputSide) * 1.2f) {
        scaleX = static_cast<float>(image.width) / static_cast<float>(kInputSide);
        scaleY = static_cast<float>(image.height) / static_cast<float>(kInputSide);
    }
}

/// 按原始坐标加一个候选区域：分数不够、标签不认识或框太小时跳过
void pushRegion(
    std::vector<OcrRegion>& regions,
    int                     label,
    float                   score,
    float                   x1,
    float                   y1,
    float                   x2,
    float                   y2,
    float                   scaleX,
    float                   scaleY,
    const Image&            image,
    float                   threshold,
    const std::vector<std::string>& labels
) {
    if (score < threshold || label < 0 || label >= static_cast<int>(labels.size())) {
        return;
    }
    OcrRegion region;
    region.box.x1 = std::clamp(x1 * scaleX, 0.0f, static_cast<float>(image.width));
    region.box.y1 = std::clamp(y1 * scaleY, 0.0f, static_cast<float>(image.height));
    region.box.x2 = std::clamp(x2 * scaleX, 0.0f, static_cast<float>(image.width));
    region.box.y2 = std::clamp(y2 * scaleY, 0.0f, static_cast<float>(image.height));
    if (region.box.width() < 8.0f || region.box.height() < 8.0f) {
        return;
    }
    region.score = score;
    region.kind  = layoutKindFromLabel(labels[static_cast<size_t>(label)]);
    regions.push_back(std::move(region));
}

} // namespace

RegionKind layoutKindFromLabel(std::string_view label) {
    if (label == "doc_title") {
        return RegionKind::DocTitle;
    }
    if (label == "paragraph_title") {
        return RegionKind::ParagraphTitle;
    }
    if (label == "figure_title") {
        return RegionKind::FigureTitle;
    }
    if (label == "table") {
        return RegionKind::Table;
    }
    if (label == "formula") {
        return RegionKind::Formula;
    }
    if (label == "image" || label == "chart" || label == "seal") {
        return RegionKind::Figure;
    }
    if (label == "header") {
        return RegionKind::Header;
    }
    if (label == "footer") {
        return RegionKind::Footer;
    }
    return RegionKind::Text;
}

void orderRegions(std::vector<OcrRegion>& regions) {
    if (regions.empty()) {
        return;
    }
    std::stable_sort(
        regions.begin(),
        regions.end(),
        [](const OcrRegion& left, const OcrRegion& right) {
            const float overlap = std::min(left.box.y2, right.box.y2)
                                  - std::max(left.box.y1, right.box.y1);
            const float smaller = std::min(left.box.height(), right.box.height());
            // 纵向重叠超过一半当作同一行，同一行内先左后右
            if (smaller > 0.0f && overlap > smaller * 0.5f) {
                return left.box.x1 < right.box.x1;
            }
            return left.box.y1 < right.box.y1;
        }
    );
    for (size_t i = 0; i < regions.size(); ++i) {
        regions[i].order = static_cast<int>(i);
    }
}

bool LayoutModel::load(
    const std::string& path,
    const std::string& device,
    int                threads,
    std::string&       error
) {
    if (path.empty()) {
        error = "layout model path is empty";
        return false;
    }
    if (!model_.load(path, device, threads, error)) {
        error = "cannot load layout model: " + error;
        return false;
    }
    labels_ = model_.labels();
    if (labels_.empty()) {
        error = "layout model has no label list";
        return false;
    }
    loaded_ = true;
    return true;
}

bool LayoutModel::loaded() const noexcept {
    return loaded_ && model_.loaded();
}

void LayoutModel::unload() {
    model_.unload();
    loaded_ = false;
    labels_.clear();
}

bool LayoutModel::detect(
    const Image&            image,
    float                   threshold,
    std::vector<OcrRegion>& regions,
    std::string&            error
) {
    regions.clear();
    if (!loaded()) {
        error = "layout model is not loaded";
        return false;
    }
    if (image.empty()) {
        error = "image is empty";
        return false;
    }

    // 预置输入：800×800 的整页缩放图（PaddleOCR 的版面预处理不做等比留白）
    std::vector<float> pixels;
    toNchw(image, kInputSide, kInputSide, /*bgr=*/true, 1.0f / 255.0f, pixels);

    const Program& program = model_.program();
    std::vector<GraphInput> inputs;
    inputs.reserve(program.inputs.size());
    for (const auto& decl : program.inputs) {
        GraphInput input;
        input.name = decl.name;
        if (decl.name == "image") {
            input.shape  = {1, 3, kInputSide, kInputSide};
            input.floats = pixels;
        } else if (decl.name == "im_shape") {
            input.shape  = {1, 2};
            input.floats = {static_cast<float>(kInputSide), static_cast<float>(kInputSide)};
        } else if (decl.name == "scale_factor") {
            input.shape  = {1, 2};
            input.floats = {1.0f, 1.0f};
        } else {
            error = "layout model has an unexpected input: " + decl.name;
            return false;
        }
        inputs.push_back(std::move(input));
    }

    std::vector<GraphOutput> outputs;
    if (!model_.run(inputs, outputs, error)) {
        return false;
    }
    if (outputs.empty()) {
        error = "layout model returned no output";
        return false;
    }
    const GraphOutput& packed = outputs.front();
    if (packed.shape.size() != 2 || packed.shape[1] != 6) {
        error = "layout model output is not a [N, 6] table";
        return false;
    }
    const size_t rows = static_cast<size_t>(packed.shape[0]);
    if (packed.floats.size() < rows * 6) {
        error = "layout model output is smaller than its shape";
        return false;
    }

    const float limit   = std::clamp(threshold, 0.05f, 0.95f);
    float       maxCoord = 0.0f;
    for (size_t i = 0; i < rows; ++i) {
        for (int c = 2; c < 6; ++c) {
            maxCoord = std::max(maxCoord, std::fabs(packed.floats[i * 6 + static_cast<size_t>(c)]));
        }
    }
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    scaleFactors(maxCoord, image, scaleX, scaleY);

    for (size_t i = 0; i < rows; ++i) {
        const float* row = packed.floats.data() + i * 6;
        pushRegion(
            regions,
            static_cast<int>(std::lround(row[0])),
            row[1],
            row[2],
            row[3],
            row[4],
            row[5],
            scaleX,
            scaleY,
            image,
            limit,
            labels_
        );
    }
    orderRegions(regions);
    return true;
}

} // namespace agentxx_ggml::ocr
