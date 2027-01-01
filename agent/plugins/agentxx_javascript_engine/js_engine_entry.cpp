/// 插件入口 (agent / client 双入口) 与 type:js 形态运行器
#include "js_engine_helpers.h"
#include <filesystem>

// =====================================================================
// 插件入口 (主程序 dlsym)
// =====================================================================

extern "C" PLUGINXX_EXPORT int32_t agentxx_agent_plugin_get_info(PluginxxInfo* out) {
    return agentxx::plugin::detail::fillAgentPluginInfo(
        out,
        "agentxx_javascript_engine",
        "1.0.0",
        "JS interpreter plugin (QuickJS): hosts type:js plugins"
    );
}

/// 注册事务 / 停止事务 (定义在本文件末尾的入口区之前, 两个 create 共用)
static void jsEngineStart(void*, const PluginxxOperatorNotify*, PluginxxString*);
static void jsEngineStop(void*, const PluginxxOperatorNotify*, PluginxxString*);

/// 能力方法异步启动 (interpreter.js): "load" 加载脚本到引擎 / "unload" 卸载
/// - 统一异步操作模型: 快速校验在 io 线程内联完成; 脚本执行 (慢) 入队 JS
///   线程, 完成后经 notifier 上报 —— 全程无 postSync 阻塞等待, 根除
///   io↔引擎互等死锁面 (旧模型依赖"提供者回调在调用方线程"规则规避)
/// - caller_host: JS 插件 (C++ 壳) 的主程序句柄 —— 脚本内 agentxx.registerTool
///   等注册动作经此挂到调用方插件实例 (主程序 detachAll 统一清理)
/// - "load" args: {"name": JS 插件名, "path": 脚本文件路径}; 完成 payload:
///   {"ok": true, "tools": [...]} (JSON, host->alloc)
/// - "unload" args: {"name": JS 插件名}; 投递式, 内联完成 {"ok": true}
static void* PLUGINXX_CALL jsCapStart(
    void*                         ctx,
    const PluginxxHost*           caller_host,
    const PluginxxStringView*     method,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    // C ABI 回调异常守卫: 能力方法 start 由主程序 op 驱动器在 io 线程调用,
    // 内含接口查询/文件读取/字符串操作等可抛路径, 异常转 error_out 失败
    auto* engine = static_cast<JsEngine*>(ctx); ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        // 本实例的句柄: 查接口表、分配堆字符串一律用它
        const PluginxxHost* selfHost = engine != nullptr ? engine->host() : caller_host;
        // 脚本里的注册 (工具/订阅/定时器) 归属于**调用方插件实例**: 主程序
        // 卸载那个插件时整批清理。能力链会把调用方的主程序视图作为 caller_host
        // 传进来; 主程序自己发起 (无调用方) 时才落到本实例。
        const PluginxxHost* scriptHost = caller_host != nullptr ? caller_host : selfHost;
        auto                setErr   = [&](const char* msg) {
            if (error_out && selfHost) {
                *error_out = agentxx::plugin::PluginString::fromCstr(selfHost, msg);
            }
            return nullptr;
        };
        if (!engine || !notify) {
            return setErr("interpreter.js: invalid invoke");
        }
        // 能力不再有独立的 method 参数: 要做什么写在 args 的 `op` 里 (`load` / `unload`,
        // 缺省按 `load`)
        std::string argsStr{
            args_json && args_json->data ? args_json->data : "{}",
            args_json ? static_cast<size_t>(args_json->size) : 0
        };
        // 参数解析经主程序 agent 侧的 agentxx.agent.json 接口表 (对转义/嵌套结构可靠)
        const agentxx::plugin::AgentInterfaces selfIf
            = agentxx::plugin::AgentInterfaces::query(selfHost);
        if (!selfIf.json || !selfIf.json->json_get_string) {
            return setErr("interpreter.js: host lacks agentxx.agent.json interface");
        }
        auto argStr = [&](const char* key, std::string& out) -> bool {
            PluginxxString v{nullptr, 0};
            auto argsSv = agentxx::plugin::PluginStringView::from(argsStr.data(), argsStr.size());
            auto keySv  = agentxx::plugin::PluginStringView::from(key, std::strlen(key));
            selfIf.json->json_get_string(selfHost, &argsSv, &keySv, &v);
            if (!v.data) {
                return false;
            }
            out.assign(v.data, static_cast<size_t>(v.size));
            agentxx::plugin::PluginString::free(selfHost, &v);
            return true;
        };
        std::string op = "load";
        argStr("op", op);

        if (op == "load") {
            std::string name, path;
            if (!argStr("name", name) || !argStr("path", path)) {
                return setErr("interpreter.js load: name and path (string) required");
            }
            if (name.empty() || path.empty()) {
                return setErr("interpreter.js load: name and path required");
            }
            // 读文件 (本地小文件, 内联可接受); 执行脚本 (慢) 入队 JS 线程
            std::ifstream f(path, std::ios::binary);
            if (!f) {
                return setErr("interpreter.js load: cannot open script file");
            }
            std::stringstream ss;
            ss << f.rdbuf();
            std::string code = ss.str();
            if (code.empty()) {
                return setErr("interpreter.js load: empty script file");
            }
            // 脚本登记与实例创建分离: 脚本先入登记表 (此时还没有 agent 挂载就不执行),
            // 每个已挂载 agent 各跑一份 (脚本顶层注册归属该 agent)
            engine->loadScriptAsync(scriptHost, name, path, code, *notify);
            // 活动 op 占位 (主程序只等完成通知; execute_poll 留 NULL)。
            // 用实例成员地址而非函数级 static: 同一动态库多实例并存时
            // 每个实例各自持有稳定地址, 不共享可变静态存储。
            return engine->capOpToken();
        }

        if (op == "unload") {
            std::string name;
            if (!argStr("name", name) || name.empty()) {
                return setErr("interpreter.js unload: name (string) required");
            }
            // done 在各个实例真正卸载之后 (JS 线程执行注册回滚与定时器清理) 触发
            engine->unloadScriptAsync(name, *notify);
            return engine->capOpToken();
        }

        {
            std::string capId{
                method && method->data ? method->data : "",
                method ? static_cast<size_t>(method->size) : 0
            };
            std::string _msg
                = fmt::format("interpreter.js ({}): unknown op `{}`", capId, op);
            setErr(_msg.c_str());
        }
        return nullptr;
    } catch (...) {
        // 异常分类上报 + 尽力设置 error_out (主程序按 OP_FAILED 处理)
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        });
        if (error_out) {
            const PluginxxHost* errHost = engine != nullptr ? engine->host() : caller_host;
            if (errHost != nullptr) {
                *error_out = agentxx::plugin::PluginString::fromCstr(
                    errHost,
                    "interpreter.js: internal exception"
                );
            }
        }
        return nullptr;
    }
}

