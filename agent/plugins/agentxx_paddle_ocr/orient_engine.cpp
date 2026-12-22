/// 方向分类的实现
#include "orient_engine.h"

#include "image_ops.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace agentxx_paddle_ocr {

namespace {

constexpr int kTextLineWidth     = 160;
constexpr int kTextLineHeight    = 80;
constexpr int kDocSize           = 224;
constexpr int kDocResizeShortSide = 256;

/// PaddleOCR 的 NormalizeImage: 按 BGR 顺序减均值除标准差, 先乘 1/255
constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
constexpr float kStd[3]  = {0.229f, 0.224f, 0.225f};

/// 短边缩放到 [shortSide], 再居中裁剪 [cropSize] 见方 (整页方向分类的预处理)
Image resizeAndCenterCrop(const Image& image, int shortSide, int cropSize) {
    if (image.empty()) {
        return image;
    }
    const int minSide = std::min(image.width, image.height);
    if (minSide <= 0) {
        return image;
    }
    const float scale = static_cast<float>(shortSide) / static_cast<float>(minSide);
    const int   width = std::max(cropSize, static_cast<int>(std::lround(image.width * scale)));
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
    float maxValue = logits[best];
    double sum     = 0.0;
    for (float value : logits) {
        sum += std::exp(static_cast<double>(value - maxValue));
    }
    classIndex = static_cast<int>(best);
    score      = sum > 0.0
                     ? static_cast<float>(std::exp(static_cast<double>(logits[best] - maxValue)) / sum)
                     : 0.0f;
}

/// 取最大类别与置信度
/// - 导出的分类模型大多已经做过 softmax (输出相加为 1), 这种直接用;
///   仍然给出 logits 的模型才补一次 softmax
void interpretScores(const std::vector<float>& raw, int& classIndex, float& score) {
    classIndex = 0;
    score      = 0.0f;
    if (raw.empty()) {
        return;
    }
    bool   looksLikeProbability = true;
    double sum                  = 0.0;
    for (float value : raw) {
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

bool OrientEngine::ensureModel(const std::string& path, OrientKind kind, std::string& error) {
    if (path.empty()) {
        error = "orientation model path is empty";
        return false;
    }
    if (model_.loaded() && path_ == path && kind_ == kind) {
        return true;
    }
    if (!model_.load(path, error)) {
        error = "cannot load orientation model: " + error;
        return false;
    }
    path_ = path;
    kind_ = kind;
    return true;
}

void OrientEngine::useRuntime(const std::shared_ptr<OrtRuntime>& runtime) {
    model_.useRuntime(runtime);
}

void OrientEngine::unload() {
    model_.unload();
    path_.clear();
}

bool OrientEngine::loaded() const {
    return model_.loaded();
}

int OrientEngine::textLineRotateTimes(int classIndex) {
    // 两类: 0 表示正向, 1 表示倒置 180 度
    return classIndex == 1 ? 2 : 0;
}

int OrientEngine::docRotateTimes(int classIndex) {
    // 模型给出的是图片当前的倾斜角度 (0/90/180/270), 转正需要反方向旋回去
    return (4 - std::clamp(classIndex, 0, 3)) % 4;
}

bool OrientEngine::classify(
    const Image&        image,
    int&                classIndex,
    float&              score,
    std::string&        error,
    std::vector<float>* logits
) {
    classIndex = 0;
    score      = 0.0f;
    if (!model_.loaded()) {
        error = "orientation model is not loaded";
        return false;
    }
    if (image.empty()) {
        error = "image is empty";
        return false;
    }

    const bool doc = kind_ == OrientKind::Doc;
    const int  width  = doc ? kDocSize : kTextLineWidth;
    const int  height = doc ? kDocSize : kTextLineHeight;

    const Image prepared = doc ? resizeAndCenterCrop(image, kDocResizeShortSide, kDocSize) : image;

    OrtTensor input;
    input.shape = {1, 3, height, width};
    input.floats.resize(static_cast<size_t>(3) * height * width, 0.0f);
    toNchw(prepared, width, height, /*bgr=*/true, 1.0f / 255.0f, input.floats);
    normalizeChw(input.floats, kMean, kStd);

    std::vector<OrtTensor> outputs;
    if (!model_.run(input, outputs, error)) {
        return false;
    }
    if (outputs.empty() || outputs.front().floats.empty()) {
        error = "orientation model returned no probabilities";
        return false;
    }
    const int expected = doc ? 4 : 2;
    if (static_cast<int>(outputs.front().floats.size()) != expected) {
        error = "orientation model returned " + std::to_string(outputs.front().floats.size())
                + " values, expected " + std::to_string(expected);
        return false;
    }
    if (logits != nullptr) {
        *logits = outputs.front().floats;
    }
    interpretScores(outputs.front().floats, classIndex, score);
    return true;
}

} // namespace agentxx_paddle_ocr
