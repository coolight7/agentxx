#include "agentxx-test/core/test_agent.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/session_server_agent_io.h"
#include "agentxx/agent/prompt.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/nodes/graph_conditions.h"
#include "agentxx/plugin/plugin_manager.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "asio/this_coro.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx/http_client.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_da_passed = 0;
int g_da_failed = 0;

/// 权限路径期望值 (与 PermissionMiddlewareHandle::normalizePermissionPath 一致):
/// 展开 `~`、按进程工作目录绝对化、Unix 分隔符; Windows 上文件系统大小写不敏感,
/// 权限路径统一转小写
/// - Windows 上 `/data/outside.txt` 是根相对路径 (无盘符), 会被解析到当前盘符下
///   (如 `D:/data/outside.txt`), 故期望值不能直接写 POSIX 形态
std::string expectPermissionPath(std::string_view path) {
    std::string s = utilxx_base::toUnixStandardPath(utilxx_base::toCurrentSystemAbsolutePath(path));
#if XX_IS_WIN_D
    utilxx_base::toLowerSelf(s);
#endif
    return s;
}
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_da_passed
#define XX_TEST_FAILED g_da_failed

namespace agentxx {
namespace test {

/// 测试用 IO: 记录 sendToPeer 产出的事件与 getInput 调用，供验证使用
/// - 由 BaseAgent 直接驱动 (无 transport/无真实对端), 覆写 sendToPeer 拦截记录事件
class TestAgentIO : public agentxx::agent::AgentIOBase {
public:

    std::vector<agentxx::agent::WireDelta> deltas;
    std::atomic<int>                       deltaCount{0};
    std::atomic<int>                       syncCount{0};
    bool                                   failGetInput = false;

    void sendToPeer(agentxx::agent::WireMessage msg) override {
        std::visit(
            [this](auto&& m) {
                using T = std::decay_t<decltype(m)>;
                if constexpr (std::is_same_v<T, agentxx::agent::WireDelta>) {
                    deltas.push_back(std::move(m));
                    deltaCount++;
                } else if constexpr (std::is_same_v<T, agentxx::agent::WireSyncPayload>) {
                    syncCount++;
                }
            },
            std::move(msg)
        );
    }

    // 被动接收回调: 测试中不会被调用 (无对端消息), 空实现满足纯虚约定
    void onDelta(const agentxx::agent::WireDelta& /*delta*/) override {}

    void onSync(const agentxx::agent::WireSyncPayload& /*payload*/) override {}

    asio::awaitable<std::optional<std::string>> getInput() override {
        if (failGetInput) {
            co_return std::nullopt;
        }
        co_return std::string{"test_input"};
    }

    asio::awaitable<utilxx_base::Json> handleInterrupt(
        std::string_view /*sessionId*/,
        std::string_view /*interruptNode*/,
        std::string_view /*interruptValue*/,
        std::string_view /*interruptArgJson*/
    ) override {
        // 中断结果恒为对象形态 {"values": {控件 id: 值}} (客户端约定)
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json::object());
    }
};

/// 测试用权限应答 IO: 记录权限询问次数, 默认应答允许 (模拟客户端权限询问)
class PermissionTestIO : public agentxx::agent::AgentIOBase {
public:

    std::atomic<int> permissionCalls{0};
    std::string      lastTarget;
    std::string      lastUiDescText;

    void sendToPeer(agentxx::agent::WireMessage /*msg*/) override {}

    void onDelta(const agentxx::agent::WireDelta& /*delta*/) override {}

    void onSync(const agentxx::agent::WireSyncPayload& /*payload*/) override {}

    asio::awaitable<std::optional<std::string>> getInput() override {
        co_return std::nullopt;
    }

    asio::awaitable<utilxx_base::Json> handleInterrupt(
        std::string_view /*sessionId*/,
        std::string_view interruptNode,
        std::string_view /*interruptValue*/,
        std::string_view interruptArgJson
    ) override {
        if (interruptNode == "permission") {
            permissionCalls++;
            auto parsed = utilxx_base::Json::parse(interruptArgJson);
            if (parsed.is_object()) {
                if (parsed.contains("arg") && parsed["arg"].is_object()) {
                    lastTarget = parsed["arg"].value("target", std::string{});
                }
                if (parsed.contains("ui") && parsed["ui"].is_object()) {
                    // 描述块: 目标路径为 hint 色文本块 (权限卡片预设生成)
                    auto blocks = parsed["ui"].value("blocks", utilxx_base::Json::array());
                    for (const auto& block : blocks) {
                        if (block.value("kind", "") == "text"
                            && block.value("color", "") == "hint") {
                            lastUiDescText = block.value("text", std::string{});
                            break;
                        }
                    }
                }
            }
            co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json{
                {"decision", "true"},
                {"remember", false },
            });
        }
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json::object());
    }
};

/// 模拟 tools 节点 start 阶段抛异常的中间件
/// (验证 Toolcall 拦截普通异常后, agent 基于错误消息继续运行)
class ThrowToolcallStartMiddleware
    : public agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState> {
public:

    using Base
        = agentxx::middleware::MiddlewareWrapHandle<agentxx::middleware::BaseMiddlewareState>;

    ThrowToolcallStartMiddleware(std::weak_ptr<agentxx::agent::AgentContext> agentContext) :
        Base(
            "ThrowToolcallStart",
            agentContext,
            agentxx::middleware::MiddlewareHooks{
                // onToolcallStart: 每次 tools 节点 start 阶段抛出异常
                .onToolcallStart = [](neograph::graph::NodeInput&) -> asio::awaitable<void> {
                    throw std::runtime_error("simulated toolcall start failure");
                },
            }
        ) {}
};

// ===========================================================================
// 增强版 LLM 模拟器的实现
// ===========================================================================
// 所有量的读写都在包装内部加锁 (说明见 test_agent.h 的 DaSimValue)
DaSimValue<std::string> g_da_sim_response_content{
    std::string{"Hello! I am a simulated LLM response for testing."}
};
DaSimValue<int>               g_da_sim_prompt_tokens{100};
DaSimValue<int>               g_da_sim_completion_tokens{50};
DaSimValue<utilxx_base::Json> g_da_sim_tool_calls{utilxx_base::Json::array()};
DaSimValue<std::string>       g_da_sim_reasoning_content{std::string{}};
DaSimValue<int>               g_da_sim_delay_ms{0};
DaSimValue<utilxx_base::Json> g_da_sim_last_request{utilxx_base::Json::object()};
/// 按到达顺序记录所有 /chat/completions 请求 (供测试断言多次请求)
DaSimValue<std::vector<utilxx_base::Json>> g_da_sim_requests{};
/// 累计请求计数 (每次 /chat/completions 请求递增, 含失败请求), 供测试验证调用次数
/// - 原子量: 服务线程递增前已写入请求记录
std::atomic<int> g_da_sim_request_count{0};
/// 剩余失败次数: >0 时接下来的请求直接返回 HTTP 500 并递减, 用于模拟 LLM API 持续失败
DaSimValue<int> g_da_sim_fail_count{0};
/// 失败响应的 HTTP 状态码 (0 = 默认 500) 与响应体 (空 = 默认错误文本)
/// - 供测试验证"任何错误都重试": 401 与 400+上下文超限字样都只会按普通失败重试,
///   没有"不可重试"的类别, 也不会触发压缩
DaSimValue<int>         g_da_sim_fail_status{0};
DaSimValue<std::string> g_da_sim_fail_body{std::string{}};
/// 前 N 次请求返回 tool_calls (之后返回纯文本); -1 = 不限制 (旧行为)
/// - 供嵌套委派等"先工具后文本"的多请求序列测试; 由测试显式设置并在
///   结束时恢复 -1 (响应 handler 处理递减, 不自动重置)
DaSimValue<int> g_da_sim_tool_calls_remaining{-1};
/// 按请求顺序取用的脚本化响应（每项可出现 `content` / `tool_calls`）；空时回退全局设置
DaSimValue<std::vector<utilxx_base::Json>> g_da_sim_response_script{};

// 模拟前缀缓存 (见 test_agent.h 说明)
DaSimValue<bool>   g_da_sim_prefix_cache_enabled{false};
DaSimValue<double> g_da_sim_last_cache_ratio{0.0};
DaSimValue<int>    g_da_sim_last_cached_tokens{0};
DaSimValue<int>    g_da_sim_last_prompt_tokens{0};
/// 上一条成功请求 (模拟缓存的前缀基准)
static utilxx_base::Json g_da_sim_prev_for_cache = utilxx_base::Json::object();

/// 模拟器共享量的锁 (说明见 test_agent.h)
std::recursive_mutex& daSimMutex() {
    // 函数内静态量: 不引入跨翻译单元的静态初始化顺序问题
    static std::recursive_mutex mutex;
    return mutex;
}

std::string daSimLastRequestText() {
    // 一次锁内取整份快照: "先判空再 back()" 分两次加锁时被追加过也不会出错
    const auto requests = g_da_sim_requests.get();
    return requests.empty() ? std::string{} : requests.back().dump();
}

std::vector<utilxx_base::Json> daSimRequestsSnapshot() {
    return g_da_sim_requests.get();
}

void daSimSetToolCalls(utilxx_base::Json calls, int remaining) {
    // 两个量要一起改: 分开加锁可能出现"新 tool_calls 配旧次数"
    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
    g_da_sim_tool_calls           = std::move(calls);
    g_da_sim_tool_calls_remaining = remaining;
}

void daSimSetResponseContent(std::string content) {
    g_da_sim_response_content = std::move(content);
}

void daSimSetDelayMs(int ms) {
    g_da_sim_delay_ms = ms;
}

/// 默认模拟器配置
static DaSimConfig g_defaultSimConfig;

DaSimServer::DaSimServer(DaSimServer&& o) noexcept :
    svr(std::move(o.svr)),
    thr(std::move(o.thr)),
    port(o.port) {
    o.port = 0;
}

DaSimServer& DaSimServer::operator=(DaSimServer&& o) noexcept {
    if (this != &o) {
        stop();
        svr    = std::move(o.svr);
        thr    = std::move(o.thr);
        port   = o.port;
        o.port = 0;
    }
    return *this;
}

DaSimServer::~DaSimServer() {
    stop();
}

void DaSimServer::stop() {
    if (svr) {
        svr->stop();
    }
    if (thr.joinable()) {
        thr.join();
    }
    svr.reset();
    port = 0;
    {
        // 服务线程已 join, 这里仍加锁: 其他位置可能正在读这些全局量
        std::lock_guard<std::recursive_mutex> lock(daSimMutex());
        g_da_sim_delay_ms    = 0;
        g_da_sim_fail_count  = 0;
        g_da_sim_fail_status = 0;
        g_da_sim_fail_body.clear();
        g_da_sim_tool_calls           = utilxx_base::Json::array();
        g_da_sim_tool_calls_remaining = -1;
    }
}