// =====================================================================
// 形态 "js" 的运行器 (kind_validate / kind_load / kind_unload)
// =====================================================================
//
// 主程序加载一个 `kind: js` 的插件时不再要动态库: 它把插件目录交给本引擎,
// 本引擎执行目录里的 plugin.js。脚本里的注册挂到**调用方插件实例**上
// (`caller_host` 就是那个插件的 host 视图), 所以卸载那个插件时注册整批撤销。
//
// 载荷与回答见 `pluginxx/api/kinds.h`: 请求带 `action` / `kind` / `id` / `path` /
// `version` / `instance`; 回答 `{"ok":true}` 或 `{"ok":false,"error":"..."}`。

namespace {

/// 本引擎登记的能力与形态都在这个命名空间下 (清单名固定)
constexpr const char* kJsKindNamespace = "plugin.agentxx_javascript_engine.";

/// 形态能力的参数
struct JsKindArgs {
    std::string action;
    std::string kind;
    std::string id;
    std::string path;
    std::string version;
};

/// 脚本文件名 (插件目录下的入口脚本)
constexpr const char* kJsScriptFileName = "plugin.js";

/// 用主程序的 json 表读参数 (对转义 / 嵌套结构可靠)
bool readJsKindArgs(
    const PluginxxHost*                 selfHost,
    const PluginxxStringView*           argsJson,
    const agentxx::plugin::AgentInterfaces& iface,
    JsKindArgs&                         out,
    std::string&                        why
) {
    if (selfHost == nullptr || iface.json == nullptr || iface.json->json_get_string == nullptr) {
        why = "the host lacks the agentxx.agent.json interface";
        return false;
    }
    const std::string raw = argsJson != nullptr && argsJson->data
                                ? std::string{argsJson->data, static_cast<size_t>(argsJson->size)}
                                : std::string{"{}"};
    auto readField = [&](const char* key, std::string& value) -> bool {
        PluginxxString v{nullptr, 0};
        auto           argsSv = agentxx::plugin::PluginStringView::from(raw.data(), raw.size());
        auto           keySv  = agentxx::plugin::PluginStringView::from(key, std::strlen(key));
        iface.json->json_get_string(selfHost, &argsSv, &keySv, &v);
        if (v.data == nullptr) {
            return false;
        }
        value.assign(v.data, static_cast<size_t>(v.size));
        agentxx::plugin::PluginString::free(selfHost, &v);
        return true;
    };
    readField("action", out.action);
    readField("kind", out.kind);
    readField("id", out.id);
    readField("path", out.path);
    readField("version", out.version);
    if (out.id.empty() || out.path.empty()) {
        why = "the request must carry `id` and `path`";
        return false;
    }
    return true;
}

/// 回一条 `{"ok":...}` 回答 (payload 只在本次调用内有效, 框架会自己复制)
void answerKind(const PluginxxOperatorNotify& notify, const std::string& json) {
    if (!notify.done) {
        return;
    }
    auto sv = agentxx::plugin::PluginStringView::from(json.data(), json.size());
    notify.done(notify.host_ud, PLUGINXX_OPERATOR_OK, &sv);
}

/// 脚本路径: 插件目录 + plugin.js
std::string scriptPathOf(const std::string& dir) {
    return (std::filesystem::path{dir} / kJsScriptFileName).string();
}

} // namespace

