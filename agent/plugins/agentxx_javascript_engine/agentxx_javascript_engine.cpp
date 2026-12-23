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

class JsEngine;

namespace {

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

} // namespace

namespace {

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
std::string_view hookPointIdOf(int32_t point) {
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

} // namespace

// =====================================================================
// JsEngine
// =====================================================================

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
            auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_IFACE_LOG);
            logIface_
                = static_cast<const PluginxxLogIface*>(host->vtable->query_interface(host, &iidSv));
        }
    }

    /// 守卫异常日志 (noexcept; 经本实例主程序接口表输出 —— 多实例约定:
    /// 不读任何全局, 日志归属精确到本引擎实例)
    void guardLog(const char* msg) const noexcept {
        agentxx::plugin::logTo(
            engineHost_,
            logIface_,
            4,
            "agentxx_javascript_engine",
            msg ? msg : ""
        );
    }

    /// 普通运行日志 (level: 1=trace 2=info 3=warn 4=error)
    void logAt(int level, const char* msg) const noexcept {
        agentxx::plugin::logTo(
            engineHost_,
            logIface_,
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
    const PluginxxLogIface* logIface_ = nullptr;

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
        const agentxx::plugin::AgentIfaces iface
            = agentxx::plugin::AgentIfaces::query(engineHost_);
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
        if (phase == AGENTXX_PLUGIN_ASYNC_WORK_EVT_FINISHED
            || phase == AGENTXX_PLUGIN_ASYNC_WORK_EVT_CANCELED) {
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
        if (phase == AGENTXX_PLUGIN_ASYNC_WORK_EVT_FINISHED
            || phase == AGENTXX_PLUGIN_ASYNC_WORK_EVT_CANCELED) {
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
        if (copy.kind == AGENTXX_PLUGIN_CHANNEL_EVT_CLOSED) {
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
        if (event.kind == AGENTXX_PLUGIN_CHANNEL_EVT_CLOSED) {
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
        const PluginxxCapabilitiesIface* caps,
        int                              argc,
        JSValueConst*                    argv,
        bool                             pointMode,
        const char*                      label
    );
    static JSValue capabilityUnprovideValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesIface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue capabilityListValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesIface* caps
    );
    static JSValue capabilityInfoValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesIface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue capabilityInvokeValue(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesIface* caps,
        int                              argc,
        JSValueConst*                    argv
    );
    static JSValue jsonEscapeValue(
        JSContext*               ctx,
        JsPluginCtx*             pctx,
        const PluginxxJsonIface* jsonIface,
        int                      argc,
        JSValueConst*            argv
    );
    static JSValue jsonGetStringValue(
        JSContext*               ctx,
        JsPluginCtx*             pctx,
        const PluginxxJsonIface* jsonIface,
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
        const AgentxxPluginGraphIface* graph,
        const std::string&             typeName,
        JSValueConst                   run,
        const std::string&             configSchema
    );

    /// 撤销本实例的节点类型 (JS 线程; 不存在的类型什么也不做)
    void unregisterGraphNodeRow(
        JSContext*                     ctx,
        JsPluginCtx*                   pctx,
        const AgentxxPluginGraphIface* graph,
        const std::string&             typeName
    );

    /// 登记一条脚本实现的能力行 (JS 线程; 返回 Promise<boolean>)
    /// - 一条行 = 一个 [JsCapImpl] (主程序持有它的地址) + 一个回调 token + 一个撤销动作
    /// - 同一 (id, ownerTag) 重复登记先撤旧行 (后登记者覆盖)
    JSValue provideCapabilityRow(
        JSContext*                       ctx,
        JsPluginCtx*                     pctx,
        const PluginxxCapabilitiesIface* caps,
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
        const PluginxxCapabilitiesIface* caps,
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

    std::string extractException(JSContext* ctx, JSValue exc) {
        (void)exc;
        JSValue     e = JS_GetException(ctx);
        std::string s = valueToJsonString(ctx, e);
        JS_FreeValue(ctx, e);
        return s;
    }

    /// 界面内容载荷: `{"json": <界面文档>}` (脚本给 `{json, data}` 形态时原样用)
    ///
    /// - 对象 / 数组: 当成界面文档, 外面补一层 `json`
    /// - 字符串: 是 JSON 就当文档, 否则当成一段文字 (内容约定允许脚本只给一行字)
    /// - 其它形态: 空串 (= 本次没有内容)
    static std::string contentPayloadText(JSContext* ctx, JSValueConst value) {
        auto wrap = [](const std::string& docText) {
            return std::string{"{\"json\":"} + docText + "}";
        };
        if (JS_IsString(value)) {
            const std::string text = jsToCppString(ctx, value);
            if (text.empty()) {
                return {};
            }
            bool parsedOk = false;
            try {
                (void)utilxx_base::Json::parse(text);
                parsedOk = true;
            } catch (...) {
            }
            if (parsedOk) {
                return wrap(text);
            }
            utilxx_base::Json line = utilxx_base::Json::object();
            line["kind"]           = "Text";
            line["text"]           = text;
            utilxx_base::Json doc  = utilxx_base::Json::object();
            doc["blocks"]          = utilxx_base::Json::array({line});
            return wrap(doc.dump());
        }
        if (JS_IsObject(value) && !JS_IsFunction(ctx, value)) {
            JSValue    jv      = JS_GetPropertyStr(ctx, value, "json");
            const bool hasJson = !JS_IsUndefined(jv) && !JS_IsNull(jv);
            JS_FreeValue(ctx, jv);
            const std::string text = valueToJsonString(ctx, value);
            return hasJson ? text : wrap(text);
        }
        return {};
    }


    /// 值 → 字符串 (对象 JSON 序列化; 字符串原样; 其他 String() 转换)
    static std::string valueToJsonString(JSContext* ctx, JSValueConst v) {
        if (JS_IsString(v) || JS_IsUndefined(v) || JS_IsNull(v) || JS_IsBool(v) || JS_IsNumber(v)) {
            const char* s   = JS_ToCString(ctx, v);
            std::string out = s ? s : "";
            JS_FreeCString(ctx, s);
            return out;
        }
        JSValue json = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(json)) {
            JS_FreeValue(ctx, json);
            const char* s   = JS_ToCString(ctx, v);
            std::string out = s ? s : "";
            JS_FreeCString(ctx, s);
            return out;
        }
        const char* s   = JS_ToCString(ctx, json);
        std::string out = s ? s : "";
        JS_FreeCString(ctx, s);
        JS_FreeValue(ctx, json);
        return out;
    }

    static std::string jsToCppString(JSContext* ctx, JSValueConst v) {
        const char* s   = JS_ToCString(ctx, v);
        std::string out = s ? s : "";
        JS_FreeCString(ctx, s);
        return out;
    }

    /// 读对象属性为字符串 (属性不存在 / 非字符串时返回空)
    static std::string propString(JSContext* ctx, JSValueConst obj, const char* key) {
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    }

    /// 往本实例订阅表追加一条处理器, 返回下标 token
    ///
    /// - client 侧订阅没有 `agents` 之外的登记表 (句柄在 `clientSubs`), 但回调派发
    ///   同样经 `doEventFire`, 所以也要在这里存一份处理器
    static int64_t appendSubEntry(
        JSContext*         ctx,
        JsPluginCtx*       pctx,
        const std::string& topic,
        JSValueConst       handler,
        JSValueConst       on_end
    ) {
        JSValue  lenVal = JS_GetPropertyStr(ctx, pctx->agents, "length");
        uint32_t len    = 0;
        JS_ToUint32(ctx, &len, lenVal);
        JS_FreeValue(ctx, lenVal);
        JSValue entry = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, entry, "topic", JS_NewStringLen(ctx, topic.data(), topic.size()));
        JS_SetPropertyStr(ctx, entry, "handler", JS_DupValue(ctx, handler));
        if (JS_IsFunction(ctx, on_end)) {
            JS_SetPropertyStr(ctx, entry, "onEnd", JS_DupValue(ctx, on_end));
        }
        JS_SetPropertyStr(ctx, entry, "token", JS_NewInt32(ctx, static_cast<int32_t>(len)));
        JS_SetPropertyUint32(ctx, pctx->agents, len, entry);
        return static_cast<int64_t>(len);
    }

    /// 读对象属性为 64 位整数 (不存在 / 非数字时返回默认值; 布尔按 1/0)
    static int64_t propInt64(JSContext* ctx, JSValueConst obj, const char* key, int64_t def) {
        JSValue v   = JS_GetPropertyStr(ctx, obj, key);
        int64_t out = def;
        if (JS_IsNumber(v)) {
            JS_ToInt64(ctx, &out, v);
        } else if (JS_IsBool(v)) {
            out = JS_ToBool(ctx, v) != 0 ? 1 : 0;
        }
        JS_FreeValue(ctx, v);
        return out;
    }

    /// 读对象属性为布尔 (不存在时返回默认值; 数字非 0 也算真)
    static bool propBool(JSContext* ctx, JSValueConst obj, const char* key, bool def) {
        JSValue v   = JS_GetPropertyStr(ctx, obj, key);
        bool    out = def;
        if (JS_IsBool(v) || JS_IsNumber(v)) {
            out = JS_ToBool(ctx, v) != 0;
        }
        JS_FreeValue(ctx, v);
        return out;
    }

    /// 读对象属性为 JSON 文本 (对象/数组序列化, 字符串原样, 其它返回空)
    /// - 用于把 JS 对象原样交给主程序的 JSON 参数 (工具策略 / 插件挂载 / 名称列表)
    static std::string propJson(JSContext* ctx, JSValueConst obj, const char* key) {
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        } else if (JS_IsObject(v) && !JS_IsFunction(ctx, v)) {
            out = valueToJsonString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    }

    /// 参数 JSON 文本: 字符串按原样 (已是 JSON 文本), 对象/数组序列化, 缺省 `{}`
    static std::string argsJsonText(JSContext* ctx, JSValueConst v) {
        if (JS_IsUndefined(v) || JS_IsNull(v)) {
            return "{}";
        }
        std::string text
            = JS_IsString(v) ? jsToCppString(ctx, v) : valueToJsonString(ctx, v);
        return text.empty() ? std::string{"{}"} : text;
    }

    /// `subscribe(topic, handler, options)` 的 options → 主程序的 options_json
    ///
    /// 只带认识的字段 (`intervalMs` = 通知间隔毫秒; `mode` = `delay` / `drop`),
    /// 其它字段忽略; 一个都没给时返回空串, 主程序按"不限频"处理。
    /// `onEnd` 不在这里 —— 它决定订阅用哪个表成员 (`subscribe_broadcast_ex`)。
    static std::string subscribeOptionsJsonOf(JSContext* ctx, JSValueConst opt) {
        if (!JS_IsObject(opt)) {
            return {};
        }
        const int64_t     interval = propInt64(ctx, opt, "intervalMs", 0);
        const std::string mode     = propString(ctx, opt, "mode");
        const bool        modeOk   = mode == "delay" || mode == "drop";
        std::string       out      = "{";
        if (interval > 0) {
            out += fmt::format("\"intervalMs\":{}", interval);
        }
        if (modeOk) {
            if (out.size() > 1) {
                out += ",";
            }
            out += fmt::format("\"mode\":\"{}\"", mode);
        }
        out += "}";
        return out.size() > 2 ? out : std::string{};
    }

    /// 读 JS 数组里的字符串项 (非数组 / 非字符串项跳过)
    static std::vector<std::string> jsStringArray(JSContext* ctx, JSValueConst arr) {
        std::vector<std::string> out;
        if (!JS_IsArray(arr)) {
            return out;
        }
        JSValue lenVal = JS_GetPropertyStr(ctx, arr, "length");
        uint32_t len   = 0;
        JS_ToUint32(ctx, &len, lenVal);
        JS_FreeValue(ctx, lenVal);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue item = JS_GetPropertyUint32(ctx, arr, i);
            if (JS_IsString(item)) {
                out.push_back(jsToCppString(ctx, item));
            }
            JS_FreeValue(ctx, item);
        }
        return out;
    }

    /// 权限作用域参数 → `AGENTXX_PLUGIN_PERMISSION_SCOPE_*`
    /// - 接受 `"read"` / `"write"` 或数字; 其它按读处理
    static int32_t permissionScopeOf(JSContext* ctx, JSValueConst v) {
        if (JS_IsString(v)) {
            const std::string text = jsToCppString(ctx, v);
            if (text == "write") {
                return AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE;
            }
            return AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
        }
        int32_t num = 0;
        if (JS_IsNumber(v) && JS_ToInt32(ctx, &num, v) == 0
            && num == AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE) {
            return AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE;
        }
        return AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
    }

    /// 能力登记的 `impls` 取值 ("one" | "many", 缺省 many)
    static int32_t capabilityImplsOf(JSContext* ctx, JSValueConst opt) {
        return propString(ctx, opt, "impls") == "one" ? PLUGINXX_CAPABILITY_IMPLS_ONE
                                                       : PLUGINXX_CAPABILITY_IMPLS_MANY;
    }

    /// 能力登记的 `merge` 取值 ("none" | "first" | "veto", 缺省 first)
    static int32_t capabilityMergeOf(JSContext* ctx, JSValueConst opt) {
        const std::string text = propString(ctx, opt, "merge");
        if (text == "none") {
            return PLUGINXX_CAPABILITY_MERGE_NONE;
        }
        if (text == "veto") {
            return PLUGINXX_CAPABILITY_MERGE_VETO;
        }
        return PLUGINXX_CAPABILITY_MERGE_FIRST;
    }

    /// 能力登记的 `phases` 取值 (数组: impl / before / after, 缺省只开 impl)
    static uint32_t capabilityPhasesOf(JSContext* ctx, JSValueConst opt) {
        JSValue phasesVal = JS_GetPropertyStr(ctx, opt, "phases");
        uint32_t mask     = 0;
        for (const auto& name : jsStringArray(ctx, phasesVal)) {
            if (name == "impl") {
                mask |= PLUGINXX_CAPABILITY_PHASE_MASK_IMPL;
            } else if (name == "before") {
                mask |= PLUGINXX_CAPABILITY_PHASE_MASK_BEFORE;
            } else if (name == "after") {
                mask |= PLUGINXX_CAPABILITY_PHASE_MASK_AFTER;
            }
        }
        JS_FreeValue(ctx, phasesVal);
        return mask == 0 ? PLUGINXX_CAPABILITY_PHASE_MASK_IMPL : mask;
    }

    /// 生成上下文：把广播 id 作键的上下文换成脚本写的名字（`args` / `values` / `data` 原样保留）
    ///
    /// 主程序只知道广播 id（框架的 `deps_json` 只收 id），脚本用 `{"名字": "广播 id"}`
    /// 写 `broadcasts`，所以这里按名字表换一次键。
    static std::string mapContentCtxJson(
        const std::string& broadcastsJson,
        const std::string& ctxJson
    ) {
        if (broadcastsJson.empty() || ctxJson.empty()) {
            return ctxJson;
        }
        try {
            const auto table = utilxx_base::Json::parse(broadcastsJson);
            if (!table.is_object()) {
                return ctxJson;
            }
            const auto raw = utilxx_base::Json::parse(ctxJson);
            if (!raw.is_object()) {
                return ctxJson;
            }
            utilxx_base::Json out = utilxx_base::Json::object();
            for (const auto& [name, id] : table.items()) {
                (void)name;
                if (id.is_string()) {
                    const auto it = raw.find(id.get<std::string>());
                    out[name]     = it != raw.end() ? *it : utilxx_base::Json{};
                }
            }
            // 作用域三段原样带过去（文档与生成函数用同一份）
            for (const char* key : {"args", "values", "data"}) {
                if (const auto it = raw.find(key); it != raw.end()) {
                    out[key] = *it;
                }
            }
            return out.dump();
        } catch (...) {
            return ctxJson;
        }
    }

    /// JSON 文本 → JS 值 (不是合法 JSON 时按字符串返回; 空文本返回 null)
    static JSValue jsonTextToValue(JSContext* ctx, const std::string& text, const char* tag) {
        if (text.empty()) {
            return JS_NULL;
        }
        JSValue out = JS_ParseJSON(ctx, text.c_str(), text.size(), tag);
        if (JS_IsException(out)) {
            JS_FreeValue(ctx, out);
            out = JS_NewStringLen(ctx, text.data(), text.size());
        }
        return out;
    }

    /// 失败结果对象 `{ok:false, error, message}` (网络与后台任务共用同一种形状)
    static JSValue netErrorObject(
        JSContext*         ctx,
        const std::string& error,
        const std::string& message
    ) {
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "error", JS_NewStringLen(ctx, error.data(), error.size()));
        if (!message.empty()) {
            JS_SetPropertyStr(
                ctx,
                obj,
                "message",
                JS_NewStringLen(ctx, message.data(), message.size())
            );
        }
        return obj;
    }

    /// 网络结果 JSON → JS 值
    /// - 结果 JSON 一律是对象 (`{ok:...}`); 解析不出来时按失败兜底
    static JSValue netResultValue(JSContext* ctx, const std::string& json) {
        if (json.empty()) {
            JSValue obj = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, obj, "ok", JS_TRUE);
            return obj;
        }
        JSValue out = JS_ParseJSON(ctx, json.c_str(), json.size(), "<net>");
        if (!JS_IsException(out) && JS_IsObject(out)) {
            return out;
        }
        JS_FreeValue(ctx, out);
        return netErrorObject(ctx, "invalid_result", json);
    }

    /// 网络表入口的结果码 + 结果 JSON → JS 值
    /// - 入口失败与业务失败同一种形状: 调用方只看 `ok`
    static JSValue netOutcomeToValue(JSContext* ctx, int32_t code, const std::string& json) {
        if (code == PLUGINXX_RESULT_OK) {
            return netResultValue(ctx, json);
        }
        const char* name = pluginxx::result::nameOf(code);
        return netErrorObject(ctx, name ? name : "unknown", json);
    }

    /// 后台任务事件阶段 → JS 侧名字
    static const char* asyncWorkPhaseName(int32_t phase) {
        switch (phase) {
            case AGENTXX_PLUGIN_ASYNC_WORK_EVT_QUEUED:
                return "queued";
            case AGENTXX_PLUGIN_ASYNC_WORK_EVT_STARTED:
                return "started";
            case AGENTXX_PLUGIN_ASYNC_WORK_EVT_FINISHED:
                return "finished";
            case AGENTXX_PLUGIN_ASYNC_WORK_EVT_CANCELED:
                return "canceled";
            default:
                return "unknown";
        }
    }

    /// 会话通道事件类型 → JS 侧名字
    static const char* channelEventName(int32_t kind) {
        switch (kind) {
            case AGENTXX_PLUGIN_CHANNEL_EVT_READY:
                return "ready";
            case AGENTXX_PLUGIN_CHANNEL_EVT_TURN_START:
                return "turn_start";
            case AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_TEXT:
                return "delta_text";
            case AGENTXX_PLUGIN_CHANNEL_EVT_DELTA_THINKING:
                return "delta_thinking";
            case AGENTXX_PLUGIN_CHANNEL_EVT_TOOL_START:
                return "tool_start";
            case AGENTXX_PLUGIN_CHANNEL_EVT_TOOL_END:
                return "tool_end";
            case AGENTXX_PLUGIN_CHANNEL_EVT_GEN_STATUS:
                return "gen_status";
            case AGENTXX_PLUGIN_CHANNEL_EVT_TURN_END:
                return "turn_end";
            case AGENTXX_PLUGIN_CHANNEL_EVT_CONTEXT_STATS:
                return "context_stats";
            case AGENTXX_PLUGIN_CHANNEL_EVT_INPUT_ACK:
                return "input_ack";
            case AGENTXX_PLUGIN_CHANNEL_EVT_QUEUE_STATE:
                return "queue_state";
            case AGENTXX_PLUGIN_CHANNEL_EVT_INTERRUPT:
                return "interrupt";
            case AGENTXX_PLUGIN_CHANNEL_EVT_INTERRUPT_EXPIRED:
                return "interrupt_expired";
            case AGENTXX_PLUGIN_CHANNEL_EVT_TIP:
                return "tip";
            case AGENTXX_PLUGIN_CHANNEL_EVT_ERROR:
                return "error";
            case AGENTXX_PLUGIN_CHANNEL_EVT_CLOSED:
                return "closed";
            default:
                return "unknown";
        }
    }

    /// 工具 execute 的正常返回 -> 结果正文 / 元数据 / 终态
    ///
    /// 三种写法都支持:
    /// - 普通值 / 字符串: 状态 `ok`, 正文按 [valueToJsonString] 转换 (与旧行为一致);
    /// - 对象且带 `status` 字符串字段: 按工具结果处理 —— `text` 字段作正文
    ///   (缺省用整份 JSON), `status` 取 `ok`/`failed`/`interrupted`/`canceled`
    ///   (未知取值按 `ok`; 插件面没有中断态, `interrupted` 记失败);
    /// - 对象带 `attachments` 数组: 附件作为第二段元数据上报 (正文不动),
    ///   因此脚本要同时给 `text` 说明读到了什么, 附件才不会在正文里重复出现
    ///
    /// - `args`:
    ///     - [ctx] JS 上下文
    ///     - [v]   execute 的返回值
    ///     - [req] 写入 result / payload / status
    void applyValueOutcome(JSContext* ctx, JSValueConst v, ToolExecReq& req) {
        if (JS_IsObject(v)) {
            applyAttachmentsPayload(ctx, v, req);
            JSValue statusVal = JS_GetPropertyStr(ctx, v, "status");
            if (JS_IsString(statusVal)) {
                const auto status  = jsToCppString(ctx, statusVal);
                JS_FreeValue(ctx, statusVal);
                JSValue textVal = JS_GetPropertyStr(ctx, v, "text");
                if (JS_IsString(textVal)) {
                    req.result = jsToCppString(ctx, textVal);
                } else {
                    // `text` 不是字符串 (可能是数字/对象): 走统一转换
                    req.result = valueToJsonString(ctx, textVal);
                }
                JS_FreeValue(ctx, textVal);
                if (status == "failed" || status == "interrupted") {
                    req.status = PLUGINXX_OPERATOR_FAILED;
                } else if (status == "canceled") {
                    req.status = PLUGINXX_OPERATOR_CANCELED;
                } else {
                    req.status = PLUGINXX_OPERATOR_OK;
                }
                return;
            }
            JS_FreeValue(ctx, statusVal);
        }
        req.result = valueToJsonString(ctx, v);
        req.status = PLUGINXX_OPERATOR_OK;
    }

    /// 把返回值上的 `attachments` 数组转成元数据 JSON (`{"attachments":[…]}`)
    /// - 只认数组; 缺失/不是数组/序列化失败都当作没有元数据 (清空)
    /// - `args`:
    ///     - [ctx] JS 上下文
    ///     - [v]   execute 的返回值 (非对象直接忽略)
    ///     - [req] 写入 payload
    static void applyAttachmentsPayload(JSContext* ctx, JSValueConst v, ToolExecReq& req) {
        req.payload.clear();
        if (!JS_IsObject(v)) {
            return;
        }
        JSValue atts = JS_GetPropertyStr(ctx, v, "attachments");
        if (!JS_IsArray(atts)) {
            JS_FreeValue(ctx, atts);
            return;
        }
        JSValue json = JS_JSONStringify(ctx, atts, JS_UNDEFINED, JS_UNDEFINED);
        JS_FreeValue(ctx, atts);
        if (!JS_IsString(json)) {
            JS_FreeValue(ctx, json);
            return;
        }
        // 元数据形态与 `ToolResult::metadataPayloadJson` 一致: {"attachments":[…]}
        req.payload = "{\"attachments\":" + jsToCppString(ctx, json) + "}";
        JS_FreeValue(ctx, json);
    }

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
        const PluginxxNetIface* net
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

/// 工具 execute 异步桥 (统一异步操作模型):
/// - start: io 线程调用 —— 打包请求入队 JS 线程, 立即返回 op 句柄
///   (execute_poll 留 NULL, 主程序只等完成通知)
/// - JS 线程执行完毕后经 notifier 上报结果 (线程安全; payload host->alloc)
void* JsEngine::toolExecuteStart(
    void*                          ud,
    const PluginxxStringView*      args_json,
    const PluginxxStringView*      thread_id,
    const PluginxxStringView*      tool_call_id,
    const AgentxxPluginToolNotify* notify,
    PluginxxString*                error_out
) {
    // C ABI 回调异常守卫: start 由主程序 io 线程调用 (请求打包/入队含分配),
    // 异常经通知器上报 OP_FAILED, 不外泄
    auto* binding = static_cast<JsToolBinding*>(ud);
    auto* engine = binding ? binding->engine : nullptr; ///< 提升至 try 外 (catch 日志闭包使用)
    try {
        if (!engine || !notify) {
            return nullptr;
        }
        auto req  = std::make_shared<ToolExecReq>();
        req->args = std::string{
            args_json && args_json->data ? args_json->data : "{}",
            args_json ? static_cast<size_t>(args_json->size) : 0
        };
        req->tid = std::string{
            thread_id && thread_id->data ? thread_id->data : "",
            thread_id ? static_cast<size_t>(thread_id->size) : 0
        };
        req->tcid = std::string{
            tool_call_id && tool_call_id->data ? tool_call_id->data : "",
            tool_call_id ? static_cast<size_t>(tool_call_id->size) : 0
        };

        // 取消状态: 进在飞表 (op 句柄 = id 编码的指针, 只作查找键), 执行结束从表里移除
        // - 主程序的取消可能落在"JS 已 done、完成包还没提交"的窗口里, 因此取消路径
        //   只查表、不解引用句柄 (查不到 = 这次执行已结束)
        auto opState = std::make_shared<JsToolOp>();
        int64_t opId = 0;
        {
            std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
            opId                    = ++engine->nextToolOpId_;
            engine->toolOps_[opId]  = opState;
        }
        req->op   = opState;
        req->opId = opId;
        void* rawOp = reinterpret_cast<void*>(static_cast<intptr_t>(opId));

        AgentxxPluginToolNotify ntfCopy = *notify;
        if (!engine->post([engine, binding, req, ntfCopy, opId]() {
                // ---- JS 线程: 执行并上报 (离开作用域时从在飞表移除) ----
                struct OpReleaser {
                    JsEngine* engine;
                    int64_t   id;

                    ~OpReleaser() {
                        std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
                        engine->toolOps_.erase(id);
                    }
                } releaser{engine, opId};
                // 上报两段 (正文 + 元数据): 空结果也要给非空指针的视图
                auto report = [&ntfCopy, &req](int32_t status) {
                    auto resSv = agentxx::plugin::PluginStringView::from(
                        req->result.data(),
                        req->result.size()
                    );
                    auto metaSv = agentxx::plugin::PluginStringView::from(
                        req->payload.data(),
                        req->payload.size()
                    );
                    ntfCopy.done(ntfCopy.host_ud, status, &resSv, &metaSv);
                };
                if (engine->stopping()) {
                    // 停止中: 不再执行插件 JS 代码, 但已接受的 op 必须终结
                    req->result.clear();
                    req->payload.clear();
                    req->error = "interpreter.js engine stopped";
                    auto errSv = agentxx::plugin::PluginStringView::from(
                        req->error.data(),
                        req->error.size()
                    );
                    auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
                    ntfCopy.done(ntfCopy.host_ud, PLUGINXX_OPERATOR_CANCELED, &errSv, &emptySv);
                    return;
                }
                engine->doToolExecute(binding, *req);
                const bool canceled = req->Canceled
                    || (req->op != nullptr
                        && req->op->canceled.load(std::memory_order_acquire));
                if (canceled) {
                    // 引擎停止/主程序取消: 终态为 Canceled, 不是普通失败
                    req->payload.clear();
                    req->result = req->error;
                    report(PLUGINXX_OPERATOR_CANCELED);
                } else if (!req->error.empty()) {
                    req->payload.clear();
                    req->result = req->error;
                    report(PLUGINXX_OPERATOR_FAILED);
                } else if (req->status != PLUGINXX_OPERATOR_OK) {
                    // 插件返回 `{status, text}`: 终态照搬, 正文就是给主程序读的结果
                    report(req->status);
                } else {
                    report(PLUGINXX_OPERATOR_OK);
                }
            })) {
            // 引擎已停止: 启动失败 (未入队 → 在飞表里的登记要退回)
            {
                std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
                engine->toolOps_.erase(opId);
            }
            if (error_out && engine->engineHost_) {
                *error_out = agentxx::plugin::PluginString::fromCstr(
                    engine->engineHost_,
                    "interpreter.js engine stopped"
                );
            }
            return nullptr;
        }
        return rawOp;
    } catch (...) {
        // 异常分类上报 + 经通知器上报失败 (主程序 io 线程等通知, 必须终结)
        ::agentxx::plugin::reportCurrentException([engine](const char* m) noexcept {
            engine->guardLog(m);
        });
        if (error_out) {
            error_out->data = nullptr;
            error_out->size = 0;
        }
        if (notify && notify->done) {
            auto errSv = agentxx::plugin::PluginStringView::from(nullptr, 0);
            auto emptySv = agentxx::plugin::PluginStringView::from(nullptr, 0);
            notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &errSv, &emptySv);
        }
        return nullptr;
    }
}


