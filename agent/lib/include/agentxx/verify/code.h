#pragma once

#include <cstdint>
#include <string_view>

namespace agentxx::verify {

/// 受检模块的判定码（与 Lean 模型 `AgentxxVerify.Code` 同名同义）。
///
/// 各模块只返回判定码，不返回文案：日志与错误文本由调用方按自己的措辞写。
enum class Code : uint8_t {
    Ok = 0,
    /// 位置表已满，声明被拒
    Full,
    /// 位置空闲 / 代次不符 / 下标越界
    StaleToken,
    /// 当前阶段不接受该转移
    WrongPhase,
    /// 轮次代次不符（取消之后拿旧凭据来用）
    WrongEpoch,
    /// 步骤号不符
    StepMismatch,
    /// 还有未到终态的调用（见 `ToolModule::step_end` 的缺失列表）
    MissingCalls,
    /// 重复登记（同一个名字登记两次）
    Duplicate,
    /// 找不到对应的登记项
    Unknown,
    /// 凭据已失效（等待或定时器已经完成、过期或取消）
    Stale,
    /// 找不到对应的条目
    NoSuchItem,
    /// 没有做这件事的权限
    NotAllowed,
    /// 已被取消
    Canceled,
    /// 依赖图成环（排不出先后顺序）
    Cycle,
    /// 还有未归还的租约（清理未完成）
    NotDrained,
    /// 工具调用与结果的配对不完整（压缩切到了未配对的位置）
    PairingBroken,
};

/// 判定码的短名（日志与测试用；与 Lean 侧的 `codeName` 一致）
[[nodiscard]] inline std::string_view codeName(Code code) noexcept {
    switch (code) {
        case Code::Ok:
            return "ok";
        case Code::Full:
            return "full";
        case Code::StaleToken:
            return "staleToken";
        case Code::WrongPhase:
            return "wrongPhase";
        case Code::WrongEpoch:
            return "wrongEpoch";
        case Code::StepMismatch:
            return "stepMismatch";
        case Code::MissingCalls:
            return "missingCalls";
        case Code::Duplicate:
            return "duplicate";
        case Code::Unknown:
            return "unknown";
        case Code::Stale:
            return "stale";
        case Code::NoSuchItem:
            return "noSuchItem";
        case Code::NotAllowed:
            return "notAllowed";
        case Code::Canceled:
            return "canceled";
        case Code::Cycle:
            return "cycle";
        case Code::NotDrained:
            return "notDrained";
        case Code::PairingBroken:
            return "pairingBroken";
    }
    return "unknown";
}

} // namespace agentxx::verify
