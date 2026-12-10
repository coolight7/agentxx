#include "agentxx/agent/attachment_prepare.h"

#include "agentxx/agent/media_attachment_loader.h"
#include "fmt/format.h"
#include "neograph/types.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace agentxx {
namespace agent {

namespace {

bool isHttpUrl(std::string_view url) noexcept {
    return url.starts_with("http://") || url.starts_with("https://");
}

std::string_view displayNameOf(const MediaAttachment& att) noexcept {
    return !att.displayName.empty() ? std::string_view{att.displayName}
                                    : std::string_view{att.pathOrUrl};
}

/// 临时文件序号 (只在同一进程内递增, 与时间戳一起保证名字不重复)
std::atomic<uint64_t> g_tempMediaSeq{0};

/// 临时文件后缀: 让 ffmpeg 一类工具按文件名也能看出大概类型 (它主要还是按内容判断)
std::string_view tempExtensionForMime(std::string_view mime) noexcept {
    if (mime == "image/png") {
        return ".png";
    }
    if (mime == "image/jpeg") {
        return ".jpg";
    }
    if (mime == "image/webp") {
        return ".webp";
    }
    if (mime == "image/gif") {
        return ".gif";
    }
    if (mime == "image/bmp") {
        return ".bmp";
    }
    if (mime == "audio/mpeg") {
        return ".mp3";
    }
    if (mime == "audio/wav") {
        return ".wav";
    }
    if (mime == "video/mp4") {
        return ".mp4";
    }
    return ".bin";
}

/// 附件只有 dataUrl 时写出的临时文件; 析构即删除
///
/// 为什么需要它: 功能埋点单次载荷上限 8MB, 附件字节不能进请求; 而插件要读本地文件。
class TempMediaFile {
public:

    TempMediaFile() = default;
    explicit TempMediaFile(std::string path)
        : path_(std::move(path)) {}

    ~TempMediaFile() {
        cleanup();
    }

    TempMediaFile(const TempMediaFile&)            = delete;
    TempMediaFile& operator=(const TempMediaFile&) = delete;

    TempMediaFile(TempMediaFile&& other) noexcept
        : path_(std::move(other.path_)) {
        other.path_.clear();
    }

    TempMediaFile& operator=(TempMediaFile&& other) noexcept {
        if (this != &other) {
            cleanup();
            path_ = std::move(other.path_);
            other.path_.clear();
        }
        return *this;
    }

    const std::string& path() const noexcept {
        return path_;
    }

    void cleanup() noexcept {
        if (path_.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(utilxx_base::utf8ToPath(path_), ec);
        path_.clear();
    }

private:

    std::string path_;
};

/// 把 Base64 Data URL 写成临时文件; 失败返回空串 (`error` 写原因)
///
/// - `tempDir` 非空时写在它下面 (`{tempDir}/agentxx-media/`), 与插件的中间产物同处一个
///   会话目录; 为空时退回系统临时目录;
/// - 目录由这里创建: 调用方只拼路径, 不保证目录已存在。
std::string writeDataUrlToTempFile(
    std::string_view dataUrl,
    std::string_view mimeType,
    std::string_view tempDir,
    std::string&     error
) {
    const auto parsed = neograph::parse_data_url(dataUrl);
    if (!parsed.has_value()) {
        error = "不是 Base64 形式的 data URL";
        return {};
    }
    const auto bytes = utilxx_base::base64Decode(parsed->second);
    if (!bytes.has_value()) {
        error = "Base64 解码失败";
        return {};
    }
    std::error_code ec;
    auto            dir = tempDir.empty()
                            ? std::filesystem::temp_directory_path(ec)
                            : utilxx_base::utf8ToPath(std::string{tempDir}) / "agentxx-media";
    if (ec) {
        error = "取不到临时目录: " + ec.message();
        return {};
    }
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        error = "临时目录建不出来: " + ec.message();
        return {};
    }
    const auto        seq   = g_tempMediaSeq.fetch_add(1, std::memory_order_relaxed);
    const auto        stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string name  = fmt::format(
        "agentxx-media-{}-{}{}",
        stamp,
        seq,
        tempExtensionForMime(mimeType)
    );
    const auto path = dir / utilxx_base::utf8ToPath(name);
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        error = "临时文件打不开";
        return {};
    }
    ofs.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));
    ofs.close();
    if (!ofs) {
        error = "临时文件写入失败";
        return {};
    }
    return utilxx_base::pathToUtf8Generic(path);
}

