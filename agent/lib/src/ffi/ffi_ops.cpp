#include "ffi_ops.h"

#include "agentxx/ffi_api.h"
#include "agentxx/agent/code_agent.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/io/user_input_json.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/control/command.h"
#include "agentxx/control/control_plane.h"
#include "agentxx/util/exception.h"
#include "agentxx/version.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "fmt/format.h"
#include "ffi_client_io.h"
#include "ffi_client_plugin.h"
#include "ffi_runtime.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <utility>

namespace agentxx {
namespace ffi {

void CallContext::send(agent::WireMessage msg) const {
    if (!clientIO || clientIoCtx == nullptr) {
        return;
    }
    auto client = clientIO;
    asio::post(*clientIoCtx, [client, msg = std::move(msg)]() mutable {
        client->sendToPeer(std::move(msg));
    });
}

namespace {

// ---------------------------------------------------------------------------
// 参数读取 (只做类型与必填校验; 取值语义交给 wire 消息与服务端)
// ---------------------------------------------------------------------------

bool requiredString(
    const utilxx_base::Json& args,
    std::string_view         key,
    std::string&             out,
    std::string&             err
) {
    if (!args.contains(key)) {
        err = fmt::format("缺少参数 '{}'", key);
        return false;
    }
    const auto& v = args[key];
    if (!v.is_string()) {
        err = fmt::format("参数 '{}' 必须是字符串", key);
        return false;
    }
    out = v.get<std::string>();
    if (out.empty()) {
        err = fmt::format("参数 '{}' 不能为空", key);
        return false;
    }
    return true;
}

/// 可选字符串 (缺省保持 out 不变; 传了 null 视为未给)
bool optionalString(
    const utilxx_base::Json& args,
    std::string_view         key,
    std::string&             out,
    std::string&             err
) {
    if (!args.contains(key) || args[key].is_null()) {
        return true;
    }
    if (!args[key].is_string()) {
        err = fmt::format("参数 '{}' 必须是字符串", key);
        return false;
    }
    out = args[key].get<std::string>();
    return true;
}

/// 可选整数 (缺省保持 out 不变)
bool optionalInt(
    const utilxx_base::Json& args,
    std::string_view         key,
    int64_t&                 out,
    std::string&             err
) {
    if (!args.contains(key) || args[key].is_null()) {
        return true;
    }
    if (!args[key].is_number_integer()) {
        err = fmt::format("参数 '{}' 必须是整数", key);
        return false;
    }
    out = args[key].get<int64_t>();
    return true;
}

/// 可选布尔 (缺省保持 out 不变)
bool optionalBool(
    const utilxx_base::Json& args,
    std::string_view         key,
    bool&                    out,
    std::string&             err
) {
    if (!args.contains(key) || args[key].is_null()) {
        return true;
    }
    if (!args[key].is_boolean()) {
        err = fmt::format("参数 '{}' 必须是布尔值", key);
        return false;
    }
    out = args[key].get<bool>();
    return true;
}

/// 可选字符串数组 (缺省保持 out 不变)
bool optionalStringArray(
    const utilxx_base::Json&       args,
    std::string_view               key,
    std::vector<std::string>&      out,
    std::string&                   err
) {
    if (!args.contains(key) || args[key].is_null()) {
        return true;
    }
    if (!args[key].is_array()) {
        err = fmt::format("参数 '{}' 必须是字符串数组", key);
        return false;
    }
    out.clear();
    for (const auto& item : args[key]) {
        if (!item.is_string()) {
            err = fmt::format("参数 '{}' 的元素必须是字符串", key);
            return false;
        }
        out.push_back(item.get<std::string>());
    }
    return true;
}

// ---------------------------------------------------------------------------
// 各 op 的处理函数
// ---------------------------------------------------------------------------

int32_t opInputSend(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    // 输入 JSON 解析与参数校验走公共实现 (CLI/FFI/插件同一套规则)
    auto parsed = agent::parseUserInputJsonValue(args);
    if (!parsed.has_value()) {
        err = parsed.error().message;
        return parsed.error().badJson ? AGENTXX_FFI_ERROR_JSON : AGENTXX_FFI_ERROR_INVALID;
    }
    return emitUserInput(ctx, std::move(*parsed));
}

int32_t opInputCancel(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    agent::WireCancel cancel;
    cancel.agentId   = ctx.agentId;
    cancel.sessionId = ctx.sessionId;
    cancel.requestId     = ctx.requestId;
    ctx.send(std::move(cancel));
    return 0;
}

int32_t opInputQueueClear(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    agent::WireClearMessageQueue msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opInputQueueRemove(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string itemId;
    if (!requiredString(args, "itemId", itemId, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireRemoveQueueItem msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.itemId    = std::move(itemId);
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opInputQueueRunNext(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    agent::WireInterruptAndRunNext msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opModelList(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    // 模型状态是服务端推送 (model_list / model_info), 直接回端点里存着的最近一份;
    // 快照在 client io 线程上读 (状态也在那条线程上更新, 不在调用线程上直接读)
    auto client   = ctx.clientIO;
    auto complete = ctx.completeLocal;
    if (!client || ctx.clientIoCtx == nullptr) {
        // 没有 client io 上下文时不能回空对象: 得明确告诉调用方未完成
        if (ctx.completeFailure) {
            ctx.completeFailure(
                AGENTXX_FFI_ERROR_STATE,
                "state",
                "model.list needs a running client io context"
            );
        }
        return 0;
    }
    const std::string sessionId = ctx.sessionId;
    asio::post(*ctx.clientIoCtx, [client, complete = std::move(complete), sessionId]() mutable {
        if (complete) {
            complete(client->modelListSnapshot(sessionId));
        }
    });
    return 0;
}

int32_t opModelSelect(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string name;
    // 空名字 = 沿用当前选择 (服务端回当前模型名)
    if (!optionalString(args, "name", name, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireSelectModel msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.model     = std::move(name);
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opModelAdd(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    if (!args.contains("name") || !args["name"].is_string()
        || args["name"].get<std::string>().empty()) {
        err = "模型配置缺少必填字段 name";
        return AGENTXX_FFI_ERROR_CONFIG;
    }
    auto req      = agent::io::modelAddFromJson(args);
    req.agentId   = ctx.agentId;
    req.sessionId = ctx.sessionId;
    req.requestId     = ctx.requestId;
    ctx.send(std::move(req));
    return 0;
}

int32_t opModelRemove(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string name;
    if (!requiredString(args, "name", name, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireModelRemove msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.name      = std::move(name);
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opSessionList(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    agent::WireListSessions msg;
    msg.agentId = ctx.agentId;
    int64_t                 beforeMs = 0;
    int64_t                 limit    = 50; // 默认一页 50 条 (结果限量)
    if (!optionalInt(args, "beforeMs", beforeMs, err)
        || !optionalInt(args, "limit", limit, err)
        || !optionalString(args, "beforeId", msg.beforeId, err)
        || !optionalString(args, "keyword", msg.keyword, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (limit < 0 || limit > 1000) {
        err = "参数 'limit' 超出范围 [0, 1000]";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    msg.beforeMs = beforeMs;
    msg.limit    = static_cast<uint32_t>(limit);
    msg.requestId    = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opSessionSwitch(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string sessionId;
    if (!requiredString(args, "sessionId", sessionId, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    // 本地绑定随提交一起切到新会话: 切换之后提交的调用按新会话作用域处理。
    // 服务端不再有"切换会话"请求: 把新会话加入关注集合 (旧会话先退订)
    const std::string previous = rt.currentSessionId();
    rt.setSessionBinding(sessionId);
    if (!previous.empty() && previous != sessionId) {
        agent::WireSessionUnfocus unfocus;
        unfocus.agentId   = ctx.agentId;
        unfocus.sessionId = previous;
        unfocus.requestId     = ctx.clientIO ? ctx.clientIO->nextReqId() : 0;
        ctx.send(std::move(unfocus));
    }
    agent::WireSessionFocus focus;
    focus.agentId     = ctx.agentId;
    focus.sessionId   = std::move(sessionId);
    focus.requestId       = ctx.requestId;
    focus.historyTail = -1;
    ctx.send(std::move(focus));
    return 0;
}

int32_t opSessionRename(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string title;
    if (!requiredString(args, "title", title, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireRenameSession msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.title     = std::move(title);
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opSessionCompact(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    agent::WireCompactContext msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.requestId     = ctx.requestId; // 应答在压缩真的结束后发出
    ctx.send(std::move(msg));
    return 0;
}

int32_t opContextGet(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t tail = 0;
    if (!optionalInt(args, "tail", tail, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (tail < 0) {
        err = "参数 'tail' 不能为负数 (0 = 整份上下文)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireGetContext msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    msg.tail      = static_cast<uint32_t>(std::min<int64_t>(tail, INT32_MAX));
    msg.requestId     = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opContextViewPage(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t beforeIndex = 0;
    int64_t count       = 0;
    if (!optionalInt(args, "beforeIndex", beforeIndex, err)
        || !optionalInt(args, "count", count, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (beforeIndex < 0 || count < 0) {
        err = "参数 'beforeIndex' / 'count' 不能为负数";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireGetViewMessages msg;
    msg.agentId     = ctx.agentId;
    msg.sessionId   = ctx.sessionId;
    msg.beforeIndex = static_cast<uint64_t>(beforeIndex);
    msg.count       = static_cast<uint32_t>(std::min<int64_t>(count, INT32_MAX));
    msg.requestId       = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opComponentsGet(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    agent::WireGetAppendComponentInfo msg;
    msg.agentId = ctx.agentId;
    msg.requestId   = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opPermissionGetState(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string sessionId;
    if (!optionalString(args, "sessionId", sessionId, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (!sessionId.empty()) {
        // 会话级状态要给出覆盖与有效策略: 交给控制面命令统一算
        auto plane = rt.controlPlane();
        if (!plane) {
            err = "控制面不可用: 本运行时没有建控制面";
            return AGENTXX_FFI_ERROR_STATE;
        }
        if (!plane->started()) {
            err = "状态错误: 控制面还没启动 (等 EVENT_READY 之后再调)";
            return AGENTXX_FFI_ERROR_STATE;
        }
        auto agent = rt.agent();
        if (!agent || !agent->ioCtx) {
            err = "控制面不可用: agent 还没有 io 线程";
            return AGENTXX_FFI_ERROR_STATE;
        }
        auto complete = ctx.completeLocal;
        auto failed   = ctx.completeFailure;
        asio::co_spawn(
            *agent->ioCtx,
            [plane,
             agentId = ctx.agentId,
             sessionId = std::move(sessionId),
             complete,
             failed]() -> asio::awaitable<void> {
                control::CommandCall call;
                call.face              = control::CommandFace::Ffi;
                call.fromLocal         = true;
                call.source            = "ffi";
                call.agentId           = agentId;
                call.args              = utilxx_base::Json::object();
                call.args["sessionId"] = sessionId;
                auto outcome = co_await plane->runCommand("permission.get_state", std::move(call));
                if (outcome.ok) {
                    if (complete) {
                        complete(std::move(outcome.data));
                    }
                    co_return;
                }
                if (failed) {
                    failed(
                        AGENTXX_FFI_ERROR_STATE,
                        "state",
                        outcome.message.empty() ? std::string{"permission.get_state failed"}
                                                : outcome.message
                    );
                }
            },
            asio::detached
        );
        return 0;
    }
    // 根级状态是服务端推送 (permission_state): 直接回端点里存着的最近一份
    utilxx_base::Json result = utilxx_base::Json::object();
    const auto        state  = ctx.clientIO ? ctx.clientIO->accessPolicy() : std::nullopt;
    result["accessPolicy"]   = state.value_or(std::string{"ask"});
    result["available"]      = state.has_value();
    if (ctx.completeLocal) {
        ctx.completeLocal(std::move(result));
    }
    return 0;
}

int32_t opPermissionSetAccessPolicy(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    agent::WireSetAccessPolicy msg;
    msg.agentId       = ctx.agentId;
    msg.accessPolicy  = {};
    if (!optionalString(args, "accessPolicy", msg.accessPolicy, err)
        || !optionalString(args, "sessionId", msg.sessionId, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (msg.accessPolicy.empty()) {
        err = "缺少参数 'accessPolicy'";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    msg.requestId = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opFsListDir(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    agent::WireListDir msg;
    msg.agentId   = ctx.agentId;
    msg.sessionId = ctx.sessionId;
    if (!optionalString(args, "path", msg.path, err)
        || !optionalStringArray(args, "allowedExtensions", msg.allowedExtensions, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    msg.requestId = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opInterruptRespond(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t interruptId = 0;
    if (!optionalInt(args, "interruptId", interruptId, err) || interruptId == 0) {
        err = "缺少参数 'interruptId' (EVENT_INTERRUPT_REQUEST 的 interruptId)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    bool canceled = false;
    if (!optionalBool(args, "canceled", canceled, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    // 应答载荷恒为对象形态 {"values": {...}} (见 middleware::makeInterruptResult);
    // 非对象形态直接拒绝, 避免约定外的载荷被服务端当成"空应答"而误判为拒绝。
    // 取消整份表单时 (canceled=true) 不要求提供 values
    utilxx_base::Json values = utilxx_base::Json::object();
    if (args.contains("values") && args["values"].is_object()) {
        values = args["values"];
    } else if (!canceled) {
        err = "参数 'values' 必须是对象 {\"<控件 id>\": 值}";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (!rt.hasPendingInterrupt(interruptId)) {
        // 本地已经知道这个中断不在等: 直接同步报错, 比等服务端 ack 更清楚
        err = fmt::format("中断 #{} 不存在、已应答或已过期", interruptId);
        return AGENTXX_FFI_ERROR_INTERRUPT;
    }
    agent::WireInterruptResponse msg;
    msg.agentId     = ctx.agentId;
    msg.sessionId   = ctx.sessionId;
    msg.interruptId = interruptId;
    msg.result    = utilxx_base::Json::object();
    msg.result["values"] = values;
    msg.requestId            = ctx.requestId;
    msg.canceled         = canceled;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opHostToolRegister(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    if (!args.contains("tools") || !args["tools"].is_array()) {
        err = "参数 'tools' 必须是工具定义数组";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireHostToolRegister msg;
    msg.agentId = ctx.agentId;
    msg.requestId   = ctx.requestId;
    for (const auto& item : args["tools"]) {
        if (!item.is_object()) {
            err = "参数 'tools' 的元素必须是对象";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        agent::WireHostToolInfo info;
        if (!requiredString(item, "name", info.name, err)) {
            return AGENTXX_FFI_ERROR_INVALID;
        }
        if (!optionalString(item, "description", info.description, err)) {
            return AGENTXX_FFI_ERROR_INVALID;
        }
        if (item.contains("inputSchema") && !item["inputSchema"].is_null()) {
            if (!item["inputSchema"].is_object()) {
                err = fmt::format("工具 '{}' 的 inputSchema 必须是对象", info.name);
                return AGENTXX_FFI_ERROR_INVALID;
            }
            info.inputSchema = item["inputSchema"];
        }
        int64_t timeoutSec    = 0;
        int64_t maxConcurrent = 0;
        if (!optionalInt(item, "timeoutSec", timeoutSec, err)
            || !optionalInt(item, "maxConcurrent", maxConcurrent, err)) {
            return AGENTXX_FFI_ERROR_INVALID;
        }
        info.timeoutSec    = static_cast<uint32_t>(std::max<int64_t>(0, timeoutSec));
        info.maxConcurrent = static_cast<uint32_t>(std::max<int64_t>(0, maxConcurrent));
        msg.tools.push_back(std::move(info));
    }
    if (msg.tools.empty()) {
        err = "参数 'tools' 不能为空";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    ctx.send(std::move(msg));
    return 0;
}

int32_t opHostToolUnregister(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::vector<std::string> names;
    if (!optionalStringArray(args, "names", names, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    // 兼容只给一个名字的写法 (`name` 字段)
    if (names.empty()) {
        std::string single;
        if (!optionalString(args, "name", single, err)) {
            return AGENTXX_FFI_ERROR_INVALID;
        }
        if (!single.empty()) {
            names.push_back(std::move(single));
        }
    }
    if (names.empty()) {
        err = "参数 'names' 不能为空";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WireHostToolUnregister msg;
    msg.agentId = ctx.agentId;
    msg.names   = std::move(names);
    msg.requestId   = ctx.requestId;
    ctx.send(std::move(msg));
    return 0;
}

int32_t opHostToolRespond(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t callId = 0;
    if (!optionalInt(args, "callId", callId, err) || callId == 0) {
        err = "缺少参数 'callId' (EVENT_HOST_TOOL_CALL 的 callId)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    bool ok = true;
    if (!optionalBool(args, "ok", ok, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    // 结果按字符串给: 模型看到的就是这段文本; 对象/数组按紧凑 JSON 给
    std::string resultText;
    std::string errorText;
    if (ok) {
        if (args.contains("result") && !args["result"].is_null()) {
            const auto& result = args["result"];
            resultText = result.is_string() ? result.get<std::string>() : result.dump();
        }
    } else if (args.contains("error") && !args["error"].is_null()) {
        const auto& error = args["error"];
        errorText         = error.is_string() ? error.get<std::string>() : error.dump();
    }
    return emitHostToolResult(ctx, callId, ok, std::move(resultText), std::move(errorText));
}

int32_t opPluginDataUp(
    FfiAgentRuntime&         /*rt*/,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string topic;
    if (!requiredString(args, "topic", topic, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    agent::WirePluginDataUp msg;
    msg.agentId = ctx.agentId;
    msg.topic   = std::move(topic);
    msg.requestId   = ctx.requestId;
    if (args.contains("data") && !args["data"].is_null()) {
        const auto& data = args["data"];
        msg.data         = data.is_string() ? data.get<std::string>() : data.dump();
    }
    ctx.send(std::move(msg));
    return 0;
}

int32_t opDeltaSetBatch(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t maxDelayMs = 0;
    if (!optionalInt(args, "maxDelayMs", maxDelayMs, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (maxDelayMs < 0) {
        err = "参数 'maxDelayMs' 不能为负数 (0 = 关闭合批)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    rt.applyDeltaBatch(static_cast<int32_t>(std::min<int64_t>(maxDelayMs, INT32_MAX)));
    utilxx_base::Json result = utilxx_base::Json::object();
    result["maxDelayMs"]     = maxDelayMs;
    if (ctx.completeLocal) {
        ctx.completeLocal(std::move(result));
    }
    return 0;
}

int32_t opLanguageGet(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& /*args*/,
    const CallContext&       ctx,
    std::string&             /*err*/
) {
    utilxx_base::Json result = utilxx_base::Json::object();
    result["language"]       = rt.language();
    if (ctx.completeLocal) {
        ctx.completeLocal(std::move(result));
    }
    return 0;
}

int32_t opLanguageSet(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string language;
    if (!requiredString(args, "language", language, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    const auto normalized = agent::normalizeLanguage(language);
    rt.applyLanguage(normalized);
    utilxx_base::Json result = utilxx_base::Json::object();
    result["language"]       = normalized;
    if (ctx.completeLocal) {
        ctx.completeLocal(std::move(result));
    }
    return 0;
}

/// 执行一条控制面命令 (`cli.exec`)
/// - 与命令行同一个信封 (`{ok,cmd,runtimeId,elapsedMs,data|error}`)
/// - 命令在 agent io 线程上跑, 结果经 `completeLocal` 交回 (调用线程不阻塞)
int32_t opCliExec(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string cmd;
    if (!requiredString(args, "cmd", cmd, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto plane = rt.controlPlane();
    if (!plane) {
        err = "控制面不可用: 本运行时没有建控制面";
        return AGENTXX_FFI_ERROR_STATE;
    }
    if (!plane->started()) {
        err = "状态错误: 控制面还没启动 (等 EVENT_READY 之后再调)";
        return AGENTXX_FFI_ERROR_STATE;
    }
    auto agent = rt.agent();
    if (!agent || !agent->ioCtx) {
        err = "控制面不可用: agent 还没有 io 线程";
        return AGENTXX_FFI_ERROR_STATE;
    }

    // 会话: 显式给的优先, 否则用本端绑定的会话
    std::string sessionId = ctx.sessionId;
    if (auto it = args.find("sessionId"); it != args.end() && it->is_string()) {
        sessionId = it->get<std::string>();
    }
    utilxx_base::Json commandArgs = utilxx_base::Json::object();
    if (auto it = args.find("args"); it != args.end() && it->is_object()) {
        commandArgs = *it;
    }

    asio::co_spawn(
        *agent->ioCtx,
        [plane, cmd = std::move(cmd), sessionId = std::move(sessionId),
         commandArgs = std::move(commandArgs), complete = ctx.completeLocal]() -> asio::awaitable<void> {
            control::CommandCall call;
            call.face      = control::CommandFace::Ffi;
            call.fromLocal = true;
            call.source    = "ffi";
            call.sessionId = sessionId;
            call.args      = commandArgs;
            // 与 HTTP /cli 同一个信封生成函数
            auto envelope = co_await plane->runCommandEnvelope(cmd, std::move(call));
            if (complete) {
                complete(std::move(envelope));
            }
            co_return;
        },
        asio::detached
    );
    return 0;
}

// ---------------------------------------------------------------------------
// 客户端插件界面: 按插槽的内容通道 (`client_ui.*`)
//
// 本地 op: 在调用线程验收参数, 真正的活投到 client io 线程上做 (内容运行时只在
// 那条线程上修改), 结果经 `completeLocal` 交回 (调用线程不阻塞)。
// 未启用客户端插件时给空结果, 与同步导出函数的约定一致。
// ---------------------------------------------------------------------------

/// 把一次调用的结果交给调用方 (回调可能为空)
void finishClientUiOp(const std::function<void(utilxx_base::Json)>& complete, utilxx_base::Json result) {
    if (complete) {
        complete(std::move(result));
    }
}

int32_t opClientUiActivate(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string slot;
    if (!requiredString(args, "slot", slot, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    std::vector<std::string> ids;
    if (!optionalStringArray(args, "ids", ids, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    utilxx_base::Json scopeArgs = utilxx_base::Json::object();
    if (args.contains("args") && !args["args"].is_null()) {
        if (!args["args"].is_object()) {
            err = "参数 'args' 必须是对象";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        scopeArgs = args["args"];
    }
    utilxx_base::Json scopeValues = utilxx_base::Json::object();
    if (args.contains("values") && !args["values"].is_null()) {
        if (!args["values"].is_object()) {
            err = "参数 'values' 必须是对象";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        scopeValues = args["values"];
    }
    int64_t parent = 0;
    if (!optionalInt(args, "parent", parent, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (parent < 0) {
        err = "参数 'parent' 不能为负";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(
            complete,
            utilxx_base::Json{
                {"handle", 0},
                {"slot", slot},
                {"valid", false},
                {"slotVersion", 0},
                {"items", utilxx_base::Json::array()}
            }
        );
        return 0;
    }
    service->activateUiSlot(
        std::move(slot),
        std::move(ids),
        std::move(scopeArgs),
        std::move(scopeValues),
        parent,
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

int32_t opClientUiDeactivate(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t handle = 0;
    if (!optionalInt(args, "handle", handle, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (handle <= 0) {
        err = "参数 'handle' 必须是正整数 (activate 返回的句柄)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(complete, utilxx_base::Json{{"slot", ""}});
        return 0;
    }
    service->deactivateUiSlot(
        handle,
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

int32_t opClientUiUpdateScope(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    int64_t handle = 0;
    if (!optionalInt(args, "handle", handle, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    if (handle <= 0) {
        err = "参数 'handle' 必须是正整数 (activate 返回的句柄)";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    bool              hasArgs    = false;
    utilxx_base::Json scopeArgs  = utilxx_base::Json::object();
    if (args.contains("args") && !args["args"].is_null()) {
        if (!args["args"].is_object()) {
            err = "参数 'args' 必须是对象";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        hasArgs   = true;
        scopeArgs = args["args"];
    }
    bool              hasValues    = false;
    utilxx_base::Json scopeValues  = utilxx_base::Json::object();
    if (args.contains("values") && !args["values"].is_null()) {
        if (!args["values"].is_object()) {
            err = "参数 'values' 必须是对象";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        hasValues   = true;
        scopeValues = args["values"];
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(complete, utilxx_base::Json{{"valid", false}});
        return 0;
    }
    service->updateUiSlotScope(
        handle,
        hasArgs,
        std::move(scopeArgs),
        hasValues,
        std::move(scopeValues),
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

int32_t opClientUiSetSelected(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string slot;
    if (!requiredString(args, "slot", slot, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    std::string itemId;
    if (!optionalString(args, "itemId", itemId, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(complete, utilxx_base::Json{{"slot", slot}, {"selected", itemId}});
        return 0;
    }
    service->setUiSlotSelected(
        std::move(slot),
        std::move(itemId),
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

int32_t opClientUiSetRoute(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string slot;
    if (!requiredString(args, "slot", slot, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    std::string route;
    if (!optionalString(args, "route", route, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(complete, utilxx_base::Json{{"slot", slot}, {"route", route}});
        return 0;
    }
    service->setUiSlotRoute(
        std::move(slot),
        std::move(route),
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

int32_t opClientUiRegistrations(
    FfiAgentRuntime&         rt,
    const utilxx_base::Json& args,
    const CallContext&       ctx,
    std::string&             err
) {
    std::string slot;
    if (!requiredString(args, "slot", slot, err)) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    auto complete = ctx.completeLocal;
    auto service  = rt.clientPlugins();
    if (!service) {
        finishClientUiOp(
            complete,
            utilxx_base::Json{{"slot", slot}, {"items", utilxx_base::Json::array()}}
        );
        return 0;
    }
    service->listUiSlotRegistrations(
        std::move(slot),
        [complete = std::move(complete)](utilxx_base::Json result) {
            finishClientUiOp(complete, std::move(result));
        }
    );
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// op 与具名入口共用的投递函数 (两个入口拿到的是同一份 CallContext)
// ---------------------------------------------------------------------------

int32_t emitUserInput(const CallContext& ctx, agent::WireUserInput input) {
    input.agentId   = ctx.agentId;
    input.sessionId = ctx.sessionId;
    input.requestId     = ctx.requestId;
    ctx.send(std::move(input));
    return 0;
}

int32_t emitHostToolResult(
    const CallContext& ctx,
    const int64_t      callId,
    const bool         ok,
    std::string        resultText,
    std::string        errorText
) {
    // host tool 的应答是一条 `reply`: requestId 用服务端发 `host_tool_call` 时的 requestId
    // (= FFI 事件里的 callId), 本次调用自己按本地完成结算
    agent::WireReply reply;
    reply.requestId = static_cast<uint64_t>(callId);
    if (ok) {
        utilxx_base::Json result = utilxx_base::Json::object();
        if (!resultText.empty()) {
            try {
                result = utilxx_base::Json::parse(resultText);
            } catch (...) {
                result = std::move(resultText);
            }
        }
        reply.ok   = true;
        reply.data = agent::io::replyDataHostToolResultToJson(
            agent::WireDataHostToolResult{.result = std::move(result)}
        );
    } else {
        reply.ok     = false;
        reply.reason = std::string{agent::WireReplyReason::ToolFailed};
        reply.error  = std::move(errorText);
    }
    auto client   = ctx.clientIO;
    auto complete = ctx.completeLocal;
    auto failed   = ctx.completeFailure;
    if (!client || ctx.clientIoCtx == nullptr) {
        // 没有 client io 上下文时不能回成功空对象: 得明确回失败并说清原因
        if (failed) {
            failed(
                AGENTXX_FFI_ERROR_STATE,
                "state",
                "hosttool.respond needs a running client io context"
            );
        }
        return 0;
    }
    asio::post(
        *ctx.clientIoCtx,
        [client, reply = std::move(reply), complete = std::move(complete), failed = std::move(failed)]() mutable {
            // 只应答服务端真的发过、还没回话的 callId: 未知 id 回 call_not_found
            // (以前只发一条没人接的 reply, FFI 调用却回成功)
            if (!client->consumePendingHostToolCall(static_cast<int64_t>(reply.requestId))) {
                if (failed) {
                    failed(0, "call_not_found", "no pending host tool call for this callId");
                }
                return;
            }
            client->sendToPeer(agent::WireMessage{std::move(reply)});
            if (complete) {
                complete(utilxx_base::Json::object());
            }
        }
    );
    return 0;
}

const std::vector<FfiOpDef>& opsDefinition() {
    static const std::vector<FfiOpDef> s_ops = {
        // ---- 输入 ----
        {"input.send",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opInputSend},
        {"input.cancel", FfiCompletion::Ack, 10000, AGENTXX_FFI_ERROR_REJECTED, &opInputCancel},
        {"input.queue.clear",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opInputQueueClear},
        {"input.queue.remove",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opInputQueueRemove},
        {"input.queue.run_next",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opInputQueueRunNext},
        // ---- 模型 ----
        // 模型清单是服务端推送的 (model_list): 本地取最近一份
        {"model.list", FfiCompletion::Local, 0, AGENTXX_FFI_ERROR_REJECTED, &opModelList},
        {"model.select",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opModelSelect},
        {"model.add", FfiCompletion::TypedResponse, 30000, AGENTXX_FFI_ERROR_CONFIG, &opModelAdd},
        {"model.remove",
         FfiCompletion::TypedResponse,
         30000,
         AGENTXX_FFI_ERROR_CONFIG,
         &opModelRemove},
        // ---- 会话 ----
        {"session.list",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opSessionList},
        {"session.switch", FfiCompletion::Ack, 60000, AGENTXX_FFI_ERROR_REJECTED, &opSessionSwitch},
        {"session.rename",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opSessionRename},
        // 压缩可能跑很久: 默认不限时, 由调用方按需给 timeoutMs
        {"session.compact", FfiCompletion::Ack, 0, AGENTXX_FFI_ERROR_REJECTED, &opSessionCompact},
        // ---- 上下文与界面 ----
        {"context.get",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opContextGet},
        {"context.view_page",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opContextViewPage},
        {"components.get",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opComponentsGet},
        // ---- 权限 ----
        // 权限状态是服务端推送的 (permission_state): 本地取最近一份;
        // 带 sessionId 时问控制面命令拿会话覆盖与有效策略
        {"permission.get_state",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_REJECTED,
         &opPermissionGetState},
        {"permission.set_access_policy",
         FfiCompletion::TypedResponse,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opPermissionSetAccessPolicy},
        // ---- 文件系统 ----
        {"fs.list_dir",
         FfiCompletion::TypedResponse,
         30000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opFsListDir},
        // ---- 中断 ----
        {"interrupt.respond",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_INTERRUPT,
         &opInterruptRespond},
        // ---- 嵌入方程序工具 ----
        {"hosttool.register",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opHostToolRegister},
        {"hosttool.unregister",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opHostToolUnregister},
        {"hosttool.respond",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opHostToolRespond},
        // ---- 插件上行数据 ----
        {"plugin.data_up",
         FfiCompletion::Ack,
         10000,
         AGENTXX_FFI_ERROR_REJECTED,
         &opPluginDataUp},
        // ---- 本地 op (不进 wire) ----
        {"delta.set_batch", FfiCompletion::Local, 0, AGENTXX_FFI_ERROR_INVALID, &opDeltaSetBatch},
        {"language.get", FfiCompletion::Local, 0, AGENTXX_FFI_ERROR_INVALID, &opLanguageGet},
        {"language.set", FfiCompletion::Local, 0, AGENTXX_FFI_ERROR_INVALID, &opLanguageSet},
        // 执行一条控制面命令 (与 agentxx cli 同一个信封)
        {"cli.exec", FfiCompletion::Local, 0, AGENTXX_FFI_ERROR_INVALID, &opCliExec},
        // ---- 客户端插件界面 (按插槽的内容通道; 本地 op, 结果在 client io 线程给出) ----
        {"client_ui.activate",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiActivate},
        {"client_ui.deactivate",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiDeactivate},
        {"client_ui.update_scope",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiUpdateScope},
        {"client_ui.set_selected",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiSetSelected},
        {"client_ui.set_route",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiSetRoute},
        {"client_ui.registrations",
         FfiCompletion::Local,
         0,
         AGENTXX_FFI_ERROR_INVALID,
         &opClientUiRegistrations},
    };
    return s_ops;
}

const FfiOpDef* findOp(std::string_view name) {
    for (const auto& def : opsDefinition()) {
        if (def.name == name) {
            return &def;
        }
    }
    return nullptr;
}

std::string capabilitiesJson() {
    // 能力标记: 供嵌入方程序判断接口形态 (只增不改名, 改名等于破坏兼容)
    // - call_api: 通用入口 `agentxx_ffi_call` 收 `{op,args,timeoutMs}` 信封
    // - call_cancel: 等待中的调用可取消
    // - event_owned_payload: 事件载荷归回调所有, 用 agentxx_ffi_free 释放
    // - async_stop: stop 只受理, 收尾完成时发 EVENT_STOPPED
    // - op_ack: 没有专属应答的 op 经通用 WireAck 结算
    // - typed_symbols: 每个能力都有具名导出函数 (结构体入参), 不只是 op
    static constexpr std::string_view kFeatures[] = {
        "call_api",
        "call_cancel",
        "event_owned_payload",
        "async_stop",
        "op_ack",
        "typed_symbols",
    };

    utilxx_base::Json ops = utilxx_base::Json::array();
    for (const auto& def : opsDefinition()) {
        ops.push_back(std::string{def.name});
    }
    utilxx_base::Json features = utilxx_base::Json::array();
    for (const auto feature : kFeatures) {
        features.push_back(std::string{feature});
    }
    utilxx_base::Json j = {
        {"apiVersion",     AGENTXX_FFI_API_VERSION       },
        {"libraryVersion", std::string{agentxx::kVersion}},
        {"ops",            std::move(ops)                },
        {"features",       std::move(features)           },
    };
    return j.dump();
}

} // namespace ffi
} // namespace agentxx