/// 协作式取消: 主程序请求取消一次工具执行
/// - 只置标记, 不打断 JS (脚本在回调里轮询 `ctx.isCanceled()` 才看得到)
/// - `op` 是 id 编码的句柄, 只作查找键: 查不到说明这次执行已结束, 什么也不做
void PLUGINXX_CALL JsEngine::toolExecuteCancel(void* user_data, void* op) {
    auto* binding = static_cast<JsToolBinding*>(user_data);
    auto* engine  = binding != nullptr ? binding->engine : nullptr;
    if (engine == nullptr || op == nullptr) {
        return;
    }
    const int64_t id = static_cast<int64_t>(reinterpret_cast<intptr_t>(op));
    std::shared_ptr<JsToolOp> state;
    {
        std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
        auto                        it = engine->toolOps_.find(id);
        if (it == engine->toolOps_.end()) {
            return;
        }
        state = it->second;
    }
    state->canceled.store(true, std::memory_order_release);
}

JSValue JsEngine::toolIsCanceledFn(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JSValueConst* func_data
) {
    (void)this_val;
    (void)argc;
    (void)argv;
    (void)magic;
    int64_t id = 0;
    if (func_data == nullptr || JS_ToInt64(ctx, &id, func_data[0]) != 0 || id <= 0) {
        return JS_FALSE;
    }
    auto* pctx = static_cast<JsPluginCtx*>(JS_GetContextOpaque(ctx));
    if (pctx == nullptr || pctx->engine == nullptr) {
        return JS_FALSE;
    }
    auto*       engine = pctx->engine;
    std::lock_guard<std::mutex> lk(engine->toolOpMtx_);
    auto                        it = engine->toolOps_.find(id);
    if (it == engine->toolOps_.end()) {
        return JS_TRUE; ///< 执行已结束: 按"可以停下"回答, 避免脚本继续做无用功
    }
    return it->second->canceled.load(std::memory_order_acquire) ? JS_TRUE : JS_FALSE;
}

void JsEngine::eventFire(const PluginxxStringView* event_json, void* ud) {
    auto* binding = static_cast<JsHookBinding*>(ud);
    auto* engine  = binding ? binding->engine : nullptr;
    // C ABI 回调异常守卫: 事件分发由主程序 io 线程调用, 异常不外溢
    agentxx::plugin::guardCallVoid(
        [engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        },
        [&] {
            if (!engine) {
                return;
            }
            std::string payload{
                event_json && event_json->data ? event_json->data : "",
                event_json ? static_cast<size_t>(event_json->size) : 0
            };
            engine->post([engine, binding, payload]() {
                if (engine->stopping()) {
                    return; ///< 事件为 fire-and-forget: 停止中不再执行插件 JS
                }
                engine->doEventFire(binding, payload);
            });
        }
    );
}

void JsEngine::eventEndFire(const PluginxxStringView* reason_json, void* ud) {
    auto* binding = static_cast<JsHookBinding*>(ud);
    auto* engine  = binding ? binding->engine : nullptr;
    agentxx::plugin::guardCallVoid(
        [engine](const char* m) noexcept {
            if (engine) {
                engine->guardLog(m);
            }
        },
        [&] {
            if (!engine) {
                return;
            }
            std::string reason{
                reason_json && reason_json->data ? reason_json->data : "",
                reason_json ? static_cast<size_t>(reason_json->size) : 0
            };
            engine->post([engine, binding, reason]() {
                if (engine->stopping()) {
                    return; ///< 通知为 fire-and-forget: 停止中不再执行插件 JS
                }
                engine->doEventEndFire(binding, reason);
            });
        }
    );
}

// =====================================================================
// 能力行: 脚本实现的接口表能力 (agent / client 两侧共用)
// =====================================================================

void JsEngine::finishCapCall(JsCapCall* call, int32_t status, const std::string& payload) {
    if (call == nullptr) {
        return;
    }
    std::shared_ptr<JsCapCall> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capCalls_.find(call);
        if (it == capCalls_.end()) {
            return; ///< 已经收尾 (取消与正常完成同时发生)
        }
        keep = it->second;
        capCalls_.erase(it);
    }
    if (keep->settled.exchange(true)) {
        return;
    }
    if (keep->notify.done) {
        PluginxxStringView view{};
        view.data = payload.empty() ? nullptr : payload.data();
        view.size = payload.size();
        keep->notify.done(keep->notify.host_ud, status, &view);
    }
}

void JsEngine::doCapCall(JsCapCall* call) {
    std::shared_ptr<JsCapCall> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capCalls_.find(call);
        if (it == capCalls_.end()) {
            return; ///< 已被取消
        }
        keep = it->second;
    }
    if (keep->settled.load()) {
        return;
    }
    auto pctx = findPlugin(keep->instanceKey);
    if (!pctx || pctx->deleted || !pctx->ctx) {
        finishCapCall(call, PLUGINXX_OPERATOR_FAILED, "plugin unloaded");
        return;
    }
    JsInflightGuard guard(pctx.get());

    auto fnIt = pctx->capCallbacks.find(keep->fnToken);
    if (fnIt == pctx->capCallbacks.end() || !JS_IsFunction(pctx->ctx, fnIt->second)) {
        finishCapCall(call, PLUGINXX_OPERATOR_FAILED, "capability handler is gone");
        return;
    }
    JSValue arg = JS_ParseJSON(
        pctx->ctx,
        keep->argsJson.empty() ? "{}" : keep->argsJson.c_str(),
        keep->argsJson.empty() ? 2 : keep->argsJson.size(),
        "<capability>"
    );
    if (JS_IsException(arg)) {
        JS_FreeValue(pctx->ctx, arg);
        arg = JS_NewStringLen(pctx->ctx, keep->argsJson.data(), keep->argsJson.size());
    }
    JSValue argv[1] = {arg};
    JSValue ret     = JS_Call(pctx->ctx, fnIt->second, JS_UNDEFINED, 1, argv);
    JS_FreeValue(pctx->ctx, arg);

    auto outcome = drivePromise(pctx->ctx, ret);
    JS_FreeValue(pctx->ctx, ret);
    switch (outcome.kind) {
        case PromiseOutcome::Kind::Value: {
            // 功能埋点形态按 `pointAnswer` 规范化 (`{"value": …}` / `{"disable": true}`),
            // 普通能力行原样给结果数据; `undefined` / `null` = 没意见 (空正文)
            std::string answer;
            if (!JS_IsUndefined(outcome.value) && !JS_IsNull(outcome.value)) {
                answer = valueToJsonString(pctx->ctx, outcome.value);
            }
            if (keep->graphNode) {
                // 执行图节点: 回答必须是节点输出对象 (`{writes, command, sends}`)
                // - 脚本没答 (undefined/null) = 这个节点什么也不写
                // - 给了别的类型就失败: 图引擎只接受对象, 与其在那边报"不是 JSON 对象",
                //   不如在这里点出是哪个节点、该返回什么
                if (answer.empty()) {
                    answer = "{}";
                } else {
                    bool isObject = false;
                    try {
                        isObject = utilxx_base::Json::parse(answer).is_object();
                    } catch (const utilxx_base::Json::exception&) {
                        isObject = false;
                    }
                    if (!isObject) {
                        finishCapCall(
                            call,
                            PLUGINXX_OPERATOR_FAILED,
                            fmt::format(
                                "graph node `{}` must return an object "
                                "({{writes, command, sends}})",
                                keep->capId
                            )
                        );
                        break;
                    }
                }
            }
            if (keep->pointMode && !answer.empty()) {
                bool raw = false;
                if (JS_IsObject(outcome.value)) {
                    JSValue valueV   = JS_GetPropertyStr(pctx->ctx, outcome.value, "value");
                    JSValue disableV = JS_GetPropertyStr(pctx->ctx, outcome.value, "disable");
                    raw              = !JS_IsUndefined(valueV) || !JS_IsUndefined(disableV);
                    JS_FreeValue(pctx->ctx, valueV);
                    JS_FreeValue(pctx->ctx, disableV);
                }
                if (!raw) {
                    answer = "{\"value\":" + answer + "}";
                }
            }
            finishCapCall(call, PLUGINXX_OPERATOR_OK, answer);
            break;
        }
        case PromiseOutcome::Kind::Rejected:
            finishCapCall(call, PLUGINXX_OPERATOR_FAILED, rejectedText(pctx->ctx, outcome));
            break;
        case PromiseOutcome::Kind::Timeout:
            finishCapCall(call, PLUGINXX_OPERATOR_FAILED, rejectedText(pctx->ctx, outcome));
            break;
        case PromiseOutcome::Kind::Canceled:
            finishCapCall(call, PLUGINXX_OPERATOR_CANCELED, std::string{});
            break;
    }
    JS_FreeValue(pctx->ctx, outcome.value);
}

void* PLUGINXX_CALL JsEngine::capImplStart(
    void*                         ctx,
    const PluginxxHost*           caller_host,
    const PluginxxStringView*     method,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)caller_host;
    (void)method;
    (void)error_out;
    auto* impl = static_cast<JsCapImpl*>(ctx);
    if (impl == nullptr || impl->engine == nullptr || !notify || !notify->done) {
        return nullptr;
    }
    auto*         engine = impl->engine;
    const int64_t token  = impl->fnToken.load(std::memory_order_acquire);
    if (impl->dead.load(std::memory_order_acquire) || token == 0) {
        return nullptr; ///< 行已注销: 主程序按"提供者不可用"跳过
    }
    std::string argsJson{
        args_json && args_json->data ? args_json->data : "",
        args_json ? static_cast<size_t>(args_json->size) : 0
    };
    return engine->startScriptCall(
        impl->instanceKey,
        impl->capId,
        token,
        std::move(argsJson),
        impl->pointMode,
        false,
        *notify
    );
}

void* JsEngine::startScriptCall(
    const std::string&            instanceKey,
    const std::string&            label,
    int64_t                       fnToken,
    std::string                   inputJson,
    bool                          pointMode,
    bool                          graphNode,
    const PluginxxOperatorNotify& notify
) {
    auto call         = std::make_shared<JsCapCall>();
    call->engine      = this;
    call->instanceKey = instanceKey;
    call->capId       = label;
    call->fnToken     = fnToken;
    call->pointMode   = pointMode;
    call->graphNode   = graphNode;
    call->argsJson    = std::move(inputJson);
    call->notify      = notify;
    JsCapCall* raw    = call.get();
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        capCalls_[raw] = call;
    }
    if (!post([this, raw]() {
            if (stopping()) {
                finishCapCall(raw, PLUGINXX_OPERATOR_CANCELED, std::string{});
                return;
            }
            doCapCall(raw);
        })) {
        // 引擎已停止: 不回调 notify (主程序按启动失败处理), 只丢掉这次调用
        std::lock_guard<std::mutex> lk(capMtx_);
        capCalls_.erase(raw);
        return nullptr;
    }
    return raw;
}

void PLUGINXX_CALL JsEngine::capImplCancel(void* ctx, void* op) {
    auto* impl = static_cast<JsCapImpl*>(ctx);
    if (impl == nullptr || impl->engine == nullptr || op == nullptr) {
        return;
    }
    impl->engine->finishCapCall(static_cast<JsCapCall*>(op), PLUGINXX_OPERATOR_CANCELED, std::string{});
}

void* PLUGINXX_CALL JsEngine::graphNodeStart(
    void*                         user_data,
    const PluginxxStringView*     node_name,
    const PluginxxStringView*     config_json,
    const PluginxxStringView*     state_json,
    const PluginxxStringView*     thread_id,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    auto* node   = static_cast<JsGraphNodeType*>(user_data);
    auto* engine = node != nullptr ? node->engine : nullptr;
    if (engine == nullptr || notify == nullptr || !notify->done) {
        return nullptr;
    }
    const int64_t token = node->fnToken.load(std::memory_order_acquire);
    if (node->dead.load(std::memory_order_acquire) || token == 0) {
        // 类型已注销: 主程序按"启动失败"收尾这次执行 (给一句能读懂的原因,
        // 否则框架只会报 protocol violation: null operation without done/error)
        if (error_out != nullptr && engine->engineHost_ != nullptr) {
            *error_out = agentxx::plugin::PluginString::fromCstr(
                engine->engineHost_,
                "script node type is no longer registered"
            );
        }
        return nullptr;
    }
    // 节点输入统一成一个对象: 名字 / 线程 id 是字符串, config 与 state 按原文解析。
    // 解析不了就原样当字符串交给脚本 —— 上游给的格式问题不该让节点直接失败。
    auto textOf = [](const PluginxxStringView* sv) {
        return std::string{
            sv != nullptr && sv->data != nullptr ? sv->data : "",
            sv != nullptr ? static_cast<size_t>(sv->size) : size_t{0}
        };
    };
    auto jsonOf = [](const std::string& text) -> utilxx_base::Json {
        if (text.empty()) {
            return utilxx_base::Json();
        }
        try {
            return utilxx_base::Json::parse(text);
        } catch (const utilxx_base::Json::exception&) {
            return utilxx_base::Json(text);
        }
    };
    utilxx_base::Json input = utilxx_base::Json::object();
    input["nodeName"]       = textOf(node_name);
    input["type"]           = node->typeName;
    input["config"]         = jsonOf(textOf(config_json));
    input["state"]          = jsonOf(textOf(state_json));
    input["threadId"]       = textOf(thread_id);
    void* op                = engine->startScriptCall(
        node->instanceKey,
        node->typeName,
        token,
        input.dump(),
        false,
        true,
        *notify
    );
    if (op == nullptr && error_out != nullptr && engine->engineHost_ != nullptr) {
        // 引擎正在停止: 这次执行没有开始, 由主程序按失败收尾
        *error_out = agentxx::plugin::PluginString::fromCstr(
            engine->engineHost_,
            "interpreter.js engine stopped"
        );
    }
    return op;
}

void PLUGINXX_CALL JsEngine::graphNodeCancel(void* user_data, void* op) {
    auto* node = static_cast<JsGraphNodeType*>(user_data);
    if (node == nullptr || node->engine == nullptr || op == nullptr) {
        return;
    }
    node->engine->finishCapCall(
        static_cast<JsCapCall*>(op),
        PLUGINXX_OPERATOR_CANCELED,
        std::string{}
    );
}

/// 表调用 → Promise (定义在本文件后半; 这里先用)
template<typename StartFn, typename Transform>
static JSValue tableOpPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start,
    Transform&&         transform
);

/// 提交一次表调用并丢掉结果 (定义在本文件后半)
/// - `done` 是完成通知 (任意线程调用一次, 含未受理); 不给时只释放记录
/// - `start` 在本调用内同步执行 (同 [tableOpPromise])
template<typename StartFn, typename DoneFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start, DoneFn&& done);

template<typename StartFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start);

JSValue JsEngine::registerGraphNodeRow(
    JSContext*                     ctx,
    JsPluginCtx*                   pctx,
    const AgentxxPluginGraphIface* graph,
    const std::string&             typeName,
    JSValueConst                   run,
    const std::string&             configSchema
) {
    if (graph == nullptr || graph->register_node_type == nullptr || pctx == nullptr) {
        return JS_Throw(ctx, JS_NewString(ctx, "registerNodeType: host lacks graph interface"));
    }
    if (typeName.empty() || !JS_IsFunction(ctx, run)) {
        return JS_ThrowTypeError(ctx, "registerNodeType: {type, run} required");
    }
    // 同一实例重复登记同名类型按覆盖处理: 先撤掉旧类型 (后登记者生效)
    unregisterGraphNodeRow(ctx, pctx, graph, typeName);

    auto node           = std::make_shared<JsGraphNodeType>();
    node->engine        = this;
    node->instanceKey   = pctx->instanceKey;
    node->typeName      = typeName;
    const int64_t token = ++pctx->nextCapToken;
    pctx->capCallbacks[token] = JS_DupValue(ctx, run);
    node->fnToken.store(token, std::memory_order_release);

    AgentxxPluginGraphNodeTypeSpec spec{};
    spec.struct_size = sizeof(AgentxxPluginGraphNodeTypeSpec);
    spec.type        = agentxx::plugin::PluginStringView::from(typeName.data(), typeName.size());
    // 节点执行也是异步操作约定 (run_start 返回 op 句柄, 结果经 notify->done 回来),
    // 所以脚本回调走与能力行同一套跨线程记账
    spec.run_start  = &JsEngine::graphNodeStart;
    spec.run_cancel = &JsEngine::graphNodeCancel;
    spec.user_data  = node.get();
    spec.config_schema_json = agentxx::plugin::PluginStringView::from(
        configSchema.data(),
        configSchema.size()
    );

    // 类型归属于**脚本实例**的插件 (pctx->host), 不是引擎实例
    const PluginxxHost* instanceHost = pctx->host != nullptr ? pctx->host : engineHost_;
    auto*               engine       = this;
    return tableOpPromise(
        ctx,
        instanceHost,
        engine,
        [graph, instanceHost, pctx, spec](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return graph->register_node_type(instanceHost, pctx->scope(), &spec, cb, ud, err);
        },
        [engine, graph, node, pctx, token, typeName](
            JSContext*           c,
            const JsTableResult& r
        ) -> JSValue {
            if (!r.ok()) {
                // 登记失败: 收回回调 token 与节点标记 (不留半截状态)
                node->dead.store(true);
                node->fnToken.store(0);
                auto it = pctx->capCallbacks.find(token);
                if (it != pctx->capCallbacks.end()) {
                    JS_FreeValue(c, it->second);
                    pctx->capCallbacks.erase(it);
                }
                XX_LOGW(
                    "interpreter.js: registerNodeType {} registration failed: {}",
                    typeName,
                    r.startError.empty() ? r.payload : r.startError
                );
                return JS_FALSE;
            }
            {
                std::lock_guard<std::mutex> lk(engine->capMtx_);
                engine->graphNodes_.push_back(node);
            }
            // 脚本卸载 / 顶层异常回滚: 撤销这个类型 (主程序通常已按挂载记录撤销, 幂等)
            JsGraphNodeType* rawNode = node.get();
            JsPluginCtx*     rawCtx  = pctx;
            pctx->rollbackActions.push_back([graph, rawNode, rawCtx, token, typeName]() {
                rawNode->dead.store(true);
                rawNode->fnToken.store(0);
                if (rawCtx->ctx != nullptr) {
                    auto it = rawCtx->capCallbacks.find(token);
                    if (it != rawCtx->capCallbacks.end()) {
                        JS_FreeValue(rawCtx->ctx, it->second);
                        rawCtx->capCallbacks.erase(it);
                    }
                }
                if (graph->unregister_node_type == nullptr) {
                    return;
                }
                const PluginxxHost* hostForUnreg = rawCtx->host;
                submitTableOpNoWait(
                    hostForUnreg,
                    [graph, hostForUnreg, rawCtx, typeSvText = std::string(typeName)](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        auto typeSv = agentxx::plugin::PluginStringView::from(typeSvText.data(), typeSvText.size());
                        return graph->unregister_node_type(
                            hostForUnreg,
                            rawCtx->scope(),
                            &typeSv,
                            cb,
                            ud,
                            err
                        );
                    }
                );
            });
            return JS_TRUE;
        }
    );
}

void JsEngine::unregisterGraphNodeRow(
    JSContext*                     ctx,
    JsPluginCtx*                   pctx,
    const AgentxxPluginGraphIface* graph,
    const std::string&             typeName
) {
    if (pctx == nullptr) {
        return;
    }
    std::vector<std::shared_ptr<JsGraphNodeType>> matched;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        for (auto& node : graphNodes_) {
            if (!node->dead.load() && node->instanceKey == pctx->instanceKey
                && node->typeName == typeName) {
                matched.push_back(node);
            }
        }
    }
    for (auto& node : matched) {
        node->dead.store(true);
        const int64_t token = node->fnToken.exchange(0);
        if (token != 0 && pctx->ctx != nullptr) {
            auto it = pctx->capCallbacks.find(token);
            if (it != pctx->capCallbacks.end()) {
                JS_FreeValue(ctx, it->second);
                pctx->capCallbacks.erase(it);
            }
        }
        if (graph != nullptr && graph->unregister_node_type != nullptr) {
            submitTableOpNoWait(
                pctx->host,
                [graph, pctx, typeSvText = std::string(typeName)](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    auto typeSv = agentxx::plugin::PluginStringView::from(typeSvText.data(), typeSvText.size());
                    return graph->unregister_node_type(
                        pctx->host,
                        pctx->scope(),
                        &typeSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }
    }
}

/// 能力表的一次阻塞调用 (定义在本文件后半; 这里先用)
void JsEngine::unprovideCapabilityRow(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    const std::string&               id,
    const std::string&               ownerTag
) {
    if (caps == nullptr || caps->unregister_capability == nullptr || pctx == nullptr) {
        return;
    }
    std::vector<std::shared_ptr<JsCapImpl>> matched;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        for (auto& impl : capImpls_) {
            if (!impl->dead.load() && impl->instanceKey == pctx->instanceKey
                && impl->capId == id && impl->ownerTag == ownerTag) {
                matched.push_back(impl);
            }
        }
    }
    for (auto& impl : matched) {
        impl->dead.store(true);
        const int64_t token = impl->fnToken.exchange(0);
        if (token != 0 && pctx->ctx != nullptr) {
            auto it = pctx->capCallbacks.find(token);
            if (it != pctx->capCallbacks.end()) {
                JS_FreeValue(ctx, it->second);
                pctx->capCallbacks.erase(it);
            }
        }
        // 用**脚本实例**的主程序句柄: 行归属于脚本所在插件 (不能落到引擎实例名下)
        // 撤销只需提交, 结论不影响脚本
        const PluginxxHost* hostForUnreg = pctx->host;
        submitTableOpNoWait(
            hostForUnreg,
            [caps, hostForUnreg, idSvText = std::string(id), tagSvText = std::string(ownerTag)](
                PluginxxOperatorCallback cb,
                void*                     ud,
                PluginxxString*           err
            ) {
                auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                auto tagSv = agentxx::plugin::PluginStringView::from(tagSvText.data(), tagSvText.size());
                return caps->unregister_capability(
                    hostForUnreg,
                    &idSv,
                    &tagSv,
                    cb,
                    ud,
                    err
                );
            }
        );
    }
}

JSValue JsEngine::provideCapabilityRow(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    const std::string&               id,
    const std::string&               ownerTag,
    JSValueConst                     handler,
    bool                             pointMode,
    int32_t                          impls,
    int32_t                          merge,
    uint32_t                         phases,
    int32_t                          priority,
    int32_t                          timeoutMs
) {
    if (caps == nullptr || caps->register_capability == nullptr || pctx == nullptr) {
        return JS_Throw(ctx, JS_NewString(ctx, "host lacks capabilities interface"));
    }
    if (id.empty() || !JS_IsFunction(ctx, handler)) {
        return JS_ThrowTypeError(ctx, "capability id and handler function required");
    }
    // 同一写法的重复登记按覆盖处理: 先撤掉旧行 (后登记者生效)
    unprovideCapabilityRow(ctx, pctx, caps, id, ownerTag);

    auto impl             = std::make_shared<JsCapImpl>();
    impl->engine          = this;
    impl->instanceKey     = pctx->instanceKey;
    impl->capId           = id;
    impl->ownerTag        = ownerTag;
    impl->pointMode       = pointMode;
    const int64_t token   = ++pctx->nextCapToken;
    pctx->capCallbacks[token] = JS_DupValue(ctx, handler);
    impl->fnToken.store(token, std::memory_order_release);

    auto idSv  = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto tagSv = agentxx::plugin::PluginStringView::from(ownerTag.data(), ownerTag.size());
    PluginxxCapabilitySpec spec{};
    spec.version     = PLUGINXX_API_VERSION;
    spec.struct_size = sizeof(PluginxxCapabilitySpec);
    spec.id          = idSv;
    spec.owner_tag   = tagSv;
    spec.impls       = impls;
    spec.merge       = merge;
    spec.phases      = phases;
    spec.phase       = PLUGINXX_CAPABILITY_PHASE_IMPL;
    spec.priority    = priority;
    // 脚本回调在 JS 线程执行: 登记成普通处理器, 由 capImplStart 稍后 notify->done
    spec.timeout_ms = timeoutMs;
    spec.run_start  = &JsEngine::capImplStart;
    spec.cancel     = &JsEngine::capImplCancel;
    spec.user_data  = impl.get();

    // 行归属于**脚本实例**的插件 (pctx->host), 不是引擎实例: 声明/注销/归属
    // 都跟着脚本所在插件的挂载走 (引擎自己只拥有 `interpreter.js` 能力行)
    const PluginxxHost* instanceHost = pctx->host != nullptr ? pctx->host : engineHost_;
    auto*               engine       = this;
    return tableOpPromise(
        ctx,
        instanceHost,
        engine,
        [caps, instanceHost, pctx, spec](
            PluginxxOperatorCallback cb,
            void*                     ud,
            PluginxxString*           err
        ) {
            return caps->register_capability(
                instanceHost,
                pctx->scope(),
                &spec,
                cb,
                ud,
                err
            );
        },
        [engine, caps, impl, pctx, token, id, ownerTag](JSContext* c, const JsTableResult& r)
            -> JSValue {
            if (!r.ok()) {
                // 登记失败: 收回回调 token 与行标记 (不留半截状态)
                impl->dead.store(true);
                impl->fnToken.store(0);
                auto it = pctx->capCallbacks.find(token);
                if (it != pctx->capCallbacks.end()) {
                    JS_FreeValue(c, it->second);
                    pctx->capCallbacks.erase(it);
                }
                XX_LOGW(
                    "interpreter.js: capability {} registration failed: {}",
                    id,
                    r.startError.empty() ? r.payload : r.startError
                );
                return JS_FALSE;
            }
            {
                std::lock_guard<std::mutex> lk(engine->capMtx_);
                engine->capImpls_.push_back(impl);
            }
            // 脚本卸载 / 顶层异常回滚: 撤销这一行 (主程序通常已按挂载记录撤销, 幂等)
            JsCapImpl*   rawImpl = impl.get();
            JsPluginCtx* rawCtx  = pctx;
            pctx->rollbackActions.push_back([caps, rawImpl, rawCtx, token, id, ownerTag]() {
                rawImpl->dead.store(true);
                rawImpl->fnToken.store(0);
                if (rawCtx->ctx != nullptr) {
                    auto it = rawCtx->capCallbacks.find(token);
                    if (it != rawCtx->capCallbacks.end()) {
                        JS_FreeValue(rawCtx->ctx, it->second);
                        rawCtx->capCallbacks.erase(it);
                    }
                }
                const PluginxxHost* hostForUnreg = rawCtx->host;
                submitTableOpNoWait(
                    hostForUnreg,
                    [caps, hostForUnreg, idSv2Text = std::string(id), tagSv2Text = std::string(ownerTag)](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        auto idSv2 = agentxx::plugin::PluginStringView::from(idSv2Text.data(), idSv2Text.size());
                        auto tagSv2 = agentxx::plugin::PluginStringView::from(tagSv2Text.data(), tagSv2Text.size());
                        return caps->unregister_capability(
                            hostForUnreg,
                            &idSv2,
                            &tagSv2,
                            cb,
                            ud,
                            err
                        );
                    }
                );
            });
            return JS_TRUE;
        }
    );
}

void PLUGINXX_CALL JsEngine::capInvokeDone(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* payload
) {
    auto* bridge = static_cast<JsCapInvokeBridge*>(ud);
    if (bridge == nullptr) {
        return;
    }
    std::string text   = copyPluginString(payload);
    auto*       engine = bridge->engine;
    (void)postBridgeSettle(bridge, [&] {
        return [engine, bridge, status, text = std::move(text)]() mutable {
            engine->settleCapInvoke(bridge, status, std::move(text));
        };
    });
}

void JsEngine::settleCapInvoke(JsCapInvokeBridge* bridge, int32_t status, std::string payload) {
    if (bridge == nullptr) {
        return;
    }
    std::shared_ptr<JsCapInvokeBridge> keep;
    {
        std::lock_guard<std::mutex> lk(capMtx_);
        auto                        it = capInvokes_.find(bridge);
        if (it == capInvokes_.end()) {
            return; ///< 已结算 (引擎停止时已丢弃)
        }
        keep = it->second;
        capInvokes_.erase(it);
    }
    // 桥上的 resolve / reject 是 JS 线程所属的引用: 每个出口都要释放
    auto releaseRefs = [&keep]() {
        if (keep->ctx != nullptr) {
            JS_FreeValue(keep->ctx, keep->resolve);
            JS_FreeValue(keep->ctx, keep->reject);
        }
        keep->resolve = JS_UNDEFINED;
        keep->reject  = JS_UNDEFINED;
    };
    if (!keep->ctx) {
        releaseRefs();
        return;
    }
    JSContext* ctx = keep->ctx;
    JSValue    obj = JS_NewObject(ctx);
    const bool ok  = status == PLUGINXX_OPERATOR_OK;
    JS_SetPropertyStr(ctx, obj, "ok", ok ? JS_TRUE : JS_FALSE);
    JS_SetPropertyStr(
        ctx,
        obj,
        "status",
        JS_NewString(
            ctx,
            status == PLUGINXX_OPERATOR_OK         ? "ok"
                : status == PLUGINXX_OPERATOR_CANCELED ? "canceled"
                                                     : "failed"
        )
    );
    if (ok) {
        JS_SetPropertyStr(ctx, obj, "value", jsonTextToValue(ctx, payload, "<cap_value>"));
    } else if (!payload.empty()) {
        JS_SetPropertyStr(ctx, obj, "error", JS_NewStringLen(ctx, payload.data(), payload.size()));
    }
    JSValue rc = JS_Call(ctx, keep->resolve, JS_UNDEFINED, 1, &obj);
    JS_FreeValue(ctx, rc);
    JS_FreeValue(ctx, obj);
    releaseRefs();
}

namespace {

JsPluginCtx::~JsPluginCtx() {
    releaseJs();
}

void JsPluginCtx::releaseJs() {
    if (!ctx) {
        return;
    }
    if (!JS_IsUndefined(tools)) {
        JS_FreeValue(ctx, tools);
        tools = JS_UNDEFINED;
    }
    if (!JS_IsUndefined(agents)) {
        JS_FreeValue(ctx, agents);
        agents = JS_UNDEFINED;
    }
    for (auto& [token, fn] : asyncWorkCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    asyncWorkCallbacks.clear();
    for (auto& [token, fn] : channelCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    channelCallbacks.clear();
    for (auto& [token, fn] : capCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    capCallbacks.clear();
    for (auto& [token, fn] : clientCallbacks) {
        (void)token;
        JS_FreeValue(ctx, fn);
    }
    clientCallbacks.clear();
    clientHandles.clear(); ///< 句柄由主程序回收 (实例卸载时统一移除), 这里只丢记录
    clientSubs.clear();    ///< 同上
    // 延迟释放: 队列里可能还有指向本上下文的 promise 续体
    // (直接 JS_FreeContext 后它们在 JS 线程恢复就是 use-after-free),
    // 统一交给 JS 线程在安全点放 (见 JsEngine::freeRetiredContexts)
    // - 引擎已停止 (runtime 已释放) 时不处理: 上下文内存随 runtime 一起回收了,
    //   再 JS_FreeContext 会碰到已释放的 runtime
    if (engine != nullptr) {
        engine->retireContext(ctx);
    }
    ctx = nullptr;
}

static JsPluginCtx* pluginCtxOf(JSContext* ctx) {
    return static_cast<JsPluginCtx*>(JS_GetContextOpaque(ctx));
}

/// 抛 JS 异常 (字符串消息)
static JSValue throwJsError(JSContext* ctx, const std::string& msg) {
    return JS_Throw(ctx, JS_NewString(ctx, msg.c_str()));
}

} // namespace

// =====================================================================
// agentxx 桥实现 (C 函数, magic 分派)
// =====================================================================

/// 登记一条脚本能力实现行 (`provideCapability` / `providePoint` 共用)
///
/// - agent 侧与 client 侧共用: 行归属于脚本所在的插件实例 (`pctx->host`),
///   作用域取自 `pctx->scope()` (client 实例没有挂载作用域 → 进程级行)
/// - `pointMode` 时回答按功能埋点的 `pointAnswer` 规范化
JSValue JsEngine::capabilityProvideValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    int                              argc,
    JSValueConst*                    argv,
    bool                             pointMode,
    const char*                      label
) {
    auto* engine = pctx->engine;
    if (pointMode) {
        // providePoint(pointId, handler, {priority?, timeoutMs?, ownerTag?})
        // 登记形状与 kit 的 providePoint 同一套: many + first + 只开 impl 阶段
        if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
            return JS_ThrowTypeError(
                ctx,
                "%s: (pointId, handler, options?) required",
                label
            );
        }
        const std::string pointId = jsToCppString(ctx, argv[0]);
        JSValueConst      opt = argc >= 3 && JS_IsObject(argv[2]) ? argv[2] : JS_UNDEFINED;
        return engine->provideCapabilityRow(
            ctx,
            pctx,
            caps,
            pointId,
            JS_IsObject(opt) ? propString(ctx, opt, "ownerTag") : std::string{},
            argv[1],
            true,
            PLUGINXX_CAPABILITY_IMPLS_MANY,
            PLUGINXX_CAPABILITY_MERGE_FIRST,
            PLUGINXX_CAPABILITY_PHASE_MASK_IMPL,
            JS_IsObject(opt) ? static_cast<int32_t>(propInt64(ctx, opt, "priority", 0)) : 0,
            JS_IsObject(opt) ? static_cast<int32_t>(propInt64(ctx, opt, "timeoutMs", 0)) : 0
        );
    }

    if (argc < 1 || !JS_IsObject(argv[0])) {
        return JS_ThrowTypeError(ctx, "%s: options object required", label);
    }
    JSValueConst      opt = argv[0];
    const std::string id  = propString(ctx, opt, "id");
    JSValue           fnVal = JS_GetPropertyStr(ctx, opt, "handler");
    if (id.empty() || !JS_IsFunction(ctx, fnVal)) {
        JS_FreeValue(ctx, fnVal);
        return JS_ThrowTypeError(ctx, "%s: {id, handler} required", label);
    }
    JSValue out = engine->provideCapabilityRow(
        ctx,
        pctx,
        caps,
        id,
        propString(ctx, opt, "ownerTag"),
        fnVal,
        false,
        capabilityImplsOf(ctx, opt),
        capabilityMergeOf(ctx, opt),
        capabilityPhasesOf(ctx, opt),
        static_cast<int32_t>(propInt64(ctx, opt, "priority", 0)),
        static_cast<int32_t>(propInt64(ctx, opt, "timeoutMs", 0))
    );
    JS_FreeValue(ctx, fnVal);
    return out;
}

/// 撤销本实例的一条能力实现行 (`unprovideCapability`)
JSValue JsEngine::capabilityUnprovideValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "unprovideCapability: (id, ownerTag?) required");
    }
    pctx->engine->unprovideCapabilityRow(
        ctx,
        pctx,
        caps,
        jsToCppString(ctx, argv[0]),
        argc >= 2 && JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1]) : std::string{}
    );
    return JS_TRUE;
}

