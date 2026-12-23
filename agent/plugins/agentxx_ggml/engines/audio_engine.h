/// audio.cpp 适配：语音识别与语音合成。
///
/// audio.cpp 依赖一份带扩展的 ggml（新的量化类型、图切分接口），与 llama.cpp
/// 使用的 ggml 不能共存于同一份符号空间。因此这里通过它自带的 C ABI 调用：
/// 上游单独编成 audiocpp 动态库，插件只链接导入库并把它放在插件目录旁边。
#pragma once

#include "runtime/engine.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct audiocpp_registry;

namespace agentxx_ggml {

/// audiocpp（它自己那份 ggml）里可用的一个设备
struct AudioDevice {
    std::string backend; ///< cpu / vulkan / metal
    int32_t     device = 0;
    std::string name;    ///< 设备名（取不到为空）
};

/// audiocpp 日志回调要用的状态；回调在别的线程触发，经互斥量访问
struct AudioLogState {
    UpstreamLogState log;
    /// 日志里认出的设备（后端初始化时打印的那些行）
    std::vector<AudioDevice> devices;
    /// 正在读哪个后端的设备块（空 = 不在设备块里）
    std::string deviceBlock;
};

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
    /// 要让新设置生效得先把模型卸载（见模型池的 unloadIfIdle）。
    void setDefaultDevice(std::string backend, int32_t device);

    /// audiocpp 报过、当前已知的设备
    ///
    /// audiocpp 的 C ABI 没有“列出设备”的接口，这里是它初始化后端时打印的
    /// 日志里认出来的（Vulkan / Metal）；一条都没认到时返回空。
    /// CPU 不在里面：用插件自己那份 ggml 的设备表就行。
    std::vector<AudioDevice> devices() const;

    static std::string version();

private:
    std::string       backend_;
    int32_t           device_  = 0;
    int32_t           threads_ = 0;
    /// 默认后端与设备会被 IO 线程改、被队列线程读
    mutable std::mutex deviceMutex_;
    LogFn             log_;
    bool              logInstalled_ = false; ///< 是否装了自己的日志回调
    mutable AudioLogState logState_; ///< 日志回调要用的状态与设备表
    audiocpp_registry* registry_ = nullptr;
};

} // namespace agentxx_ggml
