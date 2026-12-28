#pragma once

#include "agentxx/verify/code.h"
#include "fmt/format.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

/// 受检模块运行时检查的编译开关: 1 = 参与编译, 0 = 不参与编译 (release 默认)
/// - 由 CMake 选项 AGENTXX_VERIFY_RUNTIME_CHECKS 给出 (Debug 默认开, Release 默认关);
///   没有定义时按 0 处理
#ifndef AGENTXX_VERIFY_RUNTIME
#define AGENTXX_VERIFY_RUNTIME 0
#endif

namespace agentxx::verify {

/// 编译期开关: 关闭时接入点的模块调用与上报整块不参与编译
inline constexpr bool kRuntimeChecks = (AGENTXX_VERIFY_RUNTIME != 0);

/// 检查等级: 按一次检查要花的功夫从小到大
/// - Low:    一次转移的判定码 (O(1)、不分配、不遍历)
/// - Medium: 转移之后核对这一条记录的产品字段与模块记录 (O(1) 的字段比对)
/// - High:   遍历全部记录核对 (随记录数增长, 由周期任务执行)
enum class CheckLevel : uint8_t {
    Low = 0,
    Medium = 1,
    High = 2,
};

/// 判定码不是 Ok (或核对不一致) 时的处理方式
enum class CheckAction : uint8_t {
    Warn = 0,   ///< 记一条警告日志, 行为不变
    Assert = 1, ///< 记一条错误日志后断言失败 (进程中止; 测试可换回调)
};

/// 上报所属的受检模块: 按 what 的第一个词归类, 诊断包按模块分列计数
/// - Tool 对应 what 以 `toolcall` 开头的上报 (工具调用模型 M2Tool)
/// - 认不出第一个词的归到 Other
enum class CheckModule : uint8_t {
    Session = 0,
    Tool,
    Policy,
    Task,
    Event,
    Extension,
    Subscriber,
    Other,
    kCount,
};

/// 按 what 归类: 第一个词是受检模块名 (`session` / `toolcall` / `policy` / `task` /
/// `event` / `extension` / `subscriber`) 归到对应模块, 其余归到 Other
[[nodiscard]] CheckModule checkModuleOf(std::string_view what) noexcept;
/// 模块名 (诊断包与日志用; Tool 返回 `toolcall`)
[[nodiscard]] std::string_view checkModuleName(CheckModule module) noexcept;

/// 运行时检查选项 (进程级; 只在编译开关打开时有意义)
struct RuntimeOptions {
    CheckLevel  level  = CheckLevel::Medium;
    CheckAction action = CheckAction::Warn;
};

/// 当前选项
[[nodiscard]] RuntimeOptions runtimeOptions() noexcept;
/// 设置选项 (启动时按配置调用一次; 读方不加锁)
void setRuntimeOptions(RuntimeOptions options) noexcept;

/// 断言失败时的处理函数 (默认空 = 记日志后 std::abort)
/// - 只给测试换: 换进去的回调返回后, 调用方照常继续 (相当于一次软断言)
using AssertHandler = void (*)();
void setAssertHandler(AssertHandler handler) noexcept;

/// 该等级的检查在当前选项下是否执行 (低 ≤ 中 ≤ 高)
[[nodiscard]] bool levelEnabled(CheckLevel level) noexcept;

/// 上报一次模块判定: 编译开关关闭、判定码是 Ok、等级被过滤时直接返回
/// - 否则按当前处理方式记日志 (断言时再调断言失败处理)
void check(CheckLevel level, std::string_view what, std::string_view subject, Code code);

/// 带格式化主题的上报: 主题只在确实要报告时才格式化 (如 `id={}`)
template <typename... Args>
void checkf(
    [[maybe_unused]] CheckLevel                  level,
    [[maybe_unused]] std::string_view            what,
    [[maybe_unused]] Code                        code,
    [[maybe_unused]] fmt::format_string<Args...> subjectFmt,
    [[maybe_unused]] Args&&... args
) {
    if constexpr (kRuntimeChecks) {
        if (code == Code::Ok || !levelEnabled(level)) {
            return;
        }
        check(level, what, ::fmt::format(subjectFmt, std::forward<Args>(args)...), code);
    }
}

/// 上报产品状态与模块记录的不一致 (核对结果); 等级与处理方式同上
void reportMismatch(CheckLevel level, std::string_view what, std::string_view subject,
                    std::string_view detail);

/// 一个模块的累计计数
struct ModuleRuntimeStats {
    uint64_t refused    = 0; ///< 判定码不是 Ok 的次数 (含断言)
    uint64_t mismatches = 0; ///< 产品状态与模块记录不一致的次数
};

/// 运行时检查的累计计数 (进程内累加; 编译开关关闭时恒为 0)
/// - 诊断包里输出, 用来判断“最近有没有被拒绝、有没有不一致”
struct RuntimeStats {
    uint64_t refused    = 0; ///< 判定码不是 Ok 的次数 (含断言)
    uint64_t mismatches = 0; ///< 产品状态与模块记录不一致的次数
    /// 按模块分列的计数 (下标是 CheckModule 的取值); 各模块合计等于 refused / mismatches
    std::array<ModuleRuntimeStats, static_cast<size_t>(CheckModule::kCount)> byModule{};
};

/// 取某个模块的计数
[[nodiscard]] inline ModuleRuntimeStats moduleRuntimeStats(
    const RuntimeStats& stats,
    CheckModule         module
) noexcept {
    return stats.byModule[static_cast<size_t>(module)];
}

/// 当前计数
[[nodiscard]] RuntimeStats runtimeStats() noexcept;
/// 计数清零 (测试用)
void resetRuntimeStats() noexcept;

/// 配置文本 → 枚举 (大小写不敏感; 认不出返回 nullopt)
[[nodiscard]] std::optional<CheckLevel> checkLevelFromText(std::string_view text) noexcept;
[[nodiscard]] std::optional<CheckAction> checkActionFromText(std::string_view text) noexcept;
/// 枚举 → 配置文本 (日志与文档用)
[[nodiscard]] std::string_view checkLevelName(CheckLevel level) noexcept;
[[nodiscard]] std::string_view checkActionName(CheckAction action) noexcept;

} // namespace agentxx::verify
