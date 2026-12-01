#include "agentxx/control/net_peer.h"

#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>

#if XX_IS_WIN_D
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#if !XX_IS_ANDROID_D
#include <ifaddrs.h>
#endif
#endif

namespace agentxx {
namespace control {

namespace {

/// 缓存有效期 (秒): 换网络/换地址后最多这么久生效一次
constexpr int64_t kCacheTtlSeconds = 60;

struct AddressCache {
    std::mutex               mutex;
    std::vector<std::string> addresses;
    std::chrono::steady_clock::time_point stamp{};
    bool                                   valid = false;
};

AddressCache& cache() {
    static AddressCache instance;
    return instance;
}

/// `169.254.0.0/16` 是自动分配的本地网段地址: 同一网络里的设备都可能拿到, 不能当本机
bool isLinkLocalV4(const std::string& address) {
    return address.starts_with("169.254.");
}

/// 组播 / 广播地址 (224.0.0.0/4、255.255.255.255、ff00::/8)
bool isMulticastOrBroadcast(const std::string& address) {
    if (address == "255.255.255.255") {
        return true;
    }
    if (address.starts_with("224.") || address.starts_with("225.")
        || address.starts_with("226.") || address.starts_with("227.") || address.starts_with("228.")
        || address.starts_with("229.") || address.starts_with("230.") || address.starts_with("231.")
        || address.starts_with("232.") || address.starts_with("233.") || address.starts_with("234.")
        || address.starts_with("235.") || address.starts_with("236.") || address.starts_with("237.")
        || address.starts_with("238.") || address.starts_with("239.")) {
        return true;
    }
    if (address.starts_with("ff") || address.starts_with("FF")) {
        return true;
    }
    return false;
}

#if XX_IS_WIN_D

/// Windows 侧取本机地址: 主机名 + getaddrinfo
/// - 不用 `GetAdaptersAddresses` 是为了不在链接期多要一个系统库; 主机名解析得到的
///   地址集合足够用于"这个对端是不是本机"的判断
std::vector<std::string> collectLocalAddresses() {
    std::vector<std::string> out;
    char                     host[256] = {};
    if (::gethostname(host, static_cast<int>(sizeof(host) - 1)) != 0) {
        return out;
    }
    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result  = nullptr;
    if (::getaddrinfo(host, nullptr, &hints, &result) != 0 || result == nullptr) {
        return out;
    }
    for (addrinfo* it = result; it != nullptr; it = it->ai_next) {
        char text[64] = {};
        if (it->ai_family == AF_INET) {
            auto* addr = reinterpret_cast<sockaddr_in*>(it->ai_addr);
            if (::inet_ntop(AF_INET, &addr->sin_addr, text, sizeof(text)) != nullptr) {
                out.emplace_back(text);
            }
        } else if (it->ai_family == AF_INET6) {
            auto* addr = reinterpret_cast<sockaddr_in6*>(it->ai_addr);
            if (::inet_ntop(AF_INET6, &addr->sin6_addr, text, sizeof(text)) != nullptr) {
                out.emplace_back(text);
            }
        }
    }
    ::freeaddrinfo(result);
    return out;
}

#elif !XX_IS_ANDROID_D

/// POSIX: 枚举网卡地址 (Android 上 getifaddrs 受限, 退化为空集合 = 只有回环算本机)
std::vector<std::string> collectLocalAddresses() {
    std::vector<std::string> out;
    ifaddrs*                list = nullptr;
    if (::getifaddrs(&list) != 0 || list == nullptr) {
        return out;
    }
    char text[64] = {};
    for (ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
        if (it->ifa_addr == nullptr) {
            continue;
        }
        if (it->ifa_addr->sa_family == AF_INET) {
            auto* addr = reinterpret_cast<sockaddr_in*>(it->ifa_addr);
            if (::inet_ntop(AF_INET, &addr->sin_addr, text, sizeof(text)) != nullptr) {
                out.emplace_back(text);
            }
        } else if (it->ifa_addr->sa_family == AF_INET6) {
            auto* addr = reinterpret_cast<sockaddr_in6*>(it->ifa_addr);
            if (::inet_ntop(AF_INET6, &addr->sin6_addr, text, sizeof(text)) != nullptr) {
                out.emplace_back(text);
            }
        }
    }
    ::freeifaddrs(list);
    return out;
}

#else

std::vector<std::string> collectLocalAddresses() {
    return {};
}

#endif

} // namespace

std::string peerAddressOnly(std::string_view peer) {
    if (peer.empty()) {
        return {};
    }
    if (peer.front() == '[') {
        const auto end = peer.find(']');
        if (end != std::string_view::npos) {
            return std::string{peer.substr(1, end - 1)};
        }
    }
    // IPv4 带端口 (`1.2.3.4:5678`) / 纯 IPv6 (`::1`) 两种形态:
    // 只有恰好一个冒号时才把冒号之后当端口
    const auto firstColon = peer.find(':');
    if (firstColon != std::string_view::npos
        && peer.find(':', firstColon + 1) == std::string_view::npos) {
        return std::string{peer.substr(0, firstColon)};
    }
    return std::string{peer};
}

bool isLoopbackAddress(std::string_view address) {
    if (address.empty()) {
        return false;
    }
    if (address == "::1" || address == "0:0:0:0:0:0:0:1") {
        return true;
    }
    // 去掉 IPv4 映射前缀 (`::ffff:127.0.0.1`)
    auto text = std::string{address};
    constexpr std::string_view kMapped = "::ffff:";
    if (text.starts_with(kMapped)) {
        text = text.substr(kMapped.size());
    }
    return text.starts_with("127.");
}

std::vector<std::string> localInterfaceAddresses() {
    auto&                 c = cache();
    std::lock_guard<std::mutex> lock(c.mutex);
    const auto            now = std::chrono::steady_clock::now();
    if (!c.valid
        || std::chrono::duration_cast<std::chrono::seconds>(now - c.stamp).count()
               >= kCacheTtlSeconds) {
        c.addresses = collectLocalAddresses();
        c.stamp     = now;
        c.valid     = true;
    }
    return c.addresses;
}

void resetLocalAddressCache() {
    auto&                       c = cache();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.valid = false;
    c.addresses.clear();
}

bool isLocalInterfaceAddress(std::string_view address) {
    if (address.empty()) {
        return false;
    }
    std::string text{address};
    constexpr std::string_view kMapped = "::ffff:";
    if (text.starts_with(kMapped)) {
        text = text.substr(kMapped.size());
    }
    if (isLinkLocalV4(text) || isMulticastOrBroadcast(text)) {
        return false;
    }
    const auto locals = localInterfaceAddresses();
    return std::find(locals.begin(), locals.end(), text) != locals.end();
}

bool isLocalPeer(std::string_view peer) {
    const auto address = peerAddressOnly(peer);
    if (address.empty()) {
        return false;
    }
    if (isLoopbackAddress(address)) {
        return true;
    }
    return isLocalInterfaceAddress(address);
}

} // namespace control
} // namespace agentxx
