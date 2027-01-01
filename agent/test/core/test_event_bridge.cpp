#include "agentxx-test/core/test_event_bridge.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/context.h"
#include "agentxx/agent/io/session_io.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/agent/stream/event_bridge.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/summarization.h"
#include "agentxx/plugin/tool_registry.h"
#include "agentxx/protocol/provider_common.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/use_awaitable.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <iostream>
#include <memory>
#include <string>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_eb_passed = 0;
int g_eb_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_eb_passed
#define XX_TEST_FAILED g_eb_failed

namespace agentxx {
namespace test {

namespace {
/// 类型简称 (本文件大量断言增量类型与消息角色)
using DT = agentxx::agent::WireDelta::Type;
using VM = agentxx::agent::ViewMessage;
} // namespace

/// 测试用 IO: 覆写 publish 记录收到的 delta (等价于 server 端点缓冲行为)
class TestEbIO : public agentxx::agent::SessionIO {
public:

    std::vector<agentxx::agent::WireDelta>        deltas;
    std::vector<agentxx::agent::WireContextStats> stats;

    bool publish(agentxx::agent::WireMessage msg) override {
        if (auto* d = std::get_if<agentxx::agent::WireDelta>(&msg)) {
            deltas.push_back(*d);
        } else if (auto* s = std::get_if<agentxx::agent::WireContextStats>(&msg)) {
            stats.push_back(*s);
        }
        return true;
    }

    asio::awaitable<utilxx_base::Json>
        requestInterrupt(std::string_view, std::string_view, std::string_view, std::string_view)
            override {
        co_return agentxx::middleware::makeInterruptResult(utilxx_base::Json::object());
    }
};

/// 构造一个完整的 EventBridge (含 bus/session/io)
static std::shared_ptr<agentxx::events::EventBridge> makeTestBridge(
    std::shared_ptr<agentxx::agent::AgentContext> agentContext,
    std::shared_ptr<agentxx::agent::Session>      session,
    std::shared_ptr<TestEbIO>                     io,
    neograph::graph::GraphStreamCallback          origCb = nullptr
) {
    // 与产品一致: 会话的 io 与 EventBridge 的 io 是同一个，展示增量经 session->io 发出
    if (io) {
        session->io = io;
    }
    return std::make_shared<agentxx::events::EventBridge>(
        "testAgent",
        "thread_42",
        agentContext,
        session,
        io,
        std::move(origCb)
    );
}

/// 验证 EventBridge 把 GraphEvent::LLM_TOKEN 翻译成 EventModelToken 发布到 bus,
/// 同时保留原始 callback 的转发行为
asio::awaitable<void> test_eventbridge_token() {
    auto agentConfig          = std::make_shared<agentxx::agent::AgentConfig>();
    auto agentContext         = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->agentConfig = agentConfig;
    agentContext->bus
        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();
    session->io  = io; // 有对端才建直播槽并产出流式增量

    // 订阅 ModelToken 事件
    std::atomic<int> tokenEventCount{0};
    std::string      lastToken;
    std::string      lastAgentName;
    std::string      lastThreadId;
    agentContext->bus->get<agentxx::events::EventModelToken>(agentxx::events::Topic::ModelToken)
        .subscribe([&](const agentxx::events::EventModelToken& e) -> asio::awaitable<void> {
            tokenEventCount++;
            lastToken     = e.token;
            lastAgentName = e.agentName;
            lastThreadId  = e.sessionId;
            co_return;
        });

    // 原始 callback 计数 (验证 passthrough)
    std::atomic<int>                     origCbCount{0};
    neograph::graph::GraphStreamCallback origCb = [&](const neograph::graph::GraphEvent& event) {
        if (event.type == neograph::graph::GraphEvent::Type::LLM_TOKEN) {
            origCbCount++;
        }
    };

    auto bridge   = makeTestBridge(agentContext, session, io, origCb);
    auto bridgeCb = bridge->makeCallback();

    // 触发 LLM_TOKEN 事件
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{"Hello"})
    });

    // fire-and-forget co_spawn 异步发布; 让出一次让协程跑完
    auto timer
        = asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds(10));
    co_await timer.async_wait(asio::use_awaitable);

    XX_TEST_EXPECT_EQ(origCbCount.load(), 1);
    XX_TEST_EXPECT_EQ(tokenEventCount.load(), 1);
    XX_TEST_EXPECT_EQ(lastToken, std::string{"Hello"});
    XX_TEST_EXPECT_EQ(lastAgentName, std::string{"testAgent"});
    XX_TEST_EXPECT_EQ(lastThreadId, std::string{"thread_42"});

    // 再触发一次, 验证多次
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{" World"})
    });
    co_await asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds(10))
        .async_wait(asio::use_awaitable);
    XX_TEST_EXPECT_EQ(origCbCount.load(), 2);
    XX_TEST_EXPECT_EQ(tokenEventCount.load(), 2);
    XX_TEST_EXPECT_EQ(lastToken, std::string{" World"});

    // 同时应产出 stream_begin + text_token 增量, 且 seq 会话级单调递增
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{3});
    if (io->deltas.size() == 3) {
        XX_TEST_EXPECT_TRUE(io->deltas[0].type == DT::StreamBegin);
        XX_TEST_EXPECT_TRUE(io->deltas[0].streamRole == VM::Role::Assistant);
        XX_TEST_EXPECT_FALSE(io->deltas[0].msgId.empty());
        XX_TEST_EXPECT_EQ(io->deltas[0].seq, uint64_t{1});
        XX_TEST_EXPECT_TRUE(io->deltas[1].type == DT::TextToken);
        XX_TEST_EXPECT_EQ(io->deltas[1].msgId, io->deltas[0].msgId);
        XX_TEST_EXPECT_EQ(io->deltas[1].seq, uint64_t{2});
        XX_TEST_EXPECT_EQ(io->deltas[1].text, std::string{"Hello"});
        XX_TEST_EXPECT_TRUE(io->deltas[2].type == DT::TextToken);
        XX_TEST_EXPECT_EQ(io->deltas[2].seq, uint64_t{3});
        XX_TEST_EXPECT_EQ(io->deltas[2].text, std::string{" World"});
    }

    co_return;
}

/// 验证 bus 为空时, EventBridge 仍转发原始 callback 并产出 WireDelta
asio::awaitable<void> test_eventbridge_nullbus_passthrough() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    // 不设置 bus (bus == nullptr)
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();
    session->io  = io;

    std::atomic<int>                     origCbCount{0};
    neograph::graph::GraphStreamCallback origCb = [&](const neograph::graph::GraphEvent& event) {
        if (event.type == neograph::graph::GraphEvent::Type::LLM_TOKEN) {
            origCbCount++;
        }
    };

    auto bridge   = makeTestBridge(agentContext, session, io, origCb);
    auto bridgeCb = bridge->makeCallback();
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{"x"})
    });
    XX_TEST_EXPECT_EQ(origCbCount.load(), 1);
    // 无 bus 时 WireDelta 翻译仍正常 (stream_begin + text_token)
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{2});

    co_return;
}

/// 验证 ERROR 事件发布
asio::awaitable<void> test_eventbridge_error() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->bus
        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();

    std::atomic<int> errCount{0};
    std::string      lastMsg;
    std::string      lastWhere;
    agentContext->bus->get<agentxx::events::EventError>(agentxx::events::Topic::Error)
        .subscribe([&](const agentxx::events::EventError& e) -> asio::awaitable<void> {
            errCount++;
            lastMsg   = e.message;
            lastWhere = e.where;
            co_return;
        });

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::ERROR,
        "tool_x",
        neograph::json(std::string{"boom"})
    });

    co_await asio::steady_timer(co_await asio::this_coro::executor, std::chrono::milliseconds(10))
        .async_wait(asio::use_awaitable);
    XX_TEST_EXPECT_EQ(errCount.load(), 1);
    XX_TEST_EXPECT_EQ(lastMsg, std::string{"boom"});
    XX_TEST_EXPECT_EQ(lastWhere, std::string{"tool_x"});
    // ERROR 不产出 WireDelta
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{0});

    co_return;
}

