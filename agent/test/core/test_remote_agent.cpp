#include "agentxx-test/core/test_remote_agent.h"
#include "agentxx-test/core/test_agent.h" // 本地 LLM 模拟器 startDaSimServer/g_da_sim_*
#include "agentxx-test/test_coro_util.h"
#include "agentxx/agent/base_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/io/agent_server.h"
#include "agentxx/agent/io/channel_io_transport.h"
#include "agentxx/agent/io/session_server_agent_io.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/io/ws_io_transport.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/middlewares/middleware.h"
#include "utilxx/http_server.h"
#include "utilxx/ws_client.h"
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_remote_passed = 0;
int g_remote_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_remote_passed
#define XX_TEST_FAILED g_remote_failed

namespace agentxx {
namespace test {

// 原 agentxx::util 已拆分: 基础件在 utilxx_base, 重依赖工具在 utilxx
using namespace utilxx_base;
using namespace utilxx;
namespace io = agentxx::agent::io;
using agentxx::agent::SessionServerAgentIO;

// ---------------------------------------------------------------------------
// 测试用 IO: 记录收到的 delta/sync/turnResult/contextStats
// ---------------------------------------------------------------------------

class TestIO : public agentxx::agent::AgentIOBase {
public:

    std::vector<agentxx::agent::WireDelta> deltas;
    std::atomic<int>                       syncCount{0};
    std::atomic<int>                       turnResultCount{0};
    std::atomic<bool>                      lastTurnInterrupted{false};
    std::atomic<uint64_t>                  lastCtxTokens{0};
    std::atomic<uint64_t>                  lastMaxTokens{0};
    std::atomic<double>                    lastTps{0.0};
    std::atomic<uint64_t>                  lastPromptTokens{0};
    std::atomic<uint64_t>                  lastCompletionTokens{0};
    std::atomic<uint64_t>                  lastTotalTokens{0};
    std::atomic<uint64_t>                  lastCachedTokens{0};
    /// 最近一次推送的会话标题 (WireContextStats::sessionTitle)
    std::mutex                             titleMu;
    std::string                            lastSessionTitle;
    std::mutex                             mu;

    void onDelta(const agentxx::agent::WireDelta& delta) override {
        std::lock_guard<std::mutex> lock(mu);
        deltas.push_back(delta);
    }

    void onSync(const agentxx::agent::WireSyncPayload&) override {
        syncCount.fetch_add(1);
    }

    void onTurnResult(const agentxx::agent::WireTurnResult& r) override {
        turnResultCount.fetch_add(1);
        lastTurnInterrupted.store(r.interrupted);
    }

    void onContextStats(const agentxx::agent::WireContextStats& s) override {
        lastCtxTokens.store(s.contextTokens);
        lastMaxTokens.store(s.maxContextTokens);
        lastTps.store(s.tps);
        lastPromptTokens.store(s.promptTokens);
        lastCompletionTokens.store(s.completionTokens);
        lastTotalTokens.store(s.totalTokens);
        lastCachedTokens.store(s.cachedPromptTokens);
        {
            std::lock_guard<std::mutex> lock(titleMu);
            lastSessionTitle = s.sessionTitle;
        }
    }

    std::string sessionTitle() {
        std::lock_guard<std::mutex> lock(titleMu);
        return lastSessionTitle;
    }

    asio::awaitable<std::optional<std::string>> getInput() override {
        co_return std::nullopt;
    }

    asio::awaitable<utilxx_base::Json>
        handleInterrupt(std::string_view, std::string_view, std::string_view, std::string_view)
            override {
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json{
            {"allow", "true"}
        });
    }

    size_t deltaCount() {
        std::lock_guard<std::mutex> lock(mu);
        return deltas.size();
    }

    std::string deltaText(size_t i) {
        std::lock_guard<std::mutex> lock(mu);
        return i < deltas.size() ? deltas[i].text : std::string{};
    }
};

static asio::awaitable<void> testSleep(asio::any_io_executor ex, std::chrono::milliseconds d) {
    asio::steady_timer t(ex);
    t.expires_after(d);
    utilxx_base::AsioErrorCode ec;
    co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
}

// ---------------------------------------------------------------------------
// WS 收发辅助 (服务端 handler 内使用)
// ---------------------------------------------------------------------------

static asio::awaitable<bool> wsSendJson(HttpServer::WsStream& ws, const utilxx_base::Json& j) {
    auto s = j.dump();
    ws.text(true);
    utilxx_base::AsioErrorCode ec;
    co_await ws.async_write(asio::buffer(s), asio::redirect_error(asio::use_awaitable, ec));
    co_return !ec;
}

static asio::awaitable<std::optional<utilxx_base::Json>> wsRecvJson(HttpServer::WsStream& ws) {
    boost::beast::flat_buffer  buf;
    utilxx_base::AsioErrorCode ec;
    co_await ws.async_read(buf, asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        co_return std::nullopt;
    }
    try {
        co_return utilxx_base::Json::parse(boost::beast::buffers_to_string(buf.data()));
    } catch (const std::exception&) {
        co_return std::nullopt;
    }
}

static uint16_t startServerAndWait(HttpServer& server, std::thread& th) {
    th = std::thread([&server]() {
        server.start();
    });
    for (int i = 0; i < 100; ++i) {
        auto port = server.port();
        if (port != 0) {
            return port;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return 0;
}

// ---------------------------------------------------------------------------
// 1. 协议序列化往返 (WsAgentIOTransport::serialize/deserialize)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_protocol_roundtrip() {
    using agentxx::agent::ViewMessage;
    using agentxx::agent::WireDelta;
    using agentxx::agent::WireMessage;
    using agentxx::agent::WireSyncPayload;
    using agentxx::agent::WsAgentIOTransport;

    {
        WireDelta d;
        d.type    = WireDelta::Type::TextToken;
        d.seq     = 5;
        d.text    = "abc";
        d.msgId   = "m1";
        auto json = WsAgentIOTransport::serialize(WireMessage{d});
        auto back = WsAgentIOTransport::deserialize(json);
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::TextToken);
                XX_TEST_EXPECT_EQ(bd->seq, uint64_t{5});
                XX_TEST_EXPECT_EQ(bd->text, std::string("abc"));
                XX_TEST_EXPECT_EQ(bd->msgId, std::string("m1"));
            }
        }
    }
    {
        // 流式段开始: 角色 + 思考元数据往返 (v4 新增)
        WireDelta d;
        d.type        = WireDelta::Type::StreamBegin;
        d.seq         = 6;
        d.msgId       = "m2";
        d.startTimeMs = 1700000000123LL;
        d.streamRole  = ViewMessage::Role::Think;
        d.think       = ViewMessage::ThinkData{
            .reasoningTokens = 12,
            .isEncrypted     = true,
        };
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{d}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::StreamBegin);
                XX_TEST_EXPECT_EQ(bd->msgId, std::string("m2"));
                XX_TEST_EXPECT_EQ(bd->startTimeMs, int64_t{1700000000123LL});
                XX_TEST_EXPECT_TRUE(bd->streamRole == ViewMessage::Role::Think);
                XX_TEST_EXPECT_TRUE(bd->think.has_value());
                if (bd->think) {
                    XX_TEST_EXPECT_EQ(bd->think->reasoningTokens, 12);
                    XX_TEST_EXPECT_TRUE(bd->think->isEncrypted);
                }
            }
        }
    }
    {
        // 整条消息插入 (工具行 / 定稿行): 成败与耗时都在行上
        auto tool = ViewMessage::makeText(ViewMessage::Role::Tool, R"({"cmd":"ls"})");
        tool.tool             = ViewMessage::ToolData{};
        tool.tool->toolName   = "bash";
        tool.tool->toolCallId = "tc1";
        tool.tool->toolResult = "output";
        tool.tool->status     = agentxx::util::ToolStatus::Failed;
        tool.tool->toolFinished = true;

        WireDelta d;
        d.type    = WireDelta::Type::UpdateMessage;
        d.seq     = 9;
        d.msgId   = tool.id;
        d.message = std::make_shared<ViewMessage>(tool);
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{d}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::UpdateMessage);
                XX_TEST_EXPECT_TRUE(bd->message != nullptr);
                if (bd->message) {
                    XX_TEST_EXPECT_TRUE(bd->message->role == ViewMessage::Role::Tool);
                    XX_TEST_EXPECT_EQ(bd->message->text, std::string(R"({"cmd":"ls"})"));
                    XX_TEST_EXPECT_TRUE(bd->message->tool.has_value());
                    if (bd->message->tool) {
                        XX_TEST_EXPECT_EQ(bd->message->tool->toolName, std::string("bash"));
                        XX_TEST_EXPECT_TRUE(
                            bd->message->tool->status == agentxx::util::ToolStatus::Failed
                        );
                        XX_TEST_EXPECT_TRUE(bd->message->tool->toolFinished);
                    }
                }
            }
        }
    }
    {
        // MessageUITip: 通用提示消息 delta 序列化往返
        WireDelta d;
        d.type    = WireDelta::Type::MessageUITip;
        d.seq     = 11;
        d.tipType = WireDelta::TipType::Warning;
        d.text    = "LLM API 请求失败，6 秒后自动重试 (2/5)，错误: connection reset";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{d}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::MessageUITip);
                XX_TEST_EXPECT_TRUE(bd->tipType == WireDelta::TipType::Warning);
                XX_TEST_EXPECT_EQ(
                    bd->text,
                    std::string("LLM API 请求失败，6 秒后自动重试 (2/5)，错误: connection reset")
                );
            }
        }
    }
    {
        // MessageUITip: Error 级别往返
        WireDelta d;
        d.type    = WireDelta::Type::MessageUITip;
        d.tipType = WireDelta::TipType::Error;
        d.text    = "something went wrong";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{d}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::MessageUITip);
                XX_TEST_EXPECT_TRUE(bd->tipType == WireDelta::TipType::Error);
                XX_TEST_EXPECT_EQ(bd->text, std::string("something went wrong"));
            }
        }
    }
    {
        // ThinkToken: 加密 thinking 内容 WireDelta 序列化往返
        WireDelta d;
        d.type  = WireDelta::Type::ThinkToken;
        d.seq   = 15;
        d.text  = "";
        d.think = ViewMessage::ThinkData{
            .reasoningTokens = 250,
            .isEncrypted     = true,
        };
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{d}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* bd = std::get_if<WireDelta>(&*back);
            XX_TEST_EXPECT_TRUE(bd != nullptr);
            if (bd) {
                XX_TEST_EXPECT_TRUE(bd->type == WireDelta::Type::ThinkToken);
                XX_TEST_EXPECT_EQ(bd->seq, uint64_t{15});
                XX_TEST_EXPECT_TRUE(bd->text.empty());
                XX_TEST_EXPECT_TRUE(bd->think.has_value());
                if (bd->think) {
                    XX_TEST_EXPECT_TRUE(bd->think->isEncrypted);
                    XX_TEST_EXPECT_EQ(bd->think->reasoningTokens, 250);
                }
            }
        }
    }
    {
        WireSyncPayload p;
        p.fromIndex = 2;
        auto vm     = ViewMessage::makeText(ViewMessage::Role::User, "hi");
        vm.id       = "id1";
        p.messages.push_back(std::move(vm));
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{p}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* sp = std::get_if<WireSyncPayload>(&*back);
            XX_TEST_EXPECT_TRUE(sp != nullptr);
            if (sp) {
                XX_TEST_EXPECT_EQ(sp->fromIndex, uint64_t{2});
                XX_TEST_EXPECT_EQ(sp->messages.size(), size_t{1});
                if (!sp->messages.empty()) {
                    XX_TEST_EXPECT_EQ(sp->messages[0].id, std::string("id1"));
                    XX_TEST_EXPECT_TRUE(sp->messages[0].role == ViewMessage::Role::User);
                    XX_TEST_EXPECT_EQ(sp->messages[0].text, std::string("hi"));
                }
            }
        }
    }
    {
        agentxx::agent::WireHello hello{"sess", "tok", 3, "", "zh-cn"};
        hello.historyTail = 100;
        auto                      json = WsAgentIOTransport::serialize(WireMessage{hello});
        auto                      back = WsAgentIOTransport::deserialize(json);
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* h = std::get_if<agentxx::agent::WireHello>(&*back);
            XX_TEST_EXPECT_TRUE(h != nullptr);
            if (h) {
                XX_TEST_EXPECT_EQ(h->sessionId, std::string("sess"));
                XX_TEST_EXPECT_EQ(h->token, std::string("tok"));
                XX_TEST_EXPECT_EQ(h->lastSeq, uint64_t{3});
                XX_TEST_EXPECT_EQ(h->historyTail, int32_t{100});
                XX_TEST_EXPECT_EQ(h->language, std::string("zh-cn"));
            }
        }
    }
    {
        agentxx::agent::WireInterruptRequest ir{7, "sess", "node", "val", "{}"};
        auto                                 json = WsAgentIOTransport::serialize(WireMessage{ir});
        auto                                 back = WsAgentIOTransport::deserialize(json);
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireInterruptRequest>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->id, int64_t{7});
            }
        }
    }
    {
        agentxx::agent::WireInterruptExpired expired{7, "sess"};
        auto json = WsAgentIOTransport::serialize(WireMessage{expired});
        auto back = WsAgentIOTransport::deserialize(json);
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* e = std::get_if<agentxx::agent::WireInterruptExpired>(&*back);
            XX_TEST_EXPECT_TRUE(e != nullptr);
            if (e) {
                XX_TEST_EXPECT_EQ(e->id, int64_t{7});
                XX_TEST_EXPECT_EQ(e->sessionId, std::string("sess"));
            }
        }
    }
    {
        // 用户输入附带模型选择 (TUI 切模型随下一条消息携带, BaseAgent 新一轮
        // 会话自动切换): 序列化往返须完整保留 model 字段
        agentxx::agent::WireUserInput ui{"sess", "hello", "model-b"};
        auto                          json = WsAgentIOTransport::serialize(WireMessage{ui});
        auto                          back = WsAgentIOTransport::deserialize(json);
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireUserInput>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, std::string("sess"));
                XX_TEST_EXPECT_EQ(r->text, std::string("hello"));
                XX_TEST_EXPECT_EQ(r->model, std::string("model-b"));
            }
        }

        // 未携带模型: model 为空且 JSON 不输出 "model" 字段 (保持旧格式,
        // 旧客户端向后兼容)
        agentxx::agent::WireUserInput plain{"sess", "hi"};
        auto                          plainJson = WsAgentIOTransport::serialize(WireMessage{plain});
        XX_TEST_EXPECT_TRUE(plainJson.find("\"model\"") == std::string::npos);
        auto plainBack = WsAgentIOTransport::deserialize(plainJson);
        XX_TEST_EXPECT_TRUE(plainBack.has_value());
        if (plainBack) {
            auto* r = std::get_if<agentxx::agent::WireUserInput>(&*plainBack);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_TRUE(r->model.empty());
            }
        }
    }
    {
        agentxx::agent::WireListSessions ls{};
        ls.beforeMs = 1712345678000;
        ls.beforeId = "t9";
        ls.limit    = 50;
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{ls}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireListSessions>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                // 分页字段 (keyset 游标 + 页大小) 经 WS JSON 往返保持
                XX_TEST_EXPECT_EQ(r->beforeMs, int64_t{1712345678000});
                XX_TEST_EXPECT_EQ(r->beforeId, std::string("t9"));
                XX_TEST_EXPECT_EQ(r->limit, uint32_t{50});
            }
        }
    }
    {
        agentxx::agent::WireListSessions legacy{};
        auto                             back
            = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{legacy}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            // 缺省请求 (全部列举): 分页字段序列化时省略, 反序列化为默认值
            auto* r = std::get_if<agentxx::agent::WireListSessions>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->beforeMs, int64_t{0});
                XX_TEST_EXPECT_TRUE(r->beforeId.empty());
                XX_TEST_EXPECT_EQ(r->limit, uint32_t{0});
            }
        }
    }
    {
        agentxx::agent::WireSessionList sl;
        sl.sessions.push_back(agentxx::agent::SessionInfo{"t1", "title-1", 1712345678000});
        sl.sessions.push_back(agentxx::agent::SessionInfo{"t2", "", 0});
        sl.totalCount = 42;
        sl.hasMore    = true;
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{sl}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireSessionList>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessions.size(), size_t{2});
                if (r->sessions.size() == 2) {
                    XX_TEST_EXPECT_EQ(r->sessions[0].sessionId, std::string("t1"));
                    XX_TEST_EXPECT_EQ(r->sessions[0].title, std::string("title-1"));
                    XX_TEST_EXPECT_EQ(r->sessions[0].lastActiveMs, int64_t{1712345678000});
                    XX_TEST_EXPECT_EQ(r->sessions[1].sessionId, std::string("t2"));
                    XX_TEST_EXPECT_TRUE(r->sessions[1].title.empty());
                    XX_TEST_EXPECT_EQ(r->sessions[1].lastActiveMs, int64_t{0});
                }
                // 分页元数据往返
                XX_TEST_EXPECT_EQ(r->totalCount, uint64_t{42});
                XX_TEST_EXPECT_TRUE(r->hasMore);
            }
        }
    }
    {
        agentxx::agent::WireSwitchSession sw{"target-session"};
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{sw}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireSwitchSession>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, std::string("target-session"));
            }
        }
    }
    {
        // 插件事件转发: WirePluginData 序列化往返 (载荷为插件定义 schema 的
        // JSON 字符串, 主程序只原样转发; 系统资源占用数据通道 (agentxx_system_monitor
        // 周期采集) 与 codegraph 索引状态均走本通道)
        agentxx::agent::WirePluginData pd;
        pd.topic = "plugin.agentxx_system_monitor.usage";
        pd.data
            = R"({"cpu":42.5,"mem_total_mb":16384,"mem_used_mb":8192,"mem_percent":50.0,"gpus":[{"name":"NVIDIA RTX 4090","dedicated_vram_mb":24576,"dedicated_vram_used_mb":12000,"shared_vram_mb":8192,"shared_vram_used_mb":100,"usage_percent":33.3}]})";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{pd}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WirePluginData>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->topic, pd.topic);
                // JSON 字符串原样往返
                XX_TEST_EXPECT_EQ(r->data, pd.data);
            }
        }
    }
    {
        // client 插件事件上行: WirePluginDataUp 序列化往返 (如 /sysinfo 开关
        // 同步 agentxx_system_monitor.usage_enabled)
        agentxx::agent::WirePluginDataUp pu;
        pu.topic = "agentxx.client.plugin.agentxx_system_monitor.usage_enabled";
        pu.data  = R"({"enabled":true})";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{pu}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WirePluginDataUp>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->topic, pu.topic);
                XX_TEST_EXPECT_EQ(r->data, pu.data);
            }
        }
    }
    {
        // 消息队列同步: WireMessageQueueUpdate 序列化往返
        agentxx::agent::WireMessageQueueUpdate qu;
        qu.sessionId = "session-q";
        agentxx::agent::MessageQueueItem it1;
        it1.id          = "q-1";
        it1.text        = "task 1";
        it1.model       = "model-a";
        it1.createdAtMs = 123456789;
        qu.items.push_back(it1);
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{qu}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireMessageQueueUpdate>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, qu.sessionId);
                XX_TEST_EXPECT_EQ(r->items.size(), size_t{1});
                if (!r->items.empty()) {
                    XX_TEST_EXPECT_EQ(r->items[0].id, it1.id);
                    XX_TEST_EXPECT_EQ(r->items[0].text, it1.text);
                    XX_TEST_EXPECT_EQ(r->items[0].model, it1.model);
                    XX_TEST_EXPECT_EQ(r->items[0].createdAtMs, it1.createdAtMs);
                }
            }
        }
    }
    {
        // 清空消息队列: WireClearMessageQueue
        agentxx::agent::WireClearMessageQueue cq;
        cq.sessionId = "session-q";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{cq}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireClearMessageQueue>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, cq.sessionId);
            }
        }
    }
    {
        // 删除消息队列条目: WireRemoveQueueItem
        agentxx::agent::WireRemoveQueueItem rq;
        rq.sessionId = "session-q";
        rq.itemId    = "q-2";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{rq}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireRemoveQueueItem>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, rq.sessionId);
                XX_TEST_EXPECT_EQ(r->itemId, rq.itemId);
            }
        }
    }
    {
        // 插队执行: WireInterruptAndRunNext
        agentxx::agent::WireInterruptAndRunNext in;
        in.sessionId = "session-q";
        auto back = WsAgentIOTransport::deserialize(WsAgentIOTransport::serialize(WireMessage{in}));
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back) {
            auto* r = std::get_if<agentxx::agent::WireInterruptAndRunNext>(&*back);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_EQ(r->sessionId, in.sessionId);
            }
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 2. WsAgentIOTransport 回环 (client <-> echo server)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_transport_loopback() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/echo", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        // 先回应 helloAck 完成握手, 之后 echo
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            co_await wsSendJson(ws, *j);
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/echo";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);

    // 连接阶段: 握手前为 unhandshaken
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Unhandshaken);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);
    // 握手成功且已带 sessionId: ready
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Ready);

    if (ok) {
        agentxx::agent::WireUserInput input{"session", "ping"};
        transport->send(agentxx::agent::WireMessage{input});

        auto recvMsg = co_await transport->recv();
        XX_TEST_EXPECT_TRUE(recvMsg.has_value());
        if (recvMsg) {
            auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*recvMsg);
            XX_TEST_EXPECT_TRUE(ui != nullptr);
            if (ui) {
                XX_TEST_EXPECT_EQ(ui->text, std::string("ping"));
            }
        }
    }
    transport->close();
    // 关闭后进入 draining (不再受理新请求)
    XX_TEST_EXPECT_TRUE(transport->stage() == agentxx::agent::WireConnectionStage::Draining);

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 3. 客户端握手 + 一轮对话 (WsAgentIOTransport + TestIO vs fake server)
// ---------------------------------------------------------------------------