/// 能力清单 (`listCapabilities`; Promise<数组>)
JSValue JsEngine::capabilityListValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps
) {
    const PluginxxHost* host = pctx->host;
    if (caps == nullptr || caps->list_capabilities == nullptr) {
        return JS_NewArray(ctx);
    }
    auto* engine = pctx->engine;
    return tableOpPromise(
        ctx,
        host,
        engine,
        [caps, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return caps->list_capabilities(host, cb, ud, err);
        },
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NewArray(c);
            }
            return jsonTextToValue(c, std::string{r.text()}, "<capabilities>");
        }
    );
}

/// 一条能力的声明与实现行 (`capabilityInfo`; Promise<对象|null>)
JSValue JsEngine::capabilityInfoValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    const PluginxxHost* host = pctx->host;
    if (caps == nullptr || caps->capability_info == nullptr || argc < 1
        || !JS_IsString(argv[0])) {
        return JS_NULL;
    }
    const std::string id   = jsToCppString(ctx, argv[0]);
    auto*             engine = pctx->engine;
    return tableOpPromise(
        ctx,
        host,
        engine,
        [caps, host, idSvText = std::string(id)](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
            return caps->capability_info(host, &idSv, cb, ud, err);
        },
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NULL; ///< 未声明 / 没有任何实现行
            }
            return jsonTextToValue(c, std::string{r.text()}, "<capability>");
        }
    );
}

/// 调用一条能力 (`invokeCapability`): 始终返回 Promise, 结算成 `{ok, status, value|error}`
///
/// 同步等待会让"同引擎里 A 脚本调 B 脚本"自锁, 因此完成回调只投递回 JS 线程结算。
JSValue JsEngine::capabilityInvokeValue(
    JSContext*                       ctx,
    JsPluginCtx*                     pctx,
    const PluginxxCapabilitiesIface* caps,
    int                              argc,
    JSValueConst*                    argv
) {
    if (caps == nullptr || caps->invoke_capability == nullptr) {
        return throwJsError(ctx, "invokeCapability: host lacks capabilities interface");
    }
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "invokeCapability: (id, args?, options?) required");
    }
    auto*             engine   = pctx->engine;
    const PluginxxHost* host   = pctx->host;
    const std::string id       = jsToCppString(ctx, argv[0]);
    const std::string argsJson = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"};
    int32_t           phase    = 0;
    int32_t           timeoutMs = -1; ///< -1 = 用声明里的超时
    if (argc >= 3 && JS_IsObject(argv[2])) {
        phase     = static_cast<int32_t>(propInt64(ctx, argv[2], "phase", 0));
        timeoutMs = static_cast<int32_t>(propInt64(ctx, argv[2], "timeoutMs", -1));
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    auto bridge     = std::make_shared<JsCapInvokeBridge>();
    bridge->engine  = engine;
    bridge->ctx     = ctx;
    bridge->resolve = resolving[0];
    bridge->reject  = resolving[1];
    JsCapInvokeBridge* rawBridge = bridge.get();
    {
        std::lock_guard<std::mutex> lk(engine->capMtx_);
        engine->capInvokes_[rawBridge] = bridge;
    }
    auto idSv   = agentxx::plugin::PluginStringView::from(id.data(), id.size());
    auto argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
    PluginxxString          err{nullptr, 0};
    PluginxxOperatorHandle* handle = caps->invoke_capability(
        host,
        pctx->scope(),
        &idSv,
        &argsSv,
        phase,
        timeoutMs,
        &JsEngine::capInvokeDone,
        rawBridge,
        &err
    );
    if (handle == nullptr) {
        // 真正被拒 (能力未声明 / 没有实现行): 也走 resolve, 业务结论看 ok
        std::string message = "capability is not available";
        if (err.data) {
            message.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        // 未受理: 没有完成回调, 当场按失败结算 (仍在 JS 线程)
        bridge->settled.store(true, std::memory_order_release);
        engine->settleCapInvoke(rawBridge, PLUGINXX_OPERATOR_FAILED, std::move(message));
    }
    return promise;
}

/// `jsonEscape(text)` → 转义成可直接放进 JSON 字符串的内容
JSValue JsEngine::jsonEscapeValue(
    JSContext*               ctx,
    JsPluginCtx*             pctx,
    const PluginxxJsonIface* jsonIface,
    int                      argc,
    JSValueConst*            argv
) {
    const PluginxxHost* host = pctx->host;
    if (jsonIface == nullptr || jsonIface->json_escape == nullptr || argc < 1) {
        return JS_NewString(ctx, "");
    }
    const std::string s  = jsToCppString(ctx, argv[0]);
    auto              sv = agentxx::plugin::PluginStringView::from(s.data(), s.size());
    PluginxxString    out{nullptr, 0};
    if (jsonIface->json_escape(host, &sv, &out) != PLUGINXX_RESULT_OK || out.data == nullptr) {
        return JS_NewString(ctx, "");
    }
    JSValue escaped = JS_NewStringLen(ctx, out.data, static_cast<size_t>(out.size));
    agentxx::plugin::PluginString::free(host, &out);
    return escaped;
}

/// `jsonGetString(jsonText, key)` → 取顶层字符串字段 (不是字符串给空串)
JSValue JsEngine::jsonGetStringValue(
    JSContext*               ctx,
    JsPluginCtx*             pctx,
    const PluginxxJsonIface* jsonIface,
    int                      argc,
    JSValueConst*            argv
) {
    const PluginxxHost* host = pctx->host;
    if (jsonIface == nullptr || jsonIface->json_get_string == nullptr || argc < 2) {
        return JS_NewString(ctx, "");
    }
    const std::string jsonText
        = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : argsJsonText(ctx, argv[0]);
    const std::string key = jsToCppString(ctx, argv[1]);
    auto              jsonSv = agentxx::plugin::PluginStringView::from(
        jsonText.data(),
        jsonText.size()
    );
    auto keySv = agentxx::plugin::PluginStringView::from(key.data(), key.size());
    PluginxxString out{nullptr, 0};
    if (jsonIface->json_get_string(host, &jsonSv, &keySv, &out) != PLUGINXX_RESULT_OK
        || out.data == nullptr) {
        return JS_NewString(ctx, "");
    }
    JSValue value = JS_NewStringLen(ctx, out.data, static_cast<size_t>(out.size));
    agentxx::plugin::PluginString::free(host, &out);
    return value;
}

/// 表调用 → Promise (脚本侧统一形态)
///
/// - 提交后立即返回 Promise; 完成回调在插件执行线程, 结果复制后由 JS 线程结算;
/// - **永不 reject**: 未受理 / 执行期失败 / 取消也 resolve, 值由 `transform` 决定
///   (通常 `null` / `false` / 空串), 这样忘记 await 也不会产生未处理的拒绝;
/// - 参数错误仍由调用方同步 `JS_ThrowTypeError` (那是脚本写错了, 不是调用失败)。
///
/// - `args`:
///     - [engine] 结算任务投递到它的 JS 线程
///     - [transform] 在 JS 线程把结果变成 resolve 值
///     - [start] 提交调用: 返回主程序给的 op 句柄 (空 = 未受理)
/// - `start` 在本调用内同步执行：它捕获的字符串视图只需活到接口调用返回
///   (接口调用当场复制输入字符串)
template<typename StartFn, typename Transform>
static JSValue tableOpPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start,
    Transform&&         transform
) {
    auto bridge      = std::make_shared<JsTableBridge>();
    bridge->engine   = engine;
    bridge->ctx      = ctx;
    bridge->transform = std::forward<Transform>(transform);
    if (auto* pctx = pluginCtxOf(ctx)) {
        bridge->owner = pctx->self.lock();
    }
    JSValue resolving[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    bridge->resolve = resolving[0];
    bridge->reject  = resolving[1];
    engine->addTableBridge(bridge);
    auto* token = new JsBridgeToken{engine, bridge->id};
    PluginxxString err{nullptr, 0};
    auto*          handle = start(&JsEngine::onTableOpDone, token, &err);
    if (handle == nullptr) {
        // 未受理: 没有完成回调, 当场按失败结算 (仍在 JS 线程, resolve 是同步的)
        delete token;
        engine->removeTableBridge(bridge->id);
        bridge->settled.store(true, std::memory_order_release);
        JsTableResult r;
        if (err.data != nullptr) {
            r.startError.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        if (r.startError.empty()) {
            r.startError = "plugin table call was not accepted";
        }
        engine->settleTableOp(bridge.get(), std::move(r));
        engine->retireTableBridge(bridge); ///< 实引用留到安全点
    }
    return promise;
}

/// 表调用 → Promise<string> (失败 / 未受理 / 空结果都给空串)
template<typename StartFn>
static JSValue tableTextPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NewString(c, "");
            }
            return JS_NewStringLen(c, r.payload.data(), r.payload.size());
        }
    );
}

/// 表调用 → Promise<bool> (只看成败)
template<typename StartFn>
static JSValue tableOkPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [](JSContext*, const JsTableResult& r) -> JSValue { return r.ok() ? JS_TRUE : JS_FALSE; }
    );
}

/// 表调用 → Promise<解析后的 JSON | null> (空结果 / 非法 JSON 都给 null)
template<typename StartFn>
static JSValue tableJsonPromise(
    JSContext*          ctx,
    const PluginxxHost* host,
    JsEngine*           engine,
    const char*         tag,
    StartFn&&           start
) {
    return tableOpPromise(
        ctx,
        host,
        engine,
        std::forward<StartFn>(start),
        [tag](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok() || r.payload.empty()) {
                return JS_NULL;
            }
            JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), tag);
            if (JS_IsException(out)) {
                JS_FreeValue(c, out);
                return JS_NULL;
            }
            return out;
        }
    );
}

/// 提交一次表调用并丢掉结果 (撤销 / 回滚 / 注销类: 结论不影响脚本)
///
/// `done` 是完成通知 (任意线程调用一次, 含未受理的情况); 不给时只释放记录。
/// `start` 在本调用内同步执行 (同 [tableOpPromise])。
template<typename StartFn, typename DoneFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start, DoneFn&& done) {
    struct HostRef {
        const PluginxxHost* host = nullptr;
    };
    try {
        pluginxx::tableOpCallback(
            HostRef{host},
            std::forward<StartFn>(start),
            std::forward<DoneFn>(done)
        );
    } catch (...) {
    }
}

template<typename StartFn>
static void submitTableOpNoWait(const PluginxxHost* host, StartFn&& start) {
    submitTableOpNoWait(
        host,
        std::forward<StartFn>(start),
        [](const pluginxx::detail::TableOpResult&) {}
    );
}

template<typename StartFn>
void JsEngine::releaseClientCallbackAfterCall(
    JsEngine*           engine,
    const PluginxxHost* host,
    JsClientCallback*   cb,
    StartFn&&           start
) {
    if (engine == nullptr || cb == nullptr) {
        return;
    }
    submitTableOpNoWait(
        host,
        std::forward<StartFn>(start),
        [engine, cb](const pluginxx::detail::TableOpResult& r) {
            if (r.accepted()) {
                engine->releaseClientCallback(cb);
            }
        }
    );
}

namespace {

/// checkPaths / filterPaths 分批查询的共享状态
/// - 每批的完成回调持本对象的强引用; 本对象不存回调, 因此没有自引用环
/// - `sessionId` 按值持有: 后续批次在本函数返回之后才提交, 不能存视图
struct PathQueryState {
    const PluginxxHost*                 host   = nullptr;
    JsEngine*                           engine = nullptr;
    JSContext*                          ctx    = nullptr;
    const AgentxxPluginPermissionIface* iface  = nullptr;
    JsPluginCtx*                        pctx   = nullptr;
    std::string                         sessionId;
    int32_t                             scope       = 0;
    std::shared_ptr<std::vector<std::string>> paths;
    std::shared_ptr<std::vector<int32_t>>     decisions;
    bool                                      filterMode = false;
};

/// 提交一批路径权限判定; 前一批完成后才提交下一批, 末批结算成数组
JSValue runPathQueryStep(const std::shared_ptr<PathQueryState>& st, size_t start) {
    constexpr size_t kBatch = 512; ///< 单次提交上限 (与 kit 的 filterPathPermissions 一致)
    const size_t     count  = std::min<size_t>(kBatch, st->paths->size() - start);
    auto             views  = std::make_shared<std::vector<PluginxxStringView>>();
    views->reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const auto& p = (*st->paths)[start + i];
        views->push_back(agentxx::plugin::PluginStringView::from(p.data(), p.size()));
    }
    auto querySp         = std::make_shared<AgentxxPluginPermissionPathQuery>();
    querySp->struct_size = sizeof(AgentxxPluginPermissionPathQuery);
    querySp->scope       = st->scope;
    querySp->path_count  = static_cast<int32_t>(count);
    querySp->session_id
        = agentxx::plugin::PluginStringView::from(st->sessionId.data(), st->sessionId.size());
    querySp->paths = views->data();
    // start 在本调用内同步执行: 查询对象与路径视图活到接口返回
    return tableOpPromise(
        st->ctx,
        st->host,
        st->engine,
        [iface = st->iface, host = st->host, pctx = st->pctx, querySp](
            PluginxxOperatorCallback cb,
            void*                     ud,
            PluginxxString*           err
        ) {
            return iface->check_paths(host, pctx->scope(), querySp.get(), cb, ud, err);
        },
        [st, start, count](JSContext* c, const JsTableResult& r) -> JSValue {
            if (!r.ok()) {
                return JS_NULL; ///< 查询不可用: 调用方按"不过滤"处理
            }
            std::vector<int32_t> batch;
            try {
                auto arr = utilxx_base::Json::parse(std::string{r.text()});
                if (!arr.is_array()) {
                    return JS_NULL;
                }
                batch.reserve(arr.size());
                for (const auto& item : arr) {
                    batch.push_back(
                        item.is_number_integer()
                            ? item.get<int32_t>()
                            : AGENTXX_PLUGIN_PERMISSION_DECISION_ASK
                    );
                }
            } catch (const utilxx_base::Json::exception&) {
                return JS_NULL;
            }
            if (batch.size() != count) {
                return JS_NULL;
            }
            for (size_t i = 0; i < count; ++i) {
                (*st->decisions)[start + i] = batch[i];
            }
            if (start + count < st->paths->size()) {
                return runPathQueryStep(st, start + count);
            }
            JSValue  out = JS_NewArray(c);
            uint32_t n   = 0;
            for (size_t i = 0; i < st->paths->size(); ++i) {
                const bool allowed
                    = (*st->decisions)[i] == AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW;
                if (st->filterMode) {
                    if (allowed) {
                        const auto& p = (*st->paths)[i];
                        JS_SetPropertyUint32(
                            c,
                            out,
                            n++,
                            JS_NewStringLen(c, p.data(), p.size())
                        );
                    }
                    continue;
                }
                const char* name
                    = allowed
                          ? "allow"
                          : ((*st->decisions)[i] == AGENTXX_PLUGIN_PERMISSION_DECISION_DENY
                                 ? "deny"
                                 : "ask");
                JS_SetPropertyUint32(c, out, static_cast<uint32_t>(i), JS_NewString(c, name));
            }
            return out;
        }
    );
}

} // namespace