/// 验证 message_tip 通道: 服务端写入一条 Role::Tip 展示行, 再以 insert_message
/// 下发 (tipType 映射提示级别; 行默认折叠)
asio::awaitable<void> test_eventbridge_message_tip() {
    using VM = agentxx::agent::ViewMessage;
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    auto session      = std::make_shared<agentxx::agent::Session>();
    auto io           = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    // warning 级别
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "message_tip"},
                       {"value",
             neograph::json{
                 {"tipType", "warning"},
                 {"text", "LLM API 请求失败，6 秒后自动重试 (2/5)"},
             }},
                       }
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{1});
    if (!io->deltas.empty()) {
        const auto& d = io->deltas[0];
        XX_TEST_EXPECT_TRUE(d.type == agentxx::agent::WireDelta::Type::InsertMessage);
        XX_TEST_EXPECT_TRUE(d.message != nullptr);
        if (d.message) {
            XX_TEST_EXPECT_TRUE(d.message->role == VM::Role::Tip);
            XX_TEST_EXPECT_TRUE(!d.message->id.empty());
            XX_TEST_EXPECT_TRUE(d.message->collapsed);
            XX_TEST_EXPECT_EQ(
                d.message->text,
                std::string{"LLM API 请求失败，6 秒后自动重试 (2/5)"}
            );
            XX_TEST_EXPECT_TRUE(d.message->tip.has_value());
            if (d.message->tip) {
                XX_TEST_EXPECT_TRUE(d.message->tip->tipLevel == VM::TipLevel::Warning);
            }
        }
    }
    // 提示行进了会话展示历史 (重连/重放看到同一行)
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{1});
    if (!session->viewWindow().empty()) {
        XX_TEST_EXPECT_TRUE(session->viewWindow()[0].role == VM::Role::Tip);
    }

    // error 级别
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "message_tip"},
                       {"value",
             neograph::json{
                 {"tipType", "error"},
                 {"text", "boom"},
             }},
                       }
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{2});
    if (io->deltas.size() >= 2) {
        const auto& d = io->deltas[1];
        XX_TEST_EXPECT_TRUE(d.type == agentxx::agent::WireDelta::Type::InsertMessage);
        if (d.message && d.message->tip) {
            XX_TEST_EXPECT_TRUE(d.message->tip->tipLevel == VM::TipLevel::Error);
        }
        XX_TEST_EXPECT_EQ(d.message ? d.message->text : std::string{}, std::string{"boom"});
    }
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});

    // 默认 info 级别
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "message_tip"},
                       {"value", neograph::json{{"text", "hello"}}},
                       }
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{3});
    if (io->deltas.size() >= 3) {
        const auto& d = io->deltas[2];
        XX_TEST_EXPECT_TRUE(d.type == agentxx::agent::WireDelta::Type::InsertMessage);
        if (d.message && d.message->tip) {
            XX_TEST_EXPECT_TRUE(d.message->tip->tipLevel == VM::TipLevel::Info);
        }
    }
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{3});

    co_return;
}

/// 验证 CHANNEL_WRITE messages: assistant(tool_calls) -> 工具行 insert_message + 历史追加
asio::awaitable<void> test_eventbridge_channel_write_messages() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    auto session      = std::make_shared<agentxx::agent::Session>();
    auto io           = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    auto msgJson = neograph::json{
        {"role",       "assistant"},
        {"content",    ""         },
        {"tool_calls",
         neograph::json::array({
             neograph::json{
                 {"id", "call_1"},
                 {"name", "bash"},
                 {"arguments", "{\"cmd\":\"ls\"}"},
             },
         })                       },
    };
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value", neograph::json::array({msgJson})},
                       }
    });

    // 工具行就是普通历史行: 整条 insert_message (未完成状态)
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{1});
    if (!io->deltas.empty()) {
        const auto& d = io->deltas[0];
        XX_TEST_EXPECT_TRUE(d.type == DT::InsertMessage);
        if (d.message) {
            XX_TEST_EXPECT_TRUE(d.message->role == VM::Role::Tool);
            XX_TEST_EXPECT_EQ(d.message->text, std::string{"{\"cmd\":\"ls\"}"});
            XX_TEST_EXPECT_TRUE(d.message->tool.has_value());
            if (d.message->tool) {
                XX_TEST_EXPECT_EQ(d.message->tool->toolName, std::string{"bash"});
                XX_TEST_EXPECT_EQ(d.message->tool->toolCallId, std::string{"call_1"});
                XX_TEST_EXPECT_FALSE(d.message->tool->toolFinished);
            }
        }
    }
    // 历史已追加
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{1});

    co_return;
}

/// 验证工具行的参数文本按工具 schema 自愈: 与执行前的自动参数修正同一份实现,
/// 没登记 schema / 参数不是对象的工具保持原文
/// - 背景: 特化渲染器靠展示行里的参数文本推导摘要, 不能各自再写类型兼容
///   (如 file_patterns 传成单字符串时渲染器应当直接看到数组)
asio::awaitable<void> test_eventbridge_tool_args_normalize() {
    auto agentContext          = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->toolRegistry = std::make_shared<agentxx::plugin::ToolRegistry>();
    // 静态工具登记: file_patterns 是字符串数组, max_files 是整数
    agentContext->toolRegistry->setStaticToolSchemas({
        {"grep",
         utilxx_base::Json{
             {"type", "object"},
             {"properties",
              utilxx_base::Json{
                  {"file_patterns",
                   utilxx_base::Json{
                       {"type", "array"},
                       {"items", utilxx_base::Json{{"type", "string"}}},
                   }},
                  {"max_files", utilxx_base::Json{{"type", "integer"}}},
              }},
         }},
    });
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    auto msgJson = neograph::json{
        {"role",       "assistant"},
        {"content",    ""         },
        {"tool_calls",
         neograph::json::array({
             neograph::json{
                 {"id", "call_grep"},
                 {"name", "grep"},
                 {"arguments", "{\"file_patterns\":\"*.cpp\",\"max_files\":\"5\"}"},
             },
             neograph::json{
                 {"id", "call_unknown"},
                 {"name", "no_schema_tool"},
                 {"arguments", "{\"file_patterns\":\"*.cpp\"}"},
             },
         })                       },
    };
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value", neograph::json::array({msgJson})},
                       }
    });

    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{2});
    if (io->deltas.size() == 2) {
        const auto& normalized = io->deltas[0];
        XX_TEST_EXPECT_TRUE(normalized.type == DT::InsertMessage);
        if (normalized.message) {
            // 单字符串包成数组 / 字符串整数转数值 (与执行前收到的参数一致)
            XX_TEST_EXPECT_EQ(
                normalized.message->text,
                std::string{"{\"file_patterns\":[\"*.cpp\"],\"max_files\":5}"}
            );
        }
        // 没登记 schema 的工具: 原文不动
        const auto& untouched = io->deltas[1];
        if (untouched.message) {
            XX_TEST_EXPECT_EQ(
                untouched.message->text,
                std::string{"{\"file_patterns\":\"*.cpp\"}"}
            );
        }
    }
    // 历史里存的也是自愈后的参数 (客户端/history 回放都按它渲染)
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
    if (session->viewWindow().size() == 2) {
        XX_TEST_EXPECT_EQ(
            session->viewWindow()[0].text,
            std::string{"{\"file_patterns\":[\"*.cpp\"],\"max_files\":5}"}
        );
    }

    co_return;
}

