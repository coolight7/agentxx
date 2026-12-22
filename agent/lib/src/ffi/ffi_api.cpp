/// 本文件是唯一允许跨语言 (FFI) 调用的导出面: 全部函数为 extern "C" + 纯 C
/// 参数/返回 (无 STL/异常出界), 内部统一交给 catchError 处理并转错误码; 每个
/// 函数可选的 AgentxxString* log 参数用于向调用方回传执行过程中的错误/日志详情
/// (嵌入方程序用后必须 agentxx_ffi_string_free 释放)。符号导出白名单见
/// lib/ffi_symbols.map。
///
/// 导出面只有四类:
/// - 内存 / 版本 / 错误码 (含两个本地同步查询: get_capabilities / drain_logs)
/// - 生命周期 (create / start / stop / destroy)
/// - 调用: 通用入口 (call / call_cancel) + 每个能力的具名函数 (结构体入参)
/// - 客户端插件界面 (agentxx_ffi_client_ui_*)
///
/// 约定: 新增能力 = 具名导出函数 + 同名 op。具名函数是 op 的薄封装 (结构体 → op 参数
/// JSON → `FfiAgentRuntime::call`), 与通用入口走同一份实现, 两边的语义不会分叉。
#include "agentxx/ffi_api.h"
#include "agentxx/agent/io/user_input_json.h"
#include "agentxx/plugin/client/client_ui_content.h"
#include "agentxx/version.h"
#include "ffi_client_plugin.h"
#include "ffi_ops.h"
#include "ffi_runtime.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using agentxx::ffi::FfiAgentRuntime;
using agentxx::ffi::toSv;

