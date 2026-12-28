#include "agentxx/agent/async_work.h"

#include "agentxx/agent/async_wake.h"
#include "agentxx/agent/async_work_delivery.h"
#include "agentxx/agent/async_work_view.h"
#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/session_input_sink.h"
#include "agentxx/agent/session_event_target.h"
#include "agentxx/event/hub.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/store/value_store.h"
#include "agentxx/tools/tool.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/name_match.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/util/observability.h"
#include "agentxx/agent/share_store_offload.h"
#include "agentxx/util/tool_args_fix.h"
#include "agentxx/util/tool_result.h"
#include "agentxx/verify/runtime.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "fmt/format.h"
#include "neograph/graph/engine.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>

namespace agentxx {
namespace agent {

void installAsyncInterruptResponders(
    const std::shared_ptr<agentxx::events::EventBus>& bus,
    AsyncInterruptPolicy                              policy
) {
    if (!bus || policy == AsyncInterruptPolicy::Bubble) {
        return;
    }
    const bool allow = policy == AsyncInterruptPolicy::Allow;
    // 权限询问: 按策略直接作答, 不让询问流向前台界面 (后台任务不一定有界面)
    bus->getRR<agentxx::events::ReqPermission, agentxx::events::RespPermission>(
           agentxx::events::Topic::Permission
    )
        .registerServer([allow](const agentxx::events::ReqPermission&, size_t)
                            -> asio::awaitable<agentxx::events::RespPermission> {
            co_return agentxx::events::RespPermission{
                .reason   = allow ? "async work: interrupt_policy=allow (auto approved)"
                                 : "async work: interrupt_policy=deny (auto denied)",
                .decision = allow ? agentxx::events::RespPermission::Decision::Allow
                                  : agentxx::events::RespPermission::Decision::Deny,
                .remember = false,
                .fullAuth = false,
            };
        });
    // 其他 HIL 中断: allow 用空结果恢复, deny 按取消收尾
    bus->getRR<agentxx::events::ReqInterrupt, agentxx::events::RespInterrupt>(
           agentxx::events::Topic::Interrupt
    )
        .registerServer([allow](const agentxx::events::ReqInterrupt& req, size_t)
                            -> asio::awaitable<agentxx::events::RespInterrupt> {
            if (allow) {
                co_return agentxx::events::RespInterrupt{
                    .handled    = true,
                    .resultJson = "{}",
                    .reqId      = req.reqId,
                    .epoch      = req.epoch,
                };
            }
            co_return agentxx::events::RespInterrupt{
                .handled    = false,
                .resultJson = R"_({"__Canceled__":true})_",
                .reqId      = req.reqId,
                .epoch      = req.epoch,
            };
        });
}

namespace {

/// 等终态时每次分片等待的上限 (毫秒)
/// - 取消令牌只有轮询接口 (`is_cancelled`), 分片让取消最多晚这么久被看到;
///   任务真正结束时等待登记会立刻叫醒, 所以这只是一次检查上限
constexpr int64_t kTicketSliceMs = 100;

/// 任务是否已到终态
bool isTerminalState(AsyncWorkState state) {
    return state == AsyncWorkState::Finished || state == AsyncWorkState::Failed
           || state == AsyncWorkState::Canceled;
}

/// 受检任务模块的状态名（核对不一致时写进日志）
const char* taskModelStateName(verify::TaskState st) {
    switch (st) {
        case verify::TaskState::Submitted:
            return "submitted";
        case verify::TaskState::Queued:
            return "queued";
        case verify::TaskState::Running:
            return "running";
        case verify::TaskState::Finished:
            return "finished";
        case verify::TaskState::Canceled:
            return "canceled";
        case verify::TaskState::Failed:
            return "failed";
    }
    return "?";
}

/// 产品任务状态对应的模型状态（提交后立即入队，所以不会走到 `submitted`）
verify::TaskState taskModelStateOf(AsyncWorkState state) {
    switch (state) {
        case AsyncWorkState::Queued:
            return verify::TaskState::Queued;
        case AsyncWorkState::Running:
            return verify::TaskState::Running;
        case AsyncWorkState::Finished:
            return verify::TaskState::Finished;
        case AsyncWorkState::Failed:
            return verify::TaskState::Failed;
        case AsyncWorkState::Canceled:
            return verify::TaskState::Canceled;
    }
    return verify::TaskState::Queued;
}

/// 受检任务模块与任务条目核对（中等）: 状态与结果投递标记要一致
/// - 只在编译开关打开时比对，不一致只上报，不改产品行为
void verifyTaskRecord(const verify::TaskModule& mod, uint64_t taskId, const AsyncWorkEntry& entry) {
    if constexpr (verify::kRuntimeChecks) {
        const auto* rec = mod.find(taskId);
        if (rec == nullptr) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "task model record",
                fmt::format("id={}", taskId),
                "missing in model"
            );
            return;
        }
        if (rec->st != taskModelStateOf(entry.state)) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "task model record",
                fmt::format("id={}", taskId),
                fmt::format(
                    "state model={} product={}",
                    taskModelStateName(rec->st),
                    toString(entry.state)
                )
            );
        }
        const bool modelDelivered = rec->delivery == verify::TaskDelivery::Delivered;
        if (modelDelivered != entry.delivered) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "task model record",
                fmt::format("id={}", taskId),
                fmt::format("delivered model={} product={}", modelDelivered, entry.delivered)
            );
        }
        if (rec->claimed != entry.internal.claimed) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "task model record",
                fmt::format("id={}", taskId),
                fmt::format(
                    "claimed model={} product={}",
                    rec->claimed,
                    entry.internal.claimed
                )
            );
        }
    }
}

/// 全表核对（高等级）: 任务表里每条任务都要与模型记录对上
void verifyTaskAll(
    const verify::TaskModule&                                mod,
    const std::map<std::string, AsyncWorkEntry, std::less<>>& entries
) {
    if constexpr (verify::kRuntimeChecks) {
        if (!verify::levelEnabled(verify::CheckLevel::High)) {
            return;
        }
        for (const auto& [_, entry] : entries) {
            (void)_;
            verifyTaskRecord(mod, entry.internal.taskId, entry);
        }
    }
}

/// 投递去向的名字（核对不一致时写进日志）
const char* taskRouteName(verify::TaskRoute route) {
    switch (route) {
        case verify::TaskRoute::ToWaiter:
            return "toWaiter";
        case verify::TaskRoute::ToSession:
            return "toSession";
        case verify::TaskRoute::EventOnly:
            return "eventOnly";
    }
    return "?";
}

/// 受检任务模块与结果去向核对（中等）
/// - 产品按「有活着的等待方 → 交给等待方；结果被调用方接管 → 只发事件；否则写回会话」决定去向
/// - 模型按 `deliver_route`（`hasWaiter` / `claimed`）给出结论，两处已知差异不算不一致：
///   1. 模型的 `hasWaiter` 一旦登记就不清除（产品里等待方超时或取消后会离开）；
///   2. 取消的任务被调用方接管时不调 `claim_result`（模型只允许对完成的任务登记取走），
///      模型里这条仍是未取走
void verifyTaskRoute(
    const verify::TaskModule& mod,
    uint64_t                  taskId,
    verify::TaskRoute         modelRoute,
    size_t                    woken,
    bool                      resultClaimed
) {
    if constexpr (verify::kRuntimeChecks) {
        const auto productRoute = woken > 0            ? verify::TaskRoute::ToWaiter
                                  : resultClaimed      ? verify::TaskRoute::EventOnly
                                                       : verify::TaskRoute::ToSession;
        if (modelRoute == productRoute) {
            return;
        }
        if (modelRoute == verify::TaskRoute::ToWaiter && woken == 0) {
            return; // 等待方已经离开（模型没有清除等待者的转移）
        }
        if (productRoute == verify::TaskRoute::EventOnly && resultClaimed) {
            return; // 取消的任务被调用方接管（模型只允许对完成的任务登记取走）
        }
        verify::reportMismatch(
            verify::CheckLevel::Medium,
            "task model route",
            fmt::format("id={}", taskId),
            fmt::format(
                "model={} product={} woken={} claimed={}",
                taskRouteName(modelRoute),
                taskRouteName(productRoute),
                woken,
                resultClaimed
            )
        );
    }
}
int64_t systemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()
    )
        .count();
}

int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