JSValue JsEngine::bridgeCall(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic
) {
    (void)this_val;
    auto* pctx = pluginCtxOf(ctx);
    if (!pctx || !pctx->host || !pctx->engine) {
        return JS_ThrowInternalError(ctx, "agentxx bridge: plugin context invalid");
    }
    auto* engine = pctx->engine;
    if (engine->isClientSide()) {
        // client 侧脚本: 只用 client 表 (agent 专有表在客户端不存在)
        return clientBridgeCall(ctx, argc, argv, magic, pctx);
    }
    const PluginxxHost* host = pctx->host;
    // COM 风格接口表查询 (进程级静态数据; 各能力经稳定 IID 分发)
    const agentxx::plugin::AgentIfaces iface  = agentxx::plugin::AgentIfaces::query(host);
    (void)engine;

    /// 会话消息只读成员 (get / count) 的 JS 桥
    /// - `asArray` = true 时把 `payload` 按 JSON 数组给出, 否则按整数给出
    /// - 参数不合法 / 主程序未实现该成员时返回空数组 / -1 (与旧行为一致)
    auto sessionMessageReadJs = [&](bool asArray, JSValueConst sessionArg, auto member) -> JSValue {
        if (!iface.session) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        const auto fn = member(iface.session);
        if (!fn) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        const std::string sessionId
            = JS_IsString(sessionArg) ? jsToCppString(ctx, sessionArg) : std::string{};
        if (sessionId.empty()) {
            return asArray ? JS_NewArray(ctx) : JS_NewInt64(ctx, -1);
        }
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, pctx, fn, sidSvText = std::string(sessionId)](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                return fn(host, pctx->scope(), &sidSv, cb, opUd, err); },
            [asArray](JSContext* c, const JsTableResult& r) -> JSValue {
                if (asArray) {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<messages>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
                if (!r.ok()) {
                    return JS_NewInt64(c, -1);
                }
                int64_t count = -1;
                try {
                    count = std::stoll(std::string{r.text()});
                } catch (...) {
                    count = -1;
                }
                return JS_NewInt64(c, count);
            }
        );
    };

    /// 会话消息写入成员 (set / append / update) 的 JS 桥
    /// - 第二个参数可以是 JS 数组/对象, 也可以是 JSON 文本
    /// - 成功后 resolve 成解析后的 JSON (id 数组或 `{updated, missing}`), 失败给 null
    auto sessionMessageWriteJs
        = [&](JSValueConst sessionArg, JSValueConst messagesArg, auto member) -> JSValue {
        if (!iface.session) {
            return JS_NULL;
        }
        const auto fn = member(iface.session);
        if (!fn) {
            return JS_NULL;
        }
        const std::string sessionId
            = JS_IsString(sessionArg) ? jsToCppString(ctx, sessionArg) : std::string{};
        if (sessionId.empty()) {
            return JS_NULL;
        }
        std::string body
            = JS_IsUndefined(messagesArg) ? std::string{} : valueToJsonString(ctx, messagesArg);
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, pctx, fn, sidSvText = std::string(sessionId), bodySvText = std::string(body)](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                auto bodySv = agentxx::plugin::PluginStringView::from(bodySvText.data(), bodySvText.size());
                return fn(host, pctx->scope(), &sidSv, &bodySv, cb, opUd, err); },
            [](JSContext* c, const JsTableResult& r) -> JSValue {
                if (!r.ok() || r.payload.empty()) {
                    return JS_NULL;
                }
                JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<messages>");
                if (JS_IsException(out)) {
                    JS_FreeValue(c, out);
                    return JS_NULL;
                }
                return out;
            }
        );
    };

    /// 订阅一个频道并把 (topic / handler / 主程序订阅句柄) 记进 agents 数组
    /// - [on_end] 为函数时走 `subscribe_broadcast_ex` (频道被结束时回调一次)
    /// - [optionsJson] 形如 `{"intervalMs":200,"mode":"delay"}` (空 = 不限频)
    /// - `return` Promise<token> (>= 0, 之后传给 unsubscribe / offHook); -1 = 主程序拒绝
    auto subscribeChannel = [&](const std::string& topic,
                                JSValueConst       fn,
                                JSValueConst       on_end,
                                const std::string& optionsJson) -> JSValue {
        if (!iface.broadcasts || !iface.broadcasts->subscribe_broadcast) {
            return JS_ThrowInternalError(ctx, "subscribe: host lacks broadcasts interface");
        }
        auto binding         = std::make_unique<JsHookBinding>();
        binding->engine      = engine;
        binding->instanceKey = pctx->instanceKey;
        binding->topic       = topic;
        const bool hasOptions = !optionsJson.empty();
        // 绑定对象先入表: 它的地址已交给主程序 (user_data), 必须活到实例销毁
        JsHookBinding* rawBinding = binding.get();
        pctx->hookBindings.push_back(std::move(binding));
        const bool   wantEnd  = JS_IsFunction(ctx, on_end);
        JSValue      fnKeep   = JS_DupValue(ctx, fn);
        JSValue      endKeep  = wantEnd ? JS_DupValue(ctx, on_end) : JS_UNDEFINED;
        return tableOpPromise(
            ctx,
            host,
            engine,
            [host, iface, pctx, topicSvText = std::string(topic), optSvText = std::string(optionsJson), hasOptions, rawBinding, wantEnd](
                PluginxxOperatorCallback cb,
                void*                     opUd,
                PluginxxString*           err
            ) {
                auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                auto optSv = agentxx::plugin::PluginStringView::from(optSvText.data(), optSvText.size());
                const PluginxxStringView* optPtr = hasOptions ? &optSv : nullptr;
                if (wantEnd && iface.broadcasts->subscribe_broadcast_ex) {
                    return iface.broadcasts->subscribe_broadcast_ex(
                        host,
                        pctx->scope(),
                        &topicSv,
                        &JsEngine::eventFire,
                        &JsEngine::eventEndFire,
                        rawBinding,
                        optPtr,
                        cb,
                        opUd,
                        err
                    );
                }
                return iface.broadcasts->subscribe_broadcast(
                    host,
                    pctx->scope(),
                    &topicSv,
                    &JsEngine::eventFire,
                    rawBinding,
                    optPtr,
                    cb,
                    opUd,
                    err
                );
            },
            [host, iface, pctx, topic, fnKeep, endKeep, rawBinding, wantEnd](
                JSContext*           c,
                const JsTableResult& r
            ) -> JSValue {
                auto* sub = r.ok() ? pluginxx::pluginxxSubscriptionFromText(r.text()) : nullptr;
                if (sub == nullptr) {
                    JS_FreeValue(c, fnKeep);
                    if (wantEnd) {
                        JS_FreeValue(c, endKeep);
                    }
                    return JS_NewInt32(c, -1);
                }
                // token = agents 数组下标
                JSValue  lenVal = JS_GetPropertyStr(c, pctx->agents, "length");
                uint32_t len    = 0;
                JS_ToUint32(c, &len, lenVal);
                JS_FreeValue(c, lenVal);
                rawBinding->token = static_cast<int64_t>(len);
                JSValue entry     = JS_NewObject(c);
                JS_SetPropertyStr(c, entry, "topic", JS_NewString(c, topic.c_str()));
                JS_SetPropertyStr(c, entry, "handler", fnKeep);
                if (wantEnd) {
                    JS_SetPropertyStr(c, entry, "onEnd", endKeep);
                }
                JS_SetPropertyStr(
                    c,
                    entry,
                    "token",
                    JS_NewInt32(c, static_cast<int32_t>(len))
                );
                // 主程序订阅句柄: 拆高低 32 位存储 (JS number 为 double, 直接存指针
                // 会丢低位精度; BigInt 依赖 libbf 未裁剪)
                uint64_t subPtr = reinterpret_cast<uint64_t>(sub);
                JS_SetPropertyStr(
                    c,
                    entry,
                    "subPtrLo",
                    JS_NewInt32(c, static_cast<int32_t>(subPtr & 0xFFFFFFFFu))
                );
                JS_SetPropertyStr(
                    c,
                    entry,
                    "subPtrHi",
                    JS_NewInt32(c, static_cast<int32_t>(subPtr >> 32))
                );
                JS_SetPropertyUint32(c, pctx->agents, len, entry);
                pctx->rollbackActions.push_back([host, bc = iface.broadcasts, sub]() {
                    agentxx::plugin::unsubscribePluginBroadcastNoWait(host, bc, sub);
                });
                return JS_NewInt32(c, static_cast<int32_t>(len));
            }
        );
    };

    /// 退订一个 token (agents 数组下标); 已经是空的就什么也不做
    auto unsubscribeToken = [&](uint32_t token) {
        JSValue entry = JS_GetPropertyUint32(ctx, pctx->agents, token);
        if (JS_IsObject(entry)) {
            // 释放主程序订阅 (防频道继续投递到已退订的 JS 插件;
            // 退订后主程序不再回调, 插件卸载时也无残留)
            uint64_t subPtr = 0;
            JSValue  loV    = JS_GetPropertyStr(ctx, entry, "subPtrLo");
            JSValue  hiV    = JS_GetPropertyStr(ctx, entry, "subPtrHi");
            uint32_t lo = 0, hi = 0;
            JS_ToUint32(ctx, &lo, loV);
            JS_ToUint32(ctx, &hi, hiV);
            JS_FreeValue(ctx, loV);
            JS_FreeValue(ctx, hiV);
            subPtr = (static_cast<uint64_t>(hi) << 32) | lo;
            if (subPtr) {
                // 退订只要副作用: 提交即返回 (JS 线程上不得等表调用)
                agentxx::plugin::unsubscribePluginBroadcastNoWait(
                    host,
                    iface.broadcasts,
                    reinterpret_cast<PluginxxSubscription*>(subPtr)
                );
            }
            JS_SetPropertyUint32(ctx, pctx->agents, token, JS_UNDEFINED);
        }
        JS_FreeValue(ctx, entry);
    };

    /// 取消订阅某个频道的全部处理器
    auto unsubscribeTopic = [&](const std::string& topic) {
        JSValue  lenVal = JS_GetPropertyStr(ctx, pctx->agents, "length");
        uint32_t len    = 0;
        JS_ToUint32(ctx, &len, lenVal);
        JS_FreeValue(ctx, lenVal);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue entry = JS_GetPropertyUint32(ctx, pctx->agents, i);
            if (!JS_IsObject(entry)) {
                JS_FreeValue(ctx, entry);
                continue;
            }
            JSValue     topicVal = JS_GetPropertyStr(ctx, entry, "topic");
            std::string entryTopic;
            if (JS_IsString(topicVal)) {
                entryTopic = jsToCppString(ctx, topicVal);
            }
            JS_FreeValue(ctx, topicVal);
            JS_FreeValue(ctx, entry);
            if (entryTopic == topic) {
                unsubscribeToken(i);
            }
        }
    };

    switch (magic) {
        case B_REGISTER_TOOL: {
            if (!iface.tools || !iface.tools->register_tool) {
                return JS_ThrowInternalError(ctx, "registerTool: host lacks tools interface");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTool: spec object required");
            }
            auto        specObj = argv[0];
            std::string name   = propString(ctx, specObj, "name");
            std::string desc   = propString(ctx, specObj, "description");
            JSValue     params = JS_GetPropertyStr(ctx, specObj, "parameters");
            std::string paramsJson = "{}";
            if (JS_IsObject(params)) {
                JSValue json = JS_JSONStringify(ctx, params, JS_UNDEFINED, JS_UNDEFINED);
                if (!JS_IsException(json)) {
                    const char* s = JS_ToCString(ctx, json);
                    if (s) {
                        paramsJson = s;
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, json);
                } else {
                    JS_FreeValue(ctx, json);
                }
            }
            JS_FreeValue(ctx, params);
            JSValue execFn = JS_GetPropertyStr(ctx, specObj, "execute");
            if (name.empty() || !JS_IsFunction(ctx, execFn)) {
                JS_FreeValue(ctx, execFn);
                return JS_ThrowTypeError(ctx, "registerTool: name and execute function required");
            }

            // 工具绑定 (主程序 execute 回调 → 本插件)
            auto binding    = std::make_unique<JsToolBinding>();
            binding->engine = engine;
            binding->instanceKey = pctx->instanceKey;
            binding->name   = name;

            AgentxxPluginToolSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginToolSpec);
            spec.name        = agentxx::plugin::PluginStringView::from(name.data(), name.size());
            spec.description = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
            spec.parameters_json
                = agentxx::plugin::PluginStringView::from(paramsJson.data(), paramsJson.size());
            // 与 C++ kit 的 tool 同一组可选项:
            // - timeoutMs: 本次调用的默认超时 (0 = 不限), 超时按普通失败结束
            // - autoSummary / parallelSafe / repeatCallCheck: 工具行为标志 (见 plugin_api.h)
            spec.default_timeout_ms = propInt64(ctx, specObj, "timeoutMs", 0);
            int32_t flags           = AGENTXX_PLUGIN_TOOL_FLAG_NONE;
            if (propBool(ctx, specObj, "autoSummary", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY;
            }
            if (propBool(ctx, specObj, "parallelSafe", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE;
            }
            if (propBool(ctx, specObj, "repeatCallCheck", false)) {
                flags |= AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK;
            }
            spec.flags = flags;
            // 统一异步操作模型: 异步桥 (JS 线程完成时经通知器上报)
            spec.execute_start  = &JsEngine::toolExecuteStart;
            spec.execute_cancel = &JsEngine::toolExecuteCancel;
            spec.user_data      = binding.get();
            // 工具登记: 登记成功后才能在 JS 侧工具表里出现 (供 callTool 内联执行)
            // 绑定对象先入表 (它的地址已交给 spec.user_data, 必须活到实例销毁)
            pctx->toolBindings.push_back(std::move(binding));
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.tools->register_tool(host, pctx->scope(), &spec, cb, ud, err);
                },
                [host, iface, pctx, name, desc, execFn](
                    JSContext*           c,
                    const JsTableResult& r
                ) -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW(
                            "interpreter.js: registerTool {} registration failed: {}",
                            name,
                            r.startError.empty() ? r.payload : r.startError
                        );
                        JS_FreeValue(c, execFn);
                        return JS_FALSE;
                    }
                    // JS 侧工具表登记 (供 JS 内 callTool 内联执行)
                    JSValue entry = JS_NewObject(c);
                    JS_SetPropertyStr(c, entry, "execute", JS_DupValue(c, execFn));
                    JS_SetPropertyStr(c, entry, "name", JS_NewString(c, name.c_str()));
                    JS_SetPropertyStr(c, entry, "description", JS_NewString(c, desc.c_str()));
                    JS_SetPropertyStr(c, pctx->tools, name.c_str(), entry);
                    JS_FreeValue(c, execFn);

                    // 脚本初始化事务: 注册成功登记撤销动作 (顶层失败/实例卸载时回滚)
                    pctx->rollbackActions.push_back(
                        [host, toolsIface = iface.tools, pctxRaw = pctx, name]() {
                            if (toolsIface == nullptr || toolsIface->unregister_tool == nullptr) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [toolsIface, host, pctxRaw, nameSvText = std::string(name)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                                    return toolsIface->unregister_tool(
                                        host,
                                        pctxRaw->scope(),
                                        &nameSv,
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_UNREGISTER_TOOL: {
            if (!iface.tools || !iface.tools->unregister_tool) {
                return JS_ThrowInternalError(ctx, "unregisterTool: host lacks tools interface");
            }
            std::string name = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            if (name.empty()) {
                return JS_ThrowTypeError(ctx, "unregisterTool: name required");
            }
            JS_SetPropertyStr(ctx, pctx->tools, name.c_str(), JS_UNDEFINED);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, nameSvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.tools->unregister_tool(host, pctx->scope(), &nameSv, cb, ud, err);
                },
                [](JSContext*, const JsTableResult&) -> JSValue { return JS_UNDEFINED; }
            );
        }

        case B_CALL_TOOL: {
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "callTool: name required");
            }
            std::string name     = jsToCppString(ctx, argv[0]);
            std::string argsJson = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    argsJson = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    JSValue json = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
                    if (!JS_IsException(json)) {
                        argsJson = jsToCppString(ctx, json);
                        JS_FreeValue(ctx, json);
                    } else {
                        JS_FreeValue(ctx, json);
                    }
                }
            }
            std::string sessionId = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";

            // callTool 始终返回 Promise, 完成事件回到 JS 线程 settle。
            // - 本引擎 JS 工具: 同线程执行并把结果/内部 Promise 链到外层 Promise
            //   (不阻塞等待, 内部 Promise 由外层驱动的 job/timer/队列泵推进)
            // - 主程序插件工具: call_tool + 完成回调投递回 JS 线程 (不再
            //   call_tool 的完成回调投递回 JS 线程, 消除 A/B 脚本互调自锁)
            JSValue resolving[2];
            JSValue promise = JS_NewPromiseCapability(ctx, resolving);
            if (JS_IsException(promise)) {
                return promise;
            }

            // 1) 本引擎 JS 工具: 同线程内联执行 (防自锁)
            JSValue entry = JS_GetPropertyStr(ctx, pctx->tools, name.c_str());
            if (JS_IsObject(entry)) {
                JSValue execFn = JS_GetPropertyStr(ctx, entry, "execute");
                JS_FreeValue(ctx, entry);
                if (JS_IsFunction(ctx, execFn)) {
                    JSValue argsObj
                        = JS_ParseJSON(ctx, argsJson.c_str(), argsJson.size(), "<args>");
                    if (JS_IsException(argsObj)) {
                        JS_FreeValue(ctx, argsObj);
                        argsObj = JS_NewObject(ctx);
                    }
                    JSValue ctxObj = JS_NewObject(ctx);
                    JS_SetPropertyStr(
                        ctx,
                        ctxObj,
                        "sessionId",
                        JS_NewString(ctx, sessionId.c_str())
                    );
                    JS_SetPropertyStr(ctx, ctxObj, "toolCallId", JS_NewString(ctx, "js_call"));
                    JSValue argv2[2] = {argsObj, ctxObj};
                    JSValue ret      = JS_Call(ctx, execFn, JS_UNDEFINED, 2, argv2);
                    JS_FreeValue(ctx, argsObj);
                    JS_FreeValue(ctx, ctxObj);
                    JsEngine::chainCallResult(ctx, ret, resolving[0], resolving[1]);
                    JS_FreeValue(ctx, ret);
                    JS_FreeValue(ctx, execFn);
                    return promise;
                }
                JS_FreeValue(ctx, execFn);
                JsEngine::rejectCallNow(
                    ctx,
                    resolving[0],
                    resolving[1],
                    fmt::format("callTool: execute not a function: {}", name)
                );
                return promise;
            }
            JS_FreeValue(ctx, entry);

            // 2) 主程序插件工具: 异步互调, 完成回调经 JS 线程 settle
            if (!iface.tools || !iface.tools->call_tool) {
                JsEngine::rejectCallNow(
                    ctx,
                    resolving[0],
                    resolving[1],
                    "callTool: host lacks tools interface"
                );
                return promise;
            }
            auto* bridge    = new JsCallBridge{};
            bridge->engine  = engine;
            bridge->ctx     = ctx;
            bridge->resolve = resolving[0];
            bridge->reject  = resolving[1];
            auto  nameSv = agentxx::plugin::PluginStringView::from(name.data(), name.size());
            auto argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
            auto sidSv
                = agentxx::plugin::PluginStringView::from(sessionId.data(), sessionId.size());
            PluginxxString err{nullptr, 0};
            auto*          handle = iface.tools->call_tool(
                host,
                pctx->scope(),
                &nameSv,
                &argsSv,
                &sidSv,
                &JsEngine::onCallToolDone,
                bridge,
                &err
            );
            if (!handle) {
                std::string errStr
                    = err.data ? std::string(err.data, err.size) : "call_tool failed";
                if (err.data) {
                    agentxx::plugin::PluginString::free(host, &err);
                }
                bridge->settled.store(true, std::memory_order_release);
                JsEngine::rejectCallNow(ctx, bridge->resolve, bridge->reject, errStr);
                delete bridge;
                return promise;
            }
            return promise;
        }

        case B_GET_SHARE_STORE: {
            if (!iface.session || !iface.session->get_share_store) {
                return JS_ThrowInternalError(ctx, "getShareStore: host lacks session interface");
            }
            std::string sessionId = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            int64_t     id        = 0;
            if (argc >= 2) {
                JS_ToInt64(ctx, &id, argv[1]);
            }
            // 命名空间缺省 = tool
            std::string ns = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";
            return tableOpPromise(
                ctx,
                host,
                engine,
                [host, iface, pctx, sidSvText = std::string(sessionId), nsSvText = std::string(ns), id](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    return iface.session->get_share_store(
                        host,
                        pctx->scope(),
                        &sidSv,
                        &nsSv,
                        id,
                        cb,
                        ud,
                        err
                    );
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 取不到 (未分配 / 不可读) 给 null, 与取到空文本区分开
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_LOG: {
            int level = 2;
            if (argc >= 1 && JS_IsNumber(argv[0])) {
                int32_t lv = 0;
                JS_ToInt32(ctx, &lv, argv[0]);
                level = lv;
            }
            std::string msg   = argc >= 2 ? jsToCppString(ctx, argv[1]) : "";
            auto        msgSv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
            if (iface.log && iface.log->log) {
                iface.log->log(host, level, &msgSv);
            }
            return JS_UNDEFINED;
        }

        case B_REGISTER_HOOK: {
            // onHook(point, fn): 通知点已是"通知型功能埋点", 等价于订阅同名广播频道
            // (序号约定不变: 0 = 轮次开始 … 6 = 工具结束)
            if (argc < 2 || !JS_IsNumber(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "onHook: (point, fn) required");
            }
            int32_t point = 0;
            JS_ToInt32(ctx, &point, argv[0]);
            const auto pointId = hookPointIdOf(point);
            if (pointId.empty()) {
                return JS_ThrowTypeError(ctx, "onHook: point out of range");
            }
            const std::string topic{pointId};
            // 覆盖语义: 同一个点的旧处理器先退订 (每插件每个点至多一个)
            unsubscribeTopic(topic);
            return subscribeChannel(topic, argv[1], JS_UNDEFINED, std::string{});
        }

        case B_UNREGISTER_HOOK: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "offHook: point required");
            }
            int32_t point = 0;
            JS_ToInt32(ctx, &point, argv[0]);
            const auto pointId = hookPointIdOf(point);
            if (!pointId.empty()) {
                unsubscribeTopic(std::string{pointId});
            }
            return JS_UNDEFINED;
        }

        case B_SUBSCRIBE: {
            if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "subscribe: (topic, handler, options?) required");
            }
            const std::string topic = jsToCppString(ctx, argv[0]);
            // 可选第三参: {intervalMs, mode, onEnd} —— 与 C++ 侧
            // `subscribePluginBroadcast` + `subscribe_broadcast_ex` 同一套语义
            JSValue     onEnd = JS_UNDEFINED;
            std::string optionsJson;
            if (argc >= 3 && JS_IsObject(argv[2])) {
                optionsJson      = subscribeOptionsJsonOf(ctx, argv[2]);
                JSValue onEndVal = JS_GetPropertyStr(ctx, argv[2], "onEnd");
                if (JS_IsFunction(ctx, onEndVal)) {
                    onEnd = onEndVal; ///< 接管引用, 下面 Free
                } else {
                    JS_FreeValue(ctx, onEndVal);
                }
            }
            JSValue out = subscribeChannel(topic, argv[1], onEnd, optionsJson);
            JS_FreeValue(ctx, onEnd);
            return out;
        }

        case B_UNSUBSCRIBE: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unsubscribe: token required");
            }
            uint32_t token = 0;
            JS_ToUint32(ctx, &token, argv[0]);
            unsubscribeToken(token);
            return JS_UNDEFINED;
        }

        case B_PUBLISH: {
            std::string topic   = argc >= 1 ? jsToCppString(ctx, argv[0]) : "";
            std::string payload = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    payload = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    JSValue json = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
                    if (!JS_IsException(json)) {
                        payload = jsToCppString(ctx, json);
                        JS_FreeValue(ctx, json);
                    } else {
                        JS_FreeValue(ctx, json);
                    }
                }
            }
            auto topicSv = agentxx::plugin::PluginStringView::from(topic.data(), topic.size());
            auto paySv   = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            // 发一条状态: 只要副作用, 不等结果 (JS 线程上不得等表调用)
            agentxx::plugin::publishPluginBroadcastNoWait(
                host,
                iface.broadcasts,
                topicSv,
                paySv
            );
            return JS_UNDEFINED;
        }

        case B_SET_TIMEOUT: {
            if (argc < 2 || !JS_IsFunction(ctx, argv[0])) {
                return JS_ThrowTypeError(ctx, "setTimeout: (fn, ms) required");
            }
            double ms = 0;
            JS_ToFloat64(ctx, &ms, argv[1]);
            auto              id = ++engine->timerSeq_;
            JsEngine::JsTimer t;
            t.due = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(static_cast<int64_t>(ms < 0 ? 0 : ms));
            t.instanceKey       = pctx->instanceKey;
            t.owner             = pctx->self;
            t.fn                = JS_DupValue(ctx, argv[0]);
            engine->timers_[id] = std::move(t);
            ++engine->timerEpoch_; // 定时器集合变化: 唤醒等待中的 JS 线程重算
            engine->cv_.notify_all();
            return JS_NewInt32(ctx, static_cast<int32_t>(id));
        }

        case B_CLEAR_TIMEOUT: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "clearTimeout: id required");
            }
            int32_t id = 0;
            JS_ToInt32(ctx, &id, argv[0]);
            auto it = engine->timers_.find(static_cast<uint64_t>(id));
            if (it != engine->timers_.end()) {
                ++engine->timerEpoch_;
                JS_FreeValue(ctx, it->second.fn);
                engine->timers_.erase(it);
            }
            return JS_UNDEFINED;
        }

        case B_LIST_PLUGINS: {
            if (!iface.plugins || !iface.plugins->list_plugins) {
                return JS_ThrowInternalError(ctx, "listPlugins: host lacks plugins interface");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.plugins->list_plugins(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewArray(c);
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<plugins>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        out = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return out;
                }
            );
        }

        case B_GET_PLUGIN: {
            if (!iface.plugins || !iface.plugins->get_plugin) {
                return JS_ThrowInternalError(ctx, "getPlugin: host lacks plugins interface");
            }
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "getPlugin: name required");
            }
            std::string name   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nameSvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.plugins->get_plugin(host, &nameSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL; // 未安装
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<plugin>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        out = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return out;
                }
            );
        }

        // ---- 会话资源扩展 (v8): Skill/Memory/MCP 贡献 ----
        // - 注册失败 (与主配置 yaml/其他插件冲突或主程序不支持) 抛 JS 异常;
        //   注销失败 (不存在/不属于本插件) 返回 false
        case B_ADD_SKILL_DIR:
        case B_ADD_MEMORY_FILE: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "path string required");
            }
            std::string p = jsToCppString(ctx, argv[0]);
            const bool  isSkillDir = (magic == B_ADD_SKILL_DIR);
            if (!iface.resources
                || (isSkillDir ? iface.resources->register_skill_dir == nullptr
                               : iface.resources->register_memory_file == nullptr)) {
                return JS_ThrowInternalError(ctx, "addSkillDir/addMemoryFile: host lacks resources interface");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, pSvText = std::string(p), isSkillDir](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto pSv = agentxx::plugin::PluginStringView::from(pSvText.data(), pSvText.size());
                    return isSkillDir
                               ? iface.resources->register_skill_dir(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 )
                               : iface.resources->register_memory_file(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 );
                },
                [host, iface, pctx, p, isSkillDir](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW(
                            "interpreter.js: resource registration failed (conflicts with another declaration of this plugin or the main config): {}",
                            p
                        );
                        return JS_FALSE;
                    }
                    pctx->rollbackActions.push_back(
                        [host, resIfaces = iface, pctxRaw = pctx, p, isSkillDir]() {
                            if (!resIfaces.resources) {
                                return;
                            }
                            if (isSkillDir && resIfaces.resources->unregister_skill_dir) {
                                submitTableOpNoWait(
                                    host,
                                    [resIfaces, host, pctxRaw, pathSvText = std::string(p)](
                                        PluginxxOperatorCallback cb,
                                        void*                     ud,
                                        PluginxxString*           err
                                    ) {
                                        auto pathSv = agentxx::plugin::PluginStringView::from(pathSvText.data(), pathSvText.size());
                                        return resIfaces.resources->unregister_skill_dir(
                                            host,
                                            pctxRaw->scope(),
                                            &pathSv,
                                            cb,
                                            ud,
                                            err
                                        );
                                    }
                                );
                            } else if (
                                !isSkillDir && resIfaces.resources->unregister_memory_file
                            ) {
                                submitTableOpNoWait(
                                    host,
                                    [resIfaces, host, pctxRaw, pathSvText = std::string(p)](
                                        PluginxxOperatorCallback cb,
                                        void*                     ud,
                                        PluginxxString*           err
                                    ) {
                                        auto pathSv = agentxx::plugin::PluginStringView::from(pathSvText.data(), pathSvText.size());
                                        return resIfaces.resources->unregister_memory_file(
                                            host,
                                            pctxRaw->scope(),
                                            &pathSv,
                                            cb,
                                            ud,
                                            err
                                        );
                                    }
                                );
                            }
                        }
                    );
                    (void)c;
                    return JS_TRUE;
                }
            );
        }

        case B_REMOVE_SKILL_DIR:
        case B_REMOVE_MEMORY_FILE: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "path string required");
            }
            std::string p = jsToCppString(ctx, argv[0]);
            const bool  isSkillDir = (magic == B_REMOVE_SKILL_DIR);
            if (!iface.resources
                || (isSkillDir ? iface.resources->unregister_skill_dir == nullptr
                               : iface.resources->unregister_memory_file == nullptr)) {
                return JS_ThrowInternalError(ctx, "removeSkillDir/removeMemoryFile: host lacks resources interface");
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, pSvText = std::string(p), isSkillDir](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto pSv = agentxx::plugin::PluginStringView::from(pSvText.data(), pSvText.size());
                    return isSkillDir
                               ? iface.resources->unregister_skill_dir(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 )
                               : iface.resources->unregister_memory_file(
                                     host,
                                     pctx->scope(),
                                     &pSv,
                                     cb,
                                     ud,
                                     err
                                 );
                }
            );
        }

        case B_ADD_MCP_SERVER: {
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "addMcpServer: spec object required");
            }
            auto specObj = argv[0];
            // 命名空间: namespace 字段优先, 兼容 name 简写
            std::string ns = propString(ctx, specObj, "namespace");
            if (ns.empty()) {
                ns = propString(ctx, specObj, "name");
            }
            std::string url = propString(ctx, specObj, "url");
            if (ns.empty() || url.empty()) {
                return JS_ThrowTypeError(ctx, "addMcpServer: namespace/name and url required");
            }
            double timeoutSec = 120;
            {
                JSValue tv = JS_GetPropertyStr(ctx, specObj, "timeout");
                if (JS_IsNumber(tv)) {
                    JS_ToFloat64(ctx, &timeoutSec, tv);
                }
                JS_FreeValue(ctx, tv);
            }
            // spec JSON 拼接经主程序 json_escape (防注入/转义错误)
            if (!iface.json) {
                return JS_ThrowInternalError(ctx, "addMcpServer: json interface unavailable");
            }
            if (!iface.resources || !iface.resources->register_mcp_server) {
                return JS_ThrowInternalError(ctx, "addMcpServer: host lacks resources interface");
            }
            long long   t    = static_cast<long long>(timeoutSec < 0 ? 0 : timeoutSec);
            std::string spec = fmt::format(
                "{{\"namespace\":{},\"url\":{},\"timeout\":{}}}",
                agentxx::plugin::jsonEscape(host, iface.json, ns),
                agentxx::plugin::jsonEscape(host, iface.json, url),
                t
            );
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, specSvText = std::string(spec)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto specSv = agentxx::plugin::PluginStringView::from(specSvText.data(), specSvText.size());
                    return iface.resources->register_mcp_server(
                        host,
                        pctx->scope(),
                        &specSv,
                        cb,
                        ud,
                        err
                    );
                },
                [host, iface, pctx, ns](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        XX_LOGW("interpreter.js: addMcpServer {} registration failed: {}", ns, r.payload);
                        return JS_FALSE;
                    }
                    pctx->rollbackActions.push_back(
                        [host, resIfaces = iface, pctxRaw = pctx, ns]() {
                            if (!resIfaces.resources
                                || !resIfaces.resources->unregister_mcp_server) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [resIfaces, host, pctxRaw, nsSvText = std::string(ns)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                                    return resIfaces.resources->unregister_mcp_server(
                                        host,
                                        pctxRaw->scope(),
                                        &nsSv,
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_REMOVE_MCP_SERVER: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "removeMcpServer: namespace required");
            }
            if (!iface.resources || !iface.resources->unregister_mcp_server) {
                return JS_ThrowInternalError(ctx, "removeMcpServer: host lacks resources interface");
            }
            std::string ns   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, nsSvText = std::string(ns)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    return iface.resources->unregister_mcp_server(
                        host,
                        pctx->scope(),
                        &nsSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 与 C++ 插件 SDK 一致的查询/声明接口 ----
        case B_SCOPE: {
            // 本脚本实例所属的 agent 挂载 (与 C++ 侧的 PluginxxScopeRef 同义)
            JSValue out = JS_NewObject(ctx);
            JS_SetPropertyStr(
                ctx,
                out,
                "agentId",
                JS_NewStringLen(ctx, pctx->scopeAgentId.data(), pctx->scopeAgentId.size())
            );
            JS_SetPropertyStr(
                ctx,
                out,
                "mountSeq",
                JS_NewInt64(ctx, static_cast<int64_t>(pctx->scopeSeq))
            );
            return out;
        }

        case B_GET_CONFIG:
        case B_GET_PLUGIN_ARGS:
        case B_GET_LANGUAGE: {
            if (!iface.config
                || (magic == B_GET_CONFIG         ? !iface.config->get_config
                    : magic == B_GET_PLUGIN_ARGS ? !iface.config->get_plugin_args
                                                 : !iface.config->get_language)) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, magic](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    if (magic == B_GET_CONFIG) {
                        return iface.config->get_config(host, cb, ud, err);
                    }
                    if (magic == B_GET_PLUGIN_ARGS) {
                        return iface.config->get_plugin_args(host, cb, ud, err);
                    }
                    return iface.config->get_language(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    JSValue result = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<config>");
                    if (JS_IsException(result)) {
                        JS_FreeValue(c, result);
                        result = JS_NewStringLen(c, r.payload.data(), r.payload.size());
                    }
                    return result;
                }
            );
        }

        case B_SET_LANGUAGE: {
            if (!iface.config || !iface.config->set_language || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_FALSE;
            }
            std::string lang   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, langSvText = std::string(lang)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto langSv = agentxx::plugin::PluginStringView::from(langSvText.data(), langSvText.size());
                    return iface.config->set_language(host, &langSv, cb, ud, err);
                }
            );
        }

        case B_REGISTER_TOOL_PERMISSION:
        case B_REGISTER_READ_PATH_PERMISSION:
        case B_REGISTER_WRITE_PATH_PERMISSION: {
            // C++ 侧同名便捷函数: 读/写路径权限 = (toolName, argName) 的简写
            if (!iface.permission || !iface.permission->register_tool_permission) {
                return JS_FALSE; // 主程序未加载权限中间件: 附加能力, 忽略
            }
            std::string toolName, targetArg, category;
            int32_t     scope  = AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
            int32_t     target = AGENTXX_PLUGIN_PERMISSION_TARGET_PATH;
            if (magic == B_REGISTER_TOOL_PERMISSION) {
                if (argc < 1 || !JS_IsObject(argv[0])) {
                    return JS_ThrowTypeError(
                        ctx,
                        "registerToolPermission: spec object required"
                    );
                }
                auto specObj  = argv[0];
                toolName      = propString(ctx, specObj, "toolName");
                targetArg     = propString(ctx, specObj, "targetArg");
                category      = propString(ctx, specObj, "category");
                std::string scopeText  = propString(ctx, specObj, "scope");
                std::string targetText = propString(ctx, specObj, "target");
                scope = scopeText == "write" ? AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE
                                             : AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
                if (targetText == "none") {
                    target = AGENTXX_PLUGIN_PERMISSION_TARGET_NONE;
                } else if (targetText == "text") {
                    target = AGENTXX_PLUGIN_PERMISSION_TARGET_TEXT;
                }
            } else {
                if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsString(argv[1])) {
                    return JS_ThrowTypeError(
                        ctx,
                        "registerReadPathPermission/registerWritePathPermission: "
                        "(toolName, argName) required"
                    );
                }
                toolName = jsToCppString(ctx, argv[0]);
                targetArg = jsToCppString(ctx, argv[1]);
                scope = magic == B_REGISTER_WRITE_PATH_PERMISSION
                            ? AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE
                            : AGENTXX_PLUGIN_PERMISSION_SCOPE_READ;
            }
            if (toolName.empty()) {
                return JS_ThrowTypeError(ctx, "registerToolPermission: toolName required");
            }
            AgentxxPluginToolPermissionSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginToolPermissionSpec);
            spec.tool_name
                = agentxx::plugin::PluginStringView::from(toolName.data(), toolName.size());
            spec.scope       = scope;
            spec.target_kind = target;
            spec.target_arg
                = agentxx::plugin::PluginStringView::from(targetArg.data(), targetArg.size());
            spec.category
                = agentxx::plugin::PluginStringView::from(category.data(), category.size());
            // 表成员是异步约定: 登记结论经完成回调交回
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.permission->register_tool_permission(
                        host,
                        pctx->scope(),
                        &spec,
                        cb,
                        ud,
                        err
                    );
                },
                [host, iface, pctx, toolName](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_FALSE;
                    }
                    // 实例卸下时撤销声明 (主程序也会按挂载记录撤销, 这里保持两侧一致)
                    pctx->rollbackActions.push_back(
                        [host, permIface = iface.permission, pctxRaw = pctx, toolName]() {
                            if (!permIface || !permIface->unregister_tool_permission) {
                                return;
                            }
                            submitTableOpNoWait(
                                host,
                                [permIface, host, pctxRaw, nameSvText = std::string(toolName)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                                    return permIface->unregister_tool_permission(
                                        host,
                                        pctxRaw->scope(),
                                        &nameSv,
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_UNREGISTER_TOOL_PERMISSION: {
            if (!iface.permission || !iface.permission->unregister_tool_permission) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterToolPermission: toolName required");
            }
            std::string toolName = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, nameSvText = std::string(toolName)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.permission->unregister_tool_permission(
                        host,
                        pctx->scope(),
                        &nameSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 网络 (`agentxx.net`): agent 与 client 两侧同一份实现 ----
        case B_NET_CALL:
        case B_NET_CANCEL:
        case B_NET_FETCH:
        case B_NET_DOWNLOAD:
        case B_NET_WS_CONNECT:
        case B_NET_WS_SEND:
        case B_NET_WS_CLOSE:
        case B_NET_HTTP_SERVE:
        case B_NET_HTTP_RESPOND:
        case B_NET_INFO:
            return netBridgeCall(ctx, pctx, magic, argc, argv, iface.net);

        // ---- 后台任务 (`agentxx.agent.runtime` v2): 只能碰本实例提交的 ----
        case B_SUBMIT_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->submit_async_work) {
                return JS_NewString(ctx, ""); // 主程序不支持: 空 id (与 C++ SDK 同义)
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "submitAsyncWork: options object required");
            }
            JSValueConst opt = argv[0];
            // kind: 字符串 `agent`/`tool` 或数字; 给了 toolName 即 `tool`
            int32_t kind = static_cast<int32_t>(propInt64(ctx, opt, "kind", 0));
            {
                JSValue kv = JS_GetPropertyStr(ctx, opt, "kind");
                if (JS_IsString(kv)) {
                    kind = jsToCppString(ctx, kv) == "tool" ? 1 : 0;
                }
                JS_FreeValue(ctx, kv);
            }
            const std::string toolName = propString(ctx, opt, "toolName");
            if (!toolName.empty()) {
                kind = 1;
            }
            // interruptPolicy: `bubble`/`deny`/`allow` 或数字; 缺省跟随创建者
            int32_t interruptPolicy = -1;
            {
                JSValue pv = JS_GetPropertyStr(ctx, opt, "interruptPolicy");
                if (JS_IsString(pv)) {
                    const std::string text = jsToCppString(ctx, pv);
                    interruptPolicy = text == "bubble" ? 0 : (text == "deny" ? 1 : (text == "allow" ? 2 : -1));
                } else if (JS_IsNumber(pv)) {
                    JS_ToInt32(ctx, &interruptPolicy, pv);
                }
                JS_FreeValue(ctx, pv);
            }
            const std::string name           = propString(ctx, opt, "name");
            const std::string systemPrompt   = propString(ctx, opt, "systemPrompt");
            const std::string message        = propString(ctx, opt, "message");
            const std::string model          = propString(ctx, opt, "model");
            const std::string sessionId      = propString(ctx, opt, "sessionId");
            const std::string queueKey       = propString(ctx, opt, "queueKey");
            const std::string workDir        = propString(ctx, opt, "workDir");
            const std::string language       = propString(ctx, opt, "language");
            const std::string notifyDelivery = propString(ctx, opt, "notifyDelivery");
            const std::string toolsJson      = propJson(ctx, opt, "tools");
            const std::string pluginsJson    = propJson(ctx, opt, "plugins");
            const std::string mcpJson        = propJson(ctx, opt, "mcpServers");
            const std::string skillsJson     = propJson(ctx, opt, "skills");
            const std::string memoryJson     = propJson(ctx, opt, "memoryFiles");
            const std::string ragJson        = propJson(ctx, opt, "ragDocs");
            const std::string allowJson      = propJson(ctx, opt, "permissionAllow");
            const std::string denyJson       = propJson(ctx, opt, "permissionDeny");
            const std::string toolArgsJson   = propJson(ctx, opt, "toolArgs");

            // 任务事件回调: 存本实例的回调表, 主程序事件投递回 JS 线程再调
            int64_t          callbackToken = 0;
            JsCallbackHook* hook          = nullptr;
            JSValue          eventFn       = JS_GetPropertyStr(ctx, opt, "onEvent");
            if (JS_IsFunction(ctx, eventFn)) {
                callbackToken = ++pctx->nextCallbackToken;
                pctx->asyncWorkCallbacks[callbackToken] = JS_DupValue(ctx, eventFn);
                hook = engine->registerCallbackHook(pctx->instanceKey, callbackToken);
            }
            JS_FreeValue(ctx, eventFn);

            auto sv = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginAsyncWorkSpec spec{};
            spec.struct_size          = sizeof(AgentxxPluginAsyncWorkSpec);
            spec.kind                 = kind;
            spec.interrupt_policy     = interruptPolicy;
            spec.session_store        = static_cast<int32_t>(propInt64(ctx, opt, "sessionStore", -1));
            spec.interrupt_timeout_ms = propInt64(ctx, opt, "interruptTimeoutMs", 0);
            spec.run_timeout_ms       = propInt64(ctx, opt, "runTimeoutMs", 0);
            spec.delay_ms             = propInt64(ctx, opt, "delayMs", 0);
            spec.queue_timeout_ms     = propInt64(ctx, opt, "queueTimeoutMs", 0);
            spec.session_id           = sv(sessionId);
            spec.queue_key            = sv(queueKey);
            spec.name                 = sv(name);
            spec.system_prompt        = sv(systemPrompt);
            spec.message              = sv(message);
            spec.model                = sv(model);
            spec.tools_json           = sv(toolsJson);
            spec.plugins_json         = sv(pluginsJson);
            spec.mcp_servers_json     = sv(mcpJson);
            spec.skills_json          = sv(skillsJson);
            spec.memory_files_json    = sv(memoryJson);
            spec.rag_docs_json        = sv(ragJson);
            spec.work_dir             = sv(workDir);
            spec.language             = sv(language);
            spec.permission_allow_json = sv(allowJson);
            spec.permission_deny_json  = sv(denyJson);
            spec.notify_delivery       = sv(notifyDelivery);
            spec.tool_name             = sv(toolName);
            spec.tool_args_json        = sv(toolArgsJson);
            spec.on_event              = hook ? &JsEngine::onAsyncWorkEvent : nullptr;
            spec.user_data             = hook;

            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->submit_async_work(host, &spec, cb, ud, err);
                },
                [engine, pctx, hook, callbackToken](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 提交被拒: 回调不会再被调用, 当场释放登记与 JS 回调
                        if (hook) {
                            engine->releaseCallbackHook(hook);
                            auto it = pctx->asyncWorkCallbacks.find(callbackToken);
                            if (it != pctx->asyncWorkCallbacks.end()) {
                                JS_FreeValue(c, it->second);
                                pctx->asyncWorkCallbacks.erase(it);
                            }
                        }
                        return JS_NewString(c, "");
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_CANCEL_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->cancel_async_work || argc < 1) {
                return JS_FALSE;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->cancel_async_work(host, &idSv, cb, ud, err);
                }
            );
        }

        case B_GET_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->get_async_work || argc < 1) {
                return JS_NULL;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->get_async_work(host, &idSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 主程序对不存在的任务返回 `{}`; 这里给 null 更直观
                    if (!r.ok() || r.payload.empty() || r.payload == "{}") {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<async_work>");
                }
            );
        }

        case B_LIST_ASYNC_WORK: {
            if (!iface.runtime || !iface.runtime->list_async_work) {
                return JS_NewArray(ctx);
            }
            const std::string sessionId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, sidSvText = std::string(sessionId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    return iface.runtime->list_async_work(host, &sidSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<async_works>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        // ---- 提示词 / 会话 / 上下文 / 执行图 / 挂载查询 ----
        case B_GET_PROMPT: {
            if (!iface.prompt || !iface.prompt->get_prompt) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.prompt->get_prompt(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<prompt>");
                }
            );
        }

        case B_SET_PROMPT: {
            if (!iface.prompt || !iface.prompt->set_prompt || argc < 1) {
                return JS_FALSE;
            }
            const std::string json = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, jsonSvText = std::string(json)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto jsonSv = agentxx::plugin::PluginStringView::from(jsonSvText.data(), jsonSvText.size());
                    return iface.prompt->set_prompt(
                        host,
                        pctx->scope(),
                        &jsonSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_GET_TOOL_PROMPT: {
            if (!iface.prompt || !iface.prompt->get_tool_prompt || argc < 1) {
                return JS_NULL;
            }
            const std::string tool = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, toolSvText = std::string(tool)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto toolSv = agentxx::plugin::PluginStringView::from(toolSvText.data(), toolSvText.size());
                    return iface.prompt->get_tool_prompt(host, &toolSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<tool_prompt>");
                }
            );
        }

        case B_GET_SESSION_WORK_DIR: {
            if (!iface.session || !iface.session->get_session_work_dir) {
                return JS_NewString(ctx, "");
            }
            const std::string sessionId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, sidSvText = std::string(sessionId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    return iface.session->get_session_work_dir(
                        host,
                        pctx->scope(),
                        &sidSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_IS_CANCELED: {
            if (!iface.session || !iface.session->is_canceled) {
                return JS_FALSE;
            }
            const std::string threadId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0]) : std::string{};
            auto tidSv = agentxx::plugin::PluginStringView::from(
                threadId.data(),
                threadId.size()
            );
            return iface.session->is_canceled(host, pctx->scope(), &tidSv) != 0 ? JS_TRUE
                                                                               : JS_FALSE;
        }

        case B_GET_VIEW_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/true,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->get_view_messages; }
            );

        case B_COUNT_VIEW_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/false,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->count_view_messages; }
            );

        case B_SET_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->set_view_messages; }
            );

        case B_APPEND_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->append_view_messages; }
            );

        case B_UPDATE_VIEW_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->update_view_messages; }
            );

        case B_GET_LLM_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/true,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->get_llm_messages; }
            );

        case B_COUNT_LLM_MESSAGES:
            return sessionMessageReadJs(
                /*asArray=*/false,
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->count_llm_messages; }
            );

        case B_SET_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->set_llm_messages; }
            );

        case B_APPEND_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->append_llm_messages; }
            );

        case B_UPDATE_LLM_MESSAGES:
            return sessionMessageWriteJs(
                argc >= 1 ? argv[0] : JS_UNDEFINED,
                argc >= 2 ? argv[1] : JS_UNDEFINED,
                [](const AgentxxPluginSessionIface* s) { return s->update_llm_messages; }
            );

        case B_GET_GRAPH_JSON: {
            if (!iface.graph || !iface.graph->get_graph_json) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.graph->get_graph_json(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<graph>");
                }
            );
        }

        case B_GET_GRAPH_NAME: {
            if (!iface.graph || !iface.graph->get_graph_name) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.graph->get_graph_name(host, pctx->scope(), cb, ud, err);
                }
            );
        }

        case B_SET_GRAPH_JSON: {
            if (!iface.graph || !iface.graph->set_graph_json || argc < 1) {
                return JS_FALSE;
            }
            const std::string json = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, jsonSvText = std::string(json)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto jsonSv = agentxx::plugin::PluginStringView::from(jsonSvText.data(), jsonSvText.size());
                    return iface.graph->set_graph_json(
                        host,
                        pctx->scope(),
                        &jsonSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        // ---- 执行图节点类型: 脚本自定义节点 ----
        // 节点执行是异步操作约定 (run_start 返回 op 句柄, 结果经 notify->done 回来),
        // 所以脚本回调跑在 JS 线程, 不需要 io 线程同步等待; 图必须在登记之后才编译,
        // 因此脚本应在实例初始化 (脚本顶层) 阶段登记。
        case B_REGISTER_NODE_TYPE: {
            // registerNodeType({type, run, configSchema?}) -> true (失败抛异常)
            if (!iface.graph || !iface.graph->register_node_type) {
                return throwJsError(ctx, "registerNodeType: host lacks graph interface");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerNodeType: options object required");
            }
            JSValueConst      opt      = argv[0];
            const std::string typeName = propString(ctx, opt, "type");
            JSValue           runVal   = JS_GetPropertyStr(ctx, opt, "run");
            if (typeName.empty() || !JS_IsFunction(ctx, runVal)) {
                JS_FreeValue(ctx, runVal);
                return JS_ThrowTypeError(ctx, "registerNodeType: {type, run} required");
            }
            JSValue out = engine->registerGraphNodeRow(
                ctx,
                pctx,
                iface.graph,
                typeName,
                runVal,
                propJson(ctx, opt, "configSchema")
            );
            JS_FreeValue(ctx, runVal);
            return out;
        }

        case B_UNREGISTER_NODE_TYPE: {
            if (!iface.graph || !iface.graph->unregister_node_type || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_FALSE;
            }
            const std::string typeName = jsToCppString(ctx, argv[0]);
            if (typeName.empty()) {
                return JS_FALSE;
            }
            engine->unregisterGraphNodeRow(ctx, pctx, iface.graph, typeName);
            return JS_TRUE;
        }

        case B_LIST_MOUNTS: {
            if (!iface.mount || !iface.mount->list) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.mount->list(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<mounts>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_GET_MOUNT: {
            if (!iface.mount || !iface.mount->get) {
                return JS_NULL;
            }
            // 缺省查询本实例所属的 agent
            const std::string agentId
                = argc >= 1 && JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                    : pctx->scopeAgentId;
            if (agentId.empty()) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, agentSvText = std::string(agentId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto agentSv = agentxx::plugin::PluginStringView::from(agentSvText.data(), agentSvText.size());
                    return iface.mount->get(host, &agentSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<mount>");
                }
            );
        }

        // ---- 会话运行时 (`agentxx.agent.runtime`): 自建根 / 会话通道 / 触发器 / 定时器 ----
        // 容器级接口: 不按 agent 挂载寻址, 句柄由主程序分配。
        // 注意: `mountRoot` 只能在容器级时机调用 (在 mount 回调里调会被拒),
        // 而脚本实例是每个 agent 各一份 —— 多挂载时同一段顶层代码会调多次。
        case B_MOUNT_ROOT: {
            if (!iface.runtime || !iface.runtime->mount_root) {
                return JS_NewString(ctx, "");
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "mountRoot: options object required");
            }
            JSValueConst  opt  = argv[0];
            const std::string name       = propString(ctx, opt, "name");
            const std::string configJson = propJson(ctx, opt, "config");
            const std::string mountJson  = propJson(ctx, opt, "mountPlugins");
            auto              sv         = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginMountRootSpec spec{};
            spec.struct_size     = sizeof(AgentxxPluginMountRootSpec);
            spec.name            = sv(name);
            spec.config_json     = sv(configJson);
            spec.mount_plugins   = sv(mountJson);
            spec.include_creator = propBool(ctx, opt, "includeCreator", false) ? 1 : 0;
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->mount_root(host, &spec, cb, ud, err);
                }
            );
        }

        case B_UNMOUNT_ROOT: {
            if (!iface.runtime || !iface.runtime->unmount_root || argc < 1) {
                return JS_FALSE;
            }
            const std::string rootId = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(rootId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.runtime->unmount_root(host, &idSv, cb, ud, err);
                }
            );
        }

        case B_OPEN_CHANNEL: {
            if (!iface.runtime || !iface.runtime->open_channel) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "openChannel: options object required");
            }
            JSValueConst      opt = argv[0];
            const std::string rootId      = propString(ctx, opt, "rootId");
            const std::string sessionId   = propString(ctx, opt, "sessionId");
            const std::string title       = propString(ctx, opt, "title");
            const std::string model       = propString(ctx, opt, "model");
            auto              sv          = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            // 事件回调: 没有就给一个空实现 (主程序要求非空)
            int64_t          callbackToken = 0;
            JsCallbackHook*  hook          = nullptr;
            JSValue          eventFn       = JS_GetPropertyStr(ctx, opt, "onEvent");
            if (JS_IsFunction(ctx, eventFn)) {
                callbackToken = ++pctx->nextCallbackToken;
                pctx->channelCallbacks[callbackToken] = JS_DupValue(ctx, eventFn);
                hook = engine->registerCallbackHook(pctx->instanceKey, callbackToken);
            }
            JS_FreeValue(ctx, eventFn);
            AgentxxPluginChannelSpec spec{};
            spec.struct_size          = sizeof(AgentxxPluginChannelSpec);
            spec.root_id              = sv(rootId);
            spec.session_id           = sv(sessionId);
            spec.title                = sv(title);
            spec.model                = sv(model);
            spec.max_queue            = static_cast<int32_t>(propInt64(ctx, opt, "maxQueue", 0));
            spec.interrupt_timeout_ms = propInt64(ctx, opt, "interruptTimeoutMs", 0);
            spec.on_event             = &JsEngine::onChannelEvent;
            spec.user_data            = hook;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->open_channel(host, &spec, cb, ud, err);
                },
                [engine, pctx, hook, callbackToken](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    int64_t channelId = 0;
                    if (r.ok()) {
                        try {
                            channelId = std::stoll(std::string{r.text()});
                        } catch (...) {
                            channelId = 0;
                        }
                    }
                    if (channelId <= 0) {
                        // 开通道被拒: 回调不会再被调用, 当场释放登记与 JS 回调
                        if (hook) {
                            engine->releaseCallbackHook(hook);
                            auto it = pctx->channelCallbacks.find(callbackToken);
                            if (it != pctx->channelCallbacks.end()) {
                                JS_FreeValue(c, it->second);
                                pctx->channelCallbacks.erase(it);
                            }
                        }
                        return JS_NewInt64(c, 0);
                    }
                    return JS_NewInt64(c, channelId);
                }
            );
        }

        case B_CLOSE_CHANNEL:
        case B_CANCEL_CHANNEL: {
            if (!iface.runtime || argc < 1) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            if (channelId <= 0) {
                return JS_FALSE;
            }
            const bool close = magic == B_CLOSE_CHANNEL;
            if (close && !iface.runtime->close_channel) {
                return JS_FALSE;
            }
            if (!close && !iface.runtime->cancel) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, close](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return close ? iface.runtime->close_channel(host, channelId, cb, ud, err)
                                 : iface.runtime->cancel(host, channelId, cb, ud, err);
                }
            );
        }

        case B_SEND_INPUT: {
            if (!iface.runtime || !iface.runtime->send_input || argc < 2) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            // 第二个参数: 字符串 = 正文; 对象 = 完整输入 JSON ({text,attachments,...})
            const std::string input = argsJsonText(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, inSvText = std::string(input)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto inSv = agentxx::plugin::PluginStringView::from(inSvText.data(), inSvText.size());
                    return iface.runtime->send_input(host, channelId, &inSv, cb, ud, err);
                }
            );
        }

        case B_SELECT_MODEL: {
            if (!iface.runtime || !iface.runtime->select_model || argc < 2) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            const std::string modelName = jsToCppString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, modelSvText = std::string(modelName)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto modelSv = agentxx::plugin::PluginStringView::from(modelSvText.data(), modelSvText.size());
                    return iface.runtime->select_model(host, channelId, &modelSv, cb, ud, err);
                }
            );
        }

        case B_RESPOND_INTERRUPT: {
            if (!iface.runtime || !iface.runtime->respond_interrupt || argc < 3) {
                return JS_FALSE;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            int64_t interruptId = 0;
            JS_ToInt64(ctx, &interruptId, argv[1]);
            // 第三个参数按 {values:{...}} 传 (对象或 JSON 文本)
            const std::string values = argsJsonText(ctx, argv[2]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId, interruptId, valSvText = std::string(values)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto valSv = agentxx::plugin::PluginStringView::from(valSvText.data(), valSvText.size());
                    return iface.runtime->respond_interrupt(
                        host,
                        channelId,
                        interruptId,
                        &valSv,
                        cb,
                        ud,
                        err
                    );
                }
            );
        }

        case B_GET_CHANNEL_STATE: {
            if (!iface.runtime || !iface.runtime->get_channel_state || argc < 1) {
                return JS_NULL;
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->get_channel_state(host, channelId, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<channel_state>");
                }
            );
        }

        case B_GET_CHANNEL_MESSAGES: {
            if (!iface.runtime || !iface.runtime->get_context_messages || argc < 1) {
                return JS_NewArray(ctx);
            }
            int64_t channelId = 0;
            JS_ToInt64(ctx, &channelId, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, channelId](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->get_context_messages(host, channelId, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<channel_messages>");
                    if (!JS_IsArray(arr)) {
                        JS_FreeValue(c, arr);
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_LIST_RUNTIME: {
            if (!iface.runtime || !iface.runtime->list_runtime) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.runtime->list_runtime(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_NewArray(c);
                    }
                    JSValue arr = jsonTextToValue(c, r.payload, "<runtime>");
                    if (JS_IsUndefined(arr)) {
                        return JS_NewArray(c);
                    }
                    return arr;
                }
            );
        }

        case B_REGISTER_TRIGGER: {
            if (!iface.runtime || !iface.runtime->register_trigger) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTrigger: options object required");
            }
            JSValueConst      opt = argv[0];
            const std::string topic    = propString(ctx, opt, "topic");
            const std::string delivery = propString(ctx, opt, "delivery");
            if (topic.empty()) {
                return JS_ThrowTypeError(ctx, "registerTrigger: topic required");
            }
            auto sv = [](const std::string& s) {
                return agentxx::plugin::PluginStringView::from(s.data(), s.size());
            };
            AgentxxPluginTriggerSpec spec{};
            spec.struct_size = sizeof(AgentxxPluginTriggerSpec);
            spec.policy      = static_cast<int32_t>(propInt64(ctx, opt, "policy", 0));
            spec.debounce_ms = static_cast<int32_t>(propInt64(ctx, opt, "debounceMs", 0));
            spec.max_queue   = static_cast<int32_t>(propInt64(ctx, opt, "maxQueue", 0));
            spec.topic       = sv(topic);
            spec.channel_id  = propInt64(ctx, opt, "channelId", 0);
            spec.delivery    = sv(delivery);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->register_trigger(host, &spec, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = 0;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = 0;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_UNREGISTER_TRIGGER:
        case B_UNREGISTER_TIMER: {
            if (!iface.runtime || argc < 1) {
                return JS_FALSE;
            }
            int64_t id = 0;
            JS_ToInt64(ctx, &id, argv[0]);
            if (id <= 0) {
                return JS_FALSE;
            }
            const bool trigger = magic == B_UNREGISTER_TRIGGER;
            if (trigger ? (iface.runtime->unregister_trigger == nullptr)
                        : (iface.runtime->unregister_timer == nullptr)) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, id, trigger](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return trigger ? iface.runtime->unregister_trigger(host, id, cb, ud, err)
                                   : iface.runtime->unregister_timer(host, id, cb, ud, err);
                }
            );
        }

        case B_REGISTER_TIMER: {
            if (!iface.runtime || !iface.runtime->register_timer) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerTimer: options object required");
            }
            JSValueConst      opt    = argv[0];
            const std::string input  = propJson(ctx, opt, "input");
            auto              inSv   = agentxx::plugin::PluginStringView::from(
                input.data(),
                input.size()
            );
            AgentxxPluginTimerSpec spec{};
            spec.struct_size    = sizeof(AgentxxPluginTimerSpec);
            spec.policy         = static_cast<int32_t>(propInt64(ctx, opt, "policy", 2));
            spec.channel_id     = propInt64(ctx, opt, "channelId", 0);
            spec.first_delay_ms = propInt64(ctx, opt, "firstDelayMs", 0);
            spec.interval_ms    = propInt64(ctx, opt, "intervalMs", 0);
            spec.input_json     = inSv;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.runtime->register_timer(host, &spec, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = 0;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = 0;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_EMIT_EVENT: {
            if (!iface.runtime || !iface.runtime->emit_event || argc < 1) {
                return JS_FALSE;
            }
            const std::string topic   = jsToCppString(ctx, argv[0]);
            const std::string payload = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"};
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, topicSvText = std::string(topic), paySvText = std::string(payload)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                    auto paySv = agentxx::plugin::PluginStringView::from(paySvText.data(), paySvText.size());
                    return iface.runtime->emit_event(host, &topicSv, &paySv, cb, ud, err);
                }
            );
        }

        // ---- 广播声明 / 读当前值 / 结束流 ----
        // `publish` / `subscribe` 已有; 这里补上写入方需要的声明与收尾
        case B_DECLARE_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->declare_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string decl = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, declSvText = std::string(decl)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto declSv = agentxx::plugin::PluginStringView::from(declSvText.data(), declSvText.size());
                    return iface.broadcasts->declare_broadcast(host, &declSv, cb, ud, err);
                }
            );
        }

        case B_READ_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->read_broadcast || argc < 1) {
                return JS_NULL;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.broadcasts->read_broadcast(host, &idSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 没声明 / 没当前值 / 已结束 都返回 null (调用方不需要区分)
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<broadcast>");
                }
            );
        }

        case B_END_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->end_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string id    = jsToCppString(ctx, argv[0]);
            const std::string reason = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{};
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id), reaSvText = std::string(reason)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    auto reaSv = agentxx::plugin::PluginStringView::from(reaSvText.data(), reaSvText.size());
                    return iface.broadcasts->end_broadcast(host, &idSv, &reaSv, cb, ud, err);
                }
            );
        }

        // ---- 会话 share_store 写入 / 本插件资源 / 模型配置 ----
        case B_ADD_SHARE_STORE: {
            if (!iface.session || !iface.session->add_share_store || argc < 2) {
                return JS_NewInt64(ctx, -1);
            }
            const std::string sessionId = jsToCppString(ctx, argv[0]);
            const std::string content   = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                                             : valueToJsonString(ctx, argv[1]);
            // 命名空间缺省 = tool
            std::string ns = argc >= 3 ? jsToCppString(ctx, argv[2]) : "";
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx, sidSvText = std::string(sessionId), nsSvText = std::string(ns), conSvText = std::string(content)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto nsSv = agentxx::plugin::PluginStringView::from(nsSvText.data(), nsSvText.size());
                    auto conSv = agentxx::plugin::PluginStringView::from(conSvText.data(), conSvText.size());
                    return iface.session->add_share_store(
                        host,
                        pctx->scope(),
                        &sidSv,
                        &nsSv,
                        &conSv,
                        cb,
                        ud,
                        err
                    );
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    int64_t id = -1;
                    if (r.ok()) {
                        try {
                            id = std::stoll(std::string{r.text()});
                        } catch (...) {
                            id = -1;
                        }
                    }
                    return JS_NewInt64(c, id);
                }
            );
        }

        case B_GET_OWN_RESOURCES: {
            if (!iface.resources || !iface.resources->get_own_resources) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.resources->get_own_resources(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<resources>");
                }
            );
        }

        case B_GET_MODEL_CONFIG: {
            if (!iface.model || !iface.model->get_config) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, pctx](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.model->get_config(host, pctx->scope(), cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<model_config>");
                }
            );
        }

        // ---- 本插件信息 / 配置文件路径 / 路径权限三态查询 ----
        case B_GET_OWN_INFO: {
            if (!iface.plugins || !iface.plugins->get_own_info) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.plugins->get_own_info(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<own_info>");
                }
            );
        }

        case B_GET_CONFIG_PATH: {
            // 未配置时主程序给空串 (与 C++ 侧语义一致)
            if (!iface.config || !iface.config->get_plugin_config_path) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.config->get_plugin_config_path(host, cb, ud, err);
                }
            );
        }

        case B_CHECK_PATHS:
        case B_FILTER_PATHS: {
            // checkPaths(paths, scope, sessionId?) -> ["allow"|"deny"|"ask"]
            // filterPaths(...) -> 允许的子集 (null = 主程序没有权限中间件, 不过滤)
            // 只做只读判定: 不发起询问、不弹界面 (与 kit 的 filterPathPermissions 同语义)
            if (!iface.permission || !iface.permission->check_paths) {
                return JS_NULL;
            }
            if (argc < 1 || !JS_IsArray(argv[0])) {
                return JS_ThrowTypeError(
                    ctx,
                    "checkPaths: (paths, scope?, sessionId?) required"
                );
            }
            const std::vector<std::string> paths = jsStringArray(ctx, argv[0]);
            if (paths.empty()) {
                return JS_NewArray(ctx);
            }
            auto state         = std::make_shared<PathQueryState>();
            state->host        = host;
            state->engine      = engine;
            state->ctx         = ctx;
            state->iface       = iface.permission;
            state->pctx        = pctx;
            state->scope       = permissionScopeOf(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED);
            state->sessionId
                = argc >= 3 && JS_IsString(argv[2]) ? jsToCppString(ctx, argv[2])
                                                    : std::string{};
            state->paths     = std::make_shared<std::vector<std::string>>(paths);
            state->decisions = std::make_shared<std::vector<int32_t>>(
                paths.size(),
                AGENTXX_PLUGIN_PERMISSION_DECISION_ASK
            );
            state->filterMode = (magic == B_FILTER_PATHS);
            return runPathQueryStep(state, 0);
        }

        // ---- 能力表 (`agentxx.capabilities`): 登记脚本实现行 / 注销 / 自省 / 调用 ----
        // 实现放在 capability*Value (agent 与 client 两侧共用; client 侧登记的是进程级行)
        case B_PROVIDE_CAPABILITY:
            return capabilityProvideValue(
                ctx,
                pctx,
                iface.capabilities,
                argc,
                argv,
                false,
                "provideCapability"
            );

        case B_PROVIDE_POINT:
            return capabilityProvideValue(
                ctx,
                pctx,
                iface.capabilities,
                argc,
                argv,
                true,
                "providePoint"
            );

        case B_UNPROVIDE_CAPABILITY:
            return capabilityUnprovideValue(ctx, pctx, iface.capabilities, argc, argv);

        case B_LIST_CAPABILITIES:
            return capabilityListValue(ctx, pctx, iface.capabilities);

        case B_CAPABILITY_INFO:
            return capabilityInfoValue(ctx, pctx, iface.capabilities, argc, argv);

        case B_INVOKE_CAPABILITY:
            return capabilityInvokeValue(ctx, pctx, iface.capabilities, argc, argv);

        // ---- JSON 辅助 (`agentxx.json`): 转义 / 取顶层字符串字段 ----
        case B_JSON_ESCAPE:
            return jsonEscapeValue(ctx, pctx, iface.json, argc, argv);

        case B_JSON_GET_STRING:
            return jsonGetStringValue(ctx, pctx, iface.json, argc, argv);

        default:
            return JS_ThrowInternalError(ctx, "unknown bridge magic %d", magic);
    }
}