/// 回归: assistant 消息携带 reasoning_content 时必须展开为 Think 历史消息,
/// 否则 viewMessages 不保存 Think, 重启恢复会话后 Think 丢失
/// - 含 tool_calls 的消息 (thinking 模型 + 工具调用的常见形态) 同样要展开:
///   修复前该分支只展开 Tool 消息, Think 从未进入 viewMessages/持久化
/// - 纯文本 assistant (无 tool_calls) 也应展开: Think 在前, Assistant 在后
asio::awaitable<void> test_eventbridge_channel_write_thinking() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    auto session      = std::make_shared<agentxx::agent::Session>();
    auto io           = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    // ---- 1. assistant 含 reasoning_content + tool_calls ----
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value",
             neograph::json::array({
                 neograph::json{
                     {"role", "assistant"},
                     {"content", ""},
                     {"reasoning_content", "need to list files first"},
                     {"tool_calls",
                      neograph::json::array({
                          neograph::json{
                              {"id", "call_1"},
                              {"name", "bash"},
                              {"arguments", "{\"cmd\":\"ls\"}"},
                          },
                      })},
                 },
             })},
                       }
    });
    // Think 在前, Tool 在后
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
    if (session->viewWindow().size() == 2) {
        const auto& thinking = session->viewWindow()[0];
        XX_TEST_EXPECT_TRUE(thinking.role == agentxx::agent::ViewMessage::Role::Think);
        XX_TEST_EXPECT_EQ(thinking.text, std::string{"need to list files first"});
        XX_TEST_EXPECT_TRUE(thinking.collapsed);
        XX_TEST_EXPECT_FALSE(thinking.id.empty()); // 已分配 id (可持久化定位)

        const auto& tool = session->viewWindow()[1];
        XX_TEST_EXPECT_TRUE(tool.role == agentxx::agent::ViewMessage::Role::Tool);
        if (tool.tool) {
            XX_TEST_EXPECT_EQ(tool.tool->toolCallId, std::string{"call_1"});
        }
    }

    // ---- 2. 纯文本 assistant 含 reasoning_content (无 tool_calls) ----
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value",
             neograph::json::array({
                 neograph::json{
                     {"role", "assistant"},
                     {"content", "done"},
                     {"reasoning_content", "reasoned here"},
                 },
             })},
                       }
    });
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{4});
    if (session->viewWindow().size() == 4) {
        const auto& thinking2 = session->viewWindow()[2];
        XX_TEST_EXPECT_TRUE(thinking2.role == agentxx::agent::ViewMessage::Role::Think);
        XX_TEST_EXPECT_EQ(thinking2.text, std::string{"reasoned here"});
        XX_TEST_EXPECT_TRUE(thinking2.collapsed);
        const auto& assistant = session->viewWindow()[3];
        XX_TEST_EXPECT_TRUE(assistant.role == agentxx::agent::ViewMessage::Role::Assistant);
        XX_TEST_EXPECT_EQ(assistant.text, std::string{"done"});
    }

    // ---- 3. 无 reasoning_content: 不产生 Think (空内容不应生成空消息) ----
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value",
             neograph::json::array({
                 neograph::json{
                     {"role", "assistant"},
                     {"content", "plain"},
                 },
             })},
                       }
    });
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{5});
    if (session->viewWindow().size() == 5) {
        XX_TEST_EXPECT_TRUE(
            session->viewWindow()[4].role == agentxx::agent::ViewMessage::Role::Assistant
        );
    }

    // ---- 4. 加密 thinking (reasoning_content 为空, extra 含 responses_reasoning_items 与
    // reasoning_tokens) ----
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value",
             neograph::json::array({
                 neograph::json{
                     {"role", "assistant"},
                     {"content", "answer"},
                     {"reasoning_content", ""},
                     {"extra",
                      neograph::json{
                          {"reasoning_tokens", 854},
                          {"responses_reasoning_items",
                           neograph::json::array({
                               neograph::
                                   json{{"type", "reasoning"}, {"encrypted_content", "enc_data"}},
                           })},
                      }},
                 },
             })},
                       }
    });
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{7});
    if (session->viewWindow().size() == 7) {
        const auto& encThink = session->viewWindow()[5];
        XX_TEST_EXPECT_TRUE(encThink.role == agentxx::agent::ViewMessage::Role::Think);
        XX_TEST_EXPECT_TRUE(encThink.text.empty()); // 保持空内容
        XX_TEST_EXPECT_TRUE(encThink.think.has_value());
        if (encThink.think) {
            XX_TEST_EXPECT_EQ(encThink.think->reasoningTokens, 854);
            XX_TEST_EXPECT_TRUE(encThink.think->isEncrypted);
        }
        const auto& assistant = session->viewWindow()[6];
        XX_TEST_EXPECT_TRUE(assistant.role == agentxx::agent::ViewMessage::Role::Assistant);
        XX_TEST_EXPECT_EQ(assistant.text, std::string{"answer"});
    }

    // ---- 5. 思考内容只有空白/零宽占位符: 不生成空的 Think 消息 ----
    // 这种消息渲染出来只剩一个 `[思考]` 头部行, 看上去就是一条空消息,
    // 而且它不追加尾部空行, 会和后面的消息贴在一起 (实况与会话重拉历史两种情况
    // 原先不一致, 现在写入侧就不生成)
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::CHANNEL_WRITE,
        "llm",
        neograph::json{
                       {"channel", "messages"},
                       {"value",
             neograph::json::array({
                 neograph::json{
                     {"role", "assistant"},
                     {"content", "after blank think"},
                     {"reasoning_content", "\xE2\x80\x8B \n"},
                 },
             })},
                       }
    });
    XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{8});
    if (session->viewWindow().size() == 8) {
        XX_TEST_EXPECT_TRUE(
            session->viewWindow()[7].role == agentxx::agent::ViewMessage::Role::Assistant
        );
        XX_TEST_EXPECT_EQ(session->viewWindow()[7].text, std::string{"after blank think"});
    }

    co_return;
}

/// 验证 NODE_START/NODE_END -> NodeStart/NodeEnd delta
asio::awaitable<void> test_eventbridge_node_delta() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    auto session      = std::make_shared<agentxx::agent::Session>();
    auto io           = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_START,
        "llm",
        neograph::json::object()
    });
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_END,
        "llm",
        neograph::json::object()
    });

    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{2});
    if (io->deltas.size() == 2) {
        XX_TEST_EXPECT_TRUE(io->deltas[0].type == agentxx::agent::WireDelta::Type::NodeStart);
        XX_TEST_EXPECT_EQ(io->deltas[0].nodeName, std::string{"llm"});
        XX_TEST_EXPECT_TRUE(io->deltas[1].type == agentxx::agent::WireDelta::Type::NodeEnd);
        XX_TEST_EXPECT_EQ(io->deltas[1].nodeName, std::string{"llm"});
    }

    co_return;
}

