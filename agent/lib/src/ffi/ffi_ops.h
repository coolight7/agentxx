#pragma once

#include "agentxx/agent/io/wire_messages.h"
#include "asio/io_context.hpp"
#include "utilxx_base/json.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace asio = ::boost::asio;

namespace agentxx {
namespace ffi {

class FfiAgentRuntime;
class FfiClientAgentIO;

/// 一次调用的执行上下文 (runtime 受理后填好交给 op 处理函数)
struct CallContext {
    /// 本次调用的 seq (wire 请求直接把它当 requestId 用)
    uint64_t requestId = 0;
    /// op 定义 (默认超时 / 失败码 / 名称)
    const struct FfiOpDef* def = nullptr;
    /// 当前根 id (会话地址的一半; 默认内置根)
    std::string agentId = "root";
    /// 当前绑定会话 (会话作用域由 FFI 自动填, 调用方不用写 sessionId)
    std::string sessionId;
    /// client 端点 (存活到本次调用结束; 收尾后为空)
    std::shared_ptr<FfiClientAgentIO> clientIO;
    /// client io 的执行器 (投递 wire 消息用)
    asio::io_context* clientIoCtx = nullptr;
    /// 本地 op 的完成回调 (wire op 不调用它)
    std::function<void(utilxx_base::Json)> completeLocal;
    /// 本地 op 失败时的结算 (同样发一条 ok:false 的 EVENT_RESULT; wire op 不调用它)
    /// - [code] 为 0 时按 op 定义的失败码补
    std::function<void(int32_t code, std::string errorName, std::string message)> completeFailure;

    /// 投递一条 wire 消息到 client io (任意线程安全)
    void send(agent::WireMessage msg) const;
};

/// op 的完成方式 (决定应答从哪来)
enum class FfiCompletion : uint8_t {
    /// 等对应的 wire 应答 (`WireReply`, requestId 与本调用的 requestId 相同)
    TypedResponse = 0,
    /// 同上 (保留给"没有专属数据"的 op; 应答里的 data 就是结果)
    Ack,
    /// 不进 wire: 处理函数当场给出结果
    Local,
};

/// op 定义 (`opsDefinition` 里逐条列出, 名字是稳定字符串)
struct FfiOpDef {
    /// op 名 (`input.send` / `model.list` ...)
    std::string_view name;
    /// 完成方式
    FfiCompletion completion = FfiCompletion::Ack;
    /// 未给 `timeoutMs` 时的默认超时 (毫秒; 0 = 不限)
    int32_t defaultTimeoutMs = 10000;
    /// 失败应答的默认错误码 (`AGENTXX_FFI_ERROR_*`)
    int32_t failureCode = -10;
    /// 处理函数: 0 = 已发起 (结果经应答); 非 0 = 同步失败 (err 给原因, 无应答)
    int32_t (*run)(FfiAgentRuntime&, const utilxx_base::Json&, const CallContext&, std::string&)
        = nullptr;
};

/// 投递一条用户输入 (FFI 的 `input.send` op 与具名入口共用)
/// - 会话 id 与请求序号从 [ctx] 补齐; 其余字段由调用方填
/// - 返回 0 = 已投递
int32_t emitUserInput(const CallContext& ctx, agent::WireUserInput input);

/// 投递一次嵌入方工具应答 (op 与具名入口共用)
/// - `ok` 时模型看到的是 [resultText]; 否则 [errorText] 作为失败说明
/// - resultText 能当 JSON 解析时: 字符串取原文, 对象/数组取紧凑 JSON; 解析不了当纯文本
int32_t emitHostToolResult(
    const CallContext& ctx,
    int64_t            callId,
    bool               ok,
    std::string        resultText,
    std::string        errorText
);

/// op 全集 (顺序即能力清单里的顺序)
const std::vector<FfiOpDef>& opsDefinition();

/// 能力清单 JSON: `{apiVersion, libraryVersion, ops, features}`
/// - `agentxx_ffi_get_capabilities` (句柄为空与有句柄两条路径) 共用这一份,
///   新增 op 或能力标记时只改这里
std::string capabilitiesJson();

/// 按名查 op; 未知名返回 nullptr
const FfiOpDef* findOp(std::string_view name);

} // namespace ffi
} // namespace agentxx
