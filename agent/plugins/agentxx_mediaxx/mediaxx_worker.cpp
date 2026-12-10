#include "mediaxx_worker.h"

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
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        stopping_ = false;
    }
    // 没开始的任务按已取消结束, 等待方不会被永久挂住
    for (auto& item : dropped) {
        if (item.job) {
            item.job->finish(MediaxxOutcome::canceledByCaller());
        }
    }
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
        const bool isFftools
            = item.job->kind() == MediaxxJobKind::Ffmpeg || item.job->kind() == MediaxxJobKind::Ffprobe;
        if (isFftools) {
            fftoolsRunning_.store(true, std::memory_order_relaxed);
        }
        MediaxxOutcome outcome;
        try {
            outcome = item.work();
        } catch (const std::exception& e) {
            outcome = MediaxxOutcome::failure(std::string{"mediaxx call threw: "} + e.what());
        } catch (...) {
            outcome = MediaxxOutcome::failure("mediaxx call threw an unknown exception");
        }
        if (isFftools) {
            fftoolsRunning_.store(false, std::memory_order_relaxed);
        }
        item.job->finish(std::move(outcome));
    }
}

MediaxxOutcome MediaxxWorker::waitFor(
    const std::shared_ptr<MediaxxJob>& job,
    const std::function<bool()>&       isCanceled,
    int                                pollMs,
    const std::function<void()>&       onCancel
) {
    if (!job) {
        return MediaxxOutcome::failure("mediaxx job is missing");
    }
    const auto poll = std::chrono::milliseconds(std::max(10, pollMs));
    bool       cancelSent = false;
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
                } else if (job->cancelable() && onCancel) {
                    // 正在跑: 交给库自己的取消入口
                    onCancel();
                }
            }
            job->cv_.wait_for(lock, poll);
        }
    }
    if (cancelSent && !outcome.canceled) {
        outcome.canceled = true;
    }
    return outcome;
}

} // namespace agentxx_mediaxx
