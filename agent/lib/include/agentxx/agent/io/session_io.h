#pragma once

#include "agentxx/agent/io/wire_messages.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <cstddef>
#include <memory>
#include <string_view>

namespace agentxx {

namespace events {
class EventBus;
}

namespace agent {

/// 会话输出口: 会话运行时交给 BaseAgent 的 io 口
/// - 与连接、transport 无关: 会话产出交给所属的会话运行时发布
class SessionIO {
public:

    virtual ~SessionIO();

    /// 会话产出的一条消息 (增量 / 上下文统计 / 轮次结果 ...)
    /// - 返回 false = 至少一条关注连接未受理
    virtual bool publish(WireMessage msg) = 0;

    /// 把中断与权限的应答服务挂到会话总线上 (轮次开始时由 BaseAgent 调用)
    /// - 重复调用会先移除上一次注册的处理器, 避免 handler 累积、泄漏与悬空 this
    void registerSessionBus(std::shared_ptr<agentxx::events::EventBus> sessionBus);

    /// 从已注册的总线上移除本输出口的处理器 (若总线仍存活)
    void unregisterSessionBus();

    /// 问用户要一次中断询问的应答 (挂起等用户回答)
    virtual asio::awaitable<utilxx_base::Json> requestInterrupt(
        std::string_view sessionId,
        std::string_view interruptNode,
        std::string_view interruptValue,
        std::string_view interruptArgJson
    ) = 0;

    /// 等用户应答的超时 (<= 0 不限)
    virtual std::chrono::milliseconds interruptTimeout() const {
        return std::chrono::milliseconds{0};
    }

    /// 展示历史被整段替换后通知 (重推一次同步)
    virtual void onViewMessagesReplaced() {}

    /// 结果里是否带了已确认的输入值 (空对象 = 取消/过期)
    /// - 权限应答据此判定用户是否真的提交了表单: 结果为已确认的输入值时,
    ///   应答中的 remember (是否"记住本次选择") 才有效
    static bool hasConfirmedValues(const utilxx_base::Json& values);

protected:

    std::weak_ptr<agentxx::events::EventBus> registeredBus_;
    size_t                                   interruptServerId_  = 0;
    size_t                                   permissionServerId_ = 0;
};

} // namespace agent
} // namespace agentxx
