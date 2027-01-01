// 真实轮次长上下文基准的公共实现: 选项解析、客户端观测代理、驱动与采样输出、公共辅助

#include "bench_resource_ctx.h"

#include "bench_mem_logical.h"

#include "fmt/format.h"
#include "neograph/types.h"
#include "utilxx_base/env.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <ostream>

#if XX_IS_WIN_D
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace agentxx {
namespace bench {

namespace {

/// 去掉空白后的拷贝
std::string trimText(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            out.push_back(c);
        }
    }
    return out;
}

/// 解析尺寸文本: 支持 K / M / G 后缀 (1024 进制, 大小写不敏感), 纯数字按原值
bool parseSizeText(std::string_view text, size_t& out) {
    const std::string item = trimText(text);
    if (item.empty()) {
        return false;
    }
    size_t scale = 1;
    switch (item.back()) {
        case 'K':
        case 'k':
            scale = 1024ull;
            break;
        case 'M':
        case 'm':
            scale = 1024ull * 1024ull;
            break;
        case 'G':
        case 'g':
            scale = 1024ull * 1024ull * 1024ull;
            break;
        default:
            break;
    }
    std::string digits = item;
    if (scale != 1) {
        digits.pop_back();
    }
    if (digits.empty()) {
        return false;
    }
    for (char c : digits) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    out = static_cast<size_t>(std::strtoull(digits.c_str(), nullptr, 10)) * scale;
    return true;
}

/// token 数短名: 102400 -> 100k, 20971520 -> 20m
std::string tokenSizeName(size_t value) {
    constexpr size_t kKib = 1024ull;
    constexpr size_t kMib = 1024ull * 1024ull;
    constexpr size_t kGib = 1024ull * 1024ull * 1024ull;
    if (value != 0 && value % kGib == 0) {
        return fmt::format("{}g", value / kGib);
    }
    if (value != 0 && value % kMib == 0) {
        return fmt::format("{}m", value / kMib);
    }
    if (value != 0 && value % kKib == 0) {
        return fmt::format("{}k", value / kKib);
    }
    return fmt::format("{}", value);
}

/// 采样点报告名: ctx + token 数短名 / cum + token 数短名
std::string pointName(CtxPointKind kind, size_t value) {
    return (kind == CtxPointKind::Context ? "ctx" : "cum") + tokenSizeName(value);
}

/// 解析 `AGENTXX_CTX_POINTS`
/// - `ctx` 前缀 = 活上下文 token 目标; `cum` 前缀 = 累计 token 消耗目标
/// - 支持 K / M / G 后缀 (1024 进制), 纯数字按 token 数
std::vector<CtxPoint> parseCtxPoints(std::string_view text) {
    std::vector<CtxPoint> out;
    size_t                start = 0;
    while (start <= text.size()) {
        size_t comma = text.find(',', start);
        if (comma == std::string_view::npos) {
            comma = text.size();
        }
        std::string item = trimText(text.substr(start, comma - start));
        if (!item.empty()) {
            CtxPoint         point;
            std::string_view rest{item};
            if (rest.size() > 3
                && std::tolower(static_cast<unsigned char>(rest[0])) == 'c'
                && std::tolower(static_cast<unsigned char>(rest[1])) == 't'
                && std::tolower(static_cast<unsigned char>(rest[2])) == 'x') {
                point.kind = CtxPointKind::Context;
                rest       = rest.substr(3);
            } else if (rest.size() > 3
                       && std::tolower(static_cast<unsigned char>(rest[0])) == 'c'
                       && std::tolower(static_cast<unsigned char>(rest[1])) == 'u'
                       && std::tolower(static_cast<unsigned char>(rest[2])) == 'm') {
                point.kind = CtxPointKind::Cumulative;
                rest       = rest.substr(3);
            } else {
                // 没写前缀的项跳过
                if (comma == text.size()) {
                    break;
                }
                start = comma + 1;
                continue;
            }
            if (parseSizeText(rest, point.value) && point.value > 0) {
                point.name = pointName(point.kind, point.value);
                out.push_back(std::move(point));
            }
        }
        if (comma == text.size()) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// 选项解析
// ---------------------------------------------------------------------------

CtxOptions parseCtxOptions(std::string_view sceneName) {
    CtxOptions opts;
    opts.mode = std::string{sceneName};
    opts.tag  = "[" + opts.mode + "]";

    const auto envGet = [](std::string_view name) -> std::optional<std::string> {
        return utilxx_base::ApplicationEnv::instance().get(
            std::string{"AGENTXX_CTX_"} + std::string{name}
        );
    };
    const auto envText = [&](std::string_view name, std::string_view def) -> std::string {
        if (auto v = envGet(name)) {
            return *v;
        }
        return std::string{def};
    };
    const auto envSize = [&](std::string_view name, size_t def) -> size_t {
        size_t parsed = 0;
        if (parseSizeText(envText(name, ""), parsed)) {
            return parsed;
        }
        return def;
    };

    // 档位: 默认 3 档活上下文 + 5 档累计消耗
    auto points = parseCtxPoints(envText(
        "POINTS",
        "ctx100K,ctx200K,ctx400K,cum20M,cum100M,cum200M,cum1G,cum2G"
    ));
    for (auto& point : points) {
        if (point.kind == CtxPointKind::Context) {
            opts.contextPoints.push_back(point);
        } else {
            opts.cumulativePoints.push_back(point);
        }
    }
    const auto byValue = [](const CtxPoint& a, const CtxPoint& b) {
        return a.value < b.value;
    };
    std::sort(opts.contextPoints.begin(), opts.contextPoints.end(), byValue);
    std::sort(opts.cumulativePoints.begin(), opts.cumulativePoints.end(), byValue);

    opts.msgBytes       = envSize("MSG_BYTES", opts.msgBytes);
    opts.compactAt      = envSize("COMPACT_AT", opts.compactAt);
    opts.modelMax       = envSize("MODEL_MAX", 0);
    opts.chunks         = std::max<size_t>(1, envSize("STREAM_CHUNKS", opts.chunks));
    opts.chunkDelayMs   = static_cast<int>(envSize("CHUNK_DELAY_MS", static_cast<size_t>(opts.chunkDelayMs)));
    opts.replyBytes     = envSize("REPLY_BYTES", opts.replyBytes);
    opts.loopSteps      = envSize("LOOP_STEPS", opts.loopSteps);
    opts.usePlugins     = envSize("PLUGINS", 1) != 0;
    opts.useStore       = envSize("SESSION_STORE", 1) != 0;
    opts.dumpHeapBlocks = envSize("HEAP_BLOCKS", 0) != 0;
    opts.compactAtEnd   = envSize("HEAP_COMPACT", 0) != 0;
    opts.maxSteps       = std::max<size_t>(1, envSize("MAX_STEPS", opts.maxSteps));
    opts.stepTimeoutMs
        = static_cast<int>(std::max<size_t>(1, envSize("STEP_TIMEOUT_MS", static_cast<size_t>(opts.stepTimeoutMs))));
    // 模型上限 = 压缩触发点 × 4/3 (中间件在模型上限 75% 时压缩); MODEL_MAX 优先
    if (opts.modelMax == 0) {
        opts.modelMax = opts.compactAt * 4 / 3;
    }
    if (opts.chunks == 0) {
        opts.chunks = 1;
    }
    return opts;
}

std::string ctxPointTargetText(const CtxPoint& point) {
    return fmt::format(
        "{} = {} token ({})",
        point.name,
        point.value,
        point.kind == CtxPointKind::Context ? "活上下文" : "累计消耗"
    );
}

std::string makeCtxProbeText(size_t index, size_t msgBytes) {
    std::string text = fmt::format("CTX-PROBE-{:08d}: ", index + 1);
    if (text.size() < msgBytes) {
        text.append(msgBytes - text.size(), 'x');
    } else if (text.size() > msgBytes && msgBytes > 0) {
        text.resize(msgBytes);
    }
    return text;
}

// ---------------------------------------------------------------------------
// 客户端侧观测
// ---------------------------------------------------------------------------

void CtxObservation::noteSend() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++snap_.sends;
}

void CtxObservation::noteWireMessage(const agent::WireMessage& msg) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++snap_.recvs;
    if (const auto* stats = std::get_if<agent::WireContextStats>(&msg)) {
        ++snap_.contextStatsSeq;
        snap_.contextTokens    = stats->contextTokens;
        snap_.maxContextTokens = stats->maxContextTokens;
        snap_.totalTokens      = stats->totalTokens;
        // 累计用量变化 = 又完成了一步 assistant 响应 (流中的 tps 推送不变)
        if (stats->totalTokens != lastTotalTokens_) {
            lastTotalTokens_ = stats->totalTokens;
            ++snap_.usageSteps;
        }
    } else if (std::holds_alternative<agent::WireTurnResult>(msg)) {
        ++snap_.turnResults;
    } else if (const auto* delta = std::get_if<agent::WireDelta>(&msg)) {
        ++snap_.deltaEvents;
        snap_.deltaBytes += delta->text.size();
    }
}

CtxObservationSnapshot CtxObservation::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snap_;
}

