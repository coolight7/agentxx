/// 识别工作线程与任务队列的实现
#include "ocr_worker.h"

#include <algorithm>
#include <chrono>
#include <exception>

namespace agentxx_paddle_ocr {

namespace {

OcrOutcome failedOutcome(std::string message) {
    OcrOutcome outcome;
    outcome.error = std::move(message);
    return outcome;
}

} // namespace

OcrWorker::~OcrWorker() {
    stop();
}

bool OcrWorker::start(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return true;
    }
    stopping_ = false;
    try {
        thread_ = std::thread([this] { loop(); });
    } catch (const std::exception& e) {
        error = std::string{"cannot start OCR worker thread: "} + e.what();
        return false;
    }
    running_ = true;
    return true;
}

void OcrWorker::stop() {
    std::deque<Pending> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        stopping_ = true;
        dropped.swap(queue_);
    }
    // 没开始的任务立刻回失败, 不等正在跑的任务结束: 等待方不会被挂住
    for (auto& item : dropped) {
        if (item.done) {
            item.done(failedOutcome("OCR worker stopped before the task ran"));
        }
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_  = false;
        stopping_ = false;
    }
    pipeline_.unload();
}

bool OcrWorker::submit(OcrTask task, std::function<void(OcrOutcome)> done) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return false;
        }
        idleReleaseMs_ = task.config.idleReleaseMs;
        releaseArmed_  = true;
        queue_.push_back(Pending{std::move(task), std::move(done)});
    }
    cv_.notify_one();
    return true;
}

size_t OcrWorker::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

void OcrWorker::setLog(std::function<void(std::string_view)> log) {
    std::lock_guard<std::mutex> lock(mutex_);
    log_ = std::move(log);
}

void OcrWorker::loop() {
    for (;;) {
        Pending              item;
        bool                 released = false;
        std::string          releaseReason;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                // 停止时不再开新任务: 剩下的队列由 stop() 统一回失败
                if (stopping_) {
                    return;
                }
                if (!queue_.empty()) {
                    break;
                }
                // 负值表示常驻; 其余情况在没有任务时按空闲时长释放模型
                if (releaseArmed_ && idleReleaseMs_ >= 0 && pipeline_.loaded()) {
                    const auto deadline
                        = lastUsed_
                          + std::chrono::milliseconds(std::max(0, idleReleaseMs_));
                    if (std::chrono::steady_clock::now() >= deadline) {
                        releaseReason = "OCR models released after idle (idle_release_ms="
                                        + std::to_string(idleReleaseMs_) + ")";
                        releaseArmed_ = false;
                        lock.unlock();
                        pipeline_.unload();
                        released = true;
                        break;
                    }
                    cv_.wait_until(lock, deadline);
                    continue;
                }
                cv_.wait(lock);
            }
            if (!released) {
                item = std::move(queue_.front());
                queue_.pop_front();
            }
        }
        if (released) {
            std::function<void(std::string_view)> log;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                log = log_;
            }
            if (log) {
                log(releaseReason);
            }
            continue;
        }
        runTask(item.task, item.done);
    }
}

void OcrWorker::runTask(OcrTask& task, std::function<void(OcrOutcome)>& done) {
    OcrOutcome  outcome;
    std::string error;
    try {
        if (!pipeline_.prepare(task.config, task.modelDir, error)) {
            outcome.error = error;
        } else if (task.run) {
            outcome = task.run(pipeline_);
        } else {
            outcome.error = "empty OCR task";
        }
    } catch (const std::exception& e) {
        outcome      = OcrOutcome{};
        outcome.error = std::string{"OCR task failed: "} + e.what();
    } catch (...) {
        outcome       = OcrOutcome{};
        outcome.error = "OCR task failed";
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lastUsed_      = std::chrono::steady_clock::now();
        idleReleaseMs_ = task.config.idleReleaseMs;
        releaseArmed_  = true;
    }
    if (done) {
        done(std::move(outcome));
    }
}

} // namespace agentxx_paddle_ocr