static asio::awaitable<void> fakeAgentHandler(HttpServer::WsStream& ws) {
    auto hello = co_await wsRecvJson(ws);
    if (!hello) {
        co_return;
    }
    // 与真实服务端同语义: 版本不在 [kMinVersion, kVersion] 内明确拒绝 (判定与原因文案
    // 和服务端共用一份 `WireProtocol::checkVersion`), 并在应答里声明本端版本与能力
    // —— 客户端据此判断可用功能
    const auto clientVersion = static_cast<int>(hello->value("protocolVersion", int64_t{0}));
    const auto versionCheck  = agentxx::agent::WireProtocol::checkVersion(clientVersion);
    if (versionCheck != agentxx::agent::WireProtocol::VersionCheck::Ok) {
        co_await wsSendJson(
            ws,
            io::makeHelloAck(
                false,
                hello->value("sessionId", std::string{}),
                {},
                {},
                "",
                "",
                agentxx::agent::WireProtocol::versionRejectReason(versionCheck, clientVersion),
                agentxx::agent::WireProtocol::kVersion,
                agentxx::agent::serverWireCapabilities()
            )
        );
        co_return;
    }
    bool ok = (hello->value("token", std::string{}) == "test-token");
    co_await wsSendJson(
        ws,
        io::makeHelloAck(
            ok,
            hello->value("sessionId", std::string{}),
            {},
            {},
            "",
            "",
            ok ? std::string{} : std::string{"invalid token"},
            agentxx::agent::WireProtocol::kVersion,
            agentxx::agent::serverWireCapabilities()
        )
    );
    if (!ok) {
        co_return;
    }
    for (;;) {
        auto j = co_await wsRecvJson(ws);
        if (!j) {
            co_return;
        }
        auto t = io::msgType(*j);
        if (t == io::MsgType::UserInput) {
            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 1;
            d.text = "hello from server";
            co_await wsSendJson(ws, io::makeDeltaMsg(d));
            co_await wsSendJson(
                ws,
                io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
            );
        } else if (t == io::MsgType::Ping) {
            co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
        }
    }
}

// 老服务端: 握手回 ok=true, 但声明一个低于 `kMinVersion` 的协议版本
// (老版本服务端不做版本协商, 只会把自己的版本回过来)
static asio::awaitable<void> fakeOldServerHandler(HttpServer::WsStream& ws) {
    auto hello = co_await wsRecvJson(ws);
    if (!hello) {
        co_return;
    }
    co_await wsSendJson(
        ws,
        io::makeHelloAck(
            true,
            hello->value("sessionId", std::string{}),
            {},
            {},
            "",
            "",
            std::string{},
            agentxx::agent::WireProtocol::kMinVersion - 1,
            agentxx::agent::serverWireCapabilities()
        )
    );
    co_return;
}

static asio::awaitable<void> test_remote_client_handshake() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", fakeAgentHandler);
    // 老服务端: 接受握手, 但应答里声明一个低于 `kMinVersion` 的版本 ——
    // 客户端必须自己拒绝 (老服务端会按旧规则理解请求/数据)
    server.enableWebSocket("/agent-old", fakeOldServerHandler);

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    // ----- 正确 token: 握手成功 + 一轮对话 -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{10};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        auto io = std::make_shared<TestIO>();
        io->setTransport(transport);

        agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
        bool                      ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_TRUE(ok);
        // 服务端在 HelloAck 里回传协议版本与能力声明
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_TRUE(ack->ok);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(ack->capabilities.size(), size_t{1});
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }

        if (ok) {
            asio::co_spawn(
                ex,
                keepAliveRun([io]() -> asio::awaitable<void> {
                    co_await io->runTransportLoop();
                }),
                asio::detached
            );

            io->sendToPeer(agentxx::agent::WireUserInput{"session", "hi"});
            co_await testSleep(ex, std::chrono::milliseconds{500});

            XX_TEST_EXPECT_TRUE(io->deltaCount() > 0);
            if (io->deltaCount() > 0) {
                XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("hello from server"));
            }
            XX_TEST_EXPECT_TRUE(io->turnResultCount.load() > 0);
        }
        transport->close();
    }

    // ----- 错误 token: 握手失败 -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "wrong-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"session", "wrong-token", 0, ""};
        bool                      ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        transport->close();
    }

    // ----- 老客户端 (未声明协议版本, 解析为 0): 低于 kMinVersion, 明确拒绝 -----
    // 老客户端按旧规则理解数据 (只看结果文本前缀判断工具成败), 继续跑会得到错误结论
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
        hello.protocolVersion = 0; // 老客户端: 不带版本号
        hello.capabilities.clear();
        bool ok = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("older") != std::string::npos);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(ack->capabilities.size(), size_t{1});
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    // ----- 协议版本高于服务端: 明确拒绝 (不静默降级) -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            url,
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
        hello.protocolVersion = agentxx::agent::WireProtocol::kVersion + 1;
        bool ok               = co_await transport->connect(hello);
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("newer") != std::string::npos);
            XX_TEST_EXPECT_EQ(ack->protocolVersion, agentxx::agent::WireProtocol::kVersion);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    // ----- 服务端版本过老: 客户端自己拒绝 (老服务端按旧规则理解数据) -----
    {
        agentxx::agent::WsAgentIOTransport::Config cfg;
        cfg.heartbeatInterval = std::chrono::seconds{60};
        cfg.authTimeout       = std::chrono::seconds{3};
        utilxx::WsClientConfig wsCfg;
        wsCfg.recvTimeout = std::chrono::seconds{5};

        auto transport = std::make_shared<agentxx::agent::WsAgentIOTransport>(
            ex,
            "ws://127.0.0.1:" + std::to_string(port) + "/agent-old",
            "test-token",
            cfg,
            wsCfg
        );
        agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
        bool                      ok = co_await transport->connect(hello);
        // 服务端回 ok=true, 但版本低于 kMinVersion: 握手仍按失败处理
        XX_TEST_EXPECT_FALSE(ok);
        if (auto ack = transport->lastHelloAck(); ack.has_value()) {
            XX_TEST_EXPECT_FALSE(ack->ok);
            XX_TEST_EXPECT_TRUE(ack->error.find("older") != std::string::npos);
            XX_TEST_EXPECT_TRUE(ack->error.find("remote program") != std::string::npos);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }
        transport->close();
    }

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 4. SessionServerAgentIO: delta 环形缓冲 + 增量重放 (经 ChannelAgentIOTransport)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_replay() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId      = "session";
    cfg.deltaBufferCap = 100;
    auto sc            = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );

    // 强制 transport: 先加载再产出事件 (sendToPeer 同时写缓冲并实时转发 client)
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    for (uint64_t s = 1; s <= 5; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "t" + std::to_string(s);
        sc->sendToPeer(d);
    }

    // lastSeq=3 -> 应增量重放 seq 4,5
    agentxx::agent::WireHello hello{"session", "", 3, ""};
    sc->handleHello(hello);

    // 从 client 端读取: 先收到 5 条实时 delta, 随后 HelloAck, 最后增量重放 delta(4), delta(5)。
    // (客户端握手循环会丢弃 HelloAck 之前的消息, 故服务端必须先发 HelloAck 再重放)
    std::vector<agentxx::agent::WireMessage> received;
    for (int i = 0; i < 8; ++i) {
        auto msg = co_await clientT->recv();
        if (!msg) {
            break;
        }
        received.push_back(std::move(*msg));
    }

    XX_TEST_EXPECT_EQ(received.size(), size_t{8});
    if (received.size() >= 8) {
        // 前 5 条为实时转发的 delta
        for (uint64_t s = 1; s <= 5; ++s) {
            auto* d = std::get_if<agentxx::agent::WireDelta>(&received[s - 1]);
            XX_TEST_EXPECT_TRUE(d != nullptr);
            if (d) {
                XX_TEST_EXPECT_EQ(d->seq, s);
            }
        }
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&received[5]);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
        }
        // 重放的 delta 不应重复写入缓冲 (seq 守卫), 此处收到重放 seq 4,5
        auto* d0 = std::get_if<agentxx::agent::WireDelta>(&received[6]);
        auto* d1 = std::get_if<agentxx::agent::WireDelta>(&received[7]);
        XX_TEST_EXPECT_TRUE(d0 != nullptr);
        XX_TEST_EXPECT_TRUE(d1 != nullptr);
        if (d0 && d1) {
            XX_TEST_EXPECT_EQ(d0->seq, uint64_t{4});
            XX_TEST_EXPECT_EQ(d1->seq, uint64_t{5});
        }
    }
    // 显式关闭: 使挂起的 recv 完成, 避免 detached/挂起协程持有 transport 泄漏
    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 5. SessionServerAgentIO: 缓冲过旧 -> 回退完整 Sync
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_replay_fallback() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId      = "session";
    cfg.deltaBufferCap = 3;
    auto sc            = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );

    // 强制 transport: 先加载再产出事件
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    for (uint64_t s = 1; s <= 10; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        sc->sendToPeer(d);
    }

    // lastSeq=2 -> 缓冲保留 8,9,10; 2+1=3 < 8 -> 完整 Sync
    agentxx::agent::WireHello hello{"session", "", 2, ""};
    sc->handleHello(hello);

    // 先排空 10 条实时转发的 delta
    for (int i = 0; i < 10; ++i) {
        auto liveMsg = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(liveMsg.has_value());
    }

    // HelloAck 须最先到达, 随后全部 WireSyncPayload
    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireHelloAck>(&*ackMsg) != nullptr);
    }
    auto msg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(msg.has_value());
    if (msg) {
        auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*msg);
        XX_TEST_EXPECT_TRUE(sp != nullptr);
    }
    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// SessionServerAgentIO: 客户端记录的序号超过服务端当前 seq -> 回退完整 Sync
//   - 服务端进程重启/会话重建后 seq 从 0 重新计数, 而客户端仍带旧序号 (如 100)
//   - 如果只判 "缓冲最旧序号 > 客户端序号" 才回退: 客户端序号高于缓冲尾时返回**空增量**,
//     客户端既收不到 sync 也收不到 delta → 重连成功后界面永不刷新
//   - 当前设计: 客户端序号超过缓冲尾 -> 回退完整 Sync (客户端据 sync.deltaSeq 重置序号)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_seq_regression_fallback() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId = "session";
    auto sc       = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    // 服务端新会话: 只产出少量 delta (seq 1..3)
    for (uint64_t s = 1; s <= 3; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "t" + std::to_string(s);
        sc->sendToPeer(d);
    }

    // 客户端携带旧序号 100 (来自重启前的服务端实例)
    agentxx::agent::WireHello hello{"session", "", 100, ""};
    sc->handleHello(hello);

    // 排空 3 条实时 delta
    for (int i = 0; i < 3; ++i) {
        auto live = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(live.has_value());
    }

    // HelloAck 后必须收到**完整 Sync** (而非空增量): 否则客户端永远停在旧状态
    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireHelloAck>(&*ackMsg) != nullptr);
    }
    auto msg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(msg.has_value());
    if (msg) {
        auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*msg);
        XX_TEST_EXPECT_TRUE(sp != nullptr);
    }

    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 6. SessionServerAgentIO: 请求级超时 (handleInterrupt 无响应 -> 超时返回,
//    并通知客户端中断已过期)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_interrupt_timeout() {
    auto ex = co_await asio::this_coro::executor;

    auto gracePair = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT   = std::move(gracePair.first);
    auto serverT   = std::move(gracePair.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId        = "session";
    cfg.interruptTimeout = std::chrono::milliseconds{300};
    auto sc              = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    auto start   = std::chrono::steady_clock::now();
    auto result  = co_await sc->handleInterrupt("session", "node", "val", "{}");
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    );

    XX_TEST_EXPECT_TRUE(result.is_array());
    XX_TEST_EXPECT_TRUE(elapsed.count() >= 250 && elapsed.count() < 3000);

    // 超时后 server 应通知客户端该中断已过期 (客户端据此标记消息并结束等待);
    // channel 中先收到 WireInterruptRequest, 超时后再收到 WireInterruptExpired
    auto reqMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(reqMsg.has_value());
    if (reqMsg) {
        auto* req = std::get_if<agentxx::agent::WireInterruptRequest>(&*reqMsg);
        XX_TEST_EXPECT_TRUE(req != nullptr);
        if (req) {
            XX_TEST_EXPECT_EQ(req->id, int64_t{1});
        }
    }
    auto msg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(msg.has_value());
    if (msg) {
        auto* expired = std::get_if<agentxx::agent::WireInterruptExpired>(&*msg);
        XX_TEST_EXPECT_TRUE(expired != nullptr);
        if (expired) {
            XX_TEST_EXPECT_EQ(expired->id, int64_t{1});
            XX_TEST_EXPECT_EQ(expired->sessionId, std::string("session"));
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 7. SessionServerAgentIO: grace period 断线 -> 宽限期满失败挂起请求
//    (需显式打开 stopWhenAllClientsDisconnected; 默认断线不停止会话见下一用例)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_grace() {
    auto ex = co_await asio::this_coro::executor;

    auto gracePair = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT   = std::move(gracePair.first);
    auto serverT   = std::move(gracePair.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId                       = "session";
    cfg.stopWhenAllClientsDisconnected  = true;
    cfg.gracePeriod                     = std::chrono::milliseconds{200};
    cfg.interruptTimeout                = std::chrono::seconds{10};
    auto sc              = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));
    sc->setTurnActiveForTest(true);

    auto done = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([sc, done]() -> asio::awaitable<void> {
            co_await sc->handleInterrupt("session", "node", "val", "{}");
            *done = true;
            co_return;
        }),
        asio::detached
    );

    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_FALSE(*done);

    // 关闭 transport 模拟断线 -> 启动 grace (200ms); 期满无重连 -> 失败 pending
    sc->transport()->close();
    sc->onDisconnect();
    co_await testSleep(ex, std::chrono::milliseconds{500});

    XX_TEST_EXPECT_TRUE(*done);
    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 7b. SessionServerAgentIO: 默认 (stopWhenAllClientsDisconnected 关闭) 断线不停止会话
//     - 全部客户端断开后挂起的中断保持等待, 宽限期过去也不取消
//     - 迟到应答仍能结束本次等待
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_disconnect_keeps_running() {
    auto ex = co_await asio::this_coro::executor;

    auto gracePair = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT   = std::move(gracePair.first);
    auto serverT   = std::move(gracePair.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId        = "session-keep-running";
    cfg.gracePeriod      = std::chrono::milliseconds{50};
    cfg.interruptTimeout = std::chrono::seconds{10};
    XX_TEST_EXPECT_FALSE(cfg.stopWhenAllClientsDisconnected);

    auto sc = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));
    sc->setTurnActiveForTest(true);

    auto done = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([sc, done]() -> asio::awaitable<void> {
            co_await sc->handleInterrupt("session-keep-running", "node", "val", "{}");
            *done = true;
            co_return;
        }),
        asio::detached
    );

    // 客户端收到询问请求后断开全部连接
    auto reqMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(reqMsg.has_value());
    int64_t reqId = 0;
    if (reqMsg) {
        auto* req = std::get_if<agentxx::agent::WireInterruptRequest>(&*reqMsg);
        XX_TEST_EXPECT_TRUE(req != nullptr);
        if (req) {
            reqId = req->id;
        }
    }
    // 模拟传输断开: 关服务端传输 (alive() 变 false) 再由连接方通知端点
    sc->transport()->close();
    sc->onDisconnect();
    clientT->close();
    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{0});
    XX_TEST_EXPECT_FALSE(sc->hasAliveClient());

    // 超过 gracePeriod 仍不结束: 默认断线不停止会话
    co_await testSleep(ex, std::chrono::milliseconds{300});
    XX_TEST_EXPECT_FALSE(*done);

    // 迟到的应答仍能结束挂起的中断
    sc->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireInterruptResponse{
        .id     = reqId,
        .result = utilxx_base::Json::array({"true"}),
    }});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_TRUE(*done);

    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 8. 客户端断线自动重连 (WsAgentIOTransport) + 重连携带 lastSeq
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_client_reconnect() {
    std::atomic<int>  connCount{0};
    std::atomic<bool> sawResumeLastSeq{false};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        if (myConn >= 2 && hello->value("lastSeq", uint64_t{0}) > 0) {
            sawResumeLastSeq = true;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        if (myConn == 1) {
            auto j = co_await wsRecvJson(ws);
            if (j) {
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = 1;
                d.text = "before-drop";
                co_await wsSendJson(ws, io::makeDeltaMsg(d));
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
            co_return;
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            } else if (io::msgType(*j) == io::MsgType::Ping) {
                co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{100};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    io->sendToPeer(agentxx::agent::WireUserInput{"session", "msg1"});

    bool reconnected = false;
    for (int i = 0; i < 100; ++i) {
        if (connCount.load() >= 2) {
            reconnected = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(reconnected);
    co_await testSleep(ex, std::chrono::milliseconds{300});
    XX_TEST_EXPECT_TRUE(sawResumeLastSeq.load());

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 9. ChannelAgentIOTransport 回环 (进程内传输)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_channel_transport_loopback() {
    auto  ex      = co_await asio::this_coro::executor;
    auto  pair    = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto& clientT = *pair.first;
    auto& serverT = *pair.second;

    agentxx::agent::WireUserInput msg1{"session", "hello"};
    clientT.send(agentxx::agent::WireMessage{msg1});
    auto r1 = co_await serverT.recv();
    XX_TEST_EXPECT_TRUE(r1.has_value());
    if (r1) {
        auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*r1);
        XX_TEST_EXPECT_TRUE(ui != nullptr);
        if (ui) {
            XX_TEST_EXPECT_EQ(ui->text, std::string("hello"));
        }
    }

    agentxx::agent::WireCancel msg2{"session"};
    serverT.send(agentxx::agent::WireMessage{msg2});
    auto r2 = co_await clientT.recv();
    XX_TEST_EXPECT_TRUE(r2.has_value());
    if (r2) {
        auto* c = std::get_if<agentxx::agent::WireCancel>(&*r2);
        XX_TEST_EXPECT_TRUE(c != nullptr);
    }

    clientT.close();
    auto r3 = co_await serverT.recv();
    XX_TEST_EXPECT_FALSE(r3.has_value());
    serverT.close();
    co_return;
}

// ---------------------------------------------------------------------------
// 9b. runTransportLoop 绑定局部 transport (连接替换安全):
// 服务端同一 sessionId 新连接替换旧连接 (AgentServer::serveTransport 中
// setTransport + close 旧 transport) 时, 旧接收循环应随旧 transport 关闭而退出,
// 而不是跟随成员 transport_ 切换到新 transport 上继续 recv (消息被两个循环
// 瓜分 / 旧协程泄漏 / onDisconnect 重复触发)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_run_transport_loop_replace_transport() {
    auto ex = co_await asio::this_coro::executor;

    // 第一次连接的传输对 (controller 端 tA / 对端 tAPeer)
    // - 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    //   (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pairA  = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto tA     = std::move(pairA.first);
    auto tAPeer = std::move(pairA.second);
    // 替换后的新传输对 (controller 端 tB / 对端 tBPeer)
    auto pairB  = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto tB     = std::move(pairB.first);
    auto tBPeer = std::move(pairB.second);

    auto io = std::make_shared<TestIO>();
    io->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(tA)));

    // 旧接收循环 (对应旧连接的 serveTransport 协程), 完成时置 oldLoopExited
    std::atomic<bool> oldLoopExited{false};
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        [&oldLoopExited](std::exception_ptr) {
            oldLoopExited.store(true, std::memory_order_release);
        }
    );

    // 旧连接上收一条 WireDelta (确认循环工作)
    agentxx::agent::WireDelta da;
    da.type = agentxx::agent::WireDelta::Type::TextToken;
    da.text = "a";
    tAPeer->send(agentxx::agent::WireMessage{da});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(io->deltaText(0) == "a");
    XX_TEST_EXPECT_FALSE(oldLoopExited.load()); // 循环仍在运行

    // 模拟连接替换: 换用新 transport, 关闭旧 transport。
    // 注意 tB 是 unique_ptr, move 进 shared_ptr 后原指针为空, 后续 close 须
    // 使用保存的 shared_ptr 副本 (tBShared)
    auto tBShared = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(tB));
    io->setTransport(tBShared);
    tAPeer->close(); // 旧 transport 关闭 → 旧接收循环应退出

    co_await testSleep(ex, std::chrono::milliseconds{100});
    // 修复验证点: 旧循环随旧 transport 关闭而退出
    // (修复前绑定成员 transport_: 旧循环会切到新 transport 继续 recv, 此处为 false)
    XX_TEST_EXPECT_TRUE(oldLoopExited.load(std::memory_order_acquire));
    // 旧对端已不再使用, 立即释放 (避免与协程帧析构的时序竞争导致泄漏)
    tAPeer.reset();

    // 新接收循环 (模拟新连接的 serveTransport 发起): 绑定当前成员 transport_ (tB)
    std::atomic<bool> newLoopExited{false};
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        [&newLoopExited](std::exception_ptr) {
            newLoopExited.store(true, std::memory_order_release);
        }
    );

    // 新连接上收发消息正常 (无两个循环瓜分)
    agentxx::agent::WireDelta db;
    db.type = agentxx::agent::WireDelta::Type::TextToken;
    db.text = "b";
    tBPeer->send(agentxx::agent::WireMessage{db});
    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{2});
    XX_TEST_EXPECT_TRUE(io->deltaText(1) == "b");

    // 关闭新 transport, 等待新循环退出: 本测试持有的 io (shared_ptr) 是
    // runTransportLoop 协程的 this, 若协程未退出就返回, io/transport 析构后
    // 挂起的 recv 会访问已析构对象 (use-after-free)
    tBShared->close();
    tBPeer->close();
    for (int i = 0; i < 20 && !newLoopExited.load(std::memory_order_acquire); ++i) {
        co_await testSleep(ex, std::chrono::milliseconds{20});
    }
    XX_TEST_EXPECT_TRUE(newLoopExited.load(std::memory_order_acquire));
    // 等 co_spawn 状态机完全析构接收循环 (flag 在 handler 中置位, 状态机/帧
    // 析构紧随其后; 立即返回会让帧析构与对端/io 析构产生时序竞争, 偶发泄漏)
    co_await testSleep(ex, std::chrono::milliseconds{20});
    // 显式释放对端传输: 确保 tBPeer 在测试帧析构前销毁
    tBPeer.reset();
    co_return;
}