CtxObservingTransport::CtxObservingTransport(
    std::shared_ptr<agent::AgentIOTransportBase> inner,
    std::shared_ptr<CtxObservation>               observation
) :
    inner_(std::move(inner)),
    observation_(std::move(observation)) {}

agent::TransportSendStatus CtxObservingTransport::send(agent::WireMessage msg) {
    if (observation_) {
        observation_->noteSend();
    }
    return inner_->send(std::move(msg));
}

asio::awaitable<std::optional<agent::WireMessage>> CtxObservingTransport::recv() {
    auto m = co_await inner_->recv();
    if (m && observation_) {
        observation_->noteWireMessage(*m);
    }
    co_return m;
}

void CtxObservingTransport::close() {
    inner_->close();
}

bool CtxObservingTransport::alive() const noexcept {
    return inner_->alive();
}

// ---------------------------------------------------------------------------
// 驱动
// ---------------------------------------------------------------------------

CtxDriver::CtxDriver(const CtxOptions& opts, CtxShape& shape, BenchReporter& reporter) :
    opts_(opts),
    shape_(shape),
    reporter_(reporter) {
    for (const auto& side : shape_.sides()) {
        SideState st;
        st.side   = side;
        st.cpuWin = cpuBeginDetail(side.pid);
        sides_.push_back(std::move(st));
    }
}

