/// 引擎接口：把“上游库怎么调用”收在 engines/ 里，模型池与队列只认这些类型。
#pragma once

#include "tav_config.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx_ggml {

/// 取消检查：返回 true 表示应当尽快停止
using CancelCheck = std::function<bool()>;

/// 日志出口（由插件层接到 ctx.log）；runtime/ 不依赖插件 SDK
using LogFn = std::function<void(std::string_view)>;

/// 上游库（llama.cpp / stable-diffusion.cpp / audiocpp）的日志回调状态。
///
/// 上游的日志回调都是进程级的全局函数，这里把回调要用的状态放进持有它的
/// 对象，调用回调时通过 user_data 交回，这样不依赖函数内的静态变量。
struct UpstreamLogState {
    std::mutex mutex; ///< 回调可能在别的线程触发，保护下面两个字段
    LogFn      sink;  ///< 日志出口；空表示丢弃
    bool       sinkOpen = false; ///< 上一条转发的日志是警告以上；连续行据此决定是否转发
};

/// 文本生成请求
struct LlmRequest {
    std::string              prompt;
    std::string              system;
    std::string              chatTemplate; ///< --chat-template；空 = 用模型自带模板
    int32_t                  maxTokens   = 512;
    float                    temperature = 0.8f;
    float                    topP        = 0.95f;
    int32_t                  topK        = 40;
    uint32_t                 seed        = 0; ///< 0 = 随机
    std::vector<std::string> stop;
};

struct LlmResult {
    std::string text;
    int32_t     promptTokens = 0;
    int32_t     outputTokens = 0;
};

/// 图片生成请求；数值为 0 或 `kSeedUnset` 表示没指定，让模型 args 或上游默认决定
struct ImageRequest {
    static constexpr int64_t kSeedUnset = INT64_MIN;

    std::string prompt;
    std::string negativePrompt;
    std::string outputPath;
    int32_t     width      = 0; ///< --width
    int32_t     height     = 0; ///< --height
    int32_t     steps      = 0; ///< --steps
    int32_t     batchCount = 0; ///< --batch-count
    float       cfgScale   = -1.0f; ///< --cfg-scale
    int64_t     seed       = kSeedUnset; ///< --seed；-1 = 随机
    std::string sampler;         ///< --sampling-method；空 = 上游默认
};

struct ImageResult {
    std::vector<std::string> paths;
    int32_t                  width  = 0;
    int32_t                  height = 0;
};

/// 视频生成请求；数值为 0 或 `kSeedUnset` 表示没指定，让模型 args 或上游默认决定
struct VideoRequest {
    static constexpr int64_t kSeedUnset = INT64_MIN;

    std::string prompt;
    std::string negativePrompt;
    std::string outputPath;
    int32_t     width       = 0; ///< width
    int32_t     height      = 0; ///< height
    int32_t     videoFrames = 0; ///< video_frames；0 = 模型 args / 上游默认
    int32_t     fps         = 0; ///< fps；0 = 模型 args / 上游默认
    int32_t     steps       = 0; ///< sample.steps
    float       cfgScale    = -1.0f; ///< sample.guidance.txt_cfg
    int64_t     seed        = kSeedUnset; ///< -1 = 随机
    std::string sampler;         ///< sample.method；空 = 上游默认
};

struct VideoResult {
    std::string path;
    int32_t     width          = 0;
    int32_t     height         = 0;
    int32_t     fps            = 0;
    int32_t     frames         = 0;
    double      seconds        = 0.0;
    bool        hasAudio       = false;
    int32_t     audioSampleRate = 0;
    int32_t     audioChannels   = 0;
    double      audioSeconds    = 0.0;
};

/// 语音识别请求
struct AsrRequest {
    std::string audioPath;
    std::string language;
    /// 会话选项，键值原样交给 audio.cpp（例如 sense_asr.vad_model_path）
    std::vector<std::pair<std::string, std::string>> options;
};

struct AsrResult {
    std::string text;
    std::string language;
    double      seconds = 0.0;
};

/// 语音合成请求
struct TtsRequest {
    std::string text;
    std::string language;
    std::string voiceId;   ///< 模型内置声音名，可空
    std::string voicePath; ///< 参考音频，可空
    std::string outputPath;
    /// 会话选项，键值原样交给 audio.cpp
    std::vector<std::pair<std::string, std::string>> options;
};

struct TtsResult {
    std::string path;
    int32_t     sampleRate = 0;
    int32_t     channels   = 0;
    double      seconds    = 0.0;
};

class LlmModel {
public:
    virtual ~LlmModel() = default;

    /// 生成一段文本；失败时写 `error`
    virtual bool generate(
        const LlmRequest& request,
        LlmResult&        result,
        const CancelCheck& cancel,
        std::string&      error
    ) = 0;
};

class ImageModel {
public:
    virtual ~ImageModel() = default;

    virtual bool generate(
        const ImageRequest& request,
        ImageResult&        result,
        const CancelCheck&  cancel,
        std::string&        error
    ) = 0;
};

class VideoModel {
public:
    virtual ~VideoModel() = default;

    virtual bool generate(
        const VideoRequest& request,
        VideoResult&        result,
        const CancelCheck&  cancel,
        std::string&        error
    ) = 0;
};

class AudioModel {
public:
    virtual ~AudioModel() = default;

    virtual bool transcribe(
        const AsrRequest& request,
        AsrResult&        result,
        const CancelCheck& cancel,
        std::string&      error
    ) = 0;

    virtual bool speak(
        const TtsRequest& request,
        TtsResult&        result,
        const CancelCheck& cancel,
        std::string&      error
    ) = 0;
};

/// 各引擎的加载函数；模型池按引擎种类与模型种类挑一个调用
struct EngineSet {
    std::function<std::unique_ptr<LlmModel>(const ModelSpec&, std::string&)>    loadLlm;
    std::function<std::unique_ptr<ImageModel>(const ModelSpec&, std::string&)> loadImage;
    std::function<std::unique_ptr<VideoModel>(const ModelSpec&, std::string&)> loadVideo;
    std::function<std::unique_ptr<AudioModel>(const ModelSpec&, std::string&)> loadAudio;
};

} // namespace agentxx_ggml
