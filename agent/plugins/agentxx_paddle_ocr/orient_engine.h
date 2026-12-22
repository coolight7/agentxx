/// 方向分类: 文本行 (0/180 度) 与整页 (0/90/180/270 度)
///
/// 两个模型都是 PP-LCNet 分类网:
/// - 文本行: `PP-LCNet_x0_25_textline_ori`, 输入 160x80, 两类
/// - 整页:   `PP-LCNet_x1_0_doc_ori`, 输入 224x224 (先缩到短边 256 再居中裁剪), 四类
/// 分类结果用来在识别前把图片转正, 避免倒置文本被识别成乱码。
#ifndef AGENTXX_PADDLE_OCR_ORIENT_ENGINE_H
#define AGENTXX_PADDLE_OCR_ORIENT_ENGINE_H

#include "ocr_types.h"
#include "onnx_runtime.h"

#include <memory>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 分类模型种类
enum class OrientKind {
    TextLine,
    Doc,
};

class OrientEngine {
public:
    /// 换用共享的 ONNX Runtime 环境; 已有模型时不替换
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

    /// 加载模型; 路径不变时直接复用
    bool ensureModel(const std::string& path, OrientKind kind, std::string& error);

    /// 分类一张图; [classIndex] 是类别下标, [score] 是 softmax 后的置信度
    /// - [logits] 不为空时把模型的原始输出写回 (调试与测试用)
    bool classify(
        const Image&        image,
        int&                classIndex,
        float&              score,
        std::string&        error,
        std::vector<float>* logits = nullptr
    );

    void unload();

    bool loaded() const;

    const std::string& modelPath() const noexcept { return path_; }

    /// 文本行分类结果对应的顺时针旋转次数 (0 或 2)
    static int textLineRotateTimes(int classIndex);

    /// 整页分类结果对应的顺时针旋转次数 (0..3): 0 度 0 次, 90 度 1 次, 180 度 2 次, 270 度 3 次
    static int docRotateTimes(int classIndex);

private:
    OrtModel    model_;
    std::string path_;
    OrientKind  kind_ = OrientKind::TextLine;
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_ORIENT_ENGINE_H */
