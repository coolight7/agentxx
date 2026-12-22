#pragma once

#include "agentxx/agent/async_work.h"
#include <cstdint>
#include <memory>
#include <string_view>

namespace agentxx {
namespace agent {

class AgentHost;
class AgentContext;

/// 后台任务服务 (进程一份, 挂在 [AgentHost] 上)
///
/// 持有 AsyncWorkManager, 对外给出提交/取消/查询这几组入口;
/// AgentHost 不再逐条转发, 调用方拿 `host->asyncWork()` 直接用它。
///
/// 线程模型与 AsyncWorkManager 一致: 提交/取消/查询可在任意线程,
/// 队列推进与任务运行在 AgentHost 的 io 线程上。
class AsyncWorkService {
public:
    /// 创建服务并建好它持有的管理器
    static std::unique_ptr<AsyncWorkService> create(std::shared_ptr<AgentHost> host);
    ~AsyncWorkService();

    AsyncWorkService(const AsyncWorkService&)            = delete;
    AsyncWorkService& operator=(const AsyncWorkService&) = delete;

    /// 提交一个后台任务 (任意线程)
    /// - 只做校验 + 入队; 只有"未启用"与"参数非法"会被拒, 不会因额度/排队条数被拒
    AsyncWorkSubmitResult
        submit(AsyncWorkSpec spec, std::shared_ptr<AgentContext> creator = nullptr);

    /// 取消单条 (`claimResult` 为真时接管结果: 收尾不再把结果投递给创建者会话)
    bool cancel(std::string_view asyncId, bool claimResult = false);

    /// 抹掉一条排队中任务的剩余延时, 让它立即进入排队起跑
    /// - 只对排队中 (`queued`) 的条目有效; 运行中/终态/不存在返回 false
    /// - 原本就没延时也返回 true (语义是"让它现在就能跑")
    bool startNow(std::string_view asyncId);

    /// 调整一条排队中任务的起跑延时 (`delayMs` = 0 即移除延时)
    /// - 只对排队中 (`queued`) 的条目有效; 返回 false 表示不存在或不在排队中
    /// - 排队超时的计时起点跟着延时重算
    bool setDelay(std::string_view asyncId, int64_t delayMs);

    /// 等一条后台任务进入终态 ([agentxx_async_await] 用)
    /// - 只负责等: 任务到了就返回, 超时/取消也返回; 正文由调用方读任务表
    /// - 等待期间在条目上登记一次等待: 任务收尾时有人接了正文, 本次不再自动投递
    asio::awaitable<AsyncWorkManager::WaitOutcome> waitTerminal(
        std::string_view                              asyncId,
        int64_t                                       timeoutMs,
        std::shared_ptr<neograph::graph::CancelToken> token
    );

    /// 一条后台任务自己的取消令牌 (不属于该会话或任务不存在时为空)
    /// - 在后台任务里执行的工具用它, 使工具只随任务被取消
    std::shared_ptr<neograph::graph::CancelToken>
        cancelTokenFor(std::string_view asyncId, std::string_view creatorSessionId) const;

    /// 按创建者批量取消 (`creator` 为空 = 全部)
    size_t cancelByCreator(const std::shared_ptr<AgentContext>& creator = nullptr);

    /// 按创建者会话批量取消
    size_t cancelBySession(std::string_view creatorSessionId);

    /// 按归属标记批量取消 (`owner` 由提交方填, 插件用 `plugin:<实例名>`)
    /// - 插件禁用/卸载时按它回收自己提交的任务 (只置取消令牌, 终态照常记录)
    size_t cancelByOwner(std::string_view owner);

    /// 单条任务 JSON (不存在 = 空对象)
    utilxx_base::Json entryJson(std::string_view asyncId) const;

    /// 任务清单 JSON (`creatorAgentId` / `creatorSessionId` 为空 = 不过滤)
    utilxx_base::Json listJson(
        std::string_view creatorAgentId   = {},
        std::string_view creatorSessionId = {},
        bool             includeFinished  = true,
        size_t           limit            = 20
    ) const;

    /// 关停: 取消全部在跑与排队项 (`return` 处理条数)
    size_t shutdown(std::string_view reason);

    /// 运行中的任务数 / 排队中的任务数 (诊断与测试用; `queueKey` 为空 = 全部)
    size_t runningCount() const;
    size_t queuedCount(std::string_view queueKey = {}) const;

private:
    explicit AsyncWorkService(std::shared_ptr<AgentHost> host);

    /// 管理器本体 (内部调度用: pump / runner / 定时器回调)
    AsyncWorkManager& manager() const;

    /// 调度回调直接读管理器
    friend class AsyncWorkManager;

    /// 共享持有: 等待协程在挂起期间自己持一份强引用 (见 WaitGuard)
    std::shared_ptr<AsyncWorkManager> manager_;
};

} // namespace agent
} // namespace agentxx
