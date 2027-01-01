/// 本文件是 FFI 导出面中除客户端界面以外的部分: 全部函数为 extern "C" + 纯 C
/// 参数/返回 (无 STL/异常出界), 内部统一交给 catchError 处理并转错误码; 每个
/// 函数可选的 AgentxxString* log 参数用于向调用方回传执行过程中的错误/日志详情
/// (嵌入方程序用后必须 agentxx_ffi_string_free 释放)。符号导出白名单见
/// lib/ffi_symbols.map。
///
/// 导出面只有四类:
/// - 内存 / 版本 / 错误码 (含两个本地同步查询: get_capabilities / drain_logs)
/// - 生命周期 (create / start / stop / destroy)
/// - 调用: 通用入口 (call / call_cancel) + 每个能力的具名函数 (结构体入参)
/// - 客户端插件界面 (agentxx_ffi_client_ui_*), 在同目录的 ffi_client_ui_api.cpp
///
/// 约定: 新增能力 = 具名导出函数 + 同名 op。具名函数是 op 的薄封装 (结构体 → op 参数
/// JSON → `FfiAgentRuntime::call`), 与通用入口走同一份实现, 两边的语义不会分叉。
/// 两块导出源共用的辅助 (出参清空、句柄检查、错误码转 log) 在 ffi_api_internal.h。
#include "ffi_api_internal.h"

#include "agentxx/agent/io/user_input_json.h"
#include "agentxx/plugin/client/client_ui_content.h"
#include "agentxx/version.h"
#include "ffi_ops.h"
#include "ffi_runtime.h"
#include "utilxx_base/json.h"

#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using agentxx::ffi::FfiAgentRuntime;
using agentxx::ffi::toSv;
using namespace agentxx::ffi::capi;

namespace {

/// 把 JSON 数组文本解析成附件列表 (具名 `input.send` 用)
/// - 附件本身是可变形状, 所以 C 面仍然给 JSON 文本; 校验随后交给 buildUserInput
/// - `return` 0 = 成功; 否则是错误码 (语法错误 = JSON, 不是数组 = 参数非法)
int32_t parseAttachments(
    std::string_view                              text,
    std::vector<agentxx::agent::MediaAttachment>& out,
    std::string&                                  err
) {
    utilxx_base::Json parsed{};
    try {
        parsed = utilxx_base::Json::parse(text);
    } catch (...) {
        err = "input.attachments_json 不是合法 JSON";
        return AGENTXX_FFI_ERROR_JSON;
    }
    if (!parsed.is_array()) {
        err = "input.attachments_json 必须是 JSON 数组";
        return AGENTXX_FFI_ERROR_INVALID;
    }
    for (const auto& item : parsed) {
        out.push_back(agentxx::agent::MediaAttachment::fromJson(item));
    }
    return AGENTXX_FFI_OK;
}

} // namespace

