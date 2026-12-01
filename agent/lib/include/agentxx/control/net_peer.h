/// 对端地址与本机地址判定
///
/// 控制面 (`/cli` 等) 与 `/agent` 共用同一套判定: 本机来源免密, 非本机来源才看密码
/// 与令牌。判定出错会把免密范围扩到局域网, 所以这里只有明确的两类算"本机":
/// 回环地址, 以及本机网卡上的地址。
///
/// 不算本机的:
/// - `169.254.x.x` 自动分配的地址 (同一个本地网络里随便一设备都能拿到)
/// - 组播与广播地址
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

/// 从 `1.2.3.4:5678` / `[::1]:5678` / `::1` 这类文本里取地址部分
std::string peerAddressOnly(std::string_view peer);

/// 地址文本是否为回环地址 (127.0.0.0/8、::1)
bool isLoopbackAddress(std::string_view address);

/// 地址文本是否为本机网卡上的地址 (不含回环; 结果已缓存)
bool isLocalInterfaceAddress(std::string_view address);

/// 对端是否来自本机 (回环或本机网卡地址)
bool isLocalPeer(std::string_view peer);

/// 本机网卡地址清单 (IPv4/IPv6 文本; 按需刷新并缓存)
std::vector<std::string> localInterfaceAddresses();

/// 清掉本机地址缓存 (地址变化后由调用方主动刷新; 测试也用)
void resetLocalAddressCache();

} // namespace control
} // namespace agentxx
