// 真实轮次长上下文基准的公共部分:
// - 统一的档位与选项 (累计 token 消耗 5 档 + 活上下文长度 3 档, 统一流式与压缩标准)
// - 客户端侧观测 (传输代理看轮次终态 / 上下文统计 / 流式增量)
// - 形态接口 (CtxShape) 与驱动 (CtxDriver): 逐轮驱动、按档位采样、汇总输出
//
// 六个场景 (tui_channel_server / tui_ws_server / only_server / stdio_channel_server /
// stdio_ws_server / ffi) 各实现一份 CtxShape, 驱动与采样都由这里统一.

#pragma once

#include "bench_mem_logical.h"
#include "bench_mem_probe.h"
#include "bench_report.h"
#include "bench_resource_util.h"
#include "bench_util.h"

#include "agentxx/agent/io/transport.h"
#include "agentxx/agent/io/wire_messages.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace agentxx {
namespace bench {

// ---------------------------------------------------------------------------
// 档位与统一选项
// ---------------------------------------------------------------------------

/// 采样点的两种度量
enum class CtxPointKind : uint8_t {
    Context,    ///< 活上下文长度 (Session::contextStats->contextTokens)
    Cumulative, ///< 累计 token 消耗 (Session::contextStats->usage.totalTokens)
};

/// 一个采样点
struct CtxPoint {
    std::string  name; ///< 报告里的 point 名 (ctx100k / cum20m)
    CtxPointKind kind  = CtxPointKind::Context;
    size_t       value = 0; ///< token 数
};

/// 六个长上下文场景共用的选项
///
/// 环境变量统一用前缀 `AGENTXX_CTX_`, 默认值就是统一标准:
/// 单条 user 输入 8 KB、每步 assistant 输出 4 KB (工具调用 + 思考 90% + 正文 10%),
/// 一条 user 消息最多 500 次工具调用循环、12 帧 SSE、帧间隔 18 ms (每步约 1,024 token:
/// 工具调用步 11 个文本帧 × 18 ms ≈ 5,170 tps, 最终回复步 12 帧 ≈ 4,740 tps)、
/// 500K token 压缩 (模型上限 = 500K × 4/3 = 682,666)。
struct CtxOptions {
    std::string           mode; ///< 报告里的 mode (场景名, 不带 `resource_` 前缀)
    std::string           tag;  ///< 日志前缀
    std::vector<CtxPoint> contextPoints;    ///< 按 value 升序
    std::vector<CtxPoint> cumulativePoints; ///< 按 value 升序

    size_t msgBytes       = 8192;
    size_t compactAt      = 500 * 1024;
    size_t modelMax       = 0;
    size_t chunks         = 12;
    int    chunkDelayMs   = 18;
    size_t replyBytes     = 4096;
    size_t loopSteps      = 500; ///< 一条 user 消息最多几次 assistant 工具调用循环
    bool   usePlugins     = true;
    bool   useStore       = true;
    bool   dumpHeapBlocks = false;
    bool   compactAtEnd   = false;
    size_t maxSteps       = 30000;
    int    stepTimeoutMs  = 180000;
};

/// 解析环境变量 `AGENTXX_CTX_*`, 用场景名填 `mode` / `tag`
CtxOptions parseCtxOptions(std::string_view sceneName);

/// 一档目标的可读文本 (例如 `ctx100k = 102400 token`)
std::string ctxPointTargetText(const CtxPoint& point);

/// 第 index 轮 (0 起) 的用户输入正文: 前缀 + 填充到 msgBytes 字节
std::string makeCtxProbeText(size_t index, size_t msgBytes);

// ---------------------------------------------------------------------------
// 客户端侧观测: 传输代理在 recv() 里记录轮次终态与上下文统计
// ---------------------------------------------------------------------------

/// 观测结果快照
struct CtxObservationSnapshot {
    uint64_t turnResults      = 0; ///< 收到的 WireTurnResult 条数
    uint64_t contextStatsSeq  = 0; ///< 收到的 WireContextStats 条数
    uint64_t usageSteps       = 0; ///< 累计用量发生变化的次数 (一次 assistant 响应完成一步)
    uint64_t contextTokens    = 0; ///< 最近一条上下文统计的活上下文
    uint64_t maxContextTokens = 0;
    uint64_t totalTokens      = 0; ///< 最近一条上下文统计的累计用量
    uint64_t deltaEvents      = 0; ///< 收到的 WireDelta 条数
    uint64_t deltaBytes       = 0; ///< 流式正文文本字节合计
    uint64_t sends            = 0;
    uint64_t recvs            = 0;
};

/// 客户端侧的会话事件观测 (可在任意线程被调用)
class CtxObservation {
public:
    void noteSend();
    void noteWireMessage(const agent::WireMessage& msg);
    CtxObservationSnapshot snapshot() const;

private:
    mutable std::mutex     mutex_;
    CtxObservationSnapshot snap_{};
    uint64_t               lastTotalTokens_ = 0; ///< 上一条上下文统计的累计用量 (判定一步完成)
};

/// 传输计数与观测代理: 包在客户端 transport 上
class CtxObservingTransport : public agent::AgentIOTransportBase {
public:
    CtxObservingTransport(
        std::shared_ptr<agent::AgentIOTransportBase> inner,
        std::shared_ptr<CtxObservation>               observation
    );

