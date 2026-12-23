/// 表格结构识别的实现
#include "table_engine.h"

#include "image_ops.h"
#include "model_yaml.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace agentxx_paddle_ocr {

namespace {

constexpr int   kTableSize = 488;
constexpr float kMean[3]   = {0.485f, 0.456f, 0.406f};
constexpr float kStd[3]    = {0.229f, 0.224f, 0.225f};

std::filesystem::path toPath(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

/// 读模型同目录的 inference.yml 文本; 读不到返回空串
std::string readSiblingYaml(const std::string& modelPath) {
    const auto          file = toPath(modelPath).parent_path() / std::filesystem::path("inference.yml");
    std::ifstream       in(file, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}

/// 把区域缩放到长边 488 并补零到 488x488 (与 PaddleOCR 的 ResizeTableImage/PaddingTableImage 一致)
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

bool TableEngine::ensureModel(const std::string& path, std::string& error) {
    if (path.empty()) {
        error = "table model path is empty";
        return false;
    }
    if (model_.loaded() && path_ == path && !dict_.empty()) {
        return true;
    }
    // 先把 inference.yml 校验完再加载模型: 字典缺失时不留下半个已加载状态
    const std::string yml = readSiblingYaml(path);
    if (yml.empty()) {
        error = "table model needs inference.yml next to " + path;
        return false;
    }
    std::vector<std::string> chars;
    bool                     mergeNoSpan = true;
    if (!readCharacterDictAndFlag(
            yml,
            chars,
            "merge_no_span_structure",
            mergeNoSpan,
            error
        )) {
        return false;
    }
    std::vector<std::string> dict = buildTableDict(std::move(chars), mergeNoSpan);
    if (!model_.load(path, error)) {
        error = "cannot load table model: " + error;
        return false;
    }
    dict_ = std::move(dict);
    path_ = path;
    return true;
}

void TableEngine::useRuntime(const std::shared_ptr<OrtRuntime>& runtime) {
    model_.useRuntime(runtime);
}

void TableEngine::unload() {
    model_.unload();
    path_.clear();
    dict_.clear();
}

bool TableEngine::loaded() const {
    return model_.loaded() && !dict_.empty();
}

bool TableEngine::run(const Image& tableImage, TableStructure& structure, std::string& error) {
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

    OrtTensor input;
    input.shape = {1, 3, kTableSize, kTableSize};
    input.floats.assign(static_cast<size_t>(3) * kTableSize * kTableSize, 0.0f);
    toNchw(canvas, kTableSize, kTableSize, /*bgr=*/true, 1.0f / 255.0f, input.floats);
    normalizeChw(input.floats, kMean, kStd);

    std::vector<OrtTensor> outputs;
    if (!model_.run(input, outputs, error)) {
        return false;
    }

    const std::vector<float>* boxData  = nullptr;
    const std::vector<float>* probData = nullptr;
    int                       tokens   = 0;
    for (const auto& output : outputs) {
        if (output.shape.size() != 3 || output.floats.empty()) {
            continue;
        }
        const int last = static_cast<int>(output.shape.back());
        if (last == 8 && (tokens == 0 || static_cast<int>(output.shape[1]) > tokens)) {
            boxData = &output.floats;
        } else if (last == static_cast<int>(dict_.size())) {
            probData = &output.floats;
            tokens   = static_cast<int>(output.shape[1]);
        }
    }
    if (boxData == nullptr || probData == nullptr || tokens <= 0) {
        error = "table model returned an unexpected output shape";
        return false;
    }
    const float scale = static_cast<float>(std::max(tableImage.width, tableImage.height));
    structure         = decodeTableStructure(
        *probData,
        tokens,
        static_cast<int>(dict_.size()),
        dict_,
        *boxData,
        scale
    );
    if (structure.tokens.empty()) {
        error = "table structure is empty";
        return false;
    }
    return true;
}

} // namespace agentxx_paddle_ocr
