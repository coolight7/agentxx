/// `/info`: 一个进程的身份与"怎么找到它"的固定字段
///
/// 为什么单独一个接口: `/active` 属于音乐系的发现协议 (服务关闭时 `data` 会变空串),
/// 而 `/info` 要回答的是"这个进程是谁、跑的是哪个可执行文件、什么版本、还能调哪些入口"。
/// 三家应用 (agentxx / musicxx / lumenxx) 用同一份字段名, 互相读得懂。
///
/// 返回扁平 JSON, 不套 `{ok:...}` 或 `{code:...}` 信封: 各家的信封不一样, 套谁都不合适。
#pragma once

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

/// `/info` 的数据来源 (测试可以直接构造)
struct InfoInputs {
    std::string app      = std::string{kAppName};
    int         appType  = kAppTypeAgentxx;
    std::string version;
    std::string commit;
    std::string repo     = std::string{kRepoUrl};
    std::string docs     = std::string{kDocsUrl};
    int         protocol = kControlProtocolVersion;

    /// 当前进程
    std::string exePath;
    int32_t     pid = 0;

    /// 设备 (一台机器多个进程时这几个相同)
    std::string deviceId;
    std::string deviceName;
    std::string displayName;
    std::string platform;

    /// 本进程的 runtime 身份
    std::string runtimeId;
    std::string mode;
    int64_t     startedAtMs = 0;

    /// 控制面端口 (0 = 没有监听)
    int port = 0;

    /// 本进程对外提供的 HTTP 路径
    std::vector<std::string> endpoints;

    /// 能力声明 (`agent` / `sessions` / `models` / `mcp` / `events`)
    std::vector<std::string> capabilities;
};

/// 可执行文件名 (路径最后一段; 同时认 `/` 与 `\`)
std::string executableName(std::string_view path);

/// 从本进程身份组装 `/info` 的输入
/// - `exePath` 由调用方传 `currentExecutablePath()` (本文件不碰平台接口)
/// - `endpoints` 一律包含 `/agent` (`/info` 只由开了 HTTP 的控制面提供, 它一定装了该路由)
InfoInputs makeInfoInputs(
    const RuntimeIdentity& identity,
    int                    port,
    std::string            exePath,
    std::string            mode
);

/// 组装 `/info` 的 JSON (完整内容, 含 `process`: 可执行文件路径与进程号)
/// - 空字符串字段照样输出 (调用方不用判断缺失), 只有可空的结构体按"没有就不出现"
utilxx_base::Json buildInfoJson(const InfoInputs& inputs);

/// 组装公开部分的 `/info` JSON: 不含 `process` (可执行文件路径与进程号要有凭据或本机来源才给)
utilxx_base::Json buildPublicInfoJson(const InfoInputs& inputs);

/// 组装 `/active` 的 JSON (外部发现协议固定字段 + 本进程身份)
utilxx_base::Json buildActiveJson(const InfoInputs& inputs);

} // namespace control
} // namespace agentxx
