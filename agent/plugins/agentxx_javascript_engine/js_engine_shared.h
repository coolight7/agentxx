#pragma once

/// agentxx_javascript_engine —— JS 解释器插件 (二期)
///
/// 功能: 注册 "interpreter.js" 脚本引擎, 负责加载/卸载 type: js 的 JS 插件
///
/// 线程模型 (关键设计, 统一异步操作模型):
/// - 专用 JS 线程: 所有 QuickJS 操作集中于该线程 (QuickJS 非线程安全)
/// - 任务队列 (互斥锁 + 条件变量): post 非阻塞投递
/// - 工具 execute / 能力 load: 主程序 io 线程 start 入队 JS 线程后立即返回,
///   JS 线程执行完毕经 PluginxxOperatorNotify 上报完成 (线程安全) —— 全程无阻塞
///   等待, 主程序 io 协程与 JS 任务交错执行; 旧版 postSync 阻塞桥已移除
/// - JS 线程 → io 线程: host vtable 内部经 post_to_io + 同步等待 (主程序实现)
/// - 通知/事件回调: io 线程 → post 到 JS 线程 (fire-and-forget, 不等待)
/// - JS 内 callTool 命中本引擎工具: 同线程内联执行 (防自锁)
/// - 卸载安全: JsPluginCtx 由 shared_ptr 管理; 跨线程经 mirror 表 (互斥锁) 查
///   强引用; 插件卸载 (deleted) 后已入队任务检查标志跳过; JSContext 释放由
///   JsPluginCtx 析构完成 (全部进行中的任务结束后)
///
/// 沙箱: 内存限制 (JS_SetMemoryLimit) + 栈限制 + 指令中断超时; 不引入
/// quickjs-libc (无 os/std 模块); 全局仅注入标准 ECMA 内置 + agentxx 桥
#include "agentxx/plugin/api/agentxx_point_ids.h"
#include "agentxx/plugin/api/plugin_api.h"
#include "agentxx/plugin/api/plugin_guard.h"
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "fmt/format.h"
#include "pluginxx/api/kinds.h"
#include "quickjs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

// js_engine_shared.h: 插件的内部共享类型与常量
// - JsWorkerThread / BridgeMagic / 桥与实例结构 (原匿名命名空间, 供各实现文件共用)
// - JsEngine 声明见 js_engine.h; 值辅助见 js_value_util.h; 桥调用模板见 js_engine_helpers.h

class JsEngine;

namespace agentxx_js_detail {


// =====================================================================
// C ABI 边界异常守卫 (由守卫函数调用处显式传入; entry 加载缓存)
// =====================================================================

/// JS 专用线程栈大小: 显式 8MB (与 Linux 默认一致)
///
/// - macOS/iOS 的 pthread 默认线程栈仅 **512KB**, Windows 1MB; 而 quickjs
///   解析/执行使用纯 C 递归 (`js_parse_expr_binary` 等), 其自身栈检查
///   (见 [kStackLimit]) 只在部分入口生效 —— 真实线程栈不足时会在检查触发前
///   先耗尽导致栈溢出崩溃 (实测 Apple Silicon + ASan 下解析稍复杂脚本即触发)。
/// - 统一显式指定 8MB, 使 quickjs 的栈检查成为唯一的深度上限, 跨平台一致。
constexpr size_t kWorkerStackBytes = 8 * 1024 * 1024;

/// 专用 JS 线程的所有权包装 (自定义栈大小; 仅负责句柄, 不改变 join/detach 语义)
class JsWorkerThread {
public:

    JsWorkerThread()                                 = default;
    JsWorkerThread(const JsWorkerThread&)            = delete;
    JsWorkerThread& operator=(const JsWorkerThread&) = delete;

    ~JsWorkerThread() {
        if (joinable()) {
            detach();
        }
    }

