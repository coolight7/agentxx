/// PP-OCRv6 检测 + 识别流水线 (ONNX Runtime)
#ifndef AGENTXX_PADDLE_OCR_PPOCR_ENGINE_H
#define AGENTXX_PADDLE_OCR_PPOCR_ENGINE_H

#include "ocr_config.h"
#include "ocr_types.h"
#include "onnx_runtime.h"
#include "orient_engine.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 中途取消的检查: 返回 true 表示调用方已经取消
using CancelCheck = std::function<bool()>;

/// PP-OCRv6 引擎
///
/// 模型在第一次识别时加载, 之后复用; 配置里的模型路径变化时会重新加载。
/// 同一个实例允许被多个工作线程调用, 内部串行执行。
class PpOcrEngine {
public:
    PpOcrEngine() = default;

    /// 换用共享的 ONNX Runtime 环境; 已有模型时不替换
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

    /// 识别一张图片
    /// - [modelDir] 已经解析好的模型根目录
    /// - 成功时把每行文字与框写入 [lines]
    bool recognize(
        const Image&                   image,
        const OcrConfig&               config,
        const std::string&             modelDir,
        std::vector<TextLine>&         lines,
        std::string&                   error,
        const CancelCheck&             canceled = {}
    );

    /// 释放已加载的模型
    void unload();

    /// 按需加载模型与字典 (配置里的路径不变时直接复用)
    bool ensureModels(const OcrConfig& config, const std::string& modelDir, std::string& error);

    /// 是否有模型已加载
    bool loaded() const;

private:
    /// 检测文本行; 结果坐标是原图像素坐标
    bool detect(
        const Image&       image,
        const OcrConfig&   config,
        std::vector<TextBox>& boxes,
        std::string&       error
    );

    /// 逐批识别框内文字
    bool recognizeBoxes(
        const Image&           image,
        const OcrConfig&       config,
        const std::vector<TextBox>& boxes,
        std::vector<TextLine>& lines,
        std::string&           error,
        const CancelCheck&     canceled
    );

    /// 读识别字典
    /// - 有 keys.txt 时按行读 (每行一个字符); 没有时读同目录 inference.yml 的
    ///   `PostProcess.character_dict`, 模型目录保持原样即可用
    bool loadDictionary(
        const OcrConfig&   config,
        const std::string& modelDir,
        const std::string& recPath,
        std::string&       source,
        std::string&       error
    );

    mutable std::mutex mutex_;
    OrtModel    det_;
    OrtModel    rec_;
    std::string loadedDetPath_;
    std::string loadedRecPath_;

    /// 文本行方向分类 (可选, 配置里给了 cls_model 才加载)
    OrientEngine cls_;
    std::string  loadedClsPath_;

    /// 实际用到的字典来源 (keys.txt 或 inference.yml)
    std::string loadedDictSource_;

    /// 识别模型类别数已与字典核对过
    bool dictChecked_ = false;
    /// 模型比字典多一个类别: 最后一个类别按空格解码 (不改字典本身)
    bool extraSpaceClass_ = false;
    std::vector<std::string> keys_;
};
} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_PPOCR_ENGINE_H */
