/// 插件能力 `paddle_ocr` 与 `queue_workers` 的实现（agent 与 client 两端共用）
///
/// 薄前端 `agentxx_paddle_ocr` 经 `plugin.agentxx_ggml.paddle_ocr` 调 OCR 推理，
/// 外部也可以经 `plugin.agentxx_ggml.queue_workers` 在运行时增减工作线程。
/// 这里只依赖模型池与队列，不依赖插件 SDK。
#pragma once

#include "runtime/engine.h"
#include "runtime/model_pool.h"
#include "runtime/task_queue.h"
#include "tav_config.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace agentxx_ggml {

/// 取当前生效的配置（挂载覆盖模型表后会换成新的，所以每次调用现取）
using OcrConfigProvider = std::function<std::shared_ptr<TavConfig>()>;

class TavCapabilities {
public:
    TavCapabilities(ModelPool& pool, TaskQueue& queue, OcrConfigProvider config);

    /// `plugin.agentxx_ggml.paddle_ocr`
    ///
    /// 入参 JSON：`{"image": "本地图片路径"}` 或 `{"imageBase64": "..."}`，可选 `model`。
    /// 返回 `{"ok": true, "lines": [...], "regions": [...], "docAngle": 0, "elapsedMs": n}`，
    /// 失败时是 `{"ok": false, "error": "..."}`。会阻塞到队列给出结果。
    std::string runOcr(std::string_view argsJson, const CancelCheck& cancel);

    /// `plugin.agentxx_ggml.queue_workers`
    ///
    /// 入参 JSON：`{"workers": n}` 或 `{"add": n}`，都不给时只查询；
    /// 返回 `{"ok": true, "workers": 当前线程数}`。
    std::string queueWorkers(std::string_view argsJson);

private:
    ModelPool&         pool_;
    TaskQueue&         queue_;
    OcrConfigProvider  config_;
};

} // namespace agentxx_ggml
