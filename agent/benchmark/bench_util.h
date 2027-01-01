#pragma once

#include "fmt/format.h"
#include "utilxx_base/env.h"
#include "utilxx_base/json.h"
#include "utilxx_base/system.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace agentxx {
namespace bench {

struct BenchResult {
    std::string name;
    size_t      iterations;
    double      total_ns;
    double      mean_ns;
    double      min_ns;
    double      max_ns;
    double      stddev_ns;
    double      median_ns;
};

// ---------------------------------------------------------------------------
// 内存采样数据结构 (采样实现见 bench_mem_probe.h, 逻辑内存统计见 bench_mem_logical.h)
// ---------------------------------------------------------------------------

/// 进程内存细项 (Linux 从 /proc 读取; Windows 取可获取的部分)
struct ProcMemDetail {
    double   rssMB     = 0.0; ///< 常驻物理内存 (VmRSS / WorkingSet)
    double   pssMB     = 0.0; ///< 按共享比例分摊后的常驻 (仅 Linux; 0 = 未取到)
    double   privateMB = 0.0; ///< 私有内存 (Linux: RssAnon + RssShmem; Windows: PrivateUsage)
    double   privateDirtyMB = 0.0; ///< 私有脏页 (最接近"真实占用"; 仅 Linux)
    double   anonMB         = 0.0; ///< 匿名映射常驻 (仅 Linux)
    double   fileMB         = 0.0; ///< 文件映射常驻 (仅 Linux)
    double   shmemMB        = 0.0; ///< 共享内存常驻 (仅 Linux)
    double   swapMB         = 0.0; ///< 换出量 (仅 Linux)
    double   peakRssMB      = 0.0; ///< 峰值常驻 (VmHWM / PeakWorkingSetSize)
    double   peakVmMB       = 0.0; ///< 峰值虚拟内存 (VmPeak)
    double   vmsizeMB       = 0.0; ///< 当前虚拟内存
    uint64_t threads        = 0;   ///< 线程数
    uint64_t fds            = 0;   ///< 打开的文件描述符 / 句柄数

    double heapInUseMB = 0.0; ///< glibc 堆已分配字节 (mallinfo2.uordblks)
    double heapFreeMB  = 0.0; ///< 空闲但保留在堆内的字节 (fordblks)
    double heapArenaMB = 0.0; ///< 堆向系统申请的总量 (arena)
    double heapMmapMB  = 0.0; ///< mmap 方式分配的大块 (hblkhd)
    bool   heapValid   = false;