DaSimServer startDaSimServer() {
    // 重置全局模拟状态与连接池, 避免跨用例/跨模块测试污染
    // (上一个用例的服务线程可能刚退出, 也可能仍在收尾: 统一在锁内重置)
    {
        std::lock_guard<std::recursive_mutex> lock(daSimMutex());
        g_da_sim_response_content  = "Hello! I am a simulated LLM response for testing.";
        g_da_sim_prompt_tokens     = 100;
        g_da_sim_completion_tokens = 50;
        g_da_sim_tool_calls        = utilxx_base::Json::array();
        g_da_sim_reasoning_content = "";
        g_da_sim_delay_ms          = 0;
        g_da_sim_last_request      = utilxx_base::Json::object();
        g_da_sim_requests.clear();
        g_da_sim_request_count = 0;
        g_da_sim_fail_count    = 0;
        g_da_sim_fail_status   = 0;
        g_da_sim_fail_body.clear();
        g_da_sim_tool_calls_remaining = -1;
        g_da_sim_prefix_cache_enabled = false;
        g_da_sim_last_cache_ratio     = 0.0;
        g_da_sim_last_cached_tokens   = 0;
        g_da_sim_last_prompt_tokens   = 0;
        g_da_sim_prev_for_cache       = utilxx_base::Json::object();
    }
    utilxx::HttpClient::clearConnectionPool();

    DaSimServer sim;

    utilxx::HttpServer::Config cfg;
    cfg.address          = "127.0.0.1";
    cfg.port             = 0;
    cfg.ioThreads        = 1;
    cfg.accessLogEnabled = false;
    cfg.maxConnections   = 128;
    cfg.maxRequestBody   = 1024 * 1024;

    sim.svr      = std::make_unique<utilxx::HttpServer>(cfg);
    auto* rawSvr = sim.svr.get();

    rawSvr->router().add(
        "/chat/completions",
        2,
        std::make_shared<utilxx::HttpServer::Handler>(
            [](utilxx::HttpServer::Request&  req,
               utilxx::HttpServer::Response& resp,
               std::string_view) -> asio::awaitable<void> {
                namespace http = boost::beast::http;

                // 记录请求 (供测试断言模型名/消息前缀; 按到达顺序追加)
                // - 必须先记录再递增计数: 计数由本服务线程递增、测试线程轮询读取,
                //   若先递增计数, 测试可能在记录写入前就观察到计数增长, 读到上一轮的
                //   记录 (表现为随机的"模型名不符"断言失败)
                auto j = utilxx_base::Json::parse(req.body());

                // 全局模拟状态由本服务线程与测试线程共用, 本次响应用到的值**一次性**
                // 在锁内拷成局部量 (后面有 co_await, 不能一直持锁)
                struct SimSnapshot {
                    bool              failing          = false;
                    int               failStatus       = 0;
                    std::string       failBody;
                    int               delayMs          = 0;
                    int               promptTokens     = 0;
                    int               completionTokens = 0;
                    bool              prefixCache      = false;
                    bool              hasToolCalls     = false;
                    bool              scripted         = false;
                    utilxx_base::Json toolCalls;
                    std::string       content;
                    std::string       reasoning;
                } snap;

                {
                    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
                    snap.failing = g_da_sim_fail_count > 0;
                    if (snap.failing) {
                        // 模拟 LLM API 持续失败: 直接返回 HTTP 500 (失败请求不记录)
                        g_da_sim_fail_count--;
                    } else {
                        g_da_sim_last_request = j;
                        g_da_sim_requests.push_back(j);
                    }
                    g_da_sim_request_count++; // 含失败请求

                    snap.failStatus       = g_da_sim_fail_status;
                    snap.failBody         = g_da_sim_fail_body;
                    snap.delayMs          = g_da_sim_delay_ms;
                    snap.promptTokens     = g_da_sim_prompt_tokens;
                    snap.completionTokens = g_da_sim_completion_tokens;
                    snap.prefixCache      = g_da_sim_prefix_cache_enabled;
                    snap.toolCalls        = g_da_sim_tool_calls;
                    snap.content          = g_da_sim_response_content;
                    snap.reasoning        = g_da_sim_reasoning_content;

                    // 脚本化响应优先: 按请求顺序取一项, 取完回退全局设置
                    if (!g_da_sim_response_script.empty()) {
                        auto& script = g_da_sim_response_script.raw();
                        if (!script.empty()) {
                            const auto item = std::move(script.front());
                            script.erase(script.begin());
                            snap.content = item.value("content", std::string{});
                            if (item.contains("tool_calls")) {
                                snap.toolCalls = item["tool_calls"];
                            }
                            snap.hasToolCalls = snap.toolCalls.is_array() && !snap.toolCalls.empty();
                            snap.scripted     = true;
                        }
                    }

                    // tool_calls 次数控制: g_da_sim_tool_calls_remaining >= 0 时,
                    // 前 N 次请求返回 tool_calls, 之后返回纯文本 (供嵌套委派等
                    // 需要"先工具后文本"的多请求序列测试); 默认 -1 保持旧行为
                    if (!snap.scripted) {
                        snap.hasToolCalls = !g_da_sim_tool_calls.empty();
                        if (g_da_sim_tool_calls_remaining >= 0) {
                            if (g_da_sim_tool_calls_remaining <= 0) {
                                snap.hasToolCalls = false;
                            } else {
                                --g_da_sim_tool_calls_remaining;
                            }
                        }
                    }
                }

                if (snap.failing) {
                    const auto status = static_cast<http::status>(
                        snap.failStatus > 0
                            ? snap.failStatus
                            : static_cast<int>(http::status::internal_server_error)
                    );
                    resp.result(status);
                    resp.set(http::field::content_type, "application/json");
                    resp.body() = snap.failBody.empty()
                                      ? std::string{R"({"error":{"message":"simulated failure"}})"}
                                      : snap.failBody;
                    resp.prepare_payload();
                    co_return;
                }

                if (snap.delayMs > 0) {
                    // 模拟慢速 LLM: 延迟后再响应, 供取消测试中断尚未完成的请求
                    asio::steady_timer delayTimer(
                        co_await asio::this_coro::executor,
                        std::chrono::milliseconds(snap.delayMs)
                    );
                    auto [ec] = co_await delayTimer.async_wait(asio::as_tuple(asio::use_awaitable));
                    if (ec) {
                        co_return;
                    }
                }

                // ---- 模拟前缀缓存 (provider prompt cache) ----
                // 与上一条成功请求逐字节比较: 工具定义 -> 消息前缀; 命中的部分按
                // 每 4 字节 1 token 估算, 写进 usage.prompt_tokens_details.cached_tokens
                // (主程序侧 parseCachedUsage 会记入用量记录与关键指标)
                int respPromptTokens = snap.promptTokens;
                int respCachedTokens = 0;
                if (snap.prefixCache) {
                    // 前缀基准 (prev) 是全局量: 读它、回写它都在锁内完成
                    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
                    auto estimateTokens = [](const utilxx_base::Json& value) -> int {
                        const std::string text
                            = value.is_string() ? value.get<std::string>() : value.dump();
                        return static_cast<int>(text.size() / 4) + 1;
                    };
                    auto toolsDumpOf = [](const utilxx_base::Json& req) -> std::string {
                        if (!req.contains("tools") || !req["tools"].is_array()
                            || req["tools"].empty()) {
                            return {};
                        }
                        return req["tools"].dump();
                    };

                    respPromptTokens     = estimateTokens(j["messages"]);
                    const auto toolsDump = toolsDumpOf(j);
                    if (!toolsDump.empty()) {
                        respPromptTokens += estimateTokens(j["tools"]);
                    }

                    int         cached = 0;
                    const auto& prev   = g_da_sim_prev_for_cache;
                    if (prev.is_object() && toolsDumpOf(prev) == toolsDump) {
                        // 工具定义一致 → 工具部分整体命中
                        if (!toolsDump.empty()) {
                            cached += estimateTokens(j["tools"]);
                        }
                        // 消息前缀逐条比较 (system 也在 messages[0] 里)
                        if (j.contains("messages") && j["messages"].is_array()
                            && prev.contains("messages") && prev["messages"].is_array()) {
                            const auto& curMsgs = j["messages"];
                            const auto& oldMsgs = prev["messages"];
                            const auto  count   = std::min(curMsgs.size(), oldMsgs.size());
                            for (size_t i = 0; i < count; ++i) {
                                if (curMsgs[i].dump() != oldMsgs[i].dump()) {
                                    break;
                                }
                                cached += estimateTokens(curMsgs[i]);
                            }
                        }
                    }
                    if (cached > respPromptTokens) {
                        cached = respPromptTokens;
                    }
                    respCachedTokens            = cached;
                    g_da_sim_last_cached_tokens = cached;
                    g_da_sim_last_prompt_tokens = respPromptTokens;
                    g_da_sim_last_cache_ratio
                        = respPromptTokens > 0
                              ? static_cast<double>(cached) / static_cast<double>(respPromptTokens)
                              : 0.0;
                    g_da_sim_prev_for_cache = j;
                }

                const bool stream = j.value("stream", false);
                // tool_calls 是否生效已在 snapshot 里算好
                const bool hasToolCalls = snap.hasToolCalls;

                // provider 层现在把"完全无输出"的成功响应当作生成失败 (抛异常交由
                // modelcall 重试流程处理), 模拟器遵循同一约定: 未设置内容时使用占位
                // 文本, 不再产生真正的空响应 (历史用例将 content 设为 "" 仅表示最小
                // 回复, 并非在测试空响应语义)
                const std::string respContent = snap.content.empty()
                                                    ? std::string{"done"}
                                                    : snap.content;

                if (stream) {
                    std::string sseBody;
                    auto        append
                        = [&](const utilxx_base::Json& delta, const std::string& finishReason) {
                              auto ev       = utilxx_base::Json::object();
                              ev["id"]      = "chatcmpl-test-sim";
                              ev["object"]  = "chat.completion.chunk";
                              ev["created"] = 1234567890;
                              ev["model"]   = "test-sim";

                              auto choice     = utilxx_base::Json::object();
                              choice["index"] = 0;
                              choice["delta"] = delta;
                              if (finishReason.empty()) {
                                  choice["finish_reason"] = nullptr;
                              } else {
                                  choice["finish_reason"] = finishReason;
                              }
                              ev["choices"] = utilxx_base::Json::array({choice});

                              sseBody += "data: " + ev.dump() + "\n\n";
                          };

                    {
                        auto d    = utilxx_base::Json::object();
                        d["role"] = "assistant";
                        if (hasToolCalls) {
                            d["content"] = (snap.scripted && !respContent.empty())
                                                ? utilxx_base::Json("")
                                                : utilxx_base::Json(nullptr);
                        } else {
                            d["content"] = "";
                        }
                        append(d, "");
                    }

                    // 模拟 thinking 模型: 先推送 reasoning_content 增量 (TYPE_THINKING)
                    if (!snap.reasoning.empty()) {
                        auto d                 = utilxx_base::Json::object();
                        d["reasoning_content"] = snap.reasoning;
                        append(d, "");
                    }

                    if (hasToolCalls) {
                        if (snap.scripted && !respContent.empty()) {
                            // 脚本化响应允许工具调用同时带正文（真实模型有引言）
                            auto d       = utilxx_base::Json::object();
                            d["content"] = respContent;
                            append(d, "");
                        }
                        auto d          = utilxx_base::Json::object();
                        d["tool_calls"] = snap.toolCalls;
                        append(d, "");
                        append(utilxx_base::Json::object(), "tool_calls");
                    } else {
                        // 逐字符分片推送正文
                        // 必须按 **UTF-8 码点** 边界切: 按字节切会把多字节字符切在中间,
                        // 上游解析时整段变成非法文本 (实测表现为 "empty response"),
                        // 之前的 ASCII 短文本用例察觉不到这个问题
                        const auto& content = respContent;
                        std::string acc;
                        auto        flushAcc = [&]() {
                            if (acc.empty()) {
                                return;
                            }
                            auto d       = utilxx_base::Json::object();
                            d["content"] = acc;
                            append(d, "");
                            acc.clear();
                        };
                        size_t i = 0;
                        while (i < content.size()) {
                            const auto lead = static_cast<unsigned char>(content[i]);
                            size_t     len  = 1;
                            if ((lead & 0x80u) == 0) {
                                len = 1;
                            } else if ((lead & 0xE0u) == 0xC0u) {
                                len = 2;
                            } else if ((lead & 0xF0u) == 0xE0u) {
                                len = 3;
                            } else if ((lead & 0xF8u) == 0xF0u) {
                                len = 4;
                            }
                            if (i + len > content.size()) {
                                len = 1; // 截断的尾字节: 原样推过去
                            }
                            acc.append(content, i, len);
                            i += len;
                            if (content[i - 1] == ' ' || acc.size() >= 10) {
                                flushAcc();
                            }
                        }
                        flushAcc();
                        append(utilxx_base::Json::object(), "stop");
                    }

                    // include_usage 语义: 结束前最后一个 chunk 携带 usage 且 choices 为空
                    // - 真实 OpenAI 在请求带 stream_options.include_usage 时这样返回
                    //   (provider 已默认带上该选项); 缺少它会导致流式请求拿不到用量统计,
                    //   用量记录/上下文统计在流式路径上恒为 0
                    {
                        auto ev       = utilxx_base::Json::object();
                        ev["id"]      = "chatcmpl-test-sim";
                        ev["object"]  = "chat.completion.chunk";
                        ev["choices"] = utilxx_base::Json::array();
                        ev["usage"]   = utilxx_base::Json{
                              {"prompt_tokens",     respPromptTokens            },
                              {"completion_tokens", snap.completionTokens       },
                              {"total_tokens",      respPromptTokens + snap.completionTokens},
                        };
                        if (snap.prefixCache) {
                            ev["usage"]["prompt_tokens_details"] = utilxx_base::Json{
                                {"cached_tokens", respCachedTokens}
                            };
                        }
                        sseBody += "data: " + ev.dump() + "\n\n";
                    }

                    sseBody += "data: [DONE]\n\n";

                    resp.result(http::status::ok);
                    resp.set(http::field::content_type, "text/event-stream");
                    resp.set(http::field::cache_control, "no-cache");
                    resp.body() = std::move(sseBody);
                    resp.prepare_payload();
                } else {
                    auto msg    = utilxx_base::Json::object();
                    msg["role"] = "assistant";
                    if (!snap.reasoning.empty()) {
                        msg["reasoning_content"] = snap.reasoning;
                    }
                    if (hasToolCalls) {
                        // 脚本化响应允许工具调用同时带正文 (与流式路径一致)
                        msg["content"] = (snap.scripted && !respContent.empty())
                                             ? utilxx_base::Json(respContent)
                                             : utilxx_base::Json(nullptr);
                        msg["tool_calls"] = snap.toolCalls;
                    } else {
                        msg["content"] = respContent;
                    }

                    auto choice             = utilxx_base::Json::object();
                    choice["index"]         = 0;
                    choice["message"]       = msg;
                    choice["finish_reason"] = hasToolCalls ? "tool_calls" : "stop";

                    auto usage                 = utilxx_base::Json::object();
                    usage["prompt_tokens"]     = respPromptTokens;
                    usage["completion_tokens"] = snap.completionTokens;
                    usage["total_tokens"]      = respPromptTokens + snap.completionTokens;
                    if (snap.prefixCache) {
                        usage["prompt_tokens_details"] = utilxx_base::Json{
                            {"cached_tokens", respCachedTokens}
                        };
                    }

                    auto respBody       = utilxx_base::Json::object();
                    respBody["id"]      = "chatcmpl-test-sim";
                    respBody["object"]  = "chat.completion";
                    respBody["created"] = 1234567890;
                    respBody["model"]   = "test-sim";
                    respBody["choices"] = utilxx_base::Json::array({choice});
                    respBody["usage"]   = usage;

                    resp.result(http::status::ok);
                    resp.set(http::field::content_type, "application/json");
                    resp.body() = respBody.dump();
                    resp.prepare_payload();
                }

                // 数组仅在"未按次数控制"时清空: 未设置 remaining 时 tool_calls 只作用于
                // 第 1 次响应 (旧行为); 显式设置 remaining >= 0 时保留数组, 使"前 N 次响应
                // 返回 tool_calls"真正生效 (否则第 2 次起数组已空, N > 1 无意义)
                {
                    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
                    if (g_da_sim_tool_calls_remaining < 0) {
                        g_da_sim_tool_calls = utilxx_base::Json::array();
                    }
                    g_da_sim_reasoning_content.clear();
                }
                co_return;
            }
        )
    );

    sim.thr = std::thread([rawSvr]() {
        rawSvr->start();
    });

    for (int i = 0; i < 100; ++i) {
        sim.port = rawSvr->port();
        if (sim.port != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return sim;
}

asio::awaitable<void> test_agent_init() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "test-sim";

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    XX_TEST_EXPECT_TRUE(agent.engine != nullptr);
    XX_TEST_EXPECT_TRUE(agent.agentContext != nullptr);

    // collectAppendComponentInfo: init 后插件管理器已加载 (无配置插件时列表为空),
    // 收集结果应包含已加载插件 (数量 + 名称列表), 与 MCP/Skill/Memory 同级。
    // protected 成员经测试子类暴露访问。
    class AppendCollectAgent : public agentxx::agent::CodeAgent {
    public:

        using CodeAgent::CodeAgent;

        void collect(std::vector<agentxx::agent::AppendComponentNotification>& out) {
            collectAppendComponentInfo(out);
        }
    };

    AppendCollectAgent collectAgent(cfg);
    co_await collectAgent.init();
    XX_TEST_EXPECT_TRUE(collectAgent.agentContext->pluginManager != nullptr);
    std::vector<agentxx::agent::AppendComponentNotification> notifications;
    collectAgent.collect(notifications);
    size_t pluginCount = 0;
    for (const auto& n : notifications) {
        if (n.type == agentxx::agent::AppendComponentNotification::Type::Plugin) {
            ++pluginCount;
        }
    }
    XX_TEST_EXPECT_EQ(pluginCount, collectAgent.agentContext->pluginManager->list().size());

    co_return;
}

/// 取 agent 加载的权限中间件 (工具权限声明实际生效处; 未加载返回 nullptr)
agentxx::middleware::PermissionMiddlewareHandle*
    findPermissionMiddleware(agentxx::agent::CodeAgent& agent) {
    auto ctx = agent.agentContext;
    if (!ctx || !ctx->middlewareHandleContext) {
        return nullptr;
    }
    for (auto& handle : ctx->middlewareHandleContext->handles) {
        if (auto* permission
            = dynamic_cast<agentxx::middleware::PermissionMiddlewareHandle*>(handle.get())) {
            return permission;
        }
    }
    return nullptr;
}

/// 声明文件系统写工具的权限限制:
/// 真实运行中由 agentxx_filesystem 插件在注册工具后经 agentxx.agent.permission
/// 接口表声明 (写作用域 + 目标参数 `path`); 本测试未加载插件, 在此等效声明
void declareFilesystemWritePermission(agentxx::agent::CodeAgent& agent) {
    auto* permission = findPermissionMiddleware(agent);
    XX_TEST_EXPECT_TRUE(permission != nullptr);
    if (!permission) {
        return;
    }
    agentxx::middleware::ToolPermissionSpec spec;
    spec.scope      = agentxx::middleware::PermissionMiddlewareHandle::FilesystemPermissionWRITE;
    spec.targetKind = agentxx::middleware::ToolPermissionTargetKind::Path;
    spec.targetArgs = {"path"};
    permission->registerToolPermission("agentxx_filesystem_write", std::move(spec));
}

/// 权限模式规则集成测试:
/// CodeAgent 按 yaml 配置的 permission_mode 与白/黑名单注册文件系统读写规则,
/// 验证各模式下路径命中行为 (cwd 内允许/询问/拒绝/白名单放行/黑名单拒绝)。
/// 会话总线挂 PermissionTestIO 模拟客户端询问应答 (计数 + 允许)。
/// 工具权限限制由工具来源方 (插件) 声明: 未声明权限的工具不参与权限判定,
/// 测试中按 agentxx_filesystem 插件的方式声明写工具权限后再验证规则。
asio::awaitable<void> test_agent_permission_mode_rules() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfgBase             = std::make_shared<agentxx::agent::AgentConfig>();
    cfgBase->model.baseUrl   = baseUrl;
    cfgBase->model.apiKey    = "EMPTY";
    cfgBase->model.modelName = "test-sim";

    // 路径集合 (与中间件规范化方式一致: 相对/绝对均基于 cwd 解析)
    // 注: 路由器通配符仅支持整段 "*", 白/黑名单目录按最长前缀回退匹配其子路径
    // 工作目录外路径的期望值按规范化方式给出 (Windows 上会解析为当前盘符下的小写路径)
    const std::string cwd         = std::filesystem::current_path().generic_string();
    const std::string insidePath  = cwd + "/inside.txt";
    const std::string trustedPath = cwd + "/trusted/trusted.txt";
    const std::string secretPath  = cwd + "/secret/secret.txt";
    const std::string outsidePath = expectPermissionPath("/data/outside.txt");

    // 会话总线 + 权限应答 IO (每次构造新 CodeAgent 前重建, 保证计数独立)

    // 检查辅助: 走 EventBus 请求权限检查
    auto check
        = [&](agentxx::agent::CodeAgent& agent, std::string_view path, const std::string& sessionId
          ) -> asio::awaitable<bool> {
        auto args = utilxx_base::Json{
            {"path",      std::string{path}},
            {"sessionId", sessionId        }
        };
        auto resp = co_await agent.agentContext->bus->request<
            agentxx::events::ReqToolPermissionCheck,
            agentxx::events::RespToolPermissionCheck>(
            agentxx::events::Topic::ToolPermissionCheck,
            agentxx::events::ReqToolPermissionCheck{
                .agentName = agent.agentContext->agentConfig->agentName,
                .sessionId = sessionId,
                .toolName  = "agentxx_filesystem_write",
                .arguments = std::move(args),
            },
            std::chrono::milliseconds{0}
        );
        if (!resp.has_value()) {
            co_return false;
        }
        co_return resp->allow;
    };

    // ---- 模式 ask: 工作目录内允许, 其他询问 ----
    {
        auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode       = agent::PermissionMode::Ask;
        cfg->permissionAllowPaths = {cwd + "/trusted"};
        cfg->permissionDenyPaths  = {cwd + "/secret"};

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_ask");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerOnBus(bus);
        session->bus = bus;
        // 工具权限限制由插件声明: 未声明时该工具不参与权限判定 (直接放行)
        bool undeclaredOk = co_await check(agent, secretPath, "perm_ask");
        XX_TEST_EXPECT_TRUE(undeclaredOk);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 按 agentxx_filesystem 插件的方式声明写工具权限后再验证规则
        declareFilesystemWritePermission(agent);

        // 工作目录内: 直接允许, 不询问
        bool ok = co_await check(agent, insidePath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
#if XX_IS_WIN_D
        // Windows 文件系统大小写不敏感: 请求路径与注册路径大小写不同
        // (模型可能传任意大小写, 如 d:/... 或 D:\...) 也应放行, 不询问
        std::string mixedCasePath = insidePath;
        for (auto& c : mixedCasePath) {
            if (c >= 'a' && c <= 'z') {
                c = static_cast<char>(c - 'a' + 'A');
            } else if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        if (mixedCasePath != insidePath) {
            ok = co_await check(agent, mixedCasePath, "perm_ask");
            XX_TEST_EXPECT_TRUE(ok);
            XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        }
#endif
        // 白名单 (工作目录内 trusted 子目录): 允许, 不询问
        ok = co_await check(agent, trustedPath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 黑名单 (工作目录内 secret 子目录): 拒绝, 不询问 (黑名单优先于模式 ALLOW)
        ok = co_await check(agent, secretPath, "perm_ask");
        XX_TEST_EXPECT_FALSE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 工作目录外: 询问 (prompter 允许 → 放行)
        ok = co_await check(agent, outsidePath, "perm_ask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 1);
        // 验证文件路径权限请求 target 及 UI 描述文本绝不带末尾 '/'
        XX_TEST_EXPECT_FALSE(io->lastTarget.empty());
        XX_TEST_EXPECT_TRUE(io->lastTarget.back() != '/');
        XX_TEST_EXPECT_EQ(io->lastTarget, outsidePath);
        XX_TEST_EXPECT_EQ(io->lastUiDescText, fmt::format("• {}", outsidePath));
    }

    // ---- 模式 all_ask: 所有路径均询问 ----
    {
        auto cfg            = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode = agent::PermissionMode::AllAsk;

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_allask");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerOnBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        // 工作目录内/外均询问
        bool ok = co_await check(agent, insidePath, "perm_allask");
        XX_TEST_EXPECT_TRUE(ok);
        ok = co_await check(agent, outsidePath, "perm_allask");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 2);
    }

    // ---- 模式 pass: 全部放行, 不询问 ----
    {
        auto cfg            = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode = agent::PermissionMode::Pass;

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_pass");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerOnBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        bool ok = co_await check(agent, outsidePath, "perm_pass");
        XX_TEST_EXPECT_TRUE(ok);
        ok = co_await check(agent, secretPath, "perm_pass");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
    }

    // ---- 模式 deny: 全部拒绝, 不询问; 白名单路径仍放行 ----
    {
        auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>(*cfgBase);
        cfg->permissionMode       = agent::PermissionMode::Deny;
        cfg->permissionAllowPaths = {cwd + "/trusted"};

        agentxx::agent::CodeAgent agent(cfg);
        co_await agent.init();

        auto session = agent.agentContext->getSession("perm_deny");
        auto bus = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
        auto io  = std::make_shared<PermissionTestIO>();
        io->registerOnBus(bus);
        session->bus = bus;
        declareFilesystemWritePermission(agent);

        // 工作目录内/外均拒绝, 不询问
        bool ok = co_await check(agent, insidePath, "perm_deny");
        XX_TEST_EXPECT_FALSE(ok);
        ok = co_await check(agent, outsidePath, "perm_deny");
        XX_TEST_EXPECT_FALSE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
        // 白名单路径: deny 模式下仍放行 (白名单优先于模式默认规则)
        ok = co_await check(agent, trustedPath, "perm_deny");
        XX_TEST_EXPECT_TRUE(ok);
        XX_TEST_EXPECT_EQ(io->permissionCalls.load(), 0);
    }

    co_return;
}

/// 权限路径规范化行为测试:
/// 验证文件路径绝不追加尾斜杠 '/', 目录路径 (存在或显式带 '/') 保留/追加尾斜杠
asio::awaitable<void> test_permission_normalize_path() {
    auto ctx = std::make_shared<agentxx::agent::AgentContext>();
    agentxx::middleware::PermissionMiddlewareHandle perm(ctx);

    const std::string cwd = std::filesystem::current_path().generic_string();

    // 1. 普通文件 (不存在或存在) 规范化后绝无尾斜杠
    //    (Windows 上还会按当前盘符绝对化并转小写, 期望值按同样方式给出)
    auto normFile = perm.normalizePermissionPath("/data/projects/foo.txt");
    XX_TEST_EXPECT_EQ(normFile, expectPermissionPath("/data/projects/foo.txt"));
    XX_TEST_EXPECT_TRUE(normFile.back() != '/');

    // 2. 相对文件路径
    auto normRelFile = perm.normalizePermissionPath("foo.cpp");
    XX_TEST_EXPECT_FALSE(normRelFile.empty());
    XX_TEST_EXPECT_TRUE(normRelFile.back() != '/');

    // 3. 真实存在的目录应带尾斜杠
    auto normCwd = perm.normalizePermissionPath(cwd);
    XX_TEST_EXPECT_FALSE(normCwd.empty());
    XX_TEST_EXPECT_EQ(normCwd.back(), '/');

    // 4. 显式带有尾斜杠的路径保持为目录形态
    auto normExplicitDir = perm.normalizePermissionPath("/data/some_dir/");
    XX_TEST_EXPECT_FALSE(normExplicitDir.empty());
    XX_TEST_EXPECT_EQ(normExplicitDir.back(), '/');

    // 5. 根目录保持为 "/" (Windows 上为当前盘符根, 如 "d:/")
    auto normRoot = perm.normalizePermissionPath("/");
    XX_TEST_EXPECT_EQ(normRoot, expectPermissionPath("/"));
    XX_TEST_EXPECT_EQ(normRoot.back(), '/');

    co_return;
}

asio::awaitable<void> test_agent_single_input() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "This is the test response content.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runSingleInputAsync("test_thread", "Hello");

    XX_TEST_EXPECT_FALSE(result.empty());
    XX_TEST_EXPECT_TRUE(result.find("test response") != std::string::npos);

    co_return;
}

asio::awaitable<void> test_agent_conversation_turn() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Hello from the simulated LLM!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runTurnAsync("conv_test", "What is the weather?", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);

    co_return;
}

asio::awaitable<void> test_agent_tool_calls() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_test_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runTurnAsync("tool_test", "List files", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);

    // 图条件 xx_has_tool_calls 在真实运行产生的图状态上生效:
    // 本轮最后一条 assistant 带 tool_calls, 影子通道应记录该条数 (条件返回 true),
    // 说明主程序在上下文变更时确实刷新了 xx_messagesMeta
    {
        auto* engine = agent.getEngine();
        XX_TEST_EXPECT_TRUE(engine != nullptr);
        if (engine != nullptr) {
            auto state = engine->get_state("tool_test");
            XX_TEST_EXPECT_TRUE(state.has_value());
            if (state.has_value()) {
                // get_state 返回序列化快照: 声明通道后 restore 还原成 GraphState,
                // 再用条件函数求值 (restore 只填充已声明的通道)
                neograph::graph::GraphState gs;
                gs.init_channel(
                    agentxx::middleware::MiddlewareContext::channel_messagesMeta,
                    neograph::graph::ReducerType::OVERWRITE,
                    nullptr,
                    neograph::json::object()
                );
                gs.restore(*state);
                XX_TEST_EXPECT_TRUE(
                    gs.has_channel(agentxx::middleware::MiddlewareContext::channel_messagesMeta)
                );
                const auto meta
                    = gs.get(agentxx::middleware::MiddlewareContext::channel_messagesMeta);
                XX_TEST_EXPECT_TRUE(meta.is_object());

                auto session = agent.agentContext->sessions->get("tool_test");
                XX_TEST_EXPECT_TRUE(session != nullptr);
                if (session && meta.is_object()) {
                    // 元信息由真实运行维护: 条数与会话上下文一致
                    XX_TEST_EXPECT_EQ(
                        meta.value("count", static_cast<int64_t>(0)),
                        static_cast<int64_t>(session->messagesCount())
                    );
                    // 本轮确实出现过带 tool_calls 的 assistant (工具轮发生过)
                    bool sawToolCallingAssistant = false;
                    for (const auto& m : session->messages()) {
                        if (m.role == "assistant" && !m.tool_calls.empty()) {
                            sawToolCallingAssistant = true;
                        }
                    }
                    XX_TEST_EXPECT_TRUE(sawToolCallingAssistant);
                    // 轮末最后一条 assistant 是最终回答 (无 tool_calls) → 条件为 false
                    // (工具轮进行中该值为 1, 由单元用例覆盖该映射)
                    XX_TEST_EXPECT_EQ(
                        meta.value("last_assistant_tool_calls", static_cast<int64_t>(0)),
                        static_cast<int64_t>(0)
                    );
                }
                XX_TEST_EXPECT_EQ(
                    agentxx::nodes::evalHasToolCallsCondition(gs),
                    std::string{"false"}
                );
            }
        }
    }

    co_return;
}

