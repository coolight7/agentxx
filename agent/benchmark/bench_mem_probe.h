#pragma once

// 资源基准测试的内存探测工具:
// - 进程内存细项 (RSS / PSS / 私有 / 匿名 / 文件映射 / 峰值 / 线程 / 文件句柄)
// - glibc 堆统计 (在用 / 空闲 / 向系统申请量 / 碎片率) 与 malloc_trim 可回收量
// - 模块级常驻内存分解 (可执行文件 / 工具库 / 各插件 / 系统库 / 堆 / 栈 / 匿名)
//    Linux 读 /proc/<pid>/smaps; Windows 用 VirtualQueryEx + QueryWorkingSetEx 逐页统计
// - 分阶段采样追踪 (每个阶段相对上一阶段的增量, 用于定位内存归属)
//
// 说明:
// - Linux 上读取 /proc 获取全部细项; Windows 取可获取的部分 (工作集/私有/峰值/句柄/模块分解);
//   macOS 经 Mach 接口取常驻/峰值/私有(internal_page_count, ≈ top 的 RES-SHR)/线程/句柄
//   (PSS 与私有脏页是平台专有定义, macOS 上为 0)
// - 堆统计 (Linux mallinfo2 / macOS malloc_zone_statistics / Windows HeapSummary)
//   只能查询**自身进程**, 采样子进程时不可用
// - smaps/地址空间扫描开销 ~ 数毫秒 (与映射/区域数量相关), 仅在阶段性采样点调用

#include "bench_util.h"

#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if XX_IS_WIN_D
#ifndef NOMINMAX
#define NOMINMAX
#endif
// 注意: windows.h 必须放在其他 Windows 头文件 (psapi.h / tlhelp32.h) 之前,
// 这些头文件只包含 winapifamily.h, 依赖 windows.h 提供 BOOL/DWORD/HANDLE 等基础类型;
// 同时用 WIN32_LEAN_AND_MEAN 阻止 windows.h 引入旧版 winsock.h (asio 要求 winsock2.h)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <heapapi.h>
// ---
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
// malloc.h (mallinfo2) 仅 glibc 提供; macOS/iOS 用 malloc/malloc.h 且无 mallinfo2
// (下方堆统计已用 __GLIBC__ 守卫), 故这些平台不引入
#if !XX_IS_MACOS_D && !XX_IS_IOS_D
#include <malloc.h>
#endif
#if XX_IS_MACOS_D || XX_IS_IOS_D
#include <mach-o/dyld.h> // _NSGetExecutablePath: macOS 无 /proc/self/exe
// 内存/CPU 时间: 本平台没有 /proc, 改用 Mach 内核接口 (task_info / proc_pidinfo)
#include <mach/mach.h>
#include <mach/task_info.h>
#include <mach/thread_act.h>
#include <malloc/malloc.h> // malloc_zone_statistics: 代替 glibc 的 mallinfo2
#if XX_IS_MACOS_D
#include <libproc.h> // proc_pidinfo: 采样子进程 (iOS 沙盒不允许, 只有自身进程)
#endif
#endif
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace agentxx {
namespace bench {

// ---------------------------------------------------------------------------
// 0. 基础工具 (进程 id / 文件读取)
// ---------------------------------------------------------------------------

inline uint32_t currentProcessId() {
#if XX_IS_WIN_D
    return static_cast<uint32_t>(::GetCurrentProcessId());
#else
    return static_cast<uint32_t>(getpid());
#endif
}

/// 规范化进程 id: 0 表示自身进程
inline uint32_t normalizePid(uint32_t pid) {
    return (pid == 0) ? currentProcessId() : pid;
}

inline bool isSelfPid(uint32_t pid) {
    return normalizePid(pid) == currentProcessId();
}

/// 读取整个文件 (失败返回空串; 仅用于 /proc 小文件与统计文件)
inline std::string readWholeFile(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

/// 当前可执行文件绝对路径 (取不到时返回空串)
inline std::string currentExecutablePath() {
#if XX_IS_WIN_D
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size()) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    // 宽字符路径必须经 UTF-8 转换: 直接按字节窄化会丢掉非 ASCII 字符
    // (pathToUtf8Generic 同时把分隔符统一成 '/')
    return utilxx_base::pathToUtf8Generic(std::filesystem::path{buf});
#elif XX_IS_MACOS_D || XX_IS_IOS_D
    // macOS/iOS 无 /proc, 用 dyld 提供的自身可执行路径 (_NSGetExecutablePath)
    uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        return {};
    }
    std::string raw(size, '\0');
    if (::_NSGetExecutablePath(raw.data(), &size) != 0) {
        return {};
    }
    // 解析符号链接/相对路径, 得到绝对路径 (失败则退回原值)
    char resolved[4096] = {0};
    if (::realpath(raw.c_str(), resolved) != nullptr) {
        return std::string(resolved);
    }
    return raw;
#else
    char    buf[4096] = {0};
    ssize_t n         = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) {
        return {};
    }
    return std::string(buf, static_cast<size_t>(n));
#endif
}

/// 指定进程的可执行文件路径 (自身读取 /proc/self/exe; 子进程读 /proc/<pid>/exe)
inline std::string processExecutablePath(uint32_t pid = 0) {
    uint32_t actualPid = normalizePid(pid);
    if (isSelfPid(actualPid)) {
        return currentExecutablePath();
    }
#if XX_IS_WIN_D
    std::string out;
    HANDLE      h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, actualPid);
    if (h) {
        char  buf[MAX_PATH * 2] = {0};
        DWORD len               = MAX_PATH;
        if (::QueryFullProcessImageNameA(h, 0, buf, &len)) {
            out.assign(buf, len);
            std::replace(out.begin(), out.end(), '\\', '/');
        }
        ::CloseHandle(h);
    }
    return out;
#else
    char    buf[4096] = {0};
    ssize_t n
        = ::readlink(("/proc/" + std::to_string(actualPid) + "/exe").c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) {
        return {};
    }
    std::string out(buf, static_cast<size_t>(n));
    auto        deleted = out.find(" (deleted)");
    if (deleted != std::string::npos) {
        out.resize(deleted);
    }
    return out;
#endif
}

// ---------------------------------------------------------------------------
// 1. 进程内存细项
// ---------------------------------------------------------------------------

#if XX_IS_WIN_D

inline ProcMemDetail sampleProcMemDetail(uint32_t pid = 0) {
    ProcMemDetail out;
    uint32_t      actualPid = normalizePid(pid);

    HANDLE h = isSelfPid(actualPid)
                   ? ::GetCurrentProcess()
                   : ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, actualPid);
    if (!h) {
        return out;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (::GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        out.rssMB     = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        out.peakRssMB = static_cast<double>(pmc.PeakWorkingSetSize) / (1024.0 * 1024.0);
        out.privateMB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        out.peakVmMB  = static_cast<double>(pmc.PagefileUsage) / (1024.0 * 1024.0);
        out.vmsizeMB  = static_cast<double>(pmc.PagefileUsage) / (1024.0 * 1024.0);
        out.valid     = true;
    }
    DWORD handleCount = 0;
    if (::GetProcessHandleCount(h, &handleCount)) {
        out.fds = handleCount;
    }
    if (!isSelfPid(actualPid)) {
        ::CloseHandle(h);
    }

    // 线程数: 遍历系统线程快照统计归属该进程的线程
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (::Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == actualPid) {
                    ++out.threads;
                }
            } while (::Thread32Next(snap, &te));
        }
        ::CloseHandle(snap);
    }
    return out;
}

#elif XX_IS_MACOS_D || XX_IS_IOS_D // ----------------------- macOS / iOS -----------------------

