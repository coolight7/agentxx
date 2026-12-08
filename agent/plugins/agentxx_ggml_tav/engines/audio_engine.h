/// audio.cpp 适配：语音识别与语音合成。
///
/// audio.cpp 依赖一份带扩展的 ggml（新的量化类型、图切分接口），与 llama.cpp
/// 使用的 ggml 不能共存于同一份符号空间。因此这里通过它自带的 C ABI 调用：
/// 上游单独编成 audiocpp 动态库，插件只链接导入库并把它放在插件目录旁边。
#pragma once

#include "runtime/engine.h"

#include <memory>
#include <string>

struct audiocpp_registry;

namespace agentxx_ggml_tav {

class AudioEngine {
public:
    AudioEngine(std::string backend, int32_t device, int32_t threads, LogFn log);
    ~AudioEngine();

    /// 建立模型注册表；失败时写 `error`
    bool initialize(std::string& error);

    std::unique_ptr<AudioModel> load(const ModelSpec& spec, std::string& error);

    static std::string version();

private:
    std::string       backend_;
    int32_t           device_  = 0;
    int32_t           threads_ = 0;
    LogFn             log_;
    bool              logInstalled_ = false; ///< 是否装了自己的日志回调
    audiocpp_registry* registry_ = nullptr;
};

} // namespace agentxx_ggml_tav
