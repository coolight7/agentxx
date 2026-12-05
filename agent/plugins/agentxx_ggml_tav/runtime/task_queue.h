/// 任务队列：重任务串行执行，按模型取用，超时可取消。
///
/// 为什么只有一个工作线程：本地设备的 CPU/GPU 有限，两个大模型同时推理会互相
/// 抢线程与显存，整体耗时反而更长。需要并行时由上层多开插件实例，而不是让一个
/// 实例内部并发。
#pragma once

#include "engine.h"
#include "model_pool.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace agentxx_ggml_tav {

/// 一次任务的结果
struct JobOutcome {
    bool        ok       = false;
    bool        canceled = false;
    std::string error;  ///< 失败原因（给工具调用方看）
    std::string output; ///< 任务的文本结果（由任务自己填）
};

/// 提交后的凭据
struct JobTicket {
    std::shared_future<JobOutcome>     future;
    std::shared_ptr<std::atomic<bool>> cancel;
    std::string                        label;
};

/// 任务体：拿到已经加载好的模型，`cancel` 置位时应尽快返回；结果写进 `outcome`
using JobFn = std::function<void(ResidentModel& model, const CancelCheck& cancel, JobOutcome& outcome)>;

class TaskQueue {
public:
    TaskQueue(ModelPool& pool, QueuePolicy policy, LogFn log);
    ~TaskQueue();

    TaskQueue(const TaskQueue&)            = delete;
    TaskQueue& operator=(const TaskQueue&) = delete;

    void start();
    void stop();

    /// 提交任务；队列满或已停止时写 `error` 并返回空凭据（`future` 无效）
    JobTicket submit(std::string label, std::string model, JobFn fn, std::string& error);

    /// 等待结果；超时会把任务的取消标记置位
    JobOutcome wait(const JobTicket& ticket, int64_t timeoutMs);

    /// 队列状态（JSON）
    std::string statusJson() const;

private:
    struct Job {
        std::string                                  label;
        std::string                                  model;
        JobFn                                        fn;
        std::shared_ptr<std::promise<JobOutcome>>    promise;
        std::shared_ptr<std::atomic<bool>>           cancel;
        int64_t                                      submittedAtMs = 0;
    };

    void runLoop();

    ModelPool&                pool_;
    QueuePolicy               policy_;
    LogFn                     log_;

    mutable std::mutex        mutex_;
    std::condition_variable   cv_;
    std::deque<Job>           queue_;
    std::thread               worker_;
    bool                      running_ = false;
    /// 停止插件时置位，正在执行的任务据此尽快退出
    std::shared_ptr<std::atomic<bool>> stopping_ = std::make_shared<std::atomic<bool>>(false);
    std::string               current_;
    int64_t                   completed_ = 0;
    int64_t                   failed_    = 0;
    std::string               lastError_;
};

} // namespace agentxx_ggml_tav
