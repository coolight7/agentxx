#pragma once

/// JS 引擎对象 (JsEngine) 声明
///
/// 实现按职责分文件 (均在插件目录下):
/// - js_engine_runtime.cpp: 工具执行 / 事件回调与实例上下文释放
/// - js_engine_capability.cpp: 能力行、图节点与能力桥
/// - js_engine_agent_bridge.cpp: agent 侧 bridgeCall (magic 分派)
/// - js_engine_net_bridge.cpp: 网络桥 netBridgeCall
/// - js_engine_client_bridge.cpp: client 侧 bridgeCall
/// - js_engine_callbacks.cpp: client 内容生成、回答凭据与脚本回调
/// - js_engine_entry.cpp: 插件入口与 type:js 形态运行器
#include "js_engine_shared.h"
#include "js_value_util.h"

class JsEngine {
public:

    /// 引擎生命周期状态 (create 只构造; runtime 与 JS 线程属于 start 事务)
    enum class State {
        Stopped,  ///< 未启动或已完全停止 (无 JS 线程、无 runtime、无收尾线程)
        Running,  ///< 运行中: 接受 post
        Stopping, ///< 停止中: 拒绝新 post, 收尾线程正在 join JS 线程/释放 runtime
    };

    /// 本引擎服务的插件侧
    ///
    /// - 同一动态库导出两套入口 (`agentxx_agent_plugin_*` / `agentxx_client_plugin_*`),
    ///   各自 `new JsEngine(Side)`
    /// - 引擎内部只有**桥**与**实例作用域**按侧区分; JS 线程、runtime、实例表、
    ///   定时器、停止收尾全部共用一套
    enum class Side {
        Agent,  ///< agent 侧: 脚本用 agent 表, 每个 agent 挂载一份实例
        Client, ///< client 侧: 脚本用 client 表, 没有挂载作用域 (一份脚本一个实例)
    };

    explicit JsEngine(Side side = Side::Agent) :
        side_(side) {}

    /// 本引擎服务的插件侧
    Side side() const noexcept {
        return side_;
    }

    /// 是否 client 侧 (桥与实例作用域按它分流)
    bool isClientSide() const noexcept {
        return side_ == Side::Client;
    }

    /// 析构: 只处理已经安全停止 (或可以同步收尾) 的对象。
    /// 主程序协议要求 destroy 前 stop 已完成, 正常路径此处是空操作。
    ~JsEngine() {
        stopAndWait();
        // 还活着的实例不得再指向本对象 (稍后析构时不能再碰 runtime)
        for (auto& w : knownInstances_) {
            if (auto p = w.lock()) {
                p->engine = nullptr;
            }
        }
        knownInstances_.clear();
        // 停止后再无主程序回调, 残留的回调登记可以安全释放
        // (未收到终态的任务在插件 stop 时已被主程序取消, 事件到此为止)
        std::set<JsCallbackHook*> rest;
        {
            std::lock_guard<std::mutex> lk(callbackMtx_);
            rest.swap(callbackHooks_);
        }
        for (auto* hook : rest) {
            delete hook;
        }
    }

    // ==================== 生命周期 (start / stop) ====================

    // ==================== 挂载作用域 (每个 agent 一份) ====================

    /// 一个挂载作用域: agent 标识 + 挂载序号 (序号防 id 复用)
    struct MountScope {
        std::string key;     ///< 作用域键: `<agentId>#<seq>`
        std::string agentId; ///< agent 标识 (`root` / `sub:3` / `ext:qq:1` ...)
        uint64_t    seq = 0;
    };

    /// mount 返回的 per-agent 状态 (主程序原样交回 unmount)
    struct ScopeHandle {
        MountScope scope;
    };

    /// 从挂载参数生成作用域; 无效参数返回空 key
    static MountScope mountScopeOf(const AgentxxPluginAgentMountSpec* spec) {
        MountScope sc;
        if (!spec || !spec->agent_id.data || spec->agent_id.size == 0) {
            return sc;
        }
        sc.agentId.assign(spec->agent_id.data, static_cast<size_t>(spec->agent_id.size));
        sc.seq = spec->mount_seq;
        sc.key = fmt::format("{}#{}", sc.agentId, sc.seq);
        return sc;
    }

    /// client 侧的固定伪作用域
    ///
    /// client 表成员签名里没有 `PluginxxScopeRef`, 但实例键要区分脚本与挂载位置。
    /// 这里给一个固定键 `client`, agentId 留空 —— `JsPluginCtx::scope()` 因此返回
    /// `nullptr`, 所有表调用都按"无作用域"处理 (与 C++ client 插件一致)。
    static MountScope clientScope() {
        MountScope sc;
        sc.key = "client";
        return sc;
    }

    /// 登记挂载作用域, 并为每个已登记脚本建一份该 agent 的实例
    /// - **仅 io 线程调用** (来自插件的 mount 回调)
    /// - 重复挂载同一作用域幂等; 实例创建投递到 JS 线程执行, 不阻塞 mount
    void attachMountScope(const MountScope& scope) {
        if (scope.key.empty() || scopes_.contains(scope.key)) {
            return;
        }
        const std::string key = scope.key;
        scopes_.emplace(key, scope);
        logAt(2, fmt::format(
                      "interpreter.js: mount scope {} (scripts={}, scopes={})",
                      key,
                      scripts_.size(),
                      scopes_.size()
        )
                      .c_str());
        // 每个脚本都为本 agent 建一份实例 (脚本的全局状态因此按 agent 隔离)
        for (const auto& [name, entry] : scripts_) {
            (void)name;
            post([this, entryCopy = entry, scopeCopy = scope]() {
                std::string err;
                if (createInstanceOnJsThread(entryCopy, scopeCopy, err) != 0) {
                    logAt(3, fmt::format(
                                  "interpreter.js: create instance `{}`@{} failed: {}",
                                  entryCopy.name,
                                  scopeCopy.key,
                                  err
                    )
                                  .c_str());
                }
            });
        }
    }

    /// 注销挂载作用域并销毁该 agent 的全部脚本实例
    /// - **仅 io 线程调用** (来自插件的 unmount 回调)
    /// - 主程序已按挂载记录撤销工具/权限/提示词等注册, 这里只收拾 JS 侧
    void detachMountScope(const MountScope& scope) {
        if (scope.key.empty() || !scopes_.contains(scope.key)) {
            return;
        }
        const std::string key = scope.key;
        scopes_.erase(key);
        logAt(2, fmt::format(
                      "interpreter.js: unmount scope {} (scopes={})",
                      key,
                      scopes_.size()
        )
                      .c_str());
        post([this, key]() {
            destroyScopeInstancesOnJsThread(key);
        });
    }

    /// 引擎是否运行中 (JS 线程存活, 接受新任务)
    bool running() const {
        std::lock_guard<std::mutex> lk(lifecycleMtx_);
        return state_ == State::Running;
    }

    /// 引擎是否正在停止或已停止: 队列任务不再执行插件 JS 代码, 只按终态终结
    bool stopping() const {
        return !running();
    }

    /// 启动引擎: 创建 JSRuntime 与专用 JS 线程 (start 事务)
    /// - 幂等: 已运行时返回 true;
    /// - 上一次停止的收尾线程必须先结束 (主程序协议: stop 完成才会再次 start),
    ///   否则等待其退出后重建, 不共享已释放的 runtime/线程;
    /// - 失败 (runtime 创建失败) 返回 false 并保持停止状态, 可再次尝试。
    bool start() {
        joinStopper(); // 无锁等待: 收尾线程退出前不得重建 runtime/线程
        std::lock_guard<std::mutex> lk(lifecycleMtx_);
        if (state_ == State::Running) {
            return true;
        }
        rt_ = JS_NewRuntime();
        if (!rt_) {
            return false;
        }
        JS_SetMemoryLimit(rt_, kMemoryLimit);
        JS_SetMaxStackSize(rt_, kStackLimit);
        JS_SetInterruptHandler(rt_, &JsEngine::interruptHandler, this);
        taskStart_ = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> qlk(mtx_);
            queue_.clear(); ///< 停止时已全部终结, 启动前不应有残留
            busy_ = false;  ///< 上一次线程退出时已复位, 这里防御性归零
            stop_.store(false, std::memory_order_release);
        }
        if (!thread_.start(
                [](void* self) -> void* {
                    static_cast<JsEngine*>(self)->jsThreadMain();
                    return nullptr;
                },
                this
            )) {
            state_ = State::Stopped;
            return false;
        }
        state_ = State::Running;
        return true;
    }

    /// 请求停止并异步等待收尾完成; `onStopped` 在停止真正完成后调用一次
    /// (可能来自收尾线程, 任意线程安全)。
    ///
    /// - 立即生效: 这是最后一次接受新任务之前的状态, 之后 post() 一律失败;
    /// - 队列中尚未开始的 JS 任务按取消/失败终结, 不再执行插件 JS 代码
    ///   (见各任务的 `stopping()` 前置检查);
    /// - 不在调用线程 join JS 线程: JS 线程可能正阻塞在主程序 vtable 调用
    ///   (ioCallSync 等待 IO 线程) 上, 而 stop 由 IO 线程调用, 直接 join 会
    ///   自锁; 因此 join 与 JS_FreeRuntime 交给独立收尾线程;
    /// - 幂等: 停止中重复调用只追加完成回调。
    void requestStop(std::function<void()> onStopped = nullptr) {
        std::vector<std::function<void()>> completed;
        bool                               spawnStopper = false;
        bool                               finishInline = false;
        {
            std::lock_guard<std::mutex> lk(lifecycleMtx_);
            if (onStopped) {
                stopCompletions_.push_back(std::move(onStopped));
            }
            if (state_ == State::Stopped) {
                // 已完全停止: 立即完成 (重复 stop 的快速路径)
                completed.swap(stopCompletions_);
            } else if (state_ == State::Running) {
                state_ = State::Stopping;
                // 引擎停止: 脚本登记与挂载作用域一并清空
                // - JS 插件的注册随引擎挂载记录撤销, 脚本实例随 JS 线程退出释放
                // - 重新 start 时插件会重新 load, 旧登记留着会让 load 命中
                //   "plugin already loaded" (disable/enable 轮次会直接失败)
                scripts_.clear();
                scopes_.clear();
                {
                    std::lock_guard<std::mutex> qlk(mtx_);
                    stop_.store(true, std::memory_order_release); ///< post() 从这里起拒绝新任务
                    // JS 线程空闲 (没有在手中的任务、队列为空) 时, 停止标志生效后
                    // 它只会走线程退出清理路径 (不调用主程序 vtable), 因此可以在
                    // 调用线程直接收尾: 省一次线程切换, 也让 stop→start 紧邻的
                    // 生命周期事务保持确定顺序。
                    finishInline = !busy_ && queue_.empty();
                }
                cv_.notify_all();
                if (!finishInline) {
                    spawnStopper = true;
                }
            }
            // state_ == Stopping: 由收尾线程在下一轮完成回调中取走
        }
        if (finishInline) {
            finishStop(); ///< 空队列 join 立即返回; 完成后派发全部完成回调
            return;
        }
        if (spawnStopper) {
            try {
                std::lock_guard<std::mutex> lk(lifecycleMtx_);
                stopper_ = std::thread([this]() noexcept {
                    finishStop();
                });
            } catch (...) {
                // 辅助线程创建失败 (资源耗尽): 退化为调用线程同步收尾,
                // 保证已接受的 stop 仍然终结, 不静默悬挂。
                guardLog("js engine: stop helper thread creation failed, stopping inline");
                finishStop();
            }
        }
        for (auto& fn : completed) {
            try {
                fn();
            } catch (...) {
            }
        }
    }

    /// 同步停止 (destroy/析构安全网): 触发停止并等待收尾线程完成
    void stopAndWait() {
        requestStop(nullptr);
        joinStopper();
    }

    /// 能力 "interpreter.js" 是否已由本实例注册 (start 事务幂等判定)。
    /// 主程序在禁用/卸载时统一撤销注册, 引擎 stop 时同步清位。
    bool capabilityRegistered() const {
        return capabilityRegistered_;
    }

    void setCapabilityRegistered(bool registered) {
        capabilityRegistered_ = registered;
    }

    void setEngineHost(const PluginxxHost* host) {
        engineHost_ = host;
        if (host && host->vtable && host->vtable->query_interface) {
            auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_INTERFACE_LOG);
            logInterface_
                = static_cast<const PluginxxLogInterface*>(host->vtable->query_interface(host, &iidSv));
        }
    }

    /// 守卫异常日志 (noexcept; 经本实例主程序接口表输出 —— 多实例约定:
    /// 不读任何全局, 日志归属精确到本引擎实例)
    void guardLog(const char* msg) const noexcept {
        agentxx::plugin::logTo(
            engineHost_,
            logInterface_,
            4,
            "agentxx_javascript_engine",
            msg ? msg : ""
        );
    }

    /// 普通运行日志 (level: 1=trace 2=info 3=warn 4=error)
    void logAt(int level, const char* msg) const noexcept {
        agentxx::plugin::logTo(
            engineHost_,
            logInterface_,
            level,
            "agentxx_javascript_engine",
            msg ? msg : ""
        );
    }

    /// 守卫日志闭包工厂 (捕获 this; 供静态回调内 guardCall 使用)
    auto guardLogger() const noexcept {
        return [this](const char* msg) noexcept {
            guardLog(msg);
        };
    }

    /// JS 运行时插件主程序句柄 (供静态桥回调读取; 可空)
    const PluginxxHost* host() const {
        return engineHost_;
    }

    /// 能力 "load" 的活动 op 占位句柄 (每实例独立; 仅作不透明非空 token)
    void* capOpToken() {
        return &capOpToken_;
    }

private:

    /// 主程序 log 接口表缓存 (setEngineHost 加载; 随实例生死)
    const PluginxxLogInterface* logInterface_ = nullptr;

