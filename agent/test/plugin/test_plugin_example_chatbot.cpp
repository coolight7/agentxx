/// test_plugin_example_chatbot —— 真实插件 `agentxx_chatbot` 全流程
///
/// 装置与 `plugin_example_runtime` 一致 (真实插件动态库 + 真实 `AgentHost` + 模拟模型
/// 服务), 平台侧换成插件自带的**内存假平台** (`accounts[].type = "fake"`), 因此这条
/// 用例不连 QQ 也不消耗真实账号。
///
/// 覆盖 (对应 `resource/history/chatbot/plan.md` §16.1 的 `plugin_example_chatbot`):
/// 1. `start` 成功 → 人设根建好, 根上有 6 个 `chatbot_*` 工具 (靠 `includeCreator`);
/// 2. 私聊注入一条 → 通道懒创建 → 模型收到带说话人前缀的输入 → 工具发送 → 假平台收到
///    (带被动回复 id);
/// 3. `mention` 模式: 3 条无 @ 只进缓冲, 第 4 条带 @ 时一次投递带上全部 4 条;
/// 4. 同 `msg_id` 注入两次只处理一次 (`duplicated` 计数 +1);
/// 5. 长文本按上限切成多条, 分段标记齐全;
/// 6. 一轮在跑时的新消息按 `next-step` 插进本轮 (不等 TURN_END);
/// 7. 被动回复过期 → 自动改发 @ 的主动消息, 工具返回里带警告;
/// 8. 卸载插件 → 通道关闭、根回收、工具撤销。
#include "agentxx-test/plugin/test_plugin_example_chatbot.h"
#include "agentxx-test/fixtures/plugin_thread_fixture.h"

#include "agentxx-test/fixtures/llm_simulator.h"

#include "agentxx/agent/agent_host.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/util/tool_result.h"
#include "asio/co_spawn.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "asio/use_future.hpp"
#include "fmt/format.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
int g_cb_passed = 0;
int g_cb_failed = 0;
} // namespace

#define XX_TEST_PASSED g_cb_passed
#define XX_TEST_FAILED g_cb_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

namespace {

using namespace std::chrono_literals;
using utilxx_base::Json;

/// 插件实例名 (= 它挂的根的 owner; 也是 `plugin.list[]` 里的名字)
constexpr const char* kOwner = "agentxx_chatbot";

/// 定位插件库目录 (与其他插件测试同一策略: exe 同目录优先, cwd 回退)
std::string findPluginDir(std::string_view pluginName) {
    std::error_code       ec;
    std::vector<fs::path> candidates;
    if (auto exeDir = executableDir()) {
        candidates.push_back(*exeDir / "plugins" / pluginName);
    }
    candidates.push_back(fs::current_path(ec) / "plugins" / pluginName);
    auto hasLibFile = [](const fs::path& dir) {
        std::error_code                     ec2;
        std::filesystem::directory_iterator it(dir, ec2);
        std::filesystem::directory_iterator end;
        bool                                hasScript = false;
        for (; it != end; it.increment(ec2)) {
            auto ext = it->path().extension().string();
            if (ext == ".so" || ext == ".dll" || ext == ".dylib") {
                return true;
            }
            if (it->path().filename() == "plugin.js") {
                hasScript = true;
            }
        }
        // 纯脚本插件 (如 example_js) 没有动态库: 清单 + plugin.js 也算插件目录;
        // 只有 plugin.yaml 的 C++ 插件源码目录不算, 否则 cwd 在仓库根时会误命中
        if (hasScript && std::filesystem::exists(dir / "plugin.yaml", ec2)) {
            return true;
        }
        return false;
    };
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec) && hasLibFile(c)) {
            return c.string();
        }
    }
    return {};
}

/// 等待条件成立 (在容器 io 线程上轮转等待)
asio::awaitable<bool> waitUntil(
    asio::any_io_executor     ex,
    std::chrono::milliseconds timeout,
    std::function<bool()>     cond
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) {
            co_return true;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(10ms);
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond();
}

/// 固定等待一段时间 (验证"没有第二次投递"这类否定结论时用)
asio::awaitable<void> delay(asio::any_io_executor ex, std::chrono::milliseconds ms) {
    asio::steady_timer timer(ex);
    timer.expires_after(ms);
    utilxx_base::AsioErrorCode ec;
    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
}

/// 调用一个工具, 返回状态 + 正文 (工具不存在时按失败处理)
/// - 成败只看状态, 不看正文里有没有 `[Error` —— 正文只给模型读
asio::awaitable<agentxx::util::ToolResult> callToolResult(
    const std::shared_ptr<agent::AgentContext>& ctx,
    std::string_view                            name,
    std::string_view                            argsJson = "{}"
) {
    auto tool = ctx->toolRegistry ? ctx->toolRegistry->find(name) : nullptr;
    if (!tool) {
        co_return agentxx::util::ToolResult::fail(fmt::format("工具 '{}' 不存在", name));
    }
    Json args = Json::object();
    if (!argsJson.empty()) {
        args = Json::parse(std::string{argsJson});
    }
    co_return co_await tool->execute_async(args);
}

/// 调用一个工具并返回给模型看的正文
/// - 失败时由执行层同一套排版加 `[Error: ...]` ( `util::toolResultTextForModel` )
asio::awaitable<std::string> callTool(
    const std::shared_ptr<agent::AgentContext>& ctx,
    std::string_view                            name,
    std::string_view                            argsJson = "{}"
) {
    co_return agentxx::util::toolResultTextForModel(co_await callToolResult(ctx, name, argsJson));
}

/// 按归属者取插件挂的根
std::shared_ptr<agent::BaseAgent>
    rootOf(const std::shared_ptr<agent::AgentHost>& host, std::string_view owner) {
    for (const auto& root : host->roots()) {
        if (root.owner == owner && !root.primary) {
            return root.agent;
        }
    }
    return nullptr;
}

/// 按 sessionId 前缀取通道 (插件的会话 id 以 `chatbot_<人设>_` 开头)
std::shared_ptr<plugin::RuntimeChannel> channelOfPrefix(
    const std::shared_ptr<plugin::PluginManager>& mgr,
    std::string_view                              prefix
) {
    for (const auto& channel : mgr->runtimeChannels_) {
        if (channel && channel->sessionId.rfind(prefix, 0) == 0) {
            return channel;
        }
    }
    return nullptr;
}

/// 解析 `chatbot_debug_outbox` 的返回 (失败返回空数组)
Json outboxOf(const std::string& text) {
    try {
        auto j = Json::parse(text);
        return j.is_array() ? j : Json::array();
    } catch (const std::exception&) {
        return Json::array();
    }
}

/// 出站记录里的正文按顺序拼接 (查关键字用)
std::string concatSentText(const Json& outbox) {
    std::string all;
    for (const auto& item : outbox) {
        if (item.contains("text") && item["text"].is_string()) {
            all += item["text"].get<std::string>();
            all += "\n";
        }
    }
    return all;
}

/// 轮转等待「假平台的出站记录满足条件」
///
/// `waitUntil` 的检查体是普通函数 (不能 `co_await`), 而取出站要调工具, 因此这里
/// 单独写一个协程版本。
asio::awaitable<bool> waitOutbox(
    asio::any_io_executor                ex,
    std::chrono::milliseconds            timeout,
    std::shared_ptr<agent::AgentContext> rootCtx,
    std::function<bool(const Json&)>      cond
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond(outboxOf(co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")))) {
            co_return true;
        }
        asio::steady_timer timer(ex);
        timer.expires_after(30ms);
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    co_return cond(outboxOf(co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")));
}

/// 按 sessionId 取某个 chatbot 会话的通道
///
/// 不能只按前缀取: 到用例中后段时同一个人设下已经有多个通道 (U1/U2/U3/G1…)，
/// `channelOfPrefix` 拿到的是其中第一个。`chatbot_chat_info` 会给出该会话的
/// `sessionId`，用它匹配通道对象。
asio::awaitable<std::shared_ptr<plugin::RuntimeChannel>> channelOfChat(
    const std::shared_ptr<agent::AgentContext>&    ctx,
    const std::shared_ptr<plugin::PluginManager>&  mgr,
    const std::string&                             chatKey
) {
    Json       args = Json::object();
    args["chat"]    = chatKey;
    // 先落到具名 string: `callTool` 的参数是 string_view, 传临时量会悬空
    std::string argsJson = args.dump();
    const auto  info     = Json::parse(co_await callTool(ctx, "chatbot_chat_info", argsJson));
    const auto  sessionId = info.value("sessionId", std::string{});
    if (sessionId.empty()) {
        co_return nullptr;
    }
    for (const auto& channel : mgr->runtimeChannels_) {
        if (channel && channel->sessionId == sessionId) {
            co_return channel;
        }
    }
    co_return nullptr;
}

/// 按会话轮转等待「通道正处于 / 不在跑一轮」
asio::awaitable<bool> waitChatBusy(
    asio::any_io_executor                          ex,
    std::chrono::milliseconds                      timeout,
    const std::shared_ptr<agent::AgentContext>&    ctx,
    const std::shared_ptr<plugin::PluginManager>&  mgr,
    const std::string&                             chatKey,
    bool                                           wantBusy
) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        auto channel = co_await channelOfChat(ctx, mgr, chatKey);
        if (channel != nullptr && channel->turnBusy == wantBusy) {
            co_return true;
        }
        co_await delay(ex, 20ms);
    }
    auto channel = co_await channelOfChat(ctx, mgr, chatKey);
    co_return channel != nullptr && channel->turnBusy == wantBusy;
}

/// 轮转等待「该会话的中途插入计数达到 want」(会话正在跑一轮时按 next-step 投了几条)
asio::awaitable<bool> waitInjectedCount(
    asio::any_io_executor                         ex,
    std::chrono::milliseconds                     timeout,
    const std::shared_ptr<agent::AgentContext>&   ctx,
    const std::string&                            chatKey,
    int64_t                                       want
) {
    Json        args = Json::object();
    args["chat"]     = chatKey;
    std::string argsJson = args.dump();
    const auto  deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        try {
            const auto info = Json::parse(
                co_await callTool(ctx, "chatbot_chat_info", argsJson)
            );
            const auto injected
                = info.value("counters", Json::object()).value("injected", int64_t{0});
            if (injected >= want) {
                co_return true;
            }
        } catch (const std::exception&) {
            // 插件刚停/上下文不在: 继续等
        }
        co_await delay(ex, 30ms);
    }
    co_return false;
}

