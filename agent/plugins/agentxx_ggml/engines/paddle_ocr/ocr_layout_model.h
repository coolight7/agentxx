/// 版面检测模型（PP-DocLayout）：给出区域类型、分数与框
///
/// 移植自旧插件的 layout_engine。模型的输出是打包好的 (N, 6) 行：
/// [类别, 分数, x1, y1, x2, y2]；类别名来自 GGUF 元数据里的标签表。
#pragma once

#include "ocr_graph.h"
#include "ocr_types.h"

#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

/// 版面标签 → 区域类型（不认识的标签算普通文字）
RegionKind layoutKindFromLabel(std::string_view label);

/// 按阅读顺序给区域编号：从上到下，同一行从左到右
void orderRegions(std::vector<OcrRegion>& regions);

class LayoutModel {
public:
    bool load(const std::string& path, const std::string& device, int threads, std::string& error);

    bool loaded() const noexcept;
    void unload();

    /// 检测一张图里的版面区域；`threshold` 是区域分数下限
    bool detect(const Image& image, float threshold, std::vector<OcrRegion>& regions,
                std::string& error);

private:
    GraphModel               model_;
    bool                     loaded_ = false;
    std::vector<std::string> labels_;
};

} // namespace agentxx_ggml::ocr