/// 验证 ModelCall 流式期间 tps 统计:
/// - 从首个 token (节点开始后) 计时, 每 [tpsPushIntervalSec_] 秒推送一次平均速度
/// - 默认间隔 1 秒 (流式 token 到达 1 秒后界面即可显示 tps)
/// - 间隔未到不推送; 新流 (NODE_START 后) 重新计时
/// - 速度写入会话统计 (`ContextStats::tps`): 其它统计推送也带它, 且窗口空时不清零
/// - token 估算复用 EventBus 上注册的 TokenCount 服务
asio::awaitable<void> test_eventbridge_tps() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->bus
        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    // 注入 summarization 中间件: countTokens 应复用它的 token 计算方式
    auto summarizationMiddleware
        = std::make_shared<agentxx::middleware::SummarizationMiddlewareHandle>(agentContext);
    summarizationMiddleware->registerOnBus(agentContext->bus);
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();

    // 会话累计用量 (界面显示已消耗/输入/输出/缓存 token): 应随每次统计推送一并下发
    session->contextStats->usage.promptTokens       = 800;
    session->contextStats->usage.completionTokens   = 200;
    session->contextStats->usage.totalTokens        = 1000;
    session->contextStats->usage.cachedPromptTokens = 600;

    auto bridge = makeTestBridge(agentContext, session, io);
    // 默认推送间隔 = 1 秒 (界面在流式开始 1 秒后显示速度), 测试中不改动默认值
    XX_TEST_EXPECT_EQ(bridge->tpsPushInterval(), 1.0);
    auto bridgeCb = bridge->makeCallback();
    auto executor = co_await asio::this_coro::executor;

    // 节点开始: 重置 chunk 类型标记, 后续首个 token 作为新流计时起点
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_START,
        "llm",
        neograph::json::object()
    });

    // 首个 token: 流开始计时; 默认 1 秒间隔未到 → 不推送 (界面此时还没有速度可显示)
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{"Hello"})
    });
    XX_TEST_EXPECT_EQ(io->stats.size(), size_t{0});

    // 等待超过默认间隔 (1 秒) 后继续发 token → 触发推送, 即"流式 token 到达 1 秒后
    // 界面就能看到生成速度"
    co_await asio::steady_timer(executor, std::chrono::milliseconds(1050))
        .async_wait(asio::use_awaitable);
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{" World"})
    });
    XX_TEST_EXPECT_EQ(io->stats.size(), size_t{1});
    if (io->stats.size() == 1) {
        // "Hello World" ≈ 11 个 ascii 字符 / 4 ≈ 2.75 token, 窗口约 1.05 秒 → tps 约 2.6
        XX_TEST_EXPECT_TRUE(io->stats[0].tps > 0.0);
        // 上下文统计字段原样转发 (默认 0)
        XX_TEST_EXPECT_EQ(io->stats[0].contextTokens, uint64_t{0});
        // 会话累计用量随同一条消息下发 (界面显示已消耗/输入/输出/缓存 token)
        XX_TEST_EXPECT_EQ(io->stats[0].promptTokens, uint64_t{800});
        XX_TEST_EXPECT_EQ(io->stats[0].completionTokens, uint64_t{200});
        XX_TEST_EXPECT_EQ(io->stats[0].totalTokens, uint64_t{1000});
        XX_TEST_EXPECT_EQ(io->stats[0].cachedPromptTokens, uint64_t{600});
    }
    // 速度同时写进会话统计: 之后其它统计推送 (后台任务每秒刷新/工具结果/压缩完成)
    // 也会带上这份值, 状态栏不会因为夹在中间的推送回到 0
    const double firstTps = session->contextStats->tps;
    XX_TEST_EXPECT_TRUE(firstTps > 0.0);

    // 再一个推送间隔, 只发一个空 token (窗口内没有新 token): 保留上一次的速度
    co_await asio::steady_timer(executor, std::chrono::milliseconds(1050))
        .async_wait(asio::use_awaitable);
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{})
    });
    XX_TEST_EXPECT_EQ(io->stats.size(), size_t{2});
    XX_TEST_EXPECT_EQ(session->contextStats->tps, firstTps);
    if (io->stats.size() == 2) {
        XX_TEST_EXPECT_EQ(io->stats[1].tps, firstTps);
    }

    // 节点结束 = 模型调用流结束: 速度清零并补推一次统计 (界面随即隐藏),
    // 下一轮重新计时
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_END,
        "llm",
        neograph::json::object()
    });
    XX_TEST_EXPECT_EQ(session->contextStats->tps, 0.0);
    XX_TEST_EXPECT_EQ(io->stats.size(), size_t{3});
    if (io->stats.size() == 3) {
        XX_TEST_EXPECT_EQ(io->stats[2].tps, 0.0);
    }

    // 新流 (NODE_START) 重新计时: 间隔从新流首个 token 起算, 立即发 token 不推送
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_START,
        "llm",
        neograph::json::object()
    });
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{"new stream"})
    });
    // 上一次推送时间戳已按新流重置: nowSec 重新从 0 起算, 未到 1 秒不推送
    XX_TEST_EXPECT_EQ(io->stats.size(), size_t{3});

    co_return;
}

/// 验证轮级 tps 统计 (TurnStart/TurnEnd 使用):
/// - 未开始轮次时 takeTurnTps 返回 0
/// - handleTurnStart 重置轮级统计
/// - 一轮内多个 ModelCall 流 (NODE_START → token → NODE_END) 的累计 token /
///   累计流式耗时在 takeTurnTps 时结算为平均速度; 空流 (无 token) 不计入
/// - takeTurnTps 取走后重置, 再次调用返回 0
/// - 新轮次无 LLM 输出直接结束 → 0
asio::awaitable<void> test_eventbridge_turn_tps() {
    auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->bus
        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    auto summarizationMiddleware
        = std::make_shared<agentxx::middleware::SummarizationMiddlewareHandle>(agentContext);
    summarizationMiddleware->registerOnBus(agentContext->bus);
    auto session = std::make_shared<agentxx::agent::Session>();
    auto io      = std::make_shared<TestEbIO>();

    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();
    auto executor = co_await asio::this_coro::executor;

    // 初始状态: 未开始轮次时取平均应为 0
    XX_TEST_EXPECT_EQ(bridge->takeTurnTps(), 0.0);

    // 轮次开始: 重置统计
    bridge->handleTurnStart();

    // 第一个 ModelCall 流: 开始 → 发 token → 等待一小段 → 发 token → 结束 (结算)
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_START,
        "llm",
        neograph::json::object()
    });
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{"Hello"})
    });
    co_await asio::steady_timer(executor, std::chrono::milliseconds(50))
        .async_wait(asio::use_awaitable);
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::LLM_TOKEN,
        "llm",
        neograph::json(std::string{" World"})
    });
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_END,
        "llm",
        neograph::json::object()
    });

    // 第二个 ModelCall 流: 空流 (无 token) → 不结算, 不影响轮级统计
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_START,
        "llm",
        neograph::json::object()
    });
    bridgeCb(neograph::graph::GraphEvent{
        neograph::graph::GraphEvent::Type::NODE_END,
        "llm",
        neograph::json::object()
    });

    // 轮次结束: 取走平均速度
    // "Hello World" ≈ 11 个 ascii 字符 / 4 ≈ 2.75 token, 流式耗时约 50ms → tps > 0
    const double tps = bridge->takeTurnTps();
    XX_TEST_EXPECT_TRUE(tps > 0.0);

    // 取走后已重置: 再次调用返回 0
    XX_TEST_EXPECT_EQ(bridge->takeTurnTps(), 0.0);

    // 新轮次: 无 LLM 输出直接结束 → 0
    bridge->handleTurnStart();
    XX_TEST_EXPECT_EQ(bridge->takeTurnTps(), 0.0);

    co_return;
}

