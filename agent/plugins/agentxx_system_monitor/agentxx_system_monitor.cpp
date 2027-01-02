/// agentxx_system_monitor 插件 —— 系统资源监控工具与展示插件
#include "cpu_gpu_monitor.h"
#include "system_monitor_plugin.h"

#include "agentxx/plugin/api/agentxx_capability_ids.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "fmt/format.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using namespace agentxx_system_monitor_plugin;
using namespace agentxx::plugin;

namespace {

constexpr int kUsageIntervalSec = 5;

/// 显存取哪一份数据
enum class VramSource {
    None,      ///< 驱动没报任何显存信息 (如 Linux 上的 Intel/virtio)
    Dedicated, ///< 独立显存 (独显)
    Shared,    ///< 共享显存 (核显/统一内存 GPU, 如 Apple Silicon)
};

const char* vramSourceName(VramSource source) {
    switch (source) {
        case VramSource::Dedicated:
            return "dedicated";
        case VramSource::Shared:
            return "shared";
        default:
            return "none";
    }
}

/// 可用量 = 总量 - 已用; 已用可能因驱动取整/统计规则略大于总量, 此时按 0 处理
uint64_t availableOf(uint64_t totalMB, uint64_t usedMB) {
    return usedMB < totalMB ? totalMB - usedMB : 0;
}

/// 一张卡对外报的显存三元组 (总量/已用/可用)
struct VramView {
    VramSource source      = VramSource::None;
    uint64_t   totalMB     = 0;
    uint64_t   usedMB      = 0;
    uint64_t   availableMB = 0;
};

/// 选一张卡的显存: 有独立显存就用独立显存; 统一内存 GPU 与核显没有独立显存,
/// 退回共享显存; 两者都没有时 source = None (总量/可用量为 0)
/// - 工具文本与能力载荷都经这里取值, 两处显示不会出现规则差异
VramView vramOf(const GpuInfo& gpu) {
    VramView view;
    if (gpu.dedicatedVramMB > 0) {
        view.source  = VramSource::Dedicated;
        view.totalMB = gpu.dedicatedVramMB;
        view.usedMB  = gpu.dedicatedVramUsedMB;
    } else if (gpu.sharedVramMB > 0) {
        view.source  = VramSource::Shared;
        view.totalMB = gpu.sharedVramMB;
        view.usedMB  = gpu.sharedVramUsedMB;
    }
    view.availableMB = availableOf(view.totalMB, view.usedMB);
    return view;
}

/// 可用内存 MB: 优先用平台直接报的可用量; 平台未提供 (0) 时按"总量 - 已用"估算
uint64_t availableMemoryMB(const MemoryInfo& memory) {
    if (memory.availablePhysicalMB > 0 || memory.usedPhysicalMB == 0) {
        return memory.availablePhysicalMB;
    }
    return availableOf(memory.totalPhysicalMB, memory.usedPhysicalMB);
}

/// 系统负担快照 (工具文本、能力载荷、周期事件共用同一份数据)
///
/// JSON 字段 (占用为百分比 0~100, 容量为 MB):
/// - `cpu` / `cpu_cores`: 整机 CPU 占用与其逻辑核心数
/// - `mem_total_mb` / `mem_used_mb` / `mem_available_mb` / `mem_percent`: 物理内存
/// - `gpu_count` / `gpu_peak_percent`: GPU 数量与各卡占用的最大值
/// - `vram_total_mb` / `vram_used_mb` / `vram_available_mb`: 各卡显存合计 (取值规则同单卡)
/// - `gpus[]`: 逐卡详情
///   - `name` / `usage_percent`: 名称与 GPU 占用
///   - `vram_source`: `dedicated` / `shared` / `none`, 说明下面的 vram_* 取自哪份数据
///   - `vram_total_mb` / `vram_used_mb` / `vram_available_mb`: 本卡显存 (可用量与总量)
///   - `dedicated_vram_mb` / `dedicated_vram_used_mb` / `dedicated_vram_available_mb`
///   - `shared_vram_mb` / `shared_vram_used_mb` / `shared_vram_available_mb`
/// - 驱动不上报已用显存时按 0 处理, 此时可用量等于总量
std::string usageToJson(const CpuGpuUsage& u) {
    utilxx_base::Json j;
    j["cpu"]              = u.cpuUsagePercent;
    j["cpu_cores"]        = u.cpuCoreCount;
    j["mem_total_mb"]     = u.memory.totalPhysicalMB;
    j["mem_used_mb"]      = u.memory.usedPhysicalMB;
    j["mem_available_mb"] = availableMemoryMB(u.memory);
    j["mem_percent"]      = u.memory.usagePercent;

    utilxx_base::Json gpus         = utilxx_base::Json::array();
    uint64_t          vramTotalSum = 0;
    uint64_t          vramUsedSum  = 0;
    uint64_t          vramAvailSum = 0;
    double            gpuPeak      = 0.0;
    for (const auto& g : u.gpus) {
        const VramView vram = vramOf(g);
        gpus.push_back({
            {"name",                        g.name                                        },
            {"usage_percent",               g.usagePercent                                },
            {"vram_source",                 vramSourceName(vram.source)                   },
            {"vram_total_mb",               vram.totalMB                                  },
            {"vram_used_mb",                vram.usedMB                                   },
            {"vram_available_mb",           vram.availableMB                              },
            {"dedicated_vram_mb",           g.dedicatedVramMB                             },
            {"dedicated_vram_used_mb",      g.dedicatedVramUsedMB                         },
            {"dedicated_vram_available_mb",
             availableOf(g.dedicatedVramMB, g.dedicatedVramUsedMB)                       },
            {"shared_vram_mb",              g.sharedVramMB                                },
            {"shared_vram_used_mb",         g.sharedVramUsedMB                            },
            {"shared_vram_available_mb",    availableOf(g.sharedVramMB, g.sharedVramUsedMB)},
        });
        vramTotalSum += vram.totalMB;
        vramUsedSum += vram.usedMB;
        vramAvailSum += vram.availableMB;
        if (g.usagePercent > gpuPeak) {
            gpuPeak = g.usagePercent;
        }
    }
    j["gpus"]              = std::move(gpus);
    j["gpu_count"]         = u.gpus.size();
    j["gpu_peak_percent"]  = gpuPeak;
    j["vram_total_mb"]     = vramTotalSum;
    j["vram_used_mb"]      = vramUsedSum;
    j["vram_available_mb"] = vramAvailSum;
    return j.dump();
}

std::string formatUsageText(const CpuGpuUsage& usage) {
    std::stringstream ss;
    std::string       cpuLine = fmt::format("CPU Usage: {:.1f}%", usage.cpuUsagePercent);
    if (usage.cpuCoreCount > 0) {
        cpuLine += fmt::format(" ({} cores)", usage.cpuCoreCount);
    }
    ss << cpuLine << "\n";
    const auto mbToBytes = [](uint64_t mb) {
        return mb * 1024 * 1024;
    };
    ss << fmt::format(
        "Memory: {:.1f}% · Used: {} / Total: {} · Available: {}\n",
        usage.memory.usagePercent,
        utilxx_base::formatSize(mbToBytes(usage.memory.usedPhysicalMB)),
        utilxx_base::formatSize(mbToBytes(usage.memory.totalPhysicalMB)),
        utilxx_base::formatSize(mbToBytes(availableMemoryMB(usage.memory)))
    );
    for (size_t i = 0; i < usage.gpus.size(); ++i) {
        const auto&    gpu   = usage.gpus[i];
        const VramView vram  = vramOf(gpu);
        std::string    title = fmt::format("GPU {}", i);
        if (!gpu.name.empty()) {
            title += fmt::format(" [{}]", gpu.name);
        }
        ss << fmt::format("{}: GPU Usage: {:.1f}%", title, gpu.usagePercent);
        if (vram.source != VramSource::None) {
            /// 统一内存 GPU (如 Apple Silicon) 没有独立显存, 标出来避免被读成"独显很小"
            ss << fmt::format(
                ", {}: {}MB Used / {}MB Total / {}MB Available",
                vram.source == VramSource::Shared ? "VRAM (shared)" : "VRAM",
                vram.usedMB,
                vram.totalMB,
                vram.availableMB
            );
        }
        if (i + 1 < usage.gpus.size()) {
            ss << "\n";
        }
    }
    return ss.str();
}

/// 同步读一份系统负担快照 (两端上下文共用)
/// - `mutex` 串行化同一实例内的并发查询 (CPU 采样基线与 GPU 枚举缓存是实例可变状态);
/// - 查询只使用调用线程自己创建的 io_context 与文件 IO, 不回调主程序 IO 线程。
static CpuGpuUsage queryUsageSync(CpuGpuMonitor& monitor, std::mutex& mutex) {
    std::lock_guard<std::mutex> lock(mutex);
    asio::io_context            io;
    CpuGpuUsage                 usage;
    std::exception_ptr          failure;
    asio::co_spawn(
        io,
        [&monitor, &usage]() -> asio::awaitable<void> {
            usage = co_await monitor.query();
        },
        [&failure](std::exception_ptr e) {
            failure = e;
        }
    );
    io.run();
    if (failure) {
        // 不能让异常从 io.run() 传出: 调用方没有局部 try/catch 兜底
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception& e) {
            XX_LOGE("CpuGpuMonitor: query failed: {}", e.what());
        } catch (...) {
            XX_LOGE("CpuGpuMonitor: query failed: unknown exception");
        }
    }
    return usage;
}

} // namespace