// ---------------------------------------------------------------------------
// 10. 客户端接收上下文统计 (context_stats)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_client_context_stats() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        // 上下文占用 + 会话累计用量 (输入/输出/缓存) 一并下发
        agentxx::agent::WireContextStats wireStats;
        wireStats.contextTokens      = 1234;
        wireStats.maxContextTokens   = 5678;
        wireStats.tps                = 12.5;
        wireStats.promptTokens       = 900;
        wireStats.completionTokens   = 100;
        wireStats.totalTokens        = 1000;
        wireStats.cachedPromptTokens = 600;
        wireStats.sessionTitle      = "demo session";
        co_await wsSendJson(ws, io::makeContextStats(wireStats));
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );
        co_await testSleep(ex, std::chrono::milliseconds{300});
        XX_TEST_EXPECT_EQ(io->lastCtxTokens.load(), uint64_t{1234});
        XX_TEST_EXPECT_EQ(io->lastMaxTokens.load(), uint64_t{5678});
        // tps 字段 round-trip (WireContextStats::tps)
        XX_TEST_EXPECT_TRUE(io->lastTps.load() > 12.0 && io->lastTps.load() < 13.0);
        // 会话累计用量字段 round-trip (界面据此显示已消耗/输入/输出/缓存 token)
        XX_TEST_EXPECT_EQ(io->lastPromptTokens.load(), uint64_t{900});
        XX_TEST_EXPECT_EQ(io->lastCompletionTokens.load(), uint64_t{100});
        XX_TEST_EXPECT_EQ(io->lastTotalTokens.load(), uint64_t{1000});
        XX_TEST_EXPECT_EQ(io->lastCachedTokens.load(), uint64_t{600});
        // 会话标题字段 round-trip (信息侧边栏顶部显示当前会话标题)
        XX_TEST_EXPECT_EQ(io->sessionTitle(), std::string{"demo session"});
    }
    transport->close();

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 11. 进程内集成: ChannelAgentIOTransport + AgentServer::serveTransport
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_channel_client_integration() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // fake server (经 channel 说协议)
    asio::co_spawn(
        ex,
        keepAliveRun([st = std::move(serverT)]() mutable -> asio::awaitable<void> {
            auto hello = co_await st->recv();
            if (!hello) {
                co_return;
            }
            auto* h = std::get_if<agentxx::agent::WireHello>(&*hello);
            if (!h) {
                co_return;
            }
            st->send(agentxx::agent::WireMessage{
                agentxx::agent::WireHelloAck{true, h->sessionId, {}}
            });
            for (;;) {
                auto m = co_await st->recv();
                if (!m) {
                    co_return;
                }
                auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*m);
                if (ui) {
                    agentxx::agent::WireDelta d;
                    d.type = agentxx::agent::WireDelta::Type::TextToken;
                    d.seq  = 1;
                    d.text = "chan-reply";
                    st->send(agentxx::agent::WireMessage{d});
                    st->send(agentxx::agent::WireMessage{
                        agentxx::agent::WireTurnResult{
                                                       .sessionId   = ui->sessionId,
                                                       .hasError    = false,
                                                       .interrupted = false,
                                                       }
                    });
                }
            }
        }),
        asio::detached
    );

    auto io = std::make_shared<TestIO>();
    io->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(clientT)));

    io->sendToPeer(agentxx::agent::WireHello{"session", "", 0, ""});
    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    co_await testSleep(ex, std::chrono::milliseconds{100});

    io->sendToPeer(agentxx::agent::WireUserInput{"session", "hi"});
    co_await testSleep(ex, std::chrono::milliseconds{300});

    XX_TEST_EXPECT_TRUE(io->deltaCount() > 0);
    if (io->deltaCount() > 0) {
        XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("chan-reply"));
    }
    XX_TEST_EXPECT_TRUE(io->turnResultCount.load() > 0);
    // 显式关闭 transport: 打破与无限循环 recv 的 detached 协程之间的循环引用,
    // 使其 recv 返回 nullopt 退出, 避免持有 transport 泄漏
    io->transport()->close();
    co_await testSleep(ex, std::chrono::milliseconds{100});
    co_return;
}

// ---------------------------------------------------------------------------
// 12. echo: 多轮输入往返
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_echo() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        uint64_t seq = 0;
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                auto                      text = j->value("text", std::string{});
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = ++seq;
                d.text = "echo:" + text;
                co_await wsSendJson(ws, io::makeDeltaMsg(d));
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            } else if (io::msgType(*j) == io::MsgType::Ping) {
                co_await wsSendJson(ws, io::makePong(j->value("t", int64_t{0})));
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );

        for (int i = 0; i < 3; ++i) {
            io->sendToPeer(agentxx::agent::WireUserInput{"session", "m" + std::to_string(i)});
            co_await testSleep(ex, std::chrono::milliseconds{200});
        }
        co_await testSleep(ex, std::chrono::milliseconds{200});
        XX_TEST_EXPECT_EQ(io->deltaCount(), size_t{3});
        if (io->deltaCount() == 3) {
            XX_TEST_EXPECT_EQ(io->deltaText(0), std::string("echo:m0"));
            XX_TEST_EXPECT_EQ(io->deltaText(2), std::string("echo:m2"));
        }
    }
    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 13. 并发写: 多线程同时 send, 验证无丢失
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_concurrent_writes() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex, 8192);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    const int                numThreads = 4;
    const int                perThread  = 100;
    std::vector<std::thread> threads;
    auto                     clientPtr = clientT.get();
    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([clientPtr, t, perThread]() {
            for (int i = 0; i < perThread; ++i) {
                agentxx::agent::WireUserInput msg{
                    "session",
                    std::to_string(t) + "-" + std::to_string(i)
                };
                clientPtr->send(agentxx::agent::WireMessage{std::move(msg)});
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    std::set<std::string> seen;
    for (int i = 0; i < numThreads * perThread; ++i) {
        auto msg = co_await serverT->recv();
        if (!msg) {
            break;
        }
        auto* ui = std::get_if<agentxx::agent::WireUserInput>(&*msg);
        if (ui) {
            seen.insert(ui->text);
        }
    }
    XX_TEST_EXPECT_EQ(seen.size(), size_t{numThreads * perThread});
    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    serverT->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 14. 多次断线重连: server 前 N 次连接立即断开, 客户端自动多次重连
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_multi_reconnect() {
    std::atomic<int> connCount{0};
    const int        dropTimes = 3;

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        if (myConn <= dropTimes) {
            co_return;
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    bool multiReconnect = false;
    for (int i = 0; i < 100; ++i) {
        if (connCount.load() > dropTimes) {
            multiReconnect = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(multiReconnect);
    XX_TEST_EXPECT_TRUE(connCount.load() >= dropTimes + 1);

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 15. 取消: 轮次进行中客户端发 cancel, server 收到并回 interrupted 结果
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_cancel() {
    std::atomic<bool> gotCancel{false};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            auto t = io::msgType(*j);
            if (t == io::MsgType::UserInput) {
                // 不立即回应, 等待 cancel
            } else if (t == io::MsgType::Cancel) {
                gotCancel.store(true);
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", true)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{10};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    if (ok) {
        asio::co_spawn(
            ex,
            keepAliveRun([io]() -> asio::awaitable<void> {
                co_await io->runTransportLoop();
            }),
            asio::detached
        );

        io->sendToPeer(agentxx::agent::WireUserInput{"session", "hi"});
        io->sendToPeer(agentxx::agent::WireCancel{"session"});
        co_await testSleep(ex, std::chrono::milliseconds{500});

        XX_TEST_EXPECT_TRUE(gotCancel.load());
        XX_TEST_EXPECT_TRUE(io->lastTurnInterrupted.load());
    }
    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 16. 重连 sync: 重连时 server 下发完整 Sync, 客户端 onSync 被调用
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_reconnect_sync() {
    std::atomic<int> connCount{0};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        if (myConn == 1) {
            auto j = co_await wsRecvJson(ws);
            if (j) {
                agentxx::agent::WireDelta d;
                d.type = agentxx::agent::WireDelta::Type::TextToken;
                d.seq  = 1;
                d.text = "x";
                co_await wsSendJson(ws, io::makeDeltaMsg(d));
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
            co_return;
        }
        agentxx::agent::WireSyncPayload sp;
        co_await wsSendJson(ws, io::makeSyncMsg(sp, 1));
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
            if (io::msgType(*j) == io::MsgType::UserInput) {
                co_await wsSendJson(
                    ws,
                    io::makeTurnResult(j->value("sessionId", std::string{}), false, "", false)
                );
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    io->sendToPeer(agentxx::agent::WireUserInput{"session", "m1"});

    bool gotSync = false;
    for (int i = 0; i < 100; ++i) {
        if (io->syncCount.load() > 0) {
            gotSync = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(gotSync);
    XX_TEST_EXPECT_TRUE(connCount.load() >= 2);

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 16b. 服务端重启后重连: 客户端去重用的序号按 sync 重置, 增量不再被误判为重复
//   - 服务端进程重启/会话重建后 delta seq 从 0 重新计数, 而客户端记录的序号仍停留在
//     旧值 (如 100): 之后 seq=1,2,... 的增量会被全部判为重复丢弃, 表现为
//     "重连成功、历史快照也拿到了, 但界面再也不刷新"
//   - 修复: 客户端收到 Sync 时按快照携带的 deltaSeq 覆盖去重用的序号
//     (快照已含 seq <= deltaSeq 的全部增量, 据此重置既不丢也不重复)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_reconnect_sync_watermark() {
    std::atomic<int> connCount{0};

    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [&](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        int  myConn = ++connCount;
        auto hello  = co_await wsRecvJson(ws);
        if (!hello) {
            co_return;
        }
        co_await wsSendJson(
            ws,
            io::makeHelloAck(true, hello->value("sessionId", std::string{}), {})
        );
        if (myConn == 1) {
            // 旧会话: 客户端在连接 1 上收到的最后一个 delta 序号 = 100 (旧序号)
            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 100;
            d.text = "old-session-delta";
            co_await wsSendJson(ws, io::makeDeltaMsg(d));
            // 主动断开 (模拟服务端重启): 客户端自动重连, 重连时携带 lastSeq=100
            co_return;
        }
        // 服务端重启后: 会话重建, delta seq 从 0 重新计数
        // 1) 完整 Sync (快照序号 = 0) 之后的新增量必须被投递
        {
            agentxx::agent::WireSyncPayload sp;
            sp.deltaSeq = 0;
            co_await wsSendJson(ws, io::makeSyncMsg(sp));

            agentxx::agent::WireDelta d;
            d.type = agentxx::agent::WireDelta::Type::TextToken;
            d.seq  = 1;
            d.text = "new-session-delta-1";
            co_await wsSendJson(ws, io::makeDeltaMsg(d));
        }
        // 2) 快照序号 = 5: 已包含在快照内 (seq=3) 的增量去重丢弃,
        //    序号之后的增量 (seq=6) 正常投递
        {
            agentxx::agent::WireSyncPayload sp;
            sp.deltaSeq = 5;
            co_await wsSendJson(ws, io::makeSyncMsg(sp));

            agentxx::agent::WireDelta stale;
            stale.type = agentxx::agent::WireDelta::Type::TextToken;
            stale.seq  = 3;
            stale.text = "stale-included-delta";
            co_await wsSendJson(ws, io::makeDeltaMsg(stale));

            agentxx::agent::WireDelta fresh;
            fresh.type = agentxx::agent::WireDelta::Type::TextToken;
            fresh.seq  = 6;
            fresh.text = "new-session-delta-6";
            co_await wsSendJson(ws, io::makeDeltaMsg(fresh));
        }
        for (;;) {
            auto j = co_await wsRecvJson(ws);
            if (!j) {
                co_return;
            }
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.reconnectBackoff  = std::chrono::milliseconds{50};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);
    auto io = std::make_shared<TestIO>();
    io->setTransport(transport);

    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok = co_await transport->connect(hello);
    XX_TEST_EXPECT_TRUE(ok);

    asio::co_spawn(
        ex,
        keepAliveRun([io]() -> asio::awaitable<void> {
            co_await io->runTransportLoop();
        }),
        asio::detached
    );

    // 等待重连完成并收到 (或丢弃) 全部 delta
    std::vector<std::string> texts;
    for (int i = 0; i < 100; ++i) {
        {
            std::lock_guard<std::mutex> lock(io->mu);
            texts.clear();
            for (const auto& d : io->deltas) {
                if (d.type == agentxx::agent::WireDelta::Type::TextToken) {
                    texts.push_back(d.text);
                }
            }
        }
        if (texts.size() >= 3) {
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    XX_TEST_EXPECT_TRUE(connCount.load() >= 2);
    auto hasText = [&](std::string_view t) {
        return std::find(texts.begin(), texts.end(), t) != texts.end();
    };
    // 旧会话增量 + 重启后序号重置放行的增量均被投递
    XX_TEST_EXPECT_TRUE(hasText("old-session-delta"));
    XX_TEST_EXPECT_TRUE(hasText("new-session-delta-1"));
    XX_TEST_EXPECT_TRUE(hasText("new-session-delta-6"));
    // 快照序号范围内 (seq=3 <= deltaSeq=5) 的增量去重丢弃, 避免重复渲染
    XX_TEST_EXPECT_FALSE(hasText("stale-included-delta"));

    transport->close();
    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 17. 鉴权超时: server 永不回应 hello_ack, 客户端 connect 超时失败
// ---------------------------------------------------------------------------
static asio::awaitable<void> test_remote_auth_timeout() {
    HttpServer server({.address = "127.0.0.1", .port = 0, .ioThreads = 1});
    server.enableWebSocket("/agent", [](HttpServer::WsStream& ws) -> asio::awaitable<void> {
        auto hello = co_await wsRecvJson(ws);
        if (hello) {
            asio::steady_timer timer(co_await asio::this_coro::executor, std::chrono::seconds{5});
            utilxx_base::AsioErrorCode ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
    });

    std::thread th;
    uint16_t    port = startServerAndWait(server, th);
    if (port == 0) {
        g_remote_failed++;
        server.stop();
        th.join();
        co_return;
    }

    auto ex  = co_await asio::this_coro::executor;
    auto url = "ws://127.0.0.1:" + std::to_string(port) + "/agent";

    agentxx::agent::WsAgentIOTransport::Config cfg;
    cfg.authTimeout       = std::chrono::milliseconds{300};
    cfg.heartbeatInterval = std::chrono::seconds{60};
    utilxx::WsClientConfig wsCfg;
    wsCfg.recvTimeout = std::chrono::seconds{5};

    auto transport
        = std::make_shared<agentxx::agent::WsAgentIOTransport>(ex, url, "test-token", cfg, wsCfg);

    auto                      start = std::chrono::steady_clock::now();
    agentxx::agent::WireHello hello{"session", "test-token", 0, ""};
    bool                      ok      = co_await transport->connect(hello);
    auto                      elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start
    );
    XX_TEST_EXPECT_FALSE(ok);
    XX_TEST_EXPECT_TRUE(elapsed.count() >= 250 && elapsed.count() < 3000);
    transport->close();

    server.stop();
    th.join();
}

// ---------------------------------------------------------------------------
// 18. 鉴权失败(服务端): 错误 token -> AgentServer 回 hello_ack(ok=false)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_auth_rejected() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // 模拟 AgentServer 鉴权逻辑
    asio::co_spawn(
        ex,
        keepAliveRun([st = std::move(serverT)]() mutable -> asio::awaitable<void> {
            auto msg = co_await st->recv();
            if (!msg) {
                co_return;
            }
            auto* hello = std::get_if<agentxx::agent::WireHello>(&*msg);
            if (!hello) {
                co_return;
            }
            bool authOk = (hello->token == "secret");
            st->send(agentxx::agent::WireMessage{
                agentxx::agent::WireHelloAck{authOk, hello->sessionId, {}}
            });
        }),
        asio::detached
    );

    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{"session", "wrong-token", 0, ""}
    });
    auto resp = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(resp.has_value());
    if (resp) {
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&*resp);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_FALSE(ack->ok);
        }
    }
    co_await testSleep(ex, std::chrono::milliseconds{100});
    // 显式关闭: 使 detached 协程中挂起的 recv 完成退出, 避免持有 transport 泄漏
    clientT->close();
    co_return;
}

// ---------------------------------------------------------------------------
// 19. SessionServerAgentIO: switchSession 切换会话
//     (回推完整 Sync + 模型信息 + 上下文统计; 运行态拒绝切换; 同会话校准)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_switch_session() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // 最小 BaseAgent (无需 init: switchSession 仅依赖 agentContext/SessionStore;
    // getCurrentModelName 在 modelRegistry 为空时回退 agentConfig->model)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.modelName = "test-model";
    // 可用模型 + 多模态能力 (客户端据此展示输入栏的附件按钮)
    agentxx::agent::ModelConfig visionModel;
    visionModel.name                   = "test-model";
    visionModel.modelName              = "test-model";
    visionModel.imageInput             = true;
    cfg->availableModels["test-model"] = visionModel;
    agentxx::agent::ModelConfig textOnlyModel;
    textOnlyModel.name                 = "text-model";
    textOnlyModel.modelName            = "text-model";
    cfg->availableModels["text-model"] = textOnlyModel;
    auto agent                         = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    // 预置目标会话历史 (io 线程未绑定, assertIoThread 为 no-op)
    auto target = agent->agentContext->getSession("target-session");
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "hello")
    );

    SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "session-a";
    auto sc         = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    // ---- 正常切换: 回推完整 Sync + 模型信息 + 上下文统计 ----
    sc->switchSession("target-session");
    XX_TEST_EXPECT_EQ(std::string{sc->sessionId()}, std::string("target-session"));

    auto syncMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(syncMsg.has_value());
    if (syncMsg) {
        auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*syncMsg);
        XX_TEST_EXPECT_TRUE(sp != nullptr);
        if (sp) {
            XX_TEST_EXPECT_EQ(sp->messages.size(), size_t{1});
            if (!sp->messages.empty()) {
                XX_TEST_EXPECT_TRUE(
                    sp->messages[0].role == agentxx::agent::ViewMessage::Role::User
                );
                XX_TEST_EXPECT_EQ(sp->messages[0].text, std::string("hello"));
            }
        }
    }
    auto modelMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(modelMsg.has_value());
    if (modelMsg) {
        auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*modelMsg);
        XX_TEST_EXPECT_TRUE(mi != nullptr);
        if (mi) {
            XX_TEST_EXPECT_EQ(mi->currentModel, std::string("test-model"));
            // 回归: 切换会话回推的模型信息必须带上各模型多模态能力
            // (与 WireGetModel 响应同构); 缺失时客户端模型能力表为空,
            // 输入栏的 [+ 附件] 按钮在切换会话后消失
            XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
            XX_TEST_EXPECT_EQ(mi->capabilities.size(), size_t{2});
            for (const auto& cap : mi->capabilities) {
                XX_TEST_EXPECT_TRUE(cap.name == "test-model" || cap.name == "text-model");
                if (cap.name == "test-model") {
                    XX_TEST_EXPECT_TRUE(cap.imageInput);
                    XX_TEST_EXPECT_TRUE(cap.hasMultimodalInput());
                } else {
                    XX_TEST_EXPECT_FALSE(cap.hasMultimodalInput());
                }
            }
        }
    }
    auto statsMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(statsMsg.has_value());
    if (statsMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireContextStats>(&*statsMsg) != nullptr);
    }

    // ---- 请求模型信息 (WireGetModel): 与切换会话路径同构 (同样带能力清单) ----
    sc->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireGetModel{"target-session"}});
    auto getModelMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(getModelMsg.has_value());
    if (getModelMsg) {
        auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*getModelMsg);
        XX_TEST_EXPECT_TRUE(mi != nullptr);
        if (mi) {
            XX_TEST_EXPECT_EQ(mi->currentModel, std::string("test-model"));
            XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
            XX_TEST_EXPECT_EQ(mi->capabilities.size(), size_t{2});
        }
    }

    // ---- 运行态拒绝切换 (客户端已前置拦截, 服务端再拦一次; 不产生任何消息) ----
    sc->setTurnActiveForTest(true);
    sc->switchSession("another-session");
    XX_TEST_EXPECT_EQ(std::string{sc->sessionId()}, std::string("target-session"));
    sc->setTurnActiveForTest(false);

    // ---- 切换到同一会话: sessionId 不变, 仅回推校准 Sync + 统计 ----
    sc->switchSession("target-session");
    auto reSyncMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(reSyncMsg.has_value());
    if (reSyncMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireSyncPayload>(&*reSyncMsg) != nullptr);
    }
    auto reStatsMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(reStatsMsg.has_value());
    if (reStatsMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireContextStats>(&*reStatsMsg) != nullptr);
    }

    // ---- 空 sessionId 非法: 直接忽略 ----
    sc->switchSession("");
    XX_TEST_EXPECT_EQ(std::string{sc->sessionId()}, std::string("target-session"));

    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 19a. SessionServerAgentIO: init 之前的模型信息
//      启动壳先起传输接收循环再跑 init (客户端握手后立刻发 WireGetModel), 此时
//      进程共享的模型注册表已挂到上下文上, 但模型要等 init 才注册 —— 表空着不能
//      当成"表里找不到", 否则当前模型解析成空串, TUI 状态栏显示"未选择", 而配置
//      里的 `model.use.default` 明明有值
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_model_info_before_init() {
    auto ex = co_await asio::this_coro::executor;

    // 配置: 两个可用模型, `model.use.default` 指定 beta (客户端加载时填进 currentModelName)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.modelName = "upstream-name";
    agentxx::agent::ModelConfig alphaCfg;
    alphaCfg.name                 = "alpha";
    alphaCfg.baseUrl              = "http://127.0.0.1:1";
    alphaCfg.modelName            = "alpha-upstream";
    cfg->availableModels["alpha"] = alphaCfg;
    agentxx::agent::ModelConfig betaCfg;
    betaCfg.name                 = "beta";
    betaCfg.baseUrl              = "http://127.0.0.1:1";
    betaCfg.modelName            = "beta-upstream";
    betaCfg.imageInput           = true;
    cfg->availableModels["beta"] = betaCfg;
    cfg->currentModelName        = "beta";

    auto agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    // 模拟 `AgentHost::create` 的早期注入 (主 agent 上下文先挂上容器共享的注册表,
    // 模型条目由后面的 init 注册)
    agent->agentContext->modelRegistry = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    XX_TEST_EXPECT_EQ(agent->agentContext->modelRegistry->size(), size_t{0});

    // ---- init 之前: 名称按配置回退, 不能是空串 ----
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("early"), std::string("beta"));
    // 模型配置同一条目 (多模态能力 / 上下文上限都读它)
    XX_TEST_EXPECT_TRUE(agent->agentContext->getSessionCurrentModelConfig("early").imageInput);
    XX_TEST_EXPECT_EQ(
        agent->agentContext->getSessionCurrentModelConfig("early").modelName,
        std::string("beta-upstream")
    );

    // ---- WireGetModel: 握手后立刻查询 (客户端 onTransportStarted) 拿到同一个名字 ----
    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "early";
    auto sc         = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    sc->onPeerMessage(agentxx::agent::WireMessage{agentxx::agent::WireGetModel{"early"}});
    auto msg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(msg.has_value());
    if (msg) {
        auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*msg);
        XX_TEST_EXPECT_TRUE(mi != nullptr);
        if (mi) {
            XX_TEST_EXPECT_EQ(mi->currentModel, std::string("beta"));
            XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
            // 能力表按当前模型的条目给 (输入栏附件按钮看 image_input)
            bool sawBetaCap = false;
            for (const auto& cap : mi->capabilities) {
                if (cap.name == "beta") {
                    sawBetaCap = true;
                    XX_TEST_EXPECT_TRUE(cap.imageInput);
                }
            }
            XX_TEST_EXPECT_TRUE(sawBetaCap);
        }
    }

    // ---- init 之后 (建表 + 定默认模型): 会话没选模型时仍是配置那一个 ----
    for (const auto& [name, mc] : cfg->availableModels) {
        agent->agentContext->modelRegistry->registerModel(name, mc);
    }
    XX_TEST_EXPECT_TRUE(agent->agentContext->modelRegistry->setDefaultModel(
        cfg->defaultModelName()
    ));
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("early"), std::string("beta"));

    // ---- 会话已选过模型 (从会话库恢复): init 前后都按会话的选择 ----
    agent->agentContext->getSession("picked")->setModelName("alpha");
    XX_TEST_EXPECT_EQ(agent->getCurrentModelName("picked"), std::string("alpha"));

    // ---- 配置没有 `model.use.default` 时按建表规则: 字典序第一个条目 ----
    auto noUse                      = std::make_shared<agentxx::agent::AgentConfig>();
    noUse->model.modelName          = "upstream-name";
    noUse->availableModels["gamma"] = alphaCfg;
    noUse->availableModels["delta"] = betaCfg;
    XX_TEST_EXPECT_EQ(noUse->defaultModelName(), std::string("delta"));
    // 上游名恰好也是条目名时优先用它
    noUse->model.modelName = "gamma";
    XX_TEST_EXPECT_EQ(noUse->defaultModelName(), std::string("gamma"));
    // 没有可用模型列表: 表里只有主模型 (按上游名入表)
    auto single             = std::make_shared<agentxx::agent::AgentConfig>();
    single->model.modelName = "only-model";
    XX_TEST_EXPECT_EQ(single->defaultModelName(), std::string("only-model"));

    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 19b. SessionServerAgentIO: 切换会话期间发给目标会话的请求不被丢弃