CtxDriver::~CtxDriver() = default;

bool CtxDriver::prepare() {
    // ---- 预热轮 (真实走流式) ----
    shape_.warmup(opts_);

    // ---- 每步 token 估算 (用户消息 + 每步输出, 与主程序同一份估算器) ----
    {
        neograph::ChatMessage um;
        um.role    = "user";
        um.content = makeCtxProbeText(0, opts_.msgBytes);
        userTokensPerMessage_ = countLlmTokens({um});

        neograph::ChatMessage am;
        am.role    = "assistant";
        am.content = std::string(opts_.replyBytes, 'y');
        replyTokensPerStep_ = countLlmTokens({am});
    }

    std::string pointList;
    for (const auto& p : opts_.contextPoints) {
        if (!pointList.empty()) {
            pointList += ", ";
        }
        pointList += p.name;
    }
    for (const auto& p : opts_.cumulativePoints) {
        if (!pointList.empty()) {
            pointList += ", ";
        }
        pointList += p.name;
    }

    console_ << fmt::format(
        "  {} 档位 ({}): 单条 user {} 字节 ({} token); 每步输出 {} 字节 (~{} token: 工具调用 + "
        "思考 90% + 正文 10%), 一条 user 消息最多 {} 次工具调用循环; 模型上限 {} token ({} token "
        "压缩); SSE {} 帧/步, 帧间隔 {} ms; 会话库 {}; 插件 {}; 步数上限 {}, 单步超时 {} ms\n",
        opts_.tag,
        pointList,
        opts_.msgBytes,
        userTokensPerMessage_,
        opts_.replyBytes,
        replyTokensPerStep_,
        opts_.loopSteps,
        opts_.modelMax,
        opts_.compactAt,
        opts_.chunks,
        opts_.chunkDelayMs,
        opts_.useStore ? "开" : "关",
        opts_.usePlugins ? "开" : "关",
        opts_.maxSteps,
        opts_.stepTimeoutMs
    );

    if (userTokensPerMessage_ == 0) {
        console_ << fmt::format("  {} token 估算异常 (0), 结束\n", opts_.tag);
        return false;
    }
    return true;
}

