/// 插件配置：用哪个 OCR 模型、等多久
///
/// 推理与阈值都在 agentxx_ggml 插件的 OCR 模型分段里（`det` / `rec` / `layout` 等），
/// 本插件只保留“传给 ggml 的模型名”与“调用等待上限”。
#ifndef AGENTXX_PADDLE_OCR_OCR_CONFIG_H
#define AGENTXX_PADDLE_OCR_OCR_CONFIG_H

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 插件配置
struct OcrConfig {
    /// 传给 `plugin.agentxx_ggml.paddle_ocr` 的模型名；空 = 让 ggml 挑唯一一个 OCR 模型
    std::string model;
    /// 单次调用等结果的最长时间（毫秒；0 = 不限）
    int taskTimeoutMs = 600000;
};

/// 解析插件参数 JSON；非法 JSON 或个别字段类型不对时用默认值
/// - `error` 只在整体 JSON 非法时填写（调用方决定是记日志还是拒绝）
OcrConfig parseConfig(std::string_view json, std::string& error);

/// 解析挂载参数，覆盖到进程级配置上（只覆盖出现的字段）
void applyConfigJson(std::string_view json, OcrConfig& config);

/// 找出参数里已经搬去 agentxx_ggml 的旧键，返回提示文本；没有旧键时返回空串
std::string legacyArgsHint(std::string_view json);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_CONFIG_H */
