#include "agentxx/agent/agent_runner.h"

#include "agentxx/agent/io/session_io.h"
#include "agentxx/agent/session_store_hooks.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/middlewares/permission_group.h"
#include "agentxx/tools/subagent.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/verify/runtime.h"
#include "utilxx_base/log.h"
#include <optional>

namespace agentxx {
namespace agent {

namespace {

/// 非协程转发包装 (noinline): 把"内层重型协程"的调用挡在调用者的协程帧之外。
/// 背景: MSVC + 全程序 LTO 会把被内联进来的内层协程状态算进外层协程帧
/// (实测外层帧里出现 `mov ecx, <内层帧大小>; call 帧分配器` 后把内层帧指针
/// 写在外层帧的 1.6 MB 偏移处), 于是每层 `co_await` 都在外层帧里再放一份内层
/// 状态, MB 级帧会沿调用链翻倍。这里用**非协程**函数转发: 包装自身没有帧,
/// 内层协程的帧在包装内单独分配, 只有一个小小的 awaitable 句柄进入调用者。
/// 详见 docs/zh-cn/design/benchmark.md 第 11 节 (定位) 与第 13 节 (处置)。
AGENTXX_NOINLINE asio::awaitable<neograph::graph::RunResult> engineRunStreamAsync(
    neograph::graph::GraphEngine*        engine,
    neograph::graph::RunConfig           cfg,
    neograph::graph::GraphStreamCallback callback
) {
    return engine->run_stream_async(std::move(cfg), callback);
}

AGENTXX_NOINLINE asio::awaitable<neograph::graph::RunResult> engineResumeAsync(
    neograph::graph::GraphEngine*        engine,
    neograph::graph::RunConfig           cfg,
    neograph::json                       input,
    neograph::graph::GraphStreamCallback callback
) {
    return engine->resume_async(std::move(cfg), std::move(input), callback);
}

} // namespace

namespace {

/// 受检会话模块与轮次/步骤核对，中等等级
/// - 开轮之后轮次在进行；开步之后步骤开着；收步之后步骤关了、轮次还在；收轮之后轮次结束
/// - 写入代次也要与作用域记住的代次一致
void verifySessionTurn(
    const verify::SessionModule& mod,
    uint64_t                     epoch,
    bool                         turnActive,
    bool                         stepOpen,
    std::string_view             when,
    std::string_view             sessionId
) {
    if constexpr (verify::kRuntimeChecks) {
        const auto& rec = mod.record();
        if (rec.turnActive == turnActive && rec.stepOpen == stepOpen
            && rec.writerEpoch == epoch) {
            return;
        }
        verify::reportMismatch(
            verify::CheckLevel::Medium,
            "session model record",
            fmt::format("session=`{}` at {}", sessionId, when),
            fmt::format(
                "turnActive model={} product={} stepOpen model={} product={} writerEpoch model={} product={}",
                rec.turnActive,
                turnActive,
                rec.stepOpen,
                stepOpen,
                rec.writerEpoch,
                epoch
            )
        );
    }
}

} // namespace

SessionTurnScope::SessionTurnScope(
    Session&                      session,
    std::string_view              sessionId,
    std::shared_ptr<SessionStore> store
) :
    model_(session.sessionModule()),
    session_(&session),
    sessionId_(sessionId),
    store_(std::move(store)) {
    // 受检会话模块 verify::SessionModule，对应 Lean 模型 M1Session：
    // 一轮 = 一个轮次；同一轮里的工具调用都算在一步里，步骤在轮末结束，
    // 要求声明过的调用都已有终态结果
    // - 编译开关关闭时这一步不参与: open_ 保持 false, 析构与 finish 都不收尾
    if constexpr (verify::kRuntimeChecks) {
        epoch_ = model_.record().writerEpoch;
        open_  = true;
        verify::checkf(
            verify::CheckLevel::Low,
            "session model begin_turn",
            model_.begin_turn(epoch_),
            "session=`{}`",
            sessionId
        );
        verify::checkf(
            verify::CheckLevel::Low,
            "session model start_step",
            model_.start_step(epoch_),
            "session=`{}`",
            sessionId
        );
        verifySessionTurn(model_, epoch_, true, true, "begin", sessionId);
    }
}

SessionTurnScope::~SessionTurnScope() {
    if (open_) {
        // 异常退出，例如取消或协程被销毁：推进写入代次，结束进行中的轮次与步骤
        cancelAndSync();
    }
}

void SessionTurnScope::cancelAndSync() {
    if constexpr (verify::kRuntimeChecks) {
        model_.cancel();
        verifySessionTurn(
            model_,
            model_.record().writerEpoch,
            false,
            false,
            "cancel",
            sessionId_
        );
    }
    if (session_ != nullptr) {
        syncSessionWriterEpoch(store_, sessionId_, *session_);
    }
}

void SessionTurnScope::finish(std::string_view sessionId) {
    if (!open_) {
        return;
    }
    open_ = false;
    // 步骤结束被拒，例如配对不完整或中断恢复后重新执行了工具批，或者轮次结束被拒：
    // 记日志并用 cancel 收尾。编译开关关闭时不做这一步。
    if constexpr (verify::kRuntimeChecks) {
        if (const auto code = model_.end_step(epoch_); code != verify::Code::Ok) {
            verify::checkf(
                verify::CheckLevel::Low,
                "session model end_step",
                code,
                "session=`{}`",
                sessionId
            );
            cancelAndSync();
            return;
        }
        verifySessionTurn(model_, epoch_, true, false, "end_step", sessionId);
        if (const auto code = model_.end_turn(epoch_); code != verify::Code::Ok) {
            verify::checkf(
                verify::CheckLevel::Low,
                "session model end_turn",
                code,
                "session=`{}`",
                sessionId
            );
            cancelAndSync();
        } else {
            verifySessionTurn(model_, epoch_, false, false, "end_turn", sessionId);
        }
    }
}

asio::awaitable<AgentRunner::Outcome> AgentRunner::run(
    std::shared_ptr<AgentContext>                 ctx,
    neograph::graph::GraphEngine*                 engine,
    std::string_view                              sessionId,
    neograph::graph::RunConfig                    cfg,
    std::shared_ptr<neograph::graph::CancelToken> cancelToken,
    Hooks                                         hooks,
    std::optional<neograph::graph::RunResult>     initialResult
) {
    auto session = ctx->getSession(sessionId);

    // 受检会话模块：这一轮从开轮开始，到图执行结束时收尾，其中含中断处理与恢复；
    // 工具调用在 toolcall 节点里按当前代次声明与结算
    std::optional<SessionTurnScope> turnScope;
    if (session) {
        turnScope.emplace(
            *session,
            sessionId,
            (ctx && ctx->sessions) ? ctx->sessions->sessionStore : nullptr
        );
    }

    // 首跑 cfg 已被 move 进 engine, 提前保存 resume 需要沿用的运行参数
    // (resume 必须与首跑同 stream_mode/max_steps, 否则事件回调/步数预算变化)
    const auto resumeStreamMode = cfg.stream_mode;
    const auto resumeMaxSteps   = cfg.max_steps;

    auto fOnBeforeResume = [&]() -> asio::awaitable<void> {
        // 上下文以会话为唯一权威: resume 前无需把会话上下文重新塞回图状态
        // (图状态不再持有 messages 通道), 只需保证会话内容已按节流窗口写入磁盘
        session->persistThrottled("before-resume");
        if (hooks.onBeforeResume) {
            co_await hooks.onBeforeResume(sessionId);
        }
        co_return;
    };

    auto fOnRunResult = [&](neograph::graph::RunResult& result) {
        // 上下文由会话自身持有并随节点执行实时更新, 运行结果不再回写上下文
        // - 中断: 中断点之前已定稿的消息 (assistant / 已完成的 tool 结果) 保留在
        //   会话中; 未定稿的部分 (如中断的 toolcall 结果) 只在 graphData 缓存,
        //   resume 后重新执行该节点再定稿
        // - 正常结束: 会话即权威结果, 无需从 result.channel_raw("messages") 往返
        if (hooks.onRunResult) {
            hooks.onRunResult(result, sessionId);
        }
    };

    Outcome outcome;

    // HIL 请求超时: 调用方显式给定时用它 (子代理不共享父会话 IO, 由派生方
    // 传入父会话 IO 的超时值); 否则取会话 IO 端点配置
    // (SessionIO::interruptTimeout); 默认不限制 (<=0 表示不限制,
    // 避免 HIL 弹窗被总线默认 30s 超时提前截断)
    auto interruptTimeout = std::chrono::milliseconds{0};
    if (hooks.hilTimeout.has_value()) {
        interruptTimeout = *hooks.hilTimeout;
    } else if (session && session->io) {
        interruptTimeout = session->io->interruptTimeout();
    }

    std::optional<neograph::graph::RunResult> result;

    // 循环退出时中断仍未完成 (无处理者/未响应): 循环内 resumeValues 为空时置位
    bool unresolvedInterrupt = false;

    if (initialResult.has_value()) {
        // 程序重启恢复中断: 跳过首跑, 直接进入中断处理循环
        result = std::move(initialResult);
    } else {
        result = co_await engineRunStreamAsync(engine, std::move(cfg), hooks.eventCallback);
    }

    fOnRunResult(*result);

    while (result.has_value() && result->interrupted) {
        // 记录中断节点信息到 graphData, 供程序重启恢复中断时复用
        ctx->middlewareHandleContext->setGraphDataItemValue<std::string>(
            sessionId,
            agentxx::middleware::MiddlewareContext::graphDataKey_interruptNode,
            result->interrupt_node
        );
        ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
            sessionId,
            agentxx::middleware::MiddlewareContext::graphDataKey_interruptValue,
            agentxx::util::fromNeographJson(result->interrupt_value)
        );

        // 本轮 graph 还没有执行完成, 序列化 graphData 到 state checkpoint,
        // 以防中断处理期间程序终止导致 graphData 丢失
        engine->update_state(std::string{sessionId}, [&](neograph::graph::GraphState& state) {
            auto data = ctx->middlewareHandleContext->getGraphDataToState(state, sessionId);
            state.overwrite(agentxx::middleware::MiddlewareContext::channel_savedGraphData, data);
        });

        auto crudeResult = std::move(result);
        result           = std::nullopt;

        outcome.interrupted = true;
        auto interruptNode  = crudeResult->interrupt_node;
        auto interruptValue = crudeResult->interrupt_value.dump();
        (void)interruptValue;

        auto resumeValues = utilxx_base::Json{};

        // 中断参数由 requestInterrupt 按类型写进 graphData (键的类型即值类型)
        const auto interruptArglist
            = ctx->middlewareHandleContext->getGraphDataItemValue(
                sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptArgs
            );
        size_t argIndex = 0;
        for (const auto& interruptArg : interruptArglist) {
            ++argIndex;

            if (interruptArg.name == "subagent") {
                // 统一批量委派: 参数解析统一到共享实现 (parseSubagentBatchFromInterrupt +
                // buildSubagentResumeValues, 与 SubAgentManagerTool 提取规则一致)
                // - 经 ctx->bus 请求 service.subagent: 主程序在根与每个子代理的
                //   总线上统一 registerServer, 嵌套委派与根委派完全同路径 (扁平化)
                auto batchReq = agentxx::tools::parseSubagentBatchFromInterrupt(
                    interruptArg,
                    ctx->agentConfig ? ctx->agentConfig->agentName : std::string_view{},
                    sessionId,
                    cancelToken
                );
                std::expected<events::RespSubagentBatch, std::string> batchResp;
                if (ctx->bus) {
                    // 委派请求不限制超时: 子代理可能长时间运行, 总线默认
                    // 30s 会截断长任务
                    batchResp = co_await ctx->bus
                                    ->request<events::RequestSubagentBatch, events::RespSubagentBatch>(
                                        events::Topic::Subagent,
                                        std::move(batchReq),
                                        std::chrono::milliseconds{0}
                                    );
                }
                if (batchResp.has_value()) {
                    // 取消检查: 子代理被取消 (返回 Canceled 结构化字段置位) 时不写回
                    // resume 值, 由外层统一按取消处理, 避免把结果当正常摘要/结果 resume 后继续执行
                    bool subagentCanceled = false;
                    for (const auto& r : batchResp->results) {
                        if (r.Canceled) {
                            subagentCanceled = true;
                            XX_LOGI(
                                "AgentRunner `{}` subagent delegation Canceled: resultId={}, msg={}",
                                sessionId,
                                r.resultId,
                                r.errorMessage
                            );
                            break;
                        }
                    }
                    if (subagentCanceled || (cancelToken && cancelToken->is_cancelled())) {
                        throw neograph::graph::CancelledException("subagent delegation Canceled");
                    }
                    agentxx::tools::buildSubagentResumeValues(
                        resumeValues,
                        *batchResp,
                        interruptArg.resultId
                    );
                } else {
                    XX_LOGE(
                        "AgentRunner `{}` subagent delegation failed: {}",
                        sessionId,
                        batchResp.error()
                    );
                }
            } else {
                // HIL: 等待用户应答 (由会话总线上的中断应答者处理, 待处理中断表负责
                // 展示提示与列表推送)
                // - 先看会话的有效授权策略: allow 按已处理 (空结果) 继续, deny 按取消
                //   处理; 策略为 ask 时再问功能埋点处理链 (`agentxx.agent.interrupt`);
                //   两种自动应答都不发总线请求, 没人决定才交给界面
                auto policyAnswer = middleware::accessPolicyAnswer(ctx, sessionId);
                if (!policyAnswer.has_value()) {
                    feature::InterruptRequest chainReq;
                    chainReq.sessionId
                        = std::string{sessionId};
                    chainReq.agentName
                        = ctx->agentConfig ? ctx->agentConfig->agentName : std::string{};
                    chainReq.interruptNode    = interruptNode;
                    chainReq.interruptValue   = interruptValue;
                    chainReq.handleName       = interruptArg.name;
                    chainReq.interruptArgsJson = interruptArg.toJson().dump();
                    chainReq.resultId         = interruptArg.resultId;
                    policyAnswer = co_await middleware::askInterruptChain(ctx, chainReq);
                }
                if (session && (session->bus || policyAnswer.has_value())) {
                    // 受检会话模块 (verify::SessionModule, 对应 Lean 模型 M1Session):
                    // 一个中断询问占当前代次的一个位置。应答要带请求编号与代次;
                    // 取消推进代次并清掉位置, 推迟到这里的应答被判失效 (Stale)
                    auto&      sessionModel   = session->sessionModule();
                    const auto interruptEpoch = sessionModel.record().writerEpoch;
                    const auto interruptReqId = session->nextInterruptRequestId();
                    if constexpr (verify::kRuntimeChecks) {
                        verify::checkf(
                            verify::CheckLevel::Low,
                            "session model open_interrupt",
                            sessionModel.open_interrupt(interruptReqId, interruptEpoch),
                            "session=`{}` requestId={}",
                            sessionId,
                            interruptReqId
                        );
                    }
                    // 显式传递中断等待超时: 与 IO 端点 interruptTimeout 配置一致,
                    // 避免被总线默认 30s 超时截断 (用户长时间未响应中断弹窗时丢失中断);
                    // <=0 表示不限制
                    auto resp = co_await
                        [&](
                        ) -> asio::awaitable<std::expected<events::RespInterrupt, std::string>> {
                        if (policyAnswer.has_value()) {
                            // 授权策略直接作答: allow 按已处理 (空结果), deny 按取消
                            co_return events::RespInterrupt{
                                .handled = *policyAnswer,
                                .resultJson
                                = *policyAnswer ? std::string{"{}"}
                                                : std::string{R"({"__Canceled__":true})"},
                                .requestId = interruptReqId,
                                .epoch     = interruptEpoch,
                            };
                        }
                        auto req = events::RequestInterrupt{
                            .agentName
                            = ctx->agentConfig ? ctx->agentConfig->agentName : std::string{},
                            .sessionId         = std::string{sessionId},
                            .interruptNode     = interruptNode,
                            .interruptValue    = interruptValue,
                            .handleName        = interruptArg.name,
                            .interruptArgsJson = interruptArg.toJson().dump(),
                            .resultId          = interruptArg.resultId,
                            .requestId             = interruptReqId,
                            .epoch             = interruptEpoch,
                        };
                        co_return co_await session->bus
                            ->request<events::RequestInterrupt, events::RespInterrupt>(
                                events::Topic::Interrupt,
                                std::move(req),
                                interruptTimeout
                            );
                    }();
                    // 等待期间被取消: 推进代次并清掉位置, 应答自然失效
                    if (cancelToken && cancelToken->is_cancelled()) {
                        if constexpr (verify::kRuntimeChecks) {
                            sessionModel.cancel();
                        }
                        syncSessionWriterEpoch(
                            (ctx && ctx->sessions) ? ctx->sessions->sessionStore : nullptr,
                            sessionId,
                            *session
                        );
                    }
                    // 编译开关关闭时一律当作应答被受理 (resolveCode 为 Ok)
                    auto resolveCode = verify::Code::Ok;
                    if constexpr (verify::kRuntimeChecks) {
                        resolveCode = sessionModel.resolve_interrupt(interruptReqId, interruptEpoch);
                        // 取消之后应答被判失效 (Stale) 是模型预期的结果: 上面已经取消并
                        // 清掉了询问位置; 只有与预期不同的判定码才算不一致
                        const bool canceledNow = cancelToken && cancelToken->is_cancelled();
                        const auto expected
                            = canceledNow ? verify::Code::Stale : verify::Code::Ok;
                        if (resolveCode != expected) {
                            verify::checkf(
                                verify::CheckLevel::Low,
                                "session model resolve_interrupt",
                                resolveCode,
                                "session=`{}` requestId={}",
                                sessionId,
                                interruptReqId
                            );
                        }
                    }
                    if (cancelToken && cancelToken->is_cancelled()) {
                        // 取消之后不 resume: 否则表现为"打断后马上自动恢复"
                        throw neograph::graph::CancelledException("HIL interrupted by cancel");
                    }
                    // HIL 未响应 (无处理者/超时/过期): 不写回 resume 值,
                    // 由外层按"中断未完成"处理; 取消标记则直接抛取消,
                    // 不再 resume (否则"打断后马上自动恢复")
                    if (resolveCode == verify::Code::Ok && resp.has_value() && resp->handled) {
                        auto rid = interruptArg.resultId;
                        if (rid.empty()) {
                            rid = std::to_string(argIndex);
                        }
                        resumeValues[rid] = utilxx_base::Json::parse(resp->resultJson);
                    } else if (resp.has_value() && !resp->handled
                               && resp->resultJson.find("__Canceled__") != std::string::npos) {
                        throw neograph::graph::CancelledException("HIL interrupted by cancel");
                    }
                }
            }
        }

        if (false == resumeValues.empty()) {
            // 中断处理完成, 清理参数并写回结果
            ctx->middlewareHandleContext->removeGraphDataItem(
                sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptArgs
            );
            ctx->middlewareHandleContext->setGraphDataItemValue<utilxx_base::Json>(
                sessionId,
                agentxx::middleware::MiddlewareContext::graphDataKey_interruptResult,
                resumeValues
            );

            co_await fOnBeforeResume();

            // 取消检查: 中断处理完成、resume 前若令牌已取消则直接抛取消,
            // 不再恢复执行 (否则表现为"打断后马上自动恢复继续执行")
            if (cancelToken && cancelToken->is_cancelled()) {
                throw neograph::graph::CancelledException("Canceled before resume");
            }

            // 恢复执行中断点, 直接回到触发中断的 Node
            // - 必须携带 cancel_token: 否则 resume 出的新 run 无取消能力,
            //   后续 llm/toolcall 的取消检查点 (if cancel_token) 全部跳过,
            //   执行中 HTTP 也无法被打断, 表现为"压缩完成后怎么都停不下来"
            neograph::graph::RunConfig resumeCfg;
            resumeCfg.thread_id    = std::string{sessionId};
            resumeCfg.cancel_token = cancelToken;
            resumeCfg.stream_mode  = resumeStreamMode;
            resumeCfg.max_steps    = resumeMaxSteps;
            result                 = co_await engineResumeAsync(
                engine,
                std::move(resumeCfg),
                neograph::json{},
                hooks.eventCallback
            );
            fOnRunResult(*result);
        }
        // 无任何可注入结果: 停止循环, 按"中断未完成"处理
        // result 保持 nullopt, while 退出
        if (resumeValues.empty()) {
            unresolvedInterrupt = true;
        }
    }

    // 循环退出条件:
    // - resume 正常完成 (result->interrupted == false) → 中断已全部处理
    // - resumeValues 空 (无处理者/未响应) → 中断未完成 (result 为 nullopt)
    // 注意: 不可用 `result.has_value() && result->interrupted` 判定 —— while 的
    // 退出条件已保证此时 interrupted 必为 false (死条件), 会使"中断未完成"被
    // 调用方 (子代理 spawnOneTask) 当作成功结果继续使用
    outcome.unresolvedInterrupt = unresolvedInterrupt || !result.has_value();
    if (outcome.unresolvedInterrupt) {
        // 未完成的中断节点: 从 graphData 读取 (循环内已记录)
        outcome.interruptNode = ctx->middlewareHandleContext->getGraphDataItemValue<std::string>(
            sessionId,
            agentxx::middleware::MiddlewareContext::graphDataKey_interruptNode
        );
    }

    if (turnScope) {
        turnScope->finish(sessionId);
    }

    co_return outcome;
}

} // namespace agent
} // namespace agentxx
