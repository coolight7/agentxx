/// agentxx_system 插件 —— 工具实现 (纯函数, 不含 C ABI 胶水)
/// - 从 libagentxx src/tools/system 拆分: agentxx_get_current_datetime 同名同行为
/// - 头文件-only: 插件入口与测试共同包含, 保证插件行为与测试覆盖一致
#pragma once

#include <chrono>
#include <ctime>
#include <fmt/format.h>
#include <format>
#include <string>

namespace agentxx_system_plugin {

namespace detail {

/// 用 C 库 localtime 格式化本地时间 (`YYYY-MM-DD HH:MM:SS`)
/// - tzdb 不可用 (Android NDK / llvm-mingw libc++ / 无 tzdata 环境) 时的降级路径
inline std::string formatLocalTimeByC(std::time_t t) {
    std::tm tmv{};
#if XX_IS_WIN_D
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    return fmt::format(
        "{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}",
        tmv.tm_year + 1900,
        tmv.tm_mon + 1,
        tmv.tm_mday,
        tmv.tm_hour,
        tmv.tm_min,
        tmv.tm_sec
    );
}

/// 用 C 库 gmtime 格式化 UTC 时间 (`YYYY-MM-DD HH:MM:SS`)
///
/// 不依赖 chrono 的格式化支持: Android / llvm-mingw 的 libc++ 没有完整 chrono 支持,
/// 与本地时间的降级路径保持同一套格式化方式。
inline std::string formatUtcTime(std::time_t t) {
    std::tm tmv{};
#if XX_IS_WIN_D
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    return fmt::format(
        "{:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}",
        tmv.tm_year + 1900,
        tmv.tm_mon + 1,
        tmv.tm_mday,
        tmv.tm_hour,
        tmv.tm_min,
        tmv.tm_sec
    );
}

} // namespace detail

/// 获取当前时间描述文本 (原 GetCurrentDateTimeTool::execute_async)
/// - 输出三行: Timestamp 毫秒 / 本地 24 小时制 / UTC 24 小时制
inline std::string currentDatetimeExecute() {
    auto          now     = std::chrono::system_clock::now();
    std::time_t   nowTime = std::chrono::system_clock::to_time_t(now);

    // 本地时间: 优先使用 tzdb (chrono::current_zone), 无 tzdata 环境 (如精简 Android)
    // 会抛异常, 降级为 C 库 localtime 计算
    // NOTE: Android NDK / llvm-mingw libc++ 未实现 chrono tzdb (current_zone/zoned_time 不存在),
    // 属于编译期缺失而非运行时异常, 必须条件编译直接走 localtime 路径
    // (XX_IS_MSVC_D 之外的 Windows 目标即 MinGW 工具链, 与 XX_IS_MINGW_D 同义)
    std::string localTimeStr;
#if XX_IS_ANDROID_D || defined(_LIBCPP_VERSION) || XX_IS_MINGW_D
    localTimeStr = detail::formatLocalTimeByC(nowTime);
#else
    try {
        std::chrono::zoned_time local_time{std::chrono::current_zone(), now};
        localTimeStr = std::format("{:%Y-%m-%d %H:%M:%S}", local_time);
    } catch (...) {
        localTimeStr = detail::formatLocalTimeByC(nowTime);
    }
#endif

    return fmt::format(
        R"_(Timestamp: {} millisecond
Local Time (24Hour): {}
UTC Time (24Hour): {})_",
        // 用 duration_cast 保证跨平台正确 (system_clock 周期在 Windows/Android 上非纳秒)
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count(),
        localTimeStr,
        detail::formatUtcTime(nowTime)
    );
}

} // namespace agentxx_system_plugin