// =====================================================================
// 网络桥 (agent 与 client 两侧共用)
// =====================================================================

JSValue JsEngine::netBridgeCall(
    JSContext*              ctx,
    JsPluginCtx*            pctx,
    int                     magic,
    int                     argc,
    JSValueConst*           argv,
    const PluginxxNetIface* net
) {
    auto*               engine = pctx ? pctx->engine : nullptr;
    const PluginxxHost* host   = pctx ? pctx->host : nullptr;
    if (!engine || !host) {
        return JS_ThrowInternalError(ctx, "agentxx net bridge: plugin context invalid");
    }

    /// 提交一次网络调用 (异步操作约定的唯一入口)
    /// - 网络服务自有线程 (提交即返回), 入口不占主程序 io 线程
    /// - 返回 true = 已受理 (`cb` 非空时结果经 [onNetCallDone] 回到 JS 线程);
    ///   false = 未受理, 原因写进 `error`
    auto netCallOp = [&](const std::string&        op,
                         const std::string&        argsJson,
                         PluginxxOperatorCallback  cb,
                         void*                     cbUd,
                         int64_t*                  requestId,
                         std::string&              error) -> bool {
        if (!net || !net->call) {
            error = "主程序没有提供网络能力";
            return false;
        }
        auto           opSv   = agentxx::plugin::PluginStringView::from(op.data(), op.size());
        auto           argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
        PluginxxString err{nullptr, 0};
        auto*          handle = net->call(host, &opSv, &argsSv, requestId, cb, cbUd, &err);
        if (err.data) {
            error.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        return handle != nullptr;
    };

    /// 无结果动作 (ws.connect / ws.send / ws.close / http.respond): 提交完就返回
    /// - 返回 `{ok:true, requestId}` (已提交) 或 `{ok:false, error, message}` (未受理)
    /// - 业务结果靠广播事件 (`ws.open` / `ws.close` …), 不占住 JS 线程
    auto netSubmit = [&](const std::string& op, const std::string& argsJson) -> JSValue {
        std::string   error;
        int64_t       requestId = 0;
        const bool    accepted  = netCallOp(op, argsJson, nullptr, nullptr, &requestId, error);
        if (!accepted) {
            return netErrorObject(
                ctx,
                "failed",
                error.empty() ? std::string{"net: not accepted"} : error
            );
        }
        JSValue out = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, out, "ok", JS_TRUE);
        JS_SetPropertyStr(ctx, out, "requestId", JS_NewInt64(ctx, requestId));
        return out;
    };

    /// 要结果的网络调用 (Promise): 只受理, 结果经完成回调 settle
    /// - Promise 总是 resolve 成结果对象; 受理失败也是对象 (`ok:false`)
    auto netAsync = [&](const std::string& op, const std::string& argsJson) -> JSValue {
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) {
            return promise;
        }
        auto* bridge    = new JsNetBridge{};
        bridge->engine  = engine;
        bridge->ctx     = ctx;
        bridge->resolve = resolving[0];
        bridge->reject  = resolving[1];
        std::string   error;
        int64_t       requestId = 0;
        const bool    accepted  = netCallOp(
            op,
            argsJson,
            &JsEngine::onNetCallDone,
            bridge,
            &requestId,
            error
        );
        if (!accepted) {
            bool expected = false;
            if (bridge->settled.compare_exchange_strong(
                    expected,
                    true,
                    std::memory_order_acq_rel
                )) {
                bridge->engine->settleNetCall(
                    bridge,
                    PLUGINXX_OPERATOR_FAILED,
                    error.empty() ? fmt::format("net.{}: rejected", op) : std::move(error)
                );
            }
            return promise;
        }
        bridge->requestId.store(requestId, std::memory_order_release);
        return promise;
    };

    /// 网络参数 JSON: 第一个参数可以是 url 字符串或选项对象 (字段原样保留),
    /// 再叠加一个字符串字段 (文件名 / 不需要时传空)
    auto netArgs = [&](JSValueConst urlOrOptions,
                       const char*  extraKey,
                       const std::string& extraValue) -> std::string {
        utilxx_base::Json args = utilxx_base::Json::object();
        std::string       url;
        if (JS_IsString(urlOrOptions)) {
            url = jsToCppString(ctx, urlOrOptions);
        } else if (JS_IsObject(urlOrOptions) && !JS_IsFunction(ctx, urlOrOptions)) {
            try {
                auto doc = utilxx_base::Json::parse(valueToJsonString(ctx, urlOrOptions));
                if (doc.is_object()) {
                    args = std::move(doc);
                    url  = args.value("url", std::string{});
                }
            } catch (...) {
            }
        }
        if (!url.empty()) {
            args["url"] = url;
        }
        if (extraKey != nullptr && !extraValue.empty()) {
            args[extraKey] = extraValue;
        }
        return args.dump();
    };

    // 要结果的动作一律 Promise (不占住 JS 线程); 无结果动作提交即返回。
    // 注意: 同一引擎里的脚本共享一份网络资源 (归属是该插件实例), 连接 id 要自己带前缀。
    switch (magic) {
        case B_NET_CALL: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "netCall: op string required");
            }
            return netAsync(
                jsToCppString(ctx, argv[0]),
                argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{"{}"}
            );
        }

        case B_NET_FETCH:
        case B_NET_DOWNLOAD: {
            // netFetch(urlOrOptions) / netDownload(urlOrOptions, fileName?)
            // - 选项对象的字段原样交给网络侧 (`method` / `headers` / `timeoutMs` …)
            const char* op = magic == B_NET_DOWNLOAD ? pluginxx::net_op::httpDownload
                                                     : pluginxx::net_op::httpFetch;
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netFetch/netDownload: url required");
            }
            std::string fileName;
            if (argc >= 2 && JS_IsString(argv[1])) {
                fileName = jsToCppString(ctx, argv[1]);
            }
            return netAsync(op, netArgs(argv[0], "fileName", fileName));
        }

        case B_NET_WS_CONNECT: {
            // netWsConnect(urlOrOptions): 提交完即返回, 握手结果看 `ws.open` 事件
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netWsConnect: url required");
            }
            return netSubmit(pluginxx::net_op::wsConnect, netArgs(argv[0], nullptr, std::string{}));
        }

        case B_NET_WS_SEND: {
            if (argc < 2) {
                return JS_ThrowTypeError(ctx, "netWsSend: (id, text) required");
            }
            utilxx_base::Json args = utilxx_base::Json::object();
            args["id"]             = jsToCppString(ctx, argv[0]);
            args["text"]           = jsToCppString(ctx, argv[1]);
            return netSubmit(pluginxx::net_op::wsSend, args.dump());
        }

        case B_NET_WS_CLOSE: {
            if (argc < 1) {
                return JS_ThrowTypeError(ctx, "netWsClose: id required");
            }
            utilxx_base::Json args = utilxx_base::Json::object();
            args["id"]             = jsToCppString(ctx, argv[0]);
            int64_t closeCode      = 1000;
            if (argc >= 2 && JS_IsNumber(argv[1])) {
                JS_ToInt64(ctx, &closeCode, argv[1]);
            }
            args["code"] = closeCode;
            if (argc >= 3) {
                args["reason"] = jsToCppString(ctx, argv[2]);
            }
            return netSubmit(pluginxx::net_op::wsClose, args.dump());
        }

        case B_NET_HTTP_SERVE:
            // netHttpServe(options): 要拿到监听地址, 所以等结果
            return netAsync(
                pluginxx::net_op::httpServe,
                argc >= 1 ? argsJsonText(ctx, argv[0]) : std::string{"{}"}
            );

        case B_NET_HTTP_RESPOND:
            // netHttpRespond(options): 回字节到对端, 提交完就返回
            return netSubmit(
                pluginxx::net_op::httpRespond,
                argc >= 1 ? argsJsonText(ctx, argv[0]) : std::string{"{}"}
            );

        case B_NET_INFO:
            return netAsync(pluginxx::net_op::info, "{}");

        case B_NET_CANCEL: {
            int64_t requestId = 0;
            if (argc >= 1) {
                JS_ToInt64(ctx, &requestId, argv[0]);
            }
            if (!net || !net->cancel || requestId <= 0) {
                return netOutcomeToValue(ctx, PLUGINXX_RESULT_ERR_ARG, std::string{});
            }
            PluginxxString out{nullptr, 0};
            const int32_t  code = net->cancel(host, requestId, &out);
            std::string    json;
            if (out.data) {
                json.assign(out.data, static_cast<size_t>(out.size));
                agentxx::plugin::PluginString::free(host, &out);
            }
            return netOutcomeToValue(ctx, code, json);
        }

        default:
            return JS_ThrowInternalError(ctx, "unknown net bridge magic %d", magic);
    }
}

