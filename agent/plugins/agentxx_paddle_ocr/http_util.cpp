/// 主程序网络接口的同步等待封装
#include "http_util.h"

#include <condition_variable>
#include <mutex>

namespace agentxx_paddle_ocr {

namespace {

using agentxx::plugin::NetResult;
using agentxx::plugin::PluginString;
using agentxx::plugin::PluginStringView;

/// 在工作线程上等一次网络调用: 主程序把完成回调派发在 io 线程, 这里等不会自锁
NetResult netCallWait(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string_view              op,
    std::string_view              argsJson
) {
    NetResult result;
    if (!host || !net || !net->call || op.empty()) {
        return result;
    }
    // 在 io 线程上等会卡住整个主程序, 直接按错误返回
    if (scheduler && scheduler->is_io_thread && scheduler->is_io_thread(host) != 0) {
        result.code = PLUGINXX_RESULT_ERR_STATE;
        result.json = R"({"ok":false,"error":"wrong_thread"})";
        return result;
    }

    struct WaitState {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    done   = false;
        int32_t                 status = PLUGINXX_OPERATOR_FAILED;
        std::string             payload;
    } state;

    PluginxxOperatorCallback callback
        = [](void* ud, int32_t status, const PluginxxStringView* payload) {
        auto* s = static_cast<WaitState*>(ud);
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            s->done   = true;
            s->status = status;
            if (payload && payload->data && payload->size > 0) {
                s->payload.assign(payload->data, static_cast<size_t>(payload->size));
            }
        }
        s->cv.notify_one();
    };

    const auto     opView   = PluginStringView::from(op.data(), op.size());
    const auto     argsView = PluginStringView::from(argsJson.data(), argsJson.size());
    PluginxxString error{nullptr, 0};
    int64_t        requestId = 0;
    auto*          handle
        = net->call(host, &opView, &argsView, &requestId, callback, &state, &error);
    if (handle == nullptr) {
        result.code = PLUGINXX_RESULT_ERR_STATE;
        if (error.data) {
            result.json.assign(error.data, static_cast<size_t>(error.size));
            PluginString::free(host, &error);
        }
        return result;
    }
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        state.cv.wait(lock, [&state]() {
            return state.done;
        });
    }
    result.code = PLUGINXX_RESULT_OK;
    if (state.status == PLUGINXX_OPERATOR_OK) {
        result.json = std::move(state.payload);
    } else if (state.status == PLUGINXX_OPERATOR_CANCELED) {
        result.json = R"({"ok":false,"error":"canceled"})";
    } else {
        result.json = state.payload.empty() ? std::string{R"({"ok":false,"error":"failed"})"}
                                            : std::move(state.payload);
    }
    return result;
}

} // namespace

HttpResult httpFetch(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string_view              url,
    std::string_view              method,
    std::string_view              jsonBody,
    std::string_view              headersJson,
    std::string_view              responseType,
    int                           timeoutMs
) {
    HttpResult out;
    agentxx::plugin::NetHttpOptions options;
    options.method         = std::string{method};
    options.json           = std::string{jsonBody};
    options.headers        = headersJson.empty() ? std::string{"{}"} : std::string{headersJson};
    options.responseType   = std::string{responseType};
    options.timeoutMs      = timeoutMs;
    options.followRedirects = true;
    const std::string args = options.toArgsJson(url);

    const NetResult result = netCallWait(
        host,
        net,
        scheduler,
        pluginxx::net_op::httpFetch,
        args
    );
    if (!result.accepted()) {
        out.error = result.error();
        return out;
    }
    out.accepted = true;
    out.status   = result.status();
    out.body     = result.str("body");
    out.bodyBase64 = result.str("bodyBase64");
    if (!result.ok()) {
        out.error = result.error();
        if (out.error.empty()) {
            out.error = "HTTP request failed with status " + std::to_string(out.status);
        }
    }
    return out;
}

} // namespace agentxx_paddle_ocr