/// macOS/iOS: 本平台没有 /proc, 内存经 Mach 内核接口读取
///
/// - 自身进程: `task_info(MACH_TASK_BASIC_INFO)` 给常驻/峰值常驻/虚拟大小;
///   `task_info(TASK_VM_INFO)` 的 `internal` 是"不与其它进程共享的字节",
///   统计方式接近 `top` 显示的 RES-SHR (README 内存表用的就是这个); `phys_footprint`
///   是活动监视器"内存"列的值, 这里不单独记录
/// - 其它进程: `proc_pidinfo(PROC_PIDTASKINFO)` 只给常驻/虚拟大小, 私有量按常驻计
/// - PSS / 私有脏页 / 换出量没有对应接口, 保持 0; 堆统计用 `malloc_zone_statistics`
inline ProcMemDetail sampleProcMemDetail(uint32_t pid = 0) {
    ProcMemDetail out;
    uint32_t      actualPid = normalizePid(pid);
    constexpr double kMB    = 1024.0 * 1024.0;

    if (isSelfPid(actualPid)) {
        mach_task_basic_info_data_t basic{};
        mach_msg_type_number_t      count = MACH_TASK_BASIC_INFO_COUNT;
        if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                        reinterpret_cast<task_info_t>(&basic), &count)
            != KERN_SUCCESS) {
            return out;
        }
        out.rssMB     = static_cast<double>(basic.resident_size) / kMB;
        out.peakRssMB = static_cast<double>(basic.resident_size_max) / kMB;
        out.vmsizeMB  = static_cast<double>(basic.virtual_size) / kMB;

        task_vm_info_data_t    vm{};
        mach_msg_type_number_t vmCount = TASK_VM_INFO_COUNT;
        if (::task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm),
                        &vmCount)
            == KERN_SUCCESS) {
            // internal = 不与其它进程共享的字节 (统计方式接近 top 的 RES-SHR),
            // external = 文件/共享映射字节; 与 resident_size 对不齐时以常驻为上限
            out.privateMB = static_cast<double>(vm.internal) / kMB;
            if (out.privateMB > out.rssMB) {
                out.privateMB = out.rssMB;
            }
            if (out.privateMB <= 0.0) {
                out.privateMB = out.rssMB;
            }
            out.privateDirtyMB = out.privateMB;
            out.anonMB         = out.privateMB;
            out.fileMB         = static_cast<double>(vm.external) / kMB;
        } else {
            out.privateMB = out.rssMB;
        }

        // 线程数: task_threads 返回的数组需要随后释放
        thread_act_array_t     threadList  = nullptr;
        mach_msg_type_number_t threadCount = 0;
        if (::task_threads(mach_task_self(), &threadList, &threadCount) == KERN_SUCCESS) {
            out.threads = threadCount;
            ::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threadList),
                            sizeof(thread_act_t) * threadCount);
        }

        // 堆统计: size_in_use = 已分配在用, size_allocated = 向系统拿到的总量
        malloc_statistics_t st{};
        ::malloc_zone_statistics(::malloc_default_zone(), &st);
        out.heapInUseMB = static_cast<double>(st.size_in_use) / kMB;
        out.heapArenaMB = static_cast<double>(st.size_allocated) / kMB;
        out.heapFreeMB  = std::max(0.0, out.heapArenaMB - out.heapInUseMB);
        out.heapValid   = true;

        out.valid = true;
    }
#if XX_IS_MACOS_D
    else {
        struct proc_taskinfo pti{};
        if (::proc_pidinfo(static_cast<int>(actualPid), PROC_PIDTASKINFO, 0, &pti, sizeof(pti))
            <= 0) {
            return out;
        }
        out.rssMB     = static_cast<double>(pti.pti_resident_size) / kMB;
        out.vmsizeMB  = static_cast<double>(pti.pti_virtual_size) / kMB;
        out.privateMB = out.rssMB;
        out.threads   = static_cast<uint64_t>(pti.pti_threadnum);
        out.valid     = true;
    }
#endif

#if XX_IS_MACOS_D
    // 打开的文件描述符数: 先问长度再按元素大小换算条数
    int fdBytes = ::proc_pidinfo(static_cast<int>(actualPid), PROC_PIDLISTFDS, 0, nullptr, 0);
    if (fdBytes > 0) {
        out.fds = static_cast<uint64_t>(fdBytes / static_cast<int>(sizeof(struct proc_fdinfo)));
    }
#endif
    return out;
}

#else // ------------------------------ Linux / Android ------------------------------

/// 解析 /proc/<pid>/status (键值对, 值形如 "1234 kB")
inline ProcMemDetail sampleProcMemDetail(uint32_t pid = 0) {
    ProcMemDetail out;
    uint32_t      actualPid = normalizePid(pid);

    std::string status = readWholeFile("/proc/" + std::to_string(actualPid) + "/status");
    if (status.empty()) {
        return out;
    }

    auto parseKb = [](std::string_view value) -> double {
        // 输入形如 "  12345 kB"; 取数字部分
        double             num = 0.0;
        std::string        tmp(value);
        std::istringstream iss(tmp);
        iss >> num;
        return num / 1024.0; // kB -> MB
    };

    std::istringstream iss(status);
    std::string        line;
    while (std::getline(iss, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            out.rssMB = parseKb(line.substr(6));
        } else if (line.rfind("VmHWM:", 0) == 0) {
            out.peakRssMB = parseKb(line.substr(6));
        } else if (line.rfind("VmSize:", 0) == 0) {
            out.vmsizeMB = parseKb(line.substr(7));
        } else if (line.rfind("VmPeak:", 0) == 0) {
            out.peakVmMB = parseKb(line.substr(7));
        } else if (line.rfind("VmSwap:", 0) == 0) {
            out.swapMB = parseKb(line.substr(7));
        } else if (line.rfind("RssAnon:", 0) == 0) {
            out.privateMB += parseKb(line.substr(8));
            out.anonMB     = out.privateMB;
        } else if (line.rfind("RssFile:", 0) == 0) {
            out.fileMB = parseKb(line.substr(8));
        } else if (line.rfind("RssShmem:", 0) == 0) {
            out.shmemMB    = parseKb(line.substr(9));
            out.privateMB += out.shmemMB;
        } else if (line.rfind("Threads:", 0) == 0) {
            std::istringstream vs(line.substr(8));
            vs >> out.threads;
        }
    }
    out.valid = true;
    if (out.privateMB <= 0.0) {
        out.privateMB = out.rssMB;
    }

    // PSS / 私有脏页: smaps_rollup 一次读取即可 (Linux 4.14+), 缺失时回退逐段累加
    std::string rollup = readWholeFile("/proc/" + std::to_string(actualPid) + "/smaps_rollup");
    if (!rollup.empty()) {
        std::istringstream rs(rollup);
        while (std::getline(rs, line)) {
            if (line.rfind("Pss:", 0) == 0) {
                out.pssMB = parseKb(line.substr(4));
            } else if (line.rfind("Private_Dirty:", 0) == 0) {
                out.privateDirtyMB = parseKb(line.substr(14));
            } else if (line.rfind("Anonymous:", 0) == 0) {
                out.anonMB = parseKb(line.substr(10));
            }
        }
    }

    // 文件描述符数量
    DIR* dir = ::opendir(("/proc/" + std::to_string(actualPid) + "/fd").c_str());
    if (dir) {
        uint64_t count = 0;
        while (::readdir(dir) != nullptr) {
            ++count;
        }
        ::closedir(dir);
        out.fds = (count >= 2) ? (count - 2) : count; // 去掉 "." 与 ".."
    }

    // glibc 堆统计: 仅对自身进程有意义 (mallinfo2 查询的是调用进程)
    if (isSelfPid(actualPid)) {
#if defined(__GLIBC__)
        struct mallinfo2 mi = ::mallinfo2();
        out.heapInUseMB     = static_cast<double>(mi.uordblks) / (1024.0 * 1024.0);
        out.heapFreeMB      = static_cast<double>(mi.fordblks) / (1024.0 * 1024.0);
        out.heapArenaMB     = static_cast<double>(mi.arena) / (1024.0 * 1024.0);
        out.heapMmapMB      = static_cast<double>(mi.hblkhd) / (1024.0 * 1024.0);
        out.heapValid       = true;
#endif
    }
    return out;
}

#endif

