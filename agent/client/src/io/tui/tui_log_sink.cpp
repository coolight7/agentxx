#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "utilxx_base/log.h"

namespace agentxx::client {

void TUILogSink::onLog(const utilxx_base::LogEntry& entry) {
    // 日志等级过滤: 低于当前设置的日志等级不入列 (设置弹窗可调整)。
    // Out (stdout 输出类) 恒显示 —— 它是模型输出/工具结果等重要内容,
    // 不受日志等级过滤影响。切换等级后已收集的历史行由外部 (设置弹窗
    // onLogLevelChange 回调) 调用 clear() 清空, 重新按新等级收集。
    const auto minLevel = TUISettings::instance().logLevel();
    if (entry.level != utilxx_base::LogLevel::Out && entry.level < minLevel) {
        return;
    }
    lines_.push_back(Line{entry.level, entry.message});
    trim();
}

void TUILogSink::onDropped(const uint64_t count) {
    // 队列满丢掉的是最新日志: 记一行提示, 让日志视图里能看到"有丢失"
    // (基类默认写 stderr, 在 TUI 全屏界面里会打乱画面)
    std::string text = "[log] queue full: dropped ";
    text += std::to_string(count);
    text += " entries";
    lines_.push_back(Line{utilxx_base::LogLevel::Warn, std::move(text)});
    trim();
}

void TUILogSink::trim() {
    while (lines_.size() > maxLines_) {
        lines_.pop_front();
        ++poppedCount_;
    }
}

std::vector<TUILogSink::Line> TUILogSink::snapshot() const {
    return {lines_.begin(), lines_.end()};
}

void TUILogSink::clear() {
    lines_.clear();
    // 行数与淘汰计数一起归零, 避免空界面按旧计数判定为"无需重建"
    poppedCount_ = 0;
}

} // namespace agentxx::client
