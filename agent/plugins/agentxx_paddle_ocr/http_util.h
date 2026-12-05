/// 在工作线程上等一次主程序网络请求结果
#ifndef AGENTXX_PADDLE_OCR_HTTP_UTIL_H
#define AGENTXX_PADDLE_OCR_HTTP_UTIL_H

#include "agentxx/plugin/api/agent_plugin_kit.h"

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 一次 HTTP 请求的结果
struct HttpResult {
    bool        accepted = false; ///< 请求是否被主程序网络服务受理
    int         status   = 0;     ///< HTTP 状态码
    std::string body;             ///< 文本正文
    std::string bodyBase64;       ///< 二进制正文 (responseType = "bytes")
    std::string error;            ///< 受理失败或请求失败的原因
};

/// 发出一次 HTTP 请求并等结果 (只能在主程序工作线程上调用)
HttpResult httpFetch(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string_view              url,
    std::string_view              method         = "GET",
    std::string_view              jsonBody       = {},
    std::string_view              headersJson    = "{}",
    std::string_view              responseType   = "text",
    int                           timeoutMs      = 30000
);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_HTTP_UTIL_H */
