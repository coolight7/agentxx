#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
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

/// 一条连接的状态 (只在本端点的 io 线程访问)
struct ConnectionState {
    std::shared_ptr<AgentIOTransportBase> transport;
    ClientRole                            role = ClientRole::Ui;
    std::vector<std::string>              capabilities;
    bool                                  handshaken = false;
    std::chrono::milliseconds             interruptTimeout = std::chrono::milliseconds{-1};
    size_t                                deltaBufferCap = 0;
    /// 该连接注册的 host tool (agentId -> 工具名)
    std::map<std::string, std::vector<std::string>, std::less<>> hostTools;

    bool hasCapability(std::string_view cap) const {
        for (const auto& c : capabilities) {
            if (c == cap) {
                return true;
            }
        }
        return false;
    }
};

/// 连接表: 连接的登记与移除、能力与覆盖参数查询、握手标记、每连接 host tool 名表
///
/// 只保存连接级状态; 关注集合、广播订阅与出站分发见各自的对象。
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

    /// 移除一条连接
    void remove(const std::shared_ptr<AgentIOTransportBase>& transport);

    ConnectionState* find(const std::shared_ptr<AgentIOTransportBase>& transport);
    const ConnectionState*
        find(const std::shared_ptr<AgentIOTransportBase>& transport) const;

    bool   contains(const std::shared_ptr<AgentIOTransportBase>& transport) const;
    size_t size() const noexcept {
        return connections_.size();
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

private:

    Map connections_;
};

} // namespace agent
} // namespace agentxx
