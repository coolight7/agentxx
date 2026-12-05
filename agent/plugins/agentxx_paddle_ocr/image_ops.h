/// 图片变换: 缩放、裁剪、旋转、转到模型输入张量
///
/// 插件的各个引擎 (检测、识别、版面、表格、公式、去扭曲) 共用这里的实现,
/// 避免每个模型各写一份坐标与通道顺序的处理。
#ifndef AGENTXX_PADDLE_OCR_IMAGE_OPS_H
#define AGENTXX_PADDLE_OCR_IMAGE_OPS_H

#include "ocr_types.h"

#include <cstdint>
#include <vector>

namespace agentxx_paddle_ocr {

/// 双线性缩放到指定尺寸 (宽高必须大于 0)
Image resizeBilinear(const Image& image, int width, int height);

/// 裁剪; 越界部分按黑色补齐
Image cropImage(const Image& image, int x, int y, int width, int height);

/// 顺时针旋转 90 度的倍数 (`times` 取 0..3)
Image rotate90(const Image& image, int times);

/// 转成 NCHW 的 float 张量
/// - [bgr] 为 true 时按 B、G、R 顺序写入 (PaddleOCR 的检测/识别模型用 BGR)
/// - [scale] 是乘到像素上的系数 (1/255 表示归一化到 0..1)
void toNchw(
    const Image&         image,
    int                  width,
    int                  height,
    bool                 bgr,
    float                scale,
    std::vector<float>&  out
);

/// 每个通道减均值再除以标准差 (顺序与 [bgr] 对应)
void normalizeChw(
    std::vector<float>&  data,
    const float          mean[3],
    const float          std[3]
);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_IMAGE_OPS_H */
