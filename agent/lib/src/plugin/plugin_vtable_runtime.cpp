/// 运行时接口表 (agentxx.agent.runtime)
#include "plugin_vtable_common.h"

#include <algorithm>
#include <chrono>
#include <vector>

namespace agentxx {
namespace plugin {

// ==================== 运行时表 (agentxx.agent.runtime) ====================
//
// 21 个入口全部走异步操作约定 (pluginxx/host/table_op.h): 受理即返回句柄, 结果经
// 完成回调交回; 未受理 (参数形状错 / 实例不可用) 返回 NULL 并写 `error_out`。
// 工作体落在主程序 IO 线程 (经 `postToIo` 投递): 根/通道/触发器记录只在那一线程
// 读写, 因此不需要锁。

/// 取参数里的字符串 (空视图 = 空串)
static std::string svText(const PluginxxStringView* value) {
    return pluginxx::svToStr(value);
}

/// runtime 表统一构造: 入参按值拷进闭包, 业务在自己的 IO 线程执行
///
/// 表成员是容器级接口 (不带 agent 作用域): 句柄 id 与查询结果都经 `payload` 交回,
/// 纯控制类成员成功时 `payload` 为空。
template<typename Fn>
static PluginxxOperatorHandle* runtimeOp(
    const PluginxxHost*      host,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out,
    std::string              label,
    Fn&&                     work
) {
    return asyncTableCall(
        host,
        cb,
        ud,
        error_out,
        std::move(label),
        [work = std::forward<Fn>(work)](PluginInstance* inst, PluginManager* mgr) mutable -> std::string {
            return work(inst, mgr);
        }
    );
}

/// 业务结果码 → 失败 (payload 给"成员名: 结果码名字", 有细节时一并附上)
static void throwRuntimeFailure(
    const char*       what,
    int32_t           rc,
    std::string_view  detail = {}
) {
    if (rc == AGENTXX_RESULT_OK) {
        return;
    }
    const auto name = agentxx::plugin::resultName(rc);
    if (!detail.empty()) {
        throw TableOpError(fmt::format("{}: {} ({})", what, name, detail));
    }
    throw TableOpError(fmt::format("{}: {}", what, name));
}

/// 受理阶段的参数错: 写原因并返回 NULL (受理失败, 没有完成回调)
static PluginxxOperatorHandle* rejectTableOp(PluginxxString* error_out, std::string_view msg) {
    setTableOpError(error_out, msg);
    return nullptr;
}

// 下面四个 "spec + 自持字符串" 结构解决同一个问题: spec 里的字符串视图借用调用方内存,
// 而工作体可能排到 IO 线程才执行 (那时调用方内存已不在)。只拷 spec 本身不够 —— 视图仍指
// 原内存; 所以把字符串一起拷进本对象并重新指向, 由工作体捕获该对象保活。

/// 根配置 spec + 自持字符串
struct MountRootSpecKeep {
    AgentxxPluginMountRootSpec spec{};
    std::string                name;
    std::string                configJson;
    std::string                mountPlugins;

    explicit MountRootSpecKeep(const AgentxxPluginMountRootSpec& src) :
        spec(src),
        name(svText(&src.name)),
        configJson(svText(&src.config_json)),
        mountPlugins(svText(&src.mount_plugins)) {
        spec.name          = agentxx::plugin::PluginStringView::from(name);
        spec.config_json   = agentxx::plugin::PluginStringView::from(configJson);
        spec.mount_plugins = agentxx::plugin::PluginStringView::from(mountPlugins);
    }
};

/// 通道 spec + 自持字符串
struct ChannelSpecKeep {
    AgentxxPluginChannelSpec spec{};
    std::string              rootId;
    std::string              sessionId;
    std::string              title;
    std::string              model;

    explicit ChannelSpecKeep(const AgentxxPluginChannelSpec& src) :
        spec(src),
        rootId(svText(&src.root_id)),
        sessionId(svText(&src.session_id)),
        title(svText(&src.title)),
        model(svText(&src.model)) {
        spec.root_id    = agentxx::plugin::PluginStringView::from(rootId);
        spec.session_id = agentxx::plugin::PluginStringView::from(sessionId);
        spec.title      = agentxx::plugin::PluginStringView::from(title);
        spec.model      = agentxx::plugin::PluginStringView::from(model);
    }
};

/// 触发器 spec + 自持字符串
struct TriggerSpecKeep {
    AgentxxPluginTriggerSpec spec{};
    std::string              topic;
    std::string              delivery;