/// 验收: agentxx 图条件 `xx_has_tool_calls` (替代内置 has_tool_calls)
/// - 新架构: 读上下文影子通道 xx_messagesMeta 的 last_assistant_tool_calls
/// - 兼容: 图状态里存在 messages 通道时按内置语义扫描 (从末尾回溯第一条 assistant)
/// - 两者都缺失: "false" (安全默认: 结束本轮)
/// - 同时验证注册到 registry 后可用 (BaseAgent::initRegisterNodes 的同款调用)
asio::awaitable<void> test_agent_has_tool_calls_condition() {
    using agentxx::nodes::evalHasToolCallsCondition;

    // (1) 空状态: 没有上下文 -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count",                     3},
                {"last_assistant_tool_calls", 2},
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"true"});
    }
    // (2) 影子通道: last_assistant_tool_calls == 0 -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count",                     5},
                {"last_assistant_tool_calls", 0},
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"false"});
    }
    // (3) 影子通道存在但缺字段 (老版本写入的元信息) -> false
    {
        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"count", 5}
        }
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"false"});
    }
    // (4) 兼容路径: 图状态自带 messages 通道 (自定义图)
    {
        neograph::graph::GraphState state;
        neograph::json              msgs = neograph::json::array();
        msgs.push_back(neograph::json{
            {"role",    "user"},
            {"content", "hi"  }
        });
        msgs.push_back(neograph::json{
            {"role",       "assistant"                                              },
            {"content",    "calling"                                                },
            {"tool_calls", neograph::json::array({neograph::json{{"id", "call_1"}}})},
        });
        // 工具结果在 assistant 之后: 仍应回溯到该 assistant 并返回 true (与内置同语义)
        msgs.push_back(neograph::json{
            {"role",         "tool"  },
            {"content",      "result"},
            {"tool_call_id", "call_1"},
        });
        state.init_channel(
            "messages",
            neograph::graph::ReducerType::APPEND,
            neograph::graph::ReducerRegistry::instance().get("append"),
            msgs
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state), std::string{"true"});

        // 末尾 assistant 无 tool_calls -> false
        neograph::graph::GraphState state2;
        state2.init_channel(
            "messages",
            neograph::graph::ReducerType::APPEND,
            neograph::graph::ReducerRegistry::instance().get("append"),
            neograph::json::array({
                neograph::json{{"role", "user"},      {"content", "hi"}          },
                neograph::json{{"role", "assistant"}, {"content", "plain answer"}},
        })
        );
        XX_TEST_EXPECT_EQ(evalHasToolCallsCondition(state2), std::string{"false"});
    }
    // (5) 注册到 GraphRegistry 后可按名字解析 (BaseAgent::initRegisterNodes 同款调用)
    {
        neograph::graph::GraphRegistry registry;
        agentxx::nodes::registerAgentGraphConditions(registry);

        neograph::graph::GraphState state;
        state.init_channel(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::graph::ReducerType::OVERWRITE,
            nullptr,
            neograph::json::object()
        );
        state.overwrite(
            agentxx::middleware::MiddlewareContext::channel_messagesMeta,
            neograph::json{
                {"last_assistant_tool_calls", 1}
        }
        );

        auto cond = registry.condition(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(static_cast<bool>(cond));
        if (cond) {
            XX_TEST_EXPECT_EQ(cond(state), std::string{"true"});
        }
        // 条件声明为闭合取值集合 {false, true} (校验器据此检查 routes 覆盖)
        auto spec = registry.condition_spec(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(spec.has_value());
        if (spec.has_value()) {
            XX_TEST_EXPECT_FALSE(spec->open);
            XX_TEST_EXPECT_EQ(spec->labels.size(), size_t{2});
        }
    }
    // (6) 进程级全局注册后, 自建 GraphRegistry 也能解析该条件名
    {
        agentxx::nodes::registerAgentGraphConditionsGlobal();
        neograph::graph::GraphRegistry registry;
        auto cond = registry.condition(std::string{agentxx::nodes::kConditionHasToolCalls});
        XX_TEST_EXPECT_TRUE(static_cast<bool>(cond));
        if (cond) {
            neograph::graph::GraphState emptyState;
            XX_TEST_EXPECT_EQ(cond(emptyState), std::string{"false"});
        }
    }

    co_return;
}

/// 验收: LLM 重试策略 —— **任何失败都重试**, 错误分类只决定退避时长
/// - 401 鉴权失败同样会重试: 次数只由 `llm.max_retry` 决定, 没有"不可重试"的类别
/// - 上游回"上下文超限"字样也不做特殊处理: 不压缩上下文, 按普通失败重试
asio::awaitable<void> test_agent_llm_error_policy() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto makeCfg = [&]() {
        auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl       = baseUrl;
        cfg->model.apiKey        = "EMPTY";
        cfg->model.modelName     = "test-sim";
        cfg->prompt.systemPrompt = "You are a helpful assistant.";
        cfg->llmMaxRetry         = 5;
        return cfg;
    };

    // ---- 1) 401 鉴权失败: 照样重试, 次数到 llm.max_retry 才停 ----
    // 退避: 鉴权类基数 2 秒 + 抖动 0~2 秒 -> 本用例真实等待 2~4 秒
    {
        g_da_sim_request_count = 0;
        g_da_sim_fail_count    = 100; // 一直失败
        g_da_sim_fail_status   = 401;
        g_da_sim_fail_body
            = R"({"error":{"type":"authentication_error","message":"Invalid API key"}})";

        auto cfg         = makeCfg();
        cfg->llmMaxRetry = 1;
        auto agent       = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        const auto result = co_await agent->runTurnAsync("llm_err_auth", "hello", nullptr);

        XX_TEST_EXPECT_TRUE(result.hasError);
        // 原始请求 + 1 次重试 (旧行为下鉴权类一次就停, 这里断了回归)
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

        g_da_sim_fail_count  = 0;
        g_da_sim_fail_status = 0;
        g_da_sim_fail_body.clear();
    }

    // ---- 2) 上游回"上下文超限"字样: 不压缩上下文, 按普通失败重试 ----
    // 不压缩的判据: 压缩子代理自己也要调一次模型, 若真触发了压缩, 请求数会 >= 3
    {
        g_da_sim_request_count = 0;
        g_da_sim_fail_count    = 1;
        g_da_sim_fail_status   = 400;
        g_da_sim_fail_body
            = R"({"error":{"code":"context_length_exceeded","message":"This model's maximum context length is 8192 tokens"}})";
        g_da_sim_response_content = "Recovered after retry.";

        auto cfg         = makeCfg();
        cfg->llmMaxRetry = 1;
        auto agent       = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();
        const auto result
            = co_await agent->runTurnAsync("llm_err_overflow_text", "hello", nullptr);

        // 第二次请求成功 → 本轮正常结束
        XX_TEST_EXPECT_FALSE(result.hasError);
        XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

        g_da_sim_fail_status      = 0;
        g_da_sim_fail_body.clear();
        g_da_sim_response_content = "Hello! I am a simulated LLM response for testing.";
    }

    sim.stop();
    co_return;
}

