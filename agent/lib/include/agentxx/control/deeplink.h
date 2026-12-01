/// agentxx:// 链接解析与目标选择
///
/// 链接只能执行 `remote_safe` 命令: 一个网页就能触发自定义链接, 不能让一条链接
/// 执行 `tool.call`、`model.add` 这类改本机状态的命令。安全级别由目标 runtime
/// 的命令表判断 (分发处在 `control_plane.cpp`), 这里只做文本解析与选目标,
/// 因此接收进程不需要加载配置、模型或命令表。
#pragma once

#include "agentxx/control/identity.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {
namespace deeplink {

/// 链接长度上限
/// - 系统对 URL 长度没有统一约定, 8 KB 足够装下正文与参数, 也更早报错
constexpr size_t kMaxLinkBytes = 8 * 1024;

/// 界面"最近活跃"的判定窗口: 超过它的 runtime 不再算"你正在用的那个"
constexpr int64_t kActiveWindowMs = 5 * 60 * 1000;

/// 一条链接解析出的调用
struct Request {
    /// `target=` 或 `agentxx://target/ax-…/…` 指定的 runtime (空 = 由接收进程选)
    std::string target;
    /// 要执行的命令名
    std::string cmd;
    /// 命令参数
    utilxx_base::Json args = utilxx_base::Json::object();
    /// `session=`
    std::string sessionId;
    /// 链接里写了 `wait=true` (接收进程可用命令行 `--wait` 覆盖)
    bool wait = false;
};

/// 解析链接
/// - 失败时 `error` 是给人看的说明, 含正确写法
/// - 参数值做百分号解码; `+` 不当空格 (链接里的正文就是原文)
std::optional<Request> parse(std::string_view uri, std::string& error);

/// 支持的链接命令 (`send` / `call` / `open` / `session` / `devices`)
std::string_view supportedHosts();

/// 百分号解码 (`%20` 换成空格, 非法转义原样保留)
std::string percentDecode(std::string_view text);

/// 选目标的结果
struct TargetChoice {
    /// 选中的 runtime (`error` 为空时有效)
    std::optional<RuntimeIdentity> runtime;
    /// 失败原因 (有多个候选时含候选清单)
    std::string error;
};

/// 选择执行这条链接的 runtime, 按顺序命中即停:
/// 1. `wanted` 非空 → 只认它 (runtime ID 或显示名), 找不到也不改选别的
/// 2. 有界面且 `uiActiveMs` 在 [kActiveWindowMs] 内 → 取最近收到输入的那个
/// 3. 本机只有一个 runtime → 用它 (可能是没有界面的 server)
/// 4. 其余情况报错并列出候选, 不猜两次
TargetChoice chooseTarget(
    std::vector<RuntimeIdentity> candidates,
    std::string_view             wanted,
    int64_t                      nowMs
);

} // namespace deeplink
} // namespace control
} // namespace agentxx