    explicit TriggerSpecKeep(const AgentxxPluginTriggerSpec& src) :
        spec(src),
        topic(svText(&src.topic)),
        delivery(svText(&src.delivery)) {
        spec.topic    = agentxx::plugin::PluginStringView::from(topic);
        spec.delivery = agentxx::plugin::PluginStringView::from(delivery);
    }
};

/// 定时器 spec + 自持字符串
struct TimerSpecKeep {
    AgentxxPluginTimerSpec spec{};
    std::string            inputJson;

    explicit TimerSpecKeep(const AgentxxPluginTimerSpec& src) :
        spec(src),
        inputJson(svText(&src.input_json)) {
        spec.input_json = agentxx::plugin::PluginStringView::from(inputJson);
    }
};

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_mount_root(
    const PluginxxHost*               host,
    const AgentxxPluginMountRootSpec* spec,
    PluginxxOperatorCallback          cb,
    void*                             ud,
    PluginxxString*                   error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr
            || !agentxx::plugin::specSizeOk<AgentxxPluginMountRootSpec>(spec->struct_size)) {
            setTableOpError(error_out, "mount_root: spec is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<MountRootSpecKeep>(*spec);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.mount_root",
            [keep](PluginInstance* inst, PluginManager* mgr) -> std::string {
                std::string err;
                std::string rootId;
                const auto  rc = mgr->runtimeMountRoot(inst, &keep->spec, rootId, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] mount_root rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("mount_root", rc, err);
                return rootId;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_unmount_root(
    const PluginxxHost*       host,
    const PluginxxStringView* root_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (agentxx::plugin::PluginStringView::empty(root_id)) {
            setTableOpError(error_out, "unmount_root: root id is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto id = svText(root_id);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.unmount_root",
            [id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure("unmount_root", mgr->runtimeUnmountRoot(inst, id));
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_open_channel(
    const PluginxxHost*             host,
    const AgentxxPluginChannelSpec* spec,
    PluginxxOperatorCallback        cb,
    void*                           ud,
    PluginxxString*                 error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr
            || !agentxx::plugin::specSizeOk<AgentxxPluginChannelSpec>(spec->struct_size)) {
            setTableOpError(error_out, "open_channel: spec is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<ChannelSpecKeep>(*spec);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.open_channel",
            [keep](PluginInstance* inst, PluginManager* mgr) -> std::string {
                std::string err;
                int64_t     channelId = 0;
                const auto  rc        = mgr->runtimeOpenChannel(inst, &keep->spec, &channelId, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] open_channel rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("open_channel", rc, err);
                return std::to_string(channelId);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_close_channel(
    const PluginxxHost*      host,
    int64_t                  channel_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.close_channel",
            [channel_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure("close_channel", mgr->runtimeCloseChannel(inst, channel_id));
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_send_input(
    const PluginxxHost*       host,
    int64_t                   channel_id,
    const PluginxxStringView* input_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto input = svText(input_json);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.send_input",
            [channel_id, input = std::move(input)](PluginInstance* inst, PluginManager* mgr)
                -> std::string {
                std::string err;
                const auto  rc = mgr->runtimeSendInput(inst, channel_id, input, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] send_input rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("send_input", rc, err);
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_cancel(
    const PluginxxHost*      host,
    int64_t                  channel_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.cancel",
            [channel_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure("cancel", mgr->runtimeCancel(inst, channel_id));
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_select_model(
    const PluginxxHost*       host,
    int64_t                   channel_id,
    const PluginxxStringView* model_name,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto model = svText(model_name);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.select_model",
            [channel_id, model = std::move(model)](PluginInstance* inst, PluginManager* mgr)
                -> std::string {
                throwRuntimeFailure(
                    "select_model",
                    mgr->runtimeSelectModel(inst, channel_id, model)
                );
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_respond_interrupt(
    const PluginxxHost*       host,
    int64_t                   channel_id,
    int64_t                   interrupt_id,
    const PluginxxStringView* values_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto values = svText(values_json);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.respond_interrupt",
            [channel_id, interrupt_id, values = std::move(values)](
                PluginInstance* inst,
                PluginManager*  mgr
            ) -> std::string {
                std::string err;
                const auto  rc
                    = mgr->runtimeRespondInterrupt(inst, channel_id, interrupt_id, values, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] respond_interrupt rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("respond_interrupt", rc, err);
                return std::string{};
            }
        );
    });
}

/// 只读查询: 通道状态 / 上下文 / 运行时清单
static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_get_channel_state(
    const PluginxxHost*      host,
    int64_t                  channel_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.get_channel_state",
            [channel_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                auto json = mgr->runtimeChannelStateJson(inst, channel_id);
                if (json.empty()) {
                    throw TableOpError("get_channel_state: channel not found");
                }
                return json;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_get_context_messages(
    const PluginxxHost*      host,
    int64_t                  channel_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.get_context_messages",
            [channel_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                auto json = mgr->channelContextMessages(inst, channel_id);
                if (json.empty()) {
                    throw TableOpError("get_context_messages: channel not found");
                }
                return json;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_list(
    const PluginxxHost*      host,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.list_runtime",
            [](PluginInstance* inst, PluginManager* mgr) -> std::string {
                auto json = mgr->listRuntimeJson(inst);
                if (json.empty()) {
                    throw TableOpError("list_runtime: no runtime information");
                }
                return json;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_register_trigger(
    const PluginxxHost*             host,
    const AgentxxPluginTriggerSpec* spec,
    PluginxxOperatorCallback        cb,
    void*                           ud,
    PluginxxString*                 error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr
            || !agentxx::plugin::specSizeOk<AgentxxPluginTriggerSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_trigger: spec is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<TriggerSpecKeep>(*spec);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.register_trigger",
            [keep](PluginInstance* inst, PluginManager* mgr) -> std::string {
                std::string err;
                int64_t     triggerId = 0;
                const auto  rc
                    = mgr->runtimeRegisterTrigger(inst, &keep->spec, &triggerId, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] register_trigger rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("register_trigger", rc);
                return std::to_string(triggerId);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_unregister_trigger(
    const PluginxxHost*      host,
    int64_t                  trigger_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.unregister_trigger",
            [trigger_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure(
                    "unregister_trigger",
                    mgr->runtimeUnregisterTrigger(inst, trigger_id)
                );
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_emit_event(
    const PluginxxHost*       host,
    const PluginxxStringView* topic,
    const PluginxxStringView* payload_json,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto topicText   = svText(topic);
        auto payloadText = svText(payload_json);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.emit_event",
            [topicText = std::move(topicText), payloadText = std::move(payloadText)](
                PluginInstance* inst,
                PluginManager*  mgr
            ) -> std::string {
                throwRuntimeFailure(
                    "emit_event",
                    mgr->runtimeEmitEvent(inst, topicText, payloadText)
                );
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_register_timer(
    const PluginxxHost*           host,
    const AgentxxPluginTimerSpec* spec,
    PluginxxOperatorCallback      cb,
    void*                         ud,
    PluginxxString*               error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        if (spec == nullptr
            || !agentxx::plugin::specSizeOk<AgentxxPluginTimerSpec>(spec->struct_size)) {
            setTableOpError(error_out, "register_timer: spec is required");
            return static_cast<PluginxxOperatorHandle*>(nullptr);
        }
        auto keep = std::make_shared<TimerSpecKeep>(*spec);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.register_timer",
            [keep](PluginInstance* inst, PluginManager* mgr) -> std::string {
                std::string err;
                int64_t     timerId = 0;
                const auto  rc      = mgr->runtimeRegisterTimer(inst, &keep->spec, &timerId, err);
                if (rc != AGENTXX_RESULT_OK) {
                    XX_LOGW("[runtime] register_timer rejected ({}): {}", rc, err);
                }
                throwRuntimeFailure("register_timer", rc);
                return std::to_string(timerId);
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_unregister_timer(
    const PluginxxHost*      host,
    int64_t                  timer_id,
    PluginxxOperatorCallback cb,
    void*                    ud,
    PluginxxString*          error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.unregister_timer",
            [timer_id](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure(
                    "unregister_timer",
                    mgr->runtimeUnregisterTimer(inst, timer_id)
                );
                return std::string{};
            }
        );
    });
}

// ---- 后台任务 (v2 尾部追加) ----

/// 解析 spec 里的一个 JSON 文本字段 (空 = 不设置)
/// - `return` false = 文本不是合法 JSON
static bool parseSpecJson(
    const PluginxxStringView& view,
    utilxx_base::Json&        out,
    std::string&              err,
    const char*               field
) {
    const auto raw = pluginxx::svToStr(&view);
    if (raw.empty()) {
        return true;
    }
    return agentxx::util::catchError<bool>(
        [&]() -> bool {
            out = utilxx_base::Json::parse(raw);
            return true;
        },
        [&](std::string info) -> bool {
            err = fmt::format("`{}` is not valid JSON: {}", field, info);
            return false;
        }
    );
}

/// 把 JSON 数组文本写成字符串列表 (空/`[]` = 不设置)
static bool specStringList(
    const utilxx_base::Json&    src,
    std::vector<std::string>&   out,
    std::string&                err,
    const char*                 field
) {
    if (!src.is_array()) {
        err = fmt::format("`{}` must be a JSON array of strings", field);
        return false;
    }
    for (const auto& item : src) {
        if (!item.is_string()) {
            err = fmt::format("`{}` must contain only strings", field);
            return false;
        }
        out.push_back(item.get<std::string>());
    }
    return true;
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_submit_async_work(
    const PluginxxHost*               host,
    const AgentxxPluginAsyncWorkSpec* spec,
    PluginxxOperatorCallback          cb,
    void*                             ud,
    PluginxxString*                   error_out
) {
    if (spec == nullptr
        || !agentxx::plugin::specSizeOk<AgentxxPluginAsyncWorkSpec>(spec->struct_size)) {
        return rejectTableOp(error_out, "submit_async_work: spec is required");
    }
    const auto text = [](const PluginxxStringView& view) { return pluginxx::svToStr(&view); };

    agent::AsyncWorkSpec work;
    work.kind = (spec->kind == 1) ? agent::AsyncWorkKind::Tool : agent::AsyncWorkKind::Agent;
    work.name = text(spec->name);
    if (work.name.empty()) {
        work.name = "plugin-task";
    }
    work.systemPrompt     = text(spec->system_prompt);
    work.message          = text(spec->message);
    work.model            = text(spec->model);
    work.creatorSessionId = text(spec->session_id);
    work.queueKey         = text(spec->queue_key);
    work.workDir          = text(spec->work_dir);
    work.language         = text(spec->language);
    work.notifyDelivery   = text(spec->notify_delivery);
    // 追加字段 (旧插件填短结构体时读不到): kind=tool 的工名与参数
    if (specHas(&AgentxxPluginAsyncWorkSpec::tool_name, spec->struct_size)) {
        work.toolName = text(spec->tool_name);
    }
    if (work.kind == agent::AsyncWorkKind::Tool && work.toolName.empty()) {
        XX_LOGW("[runtime] submit_async_work rejected: kind=tool requires tool_name");
        return rejectTableOp(error_out, "submit_async_work: tool name is required for kind=tool");
    }
    if (specHas(&AgentxxPluginAsyncWorkSpec::tool_args_json, spec->struct_size)) {
        utilxx_base::Json toolArgs;
        std::string       toolErr;
        if (!parseSpecJson(spec->tool_args_json, toolArgs, toolErr, "tool_args_json")) {
            XX_LOGW("[runtime] submit_async_work rejected: {}", toolErr);
            return rejectTableOp(error_out, "submit_async_work: invalid arguments");
        }
        if (!toolArgs.is_null()) {
            if (!toolArgs.is_object()) {
                XX_LOGW("[runtime] submit_async_work rejected: `tool_args_json` must be a JSON object");
                return rejectTableOp(error_out, "submit_async_work: invalid arguments");
            }
            work.toolArgs = std::move(toolArgs);
        }
    }
    if (spec->interrupt_policy >= 0) {
        work.interruptPolicy
            = static_cast<agent::AsyncInterruptPolicy>(spec->interrupt_policy);
    }
    if (spec->session_store >= 0) {
        work.sessionStore = spec->session_store != 0;
    }
    work.interruptTimeout = std::chrono::milliseconds{spec->interrupt_timeout_ms};
    // 插件侧的 `run_timeout_ms` 就是运行超时 (排队与延时不计入)
    work.runTimeout = std::chrono::milliseconds{spec->run_timeout_ms};
    // 追加字段: 起跑延时与排队时限 (旧插件填短结构体时读不到, 保持默认不限)
    if (specHas(&AgentxxPluginAsyncWorkSpec::delay_ms, spec->struct_size)) {
        work.delay = std::chrono::milliseconds{std::max<int64_t>(0, spec->delay_ms)};
    }
    if (specHas(&AgentxxPluginAsyncWorkSpec::queue_timeout_ms, spec->struct_size)) {
        work.queueTimeout
            = std::chrono::milliseconds{std::max<int64_t>(0, spec->queue_timeout_ms)};
    }

    std::string        err;
    utilxx_base::Json  json;
    std::vector<std::string> list;
    if (!parseSpecJson(spec->tools_json, json, err, "tools_json")) {
        XX_LOGW("[runtime] submit_async_work rejected: {}", err);
        return rejectTableOp(error_out, "submit_async_work: invalid arguments");
    }
    if (!json.is_null()) {
        if (!json.is_array()) {
            XX_LOGW("[runtime] submit_async_work rejected: `tools_json` must be a JSON array");
            return rejectTableOp(error_out, "submit_async_work: invalid arguments");
        }
        work.tools = json;
    }
    json = utilxx_base::Json{};
    if (!parseSpecJson(spec->plugins_json, json, err, "plugins_json")) {
        XX_LOGW("[runtime] submit_async_work rejected: {}", err);
        return rejectTableOp(error_out, "submit_async_work: invalid arguments");
    }
    if (!json.is_null()) {
        if (!json.is_object()) {
            XX_LOGW("[runtime] submit_async_work rejected: `plugins_json` must be a JSON object");
            return rejectTableOp(error_out, "submit_async_work: invalid arguments");
        }
        work.plugins = json;
    }

    struct ListField {
        const PluginxxStringView* view;
        const char*               name;
        std::vector<std::string>* target;
    };
    const ListField listFields[] = {
        {&spec->mcp_servers_json,   "mcp_servers_json",   &work.mcpServers  },
        {&spec->skills_json,        "skills_json",        &work.skills      },
        {&spec->memory_files_json,  "memory_files_json",  &work.memoryFiles },
        {&spec->rag_docs_json,      "rag_docs_json",      &work.ragDocs     },
        {&spec->permission_allow_json, "permission_allow_json", &work.permissionAllowPaths},
        {&spec->permission_deny_json,  "permission_deny_json",  &work.permissionDenyPaths },
    };
    for (const auto& field : listFields) {
        json = utilxx_base::Json{};
        if (!parseSpecJson(*field.view, json, err, field.name)) {
            XX_LOGW("[runtime] submit_async_work rejected: {}", err);
            return rejectTableOp(error_out, "submit_async_work: invalid arguments");
        }
        if (json.is_null() || (json.is_array() && json.empty())) {
            continue;
        }
        if (!specStringList(json, *field.target, err, field.name)) {
            XX_LOGW("[runtime] submit_async_work rejected: {}", err);
            return rejectTableOp(error_out, "submit_async_work: invalid arguments");
        }
    }
    (void)list;

    // 事件回调: 跨边界函数指针与 user_data 按值带进 C++ 闭包
    if (spec->on_event != nullptr) {
        auto fn            = spec->on_event;
        auto eventUserData = spec->user_data;
        work.onEvent
            = [fn, eventUserData](
                  agent::AsyncWorkEventPhase phase,
                  const utilxx_base::Json& payload
              ) {
                  const std::string        text = payload.dump();
                  const PluginxxStringView view{text.data(), text.size()};
                  fn(eventUserData, static_cast<int32_t>(phase), &view);
              };
    }

    auto specPtr = std::make_shared<agent::AsyncWorkSpec>(std::move(work));
    return runtimeOp(
        host,
        cb,
        ud,
        error_out,
        "runtime.submit_async_work",
        [specPtr](PluginInstance* inst, PluginManager* mgr) -> std::string {
            auto outcome = mgr->runtimeSubmitAsyncWork(inst, std::move(*specPtr));
            if (outcome.code != AGENTXX_RESULT_OK) {
                XX_LOGW("[runtime] submit_async_work rejected ({}): {}", outcome.code, outcome.error);
                throw TableOpError(outcome.error.empty() ? "submit_async_work failed"
                                                         : outcome.error);
            }
            return outcome.asyncId;
        }
    );
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_cancel_async_work(
    const PluginxxHost*       host,
    const PluginxxStringView* async_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto id = svText(async_id);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.cancel_async_work",
            [id = std::move(id)](PluginInstance* inst, PluginManager* mgr) -> std::string {
                throwRuntimeFailure(
                    "cancel_async_work",
                    mgr->runtimeCancelAsyncWork(inst, id)
                );
                return std::string{};
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_get_async_work(
    const PluginxxHost*       host,
    const PluginxxStringView* async_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto id = svText(async_id);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.get_async_work",
            [id = std::move(id)](PluginInstance* inst, PluginManager* mgr) -> std::string {
                auto compact = mgr->runtimeGetAsyncWork(inst, id);
                if (compact.empty()) {
                    // 不存在 / 不是本实例提交的: 两者都不给内容, 按"找不到"交回
                    throw TableOpError("get_async_work: not_found");
                }
                return compact;
            }
        );
    });
}

static PluginxxOperatorHandle* PLUGINXX_CALL xx_runtime_list_async_work(
    const PluginxxHost*       host,
    const PluginxxStringView* session_id,
    PluginxxOperatorCallback  cb,
    void*                     ud,
    PluginxxString*           error_out
) {
    return guardVtableCall<PluginxxOperatorHandle*>(nullptr, [&]() {
        auto sessionId = svText(session_id);
        return runtimeOp(
            host,
            cb,
            ud,
            error_out,
            "runtime.list_async_work",
            [sessionId = std::move(sessionId)](PluginInstance* inst, PluginManager* mgr)
                -> std::string {
                return mgr->runtimeListAsyncWork(inst, sessionId);
            }
        );
    });
}

static const AgentxxPluginRuntimeIface g_ifaceRuntime = {
    /* version */ AGENTXX_PLUGIN_IFACE_AGENT_RUNTIME_VERSION,
    /* struct_size */ sizeof(AgentxxPluginRuntimeIface),
    /* mount_root */ xx_runtime_mount_root,
    /* unmount_root */ xx_runtime_unmount_root,
    /* open_channel */ xx_runtime_open_channel,
    /* close_channel */ xx_runtime_close_channel,
    /* send_input */ xx_runtime_send_input,
    /* cancel */ xx_runtime_cancel,
    /* select_model */ xx_runtime_select_model,
    /* respond_interrupt */ xx_runtime_respond_interrupt,
    /* get_channel_state */ xx_runtime_get_channel_state,
    /* get_context_messages */ xx_runtime_get_context_messages,
    /* list_runtime */ xx_runtime_list,
    /* register_trigger */ xx_runtime_register_trigger,
    /* unregister_trigger */ xx_runtime_unregister_trigger,
    /* emit_event */ xx_runtime_emit_event,
    /* register_timer */ xx_runtime_register_timer,
    /* unregister_timer */ xx_runtime_unregister_timer,
    /* submit_async_work */ xx_runtime_submit_async_work,
    /* cancel_async_work */ xx_runtime_cancel_async_work,
    /* get_async_work */ xx_runtime_get_async_work,
    /* list_async_work */ xx_runtime_list_async_work,
};

const AgentxxPluginRuntimeIface* vtableRuntimeIface() {
    return &g_ifaceRuntime;
}

} // namespace plugin
} // namespace agentxx