/// 验证思考/正文分段与定稿 (直播槽 -> 正式行):
/// - 一段一行: 思考 -> 正文是一次段切换, 上一段先定稿成行 (insert_message) 再开新段
/// - 段内 token 只带文本; 耗时在定稿时写进行 (durationMs), 协议不再有"结算包"增量
/// - 思考后直接 tool_calls (无正文): 思考段在 CHANNEL_WRITE 时定稿
/// - 纯思考流 (无正文无工具): 思考段在 NodeEnd 前定稿
/// - 纯正文流: 只有正文行
/// - CHANNEL_WRITE 的定稿文本与已有段一致时不额外发整条覆盖 (幂等)
asio::awaitable<void> test_eventbridge_think_duration() {
    auto makeChunk = [](int type, std::string data) {
        return neograph::json{
            {"type", type           },
            {"data", std::move(data)}
        };
    };
    using ET = neograph::graph::GraphEvent::Type;
    using DT = agentxx::agent::WireDelta::Type;
    using VM = agentxx::agent::ViewMessage;

    auto sleepMs = [](int ms) -> asio::awaitable<void> {
        co_await asio::steady_timer(
            co_await asio::this_coro::executor,
            std::chrono::milliseconds(ms)
        )
            .async_wait(asio::use_awaitable);
    };

    // ---- 流程 1: think -> 正文: 切段时思考行定稿, 节点结束时正文行定稿 ----
    {
        auto agentContext         = std::make_shared<agentxx::agent::AgentContext>();
        agentContext->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
        auto session              = std::make_shared<agentxx::agent::Session>();
        auto io                   = std::make_shared<TestEbIO>();
        session->io               = io;
        auto bridge               = makeTestBridge(agentContext, session, io);
        auto bridgeCb             = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "a")
        });
        co_await sleepMs(60);
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "b")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "x")
        });

        // NodeStart, StreamBegin(Think), Think(a), Think(b),
        // InsertMessage(思考行), StreamBegin(Assistant), Text(x)
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{7});
        if (io->deltas.size() == 7) {
            XX_TEST_EXPECT_TRUE(io->deltas[1].type == DT::StreamBegin);
            XX_TEST_EXPECT_TRUE(io->deltas[1].streamRole == VM::Role::Think);
            const auto thinkId = io->deltas[1].msgId;
            XX_TEST_EXPECT_FALSE(thinkId.empty());
            XX_TEST_EXPECT_TRUE(io->deltas[2].type == DT::ThinkToken);
            XX_TEST_EXPECT_EQ(io->deltas[2].msgId, thinkId);
            XX_TEST_EXPECT_EQ(io->deltas[2].text, std::string{"a"});
            // 流式 token 不带耗时 (耗时在定稿行上)
            XX_TEST_EXPECT_EQ(io->deltas[2].durationMs, int64_t{0});
            XX_TEST_EXPECT_EQ(io->deltas[3].durationMs, int64_t{0});
            // 定稿行: 全文 + 段耗时 (>= 50ms) + 沿用流式段的 id
            XX_TEST_EXPECT_TRUE(io->deltas[4].type == DT::InsertMessage);
            if (io->deltas[4].message) {
                XX_TEST_EXPECT_TRUE(io->deltas[4].message->role == VM::Role::Think);
                XX_TEST_EXPECT_EQ(io->deltas[4].message->id, thinkId);
                XX_TEST_EXPECT_EQ(io->deltas[4].message->text, std::string{"ab"});
                XX_TEST_EXPECT_TRUE(io->deltas[4].message->collapsed);
                XX_TEST_EXPECT_TRUE(io->deltas[4].message->startTimeMs > 0);
                XX_TEST_EXPECT_TRUE(
                    io->deltas[4].message->durationMs >= 50
                    && io->deltas[4].message->durationMs < 10000
                );
            }
            XX_TEST_EXPECT_TRUE(io->deltas[5].type == DT::StreamBegin);
            XX_TEST_EXPECT_TRUE(io->deltas[5].streamRole == VM::Role::Assistant);
            XX_TEST_EXPECT_TRUE(io->deltas[6].type == DT::TextToken);
            XX_TEST_EXPECT_EQ(io->deltas[6].text, std::string{"x"});
        }

        // 节点结束: 未收尾的正文段定稿成行, 之后才是 NodeEnd
        bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{9});
        if (io->deltas.size() == 9) {
            XX_TEST_EXPECT_TRUE(io->deltas[7].type == DT::InsertMessage);
            if (io->deltas[7].message) {
                XX_TEST_EXPECT_TRUE(io->deltas[7].message->role == VM::Role::Assistant);
                XX_TEST_EXPECT_EQ(io->deltas[7].message->text, std::string{"x"});
            }
            XX_TEST_EXPECT_TRUE(io->deltas[8].type == DT::NodeEnd);
        }
        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
        if (session->viewWindow().size() == 2) {
            XX_TEST_EXPECT_TRUE(session->viewWindow()[0].role == VM::Role::Think);
            XX_TEST_EXPECT_EQ(session->viewWindow()[0].text, std::string{"ab"});
            XX_TEST_EXPECT_TRUE(session->viewWindow()[1].role == VM::Role::Assistant);
            XX_TEST_EXPECT_EQ(session->viewWindow()[1].text, std::string{"x"});
        }
    }

    // ---- 流程 2: think -> tool_calls (无正文): 思考行在 CHANNEL_WRITE 前定稿 ----
    {
        auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
        auto session      = std::make_shared<agentxx::agent::Session>();
        auto io           = std::make_shared<TestEbIO>();
        session->io       = io;
        auto bridge       = makeTestBridge(agentContext, session, io);
        auto bridgeCb     = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "t")
        });
        co_await sleepMs(50);

        neograph::json msgJson{
            {"role",       "assistant"},
            {"content",    ""         },
            {"tool_calls",
             neograph::json::array({
                 neograph::json{{"id", "call_1"}, {"name", "bash"}, {"arguments", "{}"}},
             })                       },
        };
        bridgeCb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{{"channel", "messages"}, {"value", neograph::json::array({msgJson})}}
        });

        // NodeStart, StreamBegin, Think(t), InsertMessage(思考行), InsertMessage(工具行)
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{5});
        if (io->deltas.size() == 5) {
            XX_TEST_EXPECT_TRUE(io->deltas[3].type == DT::InsertMessage);
            if (io->deltas[3].message) {
                XX_TEST_EXPECT_TRUE(io->deltas[3].message->role == VM::Role::Think);
                XX_TEST_EXPECT_TRUE(io->deltas[3].message->durationMs >= 40);
            }
            XX_TEST_EXPECT_TRUE(io->deltas[4].type == DT::InsertMessage);
            if (io->deltas[4].message) {
                XX_TEST_EXPECT_TRUE(io->deltas[4].message->role == VM::Role::Tool);
                XX_TEST_EXPECT_EQ(io->deltas[4].message->tool->toolName, std::string{"bash"});
            }
        }
        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
    }

    // ---- 流程 3: 纯思考流 -> NodeEnd 前定稿 ----
    {
        auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
        auto session      = std::make_shared<agentxx::agent::Session>();
        auto io           = std::make_shared<TestEbIO>();
        session->io       = io;
        auto bridge       = makeTestBridge(agentContext, session, io);
        auto bridgeCb     = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "z")
        });
        co_await sleepMs(50);
        bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});

        // NodeStart, StreamBegin, Think(z), InsertMessage(思考行), NodeEnd
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{5});
        if (io->deltas.size() == 5) {
            XX_TEST_EXPECT_TRUE(io->deltas[3].type == DT::InsertMessage);
            if (io->deltas[3].message) {
                XX_TEST_EXPECT_TRUE(io->deltas[3].message->role == VM::Role::Think);
                XX_TEST_EXPECT_EQ(io->deltas[3].message->text, std::string{"z"});
                XX_TEST_EXPECT_TRUE(io->deltas[3].message->durationMs >= 40);
            }
            XX_TEST_EXPECT_TRUE(io->deltas[4].type == DT::NodeEnd);
        }
    }

    // ---- 流程 4: 纯正文流: 只有正文行 ----
    {
        auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
        auto session      = std::make_shared<agentxx::agent::Session>();
        auto io           = std::make_shared<TestEbIO>();
        session->io       = io;
        auto bridge       = makeTestBridge(agentContext, session, io);
        auto bridgeCb     = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "y")
        });
        bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});

        // NodeStart, StreamBegin, Text(y), InsertMessage(正文行), NodeEnd
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{5});
        for (const auto& d : io->deltas) {
            // 没有思考段: 不产出 think_token
            XX_TEST_EXPECT_FALSE(d.type == DT::ThinkToken);
        }
        if (io->deltas.size() == 5 && io->deltas[3].message) {
            XX_TEST_EXPECT_TRUE(io->deltas[3].message->role == VM::Role::Assistant);
            XX_TEST_EXPECT_EQ(io->deltas[3].message->text, std::string{"y"});
        }
    }

    // ---- 流程 5: 流式文本与 CHANNEL_WRITE 一致: 不额外发整条覆盖 ----
    {
        auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
        auto session      = std::make_shared<agentxx::agent::Session>();
        auto io           = std::make_shared<TestEbIO>();
        session->io       = io;
        auto bridge       = makeTestBridge(agentContext, session, io);
        auto bridgeCb     = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "thinking...")
        });
        co_await sleepMs(50);

        // 切换到正文: 思考段先定稿
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "ans")
        });

        neograph::json msgJson{
            {"role",              "assistant"  },
            {"content",           "ans"        },
            {"reasoning_content", "thinking..."},
        };
        bridgeCb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{{"channel", "messages"}, {"value", neograph::json::array({msgJson})}}
        });

        // NodeStart, StreamBegin(Think), Think, InsertMessage(思考行),
        // StreamBegin(Assistant), Text(ans), InsertMessage(正文行)
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{7});
        for (const auto& d : io->deltas) {
            // 文本与段一致: 不再追加整条覆盖
            XX_TEST_EXPECT_FALSE(d.type == DT::UpdateMessage);
        }

        // session->viewWindow() 包含 Think + Assistant
        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
        if (session->viewWindow().size() == 2) {
            const auto& th = session->viewWindow()[0];
            XX_TEST_EXPECT_TRUE(th.role == agentxx::agent::ViewMessage::Role::Think);
            XX_TEST_EXPECT_EQ(th.text, std::string{"thinking..."});
            XX_TEST_EXPECT_TRUE(th.startTimeMs > 0);
            XX_TEST_EXPECT_TRUE(th.durationMs >= 40);

            const auto& asst = session->viewWindow()[1];
            XX_TEST_EXPECT_TRUE(asst.role == agentxx::agent::ViewMessage::Role::Assistant);
            XX_TEST_EXPECT_EQ(asst.text, std::string{"ans"});
            XX_TEST_EXPECT_TRUE(asst.startTimeMs > 0);
        }
    }

    co_return;
}

