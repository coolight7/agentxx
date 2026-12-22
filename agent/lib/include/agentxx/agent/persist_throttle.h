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

/// 节流写盘状态 (展示历史与 LLM 上下文各持一个)
/// - 首次触发立即写出; 距上次写出不足一个窗口的后续触发合并,
///   等下一次触发或调用方强制保存时再写出
class ThrottledPersist {
public:
    /// 本次触发是否应立即写出 (从未写出, 或距上次写出已满一个窗口)
    bool due() const noexcept {
        return lastMs_ == 0 || persistClockMs() - lastMs_ >= kPersistThrottleMs;
    }

    /// 距上次写出是否已满一个窗口 (从未写出时返回 false)
    bool windowElapsed() const noexcept {
        return lastMs_ != 0 && persistClockMs() - lastMs_ >= kPersistThrottleMs;
    }

    /// 记一次实际写出并重新计时 (立即保存与强制保存后调用)
    void markSaved() noexcept {
        lastMs_ = persistClockMs();
    }

private:
    /// 上次实际写出的单调时钟毫秒数 (0 = 本进程内尚未写出)
    int64_t lastMs_ = 0;
};

} // namespace agent
} // namespace agentxx