// =====================================================================
// client 侧桥实现 (脚本作为 client 插件运行)
// =====================================================================

JSValue JsEngine::clientBridgeCall(
    JSContext*    ctx,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JsPluginCtx*  pctx
) {
    auto*               engine = pctx->engine;
    const PluginxxHost* host   = pctx->host;
    if (!engine || !host || !host->vtable) {
        return JS_ThrowInternalError(ctx, "agentxx bridge: plugin context invalid");
    }
    // COM 风格接口表查询 (client 侧的通用表同样由主程序提供)
    const agentxx::plugin::ClientIfaces iface = agentxx::plugin::ClientIfaces::query(host);

    /// 标记"JS 线程正在调用主程序": client io 线程的同步渲染回调据此直接失败
    /// (两边互等: io 线程等 JS 线程, JS 线程等 io 线程处理它的表调用)
    struct HostCallGuard {
        std::atomic<int>& depth;

        explicit HostCallGuard(std::atomic<int>& d) :
            depth(d) {
            depth.fetch_add(1, std::memory_order_acq_rel);
        }

        ~HostCallGuard() {
            depth.fetch_sub(1, std::memory_order_acq_rel);
        }
    } hostCallGuard(engine->jsHostCallDepth_);

    /// 取对象里的文本字段 (非字符串时转成文本; 缺失/不可转给空串)
    auto strField = [&](JSValueConst obj, const char* key) -> std::string {
        if (!JS_IsObject(obj)) {
            return {};
        }
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        } else if (!JS_IsUndefined(v) && !JS_IsNull(v) && !JS_IsFunction(ctx, v)) {
            out = valueToJsonString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    };

    /// 取对象里的 JSON 字段: 字符串按原样 (已是 JSON 文本), 对象/数组序列化
    auto jsonField = [&](JSValueConst obj, const char* key) -> std::string {
        if (!JS_IsObject(obj)) {
            return {};
        }
        JSValue     v = JS_GetPropertyStr(ctx, obj, key);
        std::string out;
        if (JS_IsString(v)) {
            out = jsToCppString(ctx, v);
        } else if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            out = valueToJsonString(ctx, v);
        }
        JS_FreeValue(ctx, v);
        return out;
    };

    /// `{"名字": "广播 id"}` → id 数组文本 (框架的 `deps_json` 只收 id)
    auto depsJsonOfBroadcasts = [](const std::string& tableText) -> std::string {
        if (tableText.empty()) {
            return "[]";
        }
        try {
            const auto table = utilxx_base::Json::parse(tableText);
            if (!table.is_object()) {
                return "[]";
            }
            utilxx_base::Json ids = utilxx_base::Json::array();
            for (const auto& [name, id] : table.items()) {
                (void)name;
                if (id.is_string() && !id.get<std::string>().empty()) {
                    ids.push_back(id.get<std::string>());
                }
            }
            return ids.dump();
        } catch (...) {
            return "[]";
        }
    };

    /// 主程序堆字符串 → JS 值 (JSON 优先, 失败退回原文; 释放主程序字符串)
    auto takeHostJson = [&](PluginxxString& s, const char* tag) -> JSValue {
        if (!s.data) {
            return JS_NULL;
        }
        std::string text(s.data, static_cast<size_t>(s.size));
        agentxx::plugin::PluginString::free(host, &s);
        return jsonTextToValue(ctx, text, tag);
    };

    /// 主程序堆字符串 → JS 字符串 (释放主程序字符串)
    auto takeHostText = [&](PluginxxString& s) -> JSValue {
        if (!s.data) {
            return JS_NewString(ctx, "");
        }
        JSValue out = JS_NewStringLen(ctx, s.data, static_cast<size_t>(s.size));
        agentxx::plugin::PluginString::free(host, &s);
        return out;
    };

    switch (magic) {
        // ---- 能力行: 与 agent 侧同一套实现 (client 实例没有挂载作用域 → 进程级行) ----
        // 功能埋点 (providePoint) 是 agent 侧概念, client 侧不提供
        case B_PROVIDE_CAPABILITY:
            return JsEngine::capabilityProvideValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesIface>(
                    host,
                    PLUGINXX_IFACE_CAPABILITIES
                ),
                argc,
                argv,
                false,
                "provideCapability"
            );

        case B_UNPROVIDE_CAPABILITY:
            return JsEngine::capabilityUnprovideValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesIface>(
                    host,
                    PLUGINXX_IFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        case B_LIST_CAPABILITIES:
            return JsEngine::capabilityListValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesIface>(
                    host,
                    PLUGINXX_IFACE_CAPABILITIES
                )
            );

        case B_CAPABILITY_INFO:
            return JsEngine::capabilityInfoValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesIface>(
                    host,
                    PLUGINXX_IFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        case B_INVOKE_CAPABILITY:
            return JsEngine::capabilityInvokeValue(
                ctx,
                pctx,
                agentxx::plugin::queryInterface<PluginxxCapabilitiesIface>(
                    host,
                    PLUGINXX_IFACE_CAPABILITIES
                ),
                argc,
                argv
            );

        // ---- JSON 辅助 (`agentxx.json`): 两侧同一套实现 ----
        case B_JSON_ESCAPE:
            return JsEngine::jsonEscapeValue(ctx, pctx, iface.json, argc, argv);

        case B_JSON_GET_STRING:
            return JsEngine::jsonGetStringValue(ctx, pctx, iface.json, argc, argv);

        case B_LOG: {
            int level = 2;
            if (argc >= 1 && JS_IsNumber(argv[0])) {
                int32_t lv = 0;
                JS_ToInt32(ctx, &lv, argv[0]);
                level = lv;
            }
            std::string msg   = argc >= 2 ? jsToCppString(ctx, argv[1]) : "";
            auto        msgSv = agentxx::plugin::PluginStringView::from(msg.data(), msg.size());
            if (iface.log && iface.log->log) {
                iface.log->log(host, level, &msgSv);
            }
            return JS_UNDEFINED;
        }

        case B_CLIENT_GET_OWN_INFO: {
            if (!iface.self || !iface.self->get_own_info) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<own_info>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_own_info(host, cb, ud, err);
                }
            );
        }

        case B_GET_PLUGIN_ARGS: { // 与 agent 侧同名: client 侧走 self 表
            if (!iface.self || !iface.self->get_plugin_args) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<plugin_args>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_plugin_args(host, cb, ud, err);
                }
            );
        }

        case B_CLIENT_GET_CONFIG_PATH: {
            if (!iface.self || !iface.self->get_plugin_config_path) {
                return JS_NewString(ctx, "");
            }
            return tableTextPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_plugin_config_path(host, cb, ud, err);
                }
            );
        }

        case B_GET_LANGUAGE: {
            if (!iface.self || !iface.self->get_language) {
                return JS_NewString(ctx, "en");
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.self->get_language(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewString(c, "en");
                    }
                    return JS_NewStringLen(c, r.payload.data(), r.payload.size());
                }
            );
        }

        case B_SET_LANGUAGE: {
            if (!iface.self || !iface.self->set_language || argc < 1 || !JS_IsString(argv[0])) {
                return JS_FALSE;
            }
            std::string lang   = jsToCppString(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, langSvText = std::string(lang)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto langSv = agentxx::plugin::PluginStringView::from(langSvText.data(), langSvText.size());
                    return iface.self->set_language(host, &langSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_GET_STATE: {
            if (!iface.session || !iface.session->get_client_state) {
                return JS_NULL;
            }
            return tableJsonPromise(
                ctx,
                host,
                engine,
                "<client_state>",
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.session->get_client_state(host, cb, ud, err);
                }
            );
        }

        case B_CLIENT_SEND_INPUT: {
            if (!iface.session || !iface.session->send_user_input || argc < 2) {
                return JS_ThrowTypeError(ctx, "sendUserInput: (sessionId, text) required");
            }
            std::string sid  = jsToCppString(ctx, argv[0]);
            std::string text = jsToCppString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, sidSvText = std::string(sid), textSvText = std::string(text)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto sidSv = agentxx::plugin::PluginStringView::from(sidSvText.data(), sidSvText.size());
                    auto textSv = agentxx::plugin::PluginStringView::from(textSvText.data(), textSvText.size());
                    return iface.session->send_user_input(host, &sidSv, &textSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_REQUEST_CANCEL: {
            if (!iface.session || !iface.session->request_cancel) {
                return JS_UNDEFINED;
            }
            std::string sid   = argc >= 1 ? jsToCppString(ctx, argv[0]) : std::string{};
            auto        sidSv = agentxx::plugin::PluginStringView::from(sid.data(), sid.size());
            // 不关心结果: 只提交 (cb = NULL)
            iface.session->request_cancel(host, &sidSv, nullptr, nullptr, nullptr);
            return JS_UNDEFINED;
        }

        case B_CLIENT_SEND_PLUGIN_DATA: {
            if (!iface.wire || !iface.wire->send_plugin_data || argc < 2) {
                return JS_FALSE;
            }
            std::string topic = jsToCppString(ctx, argv[0]);
            std::string payload
                = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                       : valueToJsonString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, topicSvText = std::string(topic), paySvText = std::string(payload)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                    auto paySv = agentxx::plugin::PluginStringView::from(paySvText.data(), paySvText.size());
                    return iface.wire->send_plugin_data(host, &topicSv, &paySv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_SHOW_TOAST: {
            if (!iface.clientUi || !iface.clientUi->show_toast || argc < 1) {
                return JS_UNDEFINED;
            }
            std::string text  = jsToCppString(ctx, argv[0]);
            int32_t     level = 0;
            if (argc >= 2 && JS_IsNumber(argv[1])) {
                JS_ToInt32(ctx, &level, argv[1]);
            }
            auto textSv = agentxx::plugin::PluginStringView::from(text.data(), text.size());
            iface.clientUi->show_toast(host, &textSv, level, nullptr, nullptr, nullptr);
            return JS_UNDEFINED;
        }

        case B_CLIENT_UPDATE_TOOL_DECOR: {
            if (!iface.clientUi || !iface.clientUi->update_tool_decor || argc < 2) {
                return JS_FALSE;
            }
            std::string tcid  = jsToCppString(ctx, argv[0]);
            std::string decor
                = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                       : valueToJsonString(ctx, argv[1]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, tcidSvText = std::string(tcid), decorSvText = std::string(decor)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto tcidSv = agentxx::plugin::PluginStringView::from(tcidSvText.data(), tcidSvText.size());
                    auto decorSv = agentxx::plugin::PluginStringView::from(decorSvText.data(), decorSvText.size());
                    return iface.clientUi->update_tool_decor(host, &tcidSv, &decorSv, cb, ud, err);
                }
            );
        }

        case B_CLIENT_OPEN_OVERLAY: {
            if (!iface.clientUi || !iface.clientUi->open_overlay) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "openOverlay: spec object required");
            }
            const JSValueConst specObj = argv[0];
            // 类型: 取 `kind`（旧写法 `type` 仍能读）: 数字直接用; 字符串按名字
            // (`mermaid` / `text` / `diff` / `custom`)
            int32_t kind = AGENTXX_OVERLAY_TEXT;
            {
                JSValue tv = JS_GetPropertyStr(ctx, specObj, "kind");
                if (JS_IsUndefined(tv) || JS_IsNull(tv)) {
                    JS_FreeValue(ctx, tv);
                    tv = JS_GetPropertyStr(ctx, specObj, "type");
                }
                if (JS_IsNumber(tv)) {
                    JS_ToInt32(ctx, &kind, tv);
                } else if (JS_IsString(tv)) {
                    const std::string name = jsToCppString(ctx, tv);
                    if (name == "mermaid") {
                        kind = AGENTXX_OVERLAY_MERMAID;
                    } else if (name == "diff") {
                        kind = AGENTXX_OVERLAY_DIFF;
                    } else if (name == "custom") {
                        kind = AGENTXX_OVERLAY_CUSTOM;
                    } else {
                        kind = AGENTXX_OVERLAY_TEXT;
                    }
                }
                JS_FreeValue(ctx, tv);
            }
            std::string title      = strField(specObj, "title");
            std::string payload    = strField(specObj, "payload");
            std::string optionsJson  = jsonField(specObj, "options");
            AgentxxOverlaySpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(AgentxxOverlaySpec);
            spec.kind        = kind;
            spec.title       = agentxx::plugin::PluginStringView::from(title.data(), title.size());
            spec.payload = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            spec.options_json
                = agentxx::plugin::PluginStringView::from(optionsJson.data(), optionsJson.size());
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    return iface.clientUi->open_overlay(host, &spec, cb, ud, err);
                }
            );
        }

        case B_CLIENT_CLOSE_OVERLAY: {
            if (iface.clientUi && iface.clientUi->close_overlay) {
                iface.clientUi->close_overlay(host, nullptr, nullptr, nullptr);
            }
            return JS_UNDEFINED;
        }

        // ---- 声明式界面: 声明项 / 内容 / 插件自建插槽 ----
        // 与 C++ 插件用同一批表: 声明项只说"有这个位置", 画什么由内容给出。
        // 内容生成函数按 token 存在实例的 clientCallbacks 里, 由 contentGenerate 调用。
        case B_CLIENT_REGISTER_UI_ITEM: {
            if (!iface.ui || !iface.ui->register_entry) {
                return JS_FALSE; ///< 主程序不支持声明式界面: 附加能力, 忽略
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerUiItem: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  id      = strField(specObj, "id");
            const std::string  slot    = strField(specObj, "slot");
            if (id.empty() || slot.empty()) {
                return JS_ThrowTypeError(ctx, "registerUiItem: id and slot required");
            }
            std::string data = jsonField(specObj, "data");
            if (data.empty()) {
                data = "{}";
            }
            int32_t order = 0;
            {
                JSValue ov = JS_GetPropertyStr(ctx, specObj, "order");
                if (JS_IsNumber(ov)) {
                    JS_ToInt32(ctx, &order, ov);
                }
                JS_FreeValue(ctx, ov);
            }
            PluginxxUiEntrySpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiEntrySpec);
            spec.item_id     = agentxx::plugin::PluginStringView::from(id.data(), id.size());
            spec.type        = agentxx::plugin::PluginStringView::from(slot.data(), slot.size());
            spec.data_json   = agentxx::plugin::PluginStringView::from(data.data(), data.size());
            spec.order       = order;
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) { return iface.ui->register_entry(host, &spec, cb, ud, err); }
            );
        }

        case B_CLIENT_UNREGISTER_UI_ITEM: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterUiItem: id required");
            }
            const std::string id = jsToCppString(ctx, argv[0]);
            if (id.empty() || !iface.ui || !iface.ui->unregister_entry) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.ui->unregister_entry(host, &idSv, cb, ud, err); }
            );
        }

        case B_CLIENT_REGISTER_UI_CONTENT: {
            if (!iface.ui || !iface.ui->register_content) {
                return JS_FALSE;
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerUiContent: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  id      = strField(specObj, "id");
            const std::string  slot    = strField(specObj, "slot");
            if (id.empty() || slot.empty()) {
                return JS_ThrowTypeError(ctx, "registerUiContent: slot and id required");
            }
            JSValue gen = JS_GetPropertyStr(ctx, specObj, "generate");
            if (!JS_IsFunction(ctx, gen)) {
                JS_FreeValue(ctx, gen);
                return JS_ThrowTypeError(ctx, "registerUiContent: generate function required");
            }
            auto reg         = std::make_shared<JsContentReg>();
            reg->engine      = engine;
            reg->instanceKey = pctx->instanceKey;
            reg->slot        = slot;
            reg->id          = id;
            const int64_t token = ++pctx->nextCallbackToken;
            reg->fnToken.store(token, std::memory_order_release);
            // 接管 JS_GetPropertyStr 给出的引用 (不再 Dup / Free, 随实例释放)
            pctx->clientCallbacks[token] = gen;

            const std::string title  = strField(specObj, "title");
            const std::string depict = strField(specObj, "depict");
            // 生成时要读的广播 (`{"名字": "广播 id"}`)，框架只收 id 数组
            const std::string broadcastsJson = jsonField(specObj, "broadcasts");
            std::string       deps           = depsJsonOfBroadcasts(broadcastsJson);
            if (deps.empty()) {
                deps = "[]";
            }
            reg->broadcastsJson = broadcastsJson.empty() ? std::string{"{}"} : broadcastsJson;
            std::string routes = jsonField(specObj, "routes");
            int32_t     order  = 0;
            {
                JSValue ov = JS_GetPropertyStr(ctx, specObj, "order");
                if (JS_IsNumber(ov)) {
                    JS_ToInt32(ctx, &order, ov);
                }
                JS_FreeValue(ctx, ov);
            }
            PluginxxUiContentSpec spec{};
            spec.version     = 1;
            spec.struct_size = sizeof(PluginxxUiContentSpec);
            spec.id          = agentxx::plugin::PluginStringView::from(id.data(), id.size());
            spec.slot        = agentxx::plugin::PluginStringView::from(slot.data(), slot.size());
            spec.title       = agentxx::plugin::PluginStringView::from(title.data(), title.size());
            spec.depict      = agentxx::plugin::PluginStringView::from(depict.data(), depict.size());
            spec.routes_json = agentxx::plugin::PluginStringView::from(routes.data(), routes.size());
            spec.deps_json   = agentxx::plugin::PluginStringView::from(deps.data(), deps.size());
            spec.order       = order;
            spec.generate    = &JsEngine::contentGenerate;
            spec.user_data   = reg.get();
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) { return iface.ui->register_content(host, &spec, cb, ud, err); },
                [engine, iface, host, pctx, reg, slot, id](JSContext*, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 主程序拒绝 (参数非法 / 插槽不存在): 不留下无人用的脚本函数
                        dropContentCallbackOnJsThread(pctx, reg.get());
                        return JS_FALSE;
                    }
                    {
                        const std::string           key = slot + '\x1f' + id;
                        std::lock_guard<std::mutex> lk(engine->contentMtx_);
                        auto                        old = engine->contents_.find(key);
                        if (old != engine->contents_.end()) {
                            // 旧注册项不能就地释放: user_data 可能还有调用在用
                            old->second->dead.store(true, std::memory_order_release);
                            engine->retiredContents_.push_back(old->second);
                            engine->contents_.erase(old);
                        }
                        engine->contents_[key] = reg;
                    }
                    // 脚本先卸载时也要撤销 (主程序在插件实例卸载时同样会移除)
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.ui, host, instanceKey = pctx->instanceKey, slot, id]() {
                            engine->retireContentOnJsThread(instanceKey, slot, id);
                            if (ui && ui->unregister_content) {
                                auto idSv = agentxx::plugin::PluginStringView::from(
                                    id.data(),
                                    id.size()
                                );
                                ui->unregister_content(host, &idSv, nullptr, nullptr, nullptr);
                            }
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNREGISTER_UI_CONTENT: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterUiContent: id required");
            }
            const std::string id = jsToCppString(ctx, argv[0]);
            if (id.empty() || !iface.ui || !iface.ui->unregister_content) {
                return JS_FALSE;
            }
            engine->retireContentOnJsThread(pctx->instanceKey, std::string{}, id);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.ui->unregister_content(host, &idSv, cb, ud, err); }
            );
        }

        case B_CLIENT_PUSH_UI_CONTENT: {
            if (argc < 2 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "pushUiContent: id and content required");
            }
            if (!iface.ui || !iface.ui->push_content) {
                return JS_FALSE;
            }
            const std::string id      = jsToCppString(ctx, argv[0]);
            const std::string payload = contentPayloadText(ctx, argv[1]);
            if (id.empty() || payload.empty()) {
                return JS_FALSE;
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id), payloadSvText = std::string(payload)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    auto payloadSv = agentxx::plugin::PluginStringView::from(payloadSvText.data(), payloadSvText.size());
                    return iface.ui->push_content(host, &idSv, &payloadSv, cb, ud, err); }
            );
        }

        case B_CLIENT_UPDATE_UI_SLOT: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "updateUiSlot: slot required");
            }
            if (!iface.ui || !iface.ui->update_slot) {
                return JS_FALSE;
            }
            const std::string slot = jsToCppString(ctx, argv[0]);
            if (slot.empty()) {
                return JS_FALSE;
            }
            std::string ids = "[]";
            if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
                ids = JS_IsString(argv[1]) ? jsToCppString(ctx, argv[1])
                                           : valueToJsonString(ctx, argv[1]);
            }
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, slotSvText = std::string(slot), idsSvText = std::string(ids)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto slotSv = agentxx::plugin::PluginStringView::from(slotSvText.data(), slotSvText.size());
                    auto idsSv = agentxx::plugin::PluginStringView::from(idsSvText.data(), idsSvText.size());
                    return iface.ui->update_slot(host, &slotSv, &idsSv, cb, ud, err); }
            );
        }

        // ---- 斜杠命令 (execute 同步返回动作 JSON) ----
        case B_CLIENT_REGISTER_COMMAND: {
            if (!iface.clientUi || !iface.clientUi->register_command) {
                return JS_FALSE; ///< 主程序不支持命令: 附加能力, 忽略
            }
            if (argc < 1 || !JS_IsObject(argv[0])) {
                return JS_ThrowTypeError(ctx, "registerCommand: spec object required");
            }
            const JSValueConst specObj = argv[0];
            const std::string  name    = strField(specObj, "name");
            const std::string  desc    = strField(specObj, "description");
            JSValue            execFn  = JS_GetPropertyStr(ctx, specObj, "execute");
            if (name.empty() || !JS_IsFunction(ctx, execFn)) {
                JS_FreeValue(ctx, execFn);
                return JS_ThrowTypeError(ctx, "registerCommand: (name, execute) required");
            }
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, execFn);
            JS_FreeValue(ctx, execFn);
            if (!cb) {
                return JS_FALSE;
            }
            cb->label = name;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nameSvText = std::string(name), descSvText = std::string(desc), cb](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    auto descSv = agentxx::plugin::PluginStringView::from(descSvText.data(), descSvText.size());
                    return iface.clientUi->register_command(
                        host,
                        &nameSv,
                        &descSv,
                        &JsEngine::commandExecute,
                        cb,
                        doneCb,
                        doneUd,
                        err
                    );
                },
                [engine, iface, host, name, pctx, cb](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        // 名字冲突 / 参数非法: 回调不会再被调用, 当场释放登记
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_FALSE;
                    }
                    pctx->clientCbByKey[fmt::format("cmd:{}", name)] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.clientUi, host, name, pctx]() {
                            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                                pctx,
                                fmt::format("cmd:{}", name)
                            );
                            if (retired == nullptr || ui == nullptr
                                || ui->unregister_command == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [ui, host, nameSvText = std::string(name)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto nv = agentxx::plugin::PluginStringView::from(
                                        nameSvText.data(),
                                        nameSvText.size()
                                    );
                                    return ui->unregister_command(host, &nv, cb, ud, err);
                                }
                            );
                        }
                    );
                    (void)c;
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNREGISTER_COMMAND: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterCommand: name required");
            }
            const std::string name = jsToCppString(ctx, argv[0]);
            if (name.empty()) {
                return JS_FALSE;
            }
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("cmd:{}", name)
            );
            if (!iface.clientUi || !iface.clientUi->unregister_command) {
                return JS_FALSE;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nv = agentxx::plugin::PluginStringView::from(nvText.data(), nvText.size());
                    return iface.clientUi->unregister_command(host, &nv, cb, ud, err);
                },
                [engine, retired](JSContext*, const JsTableResult& r) -> JSValue {
                    if (r.startError.empty()) {
                        engine->releaseClientCallback(retired);
                    }
                    return r.ok() ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 按钮动作绑定 (fire-and-forget) ----
        case B_CLIENT_BIND_ACTION: {
            if (!iface.clientUi || !iface.clientUi->bind_action_handler) {
                return JS_FALSE;
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "bindAction: (targetId, handler) required");
            }
            const std::string target = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                            : std::string{};
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_FALSE;
            }
            cb->label  = target;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, tgtSvText = std::string(target), cb](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    auto tgtSv = agentxx::plugin::PluginStringView::from(tgtSvText.data(), tgtSvText.size());
                    return iface.clientUi->bind_action_handler(
                        host,
                        &tgtSv,
                        &JsEngine::uiActionFire,
                        cb,
                        doneCb,
                        doneUd,
                        err
                    );
                },
                [engine, iface, host, target, pctx, cb](JSContext*, const JsTableResult& r)
                    -> JSValue {
                    if (!r.ok()) {
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_FALSE;
                    }
                    const std::string key = fmt::format("act:{}", target);
                    if (auto old = pctx->clientCbByKey.find(key);
                        old != pctx->clientCbByKey.end()) {
                        // 新绑定已在主程序生效: 旧处理器的早先派发都已跑完
                        engine->dropClientCallbackOnJsThread(pctx, old->second);
                        engine->releaseClientCallback(old->second);
                    }
                    pctx->clientCbByKey[key] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, ui = iface.clientUi, host, target, pctx]() {
                            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                                pctx,
                                fmt::format("act:{}", target)
                            );
                            if (retired == nullptr || ui == nullptr
                                || ui->unbind_action_handler == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [ui, host, tvText = std::string(target)](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    auto tv = agentxx::plugin::PluginStringView::from(
                                        tvText.data(),
                                        tvText.size()
                                    );
                                    return ui->unbind_action_handler(host, &tv, cb, ud, err);
                                }
                            );
                        }
                    );
                    return JS_TRUE;
                }
            );
        }

        case B_CLIENT_UNBIND_ACTION: {
            if (argc < 1 || !JS_IsString(argv[0])) {
                return JS_ThrowTypeError(ctx, "unbindAction: targetId required");
            }
            const std::string target = jsToCppString(ctx, argv[0]);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("act:{}", target)
            );
            if (!iface.clientUi || !iface.clientUi->unbind_action_handler) {
                return JS_FALSE;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, tvText = std::string(target)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto tv = agentxx::plugin::PluginStringView::from(tvText.data(), tvText.size());
                    return iface.clientUi->unbind_action_handler(host, &tv, cb, ud, err);
                },
                [engine, retired](JSContext*, const JsTableResult& r) -> JSValue {
                    if (r.startError.empty()) {
                        engine->releaseClientCallback(retired);
                    }
                    return r.ok() ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 定时器 (主程序驱动) ----
        case B_CLIENT_SET_TIMER: {
            if (!iface.timer || !iface.timer->set_timer) {
                return JS_NewInt64(ctx, 0); ///< 主程序不支持定时器 / 动画关闭
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "setClientTimer: (spec, fn) required");
            }
            const JSValueConst specObj  = argc >= 1 && JS_IsObject(argv[0]) ? argv[0] : JS_UNDEFINED;
            const int32_t      interval = [&]() {
                JSValue v   = JS_GetPropertyStr(ctx, specObj, "intervalMs");
                int32_t out = 100;
                if (JS_IsNumber(v)) {
                    JS_ToInt32(ctx, &out, v);
                }
                JS_FreeValue(ctx, v);
                return out;
            }();
            const int32_t repeat = [&]() {
                JSValue v   = JS_GetPropertyStr(ctx, specObj, "repeat");
                int32_t out = 0;
                if (JS_IsNumber(v)) {
                    JS_ToInt32(ctx, &out, v);
                }
                JS_FreeValue(ctx, v);
                return out;
            }();
            const std::string ownerId = strField(specObj, "ownerId");
            const bool        pauseWhenHidden = [&]() {
                JSValue v = JS_GetPropertyStr(ctx, specObj, "pauseWhenHidden");
                const bool out = JS_ToBool(ctx, v) == 1;
                JS_FreeValue(ctx, v);
                return out;
            }();
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_NewInt64(ctx, 0);
            }
            auto ownerSv = agentxx::plugin::PluginStringView::from(ownerId.data(), ownerId.size());
            AgentxxTimerSpec spec{};
            spec.struct_size      = sizeof(AgentxxTimerSpec);
            spec.version          = 1;
            spec.interval_ms      = interval;
            spec.repeat           = repeat;
            spec.pause_when_hidden = pauseWhenHidden ? 1 : 0;
            spec.owner_id         = ownerSv;
            spec.on_timer         = &JsEngine::timerFire;
            spec.user_data        = cb;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    return iface.timer->set_timer(host, &spec, doneCb, doneUd, err);
                },
                [engine, iface, host, pctx, cb, ownerId](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    auto* handle
                        = r.ok() ? agentxx::plugin::clientHandleFromText<AgentxxTimer>(r.text())
                                 : nullptr;
                    if (handle == nullptr) {
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_NewInt64(c, 0);
                    }
                    const int64_t token = ++pctx->nextCallbackToken;
                    cb->label           = fmt::format("timer:{}", token);
                    pctx->clientHandles[token] = JsPluginCtx::ClientHandle{
                        static_cast<int32_t>(ClientHandleKind::Timer),
                        handle,
                        ownerId
                    };
                    pctx->clientCbByKey[cb->label] = cb;
                    pctx->rollbackActions.push_back(
                        [engine, tm = iface.timer, host, pctx, token, key = cb->label]() {
                            auto live = pctx->clientHandles.find(token);
                            if (live == pctx->clientHandles.end()) {
                                return; ///< 脚本已取消: 回调也随取消释放了
                            }
                            auto* handle = static_cast<AgentxxTimer*>(live->second.handle);
                            pctx->clientHandles.erase(live);
                            JsClientCallback* retired
                                = engine->retireClientCallbackByKeyOnJsThread(pctx, key);
                            if (retired == nullptr || tm == nullptr
                                || tm->cancel_timer == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [tm, host, handle](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    return tm->cancel_timer(
                                        host,
                                        static_cast<AgentxxTimer*>(handle),
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_CLIENT_CANCEL_TIMER: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "cancelClientTimer: handle required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientHandles.find(token);
            if (it == pctx->clientHandles.end()
                || it->second.kind != static_cast<int32_t>(ClientHandleKind::Timer)) {
                return JS_FALSE;
            }
            void* handle = it->second.handle;
            pctx->clientHandles.erase(it);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("timer:{}", token)
            );
            if (iface.timer && iface.timer->cancel_timer) {
                engine->releaseClientCallbackAfterCall(
                    engine,
                    host,
                    retired,
                    [iface, host, handle](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        return iface.timer->cancel_timer(
                            host,
                            static_cast<AgentxxTimer*>(handle),
                            cb,
                            ud,
                            err
                        );
                    }
                );
            }
            return JS_TRUE;
        }

        case B_CLIENT_IS_REGION_VISIBLE: {
            if (!iface.timer || !iface.timer->is_visible) {
                return JS_FALSE;
            }
            const std::string ownerId = JS_IsString(argv[0]) ? jsToCppString(ctx, argv[0])
                                                              : std::string{};
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, ownerSvText = std::string(ownerId)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto ownerSv = agentxx::plugin::PluginStringView::from(ownerSvText.data(), ownerSvText.size());
                    return iface.timer->is_visible(host, &ownerSv, cb, ud, err);
                },
                [](JSContext*, const JsTableResult& r) -> JSValue {
                    if (!r.ok()) {
                        return JS_FALSE;
                    }
                    // 正文是 `1`/`0` 文本
                    const auto text = r.text();
                    const bool visible = !text.empty() && text != "0" && text != "false";
                    return visible ? JS_TRUE : JS_FALSE;
                }
            );
        }

        // ---- 全局快捷键 ----
        case B_CLIENT_REGISTER_KEYBIND: {
            if (!iface.keybind || !iface.keybind->register_keybind) {
                return JS_NewInt64(ctx, 0);
            }
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "registerKeybind: (spec, fn) required");
            }
            const JSValueConst specObj = argc >= 1 && JS_IsObject(argv[0]) ? argv[0] : JS_UNDEFINED;
            const std::string  keys    = strField(specObj, "keys");
            const std::string  desc    = strField(specObj, "description");
            if (keys.empty()) {
                return JS_NewInt64(ctx, 0);
            }
            JsClientCallback* cb = engine->newClientCallbackOnJsThread(pctx, argv[1]);
            if (!cb) {
                return JS_NewInt64(ctx, 0);
            }
            cb->label    = keys;
            auto keysSv  = agentxx::plugin::PluginStringView::from(keys.data(), keys.size());
            auto descSv  = agentxx::plugin::PluginStringView::from(desc.data(), desc.size());
            AgentxxKeybindSpec spec{};
            spec.struct_size = sizeof(AgentxxKeybindSpec);
            spec.version     = 1;
            spec.keys        = keysSv;
            spec.description = descSv;
            spec.on_keybind  = &JsEngine::keybindFire;
            spec.user_data   = cb;
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, spec](
                    PluginxxOperatorCallback doneCb,
                    void*                     doneUd,
                    PluginxxString*           err
                ) {
                    return iface.keybind->register_keybind(host, &spec, doneCb, doneUd, err);
                },
                [engine, iface, host, pctx, cb, keys](JSContext* c, const JsTableResult& r)
                    -> JSValue {
                    auto* handle
                        = r.ok() ? agentxx::plugin::clientHandleFromText<AgentxxKeybind>(r.text())
                                 : nullptr;
                    if (handle == nullptr) {
                        // 键位非法 / 已被占用 / 数量超限
                        engine->dropClientCallbackOnJsThread(pctx, cb);
                        engine->releaseClientCallback(cb);
                        return JS_NewInt64(c, 0);
                    }
                    const int64_t token = ++pctx->nextCallbackToken;
                    pctx->clientHandles[token] = JsPluginCtx::ClientHandle{
                        static_cast<int32_t>(ClientHandleKind::Keybind),
                        handle,
                        keys
                    };
                    pctx->clientCbByKey[fmt::format("keybind:{}", token)] = cb;
                    pctx->rollbackActions.push_back(
                        [engine,
                         kb = iface.keybind,
                         host,
                         pctx,
                         token,
                         key = fmt::format("keybind:{}", token)]() {
                            auto live = pctx->clientHandles.find(token);
                            if (live == pctx->clientHandles.end()) {
                                return; ///< 脚本已注销: 回调也随注销释放了
                            }
                            auto* handle = static_cast<AgentxxKeybind*>(live->second.handle);
                            pctx->clientHandles.erase(live);
                            JsClientCallback* retired
                                = engine->retireClientCallbackByKeyOnJsThread(pctx, key);
                            if (retired == nullptr || kb == nullptr
                                || kb->unregister_keybind == nullptr) {
                                return;
                            }
                            engine->releaseClientCallbackAfterCall(
                                engine,
                                host,
                                retired,
                                [kb, host, handle](
                                    PluginxxOperatorCallback cb,
                                    void*                     ud,
                                    PluginxxString*           err
                                ) {
                                    return kb->unregister_keybind(
                                        host,
                                        static_cast<AgentxxKeybind*>(handle),
                                        cb,
                                        ud,
                                        err
                                    );
                                }
                            );
                        }
                    );
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_CLIENT_UNREGISTER_KEYBIND: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unregisterKeybind: handle required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientHandles.find(token);
            if (it == pctx->clientHandles.end()
                || it->second.kind != static_cast<int32_t>(ClientHandleKind::Keybind)) {
                return JS_FALSE;
            }
            void* handle = it->second.handle;
            pctx->clientHandles.erase(it);
            JsClientCallback* retired = engine->retireClientCallbackByKeyOnJsThread(
                pctx,
                fmt::format("keybind:{}", token)
            );
            if (iface.keybind && iface.keybind->unregister_keybind) {
                engine->releaseClientCallbackAfterCall(
                    engine,
                    host,
                    retired,
                    [iface, host, handle](
                        PluginxxOperatorCallback cb,
                        void*                     ud,
                        PluginxxString*           err
                    ) {
                        return iface.keybind->unregister_keybind(
                            host,
                            static_cast<AgentxxKeybind*>(handle),
                            cb,
                            ud,
                            err
                        );
                    }
                );
            }
            return JS_TRUE;
        }

        case B_CLIENT_LIST_KEYBINDS: {
            if (!iface.keybind || !iface.keybind->list_keybinds) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.keybind->list_keybinds(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewArray(c);
                    }
                    JSValue out = JS_ParseJSON(c, r.payload.data(), r.payload.size(), "<keybinds>");
                    if (JS_IsException(out)) {
                        JS_FreeValue(c, out);
                        return JS_NewArray(c);
                    }
                    return out;
                }
            );
        }

        // ---- 网络 (`agentxx.net`: client 插件与 agent 插件同一张表) ----
        // 要结果的动作返回 Promise, 无结果动作提交即返回 (表入口本身是异步操作约定)。
        // 网络服务自有线程, 不经 client io 线程 —— 同步回调里调也不会与界面互等。
        case B_NET_CALL:
        case B_NET_CANCEL:
        case B_NET_FETCH:
        case B_NET_DOWNLOAD:
        case B_NET_WS_CONNECT:
        case B_NET_WS_SEND:
        case B_NET_WS_CLOSE:
        case B_NET_HTTP_SERVE:
        case B_NET_HTTP_RESPOND:
        case B_NET_INFO:
            return netBridgeCall(ctx, pctx, magic, argc, argv, iface.net);

        // ---- 其余通用表 (与 agent 侧同名同义, 只是数据来自客户端) ----
        case B_GET_CONFIG: {
            // 本插件的配置段 (yaml `plugin.list` 条目 config + args 的内容)
            if (!iface.config || !iface.config->get_config) {
                return JS_NULL;
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.config->get_config(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<config>");
                }
            );
        }

        case B_LIST_PLUGINS: {
            // 本主程序已加载的插件清单 (两侧各自的清单)
            if (!iface.plugins || !iface.plugins->list_plugins) {
                return JS_NewArray(ctx);
            }
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                    return iface.plugins->list_plugins(host, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NewArray(c);
                    }
                    return jsonTextToValue(c, r.payload, "<plugins>");
                }
            );
        }

        case B_GET_PLUGIN: {
            if (!iface.plugins || !iface.plugins->get_plugin || argc < 1
                || !JS_IsString(argv[0])) {
                return JS_NULL;
            }
            const std::string name = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, nameSvText = std::string(name)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto nameSv = agentxx::plugin::PluginStringView::from(nameSvText.data(), nameSvText.size());
                    return iface.plugins->get_plugin(host, &nameSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<plugin>");
                }
            );
        }

        case B_DECLARE_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->declare_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string decl   = argsJsonText(ctx, argv[0]);
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, declSvText = std::string(decl)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto declSv = agentxx::plugin::PluginStringView::from(declSvText.data(), declSvText.size());
                    return iface.broadcasts->declare_broadcast(host, &declSv, cb, ud, err);
                }
            );
        }

        case B_READ_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->read_broadcast || argc < 1) {
                return JS_NULL;
            }
            const std::string id   = jsToCppString(ctx, argv[0]);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    return iface.broadcasts->read_broadcast(host, &idSv, cb, ud, err);
                },
                [](JSContext* c, const JsTableResult& r) -> JSValue {
                    // 没声明 / 没当前值 / 已结束 都返回 null
                    if (!r.ok() || r.payload.empty()) {
                        return JS_NULL;
                    }
                    return jsonTextToValue(c, r.payload, "<broadcast>");
                }
            );
        }

        case B_END_BROADCAST: {
            if (!iface.broadcasts || !iface.broadcasts->end_broadcast || argc < 1) {
                return JS_FALSE;
            }
            const std::string id     = jsToCppString(ctx, argv[0]);
            const std::string reason = argc >= 2 ? argsJsonText(ctx, argv[1]) : std::string{};
            return tableOkPromise(
                ctx,
                host,
                engine,
                [iface, host, idSvText = std::string(id), reaSvText = std::string(reason)](
                    PluginxxOperatorCallback cb,
                    void*                     ud,
                    PluginxxString*           err
                ) {
                    auto idSv = agentxx::plugin::PluginStringView::from(idSvText.data(), idSvText.size());
                    auto reaSv = agentxx::plugin::PluginStringView::from(reaSvText.data(), reaSvText.size());
                    return iface.broadcasts->end_broadcast(host, &idSv, &reaSv, cb, ud, err);
                }
            );
        }

        case B_SUBSCRIBE: {
            if (!iface.broadcasts || !iface.broadcasts->subscribe_broadcast || argc < 2
                || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) {
                return JS_ThrowTypeError(ctx, "subscribe: (topic, handler, options?) required");
            }
            const std::string topic = jsToCppString(ctx, argv[0]);
            // 可选第三参 {intervalMs, mode, onEnd}: 与 agent 侧同一套语义
            JSValue     onEnd = JS_UNDEFINED;
            std::string optionsJson;
            if (argc >= 3 && JS_IsObject(argv[2])) {
                optionsJson      = subscribeOptionsJsonOf(ctx, argv[2]);
                JSValue onEndVal = JS_GetPropertyStr(ctx, argv[2], "onEnd");
                if (JS_IsFunction(ctx, onEndVal)) {
                    onEnd = onEndVal; ///< 接管引用, 分支结束时 Free
                } else {
                    JS_FreeValue(ctx, onEndVal);
                }
            }
            auto binding    = std::make_unique<JsHookBinding>();
            binding->engine = engine;
            binding->instanceKey = pctx->instanceKey;
            binding->topic  = topic;
            const bool hasOptions = !optionsJson.empty();
            // client 侧没有 agent 作用域: 传 nullptr = 订阅主程序总线
            // 绑定对象先入表: 它的地址已交给主程序 (user_data), 必须活到实例销毁
            JsHookBinding* rawBinding = binding.get();
            pctx->hookBindings.push_back(std::move(binding));
            const bool  wantEnd = JS_IsFunction(ctx, onEnd);
            JSValue     fnKeep  = JS_DupValue(ctx, argv[1]);
            JSValue     endKeep = wantEnd ? JS_DupValue(ctx, onEnd) : JS_UNDEFINED;
            JS_FreeValue(ctx, onEnd);
            return tableOpPromise(
                ctx,
                host,
                engine,
                [iface, host, topicSvText = std::string(topic), optSvText = std::string(optionsJson), hasOptions, rawBinding, wantEnd](
                    PluginxxOperatorCallback cb,
                    void*                     opUd,
                    PluginxxString*           err
                ) {
                    auto topicSv = agentxx::plugin::PluginStringView::from(topicSvText.data(), topicSvText.size());
                    auto optSv = agentxx::plugin::PluginStringView::from(optSvText.data(), optSvText.size());
                    const PluginxxStringView* optPtr = hasOptions ? &optSv : nullptr;
                    if (wantEnd && iface.broadcasts->subscribe_broadcast_ex) {
                        return iface.broadcasts->subscribe_broadcast_ex(
                            host,
                            nullptr,
                            &topicSv,
                            &JsEngine::eventFire,
                            &JsEngine::eventEndFire,
                            rawBinding,
                            optPtr,
                            cb,
                            opUd,
                            err
                        );
                    }
                    return iface.broadcasts->subscribe_broadcast(
                        host,
                        nullptr,
                        &topicSv,
                        &JsEngine::eventFire,
                        rawBinding,
                        optPtr,
                        cb,
                        opUd,
                        err
                    );
                },
                [host, iface, pctx, topic, fnKeep, endKeep, wantEnd, rawBinding](
                    JSContext*           c,
                    const JsTableResult& r
                ) -> JSValue {
                    auto* sub = r.ok() ? pluginxx::pluginxxSubscriptionFromText(r.text()) : nullptr;
                    if (sub == nullptr) {
                        JS_FreeValue(c, fnKeep);
                        if (wantEnd) {
                            JS_FreeValue(c, endKeep);
                        }
                        return JS_NewInt32(c, -1);
                    }
                    const int64_t token = ++pctx->nextCallbackToken;
                    // 处理器同时进实例订阅表: 派发 (`doEventFire`) 按它找回调
                    // (appendSubEntry 内部会 Dup, 这里放掉自己的两份引用)
                    const int64_t entryIdx = appendSubEntry(c, pctx, topic, fnKeep, endKeep);
                    JS_FreeValue(c, fnKeep);
                    if (wantEnd) {
                        JS_FreeValue(c, endKeep);
                    }
                    rawBinding->token      = entryIdx;
                    pctx->clientSubs[token] = JsPluginCtx::ClientSub{sub, entryIdx};
                    pctx->rollbackActions.push_back([host, bc = iface.broadcasts, sub]() {
                        agentxx::plugin::unsubscribePluginBroadcastNoWait(host, bc, sub);
                    });
                    return JS_NewInt64(c, token);
                }
            );
        }

        case B_UNSUBSCRIBE: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "unsubscribe: token required");
            }
            int64_t token = 0;
            JS_ToInt64(ctx, &token, argv[0]);
            auto it = pctx->clientSubs.find(token);
            if (it != pctx->clientSubs.end()) {
                if (it->second.sub != nullptr) {
                    agentxx::plugin::unsubscribePluginBroadcastNoWait(
                        host,
                        iface.broadcasts,
                        it->second.sub
                    );
                }
                // 订阅表里的处理器一并置空 (JSValue 只在 JS 线程释放)
                if (it->second.entry >= 0) {
                    JS_SetPropertyUint32(
                        ctx,
                        pctx->agents,
                        static_cast<uint32_t>(it->second.entry),
                        JS_UNDEFINED
                    );
                }
                pctx->clientSubs.erase(it);
            }
            return JS_UNDEFINED;
        }

        case B_PUBLISH: {
            std::string topic = argc >= 1 ? jsToCppString(ctx, argv[0]) : std::string{};
            std::string payload = "{}";
            if (argc >= 2) {
                if (JS_IsString(argv[1])) {
                    payload = jsToCppString(ctx, argv[1]);
                } else if (JS_IsObject(argv[1])) {
                    const std::string text = valueToJsonString(ctx, argv[1]);
                    if (!text.empty()) {
                        payload = text;
                    }
                }
            }
            auto topicSv = agentxx::plugin::PluginStringView::from(topic.data(), topic.size());
            auto paySv = agentxx::plugin::PluginStringView::from(payload.data(), payload.size());
            agentxx::plugin::publishPluginBroadcastNoWait(host, iface.broadcasts, topicSv, paySv);
            return JS_UNDEFINED;
        }

        case B_SET_TIMEOUT: {
            if (argc < 2 || !JS_IsFunction(ctx, argv[0])) {
                return JS_ThrowTypeError(ctx, "setTimeout: (fn, ms) required");
            }
            double ms = 0;
            JS_ToFloat64(ctx, &ms, argv[1]);
            auto              id = ++engine->timerSeq_;
            JsEngine::JsTimer t;
            t.due = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(static_cast<int64_t>(ms < 0 ? 0 : ms));
            t.instanceKey       = pctx->instanceKey;
            t.owner             = pctx->self;
            t.fn                = JS_DupValue(ctx, argv[0]);
            engine->timers_[id] = std::move(t);
            ++engine->timerEpoch_; // 定时器集合变化: 唤醒等待中的 JS 线程重算
            engine->cv_.notify_all();
            return JS_NewInt32(ctx, static_cast<int32_t>(id));
        }

        case B_CLEAR_TIMEOUT: {
            if (argc < 1 || !JS_IsNumber(argv[0])) {
                return JS_ThrowTypeError(ctx, "clearTimeout: id required");
            }
            int32_t id = 0;
            JS_ToInt32(ctx, &id, argv[0]);
            auto it = engine->timers_.find(static_cast<uint64_t>(id));
            if (it != engine->timers_.end()) {
                ++engine->timerEpoch_;
                JS_FreeValue(ctx, it->second.fn);
                engine->timers_.erase(it);
            }
            return JS_UNDEFINED;
        }

        default:
            return JS_ThrowInternalError(
                ctx,
                "bridge method not available on client side (magic %d)",
                magic
            );
    }
}