//      切换要先在线程池里加载目标会话历史, 提交绑定之前端点仍指向旧会话:
//      客户端切换后紧接着发出的请求 (如"沿用当前模型"的 WireSelectModel) 若按
//      旧绑定校验会被判为会话不匹配 (日志警告 + WireError) 而丢失 —— 期望它们
//      先暂存, 切换提交后按原顺序重新分发, 最终落在新会话上
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_switch_defers_target_requests() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // 会话持久化 (临时目录): 目标会话未加载 -> 切换经线程池读库, 切换请求与
    // 提交绑定之间因此存在一段窗口 (即线上"切换后紧跟模型选择"的时序)
    const auto dataDir = std::filesystem::temp_directory_path()
                         / fmt::format(
                             "agentxx_switch_defer_test_{}",
                             std::chrono::steady_clock::now().time_since_epoch().count()
                         );
    std::error_code dirEc;
    std::filesystem::create_directories(dataDir, dirEc);

    auto cfg                = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl      = "http://127.0.0.1:1";
    cfg->model.apiKey       = "EMPTY";
    cfg->model.modelName    = "test-model";
    cfg->dataDir            = dataDir.string();
    cfg->enableSessionStore = true;
    // 可切换的模型 (selectModel 只接受已注册的模型名)
    agentxx::agent::ModelConfig textModel;
    textModel.name                     = "test-model";
    textModel.modelName                = "test-model";
    textModel.baseUrl                  = cfg->model.baseUrl;
    textModel.apiKey                   = cfg->model.apiKey;
    cfg->availableModels["test-model"] = textModel;
    auto agent                         = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    // 只给目标会话一个可切换的模型名 (模型选择要求名字在注册表里)
    agentxx::agent::ModelConfig switchTo;
    switchTo.name      = "text-model";
    switchTo.modelName = "text-model";
    switchTo.baseUrl   = cfg->model.baseUrl;
    agent->agentContext->modelRegistry->registerModel("text-model", switchTo);

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "session-a";
    // 起点会话先加载 (端点绑定的会话总是在内存里), 切换目标会话则保持未加载
    agent->agentContext->getSession("session-a");
    auto sc = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    // 切换请求: 目标会话历史尚未加载, 切换在加载完成后才提交绑定
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireSwitchSession{
                                          "target-session", }
    });
    XX_TEST_EXPECT_EQ(std::string{sc->sessionId()}, std::string("session-a"));

    // 切换后紧接着发出的模型选择 (发给目标会话): 暂存, 不按旧绑定校验
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireSelectModel{
                                        "target-session", "text-model",
                                        }
    });

    // 等切换提交 (目标会话成为绑定会话)
    bool switched = false;
    for (int i = 0; i < 200; ++i) {
        if (sc->sessionId() == std::string_view{"target-session"}) {
            switched = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{20});
    }
    XX_TEST_EXPECT_TRUE(switched);

    // 暂存的模型选择已落到目标会话上 (被拒绝时该会话取不到模型, 仍为空)
    auto target = agent->agentContext->sessions->get("target-session");
    XX_TEST_EXPECT_TRUE(target != nullptr);
    if (target) {
        XX_TEST_EXPECT_EQ(target->getModelName(), std::string("text-model"));
    }

    // 发给其他会话的请求不放行: 切换完成后旧会话请求仍按既有规则拒绝
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireSelectModel{
                                        "session-a", "text-model",
                                        }
    });
    auto stale = agent->agentContext->sessions->get("session-a");
    XX_TEST_EXPECT_TRUE(stale != nullptr);
    if (stale) {
        XX_TEST_EXPECT_TRUE(stale->getModelName().empty());
    }

    clientT->close();
    sc->stop();
    // 待 SQLite 连接释放后再删临时目录 (Windows 上被占用的文件删不掉)
    for (int attempt = 0; attempt < 20; ++attempt) {
        std::error_code ec;
        std::filesystem::remove_all(dataDir, ec);
        if (!ec) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 20. TUI 切模型随下一条用户消息携带 (WireUserInput.model):
//     TUI 不再直接通知 server-io 切换 (WireSelectModel), 而是把选择的模型随
//     下一次发送的用户消息携带; SessionServerAgentIO 记录待应用模型并传给
//     runTurnAsync, BaseAgent 执行新一轮会话 (runTurnAsync 开头 selectModel)
//     时自动切换, 后续轮次沿用该模型 (会话级持久)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_model_switch_with_next_input() {
    auto ex = co_await asio::this_coro::executor;

    // 本地 LLM 模拟器: 记录最近一次 /chat/completions 请求体 (含 model 字段),
    // 可用于断言实际 LLM API 调用使用的模型
    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "hello from model switch test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";
    auto agent           = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    // 注册第二个可用模型: 注册表 key="model-b", 发送给 API 的字段 "model-b-api"
    agentxx::agent::ModelConfig second;
    second.name      = "model-b";
    second.modelName = "model-b-api";
    second.baseUrl   = baseUrl;
    second.apiKey    = "EMPTY";
    agent->agentContext->modelRegistry->registerModel("model-b", second);

    // 通道直连: client 端模拟 TUI 发送 (WireUserInput), server 端为会话控制器
    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "model-switch-session";
    auto sc         = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    // 客户端发送带语言的 WireHello (模拟 TUI 连接传入语言)
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{
                                  .sessionId = "model-switch-session",
                                  .token     = "",
                                  .lastSeq   = 0,
                                  .model     = "",
                                  .language  = "zh-cn",
                                  }
    });

    // transport 接收循环 (onPeerMessage 处理客户端消息) + 会话驱动循环 (run)
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->run();
        }),
        asio::detached
    );

    // 验证服务端收到 WireHello 后语言生效
    bool langApplied = false;
    for (int i = 0; i < 200; ++i) {
        if (agent->getLanguage("model-switch-session") == "zh-cn") {
            langApplied = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(langApplied);

    // ---- 首条消息携带模型 "model-b": 该轮会话开始时自动切换 ----
    const int req0 = g_da_sim_request_count;
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{
                                      "model-switch-session", "switch to model-b",
                                      "model-b", }
    });

    // 等待会话模型切换生效 (selectModel 在 runTurnAsync 开头同步执行)
    bool switched = false;
    for (int i = 0; i < 200; ++i) {
        if (agent->getCurrentModelName("model-switch-session") == "model-b") {
            switched = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(switched);

    // 等待 LLM API 请求到达: 实际调用应使用切换后的模型 (model-b-api)
    bool sawRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req0) {
            sawRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(sawRequest);
    if (sawRequest) {
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    // ---- 第二条消息不携带模型: 沿用会话当前模型 (model-b), 不切回默认 ----
    const int req1 = g_da_sim_request_count;
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{
                                      "model-switch-session", "keep model-b",
                                      "", }
    });
    bool secondRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req1) {
            secondRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(secondRequest);
    if (secondRequest) {
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("model-switch-session"),
            std::string("model-b")
        );
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    // ---- 未注册的模型名: selectModel 拒绝 (会话模型保持不变) ----
    const int req2 = g_da_sim_request_count;
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{
                                      "model-switch-session", "invalid model name",
                                      "no-such-model", }
    });
    bool thirdRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req2) {
            thirdRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(thirdRequest);
    if (thirdRequest) {
        // 拒绝无效模型: 会话模型仍为 model-b, LLM 仍用 model-b-api
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("model-switch-session"),
            std::string("model-b")
        );
        XX_TEST_EXPECT_EQ(
            g_da_sim_last_request.value("model", std::string{}),
            std::string("model-b-api")
        );
    }

    // 显式关闭: 使挂起的 recv 完成, 避免挂起协程持有 transport 泄漏
    clientT->close();
    sc->stop();
    sim.stop();
    // 让分离协程 (clientLoop 的挂起 recv / 传输循环) 在函数返回前结束:
    // 它们按值捕获了传输对象, 但 turnResults/mu 仍按引用捕获, 提前返回会让
    // "晚到的唤醒"访问已析构的栈上对象
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// ---------------------------------------------------------------------------
// 一对多 (1:N) 测试:
// 一个 SessionServerAgentIO 控制器支持同时连接多个 ClientAgentIO transport
// - 客户端 1 和 2 同时连接到同一个 session
// - 广播: 实时 Delta 发送给所有连接中的客户端
// - 单播: 新客户端握手独立重放，不重复发给已在线客户端
// - 消息队列: 任意客户端发送输入，所有客户端均收到队列更新
// - 中断: 所有客户端收到中断，某一客户端响应后全员收到过期通知关闭弹窗
// - 宽限期: 单个客户端断开不触发宽限期，只有全部客户端断开才触发
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_one_to_many() {
    auto ex = co_await asio::this_coro::executor;

    SessionServerAgentIO::Config cfg;
    cfg.sessionId                       = "multi-client-session";
    cfg.stopWhenAllClientsDisconnected  = true;
    cfg.gracePeriod                     = std::chrono::milliseconds{400};
    cfg.interruptTimeout                = std::chrono::seconds{10};
    cfg.deltaBufferCap                  = 100;

    auto sc = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );

    // 1. 接入客户端 1
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair1   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.first));
    auto server1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.second));

    sc->attachClient(server1);
    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(sc->hasAliveClient());

    asio::co_spawn(
        ex,
        keepAliveRun([sc, server1]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop(server1);
        }),
        asio::detached
    );

    // 客户端 1 握手 Hello
    client1->send(agentxx::agent::WireHello{"multi-client-session", "", 0, ""});
    auto msg1 = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(msg1.has_value());
    if (msg1) {
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&*msg1);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
            XX_TEST_EXPECT_EQ(ack->sessionId, std::string("multi-client-session"));
        }
    }

    // 2. 控制器产出 delta 1, 2, 3，验证客户端 1 实时收到
    for (uint64_t s = 1; s <= 3; ++s) {
        agentxx::agent::WireDelta d;
        d.type = agentxx::agent::WireDelta::Type::TextToken;
        d.seq  = s;
        d.text = "token-" + std::to_string(s);
        sc->sendToPeer(d);
    }

    for (uint64_t s = 1; s <= 3; ++s) {
        auto dmsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(dmsg.has_value());
        if (dmsg) {
            auto* d = std::get_if<agentxx::agent::WireDelta>(&*dmsg);
            XX_TEST_EXPECT_TRUE(d != nullptr);
            if (d) {
                XX_TEST_EXPECT_EQ(d->seq, s);
                XX_TEST_EXPECT_EQ(d->text, "token-" + std::to_string(s));
            }
        }
    }

    // 3. 接入客户端 2 (并发连接)
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair2   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.first));
    auto server2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.second));

    sc->attachClient(server2);
    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{2});
    asio::co_spawn(
        ex,
        keepAliveRun([sc, server2]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop(server2);
        }),
        asio::detached
    );

    // 客户端 2 握手，请求 lastSeq=1 之后的增量重放
    client2->send(agentxx::agent::WireHello{"multi-client-session", "", 1, ""});

    // 客户端 2 应收到 HelloAck，随后收到定向重放的 delta 2 和 delta 3
    auto msg2 = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(msg2.has_value());
    if (msg2) {
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&*msg2);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
        }
    }

    auto r2 = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(r2.has_value());
    if (r2) {
        auto* d = std::get_if<agentxx::agent::WireDelta>(&*r2);
        XX_TEST_EXPECT_TRUE(d != nullptr);
        if (d) {
            XX_TEST_EXPECT_EQ(d->seq, uint64_t{2});
        }
    }

    auto r3 = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(r3.has_value());
    if (r3) {
        auto* d = std::get_if<agentxx::agent::WireDelta>(&*r3);
        XX_TEST_EXPECT_TRUE(d != nullptr);
        if (d) {
            XX_TEST_EXPECT_EQ(d->seq, uint64_t{3});
        }
    }

    // 4. 广播 Delta: 控制器产出 delta 4，验证客户端 1 和 2 均实时收到
    {
        agentxx::agent::WireDelta d4;
        d4.type = agentxx::agent::WireDelta::Type::TextToken;
        d4.seq  = 4;
        d4.text = "broadcast-token-4";
        sc->sendToPeer(d4);
    }

    auto c1_d4 = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(c1_d4.has_value());
    if (c1_d4) {
        auto* d = std::get_if<agentxx::agent::WireDelta>(&*c1_d4);
        XX_TEST_EXPECT_TRUE(d != nullptr);
        if (d) {
            XX_TEST_EXPECT_EQ(d->seq, uint64_t{4});
            XX_TEST_EXPECT_EQ(d->text, std::string("broadcast-token-4"));
        }
    }

    auto c2_d4 = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(c2_d4.has_value());
    if (c2_d4) {
        auto* d = std::get_if<agentxx::agent::WireDelta>(&*c2_d4);
        XX_TEST_EXPECT_TRUE(d != nullptr);
        if (d) {
            XX_TEST_EXPECT_EQ(d->seq, uint64_t{4});
            XX_TEST_EXPECT_EQ(d->text, std::string("broadcast-token-4"));
        }
    }

    // 5. 客户端 2 发送消息队列输入 (当前轮次进行中，输入进入排队队列并广播更新)
    sc->setTurnActiveForTest(true);
    client2->send(agentxx::agent::WireUserInput{"multi-client-session", "input from client2", ""});

    // 双方应收到 WireMessageQueueUpdate
    auto c1_qu = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(c1_qu.has_value());
    if (c1_qu) {
        auto* qu = std::get_if<agentxx::agent::WireMessageQueueUpdate>(&*c1_qu);
        XX_TEST_EXPECT_TRUE(qu != nullptr);
        if (qu) {
            XX_TEST_EXPECT_EQ(qu->items.size(), size_t{1});
            if (!qu->items.empty()) {
                XX_TEST_EXPECT_EQ(qu->items[0].text, std::string("input from client2"));
            }
        }
    }

    auto c2_qu = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(c2_qu.has_value());
    if (c2_qu) {
        auto* qu = std::get_if<agentxx::agent::WireMessageQueueUpdate>(&*c2_qu);
        XX_TEST_EXPECT_TRUE(qu != nullptr);
        if (qu) {
            XX_TEST_EXPECT_EQ(qu->items.size(), size_t{1});
            if (!qu->items.empty()) {
                XX_TEST_EXPECT_EQ(qu->items[0].text, std::string("input from client2"));
            }
        }
    }
    sc->setTurnActiveForTest(false);

    // 6. 中断配合测试: 控制器发起中断，两个客户端都收到请求，客户端 1 答复后双方结束
    auto interruptDone = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([sc, interruptDone]() -> asio::awaitable<void> {
            auto res = co_await sc->handleInterrupt("multi-client-session", "perm", "ask", "{}");
            *interruptDone = true;
            co_return;
        }),
        asio::detached
    );

    // 客户端 1 收到中断请求
    auto c1_ir = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(c1_ir.has_value());
    int64_t reqId = 0;
    if (c1_ir) {
        auto* req = std::get_if<agentxx::agent::WireInterruptRequest>(&*c1_ir);
        XX_TEST_EXPECT_TRUE(req != nullptr);
        if (req) {
            reqId = req->id;
            XX_TEST_EXPECT_EQ(req->node, std::string("perm"));
        }
    }

    // 客户端 2 也收到中断请求
    auto c2_ir = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(c2_ir.has_value());
    if (c2_ir) {
        auto* req = std::get_if<agentxx::agent::WireInterruptRequest>(&*c2_ir);
        XX_TEST_EXPECT_TRUE(req != nullptr);
        if (req) {
            XX_TEST_EXPECT_EQ(req->id, reqId);
        }
    }

    // 客户端 1 回复中断允许
    client1->send(agentxx::agent::WireInterruptResponse{
        .id     = reqId,
        .result = utilxx_base::Json::array({"true"}),
    });

    co_await testSleep(ex, std::chrono::milliseconds{50});
    XX_TEST_EXPECT_TRUE(*interruptDone);

    // 客户端 1 和客户端 2 均收到广播的 WireInterruptExpired (通知弹窗已处理结束)
    auto c1_exp = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(c1_exp.has_value());
    if (c1_exp) {
        auto* exp = std::get_if<agentxx::agent::WireInterruptExpired>(&*c1_exp);
        XX_TEST_EXPECT_TRUE(exp != nullptr);
        if (exp) {
            XX_TEST_EXPECT_EQ(exp->id, reqId);
        }
    }

    auto c2_exp = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(c2_exp.has_value());
    if (c2_exp) {
        auto* exp = std::get_if<agentxx::agent::WireInterruptExpired>(&*c2_exp);
        XX_TEST_EXPECT_TRUE(exp != nullptr);
        if (exp) {
            XX_TEST_EXPECT_EQ(exp->id, reqId);
        }
    }

    // 7. 多客户端断开与宽限期:
    // 客户端 1 断开，但客户端 2 依然在线，轮次活动时不应触发宽限期超时取消
    sc->setTurnActiveForTest(true);
    auto turnCanceled = std::make_shared<bool>(false);
    asio::co_spawn(
        ex,
        keepAliveRun([sc, turnCanceled]() -> asio::awaitable<void> {
            co_await sc->handleInterrupt("multi-client-session", "wait", "val", "{}");
            *turnCanceled = true;
            co_return;
        }),
        asio::detached
    );

    // 处理掉客户端 1 和 2 上的 handleInterrupt 弹窗请求消息
    co_await client1->recv();
    co_await client2->recv();

    // 关闭客户端 1
    client1->close();
    server1->close();
    sc->onDisconnect(server1);

    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(sc->hasAliveClient());

    // 等待 500ms (大于 gracePeriod 400ms)
    co_await testSleep(ex, std::chrono::milliseconds{500});
    // 因为客户端 2 仍然在线，轮次没有被取消！
    XX_TEST_EXPECT_FALSE(*turnCanceled);

    // 现在关闭客户端 2 (所有客户端均断开)
    client2->close();
    server2->close();
    sc->onDisconnect(server2);

    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{0});
    XX_TEST_EXPECT_FALSE(sc->hasAliveClient());

    // 此时进入宽限期，等待 500ms 后宽限期满，轮次被取消，中断结束
    co_await testSleep(ex, std::chrono::milliseconds{500});
    XX_TEST_EXPECT_TRUE(*turnCanceled);

    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// AgentServer 多客户端并发接入测试:
