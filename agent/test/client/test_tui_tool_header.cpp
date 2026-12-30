// TUI 特化渲染: 工具调用头部摘要 (buildToolHeaderSummary)
//
// 覆盖已知工具头部渲染为 "动词 · 参数摘要" 的场景, 以及未知工具/参数
// 解析失败回退显示原始 toolName 的降级路径:
// - filesystem 系列: list / read_text_file (含 [offset, limit] 区间) /
//   write_file / edit_text_file (含 "[+行 -行] path" diff 提示) / glob / grep
// - web_search 系列: web_search / web_fetch_url / web_fetch_url_markdown
// - 降级: 未知工具名 / 非 JSON 参数 -> 头部仍显示原始 toolName
#include "agentxx-test/client/test_tui_tool_header.h"

#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/framework/tui_state.h"
#include "agentxx-client/io/tui/tui_theme.h"
#include "agentxx-test/test_framework.h"
#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx_filesystem/agentxx_fs_plugin.h"
#include "asio/io_context.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/screen.hpp"
#include "pluginxx/runtime/runtime.h" // mgr->runtime()->ioThreadId (异步渲染中间帧夹具)
#include "utilxx_base/json.h"
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_tui_tool_header_passed = 0;
int g_tui_tool_header_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_tui_tool_header_passed
#define XX_TEST_FAILED g_tui_tool_header_failed

namespace agentxx {
namespace test {

using namespace agentxx::client;

namespace {

/// 折叠内容回调: 正文就是那一行文本 (空正文 = 不绐自定义内容)
static int32_t testCollapsedText(const PluginxxOperatorNotify* notify, const std::string& text) {
    if (!notify || !notify->done || text.empty()) {
        return 0;
    }
    const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
    return 0;
}

/// 展开内容回调: 正文 = items JSON 数组文本
static int32_t testExpandedItems(const PluginxxOperatorNotify* notify, const std::string& itemsJson) {
    if (!notify || !notify->done || itemsJson.empty()) {
        return 0;
    }
    const PluginxxStringView view{itemsJson.data(), static_cast<uint64_t>(itemsJson.size())};
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
    return 0;
}

} // namespace

namespace {

/// 工具行内容函数 (测试夹具用): 输入这次调用, 给出一行文本 / 块数组 JSON
using TestRowFn = std::function<std::string(const agentxx::plugin::ClientToolRenderInput&)>;

/// 把旧的“回调 + notify”写法包成内容函数
/// (行为与生产侧渲染一次内容等价: 当场交回的正文就是结果)
template<typename Fn>
TestRowFn textRow(Fn fn) {
    return [fn](const agentxx::plugin::ClientToolRenderInput& in) -> std::string {
        struct Capture {
            std::string text;
        } cap;
        PluginxxOperatorNotify notify{};
        notify.host_ud = &cap;
        notify.done    = [](void* ud, int32_t, const PluginxxStringView* payload) {
            auto* out = static_cast<Capture*>(ud);
            if (payload && payload->data && payload->size > 0) {
                out->text.assign(payload->data, static_cast<size_t>(payload->size));
            }
        };
        fn(nullptr, &in, &notify, nullptr);
        return cap.text;
    };
}

/// 往快照里追加一条工具行 (与生产侧同一形状: 声明项 + 内容 → 渲染表)
void addTestRow(
    const std::shared_ptr<agentxx::plugin::ClientUiRegistry>& reg,
    std::string                                               plugin,
    std::string                                               toolName,
    std::string                                               displayName,
    TestRowFn                                                 summary,
    TestRowFn                                                 body
) {
    auto binding         = std::make_shared<agentxx::plugin::ClientToolContentBinding>();
    binding->plugin      = plugin;
    binding->toolName    = toolName;
    binding->displayName = displayName;
    binding->row.summary = std::move(summary);
    binding->row.body    = std::move(body);
    reg->toolRenderers.push_back({
        .plugin      = std::move(plugin),
        .toolName    = std::move(toolName),
        .displayName = std::move(displayName),
        .binding     = std::move(binding),
    });
}

} // namespace

std::shared_ptr<agentxx::plugin::ClientUiRegistry> makeTestToolRegistry() {
    auto reg = std::make_shared<agentxx::plugin::ClientUiRegistry>();

    /// 参数 JSON → 对象 (空串/非法 JSON/非对象返回 nullopt: 回调不给内容,
    /// 界面走默认渲染)
    static auto argObject
        = [](const agentxx::plugin::ClientToolRenderInput* in) -> std::optional<utilxx_base::Json> {
        std::string_view args = in->argsJson;
        if (args.empty()) {
            return std::nullopt;
        }
        try {
            auto j = utilxx_base::Json::parse(args);
            if (!j.is_object()) {
                return std::nullopt;
            }
            return j;
        } catch (...) {
            return std::nullopt;
        }
    };

    /// 取单个字符串参数 (缺失/类型不符返回空串)
    static auto stringArg = [](const utilxx_base::Json& j, std::string_view key) -> std::string {
        return j.value(std::string{key}, std::string{});
    };

    /// 取字符串数组参数 (单字符串按单元素处理)
    static auto stringListArg
        = [](const utilxx_base::Json& j, std::string_view key) -> std::vector<std::string> {
        std::vector<std::string> out;
        const std::string        k{key};
        if (!j.contains(k)) {
            return out;
        }
        const auto& v = j[k];
        if (v.is_string()) {
            out.push_back(v.get<std::string>());
        } else if (v.is_array()) {
            for (const auto& item : v) {
                if (item.is_string()) {
                    out.push_back(item.get<std::string>());
                }
            }
        }
        return out;
    };

    // List / Write / Remove (折叠内容 = 路径)
    static auto pathCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string path = stringArg(*j, "path");
        if (!path.empty()) {
            return testCollapsedText(notify, path);
        }
        return 0;
    };
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_list", "List", textRow(pathCollapsed), nullptr);
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_write", "Write", textRow(pathCollapsed), nullptr);

    // Read (折叠内容 = "[offset, limit] path")
    static auto readCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string path = stringArg(*j, "path");
        const int64_t     off  = j->value("offset", int64_t{-1});
        const int64_t     lim  = j->value("limit", int64_t{-1});
        std::string       range;
        if (off <= 0 && lim <= 0) {
            // 无区间
        } else if (off <= 0) {
            range = fmt::format("0, {}", lim);
        } else if (lim <= 0) {
            range = fmt::format("{}, ~", off);
        } else {
            range = fmt::format("{}, {}", off, off + lim);
        }
        std::string text;
        if (!range.empty()) {
            text = "[" + range + "]";
        }
        if (!path.empty()) {
            if (!text.empty()) {
                text += ' ';
            }
            text += path;
        }
        if (!text.empty()) {
            return testCollapsedText(notify, text);
        }
        return 0;
    };
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_read", "Read", textRow(readCollapsed), nullptr);

