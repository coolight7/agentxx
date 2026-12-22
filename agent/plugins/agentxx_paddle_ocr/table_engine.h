/// 表格结构识别 (SLANet_plus)
///
/// 输入是一块表格区域: 按 PaddleOCR 的 ResizeTableImage 把长边缩放/放大到 488 再右下补零,
/// ImageNet 均值方差归一化后推理。输出是逐位置的类别概率与单元格框, 解码交给 table_codec。
#ifndef AGENTXX_PADDLE_OCR_TABLE_ENGINE_H
#define AGENTXX_PADDLE_OCR_TABLE_ENGINE_H

#include "ocr_types.h"
#include "onnx_runtime.h"
#include "table_codec.h"

#include <memory>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

class TableEngine {
public:
    /// 换用共享的 ONNX Runtime 环境; 已有模型时不替换
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

    /// 加载模型与同目录 inference.yml 里的结构字典
    bool ensureModel(const std::string& path, std::string& error);

    /// 识别一块表格区域; 单元格坐标是这块图的像素坐标
    bool run(const Image& tableImage, TableStructure& structure, std::string& error);

    void unload();

    bool loaded() const;

    const std::string& modelPath() const noexcept { return path_; }

private:
    OrtModel                 model_;
    std::string              path_;
    std::vector<std::string> dict_;
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_TABLE_ENGINE_H */