/// 形态能力统一入口 (三条能力共用: 看请求里的 `action`)
/// - `validate`: 只看目录里有没有入口脚本, 不执行;
/// - `load`: 读脚本并交给引擎执行 (脚本里的注册挂到调用方实例上);
/// - `unload`: 卸载脚本 (撤销它的注册与定时器)。
static void* PLUGINXX_CALL jsKindStart(
    void*                         ctx,
    const PluginxxHost*           caller_host,
    const PluginxxStringView*     /*method*/,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    auto* engine = static_cast<JsEngine*>(ctx); ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        if (engine == nullptr || notify == nullptr || notify->done == nullptr) {
            if (error_out && caller_host != nullptr) {
                *error_out = agentxx::plugin::PluginString::fromCstr(
                    caller_host,
                    "js kind: invalid invoke"
                );
            }
            return nullptr;
        }
        // 本实例的句柄: 查接口表、分配堆字符串一律用它
        const PluginxxHost* selfHost = engine->host() != nullptr ? engine->host() : caller_host;
        // 脚本里的注册归属于**调用方插件实例** (主程序把目标插件交给这里)
        const PluginxxHost* scriptHost = caller_host != nullptr ? caller_host : selfHost;
        const agentxx::plugin::AgentInterfaces iface
            = agentxx::plugin::AgentInterfaces::query(selfHost);
        // 错误回答: 消息按 JSON 字符串转义后拼进 {"ok":false,"error":...}
        auto failJson = [&](const std::string& msg) {
            return fmt::format(
                R"_({{ "ok": false, "error": {} }})_",
                agentxx::plugin::jsonEscape(selfHost, iface.json, msg)
            );
        };
        JsKindArgs  args;
        std::string why;
        if (!readJsKindArgs(selfHost, args_json, iface, args, why)) {
            answerKind(*notify, failJson(why));
            return engine->capOpToken();
        }
        std::string action = args.action.empty() ? std::string{"load"} : args.action;
        if (action == "validate") {
            std::error_code ec;
            const auto      script = scriptPathOf(args.path);
            if (!std::filesystem::is_regular_file(script, ec)) {
                answerKind(
                    *notify,
                    R"({"ok":false,"error":"the plugin directory has no plugin.js"})"
                );
                return engine->capOpToken();
            }
            answerKind(*notify, R"({"ok":true})");
            return engine->capOpToken();
        }
        if (action == "load") {
            const auto     script = scriptPathOf(args.path);
            std::ifstream  f(script, std::ios::binary);
            if (!f) {
                answerKind(
                    *notify,
                    R"({"ok":false,"error":"cannot open plugin.js in the plugin directory"})"
                );
                return engine->capOpToken();
            }
            std::stringstream ss;
            ss << f.rdbuf();
            std::string code = ss.str();
            if (code.empty()) {
                answerKind(*notify, R"({"ok":false,"error":"plugin.js is empty"})");
                return engine->capOpToken();
            }
            engine->loadScriptAsync(scriptHost, args.id, script, code, *notify);
            return engine->capOpToken();
        }
        if (action == "unload") {
            engine->unloadScriptAsync(args.id, *notify);
            return engine->capOpToken();
        }
        answerKind(*notify, failJson(fmt::format("unknown action `{}`", action)));
        return engine->capOpToken();
    } catch (...) {
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        });
        if (error_out) {
            const PluginxxHost* errHost = engine != nullptr ? engine->host() : caller_host;
            if (errHost != nullptr) {
                *error_out = agentxx::plugin::PluginString::fromCstr(
                    errHost,
                    "js kind: internal exception"
                );
            }
        }
        return nullptr;
    }
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_create(
    const PluginxxHost*           host,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    // C ABI 边界异常守卫: create = 构造上下文 + 注册事务 (旧版 create + start 合并);
    // 构造失败直接按失败通知, 主程序随后不再调 destroy (plugin_ctx 留空)。
    if (!host || !host->vtable || !plugin_ctx) {
        agentxx::plugin::detail::notifyLifecycleFailure(
            host,
            notify,
            err,
            "interpreter.js create: invalid arguments"
        );
        return;
    }
    // 可重入: 禁用后再启用走同一入口, 上下文复用, 只重跑注册事务
    if (*plugin_ctx == nullptr) {
        JsEngine* engine = nullptr;
        try {
            engine = new JsEngine();
            engine->setEngineHost(host);
        } catch (...) {
            ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
                if (engine) {
                    engine->guardLog(m);
                }
            });
            delete engine;
            agentxx::plugin::detail::notifyLifecycleFailure(
                host,
                notify,
                err,
                "interpreter.js create: out of memory"
            );
            return;
        }
        // COM 风格接口表查询: 一次性查询全部已知 IID (存入局部;
        // 不可用函数级 static —— 多实例加载时各主程序接口表指针不同)
        const agentxx::plugin::AgentInterfaces s_if = agentxx::plugin::AgentInterfaces::query(host);
        if (!s_if.capabilities || !s_if.capabilities->register_capability || !s_if.log) {
            engine->guardLog("interpreter.js create: host lacks capabilities/log interface");
            agentxx::plugin::detail::notifyLifecycleFailure(
                host,
                notify,
                err,
                "interpreter.js create: host lacks capabilities/log interface"
            );
            delete engine;
            return;
        }
        *plugin_ctx = engine; ///< 所有权移交主程序 (destroy 时取回归还)
    }
    jsEngineStart(*plugin_ctx, notify, err);
}