    // Glob (折叠内容 = 文件模式, 最多列两个)
    static auto globCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const auto   files = stringListArg(*j, "file_patterns");
        std::string  joined;
        const size_t n = std::min<size_t>(files.size(), 2);
        for (size_t i = 0; i < n; ++i) {
            if (i > 0) {
                joined += ", ";
            }
            joined += files[i];
        }
        if (files.size() > 2) {
            joined += (n > 0 ? ", ..." : "...");
        }
        if (!joined.empty()) {
            return testCollapsedText(notify, joined);
        }
        return 0;
    };
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_glob", "Glob", textRow(globCollapsed), nullptr);

    // Grep (折叠内容 = '["pat"] file_patterns')
    static auto grepCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const auto textPats  = stringListArg(*j, "text_patterns");
        const auto regexPats = stringListArg(*j, "regex_patterns");
        const auto files     = stringListArg(*j, "file_patterns");

        std::vector<std::string> shown;
        for (const auto& p : textPats) {
            if (shown.size() >= 2) {
                break;
            }
            shown.push_back(p);
        }
        for (const auto& p : regexPats) {
            if (shown.size() >= 2) {
                break;
            }
            shown.push_back(p);
        }
        const size_t total = textPats.size() + regexPats.size();
        std::string  quoted;
        for (size_t i = 0; i < shown.size(); ++i) {
            if (i > 0) {
                quoted += ", ";
            }
            quoted += '"' + shown[i] + '"';
        }
        if (total > shown.size()) {
            quoted += ", ...";
        }
        std::string  joinedFiles;
        const size_t n = std::min<size_t>(files.size(), 2);
        for (size_t i = 0; i < n; ++i) {
            if (i > 0) {
                joinedFiles += ", ";
            }
            joinedFiles += files[i];
        }
        if (files.size() > 2) {
            joinedFiles += (n > 0 ? ", ..." : "...");
        }
        return testCollapsedText(notify, fmt::format("[{}] {}", quoted, joinedFiles));
        return 0;
    };
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_grep", "Grep", textRow(grepCollapsed), nullptr);

    // Edit: 折叠内容 = "[+行 -行] path"; 展开内容 = 逐段 diff items
    static auto editCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string path     = stringArg(*j, "path");
        const auto        segments = agentxx_fs_plugin::editSegmentsArg(*j);
        // 增删行数经共享 helper 计算 —— 与插件渲染器、展开体 diff 三者同源
        // (见 agentxx_fs_plugin.h 的 diffStatTextOfSegments; 各段各替换一处, 按段求和)
        const std::string diffStat = agentxx_fs_plugin::diffStatTextOfSegments(segments);
        std::string       text;
        if (!diffStat.empty()) {
            text = diffStat;
        }
        if (!path.empty()) {
            if (!text.empty()) {
                text += ' ';
            }
            text += path;
        }
        if (!text.empty()) {
            return testCollapsedText(notify, text);
        }
        return 0;
    };
    static auto editExpanded
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string path     = stringArg(*j, "path");
        const auto        segments = agentxx_fs_plugin::editSegmentsArg(*j);
        if (in->error) {
            return 0; // 失败时界面走默认展开体, 不给自定义内容
        }
        utilxx_base::Json arr          = utilxx_base::Json::array();
        bool              firstSegment = true;
        for (const auto& seg : segments) {
            if (seg.oldStr.empty() && seg.newStr.empty()) {
                continue;
            }
            if (!firstSegment) {
                arr.push_back(utilxx_base::Json{
                    {"kind", "Divider"}
                });
            }
            arr.push_back(utilxx_base::Json{
                {"kind",   "agentxx.Diff"                     },
                {"path",   firstSegment ? path : std::string{}},
                {"oldStr", seg.oldStr                         },
                {"newStr", seg.newStr                         },
            });
            firstSegment = false;
        }
        if (!arr.empty()) {
            return testExpandedItems(notify, arr.dump());
        }
        return 0;
    };
    addTestRow(reg, "agentxx_filesystem", "agentxx_filesystem_edit", "Edit", textRow(editCollapsed), textRow(editExpanded));

    // Search / Fetch / FetchMD / Bash / Windows (折叠内容 = 单个参数)
    static auto queryCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string query = stringArg(*j, "query");
        if (!query.empty()) {
            return testCollapsedText(notify, query);
        }
        return 0;
    };
    static auto urlCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string url = stringArg(*j, "url");
        if (!url.empty()) {
            return testCollapsedText(notify, url);
        }
        return 0;
    };
    static auto commandCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto j = argObject(in);
        if (!j) {
            return 0;
        }
        const std::string command = stringArg(*j, "command");
        if (!command.empty()) {
            return testCollapsedText(notify, command);
        }
        return 0;
    };
    addTestRow(reg, "agentxx_websearch", "agentxx_web_search", "Search", textRow(queryCollapsed), nullptr);
    addTestRow(reg, "agentxx_websearch", "agentxx_web_fetch", "Fetch", textRow(urlCollapsed), nullptr);
    addTestRow(reg, "agentxx_websearch", "agentxx_web_fetch_markdown", "FetchMD", textRow(urlCollapsed), nullptr);
    addTestRow(reg, "agentxx_execute_command", "agentxx_execute_bash_command", "Bash", textRow(commandCollapsed), nullptr);
    addTestRow(reg, "agentxx_execute_command", "agentxx_execute_windows_command", "Bash", textRow(commandCollapsed), nullptr);

    // Planning (镜像 agentxx_planning 插件注册的类型级渲染器):
    // 折叠内容 = todos 摘要, 展开内容 = 状态图 + todos + notes, 覆盖"重启恢复会话
    // 后历史 Tool 消息没有运行时装饰"的渲染路径
    static auto planOf
        = [](const agentxx::plugin::ClientToolRenderInput* in) -> std::optional<utilxx_base::Json> {
        auto a = argObject(in);
        if (!a) {
            return std::nullopt;
        }
        if (a->value("mode", std::string{}) != "read") {
            return a; // write: 参数即规划内容
        }
        // read: 结果即保存的规划 JSON
        std::string_view result = in->resultText;
        if (result.empty()) {
            return utilxx_base::Json::object();
        }
        try {
            auto j = utilxx_base::Json::parse(result);
            if (!j.is_object()) {
                return std::nullopt;
            }
            return j;
        } catch (...) {
            return std::nullopt;
        }
    };
    static auto planSummaryOf = [](const utilxx_base::Json& plan) -> std::string {
        std::string summary;
        if (!plan.contains("todos") || !plan["todos"].is_array()) {
            return summary;
        }
        for (const auto& td : plan["todos"]) {
            if (!td.is_object()) {
                continue;
            }
            const auto content = td.value("content", std::string{});
            if (content.empty()) {
                continue;
            }
            const auto state = td.value("state", std::string{});
            if (!summary.empty()) {
                summary += "; ";
            }
            summary += fmt::format(
                "{} {}",
                state == "completed" ? "[#]" : (state == "in_progress" ? "[~]" : "[ ]"),
                content
            );
        }
        return summary;
    };
    static auto planningCollapsed
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto plan = planOf(in);
        if (!plan) {
            return 0;
        }
        const std::string summary = planSummaryOf(*plan);
        if (!summary.empty()) {
            return testCollapsedText(notify, summary);
        }
        return 0;
    };
    static auto planningExpanded
        = [](void*,
                                       const agentxx::plugin::ClientToolRenderInput* in,
                                       const PluginxxOperatorNotify* notify,
                                       PluginxxString*) -> int32_t {
        auto plan = planOf(in);
        if (!plan) {
            return 0;
        }
        utilxx_base::Json items   = utilxx_base::Json::array();
        const auto        roadmap = plan->value("roadmap", std::string{});
        if (!roadmap.empty()) {
            utilxx_base::Json diagram;
            diagram["kind"]    = "agentxx.Diagram";
            diagram["mermaid"] = roadmap;
            items.push_back(std::move(diagram));
        }
        if (plan->contains("todos") && (*plan)["todos"].is_array() && !(*plan)["todos"].empty()) {
            utilxx_base::Json head;
            head["kind"] = "text";
            head["role"] = "normal";
            head["text"] = "|- Todo";
            items.push_back(std::move(head));
            for (const auto& td : (*plan)["todos"]) {
                if (!td.is_object() || td.value("content", std::string{}).empty()) {
                    continue;
                }
                utilxx_base::Json row;
                row["kind"] = "text";
                row["role"] = "normal";
                row["text"] = fmt::format(
                    "{} {}",
                    td.value("state", std::string{}) == "completed" ? "[#]" : "[~]",
                    td.value("content", std::string{})
                );
                items.push_back(std::move(row));
            }
        }
        if (plan->contains("notes") && (*plan)["notes"].is_string()) {
            utilxx_base::Json row;
            row["kind"] = "text";
            row["role"] = "hint";
            row["text"] = "|- Note " + (*plan)["notes"].get<std::string>();
            items.push_back(std::move(row));
        }
        if (!items.empty()) {
            return testExpandedItems(notify, items.dump());
        }
        return 0;
    };
    addTestRow(reg, "agentxx_planning", "agentxx_planning", "Plan", textRow(planningCollapsed), textRow(planningExpanded));

    // 主程序内置工具 (lib 内置实现, 没有对应插件): 主程序自身注册的渲染器
    // - 见 agentxx/plugin/client/builtin_tool_renderers.h (只给显示名 + 折叠内容)
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_share_store", "Store", agentxx::plugin::builtinShareStoreSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_agent_run", "Agent/Run", agentxx::plugin::builtinAgentRunSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_agent_cancel", "Agent/Cancel", agentxx::plugin::builtinAgentCancelSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_agent_query", "Agent/Query", agentxx::plugin::builtinAgentQuerySummary, nullptr);
    // 后台任务族 (运行中也要有内容, 不能只剩 "正在调用工具...")
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_async_run", "AsyncRun", agentxx::plugin::builtinAsyncRunSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_async_query", "AsyncQuery", agentxx::plugin::builtinAsyncQuerySummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_async_await", "AsyncAwait", agentxx::plugin::builtinAsyncAwaitSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_async_manager", "AsyncManager", agentxx::plugin::builtinAsyncManagerSummary, nullptr);
    addTestRow(reg, std::string{agentxx::plugin::kBuiltinRendererOwner}, "agentxx_async_emit", "AsyncEmit", agentxx::plugin::builtinAsyncEmitSummary, nullptr);

    return reg;
}

namespace {

/// 夹具: 把一行当作 agent 下发的 insert_message 放进展示历史
void pushRow(TUIRenderState& st, TUIMessage row) {
    static uint64_t seq = 0;
    if (row.id.empty()) {
        row.id = fmt::format("t_th_row_{}", ++seq);
    }
    agentxx::agent::WireDelta d;
    d.type    = agentxx::agent::WireDelta::Type::InsertMessage;
    d.msgId   = row.id;
    d.message = std::make_shared<TUIMessage>(std::move(row));
    st.replica.applyDelta(d);
}

/// 终端色彩能力作用域: 构造时设为 TrueColor, 析构时恢复原值
///
/// 主题颜色 (ftxui::Color) 在构造时会按当前色彩能力降级 (真彩 → 调色板),
/// 所以必须在构造 TUITheme 之前就设好 TrueColor (见 ToolHeaderFixture 的成员顺序)
class TerminalTrueColorScope {
public:
    TerminalTrueColorScope() :
        saved_(ftxui::Terminal::ColorSupport()) {
        ftxui::Terminal::SetColorSupport(ftxui::Terminal::Color::TrueColor);
    }

    ~TerminalTrueColorScope() {
        ftxui::Terminal::SetColorSupport(saved_);
    }

    TerminalTrueColorScope(const TerminalTrueColorScope&)            = delete;
    TerminalTrueColorScope& operator=(const TerminalTrueColorScope&) = delete;

private:
    ftxui::Terminal::Color saved_;
};

/// 测试夹具: 固定视口的消息列表 (单条 Tool 消息即可完整展示头部)
struct ToolHeaderFixture {
    /// 声明在最前: 构造时先设 TrueColor, 后面的 theme = darkTheme() 才能保留 RGB 颜色值
    TerminalTrueColorScope colorScope;

    asio::io_context io;
    TUISharedState   sharedState;
    TUITheme         theme = TUITheme::darkTheme();

    TUICtx                                ctx;
    std::shared_ptr<MessageListComponent> comp;

    int width  = 120;
    int height = 16;

    ToolHeaderFixture(int w = 120, int h = 16) :
        width(w),
        height(h) {
        // 颜色断言依赖真彩色 ANSI 序列 (如 "102;204;255"); FTXUI 会按运行
        // 环境检测色彩能力, 无 COLORTERM=truecolor 时降级 256 色 (38;5;N)
        // 导致断言随环境变化 —— colorScope 已强制声明 TrueColor 支持
        sharedState.mutate([&](TUIRenderState& st) {
            st.pluginRegistry = makeTestToolRegistry();
        });
        ctx.state      = &sharedState;
        ctx.frameState = sharedState.readSnapshot();
        ctx.postRedraw = [] {};
        ctx.theme      = &theme;
        ctx.sessionId  = "s";
        ctx.remoteUrl  = "";
        comp           = std::make_shared<MessageListComponent>(ctx);
    }

    /// 追加一条 Tool 消息 (text 为工具参数 JSON, 与 server 端约定一致)
    /// - `failed`: 失败标记, 由执行层给出的终态 (ToolStatus::Failed) 映射而来
    ///   界面只按它选错误色与"失败回退通用展示"分支, 不再看结果文本前缀
    void pushTool(
        std::string name,
        std::string args,
        bool        finished   = true,
        bool        collapsed  = true,
        std::string result     = "",
        int64_t     durationMs = 0,
        bool        failed     = false
    ) {
        sharedState.mutate([&](TUIRenderState& st) {
            auto m                = std::make_shared<TUIMessage>();
            m->role               = TUIMessage::Role::Tool;
            m->tool               = TUIMessage::ToolData{};
            m->tool->toolName     = std::move(name);
            m->tool->toolCallId   = "call_1";
            m->tool->toolFinished = finished;
            m->tool->toolResult   = std::move(result);
            m->tool->status       = failed ? agentxx::util::ToolStatus::Failed
                                            : agentxx::util::ToolStatus::Ok;
            m->durationMs         = durationMs;
            // Tool 消息默认折叠展示 (与真实 TUI 流一致, 见
            // [agent_tui.cpp](/agent/client/src/io/tui/agent_tui.cpp));
            // 折叠态头部才显示 "动词 · 参数摘要" 特化渲染
            m->collapsed = collapsed;
            m->text      = std::move(args);
            pushRow(st, std::move(*m));
        });
    }

    /// 追加一条执行失败的 Tool 消息 (失败标记见
    /// [agentxx::agent::ViewMessage::ToolData::status])
    void pushFailedTool(
        std::string name,
        std::string args,
        std::string result,
        bool        collapsed = true
    ) {
        pushTool(std::move(name), std::move(args), true, collapsed, std::move(result), 0, true);
    }