/// 通知创建者会话的端点: 任务表变了 (提交 / 起跑 / 终态)
///
/// 后台任务队列的状态变化不会自己触发任何下发 —— 界面上看到的「后台任务」段是随
/// 上下文统计来的, 只有会话运行时 (SessionRuntime) 能推。它实现了
/// [SessionInputSink::onAsyncWorksChanged] 就会重发一次快照, 界面随之更新。
///
/// - 投递到容器 io 线程执行: `SessionsManager` 与 `Session::inputSink` 都只在该线程
///   访问 (调用方可能在任意线程: 模型工具 / 插件线程 / 取消路径)
/// - 会话或端点不在了 (创建者已销毁 / 未绑定端点) 时静默跳过
///
/// - `args`:
///     - [host]      容器 (弱引用由调用方给, 可能在投递前被释放)
///     - [creator]   任务创建者的上下文 (弱引用, 同上)
///     - [sessionId] 创建者会话 id (任务表里登记的那个)
void postAsyncWorksChanged(
    const std::shared_ptr<AgentHost>&    host,
    const std::shared_ptr<AgentContext>& creator,
    const std::string&                   sessionId
) {
    if (!host || !creator || sessionId.empty()) {
        return;
    }
    asio::post(
        host->ioCtx()->get_executor(),
        [weakCreator = std::weak_ptr<AgentContext>{creator}, sessionId]() {
            auto ctx = weakCreator.lock();
            if (!ctx || !ctx->sessions) {
                return;
            }
            auto session = ctx->sessions->get(sessionId);
            if (!session) {
                return;
            }
            if (auto sink = session->inputSink.lock()) {
                sink->onAsyncWorksChanged();
            }
        }
    );
}

/// 已完成任务在表里保留的条数 (超出后从最旧的开始丢)
constexpr size_t kMaxFinishedEntries = 100;
/// 已完成任务保留的结果正文总字节上限
constexpr size_t kMaxFinishedResultBytes = 32 * 1024 * 1024;

/// 结果正文的开头片段 (列表/插件展示用; 最多 200 个 utf8 字符)
std::string previewOfText(std::string_view text, size_t maxChars = 200) {
    size_t chars = 0;
    size_t index = 0;
    while (index < text.size() && chars < maxChars) {
        if (text[index] == '\n' || text[index] == '\r') {
            break;
        }
        const auto byte = static_cast<unsigned char>(text[index]);
        size_t     step = 1;
        if (byte >= 0xf0) {
            step = 4;
        } else if (byte >= 0xe0) {
            step = 3;
        } else if (byte >= 0xc0) {
            step = 2;
        }
        if (index + step > text.size()) {
            break;
        }
        index += step;
        ++chars;
    }
    std::string out{text.substr(0, index)};
    if (index < text.size()) {
        out += "...";
    }
    return out;
}

/// 触发提交方的任务事件回调
/// - 回调属外部代码 (插件): 抛异常只记日志, 不影响任务状态与结果投递
/// - 调用点都在容器 io 线程 (排队那条经 post 回到同一线程, 与后续阶段保序)
void fireAsyncWorkEvent(
    const AsyncWorkEventFn&   cb,
    AsyncWorkEventPhase       phase,
    const utilxx_base::Json& payload
) {
    if (!cb) {
        return;
    }
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            cb(phase, payload);
            return true;
        },
        [phase](std::string errinfo) -> bool {
            XX_LOGW(
                "[async_work] on_event callback threw (phase={}): {}",
                static_cast<int>(phase),
                errinfo
            );
            return false;
        }
    );
}

/// 从 spec 切出子代理任务参数 (两者共用 [SubagentTask] 这一份字段定义)
events::SubagentBatchItem taskOfSpec(const AsyncWorkSpec& spec) {
    events::SubagentBatchItem task;
    static_cast<SubagentTask&>(task) = spec;
    return task;
}

/// 后台工具任务的执行体解析结果
struct ToolTarget {
    /// 执行体 (只借; 寿命由下面两个 shared_ptr 之一保证)
    neograph::Tool* tool = nullptr;
    /// 动态注册表里的工具 (插件/动态注册): 由注册表 weak 共享持有
    std::shared_ptr<agentxx::tools::XXToolBase> keepAlive;
    /// 内置工具: 工具对象归执行图引擎所有, 任务期间锁住引擎即保证不悬垂
    std::shared_ptr<neograph::graph::GraphEngine> engine;
};

/// 在创建者身上按名字找出要后台执行的工具 (与前台 ToolcallWrapNode 同顺序)
///
/// - 内置 / 中间件工具 (share_store / 事件发布 / 后台任务族 / subagent) 由执行图
///   引擎持有, 经 `AgentContext::builtinToolIndex` 拿到; 引擎弱引用锁不上时说明
///   创建者已释放, 不能去解引用索引里的旧指针
/// - 插件 / 动态注册的工具在 `AgentContext::toolRegistry` 里, 以 shared_ptr 保活
///   (插件卸载会等 inflight 归零, 执行期间代码段保持有效)
///
/// - `return` 找到为 true; false 时 [error] 已写明原因
bool resolveCreatorTool(
    const std::shared_ptr<AgentContext>& creator,
    std::string_view                     toolName,
    ToolTarget&                          out,
    std::string&                         error
) {
    out = ToolTarget{};
    if (!creator) {
        error = "async tool: creator context is gone";
        return false;
    }
    if (auto engine = creator->engine.lock()) {
        // 名字先精确匹配, 未命中时忽略大小写找唯一一个 (与前台 ToolcallWrapNode 一致)
        if (auto it = agentxx::util::findByNameIgnoreCase(creator->builtinToolIndex, toolName);
            it != creator->builtinToolIndex.end() && it->second != nullptr) {
            out.tool   = it->second;
            out.engine = std::move(engine);
            return true;
        }
    }
    if (creator->toolRegistry) {
        if (auto registered = creator->toolRegistry->find(toolName)) {
            out.tool      = registered.get();
            out.keepAlive = std::move(registered);
            return true;
        }
    }
    error = fmt::format(
        "async tool: tool `{}` not found for the creator (not a built-in tool of this agent, "
        "not in its dynamic tool registry, or the agent was released)",
        toolName
    );
    return false;
}

/// 跑一个工具任务 (`kind == Tool`): 在创建者的工具表里执行同名工具
///
/// 取消是"尽力而为": 等待靠 [AsyncWake] 通知 (完成 / 取消 / 运行超时三者任一都会叫醒),
/// 置位后立即按取消收尾 (工具本身如果不认识取消, 它会在后台继续跑到自己的超时, 结果被
/// 丢弃); 协程状态用 shared_ptr 持有, 不会因为本函数提前退出而悬挂。
asio::awaitable<events::RespSubagentBatchItem> runToolWork(
    const std::shared_ptr<AgentContext>&          creator,
    const AsyncWorkSpec&                          spec,
    const std::shared_ptr<neograph::graph::CancelToken>& token,
    const std::shared_ptr<AsyncWake>&              wake
) {
    auto fail = [&spec](std::string message, bool canceled = false) {
        return events::RespSubagentBatchItem{
            .resultId     = spec.resultId,
            .hasError     = true,
            .Canceled     = canceled,
            .errorMessage = std::move(message),
        };
    };
    ToolTarget  target;
    std::string lookupError;
    if (!resolveCreatorTool(creator, spec.toolName, target, lookupError)) {
        co_return fail(std::move(lookupError));
    }
    // 取消已经开始就不必启动执行体
    if (token && token->is_cancelled()) {
        co_return fail("async tool canceled", /*canceled=*/true);
    }

    struct RunState {
        std::atomic<bool>        done{false};
        agentxx::util::ToolResult result;
    };
    auto state = std::make_shared<RunState>();
    auto args  = spec.toolArgs; // 拷一份进协程帧: 提交方的对象可能早就不在了    // 参数类型自动修正: 与前台 ToolcallWrapNode 执行前同一份实现 (内置工具与插件工具
    // 一视同仁), 后台跑的工具同样按自己声明的 schema 拿到正确类型
    try {
        const auto parameters
            = agentxx::util::fromNeographJson(target.tool->get_definition().parameters);
        agentxx::util::autoFixToolArgsTypes(parameters, args, spec.toolName);
    } catch (const std::exception& e) {
        XX_LOGW("Async tool auto-fix arg type failed: {}", e.what());
    }
    // 会话与调用 id 由执行层补齐 (与前台 ToolcallWrapNode 一致): 下游工具会读它们
    if (!spec.creatorSessionId.empty() && args.is_object()) {
        args["sessionId"] = spec.creatorSessionId;
        if (!spec.resultId.empty()) {
            args["tool_call_id"] = spec.resultId;
        }
        // 工具取取消令牌时据此改用本任务自己的令牌 (不跟随创建者会话的轮次取消)
        args[std::string{agentxx::tools::kAsyncWorkIdArg}] = spec.asyncId;
    }
    // 工具的行为开关 (autoSummaryOutput 等) 拷一份出来: `target` 随后被移交给后台
    // 协程, 而结果压缩要在等待结束后用它判断"这个工具的输出要不要转 share store"
    const std::map<std::string, std::string> toolExtra = target.tool->extra;
    const auto ex = co_await asio::this_coro::executor;
    // 必须把**可调用对象**交给 co_spawn (不要在这里内联调用成 `{...}()`):
    // lambda 协程的帧只保存闭包指针, 内联调用产生的是临时闭包 —— 语句结束即析构,
    // 而这具协程要在本函数返回后继续跑 (取消时本函数先退出, 工具仍在后台跑到自己的
    // 超时)。传可调用对象时闭包由 co_spawn 复制进自己的协程帧, 生命周期与任务一致,
    // 后台协程访问 state/target/args 才不悬垂 (同 [TaskScope::spawn] 的约定)
    asio::co_spawn(
        ex,
        [state, wake, target = std::move(target), args = std::move(args)]() -> asio::awaitable<void> {
            state->result = co_await agentxx::util::catchErrorAsync<agentxx::util::ToolResult>(
                [&]() -> asio::awaitable<agentxx::util::ToolResult> {
                    if (auto* xxTool = dynamic_cast<agentxx::tools::XXToolBase*>(target.tool)) {
                        co_return co_await xxTool->execute_async(args);
                    }
                    // 原生 neograph::Tool (如未包装的 MCP 原样转发工具): 经桥接调用,
                    // 原生工具没有状态通道, 文本一律按成功
                    auto neoArgs = agentxx::util::toNeographJson(args);
                    co_return agentxx::util::ToolResult::ok(
                        co_await target.tool->execute_async(neoArgs)
                    );
                },
                [](std::string errmsg) -> asio::awaitable<agentxx::util::ToolResult> {
                    co_return agentxx::util::ToolResult::fail(std::move(errmsg));
                }
            );
            state->done.store(true, std::memory_order_release);
            // 完成时叫醒等待方 (与取消/到期走同一个唤醒器)
            if (wake) {
                wake->signal();
            }
            co_return;
        },
        asio::detached
    );

    // 等完成 / 等取消 / 等到期: 不再轮询 —— 三者任一发生都会把等待叫醒
    // (`spec.runTimeout` 为 0 时不设到期, 只等完成或取消)
    const int64_t runTimeoutMs = std::max<int64_t>(0, spec.runTimeout.count());
    const int64_t deadline
        = runTimeoutMs > 0 ? steadyNowMs() + runTimeoutMs : 0;
    while (!state->done.load(std::memory_order_acquire)) {
        if (token && token->is_cancelled()) {
            co_return fail("async tool canceled", /*canceled=*/true);
        }
        int64_t waitMs = 0; // 0 = 不设到期
        if (deadline != 0) {
            const auto now = steadyNowMs();
            if (now >= deadline) {
                co_return fail(fmt::format(
                    "run timeout: still running after {} ms (async_work run limit); the tool "
                    "keeps running in the background and its result is discarded",
                    runTimeoutMs
                ));
            }
            waitMs = deadline - now;
        }
        if (!wake) {
            co_return fail("async tool: wake handle is missing");
        }
        co_await wake->wait(std::chrono::milliseconds{waitMs});
    }

    // 工具输出压缩: 与前台工具调用同一份实现/同一套阈值 (工具的 autoSummaryOutput
    // 声明说了算), 因此它的结果正文进事件投递时已经裁剪过
    agentxx::util::ToolResult result = state->result;
    agentxx::util::offloadToolResultIfOversized(
        creator,
        toolExtra,
        spec.creatorSessionId,
        agentxx::store::StoreNamespace::Call,
        result
    );
    events::RespSubagentBatchItem out;
    out.resultId = spec.resultId;
    switch (result.status) {
        case agentxx::util::ToolStatus::Ok:
            out.content = result.text;
            break;
        case agentxx::util::ToolStatus::Canceled: {
            out.hasError     = true;
            out.Canceled     = true;
            // 失败类文本与前台工具结果同一处理: 去掉 Boost 错误码的源位置后缀
            const std::string text = agentxx::util::stripBoostErrorLocationSuffix(result.text);
            out.errorMessage       = text.empty() ? std::string{"async tool canceled"} : text;
            break;
        }
        case agentxx::util::ToolStatus::Interrupted:
        case agentxx::util::ToolStatus::Failed:
        default: {
            out.hasError           = true;
            const std::string text = agentxx::util::stripBoostErrorLocationSuffix(result.text);
            out.errorMessage       = text.empty() ? std::string{"async tool failed"} : text;
            break;
        }
    }
    co_return out;
}

} // namespace

