/// GGUF 图模型的加载与执行
///
/// 模型文件里既有权重张量，也有图程序（指令表）。执行时按输入形状构出 ggml 图，
/// 整型形状计算在主机上做，遇到取最大值下标、网格采样这类 ggml 没有的算子时
/// 先把当前这段 ggml 图算完、数据拷回主机，再接着建下一段。
#pragma once

#include "ocr_program.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace agentxx_ggml::ocr {

/// 一次执行的输入
struct GraphInput {
    std::string          name;
    std::vector<int64_t> shape;  ///< 逻辑形状（ONNX 顺序）
    std::vector<float>   floats; ///< 浮点输入数据（行优先）
    std::vector<int64_t> ints;   ///< 整型输入数据（行优先）
};

/// 一次执行的输出
struct GraphOutput {
    std::string          name;
    std::vector<int64_t> shape;
    std::vector<float>   floats;
    std::vector<int64_t> ints;
    bool                 isFloat = true;
};

class GraphModel {
public:
    struct Impl;

    GraphModel();
    ~GraphModel();
    GraphModel(const GraphModel&)            = delete;
    GraphModel& operator=(const GraphModel&) = delete;

    /// 加载模型
    /// - `deviceName` 为空或 "auto" 时优先用可用的 GPU 设备，否则按名字找（忽略大小写），
    ///   找不到时退回 CPU 并在 [usedDevice] 里写明
    /// - `threads` 是 CPU 侧线程数，0 = 用默认
    bool load(
        const std::string& path,
        const std::string& deviceName,
        int                threads,
        std::string&       error
    );

    void unload();
    bool loaded() const noexcept;

    /// 实际使用的设备名（加载后有效）
    const std::string& deviceName() const noexcept;

    const Program&                  program() const noexcept;
    const std::vector<std::string>& dict() const noexcept;      ///< 识别字符表
    const std::vector<std::string>& labels() const noexcept;    ///< 版面标签表
    const std::vector<std::string>& tableDict() const noexcept; ///< 表格结构字典
    const std::string&              arch() const noexcept;

    /// 跑一次图程序；[inputs] 要包含程序声明的全部输入
    bool run(
        const std::vector<GraphInput>&  inputs,
        std::vector<GraphOutput>&       outputs,
        std::string&                    error
    );

private:
    std::unique_ptr<Impl> impl_;
};

/// 当前可用的设备摘要（给日志与自检用）
std::vector<std::string> listDevices();

} // namespace agentxx_ggml::ocr