/// - 会话上下文里能查到本轮用户正文 (权威面)
/// - 图状态序列化载荷既不含该正文, 也远小于上下文本身 (只含控制通道)
/// 验收: LLM 上下文不在图状态里 (会话为唯一权威)
asio::awaitable<void> test_agent_context_not_in_graph_state() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "ok";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // 用户输入带唯一标记 + 8 KB 正文, 便于在图状态载荷里查找
    const std::string marker   = "MARKER_CTX_OUT_OF_GRAPH_STATE";
    std::string       bigInput = marker + std::string(8000, 'x');

    auto result = co_await agent.runTurnAsync("state_ctx_test", bigInput, nullptr);
    XX_TEST_EXPECT_FALSE(result.hasError);

    // 会话上下文是权威面: 含用户消息与 assistant 回复
    auto session = agent.agentContext->sessions->get("state_ctx_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (session) {
        XX_TEST_EXPECT_TRUE(session->messagesCount() >= 2);
        bool hasMarker = false;
        for (const auto& m : session->messages()) {
            if (m.content.find(marker) != std::string::npos) {
                hasMarker = true;
            }
        }
        XX_TEST_EXPECT_TRUE(hasMarker);
    }

    // 图状态只保存控制数据: 不含用户正文, 规模与上下文大小无关
    auto* engine = agent.getEngine();
    XX_TEST_EXPECT_TRUE(engine != nullptr);
    if (engine != nullptr) {
        auto state = engine->get_state("state_ctx_test");
        XX_TEST_EXPECT_TRUE(state.has_value());
        if (state.has_value()) {
            const std::string dump = state->dump();
            XX_TEST_EXPECT_TRUE(dump.find(marker) == std::string::npos);
            XX_TEST_EXPECT_TRUE(dump.size() < 8192);
            // 上下文影子通道由真实运行维护: 本轮无 tool_calls → 条件为 false
            // (restore 只填充已声明的通道, 先声明再还原)
            neograph::graph::GraphState gs;
            gs.init_channel(
                agentxx::middleware::MiddlewareContext::channel_messagesMeta,
                neograph::graph::ReducerType::OVERWRITE,
                nullptr,
                neograph::json::object()
            );
            gs.restore(*state);
            XX_TEST_EXPECT_EQ(agentxx::nodes::evalHasToolCallsCondition(gs), std::string{"false"});
        }
    }

    co_return;
}