    bool valid = false;
};

/// 映射归属类别 (smaps 模块分解用)
enum class MemRegionKind {
    Exe,        ///< 基准测试可执行文件自身 (静态链接的库代码也在其中)
    ProjectLib, ///< 本项目动态库 (libagentxx / libcxx_utilxx / libcxx_pluginxx)
    PluginLib,  ///< 插件动态库 (逐个插件单独一行)
    SystemLib,  ///< 系统库 (libc/libstdc++/libgcc/...)
    DataFile,   ///< 其他文件映射 (sqlite 库文件 / 字体 / 数据文件)
    Heap,       ///< [heap]
    Stack,      ///< [stack] / 线程栈
    Vdso,       ///< [vdso] / [vvar] / [vsyscall]
    Shm,        ///< /dev/shm、memfd 等
    Anon,       ///< 无路径匿名映射
    Other,      ///< 其他
};

/// 模块分解中的一行 (同名同类别段已合并)
struct ModuleMemRow {
    std::string   name; ///< 显示名 (插件名 / 库文件名 / "[heap]" 等)
    std::string   path; ///< 映射路径 (匿名段为空)
    MemRegionKind kind           = MemRegionKind::Other;
    double        sizeMB         = 0.0;
    double        rssMB          = 0.0;
    double        pssMB          = 0.0;
    double        privateDirtyMB = 0.0;
    double        privateCleanMB = 0.0;
    double        sharedMB       = 0.0;
    double        anonMB         = 0.0;
    size_t        regions        = 0;
};

/// 堆与线程栈统计 (Windows: HeapSummary 汇总所有堆 + 栈区扫描; Linux: mallinfo2 + smaps)
/// - 用来把"私有匿名常驻"再拆成"堆里活对象 / 堆已提交含空闲 / 线程栈"
struct HeapStat {
    size_t heapCount   = 0;   ///< 堆个数 (GetProcessHeaps)
    double allocatedMB = 0.0; ///< 活对象字节 (cbAllocated)
    double committedMB = 0.0; ///< 已向系统提交, 含空闲块 (cbCommitted)
    double reservedMB  = 0.0; ///< 预留地址空间 (cbReserved)
    /// 识别到的栈区个数 (Windows 按"紧邻 PAGE_GUARD 保护页"启发式判定, 可能为 0;
    /// 真正的栈内存多数时候归在 anon 里 —— 栈页不在工作集时不体现)
    size_t stackCount = 0;
    double stackMB    = 0.0; ///< 识别到的栈区常驻合计 (MB)
    bool   valid      = false;
};

struct ModuleMemBreakdown {
    std::vector<ModuleMemRow> rows; ///< 按 rss 降序
    double                    totalRssMB = 0.0;
    double                    totalPssMB = 0.0;
    HeapStat                  heap; ///< 堆与线程栈 (heap.valid = false 表示该平台未取到)
    bool                      valid = false;
    std::string               note;
};

/// 逻辑内存行 (数据结构自身字节数; 见 bench_mem_logical.h)
struct LogicalMemRow {
    std::string name;
    size_t      bytes = 0;
    size_t      count = 0;
    std::string note;
};

/// 分阶段采样点
struct MemPhaseSample {
    std::string   label;
    ProcMemDetail mem;
    double        deltaRssMB       = 0.0;
    double        deltaPssMB       = 0.0;
    double        deltaHeapInUseMB = 0.0;
    double        deltaAnonMB      = 0.0;
    double        deltaPrivateMB   = 0.0;
    double        elapsedMs        = 0.0;
    std::string   note;
};

/// CPU 采样窗口结果 (含用户态/内核态时间细分)
struct CpuDelta {
    double busyPct = -1.0; ///< 窗口内平均 CPU 利用率 (占单核百分比)
    double userMs  = 0.0;
    double sysMs   = 0.0;
    double wallMs  = 0.0;
};

/// 资源占用基准测试结果 (内存、CPU、容器大小、Token 等)
struct ResourceResult {
    std::string mode;                 ///< 模式: stdio | ffi | real_tui | server_only | ...
    std::string side;                 ///< 侧: self | server | client
    std::string point;                ///< 采样时机: startup | ctx100k | ctx200k
    double      rssMB         = 0.0;  ///< 常驻物理内存 (MB)
    double      privateMB     = 0.0;  ///< 私有内存 (MB)
    double      cpuIdlePct    = -1.0; ///< 空闲期 CPU 占用百分比 (负数表示未测)
    double      cpuBusyPct    = -1.0; ///< 繁忙/生成期 CPU 占用百分比 (负数表示未测)
    size_t      viewCount     = 0;    ///< view 消息条数
    size_t      viewBytes     = 0;    ///< view 消息近似字节数
    size_t      llmCount      = 0;    ///< llm 消息条数
    size_t      llmBytes      = 0;    ///< llm 消息近似字节数
    size_t      tokens        = 0;    ///< 累计 token 消耗 (长上下文档位场景) 或估算 token 数量
    size_t      contextTokens = 0;    ///< 活上下文 token 数 (长上下文场景采样点)
    size_t      pluginsAgent  = 0;    ///< agent 侧成功加载插件数
    size_t      pluginsClient = 0;    ///< client 侧成功加载插件数
    std::string note;                 ///< 备注 (headless/允差/降级说明等)