// 验证 AgentServer::serveTransport 不再踢掉旧连接, 同一 sessionId 允许多个客户端并存
// 且多客户端同时接收到真实 BaseAgent 的运行状态输出与轮次完成
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_agent_server_multi_client() {
    auto ex = co_await asio::this_coro::executor;

    agentxx::agent::io::AgentServer::Config srvCfg;
    srvCfg.password          = "secret-123";
    srvCfg.autoGenerateToken = false;
    auto server              = std::make_shared<agentxx::agent::io::AgentServer>(
        std::shared_ptr<agentxx::agent::BaseAgent>{},
        srvCfg
    );

    // 客户端 1 的 transport pair
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair1   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.first));
    auto server1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.second));

    // 客户端 2 的 transport pair
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair2   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.first));
    auto server2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.second));

    // 服务端分别 serve 两个客户端 transport
    asio::co_spawn(
        ex,
        keepAliveRun([server, server1]() -> asio::awaitable<void> {
            co_await server->serveTransport(server1);
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([server, server2]() -> asio::awaitable<void> {
            co_await server->serveTransport(server2);
        }),
        asio::detached
    );

    // 客户端 1 握手
    client1->send(agentxx::agent::WireHello{"co-session", "secret-123", 0, ""});
    auto ack1 = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(ack1.has_value());
    if (ack1) {
        auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack1);
        XX_TEST_EXPECT_TRUE(a != nullptr && a->ok);
        if (a != nullptr) {
            // 服务端应答声明协议版本与能力
            XX_TEST_EXPECT_EQ(a->protocolVersion, agentxx::agent::WireProtocol::kVersion);
            XX_TEST_EXPECT_GE(a->capabilities.size(), size_t{1});
            XX_TEST_EXPECT_TRUE(a->error.empty());
        }
    }

    // 客户端 2 握手同一个 session
    client2->send(agentxx::agent::WireHello{"co-session", "secret-123", 0, ""});
    auto ack2 = co_await client2->recv();
    XX_TEST_EXPECT_TRUE(ack2.has_value());
    if (ack2) {
        auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack2);
        XX_TEST_EXPECT_TRUE(a != nullptr && a->ok);
    }

    // 验证：客户端 1 和客户端 2 均依然 alive (旧连接未被踢掉，支持 1:N 并存)
    XX_TEST_EXPECT_TRUE(client1->alive());
    XX_TEST_EXPECT_TRUE(client2->alive());

    // 协议版本高于服务端: 明确拒绝, 且不影响其它连接
    {
        // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
        // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
        auto pair3 = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto client3
            = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair3.first));
        auto server3
            = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair3.second));
        asio::co_spawn(
            ex,
            keepAliveRun([server, server3]() -> asio::awaitable<void> {
                co_await server->serveTransport(server3);
            }),
            asio::detached
        );
        client3->send(agentxx::agent::WireHello{
            .sessionId       = "co-session",
            .token           = "secret-123",
            .protocolVersion = agentxx::agent::WireProtocol::kVersion + 1,
        });
        auto ack3 = co_await client3->recv();
        XX_TEST_EXPECT_TRUE(ack3.has_value());
        if (ack3) {
            auto* a = std::get_if<agentxx::agent::WireHelloAck>(&*ack3);
            XX_TEST_EXPECT_TRUE(a != nullptr);
            if (a != nullptr) {
                XX_TEST_EXPECT_FALSE(a->ok);
                XX_TEST_EXPECT_TRUE(a->error.find("newer") != std::string::npos);
                XX_TEST_EXPECT_EQ(a->protocolVersion, agentxx::agent::WireProtocol::kVersion);
                XX_TEST_EXPECT_GE(a->capabilities.size(), size_t{1});
            }
        }
        XX_TEST_EXPECT_TRUE(client1->alive());
        client3->close();
    }

    client1->close();
    client2->close();
    server->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 22. viewMessages 历史分页: 尾窗 hello 同步 + WireGetViewMessages 分页拉取
//     (initialSyncTailCount>0 时首次接入仅同步末尾窗口; 客户端按绝对下标
//      向上分页拉取更早历史; beforeIndex==0 回退从末尾取; count==0 用默认页大小;
//      viewMessages append-only 保证绝对下标恒定)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_view_messages_pagination() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    // 最小 BaseAgent + 预置 250 条历史消息 (msg_000001..msg_000250 / m1..m250)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.modelName = "test-model";
    auto agent           = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    const size_t kTotal = 250;
    auto         sess   = agent->agentContext->getSession("pag-session");
    for (size_t i = 1; i <= kTotal; ++i) {
        sess->appendViewMessage(agentxx::agent::ViewMessage::makeText(
            agentxx::agent::ViewMessage::Role::User,
            "m" + std::to_string(i)
        ));
    }

    SessionServerAgentIO::Config scCfg;
    scCfg.sessionId            = "pag-session";
    scCfg.initialSyncTailCount = 100;
    auto sc                    = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    // ---- 首次接入 (lastSeq=0): 尾窗 sync [150, 250) ----
    agentxx::agent::WireHello hello{"pag-session", "", 0, ""};
    sc->handleHello(hello);

    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        auto* ack = std::get_if<agentxx::agent::WireHelloAck>(&*ackMsg);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_TRUE(ack->ok);
        }
    }
    auto syncMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(syncMsg.has_value());
    uint64_t windowStart = 0;
    if (syncMsg) {
        auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*syncMsg);
        XX_TEST_EXPECT_TRUE(sp != nullptr);
        if (sp) {
            XX_TEST_EXPECT_EQ(sp->messages.size(), size_t{100});
            XX_TEST_EXPECT_EQ(sp->fromIndex, uint64_t{150});
            XX_TEST_EXPECT_EQ(sp->totalMessages, static_cast<uint64_t>(kTotal));
            windowStart = sp->fromIndex;
            if (sp->messages.size() == 100) {
                // 尾窗内容: msg_000151..msg_000250
                XX_TEST_EXPECT_EQ(sp->messages.front().id, std::string("msg_000151"));
                XX_TEST_EXPECT_EQ(sp->messages.back().id, std::string("msg_000250"));
            }
        }
    }
    // handleHello 尾部: ContextStats (无 pending interrupt)
    auto statsMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(statsMsg.has_value());
    if (statsMsg) {
        XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireContextStats>(&*statsMsg) != nullptr);
    }

    // ---- 分页请求: 窗口上方 [50, 150) ----
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"pag-session", windowStart, 100}
    });
    auto page1 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page1.has_value());
    if (page1) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page1);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_EQ(pg->sessionId, std::string("pag-session"));
            XX_TEST_EXPECT_EQ(pg->startIndex, uint64_t{50});
            XX_TEST_EXPECT_EQ(pg->totalCount, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(pg->messages.size(), size_t{100});
            if (pg->messages.size() == 100) {
                // 绝对下标连续: [50,150) ↔ msg_000051..msg_000150
                XX_TEST_EXPECT_EQ(pg->messages.front().id, std::string("msg_000051"));
                XX_TEST_EXPECT_EQ(pg->messages.back().id, std::string("msg_000150"));
                XX_TEST_EXPECT_EQ(pg->messages.front().text, std::string("m51"));
            }
        }
    }

    // ---- 分页请求: 剩余头部不足一页时截断 [0, 50) ----
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"pag-session", 50, 100}
    });
    auto page2 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page2.has_value());
    if (page2) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page2);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_EQ(pg->startIndex, uint64_t{0});
            XX_TEST_EXPECT_EQ(pg->totalCount, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(pg->messages.size(), size_t{50});
            if (pg->messages.size() == 50) {
                XX_TEST_EXPECT_EQ(pg->messages.front().id, std::string("msg_000001"));
                XX_TEST_EXPECT_EQ(pg->messages.back().id, std::string("msg_000050"));
            }
        }
    }

    // ---- beforeIndex == 0 默认语义: 从末尾向前取 count 条 ----
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"pag-session", 0, 3}
    });
    auto page3 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page3.has_value());
    if (page3) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page3);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_EQ(pg->startIndex, static_cast<uint64_t>(kTotal - 3));
            XX_TEST_EXPECT_EQ(pg->messages.size(), size_t{3});
            if (pg->messages.size() == 3) {
                XX_TEST_EXPECT_EQ(pg->messages.back().text, std::string("m250"));
            }
        }
    }

    // ---- count == 0: 使用服务端默认页大小 (100) ----
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"pag-session", 200, 0}
    });
    auto page4 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page4.has_value());
    if (page4) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page4);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_EQ(pg->startIndex, uint64_t{100});
            XX_TEST_EXPECT_EQ(pg->messages.size(), size_t{100});
        }
    }

    // ---- 越界 beforeIndex 限制到总数; 不存在的会话回空页 ----
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"pag-session", 99999, 10}
    });
    auto page5 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page5.has_value());
    if (page5) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page5);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_EQ(pg->startIndex, static_cast<uint64_t>(kTotal - 10));
            XX_TEST_EXPECT_EQ(pg->messages.size(), size_t{10});
        }
    }
    sc->onPeerMessage(agentxx::agent::WireMessage{
        agentxx::agent::WireGetViewMessages{"no-such-session", 10, 5}
    });
    auto page6 = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(page6.has_value());
    if (page6) {
        auto* pg = std::get_if<agentxx::agent::WireViewMessagesPage>(&*page6);
        XX_TEST_EXPECT_TRUE(pg != nullptr);
        if (pg) {
            XX_TEST_EXPECT_TRUE(pg->messages.empty());
            XX_TEST_EXPECT_EQ(pg->totalCount, uint64_t{0});
        }
    }

    clientT->close();
    sc->stop();
    co_return;
}

// ---------------------------------------------------------------------------
// 24. 展示历史窗口化 + 会话库: 尾窗同步 / 跨窗口分页 / 重启后继续分页 /
//     historyTail 声明 / 增量补拉前先刷展示历史
// - 服务端只常驻尾部窗口 (session.view_window_messages), 更早的页回库读
// - 客户端在 hello 里声明首屏要多少条: -1 用服务端默认, 0 完整同步, >0 尾窗
// ---------------------------------------------------------------------------

/// 收下一条 sync (跳过握手应答/统计等其它消息; 最多等 limit 条)
asio::awaitable<std::optional<agentxx::agent::WireSyncPayload>> recvSyncMessage(
    agentxx::agent::ChannelAgentIOTransport& transport, int limit = 32
) {
    for (int i = 0; i < limit; ++i) {
        auto msg = co_await transport.recv();
        if (!msg.has_value()) {
            co_return std::nullopt;
        }
        if (auto* sync = std::get_if<agentxx::agent::WireSyncPayload>(&*msg); sync != nullptr) {
            co_return *sync;
        }
    }
    co_return std::nullopt;
}

/// 收下一条分页响应
asio::awaitable<std::optional<agentxx::agent::WireViewMessagesPage>> recvViewMessagesPage(
    agentxx::agent::ChannelAgentIOTransport& transport, int limit = 32
) {
    for (int i = 0; i < limit; ++i) {
        auto msg = co_await transport.recv();
        if (!msg.has_value()) {
            co_return std::nullopt;
        }
        if (auto* page = std::get_if<agentxx::agent::WireViewMessagesPage>(&*msg); page != nullptr) {
            co_return *page;
        }
    }
    co_return std::nullopt;
}

