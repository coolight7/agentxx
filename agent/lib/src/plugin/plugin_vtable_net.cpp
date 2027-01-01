/// 网络接口表 (`<应用名>.net`)
#include "plugin_vtable_common.h"

namespace agentxx {
namespace plugin {

// ==================== 网络表 (`<应用名>.net`) ====================

/// 一次网络操作 (异步操作约定)
///
/// 网络服务自有线程 (提交即返回), 所以入口不占管理器的 io 线程; 结果经 `OpCore` 的
/// 完成通道交回 (`cb` 为空时只执行不回程)。返回 NULL = 未受理 (参数错 / 实例不可用)。
static PluginxxOperatorHandle* PLUGINXX_CALL xx_net_call(
    const PluginxxHost*       host,
    const PluginxxStringView* op,
    const PluginxxStringView* args_json,
    int64_t*                  request_id_out,
    PluginxxOperatorCallback  cb,
    void*                     cb_ud,
    PluginxxString*           error_out
) {
    return agentxx::plugin::guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto call = enterHost(host, /*allowClosing=*/true);
        auto mgr  = call.manager();
        auto inst = call.instance();
        if (!mgr || !inst || agentxx::plugin::PluginStringView::empty(op)) {
            agentxx::plugin::hostMemorySetString(error_out, "net.call: host or op missing");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        const std::string opStr{op->data, static_cast<size_t>(op->size)};
        const std::string argsStr
            = args_json && args_json->data
                  ? std::string{args_json->data, static_cast<size_t>(args_json->size)}
                  : std::string{"{}"};

        std::shared_ptr<pluginxx::OpCore> core;
        try {
            core = pluginxx::OpCore::createDetached(mgr->runtime(), "net." + opStr);
            core->setCallback(cb, cb_ud);
            core->accept();
        } catch (const std::exception& e) {
            agentxx::plugin::hostMemorySetString(error_out, e.what());
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }

        std::string accepted;
        int64_t     requestId = 0;
        // 回调数据由完成回调释放; 未受理时回调不会来, 由下面的失败分支自己删
        auto* cbData = new std::shared_ptr<pluginxx::OpCore>(core);
        const int32_t rc      = mgr->netCallAsync(
            inst->name,
            opStr,
            argsStr,
            [](void* ud, int32_t status, const PluginxxStringView* payload) {
                // 完成端点的回调数据由本层保管 (网络服务只保证恰好一次)
                std::unique_ptr<std::shared_ptr<pluginxx::OpCore>> keep(
                    static_cast<std::shared_ptr<pluginxx::OpCore>*>(ud)
                );
                pluginxx::OpCore::onDoneCore(keep->get(), status, payload);
            },
            cbData,
            &accepted,
            &requestId,
            std::weak_ptr<PluginInstance>(inst->sharedSelf<PluginInstance>())
        );
        if (rc != PLUGINXX_RESULT_OK) {
            // 未受理: 回滚登记, 不回调 (回调数据跟着删掉)
            delete cbData;
            core->reject();
            const char* name = pluginxx::result::nameOf(rc);
            agentxx::plugin::hostMemorySetString(
                error_out,
                accepted.empty()
                    ? fmt::format("net.call: {}", name != nullptr ? name : "rejected")
                    : accepted
            );
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        if (request_id_out != nullptr) {
            *request_id_out = requestId;
        }
        return core->handle();
    });
}

/// 取消进行中的请求
static int32_t PLUGINXX_CALL xx_net_cancel(
    const PluginxxHost* host,
    int64_t             request_id,
    PluginxxString*     out_json
) {
    return agentxx::plugin::guardVtableCall(PLUGINXX_RESULT_ERROR_INTERNAL, [&]() -> int32_t {
        auto call = enterHost(host, /*allowClosing=*/true);
        auto mgr  = call.manager();
        auto inst = call.instance();
        if (!mgr || !inst || request_id <= 0) {
            return PLUGINXX_RESULT_ERROR_ARG;
        }
        std::string   result;
        const int32_t rc = mgr->netCancel(inst->name, request_id, &result);
        if (out_json != nullptr && !result.empty()) {
            hostMemorySetString(out_json, result);
        }
        return rc;
    });
}

static const PluginxxNetInterface g_interfaceNet = {
    /* version */ PLUGINXX_INTERFACE_NET_VERSION,
    /* struct_size */ sizeof(PluginxxNetInterface),
    /* call */ xx_net_call,
    /* cancel */ xx_net_cancel,
};

const PluginxxNetInterface* vtableNetInterface() {
    return &g_interfaceNet;
}

} // namespace plugin
} // namespace agentxx
