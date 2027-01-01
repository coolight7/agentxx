/// agentxx_planning —— client 侧入口 (Plan 工具行渲染、消息装饰与 Info 栏段落)
#include "planning_common.h"
#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "utilxx_base/json.h"
#include <cstring>
#include <fmt/ranges.h>
#include <memory>
#include <string>
#include <vector>

using namespace agentxx_planning_plugin;
using namespace agentxx::plugin;

/// =====================================================================
/// client 侧入口 (agentxx_client_plugin_create) —— Plan 渲染 (原 TUI 硬编码的
/// 消息列表特化 + Info 侧边栏段落全部拆分至本插件, TUI 无任何 plan 概念)
///
/// - 工具消息渲染 (两条路径内容同源, 见 buildPlanDecorParts):
///   ① 工具行内容 (`agentxx.client.tool` 上的声明项 + 内容, 按工具名): 显示名在声明项
///      里定下, 生成函数给出折叠头 (todos 摘要) 与展开体 (状态图 + 待办 + 备忘)。
///      历史回溯路径走这里 —— 重启恢复/重连/切换会话后, 工具消息由 Sync 回放,
///      没有 update_tool_decor 推送, 依赖这份内容才能特化渲染
///   ② 运行时装饰 (update_tool_decor): 订阅 EVENT_DELTA, 工具行插入/更新时
///      推送装饰 (显示名 + 折叠内容 + 展开体 items)
/// - Info 栏段落 "Plan" (插槽 `info` 上的内容, 在 client start 事务里注册):
///   EVENT_PLUGIN_DATA planning 事件驱动, 展示最近一次规划概览;
///   client_attached 重发快照自愈
/// - 广播 `client.session_switch` → 清理装饰与段落
/// =====================================================================

/// client 侧每实例上下文 (多实例约定: 状态挂本实例, 回调经 ud 恢复)
///
/// 继承 [agentxx::plugin::ClientPluginBase]: 表调用一律经它的异步入口/提交即返回入口,
/// 插件执行线程上不等 client io 线程。
struct ClientCtx : agentxx::plugin::ClientPluginBase {
    /// "agentxx.client.ui" 展示接口表 (Info 段落/工具装饰/action/overlay;
    /// CLI 等不支持时成员 NULL 降级: planning 仍推送内容, 只是按钮不可点)
    const AgentxxClientUiInterface* ui = nullptr;
    std::string                 last_plan_json;    ///< 最近一次规划内容缓存 (Info 段落)
    /// Info 栏段落 "Plan" (插槽 `info` 上的内容; 主程序不支持时保持 NULL)
    std::shared_ptr<agentxx::plugin::Content> section;
    /// 通用交互动作控制器 (action_id → handler; dispatch 经 ud 恢复本实例)
    agentxx::plugin::kit::ActionController actions;
    /// 工具行句柄 (生成函数的状态; 重新注册时旧的留在这里:
    /// 已投递的生成回调还会读它, 实例销毁才释放)
    std::vector<std::shared_ptr<agentxx::plugin::ToolRow>> toolRows;
};

/// planning 状态图动作 id (Info 段/decor 按钮共用; bind 一次永久生效)
constexpr const char* kActionOpenGraph = "planning.open_graph";

/// client 侧守卫日志闭包工厂
static auto clientGuardLogger(ClientCtx* ctx) noexcept {
    return [ctx](const char* msg) noexcept {
        if (ctx && ctx->host && ctx->iface.log && ctx->iface.log->log) {
            auto sv = agentxx::plugin::PluginStringView::from(msg, std::strlen(msg));
            ctx->iface.log->log(ctx->host, 4, &sv);
        }
    };
}

namespace {

constexpr const char* kSectionId   = "agentxx_planning.plan";
constexpr const char* kDisplayName = "Plan";

/// todo 状态 → 图标 (与历史 TUI 渲染一致)
std::string_view todoIcon(std::string_view state) {
    if (state == "in_progress") {
        return "[~]";
    }
    if (state == "completed") {
        return "[#]";
    }
    if (state == "failed") {
        return "[!]";
    }
    return "[ ]";
}

/// todo 状态 → 文本 color (title=已完成的强调色 / 空=进行中普通色 / hint=其余减淡)
/// - color 取值见界面描述层 schema (`pluginxx::ui`): normal/hint/accent/title/…
std::string_view todoColor(std::string_view state) {
    if (state == "completed") {
        return "title";
    }
    if (state == "in_progress") {
        return "";
    }
    return "hint";
}

} // namespace

