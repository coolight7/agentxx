#pragma once

#include "agentxx/base/data_paths.h"
#include "agentxx/base/runtime_flags.h"
#include "agentxx/util/exception.h"
#include "fmt/format.h"
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace agentxx {
namespace agent {

class AgentConfigStatic {
public:

    AgentConfigStatic(int _);

    /// 基准统计开关 (进程级全局标记, 默认关闭)
    /// - 关闭时 (正常使用) 全部性能统计代码不执行, 既不读时钟也不累加计数,
    ///   调用方在热路径上只多一次原子读, 无其他开销
    /// - 打开后才会采集性能统计数据, 如 TUI 每帧渲染耗时
    ///   (见 `TUIClientAgentIO::frameStats`)
    /// - 由基准程序 [agentxx_benchmark] 启动时打开; 现场诊断也可手动
    ///   [setEnableBenchmark] 打开
    /// - 线程安全: 原子读写, 可在任意线程开关
    inline static std::atomic<bool> enableBenchmark{false};

    /// 基准统计是否启用 (热路径高频调用: 仅一次无等待原子读)
    inline static bool benchmarkEnabled() noexcept {
        return enableBenchmark.load(std::memory_order_relaxed);
    }

    /// 设置基准统计开关
    /// - `enabled`: true = 启用性能统计采集
    /// - 返回设置前的旧值
    inline static bool setEnableBenchmark(bool enabled) noexcept {
        return enableBenchmark.exchange(enabled, std::memory_order_relaxed);
    }

    /// 开发者模式开关 (进程级全局标记, 默认关闭; 启动期读取配置后冻结)
    /// - 变量本体在 `agentxx/base/runtime_flags.h` 的 `base::devMode`: 功能埋点 (feature)
    ///   也读它, 但 feature 不依赖 agent; 这里引用同一个变量, 赋值与读取用法不变
    /// - 开启时才收集“记录数据”: 功能埋点调用统计 / 通知派发记录 / 埋点成功调用的一行日志
    /// - **只控制记录数据的收集, 不改变任何行为** (实现链 / 值缓存策略 / 超时 / 日志级别都不受影响)
    /// - 与 benchmark 标记同一做法: 配置里声明 (yaml `dev_mode` / FFI `devMode` /
    ///   命令行 `--dev`), 启动时写到本变量, 库内热路径只读它
    inline static bool& devMode = base::devMode;

    /// 默认数据根目录名 (置于用户主目录下); 路径解析实现见 `agentxx/base/data_paths.h`
    inline static constexpr std::string_view agentxxDataDirPath = base::agentxxDataDirPath;

    /// yaml data_dir 关键字: 使用当前系统数据目录 (平台惯例)
    inline static constexpr std::string_view kDefaultDataDirKey = base::kDefaultDataDirKey;

    /// 系统数据目录 (平台惯例); 见 `agentxx/base/data_paths.h`
    inline static std::string systemDataDir() noexcept {
        return base::systemDataDir();
    }

    /// 获取用户主目录 (Unix: $HOME, Windows: %USERPROFILE%); 未设置返回空串
    inline static std::string getUserHomeDir() noexcept {
        return base::getUserHomeDir();
    }

    /// 默认数据根目录: ~/.agentxx/ (取不到用户主目录时回退系统临时目录)
    inline static std::string defaultDataDir() noexcept {
        return base::defaultDataDir();
    }

    /// 数据根目录: dataDir 为空时使用默认 ~/.agentxx/
    inline static std::string getDataDir(std::string_view dataDir) noexcept {
        return base::getDataDir(dataDir);
    }

    /// sqlite 数据目录: {dataDir}/sqlite/
    inline static std::string getSqliteDir(std::string_view dataDir) noexcept {
        return base::getSqliteDir(dataDir);
    }

    /// 会话数据目录: {dataDir}/sqlite/sessions/
    inline static std::string getSessionsDir(std::string_view dataDir) noexcept {
        return base::getSessionsDir(dataDir);
    }

    /// 全局设置数据库路径: {dataDir}/sqlite/global.db
    inline static std::string getGlobalSettingsDbPath(std::string_view dataDir) noexcept {
        return base::getGlobalSettingsDbPath(dataDir);
    }
    inline static std::string getResultPath(std::string_view parent) noexcept {
        return fmt::format("{}/results/{}", agentxxDataDirPath, parent);
    }

    inline static std::string getCurrentWorkPath() noexcept {
        return agentxx::util::catchError<std::string>(
            []() -> std::string {
                return std::filesystem::current_path().generic_string();
            },
            [](std::string errinfo) -> std::string {
                XX_LOGW("AgentConfigStatic::getCurrentWorkPath() faild: {}", errinfo);
                return "";
            }
        );
    }
};

} // namespace agent
} // namespace agentxx