    /// 把最后一条 Tool 消息置为已完成 (模拟 ToolEnd: 结果文本到达)。
    /// 工具结束时消息内容变化, 特化渲染的输入特征 (结果文本) 随之变化, 语义
    /// 缓存因此不命中 —— 用于覆盖"结果到达后的一帧"
    void finishLastTool(std::string result) {
        sharedState.mutate([&](TUIRenderState& st) {
            for (auto it = st.messages().rbegin(); it != st.messages().rend(); ++it) {
                if ((*it)->role != TUIMessage::Role::Tool || !(*it)->tool) {
                    continue;
                }
                (*it)->tool->toolFinished = true;
                (*it)->tool->toolResult   = std::move(result);
                return;
            }
        });
    }

    /// 追加一条 Think 消息 (头部为 "-/+/[Think]/预览")
    void pushThinking(std::string text, bool collapsed = true, int64_t durationMs = 0) {
        sharedState.mutate([&](TUIRenderState& st) {
            auto m        = std::make_shared<TUIMessage>();
            m->role       = TUIMessage::Role::Think;
            m->collapsed  = collapsed;
            m->durationMs = durationMs;
            m->text       = std::move(text);
            pushRow(st, std::move(*m));
        });
    }

    /// 注入工具消息装饰 (模拟 planning 插件经 update_tool_decor 推送的
    /// 语义层装饰; toolCallId 与 pushTool 的 "call_1" 对应)
    void pushDecor() {
        sharedState.mutate([&](TUIRenderState& st) {
            auto  reg         = st.pluginRegistry
                                    ? std::make_shared<agentxx::plugin::ClientUiRegistry>(*st.pluginRegistry)
                                    : std::make_shared<agentxx::plugin::ClientUiRegistry>();
            auto& d           = reg->toolDecors.emplace_back();
            d.plugin          = "agentxx_planning";
            d.toolCallId      = "call_1";
            d.title           = "Plan";
            d.summary         = "[~] reproduce issue; [ ] fix root cause; [#] write tests";
            d.items           = utilxx_base::Json::parse(R"([
                {"kind":"agentxx.Diagram","mermaid":"stateDiagram-v2\n[*] --> phase1\nphase1 --> [*]"},
                {"kind":"text","role":"title","text":"Todos:"},
                {"kind":"text","role":"normal","text":"[~] do task A"},
                {"kind":"text","role":"hint","text":"- working on A"},
                {"kind":"text","role":"title","text":"[#] done task B"},
                {"kind":"text","role":"title","text":"Notes:"},
                {"kind":"text","role":"hint","text":"my notes content"}
            ])");
            st.pluginRegistry = std::move(reg);
        });
    }

    /// 注入含可点击按钮的工具消息装饰 (真实 planning 插件经 update_tool_decor 推送)
    void pushDecorWithButton() {
        sharedState.mutate([&](TUIRenderState& st) {
            auto  reg     = st.pluginRegistry
                                ? std::make_shared<agentxx::plugin::ClientUiRegistry>(*st.pluginRegistry)
                                : std::make_shared<agentxx::plugin::ClientUiRegistry>();
            auto& d       = reg->toolDecors.emplace_back();
            d.plugin      = "agentxx_planning";
            d.toolCallId  = "call_1";
            d.title       = "Plan";
            d.summary     = "[~] reproduce issue";
            d.items       = utilxx_base::Json::parse(R"([
                {"kind":"Button","label":" Graph ","color":"accent",
                 "action":{"kind":"call","name":"planning.open_graph"}},
                {"kind":"Text","type":"title","text":"Todos:"},
                {"kind":"Text","text":"[~] do task A"}
            ])");
            // 模拟插件注册的 action 绑定 (按钮因此可点)
            agentxx::plugin::ClientActionBinding binding;
            binding.targetId = "";
            binding.plugin   = "agentxx_planning";
            binding.cb       = [](const AgentxxUiActionContext*, void*) {};
            binding.ud       = nullptr;
            reg->actionBindings.push_back(std::move(binding));
            st.pluginRegistry = std::move(reg);
        });
    }

    /// 注入含新组件 (表格/键值/计量条) 的工具消息装饰
    ///
    /// 装饰 items 与面板/Info/overlay/中断共用同一套组件 schema 与渲染实现,
    /// 该用例保护"装饰接入点同样能上屏新组件"。
    void pushDecorExtended() {
        sharedState.mutate([&](TUIRenderState& st) {
            auto  reg         = st.pluginRegistry
                                    ? std::make_shared<agentxx::plugin::ClientUiRegistry>(*st.pluginRegistry)
                                    : std::make_shared<agentxx::plugin::ClientUiRegistry>();
            auto& d           = reg->toolDecors.emplace_back();
            d.plugin          = "agentxx_codegraph";
            d.toolCallId      = "call_1";
            d.title           = "Index";
            d.summary         = "indexed 2 files";
            d.items           = utilxx_base::Json::parse(R"([
                {"kind":"Table","header":true,
                 "columns":[{"title":"Path"},{"title":"Lines","align":"end","width":48}],
                 "rows":[["main.cpp","120"],["io.cpp","42"]]},
                {"kind":"KV","pairs":[{"k":"Nodes","v":"171"}]}
            ])");
            st.pluginRegistry = std::move(reg);
        });
    }

    // ---- 异步特化渲染 (client io 线程执行 renderer) 的加载与驱动 ----

    /// client 插件管理器的 io 上下文 (仅在加载管理器后使用)
    asio::io_context                                      mgrIo;
    std::shared_ptr<agentxx::plugin::ClientPluginManager> mgr;

    /// 加载 client 插件管理器: 特化渲染改走异步语义缓存路径 (自定义 renderer
    /// 只在 client io 线程执行), 用于覆盖"结果尚未就绪"的中间帧。
    ///
    /// 与默认夹具 (不加载管理器 -> renderClientTool 走"无语义缓存"分支,
    /// renderer 在本线程同步执行) 的区别是本次要测的那条路径。
    ///
    /// 关键处理: 插件运行时的 IO 线程标识默认取绑定 executor 的线程 (= 本测试
    /// 线程), 而真机上界面线程与 client io 线程是两个线程。不把它清掉, 本线程
    /// 发出的渲染请求会被 postToIo 当作"已在 io 线程"内联执行, 中间帧根本不存在。
    /// 清掉之后请求只入队 (夹具的 io 上下文默认不驱动, 见 [drainIo])。
    void usePendingPluginManager() {
        mgr = std::make_shared<agentxx::plugin::ClientPluginManager>(mgrIo.get_executor());
        // 内置工具渲染器注册到管理器的注册表: 渲染请求由管理器在 client io 线程
        // 执行时按管理器的注册表找 renderer (真机两侧同源, 见
        // setupClientPlugins -> registerBuiltinToolRows)
        agentxx::plugin::registerBuiltinToolRows(*mgr);
        mgr->runtime()->ioThreadId.store(std::thread::id{}, std::memory_order_release);
        ctx.pluginManager = mgr;
    }

    /// 驱动一次夹具 io: 执行已入队的渲染请求 (client io 线程的那一步),
    /// 结果写入语义渲染缓存
    void drainIo() {
        mgrIo.restart();
        mgrIo.poll();
        mgrIo.restart();
    }

    /// 写入一条折叠内容条目 (用于构造"未就绪帧"的缓存状态)
    /// - 不设 inputHash (保持 0): UI 查询用真实输入特征算哈希, 因此该条目只会被
    ///   "上一份结果"查询 (lookupLatest) 取到, 不会被当作精确命中
    void pushCollapsedEntry(std::string key, std::string plugin, std::string text) {
        agentxx::plugin::ClientToolRenderEntry entry;
        entry.key     = std::move(key);
        entry.plugin  = std::move(plugin);
        entry.matched = true;
        entry.text    = std::move(text);
        mgr->toolRenderCache()->store(std::move(entry));
    }

    /// 用镜像渲染器算出一份内容并写入语义缓存 (相当于 client io 线程把请求算完)
    ///
    /// 夹具的镜像渲染器只登记在 UI 注册表快照里 —— 没有真实插件实例, 无法注册到
    /// 管理器, 管理器执行渲染请求时找不到它们。所以这里用同一份回调在测试线程算出
    /// 内容再写入缓存, 验证"内容算出的那一帧上屏"的可见效果。
    /// - 条目不带输入特征 (inputHash = 0), 由 UI 的"沿用上一份内容"查询取到
    /// - `args`/`result` 要与消息上的参数/结果一致 (渲染器按它们推导内容)
    /// - `expanded` = true 算展开内容 (items), 否则算折叠内容 (一行文本)
    void resolveFromRegistry(
        std::string_view toolName,
        std::string      args,
        std::string      result,
        bool             finished,
        bool             expanded = false,
        bool             failed   = false
    ) {
        auto                                  reg            = makeTestToolRegistry();
        const bool                            wantCollapsed  = !expanded;
        agentxx::plugin::ClientToolRenderReg* hit            = nullptr;
        const auto                            usable         = [wantCollapsed](const auto& r) {
            return r.binding != nullptr
                   && (wantCollapsed ? r.binding->hasSummary() : r.binding->hasBody());
        };
        for (auto& r : reg->toolRenderers) {
            if (r.toolName == toolName && usable(r) && r.binding->generate != nullptr) {
                hit = &r;
                break;
            }
        }
        if (!hit) {
            for (auto& r : reg->toolRenderers) {
                if (r.toolName == toolName && usable(r)) {
                    hit = &r;
                    break;
                }
            }
        }
        if (!hit) {
            return;
        }

        const std::string callId = "call_1"; // 与 [pushTool] 一致

        agentxx::plugin::ClientToolRenderInput input;
        input.toolCallId = callId;
        input.toolName   = toolName;
        input.argsJson   = args;
        input.resultText = result;
        input.finished   = finished;
        input.error      = failed;
        input.maxWidth   = 0;
        input.summary    = wantCollapsed;

        agentxx::plugin::ClientToolRenderEntry entry;
        entry.key = agentxx::plugin::ClientToolRenderRequest::keyFor(
            callId,
            toolName,
            expanded ? agentxx::plugin::ClientToolRenderPart::Expanded
                     : agentxx::plugin::ClientToolRenderPart::Collapsed
        );
        entry.plugin = hit->plugin;
        const auto& fn = wantCollapsed ? hit->binding->row.summary : hit->binding->row.body;
        if (!fn) {
            return;
        }
        const std::string text = fn(input);
        if (wantCollapsed) {
            entry.text    = text;
            entry.matched = !entry.text.empty();
        } else if (!text.empty()) {
            try {
                entry.items = utilxx_base::Json::parse(std::string_view{text});
            } catch (...) {
            }
            entry.matched = entry.items.is_array() && !entry.items.empty();
        }
        mgr->toolRenderCache()->store(std::move(entry));
    }

    /// 剥离 ANSI 转义序列, 获取纯文本表示
    static std::string stripAnsi(std::string_view str) {
        std::string out;
        out.reserve(str.size());
        for (size_t i = 0; i < str.size(); ++i) {
            if (str[i] == '\033' && i + 1 < str.size() && str[i + 1] == '[') {
                i += 2;
                while (i < str.size() && !(str[i] >= '@' && str[i] <= '~')) {
                    ++i;
                }
                continue;
            }
            out += str[i];
        }
        return out;
    }

    /// 渲染一帧并返回屏幕文本 (含 ANSI 转义控制字符)
    std::string render() {
        ctx.frameState = sharedState.readSnapshot();
        auto el        = comp->Render();
        auto screen    = ftxui::Screen::Create(
            ftxui::Dimension::Fixed(width),
            ftxui::Dimension::Fixed(height)
        );
        ftxui::Render(screen, el);
        return screen.ToString();
    }

    /// 渲染一帧并返回纯文本 (剥离 ANSI 颜色/样式代码, 方便断言纯文本)
    std::string plainRender() {
        return stripAnsi(render());
    }
};

} // namespace