    /// 启动线程 (entry(arg), 兼容 pthread 的 void* 返回); 失败返回 false
    bool start(void* (*entry)(void*), void* arg) {
#if XX_IS_WIN_D
        entry_            = entry;
        arg_              = arg;
        const uintptr_t h = _beginthreadex(
            nullptr,
            static_cast<unsigned>(kWorkerStackBytes),
            [](void* self) -> unsigned {
                auto* t = static_cast<JsWorkerThread*>(self);
                t->entry_(t->arg_);
                return 0;
            },
            this,
            0,
            nullptr
        );
        if (h == 0) {
            return false;
        }
        handle_ = reinterpret_cast<HANDLE>(h);
        return true;
#else
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) {
            return false;
        }
        if (pthread_attr_setstacksize(&attr, kWorkerStackBytes) != 0) {
            pthread_attr_destroy(&attr);
            return false;
        }
        const int rc = pthread_create(&handle_, &attr, entry, arg);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            return false;
        }
        joinable_ = true;
        return true;
#endif
    }

    bool joinable() const {
#if XX_IS_WIN_D
        return handle_ != nullptr;
#else
        return joinable_;
#endif
    }

    void join() {
#if XX_IS_WIN_D
        if (handle_) {
            ::WaitForSingleObject(handle_, INFINITE);
            ::CloseHandle(handle_);
            handle_ = nullptr;
        }
#else
        if (joinable_) {
            pthread_join(handle_, nullptr);
            joinable_ = false;
        }
#endif
    }

    void detach() {
#if XX_IS_WIN_D
        if (handle_) {
            ::CloseHandle(handle_);
            handle_ = nullptr;
        }
#else
        if (joinable_) {
            pthread_detach(handle_);
            joinable_ = false;
        }
#endif
    }

private:

#if XX_IS_WIN_D
    HANDLE handle_         = nullptr;
    void* (*entry_)(void*) = nullptr;
    void* arg_             = nullptr;
#else
    pthread_t handle_{};
    bool      joinable_ = false;
#endif
};



constexpr size_t kMemoryLimit = 64 * 1024 * 1024; ///< JS 内存上限 64MB
/// JS 栈上限 (quickjs 自身检查; 必须小于 [kWorkerStackBytes])
/// - 取 4MB 而非更小值: quickjs 解析/执行使用 C 递归, 插桩构建 (ASan) 下栈帧
///   显著放大, 512KB 会在合法脚本上误报 "Maximum call stack size exceeded"。
constexpr size_t  kStackLimit         = 4 * 1024 * 1024;
constexpr size_t  kTaskTimeoutMs      = 60000;  ///< 单任务 (工具执行等) 超时
constexpr int64_t kPromiseWaitLimitMs = 120000; ///< Promise 等待上限 (绝对截止时间)

/// 每个任务/定时器之后最多泵多少次 Promise 微任务
/// - 业务回调通常不等待 Promise: `netFetch(...).then(...)` 的续体必须在这里被泵出去,
///   否则永远不会执行 (主循环不在其他地方执行 pending job)
/// - 有上限: 脚本里互相调度的死循环不能卡住 JS 线程 (到限就记一条警告)
constexpr int kMaxJobsPerDrain = 10000;

/// JS 面的通知点序号 → 通知型功能埋点 id
///
/// 通知点已经是"通知型功能埋点": 脚本里 `agentxx.onHook(point, fn)` 等价于订阅同名
/// 广播频道, 序号约定保持不变 (0 = 轮次开始 … 6 = 工具结束), 与
/// `agentxx/plugin/api/agentxx_point_ids.h` 的 7 个通知型点一一对应。
inline std::string_view hookPointIdOf(int32_t point) {
    switch (point) {
        case 0:
            return agentxx::plugin::points::TurnStart;
        case 1:
            return agentxx::plugin::points::TurnEnd;
        case 2:
            return agentxx::plugin::points::ModelStart;
        case 3:
            return agentxx::plugin::points::ModelRun;
        case 4:
            return agentxx::plugin::points::ModelEnd;
        case 5:
            return agentxx::plugin::points::ToolStart;
        case 6:
            return agentxx::plugin::points::ToolEnd;
        default:
            return {};
    }
}

