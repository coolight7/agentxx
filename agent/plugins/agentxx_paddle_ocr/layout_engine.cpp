/// 版面检测的实现
#include "layout_engine.h"

#include "image_ops.h"
#include "ocr_config.h"
#include "ocr_layout.h"

#include "utilxx_base/log.h"

#include "fmt/format.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace agentxx_paddle_ocr {

namespace {

/// PP-DocLayout_plus-L 的标签顺序 (与模型的 inference.yml 一致)
constexpr const char* kLabels[] = {
    "paragraph_title",
    "image",
    "text",
    "number",
    "abstract",
    "content",
    "figure_title",
    "formula",
    "table",
    "reference",
    "doc_title",
    "footnote",
    "header",
    "algorithm",
    "footer",
    "seal",
    "chart",
    "formula_number",
    "aside_text",
    "reference_content",
};
constexpr int kLabelCount = static_cast<int>(sizeof(kLabels) / sizeof(kLabels[0]));

constexpr int kInputSide = 800;

std::string lowerCase(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch));
    }
    return out;
}

bool debugEnabled() {
    const std::string value = readEnvVar("AGENTXX_PADDLE_OCR_DEBUG");
    return !value.empty() && value != "0";
}

/// 找一个形状像 [1, N, 4] 或 [N, 4] 的普通框输出
int findBoxOutput(const std::vector<OrtTensor>& outputs) {
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto& shape = outputs[i].shape;
        if (outputs[i].integral()) {
            continue;
        }
        if (shape.size() >= 2 && shape.back() == 4) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// 导出时可能把 [类别, 分数, x1, y1, x2, y2] 拼成一个 [N, 6] 张量
int findPackedOutput(const std::vector<OrtTensor>& outputs) {
    for (size_t i = 0; i < outputs.size(); ++i) {
        const auto& shape = outputs[i].shape;
        if (outputs[i].integral()) {
            continue;
        }
        if (shape.size() >= 2 && shape.back() == 6) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int findIntOutput(const std::vector<OrtTensor>& outputs, size_t count) {
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (outputs[i].integral() && outputs[i].ints.size() == count) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// 分数输出: 优先 [1, N], 其次 [1, N, C] (取每行最大)
int findScoreOutput(const std::vector<OrtTensor>& outputs, int skipIndex) {
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (static_cast<int>(i) == skipIndex || outputs[i].integral()) {
            continue;
        }
        const auto& shape = outputs[i].shape;
        if (shape.size() == 2) {
            return static_cast<int>(i);
        }
        if (shape.size() == 3 && shape[2] == 1) {
            return static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (static_cast<int>(i) == skipIndex || outputs[i].integral()) {
            continue;
        }
        if (outputs[i].shape.size() == 3) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

/// 由归一化/输入尺寸决定回原图的缩放比例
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

/// 按原始坐标加一个候选区域: 分数不够、标签不认识或框太小时跳过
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
    float                   threshold
) {
    if (score < threshold || label < 0 || label >= kLabelCount) {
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
    region.kind  = layoutKindFromLabel(kLabels[label]);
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

void LayoutEngine::useRuntime(const std::shared_ptr<OrtRuntime>& runtime) {
    model_.useRuntime(runtime);
}

bool LayoutEngine::loaded() const {
    return model_.loaded();
}

void LayoutEngine::unload() {
    model_.unload();
    path_.clear();
    boxIndex_    = -1;
    packedIndex_ = -1;
    scoreIndex_  = -1;
    labelIndex_  = -1;
}

bool LayoutEngine::ensureModel(
    const OcrConfig&   config,
    const std::string& modelDir,
    std::string&       error
) {
    if (config.layout.model.empty()) {
        return true;
    }
    const std::string path = resolvePath(modelDir, config.layout.model);
    if (path == path_ && model_.loaded()) {
        return true;
    }
    if (!model_.load(path, error)) {
        error = "cannot load layout model: " + error;
        return false;
    }
    path_        = path;
    boxIndex_    = -1;
    packedIndex_ = -1;
    scoreIndex_  = -1;
    labelIndex_  = -1;
    return true;
}

bool LayoutEngine::detect(
    const Image&            image,
    const OcrConfig&        config,
    std::vector<OcrRegion>& regions,
    std::string&            error
) {
    if (config.layout.model.empty()) {
        return true;
    }
    if (!model_.loaded()) {
        error = "layout model is not loaded";
        return false;
    }
    regions.clear();
    if (image.empty()) {
        error = "image is empty";
        return false;
    }

    // 预置输入: 800×800 的整页缩放图 (PaddleOCR 的版面预处理不做等比留白)
    OrtTensor imageTensor;
    imageTensor.shape = {1, 3, kInputSide, kInputSide};
    toNchw(image, kInputSide, kInputSide, /*bgr=*/true, 1.0f / 255.0f, imageTensor.floats);

    std::vector<OrtTensor> inputs;
    const auto&            names = model_.inputNames();
    for (size_t i = 0; i < names.size(); ++i) {
        const std::string name  = lowerCase(names[i]);
        const TensorDtype dtype = model_.inputType(i);
        if (name.find("image") != std::string::npos) {
            inputs.push_back(imageTensor);
        } else if (name.find("im_shape") != std::string::npos) {
            OrtTensor tensor;
            tensor.shape = {1, 2};
            if (dtype == TensorDtype::Int64) {
                tensor.ints = {kInputSide, kInputSide};
            } else {
                tensor.floats = {
                    static_cast<float>(kInputSide),
                    static_cast<float>(kInputSide),
                };
            }
            inputs.push_back(std::move(tensor));
        } else if (name.find("scale_factor") != std::string::npos) {
            OrtTensor tensor;
            tensor.shape = {1, 2};
            if (dtype == TensorDtype::Int64) {
                tensor.ints = {1, 1};
            } else {
                tensor.floats = {1.0f, 1.0f};
            }
            inputs.push_back(std::move(tensor));
        } else {
            error = "layout model has an unexpected input: " + names[i];
            return false;
        }
    }

    std::vector<OrtTensor> outputs;
    if (!model_.run(inputs, outputs, error)) {
        return false;
    }

    if (packedIndex_ < 0 && boxIndex_ < 0) {
        packedIndex_ = findPackedOutput(outputs);
        boxIndex_    = packedIndex_ >= 0 ? -1 : findBoxOutput(outputs);
        if (boxIndex_ >= 0) {
            scoreIndex_ = findScoreOutput(outputs, boxIndex_);
            const size_t boxes = outputs[static_cast<size_t>(boxIndex_)].elementCount() / 4;
            labelIndex_        = findIntOutput(outputs, boxes);
        }
        if (debugEnabled()) {
            const std::vector<std::string> outputNames = model_.outputNames();
            std::string                    text        = "[layout] outputs:";
            for (size_t i = 0; i < outputs.size(); ++i) {
                std::string shape;
                for (size_t d = 0; d < outputs[i].shape.size(); ++d) {
                    if (d > 0) {
                        shape += ',';
                    }
                    shape += std::to_string(outputs[i].shape[d]);
                }
                text += fmt::format(
                    "\n  [{}] {} elems={} shape=({})",
                    i,
                    i < outputNames.size() ? outputNames[i] : std::string{},
                    outputs[i].elementCount(),
                    shape
                );
            }
            text += fmt::format(
                "\n[layout] box={} packed={} score={} label={}",
                boxIndex_,
                packedIndex_,
                scoreIndex_,
                labelIndex_
            );
            XX_LOGI("{}", text);
        }
    }
    if (packedIndex_ < 0 && boxIndex_ < 0) {
        error = "layout model has no box output";
        return false;
    }

    const float threshold = std::clamp(config.layout.threshold, 0.05f, 0.95f);

    if (packedIndex_ >= 0) {
        // 导出把每个候选压成一行: [类别, 分数, x1, y1, x2, y2]
        const OrtTensor& packed = outputs[static_cast<size_t>(packedIndex_)];
        const size_t     rows   = packed.elementCount() / 6;
        float            maxCoord = 0.0f;
        for (size_t i = 0; i < rows; ++i) {
            for (int c = 2; c < 6; ++c) {
                maxCoord = std::max(maxCoord, std::fabs(packed.floats[i * 6 + c]));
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
                threshold
            );
        }
    } else {
        // 常见 DETR 导出: 框 (中心点 + 宽高) + 分数 + 类别分开给
        const OrtTensor& boxTensor = outputs[static_cast<size_t>(boxIndex_)];
        const size_t     count     = boxTensor.elementCount() / 4;
        float            maxCoord  = 0.0f;
        for (const float value : boxTensor.floats) {
            maxCoord = std::max(maxCoord, std::fabs(value));
        }
        float scaleX = 1.0f;
        float scaleY = 1.0f;
        scaleFactors(maxCoord, image, scaleX, scaleY);

        for (size_t i = 0; i < count; ++i) {
            float score = 1.0f;
            int   label = -1;
            if (scoreIndex_ >= 0) {
                const OrtTensor& tensor = outputs[static_cast<size_t>(scoreIndex_)];
                if (tensor.shape.size() == 3 && tensor.shape[2] > 1) {
                    const size_t classes = static_cast<size_t>(tensor.shape[2]);
                    const size_t base    = i * classes;
                    if (base + classes <= tensor.floats.size()) {
                        float best = -1.0f;
                        for (size_t c = 0; c < classes; ++c) {
                            const float value = tensor.floats[base + c];
                            if (value > best) {
                                best  = value;
                                label = static_cast<int>(c);
                            }
                        }
                        score = best;
                    } else {
                        score = 0.0f;
                    }
                } else if (i < tensor.floats.size()) {
                    score = tensor.floats[i];
                } else {
                    score = 0.0f;
                }
            }
            if (label < 0 && labelIndex_ >= 0) {
                const OrtTensor& tensor = outputs[static_cast<size_t>(labelIndex_)];
                if (i < tensor.ints.size()) {
                    label = static_cast<int>(tensor.ints[i]);
                }
            }
            const float* box        = boxTensor.floats.data() + i * 4;
            const float  cx         = box[0];
            const float  cy         = box[1];
            const float  halfWidth  = box[2] * 0.5f;
            const float  halfHeight = box[3] * 0.5f;
            pushRegion(
                regions,
                label,
                score,
                cx - halfWidth,
                cy - halfHeight,
                cx + halfWidth,
                cy + halfHeight,
                scaleX,
                scaleY,
                image,
                threshold
            );
        }
    }

    orderRegions(regions);
    return true;
}

} // namespace agentxx_paddle_ocr