/// 折叠头一行摘要: todos 格式化为 "[~] a; [ ] b" (与历史 TUI 预览一致)
static std::string buildTodosSummary(const utilxx_base::Json& plan) {
    std::string summary;
    if (!plan.contains("todos") || !plan["todos"].is_array()) {
        return summary;
    }
    for (const auto& td : plan["todos"]) {
        std::string item;
        if (td.is_object()) {
            const auto state   = td.value("state", std::string{});
            const auto content = td.value("content", std::string{});
            if (content.empty()) {
                continue;
            }
            item = fmt::format("{} {}", todoIcon(state), content);
        } else if (td.is_string()) {
            item = td.get<std::string>();
        }
        if (item.empty()) {
            continue;
        }
        if (!summary.empty()) {
            summary += "; ";
        }
        summary += item;
    }
    return summary;
}

/// 追加 Todo 列表与 Note 备忘 items (消息装饰/类型级渲染器/Info 段落共用,
/// 避免多处渲染不一致; 调用方见 [buildPlanItems])
/// - 组件项用描述层与 kit 拼接: 文本行是 Text (color 空 = 普通文本色)
static void appendTodoAndNoteItems(
    const utilxx_base::Json& plan, std::vector<pluginxx::ui::ItemPtr>& items
) {
    auto pushText = [&](const std::string& text, std::string color = {}) {
        utilxx_base::Json params;
        params["text"] = text;
        if (!color.empty()) {
            params["color"] = std::move(color);
        }
        items.push_back(agentxx::ui::kit::text(params));
    };

    // ---- Todo: 待办列表 ----
    const bool hasTodos
        = plan.contains("todos") && plan["todos"].is_array() && !plan["todos"].empty();
    if (hasTodos) {
        pushText("|- Todo");
        for (const auto& td : plan["todos"]) {
            if (td.is_object()) {
                const auto state   = td.value("state", std::string{});
                const auto content = td.value("content", std::string{});
                if (!content.empty()) {
                    pushText(
                        fmt::format("{} {}", todoIcon(state), content),
                        std::string{todoColor(state)}
                    );
                }
            } else if (td.is_string()) {
                pushText(fmt::format("[ ] {}", td.get<std::string>()), "hint");
            }
        }
    }

    // ---- Note: 备忘 (与 Todo 分区独立渲染, 避免交错) ----
    if (plan.contains("notes")) {
        const auto& nv = plan["notes"];
        if (nv.is_string()) {
            pushText("|- Note");
            pushText(nv.get<std::string>(), "hint");
        }
    }
}

/// 规划 JSON → 展开体 items 数组 (Graph / Todo / Note 三段式, 参考剥离前的
/// TUI appendPlanToolBody + Info 侧边栏 Plan 渲染)
/// - 组件项经描述层与 kit 拼接 (构建器 + kit, 不手写 JSON 字符串)
/// - `graphAsButton` false: 内联状态图 (Diagram 组件;
///   工具消息展开体, 状态图随消息一起渲染)
/// - `graphAsButton` true: "|- " 前缀 + 可点 Graph 按钮 (Info 段落, 点击经
///   dispatch 动作 planning.open_graph 弹窗; owner_id 由主程序生成)。
///   前缀与按钮是**相邻两项**: 客户端把相邻的 Text + Button 渲染成同一行
///   (按钮紧跟文本之后, 见 [renderItems] 的合并说明)
/// - plan 显式带 items 数组时直接原样转发 (read 模式占位提示等自定义内容)
static utilxx_base::Json buildPlanItems(const utilxx_base::Json& plan, bool graphAsButton) {
    if (plan.contains("items") && plan["items"].is_array()) {
        return plan["items"];
    }
    std::vector<pluginxx::ui::ItemPtr> items;

    // ---- Graph: 状态图 ----
    const auto roadmap = plan.value("roadmap", std::string{});
    if (!roadmap.empty()) {
        if (graphAsButton) {
            pluginxx::ui::Action action;
            action.kind = pluginxx::ui::Action::Kind::Call;
            action.name = kActionOpenGraph;

            // 前缀与按钮做成相邻两项: 由客户端合并到同一行 (按钮紧跟文本之后)。
            // 不要用 Row 表达"前缀 + 按钮": Row 里没声明 flex 的列会分走剩余宽度,
            // 按钮会被推到整行右侧, 按钮底色还会被拉长到该列的右边缘
            pluginxx::ui::ItemPtr prefix = pluginxx::ui::build::text("|- ");
            items.push_back(std::move(prefix));
            items.push_back(agentxx::ui::kit::button({
                {"label",  "Graph"                         },
                {"action", pluginxx::ui::dumpAction(action)}
            }));
        } else {
            // 状态图是客户端专属块 `agentxx.Diagram`，mermaid 源码写在 client 字段里
            pluginxx::ui::ItemPtr diagram = pluginxx::ui::build::node("agentxx.Diagram");
            if (auto* client = pluginxx::ui::as<pluginxx::ui::ClientItem>(*diagram)) {
                client->setClientString("mermaid", roadmap);
            }
            items.push_back(std::move(diagram));
        }
    }

    // ---- Todo & Note 渲染 ----
    appendTodoAndNoteItems(plan, items);

    return pluginxx::ui::dumpBlocks(items);
}