    // ---- 扩展指标 (资源基准测试 v2) ----
    ProcMemDetail             mem; ///< 完整内存细项 (含 PSS/堆/峰值/线程/fd)
    CpuDelta                  cpu; ///< CPU 细分 (用户态/内核态)
    double                    trimReclaimableMB = -1.0; ///< malloc_trim 可回收 (MB; -1 = 未测)
    double                    heapFragmentPct   = -1.0; ///< 堆碎片率 (空闲保留 / 堆总量)
    uint64_t                  frames            = 0;    ///< 渲染帧数 (TUI 场景)
    double                    frameAvgMs        = -1.0; ///< 平均帧耗时 (TUI 场景)
    double                    renderBytes       = 0.0;  ///< 渲染输出字节 (TUI 场景)
    std::vector<ModuleMemRow> modules;                  ///< 模块级内存分解 (可选)
    HeapStat                  heapStat;                 ///< 堆/线程栈统计 (Windows 的堆明细走这里)
    std::vector<LogicalMemRow> logical;                 ///< 逻辑内存 (可选)
    std::vector<MemPhaseSample> phases; ///< 分阶段采样 (可选; 挂在每个 mode+side 的首个点)
};

inline const char* memRegionKindName(MemRegionKind kind) {
    switch (kind) {
        case MemRegionKind::Exe:
            return "exe";
        case MemRegionKind::ProjectLib:
            return "project-lib";
        case MemRegionKind::PluginLib:
            return "plugin-lib";
        case MemRegionKind::SystemLib:
            return "system-lib";
        case MemRegionKind::DataFile:
            return "data-file";
        case MemRegionKind::Heap:
            return "heap";
        case MemRegionKind::Stack:
            return "stack";
        case MemRegionKind::Vdso:
            return "vdso";
        case MemRegionKind::Shm:
            return "shm";
        case MemRegionKind::Anon:
            return "anon";
        default:
            return "other";
    }
}

inline std::string fmtNs(double ns) {
    if (ns < 1000.0) {
        return fmt::format("{:.1f} ns", ns);
    } else if (ns < 1'000'000.0) {
        return fmt::format("{:.2f} us", ns / 1000.0);
    } else if (ns < 1'000'000'000.0) {
        return fmt::format("{:.2f} ms", ns / 1'000'000.0);
    } else {
        return fmt::format("{:.3f} s", ns / 1'000'000'000.0);
    }
}

inline void printResult(const BenchResult& r) {
    std::cout << "  [" << r.name << "]\n"
              << "    iterations : " << r.iterations << "\n"
              << "    total      : " << fmtNs(r.total_ns) << "\n"
              << "    mean       : " << fmtNs(r.mean_ns) << "\n"
              << "    median     : " << fmtNs(r.median_ns) << "\n"
              << "    min        : " << fmtNs(r.min_ns) << "\n"
              << "    max        : " << fmtNs(r.max_ns) << "\n"
              << "    stddev     : " << fmtNs(r.stddev_ns) << "\n";
}

/// 打印单条资源结果 (一行摘要 + 内存细项两行)
/// - os 默认 stdout; 真实 TUI 场景期间 fd 1 归 TUI 使用, 可传入延迟输出流
inline void printResourceResult(const ResourceResult& r, std::ostream& os = std::cout) {
    os << fmt::format(
        "  [{:<9}][{:<6}][{:<7}] rss={:>6.2f}MB priv={:>6.2f}MB cpuIdle={:>5.1f}% cpuBusy={:>5.1f}% "
        "view={}/{}KB llm={}/{}KB tok={:<6} plugins={}/{} note={}\n",
        r.mode,
        r.side,
        r.point,
        r.rssMB,
        r.privateMB,
        r.cpuIdlePct >= 0 ? r.cpuIdlePct : 0.0,
        r.cpuBusyPct >= 0 ? r.cpuBusyPct : 0.0,
        r.viewCount,
        r.viewBytes / 1024,
        r.llmCount,
        r.llmBytes / 1024,
        r.tokens,
        r.pluginsAgent,
        r.pluginsClient,
        r.note
    );
    if (r.mem.valid) {
        // 堆细项: Linux 用 mallinfo2 (仅自身进程); Windows 用 HeapSummary 汇总 (同样只限自身)
        std::string heapText;
        if (r.mem.heapValid) {
            heapText = fmt::format(
                "堆在用={:.2f} 堆空闲={:.2f}(碎片{:.1f}%)",
                r.mem.heapInUseMB,
                r.mem.heapFreeMB,
                r.heapFragmentPct >= 0 ? r.heapFragmentPct : 0.0
            );
        } else if (r.heapStat.valid) {
            heapText = fmt::format(
                "堆活对象={:.2f} 已提交={:.2f} 预留={:.2f}",
                r.heapStat.allocatedMB,
                r.heapStat.committedMB,
                r.heapStat.reservedMB
            );
        } else {
            heapText = "堆=n/a(子进程)";
        }
        os << fmt::format(
            "              pss={:.2f} 私脏={:.2f} 匿名={:.2f} 文件={:.2f} 峰值={:.2f} {} "
            "虚拟={:.1f} 线程={} fd={} 可回收={}\n",
            r.mem.pssMB,
            r.mem.privateDirtyMB,
            r.mem.anonMB,
            r.mem.fileMB,
            r.mem.peakRssMB,
            heapText,
            r.mem.vmsizeMB,
            r.mem.threads,
            r.mem.fds,
            r.trimReclaimableMB >= 0 ? fmt::format("{:.2f}MB", r.trimReclaimableMB) : "n/a"
        );
    }
    if (r.cpu.userMs > 0.0 || r.cpu.sysMs > 0.0) {
        os << fmt::format(
            "              cpu: user={:.0f}ms sys={:.0f}ms wall={:.0f}ms\n",
            r.cpu.userMs,
            r.cpu.sysMs,
            r.cpu.wallMs
        );
    }
}

/// 运行环境信息 (写入报告头部, 便于跨机器/跨版本对比)
struct HostInfo {
    std::string system;      ///< 系统名 (utilxx_base::getSystemName)
    std::string exePath;     ///< 被测可执行文件路径
    std::string version;     ///< 版本号
    std::string buildConfig; ///< 构建配置 (Debug/Release 等)
    uint32_t    cpuCores   = 0;
    double      memTotalMB = 0.0;
};

/// 是否运行在"聚合运行的子进程场景"模式 (由父进程设置 AGENTXX_BENCH_CHILD=1):
/// 此时抑制对比摘要与报告写入的提示输出, 避免与父进程输出交错
inline bool benchChildMode() {
    return utilxx_base::ApplicationEnv::instance().has("AGENTXX_BENCH_CHILD");
}

/// 类别名 -> 枚举 (解析报告 JSON 的 `kind` 字段时使用)
inline MemRegionKind memRegionKindFromName(std::string_view name) {
    if (name == "exe") {
        return MemRegionKind::Exe;
    }
    if (name == "project-lib") {
        return MemRegionKind::ProjectLib;
    }
    if (name == "plugin-lib") {
        return MemRegionKind::PluginLib;
    }
    if (name == "system-lib") {
        return MemRegionKind::SystemLib;
    }
    if (name == "data-file") {
        return MemRegionKind::DataFile;
    }
    if (name == "heap") {
        return MemRegionKind::Heap;
    }
    if (name == "stack") {
        return MemRegionKind::Stack;
    }
    if (name == "vdso") {
        return MemRegionKind::Vdso;
    }
    if (name == "shm") {
        return MemRegionKind::Shm;
    }
    if (name == "anon") {
        return MemRegionKind::Anon;
    }
    return MemRegionKind::Other;
}

/// 运行微基准并把结果登记到 reporter (类型需提供 addResult)
template<typename ReporterType, typename Fn>
BenchResult runBench(
    ReporterType&      reporter,
    const std::string& name,
    size_t             iterations,
    Fn&&               fn
) {
    if (iterations == 0) {
        // 0 迭代没有样本: 不访问 durations[0], 也不写进报告
        return BenchResult{name, 0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    }
    std::vector<double> durations;
    durations.reserve(iterations);

    for (size_t i = 0; i < iterations; ++i) {
        auto start = std::chrono::high_resolution_clock::now();
        fn();
        auto   end = std::chrono::high_resolution_clock::now();
        double ns  = std::chrono::duration<double, std::nano>(end - start).count();
        durations.push_back(ns);
    }

    double total_ns = 0;
    double min_ns   = durations[0];
    double max_ns   = durations[0];
    for (auto d : durations) {
        total_ns += d;
        if (d < min_ns) {
            min_ns = d;
        }
        if (d > max_ns) {
            max_ns = d;
        }
    }
    double mean_ns = total_ns / static_cast<double>(iterations);

    double variance = 0;
    for (auto d : durations) {
        double diff  = d - mean_ns;
        variance    += diff * diff;
    }
    double stddev_ns = std::sqrt(variance / static_cast<double>(iterations));

    std::sort(durations.begin(), durations.end());
    double median_ns = durations[iterations / 2];

    BenchResult r;
    r.name       = name;
    r.iterations = iterations;
    r.total_ns   = total_ns;
    r.mean_ns    = mean_ns;
    r.min_ns     = min_ns;
    r.max_ns     = max_ns;
    r.stddev_ns  = stddev_ns;
    r.median_ns  = median_ns;
    reporter.addResult(r);
    return r;
}

/// 每次迭代先调 setup 再计时 (reporter 要求同 runBench)
template<typename ReporterType, typename SetupFn, typename Fn>
BenchResult runBenchWithSetup(
    ReporterType&      reporter,
    const std::string& name,
    size_t             iterations,
    SetupFn&&          setup,
    Fn&&               fn
) {
    if (iterations == 0) {
        return BenchResult{name, 0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    }
    std::vector<double> durations;
    durations.reserve(iterations);

    for (size_t i = 0; i < iterations; ++i) {
        setup();
        auto start = std::chrono::high_resolution_clock::now();
        fn();
        auto   end = std::chrono::high_resolution_clock::now();
        double ns  = std::chrono::duration<double, std::nano>(end - start).count();
        durations.push_back(ns);
    }

    double total_ns = 0;
    double min_ns   = durations[0];
    double max_ns   = durations[0];
    for (auto d : durations) {
        total_ns += d;
        if (d < min_ns) {
            min_ns = d;
        }
        if (d > max_ns) {
            max_ns = d;
        }
    }
    double mean_ns = total_ns / static_cast<double>(iterations);

    double variance = 0;
    for (auto d : durations) {
        double diff  = d - mean_ns;
        variance    += diff * diff;
    }
    double stddev_ns = std::sqrt(variance / static_cast<double>(iterations));

    std::sort(durations.begin(), durations.end());
    double median_ns = durations[iterations / 2];

    BenchResult r;
    r.name       = name;
    r.iterations = iterations;
    r.total_ns   = total_ns;
    r.mean_ns    = mean_ns;
    r.min_ns     = min_ns;
    r.max_ns     = max_ns;
    r.stddev_ns  = stddev_ns;
    r.median_ns  = median_ns;
    reporter.addResult(r);
    return r;
}

} // namespace bench
} // namespace agentxx