/// 多次采样取 RSS 中位数 (抑制抖动); 每轮间隔 intervalMs
inline ProcMemDetail
    sampleProcMemDetailMedian(uint32_t pid = 0, size_t times = 3, int intervalMs = 30) {
    std::vector<ProcMemDetail> samples;
    samples.reserve(times);
    for (size_t i = 0; i < times; ++i) {
        auto s = sampleProcMemDetail(pid);
        if (s.valid) {
            samples.push_back(s);
        }
        if (i + 1 < times) {
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
        }
    }
    if (samples.empty()) {
        return sampleProcMemDetail(pid);
    }
    std::sort(samples.begin(), samples.end(), [](const ProcMemDetail& a, const ProcMemDetail& b) {
        return a.rssMB < b.rssMB;
    });
    return samples[samples.size() / 2];
}

/// 堆碎片率 = 空闲保留字节 / 堆总量; -1 表示不可用 (非自身进程/非 glibc)
inline double heapFragmentPercent(const ProcMemDetail& m) {
    if (!m.heapValid) {
        return -1.0;
    }
    double total = m.heapInUseMB + m.heapFreeMB;
    if (total <= 0.0) {
        return 0.0;
    }
    return m.heapFreeMB * 100.0 / total;
}

/// malloc_trim(0) 后 RSS 下降量 (可回收内存 MB; 仅自身进程可用)
/// - 表示"已 free 但仍保留在堆/arena 中, 未归还系统"的字节
/// - 注意: 会改变进程内存状态 (归还后无法通过再次 trim 观察), 仅在采样点调用
/// - Linux 走 glibc 的 malloc_trim, macOS 走 malloc_zone_pressure_relief
inline double trimReclaimableMB() {
#if XX_IS_MACOS_D
    auto before = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    ::malloc_zone_pressure_relief(::malloc_default_zone(), 0);
    auto   after = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    double delta = before - after;
    return (delta > 0.0) ? delta : 0.0;
#elif XX_IS_WIN_D
    // Windows: 逐堆 HeapCompact 压缩空闲块并让空段还给系统 (等价 _heapmin)
    // - 只对自身进程有效; 返回 RSS 下降量
    auto before = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    DWORD count = ::GetProcessHeaps(0, nullptr);
    if (count > 0) {
        std::vector<HANDLE> heaps(static_cast<size_t>(count) + 8, nullptr);
        DWORD got = ::GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
        if (got > 0) {
            heaps.resize(got);
            for (HANDLE hh : heaps) {
                if (hh != nullptr) {
                    ::HeapCompact(hh, 0);
                }
            }
        }
    }
    auto   after = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    double delta = before - after;
    return (delta > 0.0) ? delta : 0.0;
#elif !defined(__GLIBC__)
    return -1.0;
#else
    auto before = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    ::malloc_trim(0);
    auto   after = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    double delta = before - after;
    return (delta > 0.0) ? delta : 0.0;
#endif
}

/// 堆内块按大小分档 (Windows `HeapWalk`; 其他平台不可用)
/// - 回答"堆活对象由什么尺寸的块堆出来": 8 KB 的消息、2 MB 的请求正文、
///   几百字节的对象各占多少块与多少字节
/// - 只统计忙碌块; 空闲块 (已提交但未使用) 只给合计
/// - `HeapWalk` 要求堆当前不被其他线程占用, 取不到时把错误码记在 note 里, 不报错
struct HeapBlockBucket {
    size_t lower  = 0; ///< 下界 (含; 字节)
    size_t upper  = 0; ///< 上界 (不含; 0 = 无上界)
    size_t blocks = 0;
    size_t bytes  = 0;
};

struct HeapBlockStat {
    bool        valid      = false;
    std::string note;
    size_t      heaps      = 0;
    size_t      busyBlocks = 0;
    size_t      busyBytes  = 0;
    size_t      freeBlocks = 0;
    size_t      freeBytes  = 0;
    std::vector<HeapBlockBucket> buckets; ///< 按块大小升序
    std::vector<size_t>          largest; ///< 最大的若干个忙碌块 (字节, 降序)
};

