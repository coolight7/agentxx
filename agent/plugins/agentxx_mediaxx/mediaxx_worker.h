/// 排队执行 libmediaxx 调用的工作线程
///
/// 为什么自己排一条线程:
/// - libmediaxx 的 ffmpeg / ffprobe 内部本来就串行 (一把锁), 频谱与副歌分析也会动
///   libav 的全局状态, 同时进库没有收益;
/// - 主程序工作池是给"一次性阻塞活"用的池子, 让它排队就等于长期占住池里的线程。
///
/// 这里只有一条线程 + 一个先进先出队列; 调用方 (主程序工作池线程) 提交任务后
/// 用 [MediaxxWorker::waitFor] 等结果, 同时把取消请求转成库的取消调用。
/// 插件执行线程 (io 线程) 不参与任何等待。
#ifndef AGENTXX_MEDIAXX_WORKER_H
#define AGENTXX_MEDIAXX_WORKER_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace agentxx_mediaxx {

class MediaxxLibrary;

/// 任务类别 (决定能否用 `mediaxx_execute_fftools_cancel` 取消)
enum class MediaxxJobKind {
    Ffmpeg, ///< `mediaxx_execute_ffmpeg`
    Ffprobe,///< `mediaxx_execute_ffprobe`
    Other,  ///< 可视化 / 副歌 / 取色 (只能等它做完)
};

/// 一次调用的结果
struct MediaxxOutcome {
    bool        ok       = false;
    bool        canceled = false;
    /// 调用本身完成了, 但命令返回非 0 (ffmpeg / ffprobe 的常见情形):
    /// 结果正文仍是完整 JSON, 只是命令失败
    bool        commandFailed = false;
    /// 成功时是结果 JSON; 失败时是给调用方看的原因
    std::string text;

    static MediaxxOutcome success(std::string json) {
        MediaxxOutcome outcome;
        outcome.ok   = true;
        outcome.text = std::move(json);
        return outcome;
    }

    static MediaxxOutcome failure(std::string reason) {
        MediaxxOutcome outcome;
        outcome.text = std::move(reason);
        return outcome;
    }

    static MediaxxOutcome canceledByCaller() {
        MediaxxOutcome outcome;
        outcome.canceled = true;
        outcome.text     = "canceled by caller";
        return outcome;
    }
};

/// 一个排队任务的状态
///
/// 工作线程写结果, 等待方读结果; 两边经由内部互斥量与条件变量交接。
class MediaxxJob {
public:

    explicit MediaxxJob(MediaxxJobKind kind) : kind_(kind) {}

    MediaxxJob(const MediaxxJob&)            = delete;
    MediaxxJob& operator=(const MediaxxJob&) = delete;

    MediaxxJobKind kind() const noexcept { return kind_; }

    /// 已经开始执行 (不再能被排队取消)
    bool running() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return phase_ == Phase::Running;
    }

    bool done() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return phase_ == Phase::Done;
    }

    /// 只有 ffmpeg / ffprobe 调用能被库取消
    bool cancelable() const noexcept {
        return kind_ == MediaxxJobKind::Ffmpeg || kind_ == MediaxxJobKind::Ffprobe;
    }

private:

    friend class MediaxxWorker;

    enum class Phase { Queued, Running, Done };

    /// 工作线程取到任务时调用; false = 排队期间已被取消, 不要执行
    bool beginRun() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelBeforeStart_) {
            return false;
        }
        phase_ = Phase::Running;
        return true;
    }

    /// 还没开始时收到的取消请求
    void cancelBeforeStart() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_ == Phase::Queued) {
            cancelBeforeStart_ = true;
        }
    }

    /// 运行中请求取消: 还在等库的执行权时直接放弃进库; 已进库的由库的取消入口停下
    void requestCancel() {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelRequested_ = true;
    }

    bool cancelRequested() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cancelRequested_;
    }

    void finish(MediaxxOutcome outcome) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            outcome_ = std::move(outcome);
            phase_   = Phase::Done;
        }
        cv_.notify_all();
    }

    const MediaxxJobKind kind_;

    mutable std::mutex      mutex_;
    std::condition_variable cv_;
    Phase                   phase_             = Phase::Queued;
    bool                    cancelBeforeStart_ = false;
    bool                    cancelRequested_   = false;
    MediaxxOutcome          outcome_;
};