/// read 模式结果尚未返回时的占位内容 (展开体一行提示; 结果到达后渲染器/
/// 装饰按新的输入特征重新计算)
static utilxx_base::Json makeReadingPlaceholderPlan() {
    utilxx_base::Json plan = utilxx_base::Json::object();
    std::vector<pluginxx::ui::ItemPtr> items;
    items.push_back(agentxx::ui::kit::hint({{"text", "Reading saved planning..."}}));
    plan["items"] = pluginxx::ui::dumpBlocks(items);
    return plan;
}

/// 工具消息渲染三要素 (折叠头显示名/摘要 + 展开体 items)
struct PlanDecorParts {
    std::string       displayName = kDisplayName;
    std::string       summary;
    utilxx_base::Json items = utilxx_base::Json::array();
};

/// 规划 JSON → 渲染三要素 (实时装饰推送与类型级渲染器共用, 保证两条路径内容一致)
static PlanDecorParts buildPlanDecorParts(const utilxx_base::Json& plan) {
    PlanDecorParts parts;
    parts.summary = buildTodosSummary(plan);
    parts.items   = buildPlanItems(plan, /*graphAsButton=*/false);
    return parts;
}

/// 工具调用参数/结果 → 规划 JSON (实时装饰推送与类型级渲染器共用同一解析):
/// - `mode=write`: 规划内容即参数本体 (roadmap/todos/notes)
/// - `mode=read`:  规划内容即工具结果 (调用时保存的规划 JSON dump);
///   结果未返回时置 `readPlaceholder=true` (调用方使用 [makeReadingPlaceholderPlan])
/// - return: 参数/结果无法解析为对象时返回 false (调用方按通用渲染降级)
static bool planFromToolCall(
    std::string_view   argsJson,
    std::string_view   resultText,
    utilxx_base::Json& plan,
    bool&              readPlaceholder
) {
    readPlaceholder = false;
    utilxx_base::Json args;
    try {
        args = argsJson.empty() ? utilxx_base::Json::object() : utilxx_base::Json::parse(argsJson);
    } catch (...) {
        return false;
    }
    if (!args.is_object()) {
        return false;
    }
    if (args.value("mode", std::string{}) != "read") {
        plan = std::move(args);
        return true;
    }
    if (resultText.empty()) {
        readPlaceholder = true;
        return true;
    }
    try {
        plan = utilxx_base::Json::parse(resultText);
    } catch (...) {
        return false;
    }
    return plan.is_object();
}

/// 推送/更新工具消息装饰 (client io 线程; ui 成员判空降级)
static void
    pushToolDecorParts(ClientCtx& ctx, const std::string& toolCallId, const PlanDecorParts& parts) {
    if (!ctx.ui || !ctx.ui->update_tool_decor || !ctx.host || toolCallId.empty()) {
        return;
    }
    utilxx_base::Json decor     = utilxx_base::Json::object();
    decor["displayName"]        = parts.displayName;
    decor["summary"]            = parts.summary;
    decor["items"]              = parts.items;
    const std::string decorJson = decor.dump();

    agentxx::plugin::clientUpdateToolDecor(ctx.host, ctx.ui, toolCallId, decorJson);
}