inline HeapBlockStat sampleHeapBlocks(size_t keepLargest = 8) {
    HeapBlockStat out;
#if XX_IS_WIN_D
    // 分档边界: 小对象 / 字符串 / 单条消息 / 工具结果 / 请求正文各占一档
    static const size_t kEdges[]    = {64, 256, 1024, 4096, 16384, 65536, 262144, 1048576};
    constexpr size_t    kEdgeCount  = sizeof(kEdges) / sizeof(kEdges[0]);
    size_t              blocks[kEdgeCount + 1] = {};
    size_t              bytes[kEdgeCount + 1]  = {};

    DWORD count = ::GetProcessHeaps(0, nullptr);
    if (count == 0) {
        out.note = "GetProcessHeaps 取堆个数失败";
        return out;
    }
    std::vector<HANDLE> heaps(static_cast<size_t>(count) + 8, nullptr);
    DWORD got = ::GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
    if (got == 0) {
        out.note = "GetProcessHeaps 取堆列表失败";
        return out;
    }
    heaps.resize(got);
    out.heaps     = got;

    // 最大的若干块: 先在栈上收集, HeapWalk 循环内不做堆分配
    constexpr size_t kMaxKeep = 64;
    const size_t     keep     = std::min(keepLargest, kMaxKeep);
    size_t           top[kMaxKeep] = {};
    size_t           topCount      = 0;
    bool             anyBlock      = false;
    for (HANDLE hh : heaps) {
        if (hh == nullptr) {
            continue;
        }
        // HeapWalk 正常结束时把 GetLastError 置为 ERROR_NO_MORE_ITEMS; 先清掉旧
        // 状态, 循环体内也不做堆分配 / 其它可能改写错误码的事
        ::SetLastError(ERROR_SUCCESS);
        PROCESS_HEAP_ENTRY entry{};
        while (::HeapWalk(hh, &entry) != FALSE) {
            anyBlock = true;
            if ((entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0) {
                const size_t n   = static_cast<size_t>(entry.cbData);
                size_t       idx = kEdgeCount;
                for (size_t i = 0; i < kEdgeCount; ++i) {
                    if (n < kEdges[i]) {
                        idx = i;
                        break;
                    }
                }
                blocks[idx] += 1;
                bytes[idx]  += n;
                out.busyBlocks += 1;
                out.busyBytes  += n;
                if (keep > 0 && (topCount < keep || n > top[keep - 1])) {
                    size_t at = (topCount < keep) ? topCount : (keep - 1);
                    while (at > 0 && top[at - 1] < n) {
                        top[at] = top[at - 1];
                        --at;
                    }
                    top[at] = n;
                    if (topCount < keep) {
                        ++topCount;
                    }
                }
            } else {
                out.freeBlocks += 1;
                out.freeBytes  += static_cast<size_t>(entry.cbData);
            }
        }
        // 遍历正常结束时的错误码; 其它值表示这一堆没走完 (被占用/不支持)
        const DWORD err = ::GetLastError();
        if (err != ERROR_NO_MORE_ITEMS && out.note.empty()) {
            out.note = fmt::format("HeapWalk 提前结束 (GetLastError={})", err);
        }
    }
    out.valid = anyBlock;
    if (!anyBlock) {
        if (out.note.empty()) {
            out.note = "HeapWalk 没有取到任何块";
        }
        return out;
    }
    out.largest.assign(top, top + topCount);
    for (size_t i = 0; i <= kEdgeCount; ++i) {
        if (blocks[i] == 0) {
            continue;
        }
        HeapBlockBucket b;
        b.lower  = (i == 0) ? 0 : kEdges[i - 1];
        b.upper  = (i == kEdgeCount) ? 0 : kEdges[i];
        b.blocks = blocks[i];
        b.bytes  = bytes[i];
        out.buckets.push_back(b);
    }
#else
    (void)keepLargest;
    out.note = "仅 Windows 提供 (HeapWalk)";
#endif
    return out;
}

/// 打印堆块分布 (合计 / 各尺寸档 / 最大的几块)
inline void printHeapBlocks(const HeapBlockStat& s, const std::string& title, std::ostream& os) {
    constexpr double kMB = 1024.0 * 1024.0;
    if (!s.valid) {
        os << fmt::format("  [{}] 堆块分布不可用: {}\n", title, s.note);
        return;
    }
    os << fmt::format(
        "  [{}] 堆 {} 个; 忙碌 {} 块 / {:.2f} MB; 空闲 {} 块 / {:.2f} MB\n",
        title,
        s.heaps,
        s.busyBlocks,
        static_cast<double>(s.busyBytes) / kMB,
        s.freeBlocks,
        static_cast<double>(s.freeBytes) / kMB
    );
    for (const auto& b : s.buckets) {
        const std::string range = (b.upper == 0)
                                      ? fmt::format(">= {}", b.lower)
                                      : fmt::format("{} ~ {}", b.lower, b.upper - 1);
        os << fmt::format(
            "      {:<16} {:>9} 块 {:>9.2f} MB\n",
            range,
            b.blocks,
            static_cast<double>(b.bytes) / kMB
        );
    }
    if (!s.largest.empty()) {
        std::string text;
        for (size_t n : s.largest) {
            if (!text.empty()) {
                text += ", ";
            }
            text += fmt::format("{:.2f}MB", static_cast<double>(n) / kMB);
        }
        os << fmt::format("      最大块: {}\n", text);
    }
    if (!s.note.empty()) {
        os << fmt::format("      说明: {}\n", s.note);
    }
}

// ---------------------------------------------------------------------------
// 2. smaps 模块级内存分解
// ---------------------------------------------------------------------------

/// 汇总各类别 (exe/project-lib/plugin-lib/system-lib/heap/stack/anon/...) 的占用
struct MemKindSummary {
    double rssMB          = 0.0;
    double pssMB          = 0.0;
    double privateDirtyMB = 0.0;
    double sizeMB         = 0.0;
    size_t regions        = 0;
};

inline std::map<MemRegionKind, MemKindSummary> summarizeByKind(const ModuleMemBreakdown& bd) {
    std::map<MemRegionKind, MemKindSummary> out;
    for (const auto& row : bd.rows) {
        auto& s           = out[row.kind];
        s.rssMB          += row.rssMB;
        s.pssMB          += row.pssMB;
        s.privateDirtyMB += row.privateDirtyMB;
        s.sizeMB         += row.sizeMB;
        s.regions        += row.regions;
    }
    return out;
}

#if XX_IS_WIN_D

namespace win_detail {

constexpr double kMB = 1024.0 * 1024.0;

inline std::string lowerAscii(std::string s) {
    for (auto& c : s) {
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

/// 取路径最后一段 (同时接受 '/' 与 '\\')
inline std::string leafOfPath(std::string_view p) {
    auto pos = p.find_last_of("/\\");
    return std::string(pos == std::string_view::npos ? p : p.substr(pos + 1));
}

/// 宽字符路径转 UTF-8 (取 GetMappedFileNameW 的结果)
inline std::string wideToUtf8(const wchar_t* w, int len) {
    if (w == nullptr || len <= 0) {
        return {};
    }
    int need = ::WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (need <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(need), '\0');
    if (::WideCharToMultiByte(CP_UTF8, 0, w, len, out.data(), need, nullptr, nullptr) <= 0) {
        return {};
    }
    return out;
}

/// 按映射文件路径判断归属 (映像段与文件映射共用)
/// - `isImage` 为 false 且不在系统目录时归为数据文件 (sqlite 库/字体等)
inline void classifyMappedPath(
    std::string_view rawPath,
    bool             isImage,
    const std::string& exeLeafLower,
    MemRegionKind&   kind,
    std::string&     displayName
) {
    std::string path(rawPath);
    std::replace(path.begin(), path.end(), '\\', '/');
    const std::string leafLower = lowerAscii(leafOfPath(path));

    displayName = leafOfPath(path);
    if (!exeLeafLower.empty() && leafLower == exeLeafLower) {
        kind = MemRegionKind::Exe;
        return;
    }
    // 插件: .../exec/plugins/<插件目录>/xxx.dll —— 显示插件目录名, 与 Linux 侧一致
    const auto pluginsPos = lowerAscii(path).find("/plugins/");
    if (pluginsPos != std::string::npos) {
        std::string after = path.substr(pluginsPos + 9);
        auto        slash = after.find('/');
        kind              = MemRegionKind::PluginLib;
        displayName       = (slash == std::string::npos) ? after : after.substr(0, slash);
        return;
    }
    const std::string lower = lowerAscii(path);
    if (lower.find("/windows/") != std::string::npos
        || lower.find("/windowsapps/") != std::string::npos) {
        kind = MemRegionKind::SystemLib;
        return;
    }
    kind = isImage ? MemRegionKind::ProjectLib : MemRegionKind::DataFile;
}

/// 汇总进程内所有堆的 HeapSummary (Windows 10 1607+)
/// - HeapSummary 作用于调用进程, 只能查询自身进程 (子进程返回 heapCount=0)
/// - 动态取 kernel32 的导出: 老系统上取不到时 heap 明细不可用, 不报错
inline HeapStat queryHeapStat() {
    HeapStat out;
    /// 结构用 heapapi.h 的 HEAP_SUMMARY (动态取 kernel32 的 HeapSummary 函数本身)
    using HeapSummaryFn = BOOL(WINAPI*)(HANDLE, DWORD, PHEAP_SUMMARY);
    const HeapSummaryFn summaryFn = []() -> HeapSummaryFn {
        HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
        if (k32 == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<HeapSummaryFn>(
            reinterpret_cast<void*>(::GetProcAddress(k32, "HeapSummary"))
        );
    }();

    DWORD count = ::GetProcessHeaps(0, nullptr);
    if (count == 0) {
        return out;
    }
    std::vector<HANDLE> heaps(static_cast<size_t>(count) + 8, nullptr);
    DWORD               got = ::GetProcessHeaps(static_cast<DWORD>(heaps.size()), heaps.data());
    if (got == 0) {
        return out;
    }
    heaps.resize(got);
    out.heapCount = got;
    if (summaryFn == nullptr) {
        return out;
    }

    // 与 heapapi.h 的 HEAP_SUMMARY 一致; 不引入旧系统没有的 HeapSummary 导入
    for (HANDLE hh : heaps) {
        HEAP_SUMMARY s{};
        s.cb = sizeof(s);
        if (hh != nullptr && summaryFn(hh, 0, &s) != FALSE) {
            out.allocatedMB += static_cast<double>(s.cbAllocated) / kMB;
            out.committedMB += static_cast<double>(s.cbCommitted) / kMB;
            out.reservedMB += static_cast<double>(s.cbReserved) / kMB;
            out.valid = true;
        }
    }
    return out;
}

} // namespace win_detail

/// Windows 常驻内存分解 (等价 Linux 的 smaps 分解)
/// - 用 VirtualQueryEx 逐区域枚举已提交内存, 再按页 (QueryWorkingSetEx) 取驻留位
/// - MEM_IMAGE / MEM_MAPPED 按映射文件名归属到可执行文件/项目库/插件/系统库/数据文件
/// - MEM_PRIVATE 里"紧邻 PAGE_GUARD 保护页"的区域判为线程栈, 其余汇总为私有匿名
/// - 堆明细 (活对象/已提交/预留) 由 HeapSummary 单独给出, 只能查自身进程
///
/// - `pid` 0 = 自身进程; `topN` > 0 时把尾部若干行合并为一行 (0 = 全部保留)
inline ModuleMemBreakdown sampleModuleBreakdown(uint32_t pid = 0, size_t topN = 0) {
    ModuleMemBreakdown bd;
    const uint32_t     actualPid = normalizePid(pid);
    const bool         isSelf    = isSelfPid(actualPid);

    HANDLE h = isSelf ? ::GetCurrentProcess()
                      : ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, actualPid);
    if (h == nullptr) {
        bd.note = "OpenProcess 失败 (权限不足或进程已退出)";
        return bd;
    }

    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    const size_t    pageSize = static_cast<size_t>(si.dwPageSize);
    const uintptr_t minAddr  = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t maxAddr  = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    struct Region {
        uintptr_t base      = 0;
        size_t    size      = 0;
        DWORD     state     = 0;
        DWORD     type      = 0;
        DWORD     protect   = 0;
        uintptr_t allocBase = 0;
    };
    std::vector<Region>          regions;
    MEMORY_BASIC_INFORMATION     mbi{};
    for (uintptr_t addr = minAddr; addr < maxAddr;) {
        SIZE_T got = ::VirtualQueryEx(h, reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi));
        if (got != sizeof(mbi) || mbi.RegionSize == 0) {
            break;
        }
        Region r;
        r.base      = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        r.size      = static_cast<size_t>(mbi.RegionSize);
        r.state     = mbi.State;
        r.type      = mbi.Type;
        r.protect   = mbi.Protect;
        r.allocBase = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
        regions.push_back(r);
        addr = r.base + r.size;
    }
    if (regions.empty()) {
        if (!isSelf) {
            ::CloseHandle(h);
        }
        bd.note = "VirtualQueryEx 未取到任何内存区域";
        return bd;
    }

    // 逐页取驻留位: rssMB = 驻留页合计, privateMB = 其中不可共享 (Shareable=0) 的页
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> wsPages;
    auto queryResident = [&](uintptr_t base, size_t size, double& rssMB, double& privateMB) {
        rssMB     = 0.0;
        privateMB = 0.0;
        const size_t pages = (size + pageSize - 1) / pageSize;
        const size_t batchMax = 8192;
        for (size_t done = 0; done < pages;) {
            const size_t batch = std::min(pages - done, batchMax);
            wsPages.resize(batch);
            for (size_t i = 0; i < batch; ++i) {
                wsPages[i].VirtualAddress = reinterpret_cast<PVOID>(
                    base + (done + i) * pageSize
                );
                wsPages[i].VirtualAttributes.Flags = 0;
            }
            if (::QueryWorkingSetEx(h, wsPages.data(), static_cast<DWORD>(
                    sizeof(PSAPI_WORKING_SET_EX_INFORMATION) * batch)) == 0) {
                return;
            }
            for (size_t i = 0; i < batch; ++i) {
                const auto& attr = wsPages[i].VirtualAttributes;
                if (!attr.Valid) {
                    continue;
                }
                rssMB += static_cast<double>(pageSize) / win_detail::kMB;
                if (!attr.Shared) {
                    privateMB += static_cast<double>(pageSize) / win_detail::kMB;
                }
            }
            done += batch;
        }
    };

    const std::string exeLeafLower
        = win_detail::lowerAscii(win_detail::leafOfPath(processExecutablePath(actualPid)));

    // 同一 AllocationBase 下的多个段只查一次映射文件名
    struct ModuleLabel {
        MemRegionKind kind = MemRegionKind::Other;
        std::string   name;
    };
    std::map<uintptr_t, ModuleLabel> moduleLabels;
    std::map<std::string, ModuleMemRow> agg; // key = kind|name
    double                           stackRss   = 0.0;
    size_t                           stackCount = 0;

    for (size_t i = 0; i < regions.size(); ++i) {
        const Region& r = regions[i];
        if (r.state != MEM_COMMIT) {
            continue;
        }
        ModuleLabel label;
        std::string path;
        if (r.type == MEM_IMAGE || r.type == MEM_MAPPED) {
            auto it = moduleLabels.find(r.allocBase);
            if (it == moduleLabels.end()) {
                wchar_t wbuf[1024] = {0};
                DWORD   n = ::GetMappedFileNameW(
                    h,
                    reinterpret_cast<LPVOID>(r.allocBase),
                    wbuf,
                    static_cast<DWORD>(sizeof(wbuf) / sizeof(wbuf[0]))
                );
                std::string mapped = win_detail::wideToUtf8(wbuf, static_cast<int>(n));
                ModuleLabel created;
                if (mapped.empty()) {
                    // 取不到文件名的映像段不会出现; 空名的文件映射即页文件支撑
                    created.kind = (r.type == MEM_MAPPED) ? MemRegionKind::Shm
                                                          : MemRegionKind::Other;
                    created.name = (r.type == MEM_MAPPED) ? "[shm 页文件映射]" : "[image 无名]";
                } else {
                    win_detail::classifyMappedPath(
                        mapped,
                        r.type == MEM_IMAGE,
                        exeLeafLower,
                        created.kind,
                        created.name
                    );
                }
                it = moduleLabels.emplace(r.allocBase, created).first;
            }
            label = it->second;
            path  = label.name;
        } else if (r.type == MEM_PRIVATE) {
            // 栈区的判据: 本区域后面紧跟同一个栈的 PAGE_GUARD 保护页
            const bool followedByGuard
                = (i + 1 < regions.size()) && regions[i + 1].base == r.base + r.size
                  && regions[i + 1].type == MEM_PRIVATE
                  && (regions[i + 1].protect & PAGE_GUARD) != 0;
            if (followedByGuard) {
                label.kind = MemRegionKind::Stack;
                label.name = "[stack 线程栈]";
                ++stackCount;
            } else if ((r.protect & PAGE_GUARD) != 0) {
                // 保护页本身: 未提交到物理内存, 归入栈以便统计段数
                label.kind = MemRegionKind::Stack;
                label.name = "[stack 线程栈]";
            } else {
                label.kind = MemRegionKind::Anon;
                label.name = "[private 私有匿名]";
            }
        } else {
            continue;
        }

        double rss = 0.0;
        double priv = 0.0;
        queryResident(r.base, r.size, rss, priv);
        if (label.kind == MemRegionKind::Stack) {
            stackRss += rss;
        }

        std::string   key = std::string(memRegionKindName(label.kind)) + "|" + label.name;
        ModuleMemRow& row = agg[key];
        row.name          = label.name;
        row.path          = path;
        row.kind          = label.kind;
        row.sizeMB += static_cast<double>(r.size) / win_detail::kMB;
        row.rssMB += rss;
        row.privateDirtyMB += priv;
        row.regions += 1;
    }

    for (auto& kv : agg) {
        bd.totalRssMB += kv.second.rssMB;
        bd.rows.push_back(kv.second);
    }
    std::sort(bd.rows.begin(), bd.rows.end(), [](const ModuleMemRow& a, const ModuleMemRow& b) {
        return a.rssMB > b.rssMB;
    });
    if (topN > 0 && bd.rows.size() > topN) {
        ModuleMemRow other;
        other.name = fmt::format("[其余 {} 项汇总]", bd.rows.size() - topN);
        other.kind = MemRegionKind::Other;
        for (size_t i = topN; i < bd.rows.size(); ++i) {
            other.rssMB += bd.rows[i].rssMB;
            other.pssMB += bd.rows[i].pssMB;
            other.privateDirtyMB += bd.rows[i].privateDirtyMB;
            other.sizeMB += bd.rows[i].sizeMB;
            other.regions += bd.rows[i].regions;
        }
        bd.rows.resize(topN);
        bd.rows.push_back(other);
    }

    // 堆明细与栈统计 (栈在子进程上同样可测, 堆明细只能查自身)
    if (isSelf) {
        bd.heap = win_detail::queryHeapStat();
    }
    bd.heap.stackCount = stackCount;
    bd.heap.stackMB    = stackRss;

    if (!isSelf) {
        ::CloseHandle(h);
    }
    bd.valid = true;
    return bd;
}

#else

/// 依据映射路径判断归属类别
inline void classifyRegion(
    std::string_view   path,
    const std::string& exePath,
    MemRegionKind&     kind,
    std::string&       displayName
) {
    displayName = std::string(path);
    if (path.empty()) {
        kind        = MemRegionKind::Anon;
        displayName = "[anon]";
        return;
    }
    if (path == "[heap]") {
        kind        = MemRegionKind::Heap;
        displayName = "[heap]";
        return;
    }
    if (path.rfind("[stack", 0) == 0) {
        kind        = MemRegionKind::Stack;
        displayName = "[stack]";
        return;
    }
    if (path.rfind("[vdso", 0) == 0 || path.rfind("[vvar", 0) == 0
        || path.rfind("[vsyscall", 0) == 0) {
        kind        = MemRegionKind::Vdso;
        displayName = std::string(path);
        return;
    }
    if (path.rfind("/dev/shm/", 0) == 0 || path.rfind("/memfd:", 0) == 0
        || path.rfind("memfd:", 0) == 0
        || path.find("/SYSV", path.size() > 8 ? path.size() - 8 : 0) != std::string::npos) {
        kind        = MemRegionKind::Shm;
        displayName = std::string(path);
        return;
    }

    // 文件映射: 取末尾文件名作为显示名
    auto slash = path.rfind('/');
    auto leaf  = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
    // 去掉 "(deleted)" 后缀
    auto del = leaf.find(" (deleted)");
    if (del != std::string_view::npos) {
        leaf = leaf.substr(0, del);
    }
    displayName = std::string(leaf);

    if (!exePath.empty() && path == exePath) {
        kind = MemRegionKind::Exe;
        return;
    }
    // 插件: .../plugins/<插件目录>/xxx.so (目录名即插件名)
    auto pluginsPos = path.find("/plugins/");
    if (pluginsPos != std::string_view::npos) {
        auto after  = path.substr(pluginsPos + 9);
        auto nextSl = after.find('/');
        if (nextSl != std::string_view::npos) {
            displayName = std::string(after.substr(0, nextSl));
        } else {
            displayName = std::string(after);
        }
        kind = MemRegionKind::PluginLib;
        return;
    }
    if (leaf.rfind("libagentxx", 0) == 0 || leaf.rfind("libcxx_utilxx", 0) == 0
        || leaf.rfind("libcxx_pluginxx", 0) == 0) {
        kind = MemRegionKind::ProjectLib;
        return;
    }
    if (leaf.rfind("libc.so", 0) == 0 || leaf.rfind("libm.so", 0) == 0
        || leaf.rfind("libstdc++", 0) == 0 || leaf.rfind("libgcc_s", 0) == 0
        || leaf.rfind("ld-linux", 0) == 0 || leaf.rfind("libpthread", 0) == 0
        || leaf.rfind("libdl", 0) == 0 || leaf.rfind("librt", 0) == 0
        || leaf.rfind("libc++.so", 0) == 0 || leaf.rfind("libunwind", 0) == 0
        || leaf.rfind("libwinpthread", 0) == 0) {
        kind = MemRegionKind::SystemLib;
        return;
    }
    if (path.rfind("/usr/", 0) == 0 || path.rfind("/lib/", 0) == 0 || path.rfind("/lib64/", 0) == 0
        || path.rfind("/system/", 0) == 0 || path.rfind("/apex/", 0) == 0
        || path.rfind("/opt/", 0) == 0) {
        kind = (leaf.find(".so") != std::string_view::npos) ? MemRegionKind::SystemLib
                                                            : MemRegionKind::DataFile;
        return;
    }
    if (leaf.find(".so") != std::string_view::npos) {
        kind = MemRegionKind::SystemLib;
        return;
    }
    kind = MemRegionKind::DataFile;
}

inline ModuleMemBreakdown sampleModuleBreakdown(uint32_t pid = 0, size_t topN = 0) {
    ModuleMemBreakdown bd;
    uint32_t           actualPid = normalizePid(pid);
    // 子进程同样解析 exe 路径: 否则其可执行文件段会被误判为"数据文件"
    std::string exePath = processExecutablePath(actualPid);

    std::ifstream ifs("/proc/" + std::to_string(actualPid) + "/smaps");
    if (!ifs.is_open()) {
        bd.note = "无法读取 smaps (权限或进程已退出)";
        return bd;
    }

    std::map<std::string, ModuleMemRow> agg; // key = kind|name
    ModuleMemRow*                       cur = nullptr;

    auto flushRow = [&](ModuleMemRow* row) {
        if (!row) {
            return;
        }
        std::string key = std::string(memRegionKindName(row->kind)) + "|" + row->name;
        auto        it  = agg.find(key);
        if (it == agg.end()) {
            ModuleMemRow copy = *row;
            agg.emplace(key, copy);
        } else {
            auto& t           = it->second;
            t.sizeMB         += row->sizeMB;
            t.rssMB          += row->rssMB;
            t.pssMB          += row->pssMB;
            t.privateDirtyMB += row->privateDirtyMB;
            t.privateCleanMB += row->privateCleanMB;
            t.sharedMB       += row->sharedMB;
            t.anonMB         += row->anonMB;
            t.regions        += row->regions;
        }
    };

    std::string  line;
    ModuleMemRow pendingRow;
    while (std::getline(ifs, line)) {
        if (line.empty()) {
            continue;
        }
        // 段头形如 "7f12...-7f13... rw-p 00000000 00:00 0   /path";
        // 属性行形如 "Size:  132 kB" (首个冒号出现在首个空格之前)
        const auto colonPos       = line.find(':');
        const auto spacePos       = line.find(' ');
        const bool isPropertyLine = (colonPos != std::string::npos)
                                    && (spacePos == std::string::npos || colonPos < spacePos);

        if (!isPropertyLine) {
            // 段头: "start-end perms offset dev inode  path"
            flushRow(cur);
            cur        = &pendingRow;
            pendingRow = ModuleMemRow{};

            // 取前 5 个空白分隔字段, 其余为路径
            size_t pos   = 0;
            int    field = 0;
            while (pos < line.size() && field < 5) {
                while (pos < line.size() && line[pos] == ' ') {
                    ++pos;
                }
                while (pos < line.size() && line[pos] != ' ') {
                    ++pos;
                }
                ++field;
            }
            while (pos < line.size() && line[pos] == ' ') {
                ++pos;
            }
            std::string path = (pos < line.size()) ? line.substr(pos) : std::string{};
            if (path.rfind("[anon:") == 0 || path == "[anon]") {
                path.clear();
            }
            std::string   displayName;
            MemRegionKind kind = MemRegionKind::Other;
            classifyRegion(path, exePath, kind, displayName);
            pendingRow.path    = path;
            pendingRow.name    = displayName;
            pendingRow.kind    = kind;
            pendingRow.regions = 1;
        } else if (cur != nullptr) {
            // 段属性行: "Key:  value kB"
            std::string_view   key = std::string_view(line).substr(0, colonPos);
            std::istringstream vs(line.substr(colonPos + 1));
            double             kb = 0.0;
            vs >> kb;
            double mb = kb / 1024.0;
            if (key == "Size") {
                cur->sizeMB = mb;
            } else if (key == "Rss") {
                cur->rssMB = mb;
            } else if (key == "Pss") {
                cur->pssMB = mb;
            } else if (key == "Private_Dirty") {
                cur->privateDirtyMB = mb;
            } else if (key == "Private_Clean") {
                cur->privateCleanMB = mb;
            } else if (key == "Shared_Clean") {
                cur->sharedMB += mb;
            } else if (key == "Shared_Dirty") {
                cur->sharedMB += mb;
            } else if (key == "Anonymous") {
                cur->anonMB = mb;
            }
        }
    }
    flushRow(cur);

    for (auto& kv : agg) {
        auto& row      = kv.second;
        bd.totalRssMB += row.rssMB;
        bd.totalPssMB += row.pssMB;
        bd.rows.push_back(row);
    }
    std::sort(bd.rows.begin(), bd.rows.end(), [](const ModuleMemRow& a, const ModuleMemRow& b) {
        return a.rssMB > b.rssMB;
    });
    if (topN > 0 && bd.rows.size() > topN) {
        ModuleMemRow other;
        other.name = fmt::format("[其余 {} 项汇总]", bd.rows.size() - topN);
        other.kind = MemRegionKind::Other;
        for (size_t i = topN; i < bd.rows.size(); ++i) {
            other.rssMB          += bd.rows[i].rssMB;
            other.pssMB          += bd.rows[i].pssMB;
            other.privateDirtyMB += bd.rows[i].privateDirtyMB;
            other.sizeMB         += bd.rows[i].sizeMB;
            other.regions        += bd.rows[i].regions;
        }
        bd.rows.resize(topN);
        bd.rows.push_back(other);
    }
    bd.valid = true;
    return bd;
}

#endif

/// 打印模块分解表 (取前 topN 行)
inline void printModuleBreakdown(
    const ModuleMemBreakdown& bd,
    const std::string&        title,
    size_t                    topN = 15,
    std::ostream&             os   = std::cout
) {
    if (!bd.valid) {
        os << fmt::format("  [{}] 模块分解不可用: {}\n", title, bd.note);
        return;
    }
    os << fmt::format(
        "  [{}] 模块内存分解 (总 RSS {:.2f} MB / PSS {:.2f} MB)\n",
        title,
        bd.totalRssMB,
        bd.totalPssMB
    );
    os << fmt::format(
        "    {:<8} {:<34} {:>9} {:>9} {:>9} {:>9} {:>6}\n",
        "类别",
        "模块",
        "RSS(MB)",
        "PSS(MB)",
        "私脏(MB)",
        "大小(MB)",
        "段数"
    );
    size_t shown = 0;
    for (const auto& row : bd.rows) {
        if (topN > 0 && shown >= topN && row.name.rfind("[其余", 0) != 0) {
            continue;
        }
        std::string name = row.name;
        if (name.size() > 34) {
            name = name.substr(0, 31) + "...";
        }
        os << fmt::format(
            "    {:<8} {:<34} {:>9.2f} {:>9.2f} {:>9.2f} {:>9.2f} {:>6}\n",
            memRegionKindName(row.kind),
            name,
            row.rssMB,
            row.pssMB,
            row.privateDirtyMB,
            row.sizeMB,
            row.regions
        );
        ++shown;
    }
    if (bd.heap.valid) {
        os << fmt::format(
            "    堆: {} 个, 活对象={:.2f} MB, 已提交={:.2f} MB (含空闲块), 预留={:.2f} MB\n",
            bd.heap.heapCount,
            bd.heap.allocatedMB,
            bd.heap.committedMB,
            bd.heap.reservedMB
        );
    }
    if (bd.heap.stackCount > 0) {
        os << fmt::format(
            "    线程栈: {} 个, 常驻 {:.2f} MB\n",
            bd.heap.stackCount,
            bd.heap.stackMB
        );
    }
}

/// 打印按类别汇总的模块分解 (简洁版, 用于报告开头)
inline void printKindSummary(
    const ModuleMemBreakdown& bd,
    const std::string&        title,
    std::ostream&             os = std::cout
) {
    if (!bd.valid) {
        return;
    }
    auto summary = summarizeByKind(bd);
    os << fmt::format("  [{}] 按类别汇总:\n", title);
    for (const auto& kv : summary) {
        os << fmt::format(
            "    {:<12} RSS={:>8.2f}MB  PSS={:>8.2f}MB  私脏={:>8.2f}MB  段={}\n",
            memRegionKindName(kv.first),
            kv.second.rssMB,
            kv.second.pssMB,
            kv.second.privateDirtyMB,
            kv.second.regions
        );
    }
    if (bd.heap.valid) {
        os << fmt::format(
            "    堆(不含在类别行内): {} 个, 活对象={:.2f}MB, 已提交={:.2f}MB, 预留={:.2f}MB\n",
            bd.heap.heapCount,
            bd.heap.allocatedMB,
            bd.heap.committedMB,
            bd.heap.reservedMB
        );
    }
}

// ---------------------------------------------------------------------------
// 3. 分阶段采样追踪
// ---------------------------------------------------------------------------

/// 阶段内存追踪器: 每个 mark() 采样一次并计算与上一次的增量
/// - 用于定位"哪一步吃掉了多少内存" (启动各阶段 / 注入上下文 / 每轮对话)
/// - 采样默认取中位数, 减少抖动; 需要账目细项对比时可启用 includeBreakdown
class MemPhaseTracker {
public:

    MemPhaseTracker(uint32_t pid = 0, std::string side = "self") :
        pid_(normalizePid(pid)),
        side_(std::move(side)) {}

    uint32_t pid() const {
        return pid_;
    }

    const std::string& side() const {
        return side_;
    }

    /// 记录一个阶段点 (label 建议用英文短标识, 便于报告对比)
    MemPhaseSample& mark(std::string label, std::string note = {}) {
        auto   now       = std::chrono::steady_clock::now();
        auto   mem       = sampleProcMemDetailMedian(pid_, 3, 20);
        double elapsedMs = lastTime_.time_since_epoch().count() == 0
                               ? 0.0
                               : std::chrono::duration<double, std::milli>(now - lastTime_).count();

        MemPhaseSample s;
        s.label     = std::move(label);
        s.note      = std::move(note);
        s.mem       = mem;
        s.elapsedMs = elapsedMs;
        if (!samples_.empty()) {
            const auto& prev   = samples_.back().mem;
            s.deltaRssMB       = mem.rssMB - prev.rssMB;
            s.deltaPssMB       = mem.pssMB - prev.pssMB;
            s.deltaHeapInUseMB = mem.heapInUseMB - prev.heapInUseMB;
            s.deltaAnonMB      = mem.anonMB - prev.anonMB;
            s.deltaPrivateMB   = mem.privateMB - prev.privateMB;
        }
        lastTime_ = now;
        samples_.push_back(s);
        return samples_.back();
    }

    const std::vector<MemPhaseSample>& samples() const {
        return samples_;
    }

    /// 打印阶段表 (含增量)
    void printTable(const std::string& title, std::ostream& os = std::cout) const {
        if (samples_.empty()) {
            return;
        }
        os << fmt::format(
            "  [{}] 分阶段内存 (RSS {:.2f} MB 起)\n",
            title,
            samples_.front().mem.rssMB
        );
        os << fmt::format(
            "    {:<24} {:>10} {:>10} {:>10} {:>10} {:>10} {:>8}\n",
            "阶段",
            "RSS(MB)",
            "增量(MB)",
            "PSS(MB)",
            "堆在用(MB)",
            "匿名(MB)",
            "耗时(ms)"
        );
        for (const auto& s : samples_) {
            os << fmt::format(
                "    {:<24} {:>10.2f} {:>+10.2f} {:>10.2f} {:>10.2f} {:>10.2f} {:>8.0f} {}\n",
                s.label.size() > 24 ? s.label.substr(0, 24) : s.label,
                s.mem.rssMB,
                s.deltaRssMB,
                s.mem.pssMB,
                s.mem.heapInUseMB,
                s.mem.anonMB,
                s.elapsedMs,
                s.note
            );
        }
    }

private:

    uint32_t                              pid_;
    std::string                           side_;
    std::vector<MemPhaseSample>           samples_;
    std::chrono::steady_clock::time_point lastTime_{};
};

// ---------------------------------------------------------------------------
// 4. CPU 细项 (用户态/内核态时间 + 平均利用率)
// ---------------------------------------------------------------------------

#if !XX_IS_WIN_D

#if XX_IS_MACOS_D || XX_IS_IOS_D

/// 读取进程累计 CPU 时间 (毫秒) 与线程数
///
/// - 自身进程: `task_info(MACH_TASK_BASIC_INFO)` 的 user_time / system_time (time_value_t)
/// - macOS 上的其它进程: `proc_pidinfo(PROC_PIDTASKINFO)` 的总用户/系统时间 (纳秒)
/// - iOS 只能读自身进程 (沙盒不允许查别的进程)
inline bool
    procCpuTimeMs(uint32_t pid, double& userMs, double& sysMs, uint64_t* threads = nullptr) {
    uint32_t actualPid = normalizePid(pid);
    uint64_t userNs    = 0;
    uint64_t sysNs     = 0;

    if (isSelfPid(actualPid)) {
        mach_task_basic_info_data_t basic{};
        mach_msg_type_number_t      count = MACH_TASK_BASIC_INFO_COUNT;
        if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                        reinterpret_cast<task_info_t>(&basic), &count)
            != KERN_SUCCESS) {
            return false;
        }
        userNs = static_cast<uint64_t>(basic.user_time.seconds) * 1000000000ull
                 + static_cast<uint64_t>(basic.user_time.microseconds) * 1000ull;
        sysNs = static_cast<uint64_t>(basic.system_time.seconds) * 1000000000ull
                + static_cast<uint64_t>(basic.system_time.microseconds) * 1000ull;
        if (threads != nullptr) {
            thread_act_array_t     threadList  = nullptr;
            mach_msg_type_number_t threadCount = 0;
            if (::task_threads(mach_task_self(), &threadList, &threadCount) == KERN_SUCCESS) {
                *threads = threadCount;
                ::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threadList),
                                sizeof(thread_act_t) * threadCount);
            }
        }
    }
