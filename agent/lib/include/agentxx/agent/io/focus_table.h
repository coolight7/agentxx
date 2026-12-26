#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 会话地址: 根 id + 该根下的会话 id
struct SessionKey {
    std::string agentId;
    std::string sessionId;

    bool operator<(const SessionKey& other) const noexcept {
        if (agentId != other.agentId) {
            return agentId < other.agentId;
        }
        return sessionId < other.sessionId;
    }
    bool operator==(const SessionKey& other) const noexcept {
        return agentId == other.agentId && sessionId == other.sessionId;
    }
};

/// 一条连接上某个关注会话的状态
struct FocusState {
    int32_t historyTail = -1; ///< -1 = 用服务端默认值
};

/// 关注集合: 每条连接关注了哪些会话 (按连接与 (agentId, sessionId) 记录)
///
/// 只保存关注关系; 连接本身的生命周期与握手状态见 [ConnectionTable]。
class FocusTable {
public:

    /// 登记/更新一条连接对某会话的关注
    void set(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId,
        int32_t                                      historyTail
    );

    /// 取消关注
    void erase(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId
    );

    /// 连接断开: 清掉该连接的全部关注项
    void eraseConnection(const std::shared_ptr<AgentIOTransportBase>& transport);

    /// 根卸载: 清掉全部连接对该根会话的关注项
    void eraseAgent(const std::string& agentId);

    bool isFocused(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId
    ) const;

    /// 该连接是否已关注该根的任何会话
    bool focusesAnyOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId
    ) const;

    /// 对关注了该会话的每条连接调用 fn(transport, focus)
    template<typename Fn>
    void forEachFocused(
        const std::string& agentId,
        const std::string& sessionId,
        Fn&&               fn
    ) const {
        const SessionKey key{agentId, sessionId};
        for (const auto& [transport, bySession] : focuses_) {
            const auto it = bySession.find(key);
            if (it != bySession.end()) {
                fn(transport, it->second);
            }
        }
    }

    /// 对某条连接关注的每个会话调用 fn(agentId, sessionId)
    template<typename Fn>
    void forEachFocusedSessionOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        Fn&&                                         fn
    ) const {
        const auto it = focuses_.find(transport);
        if (it == focuses_.end()) {
            return;
        }
        for (const auto& [key, _] : it->second) {
            (void)_;
            fn(key.agentId, key.sessionId);
        }
    }

private:

    std::map<
        std::shared_ptr<AgentIOTransportBase>,
        std::map<SessionKey, FocusState>,
        std::owner_less<>>
        focuses_;
};

} // namespace agent
} // namespace agentxx