/// 引擎 start (start 事务): 创建 JSRuntime + 专用 JS 线程, 并注册
/// 能力 "interpreter.js"。
///
/// - create 阶段不启动线程/不注册: disable→enable 往返等价于一次 stop+start,
///   引擎线程与脚本上下文都按事务重建, 不存在"线程已存在但实例已停用"的中间态;
/// - 线程启动失败或能力注册失败 → 返回 NULL + error, 主程序回滚本次加载 (注册
///   失败时先停止刚启动的引擎, 不留线程/运行时残留);
/// - 重复 start: 引擎已运行时幂等成功, 能力注册在主程序侧按 owner+名称去重。
/// - **能力登记走异步形态**: start 事务可能跑在主程序的插件执行线程上, 在那里同步等
///   完成回调会与"回调投回这条线程"互等; 所以入口返回 provider 句柄、结论在
///   [jsCapRegDone] 里交回。

/// start 事务的步骤状态 (堆对象; 最后一步回调里释放)
///
/// start 按步骤连接起来: 登记 4 条能力 (`interpreter.js` / `kind_validate` /
/// `kind_load` / `kind_unload`) → 登记形态 `js` → 完成。每步都是异步登记,
/// 上一步的完成回调发起下一步。
///
/// 只存一份 `notify` 拷贝, 不在这里持有生命周期凭据: 凭据在完成回调里现构造,
/// 这样"入口最后没受理"时不会提前发一次 done。
struct JsStartState {
    JsEngine*              engine = nullptr;
    PluginxxOperatorNotify notify{};
    int                    step   = 0;
};

static void jsStartAdvance(JsStartState* st);

/// 最后一步 (形态登记) 的收尾
static void PLUGINXX_CALL
    jsStartDone(void* ud, int32_t status, const PluginxxStringView* payload);