#if XX_IS_MACOS_D
    else {
        struct proc_taskinfo pti{};
        if (::proc_pidinfo(static_cast<int>(actualPid), PROC_PIDTASKINFO, 0, &pti, sizeof(pti))
            <= 0) {
            return false;
        }
        userNs = static_cast<uint64_t>(pti.pti_total_user);
        sysNs  = static_cast<uint64_t>(pti.pti_total_system);
        if (threads != nullptr) {
            *threads = static_cast<uint64_t>(pti.pti_threadnum);
        }
    }
#else
    else {
        return false;
    }
#endif

    userMs = static_cast<double>(userNs) / 1000000.0;
    sysMs  = static_cast<double>(sysNs) / 1000000.0;
    return true;
}

#else

/// 读取 /proc/<pid>/stat 的 utime/stime (毫秒) 与线程数
inline bool
    procCpuTimeMs(uint32_t pid, double& userMs, double& sysMs, uint64_t* threads = nullptr) {
    std::string content = readWholeFile("/proc/" + std::to_string(normalizePid(pid)) + "/stat");
    if (content.empty()) {
        return false;
    }
    auto lastParen = content.rfind(')');
    if (lastParen == std::string::npos || lastParen + 1 >= content.size()) {
        return false;
    }
    std::istringstream iss(content.substr(lastParen + 1));
    std::string        state;
    // 字段: state(3) ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
    //       cutime cstime priority nice num_threads(20) ...
    uint64_t ppid, pgrp, session, tty, tpgid, flags, minflt, cminflt, majflt, cmajflt;
    uint64_t utime = 0, stime = 0, cutime = 0, cstime = 0, priority = 0, nice = 0, numThreads = 0;
    if (!(iss >> state >> ppid >> pgrp >> session >> tty >> tpgid >> flags >> minflt >> cminflt
          >> majflt >> cmajflt >> utime >> stime >> cutime >> cstime >> priority >> nice
          >> numThreads)) {
        return false;
    }
    long clkTck = ::sysconf(_SC_CLK_TCK);
    if (clkTck <= 0) {
        clkTck = 100;
    }
    userMs = static_cast<double>(utime) * 1000.0 / static_cast<double>(clkTck);
    sysMs  = static_cast<double>(stime) * 1000.0 / static_cast<double>(clkTck);
    if (threads != nullptr) {
        *threads = numThreads;
    }
    return true;
}