/// agentxx 桥方法 magic
enum BridgeMagic {
    B_REGISTER_TOOL = 1,
    B_UNREGISTER_TOOL,
    B_CALL_TOOL,
    B_GET_SHARE_STORE,
    B_LOG,
    B_REGISTER_HOOK,
    B_UNREGISTER_HOOK,
    B_SUBSCRIBE,
    B_UNSUBSCRIBE,
    B_PUBLISH,
    B_SET_TIMEOUT,
    B_CLEAR_TIMEOUT,
    B_LIST_PLUGINS,
    B_GET_PLUGIN,
    // 会话资源扩展 (主程序 plugin_api v8)
    B_ADD_SKILL_DIR,
    B_REMOVE_SKILL_DIR,
    B_ADD_MEMORY_FILE,
    B_REMOVE_MEMORY_FILE,
    B_ADD_MCP_SERVER,
    B_REMOVE_MCP_SERVER,
    // 与 C++ 插件 SDK 一致的查询/声明类接口 (命名同 plugin_kit.h)
    B_SCOPE,
    B_GET_CONFIG,
    B_GET_PLUGIN_ARGS,
    B_GET_LANGUAGE,
    B_SET_LANGUAGE,
    B_REGISTER_TOOL_PERMISSION,
    B_UNREGISTER_TOOL_PERMISSION,
    B_REGISTER_READ_PATH_PERMISSION,
    B_REGISTER_WRITE_PATH_PERMISSION,
    // 网络 (`agentxx.net`): 插件不自己建连接, 一律经主程序的网络服务
    B_NET_CALL,
    B_NET_CANCEL,
    B_NET_FETCH,
    B_NET_DOWNLOAD,
    B_NET_WS_CONNECT,
    B_NET_WS_SEND,
    B_NET_WS_CLOSE,
    B_NET_HTTP_SERVE,
    B_NET_HTTP_RESPOND,
    B_NET_INFO,
    // 后台任务 (`agentxx.agent.runtime` v2): 提交 / 取消 / 查询
    B_SUBMIT_ASYNC_WORK,
    B_CANCEL_ASYNC_WORK,
    B_GET_ASYNC_WORK,
    B_LIST_ASYNC_WORK,
    // 提示词 / 会话 / 上下文 / 执行图 / 挂载查询 (与 C++ 插件 SDK 同名)
    B_GET_PROMPT,
    B_SET_PROMPT,
    B_GET_TOOL_PROMPT,
    B_GET_SESSION_WORK_DIR,
    B_IS_CANCELED,
    // 会话消息 (展示历史 / LLM 上下文; 与 C++ 插件 SDK 同名)
    B_GET_VIEW_MESSAGES,
    B_COUNT_VIEW_MESSAGES,
    B_SET_VIEW_MESSAGES,
    B_APPEND_VIEW_MESSAGES,
    B_UPDATE_VIEW_MESSAGES,
    B_GET_LLM_MESSAGES,
    B_COUNT_LLM_MESSAGES,
    B_SET_LLM_MESSAGES,
    B_APPEND_LLM_MESSAGES,
    B_UPDATE_LLM_MESSAGES,
    B_GET_GRAPH_JSON,
    B_GET_GRAPH_NAME,
    B_SET_GRAPH_JSON,
    B_LIST_MOUNTS,
    B_GET_MOUNT,
    // 会话运行时 (`agentxx.agent.runtime`): 自建根 / 会话通道 / 触发器 / 定时器
    B_MOUNT_ROOT,
    B_UNMOUNT_ROOT,
    B_OPEN_CHANNEL,
    B_CLOSE_CHANNEL,
    B_SEND_INPUT,
    B_CANCEL_CHANNEL,
    B_SELECT_MODEL,
    B_RESPOND_INTERRUPT,
    B_GET_CHANNEL_STATE,
    B_GET_CHANNEL_MESSAGES,
    B_LIST_RUNTIME,
    B_REGISTER_TRIGGER,
    B_UNREGISTER_TRIGGER,
    B_REGISTER_TIMER,
    B_UNREGISTER_TIMER,
    B_EMIT_EVENT,
    // 广播声明 / 读当前值 / 结束流, 会话 share_store 写入, 资源与模型查询
    B_DECLARE_BROADCAST,
    B_READ_BROADCAST,
    B_END_BROADCAST,
    B_ADD_SHARE_STORE,
    B_GET_OWN_RESOURCES,
    B_GET_MODEL_CONFIG,
    // 能力表 (`agentxx.capabilities`): 登记实现行 / 注销 / 自省 / 调用
    // - 脚本侧只开"异步处理器"形态: 脚本回调跑在 JS 线程, 结果经 notify 回主程序
    B_PROVIDE_CAPABILITY,
    B_UNPROVIDE_CAPABILITY,
    B_PROVIDE_POINT,
    B_LIST_CAPABILITIES,
    B_CAPABILITY_INFO,
    B_INVOKE_CAPABILITY,
    // 本插件信息 / 配置文件路径 / 路径权限三态查询 (agent 侧; 与 C++ 插件 SDK 同名)
    B_GET_OWN_INFO,
    B_GET_CONFIG_PATH,
    B_CHECK_PATHS,
    B_FILTER_PATHS,
    // 执行图节点类型: 登记脚本实现的节点 (run 回调) / 注销
    B_REGISTER_NODE_TYPE,
    B_UNREGISTER_NODE_TYPE,
    // JSON 表 (`agentxx.json`): 转义 / 取顶层字符串字段 (agent 与 client 两侧)
    B_JSON_ESCAPE,
    B_JSON_GET_STRING,
    // client 侧桥 (`agentxx.side == "client"`)。与 agent 侧同义的方法复用上面的
    // magic (log / getPluginArgs / getLanguage / setLanguage / subscribe /
    // unsubscribe / publish / setTimeout / clearTimeout), 其余在这里追加
    B_CLIENT_GET_OWN_INFO,
    B_CLIENT_GET_CONFIG_PATH,
    B_CLIENT_GET_STATE,
    B_CLIENT_SEND_INPUT,
    B_CLIENT_REQUEST_CANCEL,
    B_CLIENT_SEND_PLUGIN_DATA,
    B_CLIENT_SHOW_TOAST,
    B_CLIENT_UPDATE_TOOL_DECOR,
    // client 侧声明式界面 (声明项 / 内容 / 插件自建插槽)
    B_CLIENT_REGISTER_UI_ITEM,
    B_CLIENT_UNREGISTER_UI_ITEM,
    B_CLIENT_REGISTER_UI_CONTENT,
    B_CLIENT_UNREGISTER_UI_CONTENT,
    B_CLIENT_PUSH_UI_CONTENT,
    B_CLIENT_UPDATE_UI_SLOT,
    B_CLIENT_OPEN_OVERLAY,
    B_CLIENT_CLOSE_OVERLAY,
    // client 侧交互面 (命令 / 动作绑定 / 定时器 / 快捷键)
    B_CLIENT_REGISTER_COMMAND,
    B_CLIENT_UNREGISTER_COMMAND,
    B_CLIENT_BIND_ACTION,
    B_CLIENT_UNBIND_ACTION,
    B_CLIENT_SET_TIMER,
    B_CLIENT_CANCEL_TIMER,
    B_CLIENT_IS_REGION_VISIBLE,
    B_CLIENT_REGISTER_KEYBIND,
    B_CLIENT_UNREGISTER_KEYBIND,
    B_CLIENT_LIST_KEYBINDS,
};