asio::awaitable<void> test_agent_multi_turn() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Response for turn ";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    for (int turn = 0; turn < 3; ++turn) {
        auto input  = "Turn " + std::to_string(turn) + " input";
        auto result = co_await agent.runTurnAsync("multi_turn_test", input, nullptr);

        XX_TEST_EXPECT_FALSE(result.hasError);
        XX_TEST_EXPECT_FALSE(result.interrupted);
    }

    co_return;
}

asio::awaitable<void> test_agent_large_history() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_response_content = "Final response after long history.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto result = co_await agent.runTurnAsync("history_test", "Final question", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);

    co_return;
}

asio::awaitable<void> test_agent_nonstream() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "test-sim";

    g_da_sim_response_content = "Non-stream test response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    std::vector<neograph::ChatMessage> msgs;
    msgs.push_back(neograph::ChatMessage{
        .role    = "system",
        .content = "You are helpful.",
    });
    msgs.push_back(neograph::ChatMessage{
        .role    = "user",
        .content = "Hello",
    });

    auto result = co_await agent.runOverMsgsTurnAsync("nonstream_test", msgs);

    XX_TEST_EXPECT_FALSE(result.empty());
    XX_TEST_EXPECT_TRUE(result.find("Non-stream") != std::string::npos);

    co_return;
}