/// 一步登记完成: 失败 → 停引擎 + 交 FAILED; 成功 → 下一步
static void PLUGINXX_CALL
    jsStartStepDone(void* ud, int32_t status, const PluginxxStringView* payload) {
    std::unique_ptr<JsStartState> st(static_cast<JsStartState*>(ud));
    if (!st || !st->engine) {
        return;
    }
    if (status != PLUGINXX_OPERATOR_OK) {
        std::string reason = "interpreter.js start: capability registration failed";
        if (payload && payload->data && payload->size > 0) {
            reason.assign(payload->data, static_cast<size_t>(payload->size));
        }
        auto       later = agentxx::plugin::finishLater(&st->notify);
        JsEngine*  engine = st->engine;
        engine->guardLog(reason.c_str());
        // start 事务失败: 撤销本事务已启动的引擎线程 (destroy 随后会等待收尾完成,
        // 不留线程/运行时残留)
        engine->requestStop(nullptr);
        later.failed(reason);
        return;
    }
    ++st->step;
    jsStartAdvance(st.release());
}

/// 发起当前这一步的登记
static void jsStartAdvance(JsStartState* st) {
    if (st == nullptr) {
        return;
    }
    auto fail = [](JsStartState* state, std::string reason) {
        std::unique_ptr<JsStartState> holder{state};
        auto                          later = agentxx::plugin::finishLater(&holder->notify);
        if (holder->engine) {
            holder->engine->guardLog(reason.c_str());
            holder->engine->requestStop(nullptr);
        }
        later.failed(reason);
    };
    JsEngine*                           engine = st->engine;
    const PluginxxHost*                 host   = engine->host();
    const agentxx::plugin::AgentInterfaces  iface  = agentxx::plugin::AgentInterfaces::query(host);
    if (!iface.capabilities || !iface.capabilities->register_capability) {
        fail(st, "interpreter.js start: host lacks capabilities interface");
        return;
    }
    // 能力登记表 (顺序即登记顺序)
    struct Step {
        const char*                      id;
        PluginxxCapabilityStartFunction  fn;
    };
    static const Step kSteps[] = {
        {"interpreter.js", &jsCapStart},
        {"kind_validate",  &jsKindStart},
        {"kind_load",      &jsKindStart},
        {"kind_unload",    &jsKindStart},
    };
    const int stepCount = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));
    if (st->step < stepCount) {
        const Step& step = kSteps[st->step];
        auto        idSv = agentxx::plugin::PluginStringView::fromCstr(step.id);
        PluginxxCapabilitySpec spec{};
        spec.version     = PLUGINXX_API_VERSION;
        spec.struct_size = sizeof(PluginxxCapabilitySpec);
        spec.id          = idSv;
        spec.impls       = PLUGINXX_CAPABILITY_IMPLEMENTATIONS_ONE;
        spec.merge       = PLUGINXX_CAPABILITY_MERGE_NONE;
        spec.phases      = PLUGINXX_CAPABILITY_PHASE_MASK_IMPLEMENTATION;
        spec.phase       = PLUGINXX_CAPABILITY_PHASE_IMPLEMENTATION;
        spec.run_start   = step.fn;
        spec.cancel      = nullptr;
        spec.user_data   = engine;
        PluginxxString regErr{};
        auto*          handle = iface.capabilities->register_capability(
            host,
            nullptr,
            &spec,
            &jsStartStepDone,
            st,
            &regErr
        );
        if (handle == nullptr) {
            std::string reason = regErr.data
                                     ? std::string{regErr.data, static_cast<size_t>(regErr.size)}
                                     : fmt::format(
                                           "interpreter.js start: registering `{}` was not "
                                           "accepted",
                                           step.id
                                       );
            if (regErr.data) {
                agentxx::plugin::PluginString::free(host, &regErr);
            }
            fail(st, std::move(reason));
            return;
        }
        if (regErr.data) {
            agentxx::plugin::PluginString::free(host, &regErr);
        }
        return; ///< 结论在 jsStartStepDone 里交回
    }
    // 最后一步: 登记形态 `js` (接管框架预置的脚本形态)
    auto* kinds = pluginxx::queryInterface<PluginxxKindInterface>(host, PLUGINXX_INTERFACE_KIND);
    if (kinds == nullptr || kinds->register_kind == nullptr) {
        fail(st, "interpreter.js start: host does not implement the plugin kind table");
        return;
    }
    const std::string specJson = fmt::format(
        "{{\"kind\":\"js\",\"requiresPluginAbi\":false,\"interfaceVersion\":1,"
        "\"minInterfaceVersion\":1,\"loadCapability\":\"{}kind_load\","
        "\"unloadCapability\":\"{}kind_unload\","
        "\"validateCapability\":\"{}kind_validate\","
        "\"describe\":\"JS script (QuickJS)\",\"overrideBuiltin\":true}}",
        kJsKindNamespace,
        kJsKindNamespace,
        kJsKindNamespace
    );
    auto           specSv = agentxx::plugin::PluginStringView::from(specJson.data(), specJson.size());
    PluginxxString regErr{};
    auto*          handle
        = kinds->register_kind(host, &specSv, &jsStartDone, st, &regErr);
    if (handle == nullptr) {
        std::string reason = regErr.data
                                 ? std::string{regErr.data, static_cast<size_t>(regErr.size)}
                                 : std::string{"interpreter.js start: registering kind `js` was "
                                               "not accepted"};
        if (regErr.data) {
            agentxx::plugin::PluginString::free(host, &regErr);
        }
        fail(st, std::move(reason));
        return;
    }
    if (regErr.data) {
        agentxx::plugin::PluginString::free(host, &regErr);
    }
}

