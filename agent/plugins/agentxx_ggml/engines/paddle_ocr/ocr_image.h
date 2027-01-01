/// OCR 用到的图片操作：解码、缩放、裁剪、旋转与转成模型输入
///
/// 与旧插件 `agentxx_paddle_ocr` 的 image_io / image_ops 相同，供各个阶段共用，
/// 避免每个模型各写一份坐标与通道顺序的处理。
#pragma once

#include "ocr_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

/// 从内存字节解码图片（PNG / JPEG / BMP / WebP / GIF 等 stb_image 支持的格式）
/// - 解码结果统一为 RGB 三通道
bool decodeImage(const uint8_t* data, size_t size, Image& out, std::string& error);

/// 从文件读取并解码图片
bool loadImageFile(const std::string& path, Image& out, std::string& error);

/// 双线性缩放到指定尺寸（宽高必须大于 0）
Image resizeBilinear(const Image& image, int width, int height);

/// 裁剪；越界部分按黑色补齐
Image cropImage(const Image& image, int x, int y, int width, int height);

/// 顺时针旋转 90 度的倍数（`times` 取 0..3）
Image rotate90(const Image& image, int times);

/// 转成 NCHW 的 float 张量
/// - `bgr` 为 true 时按 B、G、R 顺序写入（PaddleOCR 的检测 / 识别模型用 BGR）
/// - `scale` 是乘到像素上的系数（1/255 表示归一化到 0..1）
void toNchw(
    const Image&        image,
    int                 width,
    int                 height,
    bool                bgr,
    float               scale,
    std::vector<float>& out
);

/// 每个通道减均值再除以标准差（顺序与 `bgr` 对应）
void normalizeChw(std::vector<float>& data, const float mean[3], const float std[3]);

} // namespace agentxx_ggml::ocr