/// 单线程 FIFO 执行器
class MediaxxWorker {
public:

    /// 任务体 (在工作线程上执行; 异常在内部捕获, 不会抛给线程)
    using Work = std::function<MediaxxOutcome()>;

    MediaxxWorker() = default;
    ~MediaxxWorker();

    MediaxxWorker(const MediaxxWorker&)            = delete;
    MediaxxWorker& operator=(const MediaxxWorker&) = delete;

    /// 启动工作线程 (幂等); 失败时 `error` 给出原因
    bool start(std::string& error);

    /// 停止: 队列里没开始的任务按"已取消"结束, 正在执行的那个由调用方先取消
    /// (见插件 `stop`: 先调 `mediaxx_execute_fftools_cancel`, 再调本函数)
    void stop();

    /// 提交任务; 工作线程没在运行时返回空
    std::shared_ptr<MediaxxJob> submit(MediaxxJobKind kind, Work work);

    /// 绑定库对象: fftools 调用的跨实例执行权由库对象提供 (不设 = 不限制)
    void setLibrary(MediaxxLibrary* library) { library_ = library; }

    /// 队列里还没开始的任务数
    size_t pending() const;

    /// 是否有 ffmpeg / ffprobe 调用正在执行 (给"取消"工具回报用)
    bool fftoolsRunning() const noexcept {
        return fftoolsRunning_.load(std::memory_order_relaxed);
    }

    /// 本实例的 fftools 调用是否已经进入库 (拿着库的执行权)
    bool insideFftools() const noexcept {
        return insideFftools_.load(std::memory_order_relaxed);
    }

    /// 取消本实例正在跑的 fftools 调用
    /// - 还没拿到库的执行权: 记下取消, 等权时直接放弃 (不调 [libraryCancel]);
    /// - 已经进了库: 调 [libraryCancel] (库的取消入口)。
    /// 返回 true 表示本实例确实有一个 fftools 调用在跑 (等权中或已进库)。
    bool cancelRunningFftools(const std::function<void()>& libraryCancel);

    /// 等待任务结束 (在调用方线程上阻塞)
    /// - [isCanceled] 为真时: 还没开始的任务标记为取消 (不再执行);
    ///   正在执行的 ffmpeg / ffprobe 任务标取消并调一次 [onCancel]
    /// - [totalTimeoutMs] > 0 时为总等待上限: 超过后不再等, 同样标一次取消并返回超时失败
    /// - 可重复调用 (任务已结束时立即返回)
    static MediaxxOutcome waitFor(
        const std::shared_ptr<MediaxxJob>& job,
        const std::function<bool()>&       isCanceled,
        int                                pollMs,
        const std::function<void()>&       onCancel,
        int64_t                            totalTimeoutMs = 0
    );

private:

    struct Pending {
        std::shared_ptr<MediaxxJob> job;
        Work                        work;
    };

    void loop();

    /// 等库的 fftools 执行权: 拿到且没被取消返回 true
    bool waitForFftoolsSlot(MediaxxJob& job);
    bool stoppingNow() const;

    mutable std::mutex      mutex_;
    std::condition_variable cv_;
    std::deque<Pending>     queue_;
    std::thread             thread_;
    bool                    running_  = false;
    bool                    stopping_ = false;
    /// 正在跑的任务 (fftools 等权 / 取消时定位用; 受 mutex_ 保护)
    std::shared_ptr<MediaxxJob> currentJob_{};
    MediaxxLibrary*             library_ = nullptr;
    std::atomic<bool>       fftoolsRunning_{false};
    std::atomic<bool>       insideFftools_{false};
};

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_WORKER_H */
