#pragma once

#include <chrono>
#include <cstdint>

namespace agentxx {
namespace agent {

/// 会话持久化节流窗口 (毫秒)
/// - 规则: 首次触发立即写入磁盘; 距上次写入磁盘不足一个窗口的后续触发合并,
///   等下一次触发或轮末强制保存
/// - 展示历史与 LLM 上下文共用同一个窗口长度
inline constexpr int64_t kPersistThrottleMs = 3000;

/// 单调时钟毫秒数 (节流时间戳用, 不受系统时钟调整影响)
inline int64_t persistClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

} // namespace agent
} // namespace agentxx