/// 按规划 JSON 推送装饰 (实时路径; 内容与类型级渲染器同源)
static void
    pushToolDecor(ClientCtx& ctx, const std::string& toolCallId, const utilxx_base::Json& plan) {
    pushToolDecorParts(ctx, toolCallId, buildPlanDecorParts(plan));
}

/// 类型级工具渲染器 (按 tool_name 注册, 主程序在需要渲染 planning 工具消息时于
/// client io 线程调用; 实现无实例状态):
/// - 内容完全由消息自身 (参数/结果) 推导, 不依赖运行时事件 —— 重启恢复/重连/
///   切换会话后由 Sync 回放的历史工具消息没有 update_tool_decor 推送,
///   经本渲染器同样特化渲染 (见 [plugins.md] §9 工具特化渲染架构)
/// - write 模式取参数, read 模式取结果 (结果未返回时占位提示)
/// - 参数/结果无法解析时不给内容, 界面走默认渲染
///
/// 折叠内容与展开内容分两个薄封装 (共用 [buildPlanDecorParts]): 折叠行只算
/// todos 摘要, 状态图与待办 items 只在用户展开那一行时才算
static std::string buildPlanningCollapsedText(const agentxx::plugin::ToolRowInput& in) {
    utilxx_base::Json plan;
    bool              readPlaceholder = false;
    if (!planFromToolCall(in.argsJson, in.resultText, plan, readPlaceholder)) {
        return {};
    }
    if (readPlaceholder) {
        plan = makeReadingPlaceholderPlan();
    }
    return buildPlanDecorParts(plan).summary;
}

static utilxx_base::Json buildPlanningExpandedItems(const agentxx::plugin::ToolRowInput& in) {
    utilxx_base::Json plan;
    bool              readPlaceholder = false;
    if (!planFromToolCall(in.argsJson, in.resultText, plan, readPlaceholder)) {
        return utilxx_base::Json::array();
    }
    if (readPlaceholder) {
        plan = makeReadingPlaceholderPlan();
    }
    return buildPlanDecorParts(plan).items;
}

/// 清理本插件全部装饰 (会话切换时调用)
static void clearToolDecors(ClientCtx& ctx) {
    if (!ctx.ui || !ctx.ui->update_tool_decor || !ctx.host) {
        return;
    }
    agentxx::plugin::clientUpdateToolDecor(ctx.host, ctx.ui, {}, {});
}

/// 清空 Info 段落 (回到 "无规划" 态: 推空文档后界面不画这一段)
static void clearSection(ClientCtx& ctx) {
    ctx.last_plan_json.clear();
    if (ctx.section) {
        ctx.section->publish(R"_({"blocks":[]})_");
    }
}

/// 用最近缓存内容刷新 Info 段落 (client io 线程调用)
///
/// - Todo: title + 各 todo 行 (icon+content)
/// - Note: title + 内容
/// - 内容为空时推空文档 (界面跳过空段落, 不显示孤立标题)
static void refreshPlanSection(ClientCtx& ctx) {
    if (!ctx.section || ctx.last_plan_json.empty()) {
        return;
    }
    utilxx_base::Json plan;
    try {
        plan = utilxx_base::Json::parse(ctx.last_plan_json);
    } catch (...) {
        return;
    }
    if (!plan.is_object()) {
        return;
    }

    // 段落 blocks 与工具消息展开体同源 (同一构建函数), 仅 Graph 表现形式不同:
    // 段落用可点按钮 (点击经 action_id 派发弹窗), 消息展开体用内联状态图
    utilxx_base::Json payload = utilxx_base::Json::object();
    payload["blocks"]         = buildPlanItems(plan, /*graphAsButton=*/true);
    ctx.section->publish(payload.dump());
}

/// 规划频道 (`plugin.agentxx_planning.planning`): 对端发布的规划 JSON
/// → 更新 Info 栏段落 (频道值就是规划 JSON 本身, 不再包 `{topic,data}`)
static void PLUGINXX_CALL on_client_plan(const PluginxxStringView* payload_json, void* ud) {
    auto* ctxRaw = static_cast<ClientCtx*>(ud);
    agentxx::plugin::guardCallVoid(clientGuardLogger(ctxRaw), [&] {
        auto* ctx = static_cast<ClientCtx*>(ud);
        if (!ctx || !ctx->host || agentxx::plugin::PluginStringView::empty(payload_json)) {
            return;
        }
        ctx->last_plan_json.assign(payload_json->data, static_cast<size_t>(payload_json->size));
        refreshPlanSection(*ctx);
    });
}

