/// test_wire_schema —— Wire 协议字段清单生成与新鲜度校验
///
/// 背景: 线协议是手写编解码 (`wire_protocol.cpp`), 字段清单散落在结构体定义与
/// 编解码函数里, 其他语言实现 (或离线工具) 没有可读的单一来源。
///
/// 做法: 每个消息类型准备**一个示例实例** (与 `WireMessage` 变体逐个对应),
/// 序列化成 JSON 后按"字段名 → JSON 类型"生成清单:
/// - `agent/schema/wire-schema.json` (机器可读: 类型标签 + 字段类型 + 示例值)
/// - `docs/zh-cn/design/wire-protocol-fields.md` (人工阅读的字段表)
///
/// 检查: 生成结果与仓库内提交的生成物逐字节比对, 不一致即失败 (提示如何更新)。
/// 变体数量与示例数量必须一致 —— 新增消息类型却忘了补示例时, 本模块立即失败,
/// 避免字段清单悄悄漏掉新消息。
#include "agentxx-test/core/test_wire_schema.h"

#include "agentxx-test/fixtures/schema_artifact.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_ws_passed = 0;
int g_ws_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_ws_passed
#define XX_TEST_FAILED g_ws_failed

namespace agentxx {
namespace test {

namespace fs = std::filesystem;

using agentxx::agent::AppendComponentNotification;
using agentxx::agent::MediaType;
using agentxx::agent::MessageQueueItem;
using agentxx::agent::ModelCapabilityInfo;
using agentxx::agent::SessionInfo;
using agentxx::agent::ViewMessage;
using agentxx::agent::WireAgentInfo;
using agentxx::agent::WireAgentList;
using agentxx::agent::WireAsyncWorkItem;
using agentxx::agent::WireAsyncWorks;
using agentxx::agent::WireBroadcastValue;
using agentxx::agent::WireBroadcastWatch;
using agentxx::agent::WireCancel;
using agentxx::agent::WireClearMessageQueue;
using agentxx::agent::WireCompactContext;
using agentxx::agent::WireContextStats;
using agentxx::agent::WireDelta;
using agentxx::agent::WireDirEntry;
using agentxx::agent::WireError;
using agentxx::agent::WireErrorCode;
using agentxx::agent::WireGetAppendComponentInfo;
using agentxx::agent::WireGetContext;
using agentxx::agent::WireGetViewMessages;
using agentxx::agent::WireHello;
using agentxx::agent::WireHelloAck;
using agentxx::agent::WireHostToolCall;
using agentxx::agent::WireHostToolInfo;
using agentxx::agent::WireHostToolRegister;
using agentxx::agent::WireHostToolUnregister;
using agentxx::agent::WireInterruptAndRunNext;
using agentxx::agent::WireInterruptResponse;
using agentxx::agent::WirePendingInterrupt;
using agentxx::agent::WirePendingInterrupts;
using agentxx::agent::WireListDir;
using agentxx::agent::WireListSessions;
using agentxx::agent::WireLog;
using agentxx::agent::WireMessage;
using agentxx::agent::WireMessageQueueUpdate;
using agentxx::agent::WireModelAdd;
using agentxx::agent::WireModelInfo;
using agentxx::agent::WireModelList;
using agentxx::agent::WireModelRemove;
using agentxx::agent::WireSetAccessPolicy;
using agentxx::agent::WirePermissionState;
using agentxx::agent::WirePluginData;
using agentxx::agent::WirePluginDataUp;
using agentxx::agent::WirePluginInfo;
using agentxx::agent::WireProtocol;
using agentxx::agent::WireRemoveQueueItem;
using agentxx::agent::WireRenameSession;
using agentxx::agent::WireReply;
using agentxx::agent::WireSelectModel;
using agentxx::agent::WireSessionFocus;
using agentxx::agent::WireSessionTitle;
using agentxx::agent::WireSessionUnfocus;
using agentxx::agent::WireSyncPayload;
using agentxx::agent::WireTurnResult;
using agentxx::agent::WireUserInput;
using agentxx::agent::io::serialize;

namespace {

/// 一条线消息的示例实例 (名称用于阅读, `index` 必须与其在 `WireMessage` 变体中的下标一致)
struct WireSample {
    std::string name;
    WireMessage message;
};

/// JSON 值的类型描述 (供其他语言实现参考; 只展开两层, 更深的嵌套统一为 `object`)
std::string jsonTypeOf(const utilxx_base::Json& value, int depth = 0) {
    if (value.is_null()) {
        return "null";
    }
    if (value.is_boolean()) {
        return "boolean";
    }
    if (value.is_string()) {
        return "string";
    }
    if (value.is_number_float()) {
        return "number";
    }
    if (value.is_number()) {
        return "integer";
    }
    if (value.is_array()) {
        if (value.empty()) {
            return "array<?>";
        }
        return fmt::format("array<{}>", jsonTypeOf(value.front(), depth + 1));
    }
    if (value.is_object()) {
        if (depth >= 2) {
            return "object";
        }
        std::string out   = "object{";
        bool        first = true;
        for (const auto& [key, child] : value.items()) {
            out   += fmt::format("{}{}:{}", first ? "" : ", ", key, jsonTypeOf(child, depth + 1));
            first  = false;
        }
        out += "}";
        return out;
    }
    return "unknown";
}

/// 全部消息类型的示例实例 (顺序必须与 `WireMessage` 变体一致)
std::vector<WireSample> wireSamples() {
    std::vector<WireSample> out;
    out.reserve(std::variant_size_v<WireMessage>);

    // 1) 握手: 客户端 -> 服务端 (不带地址: 连接属于 host)
    {
        WireHello m;
        m.token           = "token-abc";
        m.protocolVersion = WireProtocol::kVersion;
        m.capabilities    = {
            std::string{WireProtocol::kCapInputDelivery},
            std::string{WireProtocol::kCapUiForm},
        };
        out.push_back({"hello", WireMessage{std::move(m)}});
    }
    // 2) 握手: 服务端 -> 客户端 (根清单取 primary 的那个作为默认根)
    {
        WireHelloAck m;
        m.ok              = true;
        m.deviceId        = "device-42";
        m.protocolVersion = WireProtocol::kVersion;
        m.capabilities    = agentxx::agent::serverWireCapabilities();
        m.plugins.push_back(WirePluginInfo{
            .name       = "agentxx_filesystem",
            .version    = "1.2.3",
            .interfaces = {"agentxx.agent.tools"},
        });
        m.agents.push_back(WireAgentInfo{
            .agentId = "root",
            .name    = "主根",
            .owner   = {},
            .primary = true,
        });
        out.push_back({"hello_ack", WireMessage{std::move(m)}});
    }
    // 3) 统一应答 (每个请求恰好一条; 带数据的把数据放 data)
    {
        WireReply m;
        m.requestId = 7;
        m.ok    = false;
        m.reason = std::string{agentxx::agent::WireReplyReason::ModelNotFound};
        m.error  = "model 'x' is not registered";
        out.push_back({"reply", WireMessage{std::move(m)}});
    }
    // 4) 连接级错误
    {
        WireError m;
        m.code    = std::string{WireErrorCode::UnknownType};
        m.message = "unknown message type 'x'";
        out.push_back({"error", WireMessage{std::move(m)}});
    }
    // 5) 日志
    out.push_back({"log", WireMessage{WireLog{.level = 3, .message = "警告: 写入失败"}}});
    // 6) 进程级广播订阅 (请求)
    {
        WireBroadcastWatch m;
        m.requestId   = 9;
        m.watch   = {"plugin.agentxx_codegraph.status", "agentxx.agent.host.server_plugins"};
        m.unwatch = {"plugin.agentxx_chatbot.bots"};
        out.push_back({"broadcast_watch", WireMessage{std::move(m)}});
    }
    // 7) 进程级广播值 (推送)
    {
        WireBroadcastValue m;
        m.topic = "agentxx.client.ui.theme";
        m.data  = "dark";
        out.push_back({"broadcast_value", WireMessage{std::move(m)}});
    }
    // 8) 根清单变化 (推送)
    {
        WireAgentList m;
        m.agents.push_back(WireAgentInfo{
            .agentId = "root",
            .name    = "主根",
            .owner   = {},
            .primary = true,
        });
        out.push_back({"agent_list", WireMessage{std::move(m)}});
    }
    // 9) 关注会话 (请求; 回 reply.data = {workDir, title}, 随后推该会话的状态)
    {
        WireSessionFocus m;
        m.agentId      = "root";
        m.sessionId    = "s1";
        m.requestId        = 3;
        m.lastSeq      = 42;
        m.afterViewSeq = 128;
        m.historyTail  = 100;
        m.language     = "zh-cn";
        out.push_back({"session_focus", WireMessage{std::move(m)}});
    }
    // 10) 取消关注会话 (请求)
    out.push_back(
        {"session_unfocus", WireMessage{WireSessionUnfocus{.agentId = "root", .sessionId = "s1", .requestId = 4}}}
    );
    // 11) 请求会话列表 (agent 级)
    {
        WireListSessions m;
        m.agentId  = "root";
        m.beforeMs = 1700000000000LL;
        m.beforeId = "s10";
        m.limit    = 20;
        m.keyword  = "重构 计划";
        m.kinds    = {"agent", "subagent"};
        m.requestId    = 5;
        out.push_back({"list_sessions", WireMessage{std::move(m)}});
    }
    // 12) 会话重命名 (请求; 回 reply.data = {title})
    {
        WireRenameSession m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.title     = "重构会话标题";
        m.requestId     = 6;
        out.push_back({"rename_session", WireMessage{std::move(m)}});
    }
    // 13) 新增模型配置 (请求; 回 reply.data = {name})
    {
        WireModelAdd m;
        m.agentId                  = "root";
        m.sessionId                = "s1";
        m.name                     = "本机 ollama";
        m.modelType                = "openai";
        m.baseUrl                  = "http://127.0.0.1:11434/v1";
        m.apiPath                  = "/chat/completions";
        m.apiKey                   = "EMPTY";
        m.modelName                = "qwen3";
        m.modelContextMaxToken     = 131072;
        m.maxConcurrentConnections = 3;
        m.connectTimeoutSeconds    = 8;
        m.readChunkTimeoutSeconds  = 30;
        m.sslVerify                = 0;
        m.sendThinking             = true;
        m.requestReasoningSummary  = false;
        m.imageInput               = true;
        m.audioInput               = false;
        m.videoInput               = false;
        m.extraApiConfig           = utilxx_base::Json{
                      {"k", 1}
        };
        m.extraHeaders = utilxx_base::Json{
            {"H", "v"}
        };
        m.requestId = 8;
        out.push_back({"model_add", WireMessage{std::move(m)}});
    }
    // 14) 删除模型配置 (请求; 回 reply.data = {name})
    {
        WireModelRemove m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.name      = "gpt-x";
        m.requestId     = 9;
        out.push_back({"model_remove", WireMessage{std::move(m)}});
    }
    // 15) 设置授权策略 (请求; 回 reply.data = {accessPolicy}, 随后推 permission_state)
    // - 带 sessionId 时改的是该会话的覆盖, 省略 sessionId 就是改根默认
    out.push_back(
        {"permission_set",
         WireMessage{WireSetAccessPolicy{
             .agentId      = "root",
             .sessionId    = "sess-1",
             .accessPolicy = "allow",
             .requestId    = 10,
         }}}
    );
    // 16) 客户端注册主程序工具 (请求; 回 reply.data = {registered[], failed[]})
    {
        WireHostToolRegister m;
        m.agentId = "root";
        m.tools.push_back(
            WireHostToolInfo{
                .name          = "lumen_open_file",
                .description   = "在编辑器里打开文件",
                .inputSchema   = utilxx_base::Json{
                    {"type",       "object"                                  },
                    {"properties", utilxx_base::Json{{"path", utilxx_base::Json{{"type", "string"}}}}},
                },
                .timeoutSec    = 30,
                .maxConcurrent = 2,
            }
        );
        m.requestId = 11;
        out.push_back({"host_tool_register", WireMessage{std::move(m)}});
    }
    // 17) 客户端注销主程序工具 (请求; 回 reply.data = {removed[]})
    {
        WireHostToolUnregister m;
        m.agentId = "root";
        m.names   = {"lumen_open_file"};
        m.requestId   = 12;
        out.push_back({"host_tool_unregister", WireMessage{std::move(m)}});
    }
    // 18) 服务端请求客户端执行主程序工具 (requestId 由服务端分配; 客户端回 reply)
    {
        WireHostToolCall m;
        m.requestId      = 7;
        m.agentId    = "root";
        m.sessionId  = "s1";
        m.name       = "lumen_open_file";
        m.argsJson   = R"({"path":"/tmp/a.txt"})";
        m.timeoutSec = 30;
        out.push_back({"host_tool_call", WireMessage{std::move(m)}});
    }
    // 19) 插件事件上行 (请求; 回空 data 的 reply)
    {
        WirePluginDataUp m;
        m.agentId = "root";
        m.topic   = "agentxx.client.host.client_interfaces";
        m.data    = R"({"interfaces":["ui"]})";
        m.requestId   = 13;
        out.push_back({"plugin_data_up", WireMessage{std::move(m)}});
    }
    // 20) 请求会话启动信息 (请求; 回 reply.data = {notifications[]})
    out.push_back(
        {"get_append_component_info", WireMessage{WireGetAppendComponentInfo{.agentId = "root", .requestId = 14}}}
    );
    // 21) 模型清单 (推送; 关注该根第一个会话时发一次, 模型增删后广播)
    {
        WireModelList m;
        m.agentId = "root";
        m.models  = {"gpt-x", "claude-y"};
        m.capabilities.push_back(ModelCapabilityInfo{
            .name       = "gpt-x",
            .imageInput = true,
            .audioInput = false,
            .videoInput = false,
        });
        out.push_back({"model_list", WireMessage{std::move(m)}});
    }
    // 22) 权限状态 (推送)
    out.push_back(
        {"permission_state",
         WireMessage{WirePermissionState{.agentId = "root", .accessPolicy = "allow"}}}
    );
    // 23) 插件事件转发 (推送)
    {
        WirePluginData m;
        m.agentId = "root";
        m.topic   = "plugin.agentxx_codegraph.status";
        m.data    = R"({"ok":true})";
        out.push_back({"plugin_data", WireMessage{std::move(m)}});
    }
    // 24) 用户输入 (请求; 回 reply.data = {status, delivery, itemId, reason, detail})
    {
        WireUserInput m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.text      = "你好";
        m.model     = "gpt-x";
        m.delivery  = std::string{agentxx::agent::InputDelivery::NextStep};
        m.requestId     = 77;
        m.attachments.push_back(agentxx::agent::MediaAttachment{
            .type        = agentxx::agent::MediaType::Image,
            .displayName = "photo.png",
            .mimeType    = "image/png",
            .pathOrUrl   = "/path/to/photo.png",
            .dataUrl     = "data:image/png;base64,AAAA",
            .sizeBytes   = 1024,
        });
        out.push_back({"user_input", WireMessage{std::move(m)}});
    }
    // 25) 取消当前轮次 (请求)
    out.push_back({"cancel", WireMessage{WireCancel{.agentId = "root", .sessionId = "s1", .requestId = 15}}});
    // 26) 切换模型 (请求; 回 reply.data = {model}, 变更后推 model_info)
    out.push_back({
        "select_model",
        WireMessage{WireSelectModel{
            .agentId   = "root",
            .sessionId = "s1",
            .model     = "claude-y",
            .requestId     = 7,
        }}
    });
    // 27) 待处理中断全量列表 (推送; 源会话的中断都在这一份里)
    {
        WirePendingInterrupt m;
        m.agentId      = "root";
        m.sessionId    = "s1";
        m.interruptId  = 42;
        m.agentType    = "agent_task";
        m.sessionTitle = "fix build";
        m.node         = "xx_Toolcall";
        m.handle       = "permission";
        m.argJson      = R"({"tool_name":"x"})";
        m.createdAtMs  = 1700000000000LL;
        m.deadlineMs   = 1700000060000LL;
        WirePendingInterrupts list;
        list.revision = 3;
        list.items.push_back(m);
        out.push_back({"pending_interrupts", WireMessage{std::move(list)}});
    }
    // 28) 中断应答 (请求; 按 agentId + sessionId + interruptId 定位)
    {
        WireInterruptResponse m;
        m.agentId     = "root";
        m.sessionId   = "s1";
        m.interruptId = 42;
        m.result      = utilxx_base::Json{
            {"allow", "true"}
        };
        m.requestId    = 16;
        m.canceled = true;
        out.push_back({"interrupt_response", WireMessage{std::move(m)}});
    }
    // 30) 会话增量: 整条消息更新 (工具行; 流式段/提示/占位提示的专用字段见文末说明)
    {
        auto tool             = ViewMessage::makeText(ViewMessage::Role::Tool, R"({"path":"a.txt"})");
        tool.tool             = ViewMessage::ToolData{};
        tool.tool->toolName   = "agentxx_filesystem_read";
        tool.tool->toolCallId = "call_1";
        tool.tool->toolResult = "文件内容";
        tool.tool->toolFinished = true;

        WireDelta m;
        m.type        = WireDelta::Type::UpdateMessage;
        m.agentId     = "root";
        m.sessionId   = "s1";
        m.seq         = 128;
        m.msgId       = "m-12";
        m.text        = "增量文本";
        m.toolName    = "agentxx_filesystem_read";
        m.nodeName    = "llm";
        m.startTimeMs = 1700000000123LL;
        m.durationMs  = 456;
        m.tps         = 12.5;
        m.think       = ViewMessage::ThinkData{
            .reasoningTokens = 640,
            .isEncrypted     = true,
        };
        m.message = std::make_shared<ViewMessage>(std::move(tool));
        out.push_back({"delta", WireMessage{std::move(m)}});
    }
    // 31) 会话完整/增量同步快照
    {
        WireSyncPayload m;
        m.agentId       = "root";
        m.sessionId     = "s1";
        m.fromIndex     = 0;
        m.messages      = {ViewMessage::makeText(ViewMessage::Role::Event, "[Event] chat.message")};
        // 事件输入的历史消息: 角色为 event (默认折叠), 另带来源标记
        // (展示端靠它显示事件名, 不必解析正文)
        m.messages.front().source = "event:chat.message";
        m.totalMessages = 1;
        m.messageQueue.push_back(MessageQueueItem{
            .id          = "q-1",
            .text        = "排队消息",
            .model       = "gpt-x",
            .createdAtMs = 1700000000999LL,
            .delivery    = std::string{agentxx::agent::InputDelivery::NextTurn},
            .recovered   = true,
        });
        m.deltaSeq   = 7;
        m.queueState = std::string{
            agentxx::agent::sessionQueueStateText(agentxx::agent::SessionQueueState::Paused)
        };
        m.lastViewSeq = 5;
        m.incremental = true;
        out.push_back({"sync", WireMessage{std::move(m)}});
    }
    // 32) 轮次结果 (推送)
    {
        WireTurnResult m;
        m.agentId      = "root";
        m.sessionId    = "s1";
        m.errorMessage = "取消: 用户中止";
        m.startTimeMs  = 1700000000123LL;
        m.durationMs   = 4567;
        m.hasError     = true;
        m.interrupted  = false;
        out.push_back({"turn_result", WireMessage{std::move(m)}});
    }
    // 33) 上下文统计 (推送; 后台任务与标题已拆成独立推送)
    {
        WireContextStats m;
        m.agentId            = "root";
        m.sessionId          = "s1";
        m.contextTokens      = 123456;
        m.maxContextTokens   = 200000;
        m.tps                = 12.5;
        m.promptTokens       = 9000;
        m.completionTokens   = 1200;
        m.totalTokens        = 10200;
        m.cachedPromptTokens = 7200;
        out.push_back({"context_stats", WireMessage{std::move(m)}});
    }
    // 34) 当前模型 (推送)
    {
        WireModelInfo m;
        m.agentId      = "root";
        m.sessionId    = "s1";
        m.currentModel = "gpt-x";
        out.push_back({"model_info", WireMessage{std::move(m)}});
    }
    // 35) 消息队列更新 (推送)
    {
        WireMessageQueueUpdate m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.state     = std::string{
            agentxx::agent::sessionQueueStateText(agentxx::agent::SessionQueueState::Running)
        };
        m.items.push_back(MessageQueueItem{
            .id          = "q-1",
            .text        = "排队消息",
            .model       = "",
            .createdAtMs = 1700000000999LL,
            .delivery    = "",
            .recovered   = false,
        });
        out.push_back({"queue_update", WireMessage{std::move(m)}});
    }
    // 36) 会话标题变化 (推送)
    {
        WireSessionTitle m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.title     = "会话标题";
        out.push_back({"session_title", WireMessage{std::move(m)}});
    }
    // 37) 会话后台任务清单 (推送; 原来挂在 context_stats 上)
    {
        WireAsyncWorks m;
        m.agentId   = "root";
        m.sessionId = "s1";
        m.items.push_back(WireAsyncWorkItem{
            .id        = "async-7",
            .name      = "research",
            .state     = "running",
            .elapsedMs = 42000,
        });
        m.items.push_back(WireAsyncWorkItem{
            .id         = "async-9",
            .name       = "translate",
            .state      = "queued",
            .queueAhead = 2,
        });
        out.push_back({"async_works", WireMessage{std::move(m)}});
    }
    // 38) 请求压缩上下文 (请求; 压缩完成后回空 data 的 reply)
    out.push_back(
        {"compact_context", WireMessage{WireCompactContext{.agentId = "root", .sessionId = "s1", .requestId = 17}}}
    );
    // 39) 请求上下文 (请求; 回 reply.data = {messages})
    out.push_back(
        {"get_context", WireMessage{WireGetContext{.agentId = "root", .sessionId = "s1", .tail = 20, .requestId = 12}}}
    );
    // 40) 清空队列 (请求)
    out.push_back(
        {"clear_message_queue", WireMessage{WireClearMessageQueue{.agentId = "root", .sessionId = "s1", .requestId = 18}}}
    );
    // 41) 删除队列条目 (请求)
    out.push_back(
        {"remove_queue_item", WireMessage{WireRemoveQueueItem{.agentId = "root", .sessionId = "s1", .itemId = "q-1", .requestId = 19}}}
    );
    // 42) 打断并执行队首 (请求)
    out.push_back(
        {"interrupt_and_run_next", WireMessage{WireInterruptAndRunNext{.agentId = "root", .sessionId = "s1", .requestId = 20}}}
    );
    // 43) 请求历史分页 (请求; 回 reply.data = {startIndex, totalCount, messages[]})
    {
        WireGetViewMessages m;
        m.agentId     = "root";
        m.sessionId   = "s1";
        m.beforeIndex = 512;
        m.count       = 100;
        m.requestId       = 21;
        out.push_back({"get_view_messages", WireMessage{std::move(m)}});
    }
    // 44) 目录列举请求 (回 reply.data = {currentDir, parentDir, entries[]})
    {
        WireListDir m;
        m.agentId           = "root";
        m.sessionId         = "s1";
        m.requestId             = 7;
        m.path              = "D:/素材";
        m.allowedExtensions = {"png", "jpg"};
        out.push_back({"list_dir", WireMessage{std::move(m)}});
    }
    return out;
}

/// 生成 schema JSON 文本 (确定性: 字段按序列化顺序列出)
std::string buildSchemaJson(const std::vector<WireSample>& samples) {
    auto messages = utilxx_base::Json::array();
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto& sample = samples[i];
        const auto  json   = utilxx_base::Json::parse(serialize(sample.message));

        auto fields = utilxx_base::Json::object();
        for (const auto& [key, value] : json.items()) {
            fields[key] = jsonTypeOf(value);
        }
        messages.push_back(utilxx_base::Json{
            {"index", static_cast<int64_t>(i)},
            {"name", sample.name},
            {"type", json.value("type", std::string{})},
            {"fields", std::move(fields)},
            {"sample", json},
        });
    }