// filesystem 系列
void testTuiToolHeaderFilesystem() {
    ToolHeaderFixture f;

    // read_text_file: 完整 [offset, limit] 区间
    f.pushTool("agentxx_filesystem_read", R"({"path":"/home/a.cpp","offset":0,"limit":100})");
    XX_TEST_EXPECT_TRUE(f.render().find("Read · [0, 100] /home/a.cpp") != std::string::npos);

    // read_text_file: 无区间 (默认 -1) 不显示中括号
    f.pushTool("agentxx_filesystem_read", R"({"path":"/home/b.cpp"})");
    XX_TEST_EXPECT_TRUE(f.render().find("Read · /home/b.cpp") != std::string::npos);

    // read_text_file: 仅 limit
    f.pushTool("agentxx_filesystem_read", R"({"path":"/home/c.cpp","limit":50})");
    XX_TEST_EXPECT_TRUE(f.render().find("Read · [0, 50] /home/c.cpp") != std::string::npos);

    // read_text_file: 仅 offset
    f.pushTool("agentxx_filesystem_read", R"({"path":"/home/d.cpp","offset":10})");
    XX_TEST_EXPECT_TRUE(f.render().find("Read · [10, ~] /home/d.cpp") != std::string::npos);

    // list
    f.pushTool("agentxx_filesystem_list", R"({"path":"/home"})");
    XX_TEST_EXPECT_TRUE(f.render().find("List · /home") != std::string::npos);

    // write_file
    f.pushTool("agentxx_filesystem_write", R"({"path":"/home/out.txt","overwrite":true})");
    XX_TEST_EXPECT_TRUE(f.render().find("Write · /home/out.txt") != std::string::npos);

    // edit_text_file: 头部摘要含 "git 风格 +行 -行" 与路径 (diff 正文不受影响)
    f.pushTool("agentxx_filesystem_edit", R"({"path":"/home/e.cpp","old_str":"a","new_str":"b"})");
    XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+1 -1] /home/e.cpp") != std::string::npos);

    // glob: 单模式 / 多模式折叠为前两项 + "..."
    f.pushTool("agentxx_filesystem_glob", R"({"file_patterns":["agent/lib/**/*.cpp"]})");
    XX_TEST_EXPECT_TRUE(f.render().find("Glob · agent/lib/**/*.cpp") != std::string::npos);
    f.pushTool("agentxx_filesystem_glob", R"({"file_patterns":["a","b","c","d"]})");
    XX_TEST_EXPECT_TRUE(f.render().find("Glob · a, b, ...") != std::string::npos);
    // glob: LLM 实际下发的单字符串形态 (非数组) 同样展示检索路径
    f.pushTool("agentxx_filesystem_glob", R"({"file_patterns":"agent/test/*.cpp"})");
    XX_TEST_EXPECT_TRUE(f.render().find("Glob · agent/test/*.cpp") != std::string::npos);

    // grep: 引号包裹的匹配模式 (参数区, 中括号) + 文件模式 (主参数)
    f.pushTool(
        "agentxx_filesystem_grep",
        R"({"text_patterns":["foo"],"file_patterns":["src/**/*.h"]})"
    );
    XX_TEST_EXPECT_TRUE(f.render().find(R"(Grep · ["foo"] src/**/*.h)") != std::string::npos);
    // grep: LLM 实际下发的单字符串形态 (file/text 均为单字符串) 同样展示参数
    f.pushTool(
        "agentxx_filesystem_grep",
        R"({"text_patterns":"startDaSimServer","file_patterns":"agent/test/core/test_agent.cpp"})"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find(R"(Grep · ["startDaSimServer"] agent/test/core/test_agent.cpp)")
        != std::string::npos
    );
    f.pushTool(
        "agentxx_filesystem_grep",
        R"({"text_patterns":["a","b","c"],"file_patterns":["agent/**/*.cpp"]})"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find(R"(Grep · ["a", "b", ...] agent/**/*.cpp)") != std::string::npos
    );
    // grep: regex_patterns 单独 / 与 text_patterns 并用 (摘要合并展示)
    f.pushTool(
        "agentxx_filesystem_grep",
        R"({"regex_patterns":["line[0-9]+"],"file_patterns":["src/**/*.cpp"]})"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find(R"(Grep · ["line[0-9]+"] src/**/*.cpp)") != std::string::npos
    );
    f.pushTool(
        "agentxx_filesystem_grep",
        R"({"text_patterns":["hello"],"regex_patterns":["world"],"file_patterns":["src/**/*.txt"]})"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find(R"(Grep · ["hello", "world"] src/**/*.txt)") != std::string::npos
    );
}

