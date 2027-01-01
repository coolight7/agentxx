/// 图程序：把 ONNX 图整理后得到的指令表
///
/// 转换脚本把模型写成 GGUF，图程序放在元数据里。浮点值由 ggml 张量算，
/// 整型值（形状计算等）在主机上求值。这里只放数据结构与解析，不含 ggml。
#pragma once

#include "utilxx_base/json.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace agentxx_ggml::ocr {

/// 整型张量：形状 + 行优先数据
struct IntTensor {
    std::vector<int64_t> shape;
    std::vector<int64_t> data;

    size_t size() const noexcept { return data.size(); }
    int    rank() const noexcept { return static_cast<int>(shape.size()); }
    bool   empty() const noexcept { return data.empty(); }
};

/// 一条指令；属性原样保留为 JSON，由解释器按算子读取
struct ProgramOp {
    std::string              op;
    std::vector<std::string> in;
    std::vector<std::string> out;
    utilxx_base::Json        attrs;
};

/// 图程序的输入；动态维在 [shape] 里记 0
struct ProgramInput {
    std::string          name;
    std::vector<int64_t> shape;
    bool                 isFloat = true;
};

/// 图程序
struct Program {
    std::string                                kind;
    std::vector<ProgramInput>                  inputs;
    std::vector<std::string>                   outputs;
    std::vector<ProgramOp>                     ops;
    std::unordered_map<std::string, IntTensor> iconsts;
    /// 权重的逻辑形状（ONNX 顺序）；ggml 张量只有 ne，恢复不出低秩形状
    std::unordered_map<std::string, std::vector<int64_t>> weightShapes;

    bool parse(std::string_view json, std::string& error);
};

/// 把 JSON 数值（标量或嵌套数组）读成 IntTensor
bool parseIntTensor(const utilxx_base::Json& value, IntTensor& out, std::string& error);

} // namespace agentxx_ggml::ocr