/// 流式增量频道 (`agentxx.client.delta`): planning 工具行的插入/更新 → 工具消息装饰
/// (实时调用路径; 历史回溯由类型级渲染器覆盖, 见 buildPlanningToolRender)
/// - insert_message (工具行未完成): 推送装饰 —— write 推完整内容
///   (折叠头 Plan · todos 摘要 + 展开体 状态图/todos/notes), read 推占位
/// - update_message (工具行已完成): 用行上的结果重建装饰 (read 展示已保存规划)
static void PLUGINXX_CALL on_client_delta(const PluginxxStringView* payload_json, void* ud) {
    auto* ctxRaw = static_cast<ClientCtx*>(ud);
    agentxx::plugin::guardCallVoid(clientGuardLogger(ctxRaw), [&] {
        auto* ctx = static_cast<ClientCtx*>(ud);
        if (!ctx || !ctx->host || !ctx->ui || !ctx->ui->update_tool_decor) {
            return;
        }
        if (agentxx::plugin::PluginStringView::empty(payload_json)) {
            return;
        }
        const std::string_view raw{payload_json->data, static_cast<size_t>(payload_json->size)};
        utilxx_base::Json      d;
        try {
            d = utilxx_base::Json::parse(raw);
        } catch (...) {
            return;
        }
        if (!d.is_object()) {
            return;
        }
        const auto type = d.value("type", std::string{});
        if (type != "insert_message" && type != "update_message") {
            return;
        }
        if (!d.contains("message") || !d["message"].is_object()) {
            return;
        }
        const auto& msg = d["message"];
        // 工具行 = role=tool 且带 tool 数据 (成败/参数/结果都在行上)
        if (msg.value("role", std::string{}) != "tool" || !msg.contains("tool")
            || !msg["tool"].is_object()) {
            return;
        }
        const auto& tool = msg["tool"];
        if (tool.value("tool_name", std::string{}) != "agentxx_planning") {
            return;
        }
        const auto callId   = tool.value("tool_call_id", std::string{});
        const auto argsStr  = msg.value("text", std::string{});
        const bool finished = tool.value("tool_finished", false);

        utilxx_base::Json plan;
        bool              readPlaceholder = false;
        const auto resultText = finished ? tool.value("tool_result", std::string{}) : std::string{};
        if (!planFromToolCall(argsStr, resultText, plan, readPlaceholder)) {
            return;
        }
        if (!finished) {
            pushToolDecor(*ctx, callId, readPlaceholder ? makeReadingPlaceholderPlan() : plan);
            return;
        }
        // 工具完成: read 结果非法时保持插入时的占位装饰 (不覆盖为空内容)
        if (!readPlaceholder) {
            pushToolDecor(*ctx, callId, plan);
        }
    });
}

/// 会话切换频道 (`agentxx.client.session_switch`): 清理装饰与段落 (新会话尚未有规划)
static void PLUGINXX_CALL
    on_client_session_switch(const PluginxxStringView* payload_json, void* ud) {
    (void)payload_json;
    auto* ctxRaw = static_cast<ClientCtx*>(ud);
    agentxx::plugin::guardCallVoid(clientGuardLogger(ctxRaw), [&] {
        auto* ctx = static_cast<ClientCtx*>(ud);
        if (!ctx) {
            return;
        }
        clearSection(*ctx);
        clearToolDecors(*ctx);
    });
}

extern "C" PLUGINXX_EXPORT int32_t PLUGINXX_CALL agentxx_client_plugin_get_info(PluginxxInfo* out) {
    return agentxx::plugin::detail::fillClientPluginInfo(
        out,
        "agentxx_planning",
        "1.2.0",
        "Plan rendering driven entirely by plugin: tool renderer (live + restored history) + "
        "message decor + sidebar overview"
    );
}

