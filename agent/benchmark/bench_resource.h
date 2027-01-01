#pragma once

#include <vector>

namespace agentxx {
namespace bench {

class BenchReporter;

/// 模式 1: 同一进程 stdio 客户端资源测试 (startup, 100K, 200K + 真实逐轮往返)
void benchResourceStdio(BenchReporter& reporter);

/// 对照组: libagentxx_shared 动态库资源测试
void benchResourceFfi(BenchReporter& reporter);

// ---------------------------------------------------------------------------
// 真实运行场景 (bench_resource_real.cpp)
// ---------------------------------------------------------------------------

/// 场景 1: 真实运行的 TUI (FTXUI 界面线程运行, 真实渲染帧) + 同进程 server
/// - 覆盖: 真实渲染帧耗时/帧数、渲染输出字节、TUI 侧内存 (消息窗口/渲染缓存)
void benchResourceRealTui(BenchReporter& reporter);

/// 场景 2: 真实 server 子进程单独运行 (无客户端常驻)
/// - 覆盖: 空载稳态/空载波动/真实 WS 轮次驱动/客户端断开后的回收情况
void benchResourceServerOnly(BenchReporter& reporter);

/// 场景 3: 真实 TUI 子进程 (伪终端驱动, 等同用户敲键盘) + 真实 server 子进程
/// - 仅 POSIX (需要伪终端); Windows 上跳过并说明
void benchResourceRealTuiChild(BenchReporter& reporter);

/// 场景 4: 逐插件加载/卸载的内存边际成本与回收量
void benchResourcePluginAttrib(BenchReporter& reporter);

/// 场景 5: 真实 TUI 长上下文 (真实流式回复 + 逐字渲染 + 超限后自动压缩后的稳态)
/// - 逐轮真实对话, 7 个采样点: 活上下文 100K/200K token 两档, 之后是累计内容
///   20M/100M/200M/1G/2G 五档 (真实轮次先累积 2 MB, 其余按差额注入展示历史,
///   见 `AGENTXX_TUI_CONTEXT_MODE`)
/// - 压缩统一约定在活上下文 500K token 时触发 (`AGENTXX_TUI_CONTEXT_COMPACT_AT`)
/// - 环境变量说明见该函数上方的注释 (AGENTXX_TUI_CONTEXT_*)
void benchResourceTuiLongCtx(BenchReporter& reporter);

/// 场景 6: 仅 server 形态的长上下文 (与场景 5 同一套驱动与 7 个采样点)
/// - 同一个进程内创建 server 侧 (AgentHost + 插件 + 会话库 + 会话端点), 客户端只作协议端点:
///   不启动 FTXUI、不加载客户端插件
/// - 与场景 5 同档位的 RSS 差值 = 界面线程 + 客户端插件 + 渲染缓存的代价
/// - 环境变量前缀 `AGENTXX_SRV_CONTEXT_*` (各项含义与场景 5 相同)
void benchResourceServerLongCtx(BenchReporter& reporter);

/// 运行全部真实运行场景
void benchResourceRealAll(BenchReporter& reporter);

/// 资源场景清单表的一项 (模块名 / 描述 / 入口 / 是否算作聚合场景)
struct ResourceSceneEntry {
    const char* name;
    const char* description;
    void (*run)(BenchReporter&);
    bool aggregate = true; ///< true: resource 聚合运行时按子进程逐个执行
};

/// 全部资源场景的清单 (注册、分发、聚合三处共用这一份)
const std::vector<ResourceSceneEntry>& resourceScenes();

/// 运行全部资源基准测试
void benchResourceAll(BenchReporter& reporter);

} // namespace bench
} // namespace agentxx
