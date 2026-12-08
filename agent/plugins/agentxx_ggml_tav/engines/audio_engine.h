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

    /// 改默认后端与设备序号（面板上“更换设备”走这里）
    ///
    /// 只影响之后新建的会话；已经加载的模型把后端存进了自己的会话，
    /// 要让新设置生效得先把模型卸载（见模型池的 unloadAll）。
    void setDefaultDevice(std::string backend, int32_t device);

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