    utilxx_base::Json root;
    root["protocolVersion"] = WireProtocol::kVersion;
    root["messageCount"]    = static_cast<int64_t>(samples.size());
    root["note"] = "生成物, 请勿手工编辑; 重新生成: AGENTXX_UPDATE_WIRE_SCHEMA=1 agentxx_test "
                   "wire_schema";
    root["messages"] = std::move(messages);
    return root.dump(2) + "\n";
}

/// 生成人工阅读的字段文档
std::string buildSchemaDoc(const std::vector<WireSample>& samples) {
    std::string out;
    out += "# Wire 协议字段清单\n\n";
    out += "> 本文是**生成物**, 请勿手工编辑。字段与示例值的完整形态见\n";
    out += "> `agent/schema/wire-schema.json`。\n>\n";
    out += "> 重新生成: 设 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 运行测试模块 `wire_schema`\n";
    out += "> (生成后请人工 review diff 再提交)。\n>\n";
    out += "> 相关文档: [index.md](index.md) · [配置与设置边界](configuration.md)\n\n";
    out += fmt::format(
        "协议版本: `{}` · 消息类型数: {}\n\n",
        WireProtocol::kVersion,
        samples.size()
    );
    out += "字段类型按序列化后的 JSON 取值推导 (`array<T>` 表示数组, `object{...}` 展开一层\n";
    out += "字段); 省略的字段表示该字段可缺省 (取零值/默认值), 老对端不认识的新字段会被忽略。\n\n";

    out += "| # | 消息 | `type` | 字段 (JSON 类型) |\n";
    out += "|---:|---|---|---|\n";
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto& sample = samples[i];
        const auto  json   = utilxx_base::Json::parse(serialize(sample.message));
        std::string fields;
        for (const auto& [key, value] : json.items()) {
            if (!fields.empty()) {
                fields += ", ";
            }
            fields += fmt::format("`{}` {}", key, jsonTypeOf(value));
        }
        out += fmt::format(
            "| {} | {} | `{}` | {} |\n",
            i,
            sample.name,
            json.value("type", std::string{}),
            fields
        );
    }