/// dataDir 未配置时: 会话持久化自动禁用 (仅存内存), 不写入磁盘;
/// - dataDir 为空 + root 为空 → 不创建 SessionStore
/// - dataDir 非空 → 创建到 {dataDir}/sqlite/sessions/
/// - dataDir 为空但显式指定 sessionStoreDirectory → 仍持久化 (显式路径)
asio::awaitable<void> test_agent_persistence_datadir_gate() {
    auto makeCfg = [](std::string dataDir, std::string root) {
        auto cfg                   = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl         = "http://127.0.0.1:1";
        cfg->model.apiKey          = "EMPTY";
        cfg->model.modelName       = "test-sim";
        cfg->enableSessionStore    = true;
        cfg->dataDir               = std::move(dataDir);
        cfg->sessionStoreDirectory = std::move(root);
        return cfg;
    };

    // 1) dataDir 为空 + root 为空 → 不创建持久化 (内存模式)
    {
        agentxx::agent::CodeAgent agent(makeCfg("", ""));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore == nullptr);
    }
    // 2) dataDir 非空 → 创建持久化到 {dataDir}/sqlite/sessions/
    {
        agentxx::agent::CodeAgent agent(makeCfg("/tmp/agentxx-test-data", ""));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore != nullptr);
    }
    // 3) dataDir 为空但显式指定 sessionStoreDirectory → 仍持久化 (显式路径)
    {
        agentxx::agent::CodeAgent agent(makeCfg("", "/tmp/agentxx-test-sessions"));
        XX_TEST_EXPECT_TRUE(agent.agentContext->sessions->sessionStore != nullptr);
    }

    co_return;
}

asio::awaitable<void> test_agent_io_session_bus() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    cfg->prompt.systemPrompt  = "You are a helpful assistant.";
    g_da_sim_response_content = "Hello from IO session bus test!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io = std::make_shared<TestAgentIO>();
    // 首次调用, 应创建 session bus 并注册 IO
    auto result = co_await agent.runTurnAsync("io_session_test", "Hello", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    // session bus 应已创建
    auto session = agent.agentContext->sessions->get("io_session_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    XX_TEST_EXPECT_TRUE(session->bus != nullptr);
    // IO 应已注册到 session
    XX_TEST_EXPECT_TRUE(session->io != nullptr);

    // turn 开始时应经 sendToPeer 产出 TurnStart delta
    XX_TEST_EXPECT_TRUE(io->deltaCount > 0);

    co_return;
}

/// 轮次统计系统提示由 agent 线程插入:
/// - 带 io 运行一轮后, viewMessages 末尾应包含 System 消息 (轮次统计, 含
///   模型名 / tps / 时长)
/// - io 应收到 MessageTip WireDelta, 其 msgId 与 viewMessages 中消息 id 一致
asio::awaitable<void> test_agent_turn_system_message() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    cfg->prompt.systemPrompt  = "You are a helpful assistant.";
    g_da_sim_response_content = "System message test!";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("sysmsg_test", "Hello", io);
    XX_TEST_EXPECT_FALSE(result.hasError);

    auto session = agent.agentContext->sessions->get("sysmsg_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);

    // viewMessages 应包含 Tip 轮次统计消息 (模型名 · t/s · 时长 · 时间)
    bool        foundStat = false;
    std::string statMsgId;
    for (const auto& vm : session->viewWindow()) {
        if (vm.role == agentxx::agent::ViewMessage::Role::Tip) {
            foundStat = true;
            statMsgId = vm.id;
            XX_TEST_EXPECT_TRUE(vm.text.find("test-sim") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.text.find("t/s") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.text.find("·") != std::string::npos);
            XX_TEST_EXPECT_TRUE(vm.durationMs > 0);
        }
    }
    XX_TEST_EXPECT_TRUE(foundStat);

    // io 应收到 InsertMessage WireDelta, 携带完整 ViewMessage, msgId 与历史消息一致
    // (本轮还含用户行/正文定稿行等其他 insert_message, 只比对 Tip 那一条)
    bool foundDelta = false;
    for (const auto& d : io->deltas) {
        if (d.type == agentxx::agent::WireDelta::Type::InsertMessage && d.message
            && d.message->role == agentxx::agent::ViewMessage::Role::Tip) {
            foundDelta = true;
            XX_TEST_EXPECT_EQ(d.message->id, statMsgId);
            XX_TEST_EXPECT_TRUE(!d.message->text.empty());
        }
    }
    XX_TEST_EXPECT_TRUE(foundDelta);

    co_return;
}

asio::awaitable<void> test_agent_io_null() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Null IO test.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // 传入 nullptr IO, 验证不崩溃
    auto result = co_await agent.runTurnAsync("null_io_test", "test", nullptr);

    XX_TEST_EXPECT_FALSE(result.hasError);

    co_return;
}

asio::awaitable<void> test_agent_session_activity_streaming() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Activity check response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("activity_stream_test", "Check", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    auto session = agent.agentContext->sessions->get("activity_stream_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    // 流结束后 activity 应为 Idle
    XX_TEST_EXPECT_TRUE(session->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_session_activity_toolcall() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_act_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io     = std::make_shared<TestAgentIO>();
    auto result = co_await agent.runTurnAsync("activity_tool_test", "List", io);

    XX_TEST_EXPECT_FALSE(result.hasError);
    auto session = agent.agentContext->sessions->get("activity_tool_test");
    // tool 执行结束后 activity 恢复 Idle
    XX_TEST_EXPECT_TRUE(session->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_multi_session_io() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Multi-session response.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto ioA = std::make_shared<TestAgentIO>();
    auto ioB = std::make_shared<TestAgentIO>();

    auto resA = co_await agent.runTurnAsync("session_a", "Hello A", ioA);
    XX_TEST_EXPECT_FALSE(resA.hasError);

    auto resB = co_await agent.runTurnAsync("session_b", "Hello B", ioB);
    XX_TEST_EXPECT_FALSE(resB.hasError);

    // 两个 session 应独立, 都有自己的 bus
    auto sA = agent.agentContext->sessions->get("session_a");
    auto sB = agent.agentContext->sessions->get("session_b");
    XX_TEST_EXPECT_TRUE(sA->bus != nullptr);
    XX_TEST_EXPECT_TRUE(sB->bus != nullptr);
    XX_TEST_EXPECT_TRUE(sA->bus != sB->bus); // 不同 session 不同 bus
    XX_TEST_EXPECT_TRUE(sA->io != nullptr);
    XX_TEST_EXPECT_TRUE(sB->io != nullptr);
    // 各自 activity 独立
    XX_TEST_EXPECT_TRUE(sA->activity == agentxx::agent::SessionActivity::Idle);
    XX_TEST_EXPECT_TRUE(sB->activity == agentxx::agent::SessionActivity::Idle);

    co_return;
}

asio::awaitable<void> test_agent_reuse_session_bus() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                  = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl        = baseUrl;
    cfg->model.apiKey         = "EMPTY";
    cfg->model.modelName      = "test-sim";
    g_da_sim_response_content = "Reuse session bus test.";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    auto io = std::make_shared<TestAgentIO>();

    // 多轮: 同一 session, bus 应只创建一次
    auto r1 = co_await agent.runTurnAsync("reuse_test", "Turn 1", io);
    XX_TEST_EXPECT_FALSE(r1.hasError);

    auto session = agent.agentContext->sessions->get("reuse_test");
    auto busPtr  = session->bus.get();

    auto r2 = co_await agent.runTurnAsync("reuse_test", "Turn 2", io);
    XX_TEST_EXPECT_FALSE(r2.hasError);

    // 同一 session 应复用同一个 bus (指针不变)
    XX_TEST_EXPECT_TRUE(session->bus.get() == busPtr);

    co_return;
}

/// LLM API 持续失败时, ModelCall 重试耗尽后应重抛异常停止本轮执行,
/// 而不是: 忽略异常 -> 节点假装成功返回空输出 -> [xx_has_tool_calls] 误路由 ->
/// 重复执行最后一次 toolcall 并插入重复结果 -> llm<->tools 无限循环 (消息无限堆积)
asio::awaitable<void> test_agent_llm_retry_exhaust() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";
    // 重试 1 次即停止, 缩短测试等待时间 (退避 3 秒)
    cfg->llmMaxRetry = 1;

    g_da_sim_request_count = 0;
    g_da_sim_fail_count    = 0;

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // ---- 第一轮: llm 返回 tool_calls, tools 执行一次 ----
    g_da_sim_response_content = "";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_retry_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    auto r1 = co_await agent.runTurnAsync("retry_test", "List files", nullptr);
    XX_TEST_EXPECT_FALSE(r1.hasError);
    // 2 次请求: tool_calls 请求 + tools 执行后回 llm 的收尾请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

    // ---- 第二轮: llm 持续失败 (重试耗尽后应结束本轮) ----
    g_da_sim_response_content = "fallback text"; // bug 场景下第 4 次请求会成功返回此文本
    g_da_sim_tool_calls = utilxx_base::Json::array();
    // 接下来 2 次请求返回 500: 第 1 次失败 + 1 次重试失败
    g_da_sim_fail_count = 2;

    auto r2 = co_await agent.runTurnAsync("retry_test", "Continue", nullptr);

    // 重试耗尽后停止会话执行 (重抛 -> base_agent 报告错误): 共 4 次请求
    // (第一轮 2 次 + 本轮 2 次失败), 不再继续请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 4);
    // 重试耗尽 -> 会话以错误结束 (停止执行), 而不是无限循环
    XX_TEST_EXPECT_TRUE(r2.hasError);

    // 末尾消息为 assistant 且包含失败提示
    auto session = agent.agentContext->sessions->get("retry_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    auto msgs = session->llmMessagesJson();
    XX_TEST_EXPECT_TRUE(msgs.is_array());
    const auto& last = msgs.back();
    XX_TEST_EXPECT_TRUE(last["role"] == "assistant");
    XX_TEST_EXPECT_TRUE(last["content"].dump().find("[Exception aborted]") != std::string::npos);

    // toolcall 只执行了一次: 整个上下文中的 tool 结果消息数 == 1
    int toolResultCount = 0;
    for (const auto& m : msgs) {
        if (m["role"] == "tool") {
            toolResultCount++;
        }
    }
    XX_TEST_EXPECT_EQ(toolResultCount, 1);

    co_return;
}

/// Toolcall 节点拦截普通异常: 中间件 onToolcallStart 抛异常时,
/// 插入 `[Error: ... (tool call aborted at Start phase)]` 错误消息并继续调度
/// (agent 基于错误继续运行), 而不是终止会话; 取消/中断 仍重抛由 base_agent 控制流处理
asio::awaitable<void> test_agent_toolcall_intercept_exception() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    g_da_sim_request_count    = 0;
    g_da_sim_fail_count       = 0;
    g_da_sim_response_content = "Final answer after tool error.";
    g_da_sim_tool_calls       = utilxx_base::Json::array({
        utilxx_base::Json{
                          {"index", 0},
                          {"id", "call_intercept_1"},
                          {"type", "function"},
                          {"function",
                   utilxx_base::Json{
                       {"name", "agentxx_filesystem_list"},
                       {"arguments", "{}"},
             }},
                          },
    });

    agentxx::agent::CodeAgent agent(cfg);
    co_await agent.init();

    // init 后插入抛异常中间件 (不带工具, 无需在 init 前注册)
    agent.agentContext->middlewareHandleContext->handles.push_back(
        std::make_shared<ThrowToolcallStartMiddleware>(agent.agentContext)
    );

    auto result = co_await agent.runTurnAsync("intercept_test", "Run tool", nullptr);

    // toolcall 拦截异常 -> agent 继续运行 -> 会话正常结束 (非错误/非中断)
    XX_TEST_EXPECT_FALSE(result.hasError);
    XX_TEST_EXPECT_FALSE(result.interrupted);
    // 2 次请求: tool_calls 请求 + 拦截后回 llm 的收尾请求
    XX_TEST_EXPECT_EQ(g_da_sim_request_count.load(), 2);

    // 上下文包含 `[Error: ... (tool call aborted at Start phase)]` 错误消息 +
    // 末尾为最终回答
    auto session = agent.agentContext->sessions->get("intercept_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    auto msgs = session->llmMessagesJson();
    XX_TEST_EXPECT_TRUE(msgs.is_array());
    bool hasErrorMsg  = false;
    bool hasErrorFlag = false;
    for (const auto& m : msgs) {
        // 匹配 "aborted at Start phase": 实际插入格式为
        // "[Error: {exceptionStr} (tool call aborted at Start phase)]" (带错误详情)
        if (m["role"] == "tool"
            && m["content"].dump().find("aborted at Start phase") != std::string::npos) {
            hasErrorMsg = true;
            // 终态: 由工具执行层写入消息的 extra, 界面/CLI 只看这个字段
            // (不再看结果文本前缀)
            hasErrorFlag = m.contains("extra") && m["extra"].is_object()
                           && m["extra"].value("status", std::string{}) == "failed";
        }
    }
    XX_TEST_EXPECT_TRUE(hasErrorMsg);
    XX_TEST_EXPECT_TRUE(hasErrorFlag);
    const auto& last = msgs.back();
    XX_TEST_EXPECT_TRUE(last["role"] == "assistant");
    XX_TEST_EXPECT_TRUE(last["content"].dump().find("Final answer") != std::string::npos);

    co_return;
}

/// 验证 buildSystemPrompt 与 WireGetContext 上下文查询携带 systemPrompt:
/// 1) agent.buildSystemPrompt 正确拼加载置的系统提示词
/// 2) 客户端请求 WireGetContext 时, 服务端返回的上下文中包含 role 为 "system" 的消息,
///    且 content 等于 buildSystemPrompt 的结果
asio::awaitable<void> test_agent_build_system_prompt_and_wire_get_context() {
    auto cfg                                    = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl                          = "http://127.0.0.1:1234";
    cfg->model.modelName                        = "test-sim";
    cfg->prompt.systemPrompt                    = "You are a helpful coding assistant.";
    cfg->prompt.appendSystemPrompts["planning"] = "## Planning Guide";

    auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    // 1) 验证 buildSystemPrompt 正确拼接主 prompt 与附加 prompt
    auto prompt = agent->buildSystemPrompt("sys_prompt_session");
    XX_TEST_EXPECT_TRUE(prompt.find("You are a helpful coding assistant.") != std::string::npos);
    XX_TEST_EXPECT_TRUE(prompt.find("## Planning Guide") != std::string::npos);

    // 2) 验证新会话下请求 WireGetContext 时, 服务端自动补充 systemPrompt
    auto                                         ex = co_await asio::this_coro::executor;
    agentxx::agent::SessionServerAgentIO::Config ioCfg;
    ioCfg.sessionId = "sys_prompt_session";
    auto serverIo   = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, ioCfg);

    // 创建虚拟客户端 IO 接入测试传输通道
    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);
    serverIo->setTransport(std::move(serverT));

    // 发送 WireGetContext
    serverIo->onPeerMessage(
        agentxx::agent::WireMessage{agentxx::agent::WireGetContext{"sys_prompt_session"}}
    );

    // 客户端等待接收 WireContextMessages 响应
    auto resp = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        XX_TEST_EXPECT_TRUE(std::holds_alternative<agentxx::agent::WireContextMessages>(*resp));
        if (std::holds_alternative<agentxx::agent::WireContextMessages>(*resp)) {
            const auto& m = std::get<agentxx::agent::WireContextMessages>(*resp);
            XX_TEST_EXPECT_TRUE(m.messages.is_array());
            XX_TEST_EXPECT_TRUE(!m.messages.empty());
            if (!m.messages.empty()) {
                const auto& first = m.messages.front();
                XX_TEST_EXPECT_EQ(first.value("role", std::string{}), std::string{"system"});
                XX_TEST_EXPECT_EQ(first.value("content", std::string{}), prompt);
            }
        }
    }
    clientT->close();

    co_return;
}

