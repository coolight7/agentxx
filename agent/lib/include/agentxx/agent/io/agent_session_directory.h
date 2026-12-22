#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace agent {

class SessionRuntime;

/// 一个根下的会话运行时目录
///
/// - 按 sessionId 取或建运行时 (同一 sessionId 只有一个)
/// - 已停止的运行时移出登记表, 放进退役列表供收尾等待驱动循环退出
///   (循环退出后自动从退役列表清掉)
/// - 不创建运行时本身, 只管理登记与停止; 创建步骤由调用方提供
class AgentSessionDirectory {
public:

    ~AgentSessionDirectory();

    /// 取或建一个会话运行时
    /// - 已有且未停止时直接返回
    /// - 已停止的条目移进退役列表后调用 [create] 新建 (create 返回空 = 不可用)
    std::shared_ptr<SessionRuntime> getOrCreate(
        const std::string&                                 sessionId,
        const std::function<std::shared_ptr<SessionRuntime>()>& create
    );

    /// 按 sessionId 找会话运行时 (没有则空)
    std::shared_ptr<SessionRuntime> find(const std::string& sessionId) const;

    /// 停止一个会话运行时并从登记表移除
    void stopSession(const std::string& sessionId);

    /// 停止全部会话运行时并从登记表移除
    void stopAll();

    /// 还有会话在跑轮次或有排队输入 (一次性运行收尾前等它们跑完)
    bool hasActiveWork() const;

    /// 还有会话运行时的驱动循环没退出 (停止后等循环结束再释放)
    bool hasRunningSessions() const;

    /// 对登记表中的每个运行时调用 fn (不含已停止的退役项)
    void forEachRuntime(const std::function<void(SessionRuntime&)>& fn) const;

    /// 当前登记表里的运行时个数 (含已停止但未清理的条目)
    size_t size() const noexcept {
        return sessions_.size();
    }

private:

    std::map<std::string, std::shared_ptr<SessionRuntime>, std::less<>> sessions_;
    /// 已停止但驱动循环可能还没退出的运行时 (收尾等待与计数用; 退出后自动清掉)
    mutable std::vector<std::shared_ptr<SessionRuntime>> retiredSessions_;
};

} // namespace agent
} // namespace agentxx
