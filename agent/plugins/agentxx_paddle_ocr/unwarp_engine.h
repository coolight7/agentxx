/// 文档去扭曲 (UVDoc)
///
/// 模型输入是原图 (BGR, 0..1 归一化, 不缩放), 输出与输入同尺寸的去扭曲图片
/// (也是 BGR, 0..1)。PaddleX 的 DocTrPostProcess 把它乘 255、换成 RGB 后直接使用,
/// 所以这里也按"直接替换图片"的方式接进流水线。
#ifndef AGENTXX_PADDLE_OCR_UNWARP_ENGINE_H
#define AGENTXX_PADDLE_OCR_UNWARP_ENGINE_H

#include "ocr_types.h"
#include "onnx_runtime.h"

#include <memory>
#include <string>

namespace agentxx_paddle_ocr {

class UnwarpEngine {
public:
    /// 换用共享的 ONNX Runtime 环境; 已有模型时不替换
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

    /// 加载模型; 路径不变时直接复用
    bool ensureModel(const std::string& path, std::string& error);

    /// 去扭曲; 结果按原图长边限制在 [maxSide] 以内 (太大时先缩小再跑, 省时间)
    bool unwarp(const Image& image, int maxSide, Image& result, std::string& error);

    void unload();

    bool loaded() const;

    const std::string& modelPath() const noexcept { return path_; }

private:
    OrtModel    model_;
    std::string path_;
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_UNWARP_ENGINE_H */