// ---------------------------------------------------------------------------
// 系统提示词的会话级取值 (工作目录 / Temp 目录):
//  1) AgentPrompt::renderVars 替换 `${work_dir}` / `${temp_dir}` / `${session_id}`;
//     取不到时写成 unknown, 其余 `{}` 内容原样保留 (不按 fmt 模板解析)
//  2) AgentContext::sessionTempDir 为 {系统临时目录}/agentxx/{会话 ID}
//  3) 默认系统提示词拼接后含工作目录与临时目录, 且不留 token
//  4) 工作目录取会话真实所在目录 (不含 worktree 绑定): worktree 绑定只影响
//     工具/权限的相对路径基准, 提示词里的工作目录保持不变
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_system_prompt_session_dirs() {
    // 1) 占位符替换
    {
        agentxx::agent::PromptSessionVars vars;
        vars.workDir    = "/work/dir";
        vars.tempDir    = "/tmp/agentxx/s1";
        vars.sessionId  = "s1";
        const auto text = agentxx::agent::AgentPrompt::renderVars(
            R"_(dir=${work_dir} temp=${temp_dir} sid=${session_id} json={"a":1} brace={)_",
            vars
        );
        XX_TEST_EXPECT_TRUE(text.find("dir=/work/dir") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("temp=/tmp/agentxx/s1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("sid=s1") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find(R"_(json={"a":1} brace={)_") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("${") == std::string::npos);
    }
    // 取不到时写成 unknown (不留 token, 也不留空目录名)
    {
        const auto text = agentxx::agent::AgentPrompt::renderVars(
            "w=${work_dir} t=${temp_dir}",
            agentxx::agent::PromptSessionVars{}
        );
        XX_TEST_EXPECT_EQ(text, std::string{"w=unknown t=unknown"});
    }

    // 2) 临时目录: {系统临时目录}/agentxx/{清洗后的会话 ID} (空 ID 记为 default)
    {
        std::error_code ec;
        const auto      tmpRoot = std::filesystem::temp_directory_path(ec).generic_string();
        XX_TEST_EXPECT_FALSE(ec);

        const std::string sessionId = "会话/1";
        const auto        dir       = agentxx::agent::AgentContext::sessionTempDir(sessionId);
        XX_TEST_EXPECT_EQ(
            dir,
            (std::filesystem::path(tmpRoot) / "agentxx"
             / agentxx::agent::SessionStore::sanitizeSessionId(sessionId))
                .generic_string()
        );
        XX_TEST_EXPECT_EQ(
            agentxx::agent::AgentContext::sessionTempDir(""),
            (std::filesystem::path(tmpRoot) / "agentxx" / "default").generic_string()
        );
    }

    // 3) 默认系统提示词 (未覆写 cfg->prompt) 的生成结果
    {
        auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl   = "http://127.0.0.1:1234";
        cfg->model.modelName = "test-sim";

        auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
        co_await agent->init();

        const std::string sessionId = "prompt_dirs_session";
        const auto        prompt    = agent->buildSystemPrompt(sessionId);
        XX_TEST_EXPECT_TRUE(prompt.find("## Working Directory") != std::string::npos);
        XX_TEST_EXPECT_TRUE(prompt.find("${") == std::string::npos);
        // 临时目录取值为 {系统临时目录}/agentxx/{会话 ID}/
        XX_TEST_EXPECT_TRUE(
            prompt.find(agentxx::agent::AgentContext::sessionTempDir(sessionId))
            != std::string::npos
        );
        // 会话工作目录覆写后提示词跟随 (未覆写时为 agent 配置目录 / 进程 cwd)
        agent->getContext()->setSessionWorkDir(sessionId, "/custom/work/dir");
        XX_TEST_EXPECT_TRUE(prompt.find("/custom/work/dir") == std::string::npos);
        XX_TEST_EXPECT_TRUE(
            agent->buildSystemPrompt(sessionId).find("/custom/work/dir") != std::string::npos
        );

        // worktree 绑定只影响工具/权限的相对路径基准 (getSessionWorkDir),
        // 不改变提示词里的工作目录 (进出 worktree 经工具调用, 模型从工具结果得知)
        auto session = agent->getContext()->getSession(sessionId);
        XX_TEST_EXPECT_TRUE(session != nullptr);
        if (session) {
            session->setWorktreeBinding(agentxx::agent::WorktreeBinding{
                .name     = "prompt_dirs_wt",
                .path     = "/wt/prompt_dirs_wt",
                .branch   = "agentxx/wt-prompt_dirs_wt",
                .repoRoot = "/repo",
            });
            XX_TEST_EXPECT_EQ(
                agent->getContext()->getSessionWorkDir(sessionId),
                std::string{"/wt/prompt_dirs_wt"}
            );
            const auto wtPrompt = agent->buildSystemPrompt(sessionId);
            XX_TEST_EXPECT_TRUE(wtPrompt.find("/custom/work/dir") != std::string::npos);
            XX_TEST_EXPECT_TRUE(wtPrompt.find("/wt/prompt_dirs_wt") == std::string::npos);
        }
    }

    co_return;
}

// ---------------------------------------------------------------------------
// 系统提示词的归属拆分:
//  1) `systemPrompt` 只放人设 (身份 / 代码任务工作方式 / 回答风格), 不放主程序约定
//  2) 主程序约定与通用准则在附加段内置段里 (core-runtime / core-workdir / core-behavior)
//  3) 自定义 systemPrompt 后生成结果仍包含这些内置段, 占位符照常替换
//  4) 内置段与插件段同为 order 0, 按键名字典序排列
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_system_prompt_builtin_sections() {
    using agentxx::agent::AgentPrompt;

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1234";
    cfg->model.modelName = "test-sim";

    // 1) 出厂状态: 三个内置段都在
    for (const auto key : {AgentPrompt::kSectionCoreRuntime,
                           AgentPrompt::kSectionCoreWorkDir,
                           AgentPrompt::kSectionCoreBehavior}) {
        XX_TEST_EXPECT_TRUE(cfg->prompt.appendSystemPrompts.count(key) == 1);
        XX_TEST_EXPECT_TRUE(AgentPrompt::isBuiltinSectionKey(key));
        auto it = cfg->prompt.appendSystemPrompts.find(key);
        XX_TEST_EXPECT_TRUE(it != cfg->prompt.appendSystemPrompts.end());
        if (it != cfg->prompt.appendSystemPrompts.end()) {
            XX_TEST_EXPECT_FALSE(it->second.empty());
        }
    }
    XX_TEST_EXPECT_FALSE(AgentPrompt::isBuiltinSectionKey("planning"));

    // 2) 人设里不再有主程序约定; 代码任务的工作方式与回答风格留着
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Context Markers") == std::string::npos);
    XX_TEST_EXPECT_TRUE(
        cfg->prompt.systemPrompt.find("## Working Directory") == std::string::npos
    );
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Core Behavior") == std::string::npos);
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Working on Code") != std::string::npos);
    XX_TEST_EXPECT_TRUE(
        cfg->prompt.systemPrompt.find("**Writing code comments**") != std::string::npos
    );
    XX_TEST_EXPECT_TRUE(cfg->prompt.systemPrompt.find("## Response Style") != std::string::npos);

    // 3) 自定义人设 (只写自己的身份与风格) 后, 约定段仍然拼进去
    cfg->prompt.systemPrompt = "You are Bob, a terse assistant.";
    auto agent               = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    const std::string sessionId = "builtin_sections_session";
    const auto        combined  = agent->buildSystemPrompt(sessionId);
    XX_TEST_EXPECT_TRUE(combined.find("You are Bob, a terse assistant.") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Agent Runtime") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("### Context Markers") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Working Directory") != std::string::npos);
    XX_TEST_EXPECT_TRUE(combined.find("## Core Behavior") != std::string::npos);
    // 人设被整段替换后, 代码任务段落不再出现 (它属于人设, 不属于内置段)
    XX_TEST_EXPECT_TRUE(combined.find("## Working on Code") == std::string::npos);
    // 占位符照常替换 (内置段里的 ${work_dir} / ${temp_dir} / ${platform})
    XX_TEST_EXPECT_TRUE(combined.find("${") == std::string::npos);

    // 4) 顺序: 内置段不单独设 order, 与插件段 (order 0) 一起按键名排序
    cfg->prompt.setAppendSection("planning", "## Planning Guide", 0, "plugin:planning");
    std::string orderKeys;
    for (const auto& section : cfg->prompt.orderedAppendSections()) {
        orderKeys += std::string{section.key} + ",";
    }
    XX_TEST_EXPECT_TRUE(orderKeys.starts_with("core-behavior,core-runtime,core-workdir,"));

    co_return;
}

// ---------------------------------------------------------------------------
// 权限状态 wire 接口 (Info 侧边栏授权按钮的服务端侧)
//  1) WireGetPermissionState -> WirePermissionState (反映权限中间件当前状态)
//  2) WireSetFullAuth(..) -> 权限中间件状态切换 + 向客户端广播新状态
//     (客户端据此刷新 "[ 完全授权 ] / [ 询问授权 ]" 按钮)
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_permission_state_wire() {
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1234";
    cfg->model.modelName = "test-sim";

    auto agent = std::make_shared<agentxx::agent::CodeAgent>(cfg);
    co_await agent->init();

    auto* permission = findPermissionMiddleware(*agent);
    XX_TEST_EXPECT_TRUE(permission != nullptr);
    if (permission == nullptr) {
        co_return;
    }
    XX_TEST_EXPECT_FALSE(permission->isFullAuthorized());

    auto                                         ex = co_await asio::this_coro::executor;
    agentxx::agent::SessionServerAgentIO::Config ioCfg;
    ioCfg.sessionId = "perm_state_session";
    auto serverIo   = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, ioCfg);

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);
    serverIo->setTransport(std::move(serverT));

    // 1) 查询: 未完全授权
    serverIo->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireGetPermissionState{}});
    auto resp = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp.has_value()) {
        auto* st = std::get_if<agentxx::agent::WirePermissionState>(&resp.value());
        XX_TEST_EXPECT_TRUE(st != nullptr);
        if (st != nullptr) {
            XX_TEST_EXPECT_FALSE(st->fullAuth);
        }
    }

    // 2) 切换为完全授权: 中间件状态置位, 客户端收到广播的新状态
    serverIo->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireSetFullAuth{true}});
    XX_TEST_EXPECT_TRUE(permission->isFullAuthorized());
    auto resp2 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp2.has_value());
    if (resp2.has_value()) {
        auto* st = std::get_if<agentxx::agent::WirePermissionState>(&resp2.value());
        XX_TEST_EXPECT_TRUE(st != nullptr);
        if (st != nullptr) {
            XX_TEST_EXPECT_TRUE(st->fullAuth);
        }
    }

    // 3) 恢复询问态: 状态回落, 客户端同样收到广播
    serverIo->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireSetFullAuth{false}});
    XX_TEST_EXPECT_FALSE(permission->isFullAuthorized());
    auto resp3 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp3.has_value());
    if (resp3.has_value()) {
        auto* st = std::get_if<agentxx::agent::WirePermissionState>(&resp3.value());
        XX_TEST_EXPECT_TRUE(st != nullptr);
        if (st != nullptr) {
            XX_TEST_EXPECT_FALSE(st->fullAuth);
        }
    }

    // 4) 再次查询与当前状态一致 (切换后查询不返回陈旧值)
    serverIo->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireGetPermissionState{}});
    auto resp4 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp4.has_value());
    if (resp4.has_value()) {
        auto* st = std::get_if<agentxx::agent::WirePermissionState>(&resp4.value());
        XX_TEST_EXPECT_TRUE(st != nullptr);
        if (st != nullptr) {
            XX_TEST_EXPECT_FALSE(st->fullAuth);
        }
    }

    clientT->close();
    serverIo->stop();

    co_return;
}