/// 验证思考/正文交错 (思考 → 正文 → 思考 → 正文) 按模型步骤归组
/// - 一次模型调用只产出"一条思考 + 一条正文": 后一段并回同角色的那条行, 不切成多条
/// - 并回时下发该行 id 的 token 增量 (客户端按 id 追加), 不新开流式段
/// - 定稿核对与流式累积一致: 文本相同就不发 update_message
asio::awaitable<void> test_eventbridge_interleaved_segments() {
    using ET = neograph::graph::GraphEvent::Type;
    using DT = agentxx::agent::WireDelta::Type;
    using VM = agentxx::agent::ViewMessage;

    auto makeFlow = [](std::shared_ptr<agentxx::agent::Session>& session,
                       std::shared_ptr<TestEbIO>&               io) {
        session          = std::make_shared<agentxx::agent::Session>();
        io               = std::make_shared<TestEbIO>();
        session->io      = io;
        auto agentContext = std::make_shared<agentxx::agent::AgentContext>();
        return makeTestBridge(agentContext, session, io);
    };
    auto makeChunk = [](int type, std::string data) {
        return neograph::json{
            {"type", type           },
            {"data", std::move(data)}
        };
    };

    // ---- 流程 1: 交错两轮 + messages 定稿核对 ----
    {
        std::shared_ptr<agentxx::agent::Session> session;
        std::shared_ptr<TestEbIO>                io;
        auto bridge   = makeFlow(session, io);
        auto bridgeCb = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "think-1")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "body-1")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "think-2")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "body-2")
        });

        // NodeStart, StreamBegin(Think), Think(think-1),
        // InsertMessage(思考行), StreamBegin(Assistant), Text(body-1),
        // Think(think-2 并回已定稿的思考行), Text(body-2)
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{8});
        std::string thinkId;
        std::string bodyId;
        if (io->deltas.size() == 8) {
            XX_TEST_EXPECT_TRUE(io->deltas[1].type == DT::StreamBegin);
            XX_TEST_EXPECT_TRUE(io->deltas[1].streamRole == VM::Role::Think);
            thinkId = io->deltas[1].msgId;
            XX_TEST_EXPECT_TRUE(io->deltas[3].type == DT::InsertMessage);
            if (io->deltas[3].message) {
                XX_TEST_EXPECT_EQ(io->deltas[3].message->id, thinkId);
                XX_TEST_EXPECT_EQ(io->deltas[3].message->text, std::string{"think-1"});
            }
            XX_TEST_EXPECT_TRUE(io->deltas[4].type == DT::StreamBegin);
            XX_TEST_EXPECT_TRUE(io->deltas[4].streamRole == VM::Role::Assistant);
            bodyId = io->deltas[4].msgId;
            XX_TEST_EXPECT_TRUE(io->deltas[5].type == DT::TextToken);
            // 思考的后一段并回已定稿的思考行: 不新开 stream_begin, 增量指向那条行的 id
            XX_TEST_EXPECT_TRUE(io->deltas[6].type == DT::ThinkToken);
            XX_TEST_EXPECT_EQ(io->deltas[6].msgId, thinkId);
            XX_TEST_EXPECT_EQ(io->deltas[6].text, std::string{"think-2"});
            XX_TEST_EXPECT_TRUE(io->deltas[7].type == DT::TextToken);
            XX_TEST_EXPECT_EQ(io->deltas[7].msgId, bodyId);
        }
        // 此刻只有思考行已定稿 (正文还在直播槽里)
        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{1});
        if (session->viewWindow().size() == 1) {
            XX_TEST_EXPECT_TRUE(session->viewWindow()[0].role == VM::Role::Think);
            XX_TEST_EXPECT_EQ(session->viewWindow()[0].text, std::string{"think-1think-2"});
        }

        // messages 通道定稿: 文本与流式累积一致 -> 不额外发整条覆盖
        bridgeCb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "body-1body-2"},
                         {"reasoning_content", "think-1think-2"},
                     },
                 })},
            }
        });
        XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{9}); // 只多了正文行的 InsertMessage
        for (const auto& d : io->deltas) {
            XX_TEST_EXPECT_FALSE(d.type == DT::UpdateMessage);
        }
        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});
        XX_TEST_EXPECT_TRUE(io->deltas.back().type == DT::NodeEnd);
    }

    // ---- 流程 2: 没有 messages 通道写入 (节点直接结束): 仍是一条思考 + 一条正文 ----
    {
        std::shared_ptr<agentxx::agent::Session> session;
        std::shared_ptr<TestEbIO>                io;
        auto bridge   = makeFlow(session, io);
        auto bridgeCb = bridge->makeCallback();

        bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "t1")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "c1")
        });
        bridgeCb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "t2")
        });
        bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});

        XX_TEST_EXPECT_EQ(session->viewWindow().size(), size_t{2});
        if (session->viewWindow().size() == 2) {
            XX_TEST_EXPECT_TRUE(session->viewWindow()[0].role == VM::Role::Think);
            XX_TEST_EXPECT_EQ(session->viewWindow()[0].text, std::string{"t1t2"});
            XX_TEST_EXPECT_TRUE(session->viewWindow()[1].role == VM::Role::Assistant);
            XX_TEST_EXPECT_EQ(session->viewWindow()[1].text, std::string{"c1"});
        }
    }

    co_return;
}

