/// 中断询问的功能埋点: `agentxx.agent.interrupt`
///
/// 权限询问与普通中断询问在授权策略为 `ask` 时走这一条处理链: 请求不带询问种类
/// 字段, 权限询问的字段与中断询问的字段并存, 实现按自己看到的字段决定要不要接手。
/// 实现给出 `allow` / `deny` 就按它作答; 返回空串、`null`、非法回答或没有实现给出
/// 决定时, 交给下一个实现; 链上没人决定再由界面应答。
#pragma once

#include "agentxx/feature/feature.h"
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace feature {

class Registry;

/// 询问请求 (`agentxx.agent.interrupt`)
///
/// 公共字段 (`sessionId` / `agentName`) 与两类询问的字段都可能出现: 权限询问填
/// `toolName` / `category` / `target` / `targets` / `argumentsJson`, 中断询问填 `interruptNode` /
/// `interruptValue` / `handleName` / `interruptArgsJson` / `resultId`; 序列化时
/// 只写非空字段 (回调看哪些字段在就知道是哪类询问)。
struct InterruptRequest {
    /// 询问所属会话
    std::string sessionId;
    /// 发起询问的 agent 名
    std::string agentName;

    // ---- 权限询问的字段 (来自 RequestPermission) ----
    std::string toolName;
    std::string category;
    /// 受权限约束的单个目标 (批量询问时为空, 看 `targets`)
    std::string target;
    std::string argumentsJson;
    /// 批量询问的目标 (把多个目标合并成一次权限询问时填写)
    std::vector<std::string> targets;

    // ---- 中断询问的字段 (来自 RequestInterrupt) ----
    std::string interruptNode;
    std::string interruptValue;
    std::string handleName;
    std::string interruptArgsJson;
    std::string resultId;
};

/// 询问的回答: `decision` 取 `allow` 或 `deny`, `reason` 给日志与排查看
struct InterruptValue {
    /// `allow` / `deny`
    std::string decision;
    std::string reason;
};

template<>
struct Codec<InterruptRequest> {
    static std::string                     toJson(const InterruptRequest& req);
    static std::optional<InterruptRequest> fromJson(std::string_view text);
};

template<>
struct Codec<InterruptValue> {
    static std::string                   toJson(const InterruptValue& value);
    static std::optional<InterruptValue> fromJson(std::string_view text);
};

/// 声明中断询问处理链的点并返回指针 (同一注册表重复调用 = 无害重声明)
///
/// - 对插件开放 (`pluginFace = true`): 插件用 `providePointAsync` 在
///   `agentxx.agent.interrupt` 上登记实现行
/// - 不缓存值 (`CacheMode::None`): 每次询问都重新问一遍处理链
/// - 点级实现超时不设 (`implTimeoutMs = 0`): 默认不限时; 本地实现可以自己报
///   `defaultTimeoutMs`, 到点按"没意见"继续下一个实现
ProvidePoint<InterruptRequest, InterruptValue>* registerInterruptPoint(Registry& registry);

} // namespace feature
} // namespace agentxx