#endif // XX_IS_MACOS_D || XX_IS_IOS_D

#endif // !XX_IS_WIN_D

/// 采样窗口内的 CPU 细项 (需先调用 [cpuBegin] 获取窗口)
inline CpuDelta cpuEndDetail(
    uint32_t                              pid,
    uint64_t                              startUserTicks,
    uint64_t                              startSysTicks,
    std::chrono::steady_clock::time_point startTime
) {
    CpuDelta d;
    auto     now = std::chrono::steady_clock::now();
    d.wallMs     = std::chrono::duration<double, std::milli>(now - startTime).count();
#if XX_IS_WIN_D
    HANDLE h = isSelfPid(pid) ? ::GetCurrentProcess()
                              : ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        return d;
    }
    FILETIME ftCreation{}, ftExit{}, ftKernel{}, ftUser{};
    if (::GetProcessTimes(h, &ftCreation, &ftExit, &ftKernel, &ftUser)) {
        uint64_t k
            = (static_cast<uint64_t>(ftKernel.dwHighDateTime) << 32) | ftKernel.dwLowDateTime;
        uint64_t u = (static_cast<uint64_t>(ftUser.dwHighDateTime) << 32) | ftUser.dwLowDateTime;
        uint64_t kTicks = k / 10000; // 100ns -> ms
        uint64_t uTicks = u / 10000;
        if (kTicks >= startSysTicks && uTicks >= startUserTicks) {
            d.sysMs  = static_cast<double>(kTicks - startSysTicks);
            d.userMs = static_cast<double>(uTicks - startUserTicks);
        }
    }
    if (!isSelfPid(pid)) {
        ::CloseHandle(h);
    }