// ===========================================================================
// 枚举文本
// ===========================================================================

std::string_view toString(AsyncWorkState state) noexcept {
    switch (state) {
        case AsyncWorkState::Queued:
            return "queued";
        case AsyncWorkState::Running:
            return "running";
        case AsyncWorkState::Finished:
            return "done";
        case AsyncWorkState::Failed:
            return "failed";
        case AsyncWorkState::Canceled:
            return "canceled";
    }
    return "unknown";
}

std::string_view toString(AsyncWorkKind kind) noexcept {
    switch (kind) {
        case AsyncWorkKind::Agent:
            return "agent";
        case AsyncWorkKind::Tool:
            return "tool";
    }
    return "unknown";
}

std::string_view toString(AsyncInterruptPolicy policy) noexcept {
    switch (policy) {
        case AsyncInterruptPolicy::Bubble:
            return "bubble";
        case AsyncInterruptPolicy::Deny:
            return "deny";
        case AsyncInterruptPolicy::Allow:
            return "allow";
    }
    return "bubble";
}

bool parseInterruptPolicy(std::string_view text, AsyncInterruptPolicy* out) noexcept {
    if (out == nullptr) {
        return false;
    }
    if (text.empty() || text == "bubble") {
        *out = AsyncInterruptPolicy::Bubble;
        return true;
    }
    if (text == "deny") {
        *out = AsyncInterruptPolicy::Deny;
        return true;
    }
    if (text == "allow") {
        *out = AsyncInterruptPolicy::Allow;
        return true;
    }
    return false;
}

// ===========================================================================
// AsyncWorkManager
// ===========================================================================

AsyncWorkManager::AsyncWorkManager(std::weak_ptr<AgentHost> host) :
    host_(std::move(host)) {}

AsyncWorkManager::~AsyncWorkManager() {
    std::map<std::string, AsyncWorkEntry, std::less<>> entries;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries.swap(entries_);
        queues_.clear();
        runningPerQueue_.clear();
        queueQuota_.clear();
    }
    // 只置取消令牌 (任务收尾时照常记账), 不在这里等它们结束: 析构发生在
    // AgentHost 释放期间, 容器 io 线程可能已经停了
    size_t canceled = 0;
    for (auto& [id, entry] : entries) {
        if (entry.internal.token && !entry.internal.token->is_cancelled()) {
            entry.internal.token->cancel();
            ++canceled;
        }
    }
    if (canceled > 0) {
        XX_LOGI("[async_work] manager destroyed, cancel {} unfinished task(s)", canceled);
    }
}

