/// 读本地媒体文件 (本体只做这一件事: 读字节、转 Base64)
///
/// 格式判断与转换不在本体: 由 `agentxx.agent.media.prepare` 的实现行做
/// (见 `agentxx/agent/attachment_prepare.h`)。没有插件给值时按扩展名判断的类型
/// 与 MIME 原样发送。
#pragma once

#include "agentxx/agent/media_attachment.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace agentxx {
namespace agent {

/// 读本地媒体文件并转 Base64 Data URL (同步)
///
/// - 文件不存在 / 打不开 / 超过单文件上限时原样返回, `dataUrl` 仍为空: 调用方据此跳过;
/// - `mimeType` 为空时按扩展名补 (扩展名表是命名约定, 不是格式校验)。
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
    att.dataUrl
        = fmt::format("data:{};base64,{}", att.mimeType, utilxx_base::base64Encode(fileData));
    att.sizeBytes = fileSize;
    XX_LOGD(
        "[media_loader] media attachment loaded: {} ({} bytes, {})",
        att.pathOrUrl,
        fileSize,
        att.mimeType
    );
    return att;
}

} // namespace agent
} // namespace agentxx
