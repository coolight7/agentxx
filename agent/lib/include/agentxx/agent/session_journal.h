#pragma once

#include "utilxx_base/json.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话日志（session.db `journal` 表）里一帧的事件种类
///
/// 日志是会话的权威记录：每条事件描述"改了什么"，投影表（展示历史、LLM 上下文、
/// 收件箱、用量、标题）都由日志应用得到。投影落后或损坏时按日志重放恢复。
enum class SessionEventKind : uint32_t {
    /// 追加一条展示历史 { msg, msgIdCounter, viewSeq }
    ViewAppend = 1,
    /// 更新一条展示历史 { msg }
    ViewUpdate = 2,
    /// 整段替换展示历史 { msgs, msgIdCounter, viewSeqCounter }
    ViewRewrite = 3,
    /// 保存 LLM 上下文 { json }
    LlmContextSave = 4,
    /// 写入一条收件箱条目 { record }
    InputAdd = 5,
    /// 收件箱条目已投递 { id, promotedSeq }
    InputPromote = 6,
    /// 收件箱条目终态 { id, status }
    InputStatus = 7,
    /// 追加一条用量记录 { record }
    UsageAdd = 8,
    /// 设置会话标题 { title, source }
    TitleSet = 9,
    /// 恢复事件：记一条日志（裁掉尾部不完整的帧之后写），不改投影
    Recovery = 10,
};

/// 一条会话事件：种类 + JSON 载荷
struct SessionEvent {
    SessionEventKind  kind    = SessionEventKind::Recovery;
    utilxx_base::Json payload = utilxx_base::Json::object();
};

/// 日志里的一帧：序号、种类、载荷文本、帧长与 CRC32
struct SessionJournalFrame {
    uint64_t    seq     = 0;
    uint32_t    kind    = 0;
    std::string payload;
    uint64_t    length  = 0;
    uint32_t    crc32   = 0;
};

/// 帧校验用的 CRC32（IEEE 802.3，查表实现）
[[nodiscard]] uint32_t sessionJournalCrc32(std::string_view bytes) noexcept;

/// 把事件编成一帧（补长度与 CRC32；序号由写入方分配）
[[nodiscard]] SessionJournalFrame makeSessionJournalFrame(const SessionEvent& event);

/// 帧是否完整：长度与载荷字节数一致，而且 CRC32 对得上
[[nodiscard]] bool sessionJournalFrameValid(const SessionJournalFrame& frame) noexcept;

} // namespace agent
} // namespace agentxx
