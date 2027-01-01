/// agentxx_ggml 的配置：模型表、内存预算、队列策略。
///
/// 配置来自插件参数（yaml `plugin.list[].args`），某个 agent 挂载时还可以在
/// `mount` 的 `config_json` 里覆盖模型表与部分默认值。解析只做取值与校验，
/// 不碰文件系统，也不加载模型。
///
/// 每条模型只有 `name` / `engine` / `path` 必填，其余参数放在 `args` 里，键名与
/// 各上游项目的命令行参数保持一致（llama.cpp 的 `--ctx-size`、`--n-gpu-layers`，
/// stable-diffusion.cpp 的 `--steps`、`--cfg-scale`，audio.cpp 的 `--family`、
/// `--session-option` 等）。
#pragma once

#include "utilxx_base/json.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx_ggml {

/// 负责加载某个模型的上游引擎；名字与各项目自己的称呼一致
enum class EngineKind {
    LlamaCpp,           ///< llama.cpp：文本生成
    StableDiffusionCpp, ///< stable-diffusion.cpp：图片、视频
    AudioCpp,           ///< audio.cpp：语音识别、语音合成
    PaddleOcr,          ///< paddle-ocr：OCR 的检测、识别、版面等阶段
};

/// 引擎名的稳定写法（配置与状态输出共用）：llama-cpp / stable-diffusion-cpp / audio-cpp / paddle-ocr
std::string_view engineName(EngineKind kind) noexcept;

/// 解析引擎名；只接受配置里出现过的几个名字
bool parseEngineName(std::string_view text, EngineKind& out) noexcept;

/// 模型种类：决定工具把它当成哪一类任务
enum class ModelKind {
    Text,  ///< 文本生成
    Image, ///< 图片生成
    Video, ///< 视频生成
    Asr,   ///< 语音转文字
    Tts,   ///< 文字转语音
    Ocr,   ///< 图片文字识别
};

std::string_view modelKindName(ModelKind kind) noexcept;
bool             parseModelKind(std::string_view text, ModelKind& out) noexcept;

/// llama.cpp 的模型加载方式，对应 --load-mode / --mmap / --mlock
enum class ModelLoadMode {
    Auto,      ///< 交给上游按设备能力选
    Mmap,      ///< --mmap
    Mlock,     ///< --mlock
    MmapMlock, ///< mmap + mlock
    DirectIo,  ///< --direct-io
    None,      ///< --no-mmap
};

/// paddle-ocr 的一个阶段：模型文件，空表示这一段不启用
struct OcrStageConfig {
    std::string model;
};

/// paddle-ocr 的分段配置
///
/// 每个阶段在自己的小段里写 `model` 与选项，例如
/// `det: {model: det.gguf, limit_side_len: 960}`；没有 `path` 这个总路径。
struct PaddleOcrSpec {
    OcrStageConfig det;    ///< 文本检测（必填）
    OcrStageConfig rec;    ///< 文本识别（必填）
    OcrStageConfig layout; ///< 版面检测
    OcrStageConfig cls;    ///< 文本行方向（0 / 180 度）
    OcrStageConfig docOri; ///< 整页方向（0 / 90 / 180 / 270 度），配置键 doc_ori
    OcrStageConfig unwarp; ///< 文档去扭曲
    OcrStageConfig table;  ///< 表格结构

    int32_t detLimitSideLen = 960;  ///< 检测前把长边缩到这个长度以内
    float   detThresh       = 0.2f; ///< 检测概率图二值化阈值
    float   detBoxThresh    = 0.45f; ///< 文本框平均概率阈值
    float   detUnclipRatio  = 1.4f; ///< 文本框外扩比例
    int32_t recMaxWidth     = 3200; ///< 识别输入宽度上限
    int32_t recBatchSize    = 1;    ///< 一次识别多少行
    float   layoutThreshold = 0.5f; ///< 区域分数阈值
    float   clsThreshold    = 0.9f; ///< 文本行方向置信度下限
    float   docOriThreshold = 0.0f; ///< 整页方向置信度下限
    int32_t unwarpMaxSide   = 1600; ///< 去扭曲前把长边缩到这个值以内
};