void CtxDriver::drive() {
    driveStart_    = std::chrono::steady_clock::now();
    intervalStart_ = driveStart_;
    intervalSteps_ = 0;

    const auto targetsDone = [this]() {
        return nextCtx_ >= opts_.contextPoints.size()
               && nextCum_ >= opts_.cumulativePoints.size();
    };

    // 一条 user 消息启动一段工具循环; 循环里每一步 (一次 assistant 响应) 都检查档位
    bool needUser = true;
    while (!targetsDone() && step_ < opts_.maxSteps) {
        if (needUser) {
            if (!shape_.sendTurn(opts_, userTurns_)) {
                console_ << fmt::format(
                    "  {} 第 {} 条 user 消息发送失败, 停止驱动\n",
                    opts_.tag,
                    userTurns_ + 1
                );
                break;
            }
            ++userTurns_;
            needUser = false;
        }
        const CtxStepWait wait = shape_.waitStep(opts_);
        if (!wait.ok) {
            console_ << fmt::format(
                "  {} 第 {} 步 {} ms 内未等到下一步 (或轮次结束), 停止驱动\n",
                opts_.tag,
                step_ + 1,
                opts_.stepTimeoutMs
            );
            break;
        }
        if (wait.turnEnded) {
            needUser = true;
        }
        if (!wait.stepDone) {
            // 只收到轮次结束 (这一步的用量已在最后一步里计过): 下一条 user 消息继续
            continue;
        }
        ++step_;
        ++intervalSteps_;

        CtxStats stats = shape_.readStats();
        if (!stats.valid) {
            console_ << fmt::format("  {} 第 {} 步后读不到上下文统计\n", opts_.tag, step_);
            break;
        }

        // 两类档位各自按目标值升序; 同一步可以采多个 (档位离得近时)
        while (nextCtx_ < opts_.contextPoints.size()
               && stats.contextTokens >= opts_.contextPoints[nextCtx_].value) {
            takeSample(opts_.contextPoints[nextCtx_], stats);
            ++nextCtx_;
        }
        while (nextCum_ < opts_.cumulativePoints.size()
               && stats.cumulativeTokens >= opts_.cumulativePoints[nextCum_].value) {
            takeSample(opts_.cumulativePoints[nextCum_], stats);
            ++nextCum_;
        }

        if (step_ <= 3 || step_ % 25 == 0) {
            std::cerr << fmt::format(
                "  {} 第 {} 步完成 (user 消息 {} 条); 累计消耗 {} token, 活上下文 {} token\n",
                opts_.tag,
                step_,
                userTurns_,
                stats.cumulativeTokens,
                stats.contextTokens
            ) << std::endl;
        }
    }

    for (size_t i = nextCtx_; i < opts_.contextPoints.size(); ++i) {
        console_ << fmt::format(
            "  {} 采样点 {} 未达到: 活上下文停在 {} token (目标 {}), 已跑 {} 步\n",
            opts_.tag,
            opts_.contextPoints[i].name,
            shape_.readStats().contextTokens,
            opts_.contextPoints[i].value,
            step_
        );
    }
    for (size_t i = nextCum_; i < opts_.cumulativePoints.size(); ++i) {
        console_ << fmt::format(
            "  {} 采样点 {} 未达到: 累计消耗停在 {} token (目标 {}), 已跑 {} 步\n",
            opts_.tag,
            opts_.cumulativePoints[i].name,
            shape_.readStats().cumulativeTokens,
            opts_.cumulativePoints[i].value,
            step_
        );
    }

    compactHeapAtEnd();
}

