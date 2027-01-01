/// 任务队列：重任务排队执行，按模型取用，超时可取消。
///
/// 默认只有一条工作线程：本机的 CPU/GPU 有限，两个大模型同时推理会互相抢线程与
/// 显存，整体耗时反而更长。需要并行时用 `queue.workers` 或在运行时 `setWorkers`
/// 增减线程；同一模型的多个任务会自动排队（`ResidentModel::useMutex`），不同模型
/// 的任务才会同时执行。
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
#include <vector>

namespace agentxx_ggml {

/// 一次任务的结果
struct JobOutcome {
    bool        ok       = false;
    bool        canceled = false;
    std::string error;  ///< 失败原因（给工具调用方看）
    std::string output; ///< 任务的文本结果（由任务自己填）
};

/// 队列运行态（`state()` 返回的普通数据）
struct QueueState {
    bool        running    = false;
    int32_t     workers    = 0;  ///< 工作线程数
    int32_t     busy       = 0;  ///< 正在执行的任务数
    int32_t     pending    = 0;  ///< 排队等待的任务数
    int32_t     maxPending = 0;
    std::string current; ///< 正在执行的任务名（多个用 ", " 连接；空 = 空闲）
    int64_t     completed = 0;
    int64_t     failed    = 0;
    std::string lastError;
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

    /// 改工作线程数（1..kMaxWorkers）；运行中也可调用
    ///
    /// 减少时多出来的线程做完手上的任务就退出，函数等它们退出后返回。
    void setWorkers(int32_t count);

    /// 当前工作线程数
    int32_t workers() const;

    /// 提交任务；队列满或已停止时写 `error` 并返回空凭据（`future` 无效）
    JobTicket submit(std::string label, std::string model, JobFn fn, std::string& error);

    /// 等待结果；超时会把任务的取消标记置位
    JobOutcome wait(const JobTicket& ticket, int64_t timeoutMs);

    /// 登记状态变更回调（队列内容 / 正在跑的任务 / 模型加载与换出都会触发）
    ///
    /// 回调在工作线程或提交任务的线程上执行，必须很快返回且不要抛异常；
    /// 侧边栏面板用它合并成一次快照推送。只在 [start] 前设置。
    void setChangeHook(std::function<void()> hook);

    /// 队列状态（JSON）
    std::string statusJson() const;

    /// 队列运行态（内部加锁，任意线程可读）
    QueueState state() const;

private:
    /// 工作线程的上限：再多也只是抢同一批 CPU 核
    static constexpr int32_t kMaxWorkers = 64;

    struct Job {
        std::string                                  label;
        std::string                                  model;
        JobFn                                        fn;
        std::shared_ptr<std::promise<JobOutcome>>    promise;
        std::shared_ptr<std::atomic<bool>>           cancel;
        int64_t                                      submittedAtMs = 0;
    };

    struct Worker {
        std::thread                        thread;
        std::shared_ptr<std::atomic<bool>> exit; ///< 置位后该线程做完了就退出
    };

    /// 新建一个工作线程（调用方已持锁）
    void spawnWorkerLocked();

    void runLoop(std::shared_ptr<std::atomic<bool>> exit);

    /// 通知一次状态变更（回调抛异常不向外传播，否则会杀死工作线程）
    void notifyChange();

    ModelPool&                pool_;
    QueuePolicy               policy_;
    LogFn                     log_;

    mutable std::mutex        mutex_;
    std::condition_variable   cv_;
    std::deque<Job>           queue_;
    std::vector<Worker>       workers_;
    std::vector<std::string>  runningLabels_; ///< 正在执行的任务名
    bool                      running_ = false;
    /// 停止插件时置位，正在执行的任务据此尽快退出
    std::shared_ptr<std::atomic<bool>> stopping_ = std::make_shared<std::atomic<bool>>(false);
    int64_t                   completed_ = 0;
    int64_t                   failed_    = 0;
    std::string               lastError_;
    std::function<void()>     changeHook_;
};

} // namespace agentxx_ggml
