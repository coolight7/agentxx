#include "agentxx-client/io/tui/ui_value_runtime.h"

#include "utilxx_base/log.h"

#include <chrono>
#include <string_view>

namespace agentxx {
namespace client {

UiValueRuntime& uiValueRuntime() {
    // 节点解析失败、缓存满的提示接回终端日志
    static UiValueRuntime runtime([](const std::string_view message) {
        XX_LOGW("[tui] ui value: {}", message);
    });
    return runtime;
}

int64_t uiFrameNowMs() {
    static const auto start = std::chrono::steady_clock::now();
    const auto        now   = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
}

} // namespace client
} // namespace agentxx
