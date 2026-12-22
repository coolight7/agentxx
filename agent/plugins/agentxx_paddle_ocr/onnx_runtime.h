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

struct OrtApi;
struct OrtEnv;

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

/// ONNX Runtime 的运行环境: API 表与共享的 OrtEnv
///
/// 上游要求一个进程只建一个环境, 会话创建都用它; 一份运行环境可以给多个
/// 模型共用, 自己持有就不依赖函数内的静态变量。
class OrtRuntime {
public:
    OrtRuntime();
    /// 析构时不释放环境对象: 上游的 CreateEnv 全进程只建一个实例, 多个运行环境
    /// 对象可能拿到同一份环境, 释放会误伤仍在用的会话; 环境留到进程退出。
    ~OrtRuntime();

    OrtRuntime(const OrtRuntime&)            = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    /// 运行库提供的 API 表; 头文件与运行库版本不同时向下找一个双方都支持的版本
    /// - 拿不到时返回空指针, [error] 不为空时写原因
    const OrtApi* api(std::string* error = nullptr) const;

    /// 进程内共享的环境对象; 失败时返回空指针, [error] 写原因
    OrtEnv* env(std::string& error) const;

private:
    struct State;
    std::unique_ptr<State> state_;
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

    /// 换用共享的运行环境 (多个模型共用一份环境)
    /// - 已有会话加载时不替换, 已经建好的会话仍用原来的环境
    /// - [runtime] 为空时什么也不做
    void useRuntime(const std::shared_ptr<OrtRuntime>& runtime);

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