void CtxDriver::takeSample(const CtxPoint& point, CtxStats& stats) {
    shape_.fillDetail(stats);

    const auto   now        = std::chrono::steady_clock::now();
    const double intervalMs
        = std::chrono::duration<double, std::milli>(now - intervalStart_).count();
    const double avgStepMs
        = intervalSteps_ > 0 ? intervalMs / static_cast<double>(intervalSteps_) : -1.0;

    for (auto& st : sides_) {
        ResourceResult res;
        res.mode          = opts_.mode;
        res.side          = st.side.side;
        res.point         = point.name;
        res.tokens        = stats.cumulativeTokens;
        res.contextTokens = stats.contextTokens;
        res.viewCount     = stats.viewCount;
        res.viewBytes     = stats.viewBytes;
        res.llmCount      = stats.llmCount;
        res.llmBytes      = stats.llmBytes;
        res.pluginsAgent  = shape_.agentPluginCount();
        res.pluginsClient = shape_.clientPluginCount();
        res.cpuIdlePct    = -1.0;

        // TUI 帧统计属于客户端一侧
        const bool tuiSide
            = shape_.hasTui() && (st.side.side == "self" || st.side.side == "client");
        if (tuiSide) {
            const uint64_t dFrames
                = stats.frames >= st.lastFrames ? stats.frames - st.lastFrames : 0;
            const double dRender = stats.frameRenderMs - st.lastFrameRenderMs;
            res.frames           = dFrames;
            res.frameAvgMs       = dFrames > 0 ? dRender / static_cast<double>(dFrames) : -1.0;
            st.lastFrames        = stats.frames;
            st.lastFrameRenderMs = stats.frameRenderMs;
        }

        // CPU: 取本次采样区间里的平均利用率与用户/内核时间
        {
            const CpuDelta d = cpuEndDetailByWindow(st.cpuWin);
            res.cpu          = d;
            res.cpuBusyPct   = d.busyPct;
            st.cpuWin        = cpuBeginDetail(st.side.pid);
        }

        fillResourceMemDetail(res, st.side.pid, true, false);
        res.logical = shape_.logicalRows(st.side);

        size_t storeBytes      = 0;
        size_t memContentBytes = 0;
        for (const auto& row : res.logical) {
            if (row.name == "__store.session_db" || row.name == "__store.sessions") {
                storeBytes = row.bytes;
            } else if (
                row.name == "agent.session.view_messages"
                || row.name == "agent.session.llm_messages"
            ) {
                memContentBytes += row.bytes;
            }
        }

        const std::string targetNote
            = point.kind == CtxPointKind::Context
                  ? fmt::format("采样点 活上下文 {} token; ", point.value)
                  : fmt::format("采样点 累计消耗 {} token; ", point.value);
        std::string note = fmt::format(
            "{}第 {} 步 (user 消息 {} 条); 累计消耗 {} token; 活上下文 {} / 上限 {}; 展示窗口 {} 条/{}; "
            "LLM 上下文 {} 条/{}; 压缩 {} 次; 流式增量 {} 条/{}; 会话库磁盘 {}; 区间 {} 步 每步均 "
            "{:.0f} ms",
            targetNote,
            step_,
            userTurns_,
            stats.cumulativeTokens,
            stats.contextTokens,
            stats.maxContextTokens,
            stats.viewCount,
            fmtSize(stats.viewBytes),
            stats.llmCount,
            fmtSize(stats.llmBytes),
            stats.compactions,
            stats.deltaEvents,
            fmtSize(stats.deltaBytes),
            fmtSize(storeBytes),
            intervalSteps_,
            avgStepMs
        );
        const std::string extra = shape_.sideNote(st.side, stats);
        if (!extra.empty()) {
            note += "; ";
            note += extra;
        }
        res.note = std::move(note);

        reporter_.addResource(res);
        printResourceResult(res, console_);

        // 常驻内存归属 (不过滤系统库): 说明 RSS 里除会话数据以外的部分是什么
        {
            ModuleMemBreakdown full;
            full.rows       = res.modules;
            full.valid      = !res.modules.empty();
            full.totalRssMB = res.rssMB;
            full.totalPssMB = res.mem.pssMB;
            full.heap       = res.heapStat;
            printKindSummary(
                full,
                fmt::format("{} {} {} 常驻分解", opts_.mode, res.side, res.point),
                console_
            );
            printModuleBreakdown(
                full,
                fmt::format("{} {} {} 模块", opts_.mode, res.side, res.point),
                14,
                console_
            );
        }
        if (opts_.dumpHeapBlocks && st.side.pid == 0) {
            printHeapBlocks(
                sampleHeapBlocks(),
                fmt::format("{} {} 堆块", opts_.mode, res.point),
                console_
            );
        }

        rows_.push_back(SampleRow{
            point.name,
            st.side.side,
            stats.cumulativeTokens,
            stats.contextTokens,
            storeBytes,
            memContentBytes,
            avgStepMs,
        });
        samples_.push_back(std::move(res));
    }

    for (auto& st : sides_) {
        if (auto* tracker = shape_.phaseTracker(st.side.side)) {
            tracker->mark(
                point.name,
                fmt::format(
                    "累计消耗 {} token, 活上下文 {} token, 压缩 {} 次",
                    stats.cumulativeTokens,
                    stats.contextTokens,
                    stats.compactions
                )
            );
        }
    }

    intervalSteps_ = 0;
    intervalStart_ = now;
}

