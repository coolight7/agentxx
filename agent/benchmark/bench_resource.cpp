// 资源基准场景清单与聚合运行
//
// 六个真实轮次长上下文场景的驱动与采样实现在 bench_resource_ctx*.cpp;
// 这里只负责: 场景注册表、单个场景子进程化执行、跨场景报告合并

#include "bench_resource.h"

#include "bench_report.h"
#include "bench_resource_util.h"
#include "bench_util.h"

#include "fmt/format.h"
#include "utilxx_base/env.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace agentxx {
namespace bench {

const std::vector<ResourceSceneEntry>& resourceScenes() {
    // 长上下文场景要跑到累计 2G token (数小时), 单独给足超时
    constexpr int64_t kLongSceneTimeoutMs = 8LL * 3600 * 1000;
    static const std::vector<ResourceSceneEntry> kScenes = {
        {
            "resource_tui_channel_server",
            "Real TUI (FTXUI loop) + in-process Channel + agent; real turns with streaming "
            "replies, live context 100K/200K/400K and cumulative 20M/100M/200M/1G/2G tokens "
            "(compaction at 500K)",
            benchResourceTuiChannelServer,
            true,
            kLongSceneTimeoutMs,
        },
        {
            "resource_tui_ws_server",
            "Real TUI (FTXUI loop) + agentxx server child process over WebSocket; same real "
            "turns and 8 sampling points",
            benchResourceTuiWsServer,
            true,
            kLongSceneTimeoutMs,
        },
        {
            "resource_only_server",
            "agentxx server child process alone (driven by a WS protocol endpoint, no UI and "
            "no client plugins); same real turns and 8 sampling points",
            benchResourceOnlyServer,
            true,
            kLongSceneTimeoutMs,
        },
        {
            "resource_stdio_channel_server",
            "stdio client + in-process Channel + agent; real turns with streaming output, same "
            "8 sampling points",
            benchResourceStdioChannelServer,
            true,
            kLongSceneTimeoutMs,
        },
        {
            "resource_stdio_ws_server",
            "stdio client + agentxx server child process over WebSocket; same real turns and 8 "
            "sampling points",
            benchResourceStdioWsServer,
            true,
            kLongSceneTimeoutMs,
        },
        {
            "resource_ffi",
            "In-process FFI embedding (dlopen libagentxx_shared, C ABI driven); real turns with "
            "streaming events, same 8 sampling points",
            benchResourceFfi,
            true,
            kLongSceneTimeoutMs,
        },
    };
    return kScenes;
}

void benchResourceAll(BenchReporter& reporter) {
    // 聚合运行默认把每个场景放到独立子进程执行, 原因:
    // - 内存基准要求各场景从相同的干净进程基线开始; 同进程连续运行时, 前一场景
    //   的堆 arena/页驻留/峰值 RSS 会污染后一场景的数据
    // - 单个场景崩溃/超时不影响其余场景, 长跑更稳
    // 环境变量 AGENTXX_BENCH_NO_ISOLATE=1 可退回同进程顺序运行 (快速验证用)
    const bool noIsolate = utilxx_base::ApplicationEnv::instance().has("AGENTXX_BENCH_NO_ISOLATE");
    auto       runAllInProcess = [&]() {
        size_t      failedScenes = 0;
        std::string failNotes;
        for (const auto& scene : resourceScenes()) {
            if (!scene.aggregate) {
                continue;
            }
            try {
                scene.run(reporter);
            } catch (const std::exception& e) {
                ++failedScenes;
                failNotes += fmt::format("{}({}); ", scene.name, e.what());
            } catch (...) {
                ++failedScenes;
                failNotes += fmt::format("{}(unknown exception); ", scene.name);
            }
        }
        if (failedScenes > 0) {
            throw std::runtime_error(
                fmt::format("{} resource scene(s) failed: {}", failedScenes, failNotes)
            );
        }
    };
    if (noIsolate) {
        std::cout << "\n[resource] 同进程顺序运行全部场景 (AGENTXX_BENCH_NO_ISOLATE=1)\n";
        runAllInProcess();
        return;
    }

    std::string exePath = currentExecutablePath();
    if (exePath.empty() || !std::filesystem::exists(exePath)) {
        std::cout << "[resource] 无法定位基准可执行文件, 退回同进程顺序运行\n";
        runAllInProcess();
        return;
    }

    auto        tmpDir         = createBenchTempDir("bench_resource_scenes");
    size_t      okScenes       = 0;
    size_t      skippedScenes  = 0;
    size_t      failedScenes   = 0;
    size_t      aggregateCount = 0;
    std::string failNotes;
    const int64_t envTimeoutMs = []() -> int64_t {
        if (auto v
            = utilxx_base::ApplicationEnv::instance().get("AGENTXX_BENCH_CHILD_TIMEOUT_MS");
            v && !v->empty()) {
            const int64_t parsed = std::strtoll(v->c_str(), nullptr, 10);
            if (parsed > 0) {
                return parsed;
            }
        }
        return 0;
    }();

    std::cout << "\n[resource] 每个场景在独立子进程中执行 (输出目录: " << tmpDir.string() << ")\n";
    for (const auto& scene : resourceScenes()) {
        if (!scene.aggregate) {
            continue;
        }
        ++aggregateCount;
        // 超时优先级: 环境变量 > 场景自带超时 > 30 分钟
        const int64_t childTimeoutMs
            = envTimeoutMs > 0 ? envTimeoutMs
                               : (scene.timeoutMs > 0 ? scene.timeoutMs : 30 * 60 * 1000);
        auto            sceneDir = tmpDir / scene.name;
        std::error_code ec;
        std::filesystem::create_directories(sceneDir, ec);

        // 固定报告名: 父进程只读这一个文件, 不再从目录里猜最新的 bench_*.json
        const std::string reportBase = fmt::format("report_{}", scene.name);
        const std::string reportPath = (sceneDir / (reportBase + ".json")).string();
        std::filesystem::remove(reportPath, ec);

        std::cout << "\n-------- [resource] 子进程场景: " << scene.name << " --------\n";
        std::cout.flush();

        SpawnOptions opts;
        opts.workingDir      = std::filesystem::current_path(ec).string();
        opts.createStdinPipe = false; // 子进程不需要 stdin
        opts.env             = {
            {"AGENTXX_BENCH_CHILD",      "1"              },
            {"AGENTXX_BENCH_OUTPUT_DIR", sceneDir.string()},
            {"AGENTXX_BENCH_CHILD_NAME", reportBase         },
        };

        auto child = spawnChildProcess(exePath, {scene.name}, opts);
        if (!child.running) {
            std::cout << "  [resource] 启动子进程失败, 跳过场景 " << scene.name << "\n";
            ++failedScenes;
            failNotes += fmt::format("{}(spawn失败) ", scene.name);
            continue;
        }
        bool        exited = waitChildProcess(
            child,
            static_cast<int>(std::min<int64_t>(childTimeoutMs, INT_MAX))
        );
        std::string failure;
        if (!exited) {
            std::cout << "  [resource] 场景超时, 终止子进程: " << scene.name << "\n";
            stopChildProcess(child);
            failure = "(超时)";
        } else {
            stopChildProcess(child); // 回收句柄/描述符
            if (child.exited && child.exitCode != 0) {
                failure = fmt::format("(exit {})", child.exitCode);
            }
        }
        if (!failure.empty()) {
            std::cout << "  [resource] 场景失败: " << scene.name << " " << failure << "\n";
            ++failedScenes;
            failNotes += fmt::format("{}{} ", scene.name, failure);
        }

        if (!std::filesystem::exists(reportPath)) {
            std::cout << "  [resource] 场景未产出报告: " << scene.name << "\n";
            if (failure.empty()) {
                ++failedScenes;
                failNotes += fmt::format("{}(无报告) ", scene.name);
            }
            continue;
        }
        size_t merged = reporter.mergeResourceResultsFromFile(reportPath);
        if (merged == 0) {
            if (failure.empty()) {
                // 正常退出但没写任何结果: 场景在这个平台/构建上跳过了
                ++skippedScenes;
                std::cout << "  [resource] 场景跳过 (无资源数据): " << scene.name << "\n";
            }
        } else if (failure.empty()) {
            ++okScenes;
            std::cout << "  [resource] 已合并场景 " << scene.name << " 的 " << merged
                      << " 个采样点\n";
        }
    }

    std::cout << fmt::format(
        "\n[resource] 聚合完成: {}/{} 个场景有数据{}{}",
        okScenes,
        aggregateCount,
        skippedScenes > 0 ? fmt::format(", {} 个跳过", skippedScenes) : std::string{},
        failNotes.empty() ? std::string{"\n"} : ("; 异常场景: " + failNotes + "\n")
    );

    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);

    if (failedScenes > 0) {
        throw std::runtime_error(
            fmt::format("{} resource scene(s) failed: {}", failedScenes, failNotes)
        );
    }
}

} // namespace bench
} // namespace agentxx
