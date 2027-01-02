/// test_wire_roundtrip —— Wire 协议 v6 消息往返与字段保真
///
/// 覆盖:
/// - 每条消息: `WsAgentIOTransport::serialize` → `deserialize` 后回到同一变体成员,
///   关键字段逐一比对 (含地址 agentId/sessionId、requestId、可选字段缺省、UTF-8 文本)
/// - 序列化幂等: 二次序列化得到同一 JSON (字段名/取值稳定)
/// - 带数据的应答 (`WireReply.data` 的 `WireData*` 结构) 各自往返
/// - 未知字段被忽略 (老客户端读新服务端消息不失败)、未知消息类型被拒绝
#include "agentxx-test/core/test_wire_roundtrip.h"

#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/io/ws_io_transport.h"
#include <string>
#include <variant>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_wr_passed = 0;
int g_wr_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_wr_passed
#define XX_TEST_FAILED g_wr_failed

namespace agentxx {
namespace test {

using namespace agentxx::agent;
using agentxx::agent::WsAgentIOTransport;

namespace {

/// 往返一次并断言结果 (失败时计入本模块失败数)
/// - 序列化 → 反序列化 → 再序列化, 断言两份 JSON 完全一致 (字段稳定, 便于对端缓存)
/// - 反序列化结果必须回到同一变体成员 (消息类型不变)
template<typename T>
T roundTrip(const T& msg) {
    const auto j1   = WsAgentIOTransport::serialize(WireMessage{msg});
    auto       back = WsAgentIOTransport::deserialize(j1);
    if (!back.has_value() || !std::holds_alternative<T>(back.value())) {
        ++g_wr_failed;
        return T{};
    }
    if (WsAgentIOTransport::serialize(back.value()) != j1) {
        ++g_wr_failed;
    } else {
        ++g_wr_passed;
    }
    return std::get<T>(back.value());
}

/// 应答 data 结构往返 (WireReply.data 里的载荷; 用各自的 toJson / fromJson)
template<typename Data, typename ToJson, typename FromJson>
Data roundTripData(const Data& data, ToJson toJson, FromJson fromJson) {
    const auto j    = toJson(data);
    const auto back = fromJson(j);
    if (toJson(back).dump() != j.dump()) {
        ++g_wr_failed;
    } else {
        ++g_wr_passed;
    }
    return back;
}

} // namespace

TestResult testWireRoundtrip() {
    g_wr_passed = 0;
    g_wr_failed = 0;

    // ---------------- 握手 ----------------

    {
        WireHelloAck ack;
        ack.ok              = true;
        ack.deviceId        = "device-42";
        ack.protocolVersion = WireProtocol::kVersion;
        ack.capabilities    = serverWireCapabilities();
        ack.plugins.push_back(WirePluginInfo{
            .name       = "agentxx_filesystem",
            .version    = "1.2.3",
            .interfaces = {"agentxx.agent.tools", "agentxx.agent.permission"},
        });
        ack.agents.push_back(WireAgentInfo{
            .agentId = "root",
            .name    = "主根",
            .owner   = {},
            .primary = true,
        });
        ack.agents.push_back(WireAgentInfo{
            .agentId = "ext:demo:1",
            .name    = "demo",
            .owner   = "agentxx_demo",
            .primary = false,
        });
        auto back = roundTrip(ack);
        XX_TEST_EXPECT_TRUE(back.ok);
        XX_TEST_EXPECT_EQ(back.deviceId, std::string{"device-42"});
        XX_TEST_EXPECT_EQ(back.plugins.size(), size_t{1});
        if (!back.plugins.empty()) {
            XX_TEST_EXPECT_EQ(back.plugins[0].name, std::string{"agentxx_filesystem"});
            XX_TEST_EXPECT_EQ(back.plugins[0].version, std::string{"1.2.3"});
            XX_TEST_EXPECT_EQ(back.plugins[0].interfaces.size(), size_t{2});
        }
        XX_TEST_EXPECT_EQ(back.agents.size(), size_t{2});
        if (back.agents.size() == 2) {
            XX_TEST_EXPECT_EQ(back.agents[0].agentId, std::string{"root"});
            XX_TEST_EXPECT_EQ(back.agents[0].name, std::string{"主根"});
            XX_TEST_EXPECT_TRUE(back.agents[0].primary);
            XX_TEST_EXPECT_EQ(back.agents[1].agentId, std::string{"ext:demo:1"});
            XX_TEST_EXPECT_EQ(back.agents[1].owner, std::string{"agentxx_demo"});
            XX_TEST_EXPECT_FALSE(back.agents[1].primary);
        }
        XX_TEST_EXPECT_EQ(back.protocolVersion, WireProtocol::kVersion);
        XX_TEST_EXPECT_EQ(back.capabilities.size(), serverWireCapabilities().size());
        XX_TEST_EXPECT_EQ(back.error, std::string{});
    }

    // ---------------- 握手: 协议版本与能力 ----------------

    {
        WireHello hello;
        hello.token           = "tok";
        hello.protocolVersion = WireProtocol::kVersion;
        hello.capabilities    = {
            std::string{WireProtocol::kCapInputDelivery},
            std::string{WireProtocol::kCapUiForm},
        };
        auto back = roundTrip(hello);
        XX_TEST_EXPECT_EQ(back.token, std::string{"tok"});
        XX_TEST_EXPECT_EQ(back.protocolVersion, WireProtocol::kVersion);
        XX_TEST_EXPECT_EQ(back.capabilities.size(), size_t{2});

        // 老客户端 (缺字段): 版本 0、能力空 (服务端按版本检查拒绝)
        auto legacyJson
            = utilxx_base::Json::parse(WsAgentIOTransport::serialize(WireMessage{hello}));
        legacyJson.erase("protocolVersion");
        legacyJson.erase("capabilities");
        auto legacyBack = WsAgentIOTransport::deserialize(legacyJson.dump());
        XX_TEST_EXPECT_TRUE(legacyBack.has_value());
        if (legacyBack.has_value()) {
            auto* legacy = std::get_if<WireHello>(&legacyBack.value());
            XX_TEST_EXPECT_TRUE(legacy != nullptr);
            if (legacy != nullptr) {
                XX_TEST_EXPECT_EQ(legacy->protocolVersion, 0);
                XX_TEST_EXPECT_TRUE(legacy->capabilities.empty());
            }
        }

        // 服务端拒绝: 版本更高时给出可读原因 (不静默降级)
        auto rejectJson = WsAgentIOTransport::serialize(WireMessage{
            WireHelloAck{
                         .ok              = false,
                         .error           = "client protocol version 99 is newer than server version 6",
                         .protocolVersion = WireProtocol::kVersion,
                         .capabilities    = serverWireCapabilities(),
                         }
        });
        auto rejectBack = WsAgentIOTransport::deserialize(rejectJson);
        XX_TEST_EXPECT_TRUE(rejectBack.has_value());
        if (rejectBack.has_value()) {
            auto* reject = std::get_if<WireHelloAck>(&rejectBack.value());
            XX_TEST_EXPECT_TRUE(reject != nullptr);
            if (reject != nullptr) {
                XX_TEST_EXPECT_FALSE(reject->ok);
                XX_TEST_EXPECT_TRUE(reject->error.find("99") != std::string::npos);
                XX_TEST_EXPECT_EQ(reject->protocolVersion, WireProtocol::kVersion);
            }
        }
    }

    // ---------------- 协议版本协商 (两侧共用一份判定) ----------------

    {
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(WireProtocol::kVersion)
                            == WireProtocol::VersionCheck::Ok);
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(WireProtocol::kMinVersion)
                            == WireProtocol::VersionCheck::Ok);
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(WireProtocol::kVersion + 1)
                            == WireProtocol::VersionCheck::TooNew);
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(WireProtocol::kMinVersion - 1)
                            == WireProtocol::VersionCheck::TooOld);
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(0) == WireProtocol::VersionCheck::TooOld);
        // v7 起不保留 v6 及更早的兼容路径
        XX_TEST_EXPECT_EQ(WireProtocol::kVersion, 7);
        XX_TEST_EXPECT_EQ(WireProtocol::kMinVersion, 7);
        XX_TEST_EXPECT_TRUE(WireProtocol::checkVersion(6) == WireProtocol::VersionCheck::TooOld);

        const auto tooNew = WireProtocol::versionRejectReason(
            WireProtocol::VersionCheck::TooNew,
            WireProtocol::kVersion + 1
        );
        XX_TEST_EXPECT_TRUE(tooNew.find("newer") != std::string::npos);
        XX_TEST_EXPECT_TRUE(
            tooNew.find(std::to_string(WireProtocol::kVersion + 1)) != std::string::npos
        );
        const auto tooOld = WireProtocol::versionRejectReason(
            WireProtocol::VersionCheck::TooOld,
            1
        );
        XX_TEST_EXPECT_TRUE(tooOld.find("older") != std::string::npos);
        XX_TEST_EXPECT_TRUE(tooOld.find("minimum") != std::string::npos);
        XX_TEST_EXPECT_TRUE(
            WireProtocol::versionRejectReason(WireProtocol::VersionCheck::Ok, WireProtocol::kVersion)
                .empty()
        );
    }

    // ---------------- 统一应答 (reply) ----------------

    {
        // 成功应答带数据
        WireReply ok;
        ok.requestId = 52;
        ok.ok    = true;
        ok.data  = utilxx_base::Json{{"model", "m2"}};
        auto back = roundTrip(ok);
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{52});
        XX_TEST_EXPECT_TRUE(back.ok);
        XX_TEST_EXPECT_EQ(back.data.value("model", std::string{}), std::string{"m2"});
        XX_TEST_EXPECT_TRUE(back.reason.empty());
        XX_TEST_EXPECT_TRUE(back.error.empty());

        // 失败应答带机器可读原因
        WireReply fail;
        fail.requestId  = 51;
        fail.ok     = false;
        fail.reason = std::string{WireReplyReason::ModelNotFound};
        fail.error  = "model 'x' is not registered";
        auto failBack = roundTrip(fail);
        XX_TEST_EXPECT_EQ(failBack.requestId, uint64_t{51});
        XX_TEST_EXPECT_FALSE(failBack.ok);
        XX_TEST_EXPECT_EQ(failBack.reason, std::string{WireReplyReason::ModelNotFound});
        XX_TEST_EXPECT_EQ(failBack.error, std::string{"model 'x' is not registered"});

        // 失败但没写 reason: 序列化时补 internal (不会写出空串)
        const auto bare
            = io::toJson(WireReply{.requestId = 53, .ok = false});
        XX_TEST_EXPECT_EQ(
            bare.value("reason", std::string{}),
            std::string{WireReplyReason::Internal}
        );
    }

    // ---------------- 错误对象 / 日志 ----------------

    {
        WireError e;
        e.code    = std::string{WireErrorCode::UnknownType};
        e.message = "unknown message type 'x'";
        auto back = roundTrip(e);
        XX_TEST_EXPECT_EQ(back.code, std::string{WireErrorCode::UnknownType});
        XX_TEST_EXPECT_EQ(back.message, e.message);
    }
    {
        auto back = roundTrip(WireLog{.level = 3, .message = "警告: 磁盘写入失败"});
        XX_TEST_EXPECT_EQ(back.level, 3);
        XX_TEST_EXPECT_EQ(back.message, std::string{"警告: 磁盘写入失败"});
    }

    // ---------------- 进程级广播 / 根清单 ----------------

    {
        WireBroadcastWatch w;
        w.requestId   = 9;
        w.watch   = {"agentxx.client.ui.theme"};
        w.unwatch = {"agentxx.client.ui.old"};
        auto back = roundTrip(w);
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{9});
        XX_TEST_EXPECT_EQ(back.watch.size(), size_t{1});
        XX_TEST_EXPECT_EQ(back.unwatch.size(), size_t{1});
    }
    {
        auto back = roundTrip(
            WireBroadcastValue{.topic = "agentxx.client.ui.theme", .data = "\"dark\""}
        );
        XX_TEST_EXPECT_EQ(back.topic, std::string{"agentxx.client.ui.theme"});
        XX_TEST_EXPECT_EQ(back.data, std::string{"\"dark\""});
    }
    {
        WireAgentList list;
        list.agents.push_back(WireAgentInfo{.agentId = "root", .primary = true});
        auto back = roundTrip(list);
        XX_TEST_EXPECT_EQ(back.agents.size(), size_t{1});
        if (!back.agents.empty()) {
            XX_TEST_EXPECT_EQ(back.agents[0].agentId, std::string{"root"});
            XX_TEST_EXPECT_TRUE(back.agents[0].primary);
        }
    }

    // ---------------- 关注会话 (session_focus / session_unfocus) ----------------

    {
        WireSessionFocus focus;
        focus.agentId      = "root";
        focus.sessionId    = "sess-中文-1";
        focus.requestId        = 3;
        focus.lastSeq      = 42;
        focus.afterViewSeq = 128;
        focus.historyTail  = 0;
        focus.language     = "zh-cn";
        auto back          = roundTrip(focus);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"sess-中文-1"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{3});
        XX_TEST_EXPECT_EQ(back.lastSeq, uint64_t{42});
        XX_TEST_EXPECT_EQ(back.afterViewSeq, uint64_t{128});
        XX_TEST_EXPECT_EQ(back.historyTail, int32_t{0});
        XX_TEST_EXPECT_EQ(back.language, std::string{"zh-cn"});

        // 未声明尾窗条数时解出 -1 (用服务端默认值)
        WireSessionFocus bare;
        bare.sessionId = "s2";
        XX_TEST_EXPECT_EQ(roundTrip(bare).historyTail, int32_t{-1});
    }
    {
        auto back = roundTrip(WireSessionUnfocus{.agentId = "root", .sessionId = "s1", .requestId = 4});
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{4});
    }

    // ---------------- 应答 data: 关注 / 输入 / 模型 ----------------

    {
        const auto back = roundTripData(
            WireDataFocus{.workDir = "D:/work/项目", .title = "标题"},
            io::replyDataFocusToJson,
            io::replyDataFocusFromJson
        );
        XX_TEST_EXPECT_EQ(back.workDir, std::string{"D:/work/项目"});
        XX_TEST_EXPECT_EQ(back.title, std::string{"标题"});
    }
    {
        const auto back = roundTripData(
            WireDataUserInput{
                               .status   = std::string{InputStatus::Steered},
                               .delivery = std::string{InputDelivery::NextStep},
                               .itemId   = "i-9",
                               .reason   = std::string{InputRejectReason::EmptyContent},
                               .detail   = "输入为空: 请填写内容",
                               },
            io::replyDataUserInputToJson,
            io::replyDataUserInputFromJson
        );
        XX_TEST_EXPECT_EQ(back.status, std::string{InputStatus::Steered});
        XX_TEST_EXPECT_EQ(back.delivery, std::string{InputDelivery::NextStep});
        XX_TEST_EXPECT_EQ(back.itemId, std::string{"i-9"});
        XX_TEST_EXPECT_EQ(back.reason, std::string{InputRejectReason::EmptyContent});
        XX_TEST_EXPECT_EQ(back.detail, std::string{"输入为空: 请填写内容"});
    }
    {
        const auto back = roundTripData(
            WireDataModel{.model = "claude-y"},
            io::replyDataModelToJson,
            io::replyDataModelFromJson
        );
        XX_TEST_EXPECT_EQ(back.model, std::string{"claude-y"});
    }
    {
        const auto back = roundTripData(
            WireDataPermission{.accessPolicy = "allow"},
            io::replyDataPermissionToJson,
            io::replyDataPermissionFromJson
        );
        XX_TEST_EXPECT_EQ(back.accessPolicy, std::string{"allow"});
    }
    {
        const auto back = roundTripData(
            WireDataName{.name = "本机 ollama"},
            io::replyDataNameToJson,
            io::replyDataNameFromJson
        );
        XX_TEST_EXPECT_EQ(back.name, std::string{"本机 ollama"});
    }
    {
        const auto back = roundTripData(
            WireDataTitle{.title = "新标题"},
            io::replyDataTitleToJson,
            io::replyDataTitleFromJson
        );
        XX_TEST_EXPECT_EQ(back.title, std::string{"新标题"});
    }

    // ---------------- 会话列表 / 改名 ----------------

    {
        WireListSessions req;
        req.agentId  = "root";
        req.beforeMs = 1700000000000LL;
        req.beforeId = "s10";
        req.limit    = 20;
        req.keyword  = "重构 计划";
        req.kinds    = {"agent", "subagent"};
        req.requestId    = 7;
        auto back    = roundTrip(req);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.beforeMs, 1700000000000LL);
        XX_TEST_EXPECT_EQ(back.beforeId, std::string{"s10"});
        XX_TEST_EXPECT_EQ(back.limit, uint32_t{20});
        XX_TEST_EXPECT_EQ(back.keyword, std::string{"重构 计划"});
        XX_TEST_EXPECT_EQ(back.kinds.size(), size_t{2});
        if (back.kinds.size() == 2) {
            XX_TEST_EXPECT_EQ(back.kinds[1], std::string{"subagent"});
        }
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{7});
    }
    {
        WireDataSessionList list;
        list.totalCount = 3;
        list.hasMore    = true;
        list.totalBytes = 4096;
        SessionInfo info;
        info.sessionId        = "s10";
        info.title            = "会话标题";
        info.lastActiveMs     = 1700000000000LL;
        info.kind             = "subagent";
        info.agentType        = "agentxx.agent_task";
        info.creatorSessionId = "main-1";
        info.snippet          = "...命中片段...";
        list.sessions.push_back(std::move(info));
        const auto back = roundTripData(
            list,
            io::replyDataSessionListToJson,
            io::replyDataSessionListFromJson
        );
        XX_TEST_EXPECT_EQ(back.sessions.size(), size_t{1});
        XX_TEST_EXPECT_EQ(back.totalCount, uint64_t{3});
        XX_TEST_EXPECT_TRUE(back.hasMore);
        XX_TEST_EXPECT_EQ(back.totalBytes, uint64_t{4096});
        if (!back.sessions.empty()) {
            XX_TEST_EXPECT_EQ(back.sessions[0].sessionId, std::string{"s10"});
            XX_TEST_EXPECT_EQ(back.sessions[0].title, std::string{"会话标题"});
            XX_TEST_EXPECT_EQ(back.sessions[0].snippet, std::string{"...命中片段..."});
            XX_TEST_EXPECT_EQ(back.sessions[0].lastActiveMs, int64_t{1700000000000LL});
            XX_TEST_EXPECT_EQ(back.sessions[0].kind, std::string{"subagent"});
            XX_TEST_EXPECT_EQ(back.sessions[0].agentType, std::string{"agentxx.agent_task"});
            XX_TEST_EXPECT_EQ(back.sessions[0].creatorSessionId, std::string{"main-1"});
        }
    }
    {
        auto rename = roundTrip(
            WireRenameSession{.agentId = "root", .sessionId = "s11", .title = "新标题", .requestId = 8}
        );
        XX_TEST_EXPECT_EQ(rename.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(rename.sessionId, std::string{"s11"});
        XX_TEST_EXPECT_EQ(rename.title, std::string{"新标题"});
        XX_TEST_EXPECT_EQ(rename.requestId, uint64_t{8});
    }

    // ---------------- 模型清单 / 当前模型 / 权限状态 ----------------

    {
        WireModelList list;
        list.agentId = "root";
        list.models  = {"gpt-x", "claude-y"};
        list.capabilities.push_back(ModelCapabilityInfo{
            .name       = "gpt-x",
            .imageInput = true,
            .audioInput = false,
            .videoInput = false,
        });
        auto back = roundTrip(list);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.models.size(), size_t{2});
        XX_TEST_EXPECT_EQ(back.capabilities.size(), size_t{1});
        if (!back.capabilities.empty()) {
            XX_TEST_EXPECT_EQ(back.capabilities[0].name, std::string{"gpt-x"});
            XX_TEST_EXPECT_TRUE(back.capabilities[0].imageInput);
            XX_TEST_EXPECT_FALSE(back.capabilities[0].audioInput);
            XX_TEST_EXPECT_TRUE(back.capabilities[0].hasMultimodalInput());
        }
    }
    {
        auto back = roundTrip(
            WireModelInfo{.agentId = "root", .sessionId = "s1", .currentModel = "gpt-x"}
        );
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.currentModel, std::string{"gpt-x"});
    }
    {
        auto back = roundTrip(WireSelectModel{
            .agentId   = "root",
            .sessionId = "s2",
            .model     = "claude-y",
            .requestId     = 42,
        });
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s2"});
        XX_TEST_EXPECT_EQ(back.model, std::string{"claude-y"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{42});
    }
    {
        auto on = roundTrip(WireSetAccessPolicy{
            .agentId      = "root",
            .accessPolicy = "allow",
            .requestId    = 11,
        });
        XX_TEST_EXPECT_EQ(on.accessPolicy, std::string{"allow"});
        XX_TEST_EXPECT_EQ(on.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(on.requestId, uint64_t{11});
        // 带 sessionId 时写的是该会话的覆盖
        auto scoped = roundTrip(WireSetAccessPolicy{
            .agentId      = "root",
            .sessionId    = "sess-1",
            .accessPolicy = "inherit",
        });
        XX_TEST_EXPECT_EQ(scoped.sessionId, std::string{"sess-1"});
        XX_TEST_EXPECT_EQ(scoped.accessPolicy, std::string{"inherit"});
        auto st = roundTrip(WirePermissionState{.agentId = "root", .accessPolicy = "deny"});
        XX_TEST_EXPECT_EQ(st.accessPolicy, std::string{"deny"});
        XX_TEST_EXPECT_EQ(st.agentId, std::string{"root"});
    }

    // ---------------- 新增 / 删除模型配置 ----------------

    {
        WireModelAdd m;
        m.agentId                  = "root";
        m.sessionId                = "s8";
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
        m.requestId = 12;
        auto back = roundTrip(m);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s8"});
        XX_TEST_EXPECT_EQ(back.name, std::string{"本机 ollama"});
        XX_TEST_EXPECT_EQ(back.baseUrl, std::string{"http://127.0.0.1:11434/v1"});
        XX_TEST_EXPECT_EQ(back.modelContextMaxToken, uint64_t{131072});
        XX_TEST_EXPECT_EQ(back.maxConcurrentConnections, uint64_t{3});
        XX_TEST_EXPECT_EQ(back.connectTimeoutSeconds, int32_t{8});
        XX_TEST_EXPECT_EQ(back.sslVerify, int8_t{0});
        XX_TEST_EXPECT_TRUE(back.sendThinking);
        XX_TEST_EXPECT_FALSE(back.requestReasoningSummary);
        XX_TEST_EXPECT_TRUE(back.imageInput);
        XX_TEST_EXPECT_EQ(back.extraApiConfig.value("k", 0), 1);
        XX_TEST_EXPECT_EQ(back.extraHeaders.value("H", std::string{}), std::string{"v"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{12});
    }
    {
        auto back = roundTrip(
            WireModelRemove{.agentId = "root", .sessionId = "s8", .name = "旧模型", .requestId = 13}
        );
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.name, std::string{"旧模型"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{13});
    }

    // ---------------- 客户端注册的 host tool ----------------

    {
        WireHostToolRegister reg;
        reg.agentId = "root";
        reg.tools.push_back(WireHostToolInfo{
            .name          = "host_fs_read",
            .description   = "读取主程序侧的文件",
            .inputSchema   = utilxx_base::Json{{"type", "object"}},
            .timeoutSec    = 30,
            .maxConcurrent = 4,
        });
        reg.requestId = 14;
        auto back = roundTrip(reg);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.tools.size(), size_t{1});
        if (!back.tools.empty()) {
            XX_TEST_EXPECT_EQ(back.tools[0].name, std::string{"host_fs_read"});
            XX_TEST_EXPECT_EQ(back.tools[0].description, std::string{"读取主程序侧的文件"});
            XX_TEST_EXPECT_EQ(back.tools[0].timeoutSec, uint32_t{30});
            XX_TEST_EXPECT_EQ(back.tools[0].maxConcurrent, uint32_t{4});
            XX_TEST_EXPECT_EQ(back.tools[0].inputSchema.value("type", std::string{}), std::string{"object"});
        }
    }
    {
        auto back = roundTrip(WireHostToolUnregister{
            .agentId = "root",
            .names   = {"host_fs_read"},
            .requestId   = 15,
        });
        XX_TEST_EXPECT_EQ(back.names.size(), size_t{1});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{15});
    }
    {
        // 服务端发起的 host tool 调用: 用 requestId 配对, 客户端回 reply
        auto back = roundTrip(WireHostToolCall{
            .requestId     = 77,
            .agentId   = "root",
            .sessionId = "s1",
            .name      = "host_fs_read",
            .argsJson  = R"({"path":"a.txt"})",
            .timeoutSec = 10,
        });
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{77});
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.name, std::string{"host_fs_read"});
        XX_TEST_EXPECT_EQ(back.argsJson, std::string{R"({"path":"a.txt"})"});
        XX_TEST_EXPECT_EQ(back.timeoutSec, uint32_t{10});

        const auto result = roundTripData(
            WireDataHostToolResult{.result = utilxx_base::Json{{"text", "ok"}}},
            io::replyDataHostToolResultToJson,
            io::replyDataHostToolResultFromJson
        );
        XX_TEST_EXPECT_EQ(result.result.value("text", std::string{}), std::string{"ok"});
    }
    {
        WireDataHostToolRegister reg;
        reg.registered = {"a", "b"};
        reg.failed.push_back(WireDataHostToolRegister::Failed{.name = "c", .error = "dup"});
        const auto back = roundTripData(
            reg,
            io::replyDataHostToolRegisterToJson,
            io::replyDataHostToolRegisterFromJson
        );
        XX_TEST_EXPECT_EQ(back.registered.size(), size_t{2});
        XX_TEST_EXPECT_EQ(back.failed.size(), size_t{1});
        if (!back.failed.empty()) {
            XX_TEST_EXPECT_EQ(back.failed[0].name, std::string{"c"});
            XX_TEST_EXPECT_EQ(back.failed[0].error, std::string{"dup"});
        }
        const auto unreg = roundTripData(
            WireDataHostToolUnregister{.removed = {"a"}},
            io::replyDataHostToolUnregisterToJson,
            io::replyDataHostToolUnregisterFromJson
        );
        XX_TEST_EXPECT_EQ(unreg.removed.size(), size_t{1});
    }

    // ---------------- 插件数据 ----------------

    {
        auto p = roundTrip(WirePluginData{
            .agentId = "root",
            .topic   = "plugin.agentxx_codegraph.status",
            .data    = R"({"ok":true})",
        });
        XX_TEST_EXPECT_EQ(p.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(p.topic, std::string{"plugin.agentxx_codegraph.status"});
        XX_TEST_EXPECT_EQ(p.data, std::string{R"({"ok":true})"});
    }
    {
        auto p = roundTrip(WirePluginDataUp{
            .agentId = "root",
            .topic   = "agentxx.client.host.client_interfaces",
            .data    = R"({"interfaces":["ui"]})",
            .requestId   = 16,
        });
        XX_TEST_EXPECT_EQ(p.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(p.topic, std::string{"agentxx.client.host.client_interfaces"});
        XX_TEST_EXPECT_EQ(p.requestId, uint64_t{16});
    }

    // ---------------- 组件信息 ----------------

    {
        auto back = roundTrip(WireGetAppendComponentInfo{.agentId = "root", .requestId = 17});
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{17});
    }
    {
        WireDataAppendComponents info;
        AppendComponentNotification n;
        n.type         = AppendComponentNotification::Type::Plugin;
        n.name         = "agentxx_filesystem";
        n.success      = true;
        n.errorMessage = "";
        info.notifications.push_back(std::move(n));
        AppendComponentNotification failed;
        failed.type         = AppendComponentNotification::Type::Mcp;
        failed.name         = "broken-mcp";
        failed.success      = false;
        failed.errorMessage = "connect failed";
        info.notifications.push_back(std::move(failed));
        const auto back = roundTripData(
            info,
            io::replyDataAppendComponentsToJson,
            io::replyDataAppendComponentsFromJson
        );
        XX_TEST_EXPECT_EQ(back.notifications.size(), size_t{2});
        if (back.notifications.size() == 2) {
            XX_TEST_EXPECT_TRUE(
                back.notifications[0].type == AppendComponentNotification::Type::Plugin
            );
            XX_TEST_EXPECT_EQ(back.notifications[0].name, std::string{"agentxx_filesystem"});
            XX_TEST_EXPECT_TRUE(back.notifications[0].success);
            XX_TEST_EXPECT_FALSE(back.notifications[1].success);
            XX_TEST_EXPECT_EQ(back.notifications[1].errorMessage, std::string{"connect failed"});
        }
    }

    // ---------------- 用户输入 / 取消 / 队列 ----------------

    {
        WireUserInput input;
        input.agentId   = "root";
        input.sessionId = "s5";
        input.text      = "插话内容";
        input.model     = "gpt-x";
        input.delivery  = std::string{InputDelivery::NextStep};
        input.requestId     = 77;
        auto back       = roundTrip(input);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s5"});
        XX_TEST_EXPECT_EQ(back.text, std::string{"插话内容"});
        XX_TEST_EXPECT_EQ(back.model, std::string{"gpt-x"});
        XX_TEST_EXPECT_EQ(back.delivery, std::string{InputDelivery::NextStep});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{77});

        // 不带 delivery: 解析为空串, 规范化后按 next-turn 处理
        auto legacy = io::userInputFromJson(utilxx_base::Json{
            {"type",      io::MsgType::UserInput},
            {"agentId",   "root"               },
            {"sessionId", "s5"                 },
            {"text",      "legacy"             },
        });
        XX_TEST_EXPECT_TRUE(legacy.delivery.empty());
        XX_TEST_EXPECT_EQ(legacy.requestId, uint64_t{0});
        XX_TEST_EXPECT_EQ(
            std::string{InputDelivery::normalize(legacy.delivery)},
            std::string{InputDelivery::NextTurn}
        );
    }
    {
        auto back = roundTrip(WireCancel{.agentId = "root", .sessionId = "s5", .requestId = 18});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s5"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{18});
    }
    {
        WireMessageQueueUpdate up;
        up.agentId   = "root";
        up.sessionId = "s5";
        up.state     = "paused";
        MessageQueueItem item;
        item.id          = "q1";
        item.text        = "排队消息";
        item.model       = "gpt-x";
        item.createdAtMs = 1700000000999LL;
        item.delivery    = "next-turn";
        item.recovered   = true;
        up.items.push_back(std::move(item));
        auto back = roundTrip(up);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s5"});
        XX_TEST_EXPECT_EQ(back.state, std::string{"paused"});
        XX_TEST_EXPECT_EQ(back.items.size(), size_t{1});
        if (!back.items.empty()) {
            XX_TEST_EXPECT_EQ(back.items[0].id, std::string{"q1"});
            XX_TEST_EXPECT_EQ(back.items[0].text, std::string{"排队消息"});
            XX_TEST_EXPECT_EQ(back.items[0].createdAtMs, 1700000000999LL);
            XX_TEST_EXPECT_EQ(back.items[0].delivery, std::string{"next-turn"});
            XX_TEST_EXPECT_TRUE(back.items[0].recovered);
        }
    }
    {
        auto back = roundTrip(WireClearMessageQueue{.agentId = "root", .sessionId = "s5", .requestId = 19});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s5"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{19});
    }
    {
        auto back = roundTrip(WireRemoveQueueItem{
            .agentId   = "root",
            .sessionId = "s5",
            .itemId    = "q1",
            .requestId     = 20,
        });
        XX_TEST_EXPECT_EQ(back.itemId, std::string{"q1"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{20});
    }
    {
        auto back = roundTrip(WireInterruptAndRunNext{.agentId = "root", .sessionId = "s5", .requestId = 21});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s5"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{21});
    }
    {
        // 队列状态文本往返
        XX_TEST_EXPECT_EQ(
            std::string{sessionQueueStateText(SessionQueueState::Paused)},
            std::string{"paused"}
        );
        XX_TEST_EXPECT_TRUE(sessionQueueStateFromText("draining") == SessionQueueState::Draining);
        XX_TEST_EXPECT_TRUE(sessionQueueStateFromText("bogus") == SessionQueueState::Idle);
    }

    // ---------------- 中断 ----------------

    {
        WirePendingInterrupt item;
        item.agentId     = "root";
        item.sessionId   = "s6";
        item.interruptId = 42;
        item.agentType   = "agent_task";
        item.sessionTitle = "fix build";
        item.node        = "xx_Toolcall";
        item.handle      = "permission";
        item.argJson     = R"({"tool_name":"x"})";
        item.createdAtMs = 1700000000000LL;
        item.deadlineMs  = 1700000060000LL;
        WirePendingInterrupts list;
        list.revision = 7;
        list.items.push_back(item);
        auto back = roundTrip(list);
        XX_TEST_EXPECT_EQ(back.revision, uint64_t{7});
        XX_TEST_EXPECT_EQ(back.items.size(), size_t{1});
        XX_TEST_EXPECT_EQ(back.items[0].agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.items[0].sessionId, std::string{"s6"});
        XX_TEST_EXPECT_EQ(back.items[0].interruptId, int64_t{42});
        XX_TEST_EXPECT_EQ(back.items[0].agentType, std::string{"agent_task"});
        XX_TEST_EXPECT_EQ(back.items[0].sessionTitle, std::string{"fix build"});
        XX_TEST_EXPECT_EQ(back.items[0].node, std::string{"xx_Toolcall"});
        XX_TEST_EXPECT_EQ(back.items[0].handle, std::string{"permission"});
        XX_TEST_EXPECT_EQ(back.items[0].argJson, std::string{R"({"tool_name":"x"})"});
        XX_TEST_EXPECT_EQ(back.items[0].createdAtMs, int64_t{1700000000000LL});
        XX_TEST_EXPECT_EQ(back.items[0].deadlineMs, int64_t{1700000060000LL});
    }
    {
        WireInterruptResponse resp;
        resp.agentId     = "root";
        resp.sessionId   = "s6";
        resp.interruptId = 42;
        resp.result      = utilxx_base::Json{
            {"allow", "true"}
        };
        resp.requestId = 22;
        auto back  = roundTrip(resp);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s6"});
        XX_TEST_EXPECT_EQ(back.interruptId, int64_t{42});
        XX_TEST_EXPECT_EQ(back.result.value("allow", std::string{}), std::string{"true"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{22});
        XX_TEST_EXPECT_FALSE(back.canceled); // 缺省 false: 老对端不带该字段
    }
    {
        // 用户取消整份表单: canceled 标志往返
        WireInterruptResponse resp;
        resp.agentId     = "root";
        resp.sessionId   = "s6";
        resp.interruptId = 43;
        resp.result      = utilxx_base::Json::object();
        resp.requestId       = 23;
        resp.canceled    = true;
        auto back        = roundTrip(resp);
        XX_TEST_EXPECT_EQ(back.interruptId, int64_t{43});
        XX_TEST_EXPECT_TRUE(back.canceled);
    }

    // ---------------- 上下文相关请求 / 应答 ----------------

    {
        auto back = roundTrip(WireGetContext{
            .agentId   = "root",
            .sessionId = "s1",
            .tail      = 20,
            .requestId     = 44,
        });
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.tail, uint32_t{20});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{44});
    }
    {
        auto back = roundTrip(WireCompactContext{.agentId = "root", .sessionId = "s3", .requestId = 45});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s3"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{45});
    }
    {
        WireDataContextMessages m;
        m.messages = utilxx_base::Json::array({
            utilxx_base::Json{{"role", "system"}, {"content", "sys"}   },
            utilxx_base::Json{{"role", "user"},   {"content", "你好"}},
        });
        const auto back = roundTripData(
            m,
            io::replyDataContextMessagesToJson,
            io::replyDataContextMessagesFromJson
        );
        XX_TEST_EXPECT_EQ(back.messages.size(), size_t{2});
        if (back.messages.size() == 2) {
            XX_TEST_EXPECT_EQ(
                back.messages[1].value("content", std::string{}),
                std::string{"你好"}
            );
        }
    }

    // ---------------- 历史分页 ----------------

    {
        WireGetViewMessages req;
        req.agentId     = "root";
        req.sessionId   = "s4";
        req.beforeIndex = 512;
        req.count       = 100;
        req.requestId       = 46;
        auto back       = roundTrip(req);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s4"});
        XX_TEST_EXPECT_EQ(back.beforeIndex, uint64_t{512});
        XX_TEST_EXPECT_EQ(back.count, uint32_t{100});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{46});
    }
    {
        WireDataViewMessages page;
        page.startIndex = 412;
        page.totalCount = 512;
        page.messages.push_back(ViewMessage::makeText(ViewMessage::Role::User, "hi", 111, 222));
        page.messages.push_back(ViewMessage::makeText(ViewMessage::Role::Assistant, "hello"));
        const auto back = roundTripData(
            page,
            io::replyDataViewMessagesToJson,
            io::replyDataViewMessagesFromJson
        );
        XX_TEST_EXPECT_EQ(back.startIndex, uint64_t{412});
        XX_TEST_EXPECT_EQ(back.totalCount, uint64_t{512});
        XX_TEST_EXPECT_EQ(back.messages.size(), size_t{2});
        if (back.messages.size() == 2) {
            XX_TEST_EXPECT_TRUE(back.messages[0].role == ViewMessage::Role::User);
            XX_TEST_EXPECT_EQ(back.messages[0].text, std::string{"hi"});
            XX_TEST_EXPECT_EQ(back.messages[0].startTimeMs, 111);
            XX_TEST_EXPECT_EQ(back.messages[0].durationMs, 222);
            XX_TEST_EXPECT_TRUE(back.messages[1].role == ViewMessage::Role::Assistant);
        }
    }

    // ---------------- 目录列举 ----------------

    {
        WireListDir req;
        req.agentId           = "root";
        req.sessionId         = "s4";
        req.requestId             = 7;
        req.path              = "D:/素材";
        req.allowedExtensions = {"png", "jpg"};
        auto back             = roundTrip(req);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s4"});
        XX_TEST_EXPECT_EQ(back.requestId, uint64_t{7});
        XX_TEST_EXPECT_EQ(back.path, std::string{"D:/素材"});
        XX_TEST_EXPECT_EQ(back.allowedExtensions.size(), size_t{2});
    }
    {
        WireDataListDir r;
        r.currentDir = "D:/素材";
        r.parentDir  = "D:/";
        WireDirEntry e;
        e.name      = "图.png";
        e.fullPath  = "D:/素材/图.png";
        e.sizeBytes = 1024;
        e.isDir     = false;
        e.supported = true;
        e.mediaType = MediaType::Image;
        r.entries.push_back(std::move(e));
        const auto back = roundTripData(
            r,
            io::replyDataListDirToJson,
            io::replyDataListDirFromJson
        );
        XX_TEST_EXPECT_EQ(back.currentDir, std::string{"D:/素材"});
        XX_TEST_EXPECT_EQ(back.parentDir, std::string{"D:/"});
        XX_TEST_EXPECT_EQ(back.entries.size(), size_t{1});
        if (!back.entries.empty()) {
            XX_TEST_EXPECT_EQ(back.entries[0].name, std::string{"图.png"});
            XX_TEST_EXPECT_EQ(back.entries[0].sizeBytes, uint64_t{1024});
            XX_TEST_EXPECT_TRUE(back.entries[0].mediaType == MediaType::Image);
        }
    }

    // ---------------- 会话级推送: 增量 / 同步 / 轮次 / 统计 ----------------

    {
        WireDelta d;
        d.type      = WireDelta::Type::TextToken;
        d.agentId   = "root";
        d.sessionId = "s1";
        d.seq       = 7;
        d.text      = "你好";
        d.msgId     = "m-1";
        d.nodeName  = "llm";
        auto back   = roundTrip(d);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.seq, uint64_t{7});
        XX_TEST_EXPECT_EQ(back.text, std::string{"你好"});
        XX_TEST_EXPECT_EQ(back.msgId, std::string{"m-1"});
        XX_TEST_EXPECT_TRUE(back.type == WireDelta::Type::TextToken);
    }
    {
        WireSyncPayload p;
        p.agentId       = "root";
        p.sessionId     = "s1";
        p.fromIndex     = 12;
        p.totalMessages = 20;
        p.deltaSeq      = 33;
        p.queueState    = "running";
        p.lastViewSeq   = 99;
        p.incremental   = true;
        p.messages.push_back(ViewMessage::makeText(ViewMessage::Role::User, "hi"));
        auto back = roundTrip(p);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.fromIndex, uint64_t{12});
        XX_TEST_EXPECT_EQ(back.totalMessages, uint64_t{20});
        XX_TEST_EXPECT_EQ(back.deltaSeq, uint64_t{33});
        XX_TEST_EXPECT_EQ(back.queueState, std::string{"running"});
        XX_TEST_EXPECT_EQ(back.lastViewSeq, uint64_t{99});
        XX_TEST_EXPECT_TRUE(back.incremental);
        XX_TEST_EXPECT_EQ(back.messages.size(), size_t{1});
    }
    {
        WireTurnResult r;
        r.agentId      = "root";
        r.sessionId    = "s1";
        r.errorMessage = "取消: 用户中止";
        r.startTimeMs  = 1700000000123LL;
        r.durationMs   = 4567;
        r.hasError     = true;
        r.interrupted  = true;
        auto back      = roundTrip(r);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.errorMessage, std::string{"取消: 用户中止"});
        XX_TEST_EXPECT_EQ(back.startTimeMs, 1700000000123LL);
        XX_TEST_EXPECT_EQ(back.durationMs, 4567);
        XX_TEST_EXPECT_TRUE(back.hasError);
        XX_TEST_EXPECT_TRUE(back.interrupted);
    }
    {
        WireContextStats st;
        st.agentId            = "root";
        st.sessionId          = "s1";
        st.contextTokens      = 123456;
        st.maxContextTokens   = 200000;
        st.tps                = 12.5;
        st.promptTokens       = 1500;
        st.completionTokens   = 300;
        st.totalTokens        = 1800;
        st.cachedPromptTokens = 1200;
        auto back             = roundTrip(st);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.contextTokens, uint64_t{123456});
        XX_TEST_EXPECT_EQ(back.maxContextTokens, uint64_t{200000});
        XX_TEST_EXPECT_TRUE(back.tps > 12.49 && back.tps < 12.51);
        XX_TEST_EXPECT_EQ(back.promptTokens, uint64_t{1500});
        XX_TEST_EXPECT_EQ(back.completionTokens, uint64_t{300});
        XX_TEST_EXPECT_EQ(back.totalTokens, uint64_t{1800});
        XX_TEST_EXPECT_EQ(back.cachedPromptTokens, uint64_t{1200});
    }
    {
        WireSessionTitle title{.agentId = "root", .sessionId = "s1", .title = "会话标题"};
        auto            back  = roundTrip(title);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.title, std::string{"会话标题"});
    }
    {
        // 后台任务清单 (原来挂在 context_stats 上, v6 拆成独立推送)
        WireAsyncWorks works;
        works.agentId   = "root";
        works.sessionId = "s1";
        works.items.push_back(WireAsyncWorkItem{
            .id        = "async-7",
            .name      = "research",
            .state     = "running",
            .elapsedMs = 42000,
        });
        works.items.push_back(WireAsyncWorkItem{
            .id         = "async-9",
            .name       = "translate",
            .state      = "queued",
            .queueAhead = 2,
        });
        auto back = roundTrip(works);
        XX_TEST_EXPECT_EQ(back.agentId, std::string{"root"});
        XX_TEST_EXPECT_EQ(back.sessionId, std::string{"s1"});
        XX_TEST_EXPECT_EQ(back.items.size(), size_t{2});
        if (back.items.size() == 2) {
            XX_TEST_EXPECT_EQ(back.items[0].id, std::string{"async-7"});
            XX_TEST_EXPECT_EQ(back.items[0].state, std::string{"running"});
            XX_TEST_EXPECT_EQ(back.items[0].name, std::string{"research"});
            XX_TEST_EXPECT_EQ(back.items[0].elapsedMs, 42000);
            XX_TEST_EXPECT_EQ(back.items[1].id, std::string{"async-9"});
            XX_TEST_EXPECT_EQ(back.items[1].name, std::string{"translate"});
            XX_TEST_EXPECT_EQ(back.items[1].state, std::string{"queued"});
            XX_TEST_EXPECT_EQ(back.items[1].queueAhead, 2);
        }
    }

    // ---------------- 心跳 (裸 JSON: 不进入 WireMessage 变体) ----------------

    {
        const auto ping = io::makePing(1700000000777LL);
        XX_TEST_EXPECT_EQ(ping.value("type", std::string{}), std::string{io::MsgType::Ping});
        XX_TEST_EXPECT_EQ(ping.value("t", int64_t{0}), 1700000000777LL);
        const auto pong = io::makePong(1700000000777LL);
        XX_TEST_EXPECT_EQ(pong.value("type", std::string{}), std::string{io::MsgType::Pong});
        XX_TEST_EXPECT_EQ(pong.value("t", int64_t{0}), 1700000000777LL);
    }

    // ---------------- requestId 缺省: 0 不写字段 ----------------

    {
        const auto plain = WsAgentIOTransport::serialize(WireMessage{
            WireGetContext{.agentId = "root", .sessionId = "s"}
        });
        XX_TEST_EXPECT_FALSE(plain.find("requestId") != std::string::npos);
        auto plainBack = WsAgentIOTransport::deserialize(plain);
        XX_TEST_EXPECT_TRUE(plainBack.has_value());
        if (plainBack.has_value()) {
            XX_TEST_EXPECT_EQ(std::get<WireGetContext>(*plainBack).requestId, uint64_t{0});
        }
    }

    // ---------------- 向前兼容 ----------------

    {
        // 未知字段: 老客户端读新服务端消息时必须忽略而不是失败
        const auto j = utilxx_base::Json{
            {"type",        io::MsgType::TurnResult            },
            {"agentId",     "root"                             },
            {"sessionId",   "s9"                               },
            {"durationMs",  100                                },
            {"futureField", utilxx_base::Json{{"nested", true}}},
        };
        auto back = WsAgentIOTransport::deserialize(j.dump());
        XX_TEST_EXPECT_TRUE(back.has_value());
        if (back.has_value() && std::holds_alternative<WireTurnResult>(back.value())) {
            const auto& r = std::get<WireTurnResult>(back.value());
            XX_TEST_EXPECT_EQ(r.agentId, std::string{"root"});
            XX_TEST_EXPECT_EQ(r.sessionId, std::string{"s9"});
            XX_TEST_EXPECT_EQ(r.durationMs, 100);
        } else {
            XX_TEST_EXPECT_TRUE(false);
        }

        // 未知消息类型: 明确拒绝 (返回 nullopt), 不抛异常
        const auto unknown = utilxx_base::Json{
            {"type", "future_message_type"},
            {"x",    1                    },
        };
        XX_TEST_EXPECT_FALSE(WsAgentIOTransport::deserialize(unknown.dump()).has_value());
    }

    return TestResult{g_wr_passed, g_wr_failed};
}

} // namespace test
} // namespace agentxx