/// 一次工具执行的跨线程状态 (脚本经 `ctx.isCanceled()` 轮询)
///
/// - `canceled`: 主程序请求取消 (会话取消 / 超时 / 后台任务取消)
/// - 脚本不查就继续跑完 (与 C++ SDK 的协作式取消同语义)
/// - 状态对象由引擎在飞表保活, op 句柄只作查找键 (取消路径不解引用)
struct JsToolOp {
    std::atomic<bool> canceled{false};
};

/// 工具执行请求/结果 (execute 桥跨线程传递)
struct ToolExecReq {
    std::string args, tid, tcid;
    /// 结果正文 (原样字节; 不经过 JSON)
    std::string result;
    /// 结果元数据 JSON (脚本返回 `attachments` 时才有, 否则空)
    std::string payload;
    std::string error;
    /// Promise 被拒绝或超时: 工具调用必须映射为 FAILED (不再当成成功文本)
    bool failed = false;
    /// 引擎停止/取消: 工具调用映射为 Canceled
    bool Canceled = false;
    /// 插件工具返回 `{status, text}` 时的终态 (默认 OK)
    /// - `ok` / `failed` / `interrupted` / `canceled`, 未知取值按 `ok`
    int32_t     status = PLUGINXX_OPERATOR_OK;
    bool done          = false;
    /// 本次执行的跨线程取消状态 (与 [JsToolOp] 同一对象)
    std::shared_ptr<JsToolOp> op;
    /// 本次执行的 id (脚本 `ctx.isCanceled()` 按它查状态)
    int64_t                   opId = 0;
};

/// 工具绑定 (注册工具时创建, 由 JsPluginCtx 持有; execute 回调期间存活
/// 由主程序 inflight 计数保证)
/// - `JsPluginCtx` 定义在本文件后面 (桥里要用弱/强引用), 这里先声明
struct JsPluginCtx;

struct JsToolBinding {
    JsEngine*   engine = nullptr;
    /// 所属实例键 (脚本名 + 挂载作用域): 同名工具在不同 agent 上各有自己的绑定
    std::string instanceKey;
    std::string name;
};