    out += "\n## 说明\n\n";
    out += "- 每个 `type` 对应 `WireMessage` 变体的一个成员; 服务端按 `type` 分派, 未知\n";
    out += "  `type` 返回 `nullopt` (连接不断开)。\n";
    out += "- `delta` 里与具体 `type` 相关的字段: `streamRole` 只在 `stream_begin` 上出现\n";
    out += "  (段角色: assistant/think), `genPhase` 只在 `gen_status` 上出现 (waiting/\n";
    out += "  tool_call/done)。提示与中断表单也是 `insert_message` / `update_message`\n";
    out += "  的整条展示消息 (角色 tip / interrupt), 没有单独的提示增量。\n";
    out += "- `message` 是整条展示消息 (`insert_message` / `update_message`): 消息边界、正文、\n";
    out += "  工具参数与结果、成败、耗时、默认折叠都在这一条里; 文本增量 (`text_token` /\n";
    out += "  `thinking_token`) 只带追加的文本。\n";
    out += "- 文本增量的目标行就是 `msgId` 对应的那条: 通常是尾部流式项 (`stream_begin` 下发的 id);\n";
    out += "  同一模型步骤里思考/正文交错时, 目标是该角色**已落定**的行 (客户端按 id 追加到那一行,\n";
    out += "  不新开流式项), 见 [tui.md](tui.md) §2.19。\n";
    out += "- 请求必带 `requestId` 且必回一条 `reply` (同一个连接可以同时有多条未完成请求, 按\n";
    out += "  `requestId` 配对); 推送不带 `requestId`。\n";
    out += "- 地址: 会话级消息带 `agentId` + `sessionId`, agent 级带 `agentId`, 连接级不带地址。\n";
    out += "- `error.code` 取值见 `WireErrorCode`: not_handshaken / unknown_type / bad_frame /\n";
    out += "  internal (连接级错误); 请求失败走 `reply` 的 `reason` (取值见 `WireReplyReason`)。\n";
    out += "- 连接阶段取值见 `WireConnectionStage`: unhandshaken / ready / reconnecting /\n";
    out += "  draining (未握手前只接受 `hello`)。\n";
    out += "- 心跳 (`ping` / `pong`) 是裸 JSON, 不进入 `WireMessage` 变体。\n";
    return out;
}

std::string schemaPath() {
#ifdef AGENTXX_WIRE_SCHEMA_PATH
    return std::string{AGENTXX_WIRE_SCHEMA_PATH};
#else
    return {};
#endif
}

std::string schemaDocPath() {
#ifdef AGENTXX_WIRE_SCHEMA_DOC_PATH
    return std::string{AGENTXX_WIRE_SCHEMA_DOC_PATH};
#else
    return {};
#endif
}

} // namespace

