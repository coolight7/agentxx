/// 一次 OCR 调用的完整流程: 取图 → (可选) 矫正 → 分区 → 识别 → 生成文本
#ifndef AGENTXX_PADDLE_OCR_OCR_SERVICE_H
#define AGENTXX_PADDLE_OCR_OCR_SERVICE_H

#include "ocr_config.h"
#include "ocr_types.h"
#include "orient_engine.h"
#include "ppocr_engine.h"
#include "layout_engine.h"
#include "table_engine.h"
#include "unwarp_engine.h"
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace agentxx_paddle_ocr {

/// 调用参数
struct OcrRequest {
    /// 本地图片路径; 网络图片请调用方先存成临时文件
    std::string image;
    /// 会话工作目录 (相对图片路径按它解析)
    std::string workDir;
    bool        keepStructure = true;
    bool        markdown      = true;
    bool        withBoxes     = false;
};

/// 调用结果
struct OcrOutcome {
    bool                  ok = false;
    std::string           text;
    std::string           error;
    std::vector<TextLine> lines;
    /// 使用了版面模型时的区域结果 (按阅读顺序)
    std::vector<OcrRegion> regions;
    /// 整页方向分类转正的角度 (0/90/180/270); 未启用时为 0
    int                   docAngle = 0;
    long long             elapsedMs = 0;
};

/// 识别引擎集合: 每次任务由工作线程调用, 模型在多次调用之间复用
class OcrPipeline {
public:
    /// 建一份各引擎共用的 ONNX Runtime 环境
    OcrPipeline();

    /// 按配置加载需要的模型 (已加载且路径未变的直接复用)
    bool prepare(const OcrConfig& config, const std::string& modelDir, std::string& error);

    /// 跑一次识别; 只能在同一条工作线程上调用
    OcrOutcome run(
        const Image&      image,
        const OcrRequest& request,
        const OcrConfig&  config,
        const std::string& modelDir,
        const CancelCheck& canceled
    );

    /// 释放所有模型
    void unload();

    /// 是否有模型还占着内存
    bool loaded() const;

private:
    /// 各引擎共用的 ONNX Runtime 环境; 声明在引擎前, 最后析构
    std::shared_ptr<OrtRuntime> runtime_;
    PpOcrEngine   ppocr_;
    LayoutEngine  layout_;
    OrientEngine  docOri_;
    UnwarpEngine  unwarp_;
    TableEngine   table_;
};

/// 模型根目录: 相对路径按进程当前目录解析
std::string resolveModelDir(const OcrConfig& config);

/// 读本地图片; 相对路径按 `workDir` 解析 (网络图片由调用方自己下载到本地文件)
bool loadLocalImage(
    const std::string& path,
    const std::string& workDir,
    Image&             image,
    std::string&       error
);

/// 把结果拼成给模型读的正文
std::string formatOcrText(const OcrOutcome& outcome, bool withBoxes);

/// 把结果写成能力接口的 JSON
std::string ocrOutcomeToJson(const OcrOutcome& outcome);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_SERVICE_H */