/// 功能埋点/广播绑定 (订阅时创建, 由 JsPluginCtx 持有; 回调期间存活由主程序
/// inflight 计数保证)
struct JsHookBinding {
    JsEngine*   engine = nullptr;
    /// 所属实例键 (脚本名 + 挂载作用域)
    std::string instanceKey;
    /// 订阅的频道全名 (派发时按它过滤: 一次派发只调该频道的处理器)
    std::string topic;
    /// 本订阅在实例订阅表 (`JsPluginCtx::agents`) 里的下标
    /// - `>= 0` 时只调这一条: 同一频道多个订阅各收一次, 不会互相重复调用
    /// - `-1` = 按 topic 匹配全部 (旧行为/兜底)
    int64_t token = -1;
};

/// 一条由脚本实现的接口表能力行 (功能埋点实现行也是它)
///
/// - 由引擎分配并保留到引擎析构: 主程序把本对象地址作为处理器的 `user_data`,
///   可能在任意线程读 `fnToken` / `dead` (故为原子); 移除时只标失效不释放,
///   避免还在飞的调用碰到已释放内存
/// - 脚本函数本体按 `fnToken` 存在实例的 `capCallbacks` 里 (JSValue 只在 JS 线程释放)
struct JsCapImpl {
    JsEngine*            engine = nullptr;
    std::string          instanceKey;
    std::string          capId;    ///< 注册时写的 id (短名或全名)
    std::string          ownerTag; ///< 同一实例内区分多行 (可空)
    /// 功能埋点形态: 返回值按 `pointAnswer` 规范化 (`{"value": …}` / `{"disable": true}`)
    bool                 pointMode = false;
    std::atomic<int64_t> fnToken{0};
    std::atomic<bool>    dead{false};
};

/// 一次能力调用的跨线程记账 (处理器启动时建, 结束时销毁)
///
/// 主程序把本对象地址作为 op 句柄回传 `capImplCancel`, 因此必须在结束前一直存活;
/// `settled` 保证完成通知恰好一次 (正常完成 / 取消 / 引擎停止三条路径).
struct JsCapCall {
    JsEngine*                engine = nullptr;
    std::string              instanceKey;
    std::string              capId;
    int64_t                  fnToken = 0;
    std::string              argsJson;
    bool                     pointMode = false;
    /// 执行图节点类型 (回答是节点输出 JSON, 不做功能埋点的包装)
    bool                     graphNode = false;
    PluginxxOperatorNotify   notify{};
    std::atomic<bool>        settled{false};
};

/// 一条由脚本实现的执行图节点类型
///
/// - 主程序把本对象地址当 `user_data` (节点执行时回传), 因此必须活到引擎析构
/// - 节点执行也是异步操作约定 (`notify->done`), 与能力行同一套跨线程记账
struct JsGraphNodeType {
    JsEngine*            engine = nullptr;
    std::string          instanceKey;
    std::string          typeName;
    std::atomic<int64_t> fnToken{0};
    std::atomic<bool>    dead{false};
};

/// Promise 跨线程完成桥的公共部分
///
/// - 主程序完成回调在 io 线程: 只复制结果, 再经 [JsEngine::postBridgeSettle]
///   把结算任务交给 JS 线程
/// - `resolve` / `reject` 是 JS 线程所属的引用, 只在 JS 线程释放
/// - `settled` 保证完成通知恰好被一条路径处理 (正常完成 / 取消 / 引擎停止)
struct JsPromiseBridge {
    JsEngine*         engine  = nullptr;
    JSContext*        ctx     = nullptr;
    JSValue           resolve = JS_UNDEFINED;
    JSValue           reject  = JS_UNDEFINED;
    std::atomic<bool> settled{false};
};

/// 一次 `invokeCapability` 的跨线程完成桥
/// - Promise 总是 resolve 成结果对象 `{ok, status, value|error}`, 不 reject
struct JsCapInvokeBridge : JsPromiseBridge {};

/// JS 内 callTool 的跨线程完成桥
/// - 完成回调运行在主程序 io 线程: 结果在 JS 线程 settle 成 resolve / reject
struct JsCallBridge : JsPromiseBridge {};

/// JS 内网络 Promise 的跨线程完成桥
/// - 网络失败不是异常: Promise 总是 resolve 成结果对象, 业务结论看 `ok`
///   (与 C++ 侧 `NetResult` 的用法一致)
struct JsNetBridge : JsPromiseBridge {
    std::atomic<int64_t> requestId{0}; ///< 受理时给出的请求号 (之后用于 netCancel)
};