// web_search 系列
void testTuiToolHeaderWeb() {
    ToolHeaderFixture f;

    f.pushTool("agentxx_web_search", R"({"query":"hello world"})");
    XX_TEST_EXPECT_TRUE(f.render().find("Search · hello world") != std::string::npos);

    f.pushTool("agentxx_web_fetch", R"({"url":"https://example.com/a"})");
    XX_TEST_EXPECT_TRUE(f.render().find("Fetch · https://example.com/a") != std::string::npos);

    f.pushTool("agentxx_web_fetch_markdown", R"({"url":"https://example.com/b"})");
    XX_TEST_EXPECT_TRUE(f.render().find("FetchMD · https://example.com/b") != std::string::npos);
}

// 降级路径: 未知工具 / 非法参数 -> 回退显示原始 toolName
void testTuiToolHeaderFallback() {
    ToolHeaderFixture f;

    f.pushTool("unknown_tool_xyz", R"({"path":"/home"})");
    XX_TEST_EXPECT_TRUE(f.render().find("unknown_tool_xyz") != std::string::npos);

    // 参数不是 JSON (普通文本): 折叠内容回调不给内容 → 默认渲染 (结果为空, 不画 " · ");
    // 显示名仍是注册时定下的 "Read" (名字与参数可解析无关)
    f.pushTool("agentxx_filesystem_read", "not-a-json");
    XX_TEST_EXPECT_TRUE(f.plainRender().find("+ [Tool] Read") != std::string::npos);
    XX_TEST_EXPECT_TRUE(f.plainRender().find("agentxx_filesystem_read") == std::string::npos);
}

// 回归: 折叠头部内容超宽时前缀不得被压缩 (向左覆盖压缩 bug)
//
// ftxui hbox 在内容总宽超出容器时对全部子元素按比例收缩
// (box_helper::ComputeShrinkHard), 长摘要会把 "+ [Tool] " 前缀压扁、
// 摘要字符向左挤占覆盖。修复: 长内容元素加 xflex_shrink, 使其吸收剩余
// 宽度并在右缘裁剪, 前缀保持完整。
void testTuiToolHeaderOverflow() {
    // 窄视口 (内容宽度 = 29 列, 扣除滚动条 gutter)
    ToolHeaderFixture f(30, 8);

    // 摘要含超长路径, 远超视口宽度
    f.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/very/very/long/path/that/definitely/exceeds/the/narrow/viewport/width/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.cpp","offset":0,"limit":100})"
    );
    std::string out = f.render();
    // 前缀必须完整保留 (修复前会被按比例压扁, 丢失 "Tool]" 等字符)
    XX_TEST_EXPECT_TRUE(out.find("+ [Tool] ") != std::string::npos);
    // 摘要开头仍可见 (右缘裁剪)
    XX_TEST_EXPECT_TRUE(out.find("Read · ") != std::string::npos);

    // Think 折叠头部: 超长预览同样不得压缩 "- / [Think] " 前缀
    ToolHeaderFixture g(30, 8);
    g.pushThinking("这是一个非常非常非常非常非常非常非常非常非常非常非常非常非常长的思考内容"
                   "用来验证折叠预览超宽时头部前缀不会被压缩覆盖");
    std::string out2 = g.render();
    XX_TEST_EXPECT_TRUE(out2.find("+ [Think] ") != std::string::npos);
}

/// 装饰接入点: 新组件 (表格/键值) 在工具消息展开体里渲染上屏
void testTuiToolHeaderDecorExtended() {
    ToolHeaderFixture f(80, 14);
    f.pushTool("agentxx_codegraph_index", R"({"path":"."})", true, false);
    f.pushDecorExtended();

    const std::string out = f.plainRender();
    // 折叠头: 装饰声明的显示名 (展开态头部只显示显示名, 摘要用于折叠态)
    XX_TEST_EXPECT_TRUE(out.find("Index") != std::string::npos);
    // 展开体: 表格表头/单元格 + 键值对
    XX_TEST_EXPECT_TRUE(out.find("Path") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("main.cpp") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("io.cpp") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("Nodes") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("171") != std::string::npos);
}

/// edit 多段替换 (edits 数组) 的展开体: 每段一个 diff 片段 (路径只在首段,
/// 段间分隔线), 每个片段按整段差异逐行展示
void testTuiToolHeaderEditMultiSegmentBody() {
    ToolHeaderFixture f(80, 24);
    f.pushTool(
        "agentxx_filesystem_edit",
        R"({"path":"/home/seg.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"},{"old_str":"oldB();","new_str":"newB();"}]})",
        true,
        false // 展开: 渲染插件给的特化展开体
    );

    const std::string out = f.plainRender();
    // 两段的差异都在展开体里 (每段一个 Diff 组件)
    XX_TEST_EXPECT_TRUE(out.find("oldA();") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("newA();") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("oldB();") != std::string::npos);
    XX_TEST_EXPECT_TRUE(out.find("newB();") != std::string::npos);
    // 段间分隔线 (Divider 组件渲染的横线)
    XX_TEST_EXPECT_TRUE(out.find("─") != std::string::npos);
    // 文件路径只出现一次 (仅首段携带 path)
    size_t pathCount = 0;
    for (size_t pos = out.find("/home/seg.cpp"); pos != std::string::npos;
         pos        = out.find("/home/seg.cpp", pos + 1)) {
        ++pathCount;
    }
    XX_TEST_EXPECT_EQ(pathCount, size_t{1});

    // `edits` 以数组形态到达客户端: 模型少写一层数组 (单个对象) 时, agent 写展示历史前
    // 已按工具 schema 包成数组 (见 event_bridge 的 tool_args_normalize 用例与
    // util::autoFixToolArgsTypes), 因此渲染器只按数组读
    ToolHeaderFixture arrayOfOne(80, 24);
    arrayOfOne.pushTool(
        "agentxx_filesystem_edit",
        R"({"path":"/home/one.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"}]})",
        true,
        false
    );
    const std::string singleOut = arrayOfOne.plainRender();
    XX_TEST_EXPECT_TRUE(singleOut.find("oldA();") != std::string::npos);
    XX_TEST_EXPECT_TRUE(singleOut.find("newA();") != std::string::npos);
    XX_TEST_EXPECT_TRUE(singleOut.find("/home/one.cpp") != std::string::npos);
}

/// 装饰区域尺寸上报: owner = tool_call_id (插件据此查询 regionSize / 收 UI_LAYOUT)
void testTuiToolHeaderDecorRegionSize() {
    asio::io_context io;
    auto mgr = std::make_shared<agentxx::plugin::ClientPluginManager>(io.get_executor());

    ToolHeaderFixture f(80, 14);
    f.ctx.pluginManager = mgr; // 夹具持有 TUICtx 引用: 构造后注入同样生效
    f.pushTool("agentxx_codegraph_index", R"({"path":"."})", true, false);
    f.pushDecorExtended();
    f.render();
    // 第二帧: 可见性上报用上一帧的可见区域 (1 帧延迟), 故再渲染一帧
    f.render();

    bool found = false;
    for (const auto& r : mgr->regionSizes()) {
        if (r.id == "call_1") { // 装饰 owner = tool_call_id
            found = true;
            XX_TEST_EXPECT_TRUE(r.width > 0);
            XX_TEST_EXPECT_TRUE(r.height >= 2); // 表格 3 行 + 键值 1 行
        }
    }
    XX_TEST_EXPECT_TRUE(found);
    // 可见性上报同样以 tool_call_id 为键 (pause_when_hidden 门控)
    XX_TEST_EXPECT_TRUE(mgr->isRegionVisible("call_1"));
}

// 运行中工具消息折叠展示 (默认不自动展开, 头部展示参数 toolName 高亮)
void testTuiToolHeaderRunning() {
    ToolHeaderFixture f;

    // 已知工具在 running 状态下折叠展示 "Read · /path"
    f.pushTool("agentxx_filesystem_read", R"({"path":"/home/running.cpp"})", false);
    XX_TEST_EXPECT_TRUE(f.plainRender().find("Read · /home/running.cpp") != std::string::npos);
    // 样式断言: 包含 accentColor 高亮颜色代码 (102;204;255)
    XX_TEST_EXPECT_TRUE(f.render().find("102;204;255") != std::string::npos);

    // 已知带区间工具在 running 状态下折叠展示 "Read · [0, 100] /path"
    ToolHeaderFixture fReadRange;
    fReadRange.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/home/running.cpp","offset":0,"limit":100})",
        false
    );
    XX_TEST_EXPECT_TRUE(
        fReadRange.plainRender().find("Read · [0, 100] /home/running.cpp") != std::string::npos
    );

    // bash 工具在 running 状态下折叠展示 "Bash · command"
    ToolHeaderFixture fBash;
    fBash.pushTool("agentxx_execute_bash_command", R"({"command":"ls -la"})", false);
    XX_TEST_EXPECT_TRUE(fBash.plainRender().find("Bash · ls -la") != std::string::npos);

    // plan 工具在 running 状态下折叠展示装饰头 "Plan · [~] ..."
    // (插件在 tool_start 即推送装饰, 运行中即有摘要)
    ToolHeaderFixture fPlan;
    fPlan.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"[*] --> s1\ns1 --> [*]","todos":[{"state":"in_progress","content":"reproduce issue"}]})",
        false
    );
    fPlan.pushDecor();
    XX_TEST_EXPECT_TRUE(
        fPlan.plainRender().find("Plan · [~] reproduce issue") != std::string::npos
    );

    // 未知工具 (没有特化渲染器) 在 running 状态下走默认渲染:
    // "toolName · receiving tool call..." (与占位行同一句文案)
    ToolHeaderFixture f2;
    f2.pushTool("custom_tool_run", R"({})", false);
    XX_TEST_EXPECT_TRUE(
        f2.plainRender().find("custom_tool_run · receiving tool call...") != std::string::npos
    );

    // 未知工具带参数: 运行中不再展示参数预览 (改为同一句说明文字)
    ToolHeaderFixture f3;
    f3.pushTool("custom_tool_run", R"({"key":"val"})", false);
    XX_TEST_EXPECT_TRUE(
        f3.plainRender().find("custom_tool_run · receiving tool call...") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(f3.plainRender().find("\"key\"") == std::string::npos);
}
// 折叠内容 / 展开内容尚未就绪 (pending) 时的头行与占位行 (回归):
//
// 显示名在注册时确定, UI 线程同步可读 —— 占位行与工具行首帧就能显示名字。
// 内容回调只在 client io 线程执行, 结果写入语义缓存前每帧都是 pending:
// - 没有上一份内容时该部分留空: 折叠行只画名字 (不画 " · "), 展开行首行之后留空
//   —— 不拿默认内容 (参数/结果) 顶替, 否则会先闪一句默认内容再换成特化内容
// - 有上一份内容时沿用它 (结果到达使输入特征变化的那一帧继续显示屏幕上已有的内容)
// - 没注册该部分回调, 或回调返回空内容 → 默认渲染:
//   折叠 运行中 "receiving tool call..." / 已完成 结果首行; 展开 参数 + 运行中提示/结果
void testTuiToolHeaderPendingContent() {
    // 1. 占位提示 (工具调用阶段): 显示名同步可读, 直接显示
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.sharedState.mutate([&](TUIRenderState& st) {
            st.genPhase    = agentxx::agent::WireDelta::GenPhase::ToolCall;
            st.genToolName = "agentxx_filesystem_read";
            st.isStreaming = true;
        });
        const std::string out = f.plainRender();
        XX_TEST_EXPECT_TRUE(out.find("Read · receiving tool call...") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("agentxx_filesystem_read") == std::string::npos);
    }

    // 2. 占位提示: 工具名还没解析出来 → 不画 " · ", 只有角色标签 + 说明文字
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.sharedState.mutate([&](TUIRenderState& st) {
            st.genPhase    = agentxx::agent::WireDelta::GenPhase::ToolCall;
            st.genToolName = "";
            st.isStreaming = true;
        });
        const std::string out = f.plainRender();
        XX_TEST_EXPECT_TRUE(out.find("receiving tool call...") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find(" · receiving tool call...") == std::string::npos);
    }

    // 3. 运行中的工具消息: 名字同步显示, 内容未就绪时不画 " · " (也不拿参数顶替)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool(
            "agentxx_filesystem_read",
            R"({"path":"/home/a.cpp","offset":0,"limit":100})",
            false // 运行中
        );
        const std::string out = f.plainRender();
        XX_TEST_EXPECT_TRUE(out.find("[Tool] Read") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("receiving tool call...") == std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("agentxx_filesystem_read") == std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("\"path\"") == std::string::npos);

        // 折叠内容算出后上屏 (真机上由 client io 线程执行回调, 见 [resolveFromRegistry])
        f.resolveFromRegistry(
            "agentxx_filesystem_read",
            R"({"path":"/home/a.cpp","offset":0,"limit":100})",
            "",
            false // 运行中
        );
        const std::string ready = f.plainRender();
        XX_TEST_EXPECT_TRUE(ready.find("Read · [0, 100] /home/a.cpp") != std::string::npos);
    }

    // 4. 已完成的工具消息: 内容未就绪时同样只画名字 (不显示结果预览)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool(
            "agentxx_filesystem_read",
            R"({"path":"/home/c.cpp"})",
            true, // 已完成
            true, // 折叠
            "     1|file content line one"
        );
        const std::string out = f.plainRender();
        XX_TEST_EXPECT_TRUE(out.find("+ [Tool] Read") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("file content line one") == std::string::npos);
    }

    // 5. 展开态且展开内容未就绪: 首行之后留空 (不拿参数 JSON 顶替)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/seg.cpp","old_str":"oldA();","new_str":"newA();"})",
            true,
            false // 展开
        );
        const std::string pending = f.plainRender();
        XX_TEST_EXPECT_TRUE(pending.find("- [Tool] Edit") != std::string::npos);
        XX_TEST_EXPECT_TRUE(pending.find("oldA();") == std::string::npos);
        XX_TEST_EXPECT_TRUE(pending.find("\"path\"") == std::string::npos);

        // 展开体 (逐段 diff) 算出后上屏
        f.resolveFromRegistry(
            "agentxx_filesystem_edit",
            R"({"path":"/home/seg.cpp","old_str":"oldA();","new_str":"newA();"})",
            "",
            true,
            true // 展开内容
        );
        const std::string ready = f.plainRender();
        XX_TEST_EXPECT_TRUE(ready.find("oldA();") != std::string::npos);
        XX_TEST_EXPECT_TRUE(ready.find("newA();") != std::string::npos);
    }

    // 6. 没有特化渲染器的工具: 默认渲染照旧 (运行中显示同一句说明文字)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool("custom_tool_run", R"({"key":"val"})", false);
        XX_TEST_EXPECT_TRUE(
            f.plainRender().find("custom_tool_run · receiving tool call...")
            != std::string::npos
        );
    }

    // 7. 全流程 (主程序内置渲染器): 未就绪帧不展示原始参数, 请求执行后切到特化内容
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool("agentxx_share_store", R"({"opt":"new","text":"a\nb"})", false);
        const std::string pending = f.plainRender();
        XX_TEST_EXPECT_TRUE(pending.find("agentxx_share_store") == std::string::npos);
        XX_TEST_EXPECT_TRUE(pending.find("\"opt\"") == std::string::npos);
        // 次帧: 内容区宽度经实测稳定后重新查询一次 (输入特征含宽度, 首帧宽度尚未
        // 测量, 请求的输入特征与后续帧不同)
        XX_TEST_EXPECT_TRUE(f.plainRender().find("\"opt\"") == std::string::npos);

        std::string ready;
        for (int i = 0; i < 8; ++i) {
            ready = f.plainRender();
            if (ready.find("Store · new") != std::string::npos) {
                break;
            }
            f.drainIo();
        }
        XX_TEST_EXPECT_TRUE(ready.find("Store · new") != std::string::npos);
        XX_TEST_EXPECT_TRUE(ready.find("agentxx_share_store") == std::string::npos);
    }

    // 8. 工具结束 (结果文本到达使输入特征变化) 的那一帧: 继续显示上一份内容,
    //    不空白也不要原始结果预览 —— 内容消失一帧再回来同样是可见的跳变。
    //    用主程序内置渲染器 (share_store) 走完整流程: 运行中的内容由 client io
    //    线程算出并写入缓存, 完成态内容补上结果里的新 id (可区分)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool(
            "agentxx_share_store",
            R"({"opt":"new","text":"a\nb"})",
            false // 运行中
        );
        std::string running;
        for (int i = 0; i < 8; ++i) {
            running = f.plainRender();
            if (running.find("Store · new") != std::string::npos) {
                break;
            }
            f.drainIo();
        }
        XX_TEST_EXPECT_TRUE(running.find("Store · new") != std::string::npos);

        // 结果到达, 本帧内容尚未算出 (不驱动 io): 头部保持上一份内容
        f.finishLastTool(R"({"id":7})");
        const std::string endFrame = f.plainRender();
        XX_TEST_EXPECT_TRUE(endFrame.find("Store · new") != std::string::npos);
        XX_TEST_EXPECT_TRUE(endFrame.find("\"id\"") == std::string::npos);
        XX_TEST_EXPECT_TRUE(endFrame.find("agentxx_share_store") == std::string::npos);

        // 完成态的内容上屏: 补上结果里的新 id (正常的内容更新, 不是空白帧)
        f.drainIo();
        const std::string done = f.plainRender();
        XX_TEST_EXPECT_TRUE(done.find("Store · new #7") != std::string::npos);
        XX_TEST_EXPECT_TRUE(done.find("agentxx_share_store") == std::string::npos);
    }

    // 9. 已完成消息 (块可跨帧缓存) 的第一帧: 显示名同步可见, 内容未就绪时不画 " · ";
    //    内容到达后块重建 (块缓存 key 计入折叠内容的版本号)
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushTool(
            "agentxx_filesystem_read",
            R"({"path":"/home/e.cpp"})",
            true, // 已完成: 无加载动画, 块可缓存
            true,
            "     1|file content line one"
        );
        const std::string before = f.plainRender();
        XX_TEST_EXPECT_TRUE(before.find("+ [Tool] Read") != std::string::npos);
        XX_TEST_EXPECT_TRUE(before.find(" · ") == std::string::npos);

        std::string after;
        // 折叠内容算出: 已完成消息的块可缓存, 缓存条目的版本号变化使块重建
        f.resolveFromRegistry(
            "agentxx_filesystem_read",
            R"({"path":"/home/e.cpp"})",
            "     1|file content line one",
            true
        );
        after = f.plainRender();
        XX_TEST_EXPECT_TRUE(after.find("+ [Tool] Read · /home/e.cpp") != std::string::npos);
    }

    // 10. 上一份内容的归属插件不一致 (插件重载/被其它插件覆盖) 时不得沿用:
    //     该帧仍只画名字, 等本次调用的内容算出
    {
        ToolHeaderFixture f;
        f.usePendingPluginManager();
        f.pushCollapsedEntry(
            agentxx::plugin::ClientToolRenderRequest::keyFor(
                "call_1",
                "agentxx_filesystem_read",
                agentxx::plugin::ClientToolRenderPart::Collapsed
            ),
            "some_other_plugin",
            "[0, 100] /home/stale.cpp"
        );
        f.pushTool(
            "agentxx_filesystem_read",
            R"({"path":"/home/f.cpp"})",
            true,
            true,
            "     1|file content line one"
        );
        const std::string out = f.plainRender();
        XX_TEST_EXPECT_TRUE(out.find("+ [Tool] Read") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("home/stale.cpp") == std::string::npos);
    }
}

