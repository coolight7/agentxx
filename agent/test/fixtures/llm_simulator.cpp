#include "agentxx-test/fixtures/llm_simulator.h"

#include "utilxx/http_client.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace agentxx {
namespace test {

// ===========================================================================
// 增强版 LLM 模拟器的实现
// ===========================================================================
// 所有量的读写都在包装内部加锁 (说明见 llm_simulator.h 的 DaSimValue)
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

// 模拟前缀缓存 (见 llm_simulator.h 说明)
DaSimValue<bool>   g_da_sim_prefix_cache_enabled{false};
DaSimValue<double> g_da_sim_last_cache_ratio{0.0};
DaSimValue<int>    g_da_sim_last_cached_tokens{0};
DaSimValue<int>    g_da_sim_last_prompt_tokens{0};
/// 上一条成功请求 (模拟缓存的前缀基准)
static utilxx_base::Json g_da_sim_prev_for_cache = utilxx_base::Json::object();

/// 模拟器共享量的锁 (说明见 llm_simulator.h)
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

struct DaSimStateGuard::Snapshot {
    std::string                            responseContent;
    int                                    promptTokens     = 0;
    int                                    completionTokens = 0;
    utilxx_base::Json                      toolCalls;
    std::vector<utilxx_base::Json>         responseScript;
    utilxx_base::Json                      lastRequest;
    std::vector<utilxx_base::Json>         requests;
    std::string                            reasoningContent;
    int                                    delayMs              = 0;
    int                                    requestCount         = 0;
    int                                    failCount            = 0;
    int                                    failStatus           = 0;
    std::string                            failBody;
    int                                    toolCallsRemaining   = -1;
    bool                                   prefixCacheEnabled   = false;
    double                                 lastCacheRatio       = 0.0;
    int                                    lastCachedTokens     = 0;
    int                                    lastPromptTokens     = 0;
};

DaSimStateGuard::DaSimStateGuard() : snapshot_(std::make_unique<Snapshot>()) {
    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
    snapshot_->responseContent     = g_da_sim_response_content.raw();
    snapshot_->promptTokens        = g_da_sim_prompt_tokens.raw();
    snapshot_->completionTokens    = g_da_sim_completion_tokens.raw();
    snapshot_->toolCalls           = g_da_sim_tool_calls.raw();
    snapshot_->responseScript      = g_da_sim_response_script.raw();
    snapshot_->lastRequest         = g_da_sim_last_request.raw();
    snapshot_->requests            = g_da_sim_requests.raw();
    snapshot_->reasoningContent    = g_da_sim_reasoning_content.raw();
    snapshot_->delayMs             = g_da_sim_delay_ms.raw();
    snapshot_->requestCount        = g_da_sim_request_count.load();
    snapshot_->failCount           = g_da_sim_fail_count.raw();
    snapshot_->failStatus          = g_da_sim_fail_status.raw();
    snapshot_->failBody            = g_da_sim_fail_body.raw();
    snapshot_->toolCallsRemaining  = g_da_sim_tool_calls_remaining.raw();
    snapshot_->prefixCacheEnabled  = g_da_sim_prefix_cache_enabled.raw();
    snapshot_->lastCacheRatio      = g_da_sim_last_cache_ratio.raw();
    snapshot_->lastCachedTokens    = g_da_sim_last_cached_tokens.raw();
    snapshot_->lastPromptTokens    = g_da_sim_last_prompt_tokens.raw();
}

DaSimStateGuard::~DaSimStateGuard() {
    if (!snapshot_) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(daSimMutex());
    g_da_sim_response_content.raw()     = snapshot_->responseContent;
    g_da_sim_prompt_tokens.raw()        = snapshot_->promptTokens;
    g_da_sim_completion_tokens.raw()    = snapshot_->completionTokens;
    g_da_sim_tool_calls.raw()           = snapshot_->toolCalls;
    g_da_sim_response_script.raw()      = snapshot_->responseScript;
    g_da_sim_last_request.raw()         = snapshot_->lastRequest;
    g_da_sim_requests.raw()             = snapshot_->requests;
    g_da_sim_reasoning_content.raw()    = snapshot_->reasoningContent;
    g_da_sim_delay_ms.raw()             = snapshot_->delayMs;
    g_da_sim_request_count.store(snapshot_->requestCount);
    g_da_sim_fail_count.raw()           = snapshot_->failCount;
    g_da_sim_fail_status.raw()          = snapshot_->failStatus;
    g_da_sim_fail_body.raw()            = snapshot_->failBody;
    g_da_sim_tool_calls_remaining.raw() = snapshot_->toolCallsRemaining;
    g_da_sim_prefix_cache_enabled.raw() = snapshot_->prefixCacheEnabled;
    g_da_sim_last_cache_ratio.raw()     = snapshot_->lastCacheRatio;
    g_da_sim_last_cached_tokens.raw()   = snapshot_->lastCachedTokens;
    g_da_sim_last_prompt_tokens.raw()   = snapshot_->lastPromptTokens;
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
        g_da_sim_response_script.clear();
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
        g_da_sim_response_script.clear();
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

} // namespace test
} // namespace agentxx