/// 一次表调用的结果 (跨线程复制用; 语义与 kit 的 `TableOpResult` 一致)
///
/// - `startError` 非空 = 主程序没有受理 (此时没有完成回调), `status` 无意义
/// - 已受理但 `status != OK` = 执行期失败或取消, 正文是原因
struct JsTableResult {
    int32_t     status = PLUGINXX_OPERATOR_FAILED;
    std::string payload;
    std::string startError;

    bool ok() const noexcept {
        return startError.empty() && status == PLUGINXX_OPERATOR_OK;
    }

    std::string_view text() const noexcept {
        return payload;
    }
};

/// 一次表调用的回调上下文 (交给主程序的 `user_data`)
///
/// 主程序不读 `user_data` 的内容 (只按原样传递),
/// 所以**不能**把序号直接当指针传 ———— 这里的每个令牌都是一块真实内存,
/// 由完成回调释放 (主程序丢掉回调时它会泄漏一块 24 字节的内存, 与 kit 的
/// `tableOpCallback` 同一约定)。
struct JsBridgeToken {
    JsEngine* engine = nullptr;
    uint64_t  id     = 0; ///< 在飞表里的键
};

/// 一次脚本侧表调用的跨线程完成桥
///
/// 脚本侧每次表调用都走它: 提交后当场返回 Promise, 完成回调在主程序 io 线程 (只复制
/// 结果并投递 settle), resolve/reject 只在 JS 线程释放。`transform` 把结果变成
/// resolve 值 (失败也走它), 因此 Promise 永不 reject。
///
/// 存活: 桥由引擎的在飞表 (`JsEngine::tableBridges_`) 持强引用; 结算后从表里取下,
/// 回调自带的本地引用把它带到任务执行完。引擎停止时剩余桥由 JS 线程按失败结算
/// (transform 里保管的 JS 引用必须在那里放开, 否则 JSContext 释放后留下 gc 对象)。
struct JsTableBridge : JsPromiseBridge {
    uint64_t          id = 0; ///< 在飞表里的键
    std::function<JSValue(JSContext*, const JsTableResult&)> transform;
    /// 所属实例 (强引用): 结算前 JSContext 不得释放
    std::shared_ptr<JsPluginCtx> owner;
};

/// 主程序回调 → JS 线程的登记 (后台任务事件 / 会话通道事件共用)
/// - 与 JS 实例生命周期解耦: 实例先销毁时事件在 JS 线程查不到回调, 直接丢弃
/// - 终态事件 (后台任务 finished/canceled、通道 closed) 到达时释放;
///   引擎销毁时清理尚未收到终态的残留
struct JsCallbackHook {
    JsEngine*   engine = nullptr;
    std::string instanceKey;
    int64_t     token = 0; ///< JS 侧回调表的键
};

/// 一次内容生成调用 (client io 线程创建, 交给 JS 线程执行)
///
/// - 上下文是主程序给的只读借用视图, 跨线程后生命周期不保证: 必须在这里拷一份
/// - 结果不在这里等: 生成函数返回后由 [JsReply] 经完成通知交回主程序 (可能立即,
///   也可能等脚本 Promise resolve)
struct JsContentCall {
    std::string slot;
    std::string id;
    std::string ctxJson; ///< 生成函数的上下文 (只含内容声明的变量)
};

/// 回答型回调 (工具渲染 / 命令 execute) 的收尾凭据
///
/// 主程序要求“内容经完成通知恰好一次交回”。脚本侧可能
/// - 直接返回字符串 / 数组 → 立即交回 (与改造前一样当帧拿到内容);
/// - 返回 Promise → 挂 `then`/`catch`, resolve 后再交回。
///
/// 生命周期: 首次交回后自行释放。脚本返回的 Promise 永不 settle 时本对象会留下
/// 一个 (与主程序对“插件不答”的处理一致: 只是那一条内容一直用默认渲染)。
struct JsReply {
    PluginxxOperatorNotify notify{};      ///< 主程序的完成通知
    bool                   collapsed = true; ///< 折叠内容只认文本
    bool                   command   = false; ///< 命令: 任意值转 JSON 文本
    /// 界面内容: 返回值包成 `{"json": <界面文档>}` (见 contentPayloadText)
    bool content = false;
};

