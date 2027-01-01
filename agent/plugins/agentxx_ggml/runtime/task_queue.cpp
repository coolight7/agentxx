#include "task_queue.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace agentxx_ggml {

namespace {

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

TaskQueue::TaskQueue(ModelPool& pool, QueuePolicy policy, LogFn log)
    : pool_(pool), policy_(policy), log_(std::move(log)) {
    if (policy_.workers < 1) {
        policy_.workers = 1;
    }
    if (policy_.workers > kMaxWorkers) {
        policy_.workers = kMaxWorkers;
    }
}

TaskQueue::~TaskQueue() {
    stop();
}

void TaskQueue::spawnWorkerLocked() {
    auto exit = std::make_shared<std::atomic<bool>>(false);
    Worker worker;
    worker.exit   = exit;
    worker.thread = std::thread([this, exit] { runLoop(exit); });
    workers_.push_back(std::move(worker));
}

void TaskQueue::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return;
    }
    stopping_->store(false);
    running_ = true;
    const int32_t count = std::max<int32_t>(1, std::min<int32_t>(policy_.workers, kMaxWorkers));
    while (static_cast<int32_t>(workers_.size()) < count) {
        spawnWorkerLocked();
    }
}

void TaskQueue::stop() {
    std::vector<Worker> workers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && workers_.empty()) {
            return;
        }
        running_ = false;
        if (stopping_) {
            stopping_->store(true);
        }
        workers = std::move(workers_);
        workers_.clear();
    }
    cv_.notify_all();
    for (auto& worker : workers) {
        if (worker.thread.joinable()) {
            worker.thread.join();
        }
    }

    // 还在排队的任务要给出终态，否则调用方会一直等
    std::deque<Job> leftover;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        leftover.swap(queue_);
        runningLabels_.clear();
    }
    for (auto& job : leftover) {
        JobOutcome outcome;
        outcome.canceled = true;
        outcome.error    = "plugin stopped before the job started";
        try {
            job.promise->set_value(outcome);
        } catch (...) {
        }
    }
}

void TaskQueue::setWorkers(int32_t count) {
    count = std::max<int32_t>(1, std::min<int32_t>(count, kMaxWorkers));
    std::vector<Worker> retired;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        policy_.workers = count;
        if (!running_) {
            // 还没有启动：记下数字，start 时按它建线程
            return;
        }
        const int32_t live = static_cast<int32_t>(workers_.size());
        if (count > live) {
            for (int32_t i = live; i < count; ++i) {
                spawnWorkerLocked();
            }
        } else if (count < live) {
            // 多出来的线程：通知它们退出，线程对象先取出来，锁外再 join
            for (int32_t i = count; i < live; ++i) {
                workers_[static_cast<size_t>(i)].exit->store(true);
                retired.push_back(std::move(workers_[static_cast<size_t>(i)]));
            }
            workers_.resize(static_cast<size_t>(count));
        }
    }
    cv_.notify_all();
    for (auto& worker : retired) {
        if (worker.thread.joinable()) {
            worker.thread.join();
        }
    }
    notifyChange();
}

int32_t TaskQueue::workers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<int32_t>(workers_.size());
}

void TaskQueue::setChangeHook(std::function<void()> hook) {
    changeHook_ = std::move(hook);
}

void TaskQueue::notifyChange() {
    if (!changeHook_) {
        return;
    }
    try {
        changeHook_();
    } catch (...) {
        // 状态通知只是面板刷新：失败不影响任务执行，也不应把工作线程带下去
    }
}

JobTicket TaskQueue::submit(std::string label, std::string model, JobFn fn, std::string& error) {
    JobTicket ticket;
    ticket.label  = label;
    ticket.cancel = std::make_shared<std::atomic<bool>>(false);

    auto promise = std::make_shared<std::promise<JobOutcome>>();
    ticket.future = promise->get_future().share();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            error = "inference queue is not running";
            return {};
        }
        if (static_cast<int32_t>(queue_.size()) >= policy_.maxPending) {
            error = "inference queue is full (" + std::to_string(queue_.size())
                    + " waiting, limit " + std::to_string(policy_.maxPending) + ")";
            return {};
        }
        Job job;
        job.label         = std::move(label);
        job.model         = std::move(model);
        job.fn            = std::move(fn);
        job.promise       = promise;
        job.cancel        = ticket.cancel;
        job.submittedAtMs = nowMs();
        queue_.push_back(std::move(job));
    }
    cv_.notify_all();
    // 排队条数变了（面板据此刷新）
    notifyChange();
    return ticket;
}

