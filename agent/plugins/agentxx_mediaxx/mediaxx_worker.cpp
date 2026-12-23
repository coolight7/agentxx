#include "mediaxx_worker.h"

#include "mediaxx_library.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace agentxx_mediaxx {

MediaxxWorker::~MediaxxWorker() { stop(); }

bool MediaxxWorker::start(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return true;
    }
    stopping_ = false;
    try {
        thread_ = std::thread([this]() { loop(); });
    } catch (const std::exception& e) {
        error = std::string{"cannot start mediaxx worker thread: "} + e.what();
        return false;
    }
    running_ = true;
    return true;
}

void MediaxxWorker::stop() {
    std::deque<Pending> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        stopping_ = true;
        dropped.swap(queue_);
    }
    // 没开始的任务立刻按已取消结束, 不等正在执行的任务做完: 等待方不会被挂住
    for (auto& item : dropped) {
        if (item.job) {
            item.job->finish(MediaxxOutcome::canceledByCaller());
        }
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        stopping_ = false;
    }
}

bool MediaxxWorker::stoppingNow() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stopping_;
}

std::shared_ptr<MediaxxJob> MediaxxWorker::submit(MediaxxJobKind kind, Work work) {
    if (!work) {
        return nullptr;
    }
    auto job = std::make_shared<MediaxxJob>(kind);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || stopping_) {
            return nullptr;
        }
        queue_.push_back(Pending{job, std::move(work)});
    }
    cv_.notify_one();
    return job;
}

size_t MediaxxWorker::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void MediaxxWorker::loop() {
    for (;;) {
        Pending item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) {
                    return;
                }
                continue;
            }
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        if (!item.job) {
            continue;
        }
        if (!item.job->beginRun()) {
            // 排队期间已被取消: 结束它, 让等待方立刻拿到结果
            item.job->finish(MediaxxOutcome::canceledByCaller());
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            currentJob_ = item.job;
        }
        const bool isFftools = item.job->cancelable();
        bool       enterLibrary = true;
        if (isFftools) {
            fftoolsRunning_.store(true, std::memory_order_relaxed);
            // 同一进程里的实例共用一份库: 拿到执行权才能进库, 等权期间可被取消
            enterLibrary = waitForFftoolsSlot(*item.job);
            if (enterLibrary) {
                insideFftools_.store(true, std::memory_order_relaxed);
            }
        }
        MediaxxOutcome outcome;
        if (!enterLibrary) {
            outcome = MediaxxOutcome::canceledByCaller();
        } else {
            try {
                outcome = item.work();
            } catch (const std::exception& e) {
                outcome = MediaxxOutcome::failure(std::string{"mediaxx call threw: "} + e.what());
            } catch (...) {
                outcome = MediaxxOutcome::failure("mediaxx call threw an unknown exception");
            }
        }
        if (isFftools) {
            if (enterLibrary) {
                insideFftools_.store(false, std::memory_order_relaxed);
                if (library_ != nullptr) {
                    library_->releaseFftools();
                }
            }
            fftoolsRunning_.store(false, std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            currentJob_.reset();
        }
        item.job->finish(std::move(outcome));
    }
}

bool MediaxxWorker::waitForFftoolsSlot(MediaxxJob& job) {
    constexpr int kGatePollMs = 20;
    if (library_ == nullptr) {
        return !job.cancelRequested() && !stoppingNow();
    }
    for (;;) {
        if (job.cancelRequested() || stoppingNow()) {
            return false;
        }
        if (library_->acquireFftools(kGatePollMs)) {
            // 拿到执行权后再看一眼取消: 等权期间被取消就不进库
            if (job.cancelRequested() || stoppingNow()) {
                library_->releaseFftools();
                return false;
            }
            return true;
        }
    }
}

bool MediaxxWorker::cancelRunningFftools(const std::function<void()>& libraryCancel) {
    std::shared_ptr<MediaxxJob> job;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job = currentJob_;
    }
    if (!job || !job->cancelable()) {
        return false;
    }
    job->requestCancel();
    // 只有本实例的调用已经进了库才调库的取消入口: 取消是进程级的,
    // 别的实例正在库里跑时调它会把别人的调用打断
    if (insideFftools_.load(std::memory_order_relaxed) && libraryCancel) {
        libraryCancel();
    }
    return true;
}

MediaxxOutcome MediaxxWorker::waitFor(
    const std::shared_ptr<MediaxxJob>& job,
    const std::function<bool()>&       isCanceled,
    int                                pollMs,
    const std::function<void()>&       onCancel,
    int64_t                            totalTimeoutMs
) {
    if (!job) {
        return MediaxxOutcome::failure("mediaxx job is missing");
    }
    const auto poll      = std::chrono::milliseconds(std::max(10, pollMs));
    const auto startedAt = std::chrono::steady_clock::now();
    bool       cancelSent = false;
    bool       timedOut   = false;
    MediaxxOutcome outcome;
    {
        std::unique_lock<std::mutex> lock(job->mutex_);
        for (;;) {
            if (job->phase_ == MediaxxJob::Phase::Done) {
                outcome = job->outcome_;
                break;
            }
            if (!cancelSent && isCanceled && isCanceled()) {
                cancelSent = true;
                if (job->phase_ == MediaxxJob::Phase::Queued) {
                    // 还没开始: 让工作线程跳过它
                    job->cancelBeforeStart_ = true;
                } else if (job->cancelable()) {
                    // 正在跑: 记下取消 (还在等库的执行权时直接放弃), 已进库的调库的取消入口
                    job->cancelRequested_ = true;
                    if (onCancel) {
                        onCancel();
                    }
                }
            } else if (!cancelSent && totalTimeoutMs > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - startedAt
                );
                if (elapsed.count() >= totalTimeoutMs) {
                    // 总超时: 不再等下去 (给正在跑的调用打一次取消, 任务本身由工作线程收尾)
                    timedOut = true;
                    if (job->phase_ == MediaxxJob::Phase::Queued) {
                        job->cancelBeforeStart_ = true;
                    } else if (job->cancelable()) {
                        job->cancelRequested_ = true;
                        if (onCancel) {
                            onCancel();
                        }
                    }
                    break;
                }
            }
            job->cv_.wait_for(lock, poll);
        }
    }
    if (timedOut) {
        return MediaxxOutcome::failure(
            "mediaxx call did not finish within " + std::to_string(totalTimeoutMs) + " ms"
        );
    }
    if (cancelSent && !outcome.canceled) {
        outcome.canceled = true;
    }
    return outcome;
}

} // namespace agentxx_mediaxx