void CtxDriver::compactHeapAtEnd() {
    if (!opts_.compactAtEnd) {
        return;
    }
    const double before  = sampleProcMemDetailMedian(0, 3, 10).rssMB;
    const double reclaim = trimReclaimableMB();
    const auto   after   = sampleModuleBreakdown(0, 0);
    console_ << fmt::format(
        "  {} 收尾堆收缩 (本进程): 归还 {:.2f} MB (RSS {:.2f} → {:.2f}); 堆活对象 {:.2f} / 已提交 "
        "{:.2f} / 预留 {:.2f}\n",
        opts_.tag,
        reclaim,
        before,
        after.totalRssMB,
        after.heap.allocatedMB,
        after.heap.committedMB,
        after.heap.reservedMB
    );
}

void CtxDriver::printSummary(std::ostream& os) {
    for (auto& st : sides_) {
        if (auto* tracker = shape_.phaseTracker(st.side.side)) {
            tracker->printTable(opts_.mode + " " + st.side.side + " 分阶段内存", os);
            reporter_.attachPhases(opts_.mode, st.side.side, tracker->samples());
        }
    }

    os << fmt::format(
        "\n  {} 采样汇总 (共 {} 步 / {} 条 user 消息, 驱动总耗时 {:.1f} s, mock 普通响应 {} / 工具调用 {} "
        "/ 压缩请求 {} 次)\n",
        opts_.tag,
        step_,
        userTurns_,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - driveStart_).count(),
        shape_.mockTurnCount(),
        shape_.mockToolCount(),
        shape_.mockCompactCount()
    );
    if (rows_.empty()) {
        os << "    (没有采样点)\n";
        return;
    }
    os << fmt::format(
        "    {:<9} {:<6} {:>11} {:>11} {:>10} {:>10} {:>8} {:>8} {:>8} {:>6} {:>8}\n",
        "point",
        "side",
        "累计消耗",
        "活上下文",
        "会话库",
        "内存内容",
        "RSS",
        "私有",
        "峰值RSS",
        "线程",
        "区间ms"
    );
    for (size_t i = 0; i < rows_.size() && i < samples_.size(); ++i) {
        const auto& row = rows_[i];
        const auto& r   = samples_[i];
        // TUI 侧看帧耗时, 其它侧看区间每步均耗时
        const double      pace = r.frameAvgMs >= 0.0 ? r.frameAvgMs : row.avgStepMs;
        const std::string paceText
            = pace >= 0.0 ? fmt::format("{:.2f}", pace) : std::string{"-"};
        os << fmt::format(
            "    {:<9} {:<6} {:>11} {:>11} {:>10} {:>10} {:>8.2f} {:>8.2f} {:>8.2f} {:>6} "
            "{:>8}\n",
            row.point,
            row.side,
            fmtTokens(row.cumulativeTokens),
            fmtTokens(row.contextTokens),
            fmtSize(row.storeBytes),
            fmtSize(row.memContentBytes),
            r.rssMB,
            r.privateMB,
            r.mem.peakRssMB,
            r.mem.threads,
            paceText
        );
    }
}

