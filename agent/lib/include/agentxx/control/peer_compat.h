/// musicxx / lumenxx 的 `/control` 兼容层
///
/// 两者用私有指令号 (`POST /control {"id":N,…}`) 控制同一网络里别的 APP。agentxx
/// 没有播放功能, 所以只映射能对上的几条, 其余一律回 `4004` (未知指令), 让对方界面
/// 显示"这个 APP 不支持该操作", 而不是让它们等超时。
///
/// 应答结构与对方一致: `{code, tip, data}`。
#pragma once

#include "utilxx_base/json.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace control {
namespace peer_compat {

/// 成功
inline constexpr int kCodeOk = 2000;
/// 鉴权失败
inline constexpr int kCodeAuth = 4001;
/// 未知指令 (对方约定的"做不到")
inline constexpr int kCodeUnknownCommand = 4004;
/// 参数问题
inline constexpr int kCodeBadArgs = 4010;
/// 这个服务不支持 (`/connectEvent`)
inline constexpr int kCodeUnsupported = 4024;

/// 一条映射: 对方指令号与对应的命令
struct Entry {
    int64_t          id = 0;
    std::string_view cmd;
};

/// 指令号 → 命令; 不在表里返回空
std::optional<Entry> lookup(int64_t id);

/// 命令 → 指令号 (发指令给 musicxx / lumenxx 时用); 没有对应的命令返回空
std::optional<int64_t> idOf(std::string_view cmd);

/// 把 `/control` 请求体转成命令参数
/// - 只取认识的字面字段, 其余忽略: 对方会带上自己需要的额外字段
utilxx_base::Json argsFor(const Entry& entry, const utilxx_base::Json& body);

/// 请求体里的会话 id (`sessionId` 与 `session` 都认)
std::string sessionIdOf(const utilxx_base::Json& body);

/// 拼对方的应答 `{code, tip, data}`
utilxx_base::Json reply(int code, utilxx_base::Json data = {}, std::string tip = {});

} // namespace peer_compat
} // namespace control
} // namespace agentxx
