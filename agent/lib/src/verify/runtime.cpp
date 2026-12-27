#include "agentxx/verify/runtime.h"

#include "utilxx_base/log.h"
#include <atomic>
#include <cstdlib>

namespace agentxx::verify {

namespace {

std::atomic<uint8_t>       gCheckLevel{static_cast<uint8_t>(CheckLevel::Medium)};
std::atomic<uint8_t>       gCheckAction{static_cast<uint8_t>(CheckAction::Warn)};
std::atomic<AssertHandler> gAssertHandler{nullptr};
/// 上报计数（诊断包用）
std::atomic<uint64_t>      gRefused{0};
std::atomic<uint64_t>      gMismatches{0};

/// ASCII 大小写不敏感比较 (配置文本只有小写字母, 这里不引第三方字符串工具)
bool equalsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

CheckAction currentAction() noexcept {
    return static_cast<CheckAction>(gCheckAction.load(std::memory_order_relaxed));
}

/// 断言失败: 测试换过回调就调回调 (返回后调用方照常继续), 否则记日志后中止进程
void failAssertion() {
    if (const auto handler = gAssertHandler.load(std::memory_order_relaxed);
        nullptr != handler) {
        handler();
        return;
    }
    XX_LOGE("[verify] runtime check assertion failed, aborting");
    std::abort();
}

} // namespace

RuntimeOptions runtimeOptions() noexcept {
    return RuntimeOptions{
        static_cast<CheckLevel>(gCheckLevel.load(std::memory_order_relaxed)),
        currentAction(),
    };
}

void setRuntimeOptions(RuntimeOptions options) noexcept {
    gCheckLevel.store(static_cast<uint8_t>(options.level), std::memory_order_relaxed);
    gCheckAction.store(static_cast<uint8_t>(options.action), std::memory_order_relaxed);
}

void setAssertHandler(AssertHandler handler) noexcept {
    gAssertHandler.store(handler, std::memory_order_relaxed);
}

bool levelEnabled(CheckLevel level) noexcept {
    return static_cast<uint8_t>(level)
           <= gCheckLevel.load(std::memory_order_relaxed);
}

void check(CheckLevel level, std::string_view what, std::string_view subject, Code code) {
    if constexpr (!kRuntimeChecks) {
        return;
    }
    if (code == Code::Ok || !levelEnabled(level)) {
        return;
    }
    gRefused.fetch_add(1, std::memory_order_relaxed);
    if (currentAction() == CheckAction::Assert) {
        XX_LOGE(
            "[verify] {} refused: {} code={} (assert)",
            what,
            subject,
            codeName(code)
        );
        failAssertion();
        return;
    }
    XX_LOGW("[verify] {} refused: {} code={}", what, subject, codeName(code));
}

void reportMismatch(
    CheckLevel       level,
    std::string_view what,
    std::string_view subject,
    std::string_view detail
) {
    if constexpr (!kRuntimeChecks) {
        return;
    }
    if (!levelEnabled(level)) {
        return;
    }
    gMismatches.fetch_add(1, std::memory_order_relaxed);
    if (currentAction() == CheckAction::Assert) {
        XX_LOGE("[verify] {} mismatch: {} ({}) (assert)", what, subject, detail);
        failAssertion();
        return;
    }
    XX_LOGW("[verify] {} mismatch: {} ({})", what, subject, detail);
}

RuntimeStats runtimeStats() noexcept {
    return RuntimeStats{
        gRefused.load(std::memory_order_relaxed),
        gMismatches.load(std::memory_order_relaxed),
    };
}

void resetRuntimeStats() noexcept {
    gRefused.store(0, std::memory_order_relaxed);
    gMismatches.store(0, std::memory_order_relaxed);
}

std::optional<CheckLevel> checkLevelFromText(std::string_view text) noexcept {
    if (equalsIgnoreCase(text, "low")) {
        return CheckLevel::Low;
    }
    if (equalsIgnoreCase(text, "medium")) {
        return CheckLevel::Medium;
    }
    if (equalsIgnoreCase(text, "high")) {
        return CheckLevel::High;
    }
    return std::nullopt;
}

std::optional<CheckAction> checkActionFromText(std::string_view text) noexcept {
    if (equalsIgnoreCase(text, "warn")) {
        return CheckAction::Warn;
    }
    if (equalsIgnoreCase(text, "assert")) {
        return CheckAction::Assert;
    }
    return std::nullopt;
}

std::string_view checkLevelName(CheckLevel level) noexcept {
    switch (level) {
        case CheckLevel::Low:
            return "low";
        case CheckLevel::Medium:
            return "medium";
        case CheckLevel::High:
            return "high";
    }
    return "medium";
}

std::string_view checkActionName(CheckAction action) noexcept {
    switch (action) {
        case CheckAction::Warn:
            return "warn";
        case CheckAction::Assert:
            return "assert";
    }
    return "warn";
}

} // namespace agentxx::verify
