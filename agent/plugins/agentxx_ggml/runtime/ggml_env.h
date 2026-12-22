/// ggml 运行环境：初始化一次、列出设备、读取内存。
///
/// 三个引擎共用同一份 ggml，所以这里的初始化在这个插件里只做一次；初始化函数
/// 本身可重复调用（llama.cpp 在内部判断后端是否已经加载），这里仍用实例内的
/// 标记避免重复记录日志。
#pragma once

#include "runtime/engine.h"

#include <cstdint>
#include <string>
#include <vector>

namespace agentxx_ggml {

/// 一个 ggml 后端设备的摘要
struct GgmlDevice {
    std::string name;        ///< 例如 "CPU"、"Vulkan1"
    std::string description; ///< 硬件描述
    int         type = 0;    ///< ggml_backend_dev_type
    int64_t     freeBytes  = -1; ///< -1 表示该设备不报告
    int64_t     totalBytes = -1;
};

class GgmlEnv {
public:
    ~GgmlEnv();

    /// 初始化 ggml 与 llama 后端；重复调用没有副作用
    /// - 给了 [log] 时先安装日志转出：后端注册的日志会在这里打出来，先接住才不会
    ///   直接写 stderr 打乱 TUI 画面
    void ensureInitialized(const LogFn& log = {});

    /// 当前可用设备（顺序与 ggml 注册顺序一致）
    std::vector<GgmlDevice> devices() const;

    /// 有 GPU 类设备时返回 true
    bool hasGpu() const;

    /// 物理内存（字节）；读取失败返回 0
    static int64_t hostTotalBytes();
    static int64_t hostAvailableBytes();

    /// 本进程当前工作集（字节）；读取失败返回 0
    static int64_t processResidentBytes();

    /// 设备列表的一行摘要（写日志用）
    std::string summary() const;

private:
    bool            initialized_  = false;
    bool            logInstalled_ = false; ///< 是否装了自己的日志回调
    UpstreamLogState logState_;            ///< llama 日志回调要用的状态
};

} // namespace agentxx_ggml
