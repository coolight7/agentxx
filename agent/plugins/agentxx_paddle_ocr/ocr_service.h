/// 一次 OCR 调用的完整流程: 取图 → 选后端 → 识别 → 生成文本
#ifndef AGENTXX_PADDLE_OCR_OCR_SERVICE_H
#define AGENTXX_PADDLE_OCR_OCR_SERVICE_H

#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "ocr_config.h"
#include "ocr_types.h"
#include "ppocr_engine.h"
#include "vl_client.h"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 调用参数
struct OcrRequest {
    std::string image;        ///< 本地路径或 http(s) 地址
    bool        keepStructure = true;
    bool        markdown      = true;
    std::string backend       = "auto"; ///< auto / ppocr / vl
    bool        withBoxes     = false;
    std::string workDir;      ///< 会话工作目录 (相对图片路径按它解析)
};

/// 调用结果
struct OcrOutcome {
    bool                 ok = false;
    std::string          text;
    std::string          backend;
    std::string          error;
    std::string          vlError; ///< auto 模式回落到 PP-OCRv6 时记录 VL 失败原因
    std::vector<TextLine> lines;
    long long            elapsedMs = 0;
};

/// 识别所需的运行环境 (由插件实例提供)
struct OcrRuntime {
    const PluginxxHost*           host      = nullptr;
    const PluginxxNetIface*       net       = nullptr;
    const PluginxxSchedulerIface* scheduler = nullptr;
    PpOcrEngine*                  engine    = nullptr;
    VlServerProcess*              vlServer  = nullptr;
    /// VL 服务进程与请求共用一把锁: 同一实例的多次调用串行使用
    std::mutex*                   vlMutex   = nullptr;
    OcrConfig                     config;
};

/// 执行一次识别; 只能在主程序工作线程上调用 (内部会等网络结果)
OcrOutcome runOcr(const OcrRuntime& runtime, const OcrRequest& request, const CancelCheck& canceled);

/// 把结果拼成给模型读的正文
std::string formatOcrText(const OcrOutcome& outcome, bool withBoxes);

/// 把结果写成能力接口的 JSON
std::string ocrOutcomeToJson(const OcrOutcome& outcome);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_SERVICE_H */
