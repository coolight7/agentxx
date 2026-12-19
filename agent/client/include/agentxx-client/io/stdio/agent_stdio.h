#pragma once

#include "agentxx/agent/io/agent_io.h"
#include "agentxx-client/util/console_state.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"
#include <iostream>
#include <optional>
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

class StdIOClientAgentIO : public agentxx::agent::AgentIOBase {
private:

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

public:

    asio::awaitable<std::optional<std::string>> getInput() override;

    asio::awaitable<utilxx_base::Json> handleInterrupt(
        std::string_view sessionId,
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    ) override;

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

    // ---- AgentIOBase 被动接收回调 (client 端点实现; 仅由 onPeerMessage 分发) ----
    void onDelta(const agentxx::agent::WireDelta& delta) override;

    void onSync(const agentxx::agent::WireSyncPayload& payload) override;

    /// 处理对端消息: 拦截 WireAppendComponentInfo (启动信息统计), 其余委托基类
    void onPeerMessage(agentxx::agent::WireMessage msg) override;
};

} // namespace agentxx::client
