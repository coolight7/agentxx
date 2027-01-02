/// agentxx_planning —— agent 侧入口 (工具注册、规划持久化与事件订阅)
#include "planning_common.h"
#include "utilxx_base/json.h"
#include <fmt/ranges.h>
#include <stdexcept>
#include <string>

using namespace agentxx_planning_plugin;
using namespace agentxx::plugin;

namespace {

/// 连续相同调用重复检查: 达阈值时由主程序询问用户确认后再继续
/// (见 [XXToolBase::repeatCallCheck] 与 AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK)
constexpr int32_t kRepeatCheck = AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK;

constexpr std::string_view kDepictPlanning =
    R"_(Two-level task planning tool for complex multi-step work sessions.

=== Modes (`mode`, required) ===
- `write`: Save/update the planning content (requires `roadmap`; optional
  `todos`/`notes`). The plan is applied to the session context and persisted,
  so a later `read` can retrieve it even after context compaction.
- `read`: Return the planning content previously saved in this session
  (by an earlier `write`). No other arguments needed.

=== Strategic Layer: `roadmap` (write, required) ===
A Mermaid stateDiagram-v2 capturing the OVERALL workflow — the big picture.
This is your roadmap: major phases, dependencies, error recovery paths, and the
start-to-finish flow. Update this diagram whenever the plan changes (new tasks,
completed phases, dead ends). After execution is completed, make an overall summary.

State diagram conventions:
- Use `[*]` for start/end pseudo-states
- Name state nodes like `phase_N_description` (e.g. `phase_1_search_codebase`)
- Status transitions: pending → in_progress → completed | failed
- Show branching: what happens on success vs failure
- Replace the entire diagram each call

=== Tactical Layer: `todos` (write, optional) ===
A short list of IMMEDIATE and NEXT-STEP tasks only. Do NOT list every state
from the diagram — only the tasks you are actively working on or about to start.

=== MEMO Layer: `notes` (write, optional) ===
Record any important information, tips, reminders, or identity/role-playing prompts.

Example for a "fix a bug" workflow:
- mode: write
- roadmap:
```mermaid
stateDiagram-v2
    [*] --> 1_reproduce_bug
    1_reproduce_bug --> 1_in_progress: start
    1_in_progress --> 1_completed: reproduced
    1_in_progress --> 1_failed: cannot reproduce
    1_completed --> 2_locate_root_cause
    2_locate_root_cause --> 2_in_progress: analyze
    2_in_progress --> 2_completed: found cause
    2_completed --> 3_implement_fix
    3_implement_fix --> 3_in_progress: coding
    3_in_progress --> 3_completed: fix works
    3_completed --> [*]
```
- todos (only current + next):
[
  {"state":"in_progress", "content":"Reproduce the crash with provided stack trace"},
  {"state":"pending", "content":"Locate root cause by tracing the null pointer source"}
]
- notes:
    - Follow user code style guide.
    - Add unit tests after change.
)_";

constexpr std::string_view kSystemPlanningPrompt = R"_(
## Planning

You have access to the `agentxx_planning` tool to manage and plan complex objectives.
Use this tool for multi-step tasks to ensure you track each necessary step.
It helps break down large objectives into smaller, manageable steps.

- Mark todos as completed as soon as you finish a step. Do NOT batch completions.
- For simple objectives (few steps), skip planning and execute directly.
- Planning costs tokens — use it only for complex, many-step problems.

### Important Notes

- Call with `mode="write"` to save/update the planning content (provide `roadmap`,
  optional `todos`/`notes`); call with `mode="read"` to retrieve the planning
  content previously saved in this session (e.g. after context compaction).
- Never call `agentxx_planning` multiple times in parallel.
- Revise the plan as new information emerges. Remove irrelevant tasks, add newly discovered ones.

### Finishing a Task

When all work is done, write your final answer in the message AFTER your last `agentxx_planning` call — not in the same turn.
Start the final message with the substantive content the user asked for (data, computation, summary, or analysis).
The user wants the result, not confirmation that the work is done.
)_";

constexpr std::string_view kArgModeDesc = R"_(Operation mode:
`write`: Save/update the planning content (requires `roadmap`; optional `todos`/`notes`).
`read`: Return the planning content previously saved in this session (no other arguments).)_";