/// 形态登记收尾 (最后一步): 记位 + 交 OK
/// - 失败: 停掉本次刚起的引擎, 交 FAILED
static void PLUGINXX_CALL
    jsStartDone(void* ud, int32_t status, const PluginxxStringView* payload) {
    std::unique_ptr<JsStartState> st(static_cast<JsStartState*>(ud));
    if (!st || !st->engine) {
        return;
    }
    auto later = agentxx::plugin::finishLater(&st->notify);
    if (status != PLUGINXX_OPERATOR_OK) {
        std::string reason = "interpreter.js start: registering kind `js` failed";
        if (payload && payload->data && payload->size > 0) {
            reason.assign(payload->data, static_cast<size_t>(payload->size));
        }
        st->engine->guardLog(reason.c_str());
        st->engine->requestStop(nullptr);
        later.failed(reason);
        return;
    }
    st->engine->setCapabilityRegistered(true);
    st->engine->logAt(2, "agentxx_javascript_engine started (QuickJS interpreter.js + kind js)");
    later.ok();
}

static void PLUGINXX_CALL jsEngineStart(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    auto* engine = static_cast<JsEngine*>(plugin_ctx); ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        // 失败路径的统一收尾: 写 error_out 并当场交回失败通知 (调用 -> 恰好一次 done)
        auto setErr = [&](const char* msg) {
            agentxx::plugin::detail::notifyLifecycleFailure(
                engine != nullptr ? engine->host() : nullptr,
                notify,
                error_out,
                msg
            );
        };
        if (!engine || !notify || !notify->done) {
            return setErr("interpreter.js start: invalid lifecycle call");
        }
        if (!engine->start()) {
            return setErr("interpreter.js start: JS runtime init failed");
        }
        const PluginxxHost*                host  = engine->host();
        const agentxx::plugin::AgentInterfaces iface = agentxx::plugin::AgentInterfaces::query(host);
        if (!iface.capabilities || !iface.capabilities->register_capability) {
            engine->requestStop(nullptr);
            return setErr("interpreter.js start: host lacks capabilities interface");
        }
        if (engine->capabilityRegistered()) {
            // 重复 start (幂等): 能力与形态仍由本实例持有, 主程序尚未撤销
            if (iface.log && iface.log->log) {
                auto loadedSv = agentxx::plugin::PluginStringView::fromCstr(
                    "agentxx_javascript_engine started (QuickJS interpreter.js + kind js)"
                );
                iface.log->log(host, 2, &loadedSv);
            }
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
            return; ///< 同步完成 (没有要等的事)
        }
        {
            // 登记事务: `interpreter.js` (C++ 壳的旧路径) + 形态 `js` 的三条能力,
            // 最后登记形态本身。全部是异步登记, 由 jsStartAdvance 逐步推进;
            // 失败时停掉本次刚起的引擎并交 FAILED (主程序回滚本次加载)。
            auto* state = new (std::nothrow) JsStartState{engine, *notify, 0};
            if (state == nullptr) {
                engine->requestStop(nullptr);
                return setErr("interpreter.js start: out of memory");
            }
            jsStartAdvance(state);
            return;
        }
    } catch (...) {
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        });
        if (notify && notify->done) {
            auto errSv
                = agentxx::plugin::PluginStringView::fromCstr("interpreter.js start: exception");
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &errSv);
        }
        return;
    }
}