static asio::awaitable<void> test_view_paging_with_store() {
    auto ex = co_await asio::this_coro::executor;

    const auto dataDir = std::filesystem::temp_directory_path()
                         / fmt::format(
                             "agentxx_view_window_test_{}",
                             std::chrono::steady_clock::now().time_since_epoch().count()
                         );
    {
        std::error_code ec;
        std::filesystem::create_directories(dataDir, ec);
    }

    const size_t kTotal  = 200;
    const size_t kWindow = 50;

    auto makeAgent = [&]() {
        auto cfg                        = std::make_shared<agentxx::agent::AgentConfig>();
        cfg->model.baseUrl              = "http://127.0.0.1:1";
        cfg->model.apiKey               = "EMPTY";
        cfg->model.modelName            = "test-model";
        cfg->dataDir                    = dataDir.string();
        cfg->enableSessionStore         = true;
        cfg->sessionViewWindowMessages  = kWindow;
        return std::make_shared<agentxx::agent::BaseAgent>(cfg);
    };

    // ---- 第一段: 带会话库 + 窗口 50 ----
    {
        auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto clientT = std::move(tp.first);
        auto serverT = std::move(tp.second);

        auto agent = makeAgent();
        auto sess  = agent->agentContext->getSession("pag-win");
        for (size_t i = 1; i <= kTotal; ++i) {
            sess->appendViewMessage(agentxx::agent::ViewMessage::makeText(
                agentxx::agent::ViewMessage::Role::User,
                "w" + std::to_string(i)
            ));
        }
        sess->flushViewMessages();
        // 内存里只留尾部窗口, 总数仍是全量 (绝对下标 = seq - 1)
        XX_TEST_EXPECT_TRUE(sess->viewWindow().size() <= kWindow);
        XX_TEST_EXPECT_EQ(sess->viewMessageCount(), kTotal);
        XX_TEST_EXPECT_TRUE(sess->viewMessageAt(0) == nullptr);

        agentxx::agent::SessionServerAgentIO::Config scCfg;
        scCfg.sessionId            = "pag-win";
        scCfg.initialSyncTailCount = 100; // hello 未声明时的默认值
        auto sc                    = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
        sc->setTransport(
            std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT))
        );

        // ---- 首次接入未声明 historyTail: 用服务端默认 100 → 尾窗 [100, 200) ----
        sc->handleHello(agentxx::agent::WireHello{"pag-win", "", 0, ""});
        auto ack = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(ack.has_value());
        if (ack.has_value()) {
            XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireHelloAck>(&*ack) != nullptr);
        }
        auto tailSync = co_await recvSyncMessage(*clientT);
        XX_TEST_EXPECT_TRUE(tailSync.has_value());
        if (tailSync.has_value()) {
            XX_TEST_EXPECT_EQ(tailSync->fromIndex, uint64_t{100});
            XX_TEST_EXPECT_EQ(tailSync->totalMessages, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(tailSync->messages.size(), size_t{100});
            if (!tailSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(tailSync->messages.front().text, std::string{"w101"});
                XX_TEST_EXPECT_EQ(tailSync->messages.back().text, std::string{"w200"});
            }
        }

        // ---- 跨窗口边界页 [40, 140): 前半段回库、后半段在内存 ----
        sc->onPeerMessage(agentxx::agent::WireMessage{
            agentxx::agent::WireGetViewMessages{"pag-win", 140, 100}
        });
        auto page = co_await recvViewMessagesPage(*clientT);
        XX_TEST_EXPECT_TRUE(page.has_value());
        if (page.has_value()) {
            XX_TEST_EXPECT_EQ(page->startIndex, uint64_t{40});
            XX_TEST_EXPECT_EQ(page->totalCount, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(page->messages.size(), size_t{100});
            if (page->messages.size() == 100) {
                XX_TEST_EXPECT_EQ(page->messages.front().text, std::string{"w41"});
                XX_TEST_EXPECT_EQ(page->messages.front().id, std::string{"msg_000041"});
                XX_TEST_EXPECT_EQ(page->messages.back().text, std::string{"w140"});
            }
        }

        // ---- 最头部一页 [0, 50): 完全回库 ----
        sc->onPeerMessage(agentxx::agent::WireMessage{
            agentxx::agent::WireGetViewMessages{"pag-win", 50, 50}
        });
        auto head = co_await recvViewMessagesPage(*clientT);
        XX_TEST_EXPECT_TRUE(head.has_value());
        if (head.has_value()) {
            XX_TEST_EXPECT_EQ(head->startIndex, uint64_t{0});
            XX_TEST_EXPECT_EQ(head->messages.size(), size_t{50});
            if (!head->messages.empty()) {
                XX_TEST_EXPECT_EQ(head->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(head->messages.back().text, std::string{"w50"});
            }
        }

        // ---- 增量补拉前先刷展示历史: 刚定稿 (还在节流窗口) 的行不能丢 ----
        // append 后不 flush: 上一行写入数据库距今 <3s, 这一行只进了待写入磁盘队列
        const auto lateId = sess->appendViewMessage(
            agentxx::agent::ViewMessage::makeText(
                agentxx::agent::ViewMessage::Role::Assistant,
                "late-line"
            )
        );
        XX_TEST_EXPECT_EQ(lateId, std::string{"msg_000201"});

        auto tp2      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto client3  = std::move(tp2.first);
        auto server3  = std::move(tp2.second);
        auto sc3      = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
        sc3->setTransport(
            std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(server3))
        );
        // 客户端已持有 200 条展示历史 (afterViewSeq = 200), delta 缓冲为空
        agentxx::agent::WireHello hello3{"pag-win", "", 0, ""};
        hello3.afterViewSeq = kTotal;
        sc3->handleHello(hello3);
        auto ack3 = co_await client3->recv();
        XX_TEST_EXPECT_TRUE(ack3.has_value());
        auto incSync = co_await recvSyncMessage(*client3);
        XX_TEST_EXPECT_TRUE(incSync.has_value());
        if (incSync.has_value()) {
            XX_TEST_EXPECT_TRUE(incSync->incremental);
            XX_TEST_EXPECT_EQ(incSync->fromIndex, static_cast<uint64_t>(kTotal));
            XX_TEST_EXPECT_EQ(incSync->messages.size(), size_t{1});
            if (!incSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(incSync->messages.front().text, std::string{"late-line"});
            }
        }
        sc3->stop();

        // ---- 声明 historyTail = 0: 完整同步 ----
        auto tp4      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto client4  = std::move(tp4.first);
        auto server4  = std::move(tp4.second);
        auto sc4      = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
        sc4->setTransport(
            std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(server4))
        );
        agentxx::agent::WireHello hello4{"pag-win", "", 0, ""};
        hello4.historyTail = 0;
        sc4->handleHello(hello4);
        auto ack4 = co_await client4->recv();
        XX_TEST_EXPECT_TRUE(ack4.has_value());
        auto fullSync = co_await recvSyncMessage(*client4);
        XX_TEST_EXPECT_TRUE(fullSync.has_value());
        if (fullSync.has_value()) {
            XX_TEST_EXPECT_EQ(fullSync->fromIndex, uint64_t{0});
            XX_TEST_EXPECT_EQ(fullSync->totalMessages, static_cast<uint64_t>(kTotal + 1));
            XX_TEST_EXPECT_EQ(fullSync->messages.size(), kTotal + 1);
            if (!fullSync->messages.empty()) {
                XX_TEST_EXPECT_EQ(fullSync->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(fullSync->messages.back().text, std::string{"late-line"});
            }
        }

        // ---- 声明 historyTail = 20: 尾窗 (并记住, 切换会话也用它) ----
        auto tp5      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto client5  = std::move(tp5.first);
        auto server5  = std::move(tp5.second);
        auto sc5      = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
        sc5->setTransport(
            std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(server5))
        );
        agentxx::agent::WireHello hello5{"pag-win", "", 0, ""};
        hello5.historyTail = 20;
        sc5->handleHello(hello5);
        auto ack5 = co_await client5->recv();
        XX_TEST_EXPECT_TRUE(ack5.has_value());
        auto tail20 = co_await recvSyncMessage(*client5);
        XX_TEST_EXPECT_TRUE(tail20.has_value());
        if (tail20.has_value()) {
            XX_TEST_EXPECT_EQ(tail20->fromIndex, static_cast<uint64_t>(kTotal + 1 - 20));
            XX_TEST_EXPECT_EQ(tail20->messages.size(), size_t{20});
        }
        sc5->stop();

        sc->stop();
        sc4->stop();
    }

    // ---- 第二段: 重启 (新 agent, 同一数据目录) 后继续分页 ----
    {
        auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
        auto clientT = std::move(tp.first);
        auto serverT = std::move(tp.second);

        auto agent = makeAgent();
        auto sess  = agent->agentContext->getSession("pag-win");
        // 恢复出来的就是尾部窗口, 总数延续
        XX_TEST_EXPECT_EQ(sess->viewMessageCount(), kTotal + 1);
        XX_TEST_EXPECT_TRUE(sess->viewWindow().size() <= kWindow);
        XX_TEST_EXPECT_EQ(
            sess->viewWindowBase() + sess->viewWindow().size(),
            kTotal + 1
        );

        agentxx::agent::SessionServerAgentIO::Config scCfg;
        scCfg.sessionId = "pag-win";
        auto sc         = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);
        sc->setTransport(
            std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT))
        );
        sc->handleHello(agentxx::agent::WireHello{"pag-win", "", 0, ""});
        auto ack = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(ack.has_value());
        // 默认完整同步 (initialSyncTailCount=0), 全部内容都要从库+内存拼出来
        auto fullSync = co_await recvSyncMessage(*clientT);
        XX_TEST_EXPECT_TRUE(fullSync.has_value());
        if (fullSync.has_value()) {
            XX_TEST_EXPECT_EQ(fullSync->totalMessages, static_cast<uint64_t>(kTotal + 1));
            XX_TEST_EXPECT_EQ(fullSync->messages.size(), kTotal + 1);
            if (fullSync->messages.size() == kTotal + 1) {
                XX_TEST_EXPECT_EQ(fullSync->messages.front().text, std::string{"w1"});
                XX_TEST_EXPECT_EQ(fullSync->messages[100].text, std::string{"w101"});
                XX_TEST_EXPECT_EQ(fullSync->messages.back().text, std::string{"late-line"});
            }
        }
        sc->stop();
    }

    for (int attempt = 0; attempt < 40; ++attempt) {
        std::error_code ec;
        std::filesystem::remove_all(dataDir, ec);
        if (!ec || !std::filesystem::exists(dataDir)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 23. 历史分页 wire 序列化 roundtrip (WS JSON):
//     GetViewMessages / ViewMessagesPage / Sync.totalMessages 字段保真
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_wire_pagination_roundtrip() {
    using agentxx::agent::WsAgentIOTransport;

    // ---- WireGetViewMessages 往返 ----
    {
        auto jsonText
            = WsAgentIOTransport::serialize(agentxx::agent::WireGetViewMessages{"sess-a", 150, 100}
            );
        auto msg = WsAgentIOTransport::deserialize(jsonText);
        XX_TEST_EXPECT_TRUE(msg.has_value());
        if (msg) {
            auto* req = std::get_if<agentxx::agent::WireGetViewMessages>(&*msg);
            XX_TEST_EXPECT_TRUE(req != nullptr);
            if (req) {
                XX_TEST_EXPECT_EQ(req->sessionId, std::string("sess-a"));
                XX_TEST_EXPECT_EQ(req->beforeIndex, uint64_t{150});
                XX_TEST_EXPECT_EQ(req->count, uint32_t{100});
            }
        }
    }

    // ---- WireViewMessagesPage roundtrip (含 role 专属子结构保真) ----
    {
        agentxx::agent::WireViewMessagesPage page;
        page.sessionId  = "sess-b";
        page.startIndex = 42;
        page.totalCount = 250;

        auto user = agentxx::agent::ViewMessage::makeText(
            agentxx::agent::ViewMessage::Role::User,
            "hello"
        );
        user.id = "msg_000043";
        page.messages.push_back(user);

        auto tool = agentxx::agent::ViewMessage::makeText(
            agentxx::agent::ViewMessage::Role::Tool,
            "{\"path\":\"a.txt\"}"
        );
        tool.id                 = "msg_000044";
        tool.tool               = agentxx::agent::ViewMessage::ToolData{};
        tool.tool->toolName     = "read";
        tool.tool->toolCallId   = "tc-1";
        tool.tool->toolResult   = "content";
        tool.tool->toolFinished = true;
        page.messages.push_back(tool);

        auto tip
            = agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::Tip, "warn");
        tip.id            = "msg_000045";
        tip.tip->tipLevel = agentxx::agent::ViewMessage::TipLevel::Warning;
        page.messages.push_back(tip);

        auto jsonText = WsAgentIOTransport::serialize(agentxx::agent::WireMessage{page});
        auto msg      = WsAgentIOTransport::deserialize(jsonText);
        XX_TEST_EXPECT_TRUE(msg.has_value());
        if (msg) {
            auto* back = std::get_if<agentxx::agent::WireViewMessagesPage>(&*msg);
            XX_TEST_EXPECT_TRUE(back != nullptr);
            if (back) {
                XX_TEST_EXPECT_EQ(back->sessionId, std::string("sess-b"));
                XX_TEST_EXPECT_EQ(back->startIndex, uint64_t{42});
                XX_TEST_EXPECT_EQ(back->totalCount, uint64_t{250});
                XX_TEST_EXPECT_EQ(back->messages.size(), size_t{3});
                if (back->messages.size() == 3) {
                    XX_TEST_EXPECT_EQ(back->messages[0].id, std::string("msg_000043"));
                    XX_TEST_EXPECT_TRUE(back->messages[1].tool.has_value());
                    if (back->messages[1].tool) {
                        XX_TEST_EXPECT_EQ(back->messages[1].tool->toolName, std::string("read"));
                        XX_TEST_EXPECT_TRUE(back->messages[1].tool->toolFinished);
                    }
                    XX_TEST_EXPECT_TRUE(back->messages[2].tip.has_value());
                    if (back->messages[2].tip) {
                        XX_TEST_EXPECT_TRUE(
                            back->messages[2].tip->tipLevel
                            == agentxx::agent::ViewMessage::TipLevel::Warning
                        );
                    }
                }
            }
        }
    }

    // ---- WireSyncPayload totalMessages / fromIndex 往返 ----
    {
        agentxx::agent::WireSyncPayload sync;
        sync.fromIndex     = 150;
        sync.totalMessages = 250;
        sync.messages.push_back(
            agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "tail")
        );
        auto jsonText = WsAgentIOTransport::serialize(agentxx::agent::WireMessage{sync});
        auto msg      = WsAgentIOTransport::deserialize(jsonText);
        XX_TEST_EXPECT_TRUE(msg.has_value());
        if (msg) {
            auto* back = std::get_if<agentxx::agent::WireSyncPayload>(&*msg);
            XX_TEST_EXPECT_TRUE(back != nullptr);
            if (back) {
                XX_TEST_EXPECT_EQ(back->fromIndex, uint64_t{150});
                XX_TEST_EXPECT_EQ(back->totalMessages, uint64_t{250});
                XX_TEST_EXPECT_EQ(back->messages.size(), size_t{1});
            }
        }
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 22. 服务端消息队列与调度: 排队、成功自动连续执行、取消暂停、插队立即执行
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_message_queue() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "echo response from queue test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";

    auto agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "queue-test-session";

    auto sc = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);

    // 两侧传输都用 shared_ptr 持有: 分离协程 (客户端接收循环/端点循环) 可能在用例
    // 返回之后才被唤醒, 传输对象必须活得比用例栈长, 否则唤醒时访问已析构对象
    // (ASan: heap-use-after-free)。用例返回前会等三条协程全部退出 (见收尾)
    auto pair = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> clientT = std::move(pair.first);
    std::shared_ptr<agentxx::agent::AgentIOTransportBase> serverT = std::move(pair.second);
    sc->setTransport(serverT);
    serverT.reset(); // 端点接管 (transport_ + clients_), 用例不再持有

    std::vector<agentxx::agent::WireMessageQueueUpdate> queueUpdates;
    std::vector<agentxx::agent::WireTurnResult>         turnResults;
    std::mutex                                          mu;

    std::atomic<bool> clientLoopExited{false};
    std::atomic<bool> transportLoopExited{false};
    std::atomic<bool> runLoopExited{false};
    // 分离协程的闭包对象不入帧 (帧里只有 this 指针), 故经 keepAliveRun 按值入帧保活;
    // 用例返回前还会等它退出, 因此这里按引用捕获用例局部量是安全的
    auto clientLoop = [&]() -> asio::awaitable<void> {
        while (clientT->alive()) {
            auto msg = co_await clientT->recv();
            if (!msg) {
                break;
            }
            std::visit(
                [&](auto&& m) {
                    using T = std::decay_t<decltype(m)>;
                    if constexpr (std::is_same_v<T, agentxx::agent::WireMessageQueueUpdate>) {
                        std::lock_guard<std::mutex> lk(mu);
                        queueUpdates.push_back(m);
                    } else if constexpr (std::is_same_v<T, agentxx::agent::WireTurnResult>) {
                        std::lock_guard<std::mutex> lk(mu);
                        turnResults.push_back(m);
                    }
                },
                *msg
            );
        }
        clientLoopExited.store(true, std::memory_order_release);
    };

    asio::co_spawn(ex, keepAliveRun(clientLoop), asio::detached);
    asio::co_spawn(
        ex,
        keepAliveRun([sc, &transportLoopExited]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
            transportLoopExited.store(true, std::memory_order_release);
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([sc, &runLoopExited]() -> asio::awaitable<void> {
            co_await sc->run();
            runLoopExited.store(true, std::memory_order_release);
        }),
        asio::detached
    );

    // 发送两轮输入 (第一轮立即执行，第二轮进入队列)
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-test-session", "turn 1", ""}
    });
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-test-session", "turn 2", ""}
    });

    // 等待两轮均执行完毕 (因为第一轮成功，自动执行第二轮)
    for (int i = 0; i < 200; ++i) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (turnResults.size() >= 2) {
                break;
            }
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_EQ(turnResults.size(), size_t{2});
        if (turnResults.size() >= 2) {
            XX_TEST_EXPECT_TRUE(!turnResults[0].hasError && !turnResults[0].interrupted);
            XX_TEST_EXPECT_TRUE(!turnResults[1].hasError && !turnResults[1].interrupted);
        }
    }

    // 取消后暂停自动调度：发送 turn 3 和 turn 4，发送取消
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-test-session", "turn 3", ""}
    });
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-test-session", "turn 4", ""}
    });
    clientT->send(agentxx::agent::WireMessage{agentxx::agent::WireCancel{"queue-test-session"}});

    // 等待 turn 3 结束
    for (int i = 0; i < 200; ++i) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (turnResults.size() >= 3) {
                break;
            }
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    co_await testSleep(ex, std::chrono::milliseconds{200});

    // 验证 turn 3 被中断，且 turn 4 并没有自动执行 (turnResults.size() 仍为 3)
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_EQ(turnResults.size(), size_t{3});
        if (turnResults.size() >= 3) {
            XX_TEST_EXPECT_TRUE(turnResults[2].interrupted || turnResults[2].hasError);
        }
    }

    // 点击 insert (WireInterruptAndRunNext) 唤醒执行 turn 4
    clientT->send(
        agentxx::agent::WireMessage{agentxx::agent::WireInterruptAndRunNext{"queue-test-session"}}
    );

    for (int i = 0; i < 200; ++i) {
        {
            std::lock_guard<std::mutex> lk(mu);
            if (turnResults.size() >= 4) {
                break;
            }
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }

    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_EQ(turnResults.size(), size_t{4});
        if (turnResults.size() >= 4) {
            XX_TEST_EXPECT_TRUE(!turnResults[3].hasError && !turnResults[3].interrupted);
        }
    }

    // 收尾: 关闭传输并等三条分离协程全部退出 (分离协程可能在用例返回之后才被唤醒,
    // 那时用例栈上的 mu/queueUpdates/turnResults 已析构, 见 keepAliveRun 说明;
    // 也必须在返回前退干净, 否则端点与传输对象会留在分离协程帧里变成内存泄漏)
    clientT->close();
    sc->stop();
    sim.stop();
    for (int i = 0; i < 200; ++i) {
        if (clientLoopExited.load(std::memory_order_acquire)
            && transportLoopExited.load(std::memory_order_acquire)
            && runLoopExited.load(std::memory_order_acquire)) {
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{10});
    }
    XX_TEST_EXPECT_TRUE(clientLoopExited.load(std::memory_order_acquire));
    XX_TEST_EXPECT_TRUE(transportLoopExited.load(std::memory_order_acquire));
    XX_TEST_EXPECT_TRUE(runLoopExited.load(std::memory_order_acquire));
    co_return;
}