/// 一条模型配置
///
/// `engine` / `path` 必填（paddle-ocr 例外：各阶段的模型路径写在分段里），
/// 其余参数都放在配置的 `args` 里，键名与上游命令行一致；结构体里的字段就是解析结果。
struct ModelSpec {
    std::string name; ///< 唯一名，工具用 `model` 参数指定
    EngineKind  engine{EngineKind::LlamaCpp};
    ModelKind   kind{ModelKind::Text};
    std::string path; ///< 模型文件；audio.cpp 也可以给目录

    // ---- 通用 ----
    int32_t threads = 0; ///< -t / --threads；0 = 用 devices.threads

    // ---- llama-cpp（键名对应 llama.cpp 的命令行参数）----
    int32_t     context      = 32768; ///< -c / --ctx-size
    int32_t     gpuLayers    = -1;    ///< -ngl / --n-gpu-layers；负数 = 全部
    int32_t     batchSize    = 2048;  ///< -b / --batch-size
    int32_t     ubatchSize   = 0;     ///< -ub / --ubatch-size；0 = 与 batch-size 相同
    int32_t     threadsBatch = 0;     ///< --threads-batch；0 = 与 threads 相同
    int32_t     maxTokens    = 0;     ///< -n / --n-predict；0 = 用工具默认
    float       temperature  = -1.0f; ///< --temp；负数 = 用工具默认
    int32_t     topK         = 0;     ///< --top-k；0 = 用工具默认
    float       topP         = -1.0f; ///< --top-p；负数 = 用工具默认
    uint32_t    seed         = 0;     ///< --seed；0 = 每轮随机
    std::string chatTemplate;         ///< --chat-template；空 = 用模型自带模板
    ModelLoadMode loadMode   = ModelLoadMode::Auto; ///< --load-mode / --mmap / --mlock
    int32_t     flashAttn    = -1;    ///< --flash-attn：-1 auto / 0 off / 1 on

    // ---- stable-diffusion-cpp ----
    /// 文本编码器引用：同一份配置里另一个模型条目的名字，解析成它的模型文件路径。
    /// 图片 / 视频模型用它指向已配置的文本模型（`args.llm_path` 显式写了时以它为准）
    std::string llmModel;       ///< llm-model → llm_path
    std::string llmVisionModel; ///< llm-vision-model → llm_vision_path
    bool        offloadToCpu = false; ///< offload-to-cpu：在 params_backend 前加 `*=cpu`

    // ---- audio-cpp（键名对应 audio.cpp 的命令行参数）----
    std::string family;           ///< --family
    std::string task;             ///< --task；空 = 按模型种类推断 (tts 模型用 tts，其余 asr)
    std::string mode = "offline"; ///< --mode
    std::string backend;          ///< --backend；空 = devices.backend / devices.prefer
    int32_t     device = -1;      ///< --device；负数 = devices.device
    std::string language;         ///< --language；默认的识别/合成语言
    std::string voiceId;          ///< --voice-id；内置声音名
    std::string voiceRef;         ///< --voice-ref；参考音频

    // ---- paddle-ocr（各阶段的模型文件与阈值）----
    PaddleOcrSpec ocr;

    // ---- 模型池 ----
    bool    keepResident   = false; ///< 常驻，不参与换出
    int64_t idleReleaseMs  = -1;    ///< 空闲多久释放；负数 = 用全局值
    int64_t estimatedBytes = 0;     ///< 估算占用；0 = 按文件大小推算

    // ---- 上游选项 ----
    /// 其余选项，键名沿用上游：
    /// - stable-diffusion.cpp 的选项表键（加载时作上下文选项，生成时作默认值），
    ///   例如 `vae_path`、`diffusion_model_path`、`llm_path`、`audio_vae_path`、`fps`、
    ///   `video_frames`
    /// - audio.cpp 的会话选项（--session-option），例如 `sense_asr.vad_model_path`
    utilxx_base::Json options;
    /// audio.cpp 的请求选项（--request-option），例如 cosyvoice3 的 `template_name`、
    /// `reference_text`。只在这一轮推理里生效，不在会话上
    utilxx_base::Json requestOptions;
    /// audio.cpp 的加载选项（--load-option）
    utilxx_base::Json loadOptions;
};