// ---------------------------------------------------------------------------
// 图构建回退: 插件把执行图改坏 (结构非法, 编译/校验期抛异常) 时,
// BaseAgent 必须回退默认图且**保持可用**
// - 回归点: 回退后仍能正常跑完一轮
// ---------------------------------------------------------------------------
asio::awaitable<void> test_agent_graph_build_fallback() {
    auto sim     = startDaSimServer();
    auto baseUrl = "http://127.0.0.1:" + std::to_string(sim.port);

    auto cfg                 = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl       = baseUrl;
    cfg->model.apiKey        = "EMPTY";
    cfg->model.modelName     = "test-sim";
    cfg->prompt.systemPrompt = "You are a helpful assistant.";

    /// 首次生成图定义时返回非法图 (模拟插件经 graph 接口表 set_graph_json
    /// 写入非法结构): 构建抛异常 → 触发回退; 回退时取正常默认图
    class BrokenGraphAgent : public agentxx::agent::CodeAgent {
    public:

        int graphDefCalls = 0;

        using CodeAgent::CodeAgent;

    protected:

        neograph::json initGraphDefinition() override {
            ++graphDefCalls;
            if (graphDefCalls == 1) {
                // 结构非法 ("nodes" 必须是对象): 图编译期即抛异常
                return neograph::json{
                    {"schema_version", 1              },
                    {"nodes",          "not-an-object"}
                };
            }
            return CodeAgent::initGraphDefinition();
        }
    };

    g_da_sim_response_content     = "fallback graph works";
    g_da_sim_tool_calls           = utilxx_base::Json::array();
    g_da_sim_tool_calls_remaining = -1;

    BrokenGraphAgent agent(cfg);
    // init 不应抛异常 (回退默认图成功)
    co_await agent.init();
    XX_TEST_EXPECT_TRUE(agent.engine != nullptr);
    XX_TEST_EXPECT_EQ(agent.graphDefCalls, 2);

    // 回退图可用: 无工具纯文本轮次正常完成
    auto result = co_await agent.runTurnAsync("graph_fallback_test", "hello", nullptr);
    XX_TEST_EXPECT_FALSE(result.hasError);

    auto session = agent.agentContext->sessions->get("graph_fallback_test");
    XX_TEST_EXPECT_TRUE(session != nullptr);
    if (session) {
        // 回退图确实跑完了: 上下文里有 assistant 回复
        bool hasAssistant = false;
        // 默认图的 system prompt (instructions) 必须已注入:
        // 回退分支复用 moved-from NodeContext 时 instructions 为空
        bool hasSystem = false;
        for (const auto& m : session->llmMessagesJson()) {
            const auto role = m.value("role", std::string{});
            if (role == "assistant") {
                hasAssistant = true;
            }
            if (role == "system") {
                hasSystem = true;
                // 系统消息为"主 prompt + 各附加段拼接"结果, 主 prompt 必须出现在其中
                // (回退分支复用 moved-from NodeContext 时 instructions 为空)
                XX_TEST_EXPECT_TRUE(
                    m.value("content", std::string{}).find(cfg->prompt.systemPrompt)
                    != std::string::npos
                );
            }
        }
        XX_TEST_EXPECT_TRUE(hasAssistant);
        XX_TEST_EXPECT_TRUE(hasSystem);
    }
}

asio::awaitable<TestResult> run_agent_tests() {
    // 注: g_da_* 为本编译单元匿名命名空间私有变量,
    // 其他模块 (test_agent_host/session_persistence/remote_agent 等) 的断言
    // 不再可能经头文件宏泄漏计入此处, 无需在此清零防御

    try {
        co_await test_agent_init();
        co_await test_agent_permission_mode_rules();
        co_await test_permission_normalize_path();
        co_await test_agent_single_input();
        co_await test_agent_conversation_turn();
        co_await test_agent_tool_calls();
        co_await test_agent_multi_turn();
        co_await test_agent_has_tool_calls_condition();
        co_await test_agent_context_not_in_graph_state();
        co_await test_agent_large_history();
        co_await test_agent_nonstream();
        co_await test_agent_persistence_datadir_gate();
        co_await test_agent_io_session_bus();
        co_await test_agent_turn_system_message();
        co_await test_agent_io_null();
        co_await test_agent_session_activity_streaming();
        co_await test_agent_session_activity_toolcall();
        co_await test_agent_multi_session_io();
        co_await test_agent_reuse_session_bus();
        co_await test_agent_llm_retry_exhaust();
        co_await test_agent_llm_error_policy();
        co_await test_agent_toolcall_intercept_exception();
        co_await test_agent_build_system_prompt_and_wire_get_context();
        co_await test_agent_system_prompt_session_dirs();
        co_await test_agent_system_prompt_builtin_sections();
        co_await test_agent_permission_state_wire();
        co_await test_agent_graph_build_fallback();
    } catch (const std::exception& e) {
        TEST_FAIL << "agent suite exception: " << e.what() << std::endl;
        g_da_failed++;
    }

    co_return TestResult{g_da_passed, g_da_failed};
}

} // namespace test
} // namespace agentxx