// 插件工具消息装饰渲染 (planning 插件经 update_tool_decor 推送装饰):
// 1. 折叠头显示装饰 displayName ("Plan") + 装饰 summary (todos 一行格式化)
// 2. 展开头显示装饰 displayName; 展开体按 items 通用渲染 (状态图/todos/notes)
void testTuiToolHeaderDecor() {
    // 折叠测试
    ToolHeaderFixture f(120, 16);
    f.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> s1\ns1 --> [*]","todos":[{"state":"in_progress","content":"reproduce issue","summary":"trying"},{"state":"pending","content":"fix root cause"},{"state":"completed","content":"write tests"}],"notes":"memo 123"})",
        true,
        true // 折叠
    );
    f.pushDecor();
    std::string collapsed = f.render();
    XX_TEST_EXPECT_TRUE(collapsed.find("+ [Tool] ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(collapsed.find("Plan · ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(
        collapsed.find("[~] reproduce issue; [ ] fix root cause; [#] write tests")
        != std::string::npos
    );

    // 展开测试 (展开头显示装饰名; 体为 items 通用渲染)
    ToolHeaderFixture f2(120, 24);
    f2.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> phase1\nphase1 --> [*]","todos":[{"state":"in_progress","content":"do task A","summary":"working on A"},{"state":"completed","content":"done task B"}],"notes":"my notes content"})",
        true,
        false // 展开
    );
    f2.pushDecor();
    std::string expanded = f2.render();
    XX_TEST_EXPECT_TRUE(expanded.find("- [Tool] Plan") != std::string::npos);
    XX_TEST_EXPECT_TRUE(
        expanded.find("agentxx_planning") == std::string::npos
    ); ///< 无原始工具名特化
    // 状态图以 inline diagram 回退渲染 (夹具 items 仅含 diagram 无 button;
    // 插件真实输出为可点击 Graph 按钮 + 兼容 diagram 双份)
    XX_TEST_EXPECT_TRUE(expanded.find("Graph") == std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("Todos:") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("[~] do task A") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("working on A") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("[#] done task B") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("Notes:") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("my notes content") != std::string::npos);

    // 装饰失败回退: 失败终态 (status = failed) 到达时展开体回退通用 result 错误展示
    ToolHeaderFixture f3(120, 16);
    f3.pushFailedTool(
        "agentxx_planning",
        R"({"mode":"read"})",
        "[Error] No saved planning in this session.",
        false
    );
    f3.pushDecor();
    std::string errBody = f3.plainRender();
    XX_TEST_EXPECT_TRUE(
        errBody.find("[Error] No saved planning in this session.") != std::string::npos
    );
}

