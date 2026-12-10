/// 附件处理的两个功能埋点: 格式准备 (`media.prepare`) 与类型识别 (`media.detect`)
///
/// 背景: 本体没有图像 / 音视频处理能力, 附件格式的判断与转换交给插件
/// (`agentxx_mediaxx` 用 ffmpeg 做转码与缩小)。本体只做三件事:
/// - 读本地文件转 Base64 Data URL;
/// - 按模型开关 (image_input / audio_input / video_input) 过滤;
/// - 把没投递的附件与原因写进模型看到的正文。
///
/// 两个点都不登记核心实现: 没有插件给值时, 调用方按扩展名判断后原样发送。
/// 这样"没有插件也照常发"与"有插件时按插件结果处理"是同一条代码路径的两端。
///
/// 载荷约定 (与 `agentxx/plugin/api/agentxx_point_ids.h` 一致):
/// - 请求里只给路径, **不给附件字节**: 功能埋点单次载荷上限 8MB, 一张 10MB 图片转
///   Base64 就超过它。只有 dataUrl 的附件由调用方先写临时文件再给路径;
/// - 请求里带会话临时目录 (`temp_dir`), 实现的中间产物写在那里, 由会话目录一起清;
/// - 结果三种: `use` (原样用) / `replace` (换成本地路径或 http 地址) / `drop` (不投递)。
#pragma once

#include "agentxx/agent/media_attachment.h"
#include "agentxx/feature/feature.h"
#include <cstdint>
#include <string>
#include <vector>

namespace agentxx {
namespace feature {

class Registry;

/// 附件准备请求 (`agentxx.agent.media.prepare`)
struct MediaPrepareRequest {
    /// 挂载的 agent id (空 = `root`)
    std::string agentId;
    std::string sessionId;
    /// 当前会话的模型名 (给实现判断目标格式用)
    std::string model;
    /// 这次准备发生在哪里: `user-input` / `tool-result`
    std::string purpose;
    /// Provider 类型 (`openai` 等); 实现据此选自己的默认格式表
    std::string providerKind;

    /// 会话临时目录 (`{系统临时目录}/agentxx/{会话 ID}/`; 空 = 取不到)
    ///
    /// 实现可以把转换结果写在这里 (`{tempDir}/plugins/{插件名}/...`): 目录随会话走,
    /// 不用自己做过期清理。插件拿不到这条规则 (会话数据是主程序的), 所以由主程序传入。
    std::string tempDir;

    /// 目标格式 (MIME); 空列表 = 不指定, 实现用自己的默认表
    ///
    /// 本体不拿它做判断: 没有插件给值时照样原样发送。
    struct Accept {
        std::vector<std::string> image;
        std::vector<std::string> audio;
        std::vector<std::string> video;
    } accept;

    /// 单文件上限 (字节; 0 = 不指定); 实现可据此缩小图片或压缩音频
    uint64_t maxBytes = 0;

    /// 附件 (只带元数据与路径; `dataUrl` 必须为空)
    agentxx::agent::MediaAttachment attachment;
};

/// 附件准备结果 (`action` 之外的字段按需填)
struct MediaPrepareValue {
    /// `use` = 原样用; `replace` = 换成 [path] 或 [url]; `drop` = 不投递
    std::string action = "use";
    /// `replace`: 转换后的本地文件 (本体读成 Data URL)
    std::string path;
    /// `replace`: 转换后的 http(s) 地址 (本体直接用)
    std::string url;
    /// `replace`: 转换后的 MIME (空 = 本体按路径后缀补)
    std::string mimeType;
    /// `replace`: 转换后的大小 (0 = 本体自己读)
    uint64_t sizeBytes = 0;
    /// `drop`: 给模型与日志看的原因
    std::string reason;
};

/// 附件识别请求 (`agentxx.agent.media.detect`)
struct MediaDetectRequest {
    std::string agentId;
    /// 本地绝对路径或 http(s) 地址
    std::string pathOrUrl;
    /// 调用方已经知道的信息 (可能为空), 给实现做参考
    struct Declared {
        std::string type;        ///< image / audio / video
        std::string mimeType;
        std::string displayName;
    } declared;
};

/// 附件识别结果
struct MediaDetectValue {
    /// image / audio / video (空 = 认不出)
    std::string type;
    std::string mimeType;
    /// 容器 / 编码短名 (`png` / `mp3` / `mp4`; 空 = 不提供)
    std::string format;
    int64_t width      = 0;
    int64_t height     = 0;
    int64_t durationMs = 0;
};

template<>
struct Codec<MediaPrepareRequest> {
    static std::string                        toJson(const MediaPrepareRequest& req);
    static std::optional<MediaPrepareRequest> fromJson(std::string_view text);
};

template<>
struct Codec<MediaPrepareValue> {
    static std::string                      toJson(const MediaPrepareValue& value);
    static std::optional<MediaPrepareValue> fromJson(std::string_view text);
};

template<>
struct Codec<MediaDetectRequest> {
    static std::string                       toJson(const MediaDetectRequest& req);
    static std::optional<MediaDetectRequest> fromJson(std::string_view text);
};

template<>
struct Codec<MediaDetectValue> {
    static std::string                     toJson(const MediaDetectValue& value);
    static std::optional<MediaDetectValue> fromJson(std::string_view text);
};

/// 两个点的引用 (由 `BaseAgent` 初始化时登记, 挂在 `AgentContext::mediaPoints` 上)
struct MediaPoints {
    ProvidePoint<MediaPrepareRequest, MediaPrepareValue>* prepare = nullptr;
    ProvidePoint<MediaDetectRequest, MediaDetectValue>*   detect  = nullptr;
};

/// 声明两个点 (同一 AgentContext 重复调用 = 无害重声明)
///
/// - 不登记核心实现: 没有插件给值时由调用方按扩展名原样发送;
/// - `media.prepare` 的实现超时 30s (音视频转码可能几十秒), 到点按没意见继续;
/// - `media.detect` 的实现超时 10s;
/// - 两个点都不对外开放调用 (`callable = false`): 允许脚本按名调用等于绕过工具权限读任意路径。
MediaPoints registerMediaPoints(Registry& registry);

} // namespace feature
} // namespace agentxx