AsyncWorkSubmitResult
    AsyncWorkManager::submit(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator) {
    AsyncWorkSubmitResult out;
    if (spec.kind == AsyncWorkKind::Tool) {
        // 异步工具: 在**创建者**的工具表里执行, 所以必须有上下文 (工具表在它身上)
        if (spec.toolName.empty()) {
            out.error = "tool name is empty (kind `tool` needs `toolName`)";
            return out;
        }
        if (!creator) {
            out.error = "kind `tool` needs the creator context (tool registry)";
            return out;
        }
    } else if (spec.message.empty()
               && !(spec.messages.has_value() && spec.messages->is_array())) {
        out.error = "message is empty (need `message` or `messages`)";
        return out;
    }
    auto host = host_.lock();
    if (!host) {
        out.error = "agent host is gone";
        return out;
    }
    auto metrics = creator ? creator->metrics : nullptr;

    // ---- 自包含快照: 配置强引用与配额一次带走, 运行期不再回读创建者 ----
    if (!spec.baseConfig && creator && creator->agentConfig) {
        spec.baseConfig = creator->agentConfig;
    }
    if (spec.baseConfig) {
        spec.maxConcurrent = std::max<size_t>(1, spec.baseConfig->asyncWorkMaxConcurrent);
    }
    if (spec.queueKey.empty()) {
        spec.queueKey = spec.creatorAgentId.empty() ? "root" : spec.creatorAgentId;
    }
    // 中断策略: 未指定时跟随创建者配置 (配置里的取值已在加载期校验过, 认不出用默认)
    if (!spec.interruptPolicy.has_value()) {
        AsyncInterruptPolicy policy = AsyncInterruptPolicy::Bubble;
        if (spec.baseConfig
            && !parseInterruptPolicy(spec.baseConfig->asyncWorkInterruptPolicy, &policy)) {
            policy = AsyncInterruptPolicy::Bubble;
        }
        spec.interruptPolicy = policy;
    }

    // 会话持久化 (可选): 未指定时跟随配置; 开启时算出存储根
    // - 目录 = {创建者会话目录}/agent, 会话 id = asyncId
    //   → 库文件 `{存储根}/{asyncId}/session.db`
    // - 显式要求写盘却没地方写 (没有 dataDir / sessionStoreDirectory) 时拒绝提交;
    //   仅来自配置默认值的请求退回不写盘, 只记一条警告 —— 否则没配 dataDir 的嵌入方
    //   会让每个后台任务都提交失败
    const bool sessionStoreExplicit = spec.sessionStore.has_value();
    if (!sessionStoreExplicit) {
        spec.sessionStore = spec.baseConfig ? spec.baseConfig->asyncWorkSessionStore : true;
    }
    if (*spec.sessionStore) {
        std::string root = spec.sessionStoreDir;
        if (root.empty() && spec.baseConfig && !spec.creatorSessionId.empty()) {
            std::string creatorRoot = spec.baseConfig->sessionStoreDirectory;
            if (creatorRoot.empty() && !spec.baseConfig->dataDir.empty()) {
                // 未配 dataDir = 不写入磁盘 (与 agent 自身的会话存储开关同规则)
                creatorRoot = AgentConfigStatic::getSessionsDir(spec.baseConfig->dataDir);
            }
            if (!creatorRoot.empty()) {
                root = (std::filesystem::path(creatorRoot) / spec.creatorSessionId / "agent")
                           .string();
            }
        }
        if (root.empty()) {
            if (sessionStoreExplicit) {
                out.error = "session_store requested but no store directory "
                            "(dataDir/sessionStoreDirectory empty)";
                return out;
            }
            XX_LOGW(
                "[async_work] no store directory (dataDir/sessionStoreDirectory empty): "
                "session of this task stays in memory"
            );
            spec.sessionStore = false;
        } else {
            spec.sessionStoreRoot = std::move(root);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);

        AsyncWorkEntry entry;
        entry.asyncId          = fmt::format("async-{}", ++seq_);
        entry.seq              = seq_;
        entry.internal.taskId  = seq_;
        entry.kind             = spec.kind;
        entry.state            = AsyncWorkState::Queued;
        entry.queueKey         = spec.queueKey;
        entry.creatorAgentId   = spec.creatorAgentId;
        entry.creatorSessionId = spec.creatorSessionId;
        entry.owner            = spec.owner;
        entry.name             = spec.name;
        entry.model            = spec.model;
        entry.createdAtMs      = systemNowMs();
        // 起跑延时: 到点之前一直是排队中 (pump 跳过它)
        const auto delayMs                = std::max<int64_t>(0, spec.delay.count());
        entry.delayMs                     = delayMs;
        entry.internal.delayUntilSteadyMs = delayMs > 0 ? steadyNowMs() + delayMs : 0;
        // 排队超时 / 运行超时: 计时起点分别是"延时结束那一刻"与"起跑那一刻"
        entry.queueTimeoutMs = std::max<int64_t>(0, spec.queueTimeout.count());
        entry.runTimeoutMs   = std::max<int64_t>(0, spec.runTimeout.count());
        entry.internal.queueDeadlineSteadyMs = 0;
        if (entry.queueTimeoutMs > 0) {
            const auto startMs = entry.internal.delayUntilSteadyMs > 0
                                     ? entry.internal.delayUntilSteadyMs
                                     : steadyNowMs();
            entry.internal.queueDeadlineSteadyMs = startMs + entry.queueTimeoutMs;
        }
        entry.internal.token      = std::make_shared<neograph::graph::CancelToken>();
        entry.internal.creatorCtx = creator;
        entry.internal.metrics    = creator ? creator->metrics : nullptr;
        spec.asyncId              = entry.asyncId;
        entry.internal.spec       = spec;

        // 会话写入磁盘: 同一存储根 + 会话 id 只能有一个驱动者 (有冲突就拒绝, 早失败)
        if (!spec.sessionStoreRoot.empty()
            && !host->sessionClaims().claim(
                spec.sessionStoreRoot,
                entry.asyncId,
                fmt::format("async_work:{}", entry.asyncId)
            )) {
            out.error = fmt::format(
                "session store `{}` is busy with session `{}`",
                spec.sessionStoreRoot,
                entry.asyncId
            );
            return out;
        }

        out.accepted   = true;
        out.asyncId    = entry.asyncId;
        out.state      = AsyncWorkState::Queued;
        const auto queueIt = queues_.find(spec.queueKey);
        out.queueAhead = queueIt == queues_.end() ? 0 : queueIt->second.size();
        out.delayMs    = delayMs;

        // 队列并发额度由队列自己保存: 同一队列混合不同配置时取较小的上限,
        // 否则准入结果取决于遍历到哪条候选
        const size_t quota = std::max<size_t>(1, spec.maxConcurrent);
        auto [quotaIt, inserted] = queueQuota_.try_emplace(spec.queueKey, quota);
        if (!inserted) {
            quotaIt->second = std::min(quotaIt->second, quota);
        }

        queues_[spec.queueKey].push_back(entry.asyncId);
        entries_.insert_or_assign(entry.asyncId, std::move(entry));

        // 受检任务模块: 提交后立即入队 (任务表里的条目从一开始就是排队中)
        if constexpr (verify::kRuntimeChecks) {
            verify::checkf(
                verify::CheckLevel::Low,
                "task model submit",
                taskModule_.submit(seq_),
                "id={}",
                seq_
            );
            verify::checkf(
                verify::CheckLevel::Low,
                "task model admit",
                taskModule_.admit(seq_),
                "id={}",
                seq_
            );
            // 中等核对: 条目已经在表里，状态应为排队中、未投递
            if (const auto it = entries_.find(out.asyncId); it != entries_.end()) {
                verifyTaskRecord(taskModule_, seq_, it->second);
            }
        }

        // 指标: 受理 + 当前排队数峰值
        if (metrics) {
            metrics->noteAsyncWorkSubmitted(queues_[spec.queueKey].size());
        }
    }

    XX_LOGI(
        "[async_work] submitted {} ({}) queue={} creator={} session={} ahead={} delay={}ms",
        out.asyncId,
        toString(spec.kind),
        spec.queueKey,
        spec.creatorAgentId,
        spec.creatorSessionId,
        out.queueAhead,
        out.delayMs
    );

    // 提交方回调: 受理 (排到位) —— 投递到容器 io 线程, 与后续 Started/Finished 保序
    if (spec.onEvent) {
        auto            cb      = spec.onEvent;
        auto            payload = utilxx_base::Json{
            {"asyncId", out.asyncId  },
            {"kind",    toString(spec.kind)},
            {"name",    spec.name    },
            {"queueAhead", out.queueAhead},
            {"delayMs", out.delayMs  },
        };
        const auto executor = host->ioCtx()->get_executor();
        asio::post(
            executor,
            [cb = std::move(cb), payload = std::move(payload)]() {
                fireAsyncWorkEvent(cb, AsyncWorkEventPhase::Queued, payload);
            }
        );
    }

    // 结果回到会话 (`notifyDelivery`): 不做任何登记 —— 任务收尾时直接交给
    // 会话端点 (见 [finishEntry]); 若那时有 await 在等, 正文交给等待方, 不再重复投递

    // 推进队列 (容器 io 线程); 提交方不等待
    // - 投递体持有容器强引用: 容器 (含本管理器) 在任务排空之前不会被释放, `this` 始终有效
    asio::post(host->ioCtx()->get_executor(), [host, key = spec.queueKey]() {
        host->asyncWork().manager().pump(key);
    });

    // 界面: 新任务入队 (排队数变了, 同一队列里其他人的"前面还有几个"也变了)
    postAsyncWorksChanged(host, creator, spec.creatorSessionId);
    return out;
}