/// 注册本插件画的两处界面内容 (协程, 各要等两条表调用)
///
/// - 工具行内容 (按 tool_name 注册): 由工具参数/结果直接推导折叠内容与展开体,
///   **重启恢复/重连/切换会话后由 Sync 回放的历史工具消息同样特化渲染**
///   (这些消息没有 EVENT_DELTA 装饰推送)
/// - Info 段落内容 (插槽 `info`): 之后由 [refreshPlanSection] 推文档
///
/// 主程序无消息渲染面 (cli) 或未加载 ui 表时拿到空句柄 → 仅记日志,
/// 这两处保持主程序的默认展示, 不影响其他功能。
static asio::awaitable<void> registerPlanningUi(ClientCtx& ctx) {
    // Info 段落先注册: 规划事件到达时通常已经就绪
    if (ctx.ui) {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["title"]          = kDisplayName;
        ctx.section            = co_await agentxx::plugin::clientRegisterContentAsync(
            ctx,
            agentxx::plugin::ContentSpec{
                .slot  = "info",
                .id    = kSectionId,
                .title = kDisplayName,
                .data  = data,
            }
        );
        if (!ctx.section) {
            if (ctx.host && ctx.iface.log && ctx.iface.log->log) {
                auto warnSv = agentxx::plugin::PluginStringView::fromCstr(
                    "agentxx_planning client: register info content failed "
                    "(sidebar shows no plan)"
                );
                ctx.iface.log->log(ctx.host, 3, &warnSv);
            }
        } else {
            // 注册前收到的规划已经放在缓存里, 这里补推一次
            refreshPlanSection(ctx);
        }
    }

    auto row = co_await agentxx::plugin::clientRegisterToolRowAsync(
        ctx,
        kNamePlanning,
        kDisplayName,
        {
            .summary
            = [](const agentxx::plugin::ToolRowInput& in) {
                  return buildPlanningCollapsedText(in);
              },
            .body
            = [](const agentxx::plugin::ToolRowInput& in, utilxx_base::Json& items) {
                  auto expanded = buildPlanningExpandedItems(in);
                  if (expanded.is_array()) {
                      items = std::move(expanded);
                  }
              },
        }
    );
    if (!row) {
        if (ctx.host && ctx.iface.log && ctx.iface.log->log) {
            auto warnSv = agentxx::plugin::PluginStringView::fromCstr(
                "agentxx_planning client: register tool row failed "
                "(restored history keeps generic tool body)"
            );
            ctx.iface.log->log(ctx.host, 3, &warnSv);
        }
        co_return;
    }
    ctx.toolRows.push_back(std::move(row));
    co_return;
}