/// client 侧内容注册项
///
/// - 注册/注销在 JS 线程, 生成调用由主程序在插件执行线程发起
/// - **不含 JSValue**: 脚本函数按 token 存在 `JsPluginCtx::clientCallbacks` 里,
///   因此本对象可被任意线程释放 (满足"JSValue 只在 JS 线程释放")
/// - 生命周期覆盖引擎: 它作为 `user_data` 被主程序持有, 移除时移进
///   `retiredContents_` 而不就地释放
struct JsContentReg {
    JsEngine*   engine = nullptr;
    std::string instanceKey;
    std::string slot; ///< 插槽全名
    std::string id;   ///< 内容短名
    /// 生成上下文里的广播表 (`{名字: 广播 id}`; JSON 对象文本)
    ///
    /// 主程序按广播 id 作键给值, 调用脚本函数前在这里换成脚本写的名字。
    std::string broadcastsJson = "{}";
    /// 生成函数 token (0 = 已释放)
    /// - 原子: 生成调用会读它, JS 线程会抹零
    std::atomic<int64_t> fnToken{0};
    std::atomic<bool>    dead{false}; ///< JS 侧已释放: 生成调用直接失败
};

/// client 侧脚本回调登记 (命令 / 动作 / 定时器 / 快捷键共用)
///
/// - 主程序以 `user_data` 持有本结构: 由引擎分配并放在 `clientCbs_` 里, 脚本卸载只标
///   `dead`; 登记在注销类表调用已完成 (主程序不会再回调它) 后由
///   [JsEngine::releaseClientCallback] 释放, 其余留到引擎析构
/// - 脚本函数本体按 `fnToken` 存在实例的 `clientCallbacks` 里,
///   因此这里同样不含 JSValue
struct JsClientCallback {
    JsEngine*            engine = nullptr;
    std::string          instanceKey;
    /// 脚本函数 token (0 = 已注销); 原子: io 线程的回调会读
    std::atomic<int64_t> fnToken{0};
    std::atomic<bool>    dead{false};
    /// 展示用标签 (命令名 / 归属 id / 键位), 只作日志与回调参数
    std::string label;
};

/// 一次命令执行回调 (命令 execute: 脚本返回值经 [JsReply] 交回)
struct JsCommandCall {
    std::string argsJson;
};

/// client 侧句柄类别 (`JsPluginCtx::ClientHandle::kind`)
///
/// client 表用不透明指针做句柄; JS 的 number 存指针会丢精度, 所以换成整数 token,
/// 按类别查回真实指针。
enum class ClientHandleKind : int32_t {
    Timer   = 1, ///< AgentxxTimer*
    Keybind = 2, ///< AgentxxKeybind*
};

