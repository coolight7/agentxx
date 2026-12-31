#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class AgentIOTransportBase;

/// 连接角色
enum class ClientRole : uint8_t {
    /// 界面/交互端点 (终端界面、远程客户端): 参与"还有没有存活的界面连接"判断
    Ui = 0,
    /// 控制面/命令面角色 (不参与上述判断)
    Control = 1,
};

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

/// 一条连接的进程级广播订阅状态
struct BroadcastWatchState {
    std::map<std::string, uint64_t, std::less<>> tokens;
    std::set<std::string, std::less<>>           pending;
};

/// 一条连接的状态 (只在本端点的 io 线程访问)
///
/// 这条连接的全部状态都放在这一条记录里: 登记与角色、能力、握手、覆盖参数、
/// host tool 名表、关注集合、广播订阅。连接断开删掉记录就全部清掉。
struct ConnectionState {
    std::shared_ptr<AgentIOTransportBase> transport;
    ClientRole                            role = ClientRole::Ui;
    std::vector<std::string>              capabilities;
    bool                                  handshaken = false;
    std::chrono::milliseconds             interruptTimeout = std::chrono::milliseconds{-1};
    size_t                                deltaBufferCap = 0;
    /// 该连接注册的 host tool (agentId -> 工具名)
    std::map<std::string, std::vector<std::string>, std::less<>> hostTools;
    /// 该连接关注的会话 (会话地址 -> 历史尾窗)
    std::map<SessionKey, FocusState> focuses;
    /// 该连接的进程级广播订阅 (频道 -> 订阅号, 以及等待频道声明的订阅)
    BroadcastWatchState broadcasts;

    bool hasCapability(std::string_view cap) const {
        for (const auto& c : capabilities) {
            if (c == cap) {
                return true;
            }
        }
        return false;
    }
};

/// 连接表: 每条连接一条记录 (登记与移除、能力与覆盖参数、握手标记、host tool 名表、
/// 关注集合、广播订阅状态)
///
/// 出站分发见 [SessionEventFanout]; 广播订阅的收发见 HostEndpoint 的广播处理。
class ConnectionTable {
public:

    using Map
        = std::map<std::shared_ptr<AgentIOTransportBase>, ConnectionState, std::owner_less<>>;

    /// 登记一条连接 (已存在时替换为空状态)
    void add(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        ClientRole                                   role,
        std::chrono::milliseconds                    interruptTimeout,
        size_t                                       deltaBufferCap
    );

    /// 移除一条连接 (它的关注集合与广播订阅随记录一起消失)
    void remove(const std::shared_ptr<AgentIOTransportBase>& transport);

    ConnectionState* find(const std::shared_ptr<AgentIOTransportBase>& transport);
    const ConnectionState*
        find(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    bool   contains(const std::shared_ptr<AgentIOTransportBase>& transport) const;
    size_t size() const noexcept {
        return connections_.size();
    }

    /// 全部连接 (可改: 广播频道声明时要给等待中的连接补订阅)
    Map& all() noexcept {
        return connections_;
    }
    const Map& all() const noexcept {
        return connections_;
    }

    /// 是否存在存活的界面连接 (Control 角色不算)
    bool hasAliveUiConnection() const noexcept;

    /// 取连接的覆盖参数 (未设置时返回 fallback)
    std::chrono::milliseconds interruptTimeoutOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        std::chrono::milliseconds                    fallback
    ) const;
    size_t deltaBufferCapOf(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        size_t                                       fallback
    ) const;

    bool isControl(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 该连接声明的能力清单 (连接不存在时返回空)
    std::vector<std::string>
        capabilitiesOf(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 该连接是否已完成握手
    bool isHandshaken(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    /// 该连接在某个根下登记的 host tool 名表 (没有时创建空表)
    std::vector<std::string>&
        hostToolsOf(const std::shared_ptr<AgentIOTransportBase>& transport, const std::string& agentId);

    /// 该连接在某个根下登记的 host tool 名表 (未登记返回空指针)
    std::vector<std::string>* findHostTools(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId
    );

    /// 找一条注册了该 host tool 且存活的连接 (没有返回空)
    std::shared_ptr<AgentIOTransportBase>
        findHostToolTransport(const std::string& agentId, std::string_view name) const;

    /// 清掉全部连接对该根的 host tool 登记 (根卸载)
    void eraseHostTools(const std::string& agentId);

    // ----- 关注集合 -----

    /// 登记/更新一条连接对某会话的关注
    void setFocus(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId,
        int32_t                                      historyTail
    );

    /// 取消一条连接对某会话的关注
    void eraseFocus(
        const std::shared_ptr<AgentIOTransportBase>& transport,
        const std::string&                           agentId,
        const std::string&                           sessionId
    );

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

    /// 根卸载: 清掉全部连接对该根会话的关注项
    void eraseFocusAgent(const std::string& agentId);

    /// 对关注了该会话的每条连接调用 fn(transport, focus)
    template<typename Fn>
    void forEachFocused(
        const std::string& agentId,
        const std::string& sessionId,
        Fn&&               fn
    ) const {
        const SessionKey key{agentId, sessionId};
        for (const auto& [transport, state] : connections_) {
            const auto it = state.focuses.find(key);
            if (it != state.focuses.end()) {
                fn(transport, it->second);
            }
        }
    }

    // ----- 广播订阅状态 -----

    /// 该连接的广播订阅状态 (连接没有记录时返回空指针)
    BroadcastWatchState*
        findBroadcasts(const std::shared_ptr<AgentIOTransportBase>& transport);

private:

    /// 取/建一条连接的记录
    ConnectionState& stateFor(const std::shared_ptr<AgentIOTransportBase>& transport);

    Map connections_;
};

} // namespace agent
} // namespace agentxx