struct SysMonCtx : public PluginBase {
    std::atomic<bool> usageEnabled{true};
    CpuGpuMonitor     monitor;

    /// 同实例查询串行化。
    ///
    /// 后台采样任务（offload 到主程序阻塞池）、`client_attached` 的一次性采样、
    /// 工具执行与能力调用可能同时发起查询，而 `CpuGpuMonitor` 的 CPU 采样基线
    /// 与 GPU 枚举缓存是实例内可变状态：并发访问会读写同一份数据（TSan 定向
    /// 回归可复现）。
    /// - 锁是**实例成员**，不跨实例共享（多实例约定）；
    /// - 查询只使用调用线程自己创建的 io_context 与文件 IO，不回调主程序 IO 线程，
    ///   因此"阻塞池线程持锁 + 另一线程等待"不会与主程序 IO 线程形成锁反转；
    /// - 阻塞池本就被查询同步占用（`querySync` 内 `io.run()`），串行化不改变
    ///   现有线程占用模型，只把并发查询变成排队。
    std::mutex queryMutex;

    CpuGpuUsage querySync() {
        return queryUsageSync(monitor, queryMutex);
    }
};

/// 挂载事务 (mount 的实际内容); 失败由主程序按拒绝处理并回滚。
/// - `ref` 为本次挂载的 agent 引用, 工具注册记在该 agent 名下
static asio::awaitable<void> sysMonMountSetupAsync(SysMonCtx& ctx, ScopeRef ref) {
    // 1. 工具
    auto schema = (co_await schemaOfAsync(ctx, "agentxx_get_system_core_info")).build();
    co_await toolAsync(
         ctx,
         ref,
        "agentxx_get_system_core_info",
        "Get system resource usage: CPU utilization and core count, memory usage, GPU utilization, and GPU memory usage.",
        schema,
        agentxx::plugin::onWorkerAsync([](SysMonCtx& c, std::string_view) -> std::string {
            auto usage = c.querySync();
            return formatUsageText(usage);
        })
    );

    co_return;
}

