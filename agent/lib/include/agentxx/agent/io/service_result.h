/// 直接服务调用的结果
///
/// 控制面命令直接调用 host 端点 / 根端点 / 会话运行时上的服务方法时用它, 不经过
/// 连接与线协议。字段含义与 `WireReply` 一致: `reason` 取 `WireReplyReason` 的
/// 常量, `error` 是给人看的说明, `data` 按操作约定的 JSON。
#pragma once

#include "utilxx_base/json.h"
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace agent {

/// 一次直接服务调用的结果
struct ServiceResult {
    bool              ok = true;
    std::string       reason;
    std::string       error;
    utilxx_base::Json data;

    static ServiceResult success(utilxx_base::Json data = {}) {
        ServiceResult result;
        result.ok   = true;
        result.data = std::move(data);
        return result;
    }

    static ServiceResult failure(
        std::string_view  reason,
        std::string       error,
        utilxx_base::Json data = {}
    ) {
        ServiceResult result;
        result.ok     = false;
        result.reason = std::string{reason};
        result.error  = std::move(error);
        result.data   = std::move(data);
        return result;
    }
};

} // namespace agent
} // namespace agentxx
