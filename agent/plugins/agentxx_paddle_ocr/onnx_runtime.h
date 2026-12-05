/// ONNX Runtime 封装: 插件直接链接运行库, 每个模型一个会话
///
/// 与以前的显式加载相比, 链接后由系统加载器负责依赖:
/// - 构建时链接 `onnxruntime.lib` (Linux/macOS 为 `libonnxruntime.so`/`.dylib`);
/// - 运行期需要 `onnxruntime.dll` 在主程序目录或系统搜索路径里;
/// - 想完全静态链接 (ORT 源码 `--build_shared_lib OFF` 编出静态库) 时, 把它当普通库链接即可。
///
/// 头文件保持不含 ONNX Runtime 类型: 插件其它模块只看到这里的封装。
#ifndef AGENTXX_PADDLE_OCR_ONNX_RUNTIME_H
#define AGENTXX_PADDLE_OCR_ONNX_RUNTIME_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 模型输入/输出的元素类型 (插件用到的只有这两种)
enum class TensorDtype { Float32, Int64, Other };

/// 一个张量: 浮点 (float32) 或整型 (int64)
struct OrtTensor {
    std::vector<int64_t> shape;
    std::vector<float>   floats;
    std::vector<int64_t> ints;

    /// 整型张量 (模型输出的概率取最大值下标、结构 token 等)
    bool integral() const noexcept { return floats.empty() && !ints.empty(); }
    size_t elementCount() const noexcept {
        return floats.empty() ? ints.size() : floats.size();
    }
};

/// 单个模型会话
///
/// - `load` 可重复调用: 模型路径相同时直接返回, 路径变化时重新加载;
/// - `run` 内部加锁, 允许不同线程顺序使用同一个会话。
class OrtModel {
public:
    OrtModel();
    ~OrtModel();

    OrtModel(const OrtModel&)            = delete;
    OrtModel& operator=(const OrtModel&) = delete;

    /// 加载模型; 失败时填 [error]
    bool load(const std::string& modelPath, std::string& error);

    /// 释放会话与内存
    void unload();

    bool loaded() const noexcept;
    const std::string& modelPath() const noexcept;

    const std::vector<std::string>& inputNames() const noexcept;
    const std::vector<std::string>& outputNames() const noexcept;

    /// 某个输入的形状 (-1 表示动态维)
    std::vector<int64_t> inputShape(size_t index) const;

    /// 某个输入的元素类型 (创建张量时要用它决定填 floats 还是 ints)
    TensorDtype inputType(size_t index) const;

    /// 执行一次前向; [inputs] 按 [inputNames] 顺序给, 每个张量的形状必须与模型一致
    bool run(
        const std::vector<OrtTensor>& inputs,
        std::vector<OrtTensor>&       outputs,
        std::string&                  error
    );

    /// 单输入模型的便捷入口
    bool run(const OrtTensor& input, std::vector<OrtTensor>& outputs, std::string& error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// 把 UTF-8 字符串转成 Windows 需要的宽字符路径 (其它平台原样转换)
std::wstring utf8ToWide(const std::string& text);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_ONNX_RUNTIME_H */
