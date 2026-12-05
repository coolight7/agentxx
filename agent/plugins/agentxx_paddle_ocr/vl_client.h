/// PaddleOCR-VL 后端: 经 OpenAI 兼容接口调用 llama.cpp 的 llama-server
#ifndef AGENTXX_PADDLE_OCR_VL_CLIENT_H
#define AGENTXX_PADDLE_OCR_VL_CLIENT_H

#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "ocr_config.h"

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 一次识别请求
struct VlRequest {
    std::string baseUrl;     ///< 例如 http://127.0.0.1:8118/v1
    std::string model;       ///< 请求里的模型名
    std::string prompt;      ///< 提示词
    std::string mimeType;    ///< 图片 MIME
    std::string imageBase64; ///< 图片内容 (base64)
    int         timeoutMs = 120000;
};

/// 一次识别结果
struct VlResult {
    bool        ok = false;
    std::string text;
    std::string error;
};

/// 调用一次 llama-server; 只能在主程序工作线程上调用
VlResult callVlServer(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    const VlRequest&              request
);

/// 生成请求 JSON (单独拿出来便于测试)
std::string buildVlRequestJson(const VlRequest& request);

/// 从响应 JSON 里取正文; 结果带 ``` 围栏时去掉
bool parseVlResponse(std::string_view responseJson, std::string& text, std::string& error);

/// 是否配置了 VL 后端 (有地址, 或允许自动启动)
bool vlConfigured(const VlConfig& config);

/// llama-server 子进程
///
/// 只在配置 `auto_start` 为真时使用; 进程句柄保存在插件实例上下文里,
/// `stop` 时结束。多个插件实例各自管理自己的进程。
class VlServerProcess {
public:
    VlServerProcess() = default;
    ~VlServerProcess();

    VlServerProcess(const VlServerProcess&)            = delete;
    VlServerProcess& operator=(const VlServerProcess&) = delete;

    /// 确保服务可用: 已经在跑就直接返回, 否则按配置启动并等待就绪
    bool ensureRunning(
        const VlConfig&               config,
        const std::string&            modelDir,
        const PluginxxHost*           host,
        const PluginxxNetIface*       net,
        const PluginxxSchedulerIface* scheduler,
        std::string&                  error
    );

    /// 结束自己启动的进程 (幂等)
    void stop();

    bool started() const noexcept { return running_; }

    /// 服务是否已经能响应 health 检查
    static bool healthOk(
        const PluginxxHost*           host,
        const PluginxxNetIface*       net,
        const PluginxxSchedulerIface* scheduler,
        std::string_view              baseUrl,
        int                           timeoutMs
    );

private:
    bool running_ = false;
#if XX_IS_WIN_D
    void* process_ = nullptr; ///< HANDLE
    unsigned long processId_ = 0;
#else
    int processId_ = 0;
#endif
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_VL_CLIENT_H */
