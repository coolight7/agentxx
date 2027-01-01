/// paddle-ocr 的完整流水线：整页方向 → 去扭曲 → 版面 → 检测识别 → 表格
///
/// 移植自旧插件 `agentxx_paddle_ocr` 的 ocr_service：模型全部换成 ggml 图模型，
/// 输出是结构化的 `agentxx_ggml::OcrResult`，文字与 markdown 由前端渲染。
#pragma once

#include "ocr_layout_model.h"
#include "ocr_ppocr.h"
#include "ocr_table_model.h"
#include "ocr_unwarp_model.h"
#include "runtime/engine.h"
#include "tav_config.h"

#include <memory>
#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

class PaddleOcrModel final : public OcrModel {
public:
    PaddleOcrModel(const PaddleOcrSpec& spec, std::string device, int threads);

    /// 加载配置里启用的所有阶段
    bool load(std::string& error);

    bool recognize(
        const OcrRequest&  request,
        OcrResult&         result,
        const CancelCheck& cancel,
        std::string&       error
    ) override;

private:
    PaddleOcrSpec spec_;
    std::string   device_;
    int           threads_ = 0;
    PpOcrModel    ppocr_;
    LayoutModel   layout_;
    OrientModel   docOri_;
    UnwarpModel   unwarp_;
    TableModel    table_;
};

/// 按模型配置建一个 OCR 模型；失败时写 `error` 并返回空
std::unique_ptr<OcrModel> loadPaddleOcrModel(
    const ModelSpec&   spec,
    const std::string& device,
    int                threads,
    std::string&       error
);

} // namespace agentxx_ggml::ocr