/// 进程级启动工作: 能力、事件订阅与后台采样任务 (与挂载数无关, **协程形态**)
static asio::awaitable<void> sysMonStartSetup(SysMonCtx& ctx) {
    // 2. 能力: agentxx.agent.system_usage —— 读取当前系统负担 (cpu/gpu 占用、内存与显存占用)
    //    - 这个 id 由主程序声明 (agentxx/plugin/api/agentxx_capability_ids.h),
    //      插件只登记实现行
    //    - 其他插件经 `agentxx.capabilities` 的 invoke (kit: invoke_cap /
    //      co_await invoke_cap) 调用; 主程序侧查清单用
    //      `PluginManager::capabilities()->infoJson`, 功能埋点走 `emitPoint`
    //    - `method` 不参与分支 (约定 "query"), 参数忽略: 每次都读一份当前快照
    //    - 载荷字段见 [usageToJson] (内存与显存都给出可用量与总量)
    //    - 查询要读系统/GPU 计数器 (约 100ms 以上), 交给主程序阻塞池执行,
    //      异步返回: 调用方可以随时调用, 不会占住主程序 IO 线程
    co_await capabilityAsync(
        ctx,
        agentxx::plugin::capabilities::AgentSystemUsage,
        [](SysMonCtx& c, const PluginxxHost*, std::string_view, std::string_view)
            -> asio::awaitable<std::string> {
            auto usage = co_await offloadAsync(c, [&c](const PluginxxCancelToken*) {
                return c.querySync();
            });
            co_return usageToJson(usage);
        }
    );

    // 3. 事件订阅
    if (ctx.iface.broadcasts && ctx.iface.broadcasts->subscribe_broadcast) {
        co_await subscribePluginBroadcastAsync(
            ctx,
            nullptr, ///< 进程级订阅 (客户端开关事件走主程序总线)
            "agentxx.client.plugin.agentxx_system_monitor.usage_enabled",
            [](const PluginxxStringView* event_json, void* ud) {
                auto* c = static_cast<SysMonCtx*>(ud);
                if (!c) {
                    return;
                }
                try {
                    std::string s(
                        event_json && event_json->data ? event_json->data : "{}",
                        event_json ? static_cast<size_t>(event_json->size) : 0
                    );
                    auto j = utilxx_base::Json::parse(s);
                    c->usageEnabled.store(j.value("enabled", true), std::memory_order_release);
                } catch (...) {
                }
            },
            &ctx
        );

        co_await subscribePluginBroadcastAsync(
            ctx,
            nullptr, ///< 进程级订阅 (客户端接入事件走主程序总线)
            "agentxx.agent.host.client_attached",
            [](const PluginxxStringView*, void* ud) {
                auto* c = static_cast<SysMonCtx*>(ud);
                if (!c || !c->usageEnabled.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!c->iface.scheduler || !c->iface.scheduler->offload) {
                    return;
                }
                c->iface.scheduler->offload(
                    c->host,
                    [](void* ud, const PluginxxCancelToken*, PluginxxString*) -> void* {
                        auto* c = static_cast<SysMonCtx*>(ud);
                        return new CpuGpuUsage(c->querySync());
                    },
                    [](void* ud, int32_t status, void* res, const PluginxxStringView*) {
                        auto* c = static_cast<SysMonCtx*>(ud);
                        if (status == PLUGINXX_OPERATOR_OK && res && c && c->host && c->iface.broadcasts
                            && c->iface.broadcasts->publish_broadcast) {
                            auto*       u    = static_cast<CpuGpuUsage*>(res);
                            std::string json = usageToJson(*u);
                            auto        topicSv
                                = PluginStringView::fromCstr("plugin.agentxx_system_monitor.usage");
                            auto jsonSv = PluginStringView::from(json.data(), json.size());
                            agentxx::plugin::publishPluginBroadcastNoWait(c->host, c->iface.broadcasts, topicSv, jsonSv);
                            delete u;
                        } else {
                            delete static_cast<CpuGpuUsage*>(res);
                        }
                    },
                    c,
                    nullptr
                );
            },
            &ctx
        );
    }

    // 4. 后台采样任务
    ctx.spawn([](SysMonCtx& c, OpCtl ctl) -> asio::awaitable<void> {
        while (!ctl.canceled()) {
            if (c.usageEnabled.load(std::memory_order_relaxed)) {
                auto usage = co_await offloadAsync(c, [&](const PluginxxCancelToken*) {
                    return c.querySync();
                });
                if (ctl.canceled()) {
                    break;
                }

                std::string json    = usageToJson(usage);
                auto        topicSv = PluginStringView::fromCstr("plugin.agentxx_system_monitor.usage");
                auto        jsonSv  = PluginStringView::from(json.data(), json.size());
                if (c.iface.broadcasts && c.iface.broadcasts->publish_broadcast) {
                    agentxx::plugin::publishPluginBroadcastNoWait(c.host, c.iface.broadcasts, topicSv, jsonSv);
                }
            }
            co_await sleepAsync(c, kUsageIntervalSec * 1000);
        }
    });

    co_return;
}