    agent::TransportSendStatus send(agent::WireMessage msg) override;
    asio::awaitable<std::optional<agent::WireMessage>> recv() override;
    void close() override;
    bool alive() const noexcept override;

    /// 被包装的传输 (连接握手等直接用)
    const std::shared_ptr<agent::AgentIOTransportBase>& inner() const noexcept {
        return inner_;
    }

private:
    std::shared_ptr<agent::AgentIOTransportBase> inner_;
    std::shared_ptr<CtxObservation>               observation_;
};

// ---------------------------------------------------------------------------
// 形态接口与驱动
// ---------------------------------------------------------------------------

/// 某一轮结束后的运行时统计 (与档位判定、报告字段一致)
struct CtxStats {
    bool     valid            = false;
    size_t   contextTokens    = 0; ///< 活上下文 token
    size_t   maxContextTokens = 0; ///< 模型上限 token
    uint64_t cumulativeTokens = 0; ///< 累计消耗 token
    size_t   viewCount        = 0;
    size_t   viewBytes        = 0;
    size_t   llmCount         = 0;
    size_t   llmBytes         = 0;
    size_t   clientMsgs       = 0; ///< TUI 侧展示消息条数
    size_t   clientBytes      = 0; ///< TUI 侧展示消息近似字节
    uint64_t frames           = 0; ///< TUI 累计渲染帧数
    double   frameRenderMs    = 0.0; ///< TUI 累计渲染耗时 (只算组件树构建)
    uint64_t compactions      = 0; ///< 压缩次数 (mock 侧统计)
    uint64_t deltaEvents      = 0; ///< 收到的流式增量条数
    uint64_t deltaBytes       = 0; ///< 流式正文文本字节合计
};

/// 被测量的一侧 (side + 进程)
struct CtxSide {
    std::string side; ///< self / client / server
    uint32_t    pid = 0; ///< 0 = 本进程
};

/// 等待一步的结果 (一步 = 一次 assistant 响应, 一次 LLM 请求)
struct CtxStepWait {
    bool ok        = false; ///< false = 超时
    bool stepDone  = false; ///< 有一次 assistant 响应完成 (累计用量增加)
    bool turnEnded = false; ///< 当前 user 消息的循环结束 (收到轮次终态)
};

/// 一个运行形态: 建立被测运行时、驱动真实轮次、提供状态与逻辑内存
class CtxShape {
public:
    virtual ~CtxShape() = default;

    /// 报告里的 mode 名
    virtual std::string mode() const = 0;

    /// 建立运行时并等到就绪; 失败抛 std::runtime_error
    virtual void open(const CtxOptions& opts) = 0;

    /// 预热一轮 ("hello"), 等它结束
    virtual void warmup(const CtxOptions& opts) = 0;

    /// 发送第 index 条 user 消息 (真实输入路径); 失败返回 false
    virtual bool sendTurn(const CtxOptions& opts, size_t index) = 0;

    /// 等下一步 assistant 响应或轮次结束; 见 CtxStepWait
    virtual CtxStepWait waitStep(const CtxOptions& opts) = 0;

    /// 读当前统计 (便宜字段; 采样点再调 fillDetail 补字节数)
    virtual CtxStats readStats() = 0;

    /// 补上采样点才需要算的字段 (展示窗口 / LLM 上下文字节、TUI 快照统计)
    virtual void fillDetail(CtxStats& stats) = 0;

    /// 被测量的进程列表
    virtual std::vector<CtxSide> sides() const = 0;

    /// 某一侧的逻辑内存行 (agent / TUI / 会话库磁盘; 没有则返回空)
    virtual std::vector<LogicalMemRow> logicalRows(const CtxSide& side) = 0;

    /// 某一侧的补充说明 (例如 "客户端帧 ..." / "协议端点")
    virtual std::string sideNote(const CtxSide& side, const CtxStats& stats) {
        (void)side;
        (void)stats;
        return {};
    }

    /// 形态是否有 TUI 界面 (帧统计与快照属于 client/self 侧)
    virtual bool hasTui() const {
        return false;
    }

    /// 形态的进程是否为同一进程 (side 名字为 self) 还是两侧 (client + server)
    virtual size_t mockTurnCount() const {
        return 0;
    }
    virtual size_t mockToolCount() const {
        return 0;
    }
    virtual size_t mockCompactCount() const {
        return 0;
    }
    virtual size_t agentPluginCount() const {
        return 0;
    }
    virtual size_t clientPluginCount() const {
        return 0;
    }

    /// 某侧的分阶段内存追踪器 (没有返回 nullptr)
    virtual MemPhaseTracker* phaseTracker(const std::string& side) {
        (void)side;
        return nullptr;
    }

    /// 收尾: 停线程、停子进程、恢复 stdout、删临时目录
    virtual void close() = 0;
};

/// 驱动: 逐轮驱动、按档位采样、打印汇总
class CtxDriver {
public:
    CtxDriver(const CtxOptions& opts, CtxShape& shape, BenchReporter& reporter);
    ~CtxDriver();