/// 最近一次模型请求的完整文本 (查输入里带了什么)
///
/// 走 `daSimLastRequestText()`: 请求记录由模拟器服务线程追加, 这里直接读
/// `g_da_sim_requests` 会与追加撞上 (vector 扩容时读到已释放内存)
std::string lastRequestText() {
    return daSimLastRequestText();
}

/// 文本里是否出现过消息时间前缀 `[MM-DD HH:MM]`
///
/// 不比对具体日期: 用例跑在不同月份都会成立, 只要格式在就说明消息带上了发送时间。
bool hasClockPrefix(const std::string& text) {
    auto digit = [](char c) {
        return c >= '0' && c <= '9';
    };
    for (size_t i = 0; i + 12 < text.size(); ++i) {
        if (text[i] != '[') {
            continue;
        }
        const bool match = digit(text[i + 1]) && digit(text[i + 2]) && text[i + 3] == '-'
                           && digit(text[i + 4]) && digit(text[i + 5]) && text[i + 6] == ' '
                           && digit(text[i + 7]) && digit(text[i + 8]) && text[i + 9] == ':'
                           && digit(text[i + 10]) && digit(text[i + 11]) && text[i + 12] == ']';
        if (match) {
            return true;
        }
    }
    return false;
}

// ===========================================================================
// 用例主体 (全部在容器 io 线程上跑)
// ===========================================================================

