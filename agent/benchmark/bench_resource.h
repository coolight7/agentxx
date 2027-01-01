#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace agentxx {
namespace bench {

class BenchReporter;

// ---------------------------------------------------------------------------
// 真实轮次长上下文场景 (六个形态, 公共驱动见 bench_resource_ctx.h)
//
// 每个场景都逐轮跑真实对话: 输入走真实客户端入口, 流式回复经真实传输与渲染,
// 采样点为活上下文 100K / 200K / 400K token 与累计消耗 20M / 100M / 200M / 1G / 2G token,
// 压缩统一在活上下文 500K token 触发 (模型上限 682,666)。环境变量前缀 AGENTXX_CTX_。
// ---------------------------------------------------------------------------

/// TUI 客户端 + 进程内 Channel + agent (同本地 tui 模式)
void benchResourceTuiChannelServer(BenchReporter& reporter);

/// TUI 客户端 (基准进程内) + agentxx server 子进程 (WebSocket, 同远程 tui 模式)
void benchResourceTuiWsServer(BenchReporter& reporter);

/// 仅 agentxx server 子进程 (WS 协议端点驱动, 无界面、无客户端插件)
void benchResourceOnlyServer(BenchReporter& reporter);

/// stdio 客户端 + 进程内 Channel + agent (同本地 stdio 模式)
void benchResourceStdioChannelServer(BenchReporter& reporter);

/// stdio 客户端 (基准进程内) + agentxx server 子进程 (WebSocket, 同远程 stdio 模式)
void benchResourceStdioWsServer(BenchReporter& reporter);

/// FFI 嵌入 (基准进程内 dlopen libagentxx_shared, C ABI 驱动)
void benchResourceFfi(BenchReporter& reporter);

/// 资源场景清单表的一项 (模块名 / 描述 / 入口 / 超时)
struct ResourceSceneEntry {
    const char* name;
    const char* description;
    void (*run)(BenchReporter&);
    bool aggregate = true; ///< true: resource 聚合运行时按子进程逐个执行
    /// 聚合运行时该场景的子进程超时 (毫秒); 0 = 用默认值或 AGENTXX_BENCH_CHILD_TIMEOUT_MS
    int64_t timeoutMs = 0;
};

/// 全部资源场景的清单 (注册、分发、聚合三处共用这一份)
const std::vector<ResourceSceneEntry>& resourceScenes();

/// 运行全部资源基准测试
void benchResourceAll(BenchReporter& reporter);

} // namespace bench
} // namespace agentxx
