/// 附件投递前的准备: 读本地文件、问插件要不要转换格式、给出能不能投递
///
/// 本体只保留"直接读文件"这一件事: 判断格式、转换格式都由
/// `agentxx.agent.media.prepare` 的实现行做 (插件 `agentxx_mediaxx` 用 ffmpeg)。
/// 没有插件给值时按扩展名判断的类型与 MIME 原样发送。
#pragma once

#include "agentxx/agent/media_attachment.h"
#include "agentxx/feature/points_media.h"
#include "asio/awaitable.hpp"
#include "asio/thread_pool.hpp"
#include <optional>
#include <string>

namespace agentxx {
namespace agent {

/// 一次附件准备的上下文 (从 AgentContext 与会话取)
struct MediaPrepareParams {
    /// 挂载的 agent id (空 = `root`)
    std::string agentId;
    std::string sessionId;
    /// 当前会话的模型名
    std::string model;
    /// Provider 类型 (`openai` 等)
    std::string providerKind;
    /// 发生在哪里: `user-input` / `tool-result`
    std::string purpose;
    /// 会话临时目录 (空 = 取不到): 本体的临时文件与插件的中间产物都写在这里
    std::string tempDir;
};

/// 一次准备的结果
struct PreparedAttachment {
    /// 准备后的附件 (可能换成插件给的路径或地址; 没换时与传入相同)
    MediaAttachment attachment;
    /// false = 投不出去 (读不出来, 或插件回了 drop)
    bool usable = false;
    /// 投不出去的原因 (写进模型看到的正文)
    std::string dropReason;
};

/// 读本地文件并交给 `agentxx.agent.media.prepare` 决定格式 (异步)
///
/// 处理顺序:
/// 1. `pathOrUrl` 是 http(s): 不读也不问 (字节在远端, 插件拿不到), 原样返回 `usable`;
/// 2. 本地路径且 `dataUrl` 为空: 读文件转 Base64 Data URL (超单文件上限或打不开 = 投不出去);
/// 3. MIME 为空 (后缀认不出) 时问一次 `media.detect` 补上; 补不出来就投不出去;
/// 4. 有本地文件 (原路径, 或从 dataUrl 写出的临时文件) 时问一次 `media.prepare`:
///    `use` / 没实现 / 没意见 / 超时 = 原样用, `replace` = 读插件给的文件, `drop` = 投不出去;
/// 5. 本体写的临时文件在本次调用结束时删除 (插件写的归插件所有, 它应放在会话临时目录里)。
///
/// - 临时文件落在 `params.tempDir` 下的 `agentxx-media/`; 目录为空时用系统临时目录;
/// - `points` 为空或两个指针都为空表示没有功能埋点可用 (嵌入场景), 直接按第 2 步的结果返回;
/// - `pool` 为空时读文件在本协程里做 (仅测试用; 生产上传线程池)。
asio::awaitable<PreparedAttachment> prepareMediaAttachment(
    const feature::MediaPoints* points,
    const MediaPrepareParams&   params,
    MediaAttachment             attachment,
    asio::thread_pool*          pool = nullptr
);

/// 按内容识别附件的类型与 MIME (异步; 没插件或认不出时返回 `nullopt`)
///
/// - 调用方只在缺信息时问 (没有 MIME、后缀认不出), 不在每个附件上都问一次;
/// - 只接受本地路径: http(s) 地址不读, 直接返回 `nullopt`。
asio::awaitable<std::optional<feature::MediaDetectValue>> detectMediaAttachment(
    feature::ProvidePoint<feature::MediaDetectRequest, feature::MediaDetectValue>* point,
    std::string_view                                                              agentId,
    const MediaAttachment&                                                        attachment
);

} // namespace agent
} // namespace agentxx
