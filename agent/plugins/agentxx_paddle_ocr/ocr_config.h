/// 插件配置: 从插件参数 JSON 读取模型路径与各阶段参数
#ifndef AGENTXX_PADDLE_OCR_OCR_CONFIG_H
#define AGENTXX_PADDLE_OCR_OCR_CONFIG_H

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 基础识别 (PP-OCRv6) 的模型位置
struct PpocrConfig {
    /// 模型根目录; 相对路径按进程当前目录解析, 建议在移动端与部署环境用绝对路径
    /// - 默认空: 模型放哪由使用方在配置里指定, 各平台一致, 不按系统区分
    std::string dir;
    /// 模型档位: `tiny` / `small` / `medium` (体积与精度递增)
    /// - 只在 `det.model` / `rec.model` 为空时决定默认路径, 单独指定路径时以路径为准
    std::string size = "medium";
};

/// 检测阶段
struct DetConfig {
    /// 检测模型; 空 = `ppocr_v6/<size>/det/inference.onnx`
    std::string model;
    /// 检测前把长边缩到这个长度以内 (再取 32 的倍数)
    int limitSideLen = 960;
    /// 检测概率图的二值化阈值
    float thresh = 0.2f;
    /// 文本框平均概率阈值
    float boxThresh = 0.45f;
    /// 文本框外扩比例
    float unclipRatio = 1.4f;
};

/// 识别阶段
struct RecConfig {
    /// 识别模型; 空 = `ppocr_v6/<size>/rec/inference.onnx`
    std::string model;
    /// 识别字典; 空 = `ppocr_v6/<size>/rec/keys.txt`
    /// - 这个文件不存在时直接读识别模型同目录的 `inference.yml` 里的字符表
    std::string keys;
    /// 一次识别多少行
    /// - 当前的 PP-OCRv6 ONNX 权重按单样本导出: 一次传多行时只有第一行有结果,
    ///   因此默认 1; 换成支持批量的权重后再调大
    int batchSize = 1;
    /// 识别输入宽度的上限
    int maxWidth = 3200;
};

/// 版面检测阶段 (区域分类与阅读顺序); 没给模型就整段跳过
struct LayoutConfig {
    /// 版面模型; 空 = 不分区
    std::string model;
    /// 区域分数阈值
    float threshold = 0.5f;
};

/// 方向分类阶段 (文本行 0/180 度, 整页 0/90/180/270 度); 没给模型就整段跳过
struct OrientConfig {
    /// 方向模型; 空 = 不判断方向
    std::string model;
    /// 置信度下限; 低于它时按正向处理, 不旋转
    /// - 文本行默认 0.9; 整页默认 0 (总是按 top1 转正, 与 PaddleOCR 一致)
    float threshold = 0.0f;
};

/// 文档去扭曲阶段 (UVDoc); 没给模型就整段跳过
struct UnwarpConfig {
    /// 去扭曲模型; 空 = 不去扭曲
    std::string model;
    /// 去扭曲前把图片长边缩到这个值以内 (像素); 越大越慢
    int maxSide = 1600;
};

/// 表格结构阶段 (SLANet_plus); 没给模型就整段跳过
struct TableConfig {
    /// 表格模型; 空 = 不识别表格结构
    std::string model;
};

/// 插件配置
///
/// 按阶段分组: `ppocr` 是基础识别的位置, `det` / `rec` 是它的两个子阶段;
/// `layout` / `cls` / `doc_ori` / `unwarp` / `table` 都是可选阶段,
/// 给了模型路径才启用, 没给就整段跳过, 不影响基础识别。
struct OcrConfig {
    PpocrConfig  ppocr;
    DetConfig    det;
    RecConfig    rec;
    LayoutConfig layout;
    /// 文本行方向 (0/180 度)
    OrientConfig cls = {.threshold = 0.9f};
    /// 整页方向 (0/90/180/270 度)
    OrientConfig docOri;
    UnwarpConfig unwarp;
    TableConfig  table;

    /// 模型空闲释放 (毫秒)
    /// - `> 0`: 这么久没有任务就释放模型内存, 下次调用重新加载
    /// - `0`: 队列里的任务做完就释放
    /// - `< 0`: 一直常驻, 不释放
    int idleReleaseMs = 300000;

    /// 单次调用等结果的最长时间 (毫秒; 0 = 不限)
    /// - 超过后调用方不再等, 按超时失败返回 (任务本身由工作线程收尾)
    int taskTimeoutMs = 600000;
};

/// 解析插件参数 JSON; 非法 JSON 或个别字段类型不对时用默认值
/// - `error` 只在整体 JSON 非法时填写 (调用方决定是记日志还是拒绝)
OcrConfig parseConfig(std::string_view json, std::string& error);

/// 解析挂载参数, 覆盖到进程级配置上 (只覆盖出现的字段)
void applyConfigJson(std::string_view json, OcrConfig& config);

/// 按 `ppocr.size` 补全空着的模型路径
void fillDefaultModelPaths(OcrConfig& config);

/// 找出参数里还在用旧版平铺写法的键, 返回 `旧键 -> 新位置` 的提示; 没有旧键时返回空串
/// - 旧写法不再生效, 这里只用于启动日志提示用户改配置
std::string legacyFlatArgs(std::string_view json);

/// 相对路径按 `baseDir` 解析; 绝对路径原样返回
std::string resolvePath(std::string_view baseDir, std::string_view path);

/// 判断路径是否为绝对路径 (Windows 盘符或开头的斜杠)
bool isAbsolutePath(std::string_view path);

/// 读环境变量; 未设置时返回空字符串
/// - Windows 上 MSVC 把 `getenv` 标为不安全 (C4996), 这里内部改用 `_dupenv_s`
std::string readEnvVar(const char* name);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_CONFIG_H */
