/// 版面检测 (PP-DocLayout_plus-L, DETR): 区域类型与位置
///
/// 输入固定 800×800, 模型还会读 `im_shape` 与 `scale_factor` 两个辅助输入。
/// 输出是若干候选框 (分数 + 类别 + 归一化/像素坐标), 这里按阈值过滤后换算回原图。
#ifndef AGENTXX_PADDLE_OCR_LAYOUT_ENGINE_H
#define AGENTXX_PADDLE_OCR_LAYOUT_ENGINE_H

#include "ocr_config.h"
#include "ocr_types.h"
#include "onnx_runtime.h"

#include <memory>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

class LayoutEngine {
public:
    /// 换用共享的 ONNX Runtime 环境; 已有模型时不替换
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

    /// 按需加载模型 (路径不变时复用)
    bool ensureModel(const OcrConfig& config, const std::string& modelDir, std::string& error);

    /// 检测区域; 结果坐标是原图像素坐标, order 已按阅读顺序填好
    bool detect(
        const Image&             image,
        const OcrConfig&         config,
        std::vector<OcrRegion>&  regions,
        std::string&             error
    );

    bool loaded() const;
    void unload();

private:
    OrtModel    model_;
    std::string path_;
    /// 输出下标: 框、分数、类别 (没找到时为 -1)
    int boxIndex_    = -1;
    int packedIndex_ = -1;
    int scoreIndex_  = -1;
    int labelIndex_  = -1;
};

/// 把版面标签转成区域类型; 不认识的标签按普通文字处理
RegionKind layoutKindFromLabel(std::string_view label);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_LAYOUT_ENGINE_H */
