#include "agentxx/agent/session_journal.h"

#include "utilxx_base/string_util.h"
#include <array>

namespace agentxx {
namespace agent {

namespace {

/// CRC32 (IEEE 802.3) 查找表：反射多项式 0xEDB88320
constexpr auto makeCrc32Table() noexcept {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < table.size(); ++i) {
        uint32_t value = i;
        for (int bit = 0; bit < 8; ++bit) {
            if ((value & 1U) != 0U) {
                value = (value >> 1) ^ 0xEDB88320U;
            } else {
                value >>= 1;
            }
        }
        table[i] = value;
    }
    return table;
}

constexpr auto kCrc32Table = makeCrc32Table();

} // namespace

uint32_t sessionJournalCrc32(std::string_view bytes) noexcept {
    uint32_t crc = 0xFFFFFFFFU;
    for (const char ch : bytes) {
        const auto index = static_cast<uint8_t>((crc ^ static_cast<uint8_t>(ch)) & 0xFFU);
        crc              = (crc >> 8) ^ kCrc32Table[index];
    }
    return crc ^ 0xFFFFFFFFU;
}

SessionJournalFrame makeSessionJournalFrame(const SessionEvent& event) {
    SessionJournalFrame frame;
    frame.kind        = static_cast<uint32_t>(event.kind);
    frame.payload     = event.payload.dump();
    // Json::dump 原样转发 >= 0x80 的字节: 载荷里带非法 UTF-8 时先修复,
    // 否则读取方 (simdjson) 解析整帧会失败
    if (!utilxx_base::utf8IsAvail(frame.payload, /*allowBackstop=*/true)) {
        (void)utilxx_base::utf8Repair(frame.payload);
    }
    frame.length = frame.payload.size();
    frame.crc32  = sessionJournalCrc32(frame.payload);
    return frame;
}

bool sessionJournalFrameValid(const SessionJournalFrame& frame) noexcept {
    if (frame.length != frame.payload.size()) {
        return false;
    }
    return sessionJournalCrc32(frame.payload) == frame.crc32;
}

} // namespace agent
} // namespace agentxx
