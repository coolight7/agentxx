/// 附件格式准备与识别 (功能埋点 `agentxx.agent.media.prepare` / `.media.detect`)
///
/// 两个函数都是阻塞实现: 调用方经 `offloadAsync` 放到主程序工作池线程上跑,
/// libmediaxx 的调用再由 `MediaxxWorker` 串行排队, 插件执行线程不参与等待。
///
/// 回答形状与主程序的约定一致:
/// - `prepare`: `{"value":{"action":"replace","path":…,"mime_type":…,"size_bytes":…}}`;
/// - `detect`:  `{"value":{"type":…,"mime_type":…,"format":…}}`;
/// - 没意见 (不需要转换 / 认不出 / 库不可用) 一律返回 `{}`。
#ifndef AGENTXX_MEDIAXX_ATTACHMENT_H
#define AGENTXX_MEDIAXX_ATTACHMENT_H

#include "mediaxx_library.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace agentxx_mediaxx {

/// 处理一次 `media.prepare` 调用
///
/// - `sessionTempDir`: 会话临时目录 (插件经 `tempDir` 接口表成员拿到),
///   转换结果写在 `<sessionTempDir>/plugins/agentxx_mediaxx/attachment/`;
///   空 = 主程序没给 (旧版本), 退回 `<dataDir>/cache/attachment/`;
/// - 目标格式取请求里的 `accept`; 没给就用本插件的默认表
///   (图片 png/jpeg/webp/gif, 音频 wav/mp3, 视频不限);
/// - 已经在上游接受的格式里就返回 `{}` (不重复编码)。
std::string prepareAttachmentValue(
    MediaxxLibrary&  library,
    std::string_view dataDir,
    std::string_view sessionTempDir,
    std::string_view payloadJson,
    std::atomic<std::uint64_t>& convertSeq
);

/// 载荷里的会话 id (`request.sessionId`; 空 = 没带)
///
/// 只为了问会话临时目录: 目录按会话 id 分, 不带 id 时主程序按 `default` 处理。
std::string sessionIdOfPayload(std::string_view payloadJson);

/// 处理一次 `media.detect` 调用 (用 ffprobe 读容器与流信息)
std::string detectAttachmentValue(MediaxxLibrary& library, std::string_view payloadJson);

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_ATTACHMENT_H */