namespace {

/// 捕获当前异常为可读文本 (仅供 C 边界保护)
std::string cxxErrText() {
    try {
        throw;
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown exception";
    }
}

/// 填充输出 AgentxxString (跨 CRT 堆分配)
void fillString(AgentxxString* out, std::string_view s) {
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
int32_t ffiFail(int32_t code, const std::string& detail, AgentxxString* log) {
    if (log != nullptr) {
        fillString(log, detail);
    }
    return code;
}

/// 成功: log 置空, 返回 0
int32_t ffiOk(AgentxxString* log) {
    if (log != nullptr) {
        log->data = nullptr;
        log->size = 0;
    }
    return AGENTXX_FFI_OK;
}

/// 按 rc/err 填 log 并返回 rc (非 0 且 err 为空时标注内部错误)
int32_t ffiFinish(int32_t rc, const std::string& err, AgentxxString* log) {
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
int32_t ffiOkWithInfo(const std::string& info, AgentxxString* log) {
    if (log != nullptr) {
        fillString(log, info);
    }
    return AGENTXX_FFI_OK;
}

/// 校验回调结构体: struct_size 必须够大 (允许更大, 后续版本扩展字段)
bool callbacksValid(const AgentxxFFICallbacks* cb, std::string& err) {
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
bool inputStructValid(const T* value, std::string& err) {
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

} // namespace

// C 句柄实体: 持有运行时 (shared_ptr; 协程/回调经 shared_from_this 保活)。
// 头文件仅有 typedef struct AgentxxFFIAgent AgentxxFFIAgent 前置声明, 此处补充完整定义
// (必须在全局命名空间, 与头文件 typedef 引用同一类型)。
struct AgentxxFFIAgent {
    std::shared_ptr<FfiAgentRuntime> impl;
};

namespace {
extern "C++" {

/// 把借用的字符串视图拷成 std::string (空视图 = 空串)
/// - 用 C++ 链接: 返回 std::string 不适合走 C 链接
std::string svText(const AgentxxStringView& sv) {
    if (sv.data == nullptr || sv.size == 0) {
        return {};
    }
    return std::string{sv.data, static_cast<size_t>(sv.size)};
}

/// 把 JSON 数组文本解析成附件列表 (具名 `input.send` 用)
/// - 附件本身是可变形状, 所以 C 面仍然给 JSON 文本; 校验随后交给 buildUserInput
/// - `return` 0 = 成功; 否则是错误码 (语法错误 = JSON, 不是数组 = 参数非法)
int32_t parseAttachments(
    std::string_view                          text,
    std::vector<agentxx::agent::MediaAttachment>& out,
    std::string&                              err
) {
    utilxx_base::Json parsed{};
    try {
        parsed = utilxx_base::Json::parse(text);
    } catch (...) {
        err = "input.attachments_json 不是合法 JSON";
        return AGENTXX_FFI_ERR_JSON;
    }
    if (!parsed.is_array()) {
        err = "input.attachments_json 必须是 JSON 数组";
        return AGENTXX_FFI_ERR_INVALID;
    }
    for (const auto& item : parsed) {
        out.push_back(agentxx::agent::MediaAttachment::fromJson(item));
    }
    return AGENTXX_FFI_OK;
}

} // extern "C++"
} // namespace

namespace {

/// 客户端插件界面门面 (空 = 未启用客户端插件 / 还没建出来; 调用方按"空结果"处理)
std::shared_ptr<agentxx::ffi::FfiClientPluginService> clientUiService(AgentxxFFIAgent* a) {
    if (a == nullptr || !a->impl) {
        return nullptr;
    }
    return a->impl->clientPlugins();
}

/// 句柄是否还能服务客户端界面调用 (停止后一律 ERR_STATE)
bool clientUiUsable(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a->impl->state() == FfiAgentRuntime::State::Stopped) {
        ffiFail(AGENTXX_FFI_ERR_STATE, "句柄已停止, 不再接受客户端界面调用", log);
        return false;
    }
    return true;
}

/// 连接状态取值 (空 = 未上报, 按 connecting 处理)
bool connStateValid(std::string_view state) {
    return state.empty() || state == "connecting" || state == "ready" || state == "reconnecting"
           || state == "stopped";
}

/// 客户端界面入参错误码 → 给调用方看的说明
/// - action / command 两个入口的 JSON 入参校验只有这两种结果
const char* uiActionArgError(int32_t code) {
    if (code == AGENTXX_FFI_ERR_JSON) {
        return "args_json / value_json 不是合法 JSON";
    }
    return "args_json 必须是 JSON 对象";
}

/// 派发类操作 (动作 / 命令 / 快捷键) 的结果 JSON
/// - `handled` 与 `accepted` 同义 (旧字段保留, 都是"已交给插件执行线程")
/// - `pending`: 投递后还没执行完 (accepted 为 true 时恒为 true)
/// - `plugin`: 命中的插件名 (没命中为空); `reason`: 没受理的原因 (已受理为空)
std::string dispatchResultJson(const agentxx::ffi::FfiClientPluginService::DispatchResult& result) {
    utilxx_base::Json j = {
        {"handled",  result.accepted},
        {"accepted", result.accepted},
        {"pending",  result.pending},
        {"plugin",   result.plugin},
        {"reason",   result.reason},
    };
    return j.dump();
}

/// JSON 文本 → 对象 (空文本给空对象)
/// - `return` 0 成功; AGENTXX_FFI_ERR_JSON 语法错; AGENTXX_FFI_ERR_INVALID 不是对象
int32_t parseObjectText(
    std::string_view   text,
    std::string_view   what,
    utilxx_base::Json& out,
    std::string&       err
) {
    out = utilxx_base::Json::object();
    if (text.empty()) {
        return AGENTXX_FFI_OK;
    }
    try {
        utilxx_base::Json parsed = utilxx_base::Json::parse(text);
        if (!parsed.is_object()) {
            err = std::string{what} + " 必须是 JSON 对象";
            return AGENTXX_FFI_ERR_INVALID;
        }
        out = std::move(parsed);
    } catch (...) {
        err = std::string{what} + " 不是合法 JSON";
        return AGENTXX_FFI_ERR_JSON;
    }
    return AGENTXX_FFI_OK;
}

/// JSON 文本 → 字符串数组 (空文本给空数组)
/// - `return` 同 [parseObjectText]; 元素不是字符串回 AGENTXX_FFI_ERR_INVALID
int32_t parseStringArrayText(
    std::string_view         text,
    std::string_view         what,
    std::vector<std::string>& out,
    std::string&             err
) {
    out.clear();
    if (text.empty()) {
        return AGENTXX_FFI_OK;
    }
    try {
        utilxx_base::Json parsed = utilxx_base::Json::parse(text);
        if (!parsed.is_array()) {
            err = std::string{what} + " 必须是 JSON 字符串数组";
            return AGENTXX_FFI_ERR_INVALID;
        }
        for (const auto& item : parsed) {
            if (!item.is_string()) {
                err = std::string{what} + " 的元素必须是字符串";
                return AGENTXX_FFI_ERR_INVALID;
            }
            out.push_back(item.get<std::string>());
        }
    } catch (...) {
        err = std::string{what} + " 不是合法 JSON";
        return AGENTXX_FFI_ERR_JSON;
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
        return AGENTXX_FFI_ERR_INVALID;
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
        return AGENTXX_FFI_ERR_OOM;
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
        return AGENTXX_FFI_ERR_INVALID;
    }
    out->data = agentxx::kVersion.data();
    out->size = static_cast<uint64_t>(agentxx::kVersion.size());
    return AGENTXX_FFI_OK;
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_strerror(int32_t code, AgentxxStringView* out) {
    if (out == nullptr) {
        return AGENTXX_FFI_ERR_INVALID;
    }
    const char* str = nullptr;
    switch (code) {
        case AGENTXX_FFI_OK:
            str = "success";
            break;
        case AGENTXX_FFI_ERR_INVALID:
            str = "invalid argument";
            break;
        case AGENTXX_FFI_ERR_STATE:
            str = "invalid state";
            break;
        case AGENTXX_FFI_ERR_JSON:
            str = "JSON parse failed";
            break;
        case AGENTXX_FFI_ERR_CONFIG:
            str = "invalid configuration";
            break;
        case AGENTXX_FFI_ERR_INIT:
            str = "agent init failed";
            break;
        case AGENTXX_FFI_ERR_INTERRUPT:
            str = "interrupt id invalid/expired";
            break;
        case AGENTXX_FFI_ERR_TIMEOUT:
            str = "call timeout";
            break;
        case AGENTXX_FFI_ERR_OOM:
            str = "out of memory";
            break;
        case AGENTXX_FFI_ERR_CANCELED:
            str = "call canceled";
            break;
        case AGENTXX_FFI_ERR_REJECTED:
            str = "rejected by server";
            break;
        case AGENTXX_FFI_ERR_INTERNAL:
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
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    try {
        // 句柄为空与有句柄都给同一份清单 (都来自本库, 内容一致);
        // 单一来源在 ffi_ops.cpp 的 capabilitiesJson(), 新增 op / 能力标记只改那里
        (void)a;
        fillString(out, agentxx::ffi::capabilitiesJson());
        return AGENTXX_FFI_OK;
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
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
            ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
            return nullptr;
        }
        // 失败只回 NULL: C 面没有错误码出口, 原因写在 log 里 (错误码只用于有返回值的调用)
        // 嵌入方程序不走 main, 界面定义在这里装一次（与自带客户端同一个安装点,
        // 重复调用等价）
        agentxx::plugin::installAgentxxUiDefinition();
        auto rt = FfiAgentRuntime::create(config_json, model_json, cb, err);
        if (!rt) {
            ffiFail(AGENTXX_FFI_ERR_CONFIG, err, log);
            return nullptr;
        }
        auto* handle = new (std::nothrow) AgentxxFFIAgent();
        if (handle == nullptr) {
            err = "out of memory";
            ffiFail(AGENTXX_FFI_ERR_OOM, err, log);
            return nullptr;
        }
        handle->impl = std::move(rt);
        ffiOk(log);
        return handle;
    } catch (...) {
        ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
        return nullptr;
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_start(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    try {
        const int rc = a->impl->start(err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_stop(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    try {
        const int rc = a->impl->stop(err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_destroy(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    int         rc = AGENTXX_FFI_OK;
    std::string err;
    try {
        if (a->impl) {
            rc = a->impl->destroy(err);
            if (rc != AGENTXX_FFI_OK) {
                // 状态不允许: 不释放句柄 (调用方还要用, 先 stop 再等 EVT_STOPPED)
                return ffiFinish(rc, err, log);
            }
        }
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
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
    uint64_t*                out_req_id,
    AgentxxString*           log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (request_json == nullptr || request_json->data == nullptr || request_json->size == 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null or empty request_json", log);
    }
    std::string err;
    try {
        const int rc = a->impl->call(toSv(request_json), out_req_id, err);
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_call_cancel(AgentxxFFIAgent* a, uint64_t req_id, AgentxxString* log) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    try {
        const int rc = a->impl->callCancel(req_id, err);
        if (rc == AGENTXX_FFI_OK) {
            // 正常取消时 err 为空; 幂等命中 (已完成) 时带一条说明
            return err.empty() ? ffiOk(log) : ffiOkWithInfo(err, log);
        }
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 具名入口 (每个能力一个符号; 内部拼成 op 请求后走与 agentxx_ffi_call 同一条路径)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL agentxx_ffi_cli_exec(
    AgentxxFFIAgent*           a,
    const AgentxxFFICliRequest* request,
    uint64_t*                  out_req_id,
    AgentxxString*             log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    const auto cmd = svText(request->cmd);
    if (cmd.empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "cli.cmd 不能为空", log);
    }
    utilxx_base::Json args = utilxx_base::Json::object();
    const auto        argsText = svText(request->args_json);
    if (!argsText.empty()) {
        try {
            args = utilxx_base::Json::parse(argsText);
        } catch (...) {
            return ffiFail(AGENTXX_FFI_ERR_JSON, "cli.args_json 不是合法 JSON", log);
        }
        if (!args.is_object()) {
            return ffiFail(AGENTXX_FFI_ERR_INVALID, "cli.args_json 必须是 JSON 对象", log);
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
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    try {
        const int rc = a->impl->submitArgs(
            "cli.exec",
            std::move(opArgs),
            request->timeout_ms,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_input_send(
    AgentxxFFIAgent*           a,
    const AgentxxFFIInputSend* request,
    uint64_t*                  out_req_id,
    AgentxxString*             log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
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
        return ffiFail(AGENTXX_FFI_ERR_INVALID, input.error().message, log);
    }
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    try {
        auto body = [msg = std::move(*input)](agentxx::ffi::CallContext& ctx, std::string&) mutable {
            return agentxx::ffi::emitUserInput(ctx, std::move(msg));
        };
        const int rc = a->impl->submitBody(
            "input.send",
            request->timeout_ms,
            out_req_id,
            err,
            std::move(body)
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_host_tool_respond(
    AgentxxFFIAgent*                a,
    const AgentxxFFIHostToolResult* request,
    uint64_t*                       out_req_id,
    AgentxxString*                  log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    if (request->call_id == 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "hosttool.call_id 不能为 0", log);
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
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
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
            out_req_id,
            err,
            std::move(body)
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 本地同步
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_drain_logs(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string res;
    try {
        res = a->impl->drainLogs();
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
    fillString(out, res);
    return ffiOk(log);
}

// ---------------------------------------------------------------------------
// 客户端插件界面 (说明见 ffi_api.h 末尾那一组)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_client_ui_snapshot(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    try {
        auto service = clientUiService(a);
        fillString(
            out,
            service ? service->snapshotJson()
                    : std::string{"{\"enabled\":false,\"state\":\"disabled\",\"loaded\":false,"}
                          + std::string{"\"error\":\"\"}"}
        );
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_content(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    // 空 id 是调用方拼错了: 不能当“找不到内容”回, 否则错误的 id 会被当成正常空结果
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "id 不能为空", log);
    }
    try {
        auto service = clientUiService(a);
        fillString(
            out,
            service ? service->contentJson(toSv(id)) : std::string{"{\"found\":false}"}
        );
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_request(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    uint8_t                  force,
    AgentxxString*           out,
    AgentxxString*           log
) {
    // force 预留: 库内按内容去重, 正在生成时再催不会重复执行
    (void)force;
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "id 不能为空", log);
    }
    try {
        auto       service  = clientUiService(a);
        const bool accepted = service && service->requestContent(toSv(id));
        fillString(
            out,
            accepted ? std::string{"{\"accepted\":true}"} : std::string{"{\"accepted\":false}"}
        );
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_action(
    AgentxxFFIAgent*             a,
    const AgentxxClientUiAction* action,
    AgentxxString*               out,
    AgentxxString*               log
) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    if (!inputStructValid(action, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    if (action->kind != AGENTXX_CLIENT_UI_ACTION_CALL
        && action->kind != AGENTXX_CLIENT_UI_ACTION_ROUTE
        && action->kind != AGENTXX_CLIENT_UI_ACTION_NONE) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "action.kind 取值非法", log);
    }
    // NONE 本来就没有动作名; CALL / ROUTE 必须给
    if (action->kind != AGENTXX_CLIENT_UI_ACTION_NONE && toSv(&action->name).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "action.name 不能为空", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    try {
        auto        service = clientUiService(a);
        agentxx::ffi::FfiClientPluginService::DispatchResult result;
        if (service) {
            const int32_t rc = service->dispatchAction(*action, result);
            if (rc != AGENTXX_FFI_OK) {
                return ffiFail(rc, uiActionArgError(rc), log);
            }
        } else {
            result.reason = "disabled"; // 运行时还没起来或没启用客户端插件
        }
        fillString(out, dispatchResultJson(result));
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_command(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* name,
    const AgentxxStringView* args_json,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    if (toSv(name).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "name 不能为空", log);
    }
    try {
        auto                                           service = clientUiService(a);
        agentxx::ffi::FfiClientPluginService::DispatchResult result;
        if (service) {
            const int32_t rc = service->invokeCommand(toSv(name), toSv(args_json), result);
            if (rc != AGENTXX_FFI_OK) {
                return ffiFail(rc, uiActionArgError(rc), log);
            }
        } else {
            result.reason = "disabled";
        }
        fillString(out, dispatchResultJson(result));
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_keybind(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* keys,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    if (toSv(keys).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "keys 不能为空", log);
    }
    try {
        auto                                           service = clientUiService(a);
        agentxx::ffi::FfiClientPluginService::DispatchResult result;
        if (service) {
            service->dispatchKeybind(toSv(keys), result);
        } else {
            result.reason = "disabled";
        }
        fillString(out, dispatchResultJson(result));
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_tool_row(
    AgentxxFFIAgent*                     a,
    const AgentxxClientUiToolRowRequest* request,
    AgentxxString*                       out,
    AgentxxString*                       log
) {
    if (out == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out pointer", log);
    }
    out->data = nullptr;
    out->size = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    if (toSv(&request->tool_call_id).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "request.tool_call_id 不能为空", log);
    }
    if (request->part != AGENTXX_CLIENT_UI_TOOL_SUMMARY
        && request->part != AGENTXX_CLIENT_UI_TOOL_BODY) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "request.part 取值非法", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    try {
        auto service = clientUiService(a);
        fillString(
            out,
            service ? service->toolRowJson(*request)
                    : std::string{"{\"matched\":false,\"pending\":false}"}
        );
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_region(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    int32_t                  width,
    int32_t                  height,
    uint8_t                  visible,
    AgentxxString*           log
) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "id 不能为空", log);
    }
    if (width < 0 || height < 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "width / height 不能为负", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    try {
        if (auto service = clientUiService(a)) {
            service->reportRegion(toSv(id), width, height, visible != 0);
        }
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_client_state(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* conn_state,
    const AgentxxStringView* startup_progress,
    AgentxxString*           log
) {
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERR_STATE;
    }
    if (!connStateValid(toSv(conn_state))) {
        return ffiFail(
            AGENTXX_FFI_ERR_INVALID,
            "conn_state 只能是 connecting / ready / reconnecting / stopped (可空)",
            log
        );
    }
    try {
        if (auto service = clientUiService(a)) {
            service->reportClientState(toSv(conn_state), toSv(startup_progress));
        }
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 按插槽的内容通道 (具名导出 = client_ui.* 同名 op 的薄封装)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_activate(
    AgentxxFFIAgent*               a,
    const AgentxxClientUiActivate* request,
    uint64_t*                      out_req_id,
    AgentxxString*                 log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    const auto slot = svText(request->slot);
    if (slot.empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "activate.slot 不能为空", log);
    }
    if (request->parent < 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "activate.parent 不能为负", log);
    }
    utilxx_base::Json        args;
    utilxx_base::Json        values;
    std::vector<std::string> ids;
    if (const int32_t rc
        = parseObjectText(svText(request->args_json), "activate.args_json", args, err);
        rc != AGENTXX_FFI_OK) {
        return ffiFail(rc, err, log);
    }
    if (const int32_t rc
        = parseObjectText(svText(request->values_json), "activate.values_json", values, err);
        rc != AGENTXX_FFI_OK) {
        return ffiFail(rc, err, log);
    }
    if (const int32_t rc
        = parseStringArrayText(svText(request->ids_json), "activate.ids_json", ids, err);
        rc != AGENTXX_FFI_OK) {
        return ffiFail(rc, err, log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["slot"]          = slot;
    opArgs["parent"]        = request->parent;
    if (!ids.empty()) {
        opArgs["ids"] = std::move(ids);
    }
    if (!args.empty()) {
        opArgs["args"] = std::move(args);
    }
    if (!values.empty()) {
        opArgs["values"] = std::move(values);
    }
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.activate",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_deactivate(
    AgentxxFFIAgent* a,
    int64_t          handle,
    uint64_t*        out_req_id,
    AgentxxString*   log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    if (handle <= 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "deactivate.handle 必须 > 0", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["handle"]        = handle;
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.deactivate",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_update_scope(
    AgentxxFFIAgent*                  a,
    const AgentxxClientUiScopeUpdate* request,
    uint64_t*                         out_req_id,
    AgentxxString*                    log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, err, log);
    }
    if (request->handle <= 0) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "update_scope.handle 必须 > 0", log);
    }
    const auto        argsText   = svText(request->args_json);
    const auto        valuesText = svText(request->values_json);
    utilxx_base::Json opArgs     = utilxx_base::Json::object();
    opArgs["handle"]            = request->handle;
    if (!argsText.empty()) {
        utilxx_base::Json args;
        if (const int32_t rc
            = parseObjectText(argsText, "update_scope.args_json", args, err);
            rc != AGENTXX_FFI_OK) {
            return ffiFail(rc, err, log);
        }
        opArgs["args"] = std::move(args);
    }
    if (!valuesText.empty()) {
        utilxx_base::Json values;
        if (const int32_t rc
            = parseObjectText(valuesText, "update_scope.values_json", values, err);
            rc != AGENTXX_FFI_OK) {
            return ffiFail(rc, err, log);
        }
        opArgs["values"] = std::move(values);
    }
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.update_scope",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_selected(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* item_id,
    uint64_t*                out_req_id,
    AgentxxString*           log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "set_selected.slot 不能为空", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["slot"]          = std::string{slotText};
    opArgs["itemId"]        = std::string{toSv(item_id)};
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.set_selected",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_route(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* route,
    uint64_t*                out_req_id,
    AgentxxString*           log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "set_route.slot 不能为空", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["slot"]          = std::string{slotText};
    opArgs["route"]         = std::string{toSv(route)};
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.set_route",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_registrations(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    uint64_t*                out_req_id,
    AgentxxString*           log
) {
    if (out_req_id == nullptr) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null out_req_id", log);
    }
    *out_req_id = 0;
    if (a == nullptr || !a->impl) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "null handle", log);
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERR_INVALID, "registrations.slot 不能为空", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["slot"]          = std::string{slotText};
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.registrations",
            std::move(opArgs),
            -1,
            out_req_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERR_INTERNAL, cxxErrText(), log);
    }
}

} // extern "C"
