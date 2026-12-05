/// 插件配置: 从插件参数 JSON 读取模型路径与识别参数
#ifndef AGENTXX_PADDLE_OCR_OCR_CONFIG_H
#define AGENTXX_PADDLE_OCR_OCR_CONFIG_H

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 插件配置
struct OcrConfig {
    /// 模型根目录; 相对路径按会话工作目录解析
    std::string modelDir = "resource/models/paddleocr";
    /// onnxruntime 动态库路径; 空表示插件目录与系统 PATH
    std::string onnxRuntime;

    std::string detModel = "ppocr_v6/det/inference.onnx";
    std::string recModel = "ppocr_v6/rec/inference.onnx";
    std::string recKeys   = "ppocr_v6/rec/keys.txt";

    /// 检测前把长边缩到这个长度以内 (再取 32 的倍数)
    int detLimitSideLen = 960;
    /// 检测二值化阈值
    float detThresh = 0.2f;
    /// 文本框平均概率阈值
    float detBoxThresh = 0.45f;
    /// 文本框外扩比例
    float detUnclipRatio = 1.4f;
    /// 一次识别多少行
    /// - 当前的 PP-OCRv6 ONNX 权重按单样本导出: 一次传多行时只有第一行有结果,
    ///   因此默认 1; 换成支持批量的权重后再调大
    int recBatchSize = 1;
    /// 识别输入宽度的上限
    int recMaxWidth = 3200;
};

/// 解析插件参数 JSON; 非法 JSON 或个别字段类型不对时用默认值
/// - `error` 只在整体 JSON 非法时填写 (调用方决定是记日志还是拒绝)
OcrConfig parseConfig(std::string_view json, std::string& error);

/// 解析挂载参数, 覆盖到进程级配置上 (只覆盖出现的字段)
void applyConfigJson(std::string_view json, OcrConfig& config);

/// 相对路径按 `baseDir` 解析; 绝对路径原样返回
std::string resolvePath(std::string_view baseDir, std::string_view path);

/// 判断路径是否为绝对路径 (Windows 盘符或开头的斜杠)
bool isAbsolutePath(std::string_view path);

/// 读环境变量; 未设置时返回空字符串
/// - Windows 上 MSVC 把 `getenv` 标为不安全 (C4996), 这里内部改用 `_dupenv_s`
std::string readEnvVar(const char* name);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_CONFIG_H */