void AsyncWorkManager::pump(std::string_view queueKey) {
    auto host = host_.lock();
    if (!host) {
        return;
    }
    /// 本趟要起跑的条目 (锁内只收集, 锁外再触发回调与建协程)
    struct Launch {
        std::string                   id;
        AsyncWorkEventFn              cb;
        utilxx_base::Json             payload;
        std::shared_ptr<AgentContext> creator;
        std::string                   sessionId;
    };
    std::vector<Launch>      launches;
    /// 排队超时到期的条目 (锁外走 finishEntry: 它会再持锁并重写任务表)
    std::vector<std::string> queueTimeouts;
    std::vector<int64_t>     queueTimeoutLimits;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        qit = queues_.find(queueKey);
        if (qit == queues_.end()) {
            return;
        }
        auto&      queue   = qit->second;
        const auto now     = steadyNowMs();
        auto       rit     = runningPerQueue_.find(queueKey);
        size_t     running = rit == runningPerQueue_.end() ? 0 : rit->second;
        // 额度只看队列登记的值 (与具体是哪条候选无关)
        const auto quotaIt = queueQuota_.find(std::string{queueKey});
        const size_t quota = quotaIt != queueQuota_.end()
                                 ? std::max<size_t>(1, quotaIt->second)
                                 : size_t{1};
        size_t     index   = 0;
        while (index < queue.size()) {
            const std::string& queuedId = queue[index];
            auto               eit      = entries_.find(queuedId);
            if (eit == entries_.end() || eit->second.state != AsyncWorkState::Queued) {
                // 任务表已回收 / 已被别的路径置终态: 跳过
                queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(index));
                continue;
            }
            auto& entry = eit->second;
            if (entry.internal.queueDeadlineSteadyMs != 0
                && now >= entry.internal.queueDeadlineSteadyMs) {
                // 排队超时: 移出队列, 锁外按失败收尾 (含结果事件)
                queueTimeouts.push_back(queuedId);
                queueTimeoutLimits.push_back(entry.queueTimeoutMs);
                queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(index));
                continue;
            }
            if (entry.internal.delayUntilSteadyMs > now) {
                // 延时未到: 留在队列里等唤醒, 名额让给后面能跑的
                ++index;
                continue;
            }
            if (running >= quota) {
                break; // 队列满额: 等某个任务收尾时再推
            }
            Launch launch;
            launch.id        = queuedId;
            launch.cb        = entry.internal.spec.onEvent;
            launch.payload   = utilxx_base::Json{
                {"asyncId", queuedId          },
                {"kind",    toString(entry.kind)},
                {"name",    entry.name       },
            };
            launch.creator   = entry.internal.creatorCtx.lock();
            launch.sessionId = entry.creatorSessionId;
            launches.push_back(std::move(launch));

            ++running;
            entry.state             = AsyncWorkState::Running;
            entry.startedAtMs       = systemNowMs();
            entry.internal.delayUntilSteadyMs = 0;
            // 受检任务模块: 排队 → 执行中
            if constexpr (verify::kRuntimeChecks) {
                verify::checkf(
                    verify::CheckLevel::Low,
                    "task model start",
                    taskModule_.start(entry.internal.taskId),
                    "id={}",
                    entry.internal.taskId
                );
                verifyTaskRecord(taskModule_, entry.internal.taskId, entry);
            }
            queue.erase(queue.begin() + static_cast<std::ptrdiff_t>(index));
        }
        if (running == 0) {
            runningPerQueue_.erase(std::string{queueKey});
        } else {
            runningPerQueue_[std::string{queueKey}] = running;
        }
        auto qit2 = queues_.find(queueKey);
        if (qit2 != queues_.end() && qit2->second.empty()) {
            queues_.erase(qit2);
        }
        if (!queues_.contains(std::string{queueKey})
            && !runningPerQueue_.contains(std::string{queueKey})) {
            queueQuota_.erase(std::string{queueKey});
        }
    }
    for (size_t i = 0; i < queueTimeouts.size(); ++i) {
        const auto& id    = queueTimeouts[i];
        const auto  limit = queueTimeoutLimits[i];
        XX_LOGW("[async_work] {} queue timeout (limit={}ms)", id, limit);
        finishEntry(
            id,
            /*hasError=*/true,
            /*canceled=*/false,
            std::string{},
            fmt::format(
                "queue timeout: still waiting for a queue slot after {} ms (async_work queue "
                "limit)",
                limit
            ),
            /*startedAtMs=*/0,
            systemNowMs(),
            std::string{},
            /*releaseClaim=*/true
        );
    }
    for (auto& launch : launches) {
        // 提交方回调 (起跑) 在锁外触发, 避免外部代码重入引发死锁
        fireAsyncWorkEvent(launch.cb, AsyncWorkEventPhase::Started, launch.payload);
        // 界面: 排队 → 运行 (在跑/排队两边计数都变了)
        postAsyncWorksChanged(host, launch.creator, launch.sessionId);
        XX_LOGD("[async_work] launch {} (queue={})", launch.id, queueKey);
        asio::co_spawn(
            host->ioCtx()->get_executor(),
            [host, id = std::move(launch.id)]() -> asio::awaitable<void> {
                co_await host->asyncWork().manager().runner(std::move(host), id);
            },
            asio::detached
        );
    }
    // 队列里还留着未到期的条目 (延时 / 排队超时): 排一次唤醒
    armDeadlineTimer();
}

void AsyncWorkManager::pumpAllQueues() {
    for (const auto& key : queueKeysSnapshot()) {
        pump(key);
    }
}

void AsyncWorkManager::armDeadlineTimer() {
    auto host = host_.lock();
    if (!host) {
        return;
    }
    int64_t earliest = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto                  now = steadyNowMs();
        for (const auto& [id, entry] : entries_) {
            (void)id;
            if (entry.state != AsyncWorkState::Queued) {
                continue;
            }
            // 延时到期与排队超时取最早的那个; 已到期的取"现在" (等一次 pump)
            const auto mark = [&earliest, now](int64_t at) {
                if (at == 0) {
                    return;
                }
                const auto when = at > now ? at : now;
                if (earliest == 0 || when < earliest) {
                    earliest = when;
                }
            };
            mark(entry.internal.delayUntilSteadyMs);
            mark(entry.internal.queueDeadlineSteadyMs);
        }
    }
    if (earliest == 0) {
        // 没有待唤醒的条目: 取消已排定的唤醒
        if (deadlineTimer_) {
            deadlineTimer_->cancel();
        }
        deadlineTimerAtMs_ = 0;
        return;
    }
    if (deadlineTimerAtMs_ != 0 && deadlineTimerAtMs_ <= earliest) {
        return; // 已排定的唤醒不晚于这个时刻, 不必重排
    }
    const auto now = steadyNowMs();
    if (!deadlineTimer_) {
        deadlineTimer_ = std::make_unique<asio::steady_timer>(host->ioCtx()->get_executor());
    }
    deadlineTimerAtMs_ = earliest;
    deadlineTimer_->expires_after(std::chrono::milliseconds{std::max<int64_t>(0, earliest - now)});
    // 只持容器弱引用: 不让 host → manager → timer → handler → host 成环
    deadlineTimer_->async_wait([weakHost = std::weak_ptr<AgentHost>{host}](
                                   const utilxx_base::AsioErrorCode& ec
                               ) {
        if (ec) {
            return; // 被重排或管理器停止取消
        }
        auto host = weakHost.lock();
        if (!host) {
            return;
        }
        host->asyncWork().manager().onDeadlineTimerFired();
    });
}

void AsyncWorkManager::onDeadlineTimerFired() {
    deadlineTimerAtMs_ = 0;
    pumpAllQueues();
}

std::vector<std::string> AsyncWorkManager::queueKeysSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string>    keys;
    keys.reserve(queues_.size());
    for (const auto& [key, queue] : queues_) {
        (void)queue;
        keys.push_back(key);
    }
    return keys;
}

bool AsyncWorkManager::startNow(std::string_view asyncId) {
    std::string                   queueKey;
    bool                          queued   = false;
    bool                          changed  = false;
    std::shared_ptr<AgentContext> creator;
    std::string                   sessionId;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = entries_.find(asyncId);
        if (it == entries_.end() || it->second.state != AsyncWorkState::Queued) {
            return false;
        }
        auto& entry = it->second;
        queued      = true;
        changed     = entry.internal.delayUntilSteadyMs != 0;
        entry.internal.delayUntilSteadyMs = 0;
        // 剩余延时被抹掉: 排队超时的计时起点重新从"现在"算
        entry.internal.queueDeadlineSteadyMs
            = entry.queueTimeoutMs > 0 ? steadyNowMs() + entry.queueTimeoutMs : 0;
        queueKey  = entry.queueKey;
        creator   = entry.internal.creatorCtx.lock();
        sessionId = entry.creatorSessionId;
    }
    auto host = host_.lock();
    if (!host) {
        return queued;
    }
    if (changed) {
        XX_LOGI("[async_work] {} start now (delay cleared)", asyncId);
    }
    asio::post(host->ioCtx()->get_executor(), [host, key = std::move(queueKey)]() {
        host->asyncWork().manager().pump(key);
    });
    // 界面: 延时信息没了 / 可能已经从排队变成运行
    postAsyncWorksChanged(host, creator, sessionId);
    return queued;
}