JobOutcome TaskQueue::wait(const JobTicket& ticket, int64_t timeoutMs) {
    JobOutcome outcome;
    if (!ticket.future.valid()) {
        outcome.error = "job was not accepted";
        return outcome;
    }
    const int64_t limit = timeoutMs > 0 ? timeoutMs : policy_.defaultTimeoutMs;
    if (limit <= 0) {
        return ticket.future.get();
    }
    if (ticket.future.wait_for(std::chrono::milliseconds(limit)) == std::future_status::ready) {
        return ticket.future.get();
    }
    if (ticket.cancel) {
        ticket.cancel->store(true);
        // 还在排队的任务直接摘掉并按取消结束，不再占排队位置
        std::shared_ptr<std::promise<JobOutcome>> pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                if (it->cancel == ticket.cancel) {
                    pending = it->promise;
                    queue_.erase(it);
                    break;
                }
            }
        }
        if (pending) {
            JobOutcome skipped;
            skipped.canceled = true;
            skipped.error    = "canceled before the job started";
            try {
                pending->set_value(std::move(skipped));
            } catch (...) {
            }
            notifyChange();
        }
    }
    outcome.canceled = true;
    outcome.error    = "timed out after " + std::to_string(limit) + "ms waiting for '"
                    + ticket.label + "'";
    return outcome;
}

void TaskQueue::runLoop(std::shared_ptr<std::atomic<bool>> exit) {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(500), [this, &exit] {
                return !queue_.empty() || !running_ || exit->load();
            });
            if (!running_ || exit->load()) {
                return;
            }
            if (queue_.empty()) {
                // 空闲时顺便释放超时未用的模型（真的释放了才通知面板）
                lock.unlock();
                if (pool_.releaseIdle(nowMs())) {
                    notifyChange();
                }
                continue;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            runningLabels_.push_back(job.label);
        }
        // 队列少了一条、正在执行的任务变了
        notifyChange();

        JobOutcome outcome;
        CancelCheck cancel = [flag = job.cancel, stop = stopping_] {
            return flag->load() || stop->load();
        };

        if (job.cancel->load()) {
            outcome.canceled = true;
            outcome.error    = "canceled before the job started";
        } else {
            ResidentModel* model = nullptr;
            std::string    acquireError;
            model = pool_.acquire(job.model, acquireError);
            if (model == nullptr) {
                outcome.error = acquireError;
            } else {
                {
                    // 同一模型的多个任务在这里排队；不同模型的任务可以同时跑
                    std::lock_guard<std::mutex> useLock(model->useMutex);
                    try {
                        job.fn(*model, cancel, outcome);
                    } catch (const std::exception& e) {
                        outcome.ok    = false;
                        outcome.error = std::string{"job failed: "} + e.what();
                    } catch (...) {
                        outcome.ok    = false;
                        outcome.error = "job failed: unknown error";
                    }
                }
                pool_.release(model);
            }
        }
        // 模型可能刚加载完或加载失败
        notifyChange();

        if (!outcome.ok && !outcome.canceled && !outcome.error.empty()) {
            if (log_) {
                log_("job '" + job.label + "' failed: " + outcome.error);
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = std::find(runningLabels_.begin(), runningLabels_.end(), job.label);
            if (it != runningLabels_.end()) {
                runningLabels_.erase(it);
            }
            if (outcome.ok) {
                completed_++;
            } else {
                failed_++;
                if (!outcome.error.empty()) {
                    lastError_ = outcome.error;
                }
            }
        }
        try {
            job.promise->set_value(outcome);
        } catch (...) {
        }
        pool_.releaseIdle(nowMs());
        // 正在执行的任务清空、计数与最近错误已更新
        notifyChange();
    }
}

std::string TaskQueue::statusJson() const {
    const QueueState current = state();
    utilxx_base::Json root   = utilxx_base::Json::object();
    root["running"]     = current.running;
    root["workers"]     = static_cast<int64_t>(current.workers);
    root["busy"]        = static_cast<int64_t>(current.busy);
    root["pending"]     = static_cast<int64_t>(current.pending);
    root["max_pending"] = static_cast<int64_t>(current.maxPending);
    root["current"]     = current.current;
    root["completed"]   = current.completed;
    root["failed"]      = current.failed;
    if (!current.lastError.empty()) {
        root["last_error"] = current.lastError;
    }
    return root.dump(2);
}

QueueState TaskQueue::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    QueueState                  state;
    state.running     = running_;
    state.workers     = static_cast<int32_t>(workers_.size());
    state.busy        = static_cast<int32_t>(runningLabels_.size());
    state.pending     = static_cast<int32_t>(queue_.size());
    state.maxPending  = policy_.maxPending;
    state.completed   = completed_;
    state.failed      = failed_;
    state.lastError   = lastError_;
    for (const auto& label : runningLabels_) {
        if (!state.current.empty()) {
            state.current += ", ";
        }
        state.current += label;
    }
    return state;
}

} // namespace agentxx_ggml