/// client 侧注册事务 (start 的实际内容): 动作绑定 + client 事件订阅。
/// 界面内容 (Info 段落 + 工具行) 是异步注册 (各要等两条表调用),
/// 由 create 那一侧另起一条协程, 见 [registerPlanningUi]。
static void planningClientSetup(ClientCtx* ctx) {
    const PluginxxHost* host = ctx->host;

    // 通用交互绑定 (方案 A fallback: target_id="" 本实例默认绑定, 一次永久生效):
    // - Info 段 / decor 按钮均以 action_id="planning.open_graph" 声明,
    //   owner_id 由主程序生成 (section_id / tool_call_id), 此处无需逐个 bind
    // - ui 缺失或 bind 为 NULL (CLI/老主程序) 时静默降级: 内容仍推送, 按钮不可点
    if (ctx->ui && ctx->ui->bind_action_handler) {
        ctx->actions.on(kActionOpenGraph, [ctxPtr = ctx](const utilxx_base::Json&) {
            auto* c = ctxPtr;
            if (!c || !c->host || !c->ui || !c->ui->open_overlay || c->last_plan_json.empty()) {
                return;
            }
            std::string roadmap;
            try {
                roadmap
                    = utilxx_base::Json::parse(c->last_plan_json).value("roadmap", std::string{});
            } catch (...) {
                return;
            }
            if (roadmap.empty()) {
                return;
            }
            AgentxxOverlaySpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(AgentxxOverlaySpec);
            spec.kind        = AGENTXX_OVERLAY_MERMAID;
            spec.title       = agentxx::plugin::PluginStringView::fromCstr("Planning Roadmap");
            spec.payload = agentxx::plugin::PluginStringView::from(roadmap.data(), roadmap.size());
            spec.options_json = agentxx::plugin::PluginStringView::fromCstr("{}");
            agentxx::plugin::clientOpenOverlay(c->host, c->ui, &spec);
        });
        if (!agentxx::plugin::clientBindAction(
                host,
                ctx->ui,
                {},
                &agentxx::plugin::kit::ActionController::dispatch,
                &ctx->actions
            )) {
            auto warnSv = agentxx::plugin::PluginStringView::fromCstr(
                "agentxx_planning client: bind open_graph failed (buttons static)"
            );
            if (ctx->iface.log && ctx->iface.log->log) {
                ctx->iface.log->log(host, 3, &warnSv);
            }
        }
    }

    // 频道订阅 (卸载时主程序自动退订); broadcasts/ui 缺失时仅失去渲染能力,
    // 不阻塞加载 (CLI 等精简主程序场景)
    auto subWarn = [ctxPtr = ctx](const char* what) {
        if (ctxPtr && ctxPtr->host && ctxPtr->iface.log && ctxPtr->iface.log->log) {
            auto sv = agentxx::plugin::PluginStringView::from(what, std::strlen(what));
            ctxPtr->iface.log->log(ctxPtr->host, 3, &sv);
        }
    };
    if (ctx->iface.broadcasts && ctx->iface.broadcasts->subscribe_broadcast) {
        if (!agentxx::plugin::subscribePluginBroadcastNoWait(host, ctx->iface.broadcasts,
                nullptr,
                agentxx::plugin::broadcasts::ClientDelta,
                on_client_delta,
                ctx
            )) {
            subWarn("agentxx_planning client: subscribe `client.delta` failed");
        }
        if (!agentxx::plugin::subscribePluginBroadcastNoWait(host, ctx->iface.broadcasts,
                nullptr,
                "plugin.agentxx_planning.planning",
                on_client_plan,
                ctx
            )) {
            subWarn("agentxx_planning client: subscribe planning topic failed");
        }
        if (!agentxx::plugin::subscribePluginBroadcastNoWait(host, ctx->iface.broadcasts,
                nullptr,
                agentxx::plugin::broadcasts::ClientSessionSwitch,
                on_client_session_switch,
                ctx
            )) {
            subWarn("agentxx_planning client: subscribe `client.session_switch` failed");
        }
    }

    if (ctx->iface.log && ctx->iface.log->log) {
        auto loadedSv
            = agentxx::plugin::PluginStringView::fromCstr("agentxx_planning client plugin loaded");
        ctx->iface.log->log(host, 2, &loadedSv);
    }
    return;
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL agentxx_client_plugin_create(
    const PluginxxHost*           host,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::createCtxEntry<ClientCtx>(
        host,
        plugin_ctx,
        notify,
        err,
        "agentxx_planning",
        [](ClientCtx& ctx) -> std::string {
            ctx.ui = ctx.iface.clientUi;
            return {};
        },
        [](ClientCtx& c, const PluginxxOperatorNotify* n, PluginxxString* /*e*/) {
            planningClientSetup(&c);
            if (!n || !n->done) {
                return;
            }
            auto later = agentxx::plugin::finishLater(n);
            if (!c.iface.tasks || !c.iface.tasks->register_task) {
                // 没有后台任务表: 工具行保持主程序的默认展示
                later.ok();
                return;
            }
            c.spawn([later](ClientCtx& inst, pluginxx::OpCtl&) -> asio::awaitable<void> {
                co_await registerPlanningUi(inst);
                later.ok();
                co_return;
            });
        }
    );
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL
    agentxx_client_plugin_stop(void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // UI 注册与订阅由主程序在 stop 后统一撤销。
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL agentxx_client_plugin_destroy(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::detail::destroyCtxEntry<ClientCtx>(
        plugin_ctx,
        notify,
        err,
        [](ClientCtx* ctx) {
        if (!ctx || !ctx->host) {
            delete ctx;
            return;
        }
        // 主动反注册段落 (装饰由主程序卸载路径自动移除; 成员判空遵循扩展表约定)
        clearSection(*ctx);
        if (ctx->iface.log && ctx->iface.log->log) {
            auto unloadedSv = agentxx::plugin::PluginStringView::fromCstr(
                "agentxx_planning client plugin unloaded"
            );
            ctx->iface.log->log(ctx->host, 2, &unloadedSv);
        }
        delete ctx;
        }
    );
}