// 含可点击 decor 按钮的消息展开与多帧渲染回归测试:
// 1. 初始折叠, decorHitBoxes 为空
// 2. 展开后首帧渲染出按钮, 且 decorHitBoxes 记录按钮命中区
// 3. 展开后次帧再次渲染 (未修改状态):
//    - 修复前在 ASAN 下因缓存复用访问已释放 Box 产生 heap-use-after-free 崩溃
//    - 修复后不崩溃, decorHitBoxes 持续有效, box 指针非空
// 4. 再次折叠后 decorHitBoxes 清空
void testTuiToolHeaderDecorButtonMultiFrame() {
    ToolHeaderFixture f(120, 24);
    f.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> s1\ns1 --> [*]","todos":[{"state":"in_progress","content":"reproduce issue"}]})",
        true,
        true // 初始折叠
    );
    f.pushDecorWithButton();

    // 帧 1: 折叠渲染
    std::string collapsed = f.render();
    XX_TEST_EXPECT_TRUE(collapsed.find("+ [Tool] ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(f.comp->decorHitBoxes().empty());

    // 点击展开消息 (模拟用户点击展开)
    f.sharedState.mutate([&](TUIRenderState& st) {
        auto row       = std::make_shared<TUIMessage>(*st.replica.rows()[0]);
        row->collapsed = false;
        st.replica.replaceRow(0, std::move(row));
    });

    // 帧 2: 展开渲染, 此时生成 decorHits 按钮
    std::string expanded1 = f.render();
    XX_TEST_EXPECT_TRUE(expanded1.find("- [Tool] Plan") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded1.find("Graph") != std::string::npos);
    XX_TEST_EXPECT_EQ(f.comp->decorHitBoxes().size(), size_t{1});
    XX_TEST_EXPECT_EQ(f.comp->decorHitBoxes()[0].actionId, "planning.open_graph");

    // 帧 3: 保持展开状态再次渲染 (未修改状态) —— 回归防 UAF 与命中持续有效
    std::string expanded2 = f.render();
    XX_TEST_EXPECT_TRUE(expanded2.find("- [Tool] Plan") != std::string::npos);
    XX_TEST_EXPECT_EQ(f.comp->decorHitBoxes().size(), size_t{1});
    XX_TEST_EXPECT_EQ(f.comp->decorHitBoxes()[0].actionId, "planning.open_graph");
    XX_TEST_EXPECT_TRUE(f.comp->decorHitBoxes()[0].box != nullptr);

    // 帧 4: 再次折叠
    f.sharedState.mutate([&](TUIRenderState& st) {
        auto row       = std::make_shared<TUIMessage>(*st.replica.rows()[0]);
        row->collapsed = true;
        st.replica.replaceRow(0, std::move(row));
    });
    std::string collapsed2 = f.render();
    XX_TEST_EXPECT_TRUE(collapsed2.find("+ [Tool] ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(f.comp->decorHitBoxes().empty());
}

// 执行失败工具折叠与展开渲染:
// 1. 折叠时保持特化 toolName (如 "Read", "Write", "Bash" 等), 异常结果显示在后面并标红
// 2. 未知工具折叠时显示原始 toolName + 异常结果并标红
// 3. 展开时 result 显示为红色
// 失败一律由执行层给出的 hasError 标记驱动 (界面不看结果文本前缀, 反方向用例见函数末尾)
void testTuiToolHeaderFailed() {
    // 已知工具 (Read) 执行失败折叠展示: 保持 "Read", 后面紧随异常结果
    ToolHeaderFixture fRead;
    fRead.pushFailedTool(
        "agentxx_filesystem_read",
        R"({"path":"/nonexistent/file.txt"})",
        "[Error] Path not exist"
    );
    XX_TEST_EXPECT_TRUE(
        fRead.plainRender().find("Read · [Error] Path not exist") != std::string::npos
    );
    // 样式断言: 异常结果包含 errorColor 颜色代码 (255;85;85)
    XX_TEST_EXPECT_TRUE(fRead.render().find("255;85;85") != std::string::npos);

    // 已知工具 (Edit) 执行失败折叠展示
    ToolHeaderFixture fEdit;
    fEdit.pushFailedTool(
        "agentxx_filesystem_edit",
        R"({"path":"/a.cpp","old_str":"","new_str":"b"})",
        "[Error] Arg old_str is empty"
    );
    XX_TEST_EXPECT_TRUE(
        fEdit.plainRender().find("Edit · [Error] Arg old_str is empty") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fEdit.render().find("255;85;85") != std::string::npos);

    // 已知工具 (Bash) 执行失败折叠展示
    ToolHeaderFixture fBash;
    fBash.pushFailedTool(
        "agentxx_execute_bash_command",
        R"({"command":"invalid_cmd"})",
        "[Error] Command failed with code 127"
    );
    XX_TEST_EXPECT_TRUE(
        fBash.plainRender().find("Bash · [Error] Command failed with code 127") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fBash.render().find("255;85;85") != std::string::npos);

    // 异常中止 ([Exception aborted: ...])
    ToolHeaderFixture fExcept;
    fExcept.pushFailedTool(
        "agentxx_web_fetch",
        R"({"url":"https://example.com"})",
        "[Exception aborted: connection timeout]"
    );
    XX_TEST_EXPECT_TRUE(
        fExcept.plainRender().find("Fetch · [Exception aborted: connection timeout]")
        != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fExcept.render().find("255;85;85") != std::string::npos);

    // 未知工具执行失败折叠展示: 保持原始 toolName + 异常结果
    ToolHeaderFixture fUnknown;
    fUnknown.pushFailedTool(
        "custom_plugin_tool",
        R"({"foo":"bar"})",
        "[Error] Custom failure"
    );
    XX_TEST_EXPECT_TRUE(
        fUnknown.plainRender().find("custom_plugin_tool · [Error] Custom failure")
        != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fUnknown.render().find("255;85;85") != std::string::npos);

    // 展开状态下普通工具的 result: 同样使用 errorColor 标红
    ToolHeaderFixture fExpanded;
    fExpanded.pushFailedTool(
        "agentxx_execute_bash_command",
        R"({"command":"ls"})",
        "[Error] exit code 1",
        false // 展开
    );
    XX_TEST_EXPECT_TRUE(
        fExpanded.plainRender().find(tr("tool.result")) != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fExpanded.plainRender().find("[Error] exit code 1") != std::string::npos);
    XX_TEST_EXPECT_TRUE(fExpanded.render().find("255;85;85") != std::string::npos);

    // 反向用例: 同样的结果文本, 执行层未标失败 (status = ok)
    // —— 界面不按文本判错: 不加错误色, 也不用错误色
    ToolHeaderFixture fTextOnly;
    fTextOnly.pushTool(
        "custom_plugin_tool",
        R"({"foo":"bar"})",
        true,
        true,
        "[Error] this line is log content, not a failure"
    );
    // 未注册渲染器 / 已完成 → 默认渲染: " · 结果首行"
    XX_TEST_EXPECT_TRUE(
        fTextOnly.plainRender().find(
            "custom_plugin_tool · [Error] this line is log content"
        )
        != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(fTextOnly.render().find("255;85;85") == std::string::npos);
}

// 展开 Tool 消息时显示耗时
void testTuiToolHeaderDuration() {
    // 1. 普通工具展开, 耗时 1.2s
    ToolHeaderFixture f1;
    f1.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/home/a.cpp"})",
        true,
        false, // 展开
        "file content",
        1200
    );
    XX_TEST_EXPECT_TRUE(
        f1.plainRender().find("- [Tool] Read 1.2s") != std::string::npos
    );

    // 1.1 短耗时 (< 100ms) 工具展开, 耗时显示为毫秒单位 (50ms)
    ToolHeaderFixture f1ms;
    f1ms.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/home/a.cpp"})",
        true,
        false, // 展开
        "file content",
        50
    );
    XX_TEST_EXPECT_TRUE(
        f1ms.plainRender().find("- [Tool] Read 50ms") != std::string::npos
    );

    // 2. 长耗时工具展开, 耗时 1m5s
    ToolHeaderFixture f2;
    f2.pushTool(
        "agentxx_execute_bash_command",
        R"({"command":"make"})",
        true,
        false, // 展开
        "build ok",
        65000
    );
    XX_TEST_EXPECT_TRUE(
        f2.plainRender().find("- [Tool] Bash 1m5s") != std::string::npos
    );

    // 3. 插件装饰工具展开, 耗时 0.3s
    ToolHeaderFixture f3(120, 24);
    f3.pushTool(
        "agentxx_planning",
        R"({"mode":"read"})",
        true,
        false, // 展开
        "ok",
        300
    );
    f3.pushDecor();
    XX_TEST_EXPECT_TRUE(f3.plainRender().find("- [Tool] Plan 0.3s") != std::string::npos);

    // 4. filesystem_edit 特化工具展开, 耗时 0.5s
    ToolHeaderFixture f4;
    f4.pushTool(
        "agentxx_filesystem_edit",
        R"({"path":"/a.cpp","old_str":"foo","new_str":"bar"})",
        true,
        false, // 展开
        "success",
        450
    );
    XX_TEST_EXPECT_TRUE(
        f4.plainRender().find("- [Tool] Edit 0.5s") != std::string::npos
    );

    // 5. 运行中的工具展开, 无耗时后缀
    ToolHeaderFixture f5;
    f5.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/home/a.cpp"})",
        false,
        false, // 展开
        "",
        0
    );
    XX_TEST_EXPECT_TRUE(
        f5.plainRender().find("[Tool] Read") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(f5.plainRender().find("0.0s") == std::string::npos);

    // 6. 已完成但耗时为 0 的工具展开, 不显示耗时 (无 0.0s)
    ToolHeaderFixture f6;
    f6.pushTool(
        "agentxx_filesystem_read",
        R"({"path":"/home/a.cpp"})",
        true,
        false, // 展开
        "content",
        0
    );
    XX_TEST_EXPECT_TRUE(
        f6.plainRender().find("- [Tool] Read") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(f6.plainRender().find("0.0s") == std::string::npos);

    // 7. Think 消息: 耗时 > 0 时显示耗时, 耗时为 0 时不显示
    ToolHeaderFixture f7;
    f7.pushThinking("thinking content 1", false, 1500); // 展开, 1.5s
    XX_TEST_EXPECT_TRUE(f7.plainRender().find("- [Think] 1.5s") != std::string::npos);

    ToolHeaderFixture f8;
    f8.pushThinking("thinking content 2", false, 0); // 展开, 耗时 0
    XX_TEST_EXPECT_TRUE(f8.plainRender().find("- [Think] ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(f8.plainRender().find("0.0s") == std::string::npos);

    ToolHeaderFixture f9;
    f9.pushThinking("thinking content 3", true, 0); // 折叠, 耗时 0
    XX_TEST_EXPECT_TRUE(f9.plainRender().find("+ [Think] ") != std::string::npos);
    XX_TEST_EXPECT_TRUE(f9.plainRender().find("0.0s") == std::string::npos);
}

// 主程序内置工具 (lib 内置实现: agentxx_share_store / agentxx_agent_run 等) 头部特化渲染:
// 显示名 + 一行摘要 (插件渲染器之外的"主程序内置渲染器"路径, 见
// agentxx/plugin/client/builtin_tool_renderers.h)。展开体不受影响 (仍为参数/结果)。
void testTuiToolHeaderBuiltin() {
    ToolHeaderFixture f;

    // share_store new: 操作 + 新增 id (取自结果 JSON; 区间只有 get 才有)
    f.pushTool(
        "agentxx_share_store",
        R"({"opt":"new","text":"line1\nline2\nline3"})",
        true,
        true,
        R"({"id":7})"
    );
    XX_TEST_EXPECT_TRUE(f.render().find("Store · new #7") != std::string::npos);

    // share_store get: 行区间 + 操作 + id
    f.pushTool(
        "agentxx_share_store",
        R"({"opt":"get","id":12,"offset":0,"limit":100})",
        true,
        true,
        "content"
    );
    XX_TEST_EXPECT_TRUE(f.render().find("Store · [0, 100] get #12") != std::string::npos);

    // share_store update
    f.pushTool(
        "agentxx_share_store",
        R"({"opt":"update","id":3,"text":"x\ny"})",
        true,
        true,
        "success"
    );
    XX_TEST_EXPECT_TRUE(f.render().find("Store · update #3") != std::string::npos);
    // 已移除的 `delete` 与其它未识别的 opt 一样原样展示 (不带 id/行区间摘要)
    f.pushTool("agentxx_share_store", R"({"opt":"delete","id":3})", true, true, "success");
    XX_TEST_EXPECT_TRUE(f.render().find("Store · delete") != std::string::npos);

    // agent 会话 run: agent 类型 + 消息首行
    f.pushTool(
        "agentxx_agent_run",
        R"({"agent_type":"explorer","message":"fix login bug\nmore details"})",
        true,
        true,
        "done"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find("Agent/Run · explorer · fix login bug") != std::string::npos
    );

    // agent 会话 cancel: 操作 + 会话 id
    f.pushTool(
        "agentxx_agent_cancel",
        R"({"agentSessionId":"agent_task_1_2"})",
        true,
        true,
        "canceled"
    );
    XX_TEST_EXPECT_TRUE(
        f.render().find("Agent/Cancel · cancel agent_task_1_2") != std::string::npos
    );

    // agent 会话 query: 查询项 + 会话 id
    f.pushTool(
        "agentxx_agent_query",
        R"({"agentSessionId":"s1","opt":"result"})",
        true,
        true,
        "{}"
    );
    XX_TEST_EXPECT_TRUE(f.render().find("Agent/Query · result s1") != std::string::npos);

    // 运行中 (未完成) 的 share_store: 无新增 id 后缀, 且显示名保持运行态高亮
    ToolHeaderFixture g;
    g.pushTool("agentxx_share_store", R"({"opt":"new","text":"a\nb"})", false);
    XX_TEST_EXPECT_TRUE(g.plainRender().find("Store · new") != std::string::npos);
    XX_TEST_EXPECT_TRUE(g.plainRender().find('#') == std::string::npos);
    XX_TEST_EXPECT_TRUE(g.render().find("102;204;255") != std::string::npos);

    // ---- 后台任务族 (async_tools / async_emit) ----
    //
    // 回归点: 这些工具以前没有工具行内容, 折叠头只能画"正在调用工具...",
    // 后台任务在跑时完全看不出做的是什么
    {
        ToolHeaderFixture h;
        // run (运行中): 目标工具名就是最关心的信息, 不带任务 id (受理后才有)
        h.pushTool(
            "agentxx_async_run",
            R"({"tool":"agentxx_filesystem_grep","args":{"text_patterns":["x"]}})",
            false
        );
        std::string frame = h.plainRender();
        XX_TEST_EXPECT_TRUE(frame.find("AsyncRun · agentxx_filesystem_grep") != std::string::npos);
        XX_TEST_EXPECT_TRUE(frame.find("async-") == std::string::npos);
        // 不再回退成通用运行中文案
        XX_TEST_EXPECT_TRUE(frame.find("receiving tool call") == std::string::npos);

        // run (受理完成): 结果里的任务 id 补在末尾
        ToolHeaderFixture h2;
        h2.pushTool(
            "agentxx_async_run",
            R"({"tool":"agentxx_filesystem_grep","args":{}})",
            true,
            true,
            R"({"started":true,"asyncId":"async-3"})"
        );
        XX_TEST_EXPECT_TRUE(
            h2.plainRender().find("AsyncRun · agentxx_filesystem_grep (async-3)")
            != std::string::npos
        );

        // run agent 会话 + 起跑延时
        ToolHeaderFixture h3;
        h3.pushTool(
            "agentxx_async_run",
            R"({"tool":"agentxx_agent_run","args":{"agent_type":"explorer","message":"m"},"delayMs":2000})",
            false
        );
        XX_TEST_EXPECT_TRUE(
            h3.plainRender().find("AsyncRun · agent explorer +2s") != std::string::npos
        );

        // query: 按 id 或按分组
        ToolHeaderFixture q1;
        q1.pushTool("agentxx_async_query", R"({"id":"async-3"})", true, true, "data");
        XX_TEST_EXPECT_TRUE(q1.plainRender().find("AsyncQuery · id=async-3") != std::string::npos);
        ToolHeaderFixture q2;
        q2.pushTool("agentxx_async_query", R"({"group":"running"})", true, true, "data");
        XX_TEST_EXPECT_TRUE(q2.plainRender().find("AsyncQuery · group=running") != std::string::npos);
        // 不给参数时按默认分组 all
        ToolHeaderFixture q3;
        q3.pushTool("agentxx_async_query", "{}", true, true, "data");
        XX_TEST_EXPECT_TRUE(q3.plainRender().find("AsyncQuery · group=all") != std::string::npos);

        // await (阻塞等待; 运行中也能看出在等哪一条)
        ToolHeaderFixture w;
        w.pushTool("agentxx_async_await", R"({"id":"async-3","timeoutMs":30000})", false);
        XX_TEST_EXPECT_TRUE(w.plainRender().find("AsyncAwait · async-3 (30s)") != std::string::npos);

        // manager: 取消与调整延时
        ToolHeaderFixture m1;
        m1.pushTool(
            "agentxx_async_manager",
            R"({"opt":"cancel","id":["async-3","async-5"]})",
            true,
            true,
            "done"
        );
        XX_TEST_EXPECT_TRUE(
            m1.plainRender().find("AsyncManager · cancel async-3, async-5") != std::string::npos
        );
        ToolHeaderFixture m2;
        m2.pushTool(
            "agentxx_async_manager",
            R"({"opt":"delay","id":["async-3"],"delayMs":5000})",
            true,
            true,
            "done"
        );
        XX_TEST_EXPECT_TRUE(
            m2.plainRender().find("AsyncManager · delay async-3 +5s") != std::string::npos
        );

        // emit: 事件名 + 结束标记
        ToolHeaderFixture e1;
        e1.pushTool(
            "agentxx_async_emit",
            R"({"event":"agentxx.agent.event.build"})",
            true,
            true,
            "ok"
        );
        XX_TEST_EXPECT_TRUE(
            e1.plainRender().find("AsyncEmit · agentxx.agent.event.build") != std::string::npos
        );
        ToolHeaderFixture e2;
        e2.pushTool(
            "agentxx_async_emit",
            R"({"event":"agentxx.agent.event.build","end":true})",
            true,
            true,
            "ok"
        );
        XX_TEST_EXPECT_TRUE(
            e2.plainRender().find("AsyncEmit · agentxx.agent.event.build (end)")
            != std::string::npos
        );
    }
}

// 重启恢复会话后的历史 Tool 消息特化渲染 (回归):
// 历史消息由服务端 Sync 回放, 没有运行时装饰 (update_tool_decor 只覆盖本进程
// 实时调用, 且装饰随会话切换清理), 特化渲染必须由按 tool_name 注册的类型级
// 渲染器从消息自带的参数/结果推导 —— 修复前这类消息走通用渲染 (折叠头显示
// 原始工具名 "agentxx_planning" + 参数/结果原文)
void testTuiToolHeaderPlanningRestored() {
    const std::string readResult
        = R"({"roadmap":"stateDiagram-v2\n[*] --> h2\nh2 --> [*]","todos":[{"state":"completed","content":"hist read task"}]})";

    // 折叠展示: 渲染器提供显示名 "Plan" + todos 摘要 (无任何装饰注入)
    ToolHeaderFixture f(120, 16);
    f.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> h1\nh1 --> [*]","todos":[{"state":"in_progress","content":"hist task"}],"notes":"hist note"})",
        true,
        true,
        "success"
    );
    std::string collapsed = f.plainRender();
    XX_TEST_EXPECT_TRUE(collapsed.find("agentxx_planning") == std::string::npos);
    XX_TEST_EXPECT_TRUE(collapsed.find("Plan · [~] hist task") != std::string::npos);

    // 展开展示: 展开体按 items 通用渲染 (状态图/todos/notes)
    ToolHeaderFixture f2(120, 24);
    f2.pushTool(
        "agentxx_planning",
        R"({"mode":"write","roadmap":"stateDiagram-v2\n[*] --> h1\nh1 --> [*]","todos":[{"state":"in_progress","content":"hist task"}],"notes":"hist note"})",
        true,
        false,
        "success"
    );
    std::string expanded = f2.plainRender();
    XX_TEST_EXPECT_TRUE(expanded.find("|- Todo") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("[~] hist task") != std::string::npos);
    XX_TEST_EXPECT_TRUE(expanded.find("hist note") != std::string::npos);

    // read 模式历史消息: 内容取自工具结果 (保存的规划 JSON)
    ToolHeaderFixture f3(120, 16);
    f3.pushTool("agentxx_planning", R"({"mode":"read"})", true, true, readResult);
    XX_TEST_EXPECT_TRUE(f3.plainRender().find("Plan · [#] hist read task") != std::string::npos);
}

// filesystem edit 折叠头摘要: 类似 git 的 "+行 -行" 提示 (`[+3 -1] path`)
//
// 行数统计方式与展开体 diff 同源 (utilxx::computeLineDiff 的逐行 LCS 结果),
// 不是 old_str/new_str 的行数差 —— 替换块里未变的上下文行不计入增删。
void testTuiToolHeaderEditDiffStat() {
    // 单行替换: 1 增 1 删
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/a.cpp","old_str":"foo","new_str":"bar"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+1 -1] /home/a.cpp") != std::string::npos);
    }

    // 多行替换含未变上下文行: 上下文 (return/}) 不计入, 仍为 1 增 1 删
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/b.cpp","old_str":"int a = 1;\nreturn a;\n}","new_str":"int a = 2;\nreturn a;\n}"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+1 -1] /home/b.cpp") != std::string::npos);
    }

    // 纯插入 / 纯删除: 无增删的一侧显示 0
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/c.cpp","old_str":"a","new_str":"a\nb"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+1 -0] /home/c.cpp") != std::string::npos);
    }
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/d.cpp","old_str":"a\nb","new_str":"a"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+0 -1] /home/d.cpp") != std::string::npos);
    }

    // 两行都替换: 2 增 2 删
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/e.cpp","old_str":"int x = 1;\nint y = 2;","new_str":"int x = 3;\nint y = 4;"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+2 -2] /home/e.cpp") != std::string::npos);
    }

    // CRLF 形态参数: 行尾差异不当作整段重写 (与 edit 执行体同为 LF 规范化后匹配)
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/f.cpp","old_str":"int a;\r\nint b;","new_str":"int a;\r\nint c;"})"
        );
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+1 -1] /home/f.cpp") != std::string::npos);
    }

    // 多段替换 (edits 数组): 各段增删行数求和
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/o.cpp","edits":[{"old_str":"oldA();","new_str":"newA();"},{"old_str":"x = 1;\ny = 2;","new_str":"x = 3;\ny = 2;"}]})",
            true,
            true,
            "success"
        );
        // 第 1 段 +1 -1; 第 2 段逐行 diff 只统计变化行 +1 -1 → 合计 [+2 -2]
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+2 -2] /home/o.cpp") != std::string::npos);
    }

    // 多段替换运行中 (结果未到): 每段按一处展示
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/q.cpp","edits":[{"old_str":"a","new_str":"A"},{"old_str":"b","new_str":"B"}]})",
            false // 运行中
        );
        XX_TEST_EXPECT_TRUE(
            f.plainRender().find("Edit · [+2 -2] /home/q.cpp") != std::string::npos
        );
    }

    // 参数缺失 old_str/new_str: 无中括号提示, 仅显示路径 (保持旧观感)
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool("agentxx_filesystem_edit", R"({"path":"/home/h.cpp"})");
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · /home/h.cpp") != std::string::npos);
        XX_TEST_EXPECT_TRUE(f.render().find("Edit · [+0 -0]") == std::string::npos);
    }

    // 运行中 (参数已就绪, 尚未完成): 同样给出增删行数提示
    // (运行态显示名与摘要样式不同, 原文断言需剥离颜色转义, 见 plainRender)
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/i.cpp","old_str":"foo","new_str":"bar"})",
            false // 运行中
        );
        XX_TEST_EXPECT_TRUE(
            f.plainRender().find("Edit · [+1 -1] /home/i.cpp") != std::string::npos
        );
    }

    // 展开态: 头部保持原始工具名, 提示不进入展开头 (信息由展开体 diff 呈现)
    {
        ToolHeaderFixture f(120, 16);
        f.pushTool(
            "agentxx_filesystem_edit",
            R"({"path":"/home/j.cpp","old_str":"foo","new_str":"bar"})",
            true,
            false // 展开
        );
        std::string out = f.render();
        XX_TEST_EXPECT_TRUE(out.find("- [Tool] Edit") != std::string::npos);
        XX_TEST_EXPECT_TRUE(out.find("[+1 -1]") == std::string::npos);
    }
}