static void sysMonStart(
    SysMonCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString* error) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_system_monitor start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_system_monitor start: host has no agentxx.tasks (spawn unavailable)"
            );
        }
        return;
    }
    auto later = finishLater(notify);
    // 能力登记与事件订阅走协程: 全部生效后再报启动完成
    ctx.spawn([later](SysMonCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await sysMonStartSetup(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
    return;
}

static void* sysMonMount(
    SysMonCtx&                         ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_system_monitor mount: notify required");
        }
        return nullptr;
    }
    auto later = finishLater(notify);
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        later.failed("agentxx_system_monitor mount: host has no agentxx.tasks (spawn unavailable)");
        return later.provider();
    }
    const AgentRef agentRef(*spec);
    // 注册事务交给协程: 每个注册都是"提交 + co_await", 全部生效后再放行挂载
    ctx.spawn([later, agentRef](SysMonCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await sysMonMountSetupAsync(c, agentRef);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

/// 卸载: 无 per-agent 状态 (工具由主程序按挂载记录撤销)
static void sysMonUnmount( 
    SysMonCtx&, void*, const PluginxxOperatorNotify* notify, PluginxxString*
) {
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

static void sysMonStop( SysMonCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    ctx.stopSpawns();
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    SysMonCtx,
    "agentxx_system_monitor",
    "1.2.0",
    "System resource monitor: CPU/memory/GPU usage tool; capability agentxx.agent.system_usage / "
    "agentxx.client.system_usage returns the current system load (usage + memory/vram total and available)",
    sysMonStart,
    sysMonStop,
    sysMonMount,
    sysMonUnmount
);

struct SysMonClientCtx : public ClientPluginBase {
    /// Info 段落内容 (声明项 + 内容; 卸载时由主程序撤销)
    std::shared_ptr<Content> section;
    std::atomic<bool>        usage_enabled{true};
    bool                     has_usage = false;
    CpuGpuUsage              last_usage;
    /// 系统负担能力 (`agentxx.agent.system_usage` / `agentxx.client.system_usage`) 的数据源
    /// (与 agent 侧同一套查询)
    CpuGpuMonitor monitor;
    std::mutex    queryMutex;

    CpuGpuUsage querySync() {
        return queryUsageSync(monitor, queryMutex);
    }
};

struct UsageStat {
    double  cpu        = 0.0;
    int64_t cpuCores   = 0;
    double  memPct     = 0.0;
    int64_t memUsedMb  = 0;
    int64_t memTotalMb = 0;
    size_t  gpuCount   = 0;
    double  gpuPeakPct = 0.0;
};

/// 解析 agent 侧广播的用量 JSON (与 [usageToJson] 对应)
static std::optional<CpuGpuUsage> parseUsageJson(const std::string& raw) {
    try {
        auto j = utilxx_base::Json::parse(raw);
        if (!j.is_object()) {
            return std::nullopt;
        }
        CpuGpuUsage usage;
        usage.cpuUsagePercent = j.value("cpu", 0.0);
        usage.cpuCoreCount
            = static_cast<uint32_t>(std::max<int64_t>(0, j.value<int64_t>("cpu_cores", 0)));
        usage.memory.totalPhysicalMB
            = static_cast<uint64_t>(std::max<int64_t>(0, j.value<int64_t>("mem_total_mb", 0)));
        usage.memory.usedPhysicalMB
            = static_cast<uint64_t>(std::max<int64_t>(0, j.value<int64_t>("mem_used_mb", 0)));
        usage.memory.availablePhysicalMB = static_cast<uint64_t>(
            std::max<int64_t>(0, j.value<int64_t>("mem_available_mb", 0))
        );
        usage.memory.usagePercent = j.value("mem_percent", 0.0);
        if (j.contains("gpus") && j["gpus"].is_array()) {
            for (const auto& elem : j["gpus"]) {
                if (!elem.is_object()) {
                    continue;
                }
                GpuInfo gpu;
                gpu.name         = elem.value("name", std::string{});
                gpu.usagePercent = elem.value("usage_percent", 0.0);
                gpu.dedicatedVramMB
                    = static_cast<uint64_t>(std::max<int64_t>(0, elem.value<int64_t>("dedicated_vram_mb", 0)));
                gpu.dedicatedVramUsedMB = static_cast<uint64_t>(
                    std::max<int64_t>(0, elem.value<int64_t>("dedicated_vram_used_mb", 0))
                );
                gpu.sharedVramMB
                    = static_cast<uint64_t>(std::max<int64_t>(0, elem.value<int64_t>("shared_vram_mb", 0)));
                gpu.sharedVramUsedMB = static_cast<uint64_t>(
                    std::max<int64_t>(0, elem.value<int64_t>("shared_vram_used_mb", 0))
                );
                usage.gpus.push_back(std::move(gpu));
            }
        }
        return usage;
    } catch (...) {
        return std::nullopt;
    }
}

/// 从快照直接算展示用统计 (不再经过 JSON 中转)
static UsageStat usageStatOf(const CpuGpuUsage& usage) {
    UsageStat st;
    st.cpu        = usage.cpuUsagePercent;
    st.cpuCores   = usage.cpuCoreCount;
    st.memPct     = usage.memory.usagePercent;
    st.memUsedMb  = static_cast<int64_t>(usage.memory.usedPhysicalMB);
    st.memTotalMb = static_cast<int64_t>(usage.memory.totalPhysicalMB);
    st.gpuCount   = usage.gpus.size();
    for (const auto& gpu : usage.gpus) {
        if (gpu.usagePercent > st.gpuPeakPct) {
            st.gpuPeakPct = gpu.usagePercent;
        }
    }
    return st;
}

static std::string buildUsageInfoDocJson(const SysMonClientCtx&, const UsageStat& st) {
    // 组件项经描述层与扩展 kit 拼接 (同一份描述, 终端与将来的 GUI 客户端共用;
    // 每行是一个 Text, 语义色用 color)
    std::vector<pluginxx::ui::ItemPtr> items;
    auto                               pushText = [&](const std::string& text, std::string color = {}) {
        utilxx_base::Json params;
        params["text"] = text;
        if (!color.empty()) {
            params["color"] = std::move(color);
        }
        items.push_back(agentxx::ui::kit::text(params));
    };
    pushText(fmt::format("|- CPU {:.0f}% · {}x", st.cpu, st.cpuCores));
    std::string ram = fmt::format("|- RAM {:.0f}%", st.memPct);
    if (st.memTotalMb > 0) {
        const auto mbToBytes = [](int64_t mb) {
            return static_cast<uint64_t>(mb) * 1024 * 1024;
        };
        ram = fmt::format(
            "{} · {}/{}",
            ram,
            utilxx_base::formatSize(mbToBytes(st.memUsedMb), 1024, false),
            utilxx_base::formatSize(mbToBytes(st.memTotalMb), 1024, false)
        );
    }
    pushText(ram);
    if (st.gpuCount == 1) {
        pushText(fmt::format("|- GPU {:.0f}%", st.gpuPeakPct));
    } else if (st.gpuCount > 1) {
        pushText(fmt::format("|- GPU {:.0f}% · {}x", st.gpuPeakPct, st.gpuCount));
    }
    utilxx_base::Json out;
    out["blocks"] = pluginxx::ui::dumpBlocks(items);
    return out.dump();
}

static void refreshUsageDisplay(SysMonClientCtx& ctx) {
    if (!ctx.has_usage) {
        return;
    }
    const UsageStat st = usageStatOf(ctx.last_usage);
    const bool      on = ctx.usage_enabled.load(std::memory_order_relaxed);
    // 内容注册归 client start 事务 (协程里 co_await 注册); 这里只推内容 (提交即返回)
    // 文档在这一条线程上算 (数据也在这里更新): publish 记住一份, 生成函数
    // (插件执行线程) 之后回的是那份拷贝, 不跨线程读别人的状态。
    if (ctx.section) {
        if (on) {
            ctx.section->publish(buildUsageInfoDocJson(ctx, st));
        } else {
            utilxx_base::Json off;
            off["blocks"] = utilxx_base::Json::array();
            ctx.section->publish(off.dump());
        }
    }
}

/// client 侧注册事务 (协程形态): 无 UI 能力时只登记能力后静默降级
///
/// 注册都是提交 + `co_await`: 不阻塞插件执行线程, 失败只记日志 (与原同步版同样
/// 不影响其他展示能力)。
static asio::awaitable<void> sysMonClientSetupAsync(SysMonClientCtx& ctx) {
    const PluginxxHost* host = ctx.host;

    // 能力: agentxx.client.system_usage —— client 侧的官方能力 id (client 主程序声明它);
    // client 插件与脚本在自己进程里也能读到当前机器负担。登记在 UI 判断之前:
    // 没有界面能力的主程序 (如 cli) 也能调用它。
    if (ctx.iface.capabilities && ctx.iface.capabilities->register_capability) {
        co_await capabilityAsync(
            ctx,
            agentxx::plugin::capabilities::ClientSystemUsage,
            [](SysMonClientCtx& c, const PluginxxHost*, std::string_view, std::string_view)
                -> asio::awaitable<std::string> {
                auto usage = co_await offloadAsync(c, [&c](const PluginxxCancelToken*) {
                    return c.querySync();
                });
                co_return usageToJson(usage);
            }
        );
    }

    const auto ui = ctx.iface.clientUi;
    if (!ui) {
        co_return;
    }

    {
        // Info 段落: 声明项 + 内容 (内容只推不算, 生成函数回最近一次推的文档)
        utilxx_base::Json data = utilxx_base::Json::object();
        data["title"]          = "System";
        ctx.section            = co_await agentxx::plugin::clientRegisterContentAsync(
            ctx,
            agentxx::plugin::ContentSpec{
                .slot  = "info",
                .id    = "agentxx_system_monitor.usage",
                .title = "System",
                .data  = data,
            }
        );
        if (!ctx.section) {
            ctx.log.log(3, "register info section failed (declarative content rejected)");
        }
    }

    const auto broadcasts = ctx.iface.broadcasts;
    if (broadcasts && broadcasts->subscribe_broadcast) {
        const auto idSv = agentxx::plugin::PluginStringView::fromCstr(
            "plugin.agentxx_system_monitor.usage"
        );
        auto res = co_await agentxx::plugin::clientTableOpAsync(
            ctx,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return broadcasts->subscribe_broadcast(
                    host,
                    nullptr,
                    &idSv,
                    [](const PluginxxStringView* payload_json, void* ud) {
                        auto* ctx = static_cast<SysMonClientCtx*>(ud);
                        if (!ctx || PluginStringView::empty(payload_json)) {
                            return;
                        }
                        // 频道值就是用量 JSON (主程序按原文转发): 解析一次存快照
                        const std::string payload{
                            payload_json->data,
                            static_cast<size_t>(payload_json->size)
                        };
                        if (auto parsed = parseUsageJson(payload)) {
                            ctx->last_usage = std::move(*parsed);
                            ctx->has_usage  = true;
                        }
                        refreshUsageDisplay(*ctx);
                    },
                    &ctx,
                    nullptr,
                    cb,
                    ud,
                    err
                );
            }
        );
        if (!res.ok()) {
            ctx.log.log(3, fmt::format("subscribe usage channel failed: {}", res.text()));
        }
    }

    if (ui->register_command) {
        // 命令回调是异步操作约定: 动作 JSON 经回调自己的 notify 交回 (本插件同步给)
        const auto nameSv = agentxx::plugin::PluginStringView::fromCstr("sysinfo");
        const auto descSv = agentxx::plugin::PluginStringView::fromCstr(
            "Toggle system resource usage display in sidebar Info section"
        );
        auto res = co_await agentxx::plugin::clientTableOpAsync(
            ctx,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return ui->register_command(
                    host,
                    &nameSv,
                    &descSv,
                    [](void*                         ud,
                       const PluginxxStringView*     args_json,
                       const PluginxxOperatorNotify* notify,
                       PluginxxString*               error_out) -> int32_t {
                        (void)args_json;
                        (void)error_out;
                        auto* ctx = static_cast<SysMonClientCtx*>(ud);
                        if (!ctx) {
                            return -1;
                        }
                        const bool next = !ctx->usage_enabled.load(std::memory_order_relaxed);
                        ctx->usage_enabled.store(next, std::memory_order_relaxed);
                        refreshUsageDisplay(*ctx);
                        const std::string payload
                            = next ? R"_({"enabled":true})_" : R"_({"enabled":false})_";
                        agentxx::plugin::clientSendPluginData(
                            ctx->host,
                            ctx->iface.wire,
                            "agentxx.client.plugin.agentxx_system_monitor.usage_enabled",
                            payload
                        );
                        // 客户端状态要问 client io 线程: 交给协程等 (不阻塞插件执行线程),
                        // 结果到了再交回动作。`notify` 的两个字段按值带走, 回调返回后
                        // 指针本身不再可用。
                        const auto done = *notify;
                        ctx->spawn([next, done](SysMonClientCtx& c, pluginxx::OpCtl&) -> asio::awaitable<void> {
                            std::string text
                                = next ? "System resource info: ON" : "System resource info: OFF";
                            const std::string stateStr = co_await c.clientStateAsync();
                            if (!stateStr.empty() && stateStr != "{}") {
                                try {
                                    auto st = utilxx_base::Json::parse(stateStr);
                                    if (st.contains("agentPlugins")
                                        && st["agentPlugins"].is_array()) {
                                        bool found = false;
                                        for (const auto& v : st["agentPlugins"]) {
                                            if (v.is_object()
                                                && v.value("name", std::string{})
                                                       == "agentxx_system_monitor") {
                                                found = true;
                                            }
                                        }
                                        if (!found) {
                                            text += " (warn: plugin missing on server side; toggle "
                                                    "is local only)";
                                        }
                                    }
                                } catch (...) {
                                }
                            }
                            utilxx_base::Json out;
                            out["action"] = "toast";
                            out["text"]   = text;
                            out["level"]  = 0;
                            agentxx::plugin::notifyText(&done, out.dump());
                        });
                        return 0;
                    },
                    &ctx,
                    cb,
                    ud,
                    err
                );
            }
        );
        if (!res.ok()) {
            ctx.log.log(3, fmt::format("register command `sysinfo` failed: {}", res.text()));
        }
    }
    co_return;
}

static void sysMonClientStart( 
    SysMonClientCtx&              ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_system_monitor client start: notify required"
            );
        }
        return;
    }
    // 注册事务写成协程: 三条注册提交后并发跑, 全部有结果才交回
    auto later = agentxx::plugin::finishLater(notify);
    ctx.spawn([later](SysMonClientCtx& c, pluginxx::OpCtl&) -> asio::awaitable<void> {
        co_await sysMonClientSetupAsync(c);
        later.ok();
        co_return;
    });
    later.provider();
    return;
}

static void sysMonClientStop(
    SysMonClientCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // UI 注册与订阅由主程序在 stop 后统一撤销。
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

AGENTXX_CLIENT_PLUGIN_EXPORT(
    SysMonClientCtx,
    "agentxx_system_monitor",
    "1.2.0",
    "System resource usage: Info section (CPU/RAM/GPU), /sysinfo toggle",
    sysMonClientStart,
    sysMonClientStop
);
