/// 客户端插件界面一组导出函数 (agentxx_ffi_client_ui_*)
///
/// 从 ffi_api.cpp 分出来: 这一组只跟客户端插件门面 (FfiClientPluginService) 打交道,
/// 不涉及运行时的调用与生命周期; 出参都是 JSON 文本, 后半组 (按插槽的内容通道)
/// 走提交 + 应答, 与 `client_ui.*` op 是同一份实现。具体约定见 ffi_api.h 末尾的注释。
#include "ffi_api_internal.h"

#include "ffi_client_plugin.h"
#include "ffi_runtime.h"
#include "utilxx_base/json.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

using agentxx::ffi::FfiAgentRuntime;
using agentxx::ffi::toSv;
using namespace agentxx::ffi::capi;

namespace {

/// 客户端插件界面门面 (空 = 未启用客户端插件 / 还没建出来; 调用方按"空结果"处理)
std::shared_ptr<agentxx::ffi::FfiClientPluginService> clientUiService(AgentxxFFIAgent* a) {
    if (a == nullptr || !a->impl) {
        return nullptr;
    }
    return a->impl->clientPlugins();
}

/// 句柄是否还能服务客户端界面调用 (停止后一律 ERROR_STATE)
bool clientUiUsable(AgentxxFFIAgent* a, AgentxxString* log) {
    if (a->impl->state() == FfiAgentRuntime::State::Stopped) {
        ffiFail(AGENTXX_FFI_ERROR_STATE, "句柄已停止, 不再接受客户端界面调用", log);
        return false;
    }
    return true;
}

/// 出参式导出函数 (带 out 的同步查询) 的统一开头: 清空 out, 检查句柄与界面状态
/// - 返回 0 = 可以继续; 非 0 = 已写好 log, 调用方直接返回
int32_t beginClientUiOutCall(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (const int32_t rc = beginOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
    }
    return AGENTXX_FFI_OK;
}

/// 连接状态取值 (空 = 未上报, 按 connecting 处理)
bool connStateValid(std::string_view state) {
    return state.empty() || state == "connecting" || state == "ready" || state == "reconnecting"
           || state == "stopped";
}

/// 客户端界面入参错误码 → 给调用方看的说明
/// - action / command 两个入口的 JSON 入参校验只有这两种结果
const char* uiActionArgError(int32_t code) {
    if (code == AGENTXX_FFI_ERROR_JSON) {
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
/// - `return` 0 成功; AGENTXX_FFI_ERROR_JSON 语法错; AGENTXX_FFI_ERROR_INVALID 不是对象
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
            return AGENTXX_FFI_ERROR_INVALID;
        }
        out = std::move(parsed);
    } catch (...) {
        err = std::string{what} + " 不是合法 JSON";
        return AGENTXX_FFI_ERROR_JSON;
    }
    return AGENTXX_FFI_OK;
}

/// JSON 文本 → 字符串数组 (空文本给空数组)
/// - `return` 同 [parseObjectText]; 元素不是字符串回 AGENTXX_FFI_ERROR_INVALID
int32_t parseStringArrayText(
    std::string_view          text,
    std::string_view          what,
    std::vector<std::string>& out,
    std::string&              err
) {
    out.clear();
    if (text.empty()) {
        return AGENTXX_FFI_OK;
    }
    try {
        utilxx_base::Json parsed = utilxx_base::Json::parse(text);
        if (!parsed.is_array()) {
            err = std::string{what} + " 必须是 JSON 字符串数组";
            return AGENTXX_FFI_ERROR_INVALID;
        }
        for (const auto& item : parsed) {
            if (!item.is_string()) {
                err = std::string{what} + " 的元素必须是字符串";
                return AGENTXX_FFI_ERROR_INVALID;
            }
            out.push_back(item.get<std::string>());
        }
    } catch (...) {
        err = std::string{what} + " 不是合法 JSON";
        return AGENTXX_FFI_ERROR_JSON;
    }
    return AGENTXX_FFI_OK;
}

} // namespace

