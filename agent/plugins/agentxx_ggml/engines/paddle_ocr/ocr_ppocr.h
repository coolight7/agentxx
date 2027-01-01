/// PP-OCRv6 检测 + 文本行方向 + 识别
///
/// 流程与 PaddleOCR 的 C++ 部署一致：检测（等比缩放 + 像素标准化 → DB 概率图 →
/// 二值化与连通域 → 框外扩）→ 按框裁剪并缩放到高 48 → 识别（CTC 解码 → 查字典）。
/// 移植自旧插件的 ppocr_engine，模型换成 ggml 图模型；字符表在识别模型里自带。
#pragma once

#include "ocr_graph.h"
#include "ocr_orient_model.h"
#include "ocr_types.h"
#include "runtime/engine.h"
#include "tav_config.h"

#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

class PpOcrModel {
public:
    /// 按配置加载检测、识别与（可选的）文本行方向模型
    bool load(const PaddleOcrSpec& spec, const std::string& device, int threads, std::string& error);

    bool loaded() const noexcept;
    void unload();

    /// 识别一张图片；结果按从上到下、从左到右排好
    bool recognize(
        const Image&       image,
        std::vector<TextLine>& lines,
        const CancelCheck& canceled,
        std::string&       error
    );

private:
    /// 检测文本行；结果坐标是输入图片的像素坐标
    bool detect(const Image& image, std::vector<TextBox>& boxes, std::string& error);

    /// 逐批识别框内文字
    bool recognizeBoxes(
        const Image&                image,
        const std::vector<TextBox>& boxes,
        std::vector<TextLine>&      lines,
        std::string&                error,
        const CancelCheck&          canceled
    );

    PaddleOcrSpec            spec_;
    GraphModel               det_;
    GraphModel               rec_;
    OrientModel              cls_;
    bool                     detLoaded_ = false;
    bool                     recLoaded_ = false;
    std::vector<std::string> keys_;
    /// 识别模型类别数已与字典核对过
    bool dictChecked_ = false;
    /// 模型比字典多一个类别：最后一个类别按空格解码（不改字典本身）
    bool extraSpaceClass_ = false;
};

} // namespace agentxx_ggml::ocr