extern "C" {

// ---------------------------------------------------------------------------
// 内存 / 版本
// ---------------------------------------------------------------------------

void* AGENTXX_FFI_CALL agentxx_ffi_malloc(uint64_t size) {
    return malloc(static_cast<size_t>(size));
}

void AGENTXX_FFI_CALL agentxx_ffi_free(const void* ptr) {
    if (ptr != nullptr) {
        free(const_cast<void*>(ptr));
    }
}

void AGENTXX_FFI_CALL agentxx_ffi_string_free(AgentxxString* str) {
    if (str != nullptr && str->data != nullptr) {
        agentxx_ffi_free(str->data);
        str->data = nullptr;
        str->size = 0;
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_strdup_n(const AgentxxStringView* s, AgentxxString* out) {
    if (out == nullptr) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    out->data = nullptr;
    out->size = 0;
    // 空视图 (NULL / 长度为 0) 统一为空输出: 不分配单字节空串, 以免调用方
    // 把“有指针但 size=0”当成错误写法
    if (s == nullptr || s->data == nullptr || s->size == 0) {
        return AGENTXX_FFI_OK;
    }
    const uint64_t size = s->size;
    auto*          p    = static_cast<char*>(agentxx_ffi_malloc(size + 1));
    if (p == nullptr) {
        return AGENTXX_FFI_ERROR_OOM;
    }
    std::memcpy(p, s->data, static_cast<size_t>(size));
    p[size]   = '\0';
    out->data = p;
    out->size = size;
    return AGENTXX_FFI_OK;
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_api_version(void) {
    return AGENTXX_FFI_API_VERSION;
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_library_version(AgentxxStringView* out) {
    if (out == nullptr) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    out->data = agentxx::kVersion.data();
    out->size = static_cast<uint64_t>(agentxx::kVersion.size());
    return AGENTXX_FFI_OK;
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_strerror(int32_t code, AgentxxStringView* out) {
    if (out == nullptr) {
        return AGENTXX_FFI_ERROR_INVALID;
    }
    const char* str = nullptr;
    switch (code) {
        case AGENTXX_FFI_OK:
            str = "success";
            break;
        case AGENTXX_FFI_ERROR_INVALID:
            str = "invalid argument";
            break;
        case AGENTXX_FFI_ERROR_STATE:
            str = "invalid state";
            break;
        case AGENTXX_FFI_ERROR_JSON:
            str = "JSON parse failed";
            break;
        case AGENTXX_FFI_ERROR_CONFIG:
            str = "invalid configuration";
            break;
        case AGENTXX_FFI_ERROR_INIT:
            str = "agent init failed";
            break;
        case AGENTXX_FFI_ERROR_INTERRUPT:
            str = "interrupt id invalid/expired";
            break;
        case AGENTXX_FFI_ERROR_TIMEOUT:
            str = "call timeout";
            break;
        case AGENTXX_FFI_ERROR_OOM:
            str = "out of memory";
            break;
        case AGENTXX_FFI_ERROR_CANCELED:
            str = "call canceled";
            break;
        case AGENTXX_FFI_ERROR_REJECTED:
            str = "rejected by server";
            break;
        case AGENTXX_FFI_ERROR_INTERNAL:
            str = "internal error";
            break;
        default:
            str = "unknown error code";
            break;
    }
    out->data = str;
    out->size = static_cast<uint64_t>(std::strlen(str));
    return AGENTXX_FFI_OK;
}

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_get_capabilities(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (const int32_t rc = clearOut(out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    try {
        // 句柄为空与有句柄都给同一份清单 (都来自本库, 内容一致);
        // 单一来源在 ffi_ops.cpp 的 capabilitiesJson(), 新增 op / 能力标记只改那里
        (void)a;
        fillString(out, agentxx::ffi::capabilitiesJson());
        return AGENTXX_FFI_OK;
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

AgentxxFFIAgent* AGENTXX_FFI_CALL agentxx_ffi_create(
    const AgentxxStringView*   config_json,
    const AgentxxStringView*   model_json,
    const AgentxxFFICallbacks* cb,
    AgentxxString*             log
) {
    std::string err;
    try {
        if (!callbacksValid(cb, err)) {
            ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
            return nullptr;
        }
        // 失败只回 NULL: C 面没有错误码出口, 原因写在 log 里 (错误码只用于有返回值的调用)
        // 嵌入方程序不走 main, 界面定义在这里装一次（与自带客户端同一个安装点,
        // 重复调用等价）
        agentxx::plugin::installAgentxxUiDefinition();
        auto rt = FfiAgentRuntime::create(config_json, model_json, cb, err);
        if (!rt) {
            ffiFail(AGENTXX_FFI_ERROR_CONFIG, err, log);
            return nullptr;
        }
        auto* handle = new (std::nothrow) AgentxxFFIAgent();
        if (handle == nullptr) {
            err = "out of memory";
            ffiFail(AGENTXX_FFI_ERROR_OOM, err, log);
            return nullptr;
        }
        handle->impl = std::move(rt);
        ffiOk(log);
        return handle;
    } catch (...) {
        ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
        return nullptr;
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_start(AgentxxFFIAgent* a, AgentxxString* log) {
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    try {
        const int rc = a->impl->start(err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_stop(AgentxxFFIAgent* a, AgentxxString* log) {
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    try {
        const int rc = a->impl->stop(err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_destroy(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a == nullptr) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "null handle", log);
    }
    int         rc = AGENTXX_FFI_OK;
    std::string err;
    try {
        if (a->impl) {
            rc = a->impl->destroy(err);
            if (rc != AGENTXX_FFI_OK) {
                // 状态不允许: 不释放句柄 (调用方还要用, 先 stop 再等 EVENT_STOPPED)
                return ffiFinish(rc, err, log);
            }
        }
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
    delete a; // 释放句柄 (impl 引用计数随之递减)
    return ffiOk(log);
}

// ---------------------------------------------------------------------------
// 调用 (提交 + 应答)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL agentxx_ffi_call(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* request_json,
    uint64_t*                out_request_id,
    AgentxxString*           log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (request_json == nullptr || request_json->data == nullptr || request_json->size == 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "null or empty request_json", log);
    }
    std::string err;
    try {
        const int rc = a->impl->call(toSv(request_json), out_request_id, err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_call_cancel(AgentxxFFIAgent* a, uint64_t request_id, AgentxxString* log) {
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    try {
        const int rc = a->impl->callCancel(request_id, err);
        if (rc == AGENTXX_FFI_OK) {
            // 正常取消时 err 为空; 幂等命中 (已完成) 时带一条说明
            return err.empty() ? ffiOk(log) : ffiOkWithInfo(err, log);
        }
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 具名入口 (每个能力一个符号; 内部拼成 op 请求后走与 agentxx_ffi_call 同一条路径)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL agentxx_ffi_cli_exec(
    AgentxxFFIAgent*           a,
    const AgentxxFFICliRequest* request,
    uint64_t*                  out_request_id,
    AgentxxString*             log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    const auto cmd = svText(request->cmd);
    if (cmd.empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "cli.cmd 不能为空", log);
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    const auto        argsText = svText(request->args_json);
    if (!argsText.empty()) {
        try {
            args = utilxx_base::Json::parse(argsText);
        } catch (...) {
            return ffiFail(AGENTXX_FFI_ERROR_JSON, "cli.args_json 不是合法 JSON", log);
        }
        if (!args.is_object()) {
            return ffiFail(AGENTXX_FFI_ERROR_INVALID, "cli.args_json 必须是 JSON 对象", log);
        }
    }
    auto sessionId = svText(request->session_id);
    // 命令参数本身就是外层 `args` 里的一个对象 (见 opCliExec); 会话 id 在同一层。
    // 命令参数是一段由命令自己定义形状的 JSON, 因此这里仍要构一次对象;
    // 但不再 dump 成信封文本重新 parse (与 agentxx_ffi_call 的区别就在这里)
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["cmd"]             = cmd;
    opArgs["args"]            = std::move(args);
    if (!sessionId.empty()) {
        opArgs["sessionId"] = std::move(sessionId);
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    try {
        const int rc = a->impl->submitArgs(
            "cli.exec",
            std::move(opArgs),
            request->timeout_ms,
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_input_send(
    AgentxxFFIAgent*           a,
    const AgentxxFFIInputSend* request,
    uint64_t*                  out_request_id,
    AgentxxString*             log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    // 附件是可变形状, C 面给 JSON 数组文本 (唯一还要解析的部分)
    std::vector<agentxx::agent::MediaAttachment> attachments;
    const auto attachmentsText = svText(request->attachments_json);
    if (!attachmentsText.empty()) {
        const int32_t rc = parseAttachments(attachmentsText, attachments, err);
        if (rc != AGENTXX_FFI_OK) {
            return ffiFail(rc, err, log);
        }
    }
    // 字段直接组装成 wire 输入, 不经过任何 JSON
    auto input = agentxx::agent::buildUserInput(
        svText(request->text),
        svText(request->model),
        svText(request->delivery),
        std::move(attachments)
    );
    if (!input.has_value()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, input.error().message, log);
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    try {
        auto body = [msg = std::move(*input)](agentxx::ffi::CallContext& ctx, std::string&) mutable {
            return agentxx::ffi::emitUserInput(ctx, std::move(msg));
        };
        const int rc = a->impl->submitBody(
            "input.send",
            request->timeout_ms,
            out_request_id,
            err,
            std::move(body)
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_host_tool_respond(
    AgentxxFFIAgent*                a,
    const AgentxxFFIHostToolResult* request,
    uint64_t*                       out_request_id,
    AgentxxString*                  log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    if (request->call_id == 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "hosttool.call_id 不能为 0", log);
    }
    const bool ok = request->ok != 0;
    // 结果文本里的 JSON 能解析时: 字符串取原文, 对象/数组转紧凑 JSON (与 op 一致);
    // 解析不了就当纯文本 —— 整个过程不构 JSON 对象
    std::string resultText;
    if (ok) {
        const auto raw = svText(request->result_json);
        if (!raw.empty()) {
            utilxx_base::Json parsed{};
            try {
                parsed = utilxx_base::Json::parse(raw);
                resultText = parsed.is_string() ? parsed.get<std::string>() : parsed.dump();
            } catch (...) {
                resultText = raw;
            }
        }
    }
    auto errorText = ok ? std::string{} : svText(request->error);
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    try {
        auto body = [callId       = request->call_id,
                     okFlag       = ok,
                     result       = std::move(resultText),
                     error        = std::move(errorText)](
                        agentxx::ffi::CallContext& ctx,
                        std::string&
                    ) mutable {
            return agentxx::ffi::emitHostToolResult(
                ctx,
                callId,
                okFlag,
                std::move(result),
                std::move(error)
            );
        };
        const int rc = a->impl->submitBody(
            "hosttool.respond",
            request->timeout_ms,
            out_request_id,
            err,
            std::move(body)
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 本地同步
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_drain_logs(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (const int32_t rc = beginOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string res;
    try {
        res = a->impl->drainLogs();
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
    fillString(out, res);
    return ffiOk(log);
}

} // extern "C"
