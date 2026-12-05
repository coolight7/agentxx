/// ONNX Runtime 的轻量封装: 动态加载动态库, 只用一个输入做一次前向
///
/// 只依赖 ONNX Runtime 的 C API 头, 运行期按路径加载 `onnxruntime.dll`
/// (Linux/macOS 为 `libonnxruntime.so` / `.dylib`), 不需要导入库。
#ifndef AGENTXX_PADDLE_OCR_ONNX_ENGINE_H
#define AGENTXX_PADDLE_OCR_ONNX_ENGINE_H

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct OrtApi;
struct OrtEnv;
struct OrtSession;
struct OrtSessionOptions;

namespace agentxx_paddle_ocr {

/// 一个 float32 张量
struct FloatTensor {
    std::vector<int64_t> shape;
    std::vector<float>   data;

    size_t elementCount() const noexcept { return data.size(); }
};

/// 单个 ONNX 模型会话
///
/// - `load` 可重复调用: 路径相同时直接返回, 路径变化时重新加载;
/// - `run` 允许来自不同工作线程, 内部按会话加锁 (ONNX Runtime 会话本身可并发,
///   但同一插件实例共用一块输入/输出缓冲, 串行更省内存)。
class OnnxEngine {
public:
    OnnxEngine() = default;
    ~OnnxEngine();

    OnnxEngine(const OnnxEngine&)            = delete;
    OnnxEngine& operator=(const OnnxEngine&) = delete;

    /// 加载模型
    /// - [libraryPath] 为空时先按插件所在目录找 `onnxruntime.dll`, 再交给系统搜索
    bool load(
        const std::string& libraryPath,
        const std::string& modelPath,
        std::string&       error
    );

    bool loaded() const noexcept { return session_ != nullptr; }

    /// 最近一次成功加载的模型路径 (用于判断是否需要重新加载)
    const std::string& modelPath() const noexcept { return loadedModelPath_; }

    /// 输入名称 (第一个输入)
    const std::string& inputName() const noexcept { return inputName_; }

    /// 输出名称 (按模型顺序)
    const std::vector<std::string>& outputNames() const noexcept { return outputNames_; }

    /// 执行一次前向; 输入必须是 float32, 形状与模型输入一致 (batch 固定为 1)
    bool run(const FloatTensor& input, std::vector<FloatTensor>& outputs, std::string& error);

    /// 释放会话与动态库
    void unload();

private:
    bool loadLibrary(const std::string& path, std::string& error);
    bool bindApi(std::string& error);
    bool createSession(const std::string& modelPath, std::string& error);
    /// 释放资源; 调用方必须已持有 mutex_
    void unloadLocked();

    void*                 library_ = nullptr;
    const OrtApi*         api_     = nullptr;
    OrtEnv*               env_     = nullptr;
    OrtSessionOptions*    options_ = nullptr;
    OrtSession*           session_ = nullptr;
    std::string           inputName_;
    std::vector<std::string> outputNames_;
    std::string           loadedModelPath_;
    std::string           loadedLibraryPath_;
    std::mutex            mutex_;
};

/// 把 UTF-8 字符串转成 ONNX Runtime 在 Windows 上要求的宽字符路径
std::wstring utf8ToWide(std::string_view text);

/// 插件自身动态库所在目录 (找不到时返回空)
std::string moduleDirectory();

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_ONNX_ENGINE_H */
