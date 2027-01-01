/// 主机上算的那几个特殊算子
///
/// 这些算子在 ggml 里没有对应实现（或语义对不上），解释器遇到它们时先把前面的
/// ggml 图算完、把输入拷回主机，用这里的函数算完再继续。输入输出都是行优先的
/// 普通数组，形状用 ONNX 的逻辑顺序描述。
#pragma once

#include <cstdint>
#include <vector>

namespace agentxx_ggml::ocr::host {

/// 双线性网格采样（ONNX GridSample，mode=bilinear，padding_mode=zeros）
/// - [x] 形状 [N, C, H, W]；[grid] 形状 [N, OH, OW, 2]，最后一个维是 (x, y)
/// - 输出 [N, C, OH, OW]
void gridSample(
    const std::vector<float>&   x,
    int64_t                     n,
    int64_t                     c,
    int64_t                     h,
    int64_t                     w,
    const std::vector<float>&   grid,
    int64_t                     oh,
    int64_t                     ow,
    bool                        alignCorners,
    std::vector<float>&         out
);

/// 沿某个轴取前 k 个最大（或最小）值；输出形状同输入、该轴长度换成 k
bool topK(
    const std::vector<float>&    x,
    const std::vector<int64_t>&  shape,
    int64_t                      axis,
    int64_t                      k,
    bool                         largest,
    bool                         sorted,
    std::vector<float>&          values,
    std::vector<int64_t>&        indices
);

/// GatherND（支持 batch_dims）
bool gatherNd(
    const std::vector<float>&    data,
    const std::vector<int64_t>&  dataShape,
    const std::vector<int64_t>&  indices,
    const std::vector<int64_t>&  indexShape,
    int64_t                      batchDims,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 条件选择（float 值）；三个输入按 numpy 规则广播
bool whereSelect(
    const std::vector<int64_t>&  cond,
    const std::vector<int64_t>&  condShape,
    const std::vector<float>&    a,
    const std::vector<int64_t>&  aShape,
    const std::vector<float>&    b,
    const std::vector<int64_t>&  bShape,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 条件选择（整型值）
bool whereSelectInt(
    const std::vector<int64_t>&  cond,
    const std::vector<int64_t>&  condShape,
    const std::vector<int64_t>&  a,
    const std::vector<int64_t>&  aShape,
    const std::vector<int64_t>&  b,
    const std::vector<int64_t>&  bShape,
    std::vector<int64_t>&        out,
    std::vector<int64_t>&        outShape
);

/// 镜像填充（ONNX Pad mode=reflect）；pads 长度是 2 * rank
bool padReflect(
    const std::vector<float>&    x,
    const std::vector<int64_t>&  shape,
    const std::vector<int64_t>&  pads,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 沿若干轴求最大值
bool reduceMax(
    const std::vector<float>&    x,
    const std::vector<int64_t>&  shape,
    const std::vector<int64_t>&  axes,
    bool                         keepdims,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 按轴取子数组（浮点，步长 1）；starts/ends 已限制到 [0, dim] 范围内
bool sliceFloat(
    const std::vector<float>&    x,
    const std::vector<int64_t>&  shape,
    const std::vector<int64_t>&  starts,
    const std::vector<int64_t>&  ends,
    const std::vector<int64_t>&  axes,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 任意维的转置；perm 是长度等于 rank 的排列
bool transposeAny(
    const std::vector<float>&    x,
    const std::vector<int64_t>&  shape,
    const std::vector<int64_t>&  perm,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

/// 任意维的拼接；inputs 与 shapes 一一对应，除 axis 外其余维长度必须一致
bool concatAny(
    const std::vector<std::vector<float>>&    inputs,
    const std::vector<std::vector<int64_t>>&  shapes,
    int64_t                                   axis,
    std::vector<float>&                       out,
    std::vector<int64_t>&                     outShape
);

/// 逐元素二元运算（numpy 广播）；op：0 加、1 减、2 乘、3 除
bool binaryBroadcast(
    int                          op,
    const std::vector<float>&    a,
    const std::vector<int64_t>&  aShape,
    const std::vector<float>&    b,
    const std::vector<int64_t>&  bShape,
    std::vector<float>&          out,
    std::vector<int64_t>&        outShape
);

} // namespace agentxx_ggml::ocr::host
