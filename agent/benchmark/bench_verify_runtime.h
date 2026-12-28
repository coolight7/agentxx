#pragma once

#include "agentxx/verify/policy_module.h"
#include "agentxx/verify/runtime.h"
#include "agentxx/verify/session_module.h"
#include "agentxx/verify/tool_module.h"
#include "bench_report.h"
#include "bench_util.h"
#include <cstdint>
#include <iostream>
#include <optional>

namespace agentxx {
namespace bench {

/// 受检模块运行时检查的开销基准
/// - 调用点的固定开销: 判定码是 Ok 的快速返回、被等级过滤掉的高等级检查
/// - 模型转移的开销: 会话流式输出一轮、收件箱一轮、一次工具调用的完整生命周期、
///   一次权限判定 (这些是检查真正干活的部分)
/// - 检查全部走 Ok 或被过滤的路径: 基准期间不产生日志, 只测正常路径的代价
/// - 一次迭代里连续做 64 次再取时间, 以免 Windows 约 100 ns 的时钟粒度盖住单次开销
inline void benchVerifyRuntime(BenchReporter& reporter) {
    using namespace agentxx::verify;

    std::cout << "\n=== verify runtime check Benchmarks ===" << std::endl;
    std::cout << "  runtime checks compiled: " << (kRuntimeChecks ? "on" : "off") << std::endl;

    constexpr size_t kBatch     = 64;
    constexpr size_t kIteration = 5000;

    const auto saved = runtimeOptions();
    setRuntimeOptions(RuntimeOptions{CheckLevel::Medium, CheckAction::Warn});
    resetRuntimeStats();

    // 打印一次迭代内平均每次操作的开销
    auto printPerOp = [](const BenchResult& r, const char* unit) {
        std::cout << "    per " << unit << " : " << fmtNs(r.mean_ns / static_cast<double>(kBatch))
                  << std::endl;
    };

    // 调用点: 判定码是 Ok (绝大多数调用点的情况)
    {
        const auto r = runBench(
            reporter,
            fmt::format("verify::check [Ok fast path, x{} per iter]", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    check(CheckLevel::Medium, "session model stream_chunk", "session", Code::Ok);
                }
            }
        );
        printResult(r);
        printPerOp(r, "check");
    }

    // 调用点: 高等级检查在中等级选项下被过滤
    {
        const auto r = runBench(
            reporter,
            fmt::format("verify::check [High filtered by Medium, x{} per iter]", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    check(CheckLevel::High, "session model record", "session", Code::WrongPhase);
                }
            }
        );
        printResult(r);
        printPerOp(r, "check");
    }

    // 会话模型: 一次流式输出周期 (开始 → 分块 → 定稿 → 提交)
    {
        SessionModule mod;
        uint64_t      sink  = 0;
        const auto    r     = runBench(
            reporter,
            fmt::format("SessionModule stream cycle [begin+chunk+finalize+commit, x{} per iter]", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    const auto a = mod.stream_begin();
                    const auto b = mod.stream_chunk();
                    const auto c = mod.stream_finalize();
                    const auto d = mod.commit(1);
                    sink += static_cast<uint64_t>(a) + static_cast<uint64_t>(b)
                            + static_cast<uint64_t>(c) + static_cast<uint64_t>(d);
                }
            }
        );
        printResult(r);
        printPerOp(r, "cycle");
        // 周期里每个转移都应返回 Ok (0); 有别的判定码时在这里暴露出来
        if (sink != 0) {
            std::cout << "  [Warn] SessionModule stream cycle returned non-Ok code(s), sum=" << sink
                      << std::endl;
        }
    }

    // 会话模型: 一次收件箱认领周期 (入队 → 认领 → 提交)
    {
        SessionModule mod;
        uint64_t      sink = 0;
        const auto    r    = runBench(
            reporter,
            fmt::format("SessionModule inbox cycle [enqueue+claim+commit, x{} per iter]", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    const auto a = mod.enqueue_input(1);
                    const auto b = mod.claim_input();
                    const auto c = mod.commit_claim();
                    sink += static_cast<uint64_t>(a) + static_cast<uint64_t>(b)
                            + static_cast<uint64_t>(c);
                }
            }
        );
        printResult(r);
        printPerOp(r, "cycle");
        if (sink != 0) {
            std::cout << "  [Warn] SessionModule inbox cycle returned non-Ok code(s), sum=" << sink
                      << std::endl;
        }
    }

    // 工具模型: 一次工具调用的完整生命周期 (声明 → 判定允许 → 签发 → 派发 → 结算 → 发布 → 步骤结束)
    {
        ToolModule mod(4);
        uint32_t   tag        = 0;
        uint64_t   sink       = 0;
        CallPhase  lastPhase  = CallPhase::Free;
        uint32_t   missingCnt = 0;
        const auto r          = runBench(
            reporter,
            fmt::format("ToolModule call cycle [declare..publish+step_end, x{} per iter]", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    std::optional<CallToken>     call;
                    std::optional<ToolGrant>     grant;
                    std::optional<DispatchToken> dispatched;
                    std::optional<SettleToken>   settled;
                    sink += static_cast<uint64_t>(mod.declare(1, tag++, &call));
                    if (call.has_value()) {
                        sink += static_cast<uint64_t>(mod.decide(*call, ToolDecision::Allow, 1));
                        sink += static_cast<uint64_t>(mod.grant(*call, &grant));
                    }
                    if (grant.has_value()) {
                        sink += static_cast<uint64_t>(mod.dispatch(*grant, &dispatched));
                    }
                    if (dispatched.has_value()) {
                        sink += static_cast<uint64_t>(mod.settle(*dispatched, &settled));
                    }
                    if (settled.has_value()) {
                        sink += static_cast<uint64_t>(mod.publish(*settled));
                    }
                    MissingCall missing{};
                    sink += static_cast<uint64_t>(mod.step_end(1, &missing, 1, &missingCnt));
                }
                lastPhase = mod.phase_of(0);
            }
        );
        printResult(r);
        printPerOp(r, "cycle");
        // 位置 0 在周期结束时应回到空闲, 所有转移都应是 Ok (0)
        if (lastPhase != CallPhase::Free || sink != 0) {
            std::cout << "  [Warn] ToolModule call cycle did not return the slot to Free"
                      << std::endl;
        }
    }

    // 权限模型: 一次目标判定与判定代次校验
    {
        PolicyModule mod(4);
        (void)mod.register_mode(1, ModeSource::Plugin, true);
        (void)mod.set_mode(1);
        uint64_t   sink = 0;
        const auto r    = runBench(
            reporter,
            fmt::format("PolicyModule decide+check_decision, x{} per iter", kBatch),
            kIteration,
            [&]() {
                for (size_t i = 0; i < kBatch; ++i) {
                    const auto decision = mod.decide(PolicyVerdict::Allow);
                    const auto stale    = mod.check_decision(mod.decision_generation());
                    sink += static_cast<uint64_t>(decision.code) + static_cast<uint64_t>(stale);
                }
            }
        );
        printResult(r);
        printPerOp(r, "pair");
        if (sink != 0) {
            std::cout << "  [Warn] PolicyModule decide cycle returned non-Ok code(s), sum=" << sink
                      << std::endl;
        }
    }

    // 收尾: 恢复选项与计数 (基准不能改变后续模块看到的运行时状态)
    setRuntimeOptions(saved);
    resetRuntimeStats();
}

} // namespace bench
} // namespace agentxx
