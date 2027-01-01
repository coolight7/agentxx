#pragma once

#include "agentxx/agent/io/embedded_client_agent_io.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/ffi_api.h"
#include "asio/any_io_executor.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace agentxx {
namespace ffi {

/// 把一条事件交给嵌入方回调
///
/// - payload 用 `agentxx_ffi_malloc` 分配 (跨 CRT 堆), **所有权交给回调**:
///   回调返回前自己 `agentxx_ffi_string_free`, 这里不回收
/// - `cb.on_event` 为空 (headless) 时直接返回, 不做任何序列化
/// - 该函数本身不判线程: 调用方负责在正确的线程上调它
void emitOwnedEvent(const AgentxxFFICallbacks& cb, int32_t type, std::string json);

/// FFI client 端点: 自定义 ClientAgentIOBase client 端点 (与 TUIClientAgentIO /
/// StdIOClientAgentIO 同级), 把服务端产出的事件转成 C 回调 (JSON payload),
/// 并把 FFI 侧的调用请求转成 Wire 消息。
///
/// 应答分流 (提交 + 应答模型):
/// - 应答里 `requestId > 0`: 交给运行期按 requestId 结算对应调用 (不另发广播事件)
/// - 应答里 `requestId == 0`: 不是应答 (别的客户端的请求结果 / 服务端主动广播),
///   只记一条调试日志后丢弃; 模型与权限等状态走各自的 wire 消息
/// - 其余不认识的类型委托基类处理
///
/// 线程约定 (独立 client io 线程):
/// - 本端点状态 (pendingHostToolCalls_ 等) 只在该线程读写
/// - 所有被动回调与对外事件回调都在该线程执行
class FfiClientAgentIO : public agent::EmbeddedClientAgentIO,
                         public std::enable_shared_from_this<FfiClientAgentIO> {
public:

    FfiClientAgentIO(asio::any_io_executor ex, AgentxxFFICallbacks callbacks);

    ~FfiClientAgentIO() override;

    /// 是否在收集事件 (headless 时为 false)
    bool wantsEvents() const {
        return callbacks_.on_event != nullptr;
    }

    /// 上报内部错误事件 (EVENT_ERROR); 任意线程可调用 (自动投递到 client io 线程)
    void notifyError(int code, std::string name, std::string message);

    /// 发一条调用应答事件 (EVENT_RESULT); **必须在 client io 线程调用**
    /// - [op] op 名; [ok]/[code]/[errorName]/[message]/[result] 为应答内容
    void emitCallResult(
        uint64_t          requestId,
        std::string_view  op,
        bool              ok,
        int32_t           code,
        std::string_view  errorName,
        std::string_view  message,
        const utilxx_base::Json& result
    );

    /// 发一条事件 (EVENT_*); **必须在 client io 线程调用**
    void emitEvent(int32_t type, std::string json);

    /// 失败全部挂起中断 (client io 线程调用; 停止或析构时清理)
    /// - 在基类清理之上, 额外为尚未应答的嵌入方程序工具调用上报取消事件
    void failAllPendingInterrupts() override;

    /// 取出一条挂起的嵌入方工具调用 (client io 线程)
    /// - 返回 false = 没有同 id 的待应答调用 (调用方按 call_not_found 处理)
    bool consumePendingHostToolCall(int64_t callId) {
        return pendingHostToolCalls_.erase(callId) > 0;
    }

    /// 模型清单 (最近一次 model_list 推送)
    std::vector<std::string> models() const {
        return models_;
    }

    /// 模型能力清单 (最近一次 model_list 推送)
    std::vector<agent::ModelCapabilityInfo> capabilities() const {
        return capabilities_;
    }

    /// 模型状态快照 (`model.list` 的结果: `{currentModel, models[], capabilities[]}`)
    /// - 只能在 client io 线程调用 (状态就在那条线程上更新)
    utilxx_base::Json modelListSnapshot(const std::string& sessionId) const;

    /// 会话当前模型 (最近一次 model_info 推送)
    std::string currentModel(const std::string& sessionId) const;

    /// 根默认授权策略 (最近一次 permission_state 推送; 没收到过为空)
    std::optional<std::string> accessPolicy() const {
        return accessPolicy_;
    }

    // -----------------------------------------------------------------------
    // 应答分流 (由运行层注入; 均在 client io 线程调用)
    // -----------------------------------------------------------------------

    /// 一次调用的应答
    /// - [result] 成功时给结果 (`resp:*` 类 op 为去掉 type/requestId 的应答 JSON)
    /// - [ok] false 时 [reason] 是机器可读原因, [message] 是给人看的说明
    std::function<void(
        uint64_t                  requestId,
        utilxx_base::Json         result,
        bool                      ok,
        std::string               reason,
        std::string               message
    )>
        onCallReply;

    /// 收尾: 把仍在等待的调用全部失败掉 (client io 线程, 端点 join 之前调用)
    std::function<void()> onStopping;

protected:

    // ---- ClientAgentIOBase 被动接收回调 (均在 client io 线程执行) ----

    void onSync(const agent::WireSyncPayload& payload) override;

    void onTurnResult(const agent::WireTurnResult& result) override;

    void onContextStats(const agent::WireContextStats& stats) override;

    /// 服务端就绪 (触发 EVENT_READY)
    void onServerReady() override;

    /// 处理对端消息: 应答分流 + 事件转换, 其余委托基类
    void onPeerMessage(agent::WireMessage msg) override;

    /// 待处理中断列表: 新出现的中断发询问事件并挂起等应答, 消失的发过期事件
    void onInterruptAppeared(const agent::WirePendingInterrupt& item) override;
    void onInterruptDisappeared(const agent::WirePendingInterrupt& item) override;

    /// 关闭流程开始: 失败挂起中断 + 冲刷合批 (基类), 再把未完成的调用交给运行期
    void onRuntimeStopping() override;

private:

    /// 合批后的增量文本发出 (EVENT_DELTA_TEXT_BATCH; 同一消息 id 内才会合批)
    void emitDeltaText(
        std::string_view msgId,
        std::string_view kind,
        std::string_view text
    ) override;

    /// 非合批的增量发出 (EVENT_DELTA)
    void emitDeltaEvent(const agent::WireDelta& delta) override;

    /// 应答分流: requestId > 0 交给运行期结算, 0 按广播处理
    void dispatchReply(uint64_t requestId, utilxx_base::Json json, bool ok, std::string reason, std::string message);

    /// 就绪信号与初始模型状态都到了才发 EVENT_READY (client io 线程)
    void maybeEmitReady();

    static std::string dump(const utilxx_base::Json& j);

    /// 事件回调 (值拷贝, 保持有效)
    AgentxxFFICallbacks callbacks_;

    /// 已下发 EVENT_HOST_TOOL_CALL 但嵌入方程序尚未应答的调用 id (用于停止时上报取消)
    std::set<int64_t> pendingHostToolCalls_;

    /// 服务端推送的最近一份状态 (模型清单 / 各会话当前模型 / 权限状态)
    std::vector<std::string>              models_;
    std::vector<agent::ModelCapabilityInfo> capabilities_;
    std::map<std::string, std::string>    currentModels_;
    std::optional<std::string>            accessPolicy_;

    /// 就绪与初始状态 (均在 client io 线程读写)
    bool serverReady_       = false; ///< 运行期已报告服务端就绪
    bool modelListReceived_ = false; ///< 首次 model_list 推送已到
    bool readyEmitted_      = false; ///< EVENT_READY 已发 (只发一次)
};

} // namespace ffi
} // namespace agentxx
