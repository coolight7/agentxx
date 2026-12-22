#include "runtime/ggml_log.h"

#include "llama.h"

#include <string_view>
#include <utility>

namespace agentxx_ggml {

namespace {

void ggmlLogTrampoline(ggml_log_level level, const char* text, void* userData) {
    if (text == nullptr || userData == nullptr) {
        return;
    }
    auto& state = *static_cast<UpstreamLogState*>(userData);
    // 模型加载时会打上千行 INFO；只把警告与错误送到插件日志，否则 TUI 里会被日志冲满。
    const bool isWarn = level == GGML_LOG_LEVEL_WARN || level == GGML_LOG_LEVEL_ERROR;
    const bool isCont = level == GGML_LOG_LEVEL_CONT;
    LogFn      sink;
    bool       forward = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        sink    = state.sink;
        forward = isWarn || (isCont && state.sinkOpen);
        if (!isCont) {
            state.sinkOpen = isWarn;
        }
    }
    if (!sink || !forward) {
        return;
    }
    // 上游日志常带换行；去掉尾部空行，避免插件日志里出现空行
    std::string_view line{text};
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (!line.empty()) {
        sink(line);
    }
}

} // namespace

void installGgmlLogSink(UpstreamLogState& state, LogFn sink) {
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.sink     = std::move(sink);
        state.sinkOpen = false;
    }
    // llama_log_set 内部同时设置 ggml 的回调，一处入口覆盖两边
    llama_log_set(ggmlLogTrampoline, &state);
}

void clearGgmlLogSink(UpstreamLogState& state) {
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.sink     = {};
        state.sinkOpen = false;
    }
    llama_log_set(nullptr, nullptr);
}

} // namespace agentxx_ggml