/// 引擎 stop (stop 事务): 停止 JS 线程并释放 runtime。
///
/// - 立即拒绝新任务: 之后到达的能力调用/工具执行一律失败, 不再排队;
/// - 队列中尚未开始的任务按取消终结 (不执行插件 JS 代码); 已经开始的执行
///   由 drivePromise 观察 stop 标志后按取消完成;
/// - JS 线程的 join 与 JS_FreeRuntime 交给收尾线程执行 (不能在 IO 线程直接
///   join: JS 线程可能在主程序 vtable 调用中等待 IO 线程), done 在收尾完成后
///   从收尾线程上报 (完成通知允许来自任意线程)。
static void PLUGINXX_CALL jsEngineStop(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    auto* engine = static_cast<JsEngine*>(plugin_ctx); ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        if (!engine || !notify || !notify->done) {
            agentxx::plugin::detail::notifyLifecycleFailure(
                engine != nullptr ? engine->host() : nullptr,
                notify,
                error_out,
                "interpreter.js stop: invalid lifecycle call"
            );
            return;
        }
        PluginxxOperatorNotify ntfCopy = *notify;
        // 能力注册由主程序在停用/卸载时统一撤销 (detachInstanceRegistrations /
        // detachAll), 这里只清本实例的幂等标记。
        engine->setCapabilityRegistered(false);
        engine->requestStop([engine, ntfCopy]() mutable {
            ntfCopy.done(ntfCopy.host_ud, PLUGINXX_OPERATOR_OK, nullptr);
        });
        // 已受理: 完成通知在收尾线程发出 (幂等重复 stop 同样成立)
        return;
    } catch (...) {
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        });
        if (notify && notify->done) {
            auto errSv
                = agentxx::plugin::PluginStringView::fromCstr("interpreter.js stop: exception");
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &errSv);
        }
        return;
    }
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_stop(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    jsEngineStop(plugin_ctx, notify, err);
}

extern "C" PLUGINXX_EXPORT void* agentxx_agent_plugin_mount(
    void*                              plugin_ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    err
) {
    return agentxx::plugin::guardCall(
        [](const char* m) noexcept {
            (void)m;
        },
        static_cast<void*>(nullptr),
        [&]() -> void* {
            auto* engine = static_cast<JsEngine*>(plugin_ctx);
            if (!engine) {
                agentxx::plugin::PluginString::set(
                    nullptr,
                    err,
                    "interpreter.js mount: null context"
                );
                return nullptr;
            }
            if (!notify) {
                agentxx::plugin::PluginString::set(
                    engine->host(),
                    err,
                    "interpreter.js mount: notify required"
                );
                return nullptr;
            }
            // 登记挂载作用域: 已登记的脚本会为这个 agent 各建一份实例;
            // per-agent 状态带回主程序, unmount 时原样交回 (卸载时靠它定位作用域)
            auto  scope = JsEngine::mountScopeOf(spec);
            auto* handle = new JsEngine::ScopeHandle{scope};
            engine->attachMountScope(scope);
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
            return handle;
        }
    );
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_unmount(
    void*                         plugin_ctx,
    void*                         mount_ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    agentxx::plugin::guardCallVoid(
        [](const char* m) noexcept {
            (void)m;
        },
        [&]() {
            // 注销该 agent 的脚本实例: 工具/权限/提示词/订阅由主程序按挂载记录撤销,
            // 这里只收拾 JS 侧 (每个实例一份 JSContext + 定时器)
            auto* engine = static_cast<JsEngine*>(plugin_ctx);
            auto* handle = static_cast<JsEngine::ScopeHandle*>(mount_ud);
            if (engine && handle) {
                engine->detachMountScope(handle->scope);
            }
            delete handle;
            if (notify && notify->done) {
                notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
            }
        }
    );
    (void)err;
}

extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_destroy(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    auto* engine = static_cast<JsEngine*>(plugin_ctx);
    // C ABI 边界异常守卫: 销毁回调 (同步等待停止收尾 = 停线程 + 释放 runtime)
    // 异常不得外泄, 否则 JS 线程/runtime 泄漏且主程序卸载流程被打断;
    // 先借本实例主程序句柄加载日志闭包再 delete (delete 后不得访问成员)
    const PluginxxHost*     ownHost = engine ? engine->host() : nullptr;
    const PluginxxLogInterface* ownLog  = nullptr;
    if (ownHost && ownHost->vtable && ownHost->vtable->query_interface) {
        auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_INTERFACE_LOG);
        ownLog
            = static_cast<const PluginxxLogInterface*>(ownHost->vtable->query_interface(ownHost, &iidSv)
            );
    }
    agentxx::plugin::guardCallVoid(
        [ownHost, ownLog](const char* m) noexcept {
            agentxx::plugin::logTo(ownHost, ownLog, 4, "agentxx_javascript_engine", m);
        },
        [engine]() noexcept {
            delete engine;
        }
    ); // 停止 JS 线程并释放 runtime
    // 释放完成即交回通知 (主程序收到后才会在工作线程 dlclose)
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    (void)err;
}

