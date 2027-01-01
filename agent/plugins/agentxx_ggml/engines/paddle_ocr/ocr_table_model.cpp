/// 表格结构模型的实现
#include "ocr_table_model.h"

#include "ocr_image.h"
#include "ocr_table_codec.h"

#include <algorithm>
#include <cmath>

namespace agentxx_ggml::ocr {

namespace {

constexpr int   kTableSize = 488;
constexpr float kMean[3]   = {0.485f, 0.456f, 0.406f};
constexpr float kStd[3]    = {0.229f, 0.224f, 0.225f};

/// 把区域缩放到长边 488 并补零到 488×488（与 PaddleOCR 的 ResizeTableImage / PaddingTableImage 一致）
Image makeTableInput(const Image& image) {
    if (image.empty()) {
        return {};
    }
    const int   longest = std::max(image.width, image.height);
    const float ratio   = static_cast<float>(kTableSize) / static_cast<float>(longest);
    const int   width   = std::max(1, static_cast<int>(image.width * ratio));
    const int   height  = std::max(1, static_cast<int>(image.height * ratio));
    const Image resized = resizeBilinear(image, width, height);

    Image canvas;
    canvas.width  = kTableSize;
    canvas.height = kTableSize;
    canvas.rgb.assign(static_cast<size_t>(kTableSize) * kTableSize * 3, 0);
    for (int y = 0; y < height && y < kTableSize; ++y) {
        const size_t srcRow = static_cast<size_t>(y) * width * 3;
        const size_t dstRow = static_cast<size_t>(y) * kTableSize * 3;
        std::copy_n(
            resized.rgb.begin() + static_cast<std::ptrdiff_t>(srcRow),
            static_cast<size_t>(std::min(width, kTableSize)) * 3,
            canvas.rgb.begin() + static_cast<std::ptrdiff_t>(dstRow)
        );
    }
    return canvas;
}

} // namespace

bool TableModel::load(
    const std::string& path,
    const std::string& device,
    int                threads,
    std::string&       error
) {
    if (path.empty()) {
        error = "table model path is empty";
        return false;
    }
    if (!model_.load(path, device, threads, error)) {
        error = "cannot load table model: " + error;
        return false;
    }
    dict_ = model_.tableDict();
    if (dict_.empty()) {
        error = "table model has no structure dictionary";
        return false;
    }
    loaded_ = true;
    return true;
}

bool TableModel::loaded() const noexcept {
    return loaded_ && model_.loaded();
}

void TableModel::unload() {
    model_.unload();
    loaded_ = false;
    dict_.clear();
}

bool TableModel::run(const Image& tableImage, TableStructure& structure, std::string& error) {
    structure = {};
    if (!loaded()) {
        error = "table model is not loaded";
        return false;
    }
    if (tableImage.empty()) {
        error = "table image is empty";
        return false;
    }
    const Image canvas = makeTableInput(tableImage);
    if (canvas.empty()) {
        error = "cannot prepare the table input";
        return false;
    }

    std::vector<float> input;
    toNchw(canvas, kTableSize, kTableSize, /*bgr=*/true, 1.0f / 255.0f, input);
    normalizeChw(input, kMean, kStd);

    const Program& program = model_.program();
    if (program.inputs.empty()) {
        error = "table model has no input";
        return false;
    }
    std::vector<GraphInput> inputs(1);
    inputs[0].name   = program.inputs.front().name;
    inputs[0].shape  = {1, 3, kTableSize, kTableSize};
    inputs[0].floats = std::move(input);

    std::vector<GraphOutput> outputs;
    if (!model_.run(inputs, outputs, error)) {
        return false;
    }

    const std::vector<float>* boxData  = nullptr;
    const std::vector<float>* probData = nullptr;
    int                       tokens   = 0;
    int                       classes  = 0;
    for (const auto& output : outputs) {
        if (output.shape.size() != 3 || output.floats.empty()) {
            continue;
        }
        const int last = static_cast<int>(output.shape.back());
        if (last == 8) {
            boxData = &output.floats;
        } else {
            probData = &output.floats;
            tokens   = static_cast<int>(output.shape[1]);
            classes  = last;
        }
    }
    if (boxData == nullptr || probData == nullptr || tokens <= 0 || classes <= 0) {
        error = "table model returned an unexpected output shape";
        return false;
    }
    const float scale = static_cast<float>(std::max(tableImage.width, tableImage.height));
    structure = decodeTableStructure(*probData, tokens, classes, dict_, *boxData, scale);
    if (structure.tokens.empty()) {
        error = "table structure is empty";
        return false;
    }
    return true;
}

} // namespace agentxx_ggml::ocr