// =====================================================================
// client 侧工具特化渲染: io 线程 → JS 线程 (结果经完成通知交回)
// =====================================================================

namespace {

/// 完成通知里的快照: 渲染回调与命令 execute 共用一套 "值 → 正文" 规则
std::unique_ptr<JsReply> takeReply(const PluginxxOperatorNotify* notify) {
    if (!notify || !notify->done) {
        return nullptr;
    }
    auto reply      = std::make_unique<JsReply>();
    reply->notify   = *notify;
    return reply;
}

} // namespace

void PLUGINXX_CALL JsEngine::contentGenerate(
    const PluginxxHost*           host,
    const PluginxxStringView*     ctx_json,
    void*                         user_data,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)host;
    if (user_data == nullptr || notify == nullptr) {
        agentxx::plugin::PluginString::set(
            host,
            error_out,
            "content generate needs input and notify"
        );
        return;
    }
    auto* reg    = static_cast<JsContentReg*>(user_data);
    auto* engine = reg->engine;
    if (!engine || reg->dead.load(std::memory_order_acquire)
        || reg->fnToken.load(std::memory_order_acquire) == 0) {
        agentxx::plugin::PluginString::set(
            host,
            error_out,
            "content registration is gone"
        );
        return;
    }
    auto reply = takeReply(notify);
    if (!reply) {
        return;
    }
    reply->content = true;
    try {
        auto call     = std::make_unique<JsContentCall>();
        call->slot    = reg->slot;
        call->id      = reg->id;
        call->ctxJson = (ctx_json != nullptr && ctx_json->data != nullptr)
                            ? std::string{ctx_json->data, static_cast<size_t>(ctx_json->size)}
                            : std::string{"{}"};
        JsReply* raw  = reply.release();
        if (!engine->postContentCall(reg, std::move(call), raw)) {
            // 引擎已停止: 按"本次没有内容"收尾
            failReply(raw, "js engine stopped");
        }
        return;
    } catch (...) {
        failReply(reply.release(), "content generate failed");
    }
}