// =====================================================================
// client 侧入口 (同一动态库双入口)
//
// 与 agent 侧完全同一套引擎: 线程 / 运行时 / 实例 / 定时器 / 停止收尾共用, 只有
// 桥与实例作用域按侧分流 (见 [JsEngine::Side])。client 表成员不带作用域, 因此
// 一份脚本一个实例, 没有 mount/unmount 入口。
// =====================================================================

extern "C" PLUGINXX_EXPORT int32_t agentxx_client_plugin_get_info(PluginxxInfo* out) {
    return agentxx::plugin::detail::fillClientPluginInfo(
        out,
        "agentxx_javascript_engine",
        "1.0.0",
        "JS interpreter plugin (QuickJS): hosts type:js plugins (client side)"
    );
}

extern "C" PLUGINXX_EXPORT void agentxx_client_plugin_create(
    const PluginxxHost*           host,
    void**                        plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    // 与 agent 侧同一套 create (= 构造 + 注册事务), 只是引擎按 client 侧分流
    if (!host || !host->vtable || !plugin_ctx) {
        agentxx::plugin::detail::notifyLifecycleFailure(
            host,
            notify,
            err,
            "interpreter.js create: invalid arguments"
        );
        return;
    }
    // 可重入: 禁用后再启用走同一入口, 上下文复用, 只重跑注册事务
    if (*plugin_ctx == nullptr) {
        JsEngine* engine = nullptr;
        try {
            engine = new JsEngine(JsEngine::Side::Client);
            engine->setEngineHost(host);
        } catch (...) {
            ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
                if (engine) {
                    engine->guardLog(m);
                }
            });
            delete engine;
            agentxx::plugin::detail::notifyLifecycleFailure(
                host,
                notify,
                err,
                "interpreter.js create: out of memory"
            );
            return;
        }
        // 引擎自身要用的通用表 (日志 / JSON 参数解析 / 能力注册) 必须存在
        const agentxx::plugin::ClientInterfaces s_if = agentxx::plugin::ClientInterfaces::query(host);
        const ::PluginxxCapabilitiesInterface*  caps
            = pluginxx::queryInterface<::PluginxxCapabilitiesInterface>(
                host,
                PLUGINXX_INTERFACE_CAPABILITIES
            );
        if (!s_if.log || !s_if.json || !caps) {
            engine->guardLog("interpreter.js create: host lacks log/json/capabilities interface");
            agentxx::plugin::detail::notifyLifecycleFailure(
                host,
                notify,
                err,
                "interpreter.js create: host lacks log/json/capabilities interface"
            );
            delete engine;
            return;
        }
        *plugin_ctx = engine; ///< 所有权移交主程序 (destroy 时取回归还)
    }
    jsEngineStart(*plugin_ctx, notify, err);
}

extern "C" PLUGINXX_EXPORT void PLUGINXX_CALL agentxx_client_plugin_stop(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    jsEngineStop(plugin_ctx, notify, err);
}

extern "C" PLUGINXX_EXPORT void agentxx_client_plugin_destroy(
    void*                         plugin_ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               err
) {
    auto* engine = static_cast<JsEngine*>(plugin_ctx);
    const PluginxxHost*     ownHost = engine ? engine->host() : nullptr;
    const PluginxxLogInterface* ownLog  = nullptr;
    if (ownHost && ownHost->vtable && ownHost->vtable->query_interface) {
        auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_INTERFACE_LOG);
        ownLog
            = static_cast<const PluginxxLogInterface*>(ownHost->vtable->query_interface(ownHost, &iidSv)
            );
    }
    agentxx::plugin::guardCallVoid(
        [ownHost, ownLog](const char* m) noexcept {
            agentxx::plugin::logTo(ownHost, ownLog, 4, "agentxx_javascript_engine", m);
        },
        [engine]() noexcept {
            delete engine;
        }
    );
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    (void)err;
}
