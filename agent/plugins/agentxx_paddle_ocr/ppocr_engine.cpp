/// PP-OCRv6 检测 + 识别流水线的实现
///
/// 流程与 PaddleOCR 的 C++ 部署一致:
/// 检测 (等比例缩放 + 均值方差归一化 → DB 概率图 → 二值化与连通域 → 框外扩)
/// → 按框裁剪并缩放到高 48 → 识别 (CTC 解码 → 查字典)。
#include "ppocr_engine.h"

#include "image_ops.h"
#include "model_yaml.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

namespace {

constexpr int   kDetStride        = 32;
constexpr int   kRecHeight        = 48;
constexpr int   kDetMinSide       = 640; // 小图放大到这个长边再检测
constexpr float kDetMaxUpscale    = 3.0f;
constexpr int   kMaxBoxes         = 3000;
constexpr int   kMinBoxSide       = 3;

/// 双线性缩放: 输出 BGR 顺序的归一化检测输入 (mean/std 与 PaddleOCR 一致)
void resizeToDetInput(
    const Image&       image,
    int                dstWidth,
    int                dstHeight,
    std::vector<float>& out
) {
    static constexpr float kMean[3] = {0.485f, 0.456f, 0.406f};
    static constexpr float kStd[3]  = {0.229f, 0.224f, 0.225f};
    out.assign(static_cast<size_t>(3) * dstWidth * dstHeight, 0.0f);
    const float scaleX = static_cast<float>(image.width) / static_cast<float>(dstWidth);
    const float scaleY = static_cast<float>(image.height) / static_cast<float>(dstHeight);
    const size_t plane = static_cast<size_t>(dstWidth) * dstHeight;
    for (int y = 0; y < dstHeight; ++y) {
        const float srcY = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        int         y0   = static_cast<int>(std::floor(srcY));
        float       fy   = srcY - static_cast<float>(y0);
        int         y1   = y0 + 1;
        if (y0 < 0) {
            y0 = 0;
            fy = 0;
        }
        if (y1 >= image.height) {
            y1 = image.height - 1;
        }
        for (int x = 0; x < dstWidth; ++x) {
            const float srcX = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            int         x0   = static_cast<int>(std::floor(srcX));
            float       fx   = srcX - static_cast<float>(x0);
            int         x1   = x0 + 1;
            if (x0 < 0) {
                x0 = 0;
                fx = 0;
            }
            if (x1 >= image.width) {
                x1 = image.width - 1;
            }
            uint8_t r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            image.pixelAt(x0, y0, r00, g00, b00);
            image.pixelAt(x1, y0, r10, g10, b10);
            image.pixelAt(x0, y1, r01, g01, b01);
            image.pixelAt(x1, y1, r11, g11, b11);
            const float w00 = (1 - fx) * (1 - fy);
            const float w10 = fx * (1 - fy);
            const float w01 = (1 - fx) * fy;
            const float w11 = fx * fy;
            const float rgb[3] = {
                r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11,
                g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11,
                b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11,
            };
            // PaddleOCR 的 DecodeImage 用 BGR, NormalizeImage 按 BGR 顺序减均值
            const float bgr[3] = {rgb[2], rgb[1], rgb[0]};
            const size_t index = static_cast<size_t>(y) * dstWidth + x;
            for (int c = 0; c < 3; ++c) {
                out[static_cast<size_t>(c) * plane + index]
                    = (bgr[c] / 255.0f - kMean[c]) / kStd[c];
            }
        }
    }
}

/// 把一行裁剪图缩放到识别输入 (高 48, 宽度为 [targetWidth]), 右侧补 0 到 [dstWidth]
void fillRecInput(
    const Image&        crop,
    int                 targetWidth,
    int                 dstWidth,
    int                 batchIndex,
    int                 batchCount,
    std::vector<float>& out
) {
    const int srcWidth  = std::max(1, crop.width);
    const int srcHeight = std::max(1, crop.height);
    const int width     = std::clamp(targetWidth, 1, std::max(1, dstWidth));
    const size_t sampleStride = static_cast<size_t>(3) * kRecHeight * dstWidth;
    const size_t batchStride  = sampleStride * static_cast<size_t>(batchCount);
    if (out.size() < batchStride * static_cast<size_t>(batchIndex + 1)) {
        out.resize(batchStride * static_cast<size_t>(batchIndex + 1), 0.0f);
    }
    float* base = out.data() + batchStride * static_cast<size_t>(batchIndex);
    // 右侧补齐保持 0 (PaddleOCR 的 resize_norm_img 就是这么做的), 不复制边缘像素
    std::fill(base, base + sampleStride, 0.0f);

    const float  scaleX = static_cast<float>(srcWidth) / static_cast<float>(width);
    const float  scaleY = static_cast<float>(srcHeight) / static_cast<float>(kRecHeight);
    const size_t plane  = static_cast<size_t>(dstWidth) * kRecHeight;
    for (int y = 0; y < kRecHeight; ++y) {
        const float srcY = (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        int         y0   = static_cast<int>(std::floor(srcY));
        float       fy   = srcY - static_cast<float>(y0);
        if (y0 < 0) {
            y0 = 0;
            fy = 0.0f;
        }
        const int y1 = std::min(srcHeight - 1, y0 + 1);
        for (int x = 0; x < width; ++x) {
            const float srcX = (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
            int         x0   = static_cast<int>(std::floor(srcX));
            float       fx   = srcX - static_cast<float>(x0);
            if (x0 < 0) {
                x0 = 0;
                fx = 0.0f;
            }
            const int x1 = std::min(srcWidth - 1, x0 + 1);
            uint8_t r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
            crop.pixelAt(x0, y0, r00, g00, b00);
            crop.pixelAt(x1, y0, r10, g10, b10);
            crop.pixelAt(x0, y1, r01, g01, b01);
            crop.pixelAt(x1, y1, r11, g11, b11);
            const float w00 = (1 - fx) * (1 - fy);
            const float w10 = fx * (1 - fy);
            const float w01 = (1 - fx) * fy;
            const float w11 = fx * fy;
            const float rgb[3] = {
                r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11,
                g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11,
                b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11,
            };
            const float bgr[3] = {rgb[2], rgb[1], rgb[0]};
            const size_t index = static_cast<size_t>(y) * dstWidth + x;
            for (int c = 0; c < 3; ++c) {
                base[static_cast<size_t>(c) * plane + index] = (bgr[c] / 255.0f - 0.5f) / 0.5f;
            }
        }
    }
}

/// 文本框按位置排序: 从上到下, 同一行从左到右
void sortBoxes(std::vector<TextBox>& boxes) {
    std::sort(boxes.begin(), boxes.end(), [](const TextBox& a, const TextBox& b) {
        if (std::abs(a.centerY() - b.centerY()) > 0.5f * std::min(a.height(), b.height())) {
            return a.centerY() < b.centerY();
        }
        return a.x1 < b.x1;
    });
}

} // namespace

namespace {

std::filesystem::path toPath(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

bool fileExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    std::error_code code;
    return std::filesystem::is_regular_file(toPath(path), code);
}

/// 识别模型同目录的 inference.yml (模型包里自带, 里面有字符表)
std::string yamlPathForRec(const std::string& recPath) {
    const auto file
        = toPath(recPath).parent_path() / std::filesystem::path("inference.yml");
    const std::u8string text = file.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

} // namespace

bool PpOcrEngine::loadDictionary(
    const OcrConfig&   config,
    const std::string& modelDir,
    const std::string& recPath,
    std::string&       source,
    std::string&       error
) {
    const std::string keysPath = resolvePath(modelDir, config.rec.keys);
    std::vector<std::string> chars;
    if (fileExists(keysPath)) {
        std::ifstream file(toPath(keysPath), std::ios::binary);
        if (!file) {
            error = "cannot open recognition dictionary: " + keysPath;
            return false;
        }
        std::string line;
        while (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            // 字典的每一行是一个字符 (可以是多字节 UTF-8); 空行代表空格占位, 保留为空串
            chars.push_back(line);
        }
        if (chars.empty()) {
            error = "recognition dictionary is empty: " + keysPath;
            return false;
        }
        source = keysPath;
    } else {
        // 没有 keys.txt 时直接用模型自带的 inference.yml, 不需要额外的转换脚本
        const std::string yamlPath = yamlPathForRec(recPath);
        if (!fileExists(yamlPath)) {
            error = "recognition dictionary not found: neither " + keysPath + " nor "
                    + yamlPath;
            return false;
        }
        if (!loadCharacterDictFromYamlFile(yamlPath, chars, error)) {
            return false;
        }
        source = yamlPath;
    }
    keys_             = std::move(chars);
    dictChecked_      = false;
    extraSpaceClass_  = false;
    return true;
}

void PpOcrEngine::useRuntime(const std::shared_ptr<OrtRuntime>& runtime) {
    det_.useRuntime(runtime);
    rec_.useRuntime(runtime);
    cls_.useRuntime(runtime);
}

bool PpOcrEngine::loaded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return det_.loaded() && rec_.loaded() && !keys_.empty();
}
bool PpOcrEngine::ensureModels(
    const OcrConfig&   config,
    const std::string& modelDir,
    std::string&       error
) {
    if (modelDir.empty()) {
        error = "model_dir is not configured: set plugin args ppocr.dir to the folder that "
                "contains ppocr_v6/ (and the optional layout/)";
        return false;
    }
    const std::string detPath = resolvePath(modelDir, config.det.model);
    const std::string recPath = resolvePath(modelDir, config.rec.model);

    // 字典优先用 keys.txt; 没有就用识别模型同目录的 inference.yml
    const std::string keysPath   = resolvePath(modelDir, config.rec.keys);
    const std::string dictSource = fileExists(keysPath) ? keysPath : yamlPathForRec(recPath);

    const bool detReady  = det_.loaded() && loadedDetPath_ == detPath;
    const bool recReady  = rec_.loaded() && loadedRecPath_ == recPath;
    const bool dictReady = !keys_.empty() && loadedDictSource_ == dictSource;
    if (detReady && recReady && dictReady) {
        return true;
    }
    if (!detReady) {
        if (!det_.load(detPath, error)) {
            error = "cannot load detection model: " + error;
            return false;
        }
        loadedDetPath_ = detPath;
    }
    if (!recReady) {
        if (!rec_.load(recPath, error)) {
            error = "cannot load recognition model: " + error;
            return false;
        }
        loadedRecPath_ = recPath;
        // 换了识别模型: 类别数要重新跟字典核对
        dictChecked_ = false;
    }
    if (!dictReady) {
        std::string source;
        if (!loadDictionary(config, modelDir, recPath, source, error)) {
            return false;
        }
        loadedDictSource_ = source;
    }

    // 文本行方向分类是可选阶段: 没配路径就跳过 (已加载的同时释放)
    if (!config.cls.model.empty()) {
        const std::string clsPath = resolvePath(modelDir, config.cls.model);
        if (!(cls_.loaded() && loadedClsPath_ == clsPath)) {
            if (!cls_.ensureModel(clsPath, OrientKind::TextLine, error)) {
                return false;
            }
            loadedClsPath_ = clsPath;
        }
    } else if (cls_.loaded()) {
        cls_.unload();
        loadedClsPath_.clear();
    }
    return true;
}

bool PpOcrEngine::detect(
    const Image&          image,
    const OcrConfig&      config,
    std::vector<TextBox>& boxes,
    std::string&          error
) {
    const int limit = std::max(kDetStride * 2, config.det.limitSideLen);
    const int maxSide = std::max(image.width, image.height);
    float     scale   = 1.0f;
    if (maxSide > limit) {
        scale = static_cast<float>(limit) / static_cast<float>(maxSide);
    } else if (maxSide > 0 && maxSide < kDetMinSide) {
        scale = std::min(kDetMaxUpscale, static_cast<float>(kDetMinSide) / static_cast<float>(maxSide));
    }
    auto roundUp = [](float value) {
        const int rounded = static_cast<int>(std::lround(value / kDetStride)) * kDetStride;
        return std::max(kDetStride, rounded);
    };
    const int dstWidth  = roundUp(static_cast<float>(image.width) * scale);
    const int dstHeight = roundUp(static_cast<float>(image.height) * scale);

    OrtTensor input;
    input.shape = {1, 3, dstHeight, dstWidth};
    resizeToDetInput(image, dstWidth, dstHeight, input.floats);

    std::vector<OrtTensor> outputs;
    if (!det_.run(input, outputs, error)) {
        return false;
    }
    if (outputs.empty() || outputs.front().shape.size() != 4) {
        error = "detection model returned an unexpected output shape";
        return false;
    }
    const auto& map = outputs.front();
    if (map.shape[0] != 1 || map.shape[1] < 1 || map.shape[2] < 1
        || map.shape[3] < 1) {
        error = "detection model output shape is not [1, c, h, w]";
        return false;
    }
    const int   mapHeight = static_cast<int>(map.shape[2]);
    const int   mapWidth  = static_cast<int>(map.shape[3]);
    const size_t pixels   = static_cast<size_t>(mapHeight) * mapWidth;
    if (map.floats.size() < pixels) {
        error = "detection model output is smaller than its shape";
        return false;
    }

    const float thresh   = std::clamp(config.det.thresh, 0.01f, 0.99f);
    const float boxLimit = std::clamp(config.det.boxThresh, 0.01f, 0.99f);
    const float unclip   = std::max(0.0f, config.det.unclipRatio);

    std::vector<uint8_t> visited(pixels, 0);
    std::vector<int32_t> stack;
    stack.reserve(4096);
    const float scaleX = static_cast<float>(image.width) / static_cast<float>(mapWidth);
    const float scaleY = static_cast<float>(image.height) / static_cast<float>(mapHeight);

    for (int startY = 0; startY < mapHeight; ++startY) {
        for (int startX = 0; startX < mapWidth; ++startX) {
            const size_t startIndex = static_cast<size_t>(startY) * mapWidth + startX;
            if (visited[startIndex] != 0 || map.floats[startIndex] <= thresh) {
                continue;
            }
            // 8 邻域连通域
            stack.clear();
            stack.push_back(static_cast<int32_t>(startIndex));
            visited[startIndex] = 1;
            int   minX = startX;
            int   maxX = startX;
            int   minY = startY;
            int   maxY = startY;
            int   count = 0;
            double probSum = 0.0;
            while (!stack.empty()) {
                const int32_t index = stack.back();
                stack.pop_back();
                const int px = index % mapWidth;
                const int py = index / mapWidth;
                ++count;
                probSum += map.floats[static_cast<size_t>(index)];
                minX = std::min(minX, px);
                maxX = std::max(maxX, px);
                minY = std::min(minY, py);
                maxY = std::max(maxY, py);
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) {
                            continue;
                        }
                        const int nx = px + dx;
                        const int ny = py + dy;
                        if (nx < 0 || ny < 0 || nx >= mapWidth || ny >= mapHeight) {
                            continue;
                        }
                        const size_t ni = static_cast<size_t>(ny) * mapWidth + nx;
                        if (visited[ni] != 0 || map.floats[ni] <= thresh) {
                            continue;
                        }
                        visited[ni] = 1;
                        stack.push_back(static_cast<int32_t>(ni));
                    }
                }
            }
            if (count <= 0) {
                continue;
            }
            const float score = static_cast<float>(probSum / count);
            const int boxWidth  = maxX - minX + 1;
            const int boxHeight = maxY - minY + 1;
            if (score < boxLimit) {
                continue;
            }
            if (boxWidth < kMinBoxSide || boxHeight < kMinBoxSide) {
                continue;
            }
            // 按 PaddleOCR 的计算方式外扩: 面积 / 周长 * unclip_ratio
            const float perimeter = 2.0f * static_cast<float>(boxWidth + boxHeight);
            const float distance  = perimeter > 0.0f
                                        ? static_cast<float>(count) * unclip / perimeter
                                        : 0.0f;
            TextBox box;
            box.x1 = (static_cast<float>(minX) - distance) * scaleX;
            box.y1 = (static_cast<float>(minY) - distance) * scaleY;
            box.x2 = (static_cast<float>(maxX + 1) + distance) * scaleX;
            box.y2 = (static_cast<float>(maxY + 1) + distance) * scaleY;
            box.x1 = std::max(0.0f, box.x1);
            box.y1 = std::max(0.0f, box.y1);
            box.x2 = std::min(static_cast<float>(image.width), box.x2);
            box.y2 = std::min(static_cast<float>(image.height), box.y2);
            if (box.width() < kMinBoxSide || box.height() < kMinBoxSide) {
                continue;
            }
            boxes.push_back(box);
            if (static_cast<int>(boxes.size()) >= kMaxBoxes) {
                sortBoxes(boxes);
                return true;
            }
        }
    }
    sortBoxes(boxes);
    return true;
}