void runCtxScene(
    std::string_view          sceneName,
    BenchReporter&           reporter,
    std::unique_ptr<CtxShape> shape
) {
    const CtxOptions opts = parseCtxOptions(sceneName);
    if (opts.contextPoints.empty() && opts.cumulativePoints.empty()) {
        std::cout << fmt::format("  [resource]{} 采样点为空, 跳过\n", sceneName) << std::endl;
        return;
    }
    if (opts.msgBytes == 0) {
        std::cout << fmt::format("  [resource]{} 单条消息字节数为 0, 跳过\n", sceneName)
                  << std::endl;
        return;
    }
    std::cout << fmt::format(
        "\n=== Resource Benchmark: {} (真实轮次长上下文) ===\n",
        sceneName
    );
    if (!shape) {
        return;
    }
    try {
        shape->open(opts);
    } catch (...) {
        shape->close();
        throw;
    }
    CtxDriver driver(opts, *shape, reporter);
    try {
        if (driver.prepare()) {
            driver.drive();
        }
    } catch (...) {
        shape->close();
        throw;
    }
    shape->close();
    std::cout << driver.console().str();
    driver.printSummary(std::cout);
}

// ---------------------------------------------------------------------------
// 公共辅助
// ---------------------------------------------------------------------------

std::string fmtSize(size_t bytes) {
    constexpr double kKiB = 1024.0;
    const double     v    = static_cast<double>(bytes);
    if (v >= kKiB * kKiB * kKiB) {
        return fmt::format("{:.2f}GB", v / (kKiB * kKiB * kKiB));
    }
    if (v >= kKiB * kKiB) {
        return fmt::format("{:.1f}MB", v / (kKiB * kKiB));
    }
    if (v >= kKiB) {
        return fmt::format("{:.1f}KB", v / kKiB);
    }
    return fmt::format("{}B", bytes);
}

std::string fmtTokens(size_t tokens) {
    if (tokens >= 1024ull * 1024ull * 1024ull) {
        return fmt::format("{:.2f}G", static_cast<double>(tokens) / (1024.0 * 1024.0 * 1024.0));
    }
    if (tokens >= 1024ull * 1024ull) {
        return fmt::format("{:.1f}M", static_cast<double>(tokens) / (1024.0 * 1024.0));
    }
    if (tokens >= 1024ull) {
        return fmt::format("{:.1f}K", static_cast<double>(tokens) / 1024.0);
    }
    return fmt::format("{}", tokens);
}

ThreadExitGuard::~ThreadExitGuard() {
    if (thread != nullptr && thread->joinable()) {
        if (beforeJoin) {
            beforeJoin();
        }
        thread->join();
    }
}