    CtxDriver(const CtxDriver&)            = delete;
    CtxDriver& operator=(const CtxDriver&) = delete;

    /// 预热一轮并把统一标准打印到 console; 返回 false 表示无法继续
    bool prepare();

    /// 按档位逐轮驱动并采样
    void drive();

    /// 打印分阶段表与采样汇总, 并把阶段表挂到报告
    void printSummary(std::ostream& os);

    /// 汇总输出缓冲 (TUI / stdio 形态期间 stdout 被捕获, 结束后再输出)
    std::ostringstream& console() {
        return console_;
    }

private:

    /// 汇总表里的一行 (一个采样点的一条 side)
    struct SampleRow {
        std::string point;
        std::string side;
        uint64_t    cumulativeTokens = 0;
        uint64_t    contextTokens    = 0;
        size_t      storeBytes       = 0;
        size_t      memContentBytes  = 0;
        double      avgStepMs        = -1.0;
    };

    /// 每侧各自的采样窗口 (CPU 窗口、TUI 帧基线)
    struct SideState {
        CtxSide          side;
        CpuWindowDetail  cpuWin;
        uint64_t         lastFrames        = 0;
        double           lastFrameRenderMs = 0.0;
    };

    void takeSample(const CtxPoint& point, CtxStats& stats);
    void compactHeapAtEnd();

    const CtxOptions& opts_;
    CtxShape&         shape_;
    BenchReporter&    reporter_;

    std::ostringstream console_;
    std::vector<SideState> sides_;

    size_t userTokensPerMessage_ = 0;
    size_t replyTokensPerStep_   = 0;

    size_t step_        = 0;
    size_t userTurns_   = 0;
    size_t nextCtx_     = 0;
    size_t nextCum_     = 0;
    size_t seededTotal_ = 0;

    std::chrono::steady_clock::time_point driveStart_    = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point intervalStart_ = std::chrono::steady_clock::now();
    size_t                                intervalSteps_ = 0;

    std::vector<SampleRow>      rows_;
    std::vector<ResourceResult> samples_;
};

// ---------------------------------------------------------------------------
// 公共辅助
// ---------------------------------------------------------------------------

/// 公共辅助: 解析选项、打开形态、驱动、收尾并输出缓冲与汇总
void runCtxScene(
    std::string_view          sceneName,
    BenchReporter&           reporter,
    std::unique_ptr<CtxShape> shape
);

/// 尺寸文本 (1024 进制: B / KB / MB / GB)
std::string fmtSize(size_t bytes);

/// token 数文本 (100K / 20M / 1G 这种短写法)
std::string fmtTokens(size_t tokens);

/// 线程退出守卫: 提前返回时先停止 io_context / 释放 work guard 再 join
struct ThreadExitGuard {
    std::thread*          thread = nullptr;
    std::function<void()> beforeJoin;

    ~ThreadExitGuard();
};

/// 标准输出捕获: 把 fd 1 重定向到文件或空设备 (TUI 绘制与 stdio 逐字输出用)
///
/// FTXUI 与 StdIOClientAgentIO 直接写 stdout (没有可注入的输出流), 长跑必须把
/// fd 1 隔离掉; 捕获期间不要派生子进程 (子进程会继承重定向后的 fd 1)。
class StdoutCapture {
public:
    /// captureToFile=true 时写进 path; false 时丢弃到 NUL / /dev/null
    explicit StdoutCapture(bool captureToFile, std::string path);
    ~StdoutCapture();

    StdoutCapture(const StdoutCapture&)            = delete;
    StdoutCapture& operator=(const StdoutCapture&) = delete;

    void   restore();
    size_t capturedBytes() const;

private:
    void closeHandles();

    std::string path_;
    int         savedFd_  = -1;
    int         fileFd_   = -1;
    bool        restored_ = false;
};

/// 等待 TUI 渲染出至少 frameCount 帧 (超时返回 false)
template<typename TuiT>
bool waitTuiFrames(const std::shared_ptr<TuiT>& tui, uint64_t frameCount, int timeoutMs) {
    const auto deadline
        = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (tui->frameStats().frames >= frameCount) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return tui->frameStats().frames >= frameCount;
}

/// 等待 TUI 渲染稳定: 帧数在 stableMs 内不再增长 (或超时)
template<typename TuiT>
void waitTuiFramesSettled(
    const std::shared_ptr<TuiT>& tui,
    int                          stableMs  = 250,
    int                          timeoutMs = 5000
) {
    auto     deadline   = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    auto     lastChange = std::chrono::steady_clock::now();
    uint64_t last       = tui->frameStats().frames;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        uint64_t now = tui->frameStats().frames;
        if (now != last) {
            last       = now;
            lastChange = std::chrono::steady_clock::now();
        } else if (std::chrono::steady_clock::now() - lastChange
                   > std::chrono::milliseconds(stableMs)) {
            break;
        }
    }
}

} // namespace bench
} // namespace agentxx