bool PpOcrEngine::recognizeBoxes(
    const Image&                image,
    const OcrConfig&            config,
    const std::vector<TextBox>& boxes,
    std::vector<TextLine>&      lines,
    std::string&                error,
    const CancelCheck&          canceled
) {
    const int batchSize = std::clamp(config.rec.batchSize, 1, 32);
    const int maxWidth  = std::clamp(config.rec.maxWidth, 32, 8192);

    for (size_t begin = 0; begin < boxes.size(); begin += static_cast<size_t>(batchSize)) {
        if (canceled && canceled()) {
            error = "canceled";
            return false;
        }
        const size_t end = std::min(boxes.size(), begin + static_cast<size_t>(batchSize));
        std::vector<Image> crops;
        crops.reserve(end - begin);
        std::vector<int> widths;
        widths.reserve(end - begin);
        for (size_t i = begin; i < end; ++i) {
            const auto& box = boxes[i];
            const int   x1  = std::max(0, static_cast<int>(std::floor(box.x1)));
            const int   y1  = std::max(0, static_cast<int>(std::floor(box.y1)));
            const int   w   = std::max(1, static_cast<int>(std::ceil(box.width())));
            const int   h   = std::max(1, static_cast<int>(std::ceil(box.height())));
            Image       crop = cropImage(image, x1, y1, w, h);
            // 文本行方向: 倒置的行先转 180 度再识别; 分类失败时按原方向继续
            if (cls_.loaded()) {
                int         classIndex = 0;
                float       score      = 0.0f;
                std::string clsError;
                if (cls_.classify(crop, classIndex, score, clsError)
                    && score >= config.cls.threshold
                    && OrientEngine::textLineRotateTimes(classIndex) == 2) {
                    crop = rotate90(crop, 2);
                }
            }
            int target = static_cast<int>(std::lround(
                static_cast<double>(crop.width) * kRecHeight
                / static_cast<double>(std::max(1, crop.height))
            ));
            target = std::clamp(target, 4, maxWidth);
            widths.push_back(target);
            crops.push_back(std::move(crop));
        }
        const int batchWidth = *std::max_element(widths.begin(), widths.end());
        const int count      = static_cast<int>(end - begin);

        OrtTensor input;
        input.shape = {count, 3, kRecHeight, batchWidth};
        input.floats.assign(
            static_cast<size_t>(count) * 3 * kRecHeight * batchWidth,
            0.0f
        );
        for (size_t i = 0; i < crops.size(); ++i) {
            fillRecInput(
                crops[i],
                widths[i],
                batchWidth,
                static_cast<int>(i),
                count,
                input.floats
            );
        }

        std::vector<OrtTensor> outputs;
        if (!rec_.run(input, outputs, error)) {
            return false;
        }
        if (outputs.empty() || outputs.front().shape.size() != 3) {
            error = "recognition model returned an unexpected output shape";
            return false;
        }
        const auto& logits  = outputs.front();
        if (logits.shape[0] != count || logits.shape[1] < 1 || logits.shape[2] < 1) {
            error = "recognition model output shape is not [batch, steps, classes]";
            return false;
        }
        const int steps   = static_cast<int>(logits.shape[1]);
        const int classes = static_cast<int>(logits.shape[2]);
        if (logits.floats.size()
            < static_cast<size_t>(count) * static_cast<size_t>(steps)
                  * static_cast<size_t>(classes)) {
            error = "recognition model output is smaller than its shape";
            return false;
        }
        if (!dictChecked_) {
            // 字典通常比模型类别少 1 (blank); 少 2 说明模型多一个空格类别
            extraSpaceClass_ = false;
            if (classes == static_cast<int>(keys_.size()) + 1) {
                dictChecked_ = true;
            } else if (classes == static_cast<int>(keys_.size()) + 2) {
                extraSpaceClass_ = true;
                dictChecked_     = true;
            } else {
                error = "recognition dictionary size (" + std::to_string(keys_.size())
                        + ") does not match model classes (" + std::to_string(classes) + ")";
                return false;
            }
        }

        for (int b = 0; b < count; ++b) {
            std::string text;
            float       scoreSum = 0;
            int         kept     = 0;
            int         previous = -1;
            const float* base = logits.floats.data()
                                + static_cast<size_t>(b) * steps * classes;
            for (int t = 0; t < steps; ++t) {
                const float* row = base + static_cast<size_t>(t) * classes;
                int          best = 0;
                float        bestValue = row[0];
                for (int c = 1; c < classes; ++c) {
                    if (row[c] > bestValue) {
                        bestValue = row[c];
                        best      = c;
                    }
                }
                if (best > 0 && best != previous) {
                    const size_t keyIndex = static_cast<size_t>(best - 1);
                    if (keyIndex < keys_.size()) {
                        text += keys_[keyIndex];
                        scoreSum += bestValue;
                        ++kept;
                    } else if (extraSpaceClass_
                               && best == static_cast<int>(keys_.size()) + 1) {
                        text += ' ';
                        scoreSum += bestValue;
                        ++kept;
                    }
                }
                previous = best;
            }
            if (!text.empty()) {
                TextLine line;
                line.text  = std::move(text);
                line.score = kept > 0 ? scoreSum / static_cast<float>(kept) : 0.0f;
                line.box   = boxes[begin + static_cast<size_t>(b)];
                lines.push_back(std::move(line));
            }
        }
    }
    return true;
}

bool PpOcrEngine::recognize(
    const Image&           image,
    const OcrConfig&       config,
    const std::string&     modelDir,
    std::vector<TextLine>& lines,
    std::string&           error,
    const CancelCheck&     canceled
) {
    lines.clear();
    if (image.empty()) {
        error = "image is empty";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ensureModels(config, modelDir, error)) {
        return false;
    }
    if (canceled && canceled()) {
        error = "canceled";
        return false;
    }
    std::vector<TextBox> boxes;
    if (!detect(image, config, boxes, error)) {
        return false;
    }
    if (boxes.empty()) {
        return true;
    }
    return recognizeBoxes(image, config, boxes, lines, error, canceled);
}

void PpOcrEngine::unload() {
    std::lock_guard<std::mutex> lock(mutex_);
    det_.unload();
    rec_.unload();
    cls_.unload();
    loadedClsPath_.clear();
    keys_.clear();
    loadedDetPath_.clear();
    loadedRecPath_.clear();
    loadedDictSource_.clear();
    dictChecked_     = false;
    extraSpaceClass_ = false;
}

} // namespace agentxx_paddle_ocr