public:

    // ==================== 脚本 / 实例 / 挂载作用域 ====================

    /// 已交给引擎的一份脚本 (进程级登记; 仅 io 线程访问)
    /// - 一个脚本在**每个挂载作用域**各有一份实例 (`plugins_` 里以实例键区分)
    struct ScriptEntry {
        std::string         name;
        std::string         path;
        std::string         code;
        const PluginxxHost* host = nullptr; ///< 调用方 (JS 插件薄壳) 的主程序句柄
    };

    /// 实例键分隔符: 脚本名里没有 `@`, 作用域键是 `agentId#seq`
    static constexpr char kInstanceKeySep = '@';

    /// 实例键前缀 (脚本名 + 分隔符)
    static std::string instanceKeyPrefix(std::string_view name) {
        std::string out{name};
        out.push_back(kInstanceKeySep);
        return out;
    }

    /// 实例键: 脚本名 + 分隔符 + 作用域键
    static std::string instanceKeyOf(std::string_view name, std::string_view scopeKey) {
        std::string out{name};
        out.push_back(kInstanceKeySep);
        out.append(scopeKey);
        return out;
    }

    /// 能力 op 失败收尾 (完成通知一次 + 错误文本)
    static void failNotify(const PluginxxOperatorNotify& notify, const std::string& msg) {
        if (!notify.done) {
            return;
        }
        auto errSv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
        notify.done(notify.host_ud, PLUGINXX_OPERATOR_FAILED, &errSv);
    }

    /// 登记脚本并给当前每个挂载作用域建实例; 完成通知在 JS 线程发出
    /// - **仅 io 线程调用** (能力 load)
    /// - 脚本先入 `scripts_`: 之后再挂载的 agent 由 [attachMountScope] 补建实例
    void loadScriptAsync(
        const PluginxxHost*           host,
        const std::string&            name,
        const std::string&            path,
        const std::string&            code,
        const PluginxxOperatorNotify& notify
    ) {
        if (scripts_.contains(name)) {
            failNotify(notify, fmt::format("plugin already loaded: {}", name));
            return;
        }
        ScriptEntry entry{name, path, code, host};
        scripts_.emplace(name, entry);
        // 作用域快照: JS 线程只认本次投递携带的列表, 不读 io 线程状态
        // - client 侧没有 agent 挂载: 固定一份伪作用域, 脚本顶层立即执行
        std::vector<MountScope> scopes;
        if (isClientSide()) {
            scopes.push_back(clientScope());
        } else {
            scopes.reserve(scopes_.size());
            for (const auto& [key, scope] : scopes_) {
                (void)key;
                scopes.push_back(scope);
            }
        }
        if (!post([this, entry, scopes, notify]() {
                if (stopping()) {
                    failNotify(notify, "interpreter.js engine stopped");
                    return;
                }
                std::string lastErr;
                for (const auto& scope : scopes) {
                    std::string err;
                    if (createInstanceOnJsThread(entry, scope, err) != 0) {
                        lastErr = err;
                    }
                }
                if (!lastErr.empty()) {
                    failNotify(notify, lastErr);
                    return;
                }
                std::string tools      = loadedToolsJsonOnJsThread(entry.name);
                std::string payloadStr = fmt::format(R"_({{"ok": true, "tools": {}}})_", tools);
                auto        resSv
                    = agentxx::plugin::PluginStringView::from(payloadStr.data(), payloadStr.size());
                notify.done(notify.host_ud, PLUGINXX_OPERATOR_OK, &resSv);
            })) {
            scripts_.erase(name);
            failNotify(notify, "interpreter.js engine stopped");
        }
    }

    /// 注销脚本及其全部实例; 完成通知在 JS 线程发出
    /// - **仅 io 线程调用** (能力 unload)
    void unloadScriptAsync(const std::string& name, const PluginxxOperatorNotify& notify) {
        scripts_.erase(name);
        if (!post([this, name, notify]() {
                destroyScriptInstancesOnJsThread(name);
                auto okSv = agentxx::plugin::PluginStringView::fromCstr("{\"ok\": true}");
                notify.done(notify.host_ud, PLUGINXX_OPERATOR_OK, &okSv);
            })) {
            failNotify(notify, "interpreter.js engine stopped");
        }
    }

    /// 已加载脚本的工具名 JSON 数组 (【必须在 JS 线程调用】)
    /// - 一份脚本在每个挂载作用域各有一份实例: 返回各实例工具名的并集
    std::string loadedToolsJsonOnJsThread(const std::string& name) {
        std::string       out    = "[";
        bool              first  = true;
        const std::string prefix = instanceKeyPrefix(name);
        const agentxx::plugin::AgentInterfaces iface
            = agentxx::plugin::AgentInterfaces::query(engineHost_);
        for (auto& [key, pctx] : plugins_) {
            if (!pctx || !pctx->ctx || key.rfind(prefix, 0) != 0) {
                continue;
            }
            for (auto& k : jsToolsSnapshot(pctx.get())) {
                if (!first) {
                    out += ",";
                }
                first = false;
                // 工具名可能含引号 / 反斜杠 / 控制字符: 走 JSON 转义
                out += agentxx::plugin::jsonEscape(engineHost_, iface.json, k);
            }
        }
        out += "]";
        return out;
    }

    /// 复制主程序给的字符串视图 (视图只在回调期间有效; 分配失败给空串)
    static std::string copyPluginString(const PluginxxStringView* view) noexcept {
        std::string out;
        try {
            if (view && view->data) {
                out.assign(view->data, static_cast<size_t>(view->size));
            }
        } catch (...) {
        }
        return out;
    }

    /// 抢占一次结算权: 只有把 `settled` 从 false 置 true 的一方得到 true
    static bool claimOnce(std::atomic<bool>& settled) noexcept {
        bool expected = false;
        return settled.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
    }

    /// 跨线程完成桥的投递结果 (见 [postBridgeSettle])
    enum class BridgePostResult {
        Posted,         ///< 已入队, 桥由 JS 线程的结算函数释放
        AlreadySettled, ///< 别的路径已结算, 本次不投递
        Stopped,        ///< 引擎已停止, 未入队, 桥由调用方按自己的所有权释放
    };

    /// 跨线程完成桥的投递 (任意线程)
    ///
    /// 主程序完成回调在 io 线程, 只复制结果; 桥的 `settled` 保证只有一条路径投递结算。
    /// `makeTask` 只在抢到结算权后调用, 返回交给 JS 线程的结算任务。
    template<typename Bridge, typename MakeTask>
    static BridgePostResult postBridgeSettle(Bridge* bridge, MakeTask&& makeTask) {
        if (bridge == nullptr || bridge->engine == nullptr
            || !claimOnce(bridge->settled)) {
            return BridgePostResult::AlreadySettled;
        }
        if (!bridge->engine->post(std::forward<MakeTask>(makeTask)())) {
            return BridgePostResult::Stopped;
        }
        return BridgePostResult::Posted;
    }

    /// 主程序工具完成 (任意线程): 复制结果并投递回 JS 线程 settle Promise。
    /// - 完成回调由主程序在调用方 IO 线程派发, 调用期间 caller/provider lease
    ///   均被持有, 因此 engine 与其 JS 线程必然存活。
    /// - 引擎已停止时 post 失败: 不触碰 JSValue, 只释放桥 (JSContext 即将整体释放)。
    static void PLUGINXX_CALL onCallToolDone(
        void*                     ud,
        int32_t                   status,
        const PluginxxStringView* result,
        const PluginxxStringView* metadata
    ) noexcept {
        auto* bridge = static_cast<JsCallBridge*>(ud);
        if (bridge == nullptr) {
            return;
        }
        std::string text = copyPluginString(result);
        std::string meta = copyPluginString(metadata);
        const auto  posted = postBridgeSettle(bridge, [&] {
            return [bridge, status, text = std::move(text), meta = std::move(meta)]() mutable {
                bridge->engine->settleCall(bridge, status, std::move(text), std::move(meta));
            };
        });
        if (posted == BridgePostResult::Stopped) {
            delete bridge;
        }
    }

    /// 【JS 线程】settle callTool Promise: OK → resolve(JSON/字符串),
    /// Canceled/FAILED → reject(Error(message))
    ///
    /// OK 的 resolve 形态:
    /// - 没有元数据: 正文能解析成 JSON 就给值, 否则给字符串 (老行为);
    /// - 有元数据 (工具报了附件等): 给对象 = 元数据 + `text` (正文);
    ///   元数据里已有 `text` 时不覆盖。脚本可直接读 `resp.attachments`。
    void settleCall(JsCallBridge* bridge, int32_t status, std::string text, std::string meta) {
        if (!bridge) {
            return;
        }
        JSContext* ctx = bridge->ctx;
        if (status == PLUGINXX_OPERATOR_OK) {
            JSValue out     = JS_UNDEFINED;
            JSValue metaVal = JS_UNDEFINED;
            if (!meta.empty()) {
                metaVal = JS_ParseJSON(ctx, meta.c_str(), meta.size(), "<call_tool_meta>");
                if (JS_IsException(metaVal)) {
                    JS_FreeValue(ctx, metaVal);
                    metaVal = JS_UNDEFINED;
                }
            }
            if (JS_IsObject(metaVal)) {
                JSValue hasText = JS_GetPropertyStr(ctx, metaVal, "text");
                const bool missing = JS_IsUndefined(hasText);
                JS_FreeValue(ctx, hasText);
                if (missing) {
                    JSValue textVal
                        = JS_ParseJSON(ctx, text.c_str(), text.size(), "<call_tool_text>");
                    if (JS_IsException(textVal)) {
                        JS_FreeValue(ctx, textVal);
                        textVal = JS_NewStringLen(ctx, text.data(), text.size());
                    }
                    // JS_SetPropertyStr 是 move 语义: 不再 Free textVal
                    JS_SetPropertyStr(ctx, metaVal, "text", textVal);
                }
                out     = metaVal;
                metaVal = JS_UNDEFINED;
            } else if (!JS_IsUndefined(metaVal)) {
                // 元数据不是对象 (插件违约): 丢掉元数据, 保持"正文"形态
                JS_FreeValue(ctx, metaVal);
                metaVal = JS_UNDEFINED;
            }
            if (JS_IsUndefined(out)) {
                out = JS_ParseJSON(ctx, text.c_str(), text.size(), "<call_tool>");
                if (JS_IsException(out)) {
                    JS_FreeValue(ctx, out);
                    out = JS_NewStringLen(ctx, text.data(), text.size());
                }
            }
            JSValue argv[1] = {out};
            JSValue rc      = JS_Call(ctx, bridge->resolve, JS_UNDEFINED, 1, argv);
            JS_FreeValue(ctx, rc);
            JS_FreeValue(ctx, out);
        } else {
            std::string msg = text;
            if (msg.empty()) {
                msg = status == PLUGINXX_OPERATOR_CANCELED ? "call_tool Canceled"
                                                            : "call_tool failed";
            }
            JSValue err = JS_NewError(ctx);
            JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, msg.c_str()));
            JSValue argv[1] = {err};
            JSValue rc      = JS_Call(ctx, bridge->reject, JS_UNDEFINED, 1, argv);
            JS_FreeValue(ctx, rc);
            JS_FreeValue(ctx, err);
        }
        JS_FreeValue(ctx, bridge->resolve);
        JS_FreeValue(ctx, bridge->reject);
        delete bridge;
    }

    /// 脚本侧表调用的完成回调 (**主程序 io 线程**): 复制结果 → 投递回 JS 线程结算
    /// - `ud` 是 **令牌** (引擎号 + 序号), 不是指针: 主程序可能把完成回调拖到引擎收尾之后,
    ///   按指针取会读到已释放的桥; 令牌查不到引擎就当无主调用丢弃
    static void PLUGINXX_CALL onTableOpDone(
        void*                     ud,
        int32_t                   status,
        const PluginxxStringView* payload
    ) noexcept {
        auto* token = static_cast<JsBridgeToken*>(ud);
        if (!token) {
            return;
        }
        JsEngine* const engine = token->engine;
        const uint64_t  id     = token->id;
        delete token; ///< 完成回调恰好一次, 令牌随它释放
        if (!engine) {
            return;
        }
        JsTableResult r;
        r.status = status;
        r.payload = copyPluginString(payload);
        engine->deliverTableOpResult(id, std::move(r));
    }

    /// 把一次表调用结果交给 JS 线程结算 (**任意线程**)
    /// - 取桥与入队在同一临界区: 桥要么被这条任务结算, 要么留给收尾处理
    void deliverTableOpResult(uint64_t id, JsTableResult r) noexcept {
        std::unique_lock<std::mutex> lk(mtx_);
        auto                         it = tableBridges_.find(id);
        if (it == tableBridges_.end()) {
            return; // 已由收尾结算并清理
        }
        auto keep = it->second;
        tableBridges_.erase(it);
        if (!claimOnce(keep->settled)) {
            return;
        }
        queue_.push_back([this, keep, r = std::move(r)]() mutable {
            settleTableOp(keep.get(), std::move(r));
            retiredBridges_.push_back(std::move(keep)); ///< 实引用留到安全点
        });
        lk.unlock();
        cv_.notify_one();
    }

    /// 登记一次在飞表调用 (**JS 线程**): 桥由引擎持有, 返回本次调用的键
    uint64_t addTableBridge(const std::shared_ptr<JsTableBridge>& bridge) {
        std::lock_guard<std::mutex> lk(mtx_);
        const uint64_t              id = ++nextBridgeId_;
        bridge->id                     = id;
        tableBridges_.emplace(id, bridge);
        return id;
    }

    /// 撤下未受理的桥 (**JS 线程**): 没有完成回调会回来
    void removeTableBridge(uint64_t id) {
        std::lock_guard<std::mutex> lk(mtx_);
        tableBridges_.erase(id);
    }

    /// 把已结算的桥留到安全点再释放 (**JS 线程**)
    /// - 桥持有实例强引用, 立即释放可能在续体还没跑完时析构实例
    void retireTableBridge(std::shared_ptr<JsTableBridge> bridge) {
        retiredBridges_.push_back(std::move(bridge));
    }

    /// 已释放实例留下、尚未真正释放的 JSContext (仅 JS 线程访问)
    /// - 实例析构时可能还有 promise 续体排在队列里, 它们指向的正是这个上下文;
    ///   立刻 JS_FreeContext 会让续体恢复时读到已释放内存
    std::vector<JSContext*> retiredCtxs_;

    /// 已摘下的实例 (等队列与 job 都清空后再析构)
    /// - 析构只把上下文登记到 `retiredCtxs_`, 真正释放交给 [releaseRetiredInstances]
    std::vector<std::shared_ptr<JsPluginCtx>> retiredInstances_;

    /// 登记一个待延迟释放的 JSContext (实例侧析构时调用)
    /// - 引擎已停止 (runtime 已释放) 时不登记: 上下文内存随 runtime 一起回收了,
    ///   再 JS_FreeContext 会碰到已释放的 runtime
    /// - 登记后由 JS 线程在安全点释放 (见 [freeRetiredContexts])
    void retireContext(JSContext* c) {
        if (rt_ == nullptr || c == nullptr) {
            return;
        }
        retiredCtxs_.push_back(c);
    }

    /// 真正释放延后的 JSContext (**JS 线程**)
    void freeRetiredContexts() noexcept {
        for (auto* c : retiredCtxs_) {
            if (c) {
                JS_FreeContext(c);
            }
        }
        retiredCtxs_.clear();
    }

    /// 释放延后的实例与上下文 (**JS 线程**)
    /// - 只在“任务队列空 + 没有待执行 job”时做: 实例的 promise 续体会经 opaque 回到
    ///   实例上 (`bridgeCall`), 续体还在排队时析构就是 use-after-free
    /// - `force` 只给引擎收尾用 (runtime 马上释放, 不再跑任何 job)
    void releaseRetiredInstances(bool force = false) noexcept {
        if (!force) {
            bool idle = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                idle = queue_.empty();
            }
            if (!idle || JS_IsJobPending(rt_)) {
                return;
            }
        } else {
            // 收尾: 最后一轮泵 job 可能又提交了表调用, 一并结算
            for (int round = 0; round < 8; ++round) {
                drainTableOpsOnJsThread();
                drainPromiseJobs();
                bool pending = false;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    pending = !tableBridges_.empty();
                }
                if (!pending) {
                    break;
                }
            }
        }
        retiredBridges_.clear();   ///< 桥上的实例强引用只在这里放开
        retiredInstances_.clear(); ///< 析构里把上下文登记到 retiredCtxs_
        freeRetiredContexts();
        // 清掉过期记录 (实例已均析构): 列表不随多次卸载无限增长
        std::erase_if(knownInstances_, [](const std::weak_ptr<JsPluginCtx>& w) {
            return w.expired();
        });
    }

    /// 【JS 线程】结算表调用 Promise: 值由桥上的 `transform` 决定 (永不 reject)
    /// - 桥本身由登记表/调用方持有, 本函数只释放 JS 侧引用
    void settleTableOp(JsTableBridge* bridge, JsTableResult r) {
        if (!bridge) {
            return;
        }
        JSContext* ctx = bridge->ctx;
        if (!ctx) {
            return;
        }
        JSValue out = JS_UNDEFINED;
        try {
            if (bridge->transform) {
                out = bridge->transform(ctx, r);
            }
        } catch (...) {
            out = JS_UNDEFINED;
        }
        JSValue argv[1] = {out};
        JSValue rc      = JS_Call(ctx, bridge->resolve, JS_UNDEFINED, 1, argv);
        JS_FreeValue(ctx, rc);
        JS_FreeValue(ctx, out);
        JS_FreeValue(ctx, bridge->resolve);
        JS_FreeValue(ctx, bridge->reject);
        bridge->resolve = JS_UNDEFINED;
        bridge->reject  = JS_UNDEFINED;
        // transform 里可能保管了 JS 引用 (如工具的 execute 函数), 结算后一起放开
        bridge->transform = nullptr;
        bridge->ctx       = nullptr;
        // 实例强引用不在这里放: 刚 resolve 的续体还要回到实例上 (bridgeCall),
        // 统一由 [releaseRetiredInstances] 在"无 job 排队"时放开放
    }

    /// 【JS 线程】收尾时结算剩余的在飞表调用
    /// - 脚本行再也执行不了, 按取消结算; 目的是让 transform 放开它保管的 JS 引用,
    ///   否则 JSContext 释放后这些 gc 对象仍留在 runtime 里 (Debug 下 JS_FreeRuntime 断言)
    void drainTableOpsOnJsThread() noexcept {
        std::vector<std::shared_ptr<JsTableBridge>> pending;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            pending.reserve(tableBridges_.size());
            for (auto& [id, bridge] : tableBridges_) {
                (void)id;
                pending.push_back(bridge);
            }
            tableBridges_.clear();
        }
        for (auto& bridge : pending) {
            if (!bridge->settled.exchange(true)) {
                JsTableResult r;
                r.status     = PLUGINXX_OPERATOR_CANCELED;
                r.startError = "plugin interpreter was stopped";
                try {
                    settleTableOp(bridge.get(), std::move(r));
                } catch (...) {
                }
            }
            // 桥上的实例强引用留到最后的 job 泵完之后再放
            retiredBridges_.push_back(std::move(bridge));
        }
    }

    /// 【JS 线程】立即拒绝 (主程序同步拒绝 call_tool 的路径)
    static void
        rejectCallNow(JSContext* ctx, JSValue resolve, JSValue reject, const std::string& msg) {
        JSValue err = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, msg.c_str()));
        JSValue argv[1] = {err};
        JSValue rc      = JS_Call(ctx, reject, JS_UNDEFINED, 1, argv);
        JS_FreeValue(ctx, rc);
        JS_FreeValue(ctx, err);
        JS_FreeValue(ctx, resolve);
        JS_FreeValue(ctx, reject);
    }

    /// 【JS 线程】把 JS 调用结果 (值/Promise/异常) 链接到 resolve/reject。
    /// then() 调用后本函数释放调用方持有的 resolve/reject 引用。
    static void chainCallResult(JSContext* ctx, JSValue ret, JSValue resolve, JSValue reject) {
        if (JS_IsException(ret)) {
            JSValue exc     = JS_GetException(ctx);
            JSValue argv[1] = {exc};
            JSValue rc      = JS_Call(ctx, reject, JS_UNDEFINED, 1, argv);
            JS_FreeValue(ctx, rc);
            JS_FreeValue(ctx, exc);
        } else {
            JSValue thenFn = JS_GetPropertyStr(ctx, ret, "then");
            if (JS_IsFunction(ctx, thenFn)) {
                JSValue argv[2] = {resolve, reject};
                JSValue rc      = JS_Call(ctx, thenFn, ret, 2, argv);
                JS_FreeValue(ctx, rc);
            } else {
                JSValue argv[1] = {ret};
                JSValue rc      = JS_Call(ctx, resolve, JS_UNDEFINED, 1, argv);
                JS_FreeValue(ctx, rc);
            }
            JS_FreeValue(ctx, thenFn);
        }
        JS_FreeValue(ctx, resolve);
        JS_FreeValue(ctx, reject);
    }

    /// 网络调用完成 (任意线程): 复制结果并投递回 JS 线程 settle Promise
    /// - 完成回调由主程序在调用方 IO 线程派发; 引擎已停止时 post 失败,
    ///   只释放桥, 不触碰 JSValue (JSContext 即将整体释放)
    static void PLUGINXX_CALL
        onNetCallDone(void* ud, int32_t status, const PluginxxStringView* payload) noexcept {
        auto* bridge = static_cast<JsNetBridge*>(ud);
        if (bridge == nullptr) {
            return;
        }
        std::string text   = copyPluginString(payload);
        const auto  posted = postBridgeSettle(bridge, [&] {
            return [bridge, status, text = std::move(text)]() mutable {
                bridge->engine->settleNetCall(bridge, status, std::move(text));
            };
        });
        if (posted == BridgePostResult::Stopped) {
            delete bridge;
        }
    }

    /// 【JS 线程】settle 网络 Promise: 总是 resolve 成结果对象
    /// - 业务失败与传输失败同一种形状 (`ok:false`), 脚本不用挨个 catch
    /// - 受理时给出的请求号以 `requestId` 补进结果 (脚本要取消时用)
    void settleNetCall(JsNetBridge* bridge, int32_t status, std::string text) {
        if (!bridge) {
            return;
        }
        JSContext* ctx = bridge->ctx;
        JSValue    out = JS_UNDEFINED;
        if (status == PLUGINXX_OPERATOR_OK) {
            out = netResultValue(ctx, text);
        } else {
            const char* reason
                = status == PLUGINXX_OPERATOR_CANCELED ? "canceled" : "failed";
            // 失败时主程序可能带了错误 JSON: 能解析出对象就用它
            JSValue parsed = text.empty()
                                 ? JS_NULL
                                 : JS_ParseJSON(ctx, text.c_str(), text.size(), "<net>");
            if (!JS_IsException(parsed) && JS_IsObject(parsed)) {
                out = parsed;
                JS_SetPropertyStr(ctx, out, "ok", JS_FALSE);
            } else {
                JS_FreeValue(ctx, parsed);
                out = netErrorObject(ctx, reason, text);
            }
        }
        const int64_t requestId = bridge->requestId.load(std::memory_order_acquire);
        if (requestId > 0 && JS_IsObject(out)) {
            JSValue existing = JS_GetPropertyStr(ctx, out, "requestId");
            if (JS_IsUndefined(existing)) {
                JS_SetPropertyStr(ctx, out, "requestId", JS_NewInt64(ctx, requestId));
            }
            JS_FreeValue(ctx, existing);
        }
        JSValue argv[1] = {out};
        JSValue rc      = JS_Call(ctx, bridge->resolve, JS_UNDEFINED, 1, argv);
        JS_FreeValue(ctx, rc);
        JS_FreeValue(ctx, out);
        JS_FreeValue(ctx, bridge->resolve);
        JS_FreeValue(ctx, bridge->reject);
        delete bridge;
    }

    /// 登记一个主程序回调 (返回交给主程序的 user_data)
    JsCallbackHook* registerCallbackHook(const std::string& instanceKey, int64_t token) {
        auto hook         = new JsCallbackHook{};
        hook->engine      = this;
        hook->instanceKey = instanceKey;
        hook->token       = token;
        std::lock_guard<std::mutex> lk(callbackMtx_);
        callbackHooks_.insert(hook);
        return hook;
    }

    /// 释放回调登记 (终态到达 / 提交失败 / 引擎销毁)
    void releaseCallbackHook(JsCallbackHook* hook) {
        if (!hook) {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(callbackMtx_);
            callbackHooks_.erase(hook);
        }
        delete hook;
    }

    /// 后台任务事件 (容器 io 线程): 复制载荷并投递回 JS 线程
    /// - 必须在 JS 线程调脚本回调: 脚本侧没有任何线程保护
    /// - 终态 (finished / canceled) 之后再不会有事件, 在此释放登记
    static void PLUGINXX_CALL onAsyncWorkEvent(
        void*                     ud,
        int32_t                   phase,
        const PluginxxStringView* payload_json
    ) noexcept {
        auto* hook = static_cast<JsCallbackHook*>(ud);
        if (!hook || !hook->engine) {
            return;
        }
        std::string payload;
        try {
            if (payload_json && payload_json->data) {
                payload.assign(payload_json->data, static_cast<size_t>(payload_json->size));
            }
        } catch (...) {
        }
        auto* engine = hook->engine;
        engine->post([engine, instanceKey = hook->instanceKey, token = hook->token, phase, payload]() {
            engine->doAsyncWorkEvent(instanceKey, token, phase, payload);
        });
        if (phase == AGENTXX_PLUGIN_ASYNC_WORK_EVENT_FINISHED
            || phase == AGENTXX_PLUGIN_ASYNC_WORK_EVENT_CANCELED) {
            engine->releaseCallbackHook(hook);
        }
    }

    /// 【JS 线程】调用脚本登记的任务事件回调
    /// - 实例已销毁 (agent 卸载 / 脚本卸载): 事件丢弃, 任务本身仍由主程序收尾
    void doAsyncWorkEvent(
        const std::string& instanceKey,
        int64_t            token,
        int32_t            phase,
        const std::string& payload
    ) {
        if (stopping()) {
            return;
        }
        auto it = plugins_.find(instanceKey);
        if (it == plugins_.end() || !it->second) {
            return;
        }
        auto*      pctx = it->second.get();
        const auto fit  = pctx->asyncWorkCallbacks.find(token);
        if (fit == pctx->asyncWorkCallbacks.end()) {
            return;
        }
        JSContext* ctx    = pctx->ctx;
        JSValue    phaseV = JS_NewString(ctx, asyncWorkPhaseName(phase));
        JSValue    dataV  = jsonTextToValue(ctx, payload, "<async_work>");
        JSValue    argv[2] = {phaseV, dataV};
        JSValue    rc      = JS_Call(ctx, fit->second, JS_UNDEFINED, 2, argv);
        if (JS_IsException(rc)) {
            JSValue exc = JS_GetException(ctx);
            logAt(
                3,
                fmt::format(
                    "interpreter.js: async work onEvent threw: {}",
                    valueToJsonString(ctx, exc)
                )
                    .c_str()
            );
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, rc);
        JS_FreeValue(ctx, phaseV);
        JS_FreeValue(ctx, dataV);
        // 终态之后不会再有事件: 把回调从表里删掉 (否则每提交一个任务就留一份函数)
        if (phase == AGENTXX_PLUGIN_ASYNC_WORK_EVENT_FINISHED
            || phase == AGENTXX_PLUGIN_ASYNC_WORK_EVENT_CANCELED) {
            JS_FreeValue(ctx, fit->second);
            pctx->asyncWorkCallbacks.erase(fit);
        }
    }

    /// 一条通道事件的自有副本 (跨线程传递用)
    struct ChannelEventCopy {
        int32_t     kind        = 0;
        int64_t     channelId   = 0;
        int64_t     interruptId = 0;
        std::string text;
        std::string payload;
    };

    /// 会话通道事件 (该根所属 io 线程): 拷一份载荷并投递回 JS 线程
    /// - 事件只在回调期间有效, 只拷字符串, 不动主程序对象
    /// - `closed` 是通道的最后一条事件, 到这就释放登记
    static void PLUGINXX_CALL onChannelEvent(
        void*                            ud,
        const AgentxxPluginChannelEvent* event
    ) noexcept {
        auto* hook = static_cast<JsCallbackHook*>(ud);
        if (!hook || !hook->engine || !event) {
            return;
        }
        ChannelEventCopy copy;
        try {
            copy.kind        = event->kind;
            copy.channelId   = event->channel_id;
            copy.interruptId = event->interrupt_id;
            if (event->text.data) {
                copy.text.assign(event->text.data, static_cast<size_t>(event->text.size));
            }
            if (event->payload_json.data) {
                copy.payload.assign(
                    event->payload_json.data,
                    static_cast<size_t>(event->payload_json.size)
                );
            }
        } catch (...) {
        }
        auto* engine = hook->engine;
        engine->post([engine,
                      instanceKey = hook->instanceKey,
                      token       = hook->token,
                      copy]() {
            engine->doChannelEvent(instanceKey, token, copy);
        });
        if (copy.kind == AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED) {
            engine->releaseCallbackHook(hook);
        }
    }

    /// 【JS 线程】调用脚本登记的通道事件回调
    /// - 实例已销毁时事件丢弃 (通道仍由主程序自己收尾)
    void doChannelEvent(
        const std::string&     instanceKey,
        int64_t                token,
        const ChannelEventCopy& event
    ) {
        if (stopping()) {
            return;
        }
        auto it = plugins_.find(instanceKey);
        if (it == plugins_.end() || !it->second) {
            return;
        }
        auto*      pctx = it->second.get();
        const auto fit  = pctx->channelCallbacks.find(token);
        if (fit == pctx->channelCallbacks.end()) {
            return;
        }
        JSContext* ctx = pctx->ctx;
        JSValue    ev  = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "channelId", JS_NewInt64(ctx, event.channelId));
        JS_SetPropertyStr(ctx, ev, "kind", JS_NewString(ctx, channelEventName(event.kind)));
        if (event.interruptId != 0) {
            JS_SetPropertyStr(ctx, ev, "interruptId", JS_NewInt64(ctx, event.interruptId));
        }
        if (!event.text.empty()) {
            JS_SetPropertyStr(
                ctx,
                ev,
                "text",
                JS_NewStringLen(ctx, event.text.data(), event.text.size())
            );
        }
        JS_SetPropertyStr(
            ctx,
            ev,
            "payload",
            jsonTextToValue(ctx, event.payload, "<channel_event>")
        );
        JSValue argv[1] = {ev};
        JSValue rc      = JS_Call(ctx, fit->second, JS_UNDEFINED, 1, argv);
        if (JS_IsException(rc)) {
            JSValue exc = JS_GetException(ctx);
            logAt(
                3,
                fmt::format(
                    "interpreter.js: channel onEvent threw: {}",
                    valueToJsonString(ctx, exc)
                )
                    .c_str()
            );
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, rc);
        JS_FreeValue(ctx, ev);
        // `closed` 是通道的最后一条事件: 回调用完就删, 不给长会话留垃圾
        if (event.kind == AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED) {
            JS_FreeValue(ctx, fit->second);
            pctx->channelCallbacks.erase(fit);
        }
    }

    /// 工具 execute 桥 —— 异步启动 (统一异步操作模型):
    /// 【主程序 io 线程】调用; 任务入队 JS 线程后立即返回句柄,
    /// 完成结果由 JS 线程经 notifier 上报 (线程安全), io 线程零阻塞
    static void* PLUGINXX_CALL toolExecuteStart(
        void*                          ud,
        const PluginxxStringView*      args_json,
        const PluginxxStringView*      thread_id,
        const PluginxxStringView*      tool_call_id,
        const AgentxxPluginToolNotify* notify,
        PluginxxString*                error_out
    );

    /// 事件回调桥: io 线程调用; post 到 JS 线程 (fire-and-forget) (类外定义)
    static void PLUGINXX_CALL eventFire(const PluginxxStringView* event_json, void* ud);

    /// 流结束回调桥 (`subscribe` 带 `onEnd` 时): io 线程调用; post 到 JS 线程
    static void PLUGINXX_CALL eventEndFire(const PluginxxStringView* reason_json, void* ud);

    /// 工具执行的取消请求 (任意线程; 幂等): 只置协作式标记
    /// - `op` 是自增 id 编码的句柄, 这里只把它当键查在飞表 (不解引用)
    static void PLUGINXX_CALL toolExecuteCancel(void* user_data, void* op);

    /// `ctx.isCanceled()` 的 C 函数: func_data[0] = 本次执行的 id
    static JSValue toolIsCanceledFn(
        JSContext*    ctx,
        JSValueConst  this_val,
        int           argc,
        JSValueConst* argv,
        int           magic,
        JSValueConst* func_data
    );

    /// 能力实现行的处理器 (任意线程): 复制参数与完成通知, 投递到 JS 线程执行脚本
    static void* PLUGINXX_CALL capImplStart(
        void*                         ctx,
        const PluginxxHost*           caller_host,
        const PluginxxStringView*     method,
        const PluginxxStringView*     args_json,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    );

    /// 取消一次尚未完成的脚本能力调用 (任意线程; 幂等)
    static void PLUGINXX_CALL capImplCancel(void* ctx, void* op);

    /// 脚本节点类型的运行处理器 (任意线程): 复制参数与完成通知, 投递到 JS 线程
    static void* PLUGINXX_CALL graphNodeStart(
        void*                         user_data,
        const PluginxxStringView*     node_name,
        const PluginxxStringView*     config_json,
        const PluginxxStringView*     state_json,
        const PluginxxStringView*     thread_id,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    );

    /// 取消一次尚未完成的脚本节点执行 (任意线程; 幂等)
    static void PLUGINXX_CALL graphNodeCancel(void* user_data, void* op);

    /// 能力表 / JSON 表的桥实现 (agent 与 client 两侧共用)
    /// - 能力行归属脚本所在插件, 作用域取 `pctx->scope()` (client 侧为进程级行)
    static JSValue capabilityProvideValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        int                              argc,
        JSValueConst*                    argv,
        bool                             pointMode,
        const char*                      label
    );
    static JSValue capabilityUnprovideValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue capabilityListValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps
    );
    static JSValue capabilityInfoValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue capabilityInvokeValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue jsonEscapeValue(
        JSContext*               ctx,
        JsPluginCtx*             pctx,
        const PluginxxJsonInterface* jsonInterface,
        int                      argc,
        JSValueConst*            argv
    );
    static JSValue jsonGetStringValue(
        JSContext*               ctx,
        JsPluginCtx*             pctx,
        const PluginxxJsonInterface* jsonInterface,
        int                      argc,
        JSValueConst*            argv
    );

    // ==================== 任务队列 ====================

    /// 投递任务到 JS 线程 (非阻塞); 返回 false = 引擎已停止 (未入队)
    bool post(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (stop_.load(std::memory_order_acquire)) {
                return false;
            }
            queue_.push_back(std::move(fn));
        }
        cv_.notify_one();
        return true;
    }

    // ==================== 跨线程镜像 ====================

    /// 查找实例上下文 (跨线程; 参数是实例键; 返回强引用保证存活)
    std::shared_ptr<JsPluginCtx> findPlugin(const std::string& instanceKey) {
        std::lock_guard<std::mutex> lk(mirrorMtx_);
        auto                        it = mirror_.find(instanceKey);
        if (it == mirror_.end()) {
            return nullptr;
        }
        return it->second.lock();
    }

    /// 释放一个已注销的 client 回调登记 (任意线程)
    ///
    /// 调用方保证主程序不会再以这个指针调用回调: 主程序注销类调用的完成通知在
    /// 插件执行线程上跑, 早于它的回调派发都已执行。未注销的登记不要释放。
    void releaseClientCallback(JsClientCallback* cb) noexcept;

