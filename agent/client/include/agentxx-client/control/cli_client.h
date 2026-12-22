/// 控制命令行的 HTTP 客户端与目标解析
///
/// 目标解析顺序 (所有子命令共用):
/// 1. `--target` 显式指定: runtime ID / 显示名 / `ip:port`
/// 2. 注册文件里 `workDir` 等于当前工作目录的那一个 (多开时通常是"这个项目的那个进程")
/// 3. 本机只有一个 runtime 时就用它
/// 4. 还有多个: 报错并列出候选
#pragma once

#include "agentxx/control/identity.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace client {

/// 一个可控制的目标
struct CliTarget {
    /// runtime ID (远程设备可能只知道地址)
    std::string runtimeId;
    /// 基础地址 (`http://127.0.0.1:51234`)
    std::string baseUrl;
    /// 凭据 (本机令牌、密码或远程令牌; 本机来源可以留空)
    std::string credential;
    /// 是否本机目标
    bool local = true;
    /// 注册文件里的身份 (远程目标为空)
    control::RuntimeIdentity identity;
    /// 对端应用类型 (0 未知 / 1 musicxx / 2 lumenxx / 3 agentxx)
    /// - 只用于显示与日志; 命令一律走 agentxx 自己的 `/cli`, 对方的身份以 `/info` 为准
    int appType = 0;
    /// 对端显示名 (来自发现表; 本机目标为空)
    std::string deviceName;
};

/// 一次 HTTP 调用的结果
struct CliReply {
    bool              transportOk = false;
    int               status      = 0;
    utilxx_base::Json body;
    /// 原始响应正文 (纯文本端点如 `/help` 用)
    std::string rawBody;
    std::string error;

    bool ok() const {
        return transportOk && status == 200 && body.value("ok", false);
    }

    /// 服务端给的错误码 (`unknown_cmd` / `permission_denied` ...)
    std::string errorCode() const {
        if (body.is_object()) {
            if (auto it = body.find("error"); it != body.end() && it->is_object()) {
                return it->value("code", std::string{});
            }
        }
        return {};
    }

    std::string errorMessage() const {
        if (body.is_object()) {
            if (auto it = body.find("error"); it != body.end() && it->is_object()) {
                return it->value("message", std::string{});
            }
            if (auto it = body.find("error"); it != body.end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
        return error;
    }
};

/// 注册目录里仍然活着的 runtime (文件路径 + 身份, 顺序同 `control::listRuntimeFiles`)
/// - 过期的注册文件在这里删掉, 不返回给调用方
std::vector<std::pair<std::string, control::RuntimeIdentity>>
enumerateRuntimeFiles(std::string_view registryDir);

/// 解析目标
/// - `explicitTarget` 为空时按工作目录/唯一性猜; 猜不出来时 `error` 是给人看的候选清单
std::optional<CliTarget> resolveCliTarget(
    std::string_view               registryDir,
    std::string_view               explicitTarget,
    std::string_view               credential,
    std::string&                   error,
    std::vector<control::RuntimeIdentity>& candidates
);

/// 按 `ip:port` 构造目标 (远程设备; `credential` 必填)
CliTarget makeRemoteTarget(std::string_view address, std::string_view credential);

/// 用本机 runtime 的发现表把设备 id (`cid`) 或显示名解成 `ip:port`
/// - 本机没有 runtime 时无法查设备, `error` 说明要先启动
/// - 设备不在列表里时 `error` 列出当前看到的设备
std::optional<CliTarget> resolveLanTarget(
    std::string_view registryDir,
    std::string_view deviceId,
    std::string_view credential,
    std::string&     error
);

/// 用一个本机 runtime 查一次局域网发现表 (`lan.devices`)
/// - 返回的 data 含 `devices` / `advertising` / `browseAvailable`
std::optional<utilxx_base::Json> queryLanDevices(std::string_view registryDir, std::string& error);

/// 执行一条命令 (`POST /cli`)
CliReply callCliCommand(
    const CliTarget&         target,
    std::string_view         cmd,
    utilxx_base::Json        args,
    std::string_view         sessionId,
    int                      timeoutSeconds,
    std::string_view         clientKind = {}
);

/// GET 一个 JSON 端点 (`/cli/ping`、`/cli/list`)
CliReply callCliGet(const CliTarget& target, std::string_view path, int timeoutSeconds);

/// 向任意对端要一份 `/info` (本进程身份; 对端不支持时 `status` 会是 404)
CliReply peerInfo(const CliTarget& target, int timeoutSeconds);

/// 向任意对端要一份 `/help` 纯文本 (`topic` 为空时是要目录)
/// - `body` 里放的是 `{"text":"..."}`, 与 JSON 应答统一成同一个结构
CliReply peerHelp(const CliTarget& target, std::string_view topic, int timeoutSeconds);

/// 转发一条深链接 (`POST /cli {"uri": …}`)
/// - 链接原样给目标 runtime, 由它的命令表解析与鉴权; 接收进程只负责选目标
/// - `wait` 为 false 时只取受理结果, 不陪一次长回答
CliReply forwardDeepLink(
    const CliTarget& target,
    std::string_view uri,
    bool             wait,
    int              timeoutSeconds
);

/// 跟随事件流 (`GET /cli/stream`); `onEvent` 返回 false 时结束
/// - `maxSeconds` <= 0 表示不限 (由 Ctrl-C 结束)
bool streamEvents(
    const CliTarget&                    target,
    std::string_view                    sessionId,
    std::string_view                    types,
    int64_t                             maxSeconds,
    const std::function<bool(std::string_view event, std::string_view data)>& onEvent
);

} // namespace client
} // namespace agentxx
