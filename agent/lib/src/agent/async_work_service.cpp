#include "agentxx/agent/async_work_service.h"

#include "agentxx/agent/agent_host.h"

namespace agentxx {
namespace agent {

AsyncWorkService::AsyncWorkService(std::shared_ptr<AgentHost> host) :
    manager_(std::make_shared<AsyncWorkManager>(std::weak_ptr<AgentHost>{host})) {}

AsyncWorkService::~AsyncWorkService() = default;

std::unique_ptr<AsyncWorkService> AsyncWorkService::create(std::shared_ptr<AgentHost> host) {
    return std::unique_ptr<AsyncWorkService>(new AsyncWorkService(std::move(host)));
}

AsyncWorkSubmitResult
    AsyncWorkService::submit(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator) {
    return manager_->submit(std::move(spec), std::move(creator));
}

bool AsyncWorkService::cancel(std::string_view asyncId, bool claimResult) {
    return manager_->cancel(asyncId, claimResult);
}

bool AsyncWorkService::startNow(std::string_view asyncId) {
    return manager_->startNow(asyncId);
}

bool AsyncWorkService::setDelay(std::string_view asyncId, int64_t delayMs) {
    return manager_->setDelay(asyncId, delayMs);
}

asio::awaitable<AsyncWorkManager::WaitOutcome> AsyncWorkService::waitTerminal(
    std::string_view                              asyncId,
    int64_t                                       timeoutMs,
    std::shared_ptr<neograph::graph::CancelToken> token
) {
    // 直接转交管理器返回的等待对象 (不再包一层协程帧存服务的裸 this)
    return manager_->waitTerminal(asyncId, timeoutMs, std::move(token));
}

std::shared_ptr<neograph::graph::CancelToken>
    AsyncWorkService::cancelTokenFor(std::string_view asyncId, std::string_view creatorSessionId) const {
    return manager_->cancelTokenFor(asyncId, creatorSessionId);
}

size_t AsyncWorkService::cancelByCreator(const std::shared_ptr<AgentContext>& creator) {
    return manager_->cancelByCreator(creator);
}

size_t AsyncWorkService::cancelBySession(std::string_view creatorSessionId) {
    return manager_->cancelBySession(creatorSessionId);
}

size_t AsyncWorkService::cancelByOwner(std::string_view owner) {
    return manager_->cancelByOwner(owner);
}

utilxx_base::Json AsyncWorkService::entryJson(std::string_view asyncId) const {
    return manager_->entryJson(asyncId);
}

utilxx_base::Json AsyncWorkService::listJson(
    std::string_view creatorAgentId,
    std::string_view creatorSessionId,
    bool             includeFinished,
    size_t           limit
) const {
    return manager_->listJson(creatorAgentId, creatorSessionId, includeFinished, limit);
}

size_t AsyncWorkService::shutdown(std::string_view reason) {
    return manager_->shutdown(reason);
}

size_t AsyncWorkService::runningCount() const {
    return manager_->runningCount();
}

size_t AsyncWorkService::queuedCount(std::string_view queueKey) const {
    return manager_->queuedCount(queueKey);
}

AsyncWorkManager& AsyncWorkService::manager() const {
    return *manager_;
}

} // namespace agent
} // namespace agentxx
