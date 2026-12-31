#pragma once

#include "agentxx/agent/io/agent_io.h"
#include "agentxx-client/util/console_state.h"
#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "asio/experimental/concurrent_channel.hpp"
#include "utilxx_base/json.h"
#include <cstdint>
#include <deque>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace agentxx::client {

class StderrLogSink : public utilxx_base::ThreadedLogSink {
public:

    ~StderrLogSink() override {
        // 在虚表仍为本类时停止日志线程 (见 ThreadedLogSink::shutdownThread):
        // 若延迟到基类析构, 线程执行纯虚 onLog 虚调用 -> purecall -> abort
        // (进程退出瞬间日志刚入队时最易触发, 如无配置文件启动立即退出)
        shutdownThread();
    }

    void onLog(const utilxx_base::LogEntry& entry) override {
        std::cerr << entry.message << std::endl;
    }
};

class StdIOClientAgentIO : public agentxx::agent::ClientAgentIOBase,
                           public std::enable_shared_from_this<StdIOClientAgentIO> {
private:

    /// 行式输入 channel (输入泵发给 getInput 的调用方, 或发给正在进行的问答)
    using LineChannel = asio::experimental::concurrent_channel<
        void(utilxx_base::AsioErrorCode, std::string)>;
    /// 服务端下发的一条待处理中断
    using PendingInterrupt = agentxx::agent::WirePendingInterrupt;

    std::shared_ptr<StderrLogSink> logSink_;
    bool                           isThinking_ = false;
    /// 当前会话 sessionId (mode_runners 加载时设置; 插件代发消息用)
    std::string sessionId_;
    /// 已经收到过 hello_ack (再次收到 = 传输层自动重连后的重新握手)
    bool        helloAckSeen_ = false;
    /// 当前流式消息 id (空 = 没有在打印的流)
    /// - 行式输出没有消息列表: 只靠它做"同一段只打一次"的判定
    std::string streamId_;
    /// 当前流已实时打印的字符数 (定稿行到达时只补打未打印的尾部)
    size_t streamPrintedLen_ = 0;
    /// 控制台代码页/模式的周期自检器 (Windows 下子进程会改掉共享控制台状态)
    ConsoleStateGuard consoleStateGuard_;
    /// 启动信息的首次汇总 (本实例一份: 多个实例 / 测试互不影响)
    bool firstSessionDone_ = false;
    int  mcpCount_         = 0;
    int  skillCount_       = 0;
    int  memoryCount_      = 0;
    int  pluginCount_      = 0;
    /// 启动信息请求的 reqId (0 = 还没发); 应答按 reqId 识别
    uint64_t appendInfoReqId_ = 0;
    /// 已发出、还没收到受理应答的用户输入 reqId
    std::set<uint64_t> inputReqIds_;
    /// 服务端已受理、还没收到 TurnEnd 的轮次数 (输入结束后等它们跑完)
    size_t pendingTurns_ = 0;

    // ---- 输入分发 (输入泵 + 中断问答) ----

    /// 输入泵是否已启动 (第一次 getInput 或第一条中断列表到达时启动)
    bool inputPumpStarted_ = false;
    /// io executor (启动输入泵与问答协程用)
    asio::any_io_executor ex_;
    /// 普通输入 (发给 getInput 的调用方: CLI 输入循环)
    std::shared_ptr<LineChannel> inputLines_;
    /// 正在进行的问答 (关掉 channel = 取消这次问答)
    std::shared_ptr<LineChannel> questionLines_;
    /// 服务端最近一份待处理中断列表 (按 interruptId)
    std::map<int64_t, PendingInterrupt> pendingInterrupts_;
    /// 等问答的中断队列 (一次问一条)
    std::deque<PendingInterrupt> interruptQueue_;
    /// 正在问的中断 id (0 = 没有在问)
    int64_t askingInterruptId_ = 0;

    /// 启动输入泵 (幂等): 从 StdinReader 读行, 按有没有中断问答分发给问答或普通输入
    void ensureInputPump(asio::any_io_executor ex);
    asio::awaitable<void> inputPump();

    /// 收到待处理中断全量列表: 新出现的入队问答, 消失的结束问答
    void updatePendingInterrupts(const agentxx::agent::WirePendingInterrupts& list);
    /// 启动下一条问答 (没有排队或已在问时什么都不做)
    void startNextInterruptQuestion();
    /// 一次问答结束 (正常完成或取消)
    void finishInterruptQuestion();
    /// 问一条中断: 逐控件读输入, 完成后发 WireInterruptResponse
    asio::awaitable<void> askInterrupt(PendingInterrupt item);
    /// 从当前问答 channel 读一行 (取消/输入结束时返回 nullopt)
    asio::awaitable<std::optional<std::string>> readQuestionLine();

public:

    asio::awaitable<std::optional<std::string>> getInput();

    /// 覆盖基类: 记下发出输入请求的 reqId, 等受理应答统计待完成的轮次
    uint64_t sendUserInput(std::string sessionId, std::string text) override;

    /// 覆盖基类: 记下启动信息请求的 reqId, 应答时据它识别 (不看 data 字段猜)
    uint64_t requestAppendComponentInfo(std::string sessionId) override;

    /// 还有已受理但没收到 TurnEnd 的轮次 (输入结束 / Ctrl+D 后等它们跑完)
    bool hasPendingTurns() const noexcept {
        return pendingTurns_ > 0;
    }

    StdIOClientAgentIO();
    ~StdIOClientAgentIO() override;

    /// 设置当前会话 sessionId (mode_runners 在建立会话时调用)
    void setSessionId(std::string sessionId) {
        sessionId_ = std::move(sessionId);
    }

    // -----------------------------------------------------------------------
    // 插件适配器接口 (CliPluginAdapter 在 client io 线程调用; 线程安全)
    // -----------------------------------------------------------------------

    /// 代发用户消息 (与用户输入同路径: 经 transport 发送 WireUserInput;
    /// 发送后通知事件接收器)
    void sendPluginUserInput(const std::string& text);

    /// 跨端插件数据上行: WirePluginDataUp → agent 侧插件
    /// - topic 是全名 (`agentxx.client.plugin.<插件名>.<事件>` /
    ///   `agentxx.client.host.*`)
    /// 返回 true 表示已投递 (未连接等失败返回 false)
    bool sendPluginDataUp(const std::string& topic, const std::string& json);

protected:

    // ---- ClientAgentIOBase 被动接收回调 (client 端点实现; 仅由 onPeerMessage 分发) ----
    void onDelta(const agentxx::agent::WireDelta& delta) override;

    void onSync(const agentxx::agent::WireSyncPayload& payload) override;

    /// 处理对端消息: 拦截 WireAppendComponentInfo (启动信息统计), 其余委托基类
    void onPeerMessage(agentxx::agent::WireMessage msg) override;
};

} // namespace agentxx::client