asio::awaitable<void>
    AsyncWorkManager::runner(std::shared_ptr<AgentHost> host, std::string entryId) {
    if (!host) {
        co_return;
    }
    AsyncWorkSpec                                 spec;
    std::shared_ptr<neograph::graph::CancelToken> token;
    std::shared_ptr<AgentContext>                 creator;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = entries_.find(entryId);
        if (it == entries_.end()) {
            co_return;
        }
        spec    = it->second.internal.spec;
        token   = it->second.internal.token;
        creator = it->second.internal.creatorCtx.lock();
    }
    // 完成 / 取消 / 到期都经同一个唤醒器叫醒等待方
    // (工具任务用它取代旧的 50 ms 轮询; 取消请求走 [cancel] → `wake->signal()`)
    auto wake = std::make_shared<AsyncWake>(host->ioCtx()->get_executor());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = entries_.find(entryId); it != entries_.end()) {
            it->second.internal.wake = wake;
        }
    }
    const auto startedAtMs = systemNowMs();

    auto task   = taskOfSpec(spec);
    const bool isToolTask = spec.kind == agentxx::agent::AsyncWorkKind::Tool;

    // 运行超时 (`kind=agent`): 到点置取消令牌 —— 引擎在下一个检查点停下, 收尾按失败报
    // - 工具任务由 `runToolWork` 自己的等待算到点, 这里不必再挂定时器
    // - 处理器只持 shared_ptr 拷贝: 计时器先于任务释放也不会悬垂
    auto             timedOut = std::make_shared<std::atomic<bool>>(false);
    asio::steady_timer runTimer{co_await asio::this_coro::executor};
    const auto       runTimeoutMs = std::max<int64_t>(0, spec.runTimeout.count());
    if (!isToolTask && runTimeoutMs > 0) {
        runTimer.expires_after(std::chrono::milliseconds{runTimeoutMs});
        runTimer.async_wait([timedOut, wake, token](const utilxx_base::AsioErrorCode& ec) {
            if (ec) {
                return; // 任务先结束, 定时器被撤销
            }
            timedOut->store(true);
            if (token && !token->is_cancelled()) {
                token->cancel();
            }
            if (wake) {
                wake->signal();
            }
        });
    }

    auto result = co_await agentxx::util::catchErrorAsync<events::RespSubagentBatchItem>(
        [&]() -> asio::awaitable<events::RespSubagentBatchItem> {
            if (isToolTask) {
                co_return co_await runToolWork(creator, spec, token, wake);
            }
            co_return co_await host->spawnOneTask(
                task,
                spec.creatorSessionId,
                token,
                creator,
                &spec
            );
        },
        [&task](std::string errmsg) -> asio::awaitable<events::RespSubagentBatchItem> {
            co_return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .Canceled    = false,
                .errorMessage = fmt::format(
                    "Async work failed: {}",
                    agentxx::util::stripBoostErrorLocationSuffix(errmsg)
                ),
            };
        },
        [&task](std::string& errmsg) -> std::optional<events::RespSubagentBatchItem> {
            return events::RespSubagentBatchItem{
                .resultId     = task.resultId,
                .hasError     = true,
                .Canceled    = true,
                .errorMessage = fmt::format(
                    "Async work canceled: {}",
                    agentxx::util::stripBoostErrorLocationSuffix(errmsg)
                ),
            };
        },
        token
    );
    // 任务已结束: 撤销运行超时定时器 (处理器持 shared_ptr, 迟到的取消不会悬垂)
    runTimer.cancel();
    const auto finishedAtMs = systemNowMs();

    // ---- 结果终态 (取消优先: 取消时即使带错误也按取消收尾) ----
    bool        canceled = result.Canceled || (token && token->is_cancelled());
    bool        hasError = result.hasError && !canceled;
    std::string content  = result.content;
    std::string error    = result.errorMessage;
    // 运行超时导致的"取消"不是用户取消: 按失败报, 并说明是哪个限制
    if (timedOut->load()) {
        canceled = false;
        hasError = true;
        error    = fmt::format(
            "run timeout: still running after {} ms (async_work run limit)",
            runTimeoutMs
        );
        content.clear();
    }
    if ((hasError || canceled) && content.empty()) {
        content = error.empty() ? std::string{"(no result)"} : error;
    }

    finishEntry(
        entryId,
        hasError,
        canceled,
        std::move(content),
        std::move(error),
        startedAtMs,
        finishedAtMs,
        result.agentId,
        /*releaseClaim=*/true
    );
    co_return;
}

void AsyncWorkManager::finishEntry(
    std::string_view entryId,
    bool             hasError,
    bool             canceled,
    std::string      content,
    std::string      error,
    int64_t          startedAtMs,
    int64_t          finishedAtMs,
    std::string      agentId,
    bool             releaseClaim
) {
    auto host = host_.lock();
    if (!host) {
        return;
    }

    // ---- 结果正文留在任务项里 ----
    // - 投递 / 查询到某个会话时才写入那个会话的存储 (句柄只有接收方能读)
    // - 预览与字节数在取锁前算完
    const size_t      resultBytes   = content.size();
    const std::string resultPreview = previewOfText(content);

    AsyncWorkKind                              kind = AsyncWorkKind::Agent;
    std::string                                name;
    std::string                                queueKey;
    std::string                                sessionId;
    std::string                                eventName;
    std::string                                notifyDelivery;
    std::string                                sessionStoreRoot;
    std::vector<std::weak_ptr<AsyncResultTicket>> waiters;
    /// 调用方已接管结果 (工具侧主动取消): 不投递给会话
    bool                                       resultClaimed = false;
    std::shared_ptr<AgentContext>              creator;
    AsyncWorkEventFn                           onEvent;
    std::shared_ptr<agentxx::util::KeyMetrics> metrics;

    // ---- 终态写入: 任务表 + 队列/名额 + 等待方登记一次锁内换完 ----
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = entries_.find(entryId);
        if (it == entries_.end()) {
            return;
        }
        auto& entry = it->second;
        if (entry.state != AsyncWorkState::Queued && entry.state != AsyncWorkState::Running) {
            return; // 已经收过尾: 幂等
        }
        kind             = entry.kind;
        name             = entry.name;
        queueKey         = entry.queueKey;
        sessionId        = entry.creatorSessionId;
        eventName        = entry.internal.spec.eventName;
        notifyDelivery   = entry.internal.spec.notifyDelivery;
        sessionStoreRoot = entry.internal.spec.sessionStoreRoot;
        creator          = entry.internal.creatorCtx.lock();
        onEvent          = entry.internal.spec.onEvent;
        metrics          = entry.internal.metrics;
        resultClaimed    = entry.internal.sessionDeliverySuppressed;
        entry.internal.wake.reset();
        // 正在等终态的调用: 取走等待登记 (锁外叫醒它们), 本次不再自动投递
        waiters.swap(entry.internal.waiters);
        if (entry.state == AsyncWorkState::Queued) {
            // 排队中终止: 从队列移除 (取消 / 排队超时都走这里)
            if (auto qit = queues_.find(queueKey); qit != queues_.end()) {
                auto& queued = qit->second;
                queued.erase(
                    std::remove(queued.begin(), queued.end(), std::string{entryId}),
                    queued.end()
                );
                if (queued.empty()) {
                    queues_.erase(qit);
                }
            }
            entry.internal.delayUntilSteadyMs = 0;
        } else {
            // 运行中终止: 归还队列名额 (否则后续任务永远起不来)
            if (auto rit = runningPerQueue_.find(queueKey); rit != runningPerQueue_.end()) {
                if (rit->second > 0) {
                    --rit->second;
                }
                if (rit->second == 0) {
                    runningPerQueue_.erase(rit);
                }
            }
        }
        entry.state         = canceled ? AsyncWorkState::Canceled
                                       : (hasError ? AsyncWorkState::Failed
                                                   : AsyncWorkState::Finished);
        // 队列里既没有排队的也没有在跑的条目时, 额度登记一并清掉
        const std::string queueKeyStr{queueKey};
        const bool        hasQueued = [&] {
            auto qit = queues_.find(queueKeyStr);
            return qit != queues_.end() && !qit->second.empty();
        }();
        if (!hasQueued && !runningPerQueue_.contains(queueKeyStr)) {
            queueQuota_.erase(queueKeyStr);
        }
        entry.finishedAtMs  = finishedAtMs;
        entry.agentId       = std::move(agentId);
        entry.hasError      = hasError;
        entry.canceled      = canceled;
        entry.error         = error;
        entry.resultText    = content;
        entry.resultPreview = resultPreview;
        entry.resultBytes   = resultBytes;
        // 受检任务模块: 终态 (执行中或排队中都可以结束或取消; 取消与完成只有一个先生效)
        if constexpr (verify::kRuntimeChecks) {
            verify::checkf(
                verify::CheckLevel::Low,
                canceled ? "task model cancel" : "task model finish",
                canceled ? taskModule_.cancel(entry.internal.taskId)
                         : taskModule_.finish(entry.internal.taskId, !hasError),
                "id={}",
                entry.internal.taskId
            );
            verifyTaskRecord(taskModule_, entry.internal.taskId, entry);
        }
    }

    // ---- 叫醒等待方 + 结果事件 + 写会话 / 只广播 ----
    const auto delivery = deliverAsyncWorkResult(AsyncWorkDeliveryInput{
        .entryId        = std::string{entryId},
        .kind           = kind,
        .name           = name,
        .sessionId      = sessionId,
        .eventName      = eventName,
        .notifyDelivery = notifyDelivery,
        .hasError       = hasError,
        .canceled       = canceled,
        .error          = error,
        .content        = std::move(content),
        .startedAtMs    = startedAtMs,
        .finishedAtMs   = finishedAtMs,
        .resultBytes    = resultBytes,
        .resultClaimed  = resultClaimed,
        .creator        = creator,
        .waiters        = std::move(waiters),
    });

    if (metrics) {
        metrics->noteAsyncWorkFinished(hasError, canceled, finishedAtMs - startedAtMs);
    }
    XX_LOGI(
        "[async_work] finished {} state={} hasError={} delivered={} toSession={} awaited={} "
        "suppressed={} elapsed={}ms",
        entryId,
        toString(canceled ? AsyncWorkState::Canceled
                          : (hasError ? AsyncWorkState::Failed : AsyncWorkState::Finished)),
        hasError,
        delivery.delivered,
        delivery.deliveredToSession,
        delivery.woken,
        resultClaimed,
        finishedAtMs - startedAtMs
    );
    if (!delivery.delivered) {
        XX_LOGW(
            "[async_work] {} finished but the creator has no event hub, result kept in the "
            "task table only (creatorSession={})",
            entryId,
            sessionId
        );
    } else if (!notifyDelivery.empty() && delivery.woken == 0
               && !delivery.deliveredToSession) {
        XX_LOGW(
            "[async_work] {} result not put into the session ({}; creatorSession={})",
            entryId,
            delivery.deliveryReason.empty() ? std::string{"not delivered"}
                                            : delivery.deliveryReason,
            sessionId
        );
    }

    // 会话存储占用: 提交时就 claim, 排队期终态也要释放
    // (否则同一存储根的下一个任务会被报 "session store ... is busy")
    if (releaseClaim && !sessionStoreRoot.empty()) {
        host->sessionClaims().release(
            sessionStoreRoot,
            std::string{entryId},
            fmt::format("async_work:{}", entryId)
        );
    }

    // 界面: 终态 (完成/失败/取消; 条目留在任务表里直到进程结束, 供回看)
    postAsyncWorksChanged(host, creator, sessionId);

    // 提交方回调: 终态 (取消优先: 取消时即使带错误也按取消上报)
    if (onEvent) {
        fireAsyncWorkEvent(
            onEvent,
            canceled ? AsyncWorkEventPhase::Canceled : AsyncWorkEventPhase::Finished,
            utilxx_base::Json{
                {"asyncId",  entryId         },
                {"kind",     toString(kind)  },
                {"name",     name           },
                {"hasError", hasError        },
                {"canceled", canceled        },
                {"error",    error           },
            }
        );
    }

    // 排队补位 (先取执行器再构造投递体: 两者不要互相依赖求值顺序)
    if (!queueKey.empty()) {
        auto ex = host->ioCtx()->get_executor();
        asio::post(ex, [host, key = std::move(queueKey)]() {
            host->asyncWork().manager().pump(key);
        });
    }

    // 结果事件已发布标记 + 过旧任务清理 (同一把锁)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = entries_.find(entryId); it != entries_.end()) {
            const auto taskId = it->second.internal.taskId;
            if (delivery.delivered) {
                it->second.delivered = true;
                // 受检任务模块: 结果只投递一次
                if constexpr (verify::kRuntimeChecks) {
                    verify::checkf(
                        verify::CheckLevel::Low,
                        "task model deliver",
                        taskModule_.deliver(taskId),
                        "id={}",
                        taskId
                    );
                }
            }
            if (resultClaimed && it->second.state == AsyncWorkState::Finished) {
                // 结果已被调用方取走 (主动取消接管): 只能取走一次
                if constexpr (verify::kRuntimeChecks) {
                    const auto claimCode = taskModule_.claim_result(taskId);
                    verify::checkf(
                        verify::CheckLevel::Low,
                        "task model claimResult",
                        claimCode,
                        "id={}",
                        taskId
                    );
                    if (claimCode == verify::Code::Ok) {
                        it->second.internal.claimed = true;
                    }
                }
            }
            // 中等核对: 这一条的状态与投递标记要和模型记录一致
            verifyTaskRecord(taskModule_, taskId, it->second);
            // 中等核对: 结果去向（交给等待方 / 写回会话 / 只发事件）与模型结论一致
            if constexpr (verify::kRuntimeChecks) {
                verifyTaskRoute(
                    taskModule_,
                    taskId,
                    taskModule_.deliver_route(taskId),
                    delivery.woken,
                    resultClaimed
                );
            }
        }
        pruneFinishedEntriesLocked();
        // 高等级核对: 任务表整表过一遍
        verifyTaskAll(taskModule_, entries_);
    }
}