extern "C" {

// ---------------------------------------------------------------------------
// 客户端插件界面 (说明见 ffi_api.h 末尾那一组)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL
    agentxx_ffi_client_ui_snapshot(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log) {
    if (const int32_t rc = beginClientUiOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_content(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (const int32_t rc = beginClientUiOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    // 空 id 是调用方拼错了: 不能当“找不到内容”回, 否则错误的 id 会被当成正常空结果
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "id 不能为空", log);
    }
    try {
        auto service = clientUiService(a);
        fillString(
            out,
            service ? service->contentJson(toSv(id)) : std::string{"{\"found\":false}"}
        );
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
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
    if (const int32_t rc = beginClientUiOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "id 不能为空", log);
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_action(
    AgentxxFFIAgent*             a,
    const AgentxxClientUiAction* action,
    AgentxxString*               out,
    AgentxxString*               log
) {
    if (const int32_t rc = beginOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(action, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    if (action->kind != AGENTXX_CLIENT_UI_ACTION_CALL
        && action->kind != AGENTXX_CLIENT_UI_ACTION_ROUTE
        && action->kind != AGENTXX_CLIENT_UI_ACTION_NONE) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "action.kind 取值非法", log);
    }
    // NONE 本来就没有动作名; CALL / ROUTE 必须给
    if (action->kind != AGENTXX_CLIENT_UI_ACTION_NONE && toSv(&action->name).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "action.name 不能为空", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_command(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* name,
    const AgentxxStringView* args_json,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (const int32_t rc = beginClientUiOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (toSv(name).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "name 不能为空", log);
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_keybind(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* keys,
    AgentxxString*           out,
    AgentxxString*           log
) {
    if (const int32_t rc = beginOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
    }
    if (toSv(keys).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "keys 不能为空", log);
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_tool_row(
    AgentxxFFIAgent*                     a,
    const AgentxxClientUiToolRowRequest* request,
    AgentxxString*                       out,
    AgentxxString*                       log
) {
    if (const int32_t rc = beginOutCall(a, out, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    if (toSv(&request->tool_call_id).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "request.tool_call_id 不能为空", log);
    }
    if (request->part != AGENTXX_CLIENT_UI_TOOL_SUMMARY
        && request->part != AGENTXX_CLIENT_UI_TOOL_BODY) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "request.part 取值非法", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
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
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (toSv(id).empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "id 不能为空", log);
    }
    if (width < 0 || height < 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "width / height 不能为负", log);
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
    }
    try {
        if (auto service = clientUiService(a)) {
            service->reportRegion(toSv(id), width, height, visible != 0);
        }
        return ffiOk(log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_client_state(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* conn_state,
    const AgentxxStringView* startup_progress,
    AgentxxString*           log
) {
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (!clientUiUsable(a, log)) {
        return AGENTXX_FFI_ERROR_STATE;
    }
    if (!connStateValid(toSv(conn_state))) {
        return ffiFail(
            AGENTXX_FFI_ERROR_INVALID,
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
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

// ---------------------------------------------------------------------------
// 按插槽的内容通道 (具名导出 = client_ui.* 同名 op 的薄封装)
// ---------------------------------------------------------------------------

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_activate(
    AgentxxFFIAgent*               a,
    const AgentxxClientUiActivate* request,
    uint64_t*                      out_request_id,
    AgentxxString*                 log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    const auto slot = svText(request->slot);
    if (slot.empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "activate.slot 不能为空", log);
    }
    if (request->parent < 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "activate.parent 不能为负", log);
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
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_deactivate(
    AgentxxFFIAgent* a,
    int64_t          handle,
    uint64_t*        out_request_id,
    AgentxxString*   log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (handle <= 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "deactivate.handle 必须 > 0", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["handle"]        = handle;
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.deactivate",
            std::move(opArgs),
            -1,
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_update_scope(
    AgentxxFFIAgent*                  a,
    const AgentxxClientUiScopeUpdate* request,
    uint64_t*                         out_request_id,
    AgentxxString*                    log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    std::string err;
    if (!inputStructValid(request, err)) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, err, log);
    }
    if (request->handle <= 0) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "update_scope.handle 必须 > 0", log);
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
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_selected(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* item_id,
    uint64_t*                out_request_id,
    AgentxxString*           log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "set_selected.slot 不能为空", log);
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
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_route(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* route,
    uint64_t*                out_request_id,
    AgentxxString*           log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "set_route.slot 不能为空", log);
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
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_registrations(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    uint64_t*                out_request_id,
    AgentxxString*           log
) {
    if (const int32_t rc = beginRequestCall(out_request_id, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    if (const int32_t rc = checkHandle(a, log); rc != AGENTXX_FFI_OK) {
        return rc;
    }
    const auto slotText = toSv(slot);
    if (slotText.empty()) {
        return ffiFail(AGENTXX_FFI_ERROR_INVALID, "registrations.slot 不能为空", log);
    }
    utilxx_base::Json opArgs = utilxx_base::Json::object();
    opArgs["slot"]          = std::string{slotText};
    std::string err;
    try {
        const int rc = a->impl->submitArgs(
            "client_ui.registrations",
            std::move(opArgs),
            -1,
            out_request_id,
            err
        );
        return ffiFinish(rc, err, log);
    } catch (...) {
        return ffiFail(AGENTXX_FFI_ERROR_INTERNAL, cxxErrText(), log);
    }
}

} // extern "C"