constexpr std::string_view kArgRoadmapDesc =
    R"_((write only) STRATEGIC LAYER: Mermaid stateDiagram-v2 of the overall workflow.
Include ALL phases even if not yet started. Each phase gets state nodes for its
statuses (pending/in_progress/completed/failed) with transitions showing
dependencies and error recovery paths. Use `[*]` for start/end.
Replace the entire diagram each call.)_";

constexpr std::string_view kArgTodosDesc = R"_((write only) TACTICAL LAYER: Near-term task items.
Focus on what you are actively doing NOW and what comes NEXT.
Do NOT list all phases from the diagram — only immediate execution items.
Each item: `state` is one of `pending` / `in_progress` / `completed` / `failed`, `content` is the task description.)_";

constexpr std::string_view kArgNotesDesc = R"_((write only) MEMO LAYER: Any additional notes.
Use this to record important information, tips, reminders, or identity/role-playing prompts.)_";

/// 本插件的数据目录 (`{data_dir}/plugins/data/agentxx_planning/`)
/// - 经 SDK 的 `dataDirAsync()` 取 (主程序加载时就建好; 没配 data_dir 时为空串)
/// - **协程形态**: 插件执行线程上不能同步等表; 结果写进 `ctx.dataDir` 缓存,
///   之后的回调 (工具/事件) 不再调表
asio::awaitable<void> resolveDataDirAsync(PluginCtx& ctx) {
    ctx.dataDir = co_await ctx.dataDirAsync();
    co_return;
}

/// 主程序约定事件 client_attached: 客户端接入/重连 → 重发当前会话已保存规划
/// (修复 "事件先于客户端订阅而丢失 → UI 永久空白", 见
/// [plugins.md](/docs/zh-cn/design/plugins.md) 7.3.1)
void PLUGINXX_CALL on_client_attached(const PluginxxStringView* event_json, void* ud) {
    auto* ctxRaw = static_cast<PluginCtx*>(ud);
    // C ABI 回调异常守卫 (agent io 线程派发直调)
    agentxx::plugin::guardCallVoid(
        [ctxRaw](const char* msg) noexcept {
            pluginLog(ctxRaw, 4, msg ? msg : "");
        },
        [&] {
            auto* ctx = static_cast<PluginCtx*>(ud);
            if (!ctx || !ctx->host || agentxx::plugin::PluginStringView::empty(event_json)) {
                return;
            }
            std::string sessionId;
            try {
                sessionId = utilxx_base::Json::parse(
                                std::string{event_json->data, static_cast<size_t>(event_json->size)}
                )
                                .value("sessionId", std::string{});
            } catch (...) {
                return;
            }
            const auto saved = loadPlanningFile(*ctx, sessionId);
            if (!saved.empty()) {
                publishPlanningEvent(*ctx, saved);
            }
        }
    );
}

} // namespace

/// =====================================================================
///  agent 侧入口

/// =====================================================================

extern "C" PLUGINXX_EXPORT int32_t agentxx_agent_plugin_get_info(PluginxxInfo* out) {
    return agentxx::plugin::detail::fillAgentPluginInfo(
        out,
        "agentxx_planning",
        "1.2.0",
        "Two-level task planning tool (write/read modes) + client-side Plan rendering"
    );
}

