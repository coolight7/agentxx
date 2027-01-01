/// 方向分类模型：文本行（0 / 180 度）与整页（0 / 90 / 180 / 270 度）
///
/// 两者都是 PP-LCNet 分类网，输入尺寸不同；移植自旧插件的 orient_engine。
#pragma once

#include "ocr_graph.h"
#include "ocr_types.h"

#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

class OrientModel {
public:
    /// 加载方向模型
    /// - `doc` 为 true 时是整页方向（224×224，4 类），否则是文本行方向（80×160，2 类）
    bool load(
        const std::string& path,
        bool               doc,
        const std::string& device,
        int                threads,
        std::string&       error
    );

    bool loaded() const noexcept;
    void unload();

    /// 分类一张图：返回类别序号与该类的置信度
    bool classify(const Image& image, int& classIndex, float& score, std::string& error);

    /// 文本行方向的类别换算成顺时针旋转次数
    static int textLineRotateTimes(int classIndex);

    /// 整页方向给的是图片当前的倾斜角度，返回把它转正需要的顺时针旋转次数
    static int docRotateTimes(int classIndex);

private:
    GraphModel                model_;
    bool                      loaded_ = false;
    bool                      doc_    = false;
};

} // namespace agentxx_ggml::ocr