asio::awaitable<void> runBody(
    const std::shared_ptr<asio::io_context>& io,
    std::string_view                         baseUrl,
    std::string                              pluginDir
) {
    const auto        ex     = io->get_executor();
    const std::string prompt = "你是 chatbot 插件测试里的人设。";

    // ---- 主程序级上下文 ----
    auto primaryCtx         = std::make_shared<agent::AgentContext>();
    primaryCtx->agentConfig = std::make_shared<agent::AgentConfig>();
    {
        auto& cfg                       = *primaryCtx->agentConfig;
        cfg.model.baseUrl               = std::string{baseUrl};
        cfg.model.apiKey                = "EMPTY";
        cfg.model.modelName             = "sim-model";
        // 图片声明为可用: 服务端会按声明的能力过滤附件 (用例 7 要求图片能投上去);
        // 音频/视频保持默认 false, 由用例 7e~7g 逐个验证过滤行为
        cfg.model.imageInput            = true;
        cfg.availableModels["test-sim"] = cfg.model;
        cfg.currentModelName            = "test-sim";
        cfg.prompt.systemPrompt         = "You are the built-in assistant.";
        cfg.permissionMode              = agent::PermissionMode::Pass;
        cfg.pluginMountPolicy           = agent::PluginMountPolicy::None;
        // 人设根开了会话持久化 → 必须有 dataDir, 否则根会退化成内存会话
        // 固定临时目录每次执行前清掉: 上次留下的会话历史会一直累加,
        // 请求体积越来越大后 (跑上几十次) 模型请求会被模拟服务拒收
        const auto dataDir
            = std::filesystem::temp_directory_path() / "agentxx-chatbot-test-data";
        std::error_code ec;
        std::filesystem::remove_all(dataDir, ec);
        cfg.dataDir = dataDir.generic_string();
        cfg.enableSubagent              = false;
    }
    primaryCtx->bus                     = std::make_shared<events::EventBus>(ex);
    primaryCtx->middlewareHandleContext = std::make_shared<middleware::MiddlewareContext>();
    primaryCtx->toolRegistry            = std::make_shared<plugin::ToolRegistry>();

    // ---- 插件管理器 (在容器 io 线程上创建) ----
    // 生产同款线程模型: 插件代码跑在插件执行线程上
    // (夹具声明在 mgr / host 之前 → 逆序析构时它们先拆、线程与池后停)
    agentxx::test::PluginThreadFixture threads;
    XX_TEST_EXPECT_TRUE(threads.start("agentxx-test-example-chatbot"));
    auto mgr = std::make_shared<plugin::PluginManager>(primaryCtx);
    mgr->setIoExecutor(ex);
    threads.attach(*mgr);
    primaryCtx->pluginManager      = mgr;
    primaryCtx->pluginManagerOwned = false;

    // ---- 容器 ----
    agent::AgentHost::Config hostCfg;
    hostCfg.ioCtx        = io;
    hostCfg.maxRoots     = 4;
    // 主上下文交给容器: 容器在 create 里就把它挂上, 插件 start 建根时需要
    hostCfg.primaryAgent = primaryCtx;
    hostCfg.agentFactory = [mgr](
                              std::shared_ptr<agent::AgentConfig>        cfg,
                              std::shared_ptr<asio::io_context>          ioCtx,
                              std::shared_ptr<agentxx::events::EventBus> bus
                          ) -> std::shared_ptr<agent::BaseAgent> {
        auto agent = std::make_shared<agent::CodeAgent>(
            std::move(cfg),
            std::move(ioCtx),
            std::move(bus)
        );
        if (auto ctx = agent->getContext()) {
            ctx->pluginManager      = mgr;
            ctx->pluginManagerOwned = false;
        }
        return agent;
    };
    auto host = agent::AgentHost::create(hostCfg);
    // 容器自己把引用挂到主上下文上 (插件 start 建根时就要用到, 早于 attachRoot)
    XX_TEST_EXPECT_TRUE(primaryCtx->host.lock() == host);

    primaryCtx->pluginMount = co_await mgr->mountAgentAsync(primaryCtx);

    // ---- 插件配置: 一个假账号 + 一个人设 (一个群 + 一个私聊) ----
    const std::string argsJson = fmt::format(
        R"JSON({{
  "accounts": [
    {{"id": "fake_main", "type": "fake"}}
  ],
  "personas": [
    {{
      "name": "assistant",
      "prompt": {{"systemPrompt": "{}"}},
      "enableSessionStore": true,
      "bind": [
        {{"account": "fake_main", "chats": [
          {{"type": "group", "id": "G1", "mode": "mention"}},
          {{"type": "private", "id": "U1", "mode": "always"}},
          {{"type": "private", "id": "U2", "mode": "always"}},
          {{"type": "private", "id": "U3", "mode": "always"}},
          {{"type": "private", "id": "U4", "mode": "always"}},
          {{"type": "private", "id": "U9", "mode": "always"}},
          {{"type": "private", "id": "U10", "mode": "always"}}
        ]}}
      ]
    }}
  ],
  "behavior": {{
    "aggregateWindowMs": 150,
    "sendIntervalMs": 0,
    "messageSplitLimit": 120,
    "maxSplitParts": 8,
    "maxRepliesPerTurn": 5,
    "debugTools": true
  }}
}})JSON",
        prompt
    );

    agent::PluginConfig pluginCfg;
    pluginCfg.path = pluginDir;
    pluginCfg.args = Json::parse(argsJson);
    auto inst      = co_await mgr->loadPluginAsync(pluginDir, &pluginCfg);
    XX_TEST_EXPECT_TRUE(inst != nullptr);
    if (!inst) {
        co_return;
    }

    // ===================== 1. 人设根与工具 =====================
    XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
        auto root = rootOf(host, kOwner);
        if (!root) {
            return false;
        }
        auto ctx = root->getContext();
        return ctx && ctx->toolRegistry && ctx->toolRegistry->contains("chatbot_send_message");
    }));
    XX_TEST_EXPECT_EQ(host->rootCount(), size_t{1});
    auto personaRoot = rootOf(host, kOwner);
    XX_TEST_EXPECT_TRUE(personaRoot != nullptr);
    if (!personaRoot) {
        co_return;
    }
    auto rootCtx = personaRoot->getContext();
    XX_TEST_EXPECT_TRUE(rootCtx != nullptr);
    if (!rootCtx) {
        co_return;
    }
    // 7 个业务工具 + 3 个调试工具都在人设根上
    for (const auto* name : {"chatbot_send_message",
                             "chatbot_history",
                             "chatbot_chat_info",
                             "chatbot_status",
                             "chatbot_set_mode",
                             "chatbot_recall_message",
                             "chatbot_task",
                             "chatbot_debug_inject",
                             "chatbot_debug_outbox",
                             "chatbot_debug_platform"}) {
        XX_TEST_EXPECT_TRUE(rootCtx->toolRegistry->contains(name));
    }
    if (rootCtx->agentConfig) {
        // 根的提示词来自插件给的 config_json (内置会话那份一个字没动)
        XX_TEST_EXPECT_EQ(rootCtx->agentConfig->prompt.systemPrompt, prompt);
        XX_TEST_EXPECT_TRUE(primaryCtx->agentConfig->prompt.systemPrompt != prompt);
    }
    // 内置 root 上看不到这些工具 (`exposeToolsOnHost` 默认关)
    XX_TEST_EXPECT_FALSE(primaryCtx->toolRegistry->contains("chatbot_send_message"));

    // 面板快照: 插件 io 线程直接提交异步广播发布, 主程序 IO 线程执行后
    // 可在广播的当前值 (cache: latest) 里读到一份快照
    {
        std::string panelJson;
        const bool  hasPanel = co_await waitUntil(ex, 10s, [&]() {
            std::string text;
            if (mgr->readBroadcastText("plugin.agentxx_chatbot.panel", &text)
                != PLUGINXX_RESULT_OK) {
                return false;
            }
            panelJson = std::move(text);
            return !panelJson.empty();
        });
        XX_TEST_EXPECT_TRUE(hasPanel);
        XX_TEST_EXPECT_TRUE(panelJson.find("\"v\":1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(panelJson.find("assistant") != std::string::npos);
    }

    // 会话目录名: 根 id 形如 `ext:<来源>:<n>`, 冒号在 Windows 上是非法文件名字符,
    // 直接当目录名会让会话库打不开、根 init 失败 (人设根起不来, 整条流程不通)。
    // 本用例给主配置配了 dataDir 且人设开了会话持久化, 因此这里必须是安全目录名。
    XX_TEST_EXPECT_TRUE(rootCtx->agentConfig != nullptr);
    if (rootCtx->agentConfig) {
        XX_TEST_EXPECT_TRUE(rootCtx->agentConfig->enableSessionStore);
        const auto sessionDir = rootCtx->agentConfig->sessionStoreDirectory;
        XX_TEST_EXPECT_FALSE(sessionDir.empty());
        if (!sessionDir.empty()) {
            const auto dirName = std::filesystem::path(sessionDir).filename().string();
            XX_TEST_EXPECT_FALSE(dirName.empty());
            XX_TEST_EXPECT_TRUE(dirName.find(':') == std::string::npos);
            // 目录真的能建出来 (Windows 上非法名字会在这一步失败)
            XX_TEST_EXPECT_TRUE(std::filesystem::exists(sessionDir));
        }
    }

    // 注入一条消息 (经调试工具, 不碰平台网络)
    // 直接用 Json 构造参数 (文本里带引号/换行也不会破坏报文)
    auto injectJson = [&rootCtx](Json args) -> asio::awaitable<bool> {
        const auto result = co_await callTool(rootCtx, "chatbot_debug_inject", args.dump());
        try {
            co_return Json::parse(result).value("accepted", false);
        } catch (const std::exception&) {
            co_return false;
        }
    };
    auto inject = [&injectJson](
                      std::string_view type,
                      std::string_view chatId,
                      std::string_view text,
                      bool             mentioned,
                      std::string_view msgId
                  ) -> asio::awaitable<bool> {
        Json args = Json::object();
        args["account"]     = "fake_main";
        args["type"]        = std::string{type};
        args["chatId"]      = std::string{chatId};
        args["text"]        = std::string{text};
        args["sender"]      = "小张";
        args["mentionedMe"] = mentioned;
        args["msgId"]       = std::string{msgId};
        co_return co_await injectJson(std::move(args));
    };

    // 等所有通道都空闲、且没有人设会话还攒着待投消息
    //
    // 模拟模型是全局状态: 上一轮的后续请求会带上下一段用例设置的 tool_calls / 正文,
    // 缓冲里还有旧消息时下一轮也会被提前触发。因此每段用例开始前都要等干净。
    auto drain = [&]() -> asio::awaitable<bool> {
        const auto deadline = std::chrono::steady_clock::now() + 120s;
        while (std::chrono::steady_clock::now() < deadline) {
            bool busy = false;
            for (const auto& channel : mgr->runtimeChannels_) {
                if (channel && channel->turnBusy) {
                    busy = true;
                    break;
                }
            }
            if (!busy) {
                // 每次取**当前**人设根的上下文: 禁用→启用后人设根是新建的, 旧上下文
                // 里的 chatbot_* 工具已移除 (拿旧上下文取工具只会得到"工具不存在")
                std::shared_ptr<agent::AgentContext> ctx;
                if (auto root = rootOf(host, kOwner)) {
                    ctx = root->getContext();
                }
                if (!ctx) {
                    co_return true; // 没有人设根 = 没有会话在攒待投消息
                }
                bool buffered = false;
                for (const auto* key : {"fake_main|group|G1",
                                       "fake_main|private|U1",
                                       "fake_main|private|U2",
                                       "fake_main|private|U3",
                                       "fake_main|private|U4",
                                       "fake_main|private|U9",
                                       "fake_main|private|U10"}) {
                    const auto text = co_await callTool(
                        ctx,
                        "chatbot_chat_info",
                        fmt::format(R"({{"chat":"{}"}})", key)
                    );
                    Json info;
                    try {
                        info = Json::parse(text);
                    } catch (const std::exception&) {
                        // 工具不在/插件刚停: 当成"没有攒着的消息"继续等下一轮
                        continue;
                    }
                    if (info.value("buffered", int64_t{0}) > 0) {
                        buffered = true;
                        break;
                    }
                }
                if (!buffered) {
                    co_return true;
                }
            }
            co_await delay(ex, 30ms);
        }
        co_return false;
    };

    // ===================== 2. 私聊一条 → 跑一轮 → 工具发送 =====================
    {
        daSimSetDelayMs(0);
        daSimSetResponseContent("");
        // 第一轮模型就调 chatbot_send_message
        daSimSetToolCalls(
            Json::array(
                {Json{
                    {"index", 0},
                    {"id", "call_chatbot_1"},
                    {"type", "function"},
                    {"function",
                     Json{
                         {"name", "chatbot_send_message"},
                         {"arguments", R"({"text":"收到, 我在。"})"},
                     }},
                }}
            ),
            1
        );
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("private", "U1", "你好", false, "msg-p1"));

        // 一轮跑完: 模型请求 +1, 通道建好并回到空闲
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            auto channel = channelOfPrefix(mgr, "chatbot_assistant_");
            return channel != nullptr && channel->ready && !channel->turnBusy;
        }));
        // 通道是懒创建的, 且会话 id 以人设名开头
        auto channel = channelOfPrefix(mgr, "chatbot_assistant_");
        XX_TEST_EXPECT_TRUE(channel != nullptr);
        XX_TEST_EXPECT_TRUE(channel != nullptr && channel->owner == "agentxx_chatbot");

        // 输入里有说话人前缀 (模型看到的不是裸正文)
        XX_TEST_EXPECT_TRUE(lastRequestText().find("小张") != std::string::npos);
        XX_TEST_EXPECT_TRUE(lastRequestText().find("你好") != std::string::npos);

        // 时间信息: 「当前时间」一行带时区说明, 每条消息前带平台发送时间
        // (`[MM-DD HH:MM]`; 以前只写钟点不说时区, 模型会自己猜时区)
        {
            const auto request = lastRequestText();
            XX_TEST_EXPECT_TRUE(request.find("当前时间 ") != std::string::npos);
            XX_TEST_EXPECT_TRUE(request.find("每条消息前的 [MM-DD HH:MM]") != std::string::npos);
            XX_TEST_EXPECT_TRUE(
                request.find("(自动 ") != std::string::npos
                || request.find("(系统本地 ") != std::string::npos
                || request.find("(UTC") != std::string::npos
            );
            XX_TEST_EXPECT_TRUE(hasClockPrefix(request));
        }

        // 假平台收到了出站, 且带被动回复 id (来自被投递的那条消息)
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(
            ex,
            30s,
            rootCtx,
            [](const Json& outbox) {
                return concatSentText(outbox).find("收到, 我在。") != std::string::npos;
            }
        ));
        // 被动回复: 同一条消息回的次数从 1 开始计
        {
            const auto outbox = outboxOf(
                co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":10})")
            );
            bool matched = false;
            for (const auto& item : outbox) {
                if (!item.contains("text") || !item["text"].is_string()) {
                    continue;
                }
                if (item["text"].get<std::string>().find("收到, 我在。") != std::string::npos) {
                    matched = true;
                    XX_TEST_EXPECT_EQ(item.value("passiveTo", std::string{}), std::string{"msg-p1"});
                    XX_TEST_EXPECT_EQ(item.value("passiveSeq", -1), 1);
                }
            }
            XX_TEST_EXPECT_TRUE(matched);
        }
    }

    // ===================== 3. mention 模式: 无 @ 只缓冲 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "群里的第一句", false, "msg-g1"));
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "群里的第二句", false, "msg-g2"));
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "群里的第三句", false, "msg-g3"));
        // 等过聚合窗口, 确认没有被投递 (mention 模式下无 @ 不唤醒)
        co_await delay(ex, 400ms);
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore);

        // 第 4 条带 @: 一次投递里带上前面 3 条 + 这条
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "@机器人 你们在聊什么", true, "msg-g4"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        const auto request = lastRequestText();
        XX_TEST_EXPECT_TRUE(request.find("群里的第一句") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("群里的第二句") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("群里的第三句") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("你们在聊什么") != std::string::npos);
        // 聚合计数: 这一批里 3 条是被合并进去的
        const auto status = co_await callTool(rootCtx, "chatbot_status");
        XX_TEST_EXPECT_TRUE(
            Json::parse(status).value("counters", Json::object()).value("aggregated", int64_t{0})
            >= 3
        );
    }

    // ===================== 4. 去重: 同 msg_id 只处理一次 =====================
    {
        daSimSetToolCalls(Json::array(), 0);
        const auto statusBefore = Json::parse(
            co_await callTool(rootCtx, "chatbot_status")
        );
        const int64_t dupBefore
            = statusBefore.value("counters", Json::object()).value("duplicated", int64_t{0});

        XX_TEST_EXPECT_TRUE(co_await inject("private", "U1", "重复的消息", false, "msg-dup"));
        XX_TEST_EXPECT_TRUE(co_await inject("private", "U1", "重复的消息", false, "msg-dup"));

        const auto statusAfter = Json::parse(co_await callTool(rootCtx, "chatbot_status"));
        XX_TEST_EXPECT_EQ(
            statusAfter.value("counters", Json::object()).value("duplicated", int64_t{0}),
            dupBefore + 1
        );
    }

    // ===================== 5. 长文本切成多条 + 分段标记 =====================
    {
        // 300 个「长」字、上限 120 码点 → 至少 3 段, 且带 `(i/n)` 分段标记
        std::string longText;
        longText.reserve(900);
        for (int i = 0; i < 300; ++i) {
            longText += "\u957f";
        }
        daSimSetToolCalls(
            Json::array(
                {Json{
                    {"index", 0},
                    {"id", "call_chatbot_long"},
                    {"type", "function"},
                    {"function",
                     Json{
                         {"name", "chatbot_send_message"},
                         {"arguments", Json{{"text", longText}}.dump()},
                     }},
                }}
            ),
            1
        );
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("private", "U2", "讲个长故事", false, "msg-long"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        // 300 码点、上限 120 → 至少 3 段
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            size_t count = 0;
            for (const auto& item : outbox) {
                if (!item.contains("text") || !item["text"].is_string()) {
                    continue;
                }
                if (item["text"].get<std::string>().find("\u957f") != std::string::npos) {
                    ++count;
                }
            }
            return count >= 3;
        }));
        const auto outbox = outboxOf(
            co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")
        );
        bool hasMarker = false;
        for (const auto& item : outbox) {
            if (!item.contains("text") || !item["text"].is_string()) {
                continue;
            }
            const auto& text = item["text"].get<std::string>();
            if (text.find("(1/") != std::string::npos || text.find("（1/") != std::string::npos) {
                hasMarker = true;
            }
        }
        XX_TEST_EXPECT_TRUE(hasMarker);
    }

    // ===================== 5b. 撤回自己发出的消息 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());

        // 让模型真的调工具发一条 (工具路径才会把平台消息 id 记进可撤回表)
        const std::string marker = "recall-me-marker";
        daSimSetToolCalls(
            Json::array(
                {Json{
                    {"index", 0},
                    {"id", "call_chatbot_recall_target"},
                    {"type", "function"},
                    {"function",
                     Json{
                         {"name", "chatbot_send_message"},
                         {"arguments", Json{{"text", marker}}.dump()},
                     }},
                }}
            ),
            1
        );
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(
            co_await inject("private", "U9", "回一句待会要撤回的话", false, "msg-recall-1")
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        // 等这条真的发出去 (按标记文本定位, 避免把别的会话的出站当成自己的)
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [&](const Json& outbox) {
            for (const auto& item : outbox) {
                if (item.value("chatId", std::string{}) == "U9"
                    && item.value("text", std::string{}) == marker) {
                    return true;
                }
            }
            return false;
        }));
        XX_TEST_EXPECT_TRUE(co_await drain());

        // 撤最近 1 条: 应成功并回显被撤的 id (成败看状态, 不看正文)
        const auto recallResult = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U9","count":1})"
        );
        if (recallResult.status != agentxx::util::ToolStatus::Ok) {
            TEST_FAIL << "recall failed: " << recallResult.text << std::endl;
        }
        XX_TEST_EXPECT_TRUE(recallResult.status == agentxx::util::ToolStatus::Ok);
        const auto recalled = Json::parse(recallResult.text);
        XX_TEST_EXPECT_TRUE(recalled.contains("recalled"));
        XX_TEST_EXPECT_EQ(recalled["recalled"].size(), size_t{1});

        // 再撤一次: 最近记录里已经没有可撤的了 (假平台只认自己发过的 id),
        // 结果应当是"失败"而不是静默成功; 具体是"没有可撤回的记录"还是
        // "平台找不到该消息"取决于内部记录是否还有, 两者都算正确拒绝
        const auto second = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U9","count":1})"
        );
        XX_TEST_EXPECT_TRUE(second.status == agentxx::util::ToolStatus::Failed);

        // 不存在的消息 id: 平台拒绝并给出可读原因
        const auto unknown = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U9","messageId":"fake-does-not-exist"})"
        );
        XX_TEST_EXPECT_TRUE(unknown.status == agentxx::util::ToolStatus::Failed);
        XX_TEST_EXPECT_TRUE(unknown.text.find("找不到") != std::string::npos);
    }

    // ===================== 5c. 按"倒数第几条"撤回 (跳过最近的那几条) =====================
    //
    // 用户说"把倒数第二条撤回"时, 不能连最近那条一起带走。这里一轮连发 3 条,
    // 再按 `target` / `skip` 逐个撤回, 保证每次都只选中中间那条。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());

        Json calls = Json::array();
        for (int i = 1; i <= 3; ++i) {
            calls.push_back(Json{
                {"index", i - 1},
                {"id", fmt::format("call_chatbot_skip_{}", i)},
                {"type", "function"},
                {"function",
                 Json{{"name", "chatbot_send_message"},
                      {"arguments",
                       Json{{"text", fmt::format("skip-target-{}", i)}}.dump()}}},
            });
        }
        daSimSetToolCalls(calls, 1);
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("private", "U10", "连发三条", false, "msg-skip-1"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));

        // 取本会话三条出站记录的平台 id (旧→新), 后面按它核对撤的是哪一条
        auto skipSentIds = [](const Json& outbox) {
            std::vector<std::string> ids;
            for (const auto& item : outbox) {
                if (item.value("chatId", std::string{}) != "U10") {
                    continue;
                }
                if (item.value("text", std::string{}).rfind("skip-target-", 0) != 0) {
                    continue;
                }
                ids.push_back(item.value("messageId", std::string{}));
            }
            return ids;
        };
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [&](const Json& outbox) {
            return skipSentIds(outbox).size() >= 3;
        }));
        const auto ids = skipSentIds(
            outboxOf(co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})"))
        );
        XX_TEST_EXPECT_EQ(ids.size(), size_t{3});
        if (ids.size() != 3) {
            co_return;
        }
        const std::string& middleId = ids[1];
        const std::string& oldestId = ids[0];
        const std::string& newestId = ids[2];

        // `target="-2"`: 倒数第二条 = 中间那条
        const auto second = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U10","target":"-2"})"
        );
        if (second.status != agentxx::util::ToolStatus::Ok) {
            TEST_FAIL << "recall target=-2 failed: " << second.text << std::endl;
        }
        XX_TEST_EXPECT_TRUE(second.status == agentxx::util::ToolStatus::Ok);
        {
            const auto json = Json::parse(second.text);
            XX_TEST_EXPECT_EQ(json["recalled"].size(), size_t{1});
            XX_TEST_EXPECT_EQ(json["recalled"][0].get<std::string>(), middleId);
        }

        // `skip=1` (跳过最近一条) 等价写法: 现在剩 [最旧, 最新], 跳过最新 → 最旧
        const auto skipped = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U10","skip":1,"count":1})"
        );
        if (skipped.status != agentxx::util::ToolStatus::Ok) {
            TEST_FAIL << "recall skip=1 failed: " << skipped.text << std::endl;
        }
        XX_TEST_EXPECT_TRUE(skipped.status == agentxx::util::ToolStatus::Ok);
        {
            const auto json = Json::parse(skipped.text);
            XX_TEST_EXPECT_EQ(json["recalled"].size(), size_t{1});
            XX_TEST_EXPECT_EQ(json["recalled"][0].get<std::string>(), oldestId);
        }

        // 剩最后一条: 再要求"倒数第二条"必须被拒绝 (不能退回去撤最近那条)
        const auto tooFar = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U10","target":"-2"})"
        );
        XX_TEST_EXPECT_TRUE(tooFar.status == agentxx::util::ToolStatus::Failed);
        XX_TEST_EXPECT_TRUE(tooFar.text.find("超出可撤回范围") != std::string::npos);

        // `#N` 是引用入站消息的写法, 用来撤回要明确报错并给出正确写法
        const auto hash = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U10","target":"#2"})"
        );
        XX_TEST_EXPECT_TRUE(hash.status == agentxx::util::ToolStatus::Failed);
        XX_TEST_EXPECT_TRUE(hash.text.find("target=\"-2\"") != std::string::npos);

        // 最近那条一直没被动过: 最后按默认 (target="-1") 撤掉它
        const auto last = co_await callToolResult(
            rootCtx,
            "chatbot_recall_message",
            R"({"chat":"fake_main|private|U10","target":"-1"})"
        );
        XX_TEST_EXPECT_TRUE(last.status == agentxx::util::ToolStatus::Ok);
        XX_TEST_EXPECT_EQ(
            Json::parse(last.text)["recalled"][0].get<std::string>(),
            newestId
        );
    }

    // ===================== 6. 命令: local 直回 / model 进模型 =====================
    {
        // 上一轮的第二次模型请求会忽略本段设置的 tool_calls, 先等干净
        XX_TEST_EXPECT_TRUE(co_await drain());
        // local: 直接出站, 不产生模型调用
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("private", "U1", "/agentxx-cmd info", false, "msg-cmd1"));
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            return concatSentText(outbox).find("人设 assistant") != std::string::npos;
        }));
        // 命令不进模型
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), requestsBefore);
        // 模板里的 {chat} 被渲染成会话 id
        {
            const auto outbox = outboxOf(
                co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":20})")
            );
            bool rendered = false;
            for (const auto& item : outbox) {
                if (!item.contains("text") || !item["text"].is_string()) {
                    continue;
                }
                const auto& text = item["text"].get<std::string>();
                if (text.find("U1") != std::string::npos
                    && text.find("{chat}") == std::string::npos) {
                    rendered = true;
                }
            }
            XX_TEST_EXPECT_TRUE(rendered);
        }

        // 只发根命令 = 帮助: 回一份带命令清单的本地消息, 同样不进模型
        const int beforeHelp = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(
            co_await inject("private", "U1", "/agentxx-cmd", false, "msg-cmd-help")
        );
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            const auto text = concatSentText(outbox);
            return text.find("可用命令") != std::string::npos
                   && text.find("/agentxx-cmd info") != std::string::npos;
        }));
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), beforeHelp);

        // model: 产生一轮模型调用, 输入是 prompt 渲染结果
        daSimSetResponseContent("你好呀");
        const int beforeModel = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(
            co_await inject("private", "U1", "/agentxx-cmd hello 请简短", false, "msg-cmd2")
        );
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > beforeModel;
        }));
        const auto request = lastRequestText();
        XX_TEST_EXPECT_TRUE(request.find("请向") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("请简短") != std::string::npos);
    }

    // ===================== 7. 附件: 图片进输入 + 文本里有附件行 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        const int requestsBefore = g_da_sim_request_count.load();

        Json args = Json::object();
        args["account"]     = "fake_main";
        args["type"]        = "private";
        args["chatId"]      = "U1";
        args["text"]        = "看这张图";
        args["sender"]      = "小张";
        args["msgId"]       = "msg-img";
        args["attachments"] = Json::array(
            {Json{{"kind", "image"},
                  {"url", "https://example.invalid/a.png"},
                  {"fileName", "a.png"},
                  {"mimeType", "image/png"},
                  {"sizeBytes", 1024}}}
        );
        XX_TEST_EXPECT_TRUE(co_await injectJson(args));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        const auto request = lastRequestText();
        // 图片作为多模态附件投给模型 (主程序的 input.attachments)
        XX_TEST_EXPECT_TRUE(request.find("image/png") != std::string::npos
                            || request.find("a.png") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("看这张图") != std::string::npos);
    }

    // ===================== 7c. 普通文件: 内容直接内联进输入 =====================
    //
    // 人设根不一定挂了文件系统插件 (实测常见的 mount.mode: none), 只给本地路径
    // 模型根本读不到。小文本文件必须把正文一起送上去。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        const int requestsBefore = g_da_sim_request_count.load();

        // 造一个真实的本地文本文件
        std::error_code ec;
        const auto dir = std::filesystem::temp_directory_path(ec) / "agentxx-chatbot-inline";
        std::filesystem::create_directories(dir, ec);
        const auto filePath = dir / "note.txt";
        {
            std::ofstream out(filePath, std::ios::binary);
            out << "# inline-marker-title\ninline-marker-body\n";
        }
        const auto  fileSize = std::filesystem::file_size(filePath, ec);
        XX_TEST_EXPECT_TRUE(!ec);
        XX_TEST_EXPECT_TRUE(fileSize > 0);

        Json args = Json::object();
        args["account"] = "fake_main";
        args["type"]    = "private";
        args["chatId"]  = "U2";
        args["text"]    = "这个文件写了什么";
        args["sender"]  = "小张";
        args["msgId"]   = "msg-file-inline";
        args["attachments"] = Json::array(
            {Json{{"kind", "file"},
                  {"localPath", filePath.generic_string()},
                  {"fileName", "note.txt"},
                  {"mimeType", "text/plain"},
                  {"sizeBytes", static_cast<int64_t>(fileSize)}}}
        );
        XX_TEST_EXPECT_TRUE(co_await injectJson(args));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        const auto request = lastRequestText();
        // 文件正文进了模型输入, 而不是只给一个本地路径
        XX_TEST_EXPECT_TRUE(request.find("inline-marker-title") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("inline-marker-body") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("附件内容开始") != std::string::npos);
        // 普通文件永远不作为多模态附件投递 (框架的 MediaType 只有图/音/视)
        XX_TEST_EXPECT_TRUE(request.find("\"type\":\"file\"") == std::string::npos);
    }

    // ===================== 7d. 二进制文件: 不内联, 只给路径 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        const int requestsBefore = g_da_sim_request_count.load();

        std::error_code ec;
        const auto dir = std::filesystem::temp_directory_path(ec) / "agentxx-chatbot-inline";
        std::filesystem::create_directories(dir, ec);
        const auto binPath = dir / "blob.bin";
        {
            // 含 NUL 字节 → 判定为二进制, 不能当文本插入输入
            std::ofstream out(binPath, std::ios::binary);
            const char    raw[] = {'B', 'I', 'N', '\0', 'D', 'A', 'T', 'A'};
            out.write(raw, sizeof(raw));
        }
        const auto binSize = std::filesystem::file_size(binPath, ec);
        XX_TEST_EXPECT_TRUE(!ec);

        Json args = Json::object();
        args["account"] = "fake_main";
        args["type"]    = "private";
        args["chatId"]  = "U3";
        args["text"]    = "这个二进制文件是什么";
        args["sender"]  = "小张";
        args["msgId"]   = "msg-file-binary";
        args["attachments"] = Json::array(
            {Json{{"kind", "file"},
                  {"localPath", binPath.generic_string()},
                  {"fileName", "blob.bin"},
                  {"mimeType", "application/octet-stream"},
                  {"sizeBytes", static_cast<int64_t>(binSize)}}}
        );
        XX_TEST_EXPECT_TRUE(co_await injectJson(args));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        const auto request = lastRequestText();
        // 正文没被插入输入, 但路径给了 (模型可以自己用工具读)
        XX_TEST_EXPECT_TRUE(request.find("附件内容开始") == std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("blob.bin") != std::string::npos);
    }

    // ===================== 7e. 视频: 模型没声明视频输入时不投多模态附件 =====================
    //
    // 背景 (真机上遇到的): QQ 视频被当成多模态附件投上去后, 上游不认 `video_url`
    // 就整轮 HTTP 400, 机器人从此一声不出; 而 base64 视频还会永久留在会话上下文里,
    // 之后每一轮都重发一次。图片/音频同理, 所以三类都按模型声明的能力投递。
    // 切换测试模型声明的多模态能力 (改注册表里的配置; 覆盖会重建 provider)
    auto setModelCaps = [&rootCtx](bool image, bool audio, bool video) {
        if (!rootCtx || !rootCtx->modelRegistry) {
            return;
        }
        auto mc       = rootCtx->modelRegistry->getModelConfig("test-sim");
        mc.imageInput = image;
        mc.audioInput = audio;
        mc.videoInput = video;
        rootCtx->modelRegistry->registerModel("test-sim", mc);
    };
    // 发一条带附件的消息并等一轮模型请求, 返回请求原文
    auto sendWithAttachment = [&](std::string_view chatId,
                                  std::string_view msgId,
                                  std::string_view text,
                                  std::string_view kind,
                                  std::string_view url,
                                  std::string_view fileName,
                                  std::string_view mime) -> asio::awaitable<std::string> {
        Json args = Json::object();
        args["account"]     = "fake_main";
        args["type"]        = "private";
        args["chatId"]      = std::string{chatId};
        args["text"]        = std::string{text};
        args["sender"]      = "小张";
        args["msgId"]       = std::string{msgId};
        args["attachments"] = Json::array(
            {Json{{"kind", std::string{kind}},
                  {"url", std::string{url}},
                  {"fileName", std::string{fileName}},
                  {"mimeType", std::string{mime}},
                  {"sizeBytes", 2048}}}
        );
        const int before = g_da_sim_request_count.load();
        if (!co_await injectJson(args)) {
            co_return std::string{};
        }
        const bool gotNewRequest
            = co_await waitUntil(ex, 60s, [&]() { return g_da_sim_request_count.load() > before; });
        if (!gotNewRequest) {
            co_return std::string{};
        }
        co_return lastRequestText();
    };
    XX_TEST_EXPECT_TRUE(rootCtx && rootCtx->modelRegistry != nullptr);
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        setModelCaps(true, false, false);
        const auto request = co_await sendWithAttachment(
            "U9",
            "msg-video",
            "这个视频里是什么",
            "video",
            "https://example.invalid/b.mp4",
            "b.mp4",
            "video/mp4"
        );
        // 没声明视频输入的模型收不到 video_url (上游会整轮 400)
        XX_TEST_EXPECT_TRUE(request.find("video_url") == std::string::npos);
        // 但正文里有文件名/地址与原因, 模型知道收到了视频、也知道自己没看到内容
        XX_TEST_EXPECT_TRUE(request.find("b.mp4") != std::string::npos);
        // 说明行锚在“计数 + 类型”上: 只看 `video_input = false` 会被提示词里的配置键名或
        // 历史消息误中 (曾经就有用例靠系统提示词里的文档命中而“假通过”)
        XX_TEST_EXPECT_TRUE(request.find("[Unsupport media] 1/视频") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("video_input = false") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("这个视频里是什么") != std::string::npos);

        // 模型声明视频输入后照旧投 (声明了能力的模型不该被一起挡掉)
        setModelCaps(true, false, true);
        const auto requestWithVideo = co_await sendWithAttachment(
            "U9",
            "msg-video-2",
            "再看一遍这个视频",
            "video",
            "https://example.invalid/b.mp4",
            "b.mp4",
            "video/mp4"
        );
        XX_TEST_EXPECT_TRUE(requestWithVideo.find("再看一遍这个视频") != std::string::npos);
        XX_TEST_EXPECT_TRUE(requestWithVideo.find("video_url") != std::string::npos);
        // 注意不能断言「正文里没有 [Unsupport media]」: 上一轮那条消息的说明已经写进
        // 会话上下文, 历史每轮都会重发 —— 只能看本次这一条的正文
        setModelCaps(true, false, false);
    }

    // ===================== 7f. 音频: 没声明 audio_input 时不投 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        const auto request = co_await sendWithAttachment(
            "U2",
            "msg-audio",
            "这段语音说了什么",
            "audio",
            "https://example.invalid/c.wav",
            "c.wav",
            "audio/wav"
        );
        XX_TEST_EXPECT_TRUE(request.find("input_audio") == std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("c.wav") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("[Unsupport media] 1/音频") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("audio_input = false") != std::string::npos);
        // 语音的平台识别文本仍在正文里 (投不投音频都不影响对话)
        XX_TEST_EXPECT_TRUE(request.find("这段语音说了什么") != std::string::npos);
    }

    // ===================== 7g. 图片: 没声明 image_input 时同样不投 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        setModelCaps(false, false, false);
        const auto request = co_await sendWithAttachment(
            "U9",
            "msg-image-off",
            "这张图里是什么",
            "image",
            "https://example.invalid/d.png",
            "d.png",
            "image/png"
        );
        XX_TEST_EXPECT_TRUE(request.find("image_url") == std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("d.png") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("[Unsupport media] 1/图片") != std::string::npos);
        XX_TEST_EXPECT_TRUE(request.find("image_input = false") != std::string::npos);
        // 恢复图片能力 (后面的用例都按“只声明了图片”跑)
        setModelCaps(true, false, false);
    }

    // ===================== 8. 一条回复超长 → 按上限切成多条 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        // 上限 120 码点、maxRepliesPerTurn = 5, 一次给 700 字 → 至少切成 5 段
        std::string longText;
        longText.reserve(2100);
        for (int i = 0; i < 700; ++i) {
            longText += "\u5b57";
        }
        daSimSetToolCalls(
            Json::array(
                {Json{
                    {"index", 0},
                    {"id", "call_chatbot_huge"},
                    {"type", "function"},
                    {"function",
                     Json{
                         {"name", "chatbot_send_message"},
                         {"arguments", Json{{"text", longText}}.dump()},
                     }},
                }}
            ),
            1
        );
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("private", "U3", "背课文", false, "msg-huge"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        // 一轮最多 5 条: 队列里出现 5 条该会话的出站
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            size_t count = 0;
            for (const auto& item : outbox) {
                if (item.value("chatId", std::string{}) != "U3") {
                    continue;
                }
                if (!item.contains("text") || !item["text"].is_string()) {
                    continue;
                }
                if (item["text"].get<std::string>().find("\u5b57") != std::string::npos) {
                    ++count;
                }
            }
            return count >= 5;
        }));
        // 每段都不超过上限 (含分段标记的少量余量, 这里只查明显超限)
        {
            const auto outbox = outboxOf(
                co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")
            );
            bool tooLong = false;
            for (const auto& item : outbox) {
                if (item.value("chatId", std::string{}) != "U3") {
                    continue;
                }
                if (!item.contains("text") || !item["text"].is_string()) {
                    continue;
                }
                if (item["text"].get<std::string>().size() > 400) {
                    tooLong = true;
                }
            }
            XX_TEST_EXPECT_FALSE(tooLong);
        }
    }

    // ===================== 9. alreadySent 额度: maxRepliesPerTurn 生效 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        // 一轮里连调 7 次 → 第 6 次起报「已发满」
        Json calls = Json::array();
        for (int i = 0; i < 7; ++i) {
            calls.push_back(Json{
                {"index", i},
                {"id", fmt::format("call_quota_{}", i)},
                {"type", "function"},
                {"function",
                 Json{{"name", "chatbot_send_message"},
                      {"arguments", Json{{"text", fmt::format("第 {} 条", i + 1)}}.dump()}}},
            });
        }
        daSimSetToolCalls(calls, 1);
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("private", "U4", "说七件事", false, "msg-quota"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        // 出站不超过 5 条
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            size_t count = 0;
            for (const auto& item : outbox) {
                if (item.value("chatId", std::string{}) == "U4"
                    && !item.value("text", std::string{}).empty()) {
                    ++count;
                }
            }
            return count >= 5;
        }));
        const auto outbox = outboxOf(
            co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")
        );
        size_t quotaCount = 0;
        for (const auto& item : outbox) {
            if (item.value("chatId", std::string{}) == "U4"
                && !item.value("text", std::string{}).empty()) {
                ++quotaCount;
            }
        }
        XX_TEST_EXPECT_TRUE(quotaCount <= 5);
    }

    // ===================== 10. mention 立即唤醒 + 被动回复 id =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(
            Json::array(
                {Json{
                    {"index", 0},
                    {"id", "call_chatbot_group"},
                    {"type", "function"},
                    {"function",
                     Json{{"name", "chatbot_send_message"},
                          {"arguments", R"({"text":"群里收到, 回你一句。"})"}}},
                }}
            ),
            1
        );
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "@机器人 在吗", true, "msg-g10"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            return concatSentText(outbox).find("群里收到") != std::string::npos;
        }));
        // 被 @ 的那条 (最后一条) 就是被动回复 id
        const auto outbox = outboxOf(
            co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")
        );
        bool matched = false;
        for (const auto& item : outbox) {
            const auto text = item.value("text", std::string{});
            if (text.find("群里收到") == std::string::npos) {
                continue;
            }
            matched = true;
            XX_TEST_EXPECT_EQ(item.value("passiveTo", std::string{}), std::string{"msg-g10"});
            XX_TEST_EXPECT_EQ(item.value("passiveSeq", -1), 1);
        }
        XX_TEST_EXPECT_TRUE(matched);
    }

    // ===================== 11. 工具查询面: history / chat_info / set_mode =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        // history: 拿到之前投过的那些原文 (含被 mention 过滤掉的群消息)
        const auto history = co_await callTool(
            rootCtx,
            "chatbot_history",
            R"({"chat":"fake_main|group|G1","limit":20})"
        );
        XX_TEST_EXPECT_TRUE(history.find("群里的第一句") != std::string::npos);
        XX_TEST_EXPECT_TRUE(history.find("@机器人") != std::string::npos);

        // chat_info: 路由/模式/通道/计数都在
        const auto info = Json::parse(
            co_await callTool(rootCtx, "chatbot_chat_info", R"({"chat":"fake_main|group|G1"})")
        );
        XX_TEST_EXPECT_EQ(info.value("persona", std::string{}), std::string{"assistant"});
        XX_TEST_EXPECT_EQ(info.value("chatType", std::string{}), std::string{"group"});
        XX_TEST_EXPECT_EQ(info.value("mode", std::string{}), std::string{"mention"});
        XX_TEST_EXPECT_TRUE(info.value("received", int64_t{0}) >= 0);
        XX_TEST_EXPECT_TRUE(info.value("counters", Json::object()).is_object());

        // 不属于任何人设的会话被拒 (看状态)
        const auto rejected = co_await callToolResult(
            rootCtx,
            "chatbot_chat_info",
            R"({"chat":"fake_main|group|NOT_MINE"})"
        );
        XX_TEST_EXPECT_TRUE(rejected.status == agentxx::util::ToolStatus::Failed);

        // set_mode 改成 always → 后续无 @ 也投递 (运行期生效)
        const auto changed = Json::parse(
            co_await callTool(
                rootCtx,
                "chatbot_set_mode",
                R"({"chat":"fake_main|group|G1","mode":"always"})"
            )
        );
        XX_TEST_EXPECT_EQ(changed.value("mode", std::string{}), std::string{"always"});
        const auto infoAfter = Json::parse(
            co_await callTool(rootCtx, "chatbot_chat_info", R"({"chat":"fake_main|group|G1"})")
        );
        XX_TEST_EXPECT_EQ(infoAfter.value("mode", std::string{}), std::string{"always"});

        // always 生效: 无 @ 的新消息也会投递
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("");
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "改成 always 之后的一句", false, "msg-always"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));

        // 改回 mention (不影响后面的用例)
        co_await callTool(
            rootCtx,
            "chatbot_set_mode",
            R"({"chat":"fake_main|group|G1","mode":"mention"})"
        );
    }

    // ===================== 12. 兜底发送: 模型只输出正文不调工具 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("这句是正文, 没有调工具。");
        const int requestsBefore = g_da_sim_request_count.load();

        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "@机器人 直接说一句", true, "msg-fb1"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        // `fallbackReply` 默认 mention: 被 @ 时把最后一段正文兜底发出 (不必调工具)
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            return concatSentText(outbox).find("这句是正文") != std::string::npos;
        }));
        // 兜底发送被计数 (outbound.fallback 或者 chat_info 的 sent 增长)
        const auto info = Json::parse(
            co_await callTool(rootCtx, "chatbot_chat_info", R"({"chat":"fake_main|group|G1"})")
        );
        XX_TEST_EXPECT_TRUE(
            info.value("counters", Json::object()).value("sent", int64_t{0}) >= 1
        );
    }

    // ===================== 12b. 兜底发送: always 会话没被 @ 也要发 =====================
    //
    // 只按“本轮是否被 @”决定要不要兜底, 会把 always 会话里没 @ 的那一轮整段丢掉:
    // 模型把回答写在正文里、没调工具时, 群里一个字都发不出去 (表现为“@ 了才回”)。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        co_await callTool(
            rootCtx,
            "chatbot_set_mode",
            R"({"chat":"fake_main|group|G1","mode":"always"})"
        );
        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("always 模式下没被 @ 的正文。");
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "没 @ 的一句话", false, "msg-fb2"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, rootCtx, [](const Json& outbox) {
            return concatSentText(outbox).find("always 模式下没被 @ 的正文") != std::string::npos;
        }));
        XX_TEST_EXPECT_TRUE(co_await drain());
        // 改回 mention (不影响后面的用例)
        co_await callTool(
            rootCtx,
            "chatbot_set_mode",
            R"({"chat":"fake_main|group|G1","mode":"mention"})"
        );
    }

    // ===================== 12c. 静默标记: 正文只是「（保持安静）」时什么都不发 =====================
    //
    // 被要求「这轮别说话」时, 模型常常不调工具、只在正文写一句括号备注。兜底发送会把
    // 这句当回复发到群里 (群里看到「（保持安静）」)。插件认静默标记, 命中就跳过兜底。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        auto sentOf = [](const std::string& info) {
            try {
                return Json::parse(info)
                    .value("counters", Json::object())
                    .value("sent", int64_t{0});
            } catch (const std::exception&) {
                return int64_t{-1};
            }
        };
        const int64_t sentBefore
            = sentOf(co_await callTool(rootCtx, "chatbot_chat_info", R"({"chat":"fake_main|group|G1"})"));

        daSimSetToolCalls(Json::array(), 0);
        daSimSetResponseContent("（保持安静）");
        const int requestsBefore = g_da_sim_request_count.load();
        XX_TEST_EXPECT_TRUE(co_await inject("group", "G1", "@机器人 我们在聊别的", true, "msg-fb3"));
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return g_da_sim_request_count.load() > requestsBefore;
        }));
        XX_TEST_EXPECT_TRUE(co_await drain());

        // 没有发出任何内容: 会话的 sent 计数不变, 出站记录里也没有这句
        const int64_t sentAfter
            = sentOf(co_await callTool(rootCtx, "chatbot_chat_info", R"({"chat":"fake_main|group|G1"})"));
        XX_TEST_EXPECT_EQ(sentAfter, sentBefore);
        XX_TEST_EXPECT_TRUE(
            concatSentText(outboxOf(co_await callTool(rootCtx, "chatbot_debug_outbox", R"({"limit":50})")))
                .find("保持安静") == std::string::npos
        );
        // 显式调工具、但正文就是标记: 同样不发, 工具结果里说明一句
        const auto toolResult = co_await callTool(
            rootCtx,
            "chatbot_send_message",
            R"({"text":"[静默]","chat":"fake_main|group|G1"})"
        );
        XX_TEST_EXPECT_TRUE(toolResult.find("静默标记") != std::string::npos);
    }

    // ===================== 13b. 后台任务: 工具提交/查询/取消 + 命令入口 =====================
    //
    // 走真实流程: 工具 → 插件 SDK 的 submit_async_work → 主程序任务表 → 任务事件
    // → 插件 io 线程记账。这里只断言**业务层能看到的信息** (受理应答、清单、取消),
    // 任务本身能不能跑完取决于有没有可用模型, 不在本用例的验收范围。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        auto root = rootOf(host, kOwner);
        XX_TEST_EXPECT_TRUE(root != nullptr);
        if (root) {
            auto taskCtx = root->getContext();
            XX_TEST_EXPECT_TRUE(taskCtx != nullptr);
            if (taskCtx) {
                auto hasTool = taskCtx->toolRegistry->contains("chatbot_task");
                XX_TEST_EXPECT_TRUE(hasTool);

                // 一开始没有任务
                const auto emptyList = co_await callTool(
                    taskCtx,
                    "chatbot_task",
                    R"({"op":"list","chat":"fake_main|group|G1"})"
                );
                XX_TEST_EXPECT_TRUE(emptyList.find("还没有后台任务") != std::string::npos);

                // 提交: 应答里带任务 id
                Json submitArgs   = Json::object();
                submitArgs["op"]     = "submit";
                submitArgs["chat"]   = "fake_main|group|G1";
                submitArgs["prompt"] = "在后台把 1 到 3 求和, 只回结果";
                submitArgs["title"]  = "求和";
                const auto submitted
                    = co_await callTool(taskCtx, "chatbot_task", submitArgs.dump());
                XX_TEST_EXPECT_TRUE(submitted.find("已受理后台任务") != std::string::npos);

                // 从应答里取出 `async-N`
                std::string asyncId;
                if (const auto pos = submitted.find("async-"); pos != std::string::npos) {
                    auto end = pos;
                    while (end < submitted.size()
                           && ((submitted[end] >= '0' && submitted[end] <= '9')
                               || submitted[end] == '-' || (submitted[end] >= 'a'
                                                            && submitted[end] <= 'z'))) {
                        ++end;
                    }
                    asyncId = submitted.substr(pos, end - pos);
                }
                XX_TEST_EXPECT_FALSE(asyncId.empty());

                if (!asyncId.empty()) {
                    // 清单与详情都能看到它
                    const auto list = co_await callTool(
                        taskCtx,
                        "chatbot_task",
                        R"({"op":"list","chat":"fake_main|group|G1"})"
                    );
                    XX_TEST_EXPECT_TRUE(list.find(asyncId) != std::string::npos);

                    Json statusArgs = Json::object();
                    statusArgs["op"]   = "status";
                    statusArgs["chat"] = "fake_main|group|G1";
                    statusArgs["id"]   = asyncId;
                    const auto status
                        = co_await callTool(taskCtx, "chatbot_task", statusArgs.dump());
                    XX_TEST_EXPECT_TRUE(status.find(asyncId) != std::string::npos);

                    // 取消: 任务可能已经被撤下或已经跑完, 两种应答都算正常
                    Json cancelArgs = Json::object();
                    cancelArgs["op"]   = "cancel";
                    cancelArgs["chat"] = "fake_main|group|G1";
                    cancelArgs["id"]   = asyncId;
                    const auto canceled
                        = co_await callTool(taskCtx, "chatbot_task", cancelArgs.dump());
                    XX_TEST_EXPECT_TRUE(
                        canceled.find("已取消") != std::string::npos
                        || canceled.find("已经结束") != std::string::npos
                    );
                }

                // 命令入口: `/agentxx-cmd task list` 直接回一条本地消息
                // (不断言"不进模型": 上面那个后台任务可能正在跑模型, 计数会被它推高;
                //  "命令不进模型" 已由第 6 段的 `/agentxx-cmd info` 验过)
                XX_TEST_EXPECT_TRUE(co_await inject(
                    "private",
                    "U1",
                    "/agentxx-cmd task list",
                    false,
                    "msg-task-cmd"
                ));
                XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, taskCtx, [](const Json& outbox) {
                    const auto text = concatSentText(outbox);
                    return text.find("后台任务") != std::string::npos;
                }));
                // 用法提示: 不带子命令时给 help 样式的说明
                XX_TEST_EXPECT_TRUE(co_await inject(
                    "private",
                    "U1",
                    "/agentxx-cmd task",
                    false,
                    "msg-task-usage"
                ));
                XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, taskCtx, [](const Json& outbox) {
                    return concatSentText(outbox).find("task submit") != std::string::npos;
                }));
            }
        }
        XX_TEST_EXPECT_TRUE(co_await drain());
    }


    // ===================== 12b. 一轮在跑时的新消息: 按 next-step 插进本轮 =====================
    //
    // 以前 `flush()` 见通道忙就把这批消息攒在聚合缓冲里等 TURN_END，一轮跑得久时
    // 模型整轮都看不到群里新说的话。现在按 `delivery: next-step` 投，主程序在下一个
    // modelcall 边界把它写进上下文 —— 这一轮的下一次请求里就能看到。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        auto root = rootOf(host, kOwner);
        XX_TEST_EXPECT_TRUE(root != nullptr);
        if (root) {
            auto ctx = root->getContext();
            XX_TEST_EXPECT_TRUE(ctx != nullptr);
            if (ctx) {
                // 让这一轮有两次 modelcall: 第一次回一个无害的工具调用 (chat_info)
                daSimSetToolCalls(
                    Json::array(
                        {Json{
                            {"index", 0},
                            {"id", "call_next_step_info"},
                            {"type", "function"},
                            {"function",
                             Json{{"name", "chatbot_chat_info"},
                                  {"arguments", R"({"chat":"fake_main|private|U3"})"}}},
                        }}
                    ),
                    1
                );
                daSimSetResponseContent("");
                // 模型回得慢: 留出"一轮还在跑"的窗口
                daSimSetDelayMs(1200);

                const int requestsBefore = g_da_sim_request_count.load();
                XX_TEST_EXPECT_TRUE(co_await inject(
                    "private",
                    "U3",
                    "第一句: 你现在忙吗",
                    false,
                    "msg-ns-1"
                ));
                // 等这一轮真的跑起来 (按 sessionId 找通道: 同一个人设下已有多个通道)
                XX_TEST_EXPECT_TRUE(co_await waitChatBusy(
                    ex,
                    30s,
                    ctx,
                    mgr,
                    "fake_main|private|U3",
                    true
                ));
                XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 30s, [&]() {
                    // 通道先忙起来 (TURN_START), 请求随后才发出: 等它真的到模拟器
                    return g_da_sim_request_count.load() > requestsBefore;
                }));
                const int requestsAfterStart = g_da_sim_request_count.load();

                // 一轮在跑时再来一条 (私聊 always: 静默窗口过后就投)
                XX_TEST_EXPECT_TRUE(co_await inject(
                    "private",
                    "U3",
                    "第二句: 顺便看下这个",
                    false,
                    "msg-ns-2"
                ));
                // 投递方式必须是 next-step (插进本轮), 不是等 TURN_END 的新一轮
                XX_TEST_EXPECT_TRUE(co_await waitInjectedCount(
                    ex,
                    30s,
                    ctx,
                    "fake_main|private|U3",
                    1
                ));

                // 这一轮的下一次 modelcall 里就该有它 (不用等这一轮结束)
                XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
                    if (g_da_sim_request_count.load() <= requestsAfterStart) {
                        return false;
                    }
                    const auto requests = daSimRequestsSnapshot();
                    for (size_t i = requests.size(); i > 0; --i) {
                        const auto& req = requests[i - 1];
                        const auto  text = req.dump();
                        if (text.find("第二句: 顺便看下这个") != std::string::npos) {
                            return true;
                        }
                    }
                    return false;
                }));

                // 缓冲里不该攒着它 (以前会攒到 TURN_END)
                {
                    Json        checkArgs = Json::object();
                    checkArgs["chat"]     = "fake_main|private|U3";
                    const auto  checkJson = checkArgs.dump();
                    const auto  info      = Json::parse(
                        co_await callTool(ctx, "chatbot_chat_info", checkJson)
                    );
                    XX_TEST_EXPECT_EQ(info.value("buffered", int64_t{-1}), int64_t{0});
                }

                // 等这一轮收尾, 再把模拟器恢复成"即时返回"
                XX_TEST_EXPECT_TRUE(co_await waitChatBusy(
                    ex,
                    60s,
                    ctx,
                    mgr,
                    "fake_main|private|U3",
                    false
                ));
                daSimSetDelayMs(0);
                XX_TEST_EXPECT_TRUE(co_await drain());
            }
        }
    }

    // ===================== 12c. 被动回复过期 → 自动改发 @ 的主动消息 =====================
    //
    // 模型跑完长任务再回复时，引用的 `msg_id` 可能已经过了平台的被动回复窗口。
    // 以前只记一条失败日志 (消息丢掉); 现在自动改发主动消息、把原说话人 @ 回来，
    // 并把结果与警告交回模型 (`chatbot_send_message` 的返回)。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());
        auto root = rootOf(host, kOwner);
        XX_TEST_EXPECT_TRUE(root != nullptr);
        if (root) {
            auto ctx = root->getContext();
            XX_TEST_EXPECT_TRUE(ctx != nullptr);
            if (ctx) {
                daSimSetDelayMs(0);
                // 假平台: 带 msg_id 的被动回复一律按"窗口过期"失败
                const auto switchOn = co_await callTool(
                    ctx,
                    "chatbot_debug_platform",
                    R"({"op":"expire_passive","value":true})"
                );
                XX_TEST_EXPECT_TRUE(switchOn.find("expire_passive") != std::string::npos);

                const std::string marker = "过期了也要发出去这句";
                daSimSetToolCalls(
                    Json::array(
                        {Json{
                            {"index", 0},
                            {"id", "call_expired_send"},
                            {"type", "function"},
                            {"function",
                             Json{{"name", "chatbot_send_message"},
                                  {"arguments", Json{{"text", marker}}.dump()}}},
                        }}
                    ),
                    1
                );
                daSimSetResponseContent("");

                const int requestsBefore = g_da_sim_request_count.load();
                Json      args           = Json::object();
                args["account"]         = "fake_main";
                args["type"]            = "group";
                args["chatId"]          = "G1";
                args["text"]            = "@机器人 说句话";
                args["sender"]          = "小张";
                args["senderMentionId"] = "member-zhang";
                args["mentionedMe"]     = true;
                args["msgId"]           = "msg-expire-1";
                XX_TEST_EXPECT_TRUE(co_await injectJson(args));
                XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
                    return g_da_sim_request_count.load() > requestsBefore;
                }));

                // 平台只记录"真的发出去了"的消息: 被拒的那条 (带 msg_id) 不在其中,
                // 所以这里应当只有一条 —— 而且必须是改发后的主动消息 (@ 了原说话人)
                XX_TEST_EXPECT_TRUE(co_await waitOutbox(ex, 30s, ctx, [&](const Json& outbox) {
                    int matched = 0;
                    for (const auto& item : outbox) {
                        if (item.value("text", std::string{}).find(marker) != std::string::npos) {
                            ++matched;
                        }
                    }
                    return matched >= 1;
                }));
                {
                    const auto outbox = outboxOf(
                        co_await callTool(ctx, "chatbot_debug_outbox", R"({"limit":50})")
                    );
                    std::vector<Json> matched;
                    for (const auto& item : outbox) {
                        if (item.value("text", std::string{}).find(marker) != std::string::npos) {
                            matched.push_back(item);
                        }
                    }
                    XX_TEST_EXPECT_EQ(matched.size(), size_t{1});
                    if (!matched.empty()) {
                        // 降级那条: 没有被动 id, 改成 @ 原说话人
                        XX_TEST_EXPECT_TRUE(matched[0].value("passiveTo", std::string{}).empty());
                        XX_TEST_EXPECT_EQ(matched[0].value("passiveSeq", -1), 0);
                        XX_TEST_EXPECT_EQ(
                            matched[0].value("mentionOpenId", std::string{}),
                            std::string{"member-zhang"}
                        );
                        XX_TEST_EXPECT_EQ(
                            matched[0].value("mentionName", std::string{}),
                            std::string{"小张"}
                        );
                    }
                }
                // 工具返回里带警告 (模型在下一段请求里能看到, 不必等人工排查)
                XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
                    const auto requests = daSimRequestsSnapshot();
                    for (const auto& req : requests) {
                        const auto text = req.dump();
                        if (text.find("msg_id 已过期") != std::string::npos
                            && text.find("已改为主动消息重发") != std::string::npos) {
                            return true;
                        }
                    }
                    return false;
                }));
                // 计数: 全局出站里记录了一次"被动过期改 @"
                {
                    const auto status = Json::parse(co_await callTool(ctx, "chatbot_status"));
                    XX_TEST_EXPECT_TRUE(
                        status.value("outbound", Json::object())
                            .value("passiveFallback", int64_t{0})
                        >= 1
                    );
                }

                // 关掉开关: 后面的用例照常发被动回复
                const auto switchOff = co_await callTool(
                    ctx,
                    "chatbot_debug_platform",
                    R"({"op":"expire_passive","value":false})"
                );
                XX_TEST_EXPECT_TRUE(switchOff.find("expire_passive") != std::string::npos);
                XX_TEST_EXPECT_TRUE(co_await drain());
            }
        }
    }

    // ===================== 13. 禁用 → 启用: 工具与人设根恢复 =====================
    //
    // 禁用 = 框架移除注册 + 拆挂载 + 投递 stop (插件在自己 stop 里卸人设根);
    // 启用 = 先补齐 stop 再投递 start (插件重新声明注册) + 重新挂载
    // (agent 级注册都在插件的 mount 回调里)。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());

        // ---- 禁用: 工具、人设根、通道全部撤掉 ----
        co_await mgr->disable(kOwner);
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            return rootOf(host, kOwner) == nullptr && host->rootCount() == size_t{0};
        }));
        XX_TEST_EXPECT_FALSE(primaryCtx->toolRegistry->contains("chatbot_send_message"));
        XX_TEST_EXPECT_TRUE(channelOfPrefix(mgr, "chatbot_assistant_") == nullptr);

        // ---- 启用: 人设根与工具回来 ----
        co_await mgr->enable(kOwner);
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
            auto root = rootOf(host, kOwner);
            if (!root) {
                return false;
            }
            auto ctx = root->getContext();
            return ctx && ctx->toolRegistry && ctx->toolRegistry->contains("chatbot_send_message");
        }));
        auto restoredRoot = rootOf(host, kOwner);
        XX_TEST_EXPECT_TRUE(restoredRoot != nullptr);
        if (restoredRoot) {
            auto restoredCtx = restoredRoot->getContext();
            XX_TEST_EXPECT_TRUE(restoredCtx != nullptr);
            if (restoredCtx) {
                for (const auto* name : {"chatbot_send_message",
                                         "chatbot_history",
                                         "chatbot_chat_info",
                                         "chatbot_status",
                                         "chatbot_set_mode",
                                         "chatbot_recall_message",
                                         "chatbot_debug_inject",
                                         "chatbot_debug_outbox",
                                         "chatbot_debug_platform"}) {
                    XX_TEST_EXPECT_TRUE(restoredCtx->toolRegistry->contains(name));
                }
                // 恢复后确实还能跑一轮: 注入一条 → 模型请求 → 兜底发送
                daSimSetToolCalls(Json::array(), 0);
                daSimSetResponseContent("重启之后的回复");
                const int requestsBefore = g_da_sim_request_count.load();
                Json      args           = Json::object();
                args["account"]          = "fake_main";
                args["type"]             = "group";
                args["chatId"]           = "G1";
                args["text"]             = "@机器人 重启后还在吗";
                args["sender"]           = "小张";
                args["mentionedMe"]      = true;
                args["msgId"]            = "msg-after-enable";
                const auto injected
                    = co_await callTool(restoredCtx, "chatbot_debug_inject", args.dump());
                bool injectedOk = false;
                try {
                    injectedOk = Json::parse(injected).value("accepted", false);
                } catch (const std::exception&) {
                    injectedOk = false;
                }
                XX_TEST_EXPECT_TRUE(injectedOk);
                XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
                    return g_da_sim_request_count.load() > requestsBefore;
                }));
                XX_TEST_EXPECT_TRUE(
                    co_await waitOutbox(ex, 30s, restoredCtx, [](const Json& outbox) {
                        return concatSentText(outbox).find("重启之后的回复") != std::string::npos;
                    })
                );
            }
        }
    }

    // ===================== 14. 快速往返: 禁用后不等完成就启用 =====================
    //
    // 面板/命令行上是"点了禁用又点启用": 两个入口都是同步的, stop 事务还在队列里
    // 就被 enable 追上了。框架会让这次 stop 作废 (实例已重新启用), 启用事务负责
    // 先把欠着的 stop 补齐再 start, 这里确认工具与人设根都能回来。
    {
        XX_TEST_EXPECT_TRUE(co_await drain());

        for (int round = 1; round <= 2; ++round) {
            co_await mgr->disable(kOwner);
            co_await mgr->enable(kOwner);
            XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 60s, [&]() {
                auto root = rootOf(host, kOwner);
                if (!root) {
                    return false;
                }
                auto ctx = root->getContext();
                return ctx && ctx->toolRegistry
                       && ctx->toolRegistry->contains("chatbot_send_message");
            }));
            auto root = rootOf(host, kOwner);
            XX_TEST_EXPECT_TRUE(root != nullptr);
            if (root) {
                auto ctx = root->getContext();
                XX_TEST_EXPECT_TRUE(ctx != nullptr);
                if (ctx) {
                    XX_TEST_EXPECT_TRUE(ctx->toolRegistry->contains("chatbot_debug_inject"));
                }
            }
            TEST_INFO << "快速往返第 " << round << " 轮: 根数=" << host->rootCount() << std::endl;
            XX_TEST_EXPECT_EQ(host->rootCount(), size_t{1});
        }
    }

    // ===================== 15. 卸载插件 → 通道关闭、根回收 =====================
    {
        XX_TEST_EXPECT_TRUE(co_await mgr->unloadAsync("agentxx_chatbot", 20s));
        XX_TEST_EXPECT_TRUE(channelOfPrefix(mgr, "chatbot_assistant_") == nullptr);
        XX_TEST_EXPECT_TRUE(co_await waitUntil(ex, 20s, [&]() {
            return host->rootCount() == size_t{0};
        }));
        XX_TEST_EXPECT_TRUE(rootOf(host, kOwner) == nullptr);
        XX_TEST_EXPECT_FALSE(primaryCtx->toolRegistry->contains("chatbot_send_message"));
        XX_TEST_EXPECT_TRUE(mgr->list().empty());
    }

    co_await mgr->unmountAgentAsync(primaryCtx->agentId);
    XX_TEST_EXPECT_TRUE(co_await mgr->shutdownAsync(10s));
    primaryCtx->pluginMount.reset();
}

} // namespace