// ---------------------------------------------------------------------------
// 23. 异常中断暂停后新输入应立即执行
//     (回归: 轮次错误/取消/中断使 queuePaused_ 置位后, 用户后续从 TUI 发送的
//     新消息曾永久滞留消息队列等待, 只能手动点击 insert 才能恢复)
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_queue_resume_after_abort() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "echo response from queue resume test";
    g_da_sim_tool_calls       = utilxx_base::Json::array();
    g_da_sim_fail_count       = 0;

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "default-model";
    // 重试 1 次即停止: 注入失败时轮次确定性地以错误结束 (缩短退避等待)
    cfg->llmMaxRetry = 1;

    auto agent = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "queue-resume-test-session";

    auto sc = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);

    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pairT = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pairT.second))
    );

    std::vector<agentxx::agent::WireTurnResult> turnResults;
    std::mutex                                  mu;

    // 传输对象用 shared_ptr 并被下方**分离协程按值捕获**保活: clientLoop 是 detached
    // 的, 其挂起的 recv 有可能在测试函数返回之后才被唤醒 —— 若按引用捕获, 唤醒时
    // 传输对象已析构 (ASan: heap-use-after-free, 与用例本身无关的时序问题)。
    std::shared_ptr<agentxx::agent::ChannelAgentIOTransport> clientT = std::move(pairT.first);

    std::atomic<bool> loopExited{false};
    auto              clientLoop = [&, clientT]() -> asio::awaitable<void> {
        while (clientT->alive()) {
            auto msg = co_await clientT->recv();
            if (!msg) {
                break;
            }
            std::visit(
                [&](auto&& m) {
                    using T = std::decay_t<decltype(m)>;
                    if constexpr (std::is_same_v<T, agentxx::agent::WireTurnResult>) {
                        std::lock_guard<std::mutex> lk(mu);
                        turnResults.push_back(m);
                    }
                },
                *msg
            );
        }
        loopExited.store(true, std::memory_order_release);
    };

    asio::co_spawn(ex, keepAliveRun(clientLoop), asio::detached);
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->run();
        }),
        asio::detached
    );

    auto waitForTurns = [&](size_t n) -> asio::awaitable<bool> {
        for (int i = 0; i < 400; ++i) {
            {
                std::lock_guard<std::mutex> lk(mu);
                if (turnResults.size() >= n) {
                    co_return true;
                }
            }
            co_await testSleep(ex, std::chrono::milliseconds{50});
        }
        co_return false;
    };

    // ---- 1) turn1 正常执行成功 (空闲 + 队列空 → 立即执行) ----
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 1", ""}
    });
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(1));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_TRUE(!turnResults[0].hasError && !turnResults[0].interrupted);
    }

    // ---- 2) 注入 LLM 失败 → turn2 异常结束, 队列进入暂停态 (queuePaused_=true) ----
    g_da_sim_fail_count = 2; // 1 次请求失败 + 1 次重试失败
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 2", ""}
    });
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(2));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_TRUE(turnResults[1].hasError);
    }
    g_da_sim_fail_count = 0;

    // ---- 3) 回归核心: 异常中断后队列已空且空闲, 用户新输入必须解除暂停立即执行 ----
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 3", ""}
    });
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(3));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_TRUE(!turnResults[2].hasError && !turnResults[2].interrupted);
    }

    // ---- 4) 空闲时收到取消 (无轮次进行中): 不应使后续新输入滞留队列 ----
    clientT->send(agentxx::agent::WireMessage{agentxx::agent::WireCancel{"queue-resume-test-session"
    }});
    co_await testSleep(ex, std::chrono::milliseconds{100});
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 4", ""}
    });
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(4));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_TRUE(!turnResults[3].hasError && !turnResults[3].interrupted);
    }

    // ---- 5) 回归: 积压消息 (backlog) + 暂停态 + 用户新输入 -> 解除暂停恢复执行, 不死锁 ----
    // 发送 turn 5 开始运行, 同时排队 turn 6 (进入积压队列)
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 5", ""}
    });
    // 排队一条积压消息
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 6 (backlog)", ""}
    });
    // 发送取消中断 turn 5
    clientT->send(agentxx::agent::WireMessage{agentxx::agent::WireCancel{"queue-resume-test-session"
    }});
    // 等待 turn 5 结束 (Canceled/error)
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(5));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_TRUE(turnResults[4].interrupted || turnResults[4].hasError);
    }
    // 等待确认 turn 6 因队列暂停而没有自动执行
    co_await testSleep(ex, std::chrono::milliseconds{150});
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_EQ(turnResults.size(), size_t{5});
    }

    // 此时处于: 空闲 + 队列非空 (含 turn 6) + queuePaused_ == true
    // 用户发送新消息 turn 7: 必须解除暂停并唤醒循环, 使 turn 6 和 turn 7 均得到执行, 绝不死锁!
    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireUserInput{"queue-resume-test-session", "turn 7 (new input)", ""}
    });

    // 等待 turn 6 和 turn 7 均完成 (预期 turnResults.size() 达到 7)
    XX_TEST_EXPECT_TRUE(co_await waitForTurns(7));
    {
        std::lock_guard<std::mutex> lk(mu);
        XX_TEST_EXPECT_EQ(turnResults.size(), size_t{7});
        XX_TEST_EXPECT_TRUE(!turnResults[5].hasError && !turnResults[5].interrupted);
        XX_TEST_EXPECT_TRUE(!turnResults[6].hasError && !turnResults[6].interrupted);
    }

    // 收尾: 关闭传输并等接收循环退出 (分离协程可能在用例返回之后才被唤醒,
    // 那时用例栈上的 mu/turnResults 已析构, 见 keepAliveRun 说明)
    clientT->close();
    sc->stop();
    sim.stop();
    for (int i = 0; i < 50 && !loopExited.load(std::memory_order_acquire); ++i) {
        co_await testSleep(ex, std::chrono::milliseconds{10});
    }
    XX_TEST_EXPECT_TRUE(loopExited.load(std::memory_order_acquire));
    co_return;
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 新增模型配置 (WireAddModel: 校验 -> 写入 {data_dir}/agentxx-config.yaml ->
// 注册 -> 当前会话立即切换)
// ---------------------------------------------------------------------------

/// 本组测试专用的临时数据目录 (唯一; 用例结束删除)
static std::filesystem::path tempAddModelDataDir() {
    auto path = std::filesystem::temp_directory_path()
                / fmt::format(
                    "agentxx_add_model_test_{}",
                    std::chrono::steady_clock::now().time_since_epoch().count()
                );
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}

static std::string readWholeFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
}

static asio::awaitable<void> test_add_model_config_via_wire() {
    auto ex = co_await asio::this_coro::executor;

    const auto dataDir = tempAddModelDataDir();
    const auto cfgPath = dataDir / "agentxx-config.yaml";

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->dataDir         = dataDir.string();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "existing";
    agentxx::agent::ModelConfig existing;
    existing.name                    = "existing";
    existing.baseUrl                 = "http://127.0.0.1:1";
    existing.apiKey                  = "EMPTY";
    existing.modelName               = "existing";
    cfg->availableModels["existing"] = existing;
    auto agent                       = std::make_shared<agentxx::agent::BaseAgent>(cfg);

    // 最小加载: 不跑 agent->init() (测试不需要图/工具), 只补上模型注册表
    // (selectModel 要求注册表里有该模型才会切换会话模型)
    agent->agentContext->modelRegistry = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    agent->agentContext->modelRegistry->registerModel("existing", existing);

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "add-model-session";
    auto sc         = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );

    // ---- 1. 正常新增: 应答成功 + 模型信息带回新模型 + 当前会话切到新模型 ----
    {
        agentxx::agent::WireAddModel req;
        req.sessionId      = "add-model-session";
        req.name           = "added-by-wire";
        req.modelType      = "openai";
        req.baseUrl        = "https://api.example.com/v1";
        req.apiKey         = "sk-wire";
        req.modelName      = "gpt-wire";
        req.imageInput     = true;
        req.sendThinking   = true;
        req.extraApiConfig = utilxx_base::Json::parse(R"({"reasoning_effort":"high"})");
        clientT->send(agentxx::agent::WireMessage{req});

        auto first = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(first.has_value());
        if (first) {
            auto* r = std::get_if<agentxx::agent::WireAddModelResult>(&*first);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_TRUE(r->ok);
                XX_TEST_EXPECT_EQ(r->name, std::string("added-by-wire"));
                XX_TEST_EXPECT_TRUE(r->error.empty());
            }
        }

        auto second = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(second.has_value());
        if (second) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*second);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("added-by-wire"));
                XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
                // 多模态能力随列表回推 (客户端据此决定是否显示附件按钮)
                for (const auto& cap : mi->capabilities) {
                    if (cap.name == "added-by-wire") {
                        XX_TEST_EXPECT_TRUE(cap.imageInput);
                    }
                }
            }
        }

        // 运行时状态: 注册进配置与注册表, 且当前会话已切换到新模型
        XX_TEST_EXPECT_TRUE(
            agent->agentContext->agentConfig->availableModels.contains("added-by-wire")
        );
        XX_TEST_EXPECT_TRUE(agent->agentContext->modelRegistry->hasModel("added-by-wire"));
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("add-model-session"),
            std::string("added-by-wire")
        );

        // 配置文件落在数据目录下 (文件不存在时创建, 内容含新条目)
        XX_TEST_EXPECT_TRUE(std::filesystem::exists(cfgPath));
        const std::string text = readWholeFile(cfgPath);
        XX_TEST_EXPECT_TRUE(text.find("added-by-wire") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("gpt-wire") != std::string::npos);
        XX_TEST_EXPECT_TRUE(text.find("reasoning_effort") != std::string::npos);
    }

    // ---- 2. 非法配置 (地址与 Key 都缺省): 应答失败, 不注册也不写入磁盘 ----
    {
        agentxx::agent::WireAddModel bad;
        bad.sessionId = "add-model-session";
        bad.name      = "bad-model";
        bad.modelType = "openai";
        clientT->send(agentxx::agent::WireMessage{bad});

        auto resp = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp) {
            auto* r = std::get_if<agentxx::agent::WireAddModelResult>(&*resp);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_FALSE(r->ok);
                XX_TEST_EXPECT_FALSE(r->error.empty());
            }
        }
        XX_TEST_EXPECT_FALSE(agent->agentContext->agentConfig->availableModels.contains("bad-model")
        );
        XX_TEST_EXPECT_EQ(
            agent->getCurrentModelName("add-model-session"),
            std::string("added-by-wire")
        );
    }

    // ---- 3. 重名: 应答失败, 配置文件保持原样 ----
    {
        const std::string            before = readWholeFile(cfgPath);
        agentxx::agent::WireAddModel dup;
        dup.sessionId = "add-model-session";
        dup.name      = "added-by-wire";
        dup.baseUrl   = "https://other.example.com";
        dup.apiKey    = "sk-other";
        clientT->send(agentxx::agent::WireMessage{dup});

        auto resp = co_await clientT->recv();
        XX_TEST_EXPECT_TRUE(resp.has_value());
        if (resp) {
            auto* r = std::get_if<agentxx::agent::WireAddModelResult>(&*resp);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_FALSE(r->ok);
            }
        }
        XX_TEST_EXPECT_EQ(readWholeFile(cfgPath), before);
    }

    sc->stop();
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
    co_return;
}

// ---------------------------------------------------------------------------
// 多 client-io 同步: 一个会话端点接入两个 client-io, 状态变更类操作
// (选模型 / 增删模型 / 切换会话) 由 agent-io 执行后转发给所有 client-io;
// 每个 client-io 在 hello 里声明的历史尾窗只影响它自己的同步窗口
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_controller_multi_client_sync() {
    auto ex = co_await asio::this_coro::executor;

    // 增删模型会写 {dataDir}/agentxx-config.yaml: 用临时目录
    const auto dataDir = tempAddModelDataDir();

    // 最小 BaseAgent (不跑 init): 可用模型 + 模型注册表 (selectModel 要求已注册)
    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->dataDir         = dataDir.string();
    cfg->model.baseUrl   = "http://127.0.0.1:1";
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "model-a";
    agentxx::agent::ModelConfig modelA;
    modelA.name                     = "model-a";
    modelA.modelName                = "model-a";
    modelA.baseUrl                  = cfg->model.baseUrl;
    modelA.apiKey                   = cfg->model.apiKey;
    agentxx::agent::ModelConfig modelB;
    modelB.name                     = "model-b";
    modelB.modelName                = "model-b";
    modelB.baseUrl                  = cfg->model.baseUrl;
    modelB.apiKey                   = cfg->model.apiKey;
    cfg->availableModels["model-a"] = modelA;
    cfg->availableModels["model-b"] = modelB;
    auto agent                      = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    agent->agentContext->modelRegistry
        = std::make_shared<agentxx::agent::ModelProviderRegistry>();
    agent->agentContext->modelRegistry->registerModel("model-a", modelA);
    agent->agentContext->modelRegistry->registerModel("model-b", modelB);

    // 切换目标会话: 预置 3 条展示历史 (两端声明的尾窗不同 -> 收到的条数不同)
    auto target = agent->agentContext->getSession("target-session");
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m1")
    );
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m2")
    );
    target->appendViewMessage(
        agentxx::agent::ViewMessage::makeText(agentxx::agent::ViewMessage::Role::User, "m3")
    );

    SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "multi-client-sync-session";
    auto sc         = std::make_shared<SessionServerAgentIO>(ex, agent, scCfg);

    // 两个 client-io 接入同一个会话端点
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair1   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.first));
    auto server1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.second));
    auto pair2   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.first));
    auto server2 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair2.second));
    sc->attachClient(server1);
    sc->attachClient(server2);
    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{2});
    asio::co_spawn(
        ex,
        keepAliveRun([sc, server1]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop(server1);
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([sc, server2]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop(server2);
        }),
        asio::detached
    );

    // 握手: 客户端 1 要完整同步 (historyTail=0), 客户端 2 只要末尾 1 条 (historyTail=1)
    agentxx::agent::WireHello hello1{"multi-client-sync-session", "", 0, ""};
    hello1.historyTail = 0;
    agentxx::agent::WireHello hello2{"multi-client-sync-session", "", 0, ""};
    hello2.historyTail = 1;
    client1->send(agentxx::agent::WireMessage{hello1});
    client2->send(agentxx::agent::WireMessage{hello2});

    // 握手应答: 每个客户端各自收到 HelloAck, 随后一条上下文统计 (当前会话存在)
    for (const auto& c : {client1, client2}) {
        auto ackMsg = co_await c->recv();
        XX_TEST_EXPECT_TRUE(ackMsg.has_value());
        if (ackMsg) {
            XX_TEST_EXPECT_TRUE(std::get_if<agentxx::agent::WireHelloAck>(&*ackMsg) != nullptr);
        }
        auto statsMsg = co_await c->recv();
        XX_TEST_EXPECT_TRUE(statsMsg.has_value());
        if (statsMsg) {
            XX_TEST_EXPECT_TRUE(
                std::get_if<agentxx::agent::WireContextStats>(&*statsMsg) != nullptr
            );
        }
    }

    // ---- 1. 客户端 1 选模型: 应答只回发起方; 模型变更广播给两个 client-io ----
    client1->send(agentxx::agent::WireMessage{
        agentxx::agent::WireSelectModel{"multi-client-sync-session", "model-b", 7}
    });
    {
        auto ackMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(ackMsg.has_value());
        if (ackMsg) {
            auto* ack = std::get_if<agentxx::agent::WireAck>(&*ackMsg);
            XX_TEST_EXPECT_TRUE(ack != nullptr);
            if (ack) {
                XX_TEST_EXPECT_TRUE(ack->ok);
                XX_TEST_EXPECT_EQ(ack->reqId, uint64_t{7});
                XX_TEST_EXPECT_EQ(
                    ack->data.value("model", std::string{}),
                    std::string("model-b")
                );
            }
        }
        auto infoMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-b"));
                XX_TEST_EXPECT_TRUE(mi->changed);
                XX_TEST_EXPECT_EQ(mi->reqId, uint64_t{0});
            }
        }
    }
    {
        // 另一端没发请求, 也收到这次模型变更
        auto infoMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-b"));
                XX_TEST_EXPECT_TRUE(mi->changed);
            }
        }
    }
    XX_TEST_EXPECT_EQ(
        agent->getCurrentModelName("multi-client-sync-session"),
        std::string("model-b")
    );

    // ---- 2. 客户端 1 新增模型: 发起方先收结果再收模型信息, 另一端也收到模型信息 ----
    {
        agentxx::agent::WireAddModel req;
        req.sessionId = "multi-client-sync-session";
        req.name      = "model-added";
        req.modelType = "openai";
        req.baseUrl   = "https://api.example.com/v1";
        req.apiKey    = "sk-wire";
        req.modelName = "gpt-wire";
        req.reqId     = 8;
        client1->send(agentxx::agent::WireMessage{req});

        auto resMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(resMsg.has_value());
        if (resMsg) {
            auto* r = std::get_if<agentxx::agent::WireAddModelResult>(&*resMsg);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_TRUE(r->ok);
                XX_TEST_EXPECT_EQ(r->name, std::string("model-added"));
                XX_TEST_EXPECT_EQ(r->reqId, uint64_t{8});
            }
        }
        auto infoMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-added"));
                XX_TEST_EXPECT_TRUE(mi->changed);
                XX_TEST_EXPECT_EQ(mi->models.size(), size_t{3});
            }
        }
    }
    {
        auto infoMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-added"));
                XX_TEST_EXPECT_TRUE(mi->changed);
                XX_TEST_EXPECT_EQ(mi->models.size(), size_t{3});
            }
        }
    }

    // ---- 3. 客户端 1 删除模型: 两端都收到更新后的模型信息 ----
    {
        agentxx::agent::WireRemoveModel req;
        req.sessionId = "multi-client-sync-session";
        req.name      = "model-b";
        req.reqId     = 9;
        client1->send(agentxx::agent::WireMessage{req});

        auto resMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(resMsg.has_value());
        if (resMsg) {
            auto* r = std::get_if<agentxx::agent::WireRemoveModelResult>(&*resMsg);
            XX_TEST_EXPECT_TRUE(r != nullptr);
            if (r) {
                XX_TEST_EXPECT_TRUE(r->ok);
                XX_TEST_EXPECT_EQ(r->name, std::string("model-b"));
                XX_TEST_EXPECT_EQ(r->reqId, uint64_t{9});
            }
        }
        auto infoMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-added"));
                XX_TEST_EXPECT_TRUE(mi->changed);
                XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
            }
        }
    }
    {
        auto infoMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_EQ(mi->currentModel, std::string("model-added"));
                XX_TEST_EXPECT_TRUE(mi->changed);
                XX_TEST_EXPECT_EQ(mi->models.size(), size_t{2});
            }
        }
    }

    // ---- 4. 客户端 2 切换会话: 两端都收到带新会话 id 的 Sync, 各自按自己的尾窗取条数 ----
    client2->send(agentxx::agent::WireMessage{
        agentxx::agent::WireSwitchSession{"target-session", 0}
    });
    {
        auto syncMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(syncMsg.has_value());
        if (syncMsg) {
            auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*syncMsg);
            XX_TEST_EXPECT_TRUE(sp != nullptr);
            if (sp) {
                XX_TEST_EXPECT_EQ(sp->sessionId, std::string("target-session"));
                // 客户端 1 声明 historyTail=0: 完整同步 (3 条全给)
                XX_TEST_EXPECT_EQ(sp->messages.size(), size_t{3});
                XX_TEST_EXPECT_EQ(sp->fromIndex, uint64_t{0});
            }
        }
        auto infoMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_TRUE(mi->changed);
            }
        }
        auto statsMsg = co_await client1->recv();
        XX_TEST_EXPECT_TRUE(statsMsg.has_value());
        if (statsMsg) {
            XX_TEST_EXPECT_TRUE(
                std::get_if<agentxx::agent::WireContextStats>(&*statsMsg) != nullptr
            );
        }
    }
    {
        auto syncMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(syncMsg.has_value());
        if (syncMsg) {
            auto* sp = std::get_if<agentxx::agent::WireSyncPayload>(&*syncMsg);
            XX_TEST_EXPECT_TRUE(sp != nullptr);
            if (sp) {
                XX_TEST_EXPECT_EQ(sp->sessionId, std::string("target-session"));
                // 客户端 2 在 hello 里声明过只要末尾 1 条: 按它自己的窗口下发
                XX_TEST_EXPECT_EQ(sp->messages.size(), size_t{1});
                XX_TEST_EXPECT_EQ(sp->fromIndex, uint64_t{2});
            }
        }
        auto infoMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(infoMsg.has_value());
        if (infoMsg) {
            auto* mi = std::get_if<agentxx::agent::WireModelInfo>(&*infoMsg);
            XX_TEST_EXPECT_TRUE(mi != nullptr);
            if (mi) {
                XX_TEST_EXPECT_TRUE(mi->changed);
            }
        }
        auto statsMsg = co_await client2->recv();
        XX_TEST_EXPECT_TRUE(statsMsg.has_value());
        if (statsMsg) {
            XX_TEST_EXPECT_TRUE(
                std::get_if<agentxx::agent::WireContextStats>(&*statsMsg) != nullptr
            );
        }
    }
    XX_TEST_EXPECT_EQ(std::string{sc->sessionId()}, std::string("target-session"));

    // ---- 5. 断开的连接在下一次广播时被清掉 (不经 onDisconnect) ----
    client1->close();
    server1->close();
    sc->switchSession("multi-client-sync-session");
    XX_TEST_EXPECT_EQ(sc->clientCount(), size_t{1});
    XX_TEST_EXPECT_TRUE(sc->hasAliveClient());

    client2->close();
    sc->stop();
    std::error_code ec;
    std::filesystem::remove_all(dataDir, ec);
    co_return;
}

