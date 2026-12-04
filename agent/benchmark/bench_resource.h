#pragma once

namespace agentxx {
namespace bench {

/// 模式 1: 同一进程 CLI 资源测试 (startup, 100K, 200K)
void benchResourceCli();

/// 模式 2: 同一进程 TUI 资源测试 (startup, 100K, 200K)
void benchResourceTui();

/// 模式 3: 拆分两进程 CLI+Server 资源测试 (分别测量两者)
void benchResourceSplitCli();

/// 模式 4: 拆分两进程 TUI+Server 资源测试 (分别测量两者)
void benchResourceSplitTui();

/// 对照组: libagentxx_shared 动态库资源测试
void benchResourceFfi();

// ---------------------------------------------------------------------------
// 真实运行场景 (bench_resource_real.cpp)
// ---------------------------------------------------------------------------

/// 场景 1: 真实运行的 TUI (FTXUI 界面线程运行, 真实渲染帧) + 同进程 server
/// - 覆盖: 真实渲染帧耗时/帧数、渲染输出字节、TUI 侧内存 (消息窗口/渲染缓存)
void benchResourceRealTui();

/// 场景 2: 真实 server 子进程单独运行 (无客户端常驻)
/// - 覆盖: 空载稳态/空载波动/真实 WS 轮次驱动/客户端断开后的回收情况
void benchResourceServerOnly();

/// 场景 3: 真实 TUI 子进程 (伪终端驱动, 等同用户敲键盘) + 真实 server 子进程
/// - 仅 POSIX (需要伪终端); Windows 上跳过并说明
void benchResourceRealTuiChild();

/// 场景 4: 逐插件加载/卸载的内存边际成本与回收量
void benchResourcePluginAttrib();

/// 场景 5: 真实 TUI 长上下文 (真实流式回复 + 逐字渲染 + 超限后自动压缩后的稳态)
/// - 逐轮真实对话, **累计内容字节** 达到 20M/100M/200M/1G/2G 时采样
///   (真实轮次先累积 2 MB, 其余按差额注入展示历史, 见 `AGENTXX_TUI_CTX_MODE`)
/// - 环境变量说明见该函数上方的注释 (AGENTXX_TUI_CTX_*)
void benchResourceTuiLongCtx();

/// 场景 6: 仅 server 形态的长上下文 (与场景 5 同一套驱动与五档采样点)
/// - 同一个进程内创建 server 侧 (AgentHost + 插件 + 会话库 + 会话端点), 客户端只作协议端点:
///   不启动 FTXUI、不加载客户端插件
/// - 与场景 5 同档位的 RSS 差值 = 界面线程 + 客户端插件 + 渲染缓存的代价
/// - 环境变量前缀 `AGENTXX_SRV_CTX_*` (各项含义与场景 5 相同)
void benchResourceServerLongCtx();

/// 运行全部真实运行场景
void benchResourceRealAll();

/// 运行全部资源基准测试
void benchResourceAll();

} // namespace bench
} // namespace agentxx