/// 内存预算与换出策略
struct MemoryPolicy {
    int64_t ramBudgetBytes  = 0; ///< 0 = 启动时按可用内存与比例计算
    int64_t vramBudgetBytes = 0; ///< 0 = 不单独限制（交给 ggml 后端）
    int64_t reserveBytes    = 1024LL * 1024 * 1024; ///< 留给系统和主程序
    double  ramBudgetRatio  = 0.6; ///< 自动计算时使用的比例
    int64_t idleReleaseMs   = 600000; ///< 全局空闲释放时间，0 = 不自动释放
    std::string policy      = "lru";  ///< lru / fifo / none
    bool    allowOverBudget = false;  ///< 预算不够时是否仍然加载
};

/// 任务队列策略
struct QueuePolicy {
    int32_t maxPending       = 4;      ///< 等待中的任务上限
    int64_t defaultTimeoutMs = 600000; ///< 工具等待结果的默认上限
    int32_t workers          = 1;      ///< 同时执行任务的工作线程数；1 = 重任务串行
};

/// 配置里能写的一个“后端 + 设备”组合
///
/// 侧边栏面板的「更换」弹窗里列的就是这些（再加上自动探测到的）。
/// audio.cpp 的 C 接口没有“列出设备”的接口，所以要换到它没报过的设备时，在这里写上就行。
struct DeviceOption {
    std::string backend;    ///< cpu / vulkan / metal / hip / sycl
    int32_t     device = 0; ///< 同后端的设备序号
    std::string name;       ///< 显示名（可空）
};

/// 设备与线程
///
/// 四个字段各管一段：
/// - `prefer`：整份配置的默认后端（audio-cpp 只在没有更明确的写法时用它）；
/// - `backend` / `device`：audio-cpp 模型（识别、合成）的后端与设备序号，
///   模型条目自己写了 `backend` / `device` 时以条目为准；
/// - `threads`：CPU 侧线程数；
/// - `options`：面板可选设备（`devices.options`），写了的排在自动探测到的前面。
struct DevicePolicy {
    std::string prefer  = "auto"; ///< auto / cpu / vulkan / metal
    std::string backend;          ///< cpu / vulkan / …；空 = 用 prefer
    int32_t     device  = 0;      ///< 同后端下的设备序号（0 = 第一块）
    int32_t     threads = 0;      ///< 0 = 硬件线程数
    std::vector<DeviceOption> options; ///< 面板可选设备
};

/// 解析后的完整配置
struct TavConfig {
    std::vector<ModelSpec> models;
    MemoryPolicy           memory;
    QueuePolicy            queue;
    DevicePolicy           devices;

    /// 按名字找模型；找不到返回 nullptr
    const ModelSpec* find(std::string_view name) const;

    /// 按种类列出模型（状态工具与“只有一个候选”的默认选择用）
    std::vector<const ModelSpec*> byKind(ModelKind kind) const;
};

/// 解析结果：配置 + 非致命问题的说明
struct TavConfigParse {
    TavConfig                config;
    std::vector<std::string> errors; ///< 被跳过的条目、被忽略的参数及原因
};

/// 解析插件参数（JSON 对象文本）；空文本得到全默认配置
TavConfigParse parseTavConfig(std::string_view json);

/// 在基础配置上叠加某次挂载的覆盖值
///
/// - `models`：按 `name` 覆盖同一条，新的名字追加；
/// - `memory` / `queue` / `devices`：逐字段覆盖；
/// - 覆盖值同样允许出错，出错时保留基础配置并记录说明。
TavConfigParse mergeTavConfig(const TavConfig& base, std::string_view overrideJson);

/// 模型占用估算（字节）
///
/// - `estimated_mb` 优先；
/// - 否则按路径是文件还是目录分别统计；`baseDir` 非空时相对路径按它补全再统计；
/// - 路径不存在时返回 0（未知大小，预算判断不因它拦下模型）。
int64_t estimateModelBytes(const ModelSpec& spec, std::string_view baseDir = {});

/// 把模型路径按 `baseDir` 补全（相对路径才处理）
std::string resolveModelPath(const ModelSpec& spec, std::string_view baseDir);

/// paddle-ocr 的各个阶段：配置键名与对应的模型段（顺序固定）
std::vector<std::pair<std::string_view, const OcrStageConfig*>> ocrStages(const PaddleOcrSpec& spec);

/// 把各阶段的模型路径按 `baseDir` 补全（相对路径才处理）
void resolveOcrStagePaths(PaddleOcrSpec& spec, std::string_view baseDir);

} // namespace agentxx_ggml
