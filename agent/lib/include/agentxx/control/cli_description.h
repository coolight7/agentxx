/// `/cli` 与 `/cli/list`: 这个进程能执行什么、怎么调
///
/// 两个路径返回同一份内容。调用方拿到它就能拼出请求 (`requests`), 并按 `errorCodes`
/// 判断失败原因, 不必先读文档。命令清单与 `/help?topic=commands` 来自同一张命令表。
#pragma once

#include "agentxx/control/command_registry.h"
#include "agentxx/control/constants.h"
#include "utilxx_base/json.h"
#include <string>

namespace agentxx {
namespace control {

/// 自描述的数据来源 (测试可以直接构造)
struct CliDescriptionInputs {
    std::string app             = std::string{kAppName};
    std::string appVersion;
    std::string runtimeId;
    int         controlProtocol = kControlProtocolVersion;
    /// 进程是否已经可以执行命令 (`/cli/ping` 的 `ready` 是同一份判断)
    bool ready = true;
    int  port  = 0;
};

/// 组装自描述 JSON
utilxx_base::Json buildCliDescription(
    const CliDescriptionInputs& inputs,
    const CommandRegistry&      commands
);

} // namespace control
} // namespace agentxx
