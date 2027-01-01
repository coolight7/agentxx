/// C API 导出函数的内部辅助 (ffi_api.cpp 与 ffi_client_ui_api.cpp 共用)
///
/// 不对外发布: 只在库内使用, 不进 ffi_symbols.map; 全部是 inline, 两块导出源共用同一份,
/// 错误文案与出参约定不会两边各写一遍。
#pragma once

#include "agentxx/ffi_api.h"
#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace ffi {
class FfiAgentRuntime;
} // namespace ffi
} // namespace agentxx

/// C 句柄实体: 持有运行时 (shared_ptr; 协程/回调经 shared_from_this 保活)。
/// 头文件只有 typedef 前置声明, 定义在这里 (两块导出源共用同一个类型)
struct AgentxxFFIAgent {
    std::shared_ptr<agentxx::ffi::FfiAgentRuntime> impl;
};

namespace agentxx {
namespace ffi {
namespace capi {

/// 捕获当前异常为可读文本 (仅供 C 边界保护)
inline std::string cxxErrText() {
    try {
        throw;
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown exception";
    }
}

/// 把借用的字符串视图拷成 std::string (空视图 = 空串)
/// - 用 C++ 链接: 返回 std::string 不适合走 C 链接
inline std::string svText(const AgentxxStringView& sv) {
    if (sv.data == nullptr || sv.size == 0) {
        return {};
    }
    return std::string{sv.data, static_cast<size_t>(sv.size)};
}

/// 填充输出 AgentxxString (跨 CRT 堆分配)
inline void fillString(AgentxxString* out, std::string_view s) {
    if (out == nullptr) {
        return;
    }
    out->data = nullptr;
    out->size = 0;
    if (s.empty()) {
        return;
    }
    AgentxxStringView sv{s.data(), static_cast<uint64_t>(s.size())};
    agentxx_ffi_strdup_n(&sv, out);
}

/// 失败: 填 log (如有) 并返回错误码
inline int32_t ffiFail(int32_t code, const std::string& detail, AgentxxString* log) {
    if (log != nullptr) {
        fillString(log, detail);
    }
    return code;
}

/// 成功: log 置空, 返回 0
inline int32_t ffiOk(AgentxxString* log) {
    if (log != nullptr) {
        log->data = nullptr;
        log->size = 0;
    }
    return AGENTXX_FFI_OK;
}

/// 按 rc/err 填 log 并返回 rc (非 0 且 err 为空时标注内部错误)
inline int32_t ffiFinish(int32_t rc, const std::string& err, AgentxxString* log) {
    if (log == nullptr) {
        return rc;
    }
    if (rc == 0) {
        log->data = nullptr;
        log->size = 0;
    } else {
        fillString(log, err.empty() ? "internal error (no detail)" : err);
    }
    return rc;
}

/// 成功但带一条说明 (如 call_cancel 命中"已完成"时的幂等提示)
inline int32_t ffiOkWithInfo(const std::string& info, AgentxxString* log) {
    if (log != nullptr) {
        fillString(log, info);
    }
    return AGENTXX_FFI_OK;
}

/// 校验回调结构体: struct_size 必须够大 (允许更大, 后续版本扩展字段)
inline bool callbacksValid(const AgentxxFFICallbacks* cb, std::string& err) {
    if (cb == nullptr) {
        return true; // headless
    }
    if (cb->struct_size < sizeof(AgentxxFFICallbacks)) {
        err = "callbacks.struct_size 必须 >= sizeof(AgentxxFFICallbacks)";
        return false;
    }
    if (cb->reserved != 0) {
        err = "callbacks.reserved 必须为 0";
        return false;
    }
    return true;
}

/// 校验带 struct_size 的入参结构体 (允许更大: 后续版本追加字段)
template<typename T>
inline bool inputStructValid(const T* value, std::string& err) {
    if (value == nullptr) {
        err = "null struct pointer";
        return false;
    }
    if (value->struct_size < sizeof(T)) {
        err = "struct_size 太小: 必须 >= sizeof(结构体)";
        return false;
    }
    return true;
}

/// 句柄检查 (空指针 / 已销毁回 ERR_INVALID)
inline int32_t checkHandle(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "null handle", log);
    }
    return AGENTXX_FFI_OK;
}

/// 检查 out 非空并清空 (不检查句柄: 句柄校验位置随各导出函数自己的校验顺序)
/// - 返回 0 = 可以继续; 非 0 = 已写好 log, 调用方直接返回
inline int32_t clearOut(AgentxxString* out, AgentxxString* log) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    return AGENTXX_FFI_OK;
}

/// 出参式导出函数的统一开头: 清空 out 再检查句柄
/// - 返回 0 = 可以继续; 非 0 = 已写好 log, 调用方直接返回
inline int32_t beginOutCall(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (const int32_t rc = clearOut(out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    return checkHandle(a, log);
}

/// 提交式导出函数的统一开头: 清空 out_request_id
/// - 返回 0 = 可以继续; 非 0 = 已写好 log, 调用方直接返回
inline int32_t beginRequestCall(uint64_t* outReqId, AgentxxString* log) {
    if (outReqId == nullptr) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "null out_request_id", log);
    }
    *outReqId = 0;
    return AGENTXX_FFI_OK;
}

} // namespace capi
} // namespace ffi
} // namespace agentxx