/// 挂载事务 (mount 的实际内容): prompt 贡献 + 规划工具注册 + client_attached 订阅 (**协程形态**)。
/// - `ref` 为本次挂载的 agent 引用, 提示词/工具/订阅都记在该 agent 名下
/// - 每条登记都是“提交 + `co_await`”: 提交就已经生效, 等结果只为了拿到失败原因
static asio::awaitable<void>
    planningSetup(PluginCtx* ctx, agentxx::plugin::AgentRef ref) {
    // 数据目录先读一次并缓存: 后面的工具回调与事件回调里不能再同步等表调用
    co_await resolveDataDirAsync(*ctx);
    // 注入 planning 附加提示词至主程序 (经通用 appendSystemPrompts 与 toolPrompt)
    if (ctx->iface.prompt && ctx->iface.prompt->set_prompt) {
        utilxx_base::Json j;
        j["appendSystemPrompts"]                       = utilxx_base::Json::object();
        j["appendSystemPrompts"]["plugin.planning"]     = std::string{kSystemPlanningPrompt};

        utilxx_base::Json toolPrompt           = utilxx_base::Json::object();
        utilxx_base::Json planningPrompt       = utilxx_base::Json::object();
        planningPrompt["depict"]               = std::string{kDepictPlanning};
        utilxx_base::Json args                 = utilxx_base::Json::object();
        args["mode"]                           = std::string{kArgModeDesc};
        args["roadmap"]                        = std::string{kArgRoadmapDesc};
        args["todos"]                          = std::string{kArgTodosDesc};
        args["notes"]                          = std::string{kArgNotesDesc};
        planningPrompt["args"]                 = std::move(args);
        toolPrompt[std::string{kNamePlanning}] = std::move(planningPrompt);
        j["toolPrompt"]                        = std::move(toolPrompt);

        std::string js = j.dump();
        auto        wr = co_await agentxx::plugin::setPromptJsonAsync(*ctx, ref.ptr(), js);
        if (!wr.ok()) {
            pluginLog(
                ctx,
                3,
                fmt::format(
                    "agentxx_planning: set prompts failed: {}",
                    wr.accepted() ? std::string(wr.text()) : wr.startError
                )
            );
        } else {
            pluginLog(
                ctx,
                2,
                "agentxx_planning: appendSystemPrompts[plugin.planning] & toolPrompt injected via prompt iface"
            );
        }
    }

    // 规划持久化 + 事件发布为通用接口 (不再依赖专用 planning iface)

    {
        std::string schema
            = (co_await schemaOfAsync(*ctx, kNamePlanning))
                  .enumString(
                      "mode",
                      kArgModeDesc,
                      {
                          "write",
                          "read"
        },
                      /*required=*/true
                  )
                  .string("roadmap", kArgRoadmapDesc)
                  .objectArray(
                      "todos",
                      kArgTodosDesc,
                      utilxx_base::Json{
                          {"type", "object"},
                          {"properties",
                           utilxx_base::Json{
                               {"state",
                                utilxx_base::Json{
                                    {"type", "string"},
                                    {"enum",
                                     utilxx_base::Json::array(
                                         {"pending", "in_progress", "completed", "failed"}
                                     )},
                                }},
                               {"content", utilxx_base::Json{{"type", "string"}}},
                           }},
                          {"required", utilxx_base::Json::array({"state", "content"})},
                      }
                  )
                  .string("notes", kArgNotesDesc)
                  .build();

        co_await toolAsync(
            *ctx,
            ref,
            kNamePlanning,
            kDepictPlanning,
            schema,
            agentxx::plugin::onWorkerAsync([](PluginCtx& c, std::string_view args_json, std::string_view thread_id
            ) -> std::string {
                std::string argsStr(args_json.data() ? args_json.data() : "", args_json.size());
                auto        arguments = argsStr.empty() ? utilxx_base::Json::object()
                                                        : utilxx_base::Json::parse(argsStr);

                const auto mode = arguments.value("mode", std::string{});
                if (mode != "write" && mode != "read") {
                    // 参数检查失败抛异常 (主程序统一按工具错误结果回给模型),
                    // 不再返回编码后的错误 JSON
                    throw std::invalid_argument{
                        fmt::format("Arg `mode` must be \"write\" or \"read\", got \"{}\"", mode)
                    };
                }

                if (mode == "read") {
                    const std::string tid{
                        thread_id.data() ? thread_id.data() : "",
                        thread_id.size()
                    };
                    auto saved = loadPlanningFile(c, tid);
                    if (saved.empty()) {
                        throw std::runtime_error{
                            "No saved planning in this session. Call with mode=\"write\" first."
                        };
                    }
                    try {
                        auto v = utilxx_base::Json::parse(saved);
                        return v.dump(2);
                    } catch (...) {
                        throw std::runtime_error{
                            "Saved planning is corrupted. Rewrite it with mode=\"write\"."
                        };
                    }
                }

                auto roadmap = arguments.value("roadmap", std::string{});
                if (roadmap.empty()) {
                    throw std::invalid_argument{
                        "Arg `roadmap` is empty, must provide a stateDiagram-v2 planning string "
                        "in write mode"
                    };
                }

                std::string todosJson;
                if (arguments.contains("todos") && arguments["todos"].is_array()) {
                    todosJson = arguments["todos"].dump();
                }
                std::string notes = arguments.value("notes", std::string{});

                utilxx_base::Json planStore = utilxx_base::Json::object();
                planStore["roadmap"]        = roadmap;
                if (!todosJson.empty()) {
                    try {
                        planStore["todos"] = utilxx_base::Json::parse(todosJson);
                    } catch (...) {
                        throw std::invalid_argument{"Arg `todos` is not valid JSON"};
                    }
                }
                if (!notes.empty()) {
                    planStore["notes"] = notes;
                }
                std::string planJson = planStore.dump();

                const std::string tid{thread_id.data() ? thread_id.data() : "", thread_id.size()};
                if (!savePlanningFile(c, tid, planJson)) {
                    pluginLog(
                        &c,
                        3,
                        fmt::format("agentxx_planning: persist planning failed tid={}", tid)
                    );
                    throw std::runtime_error{
                        "Failed to persist planning file (check plugin data directory)"
                    };
                }

                // 通用接口: 持久化到插件数据目录的 plans/ + 事件发布 (主程序/客户端通用处理)
                publishPlanningEvent(c, planJson);

                return "success";
            }),
            0,
            kRepeatCheck
        );
    }

    // 主程序约定事件 client_attached 订阅: 客户端接入/重连时重发当前会话快照
    if (ctx->iface.broadcasts) {
        auto subResult = co_await subscribePluginBroadcastAsync(
            *ctx,
            ref.ptr(),
            "agentxx.agent.host.client_attached",
            on_client_attached,
            ctx
        );
        if (!subResult.ok()) {
            pluginLog(
                ctx,
                3,
                fmt::format(
                    "agentxx_planning: subscribe client_attached failed (UI resnapshot disabled): {}",
                    subResult.accepted() ? std::string(subResult.text()) : subResult.startError
                )
            );
        }
    }

    co_return;
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_create(
    const PluginxxHost*           host,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::createCtxEntry<PluginCtx>(
        host,
        plugin_ctx,
        notify,
        err,
        "agentxx_planning",
        [](PluginCtx&) -> std::string { return {}; },
        [](PluginCtx&, const PluginxxOperatorNotify* n, PluginxxString*) {
            // 进程级启动: 本插件没有自管线程/定时器; 注册全在挂载阶段做
            if (n && n->done) {
                n->done(n->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
            }
        }
    );
}

extern "C" PLUGINXX_EXPORT void* PLUGINXX_CALL agentxx_agent_plugin_mount(
    void*                              plugin_ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error_out
) {
    return agentxx::plugin::guardCall(
        [](const char*) noexcept {},
        static_cast<void*>(nullptr),
        [&]() -> void* {
            auto* ctx = static_cast<PluginCtx*>(plugin_ctx);
            if (!ctx) {
                agentxx::plugin::PluginString::set(
                    nullptr,
                    error_out,
                    "planning mount: null context"
                );
                return nullptr;
            }
            if (!notify || !spec) {
                agentxx::plugin::PluginString::set(
                    ctx->host,
                    error_out,
                    "agentxx_planning mount: notify and spec required"
                );
                return nullptr;
            }
            if (!ctx->iface.tasks || !ctx->iface.tasks->register_task) {
                agentxx::plugin::PluginString::set(
                    ctx->host,
                    error_out,
                    "agentxx_planning mount: host has no pluginxx.tasks (spawn unavailable)"
                );
                return nullptr;
            }
            auto later = agentxx::plugin::finishLater(notify);
            // 注册事务交给协程: 提示词/工具/订阅逐条“提交 + co_await”, 全部生效后再放行挂载
            const agentxx::plugin::AgentRef agentRef(*spec);
            ctx->spawn([later, agentRef](PluginCtx& c, agentxx::plugin::OpCtl&) -> asio::awaitable<void> {
                try {
                    co_await planningSetup(&c, agentRef);
                    later.ok();
                } catch (const std::exception& e) {
                    later.failed(e.what());
                }
                co_return;
            });
            return later.provider();
        }
    );
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL
    agentxx_agent_plugin_unmount(void*, void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 无 per-agent 状态; 工具/提示词/订阅由主程序按挂载记录撤销
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL
    agentxx_agent_plugin_stop(void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 无自管线程/定时器; 注册记录由主程序在 stop 后统一撤销。
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_destroy(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::destroyCtxEntry<PluginCtx>(
        plugin_ctx,
        notify,
        err,
        [](PluginCtx* ctx) { delete ctx; }
    );
}
