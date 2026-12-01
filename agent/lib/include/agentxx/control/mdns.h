/// mDNS 报文编解码 (PTR / SRV / TXT / A)
///
/// 只用到了 mDNS 的一小部分: 广播自己的服务 (PTR + SRV + TXT + A), 浏览别人
/// 广播的同类服务。因此:
/// - 解析: 支持名字压缩指针; 未知类型按 RDLENGTH 跳过, 不报错
/// - 生成: 只写不压缩的名字 (合法但略长), 足够本项目使用
/// - 边界: 单个报文最大 9000 字节; TXT 超长时截断并记警告, 不发畸形包
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {
namespace mdns {

/// 记录类型
namespace type {
inline constexpr uint16_t A    = 1;
inline constexpr uint16_t PTR  = 12;
inline constexpr uint16_t TXT  = 16;
inline constexpr uint16_t SRV  = 33;
inline constexpr uint16_t ANY  = 255;
} // namespace type

/// 一条问题
struct Question {
    std::string name;
    uint16_t    qtype     = type::PTR;
    bool        unicast   = false;
};

/// 一条资源记录 (按类型只填对应字段)
struct Record {
    std::string name;
    uint16_t    rtype = 0;
    uint32_t    ttl   = 0;
    /// 是否带缓存刷新位 (mDNS 的 QU 位在类字段的最高位)
    bool cacheFlush = false;
    /// PTR / SRV 的目标名
    std::string target;
    /// SRV 的端口与优先级/权重
    uint16_t srvPort     = 0;
    uint16_t srvPriority = 0;
    uint16_t srvWeight   = 0;
    /// A 记录的地址文本 (只支持 IPv4)
    std::string address;
    /// TXT 的键值对 (保序输出)
    std::vector<std::pair<std::string, std::string>> txt;
};

struct Message {
    uint16_t              id     = 0;
    uint16_t              flags  = 0;
    std::vector<Question> questions;
    std::vector<Record>   answers;
    std::vector<Record>   additionals;
};

/// 报文长度上限 (mDNS 上限)
inline constexpr size_t kMaxMessageBytes = 9000;

/// 编码 (失败时返回空)
std::vector<uint8_t> encode(const Message& msg);

/// 解析 (失败时返回 nullopt)
std::optional<Message> decode(std::string_view data);

/// 服务实例名 -> `_服务类型._udp.local` 之类的 DNS 名
std::string serviceTypeName(std::string_view serviceType);
/// 实例全名 (`实例.<服务类型>.local`)
std::string instanceFullName(std::string_view instance, std::string_view serviceType);

/// TXT 记录的字节总量 (用于判断是否需要截断)
size_t txtRecordBytes(const Record& record);

} // namespace mdns
} // namespace control
} // namespace agentxx
