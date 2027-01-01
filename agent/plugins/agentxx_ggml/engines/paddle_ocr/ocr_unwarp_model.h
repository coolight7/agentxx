/// 文档去扭曲模型（UVDoc）：把拍歪的页面展平
///
/// 移植自旧插件的 unwarp_engine，模型换成 ggml 图模型。
#pragma once

#include "ocr_graph.h"
#include "ocr_types.h"

#include <string>

namespace agentxx_ggml::ocr {

class UnwarpModel {
public:
    bool load(const std::string& path, const std::string& device, int threads, std::string& error);

    bool loaded() const noexcept;
    void unload();

    /// 去扭曲一张图；`maxSide` 先把长边缩到这个值以内再推理
    bool unwarp(const Image& image, int maxSide, Image& result, std::string& error);

private:
    GraphModel model_;
    bool       loaded_ = false;
};

} // namespace agentxx_ggml::ocr