TestResult testTuiToolHeader() {
    g_tui_tool_header_passed = 0;
    g_tui_tool_header_failed = 0;

    // 消息列表头部角色标签 ([Tool]/[Think] 等) 随界面语言切换 (见翻译表):
    // 本模块断言英文标签, 固定界面语言为英文, 避免跟随系统语言
    auto&      tuiSettings = TUISettings::instance();
    const auto savedLang   = tuiSettings.language();
    tuiSettings.setLanguage(TuiLanguage::EnUs);

    testTuiToolHeaderFilesystem();
    testTuiToolHeaderEditDiffStat();
    testTuiToolHeaderWeb();
    testTuiToolHeaderFallback();
    testTuiToolHeaderOverflow();
    testTuiToolHeaderRunning();
    testTuiToolHeaderPendingContent();
    testTuiToolHeaderDecor();
    testTuiToolHeaderDecorExtended();
    testTuiToolHeaderEditMultiSegmentBody();
    testTuiToolHeaderDecorRegionSize();
    testTuiToolHeaderDecorButtonMultiFrame();
    testTuiToolHeaderFailed();
    testTuiToolHeaderDuration();
    testTuiToolHeaderBuiltin();
    testTuiToolHeaderPlanningRestored();

    // 恢复原始界面语言
    tuiSettings.setLanguage(savedLang);

    return {g_tui_tool_header_passed, g_tui_tool_header_failed};
}

} // namespace test
} // namespace agentxx
