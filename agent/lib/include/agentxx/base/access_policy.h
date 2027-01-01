#pragma once

#include <cstdint>
#include <string_view>

namespace agentxx::base {

/// 授权策略: 同时决定权限判定的结果与需要询问时怎么处理
/// - `Ask`: 按规则表与权限模式判定; 需要询问时先问功能埋点的处理链, 没有人决定再交给界面
/// - `Allow`: 配置拒绝路径与工作区隔离之后一律允许, 规则表不参与; 询问按允许处理
/// - `Deny`: 规则表里没有明确允许的目标按拒绝处理; 询问按拒绝处理
///
/// 权限按根 agent 共享一份: 根默认策略对同一根下的所有会话与派生 agent 生效,
/// 会话可以有自己的覆盖值, 没有覆盖时沿着创建者会话继承
enum class AccessPolicy : uint8_t {
    Ask   = 0,
    Allow = 1,
    Deny  = 2,
};

/// 授权策略的稳定文本 (`ask` / `allow` / `deny`), 用于线协议、命令、FFI 与日志
std::string_view accessPolicyText(AccessPolicy policy) noexcept;

/// 解析授权策略的稳定文本
/// - 无法识别时返回 false, 且不改 `*out`
bool parseAccessPolicy(std::string_view text, AccessPolicy* out) noexcept;

} // namespace agentxx::base