/// 读本地文件 (线程池非空时在池里读, 不占 io 线程)
asio::awaitable<MediaAttachment>
    readLocalFileAsync(MediaAttachment att, asio::thread_pool* pool) {
    if (nullptr == pool) {
        co_return readLocalMediaFile(std::move(att));
    }
    co_return co_await utilxx::offloadAsync<MediaAttachment>(
        *pool,
        [att = std::move(att)]() -> asio::awaitable<MediaAttachment> {
            co_return readLocalMediaFile(MediaAttachment{att});
        }
    );
}

} // namespace

asio::awaitable<PreparedAttachment> prepareMediaAttachment(
    const feature::MediaPoints* points,
    const MediaPrepareParams&   params,
    MediaAttachment             attachment,
    asio::thread_pool*          pool
) {
    PreparedAttachment out;
    out.attachment = std::move(attachment);
    auto& att      = out.attachment;

    // 远端地址: 字节在别处, 本体不读、插件也拿不到, 按原样交给上游
    if (isHttpUrl(att.pathOrUrl)) {
        out.usable = true;
        co_return out;
    }

    // 1) 本地文件读成 Base64 Data URL (本体只做这一件事)
    if (att.dataUrl.empty()) {
        if (att.pathOrUrl.empty()) {
            out.dropReason = "附件没有路径或数据";
            co_return out;
        }
        att = co_await readLocalFileAsync(std::move(att), pool);
        if (att.dataUrl.empty()) {
            out.dropReason = "本地文件读取失败或超过单文件上限";
            co_return out;
        }
    }

    // 1.5) 后缀认不出时问一次识别点: Data URL 没有 MIME 会被上游直接拒
    if (att.mimeType.empty() && points != nullptr && points->detect != nullptr) {
        auto detected = co_await detectMediaAttachment(points->detect, params.agentId, att);
        if (detected.has_value()) {
            if (!detected->mimeType.empty()) {
                att.mimeType = detected->mimeType;
                // 同一份 data URL 的头部也要跟着改
                if (!att.dataUrl.empty()) {
                    const auto comma = att.dataUrl.find(',');
                    if (comma != std::string::npos) {
                        att.dataUrl = fmt::format(
                            "data:{};base64,{}",
                            att.mimeType,
                            std::string_view{att.dataUrl}.substr(comma + 1)
                        );
                    }
                }
            }
            if (!detected->type.empty()) {
                att.type = mediaTypeFromString(detected->type);
            }
        }
    }
    if (att.mimeType.empty()) {
        out.dropReason = "无法判断文件类型";
        co_return out;
    }

    // 2) 给插件一个可读路径: 优先用原路径; 只有 dataUrl 时写一份临时文件
    std::string   localFile = att.pathOrUrl;
    TempMediaFile temp;
    if (localFile.empty()) {
        std::string writeError;
        auto        written = writeDataUrlToTempFile(
            att.dataUrl,
            att.mimeType,
            params.tempDir,
            writeError
        );
        if (written.empty()) {
            // 写不出来就不问插件: 附件本身可用, 按原样发送
            XX_LOGW(
                "[media_prepare] 附件临时文件写入失败, 不询问插件: {} ({})",
                displayNameOf(att),
                writeError
            );
            out.usable = true;
            co_return out;
        }
        temp      = TempMediaFile(std::move(written));
        localFile = temp.path();
    }

    // 3) 问一次插件 (只给路径, 不给字节)
    if (points != nullptr && points->prepare != nullptr) {
        feature::MediaPrepareRequest req;
        req.agentId   = params.agentId.empty() ? std::string{"root"} : params.agentId;
        req.sessionId = params.sessionId;
        req.model     = params.model;
        req.purpose   = params.purpose;
        req.providerKind
            = params.providerKind.empty() ? std::string{"openai"} : params.providerKind;
        req.tempDir          = params.tempDir;
        req.maxBytes         = maxBytesForMediaType(att.type);
        req.attachment       = att;
        req.attachment.dataUrl   = {};
        req.attachment.pathOrUrl = localFile;

        auto result = co_await points->prepare->ask(
            req,
            feature::AskOptions{.sessionId = params.sessionId}
        );
        if (result.ok() && result.value.has_value()) {
            const auto& value = *result.value;
            if (value.action == "drop") {
                out.dropReason
                    = value.reason.empty() ? std::string{"插件拒绝了这个附件"} : value.reason;
                XX_LOGW(
                    "[media_prepare] 插件丢弃附件 {}: {}",
                    displayNameOf(att),
                    out.dropReason
                );
                co_return out;
            }
            if (value.action == "replace") {
                if (!value.url.empty()) {
                    att.pathOrUrl = value.url;
                    att.dataUrl.clear();
                    if (!value.mimeType.empty()) {
                        att.mimeType = value.mimeType;
                    }
                    if (value.sizeBytes > 0) {
                        att.sizeBytes = value.sizeBytes;
                    }
                } else if (!value.path.empty()) {
                    MediaAttachment replaced = att;
                    replaced.pathOrUrl       = value.path;
                    replaced.dataUrl.clear();
                    replaced.sizeBytes = 0;
                    if (!value.mimeType.empty()) {
                        replaced.mimeType = value.mimeType;
                    }
                    replaced = co_await readLocalFileAsync(std::move(replaced), pool);
                    if (replaced.dataUrl.empty()) {
                        out.dropReason = "插件给的文件读不出来或超过单文件上限";
                        XX_LOGW(
                            "[media_prepare] 插件给的替换文件不可用: {} -> {}",
                            displayNameOf(att),
                            value.path
                        );
                        co_return out;
                    }
                    att = std::move(replaced);
                } else {
                    XX_LOGW(
                        "[media_prepare] 插件回 replace 但没给 path/url, 按原样用: {}",
                        displayNameOf(att)
                    );
                }
            }
        }
    }

    temp.cleanup();

    out.usable = !att.dataUrl.empty() || isHttpUrl(att.pathOrUrl);
    if (!out.usable) {
        out.dropReason = "没有可投递的附件地址";
    }
    co_return out;
}

asio::awaitable<std::optional<feature::MediaDetectValue>> detectMediaAttachment(
    feature::ProvidePoint<feature::MediaDetectRequest, feature::MediaDetectValue>* point,
    std::string_view                                                              agentId,
    const MediaAttachment&                                                        attachment
) {
    // 远端地址与空路径都不问: 识别要有本地字节
    if (nullptr == point || attachment.pathOrUrl.empty() || isHttpUrl(attachment.pathOrUrl)) {
        co_return std::nullopt;
    }
    feature::MediaDetectRequest req;
    req.agentId                 = agentId.empty() ? std::string{"root"} : std::string{agentId};
    req.pathOrUrl               = attachment.pathOrUrl;
    req.declared.type           = std::string{mediaTypeToString(attachment.type)};
    req.declared.mimeType       = attachment.mimeType;
    req.declared.displayName    = attachment.displayName;
    auto result                 = co_await point->ask(req);
    if (!result.ok() || !result.value.has_value()) {
        co_return std::nullopt;
    }
    co_return result.value;
}

} // namespace agent
} // namespace agentxx