/// JS 插件上下文 (生命周期: plugins_ / mirror / 进行中任务共享持有)
/// - 一个实例 = 一份 (脚本, 挂载作用域) 组合: 每个 agent 各自一份 JSContext,
///   脚本里的全局状态因而天然按 agent 隔离 (与 C++ 插件"一插件多 agent 挂载"一致)
/// - 数据成员仅 JS 线程访问 (deleted/inflight 亦仅 JS 线程, 任务串行)
/// - JSContext 释放: 析构函数 (全部进行中的任务结束后由最后一个持有者析构)
struct JsPluginCtx {
    std::string name;        ///< 脚本 (JS 插件) 名
    std::string instanceKey; ///< 实例键 (脚本名 + '\x1f' + 作用域键)
    JSContext*          ctx      = nullptr;
    const PluginxxHost* host     = nullptr; ///< 调用方 (JS 插件薄壳) 的主程序句柄
    JsEngine*           engine   = nullptr;
    bool                deleted  = false; ///< 已卸载 (入队任务检查后跳过)
    /// 自引用 (弱): 定时器到期时要确认实例仍存活
    /// - 加载期实例还没进 plugins_/mirror_, 按实例键查不到它
    std::weak_ptr<JsPluginCtx> self;
    size_t              inflight = 0;     ///< 进行中的任务数 (execute/hook/event)
    /// 本实例所属挂载作用域 (agent): 注册/查询类调用都要带它
    std::string      scopeAgentId;
    uint64_t         scopeSeq = 0;
    PluginxxScopeRef scopeRef{};
    /// 工具表: 普通对象 name -> {execute, name, description}
    JSValue tools = JS_UNDEFINED;
    /// 通知回调表: Array(7) 元素为 fn 或 null
    /// 订阅表: Array of {topic, handler, token}
    JSValue                                     agents = JS_UNDEFINED;
    std::vector<std::unique_ptr<JsToolBinding>> toolBindings;
    std::vector<std::unique_ptr<JsHookBinding>> hookBindings;
    /// 后台任务事件回调: token -> fn (提交时登记; 随上下文释放)
    std::map<int64_t, JSValue> asyncWorkCallbacks;
    /// 会话通道事件回调: token -> fn (开通道时登记; 随上下文释放)
    std::map<int64_t, JSValue> channelCallbacks;
    /// 能力实现行回调: token -> fn (provideCapability / providePoint 时登记)
    /// - 引擎侧的能力行只记 token, JSValue 始终由本实例拥有, 只在 JS 线程释放
    std::map<int64_t, JSValue> capCallbacks;
    /// 能力实现行回调 token 自增源 (仅 JS 线程使用)
    int64_t nextCapToken = 0;
    /// client 侧工具特化渲染回调与其它脚本回调: token -> fn
    /// (注册渲染器 / 命令 / 动作 / 定时器 / 快捷键时登记; 随上下文释放)
    /// - 引擎侧只记 token, JSValue 始终由本实例拥有
    std::map<int64_t, JSValue> clientCallbacks;
    /// client 侧广播订阅: token -> 主程序订阅句柄 (退订时用)
    /// client 侧广播订阅: token -> {主程序订阅句柄, 实例订阅表下标}
    /// - 句柄用于退订; 下标用于把订阅表里的处理器置空 (派发按它找回调)
    struct ClientSub {
        PluginxxSubscription* sub   = nullptr;
        int64_t               entry = -1;
    };
    std::map<int64_t, ClientSub> clientSubs;
    /// client 侧展示项/定时器/快捷键句柄: token -> 句柄
    /// - client 表用不透明指针作句柄, JS 数字精度不够直接存指针, 因此换 token
    /// - 只存地址: 句柄本身由主程序持有 (实例卸载时释放)
    struct ClientHandle {
        int32_t     kind   = 0; ///< ClientHandleKind
        void*       handle = nullptr;
        std::string id;         ///< 注册时的 id / keys (注销与日志用)
    };
    std::map<int64_t, ClientHandle> clientHandles;
    /// client 侧回调登记: 键 (`cmd:<名>` / `act:<归属>` / `timer:<token>` / `keybind:<token>`)
    /// -> 回调项; 注销时据此标失效并释放脚本函数
    std::map<std::string, JsClientCallback*, std::less<>> clientCbByKey;
    /// 回调 token 自增源 (仅 JS 线程使用)
    int64_t nextCallbackToken = 0;
    /// 脚本初始化事务的撤销动作 (注册工具/通知/订阅/资源成功时按序追加)。
    /// 顶层执行失败或脚本卸载时逆序执行, 主程序侧不留任何残留注册。
    std::vector<std::function<void()>> rollbackActions;

    /// 填挂载作用域 (agent_id 拷入自有存储, scopeRef.id 指向它, 有效期同本对象)
    void setScope(std::string_view agentId, uint64_t seq) {
        scopeAgentId.assign(agentId.data(), agentId.size());
        scopeSeq             = seq;
        scopeRef             = PluginxxScopeRef{};
        scopeRef.struct_size = static_cast<uint32_t>(sizeof(PluginxxScopeRef));
        scopeRef.flags       = 0;
        scopeRef.id = agentxx::plugin::PluginStringView::from(
            scopeAgentId.data(),
            scopeAgentId.size()
        );
        scopeRef.seq = scopeSeq;
    }

    /// 本实例的挂载引用 (未设作用域时为 nullptr)
    const PluginxxScopeRef* scope() const {
        return scopeAgentId.empty() ? nullptr : &scopeRef;
    }

    /// 逆序执行并清空撤销动作; 单个动作失败只忽略 (注销本身幂等)。
    void runRollback() {
        for (auto it = rollbackActions.rbegin(); it != rollbackActions.rend(); ++it) {
            try {
                (*it)();
            } catch (...) {
            }
        }
        rollbackActions.clear();
    }

    ~JsPluginCtx();

    /// 释放 JS 侧状态 (上下文延后释放), 可重复调用
    /// - 构造时没有 JS 侧状态时也安全
    void releaseJs();
};

/// 一次 JS 侧调用期间给实例记进行中计数, 析构时减回
struct JsInflightGuard {
    JsPluginCtx* pctx = nullptr;

    explicit JsInflightGuard(JsPluginCtx* p) :
        pctx(p) {
        if (pctx) {
            pctx->inflight++;
        }
    }

    ~JsInflightGuard() {
        if (pctx) {
            pctx->inflight--;
        }
    }

    JsInflightGuard(const JsInflightGuard&)            = delete;
    JsInflightGuard& operator=(const JsInflightGuard&) = delete;
};


} // namespace agentxx_js_detail

using namespace agentxx_js_detail;
