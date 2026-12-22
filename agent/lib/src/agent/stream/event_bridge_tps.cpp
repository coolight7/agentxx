#include "agentxx/agent/stream/event_bridge_tps.h"
#include "agentxx/agent/context.h"

namespace agentxx {
namespace events {

void EventBridgeTps::startTurn() {
    // 重置轮级统计 (上一轮残留: 流已结算, 计数归零)
    turnTokenCount_  = 0.0;
    turnDurationSec_ = 0.0;
    // 重置流级统计 (防御: 上轮异常结束可能未结算)
    startTime_      = {};
    tokenCount_     = 0.0;
    pendingText_.clear();
    lastPushSec_   = 0.0;
    lastPushToken_ = 0.0;
}

void EventBridgeTps::beginStream() {
    startTime_      = std::chrono::steady_clock::now();
    tokenCount_     = 0.0;
    lastPushSec_   = 0.0;
    lastPushToken_ = 0.0;
}

void EventBridgeTps::flushPending() {
    if (!pendingText_.empty()) {
        if (counter_) {
            tokenCount_ += counter_(pendingText_);
        }
        pendingText_.clear();
    }
}

void EventBridgeTps::noteText(std::string_view token) {
    // 累计估算 token 数: 批量估算 (每 16 token 约 64 字节再估, 减少遍历次数)
    pendingText_.append(token);
    constexpr size_t kBatchChars = 64;
    if (pendingText_.size() >= kBatchChars) {
        flushPending();
    }
}

bool EventBridgeTps::settle(agentxx::agent::ContextStats* stats) {
    // 模型调用流结束了: 界面上的速度清零 (无论本流有没有产生速度)
    bool hadTps = false;
    if (stats != nullptr) {
        hadTps     = stats->tps > 0.0;
        stats->tps = 0.0;
    }
    // 结算待折算文本
    flushPending();
    // 无进行中的流 (当前流无 token 输出) 时跳过
    if (tokenCount_ <= 0.0) {
        return hadTps;
    }
    // 将当前流的累计估算 token 与流式耗时累加到轮级统计
    // (耗时仅计 LLM 流式期间, 从首个 token 到节点结束)
    const auto elapsedSec
        = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime_).count();
    turnTokenCount_ += tokenCount_;
    if (elapsedSec > 0.0) {
        turnDurationSec_ += elapsedSec;
    }
    // 重置流级计数 (下一个流重新开始计时)
    startTime_      = {};
    tokenCount_     = 0.0;
    pendingText_.clear();
    lastPushSec_   = 0.0;
    lastPushToken_ = 0.0;
    return hadTps;
}

double EventBridgeTps::takeTurnTps() {
    // 结算可能仍在进行中的流 (异常/取消路径可能未触发节点结束)
    settle(nullptr);
    // 无 LLM 流式输出时返回 0 (如纯工具错误轮)
    if (turnDurationSec_ <= 0.0) {
        turnTokenCount_  = 0.0;
        turnDurationSec_ = 0.0;
        return 0.0;
    }
    const double tps = turnTokenCount_ / turnDurationSec_;
    // 取走后重置, 下一轮重新统计
    turnTokenCount_  = 0.0;
    turnDurationSec_ = 0.0;
    return tps;
}

bool EventBridgeTps::pollWindow(double& windowTps) {
    windowTps = 0.0;
    const auto nowSec
        = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime_).count();
    // 推送间隔未到: 不结算待折算文本, 等下一批或到点时再算
    if (nowSec - lastPushSec_ < pushIntervalSec_) {
        return false;
    }
    flushPending();
    // 最近一个窗口 (推送周期) 内的平均生成速度:
    // 窗口内 token 增量 / 窗口实际时长, 而非自流开始以来的累计平均
    // (累计平均会被早期慢速段平滑, 无法反映当前实际速度)
    const double windowSec = nowSec - lastPushSec_;
    windowTps = (windowSec > 0.0 && tokenCount_ > lastPushToken_)
                    ? (tokenCount_ - lastPushToken_) / windowSec
                    : 0.0;
    lastPushSec_   = nowSec;
    lastPushToken_ = tokenCount_;
    return true;
}

} // namespace events
} // namespace agentxx
