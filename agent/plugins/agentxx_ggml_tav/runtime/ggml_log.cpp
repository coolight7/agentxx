#include "runtime/ggml_log.h"

#include "llama.h"

#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx_ggml_tav {

namespace {

/// ggml / llama 的日志回调都是进程级的；这里用一个全局落点把日志转给插件日志。
/// 多个插件实例只会影响"日志写到哪"，不参与模型状态，因此用互斥量保护即可。
std::mutex g_logMutex;
LogFn      g_logSink;
/// 上一条转发的日志是否是警告以上；用于决定连续行（CONT）是否跟着转发
bool g_logSinkOpen = false;

void ggmlLogTrampoline(ggml_log_level level, const char* text, void*) {
    if (text == nullptr) {
        return;
    }
    // 模型加载时会打上千行 INFO；只把警告与错误送到插件日志，否则 TUI 里会被日志冲满。
    const bool isWarn = level == GGML_LOG_LEVEL_WARN || level == GGML_LOG_LEVEL_ERROR;
    const bool isCont = level == GGML_LOG_LEVEL_CONT;
    LogFn      sink;
    bool       forward = false;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        sink    = g_logSink;
        forward = isWarn || (isCont && g_logSinkOpen);
        if (!isCont) {
            g_logSinkOpen = isWarn;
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

void installGgmlLogSink(LogFn sink) {
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_logSink     = std::move(sink);
        g_logSinkOpen = false;
    }
    // llama_log_set 内部同时设置 ggml 的回调，一处入口覆盖两边
    llama_log_set(ggmlLogTrampoline, nullptr);
}

void clearGgmlLogSink() {
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_logSink     = {};
        g_logSinkOpen = false;
    }
    llama_log_set(nullptr, nullptr);
}

} // namespace agentxx_ggml_tav
