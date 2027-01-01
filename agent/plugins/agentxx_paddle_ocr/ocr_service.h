/// 插件侧的 OCR 流程：把 agentxx_ggml 能力返回的结果渲染成正文
///
/// 推理在 agentxx_ggml 插件里做（经能力 `plugin.agentxx_ggml.paddle_ocr`），
/// 本文件只负责读回结果 JSON、整理文字与 markdown。
#ifndef AGENTXX_PADDLE_OCR_OCR_SERVICE_H
#define AGENTXX_PADDLE_OCR_OCR_SERVICE_H

#include "ocr_types.h"
#include "table_codec.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 调用参数
struct OcrRequest {
    /// 本地图片路径；相对路径按 [workDir] 解析
    std::string image;
    /// 会话工作目录
    std::string workDir;
    bool        keepStructure = true;
    bool        markdown      = true;
    bool        withBoxes     = false;
};

/// 调用结果
struct OcrOutcome {
    bool                   ok = false;
    std::string            text;
    std::string            error;
    std::vector<TextLine>  lines;
    /// 使用了版面模型时的区域结果（按阅读顺序）
    std::vector<OcrRegion> regions;
    /// 整页方向分类转正的角度（0/90/180/270）；未启用时为 0
    int                    docAngle  = 0;
    long long              elapsedMs = 0;
};

/// 解析能力返回的结果 JSON，并按请求选项渲染正文
///
/// 成功返回 true；失败时写 `outcome.error` 并返回 false。
bool parseOcrResultJson(std::string_view json, const OcrRequest& request, OcrOutcome& outcome);

/// 把结果拼成给模型读的正文
std::string formatOcrText(const OcrOutcome& outcome, bool withBoxes);

/// 把结果写成能力接口的 JSON
std::string ocrOutcomeToJson(const OcrOutcome& outcome);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_SERVICE_H */
