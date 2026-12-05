/// 插件配置: 从插件参数 JSON 读取模型路径与识别参数
#ifndef AGENTXX_PADDLE_OCR_OCR_CONFIG_H
#define AGENTXX_PADDLE_OCR_OCR_CONFIG_H

#include <string>
#include <string_view>

namespace agentxx_paddle_ocr {

/// 插件配置
///
/// 可选阶段 (方向分类、版面、表格、公式、去扭曲) 都按"给没给模型路径"判断是否启用,
/// 没给就整段跳过, 不影响基础识别。
struct OcrConfig {
    /// 模型根目录; 相对路径按进程当前目录解析, 建议在移动端与部署环境用绝对路径
    /// - 默认空: 模型放哪由使用方在配置里指定, 各平台一致, 不按系统区分
    std::string modelDir;

    /// 模型档位: `tiny` / `small` / `medium` (体积与精度递增)
    /// - 只在下面的具体路径为空时决定默认路径, 单独指定路径时以路径为准
    std::string modelSize = "medium";

    std::string detModel;
    std::string recModel;
    std::string recKeys;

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

    /// 模型空闲释放 (毫秒)
    /// - `> 0`: 这么久没有任务就释放模型内存, 下次调用重新加载
    /// - `0`: 队列里的任务做完就释放
    /// - `< 0`: 一直常驻, 不释放
    int idleReleaseMs = 300000;

    /// 版面检测模型 (区域分类与阅读顺序); 给了才启用
    std::string layoutModel;
    /// 版面检测的分数阈值
    float layoutThreshold = 0.5f;

    /// 文本行方向分类模型 (0/180 度); 给了才启用
    std::string clsModel;
    /// 整页方向分类模型 (0/90/180/270 度); 给了才启用
    std::string docOriModel;
    /// 方向分类的置信度下限; 低于它时按正向处理, 不旋转
    float clsThreshold = 0.9f;
    /// 整页方向分类的置信度下限; 默认 0 = 总是按 top1 转正 (与 PaddleOCR 一致)
    float docOriThreshold = 0.0f;

    /// 文档去扭曲模型 (UVDoc); 给了才启用
    std::string unwarpModel;
    /// 去扭曲前把图片长边缩到这个值以内 (像素); 越大越慢
    int unwarpMaxSide = 1600;

    /// 表格结构模型 (SLANet_plus); 给了才启用
    std::string tableModel;
};

/// 解析插件参数 JSON; 非法 JSON 或个别字段类型不对时用默认值
/// - `error` 只在整体 JSON 非法时填写 (调用方决定是记日志还是拒绝)
OcrConfig parseConfig(std::string_view json, std::string& error);

/// 解析挂载参数, 覆盖到进程级配置上 (只覆盖出现的字段)
void applyConfigJson(std::string_view json, OcrConfig& config);

/// 按 `modelSize` 补全空着的模型路径
void fillDefaultModelPaths(OcrConfig& config);

/// 相对路径按 `baseDir` 解析; 绝对路径原样返回
std::string resolvePath(std::string_view baseDir, std::string_view path);

/// 判断路径是否为绝对路径 (Windows 盘符或开头的斜杠)
bool isAbsolutePath(std::string_view path);

/// 读环境变量; 未设置时返回空字符串
/// - Windows 上 MSVC 把 `getenv` 标为不安全 (C4996), 这里内部改用 `_dupenv_s`
std::string readEnvVar(const char* name);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_OCR_CONFIG_H */
