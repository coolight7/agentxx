/// 识别工作线程与任务队列
///
/// 插件不再为每次调用临时加载模型, 而是:
/// - 单独一条线程按队列顺序执行识别任务 (同一时刻只跑一个任务, 模型可安全常驻);
/// - 模型在第一次任务时加载, 之后复用;
/// - 空闲到 `idle_release_ms` 后释放模型内存 (`0` = 队列空即释放, `< 0` = 常驻)。
#ifndef AGENTXX_PADDLE_OCR_OCR_WORKER_H
#define AGENTXX_PADDLE_OCR_OCR_WORKER_H

#include "ocr_config.h"
#include "ocr_service.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace agentxx_paddle_ocr {

/// 一次识别任务: 调用方把图片与参数准备好, 工作线程只负责推理
struct OcrTask {
    OcrConfig     config;
    std::string   modelDir;
    /// 在 `OcrPipeline` 上执行一次识别
    std::function<OcrOutcome(OcrPipeline&)> run;
};

class OcrWorker {
public:
    OcrWorker() = default;
    ~OcrWorker();

    OcrWorker(const OcrWorker&)            = delete;
    OcrWorker& operator=(const OcrWorker&) = delete;

    /// 启动工作线程 (幂等)
    bool start(std::string& error);

    /// 停止工作线程并释放模型; 未执行的任务按 "worker stopped" 失败返回
    void stop();

    /// 提交任务; 完成时在工作线程上调用 `done`
    /// - 返回 false 表示工作线程没在运行
    bool submit(OcrTask task, std::function<void(OcrOutcome)> done);

    /// 队列里还没开始的任务数
    size_t pending() const;

    /// 设置日志输出 (释放模型等事件); 在任务线程上调用
    void setLog(std::function<void(std::string_view)> log);

private:
    void loop();
    void runTask(OcrTask& task, std::function<void(OcrOutcome)>& done);

    struct Pending {
        OcrTask                       task;
        std::function<void(OcrOutcome)> done;
    };

    mutable std::mutex             mutex_;
    std::condition_variable        cv_;
    std::deque<Pending>            queue_;
    std::thread                    thread_;
    bool                           running_       = false;
    bool                           stopping_      = false;
    bool                           releaseArmed_  = false;
    int                            idleReleaseMs_ = 300000;
    std::chrono::steady_clock::time_point lastUsed_{};
    OcrPipeline                    pipeline_;
    std::function<void(std::string_view)> log_;
};

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_WORKER_H */
