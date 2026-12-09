#pragma once

#include "agentxx/agent/image_transcode.h"
#include "agentxx/agent/media_attachment.h"
#include "asio/awaitable.hpp"
#include "asio/thread_pool.hpp"
#include "fmt/format.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace agentxx {
namespace agent {

/// 读本地媒体文件并转 Base64 Data URL (同步)
///
/// - 文件不存在/打不开/超过单文件上限时原样返回, `dataUrl` 仍为空: 调用方据此跳过
/// - `mimeType` 为空时按扩展名补
inline MediaAttachment readLocalMediaFile(MediaAttachment att) {
    std::error_code ec;
    auto            filePath = utilxx_base::utf8ToPath(att.pathOrUrl);
    auto            fileSize = std::filesystem::file_size(filePath, ec);
    if (ec) {
        XX_LOGW(
            "[media_loader] cannot get file size for media attachment: {}, err: {}",
            att.pathOrUrl,
            ec.message()
        );
        return att;
    }
    uint64_t maxSize = maxBytesForMediaType(att.type);
    if (fileSize > maxSize) {
        XX_LOGW(
            "[media_loader] media attachment too large: {} bytes > max {} bytes, path: {}",
            fileSize,
            maxSize,
            att.pathOrUrl
        );
        return att;
    }
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) {
        XX_LOGW("[media_loader] cannot open media attachment: {}", att.pathOrUrl);
        return att;
    }
    std::string fileData((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ifs.close();
    if (att.mimeType.empty()) {
        auto ext     = utilxx_base::toLower(utilxx_base::pathToUtf8Generic(filePath.extension()));
        att.mimeType = std::string(mimeTypeFromExtension(ext));
    }
    att.dataUrl   = fmt::format("data:{};base64,{}", att.mimeType, utilxx_base::base64Encode(fileData));
    att.sizeBytes = fileSize;
    XX_LOGD(
        "[media_loader] media attachment loaded: {} ({} bytes, {})",
        att.pathOrUrl,
        fileSize,
        att.mimeType
    );
    return att;
}

/// 图片格式规范化 (同步): 上游只接受 png/jpeg/gif/webp, 其它格式先换成 PNG
///
/// - 只处理带 Base64 数据的图片; `pathOrUrl` 是 http(s) 地址时不动 (字节在远端,
///   由上游自己下载, 我们无从判断也无法转换)
/// - 判断依据是 data URL 里声明的 MIME 加上文件头前 18 字节的真实格式:
///   声明与内容不一致时 (改过后缀、导出工具写错类型) 按真实格式重新标注
/// - bmp 转 PNG (见 [bmpToPng]); 转成后 `dataUrl` 换新, `mimeType` 改 `image/png`
/// - 既不是上游接受的类型、又转换不了时清空 `dataUrl`: 调用方据此跳过这个附件,
///   不让一个附件把整轮请求打掉 (上游会拒绝整轮, 而 Base64 还留在上下文里每轮重发)
inline MediaAttachment normalizeImageMedia(MediaAttachment att) {
    if (att.type != MediaType::Image || att.dataUrl.empty()) {
        return att;
    }
    // 声明的类型取一份拷贝: 下面会改写 att.dataUrl, 视图会失效
    const std::string      declared{dataUrlMimeOf(att.dataUrl)};
    const std::string_view payload{dataUrlPayloadOf(att.dataUrl)};

    // 只解出开头 24 个 base64 字符 (18 字节) 判断真实格式:
    // 判断格式不需要整段解码, 常见的“声明正确”情形就不必把几 MB 的 Base64 读一遍
    std::string_view sniffed{};
    if (!payload.empty()) {
        constexpr size_t kSniffBase64Chars = 24;
        auto             head              = utilxx_base::base64Decode(
            payload.substr(0, std::min(payload.size(), kSniffBase64Chars))
        );
        if (head.has_value()) {
            sniffed = sniffImageMime(*head);
        }
    }

    if (sniffed.empty()) {
        // 认不出内容: 声明的类型是上游接受的就照原样发, 否则不发送
        if (isUpstreamImageMime(declared)) {
            return att;
        }
    } else if (sniffed == "image/bmp") {
        auto bytes = utilxx_base::base64Decode(payload);
        if (bytes.has_value()) {
            auto png = bmpToPng(*bytes);
            if (png.has_value()) {
                att.dataUrl
                    = fmt::format("data:image/png;base64,{}", utilxx_base::base64Encode(*png));
                att.mimeType  = "image/png";
                att.sizeBytes = png->size();
                XX_LOGD(
                    "[media_loader] bmp converted to png: {} ({} -> {} bytes)",
                    att.displayName.empty() ? att.pathOrUrl : att.displayName,
                    bytes->size(),
                    png->size()
                );
                return att;
            }
        }
        XX_LOGW(
            "[media_loader] bmp attachment could not be converted to png, skipped: {}",
            att.displayName.empty() ? att.pathOrUrl : att.displayName
        );
        att.dataUrl.clear();
        return att;
    } else if (isUpstreamImageMime(sniffed)) {
        if (sniffed != declared) {
            // 声明写错 (例如 .jpg 里放了 png 数据, 或类型写成 image/jpg):
            // 只改标签, 数据不动
            std::string relabeled = fmt::format("data:{};base64,{}", sniffed, payload);
            att.dataUrl           = std::move(relabeled);
            att.mimeType          = std::string{sniffed};
            XX_LOGW(
                "[media_loader] image mime does not match its content, relabeled: {} -> {}",
                declared.empty() ? "unknown" : declared,
                sniffed
            );
        }
        return att;
    }

    XX_LOGW(
        "[media_loader] image format not supported by the model api (only png/jpeg/gif/webp), "
        "attachment skipped: {} (declared: {}, content: {})",
        att.displayName.empty() ? att.pathOrUrl : att.displayName,
        declared.empty() ? "unknown" : declared,
        sniffed.empty() ? "unknown" : std::string{sniffed}
    );
    att.dataUrl.clear();
    return att;
}

/// 发送前准备媒体附件 (异步: 文件读取与格式转换经线程池卸载, 不占用 io 线程)
///
/// - `dataUrl` 为空且 `pathOrUrl` 是本地路径: 读文件转 Base64 Data URL
/// - 图片格式规范化: 上游只接受 png/jpeg/gif/webp, image/bmp 等转成 PNG
/// - 返回后仍按 "`dataUrl` 为空且不是 http(s) 地址" 判断这个附件还能不能发送;
///   走不通时说明附件本身投不出去 (读取失败或格式转换不了), 调用方应当跳过它
inline asio::awaitable<MediaAttachment>
    prepareMediaAttachmentAsync(MediaAttachment att, asio::thread_pool* pool = nullptr) {
    auto doPrepare = [att = std::move(att)]() mutable -> MediaAttachment {
        if (att.dataUrl.empty() && !att.pathOrUrl.empty()
            && !att.pathOrUrl.starts_with("http://")
            && !att.pathOrUrl.starts_with("https://")) {
            att = readLocalMediaFile(std::move(att));
        }
        return normalizeImageMedia(std::move(att));
    };

    if (nullptr == pool) {
        co_return doPrepare();
    }
    co_return co_await utilxx::offloadAsync<MediaAttachment>(
        *pool,
        [doPrepare = std::move(doPrepare)]() mutable -> asio::awaitable<MediaAttachment> {
            co_return doPrepare();
        }
    );
}

} // namespace agent
} // namespace agentxx