void AsyncWorkManager::pruneFinishedEntriesLocked() {
    std::vector<std::pair<uint64_t, std::string>> finished;
    size_t                                        totalBytes = 0;
    for (const auto& item : entries_) {
        const auto& entry = item.second;
        if (!isTerminalState(entry.state)) {
            continue;
        }
        finished.emplace_back(entry.seq, entry.asyncId);
        totalBytes += entry.resultText.size();
    }
    size_t count = finished.size();
    if (count <= kMaxFinishedEntries && totalBytes <= kMaxFinishedResultBytes) {
        return;
    }
    // 从最旧的开始丢 (seq 单调递增)
    std::sort(finished.begin(), finished.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    for (const auto& item : finished) {
        if (count <= kMaxFinishedEntries && totalBytes <= kMaxFinishedResultBytes) {
            break;
        }
        auto it = entries_.find(item.second);
        if (it == entries_.end()) {
            continue;
        }
        totalBytes -= it->second.resultText.size();
        --count;
        const auto taskId = it->second.internal.taskId;
        entries_.erase(it);
        // 受检任务模块: 只回收终态任务; 回收后丢掉表项, 让名额可以复用
        if constexpr (verify::kRuntimeChecks) {
            verify::checkf(
                verify::CheckLevel::Low,
                "task model prune",
                taskModule_.prune(taskId),
                "id={}",
                taskId
            );
            (void)taskModule_.forget(taskId);
        }
    }
}

bool AsyncWorkManager::cancel(std::string_view asyncId, bool claimResult) {
    bool                       canceledRunning = false;
    /// 创建者 (界面通知用; 锁内取得, 锁外投递)
    std::shared_ptr<AgentContext> canceledCreator;
    std::string                   canceledSessionId;
    bool                          dequeued = false;
    std::shared_ptr<AsyncWake>    wake;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = entries_.find(asyncId);
        if (it == entries_.end()) {
            return false;
        }
        auto& e = it->second;
        // 接管结果: 与"有等待登记"同一效果 (收尾时不投递给会话)
        e.internal.sessionDeliverySuppressed = e.internal.sessionDeliverySuppressed || claimResult;
        if (e.state == AsyncWorkState::Queued) {
            dequeued         = true;
            canceledCreator  = e.internal.creatorCtx.lock();
            canceledSessionId = e.creatorSessionId;
        } else if (e.state == AsyncWorkState::Running) {
            wake = e.internal.wake;
            if (e.internal.token && !e.internal.token->is_cancelled()) {
                e.internal.token->cancel();
            }
            canceledRunning = true;
        } else {
            return false; // 已终态
        }
    }
    if (dequeued) {
        // 排队中: 统一走收尾入口 (出队 + 终态 + 发结果事件)
        // - 结果事件不能省: 否则 `await` 等一条排队中被取消的任务会挂到自己的超时
        XX_LOGI("[async_work] cancel {} (dequeued)", asyncId);
        finishEntry(
            asyncId,
            /*hasError=*/false,
            /*canceled=*/true,
            std::string{},
            "canceled while queued",
            /*startedAtMs=*/0,
            systemNowMs(),
            std::string{},
            /*releaseClaim=*/true
        );
        return true;
    }
    XX_LOGI("[async_work] cancel {} (cancel token set)", asyncId);
    // 叫醒等待方: 工具任务立刻按取消收尾 (旧实现要等下一次 50 ms 轮询)
    if (wake) {
        wake->signal();
    }
    return canceledRunning;
}

bool AsyncWorkManager::setDelay(std::string_view asyncId, int64_t delayMs) {
    std::string                   queueKey;
    std::shared_ptr<AgentContext> creator;
    std::string                   sessionId;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto                        it = entries_.find(asyncId);
        if (it == entries_.end() || it->second.state != AsyncWorkState::Queued) {
            return false;
        }
        auto&      entry = it->second;
        const auto now   = steadyNowMs();
        entry.delayMs    = std::max<int64_t>(0, delayMs);
        entry.internal.delayUntilSteadyMs = entry.delayMs > 0 ? now + entry.delayMs : 0;
        // 排队超时的计时起点跟着延时重算 (延时本来就不算排队时间)
        entry.internal.queueDeadlineSteadyMs = 0;
        if (entry.queueTimeoutMs > 0) {
            const auto startMs = entry.internal.delayUntilSteadyMs > 0
                                     ? entry.internal.delayUntilSteadyMs
                                     : now;
            entry.internal.queueDeadlineSteadyMs = startMs + entry.queueTimeoutMs;
        }
        queueKey  = entry.queueKey;
        creator   = entry.internal.creatorCtx.lock();
        sessionId = entry.creatorSessionId;
    }
    auto host = host_.lock();
    if (!host) {
        return true;
    }
    XX_LOGI("[async_work] {} delay set to {}ms", asyncId, delayMs);
    asio::post(host->ioCtx()->get_executor(), [host, key = std::move(queueKey)]() {
        host->asyncWork().manager().pump(key);
    });
    postAsyncWorksChanged(host, creator, sessionId);
    return true;
}

size_t AsyncWorkManager::cancelByCreator(const std::shared_ptr<AgentContext>& creator) {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, entry] : entries_) {
            if (entry.state != AsyncWorkState::Queued && entry.state != AsyncWorkState::Running) {
                continue;
            }
            if (creator) {
                auto ctx = entry.internal.creatorCtx.lock();
                if (!ctx || ctx != creator) {
                    continue;
                }
            }
            ids.push_back(id);
        }
    }
    size_t count = 0;
    for (const auto& id : ids) {
        if (cancel(id)) {
            ++count;
        }
    }
    if (count > 0) {
        XX_LOGI("[async_work] canceled {} task(s) by creator", count);
    }
    return count;
}

size_t AsyncWorkManager::cancelBySession(std::string_view creatorSessionId) {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, entry] : entries_) {
            if (entry.state != AsyncWorkState::Queued && entry.state != AsyncWorkState::Running) {
                continue;
            }
            if (entry.creatorSessionId == creatorSessionId) {
                ids.push_back(id);
            }
        }
    }
    size_t count = 0;
    for (const auto& id : ids) {
        if (cancel(id)) {
            ++count;
        }
    }
    if (count > 0) {
        XX_LOGI("[async_work] canceled {} task(s) of session `{}`", count, creatorSessionId);
    }
    return count;
}