// ---------------------------------------------------------------------------
// 会话 ID 校验: 端点只服务绑定的会话
// - 请求携带的 sessionId 与绑定会话不一致 → 回 WireError(SessionMismatch), 不处理
// - 空 sessionId (旧客户端未携带) 按绑定会话处理, 语义与拆分前一致
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_session_scope_validation() {
    auto ex = co_await asio::this_coro::executor;

    SessionServerAgentIO::Config cfg;
    cfg.sessionId        = "bound-session";
    cfg.gracePeriod      = std::chrono::milliseconds{400};
    cfg.interruptTimeout = std::chrono::seconds{5};
    cfg.deltaBufferCap   = 32;

    auto sc = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    // 逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = ...`) 误报为 -Wmaybe-uninitialized
    auto pair1   = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto client1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.first));
    auto server1 = std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(pair1.second));
    // setTransport: 同时登记为端点主 transport (广播路径 sendToPeer 依赖它)
    sc->setTransport(server1);
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );

    client1->send(agentxx::agent::WireHello{"bound-session", "", 0, ""});
    auto helloMsg = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(helloMsg.has_value());
    if (helloMsg.has_value()) {
        XX_TEST_EXPECT_TRUE(std::holds_alternative<agentxx::agent::WireHelloAck>(*helloMsg));
    }

    // 1) 会话不匹配: 拒绝并回结构化错误 (码供程序判断, 文本给人看)
    client1->send(agentxx::agent::WireUserInput{.sessionId = "other-session", .text = "rejected"});
    auto errMsg = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(errMsg.has_value());
    if (errMsg.has_value()) {
        auto* err = std::get_if<agentxx::agent::WireError>(&*errMsg);
        XX_TEST_EXPECT_TRUE(err != nullptr);
        if (err != nullptr) {
            XX_TEST_EXPECT_EQ(err->code, agentxx::agent::WireErrorCode::SessionMismatch);
            XX_TEST_EXPECT_FALSE(err->message.empty());
        }
    }

    // 2) 空会话 ID / 匹配会话 ID: 视为当前绑定会话, 正常受理
    //    (清空队列必回队列快照, 且该消息本身带 sessionId 会走同一套校验)
    client1->send(agentxx::agent::WireClearMessageQueue{.sessionId = ""});
    auto qMsg = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(qMsg.has_value());
    if (qMsg.has_value()) {
        auto* q = std::get_if<agentxx::agent::WireMessageQueueUpdate>(&*qMsg);
        XX_TEST_EXPECT_TRUE(q != nullptr);
        if (q != nullptr) {
            XX_TEST_EXPECT_EQ(q->sessionId, std::string{"bound-session"});
        }
    }
    client1->send(agentxx::agent::WireClearMessageQueue{.sessionId = "bound-session"});
    auto qMsg2 = co_await client1->recv();
    XX_TEST_EXPECT_TRUE(qMsg2.has_value());
    if (qMsg2.has_value()) {
        XX_TEST_EXPECT_TRUE(std::holds_alternative<agentxx::agent::WireMessageQueueUpdate>(*qMsg2));
    }

    client1->close();
    sc->stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// ---------------------------------------------------------------------------
// 24. wire user_input 附件传输与超限拒绝
// ---------------------------------------------------------------------------

static asio::awaitable<void> test_remote_user_input_attachments() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId = "att-session";
    auto sc       = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );
    clientT->send(agentxx::agent::WireHello{"att-session", "", 0, ""});
    auto helloAck = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(helloAck.has_value());

    // 发送携带合法图片附件的 user_input
    agentxx::agent::WireUserInput input;
    input.sessionId = "att-session";
    input.text      = "请分析这张图";
    input.requestId = 88;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "diagram.png",
        .mimeType    = "image/png",
        .dataUrl
        = "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==",
        .sizeBytes = 68,
    });
    clientT->send(input);

    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        auto* ack = std::get_if<agentxx::agent::WireInputAck>(&*ackMsg);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_EQ(ack->requestId, uint64_t{88});
            XX_TEST_EXPECT_EQ(ack->status, std::string(agentxx::agent::InputStatus::Started));
        }
    }

    clientT->close();
    sc->stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

static asio::awaitable<void> test_remote_user_input_attachment_oversize() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId = "att-oversize-session";
    auto sc       = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );

    clientT->send(agentxx::agent::WireHello{"att-oversize-session", "", 0, ""});
    auto helloAck = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(helloAck.has_value());

    // 发送携带超大附件 (图片上限为 10MB，这里指定 15MB)
    agentxx::agent::WireUserInput input;
    input.sessionId = "att-oversize-session";
    input.text      = "超大文件";
    input.requestId = 99;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "too_large.png",
        .sizeBytes   = 15 * 1024 * 1024,
    });
    clientT->send(input);

    // 服务端应应答 rejected 且原因 = attachment_too_large
    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        auto* ack = std::get_if<agentxx::agent::WireInputAck>(&*ackMsg);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_EQ(ack->requestId, uint64_t{99});
            XX_TEST_EXPECT_EQ(ack->status, std::string(agentxx::agent::InputStatus::Rejected));
            XX_TEST_EXPECT_EQ(
                ack->reason,
                std::string(agentxx::agent::InputRejectReason::AttachmentTooLarge)
            );
            XX_TEST_EXPECT_FALSE(ack->detail.empty());
        }
    }

    // 同时也应收到 WireError
    auto errMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(errMsg.has_value());
    if (errMsg) {
        auto* err = std::get_if<agentxx::agent::WireError>(&*errMsg);
        XX_TEST_EXPECT_TRUE(err != nullptr);
        if (err) {
            XX_TEST_EXPECT_EQ(err->code, agentxx::agent::WireErrorCode::InvalidArgs);
            XX_TEST_EXPECT_FALSE(err->message.empty());
        }
    }

    clientT->close();
    sc->stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// 附件条数上限: 一次带 6 个附件 (上限 5) 应被拒绝, 不进入轮次
static asio::awaitable<void> test_remote_user_input_attachment_count_limit() {
    auto ex = co_await asio::this_coro::executor;

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    SessionServerAgentIO::Config cfg;
    cfg.sessionId = "att-count-session";
    auto sc       = std::make_shared<SessionServerAgentIO>(
        ex,
        std::weak_ptr<agentxx::agent::BaseAgent>{},
        cfg
    );
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );

    clientT->send(agentxx::agent::WireHello{"att-count-session", "", 0, ""});
    auto helloAck = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(helloAck.has_value());

    agentxx::agent::WireUserInput input;
    input.sessionId = "att-count-session";
    input.text      = "太多附件";
    input.requestId = 120;
    for (size_t i = 0; i < agentxx::agent::kMaxAttachmentsPerMessage + 1; ++i) {
        input.attachments.push_back(agentxx::agent::MediaAttachment{
            .type        = agentxx::agent::MediaType::Image,
            .displayName = fmt::format("img{}.png", i),
            .mimeType    = "image/png",
            .sizeBytes   = 1024,
        });
    }
    clientT->send(input);

    auto ackMsg = co_await clientT->recv();
    XX_TEST_EXPECT_TRUE(ackMsg.has_value());
    if (ackMsg) {
        auto* ack = std::get_if<agentxx::agent::WireInputAck>(&*ackMsg);
        XX_TEST_EXPECT_TRUE(ack != nullptr);
        if (ack) {
            XX_TEST_EXPECT_EQ(ack->requestId, uint64_t{120});
            XX_TEST_EXPECT_EQ(ack->status, std::string(agentxx::agent::InputStatus::Rejected));
            XX_TEST_EXPECT_EQ(
                ack->reason,
                std::string(agentxx::agent::InputRejectReason::TooManyAttachments)
            );
            XX_TEST_EXPECT_FALSE(ack->detail.empty());
        }
    }

    clientT->close();
    sc->stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

// 带附件的一轮对话: 附件必须拼接进 LLM 请求体 (mock LLM 断言请求内容)
static asio::awaitable<void> test_remote_user_input_attachment_to_llm() {
    auto ex = co_await asio::this_coro::executor;

    auto       sim            = startDaSimServer();
    const auto baseUrl        = "http://127.0.0.1:" + std::to_string(sim.port);
    g_da_sim_response_content = "attachment received";
    g_da_sim_tool_calls       = utilxx_base::Json::array();

    auto cfg             = std::make_shared<agentxx::agent::AgentConfig>();
    cfg->model.baseUrl   = baseUrl;
    cfg->model.apiKey    = "EMPTY";
    cfg->model.modelName = "att-model";
    // 图片输入能力: 客户端据此展示附件入口; 服务端拼接请求体不依赖本开关
    cfg->model.imageInput = true;
    auto agent            = std::make_shared<agentxx::agent::BaseAgent>(cfg);
    co_await agent->init();

    auto tp      = agentxx::agent::ChannelAgentIOTransport::makePair(ex, ex);
    auto clientT = std::move(tp.first);
    auto serverT = std::move(tp.second);

    agentxx::agent::SessionServerAgentIO::Config scCfg;
    scCfg.sessionId = "att-llm-session";
    auto sc         = std::make_shared<agentxx::agent::SessionServerAgentIO>(ex, agent, scCfg);
    sc->setTransport(std::shared_ptr<agentxx::agent::AgentIOTransportBase>(std::move(serverT)));

    clientT->send(agentxx::agent::WireMessage{
        agentxx::agent::WireHello{
                                  .sessionId = "att-llm-session",
                                  .token     = "",
                                  .lastSeq   = 0,
                                  .model     = "",
                                  .language  = "zh-cn",
                                  }
    });
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->runTransportLoop();
        }),
        asio::detached
    );
    asio::co_spawn(
        ex,
        keepAliveRun([sc]() -> asio::awaitable<void> {
            co_await sc->run();
        }),
        asio::detached
    );

    // 1x1 PNG (Base64): 走 dataUrl 直传, 服务端无需读文件
    const std::string dataUrl
        = "data:image/png;base64,"
          "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9"
          "awAAAABJRU5ErkJggg==";
    const int req0 = g_da_sim_request_count;

    agentxx::agent::WireUserInput input;
    input.sessionId = "att-llm-session";
    input.text      = "看一下这张图";
    input.requestId = 501;
    input.attachments.push_back(agentxx::agent::MediaAttachment{
        .type        = agentxx::agent::MediaType::Image,
        .displayName = "diagram.png",
        .mimeType    = "image/png",
        .dataUrl     = dataUrl,
        .sizeBytes   = 68,
    });
    clientT->send(input);

    // 握手后会先收到 HelloAck/统计/权限状态等下行消息, 这里只等 LLM 请求到达
    // (轮次真的开跑即证明输入被受理); 受理应答本身由附件用例单独覆盖
    bool sawRequest = false;
    for (int i = 0; i < 200; ++i) {
        if (g_da_sim_request_count > req0) {
            sawRequest = true;
            break;
        }
        co_await testSleep(ex, std::chrono::milliseconds{50});
    }
    XX_TEST_EXPECT_TRUE(sawRequest);
    if (sawRequest) {
        // 请求体里应出现带图片内容段的 user 消息: content 为数组,
        // 含 {type:"image_url", image_url:{url:<dataUrl>}} (见 provider_common.h)
        const auto& msgs  = g_da_sim_last_request["messages"];
        bool        found = false;
        if (msgs.is_array()) {
            for (const auto& m : msgs) {
                if (!m.contains("content") || !m["content"].is_array()) {
                    continue;
                }
                for (const auto& part : m["content"]) {
                    if (!part.is_object() || !part.contains("type")
                        || part["type"].get<std::string>() != "image_url") {
                        continue;
                    }
                    if (part.contains("image_url") && part["image_url"].is_object()
                        && part["image_url"].value("url", std::string{}) == dataUrl) {
                        found = true;
                    }
                    // 文本段与图片段同一条消息 (文本不丢)
                    XX_TEST_EXPECT_TRUE(m["content"].size() >= 2);
                    XX_TEST_EXPECT_EQ(
                        m["content"][0].value("type", std::string{}),
                        std::string("text")
                    );
                }
            }
        }
        XX_TEST_EXPECT_TRUE(found);
    }

    clientT->close();
    sc->stop();
    co_await testSleep(ex, std::chrono::milliseconds{50});
    co_return;
}

asio::awaitable<TestResult> run_remote_agent_tests() {
    std::cout << "  [remote] protocol roundtrip..." << std::endl;
    co_await test_remote_protocol_roundtrip();

    std::cout << "  [remote] transport loopback..." << std::endl;
    co_await test_remote_transport_loopback();

    std::cout << "  [remote] client handshake..." << std::endl;
    co_await test_remote_client_handshake();

    std::cout << "  [remote] session controller replay..." << std::endl;
    co_await test_session_controller_replay();

    std::cout << "  [remote] session controller replay fallback..." << std::endl;
    co_await test_session_controller_replay_fallback();

    std::cout << "  [remote] session controller seq regression fallback..." << std::endl;
    co_await test_session_controller_seq_regression_fallback();

    std::cout << "  [remote] session controller interrupt timeout..." << std::endl;
    co_await test_session_controller_interrupt_timeout();

    std::cout << "  [remote] session controller grace period..." << std::endl;
    co_await test_session_controller_grace();

    std::cout << "  [remote] session controller disconnect keeps running..." << std::endl;
    co_await test_session_controller_disconnect_keeps_running();

    std::cout << "  [remote] session scope validation..." << std::endl;
    co_await test_session_scope_validation();

    std::cout << "  [remote] client auto-reconnect..." << std::endl;
    co_await test_remote_client_reconnect();

    std::cout << "  [remote] channel transport loopback..." << std::endl;
    co_await test_channel_transport_loopback();

    std::cout << "  [remote] run transport loop replace transport..." << std::endl;
    co_await test_run_transport_loop_replace_transport();

    std::cout << "  [remote] client context stats..." << std::endl;
    co_await test_remote_client_context_stats();

    std::cout << "  [remote] channel client integration..." << std::endl;
    co_await test_channel_client_integration();

    std::cout << "  [remote] echo multi-turn..." << std::endl;
    co_await test_remote_echo();

    std::cout << "  [remote] concurrent writes..." << std::endl;
    co_await test_remote_concurrent_writes();

    std::cout << "  [remote] multi reconnect..." << std::endl;
    co_await test_remote_multi_reconnect();

    std::cout << "  [remote] cancel..." << std::endl;
    co_await test_remote_cancel();

    std::cout << "  [remote] reconnect sync..." << std::endl;
    co_await test_remote_reconnect_sync();
    co_await test_remote_reconnect_sync_watermark();

    std::cout << "  [remote] auth timeout..." << std::endl;
    co_await test_remote_auth_timeout();

    std::cout << "  [remote] auth rejected..." << std::endl;
    co_await test_remote_auth_rejected();

    std::cout << "  [remote] session controller switch session..." << std::endl;
    co_await test_session_controller_switch_session();

    std::cout << "  [remote] model info before init..." << std::endl;
    co_await test_model_info_before_init();

    std::cout << "  [remote] session switch defers target requests..." << std::endl;
    co_await test_session_switch_defers_target_requests();

    std::cout << "  [remote] model switch with next input..." << std::endl;
    co_await test_model_switch_with_next_input();

    std::cout << "  [remote] session controller message queue..." << std::endl;
    co_await test_session_controller_message_queue();

    std::cout << "  [remote] session controller queue resume after abort..." << std::endl;
    co_await test_session_controller_queue_resume_after_abort();

    std::cout << "  [remote] session controller one to many..." << std::endl;
    co_await test_session_controller_one_to_many();

    std::cout << "  [remote] agent server multi client..." << std::endl;
    co_await test_agent_server_multi_client();

    std::cout << "  [remote] view messages pagination..." << std::endl;
    co_await test_view_messages_pagination();

    std::cout << "  [remote] view paging with session store..." << std::endl;
    co_await test_view_paging_with_store();

    std::cout << "  [remote] wire pagination roundtrip..." << std::endl;
    co_await test_wire_pagination_roundtrip();

    std::cout << "  [remote] add model config via wire..." << std::endl;
    co_await test_add_model_config_via_wire();

    std::cout << "  [remote] session controller multi client sync..." << std::endl;
    co_await test_session_controller_multi_client_sync();

    std::cout << "  [remote] user input attachments..." << std::endl;
    co_await test_remote_user_input_attachments();

    std::cout << "  [remote] user input attachment oversize..." << std::endl;
    co_await test_remote_user_input_attachment_oversize();

    std::cout << "  [remote] user input attachment count limit..." << std::endl;
    co_await test_remote_user_input_attachment_count_limit();

    std::cout << "  [remote] user input attachment to llm..." << std::endl;
    co_await test_remote_user_input_attachment_to_llm();

    co_return TestResult{g_remote_passed, g_remote_failed};
}

} // namespace test
} // namespace agentxx
