#include "agentxx/agent/io/agent_session_directory.h"

#include "agentxx/agent/io/host_endpoint.h"
#include <algorithm>

namespace agentxx {
namespace agent {

AgentSessionDirectory::~AgentSessionDirectory() {
    // 停止登记表里的运行时: 驱动协程持有运行时的强引用, 端点先销毁也不会让它失效
    for (auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt) {
            rt->stop();
        }
    }
}

std::shared_ptr<SessionRuntime> AgentSessionDirectory::getOrCreate(
    const std::string&                                      sessionId,
    const std::function<std::shared_ptr<SessionRuntime>()>& create
) {
    if (auto it = sessions_.find(sessionId); it != sessions_.end()) {
        if (it->second && !it->second->stopped()) {
            return it->second;
        }
        // 已停止的运行时不能再用: 移出登记表 (驱动循环可能还没退出, 先留在退役列表)
        if (it->second) {
            retiredSessions_.push_back(std::move(it->second));
        }
        sessions_.erase(it);
    }
    auto runtime = create ? create() : nullptr;
    if (runtime) {
        sessions_.emplace(sessionId, runtime);
    }
    return runtime;
}

std::shared_ptr<SessionRuntime> AgentSessionDirectory::find(const std::string& sessionId) const {
    auto it = sessions_.find(sessionId);
    return it == sessions_.end() ? nullptr : it->second;
}

void AgentSessionDirectory::stopSession(const std::string& sessionId) {
    auto it = sessions_.find(sessionId);
    if (it == sessions_.end()) {
        return;
    }
    auto runtime = std::move(it->second);
    sessions_.erase(it);
    if (runtime) {
        runtime->stop();
        retiredSessions_.push_back(std::move(runtime));
    }
}

void AgentSessionDirectory::stopAll() {
    auto runtimes = std::move(sessions_);
    sessions_.clear();
    for (auto& [sid, rt] : runtimes) {
        (void)sid;
        if (rt) {
            rt->stop();
            retiredSessions_.push_back(std::move(rt));
        }
    }
}

bool AgentSessionDirectory::hasActiveWork() const {
    for (const auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt && rt->turnActive()) {
            return true;
        }
    }
    return false;
}

bool AgentSessionDirectory::hasRunningSessions() const {
    // 退役列表在驱动循环退出后收缩
    std::erase_if(retiredSessions_, [](const std::shared_ptr<SessionRuntime>& rt) {
        return !rt || !rt->running();
    });
    for (const auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt && rt->running()) {
            return true;
        }
    }
    for (const auto& rt : retiredSessions_) {
        if (rt && rt->running()) {
            return true;
        }
    }
    return false;
}

void AgentSessionDirectory::forEachRuntime(const std::function<void(SessionRuntime&)>& fn) const {
    if (!fn) {
        return;
    }
    for (const auto& [sid, rt] : sessions_) {
        (void)sid;
        if (rt) {
            fn(*rt);
        }
    }
}

} // namespace agent
} // namespace agentxx
