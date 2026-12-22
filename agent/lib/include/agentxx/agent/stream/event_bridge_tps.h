#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {
struct ContextStats;
} // namespace agent
} // namespace agentxx

namespace agentxx {
namespace events {

/// EventBridge 的 tps (token/s) 统计: 流级窗口统计 + 轮级平均统计
/// - 只由 EventBridge 在 io 线程调用, 无锁
/// - 流级: 从一次 ModelCall 流开始计时, 累计估算 token 数, 每 [pushInterval]
///   秒算一次窗口平均速度 (窗口内 token 增量 / 窗口时长)
/// - 轮级: 一轮内所有 ModelCall 的累计 token 与累计流式耗时
class EventBridgeTps {
public:
    /// 估算一段文本的 token 数 (由 EventBridge 提供: 优先总线服务, 再回退内置估算)
    using CountFn = std::function<double(std::string_view)>;

    void setCounter(CountFn counter) {
        counter_ = std::move(counter);
    }

    /// 设置推送间隔 (秒); 默认 1 秒
    void setPushInterval(double seconds) {
        pushIntervalSec_ = seconds;
    }

    double pushInterval() const noexcept {
        return pushIntervalSec_;
    }

    /// 轮开始: 清空轮级与流级统计
    void startTurn();

    /// 新 ModelCall 流开始 (节点开始/结束后的首个 token): 重置流级计时与计数
    void beginStream();

    /// 新到的输出文本: 累计待折算文本, 达到批量阈值时折算成 token 数
    void noteText(std::string_view token);

    /// 结算当前流: 把流级计数累加到轮级并清空流级统计
    /// - 同时把会话统计里的 tps 清零 (模型调用流已结束)
    /// - 返回清除前是否确实有速度 (调用方据此补推一次统计, 让界面不再显示旧值)
    bool settle(agentxx::agent::ContextStats* stats);

    /// 取走本轮平均生成速度 (token/s) 并重置轮级统计
    double takeTurnTps();

    /// 到推送间隔时折算窗口速度
    /// - 返回 false = 未到推送时间; true = 已到点并推进窗口
    /// - `windowTps` > 0 表示本窗口有新的速度 (调用方写回会话统计;
    ///   <= 0 表示窗口内没有新 token, 调用方保留上一次的速度)
    bool pollWindow(double& windowTps);

private:
    void flushPending();

    CountFn counter_;

    /// 当前流累计估算 token 数 / 待折算文本 / 上次推送时的进度
    std::chrono::steady_clock::time_point startTime_{};
    double                                tokenCount_     = 0.0;
    std::string                           pendingText_{};
    double                                lastPushSec_    = 0.0;
    double                                lastPushToken_  = 0.0;
    /// 推送间隔 (秒)
    double pushIntervalSec_ = 1.0;

    /// 轮级统计: 本轮累计估算 token 数与累计流式耗时 (秒)
    double turnTokenCount_  = 0.0;
    double turnDurationSec_ = 0.0;
};

} // namespace events
} // namespace agentxx