/// 验证生成阶段占位提示 (GenStatus): 模型节点开始执行 / 工具调用开始 / 生成结束
/// - 生成开始标记 (模型调用节点在请求发出后下发) -> GenStatus::Waiting
/// - 工具调用开始标记 (Provider 首个 tool_call 分片) -> GenStatus::ToolCall (含工具名)
/// - 工具调用开始时思考段已定稿: 思考行先于占位提示到达
/// - 节点结束 -> GenStatus::Done (清除占位提示)
/// - 生成阶段标记不是模型输出文本: 不产出文本 token, 不参与 tps 统计
asio::awaitable<void> test_eventbridge_gen_status() {
    auto makeChunk = [](int type, std::string data) {
        return neograph::json{
            {"type", type           },
            {"data", std::move(data)}
        };
    };
    using ET = neograph::graph::GraphEvent::Type;
    using DT = agentxx::agent::WireDelta::Type;
    using GP = agentxx::agent::WireDelta::GenPhase;

    auto agentContext         = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
    agentContext->bus
        = std::make_shared<agentxx::events::EventBus>(co_await asio::this_coro::executor);
    auto session  = std::make_shared<agentxx::agent::Session>();
    auto io       = std::make_shared<TestEbIO>();
    session->io   = io;
    auto bridge   = makeTestBridge(agentContext, session, io);
    auto bridgeCb = bridge->makeCallback();

    bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
    // 生成开始 (请求已发出, 首个 token 未到达)
    bridgeCb(neograph::graph::GraphEvent{
        ET::LLM_TOKEN,
        "llm",
        makeChunk(agentxx::protocol::chunk_type::kGenerationStart, "")
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{2});
    if (io->deltas.size() == 2) {
        XX_TEST_EXPECT_TRUE(io->deltas[1].type == DT::GenStatus);
        XX_TEST_EXPECT_TRUE(io->deltas[1].genPhase == GP::Waiting);
        XX_TEST_EXPECT_TRUE(io->deltas[1].text.empty());
    }

    // 思考 token: 占位提示之后仍是正常的思考流 (stream_begin + think_token)
    bridgeCb(neograph::graph::GraphEvent{
        ET::LLM_TOKEN,
        "llm",
        makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "thinking")
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{4});
    if (io->deltas.size() == 4) {
        XX_TEST_EXPECT_TRUE(io->deltas[2].type == DT::StreamBegin);
        XX_TEST_EXPECT_TRUE(io->deltas[2].streamRole == VM::Role::Think);
        XX_TEST_EXPECT_TRUE(io->deltas[3].type == DT::ThinkToken);
        XX_TEST_EXPECT_EQ(io->deltas[3].text, std::string{"thinking"});
    }

    // 工具调用开始 (思考后直接 tool_calls): 先定稿思考行, 再下发占位提示
    bridgeCb(neograph::graph::GraphEvent{
        ET::LLM_TOKEN,
        "llm",
        makeChunk(agentxx::protocol::chunk_type::kToolCallStart, "read_file")
    });
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{6});
    if (io->deltas.size() == 6) {
        // 定稿行: 思考全文 + 段耗时
        XX_TEST_EXPECT_TRUE(io->deltas[4].type == DT::InsertMessage);
        if (io->deltas[4].message) {
            XX_TEST_EXPECT_TRUE(io->deltas[4].message->role == VM::Role::Think);
            XX_TEST_EXPECT_EQ(io->deltas[4].message->text, std::string{"thinking"});
        }
        XX_TEST_EXPECT_TRUE(io->deltas[5].type == DT::GenStatus);
        XX_TEST_EXPECT_TRUE(io->deltas[5].genPhase == GP::ToolCall);
        XX_TEST_EXPECT_EQ(io->deltas[5].toolName, std::string{"read_file"});
    }

    // 节点结束: 生成结束, 先下发 Done 清除占位提示, 再发 NodeEnd
    bridgeCb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{8});
    if (io->deltas.size() == 8) {
        XX_TEST_EXPECT_TRUE(io->deltas[6].type == DT::GenStatus);
        XX_TEST_EXPECT_TRUE(io->deltas[6].genPhase == GP::Done);
        XX_TEST_EXPECT_TRUE(io->deltas[7].type == DT::NodeEnd);
    }

    // 生成阶段标记不计入 tps 输出 (只统计真实输出 token)
    XX_TEST_EXPECT_TRUE(bridge->takeTurnTps() >= 0.0);

    co_return;
}

