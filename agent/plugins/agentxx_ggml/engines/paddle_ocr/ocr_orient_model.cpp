/// 方向分类模型的实现
#include "ocr_orient_model.h"

#include "ocr_image.h"

#include <algorithm>
#include <cmath>

namespace agentxx_ggml::ocr {

namespace {

constexpr int kTextLineWidth      = 160;
constexpr int kTextLineHeight     = 80;
constexpr int kDocSize            = 224;
constexpr int kDocResizeShortSide = 256;

/// PaddleOCR 的 NormalizeImage：按 BGR 顺序减均值除标准差，先乘 1/255
constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
constexpr float kStd[3]  = {0.229f, 0.224f, 0.225f};

/// 短边缩放到 `shortSide`，再居中裁剪 `cropSize` 见方（整页方向分类的预处理）
Image resizeAndCenterCrop(const Image& image, int shortSide, int cropSize) {
    if (image.empty()) {
        return image;
    }
    const int minSide = std::min(image.width, image.height);
    if (minSide <= 0) {
        return image;
    }
    const float scale  = static_cast<float>(shortSide) / static_cast<float>(minSide);
    const int   width  = std::max(cropSize, static_cast<int>(std::lround(image.width * scale)));
    const int   height = std::max(cropSize, static_cast<int>(std::lround(image.height * scale)));
    const Image resized = resizeBilinear(image, width, height);
    return cropImage(resized, (width - cropSize) / 2, (height - cropSize) / 2, cropSize, cropSize);
}

/// 取最大类别与 softmax 置信度
void softmaxArgmax(const std::vector<float>& logits, int& classIndex, float& score) {
    classIndex = 0;
    score      = 0.0f;
    if (logits.empty()) {
        return;
    }
    size_t best = 0;
    for (size_t i = 1; i < logits.size(); ++i) {
        if (logits[i] > logits[best]) {
            best = i;
        }
    }
    float  maxValue = logits[best];
    double sum      = 0.0;
    for (const float value : logits) {
        sum += std::exp(static_cast<double>(value - maxValue));
    }
    classIndex = static_cast<int>(best);
    score      = sum > 0.0
                     ? static_cast<float>(std::exp(static_cast<double>(logits[best] - maxValue)) / sum)
                     : 0.0f;
}

/// 导出的分类模型大多已经做过 softmax，这种直接取；还在给 logits 的才补一次 softmax
void interpretScores(const std::vector<float>& raw, int& classIndex, float& score) {
    classIndex = 0;
    score      = 0.0f;
    if (raw.empty()) {
        return;
    }
    bool   looksLikeProbability = true;
    double sum                  = 0.0;
    for (const float value : raw) {
        if (value < 0.0f || value > 1.0f) {
            looksLikeProbability = false;
        }
        sum += static_cast<double>(value);
    }
    if (looksLikeProbability && std::abs(sum - 1.0) > 0.05) {
        looksLikeProbability = false;
    }
    if (!looksLikeProbability) {
        softmaxArgmax(raw, classIndex, score);
        return;
    }
    size_t best = 0;
    for (size_t i = 1; i < raw.size(); ++i) {
        if (raw[i] > raw[best]) {
            best = i;
        }
    }
    classIndex = static_cast<int>(best);
    score      = raw[best];
}

} // namespace

bool OrientModel::load(
    const std::string& path,
    bool               doc,
    const std::string& device,
    int                threads,
    std::string&       error
) {
    if (path.empty()) {
        error = "orientation model path is empty";
        return false;
    }
    if (!model_.load(path, device, threads, error)) {
        error = "cannot load orientation model: " + error;
        return false;
    }
    doc_    = doc;
    loaded_ = true;
    return true;
}

bool OrientModel::loaded() const noexcept {
    return loaded_ && model_.loaded();
}

void OrientModel::unload() {
    model_.unload();
    loaded_ = false;
}

int OrientModel::textLineRotateTimes(int classIndex) {
    // 两类：0 表示正向，1 表示倒置 180 度
    return classIndex == 1 ? 2 : 0;
}

int OrientModel::docRotateTimes(int classIndex) {
    // 模型给出的是图片当前的倾斜角度（0/90/180/270），转正需要反方向转回去
    return (4 - std::clamp(classIndex, 0, 3)) % 4;
}

bool OrientModel::classify(const Image& image, int& classIndex, float& score, std::string& error) {
    classIndex = 0;
    score      = 0.0f;
    if (!loaded()) {
        error = "orientation model is not loaded";
        return false;
    }
    if (image.empty()) {
        error = "image is empty";
        return false;
    }

    const int width  = doc_ ? kDocSize : kTextLineWidth;
    const int height = doc_ ? kDocSize : kTextLineHeight;
    const Image prepared = doc_ ? resizeAndCenterCrop(image, kDocResizeShortSide, kDocSize) : image;

    std::vector<float> input;
    toNchw(prepared, width, height, /*bgr=*/true, 1.0f / 255.0f, input);
    normalizeChw(input, kMean, kStd);

    const Program& program = model_.program();
    if (program.inputs.empty()) {
        error = "orientation model has no input";
        return false;
    }
    std::vector<GraphInput> inputs(1);
    inputs[0].name   = program.inputs.front().name;
    inputs[0].shape  = {1, 3, height, width};
    inputs[0].floats = std::move(input);

    std::vector<GraphOutput> outputs;
    if (!model_.run(inputs, outputs, error)) {
        return false;
    }
    if (outputs.empty() || outputs.front().floats.empty()) {
        error = "orientation model returned no probabilities";
        return false;
    }
    const int expected = doc_ ? 4 : 2;
    if (static_cast<int>(outputs.front().floats.size()) != expected) {
        error = "orientation model returned " + std::to_string(outputs.front().floats.size())
                + " values, expected " + std::to_string(expected);
        return false;
    }
    interpretScores(outputs.front().floats, classIndex, score);
    return true;
}

} // namespace agentxx_ggml::ocr
