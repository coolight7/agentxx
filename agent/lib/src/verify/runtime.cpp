#include "agentxx/verify/runtime.h"

#include "utilxx_base/log.h"
#include <array>
#include <atomic>
#include <cstdlib>

namespace agentxx::verify {

namespace {

constexpr size_t kModuleCount = static_cast<size_t>(CheckModule::kCount);
/// 每个模块一份计数 (下标是 CheckModule 的取值)
using ModuleCounters = std::array<std::atomic<uint64_t>, kModuleCount>;

std::atomic<uint8_t> gCheckLevel{static_cast<uint8_t>(CheckLevel::Medium)};
std::atomic<uint8_t> gCheckAction{static_cast<uint8_t>(CheckAction::Warn)};
std::atomic<AssertHandler> gAssertHandler{nullptr};
/// 上报计数（诊断包用）
std::atomic<uint64_t> gRefused{0};
std::atomic<uint64_t> gMismatches{0};
/// 分模块计数（诊断包按模块分列）
ModuleCounters gRefusedByModule{};
ModuleCounters gMismatchesByModule{};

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

void check(
    [[maybe_unused]] CheckLevel level,
    [[maybe_unused]] std::string_view what,
    [[maybe_unused]] std::string_view subject,
    [[maybe_unused]] Code code
) {
    if constexpr (kRuntimeChecks) {
        if (code == Code::Ok || !levelEnabled(level)) {
            return;
        }
        gRefused.fetch_add(1, std::memory_order_relaxed);
        gRefusedByModule[static_cast<size_t>(checkModuleOf(what))]
            .fetch_add(1, std::memory_order_relaxed);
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
}

void reportMismatch(
    [[maybe_unused]] CheckLevel level,
    [[maybe_unused]] std::string_view what,
    [[maybe_unused]] std::string_view subject,
    [[maybe_unused]] std::string_view detail
) {
    if constexpr (kRuntimeChecks) {
        if (!levelEnabled(level)) {
            return;
        }
        gMismatches.fetch_add(1, std::memory_order_relaxed);
        gMismatchesByModule[static_cast<size_t>(checkModuleOf(what))]
            .fetch_add(1, std::memory_order_relaxed);
        if (currentAction() == CheckAction::Assert) {
            XX_LOGE("[verify] {} mismatch: {} ({}) (assert)", what, subject, detail);
            failAssertion();
            return;
        }
        XX_LOGW("[verify] {} mismatch: {} ({})", what, subject, detail);
    }
}

RuntimeStats runtimeStats() noexcept {
    RuntimeStats stats;
    stats.refused    = gRefused.load(std::memory_order_relaxed);
    stats.mismatches = gMismatches.load(std::memory_order_relaxed);
    for (size_t i = 0; i < kModuleCount; ++i) {
        stats.byModule[i].refused    = gRefusedByModule[i].load(std::memory_order_relaxed);
        stats.byModule[i].mismatches = gMismatchesByModule[i].load(std::memory_order_relaxed);
    }
    return stats;
}

void resetRuntimeStats() noexcept {
    gRefused.store(0, std::memory_order_relaxed);
    gMismatches.store(0, std::memory_order_relaxed);
    for (size_t i = 0; i < kModuleCount; ++i) {
        gRefusedByModule[i].store(0, std::memory_order_relaxed);
        gMismatchesByModule[i].store(0, std::memory_order_relaxed);
    }
}

CheckModule checkModuleOf(std::string_view what) noexcept {
    // what 的写法是 "<模块> <动作> ...": 只比较第一个词
    const auto space = what.find(' ');
    const auto word  = what.substr(0, space);
    if (word == "session") {
        return CheckModule::Session;
    }
    if (word == "toolcall") {
        return CheckModule::Tool;
    }
    if (word == "policy") {
        return CheckModule::Policy;
    }
    if (word == "task") {
        return CheckModule::Task;
    }
    if (word == "event") {
        return CheckModule::Event;
    }
    if (word == "extension") {
        return CheckModule::Extension;
    }
    if (word == "subscriber") {
        return CheckModule::Subscriber;
    }
    return CheckModule::Other;
}

std::string_view checkModuleName(CheckModule module) noexcept {
    switch (module) {
        case CheckModule::Session:
            return "session";
        case CheckModule::Tool:
            return "toolcall";
        case CheckModule::Policy:
            return "policy";
        case CheckModule::Task:
            return "task";
        case CheckModule::Event:
            return "event";
        case CheckModule::Extension:
            return "extension";
        case CheckModule::Subscriber:
            return "subscriber";
        case CheckModule::Other:
        case CheckModule::kCount:
            break;
    }
    return "other";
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