TestResult testWireSchema() {
    g_ws_passed = 0;
    g_ws_failed = 0;

    const auto samples = wireSamples();

    // 覆盖度: 每条消息一个示例, 顺序与变体一致 (新增消息类型忘了补示例时立即失败)
    XX_TEST_EXPECT_EQ(samples.size(), std::variant_size_v<WireMessage>);
    for (size_t i = 0; i < samples.size(); ++i) {
        XX_TEST_EXPECT_EQ(samples[i].message.index(), i);
    }

    // 序列化后必须带非空 type, 且互不重复 (type 是分派键)
    std::vector<std::string> typeTags;
    for (const auto& sample : samples) {
        const auto json = utilxx_base::Json::parse(serialize(sample.message));
        const auto tag  = json.value("type", std::string{});
        XX_TEST_EXPECT_TRUE(!tag.empty());
        auto parsed = agentxx::agent::io::deserialize(serialize(sample.message));
        XX_TEST_EXPECT_TRUE(parsed.has_value());
        if (parsed.has_value()) {
            // 反序列化必须回到同一变体成员
            XX_TEST_EXPECT_EQ(parsed->index(), sample.message.index());
        }
        for (const auto& seen : typeTags) {
            XX_TEST_EXPECT_TRUE(seen != tag);
        }
        typeTags.push_back(tag);
    }

    // 生成物比对 (缺失即失败; 更新模式写回; 比对实现见 schema_artifact.h)
    const auto jsonText = buildSchemaJson(samples);
    const auto docText  = buildSchemaDoc(samples);
    const bool update   = agentxx::test::artifactUpdateMode("AGENTXX_UPDATE_WIRE_SCHEMA");

    const auto jsonPath = schemaPath();
    if (!jsonPath.empty()) {
        const auto check = agentxx::test::checkGeneratedArtifact(
            jsonPath,
            jsonText,
            update,
            "wire-schema.json",
            "AGENTXX_UPDATE_WIRE_SCHEMA"
        );
        XX_TEST_EXPECT_TRUE(check.ok);
        if (!check.ok) {
            TEST_FAIL << check.message << std::endl;
        } else if (update) {
            TEST_INFO << check.message << std::endl;
        }
    }
    const auto docPath = schemaDocPath();
    if (!docPath.empty()) {
        const auto check = agentxx::test::checkGeneratedArtifact(
            docPath,
            docText,
            update,
            "wire-protocol-fields.md",
            "AGENTXX_UPDATE_WIRE_SCHEMA"
        );
        XX_TEST_EXPECT_TRUE(check.ok);
        if (!check.ok) {
            TEST_FAIL << check.message << std::endl;
        } else if (update) {
            TEST_INFO << check.message << std::endl;
        }
    }

    // 生成内容本身的形状断言 (路径未注入时也校验)
    XX_TEST_EXPECT_TRUE(jsonText.find("\"messages\"") != std::string::npos);
    XX_TEST_EXPECT_TRUE(docText.find("| # | 消息 |") != std::string::npos);

    return TestResult{g_ws_passed, g_ws_failed};
}

} // namespace test
} // namespace agentxx
