#include "agentxx/control/mdns.h"

#include "agentxx/control/constants.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <cstdio>
#include <cstring>

namespace agentxx {
namespace control {
namespace mdns {

namespace {

constexpr uint16_t kFlagResponse      = 0x8400; // QR + AA
constexpr uint16_t kFlagQuery         = 0x0000;
constexpr size_t   kMaxLabelLength    = 63;
constexpr size_t   kMaxTxtValueBytes  = 255;

void appendU16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void appendU32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

/// 写一个不压缩的 DNS 名字 (以 0 结尾)
/// - 单个标签超过 63 字节时截断 (协议限制), 并记一条警告
bool appendName(std::vector<uint8_t>& out, std::string_view name) {
    size_t pos = 0;
    while (pos < name.size()) {
        auto dot = name.find('.', pos);
        auto len = (dot == std::string_view::npos ? name.size() : dot) - pos;
        if (len == 0) {
            if (dot == std::string_view::npos) {
                break;
            }
            pos = dot + 1;
            continue;
        }
        if (len > kMaxLabelLength) {
            XX_LOGW("[mdns] label longer than {} bytes truncated: {}", kMaxLabelLength, name);
            len = kMaxLabelLength;
        }
        out.push_back(static_cast<uint8_t>(len));
        out.insert(out.end(), name.begin() + static_cast<std::ptrdiff_t>(pos),
                   name.begin() + static_cast<std::ptrdiff_t>(pos + len));
        if (dot == std::string_view::npos) {
            break;
        }
        pos = dot + 1;
    }
    out.push_back(0);
    return true;
}

/// 读一个名字 (支持压缩指针); `offset` 会在读完后前进
bool readName(std::string_view data, size_t& offset, std::string& out) {
    size_t  pos        = offset;
    size_t  jumpLimit  = 64; // 压缩指针最多跳这么多次 (防环)
    bool    jumped     = false;
    size_t  consumed   = 0;
    out.clear();
    for (;;) {
        if (pos >= data.size()) {
            return false;
        }
        const uint8_t len = static_cast<uint8_t>(data[pos]);
        if ((len & 0xC0) == 0xC0) {
            if (pos + 1 >= data.size()) {
                return false;
            }
            const uint16_t pointer
                = static_cast<uint16_t>(((len & 0x3F) << 8) | static_cast<uint8_t>(data[pos + 1]));
            if (!jumped) {
                consumed = pos + 2 - offset;
            }
            if (jumpLimit-- == 0) {
                return false;
            }
            pos    = pointer;
            jumped = true;
            continue;
        }
        if (len == 0) {
            if (!jumped) {
                consumed = pos + 1 - offset;
            }
            break;
        }
        if (pos + 1 + len > data.size()) {
            return false;
        }
        if (!out.empty()) {
            out.push_back('.');
        }
        out.append(data.substr(pos + 1, len));
        pos += 1 + len;
    }
    offset += consumed;
    return true;
}

uint16_t readU16(std::string_view data, size_t pos) {
    return static_cast<uint16_t>(
        (static_cast<uint8_t>(data[pos]) << 8) | static_cast<uint8_t>(data[pos + 1])
    );
}

uint32_t readU32(std::string_view data, size_t pos) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(data[pos])) << 24)
           | (static_cast<uint32_t>(static_cast<uint8_t>(data[pos + 1])) << 16)
           | (static_cast<uint32_t>(static_cast<uint8_t>(data[pos + 2])) << 8)
           | static_cast<uint32_t>(static_cast<uint8_t>(data[pos + 3]));
}

/// 读一条资源记录; 不认识的类型只按 RDLENGTH 跳过
bool readRecord(std::string_view data, size_t& offset, Record& record) {
    if (!readName(data, offset, record.name)) {
        return false;
    }
    if (offset + 10 > data.size()) {
        return false;
    }
    const uint16_t rawClass     = readU16(data, offset + 2);
    record.rtype                = readU16(data, offset);
    record.cacheFlush           = (rawClass & 0x8000) != 0;
    record.ttl                  = readU32(data, offset + 4);
    const uint16_t rdLength     = readU16(data, offset + 8);
    offset += 10;
    if (offset + rdLength > data.size()) {
        return false;
    }
    const size_t rdStart = offset;
    switch (record.rtype) {
        case type::PTR: {
            size_t nameOffset = rdStart;
            if (!readName(data, nameOffset, record.target)) {
                return false;
            }
            break;
        }
        case type::SRV: {
            if (rdLength < 7) {
                return false;
            }
            record.srvPriority = readU16(data, rdStart);
            record.srvWeight   = readU16(data, rdStart + 2);
            record.srvPort     = readU16(data, rdStart + 4);
            size_t nameOffset  = rdStart + 6;
            if (!readName(data, nameOffset, record.target)) {
                return false;
            }
            break;
        }
        case type::TXT: {
            size_t pos = rdStart;
            while (pos < rdStart + rdLength) {
                const uint8_t len = static_cast<uint8_t>(data[pos]);
                ++pos;
                if (pos + len > rdStart + rdLength) {
                    break;
                }
                std::string entry{data.substr(pos, len)};
                pos += len;
                auto eq = entry.find('=');
                if (eq == std::string::npos) {
                    record.txt.emplace_back(std::move(entry), std::string{});
                } else {
                    record.txt.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
                }
            }
            break;
        }
        case type::A: {
            if (rdLength < 4) {
                return false;
            }
            record.address = fmt::format(
                "{}.{}.{}.{}",
                static_cast<uint8_t>(data[rdStart]),
                static_cast<uint8_t>(data[rdStart + 1]),
                static_cast<uint8_t>(data[rdStart + 2]),
                static_cast<uint8_t>(data[rdStart + 3])
            );
            break;
        }
        default:
            break;
    }
    offset = rdStart + rdLength;
    return true;
}

void appendRecord(std::vector<uint8_t>& out, const Record& record) {
    appendName(out, record.name);
    appendU16(out, record.rtype);
    appendU16(out, static_cast<uint16_t>(0x0001 | (record.cacheFlush ? 0x8000 : 0)));
    appendU32(out, record.ttl);

    // 先算数据段, 再写 2 字节长度
    std::vector<uint8_t> rd;
    switch (record.rtype) {
        case type::PTR:
            appendName(rd, record.target);
            break;
        case type::SRV:
            appendU16(rd, record.srvPriority);
            appendU16(rd, record.srvWeight);
            appendU16(rd, record.srvPort);
            appendName(rd, record.target);
            break;
        case type::TXT: {
            for (const auto& [key, value] : record.txt) {
                std::string entry = key;
                if (!value.empty()) {
                    entry += "=";
                    entry += value;
                }
                if (entry.size() > kMaxTxtValueBytes) {
                    XX_LOGW("[mdns] TXT entry truncated: {}", key);
                    entry.resize(kMaxTxtValueBytes);
                }
                rd.push_back(static_cast<uint8_t>(entry.size()));
                rd.insert(rd.end(), entry.begin(), entry.end());
            }
            if (rd.empty()) {
                rd.push_back(0); // 空 TXT: 一条长度 0 的记录
            }
            break;
        }
        case type::A: {
            // 只支持 IPv4 字面量, 解析失败时写 0.0.0.0
            unsigned a = 0;
            unsigned b = 0;
            unsigned c = 0;
            unsigned d = 0;
            if (std::sscanf(record.address.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
                rd.push_back(static_cast<uint8_t>(a));
                rd.push_back(static_cast<uint8_t>(b));
                rd.push_back(static_cast<uint8_t>(c));
                rd.push_back(static_cast<uint8_t>(d));
            } else {
                rd.insert(rd.end(), {0, 0, 0, 0});
            }
            break;
        }
        default:
            break;
    }
    appendU16(out, static_cast<uint16_t>(rd.size()));
    out.insert(out.end(), rd.begin(), rd.end());
}

} // namespace

std::string serviceTypeName(std::string_view serviceType) {
    std::string name{serviceType};
    name += ".local";
    return name;
}

std::string instanceFullName(std::string_view instance, std::string_view serviceType) {
    std::string name{instance};
    name += ".";
    name += serviceType;
    name += ".local";
    return name;
}

size_t txtRecordBytes(const Record& record) {
    size_t total = 0;
    for (const auto& [key, value] : record.txt) {
        total += 1 + key.size() + (value.empty() ? 0 : 1 + value.size());
    }
    return total;
}

std::vector<uint8_t> encode(const Message& msg) {
    std::vector<uint8_t> out;
    out.reserve(512);
    appendU16(out, msg.id);
    appendU16(out, msg.flags);
    appendU16(out, static_cast<uint16_t>(msg.questions.size()));
    appendU16(out, static_cast<uint16_t>(msg.answers.size()));
    appendU16(out, 0); // authority
    appendU16(out, static_cast<uint16_t>(msg.additionals.size()));

    for (const auto& question : msg.questions) {
        appendName(out, question.name);
        appendU16(out, question.qtype);
        appendU16(out, static_cast<uint16_t>(0x0001 | (question.unicast ? 0x8000 : 0)));
    }
    for (const auto& record : msg.answers) {
        appendRecord(out, record);
    }
    for (const auto& record : msg.additionals) {
        appendRecord(out, record);
    }
    if (out.size() > kMaxMessageBytes) {
        XX_LOGW("[mdns] message too large ({} bytes), dropped", out.size());
        return {};
    }
    return out;
}

std::optional<Message> decode(std::string_view data) {
    if (data.size() < 12 || data.size() > kMaxMessageBytes) {
        return std::nullopt;
    }
    Message msg;
    msg.id                  = readU16(data, 0);
    msg.flags               = readU16(data, 2);
    const uint16_t qdCount  = readU16(data, 4);
    const uint16_t anCount  = readU16(data, 6);
    const uint16_t nsCount  = readU16(data, 8);
    const uint16_t arCount  = readU16(data, 10);

    size_t offset = 12;
    for (uint16_t i = 0; i < qdCount; ++i) {
        Question question;
        if (!readName(data, offset, question.name)) {
            return std::nullopt;
        }
        if (offset + 4 > data.size()) {
            return std::nullopt;
        }
        question.qtype   = readU16(data, offset);
        question.unicast = (readU16(data, offset + 2) & 0x8000) != 0;
        offset += 4;
        msg.questions.push_back(std::move(question));
    }
    for (uint16_t i = 0; i < anCount; ++i) {
        Record record;
        if (!readRecord(data, offset, record)) {
            return std::nullopt;
        }
        msg.answers.push_back(std::move(record));
    }
    for (uint16_t i = 0; i < nsCount; ++i) {
        Record record;
        if (!readRecord(data, offset, record)) {
            return std::nullopt;
        }
        // 授权段本项目不用, 读完跳过
    }
    for (uint16_t i = 0; i < arCount; ++i) {
        Record record;
        if (!readRecord(data, offset, record)) {
            return std::nullopt;
        }
        msg.additionals.push_back(std::move(record));
    }
    return msg;
}

} // namespace mdns
} // namespace control
} // namespace agentxx