// ---------------------------------------------------------------------------
// 标准输出捕获
// ---------------------------------------------------------------------------

StdoutCapture::StdoutCapture(bool captureToFile, std::string path) :
    path_(std::move(path)) {
    std::fflush(stdout);
    std::fflush(stderr);
#if XX_IS_WIN_D
    savedFd_ = ::_dup(1);
    if (savedFd_ < 0) {
        throw std::runtime_error("StdoutCapture: _dup(1) failed");
    }
    if (captureToFile) {
        int fd = -1;
        if (::_sopen_s(
                &fd,
                path_.c_str(),
                _O_CREAT | _O_TRUNC | _O_WRONLY,
                _SH_DENYNO,
                _S_IREAD | _S_IWRITE
            )
                != 0
            || fd < 0) {
            closeHandles();
            throw std::runtime_error(
                fmt::format("StdoutCapture: open capture file failed: {}", path_)
            );
        }
        fileFd_ = fd;
    } else {
        int nullFd = -1;
        if (::_sopen_s(&nullFd, "NUL", _O_WRONLY, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0
            || nullFd < 0) {
            closeHandles();
            throw std::runtime_error("StdoutCapture: open NUL failed");
        }
        fileFd_ = nullFd;
        path_.clear();
    }
    if (::_dup2(fileFd_, 1) < 0) {
        closeHandles();
        throw std::runtime_error("StdoutCapture: _dup2(fd 1) failed");
    }
#else
    savedFd_ = ::dup(STDOUT_FILENO);
    if (savedFd_ < 0) {
        throw std::runtime_error("StdoutCapture: dup(STDOUT_FILENO) failed");
    }
    if (captureToFile) {
        fileFd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fileFd_ < 0) {
            closeHandles();
            throw std::runtime_error(
                fmt::format("StdoutCapture: open capture file failed: {}", path_)
            );
        }
    } else {
        fileFd_ = ::open("/dev/null", O_WRONLY);
        if (fileFd_ < 0) {
            closeHandles();
            throw std::runtime_error("StdoutCapture: open /dev/null failed");
        }
        path_.clear();
    }
    if (::dup2(fileFd_, STDOUT_FILENO) < 0) {
        closeHandles();
        throw std::runtime_error("StdoutCapture: dup2(STDOUT_FILENO) failed");
    }
#endif
}

StdoutCapture::~StdoutCapture() {
    restore();
}

void StdoutCapture::restore() {
    if (restored_) {
        return;
    }
    restored_ = true;
    std::fflush(stdout);
#if XX_IS_WIN_D
    if (savedFd_ >= 0) {
        ::_dup2(savedFd_, 1);
        ::_close(savedFd_);
        savedFd_ = -1;
    }
    if (fileFd_ >= 0) {
        ::_close(fileFd_);
        fileFd_ = -1;
    }
#else
    if (savedFd_ >= 0) {
        ::dup2(savedFd_, STDOUT_FILENO);
        ::close(savedFd_);
        savedFd_ = -1;
    }
    if (fileFd_ >= 0) {
        ::close(fileFd_);
        fileFd_ = -1;
    }
#endif
}

size_t StdoutCapture::capturedBytes() const {
    if (path_.empty()) {
        return 0;
    }
    std::error_code ec;
    auto            size = std::filesystem::file_size(path_, ec);
    return ec ? 0 : static_cast<size_t>(size);
}

void StdoutCapture::closeHandles() {
#if XX_IS_WIN_D
    if (fileFd_ >= 0) {
        ::_close(fileFd_);
        fileFd_ = -1;
    }
    if (savedFd_ >= 0) {
        ::_close(savedFd_);
        savedFd_ = -1;
    }
#else
    if (fileFd_ >= 0) {
        ::close(fileFd_);
        fileFd_ = -1;
    }
    if (savedFd_ >= 0) {
        ::close(savedFd_);
        savedFd_ = -1;
    }
#endif
}

} // namespace bench
} // namespace agentxx