// ===========================================================================
// 入口
// ===========================================================================

asio::awaitable<TestResult> run_plugin_example_chatbot_tests() {
    g_cb_passed = 0;
    g_cb_failed = 0;

    const auto pluginDir = findPluginDir("agentxx_chatbot");
    XX_TEST_EXPECT_TRUE(!pluginDir.empty());
    if (pluginDir.empty()) {
        co_return TestResult{g_cb_passed, g_cb_failed};
    }

    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);
    daSimSetResponseContent("");
    daSimSetToolCalls(Json::array(), 0);
    daSimSetDelayMs(0);

    auto io   = std::make_shared<asio::io_context>();
    auto work = asio::make_work_guard(*io);
    auto fut  = asio::co_spawn(*io, runBody(io, baseUrl, pluginDir), asio::use_future);
    std::thread ioThread([io]() {
        io->run();
    });

    try {
        fut.get();
    } catch (const std::exception& e) {
        TEST_FAIL << "plugin_example_chatbot body threw: " << e.what() << std::endl;
        g_cb_failed++;
    }

    work.reset();
    io->stop();
    if (ioThread.joinable()) {
        ioThread.join();
    }
    std::cout << "[INFO] example_chatbot done: passed=" << g_cb_passed
              << " failed=" << g_cb_failed << std::endl;
    co_return TestResult{g_cb_passed, g_cb_failed};
}

} // namespace test
} // namespace agentxx
