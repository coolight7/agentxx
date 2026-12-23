#include "task_queue.h"

#include "utilxx_base/json.h"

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
    : pool_(pool), policy_(policy), log_(std::move(log)) {}

TaskQueue::~TaskQueue() {
    stop();
}

void TaskQueue::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return;
    }
    stopping_->store(false);
    running_ = true;
    worker_  = std::thread([this] { runLoop(); });
}

void TaskQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        running_ = false;
        if (stopping_) {
            stopping_->store(true);
        }
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }

    // 还在排队的任务要给出终态，否则调用方会一直等
    std::deque<Job> leftover;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        leftover.swap(queue_);
        current_.clear();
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
    cv_.notify_one();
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

void TaskQueue::runLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(500), [this] {
                return !queue_.empty() || !running_;
            });
            if (queue_.empty()) {
                if (!running_) {
                    return;
                }
                // 空闲时顺便释放超时未用的模型（真的释放了才通知面板）
                lock.unlock();
                if (pool_.releaseIdle(nowMs())) {
                    notifyChange();
                }
                continue;
            }
            job = std::move(queue_.front());
            queue_.pop_front();
            current_ = job.label;
        }
        // 队列少了一条、当前任务变了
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
                try {
                    job.fn(*model, cancel, outcome);
                } catch (const std::exception& e) {
                    outcome.ok    = false;
                    outcome.error = std::string{"job failed: "} + e.what();
                } catch (...) {
                    outcome.ok    = false;
                    outcome.error = "job failed: unknown error";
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
            current_.clear();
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
        // 当前任务清空、计数与最近错误已更新
        notifyChange();
    }
}

std::string TaskQueue::statusJson() const {
    const QueueState current = state();
    utilxx_base::Json root   = utilxx_base::Json::object();
    root["running"]     = current.running;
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
    state.pending     = static_cast<int32_t>(queue_.size());
    state.maxPending  = policy_.maxPending;
    state.current     = current_;
    state.completed   = completed_;
    state.failed      = failed_;
    state.lastError   = lastError_;
    return state;
}

} // namespace agentxx_ggml