/// 验证出错时清除生成占位提示: 中途出错 -> 未定稿的段先定稿 + GenStatus::Done
asio::awaitable<void> test_eventbridge_gen_status_error() {
    auto makeChunk = [](int type, std::string data) {
        return neograph::json{
            {"type", type           },
            {"data", std::move(data)}
        };
    };
    using ET = neograph::graph::GraphEvent::Type;
    using DT = agentxx::agent::WireDelta::Type;
    using GP = agentxx::agent::WireDelta::GenPhase;

    auto agentContext         = std::make_shared<agentxx::agent::AgentContext>();
    agentContext->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
    auto session              = std::make_shared<agentxx::agent::Session>();
    auto io                   = std::make_shared<TestEbIO>();
    auto bridge               = makeTestBridge(agentContext, session, io);
    auto bridgeCb             = bridge->makeCallback();

    bridgeCb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
    bridgeCb(neograph::graph::GraphEvent{
        ET::LLM_TOKEN,
        "llm",
        makeChunk(agentxx::protocol::chunk_type::kGenerationStart, "")
    });
    bridgeCb(neograph::graph::GraphEvent{ET::ERROR, "llm", neograph::json(std::string{"boom"})});

    // NodeStart, GenStatus(Waiting), 结算包 (无思考段, 不产生), GenStatus(Done)
    XX_TEST_EXPECT_EQ(io->deltas.size(), size_t{3});
    if (io->deltas.size() == 3) {
        XX_TEST_EXPECT_TRUE(io->deltas[1].genPhase == GP::Waiting);
        XX_TEST_EXPECT_TRUE(io->deltas[2].type == DT::GenStatus);
        XX_TEST_EXPECT_TRUE(io->deltas[2].genPhase == GP::Done);
    }

    // 未下发过占位提示的轮次: 出错时不额外下发 Done (避免无意义增量)
    auto io2       = std::make_shared<TestEbIO>();
    auto bridge2   = makeTestBridge(agentContext, session, io2);
    auto bridgeCb2 = bridge2->makeCallback();
    bridgeCb2(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
    bridgeCb2(neograph::graph::GraphEvent{ET::ERROR, "llm", neograph::json(std::string{"boom"})});
    XX_TEST_EXPECT_EQ(io2->deltas.size(), size_t{1});

    co_return;
}

/// 验证流式输出中途中断后重试/续写时, 展示历史只追加、不回退
/// - 中断时已输出的半截输出先定稿成行, 重试的 token 继续追加到同一行
/// - 定稿核对不得把行文本换成"最后一次尝试"的文本: 否则用户已看到的文字被抹掉
///   (LLM 上下文丢掉还是保留上次半截输出都不影响展示历史的追加语义)
/// - 只有"定稿文本完整包含行文本"(上游补发尾部)时才整条替换
asio::awaitable<void> test_eventbridge_reconcile_keep_streamed_text() {
    using ET = neograph::graph::GraphEvent::Type;
    using VM = agentxx::agent::ViewMessage;

    auto makeChunk = [](int type, std::string data) {
        return neograph::json{
            {"type", type           },
            {"data", std::move(data)}
        };
    };

    /// 一条桥及其上下文 (上下文须与桥同生命周期: 桥只持弱引用)
    struct Flow {
        std::shared_ptr<agentxx::agent::AgentContext>  ctx;
        std::shared_ptr<agentxx::agent::Session>      session;
        std::shared_ptr<TestEbIO>                     io;
        std::shared_ptr<agentxx::events::EventBridge> bridge;
    };
    auto makeFlow = [&]() {
        Flow f;
        f.ctx              = std::make_shared<agentxx::agent::AgentContext>();
        f.ctx->agentConfig = std::make_shared<agentxx::agent::AgentConfig>();
        f.session          = std::make_shared<agentxx::agent::Session>();
        f.io               = std::make_shared<TestEbIO>();
        f.session->io      = f.io;
        f.bridge           = makeTestBridge(f.ctx, f.session, f.io);
        return f;
    };
    // 轮次主题: 先输出第一段, 中途失败 (重试提示定稿已输出的内容), 再吐第二段
    auto startInterrupted = [&](Flow& f, std::string first, std::string second) {
        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, std::move(first))
        });
        // 失败提示 (llm 节点重试前写入的 message_tip): 先把已输出的内容定稿成行
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "message_tip"},
                {"value",
                 neograph::json{
                     {"tipType", "warning"},
                     {"text", "LLM API 请求失败, 3 秒后自动重试"},
                 }},
            }
        });
        // 重试的 token: 应当继续追加到刚定稿的那一行 (同 id), 不覆盖
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, std::move(second))
        });
    };
    // 本步骤里被整条覆盖过的行文本 (应为空: 没有覆盖就是没有 update_message)
    auto overwrittenTexts = [](const Flow& f) {
        std::vector<std::string> texts;
        for (const auto& d : f.io->deltas) {
            if (d.type == agentxx::agent::WireDelta::Type::UpdateMessage && d.message) {
                texts.push_back(d.message->text);
            }
        }
        return texts;
    };
    auto rowText = [](const Flow& f, size_t index) {
        const auto& window = f.session->viewWindow();
        return index < window.size() ? window[index].text : std::string{"<missing>"};
    };

    // ---- 流程 1: 重试成功后 LLM 上下文只留最后一次输出 (半截输出被丢弃) ----
    {
        Flow  f;
        f = makeFlow();
        startInterrupted(f, "part-1", "part-2");
        // 中断时定稿的半截输出 + 重试输出都在同一行 (插入过一次, 之后按 id 追加);
        // 重试提示是服务端写入的一条 Tip 行, 排在它后面
        XX_TEST_EXPECT_EQ(f.session->viewWindow().size(), size_t{2});
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"part-1part-2"});
        XX_TEST_EXPECT_TRUE(f.session->viewWindow()[1].role == VM::Role::Tip);

        // 定稿核对: content 只有最后一次尝试的文本 -> 行文本必须保持追加结果
        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "part-2"},
                     },
                 })},
            }
        });
        XX_TEST_EXPECT_EQ(f.session->viewWindow().size(), size_t{2});
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"part-1part-2"});
        XX_TEST_EXPECT_EQ(overwrittenTexts(f).size(), size_t{0});
    }

    // ---- 流程 2: 重试成功后 LLM 上下文保留半截输出 (两条 assistant 消息) ----
    {
        Flow  f;
        f = makeFlow();
        startInterrupted(f, "abc", "def");
        XX_TEST_EXPECT_EQ(f.session->viewWindow().size(), size_t{2});
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"abcdef"});

        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "abc\n请求失败, 已保留部分输出"},
                     },
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "def"},
                     },
                 })},
            }
        });
        // 两条定稿消息都只含片段, 都不能把整行换掉
        XX_TEST_EXPECT_EQ(f.session->viewWindow().size(), size_t{2});
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"abcdef"});
        XX_TEST_EXPECT_EQ(overwrittenTexts(f).size(), size_t{0});
    }

    // ---- 流程 3: 定稿文本是流式累积的延伸 -> 整条替换 (补上尾部, 不少字) ----
    // 同时验证思考行走同一规则 (半截思考被丢弃时保持追加结果)
    {
        Flow  f;
        f = makeFlow();
        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "t-1")
        });
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "message_tip"},
                {"value",
                 neograph::json{
                     {"tipType", "warning"},
                     {"text", "retry"},
                 }},
            }
        });
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_THINKING, "t-2")
        });
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "body")
        });
        cb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});
        // 思考行定稿 -> 重试提示 Tip 行 -> 正文行
        XX_TEST_EXPECT_EQ(f.session->viewWindow().size(), size_t{3});
        XX_TEST_EXPECT_TRUE(f.session->viewWindow()[0].role == VM::Role::Think);
        XX_TEST_EXPECT_TRUE(f.session->viewWindow()[1].role == VM::Role::Tip);
        XX_TEST_EXPECT_TRUE(f.session->viewWindow()[2].role == VM::Role::Assistant);
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"t-1t-2"});
        XX_TEST_EXPECT_EQ(rowText(f, 2), std::string{"body"});

        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "body-extended"},
                         {"reasoning_content", "t-2"},
                     },
                 })},
            }
        });
        // 思考行: 定稿只有最后一次尝试 -> 保持追加结果
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"t-1t-2"});
        // 正文行: 定稿文本完整包含流式累积 -> 换成定稿文本 (只剩新增部分)
        XX_TEST_EXPECT_EQ(rowText(f, 2), std::string{"body-extended"});
        const auto texts = overwrittenTexts(f);
        XX_TEST_EXPECT_EQ(texts.size(), size_t{1});
        if (texts.size() == 1) {
            XX_TEST_EXPECT_EQ(texts[0], std::string{"body-extended"});
        }
    }

    // ---- 流程 4: 定稿文本与流式累积互不包含 (上游改写) -> 仍保留用户看到过的文本 ----
    {
        Flow  f;
        f = makeFlow();
        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "abc")
        });
        cb(neograph::graph::GraphEvent{ET::NODE_END, "llm", neograph::json::object()});
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "xyz"},
                     },
                 })},
            }
        });
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"abc"});
    }

    // ---- 流程 5: 回退消息(带异常提示)落定后重试的 token 另起一段 ----
    // 回退消息的正文是 "已输出正文 + 空行 + 提示", 重试的文本属于下一条消息:
    // 不另起一段的话内容会接在提示后面同一行 (markdown 里看不到提示单独成行)
    {
        Flow  f;
        f = makeFlow();
        auto cb = f.bridge->makeCallback();
        cb(neograph::graph::GraphEvent{ET::NODE_START, "llm", neograph::json::object()});
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "part-1")
        });
        // 中断: 回退消息经 messages 通道写入 (已输出正文 + 空行 + 异常提示)
        cb(neograph::graph::GraphEvent{
            ET::CHANNEL_WRITE,
            "llm",
            neograph::json{
                {"channel", "messages"},
                {"value",
                 neograph::json::array({
                     neograph::json{
                         {"role", "assistant"},
                         {"content", "part-1\n\n[Exception aborted]"},
                     },
                 })},
            }
        });
        XX_TEST_EXPECT_EQ(rowText(f, 0), std::string{"part-1\n\n[Exception aborted]"});
        // 重试的 token: 另起一段, 空行接在提示后面
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, "part-2")
        });
        XX_TEST_EXPECT_EQ(
            rowText(f, 0),
            std::string{"part-1\n\n[Exception aborted]\n\npart-2"}
        );
        // 后续 token 不再重复加空行
        cb(neograph::graph::GraphEvent{
            ET::LLM_TOKEN,
            "llm",
            makeChunk(neograph::ChatStreamChunk::TYPE_CONTENT, " part-3")
        });
        XX_TEST_EXPECT_EQ(
            rowText(f, 0),
            std::string{"part-1\n\n[Exception aborted]\n\npart-2 part-3"}
        );
        // 追加到这一行的 token 增量跟着带上那一段空行 (客户端按增量拼起来与行一致)
        bool hasSeparatorDelta = false;
        for (const auto& d : f.io->deltas) {
            if (d.type == agentxx::agent::WireDelta::Type::TextToken
                && d.text == std::string{"\n\npart-2"}) {
                hasSeparatorDelta = true;
            }
        }
        XX_TEST_EXPECT_TRUE(hasSeparatorDelta);
    }

    co_return;
}

asio::awaitable<TestResult> run_event_bridge_tests() {
    g_eb_passed = 0;
    g_eb_failed = 0;
    try {
        co_await test_eventbridge_token();
        co_await test_eventbridge_nullbus_passthrough();
        co_await test_eventbridge_error();
        co_await test_eventbridge_message_tip();
        co_await test_eventbridge_channel_write_messages();
        co_await test_eventbridge_tool_args_normalize();
        co_await test_eventbridge_channel_write_thinking();
        co_await test_eventbridge_node_delta();
        co_await test_eventbridge_think_duration();
        co_await test_eventbridge_interleaved_segments();
        co_await test_eventbridge_tps();
        co_await test_eventbridge_gen_status();
        co_await test_eventbridge_gen_status_error();
        co_await test_eventbridge_reconcile_keep_streamed_text();
        co_await test_eventbridge_turn_tps();
    } catch (const std::exception& e) {
        TEST_FAIL << "event_bridge suite exception: " << e.what() << std::endl;
        g_eb_failed++;
    }
    co_return TestResult{g_eb_passed, g_eb_failed};
}

} // namespace test
} // namespace agentxx