size_t AsyncWorkManager::cancelByOwner(std::string_view owner) {
    if (owner.empty()) {
        return 0;
    }
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [id, entry] : entries_) {
            if (entry.state != AsyncWorkState::Queued && entry.state != AsyncWorkState::Running) {
                continue;
            }
            if (entry.owner == owner) {
                ids.push_back(id);
            }
        }
    }
    size_t count = 0;
    for (const auto& id : ids) {
        if (cancel(id)) {
            ++count;
        }
    }
    if (count > 0) {
        XX_LOGI("[async_work] canceled {} task(s) of owner `{}`", count, owner);
    }
    return count;
}

utilxx_base::Json AsyncWorkManager::entryJson(std::string_view asyncId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto                        it = entries_.find(asyncId);
    if (it == entries_.end()) {
        return utilxx_base::Json::object();
    }
    return asyncWorkEntryToJson(it->second, steadyNowMs());
}

std::shared_ptr<neograph::graph::CancelToken> AsyncWorkManager::cancelTokenFor(
    std::string_view asyncId,
    std::string_view creatorSessionId
) const {
    if (asyncId.empty() || creatorSessionId.empty()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto                        it = entries_.find(asyncId);
    if (it == entries_.end() || it->second.creatorSessionId != creatorSessionId) {
        return nullptr;
    }
    return it->second.internal.token;
}

asio::awaitable<AsyncWorkManager::WaitOutcome> AsyncWorkManager::waitTerminal(
    std::string_view                              asyncId,
    int64_t                                       timeoutMs,
    std::shared_ptr<neograph::graph::CancelToken> token
) {
    // 这里不是协程: 在调用栈上先取得管理器强引用, 再交给等待协程帧持有
    return waitTerminalImpl(shared_from_this(), asyncId, timeoutMs, std::move(token));
}

asio::awaitable<AsyncWorkManager::WaitOutcome> AsyncWorkManager::waitTerminalImpl(
    std::shared_ptr<AsyncWorkManager>             self,
    std::string_view                              asyncId,
    int64_t                                       timeoutMs,
    std::shared_ptr<neograph::graph::CancelToken> token
) {
    auto manager = std::move(self);
    auto host    = manager->host_.lock();
    if (!host || asyncId.empty()) {
        co_return WaitOutcome::AlreadyTerminal;
    }

    // 等待登记只在内存里, 任务收尾时被取走; 不参与正文 (正文只有任务表一份)
    auto ticket = std::make_shared<AsyncResultTicket>(host->ioCtx()->get_executor());
    // 挂起期间协程帧持管理器强引用 (manager): 管理器随容器释放时仍能安全走到结束
    // (等待登记本身只存 weak_ptr, 不会让管理器反过来依赖本协程)
    {
        std::lock_guard<std::mutex> lock(manager->mutex_);
        auto                        it = manager->entries_.find(asyncId);
        if (it == manager->entries_.end() || isTerminalState(it->second.state)) {
            // 已经结束: 调用方直接去读任务表
            co_return WaitOutcome::AlreadyTerminal;
        }
        it->second.internal.waiters.push_back(ticket);
        // 受检任务模块: 登记等待者 (结果只交给等待方)
        if constexpr (verify::kRuntimeChecks) {
            const auto waiterCode
                = manager->taskModule_.register_waiter(it->second.internal.taskId);
            verify::checkf(
                verify::CheckLevel::Low,
                "task model registerWaiter",
                waiterCode,
                "id={}",
                it->second.internal.taskId
            );
            if (waiterCode == verify::Code::Ok) {
                // 中等核对: 登记之后模型记录里「有等待者」
                const auto* rec = manager->taskModule_.find(it->second.internal.taskId);
                if (rec == nullptr || !rec->hasWaiter) {
                    verify::reportMismatch(
                        verify::CheckLevel::Medium,
                        "task model record",
                        fmt::format("id={} at registerWaiter", it->second.internal.taskId),
                        fmt::format("hasWaiter model={}", rec != nullptr && rec->hasWaiter)
                    );
                }
            }
        }
    }

    /// 离开时摘掉等待登记 (已终态时已被管理器取走, 摘不到也没关系)
    /// - 守卫只存弱引用: 即便管理器已释放也不会解引用失效对象
    struct WaiterGuard {
        std::weak_ptr<AsyncWorkManager>    self;
        std::string                        asyncId;
        std::shared_ptr<AsyncResultTicket> ticket;
        ~WaiterGuard() {
            if (auto mgr = self.lock()) {
                mgr->removeWaiter(asyncId, ticket);
            }
        }
    } guard{manager, std::string{asyncId}, ticket};

    const auto deadline = timeoutMs > 0 ? steadyNowMs() + timeoutMs : int64_t{0};
    while (true) {
        if (ticket->ready.load(std::memory_order_acquire)) {
            co_return WaitOutcome::Filled;
        }
        if (token && token->is_cancelled()) {
            co_return WaitOutcome::Canceled;
        }
        const auto now = steadyNowMs();
        if (deadline > 0 && now >= deadline) {
            co_return WaitOutcome::TimedOut;
        }
        // 分片等待: 取消令牌只有轮询接口 (没有回调), 分片让取消最多晚一片被看到;
        // 任务真正结束时等待登记会立刻叫醒, 所以这只是一次上限
        int64_t slice = kTicketSliceMs;
        if (deadline > 0) {
            slice = std::min<int64_t>(slice, deadline - now);
        }
        co_await ticket->wake->wait(std::chrono::milliseconds{std::max<int64_t>(1, slice)});
    }
}

void AsyncWorkManager::removeWaiter(
    std::string_view                   asyncId,
    const std::shared_ptr<AsyncResultTicket>& ticket
) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto                        it = entries_.find(asyncId);
    if (it == entries_.end()) {
        return;
    }
    auto& waiters = it->second.internal.waiters;
    waiters.erase(
        std::remove_if(
            waiters.begin(),
            waiters.end(),
            [&](const auto& weak) { return weak.lock() == ticket; }
        ),
        waiters.end()
    );
}

utilxx_base::Json AsyncWorkManager::listJson(
    std::string_view creatorAgentId,
    std::string_view creatorSessionId,
    bool             includeFinished,
    size_t           limit
) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // 先过滤, 再按提交序号倒序取最新的若干条, 拿到后按提交顺序输出 (先提交的在前)
    // - 不能靠 map 的字符串序遍历: `async-10` 会排在 `async-9` 前面,
    //   先截断会把真正新提交的任务裁掉
    std::vector<const AsyncWorkEntry*> hits;
    hits.reserve(entries_.size());
    for (const auto& [id, e] : entries_) {
        if (!creatorAgentId.empty() && e.creatorAgentId != creatorAgentId) {
            continue;
        }
        if (!creatorSessionId.empty() && e.creatorSessionId != creatorSessionId) {
            continue;
        }
        const bool finished = e.state == AsyncWorkState::Finished
                              || e.state == AsyncWorkState::Failed
                              || e.state == AsyncWorkState::Canceled;
        if (!includeFinished && finished) {
            continue;
        }
        hits.push_back(&e);
    }
    std::sort(hits.begin(), hits.end(), [](const AsyncWorkEntry* a, const AsyncWorkEntry* b) {
        return a->seq > b->seq;
    });
    if (limit > 0 && hits.size() > limit) {
        hits.resize(limit);
    }
    // 输出按提交顺序 (先提交的在前): 与旧版的列表顺序一致, 调用方按时间读
    std::sort(hits.begin(), hits.end(), [](const AsyncWorkEntry* a, const AsyncWorkEntry* b) {
        return a->seq < b->seq;
    });
    const auto now = steadyNowMs();
    auto       arr = utilxx_base::Json::array();
    for (const auto* entryPtr : hits) {
        const auto& e = *entryPtr;
        // 排队位置: 同一队列里在它前面的条数 (给模型看"还要等几个")
        int64_t ahead = 0;
        if (e.state == AsyncWorkState::Queued) {
            if (auto qit = queues_.find(e.queueKey); qit != queues_.end()) {
                for (const auto& queuedId : qit->second) {
                    if (queuedId == e.asyncId) {
                        break;
                    }
                    ++ahead;
                }
            }
        }
        arr.push_back(asyncWorkListEntryToJson(e, ahead, now));
    }
    return arr;
}

size_t AsyncWorkManager::runningCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t                      n = 0;
    for (const auto& [id, entry] : entries_) {
        if (entry.state == AsyncWorkState::Running) {
            ++n;
        }
    }
    return n;
}

size_t AsyncWorkManager::queuedCount(std::string_view queueKey) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queueKey.empty()) {
        auto it = queues_.find(queueKey);
        return it == queues_.end() ? 0 : it->second.size();
    }
    size_t n = 0;
    for (const auto& [key, q] : queues_) {
        n += q.size();
    }
    return n;
}

size_t AsyncWorkManager::shutdown(std::string_view reason) {
    XX_LOGI("[async_work] shutdown: {}", reason);
    return cancelByCreator(nullptr);
}

} // namespace agent
} // namespace agentxx