#else
    double userMs = 0.0, sysMs = 0.0;
    if (procCpuTimeMs(pid, userMs, sysMs)) {
        double startUserMs = static_cast<double>(startUserTicks);
        double startSysMs  = static_cast<double>(startSysTicks);
        if (userMs >= startUserMs && sysMs >= startSysMs) {
            d.userMs = userMs - startUserMs;
            d.sysMs  = sysMs - startSysMs;
        }
    }
#endif
    if (d.wallMs > 0.5) {
        d.busyPct = (d.userMs + d.sysMs) * 100.0 / d.wallMs;
    }
    return d;
}

/// CPU 采样窗口 (与 bench_resource_util.h 的 cpuBegin/cpuEnd 语义一致, 额外携带细分时间)
struct CpuWindowDetail {
    uint32_t                              pid{0};
    uint64_t                              userTicks{0};
    uint64_t                              sysTicks{0};
    std::chrono::steady_clock::time_point startTime{};
    bool                                  valid{false};
    /// 最近一次结束采样得到的细分结果 (经非 const 版 cpuEnd 记录, 便于直接挂到报告里)
    CpuDelta result{};
};

inline CpuWindowDetail cpuBeginDetail(uint32_t pid = 0) {
    CpuWindowDetail win;
    win.pid       = normalizePid(pid);
    win.startTime = std::chrono::steady_clock::now();
#if XX_IS_WIN_D
    HANDLE h = isSelfPid(win.pid)
                   ? ::GetCurrentProcess()
                   : ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, win.pid);
    if (h) {
        FILETIME ftCreation{}, ftExit{}, ftKernel{}, ftUser{};
        if (::GetProcessTimes(h, &ftCreation, &ftExit, &ftKernel, &ftUser)) {
            uint64_t k
                = (static_cast<uint64_t>(ftKernel.dwHighDateTime) << 32) | ftKernel.dwLowDateTime;
            uint64_t u
                = (static_cast<uint64_t>(ftUser.dwHighDateTime) << 32) | ftUser.dwLowDateTime;
            win.sysTicks  = k / 10000;
            win.userTicks = u / 10000;
            win.valid     = true;
        }
        if (!isSelfPid(win.pid)) {
            ::CloseHandle(h);
        }
    }
#else
    double userMs = 0.0, sysMs = 0.0;
    if (procCpuTimeMs(win.pid, userMs, sysMs)) {
        win.userTicks = static_cast<uint64_t>(userMs);
        win.sysTicks  = static_cast<uint64_t>(sysMs);
        win.valid     = true;
    }
#endif
    return win;
}

inline CpuDelta cpuEndDetailByWindow(const CpuWindowDetail& win) {
    if (!win.valid) {
        return CpuDelta{};
    }
    return cpuEndDetail(win.pid, win.userTicks, win.sysTicks, win.startTime);
}

/// 结束窗口并返回平均利用率百分比, 同时把细分结果记录在窗口对象内
/// (调用方随后可直接读取 win.result 挂到报告)
inline double cpuEnd(CpuWindowDetail& win) {
    win.result = cpuEndDetailByWindow(win);
    return win.result.busyPct;
}

} // namespace bench
} // namespace agentxx
