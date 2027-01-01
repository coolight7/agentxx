#include "ocr_hostops.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace agentxx_ggml::ocr::host {

namespace {

int64_t numel(const std::vector<int64_t>& shape) {
    int64_t n = 1;
    for (const auto d : shape) {
        n *= d;
    }
    return n;
}

int64_t normalizeAxis(int64_t axis, int64_t rank) {
    if (axis < 0) {
        axis += rank;
    }
    if (axis < 0 || axis >= rank) {
        return -1;
    }
    return axis;
}

/// 按 numpy 规则求广播后的形状；失败返回 false
bool broadcastShape(const std::vector<int64_t>& a, const std::vector<int64_t>& b,
                    std::vector<int64_t>& out) {
    const size_t rank = std::max(a.size(), b.size());
    out.assign(rank, 1);
    for (size_t i = 0; i < rank; ++i) {
        const int64_t da = i < rank - a.size() ? 1 : a[i - (rank - a.size())];
        const int64_t db = i < rank - b.size() ? 1 : b[i - (rank - b.size())];
        if (da == db) {
            out[i] = da;
        } else if (da == 1) {
            out[i] = db;
        } else if (db == 1) {
            out[i] = da;
        } else {
            return false;
        }
    }
    return true;
}

/// 把输入形状对齐到输出形状后每维的步长（0 = 该维是广播来的）
std::vector<int64_t> broadcastStrides(const std::vector<int64_t>& shape,
                                      const std::vector<int64_t>& outShape) {
    const size_t rank = outShape.size();
    std::vector<int64_t> strides(rank, 0);
    std::vector<int64_t> own(shape.size(), 1);
    for (int i = static_cast<int>(shape.size()) - 2; i >= 0; --i) {
        own[static_cast<size_t>(i)] = own[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
    }
    for (size_t i = 0; i < rank; ++i) {
        if (i < rank - shape.size()) {
            strides[i] = 0;
            continue;
        }
        const size_t j = i - (rank - shape.size());
        strides[i] = shape[j] == 1 ? 0 : own[j];
    }
    return strides;
}

} // namespace

void gridSample(
    const std::vector<float>& x,
    int64_t                   n,
    int64_t                   c,
    int64_t                   h,
    int64_t                   w,
    const std::vector<float>& grid,
    int64_t                   oh,
    int64_t                   ow,
    bool                      alignCorners,
    std::vector<float>&       out
) {
    out.assign(static_cast<size_t>(n * c * oh * ow), 0.0f);
    auto at = [&](int64_t ni, int64_t ci, int64_t yi, int64_t xi) -> float {
        if (yi < 0 || yi >= h || xi < 0 || xi >= w) {
            return 0.0f;
        }
        const size_t index = static_cast<size_t>(((ni * c + ci) * h + yi) * w + xi);
        return x[index];
    };
    for (int64_t ni = 0; ni < n; ++ni) {
        for (int64_t yi = 0; yi < oh; ++yi) {
            for (int64_t xi = 0; xi < ow; ++xi) {
                const size_t gi = static_cast<size_t>(((ni * oh + yi) * ow + xi) * 2);
                const float gx = grid[gi];
                const float gy = grid[gi + 1];
                float ix = 0.0f;
                float iy = 0.0f;
                if (alignCorners) {
                    ix = (gx + 1.0f) / 2.0f * static_cast<float>(w - 1);
                    iy = (gy + 1.0f) / 2.0f * static_cast<float>(h - 1);
                } else {
                    ix = ((gx + 1.0f) * static_cast<float>(w) - 1.0f) / 2.0f;
                    iy = ((gy + 1.0f) * static_cast<float>(h) - 1.0f) / 2.0f;
                }
                const int64_t x0 = static_cast<int64_t>(std::floor(ix));
                const int64_t y0 = static_cast<int64_t>(std::floor(iy));
                const int64_t x1 = x0 + 1;
                const int64_t y1 = y0 + 1;
                const float fx = ix - static_cast<float>(x0);
                const float fy = iy - static_cast<float>(y0);
                const float w00 = (1.0f - fx) * (1.0f - fy);
                const float w01 = fx * (1.0f - fy);
                const float w10 = (1.0f - fx) * fy;
                const float w11 = fx * fy;
                for (int64_t ci = 0; ci < c; ++ci) {
                    const float value = w00 * at(ni, ci, y0, x0) + w01 * at(ni, ci, y0, x1)
                                        + w10 * at(ni, ci, y1, x0) + w11 * at(ni, ci, y1, x1);
                    const size_t index = static_cast<size_t>(((ni * c + ci) * oh + yi) * ow + xi);
                    out[index] = value;
                }
            }
        }
    }
}

bool topK(
    const std::vector<float>&   x,
    const std::vector<int64_t>& shape,
    int64_t                     axis,
    int64_t                     k,
    bool                        largest,
    bool                        sorted,
    std::vector<float>&         values,
    std::vector<int64_t>&       indices
) {
    const int64_t rank = static_cast<int64_t>(shape.size());
    axis = normalizeAxis(axis, rank);
    if (axis < 0) {
        return false;
    }
    const int64_t dim = shape[static_cast<size_t>(axis)];
    if (k <= 0 || k > dim) {
        return false;
    }
    int64_t outer = 1;
    int64_t inner = 1;
    for (int64_t i = 0; i < axis; ++i) {
        outer *= shape[static_cast<size_t>(i)];
    }
    for (int64_t i = axis + 1; i < rank; ++i) {
        inner *= shape[static_cast<size_t>(i)];
    }
    std::vector<int64_t> outShape = shape;
    outShape[static_cast<size_t>(axis)] = k;
    values.assign(static_cast<size_t>(numel(outShape)), 0.0f);
    indices.assign(static_cast<size_t>(numel(outShape)), 0);

    std::vector<std::pair<float, int64_t>> items;
    items.reserve(static_cast<size_t>(dim));
    for (int64_t o = 0; o < outer; ++o) {
        for (int64_t i = 0; i < inner; ++i) {
            items.clear();
            for (int64_t d = 0; d < dim; ++d) {
                const size_t index = static_cast<size_t>((o * dim + d) * inner + i);
                items.emplace_back(x[index], d);
            }
            if (largest) {
                std::stable_sort(items.begin(), items.end(),
                                 [](const auto& a, const auto& b) { return a.first > b.first; });
            } else {
                std::stable_sort(items.begin(), items.end(),
                                 [](const auto& a, const auto& b) { return a.first < b.first; });
            }
            for (int64_t j = 0; j < k; ++j) {
                const size_t index = static_cast<size_t>((o * k + j) * inner + i);
                values[index] = items[static_cast<size_t>(j)].first;
                indices[index] = items[static_cast<size_t>(j)].second;
            }
        }
    }
    (void) sorted;
    return true;
}

bool gatherNd(
    const std::vector<float>&   data,
    const std::vector<int64_t>& dataShape,
    const std::vector<int64_t>& indices,
    const std::vector<int64_t>& indexShape,
    int64_t                     batchDims,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    if (indexShape.empty() || dataShape.empty()) {
        return false;
    }
    const int64_t indexRank = static_cast<int64_t>(indexShape.size());
    const int64_t depth = indexShape.back();
    if (batchDims < 0 || batchDims > indexRank - 1 || batchDims > static_cast<int64_t>(dataShape.size())) {
        return false;
    }
    if (batchDims + depth > static_cast<int64_t>(dataShape.size())) {
        return false;
    }
    outShape.clear();
    for (int64_t i = 0; i < indexRank - 1; ++i) {
        outShape.push_back(indexShape[static_cast<size_t>(i)]);
    }
    for (size_t i = static_cast<size_t>(batchDims + depth); i < dataShape.size(); ++i) {
        outShape.push_back(dataShape[i]);
    }

    int64_t batches = 1;
    for (int64_t i = 0; i < batchDims; ++i) {
        if (dataShape[static_cast<size_t>(i)] != indexShape[static_cast<size_t>(i)]) {
            return false;
        }
        batches *= indexShape[static_cast<size_t>(i)];
    }
    int64_t tuples = 1;
    for (int64_t i = batchDims; i < indexRank - 1; ++i) {
        tuples *= indexShape[static_cast<size_t>(i)];
    }
    int64_t block = 1;
    for (size_t i = static_cast<size_t>(batchDims + depth); i < dataShape.size(); ++i) {
        block *= dataShape[i];
    }
    int64_t dataPerBatch = 1;
    for (size_t i = static_cast<size_t>(batchDims); i < dataShape.size(); ++i) {
        dataPerBatch *= dataShape[i];
    }
    out.assign(static_cast<size_t>(batches * tuples * block), 0.0f);

    // 被索引的每一维在 data 单批内的步长
    std::vector<int64_t> strides(static_cast<size_t>(depth), 1);
    for (int64_t j = depth - 2; j >= 0; --j) {
        strides[static_cast<size_t>(j)] =
            strides[static_cast<size_t>(j) + 1] * dataShape[static_cast<size_t>(batchDims + j + 1)];
    }
    for (int64_t b = 0; b < batches; ++b) {
        for (int64_t t = 0; t < tuples; ++t) {
            const size_t idxBase = static_cast<size_t>((b * tuples + t) * depth);
            int64_t offset = 0;
            bool ok = true;
            for (int64_t j = 0; j < depth; ++j) {
                int64_t value = indices[idxBase + static_cast<size_t>(j)];
                const int64_t dim = dataShape[static_cast<size_t>(batchDims + j)];
                if (value < 0) {
                    value += dim;
                }
                if (value < 0 || value >= dim) {
                    ok = false;
                    break;
                }
                offset += value * strides[static_cast<size_t>(j)];
            }
            if (!ok) {
                continue;
            }
            const size_t src = static_cast<size_t>(b * dataPerBatch + offset * block);
            const size_t dst = static_cast<size_t>((b * tuples + t) * block);
            for (int64_t k = 0; k < block; ++k) {
                out[dst + static_cast<size_t>(k)] = data[src + static_cast<size_t>(k)];
            }
        }
    }
    return true;
}

bool whereSelect(
    const std::vector<int64_t>& cond,
    const std::vector<int64_t>& condShape,
    const std::vector<float>&   a,
    const std::vector<int64_t>& aShape,
    const std::vector<float>&   b,
    const std::vector<int64_t>& bShape,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    std::vector<int64_t> tmp;
    if (!broadcastShape(condShape, aShape, tmp) || !broadcastShape(tmp, bShape, outShape)) {
        return false;
    }
    const size_t rank = outShape.size();
    const std::vector<int64_t> sc = broadcastStrides(condShape, outShape);
    const std::vector<int64_t> sa = broadcastStrides(aShape, outShape);
    const std::vector<int64_t> sb = broadcastStrides(bShape, outShape);
    const int64_t total = numel(outShape);
    out.assign(static_cast<size_t>(total), 0.0f);
    std::vector<int64_t> coord(rank, 0);
    int64_t oc = 0;
    int64_t oa = 0;
    int64_t ob = 0;
    for (int64_t i = 0; i < total; ++i) {
        out[static_cast<size_t>(i)] = cond[static_cast<size_t>(oc)] != 0 ? a[static_cast<size_t>(oa)]
                                                                         : b[static_cast<size_t>(ob)];
        for (int64_t d = static_cast<int64_t>(rank) - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            oc += sc[ud];
            oa += sa[ud];
            ob += sb[ud];
            if (coord[ud] < outShape[ud]) {
                break;
            }
            oc -= outShape[ud] * sc[ud];
            oa -= outShape[ud] * sa[ud];
            ob -= outShape[ud] * sb[ud];
            coord[ud] = 0;
        }
    }
    return true;
}

bool whereSelectInt(
    const std::vector<int64_t>& cond,
    const std::vector<int64_t>& condShape,
    const std::vector<int64_t>& a,
    const std::vector<int64_t>& aShape,
    const std::vector<int64_t>& b,
    const std::vector<int64_t>& bShape,
    std::vector<int64_t>&       out,
    std::vector<int64_t>&       outShape
) {
    std::vector<float> aF(a.begin(), a.end());
    std::vector<float> bF(b.begin(), b.end());
    std::vector<float> outF;
    if (!whereSelect(cond, condShape, aF, aShape, bF, bShape, outF, outShape)) {
        return false;
    }
    out.assign(outF.size(), 0);
    for (size_t i = 0; i < outF.size(); ++i) {
        out[i] = static_cast<int64_t>(outF[i]);
    }
    return true;
}

bool padReflect(
    const std::vector<float>&   x,
    const std::vector<int64_t>& shape,
    const std::vector<int64_t>& pads,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    const size_t rank = shape.size();
    if (pads.size() != rank * 2) {
        return false;
    }
    outShape.assign(rank, 0);
    for (size_t i = 0; i < rank; ++i) {
        outShape[i] = shape[i] + pads[i] + pads[rank + i];
        if (outShape[i] <= 0) {
            return false;
        }
    }
    std::vector<int64_t> srcStride(rank, 1);
    for (int64_t i = static_cast<int64_t>(rank) - 2; i >= 0; --i) {
        srcStride[static_cast<size_t>(i)] =
            srcStride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
    }
    const int64_t total = numel(outShape);
    out.assign(static_cast<size_t>(total), 0.0f);
    std::vector<int64_t> coord(rank, 0);
    for (int64_t i = 0; i < total; ++i) {
        int64_t src = 0;
        for (size_t d = 0; d < rank; ++d) {
            int64_t c = coord[d] - pads[d];
            const int64_t n = shape[d];
            if (n == 1) {
                c = 0;
            } else {
                // 镜像：不重复边缘元素
                while (c < 0 || c >= n) {
                    if (c < 0) {
                        c = -c;
                    }
                    if (c >= n) {
                        c = 2 * n - 2 - c;
                    }
                }
            }
            src += c * srcStride[d];
        }
        out[static_cast<size_t>(i)] = x[static_cast<size_t>(src)];
        for (int64_t d = static_cast<int64_t>(rank) - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < outShape[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

bool reduceMax(
    const std::vector<float>&   x,
    const std::vector<int64_t>& shape,
    const std::vector<int64_t>& axes,
    bool                        keepdims,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    const int64_t rank = static_cast<int64_t>(shape.size());
    std::vector<bool> reduced(static_cast<size_t>(rank), false);
    for (auto axis : axes) {
        axis = normalizeAxis(axis, rank);
        if (axis < 0) {
            return false;
        }
        reduced[static_cast<size_t>(axis)] = true;
    }
    std::vector<int64_t> keepShape;
    for (int64_t i = 0; i < rank; ++i) {
        if (!reduced[static_cast<size_t>(i)]) {
            keepShape.push_back(shape[static_cast<size_t>(i)]);
        } else if (keepdims) {
            keepShape.push_back(1);
        }
    }
    outShape = keepShape;
    std::vector<int64_t> srcStride(static_cast<size_t>(rank), 1);
    for (int64_t i = rank - 2; i >= 0; --i) {
        srcStride[static_cast<size_t>(i)] =
            srcStride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
    }
    // 输出每个元素对应输入里哪些轴被固定：把输入坐标里被归约的轴都取 0，其余按输出坐标
    std::vector<int64_t> outStride(static_cast<size_t>(rank), 0);
    {
        int64_t acc = 1;
        for (int64_t i = rank - 1; i >= 0; --i) {
            if (!reduced[static_cast<size_t>(i)]) {
                outStride[static_cast<size_t>(i)] = acc;
                acc *= shape[static_cast<size_t>(i)];
            }
        }
    }
    const int64_t total = numel(keepShape);
    out.assign(static_cast<size_t>(total), -std::numeric_limits<float>::infinity());
    std::vector<int64_t> coord(static_cast<size_t>(rank), 0);
    // 遍历输入，按固定的被归约轴位置归约到输出
    const int64_t inTotal = numel(shape);
    for (int64_t i = 0; i < inTotal; ++i) {
        int64_t outIndex = 0;
        for (int64_t d = 0; d < rank; ++d) {
            outIndex += coord[static_cast<size_t>(d)] * outStride[static_cast<size_t>(d)];
        }
        const float value = x[static_cast<size_t>(i)];
        float& slot = out[static_cast<size_t>(outIndex)];
        if (value > slot) {
            slot = value;
        }
        for (int64_t d = rank - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < shape[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

bool sliceFloat(
    const std::vector<float>&   x,
    const std::vector<int64_t>& shape,
    const std::vector<int64_t>& starts,
    const std::vector<int64_t>& ends,
    const std::vector<int64_t>& axes,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    const int64_t rank = static_cast<int64_t>(shape.size());
    if (starts.size() != ends.size() || starts.size() != axes.size()) {
        return false;
    }
    std::vector<int64_t> begin(shape.size(), 0);
    outShape = shape;
    for (size_t i = 0; i < axes.size(); ++i) {
        int64_t axis = normalizeAxis(axes[i], rank);
        if (axis < 0) {
            return false;
        }
        const size_t ud = static_cast<size_t>(axis);
        const int64_t start = std::clamp(starts[i], int64_t{0}, shape[ud]);
        const int64_t end = std::clamp(ends[i], int64_t{0}, shape[ud]);
        begin[ud] = start;
        outShape[ud] = std::max<int64_t>(0, end - start);
    }
    std::vector<int64_t> srcStride(static_cast<size_t>(rank), 1);
    for (int64_t i = rank - 2; i >= 0; --i) {
        srcStride[static_cast<size_t>(i)] =
            srcStride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
    }
    const int64_t total = numel(outShape);
    out.assign(static_cast<size_t>(total), 0.0f);
    std::vector<int64_t> coord(static_cast<size_t>(rank), 0);
    for (int64_t i = 0; i < total; ++i) {
        int64_t src = 0;
        for (int64_t d = 0; d < rank; ++d) {
            src += (coord[static_cast<size_t>(d)] + begin[static_cast<size_t>(d)])
                   * srcStride[static_cast<size_t>(d)];
        }
        out[static_cast<size_t>(i)] = x[static_cast<size_t>(src)];
        for (int64_t d = rank - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < outShape[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

bool transposeAny(
    const std::vector<float>&   x,
    const std::vector<int64_t>& shape,
    const std::vector<int64_t>& perm,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    const size_t rank = shape.size();
    if (perm.size() != rank) {
        return false;
    }
    if (static_cast<int64_t>(x.size()) != numel(shape)) {
        return false;
    }
    outShape.assign(rank, 0);
    std::vector<int64_t> p(rank, 0);
    for (size_t i = 0; i < rank; ++i) {
        const int64_t axis = normalizeAxis(perm[i], static_cast<int64_t>(rank));
        if (axis < 0) {
            return false;
        }
        p[i]        = axis;
        outShape[i] = shape[static_cast<size_t>(axis)];
    }
    std::vector<int64_t> stride(rank, 1);
    for (int i = static_cast<int>(rank) - 2; i >= 0; --i) {
        stride[static_cast<size_t>(i)] =
            stride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
    }
    const int64_t total = numel(outShape);
    out.assign(static_cast<size_t>(total), 0.0f);
    std::vector<int64_t> coord(rank, 0);
    for (int64_t i = 0; i < total; ++i) {
        int64_t src = 0;
        for (size_t d = 0; d < rank; ++d) {
            src += coord[d] * stride[static_cast<size_t>(p[d])];
        }
        out[static_cast<size_t>(i)] = x[static_cast<size_t>(src)];
        for (int d = static_cast<int>(rank) - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < outShape[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

bool concatAny(
    const std::vector<std::vector<float>>&   inputs,
    const std::vector<std::vector<int64_t>>& shapes,
    int64_t                                  axisIn,
    std::vector<float>&                      out,
    std::vector<int64_t>&                    outShape
) {
    if (inputs.empty() || inputs.size() != shapes.size()) {
        return false;
    }
    const size_t rank = shapes.front().size();
    if (rank == 0) {
        return false;
    }
    const int64_t axis = normalizeAxis(axisIn, static_cast<int64_t>(rank));
    if (axis < 0) {
        return false;
    }
    const size_t ua = static_cast<size_t>(axis);
    int64_t      axisLen = 0;
    for (size_t i = 0; i < shapes.size(); ++i) {
        if (shapes[i].size() != rank || static_cast<int64_t>(inputs[i].size()) != numel(shapes[i])) {
            return false;
        }
        for (size_t d = 0; d < rank; ++d) {
            if (d != ua && shapes[i][d] != shapes.front()[d]) {
                return false;
            }
        }
        axisLen += shapes[i][ua];
    }
    outShape     = shapes.front();
    outShape[ua] = axisLen;
    int64_t outer = 1;
    for (size_t d = 0; d < ua; ++d) {
        outer *= outShape[d];
    }
    int64_t inner = 1;
    for (size_t d = ua + 1; d < rank; ++d) {
        inner *= outShape[d];
    }
    out.assign(static_cast<size_t>(outer * axisLen * inner), 0.0f);
    int64_t offset = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const int64_t len = shapes[i][ua];
        for (int64_t o = 0; o < outer; ++o) {
            const int64_t src = o * len * inner;
            const int64_t dst = (o * axisLen + offset) * inner;
            std::copy_n(inputs[i].begin() + static_cast<long>(src), static_cast<size_t>(len * inner),
                        out.begin() + static_cast<long>(dst));
        }
        offset += len;
    }
    return true;
}

bool binaryBroadcast(
    int                         op,
    const std::vector<float>&   a,
    const std::vector<int64_t>& aShape,
    const std::vector<float>&   b,
    const std::vector<int64_t>& bShape,
    std::vector<float>&         out,
    std::vector<int64_t>&       outShape
) {
    if (!broadcastShape(aShape, bShape, outShape)) {
        return false;
    }
    if (static_cast<int64_t>(a.size()) != numel(aShape) || static_cast<int64_t>(b.size()) != numel(bShape)) {
        return false;
    }
    const std::vector<int64_t> aStride = broadcastStrides(aShape, outShape);
    const std::vector<int64_t> bStride = broadcastStrides(bShape, outShape);
    const size_t               rank    = outShape.size();
    const int64_t              total   = numel(outShape);
    out.assign(static_cast<size_t>(total), 0.0f);
    std::vector<int64_t> coord(rank, 0);
    for (int64_t i = 0; i < total; ++i) {
        int64_t ia = 0;
        int64_t ib = 0;
        for (size_t d = 0; d < rank; ++d) {
            ia += coord[d] * aStride[d];
            ib += coord[d] * bStride[d];
        }
        const float va = a[static_cast<size_t>(ia)];
        const float vb = b[static_cast<size_t>(ib)];
        switch (op) {
            case 0: out[static_cast<size_t>(i)] = va + vb; break;
            case 1: out[static_cast<size_t>(i)] = va - vb; break;
            case 2: out[static_cast<size_t>(i)] = va * vb; break;
            case 3: out[static_cast<size_t>(i)] = va / vb; break;
            default: return false;
        }
        for (int d = static_cast<int>(rank) - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < outShape[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

} // namespace agentxx_ggml::ocr::host