bool JsEngine::postContentCall(
    JsContentReg*                  reg,
    std::unique_ptr<JsContentCall> call,
    JsReply*                       reply
) {
    if (!reg || !call || !reply) {
        return false;
    }
    // 任务自己持有输入与凭据 (堆上), 不引用调用方栈
    auto* raw = call.release();
    return post([this, reg, raw, reply]() {
        std::unique_ptr<JsContentCall> own(raw);
        runContentCallOnJsThread(reg, raw, reply);
    });
}

void JsEngine::runContentCallOnJsThread(
    JsContentReg*  reg,
    JsContentCall* call,
    JsReply*       reply
) noexcept {
    if (!reg || !call || !reply) {
        failReply(reply, "bad content call");
        return;
    }
    try {
        JSContext* ctx     = nullptr;
        JSValue    ret     = JS_UNDEFINED;
        const auto outcome = invokeClientCallbackOnJsThread(
            reg->instanceKey,
            reg->fnToken.load(std::memory_order_acquire),
            reg->dead.load(std::memory_order_acquire),
            "ui content generate",
            mapContentCtxJson(reg->broadcastsJson, call->ctxJson),
            "<ui_content_ctx>",
            &ctx,
            &ret
        );
        if (outcome == ClientCallbackOutcome::Ok) {
            finishJsReply(ctx, reply, ret);
            return;
        }
        const char* reason = outcome == ClientCallbackOutcome::Threw
                                 ? "threw"
                                 : (outcome == ClientCallbackOutcome::Retired ? "retired" : "gone");
        failReply(reply, fmt::format("ui content generate {}", reason));
    } catch (...) {
        failReply(reply, "ui content generate failed");
    }
}

// =====================================================================
// 完成通知: 值 → 正文, 以及 Promise 的后续交回
// =====================================================================

std::string JsEngine::replyText(JSContext* ctx, const JsReply& reply, JSValueConst value) {
    if (JS_IsNull(value) || JS_IsUndefined(value)) {
        return {};
    }
    if (reply.content) {
        // 内容约定: `{"json": <界面文档>}` (字符串 / 对象 / 数组都接受)
        return contentPayloadText(ctx, value);
    }
    if (JS_IsString(value)) {
        return jsToCppString(ctx, value);
    }
    if (reply.collapsed) {
        // 折叠内容只要一行文本: 对象允许用 {text: "..."} 形态 (方便顺带返回其它字段)
        if (JS_IsObject(value) && !JS_IsFunction(ctx, value)) {
            JSValue tv = JS_GetPropertyStr(ctx, value, "text");
            if (JS_IsString(tv)) {
                std::string text = jsToCppString(ctx, tv);
                JS_FreeValue(ctx, tv);
                return text;
            }
            JS_FreeValue(ctx, tv);
        }
        return {}; ///< 数组/数字/其它形态: 按"没有自定义内容"处理
    }
    // 展开内容 / 命令动作: 数组与对象都序列化成 JSON 文本
    return valueToJsonString(ctx, value);
}

void JsEngine::deliverReply(JsReply* reply, const std::string& text) {
    if (!reply) {
        return;
    }
    const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
    if (reply->notify.done) {
        reply->notify.done(reply->notify.host_ud, PLUGINXX_OPERATOR_OK, &view);
    }
    delete reply;
}

void JsEngine::failReply(JsReply* reply, std::string_view reason) {
    if (!reply) {
        return;
    }
    XX_LOGD("js reply failed: {}", reason);
    const PluginxxStringView view{reason.data(), static_cast<uint64_t>(reason.size())};
    if (reply->notify.done) {
        reply->notify.done(reply->notify.host_ud, PLUGINXX_OPERATOR_FAILED, &view);
    }
    delete reply;
}

int64_t JsEngine::retainReply(JsReply* reply, std::string_view instanceKey) {
    if (reply == nullptr) {
        return 0;
    }
    const int64_t token = nextReplyToken_++;
    pendingReplies_.emplace(token, PendingReply{reply, std::string{instanceKey}});
    return token;
}

JsReply* JsEngine::takePendingReply(int64_t token) {
    auto it = pendingReplies_.find(token);
    if (it == pendingReplies_.end()) {
        return nullptr; ///< 已结算 (thenable 重复调用 resolve / reject)
    }
    JsReply* reply = it->second.reply;
    pendingReplies_.erase(it);
    return reply;
}

void JsEngine::failPendingReplies(std::string_view instanceKey, std::string_view reason) {
    std::vector<JsReply*> dropped;
    for (auto it = pendingReplies_.begin(); it != pendingReplies_.end();) {
        if (it->second.instanceKey == instanceKey) {
            dropped.push_back(it->second.reply);
            it = pendingReplies_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto* reply : dropped) {
        failReply(reply, reason);
    }
}

void JsEngine::failAllPendingReplies(std::string_view reason) {
    std::vector<JsReply*> dropped;
    dropped.reserve(pendingReplies_.size());
    for (auto& [token, pending] : pendingReplies_) {
        (void)token;
        dropped.push_back(pending.reply);
    }
    pendingReplies_.clear();
    for (auto* reply : dropped) {
        failReply(reply, reason);
    }
}

void JsEngine::finishJsReply(JSContext* ctx, JsReply* reply, JSValue ret) {
    if (!reply) {
        JS_FreeValue(ctx, ret);
        return;
    }
    // thenable: 挂 then/catch, resolve 后再交回 (回调本身立即返回)
    if (JS_IsObject(ret) && !JS_IsFunction(ctx, ret)) {
        JSValue thenFn = JS_GetPropertyStr(ctx, ret, "then");
        if (JS_IsFunction(ctx, thenFn)) {
            auto* pctx   = pluginCtxOf(ctx);
            auto* engine = pctx != nullptr ? pctx->engine : nullptr;
            if (engine == nullptr) {
                JS_FreeValue(ctx, thenFn);
                JS_FreeValue(ctx, ret);
                failReply(reply, "reply engine gone");
                return;
            }
            // 凭据进引擎的 token 表: onOk / onErr 共用同一个 token, 先到先得;
            // 不把指针放进 JS 数字, 重复结算时查不到凭据直接忽略
            const int64_t token = engine->retainReply(reply, pctx->instanceKey);
            JSValue       data[2] = {
                JS_NewInt64(ctx, token),
                JS_NewInt64(ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(engine)))
            };
            JSValue onOk = JS_NewCFunctionData(ctx, &JsEngine::jsReplySettled, 1, 0, 2, data);
            JSValue onErr = JS_NewCFunctionData(ctx, &JsEngine::jsReplySettled, 1, 1, 2, data);
            JS_FreeValue(ctx, data[0]);
            JS_FreeValue(ctx, data[1]);
            JSValue argv[2] = {onOk, onErr};
            JSValue called  = JS_Call(ctx, thenFn, ret, 2, argv);
            if (JS_IsException(called)) {
                JSValue exc = JS_GetException(ctx);
                XX_LOGW(
                    "interpreter.js: thenable rejected: {}",
                    valueToJsonString(ctx, exc)
                );
                JS_FreeValue(ctx, exc);
                // then() 失败: thenable 不会再来结算, 把凭据取回并按失败交回
                if (JsReply* pending = engine->takePendingReply(token)) {
                    failReply(pending, "thenable rejected");
                }
            }
            JS_FreeValue(ctx, called);
            JS_FreeValue(ctx, thenFn);
            JS_FreeValue(ctx, onOk);
            JS_FreeValue(ctx, onErr);
            JS_FreeValue(ctx, ret);
            return;
        }
        JS_FreeValue(ctx, thenFn);
    }
    const std::string text = replyText(ctx, *reply, ret);
    JS_FreeValue(ctx, ret);
    deliverReply(reply, text);
}

JSValue JsEngine::jsReplySettled(
    JSContext*    ctx,
    JSValueConst  this_val,
    int           argc,
    JSValueConst* argv,
    int           magic,
    JSValueConst* func_data
) {
    (void)this_val;
    int64_t token     = 0;
    int64_t rawEngine = 0;
    if (!func_data || JS_ToInt64Ext(ctx, &token, func_data[0]) != 0
        || JS_ToInt64Ext(ctx, &rawEngine, func_data[1]) != 0) {
        return JS_UNDEFINED;
    }
    auto* engine = reinterpret_cast<JsEngine*>(static_cast<intptr_t>(rawEngine));
    if (engine == nullptr) {
        return JS_UNDEFINED;
    }
    JsReply* reply = engine->takePendingReply(token);
    if (!reply) {
        return JS_UNDEFINED; ///< 已结算 (thenable 重复调用 resolve / reject)
    }
    if (magic != 0) {
        std::string reason = argc >= 1 ? valueToJsonString(ctx, argv[0]) : std::string{};
        XX_LOGW("interpreter.js: client reply rejected: {}", reason);
        failReply(reply, "script rejected");
        return JS_UNDEFINED;
    }
    const JSValue value = argc >= 1 ? argv[0] : JS_UNDEFINED;
    const std::string text = replyText(ctx, *reply, value);
    deliverReply(reply, text);
    return JS_UNDEFINED;
}

void JsEngine::retireContentOnJsThread(
    const std::string& instanceKey,
    const std::string& slot,
    const std::string& id
) {
    std::vector<std::shared_ptr<JsContentReg>> dropped;
    {
        std::lock_guard<std::mutex> lk(contentMtx_);
        for (auto it = contents_.begin(); it != contents_.end();) {
            const auto& reg = it->second;
            // 空 instanceKey = 任意实例 (脚本卸载回滚时只按插槽与 id 找)
            if ((!instanceKey.empty() && reg->instanceKey != instanceKey)
                || (!slot.empty() && reg->slot != slot) || (!id.empty() && reg->id != id)) {
                ++it;
                continue;
            }
            reg->dead.store(true, std::memory_order_release);
            dropped.push_back(reg);
            // 注册项不就地释放: user_data 可能还有调用在用, 留到引擎析构
            retiredContents_.push_back(reg);
            it = contents_.erase(it);
        }
    }
    if (dropped.empty()) {
        return;
    }
    for (const auto& reg : dropped) {
        if (auto pctx = findPlugin(reg->instanceKey)) {
            dropContentCallbackOnJsThread(pctx.get(), reg.get());
        }
    }
}

void JsEngine::dropContentCallbackOnJsThread(JsPluginCtx* pctx, JsContentReg* reg) {
    if (!pctx || !pctx->ctx || !reg) {
        return;
    }
    const int64_t token = reg->fnToken.exchange(0, std::memory_order_acq_rel);
    if (token == 0) {
        return;
    }
    auto it = pctx->clientCallbacks.find(token);
    if (it != pctx->clientCallbacks.end()) {
        JS_FreeValue(pctx->ctx, it->second);
        pctx->clientCallbacks.erase(it);
    }
}

// =====================================================================
// client 侧脚本回调: 命令 execute (同步) 与动作/定时器/快捷键 (投递)
// =====================================================================

JsClientCallback* JsEngine::newClientCallbackOnJsThread(JsPluginCtx* pctx, JSValueConst fn) {
    if (!pctx || !pctx->ctx || !JS_IsFunction(pctx->ctx, fn)) {
        return nullptr;
    }
    auto cb         = std::make_unique<JsClientCallback>();
    cb->engine      = this;
    cb->instanceKey = pctx->instanceKey;
    const int64_t token = ++pctx->nextCallbackToken;
    cb->fnToken.store(token, std::memory_order_release);
    pctx->clientCallbacks[token] = JS_DupValue(pctx->ctx, fn);
    auto* raw                    = cb.get();
    {
        std::lock_guard<std::mutex> lk(clientCbMtx_);
        clientCbs_.push_back(std::move(cb));
    }
    return raw;
}

void JsEngine::dropClientCallbackOnJsThread(JsPluginCtx* pctx, JsClientCallback* cb) {
    if (!cb) {
        return;
    }
    cb->dead.store(true, std::memory_order_release);
    const int64_t token = cb->fnToken.exchange(0, std::memory_order_acq_rel);
    if (!pctx || !pctx->ctx || token == 0) {
        return;
    }
    auto it = pctx->clientCallbacks.find(token);
    if (it != pctx->clientCallbacks.end()) {
        JS_FreeValue(pctx->ctx, it->second);
        pctx->clientCallbacks.erase(it);
    }
}

JsClientCallback* JsEngine::retireClientCallbackByKeyOnJsThread(
    JsPluginCtx*       pctx,
    const std::string& key
) {
    if (!pctx) {
        return nullptr;
    }
    auto it = pctx->clientCbByKey.find(key);
    if (it == pctx->clientCbByKey.end()) {
        return nullptr;
    }
    JsClientCallback* cb = it->second;
    pctx->clientCbByKey.erase(it);
    dropClientCallbackOnJsThread(pctx, cb);
    return cb;
}

void JsEngine::releaseClientCallback(JsClientCallback* cb) noexcept {
    if (cb == nullptr) {
        return;
    }
    std::unique_ptr<JsClientCallback> dead;
    {
        std::lock_guard<std::mutex> lk(clientCbMtx_);
        auto it = std::find_if(
            clientCbs_.begin(),
            clientCbs_.end(),
            [cb](const std::unique_ptr<JsClientCallback>& item) { return item.get() == cb; }
        );
        if (it == clientCbs_.end()) {
            return;
        }
        dead = std::move(*it);
        clientCbs_.erase(it);
    }
}

bool JsEngine::postCommandReply(
    JsClientCallback* cb,
    std::string       argsJson,
    JsReply*          reply
) {
    if (!cb || !reply || cb->dead.load(std::memory_order_acquire)
        || cb->fnToken.load(std::memory_order_acquire) == 0) {
        return false;
    }
    return post([this, cb, argsJson = std::move(argsJson), reply]() mutable {
        runClientCallbackOnJsThread(cb, std::move(argsJson), reply, "command callback");
    });
}

void JsEngine::postCallback(JsClientCallback* cb, const std::string& argsJson) {
    if (!cb || cb->dead.load(std::memory_order_acquire)) {
        return;
    }
    post([this, cb, argsJson]() {
        runClientCallbackOnJsThread(cb, argsJson, nullptr, "client callback");
    });
}

JsEngine::ClientCallbackOutcome JsEngine::invokeClientCallbackOnJsThread(
    const std::string& instanceKey,
    int64_t            token,
    bool               retired,
    const std::string& label,
    const std::string& argsJson,
    const char*        argsTag,
    JSContext**        outCtx,
    JSValue*           outRet
) noexcept {
    if (!outCtx || !outRet) {
        return ClientCallbackOutcome::Retired;
    }
    *outCtx = nullptr;
    *outRet = JS_UNDEFINED;
    if (retired || token == 0 || stopping()) {
        return ClientCallbackOutcome::Retired;
    }
    auto pctx = findPlugin(instanceKey);
    if (!pctx || pctx->deleted || !pctx->ctx) {
        return ClientCallbackOutcome::Gone;
    }
    auto fit = pctx->clientCallbacks.find(token);
    if (fit == pctx->clientCallbacks.end()) {
        return ClientCallbackOutcome::Gone;
    }
    JSContext*      ctx = pctx->ctx;
    JsInflightGuard guard(pctx.get());

    JSValue arg = jsonTextToValue(ctx, argsJson, argsTag);
    JSValue ret = JS_Call(ctx, fit->second, JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, arg);
    *outCtx = ctx;
    if (JS_IsException(ret)) {
        JSValue exc = JS_GetException(ctx);
        logAt(
            3,
            fmt::format(
                "interpreter.js: client callback `{}` threw: {}",
                label,
                valueToJsonString(ctx, exc)
            )
                .c_str()
        );
        JS_FreeValue(ctx, exc);
        JS_FreeValue(ctx, ret);
        return ClientCallbackOutcome::Threw;
    }
    *outRet = ret;
    return ClientCallbackOutcome::Ok;
}

void JsEngine::runClientCallbackOnJsThread(
    JsClientCallback*  cb,
    const std::string& argsJson,
    JsReply*           reply,
    std::string_view   failLabel
) noexcept {
    try {
        JSContext* ctx     = nullptr;
        JSValue    ret     = JS_UNDEFINED;
        const auto outcome = invokeClientCallbackOnJsThread(cb, argsJson, &ctx, &ret);
        if (outcome == ClientCallbackOutcome::Ok) {
            if (reply != nullptr) {
                finishJsReply(ctx, reply, ret);
            } else {
                JS_FreeValue(ctx, ret);
            }
            return;
        }
        if (reply == nullptr) {
            return;
        }
        const char* reason = outcome == ClientCallbackOutcome::Threw
                                 ? "threw"
                                 : (outcome == ClientCallbackOutcome::Retired ? "retired" : "gone");
        failReply(reply, fmt::format("{} {}", failLabel, reason));
    } catch (...) {
        if (reply != nullptr) {
            failReply(reply, fmt::format("{} failed", failLabel));
        }
    }
}

int32_t PLUGINXX_CALL JsEngine::commandExecute(
    void*                         ud,
    const PluginxxStringView*     args_json,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
) {
    (void)error_out;
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return AGENTXX_RESULT_ERR_STATE;
    }
    auto*               engine = cb->engine;
    if (!engine->host()) {
        return AGENTXX_RESULT_ERR_STATE;
    }
    auto reply = takeReply(notify);
    if (!reply) {
        return AGENTXX_RESULT_ERR_ARG;
    }
    reply->command   = true;
    reply->collapsed = false; ///< 命令动作是 JSON 文本, 不能按折叠文本取值
    try {
        std::string args
            = (args_json && args_json->data)
                  ? std::string(args_json->data, static_cast<size_t>(args_json->size))
                  : std::string{"{}"};
        JsReply* raw = reply.release();
        if (!engine->postCommandReply(cb, std::move(args), raw)) {
            // 引擎已停止 / 回调已注销: 本次命令什么也不做
            failReply(raw, "command callback unavailable");
        }
        return 0;
    } catch (...) {
        failReply(reply.release(), "command callback failed");
        return AGENTXX_RESULT_ERR_INTERNAL;
    }
}

void PLUGINXX_CALL JsEngine::uiActionFire(const AgentxxUiActionContext* ctx, void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine || !ctx) {
        return;
    }
    auto*               engine = cb->engine;
    const PluginxxHost* host   = engine->host();
    if (!host) {
        return;
    }
    try {
        const auto* jsonIface
            = pluginxx::queryInterface<PluginxxJsonIface>(host, PLUGINXX_IFACE_JSON);
        const std::string owner{agentxx::plugin::PluginStringView::str(ctx->owner_id)};
        const std::string action{agentxx::plugin::PluginStringView::str(ctx->action_id)};
        std::string       args{agentxx::plugin::PluginStringView::str(ctx->action_args)};
        if (args.empty()) {
            args = "{}";
        }
        const std::string payload = fmt::format(
            "{{\"ownerId\":{},\"actionId\":{},\"args\":{}}}",
            agentxx::plugin::jsonEscape(host, jsonIface, owner),
            agentxx::plugin::jsonEscape(host, jsonIface, action),
            args
        );
        engine->postCallback(cb, payload);
    } catch (...) {
    }
}

void PLUGINXX_CALL JsEngine::timerFire(void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return;
    }
    cb->engine->postCallback(cb, "{}");
}

void PLUGINXX_CALL JsEngine::keybindFire(void* ud) {
    auto* cb = static_cast<JsClientCallback*>(ud);
    if (!cb || !cb->engine) {
        return;
    }
    auto*               engine = cb->engine;
    const PluginxxHost* host   = engine->host();
    if (!host) {
        return;
    }
    try {
        const auto* jsonIface
            = pluginxx::queryInterface<PluginxxJsonIface>(host, PLUGINXX_IFACE_JSON);
        const std::string payload = fmt::format(
            "{{\"keys\":{}}}",
            agentxx::plugin::jsonEscape(host, jsonIface, cb->label)
        );
        engine->postCallback(cb, payload);
    } catch (...) {
    }
}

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
        const agentxx::plugin::AgentIfaces selfIf
            = agentxx::plugin::AgentIfaces::query(selfHost);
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
    const agentxx::plugin::AgentIfaces& iface,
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
        const agentxx::plugin::AgentIfaces iface
            = agentxx::plugin::AgentIfaces::query(selfHost);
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
        const agentxx::plugin::AgentIfaces s_if = agentxx::plugin::AgentIfaces::query(host);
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
    const agentxx::plugin::AgentIfaces  iface  = agentxx::plugin::AgentIfaces::query(host);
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
        spec.impls       = PLUGINXX_CAPABILITY_IMPLS_ONE;
        spec.merge       = PLUGINXX_CAPABILITY_MERGE_NONE;
        spec.phases      = PLUGINXX_CAPABILITY_PHASE_MASK_IMPL;
        spec.phase       = PLUGINXX_CAPABILITY_PHASE_IMPL;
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
    auto* kinds = pluginxx::queryInterface<PluginxxKindIface>(host, PLUGINXX_IFACE_KIND);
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
        const agentxx::plugin::AgentIfaces iface = agentxx::plugin::AgentIfaces::query(host);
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
    const PluginxxLogIface* ownLog  = nullptr;
    if (ownHost && ownHost->vtable && ownHost->vtable->query_interface) {
        auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_IFACE_LOG);
        ownLog
            = static_cast<const PluginxxLogIface*>(ownHost->vtable->query_interface(ownHost, &iidSv)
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
        const agentxx::plugin::ClientIfaces s_if = agentxx::plugin::ClientIfaces::query(host);
        const ::PluginxxCapabilitiesIface*  caps
            = pluginxx::queryInterface<::PluginxxCapabilitiesIface>(
                host,
                PLUGINXX_IFACE_CAPABILITIES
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
    const PluginxxLogIface* ownLog  = nullptr;
    if (ownHost && ownHost->vtable && ownHost->vtable->query_interface) {
        auto iidSv = agentxx::plugin::PluginStringView::fromCstr(PLUGINXX_IFACE_LOG);
        ownLog
            = static_cast<const PluginxxLogIface*>(ownHost->vtable->query_interface(ownHost, &iidSv)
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