private:

    // 实例侧 (`JsPluginCtx`) 不在此授权: 它定义在匿名命名空间里, 与这里可见的同名类型不是
    // 同一个类型, `friend struct JsPluginCtx` 对它不生效 (GCC 报私有访问错误, MSVC 会宽容)。
    // 需要访问引擎内部状态时走上面对外的方法 (例: [retireContext])。

    // ==================== 生命周期收尾 ====================

    /// 等待收尾线程退出 (先取出线程句柄再 join: 收尾线程结束前会短暂持
    /// lifecycleMtx_, 不能持锁等待, 否则自锁)
    void joinStopper() {
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(lifecycleMtx_);
            if (stopper_.joinable()) {
                t = std::move(stopper_);
            }
        }
        if (t.joinable()) {
            t.join();
        }
    }

    /// 停止收尾 (由收尾线程调用; 极端情况下由 requestStop 的退化路径调用):
    /// 1) join JS 线程 —— 队列中未开始的任务在此执行 "按终态终结" 的收尾,
    ///    但不执行插件 JS 代码 (见各任务的 stopping() 检查);
    /// 2) 释放 JSRuntime (残余 JSContext 已由 JS 线程退出前清理);
    /// 3) 派发全部完成回调; 期间新追加的回调在下一轮取走。
    void finishStop() noexcept {
        if (thread_.joinable()) {
            thread_.join(); // 处理完已入队任务 (含进行中的 execute) 后退出
        }
        // 脚本已跑不了: 挂在 Promise 上等结算的回答凭据按失败交回
        failAllPendingReplies("interpreter was stopped");
        // 脚本行再也执行不了: 在飞的能力调用按取消收尾, 主程序的操作不会悬挂
        drainCapOps();
        if (rt_) {
            JS_FreeRuntime(rt_);
            rt_ = nullptr;
        }
        for (;;) {
            std::vector<std::function<void()>> completed;
            {
                std::lock_guard<std::mutex> lk(lifecycleMtx_);
                completed.swap(stopCompletions_);
                if (completed.empty()) {
                    // 状态切换与"取空"在同一临界区: 之后到达的 stop 请求走
                    // requestStop 的 Stopped 快速路径, 不会被漏掉。
                    state_ = State::Stopped;
                    return;
                }
            }
            for (auto& fn : completed) {
                try {
                    fn();
                } catch (...) {
                }
            }
        }
    }

    /// 停止时收尾在飞的能力调用
    /// - 脚本行再也执行不了: 在飞调用按取消收尾, 主程序的操作不会悬挂
    /// - `invokeCapability` 的 Promise 不再结算 (脚本随实例销毁, 没有调用方了)
    void drainCapOps() noexcept {
        std::vector<std::shared_ptr<JsCapCall>> calls;
        {
            std::lock_guard<std::mutex> lk(capMtx_);
            calls.reserve(capCalls_.size());
            for (auto& entry : capCalls_) {
                calls.push_back(entry.second);
            }
            capCalls_.clear();
            capInvokes_.clear();
        }
        for (auto& call : calls) {
            if (call->settled.exchange(true)) {
                continue;
            }
            if (call->notify.done) {
                PluginxxStringView view{};
                call->notify.done(call->notify.host_ud, PLUGINXX_OPERATOR_CANCELED, &view);
            }
        }
    }

    static void setErr(char** err_out, const PluginxxHost* host, const char* msg) {
        if (err_out && host && msg) {
            auto sv  = agentxx::plugin::PluginStringView::fromCstr(msg);
            *err_out = agentxx::plugin::PluginString::strdup(host, &sv);
        }
    }

    // ==================== JS 线程主循环 ====================

    /// 最近定时器到期时间 (JS 线程成员, 需持锁调用)
    std::chrono::steady_clock::time_point nextTimerLocked() {
        auto next = std::chrono::steady_clock::time_point::max();
        for (const auto& [id, t] : timers_) {
            (void)id;
            if (t.due < next) {
                next = t.due;
            }
        }
        return next;
    }

    /// 执行到期定时器回调 (JS 线程直接执行, 不排队; 供任务循环与
    /// drivePromise 等待期间调用)
    /// 执行全部到期定时器; 返回实际执行的定时器数量 (0 = 没有到期项)。
    /// 调用方据此决定"立即回到主循环跑新产生的 job", 而不是等下一个定时器。
    size_t fireDueTimersInline() {
        size_t fired = 0;
        auto   now   = std::chrono::steady_clock::now();
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->second.due > now) {
                ++it;
                continue;
            }
            ++fired;
            ++timerEpoch_;
            auto timer = std::move(it->second);
            it         = timers_.erase(it);
            auto pctx  = timer.owner.lock();
            if (!pctx || pctx->deleted || !pctx->ctx) {
                continue; // 上下文已销毁, 回调不执行 (fn 引用随 JsPluginCtx 释放)
            }
            JSValue ret     = JS_Call(pctx->ctx, timer.fn, JS_UNDEFINED, 0, nullptr);
            auto    outcome = drivePromise(pctx->ctx, ret);
            if (outcome.kind == PromiseOutcome::Kind::Rejected) {
                guardLog(fmt::format(
                             "[interpreter.js] timer callback rejected: {}",
                             rejectedText(pctx->ctx, outcome)
                )
                             .c_str());
            }
            JS_FreeValue(pctx->ctx, outcome.value);
            JS_FreeValue(pctx->ctx, ret);
            JS_FreeValue(pctx->ctx, timer.fn);
        }
        return fired;
    }

    void jsThreadMain() {
        // runtime 在 io 线程创建时 stack_top 记录的是 io 线程栈指针;
        // JS 线程栈地址不同, 必须在本线程更新 stack_top, 否则栈溢出检测误判
        JS_UpdateStackTop(rt_);
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                auto                         next = nextTimerLocked();
                if (next == std::chrono::steady_clock::time_point::max()) {
                    cv_.wait(lk, [&]() {
                        return stop_.load(std::memory_order_acquire) || !queue_.empty();
                    });
                } else {
                    cv_.wait_until(lk, next, [&]() {
                        return stop_.load(std::memory_order_acquire) || !queue_.empty();
                    });
                }
                // 退出条件仅看 stop_ + 队列: 未到期长定时器不再导致退出前忙循环
                // (定时器引用在下方 break 前统一释放)
                if (stop_.load(std::memory_order_acquire) && queue_.empty()) {
                    break;
                }
                if (queue_.empty()) {
                    // 仅定时器到期: 直接执行后继续等待。
                    // 执行定时器回调期间视为"忙": 期间可能调用主程序 vtable,
                    // 停止请求必须交给收尾线程 (见 requestStop)。
                    busy_ = true;
                    lk.unlock();
                    fireDueTimersInline();
                    drainPromiseJobs();
                    releaseRetiredInstances();
                    lk.lock();
                    busy_ = false;
                    continue;
                }
                task = std::move(queue_.front());
                queue_.pop_front();
                // 任务在手中 (取任务与置忙在同一临界区内完成): 本线程此后可能
                // 调用主程序 vtable, 停止请求不得在调用线程直接 join。
                busy_ = true;
            }
            taskStart_ = std::chrono::steady_clock::now();
            try {
                task();
            } catch (...) {
                // 任务异常不得终止 JS 线程
            }
            // 任务可能 resolve 了 Promise (网络完成 / 定时器 / 回调): 把续体泵完
            // (仍在"忙"状态: 续体同样可能调主程序 vtable)
            drainPromiseJobs();
            releaseRetiredInstances();
            {
                std::lock_guard<std::mutex> lk(mtx_);
                busy_ = false;
            }
        }
        // ---- 线程退出前清理 (JS 线程, 安全释放 JSValue) ----
        // 0. 在飞表调用按取消结算
        // - 结算会解出续体, 续体还可能再发表调用 (每轮都可能有新的桥),
        //   所以"结算 + 泵 job"重复几轮, 直到没有新的在飞调用
        for (int round = 0; round < 8; ++round) {
            drainTableOpsOnJsThread();
            drainPromiseJobs();
            bool pending = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                pending = !tableBridges_.empty();
            }
            if (!pending) {
                break;
            }
        }
        // 1. 残余定时器 (正常实例卸载路径已清各实例定时器, 此处补充处理)
        for (auto& [id, t] : timers_) {
            (void)id;
            auto pctx = t.owner.lock();
            if (pctx && pctx->ctx) {
                JS_FreeValue(pctx->ctx, t.fn);
            }
        }
        timers_.clear();
        // 2. client 侧内容注册: 先标记失效 (生成调用据此直接失败),
        //    脚本函数留在实例里随 JSContext 一起释放
        {
            std::lock_guard<std::mutex> lk(contentMtx_);
            for (auto& [key, reg] : contents_) {
                (void)key;
                reg->dead.store(true, std::memory_order_release);
                reg->fnToken.store(0, std::memory_order_release);
            }
        }
        // 2b. client 侧脚本回调 (命令/动作/定时器/快捷键): 同样只能标失效
        {
            std::lock_guard<std::mutex> lk(clientCbMtx_);
            for (auto& cb : clientCbs_) {
                if (cb) {
                    cb->dead.store(true, std::memory_order_release);
                }
            }
        }
        // 3. 残余实例上下文 (正常路径引擎卸载前 JS 插件已级联卸载; 补充释放,
        //    保证 JS_FreeRuntime 前所有 JSContext 已 Free, 无 gc 断言)
        for (auto& [key, pctx] : plugins_) {
            (void)key;
            pctx->deleted = true;
            pctx->host    = nullptr;
            retiredInstances_.push_back(pctx);
        }
        plugins_.clear();
        drainPromiseJobs();
        releaseRetiredInstances(/*force=*/true);
        // 仍有外部强引用的实例 (某些情况下会跑到这里): 直接释放它们的 JS 侧,
        // 否则 Context 不析构, gc 对象会留在 runtime 里
        for (auto& w : knownInstances_) {
            if (auto p = w.lock()) {
                p->releaseJs();
            }
        }
        knownInstances_.clear();
        freeRetiredContexts();
        {
            std::lock_guard<std::mutex> lk(mirrorMtx_);
            mirror_.clear();
        }
    }

    /// 中断处理: 任务超时打断 (返回 1 → 解释器抛 "interrupted")
    /// - 首参数是正在执行 JS 的上下文 (quickjs-ng 的 JSInterruptHandler 定义),
    ///   本处只用到 opaque (引擎自身), 由 JS_SetInterruptHandler 注册时传入
    static int interruptHandler(JSContext* ctx, void* opaque) {
        auto* engine = static_cast<JsEngine*>(opaque);
        (void)ctx;
        if (std::chrono::steady_clock::now() - engine->taskStart_
            > std::chrono::milliseconds(kTaskTimeoutMs)) {
            return 1;
        }
        return 0;
    }

    // ==================== 实例加载/卸载 (JS 线程) ====================

    /// 为一份 (脚本, 挂载作用域) 建实例: 新建 JSContext, 注入桥, 执行脚本
    /// - 脚本顶层就是"该 agent 的插件实例初始化", 注册归属 scope
    /// - 已存在同键实例时直接成功 (重复 mount 幂等)
    int createInstanceOnJsThread(
        const ScriptEntry&  entry,
        const MountScope&   scope,
        std::string&        err
    ) {
        const std::string key = instanceKeyOf(entry.name, scope.key);
        if (plugins_.find(key) != plugins_.end()) {
            return 0;
        }
        auto pctx         = std::make_shared<JsPluginCtx>();
        knownInstances_.push_back(pctx);
        pctx->self        = pctx;
        pctx->name        = entry.name;
        pctx->instanceKey = key;
        pctx->host        = entry.host;
        pctx->engine      = this;
        pctx->setScope(scope.agentId, scope.seq);
        pctx->ctx = JS_NewContext(rt_);
        if (!pctx->ctx) {
            err = "JS_NewContext failed";
            return -1;
        }
        JS_SetContextOpaque(pctx->ctx, pctx.get());
        pctx->tools  = JS_NewObject(pctx->ctx);
        // 订阅表: Array of {topic, handler, onEnd?, token, subPtrLo/Hi}
        // - 必须在执行脚本前建好: 脚本顶层的 agentxx.subscribe / onHook 会往里写
        //   (此前它是 JS_UNDEFINED, 写入静默失败, 订阅只登记在主程序、回调永远找不到处理器)
        pctx->agents = JS_NewArray(pctx->ctx);

        if (!injectBridge(pctx.get())) {
            err = "failed to inject agentxx bridge";
            rollbackScriptEffects(pctx);
            return -1;
        }

        // 先登记实例, 再执行脚本
        // - 表调用是 Promise, 脚本执行中途会把 JS 线程让出来 (等结果); 而工具登记
        //   发生在脚本中途, 主程序可能立即调用它 —— 这时按实例键查不到实例就会被
        //   当成 "插件已卸载"。先登记后执行才是正确的"实例已存在, 初始化进行中"。
        plugins_[key] = pctx;
        {
            std::lock_guard<std::mutex> lk(mirrorMtx_);
            mirror_[key] = pctx;
        }
        // 初始化失败时把登记撤回去 (脚本异常/超时都走这条)
        // - 上下文与实例交给延后释放: 失败时也可能还有 promise 续体在排队
        auto dropInstance = [&]() {
            pctx->deleted = true;
            retiredInstances_.push_back(pctx);
            plugins_.erase(key);
            std::lock_guard<std::mutex> lk(mirrorMtx_);
            mirror_.erase(key);
        };

        // 执行插件脚本 (顶层可调用 agentxx.registerTool 等)
        //
        // 脚本整体包进一个 async 函数体再执行:
        // - 表调用全是 Promise, 注册事务要 `await`, 顶层 await 只能在 async 函数体里;
        // - **不用 module 模式**: 同一 JSRuntime 上 module 定义按文件名缓存, 同一脚本
        //   在多个挂载作用域各一份实例 (各自 JSContext) 时会重复拿到上一份的
        //   module promise, 第二个实例原地卡住。包成函数体没有这层缓存。
        // - 前缀不带换行, 行号与源文件一一对应 (列号只影响第一行)。
        const std::string wrapped = "(async () => {" + entry.code + "\n})()";
        JSValue ret = JS_Eval(
            pctx->ctx,
            wrapped.c_str(),
            wrapped.size(),
            entry.path.c_str(),
            JS_EVAL_TYPE_GLOBAL
        );
        if (!JS_IsException(ret)) {
            auto outcome = drivePromise(pctx->ctx, ret);
            JS_FreeValue(pctx->ctx, ret);
            ret = JS_UNDEFINED;
            if (outcome.kind == PromiseOutcome::Kind::Value) {
                JS_FreeValue(pctx->ctx, outcome.value);
            } else {
                err = rejectedText(pctx->ctx, outcome);
                JS_FreeValue(pctx->ctx, outcome.value);
                ret = JS_Throw(pctx->ctx, JS_NewString(pctx->ctx, err.c_str()));
            }
        }
        if (JS_IsException(ret)) {
            if (err.empty()) {
                err = extractException(pctx->ctx, ret);
            }
            JS_FreeValue(pctx->ctx, ret);
            // 脚本初始化是注册事务 —— 顶层异常时先撤销已产生的全部副作用
            // (工具/通知/订阅/资源/定时器), 再释放 JSContext。
            rollbackScriptEffects(pctx);
            dropInstance();
            return -1;
        }
        JS_FreeValue(pctx->ctx, ret);
        return 0;
    }

    /// 撤销实例产生的主程序注册与定时器 (失败回滚与脚本卸载共用)。
    /// - `runRollback=false` 用于 agent 卸载: 主程序已按挂载记录撤销了该实例的
    ///   工具/权限/提示词/订阅/资源, 此时再去照样注销会碰到已释放的句柄
    ///   (实测 ASan: broadcast 订阅的 shared_ptr 已随实例析构释放)
    void rollbackScriptEffects(const std::shared_ptr<JsPluginCtx>& pctx, bool runRollback = true) {
        if (!pctx) {
            return;
        }
        if (runRollback) {
            pctx->runRollback();
        } else {
            pctx->rollbackActions.clear();
        }
        if (!pctx->ctx) {
            return;
        }
        for (auto tit = timers_.begin(); tit != timers_.end();) {
            if (tit->second.instanceKey == pctx->instanceKey) {
                JS_FreeValue(pctx->ctx, tit->second.fn);
                tit = timers_.erase(tit);
            } else {
                ++tit;
            }
        }
    }

    /// 销毁单个实例 (按实例键)
    /// - `runRollback`: 是否执行 JS 侧注册的注销 (脚本 unload 时是, agent
    ///   unmount 时否)
    void destroyInstanceOnJsThread(const std::string& key, bool runRollback = true) {
        auto it = plugins_.find(key);
        if (it == plugins_.end()) {
            return;
        }
        auto pctx     = it->second;
        pctx->deleted = true;
        pctx->host    = nullptr; // 后续任务不得再调用主程序
        // 本实例回的 Promise 再也等不到结算: 未交回的回答按失败收尾
        failPendingReplies(pctx->instanceKey, "plugin instance gone");
        // 脚本卸载同样是注册事务的收尾: 注销该实例注册的工具/通知/订阅/资源,
        // 不留悬垂 user_data (主程序 detachAll 只覆盖引擎实例整体卸载的场景)。
        rollbackScriptEffects(pctx, runRollback);
        // 实例交给延后释放: 它的 promise 续体可能还排在队列里 (续体会经 opaque 回到实例)
        retiredInstances_.push_back(pctx);
        plugins_.erase(it);
        {
            std::lock_guard<std::mutex> lk(mirrorMtx_);
            mirror_.erase(key);
        }
        // 队列与 job 清空后由 releaseRetiredInstances 真正析构 (→ JS_FreeContext)
    }

    /// 销毁一份脚本的全部实例 (脚本 unload)
    void destroyScriptInstancesOnJsThread(const std::string& name) {
        const std::string prefix = instanceKeyPrefix(name);
        std::vector<std::string> keys;
        for (const auto& [key, pctx] : plugins_) {
            (void)pctx;
            if (key.rfind(prefix, 0) == 0) {
                keys.push_back(key);
            }
        }
        for (const auto& key : keys) {
            // 脚本卸载: 显式撤销本实例的注册 (脚本先于 agent 卸载时主程序未必清理)
            destroyInstanceOnJsThread(key, /*runRollback=*/true);
        }
    }

    /// 销毁某个挂载作用域的全部实例 (agent unmount)
    void destroyScopeInstancesOnJsThread(const std::string& scopeKey) {
        const std::string suffix = std::string(1, kInstanceKeySep) + scopeKey;
        std::vector<std::string> keys;
        for (const auto& [key, pctx] : plugins_) {
            (void)pctx;
            if (key.size() > suffix.size()
                && key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) {
                keys.push_back(key);
            }
        }
        for (const auto& key : keys) {
            // agent 卸载: 主程序已按挂载记录撤销全部注册, 这里只释放 JS 侧状态
            // (再照着 rollback 注销会碰到已随实例析构释放的句柄, 实测 ASan UAF)
            destroyInstanceOnJsThread(key, /*runRollback=*/false);
        }
    }


    // ==================== 工具执行 (JS 线程) ====================

    void doToolExecute(JsToolBinding* binding, ToolExecReq& req) {
        auto pctx = findPlugin(binding->instanceKey);
        if (!pctx || pctx->deleted || !pctx->ctx) {
            req.error = "plugin unloaded";
            return;
        }
        JsInflightGuard guard(pctx.get());

        JSValue entry = JS_GetPropertyStr(pctx->ctx, pctx->tools, binding->name.c_str());
        if (!JS_IsObject(entry)) {
            req.error = fmt::format("tool not found in plugin: {}", binding->name);
            JS_FreeValue(pctx->ctx, entry);
            return;
        }
        JSValue execFn = JS_GetPropertyStr(pctx->ctx, entry, "execute");
        JS_FreeValue(pctx->ctx, entry);
        if (!JS_IsFunction(pctx->ctx, execFn)) {
            req.error = fmt::format("tool execute not a function: {}", binding->name);
            JS_FreeValue(pctx->ctx, execFn);
            return;
        }

        // 参数: args 对象 + ctx 对象 {session_id, tool_call_id}
        JSValue argsObj = JS_ParseJSON(pctx->ctx, req.args.c_str(), req.args.size(), "<args>");
        if (JS_IsException(argsObj)) {
            JS_FreeValue(pctx->ctx, argsObj);
            argsObj = JS_NewObject(pctx->ctx);
        }
        JSValue ctxObj = JS_NewObject(pctx->ctx);
        JS_SetPropertyStr(pctx->ctx, ctxObj, "sessionId", JS_NewString(pctx->ctx, req.tid.c_str()));
        JS_SetPropertyStr(
            pctx->ctx,
            ctxObj,
            "toolCallId",
            JS_NewString(pctx->ctx, req.tcid.c_str())
        );
        // 协作式取消: 脚本在回调里轮询 ctx.isCanceled() (与 C++ SDK 的取消语义一致)
        // - 函数里带着本次执行的 id, 取消标记可能在任意线程置位
        if (req.opId > 0) {
            JSValue idVal = JS_NewInt64(pctx->ctx, req.opId);
            JSValue cancelFn = JS_NewCFunctionData(
                pctx->ctx,
                &JsEngine::toolIsCanceledFn,
                0,
                0,
                1,
                &idVal
            );
            JS_FreeValue(pctx->ctx, idVal); ///< 构造时已复制一份数据
            JS_SetPropertyStr(pctx->ctx, ctxObj, "isCanceled", cancelFn);
        }
        JSValue argv[2] = {argsObj, ctxObj};
        JSValue ret     = JS_Call(pctx->ctx, execFn, JS_UNDEFINED, 2, argv);
        JS_FreeValue(pctx->ctx, argsObj);
        JS_FreeValue(pctx->ctx, ctxObj);

        auto outcome = drivePromise(pctx->ctx, ret);
        JS_FreeValue(pctx->ctx, ret);
        switch (outcome.kind) {
            case PromiseOutcome::Kind::Value:
                applyValueOutcome(pctx->ctx, outcome.value, req);
                break;
            case PromiseOutcome::Kind::Rejected:
                req.error  = rejectedText(pctx->ctx, outcome);
                req.failed = true;
                break;
            case PromiseOutcome::Kind::Timeout:
                req.error  = rejectedText(pctx->ctx, outcome);
                req.failed = true;
                break;
            case PromiseOutcome::Kind::Canceled:
                req.error     = rejectedText(pctx->ctx, outcome);
                req.Canceled = true;
                break;
        }
        JS_FreeValue(pctx->ctx, outcome.value);
        JS_FreeValue(pctx->ctx, execFn);
    }

    // ==================== 通知/事件 (JS 线程) ====================

    void doEventFire(JsHookBinding* binding, const std::string& payload) {
        auto pctx = findPlugin(binding->instanceKey);
        if (!pctx || pctx->deleted || !pctx->ctx) {
            return;
        }
        JsInflightGuard guard(pctx.get());

        // 遍历订阅表, 触发本频道的 handler (payload 为功能埋点载荷 JSON 字符串)
        JSValue  lenVal = JS_GetPropertyStr(pctx->ctx, pctx->agents, "length");
        uint32_t len    = 0;
        JS_ToUint32(pctx->ctx, &len, lenVal);
        JS_FreeValue(pctx->ctx, lenVal);
        // 只调本订阅那一条 (`binding->token`): 同一频道的多个订阅各收一次
        const uint32_t first
            = binding->token >= 0 ? static_cast<uint32_t>(binding->token) : 0u;
        const uint32_t last
            = binding->token >= 0 ? first + 1 : len;
        for (uint32_t i = first; i < last && i < len; ++i) {
            JSValue entry = JS_GetPropertyUint32(pctx->ctx, pctx->agents, i);
            if (JS_IsObject(entry)) {
                // 只调这个频道的处理器 (同一插件可以订阅多个频道)
                JSValue     topicVal = JS_GetPropertyStr(pctx->ctx, entry, "topic");
                std::string entryTopic;
                if (JS_IsString(topicVal)) {
                    entryTopic = jsToCppString(pctx->ctx, topicVal);
                }
                JS_FreeValue(pctx->ctx, topicVal);
                if (entryTopic != binding->topic) {
                    JS_FreeValue(pctx->ctx, entry);
                    continue;
                }
                JSValue handler = JS_GetPropertyStr(pctx->ctx, entry, "handler");
                if (JS_IsFunction(pctx->ctx, handler)) {
                    JSValue arg
                        = JS_ParseJSON(pctx->ctx, payload.c_str(), payload.size(), "<event>");
                    if (JS_IsException(arg)) {
                        JS_FreeValue(pctx->ctx, arg);
                        arg = JS_NewString(pctx->ctx, payload.c_str());
                    }
                    JSValue ret     = JS_Call(pctx->ctx, handler, JS_UNDEFINED, 1, &arg);
                    auto    outcome = drivePromise(pctx->ctx, ret);
                    if (outcome.kind == PromiseOutcome::Kind::Rejected) {
                        guardLog(fmt::format(
                                     "[interpreter.js] event handler rejected: {}",
                                     rejectedText(pctx->ctx, outcome)
                        )
                                     .c_str());
                    }
                    JS_FreeValue(pctx->ctx, outcome.value);
                    JS_FreeValue(pctx->ctx, ret);
                    JS_FreeValue(pctx->ctx, arg);
                }
                JS_FreeValue(pctx->ctx, handler);
            }
            JS_FreeValue(pctx->ctx, entry);
        }
    }

    /// 流结束 (JS 线程): 调该频道订阅时登记的 `onEnd(reason)`
    ///
    /// 与 [doEventFire] 同一套遍历, 只是取 `onEnd`; 没登记就什么也不做。
    void doEventEndFire(JsHookBinding* binding, const std::string& reason) {
        auto pctx = findPlugin(binding->instanceKey);
        if (!pctx || pctx->deleted || !pctx->ctx) {
            return;
        }
        JsInflightGuard guard(pctx.get());

        JSValue  lenVal = JS_GetPropertyStr(pctx->ctx, pctx->agents, "length");
        uint32_t len    = 0;
        JS_ToUint32(pctx->ctx, &len, lenVal);
        JS_FreeValue(pctx->ctx, lenVal);
        const uint32_t first
            = binding->token >= 0 ? static_cast<uint32_t>(binding->token) : 0u;
        const uint32_t last
            = binding->token >= 0 ? first + 1 : len;
        for (uint32_t i = first; i < last && i < len; ++i) {
            JSValue entry = JS_GetPropertyUint32(pctx->ctx, pctx->agents, i);
            if (JS_IsObject(entry)) {
                JSValue     topicVal = JS_GetPropertyStr(pctx->ctx, entry, "topic");
                std::string entryTopic;
                if (JS_IsString(topicVal)) {
                    entryTopic = jsToCppString(pctx->ctx, topicVal);
                }
                JS_FreeValue(pctx->ctx, topicVal);
                if (entryTopic != binding->topic) {
                    JS_FreeValue(pctx->ctx, entry);
                    continue;
                }
                JSValue onEnd = JS_GetPropertyStr(pctx->ctx, entry, "onEnd");
                if (JS_IsFunction(pctx->ctx, onEnd)) {
                    JSValue arg
                        = JS_ParseJSON(pctx->ctx, reason.c_str(), reason.size(), "<end>");
                    if (JS_IsException(arg)) {
                        JS_FreeValue(pctx->ctx, arg);
                        arg = reason.empty() ? JS_NULL : JS_NewString(pctx->ctx, reason.c_str());
                    }
                    JSValue ret     = JS_Call(pctx->ctx, onEnd, JS_UNDEFINED, 1, &arg);
                    auto    outcome = drivePromise(pctx->ctx, ret);
                    if (outcome.kind == PromiseOutcome::Kind::Rejected) {
                        guardLog(fmt::format(
                                     "[interpreter.js] onEnd rejected: {}",
                                     rejectedText(pctx->ctx, outcome)
                                 )
                                     .c_str());
                    }
                    JS_FreeValue(pctx->ctx, outcome.value);
                    JS_FreeValue(pctx->ctx, ret);
                    JS_FreeValue(pctx->ctx, arg);
                }
                JS_FreeValue(pctx->ctx, onEnd);
            }
            JS_FreeValue(pctx->ctx, entry);
        }
    }

    // ==================== 能力行 (脚本实现的接口表能力) ====================

    /// 收尾一次脚本能力调用 (恰好一次): 先从在飞表移除, 再回调主程序的完成通知
    /// - 正常完成 / 取消 / 引擎停止三条路径都走这里, `settled` 只是兵底
    void finishCapCall(JsCapCall* call, int32_t status, const std::string& payload);

    /// 建一次脚本调用 (能力行 / 执行图节点共用), 注册进在飞表后投递到 JS 线程
    /// - 返回 op 句柄 (主程序用来取消); 引擎已停止时返回 nullptr 且不回调 notify
    void* startScriptCall(
        const std::string&            instanceKey,
        const std::string&            label,
        int64_t                       fnToken,
        std::string                   inputJson,
        bool                          pointMode,
        bool                          graphNode,
        const PluginxxOperatorNotify& notify
    );

    /// 登记一条脚本实现的节点类型 (JS 线程; 返回 Promise<boolean>)
    JSValue registerGraphNodeRow(
        JSContext*                     ctx,
        JsPluginCtx*                   pctx,
        const AgentxxPluginGraphInterface* graph,
        const std::string&             typeName,
        JSValueConst                   run,
        const std::string&             configSchema
    );

    /// 撤销本实例的节点类型 (JS 线程; 不存在的类型什么也不做)
    void unregisterGraphNodeRow(
        JSContext*                     ctx,
        JsPluginCtx*                   pctx,
        const AgentxxPluginGraphInterface* graph,
        const std::string&             typeName
    );

    /// 登记一条脚本实现的能力行 (JS 线程; 返回 Promise<boolean>)
    /// - 一条行 = 一个 [JsCapImpl] (主程序持有它的地址) + 一个回调 token + 一个撤销动作
    /// - 同一 (id, ownerTag) 重复登记先撤旧行 (后登记者覆盖)
    JSValue provideCapabilityRow(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        const std::string&               id,
        const std::string&               ownerTag,
        JSValueConst                     handler,
        bool                             pointMode,
        int32_t                          impls,
        int32_t                          merge,
        uint32_t                         phases,
        int32_t                          priority,
        int32_t                          timeoutMs
    );

    /// 撤销本实例的一条能力行 (JS 线程; 不存在的行什么也不做)
    void unprovideCapabilityRow(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesInterface* caps,
        const std::string&               id,
        const std::string&               ownerTag
    );

    /// JS 线程侧执行一次脚本能力调用 (找实例 → 找回调 → 调 → 结果回主程序)
    void doCapCall(JsCapCall* call);

    /// 【JS 线程】结算 invokeCapability 的 Promise
    void settleCapInvoke(JsCapInvokeBridge* bridge, int32_t status, std::string payload);

    /// invokeCapability 的完成回调 (主程序 io 线程)
    static void PLUGINXX_CALL capInvokeDone(
        void*                     ud,
        int32_t                   status,
        const PluginxxStringView* payload
    );

    // ==================== Promise 驱动 ====================

    /// 泵完已入队的 Promise 微任务 (JS 线程主循环在每个任务/定时器之后调用)
    ///
    /// - 业务回调 (`netFetch(...).then(...)` / `Promise.resolve().then(...)`) 不等待
    ///   Promise, 主循环不主动泵的话续体永远不会执行
    /// - 上游任务 (网络完成 / 发送通知) 也是任务: 它们 resolve 的 Promise 在这个循环里结算
    /// - 有上限 ([kMaxJobsPerDrain]), job 抛异常只记日志并继续泵剩下的
    void drainPromiseJobs() noexcept {
        if (!rt_) {
            return;
        }
        for (int i = 0; i < kMaxJobsPerDrain; ++i) {
            JSContext* jobCtx = nullptr;
            const int  rc     = JS_ExecutePendingJob(rt_, &jobCtx);
            if (rc == 0) {
                return;
            }
            if (rc < 0) {
                if (jobCtx) {
                    JSValue exc = JS_GetException(jobCtx);
                    logAt(
                        3,
                        fmt::format(
                            "interpreter.js: promise job threw: {}",
                            valueToJsonString(jobCtx, exc)
                        )
                            .c_str()
                    );
                    JS_FreeValue(jobCtx, exc);
                }
                continue;
            }
        }
        logAt(3, "interpreter.js: promise jobs not drained (per-task limit reached)");
    }

    /// Promise 驱动结果: 调用方必须据此映射 Operation 终态 ——
    /// 拒绝/超时是失败, 引擎停止是取消, 不能当成成功文本。
    struct PromiseOutcome {
        enum class Kind {
            Value,
            Rejected,
            Timeout,
            Canceled
        };

        Kind        kind  = Kind::Value;
        JSValue     value = JS_UNDEFINED; ///< Value=结果值; Rejected=拒绝原因 (均拥有)
        std::string text;                 ///< Timeout/Canceled 的说明文本
    };

    /// 驱动 Promise 直至 settle (JS 线程内调用)
    /// - 非 Promise/普通值原样 Dup 为 Value;
    /// - JS 异常值统一转换为 Rejected (拒绝原因已取出, 不再留在 context 上);
    /// - 另用 steady_clock 绝对截止时间判超时 (interrupt handler 负责打断 CPU 长任务),
    ///   等待点是"队列任务/下一个定时器/截止时间"三者中最近的一个, 不忙轮询。
    PromiseOutcome drivePromise(JSContext* ctx, JSValue value) {
        PromiseOutcome out;
        if (JS_IsException(value)) {
            out.kind  = PromiseOutcome::Kind::Rejected;
            out.value = JS_GetException(ctx);
            return out;
        }
        if (!JS_IsPromise(value)) {
            out.kind  = PromiseOutcome::Kind::Value;
            out.value = JS_DupValue(ctx, value);
            return out;
        }
        const auto deadline
            = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPromiseWaitLimitMs);
        while (JS_PromiseState(ctx, value) == JS_PROMISE_PENDING) {

            if (stop_.load(std::memory_order_acquire)) {
                out.kind = PromiseOutcome::Kind::Canceled;
                out.text = "interpreter.js engine stopped";
                return out;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                out.kind = PromiseOutcome::Kind::Timeout;
                out.text = fmt::format("promise not settled within {}ms", kPromiseWaitLimitMs);
                return out;
            }
            // 1) 先泵已入队的主队列任务 (工具并发调用等), 避免饥饿
            {
                std::function<void()> queued;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (!queue_.empty()) {
                        queued = std::move(queue_.front());
                        queue_.pop_front();
                    }
                }
                if (queued) {
                    try {
                        queued();
                    } catch (...) {
                    }
                    continue;
                }
            }
            // 2) 执行 QuickJS job (Promise continuation)
            JSContext* jobCtx = nullptr;
            int        rc     = JS_ExecutePendingJob(rt_, &jobCtx);

            if (rc < 0) {
                // job 抛出的异常同样按"拒绝"处理, 不再吞成普通字符串
                JSValue exc = jobCtx ? JS_GetException(jobCtx) : JS_UNDEFINED;
                out.kind    = PromiseOutcome::Kind::Rejected;
                out.value = JS_IsUndefined(exc) ? JS_NewString(ctx, "pending job exception") : exc;
                return out;
            }
            if (rc > 0) {
                continue;
            }
            // 3) 无 job: 执行到期定时器。执行过就先回到循环头重跑 job
            //    (定时器回调解决 Promise 后会产生新的 continuation job),
            //    否则等到"下一个定时器到期/截止时间/任务队列/定时器集合变化"。
            if (fireDueTimersInline() > 0) {
                continue;
            }
            auto                         next = nextTimerLocked();
            std::unique_lock<std::mutex> lk(mtx_);
            const uint64_t               epoch = timerEpoch_;
            auto wake = (next == std::chrono::steady_clock::time_point::max())
                            ? deadline
                            : std::min(next, deadline);
            cv_.wait_until(lk, wake, [&]() {
                return stop_.load(std::memory_order_acquire) || !queue_.empty()
                       || timerEpoch_ != epoch;
            });
        }
        if (JS_PromiseState(ctx, value) == JS_PROMISE_FULFILLED) {
            out.kind  = PromiseOutcome::Kind::Value;
            out.value = JS_PromiseResult(ctx, value); // 新引用, 调用方 Free
            return out;
        }
        out.kind  = PromiseOutcome::Kind::Rejected;
        out.value = JS_PromiseResult(ctx, value);
        return out;
    }

    /// 把 PromiseOutcome 的拒绝原因转成主程序错误文本 (调用方随后 Free outcome.value)
    std::string rejectedText(JSContext* ctx, PromiseOutcome& out) {
        if (out.kind == PromiseOutcome::Kind::Timeout
            || out.kind == PromiseOutcome::Kind::Canceled) {
            return out.text;
        }
        if (JS_IsUndefined(out.value) || JS_IsNull(out.value)) {
            return "promise rejected";
        }
        // Error 对象的 message/name 是非枚举属性, JSON 序列化得到 "{}";
        // 常见拒绝原因就是 Error, 这里优先取 message。
        if (JS_IsObject(out.value)) {
            JSValue msgVal = JS_GetPropertyStr(ctx, out.value, "message");
            if (JS_IsString(msgVal)) {
                std::string msg = jsToCppString(ctx, msgVal);
                JS_FreeValue(ctx, msgVal);
                if (!msg.empty()) {
                    return fmt::format("promise rejected: {}", msg);
                }
            } else {
                JS_FreeValue(ctx, msgVal);
            }
        }
        return fmt::format("promise rejected: {}", valueToJsonString(ctx, out.value));
    }

    // ==================== 工具函数 ====================

    /// JS 值与引用辅助 (jsToCppString / valueToJsonString / jsonTextToValue / propString /
    /// applyValueOutcome 等) 在 js_value_util.h 的 agentxx_js_detail 命名空间里。

    // ==================== 桥注入 ====================

    bool injectBridge(JsPluginCtx* pctx) {
        JSContext* ctx    = pctx->ctx;
        JSValue    global = JS_GetGlobalObject(ctx);
        JSValue    bridge = JS_NewObject(ctx);

        auto def = [&](const char* name, int magic, int nargs) {
            // 注意: JS_SetProperty* 为 move 语义 (处理传入值), 不得再 Free
            JSValue fn = JS_NewCFunction2(
                ctx,
                reinterpret_cast<JSCFunction*>(&JsEngine::bridgeCall),
                name,
                nargs,
                JS_CFUNC_generic_magic,
                magic
            );
            JS_SetPropertyStr(ctx, bridge, name, fn);
        };
        // 桥属于哪一侧: 脚本据此决定注册什么 (`agentxx.side` 取值 "agent" | "client")
        JS_SetPropertyStr(
            ctx,
            bridge,
            "side",
            JS_NewString(ctx, isClientSide() ? "client" : "agent")
        );
        if (isClientSide()) {
            // client 侧桥子集: 展示 / 会话 / 自有信息 / 广播。
            // 内容生成函数可以当场返回, 也可以返回 Promise (结果到了再交回主程序)。
            def("log", B_LOG, 2);
            def("getOwnInfo", B_CLIENT_GET_OWN_INFO, 0);
            def("getPluginArgs", B_GET_PLUGIN_ARGS, 0);
            def("getPluginConfigPath", B_CLIENT_GET_CONFIG_PATH, 0);
            def("getLanguage", B_GET_LANGUAGE, 0);
            def("setLanguage", B_SET_LANGUAGE, 1);
            def("getClientState", B_CLIENT_GET_STATE, 0);
            def("sendUserInput", B_CLIENT_SEND_INPUT, 2);
            def("requestCancel", B_CLIENT_REQUEST_CANCEL, 1);
            def("sendPluginData", B_CLIENT_SEND_PLUGIN_DATA, 2);
            def("showToast", B_CLIENT_SHOW_TOAST, 2);
            def("updateToolDecor", B_CLIENT_UPDATE_TOOL_DECOR, 2);
            // 声明式界面: 声明项 / 内容 / 自建插槽 (与 C++ 插件同一套表)
            def("registerUiItem", B_CLIENT_REGISTER_UI_ITEM, 1);
            def("unregisterUiItem", B_CLIENT_UNREGISTER_UI_ITEM, 1);
            def("registerUiContent", B_CLIENT_REGISTER_UI_CONTENT, 1);
            def("unregisterUiContent", B_CLIENT_UNREGISTER_UI_CONTENT, 1);
            def("pushUiContent", B_CLIENT_PUSH_UI_CONTENT, 2);
            def("updateUiSlot", B_CLIENT_UPDATE_UI_SLOT, 2);
            def("openOverlay", B_CLIENT_OPEN_OVERLAY, 1);
            def("closeOverlay", B_CLIENT_CLOSE_OVERLAY, 0);
            def("subscribe", B_SUBSCRIBE, 2);
            def("unsubscribe", B_UNSUBSCRIBE, 1);
            def("publish", B_PUBLISH, 2);
            def("setTimeout", B_SET_TIMEOUT, 2);
            def("clearTimeout", B_CLEAR_TIMEOUT, 1);
            // 交互面: 斜杠命令 / 按钮动作 / 定时器 / 快捷键 (句柄用 digit token 表示)
            def("registerCommand", B_CLIENT_REGISTER_COMMAND, 1);
            def("unregisterCommand", B_CLIENT_UNREGISTER_COMMAND, 1);
            def("bindAction", B_CLIENT_BIND_ACTION, 2);
            def("unbindAction", B_CLIENT_UNBIND_ACTION, 1);
            def("setClientTimer", B_CLIENT_SET_TIMER, 2);
            def("cancelClientTimer", B_CLIENT_CANCEL_TIMER, 1);
            def("isRegionVisible", B_CLIENT_IS_REGION_VISIBLE, 1);
            def("registerKeybind", B_CLIENT_REGISTER_KEYBIND, 2);
            def("unregisterKeybind", B_CLIENT_UNREGISTER_KEYBIND, 1);
            def("listKeybinds", B_CLIENT_LIST_KEYBINDS, 0);
            // 网络 (`agentxx.net`): 与 agent 侧同名同义; 结果对象里 `ok` 是业务结论
            // - netCall / netFetch / netDownload / netHttpServe / netInfo 返回 Promise
            // - netWsConnect / netWsSend / netWsClose / netHttpRespond 提交即返回
            def("netCall", B_NET_CALL, 2);
            def("netCancel", B_NET_CANCEL, 1);
            def("netFetch", B_NET_FETCH, 2);
            def("netDownload", B_NET_DOWNLOAD, 2);
            def("netWsConnect", B_NET_WS_CONNECT, 1);
            def("netWsSend", B_NET_WS_SEND, 2);
            def("netWsClose", B_NET_WS_CLOSE, 3);
            def("netHttpServe", B_NET_HTTP_SERVE, 1);
            def("netHttpRespond", B_NET_HTTP_RESPOND, 1);
            def("netInfo", B_NET_INFO, 0);
            // 通用表: 配置 / 插件清单 / 广播声明与收尾 (与 agent 侧同名同义)
            def("getConfig", B_GET_CONFIG, 0);
            def("listPlugins", B_LIST_PLUGINS, 0);
            def("getPlugin", B_GET_PLUGIN, 1);
            def("declareBroadcast", B_DECLARE_BROADCAST, 1);
            def("readBroadcast", B_READ_BROADCAST, 1);
            def("endBroadcast", B_END_BROADCAST, 2);
            // 能力行 (client 侧登记为进程级行) + JSON 辅助
            def("provideCapability", B_PROVIDE_CAPABILITY, 1);
            def("unprovideCapability", B_UNPROVIDE_CAPABILITY, 2);
            def("listCapabilities", B_LIST_CAPABILITIES, 0);
            def("capabilityInfo", B_CAPABILITY_INFO, 1);
            def("invokeCapability", B_INVOKE_CAPABILITY, 3);
            def("jsonEscape", B_JSON_ESCAPE, 1);
            def("jsonGetString", B_JSON_GET_STRING, 2);
        } else {
            def("registerTool", B_REGISTER_TOOL, 1);
            def("unregisterTool", B_UNREGISTER_TOOL, 1);
            def("callTool", B_CALL_TOOL, 3);
            def("getShareStore", B_GET_SHARE_STORE, 2);
            def("log", B_LOG, 2);
            def("onHook", B_REGISTER_HOOK, 2);
            def("offHook", B_UNREGISTER_HOOK, 2);
            def("subscribe", B_SUBSCRIBE, 2);
            def("unsubscribe", B_UNSUBSCRIBE, 1);
            def("publish", B_PUBLISH, 2);
            def("setTimeout", B_SET_TIMEOUT, 2);
            def("clearTimeout", B_CLEAR_TIMEOUT, 1);
            def("listPlugins", B_LIST_PLUGINS, 0);
            def("getPlugin", B_GET_PLUGIN, 1);
            // 会话资源扩展 (主程序 plugin_api v8): Skill/Memory/MCP 贡献
            def("addSkillDir", B_ADD_SKILL_DIR, 1);
            def("removeSkillDir", B_REMOVE_SKILL_DIR, 1);
            def("addMemoryFile", B_ADD_MEMORY_FILE, 1);
            def("removeMemoryFile", B_REMOVE_MEMORY_FILE, 1);
            def("addMcpServer", B_ADD_MCP_SERVER, 1);
            def("removeMcpServer", B_REMOVE_MCP_SERVER, 1);
            // 与 C++ 插件 SDK 同名同义的查询/声明接口
            def("scope", B_SCOPE, 0);
            def("getConfig", B_GET_CONFIG, 0);
            def("getPluginArgs", B_GET_PLUGIN_ARGS, 0);
            def("getLanguage", B_GET_LANGUAGE, 0);
            def("setLanguage", B_SET_LANGUAGE, 1);
            def("registerToolPermission", B_REGISTER_TOOL_PERMISSION, 1);
            def("unregisterToolPermission", B_UNREGISTER_TOOL_PERMISSION, 1);
            def("registerReadPathPermission", B_REGISTER_READ_PATH_PERMISSION, 2);
            def("registerWritePathPermission", B_REGISTER_WRITE_PATH_PERMISSION, 2);
            // 网络 (`agentxx.net`): 与 C++ 插件 SDK 同名; 结果对象里 `ok` 是业务结论
            // - netCall / netFetch / netDownload / netHttpServe / netInfo 返回 Promise
            // - netWsConnect / netWsSend / netWsClose / netHttpRespond 提交即返回
            def("netCall", B_NET_CALL, 2);
            def("netCancel", B_NET_CANCEL, 1);
            def("netFetch", B_NET_FETCH, 2);
            def("netDownload", B_NET_DOWNLOAD, 2);
            def("netWsConnect", B_NET_WS_CONNECT, 1);
            def("netWsSend", B_NET_WS_SEND, 2);
            def("netWsClose", B_NET_WS_CLOSE, 3);
            def("netHttpServe", B_NET_HTTP_SERVE, 1);
            def("netHttpRespond", B_NET_HTTP_RESPOND, 1);
            def("netInfo", B_NET_INFO, 0);
            // 后台任务: 只能碰本实例提交的 (`agentxx.agent.runtime` v2)
            def("submitAsyncWork", B_SUBMIT_ASYNC_WORK, 1);
            def("cancelAsyncWork", B_CANCEL_ASYNC_WORK, 1);
            def("getAsyncWork", B_GET_ASYNC_WORK, 1);
            def("listAsyncWork", B_LIST_ASYNC_WORK, 1);
            // 提示词 / 会话 / 上下文 / 执行图 / 挂载查询
            def("getPrompt", B_GET_PROMPT, 0);
            def("setPrompt", B_SET_PROMPT, 1);
            def("getToolPrompt", B_GET_TOOL_PROMPT, 1);
            def("getSessionWorkDir", B_GET_SESSION_WORK_DIR, 1);
            def("isCanceled", B_IS_CANCELED, 1);
            def("getMessages", B_GET_LLM_MESSAGES, 1);
            def("messagesCount", B_COUNT_LLM_MESSAGES, 1);
            def("getViewMessages", B_GET_VIEW_MESSAGES, 1);
            def("countViewMessages", B_COUNT_VIEW_MESSAGES, 1);
            def("setViewMessages", B_SET_VIEW_MESSAGES, 2);
            def("appendViewMessages", B_APPEND_VIEW_MESSAGES, 2);
            def("updateViewMessages", B_UPDATE_VIEW_MESSAGES, 2);
            def("getLlmMessages", B_GET_LLM_MESSAGES, 1);
            def("countLlmMessages", B_COUNT_LLM_MESSAGES, 1);
            def("setLlmMessages", B_SET_LLM_MESSAGES, 2);
            def("appendLlmMessages", B_APPEND_LLM_MESSAGES, 2);
            def("updateLlmMessages", B_UPDATE_LLM_MESSAGES, 2);
            def("getGraphJson", B_GET_GRAPH_JSON, 0);
            def("getGraphName", B_GET_GRAPH_NAME, 0);
            def("setGraphJson", B_SET_GRAPH_JSON, 1);
            // 执行图节点类型: 登记脚本实现的节点 (run 回调) / 注销
            def("registerNodeType", B_REGISTER_NODE_TYPE, 1);
            def("unregisterNodeType", B_UNREGISTER_NODE_TYPE, 1);
            // JSON 辅助: 转义一段文本 / 取顶层字符串字段
            def("jsonEscape", B_JSON_ESCAPE, 1);
            def("jsonGetString", B_JSON_GET_STRING, 2);
            def("listMounts", B_LIST_MOUNTS, 0);
            def("getMount", B_GET_MOUNT, 1);
            // 会话运行时: 自建根 / 会话通道 / 触发器 / 定时器 (容器级接口)
            def("mountRoot", B_MOUNT_ROOT, 1);
            def("unmountRoot", B_UNMOUNT_ROOT, 1);
            def("openChannel", B_OPEN_CHANNEL, 1);
            def("closeChannel", B_CLOSE_CHANNEL, 1);
            def("sendInput", B_SEND_INPUT, 2);
            def("cancelChannel", B_CANCEL_CHANNEL, 1);
            def("selectModel", B_SELECT_MODEL, 2);
            def("respondInterrupt", B_RESPOND_INTERRUPT, 3);
            def("getChannelState", B_GET_CHANNEL_STATE, 1);
            def("getChannelMessages", B_GET_CHANNEL_MESSAGES, 1);
            def("listRuntime", B_LIST_RUNTIME, 0);
            def("registerTrigger", B_REGISTER_TRIGGER, 1);
            def("unregisterTrigger", B_UNREGISTER_TRIGGER, 1);
            def("registerTimer", B_REGISTER_TIMER, 1);
            def("unregisterTimer", B_UNREGISTER_TIMER, 1);
            def("emitEvent", B_EMIT_EVENT, 2);
            // 广播写入方 / share_store 写入 / 资源与模型查询
            def("declareBroadcast", B_DECLARE_BROADCAST, 1);
            def("readBroadcast", B_READ_BROADCAST, 1);
            def("endBroadcast", B_END_BROADCAST, 2);
            def("addShareStore", B_ADD_SHARE_STORE, 2);
            def("getOwnResources", B_GET_OWN_RESOURCES, 0);
            def("getModelConfig", B_GET_MODEL_CONFIG, 0);
            // 自身信息 / 配置文件路径 / 路径权限三态查询 (与 C++ 插件 SDK 同名)
            def("getOwnInfo", B_GET_OWN_INFO, 0);
            def("getPluginConfigPath", B_GET_CONFIG_PATH, 0);
            def("checkPaths", B_CHECK_PATHS, 3);
            def("filterPaths", B_FILTER_PATHS, 3);
            // 能力表: 登记实现行 (功能埋点实现行也是它) / 注销 / 自省 / 调用
            def("provideCapability", B_PROVIDE_CAPABILITY, 1);
            def("unprovideCapability", B_UNPROVIDE_CAPABILITY, 2);
            def("providePoint", B_PROVIDE_POINT, 3);
            def("listCapabilities", B_LIST_CAPABILITIES, 0);
            def("capabilityInfo", B_CAPABILITY_INFO, 1);
            def("invokeCapability", B_INVOKE_CAPABILITY, 3);
        }

        int ok = JS_SetPropertyStr(ctx, global, "agentxx", bridge) >= 0;
        // 常用工具函数注入全局 (沙箱内可用): 裸 setTimeout/clearTimeout
        if (ok) {
            JSValue fn = JS_NewCFunction2(
                ctx,
                reinterpret_cast<JSCFunction*>(&JsEngine::bridgeCall),
                "setTimeout",
                2,
                JS_CFUNC_generic_magic,
                B_SET_TIMEOUT
            );
            JS_SetPropertyStr(ctx, global, "setTimeout", fn);
            fn = JS_NewCFunction2(
                ctx,
                reinterpret_cast<JSCFunction*>(&JsEngine::bridgeCall),
                "clearTimeout",
                1,
                JS_CFUNC_generic_magic,
                B_CLEAR_TIMEOUT
            );
            JS_SetPropertyStr(ctx, global, "clearTimeout", fn);
        }
        JS_FreeValue(ctx, global);
        return ok != 0;
    }

    /// agentxx.* 桥 C 函数 (magic 分派; ctx opaque = JsPluginCtx*)
    static JSValue
        bridgeCall(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv, int magic);

    /// client 侧桥 C 函数 (同一入口按引擎侧分流; 由 [bridgeCall] 调用)
    static JSValue clientBridgeCall(
        JSContext*    ctx,
        int           argc,
        JSValueConst* argv,
        int           magic,
        JsPluginCtx*  pctx
    );

    /// 网络桥 (agent / client 两侧共用; `net` 取各自的 `<应用名>.net` 表)
    /// - 表入口一律异步操作约定 (提交即返回), JS 侧没有阻塞等待的形态
    /// - 要结果的动作 (`netCall` / `netFetch` / `netDownload` / `netHttpServe` /
    ///   `netInfo`) 返回 Promise (总是 resolve 成 `{ok:...}`)
    /// - 无结果动作 (`netWsConnect` / `netWsSend` / `netWsClose` / `netHttpRespond`)
    ///   直接返回受理结果 `{ok, requestId}`, 业务结果靠广播事件
    static JSValue netBridgeCall(
        JSContext*              ctx,
        JsPluginCtx*            pctx,
        int                     magic,
        int                     argc,
        JSValueConst*           argv,
        const PluginxxNetInterface* net
    );

    // ==================== client 侧内容生成 (io 线程 → JS 线程) ====================

    /// 内容生成函数 (主程序在需要内容时调用; 异步操作约定)
    ///
    /// - `host` / `ctx_json` 由主程序给; `user_data` 是注册时的 [JsContentReg]
    /// - 与 `PluginxxUiContentSpec::generate` 同签名 (成功 / 失败都经 `notify` 交回)
    static void PLUGINXX_CALL contentGenerate(
        const PluginxxHost*           host,
        const PluginxxStringView*     ctx_json,
        void*                         user_data,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    );

    /// 把一次生成调用投递到 JS 线程 (不等结果)
    ///
    /// - 返回 false = 没投递 (引擎停止); 调用方按"本次没有内容"收尾
    /// - `reg` 的生命周期覆盖引擎 (移除时移进 `retiredContents_`, 不就地释放)
    /// - 结果经 `JsReply` 交回: 脚本直接返回时就在本次任务里 `done`,
    ///   返回 Promise 时在 resolve 后的微任务里 `done`
    bool postContentCall(JsContentReg* reg, std::unique_ptr<JsContentCall> call, JsReply* reply);

    /// 在 JS 线程执行一次生成调用 (查实例 → 取脚本函数 → 调用 → 交回内容)
    void runContentCallOnJsThread(JsContentReg* reg, JsContentCall* call, JsReply* reply) noexcept;

    /// 移除内容注册 (JS 线程调用): 标记失效并从索引里删除
    /// - `slot` 为空 = 该实例下这个 id 的全部插槽;
    ///   `id` 为空 = 该实例该插槽上的全部内容
    /// - `instanceKey` 为空 = 任意实例 (只在确实不知道实例时用)
    void retireContentOnJsThread(
        const std::string& instanceKey,
        const std::string& slot,
        const std::string& id
    );

    /// 释放一份内容注册占用的脚本函数 (JS 线程调用)
    static void dropContentCallbackOnJsThread(JsPluginCtx* pctx, JsContentReg* reg);

    // ==================== client 侧脚本回调 (命令 / 动作 / 定时器 / 快捷键) ====================

    /// 登记一个脚本回调函数, 返回主程序可长期持有的登记项
    /// - **只能 JS 线程调用** (`pctx->clientCallbacks` 只由该线程访问)
    JsClientCallback* newClientCallbackOnJsThread(JsPluginCtx* pctx, JSValueConst fn);

    /// 投递一次命令执行到 JS 线程 (不等结果; 动作经 `JsReply` 交回)
    bool postCommandReply(JsClientCallback* cb, std::string argsJson, JsReply* reply);

    /// 投递式调用一个脚本回调 (动作 / 定时器 / 快捷键; fire-and-forget)
    void postCallback(JsClientCallback* cb, const std::string& argsJson);

    /// 在 JS 线程执行一次 client 回调 (命令 / 动作 / 定时器 / 快捷键)
    /// - `reply` 非空: 返回值经 [finishJsReply] 交回主程序; 调不到 / 抛异常时
    ///   按 "`failLabel` + 原因" 交回失败
    /// - `reply` 为空: 只是触发 (动作 / 定时器 / 快捷键), 返回值直接释放
    void runClientCallbackOnJsThread(
        JsClientCallback*  cb,
        const std::string& argsJson,
        JsReply*           reply,
        std::string_view   failLabel
    ) noexcept;

    /// client 回调调用的结果: 调用了脚本 (Ok / Threw) 或没调用 (Retired / Gone)
    enum class ClientCallbackOutcome {
        Ok,      ///< 调用成功; `*outCtx` / `*outRet` 有效, 由调用方 Free
        Threw,   ///< 脚本抛异常 (已记日志); `*outRet` = undefined
        Retired, ///< 回调已注销 / 引擎停止
        Gone,    ///< 插件实例或回调函数已不在
    };

    /// 在 JS 线程查实例并调用一个脚本回调 (`argsJson` 作为唯一参数)
    /// - `instanceKey` / `token`: 回调所属实例与脚本函数 token
    /// - `retired`: 登记项已失效 (注销 / 引擎停止), 不再调用
    /// - `label`: 异常日志里的回调标识; `argsTag`: 参数解析失败时的诊断名
    ClientCallbackOutcome invokeClientCallbackOnJsThread(
        const std::string& instanceKey,
        int64_t            token,
        bool               retired,
        const std::string& label,
        const std::string& argsJson,
        const char*        argsTag,
        JSContext**        outCtx,
        JSValue*           outRet
    ) noexcept;

    /// 在 JS 线程调一个 client 回调 (从 `JsClientCallback` 取实例与 token)
    ClientCallbackOutcome invokeClientCallbackOnJsThread(
        JsClientCallback*  cb,
        const std::string& argsJson,
        JSContext**        outCtx,
        JSValue*           outRet
    ) noexcept {
        if (cb == nullptr) {
            return ClientCallbackOutcome::Retired;
        }
        return invokeClientCallbackOnJsThread(
            cb->instanceKey,
            cb->fnToken.load(std::memory_order_acquire),
            cb->dead.load(std::memory_order_acquire),
            cb->label,
            argsJson,
            "<callback_args>",
            outCtx,
            outRet
        );
    }

    /// 注销一个脚本回调 (JS 线程): 标记失效并释放脚本函数
    /// - 登记项仍在 `clientCbs_` 里, 等主程序确实不再回调它后再释放
    void dropClientCallbackOnJsThread(JsPluginCtx* pctx, JsClientCallback* cb);

    /// 按 `clientCbByKey` 的键注销并移除键 (JS 线程)
    /// - 返回被注销的登记 (没有给 nullptr), 供主程序注销完成后释放
    JsClientCallback* retireClientCallbackByKeyOnJsThread(
        JsPluginCtx*       pctx,
        const std::string& key
    );

    /// 提交一次注销类表调用, 完成且被受理后释放已注销的登记 (JS 线程调用)
    ///
    /// - 主程序注销类调用的完成通知在插件执行线程上跑: 早于它的回调派发都已执行,
    ///   所以完成后可以释放登记
    /// - 未受理时保留登记 (主程序可能还持有它), 等引擎析构统一释放
    template<typename StartFn>
    static void releaseClientCallbackAfterCall(
        JsEngine*           engine,
        const PluginxxHost* host,
        JsClientCallback*   cb,
        StartFn&&           start
    );

    /// 把脚本回调的返回值交给主程序 (立即 / 等 Promise)
    /// - 字符串 = 内容; 数组/对象 = JSON 文本; null/undefined = “本次无内容”
    /// - 返回 thenable 时挂 `then`/`catch`, resolve 后交回
    static void finishJsReply(JSContext* ctx, JsReply* reply, JSValue ret);

    /// Promise 的 onFulfilled / onRejected (`magic`: 0 = 成功, 1 = 失败)
    static JSValue jsReplySettled(
        JSContext* ctx,
        JSValueConst this_val,
        int argc,
        JSValueConst* argv,
        int magic,
        JSValueConst* func_data
    );

    /// 值 → 结果正文 (空串 = 本次没有自定义内容)
    static std::string replyText(JSContext* ctx, const JsReply& reply, JSValueConst value);

    /// 交回结果 (`payload` = 正文) 并释放凭据
    static void deliverReply(JsReply* reply, const std::string& text);

    /// 交回失败 (脚本抛异常 / 已卸载) 并释放凭据
    static void failReply(JsReply* reply, std::string_view reason);

    /// 登记等待脚本 Promise 结算的回答凭据 (仅 JS 线程访问)
    /// - 返回 token; 结算时按 token 取出并删除, 同一凭据只会交回一次
    /// - `instanceKey` 用于实例销毁时把未结算的凭据按失败收尾
    int64_t retainReply(JsReply* reply, std::string_view instanceKey);

    /// 取出并删除一个待结算凭据 (token 无效或已结算时返回 nullptr)
    JsReply* takePendingReply(int64_t token);

    /// 把某个实例名下未结算的凭据按失败交回 (实例销毁时)
    void failPendingReplies(std::string_view instanceKey, std::string_view reason);

    /// 把剩余未结算的凭据按失败交回 (引擎停止时)
    void failAllPendingReplies(std::string_view reason);

    /// 命令 execute 回调 (client io 线程; 动作 JSON 经完成通知交回)
    static int32_t PLUGINXX_CALL commandExecute(
        void*                         ud,
        const PluginxxStringView*     args_json,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    );
    /// 按钮动作回调 (client io 线程; fire-and-forget)
    static void PLUGINXX_CALL uiActionFire(const AgentxxUiActionContext* ctx, void* ud);
    /// 定时器回调 (client io 线程)
    static void PLUGINXX_CALL timerFire(void* ud);
    /// 快捷键回调 (client io 线程)
    static void PLUGINXX_CALL keybindFire(void* ud);

    // ==================== 成员 ====================

    /// 本引擎服务的插件侧 (create 决定, 之后只读)
    Side side_ = Side::Agent;

    /// JS 线程正在调用主程序的层数
    ///
    /// io 线程的同步渲染回调看到非零就直接失败 —— 否则两边互等
    /// (io 线程等 JS 线程, JS 线程等 io 线程处理它的表调用)。
    std::atomic<int> jsHostCallDepth_{0};

    /// client 侧内容注册索引 (实例键 + '\x1f' + 插槽 + '\x1f' + 短名 → 注册项)
    ///
    /// - 注册/注销在 JS 线程, 生成调用在插件执行线程, 因此用互斥保护
    /// - 键里带实例键: 同一个脚本挂在多个 agent 上时各有一份, 互不覆盖
    /// - 移除的注册项移进 `retiredContents_` 而不就地释放: 它作为 `user_data`
    ///   被主程序持有, 可能还有调用在路上
    std::mutex contentMtx_;
    std::map<std::string, std::shared_ptr<JsContentReg>, std::less<>> contents_;
    std::vector<std::shared_ptr<JsContentReg>>                        retiredContents_;

    /// client 侧回调登记项 (命令 / 动作 / 定时器 / 快捷键)
    ///
    /// 主程序把 `JsClientCallback*` 当 `user_data` 持有, 因此不能在脚本注销时立刻释放:
    /// 等主程序注销类表调用完成 (插件执行线程上的完成通知) 后由
    /// [releaseClientCallback] 移除, 其余留到引擎析构。
    std::mutex                                        clientCbMtx_;
    std::vector<std::unique_ptr<JsClientCallback>>    clientCbs_;

    JSRuntime*                        rt_         = nullptr;
    const PluginxxHost*               engineHost_ = nullptr;
    JsWorkerThread                    thread_;
    std::mutex                        mtx_;
    std::condition_variable           cv_;
    std::deque<std::function<void()>> queue_;
    /// true = 拒绝新任务 (mtx_ 保护写入; JS 线程经原子读取观察停止标志)
    std::atomic<bool> stop_{false};
    /// JS 线程"忙"标记 (mtx_ 保护): 取任务与置忙在同一临界区内完成。
    /// 停止请求据此判断能否在调用线程直接 join JS 线程 (空闲时可).
    bool busy_ = false;

    /// 能力 "interpreter.js" 注册标记 (start/stop 事务幂等; 仅在所属 IO 线程访问)
    bool capabilityRegistered_ = false;

    /// 生命周期互斥量: 只保护引擎状态与停止完成回调 (不与 mtx_ 组成嵌套
    /// 死锁: 需要同时持有时一律先 lifecycleMtx_ 再 mtx_)。
    mutable std::mutex lifecycleMtx_;
    State              state_ = State::Stopped;
    std::thread        stopper_; ///< 停止收尾线程 (join JS 线程 + 释放 runtime)
    std::vector<std::function<void()>> stopCompletions_; ///< 停止完成回调 (可能多个: 重复 stop)

    std::chrono::steady_clock::time_point taskStart_;

    /// 能力 "load" 的活动 op 占位 token (主程序只当不透明非空句柄; 每实例独立)
    int capOpToken_ = 0;

    /// 脚本实现行 (能力行) 与在飞调用
    /// - 主程序把 impl 地址当 `user_data`、把 call 地址当 op 句柄, 因此对象必须活到
    ///   引擎析构 (取消/卸载只标失效, 不就地释放)
    std::mutex                                  capMtx_;
    std::vector<std::shared_ptr<JsCapImpl>>     capImpls_;
    std::unordered_map<JsCapCall*, std::shared_ptr<JsCapCall>> capCalls_;
    std::unordered_map<JsCapInvokeBridge*, std::shared_ptr<JsCapInvokeBridge>> capInvokes_;
    /// 脚本节点类型 (同样由引擎保活: 主程序把地址当 user_data)
    std::vector<std::shared_ptr<JsGraphNodeType>> graphNodes_;

    /// 在飞工具执行 (id → 取消状态)
    /// - op 句柄 = id 编码的指针: 取消路径只查表, 不会解引用已释放对象
    std::mutex                                                  toolOpMtx_;
    std::unordered_map<int64_t, std::shared_ptr<JsToolOp>>      toolOps_;
    int64_t                                                     nextToolOpId_ = 0;

    /// 定时器集合版本号: 注册/清除/执行都会递增, 作为等待条件的唤醒依据
    /// (只做"是否变化"判断, 不代表业务语义)
    uint64_t timerEpoch_ = 0;

    /// 定时器 (setTimeout; JS 线程访问; fn 为 Dup 引用, 到期执行后 Free)
    struct JsTimer {
        std::chrono::steady_clock::time_point due;
        std::string                           instanceKey; ///< 所属实例 (清理时按它归组)
        /// 所属实例上下文
        /// - 用弱引用而不是按实例键查表: 脚本加载期实例还没登记, 按键查不到
        std::weak_ptr<JsPluginCtx> owner;
        JSValue                    fn;
    };

    std::map<uint64_t, JsTimer> timers_;
    uint64_t                    timerSeq_ = 0;

    /// 在飞表调用 (id → 桥): 结算前桥一直由引擎持有 (主程序回调拿的是桥地址)
    std::unordered_map<uint64_t, std::shared_ptr<JsTableBridge>> tableBridges_;
    uint64_t                                                    nextBridgeId_ = 1;

    /// 收尾时已结算、但还没释的桥
    /// - 桥持有实例的强引用, 要等最后一个 job 泵完才能丢
    std::vector<std::shared_ptr<JsTableBridge>> retiredBridges_;

    /// 等待脚本 Promise 结算的回答凭据 (JS 线程访问): token -> 凭据
    /// - 用 token 代替把指针塞进 JS 数字: thenable 重复结算时查不到凭据直接忽略
    struct PendingReply {
        JsReply*    reply = nullptr;
        std::string instanceKey;
    };
    std::unordered_map<int64_t, PendingReply> pendingReplies_;
    int64_t                                   nextReplyToken_ = 1;

    /// 工具表属性名快照 (JS 线程; tools 为普通对象 name -> entry)
    std::vector<std::string> jsToolsSnapshot(JsPluginCtx* pctx) {
        std::vector<std::string> out;
        JSPropertyEnum*          props = nullptr;
        uint32_t                 n     = 0;
        if (JS_GetOwnPropertyNames(
                pctx->ctx,
                &props,
                &n,
                pctx->tools,
                JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY
            )
            == 0) {
            for (uint32_t i = 0; i < n; ++i) {
                const char* k = JS_AtomToCString(pctx->ctx, props[i].atom);
                if (k) {
                    out.emplace_back(k);
                    JS_FreeCString(pctx->ctx, k);
                }
            }
            js_free_rt(JS_GetRuntime(pctx->ctx), props);
        }
        return out;
    }

    /// JS 插件实例表 (JS 线程访问; 键 = 实例键 `脚本名@作用域键`)
    std::map<std::string, std::shared_ptr<JsPluginCtx>, std::less<>> plugins_;
    /// 建过的实例 (弱引用), 收尾时兜底释放它们的 JS 侧
    /// - 正常情况下实例随 retire 链表析构; 万一还有外部强引用把它留住,
    ///   上下文会把 gc 对象留在 runtime 里 (JS_FreeRuntime 断言), 所以收尾时逐一个释放
    /// - 过期项在 [releaseRetiredInstances] 里清掉
    std::vector<std::weak_ptr<JsPluginCtx>> knownInstances_;    /// 脚本登记表 (仅 io 线程访问)
    std::map<std::string, ScriptEntry, std::less<>> scripts_;
    /// 已登记挂载作用域 (仅 io 线程访问)
    std::map<std::string, MountScope, std::less<>> scopes_;
    /// 跨线程镜像 <name, weak_ptr> (互斥锁保护)
    std::mutex                                                     mirrorMtx_;
    std::map<std::string, std::weak_ptr<JsPluginCtx>, std::less<>> mirror_;
    /// 后台任务事件登记 (主程序 io 线程回调时不解引用, 仅作释放记录)
    std::mutex                callbackMtx_;
    std::set<JsCallbackHook*> callbackHooks_;
};
