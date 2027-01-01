/// 表格结构模型（SLANet_plus）：给出结构 token 与单元格框
///
/// 移植自旧插件的 table_engine。模型输入的 488×488 图由 ResizeTableImage /
/// PaddingTableImage 的规则得到；结构字典来自 GGUF 元数据。
#pragma once

#include "ocr_graph.h"
#include "ocr_types.h"

#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

class TableModel {
public:
    bool load(const std::string& path, const std::string& device, int threads, std::string& error);

    bool loaded() const noexcept;
    void unload();

    /// 识别一张表格图片的结构；`image` 是整个表格区域的裁剪
    bool run(const Image& image, TableStructure& structure, std::string& error);

private:
    GraphModel               model_;
    bool                     loaded_ = false;
    std::vector<std::string> dict_;
};

} // namespace agentxx_ggml::ocr
