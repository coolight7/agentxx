/// agentxx/ffi_api.h —— libagentxx 对外 FFI C API (唯一跨版本稳定接口)
///
/// 用途: 供其他编程语言 (Python/Rust/Go/C#/Java/Node/Dart...) 经 FFI (ctypes/
///       JNA/wasm-abi/ffigen 等) 链接 libagentxx_shared 动态库, 在嵌入方程序进程内
///       嵌入 agent 会话运行。导出符号全部为纯 C (extern "C" + 无 STL/异常外泄),
///       动态库经 version script / 导出列表严格控制导出面 (见 lib/ffi_symbols.map)。
///
/// ABI 规范:
///   - 明确 8 字节结构体对齐: #pragma pack(push, 8) / #pragma pack(pop)
///   - 定长基础类型: int32_t / int64_t / uint32_t / uint64_t
///   - 明确函数调用约定: AGENTXX_FFI_CALL (Windows 下为 __stdcall, x64 Unix 下为空)
///   - 统一字符串结构体:
///       AgentxxStringView: 只读借用视图 (const char* data + uint64_t size)
///       AgentxxString: 跨 CRT 堆分配字符串 (char* data + uint64_t size),
///       由 agentxx_ffi_string_free 释放
///   - 结构体传参与返回值:
///       所有结构体入参均通过指针传递 (const Struct*)
///       结构体返回值均改为指针出参 (Struct* out), 函数返回 int32_t 状态码 (0 成功)
///
/// 调用模型 (异步: 提交 + 事件应答):
///   - 两种等价入口, 走同一份实现:
///     - **通用入口 `agentxx_ffi_call`**: 传一份
///       `{"op":"model.list","args":{...},"timeoutMs":10000}` 的请求 JSON;
///     - **具名导出函数**: 每个能力一个符号 (`agentxx_ffi_input_send` /
///       `agentxx_ffi_cli_exec` / ...), 入参是结构体。绑定生成器 (ffigen/cbindgen 等)
///       能据此生成带类型的签名, 字段写错/漏填在编译期就暴露;
///   - 两者都立即返回 `requestId`, 执行结果晚些经 `AGENTXX_FFI_EVENT_RESULT` 事件送达
///     (`{requestId, op, ok, result?|error?}`); 具名函数就相当于用它的 op 名调通用入口
///   - 同一句柄上可以同时有任意多个未完成调用, 每个 requestId 各自匹配自己的应答
///   - **每个受理成功的 requestId 恰好收到一条应答**: 成功、失败、超时、被取消、收尾中断
///     都算; 只有"同步参数校验失败"不会有应答 (那种情况不写 out_request_id, 返回错误码)
///   - 调用线程上**不会出现跨线程等待** —— 事件回调线程里也可以放心调 call/call_cancel
///   - 需要"前一步真的生效再发下一步"时, 先 await 前一步的应答再提交下一步; 同时提交
///     多个调用不保证完成顺序 (见 docs/zh-cn/design/ffi.md 的"顺序与取消")
///
/// 事件模型 (异步, 运行期在内部 client io 线程回调):
///   - 所有事件经 AgentxxFFICallbacks::on_event 回调, payload 是**归回调所有**的
///     `AgentxxString*`: 结构体与 JSON 正文在同一块堆内存上, 取完用
///     `agentxx_ffi_free(payload)` 释放整块 (想保存就自己拷贝, 别保留指针)
///   - 结构体在回调释放前一直有效, 因此绑定可以放心用 `NativeCallable.listener`
///     (Dart, 回调延后到 isolate 消息循环) / threadsafe function (Node) 一类线程安全投递
///   - 回调里可以调本 API 的任何函数 (call / call_cancel / stop / drain_logs ...);
///     回调必须快速返回, 长任务请自己投递到别的线程
///   - `AGENTXX_FFI_EVENT_STOPPED` 是**最后一个**事件; 收到它之后不会再有回调
///
/// 错误处理约定:
///   - 同步错误: 返回值 = 错误码 (AGENTXX_FFI_OK=0 成功, 见 AGENTXX_FFI_ERROR_*);
///     可选的 AgentxxString* log 参数非 NULL 时, 函数在出错时填入详情字符串,
///     嵌入方程序用后必须以 agentxx_ffi_string_free 释放; 成功/无日志时 log->data 为 NULL
///   - 异步错误 (执行期失败): 经 `EVENT_RESULT` 的 `error` 字段上报, 其中 `error.name`
///     是稳定字符串 (SDK 按名字判定, 不受数字码调整影响); 与具体调用无关的异步错误
///     走 `EVENT_ERROR`
///
/// 生命周期与线程:
///   - agentxx_ffi_create 在任意线程调用, 同步完成 (毫秒级: 解析配置 + 构造 agent)
///   - agentxx_ffi_start 受理即返回, 就绪后回调 `EVENT_READY`
///   - agentxx_ffi_stop 受理即返回 (任意线程, 含事件回调内), 收尾完成后回调
///     `EVENT_STOPPED` (幂等: 重复调用不再发事件); 收尾期间提交的 call 返回 ERROR_STATE
///   - agentxx_ffi_destroy 只在 Created / Stopped 状态成功 (纯释放, 不再阻塞收尾);
///     其余状态返回 ERROR_STATE 并提示"先 stop 并等 EVENT_STOPPED"
#ifndef AGENTXX_FFI_API_H
#define AGENTXX_FFI_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// FFI API 版本
/// - 1 → 2: `agentxx_ffi_send_input` 的文本参数改为输入 JSON (支持附件)
/// - 2 → 3: 展示历史单写者 (wire 协议 v4), delta 改为按消息 id 寻址的操作集合
/// - 3 → 4: 导出接口缩减为"提交 + 应答" (本文件)
///   - 35 个符号 → 15 个: 所有查询/命令都变成 `agentxx_ffi_call` 的 op, 新增能力只加
///     op 名, 不再加符号
///   - 删除全部同步阻塞查询 (`get_model_info` / `get_context_messages` /
///     `list_sessions` / `add_model` / `remove_model` / `list_models`)、
///     `send_wire` (与 `EVENT_WIRE`) 与事件队列 (`event_queue_*` 4 个符号)
///   - 新增 `agentxx_ffi_call_cancel` 与 `EVENT_RESULT` / `EVENT_STOPPED`
///   - `on_event` 的 payload 改为归回调所有 (原来是回调期间有效的借用视图)
///   - `stop` 改为受理即返回 + `EVENT_STOPPED`; `destroy` 变成纯释放
/// - 4 → 5: 新增客户端插件界面这一组带类型导出函数 (`agentxx_ffi_client_ui_*`, 9 个符号)
///   与事件 `AGENTXX_FFI_EVENT_CLIENT_PLUGIN`; 原有 15 个符号的语义与结构体不变
///   (导出面 15 → 24)。
/// - 5 → 6: 取消“业务能力只加 op 名, 不加符号”的约定。每个能力都给具名导出函数
///   (结构体入参) 并保留同名 op, 两者走同一份实现。本次新增 3 个符号
///   (导出面 24 → 27): `agentxx_ffi_cli_exec` / `agentxx_ffi_input_send` /
///   `agentxx_ffi_host_tool_respond`; 原有 24 个符号的语义与结构体不变
/// - 6 → 7: 客户端插件界面增加按插槽的激活组 (6 个导出符号:
///   `agentxx_ffi_client_ui_activate` / `_deactivate` / `_update_scope` /
///   `_set_selected` / `_set_route` / `_registrations`), 每个有一个同名 op
///   (`client_ui.*`), 结果经 `EVENT_RESULT` 应答; `EVENT_CLIENT_PLUGIN` 增加
///   `slot_changed` 事件; `content_updated` 与 `_content` / `snapshot` 的内容条目
///   增加 `hasContent` / `documentVersion` / `hasAnimation` / `error` 等字段 (只增不改)。
///   导出面 27 → 33; 原有 27 个符号的语义与结构体不变
#define AGENTXX_FFI_API_VERSION 7

#if defined(_WIN32)
#define AGENTXX_FFI_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define AGENTXX_FFI_EXPORT __attribute__((visibility("default")))
#else
#define AGENTXX_FFI_EXPORT
#endif

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(__GNUC__) || defined(__clang__)
#define AGENTXX_FFI_CALL __attribute__((__stdcall__))
#else
#define AGENTXX_FFI_CALL __stdcall
#endif
#else
#define AGENTXX_FFI_CALL
#endif

#pragma pack(push, 8)

/* ==================== 错误码 ==================== */

#define AGENTXX_FFI_OK                0 ///< 成功
#define AGENTXX_FFI_ERROR_INVALID    -1 ///< 参数非法 (NULL 句柄/空串/未知 op/字段类型错)
#define AGENTXX_FFI_ERROR_STATE      -2 ///< 状态不允许 (未 start / 已 stop / 运行中 destroy)
#define AGENTXX_FFI_ERROR_JSON       -3 ///< JSON 解析失败
#define AGENTXX_FFI_ERROR_CONFIG     -4 ///< 配置非法 (模型缺失/字段类型错误)
#define AGENTXX_FFI_ERROR_INIT       -5 ///< agent init 失败 (详见 log / EVENT_ERROR)
#define AGENTXX_FFI_ERROR_INTERRUPT  -6 ///< 中断请求无效 (id 不存在/已应答/已过期)
#define AGENTXX_FFI_ERROR_TIMEOUT    -7 ///< 本次调用超时 (也可出现在 EVENT_RESULT 里)
#define AGENTXX_FFI_ERROR_OOM        -8 ///< 内存分配失败
#define AGENTXX_FFI_ERROR_CANCELED   -9 ///< 调用被 call_cancel 取消 / 收尾时仍未完成
#define AGENTXX_FFI_ERROR_REJECTED  -10 ///< 服务端拒绝 (error.name 给结构化原因)
#define AGENTXX_FFI_ERROR_INTERNAL  -99 ///< 内部异常 (log 含详细信息)

/* ==================== 基础字符串结构体 ==================== */

/// 只读字符串视图: 指向调用方内存 (UTF-8), 不要求 NUL 结尾
typedef struct AgentxxStringView {
    const char* data; ///< 指向 UTF-8 字节序列
    uint64_t    size; ///< 字节数

#ifdef __cplusplus
    AgentxxStringView() :
        data(nullptr),
        size(0) {}

    AgentxxStringView(const char* d, uint64_t n) :
        data(d),
        size(n) {}

    operator const AgentxxStringView*() const {
        return this;
    }

    bool empty() const {
        return data == nullptr || size == 0;
    }
#endif
} AgentxxStringView;

/// 跨 CRT 堆分配字符串 (具有显式所有权: 由嵌入方程序库分配, 调用方接管并负责释放)
typedef struct AgentxxString {
    char*    data; ///< 指向堆分配的 UTF-8 字节序列 (以 \0 结尾; 空时为 NULL)
    uint64_t size; ///< 字节数 (不含结尾 \0)

#ifdef __cplusplus
    AgentxxString() :
        data(nullptr),
        size(0) {}

    AgentxxString(char* d, uint64_t n) :
        data(d),
        size(n) {}

    operator const AgentxxString*() const {
        return this;
    }

    bool empty() const {
        return data == nullptr || size == 0;
    }
#endif
} AgentxxString;

/* ==================== 句柄 ==================== */

/// agent 会话运行时句柄 (不透明; 由 agentxx_ffi_create 创建, agentxx_ffi_destroy 销毁)
typedef struct AgentxxFFIAgent AgentxxFFIAgent;

/* ==================== 内存管理 ==================== */

/// 跨 CRT 堆分配原始字节
AGENTXX_FFI_EXPORT void* AGENTXX_FFI_CALL agentxx_ffi_malloc(uint64_t size);

/// 释放由 agentxx_ffi_malloc 分配的裸内存
AGENTXX_FFI_EXPORT void AGENTXX_FFI_CALL agentxx_ffi_free(const void* ptr);

/// 释放由 FFI 接口分配并返回的 AgentxxString 的**内容** (结构体由调用方持有)
/// - 用于出参式接口 (`agentxx_ffi_create` 的 log / `agentxx_ffi_drain_logs` 的 out 等)
/// - 事件回调的 payload 不是这种形态: 结构体与正文同在一块堆内存上,
///   用 `agentxx_ffi_free(payload)` 释放
AGENTXX_FFI_EXPORT void AGENTXX_FFI_CALL agentxx_ffi_string_free(AgentxxString* str);

/// 分配并拷贝字符串视图为 AgentxxString
/// - 空视图 (`s == NULL` 或 `s->size == 0`) 统一为空输出 (`data == NULL`, `size == 0`)
/// - 输出需 agentxx_ffi_string_free 释放
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_strdup_n(const AgentxxStringView* s, AgentxxString* out);

/* ==================== 版本与错误信息 ==================== */

/// 当前 FFI API 版本 (>= AGENTXX_FFI_API_VERSION)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_api_version(void);

/// 库版本字符串视图 (静态存储, 勿释放)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_library_version(AgentxxStringView* out);

/// 错误码 → 静态字符串视图 (线程安全, 静态存储, 勿释放)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_strerror(int32_t code, AgentxxStringView* out);

/// 查询当前 FFI 运行时能力清单 (JSON):
/// `{"apiVersion":<AGENTXX_FFI_API_VERSION>,"libraryVersion":"<版本>","ops":[...],"features":[...]}`
/// - out 需经 agentxx_ffi_string_free 释放
/// - `ops` 是可用的 op 名全集, `features` 是本文档约定的能力标记
///   (`call_api` / `call_cancel` / `event_owned_payload` / `async_stop` / `op_ack` /
///   `typed_symbols`)
/// - 句柄可以为 NULL (此时给本库编译进来的能力清单; 同一份库本清单恒定)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_get_capabilities(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log);

/* ==================== 事件回调 ==================== */

/// agent 事件种类
typedef enum AgentxxFFIEventType {
    AGENTXX_FFI_EVENT_READY = 0,          ///< 服务端就绪, 可开始发送输入: {"sessionId"}
    AGENTXX_FFI_EVENT_STOPPED,            ///< 收尾完成 (最后一个事件): {}
    AGENTXX_FFI_EVENT_RESULT,             ///< 调用应答: {requestId, op, ok, result?|error?}
    AGENTXX_FFI_EVENT_ERROR,              ///< 与具体调用无关的内部错误: {code, name, message}
    AGENTXX_FFI_EVENT_SYNC,               ///< 完整/部分历史同步: wire sync JSON
    AGENTXX_FFI_EVENT_DELTA,              ///< 流式增量: wire delta JSON (kind=text_token/...)
    AGENTXX_FFI_EVENT_DELTA_TEXT_BATCH,   ///< 文本/思考增量合批: {msgId, kind, text}
    AGENTXX_FFI_EVENT_TURN_END,           ///< 轮次结束: wire turn_result JSON
    AGENTXX_FFI_EVENT_CONTEXT_STATISTICS, ///< 上下文统计: wire context_stats JSON
    AGENTXX_FFI_EVENT_MODEL_INFO,         ///< 模型状态广播 (非应答): wire model_info JSON
    AGENTXX_FFI_EVENT_COMPONENTS,         ///< 启动组件 (MCP/Skill/Memory/插件): wire JSON
    AGENTXX_FFI_EVENT_MESSAGE_QUEUE,      ///< 消息队列变化: {sessionId, items[], state}
    AGENTXX_FFI_EVENT_PERMISSION_STATE,   ///< 权限状态广播 (非应答): {agentId, accessPolicy}
    AGENTXX_FFI_EVENT_INTERRUPT_REQUEST,  ///< HIL 中断询问: {interruptId, agentId, sessionId, agentType, sessionTitle, node, handle, argJson, createdAtMs, deadlineMs}
    AGENTXX_FFI_EVENT_INTERRUPT_EXPIRED,  ///< 中断已过期/已取消: {interruptId}
    AGENTXX_FFI_EVENT_HOST_TOOL_CALL,     ///< 嵌入方程序工具调用请求
    AGENTXX_FFI_EVENT_HOST_TOOL_CANCELED, ///< 嵌入方程序工具调用取消: {callId, reason}
    AGENTXX_FFI_EVENT_PLUGIN_DATA,        ///< 插件事件转发: {topic, data}
    /// 客户端插件界面事件: {kind, ...} (字段随 kind 变化, 见 ffi_api.h 末尾该组注释)
    AGENTXX_FFI_EVENT_CLIENT_PLUGIN,
} AgentxxFFIEventType;

/// 事件回调与嵌入方程序上下文
typedef struct AgentxxFFICallbacks {
    uint32_t struct_size; ///< = sizeof(AgentxxFFICallbacks); 用于跨版本扩展时判定字段可见性
    uint32_t reserved;    ///< 必须为 0
    /// 事件回调 (运行期在内部 client io 线程, 收尾时可能在收尾线程)
    /// - [payload] **归回调所有**: 它是库分配的一块内存, `data`/`size` 是 UTF-8 JSON 文本,
    ///   取完用 `agentxx_ffi_free(payload)` 释放整块 (不要用 `agentxx_ffi_string_free`:
    ///   那会把结构体当成调用方自己的栈变量)
    /// - 结构体与正文活到回调释放为止, 所以可以投递到别的线程/事件循环再处理
    ///   (Dart 的 `NativeCallable.listener` 就是这么用的); 不释放就等于内存泄漏
    void(AGENTXX_FFI_CALL* on_event)(int32_t type, AgentxxString* payload, void* user_data);
    /// 嵌入方程序上下文 (原样转给 on_event)
    void* user_data;
} AgentxxFFICallbacks;

/* ==================== 生命周期 ==================== */

/// 创建 agent 运行时句柄 (未启动; 同步构造对象与配置, 不启动线程)
/// - `args`:
///   - [config_json] NULL 或 AgentConfig 覆盖 JSON (支持 `syncTailCount` 等, 见 ffi.md)
///   - [model_json] 主模型 ModelConfig JSON (建议必填)
///   - [cb] 事件回调 (可 NULL = 纯 headless: 不做事件序列化)
///     结构体按值复制, 之后可以释放; 其中 `struct_size` 须填 `sizeof(AgentxxFFICallbacks)`,
///     `reserved` 须为 0
///   - [log] 非 NULL 时失败填入错误详情 (用后 agentxx_ffi_string_free 释放)
/// - `return` 句柄; 失败返回 NULL
AGENTXX_FFI_EXPORT AgentxxFFIAgent* AGENTXX_FFI_CALL agentxx_ffi_create(
    const AgentxxStringView*   config_json,
    const AgentxxStringView*   model_json,
    const AgentxxFFICallbacks* cb,
    AgentxxString*             log
);

/// 异步启动 (创建 io 线程 + init + 会话驱动循环): 受理即返回, 就绪后回调 EVENT_READY
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_start(AgentxxFFIAgent* a, AgentxxString* log);

/// 异步停止: 受理即返回 (任意线程, 含事件回调内); 收尾完成后回调 EVENT_STOPPED
/// - 幂等: 重复调用不再发事件; 一次成功的 stop 之后恰好一条 EVENT_STOPPED
/// - 收尾期间仍在等待的调用会以 `code=-9 canceled` 收尾 (排在 EVENT_STOPPED 之前)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_stop(AgentxxFFIAgent* a, AgentxxString* log);

/// 销毁句柄 (纯释放, 不阻塞收尾): 只在 Created / Stopped 状态成功
/// - 其余状态返回 AGENTXX_FFI_ERROR_STATE (先 stop 并等 EVENT_STOPPED 再 destroy)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_destroy(AgentxxFFIAgent* a, AgentxxString* log);

/* ==================== 调用 (通用入口) ==================== */

/// 提交一次调用
///
/// `request_json`:
/// ```json
/// { "op": "model.list", "args": { }, "timeoutMs": 10000 }
/// ```
/// - `op` 必填且必须是能力清单里给出的名字 (见 docs/zh-cn/design/ffi.md 的 op 表)
/// - `args` 可选, 必须是对象
/// - `timeoutMs` 可选: 本次调用的超时 (毫秒); `0` = 不超时; 缺省按 op 的默认值
///
/// - `args`:
///   - [a]            句柄
///   - [request_json] 请求 JSON 文本 (UTF-8)
///   - [out_request_id]   成功时写入本次调用的序号 (非 NULL); 同步失败时不写 (保持 0)
///   - [log]          同步失败的原因
/// - `return` AGENTXX_FFI_OK = 已受理 (结果经 `EVENT_RESULT`); 其余为同步参数/状态错误
///   (这种失败不会产生应答)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_call(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* request_json,
    uint64_t*                out_request_id,
    AgentxxString*           log
);

/// 取消一次仍在等待的调用
///
/// - 只停止"这次等待", 不撤回已经提交给服务端的操作 (要撤回输入请用 `input.cancel`)
/// - 该调用立刻以 `code=-9 canceled` 收尾; 迟到的服务端应答被丢弃 (不会产生第二条应答)
/// - `request_id` 不存在 (已完成/从未发出) 返回 AGENTXX_FFI_OK, 并在 log 里说明
///   "already completed" —— 让竞态里的调用方不必把幂等取消当成错误
/// - 可以取消本地 op (它们本就立即完成, 实际上取消不到)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_call_cancel(AgentxxFFIAgent* a, uint64_t request_id, AgentxxString* log);

/* ==================== 具名入口 (每个能力一个符号) ====================
 *
 * 具名入口直接构造参数/消息, 不经过 `agentxx_ffi_call` 的请求信封 (不 dump 也不重新
 * parse):
 * - `input.send` / `hosttool.respond` 完全不走 JSON, 与 op 共用同一份校验与投递函数;
 * - `cli.exec` 的命令参数本身就是一段形状由命令自己决定的 JSON, 因此只构一次对象。
 *
 * 两者返回同样的 `requestId` 并靠 `EVENT_RESULT` 回结果, 语义完全一致。
 *
 * 共同约定:
 * - 结构体首字段都是 `struct_size`, 必须不小于 `sizeof(结构体)`;
 * - 字符串成员是 `AgentxxStringView` (借用, 只在调用期间有效);
 * - [timeout_ms] `< 0` 用 op 自带默认值, `0` 不限, `> 0` 该毫秒数;
 * - 同步参数错误返回 AGENTXX_FFI_ERROR_INVALID/JSON 且不写 out_request_id、不发应答;
 *   受理后本次调用恰好一条应答 (与 `agentxx_ffi_call` 相同)。
 */

/// 执行一条控制面命令 (`cli.exec`)
///
/// 命令表与参数见 `app.commands` (与 `agentxx cli commands` 同一份), 结果就是命令的
/// CLI 信封 `{ok,cmd,runtimeId,elapsedMs,data|error}`。
typedef struct AgentxxFFICliRequest {
    uint32_t             struct_size; ///< = sizeof(AgentxxFFICliRequest)
    AgentxxStringView    cmd;         ///< 命令全名, 例如 `session.list` (必填)
    AgentxxStringView    args_json;   ///< 命令参数 (JSON 对象文本; 可空)
    AgentxxStringView    session_id;  ///< 会话 id (空 = 本端绑定的会话)
    int64_t              timeout_ms;  ///< `< 0` 按命令默认; `0` 不限; `> 0` 毫秒数
} AgentxxFFICliRequest;

AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_cli_exec(
    AgentxxFFIAgent*           a,
    const AgentxxFFICliRequest* request,
    uint64_t*                  out_request_id,
    AgentxxString*             log
);

/// 发一条用户输入 (`input.send`)
///
/// 应答 `result` 是服务端的受理应答 `{ack, delivery, itemId}`; 之后的模型输出走
/// `EVENT_DELTA` / `EVENT_TURN_END`, 与通用入口完全一致。
typedef struct AgentxxFFIInputSend {
    uint32_t          struct_size;        ///< = sizeof(AgentxxFFIInputSend)
    AgentxxStringView text;              ///< 输入文本 (附件单独给时可为空)
    AgentxxStringView model;             ///< 指定模型 (空 = 当前模型)
    AgentxxStringView delivery;          ///< 投递方式: `next-step` / `inject` (空 = 默认)
    AgentxxStringView attachments_json;  ///< 附件数组 JSON 文本 (可空, 见 ffi.md §4.10)
    int64_t           timeout_ms;        ///< `< 0` 按 op 默认; `0` 不限; `> 0` 毫秒数
} AgentxxFFIInputSend;

AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_input_send(
    AgentxxFFIAgent*           a,
    const AgentxxFFIInputSend* request,
    uint64_t*                  out_request_id,
    AgentxxString*             log
);

/// 回答一次嵌入方工具调用 (`hosttool.respond`)
///
/// [call_id] 取自 `EVENT_HOST_TOOL_CALL`; 成功时填 [result_json] (模型看到的就是这段文本,
/// 对象/数组按紧凑 JSON 给), 失败时填 [error]。答复只返回受理, 工具结果会被写进会话。
typedef struct AgentxxFFIHostToolResult {
    uint32_t          struct_size; ///< = sizeof(AgentxxFFIHostToolResult)
    int64_t           call_id;    ///< 必填 (`EVENT_HOST_TOOL_CALL` 的 callId)
    uint8_t           ok;         ///< 0/1: 1 成功 (填 result_json), 0 失败 (填 error)
    AgentxxStringView result_json; ///< 工具结果 (JSON 文本或纯文本)
    AgentxxStringView error;      ///< 失败说明
    int64_t           timeout_ms; ///< `< 0` 按 op 默认; `0` 不限; `> 0` 毫秒数
} AgentxxFFIHostToolResult;

AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_host_tool_respond(
    AgentxxFFIAgent*                a,
    const AgentxxFFIHostToolResult* request,
    uint64_t*                       out_request_id,
    AgentxxString*                  log
);

/* ==================== 本地同步 (不跨线程等待) ==================== */

/// 取走运行期间积压的日志条目 (JSON 数组 [{"level","message"},...]; 取走后清空;
/// agentxx_ffi_string_free 释放)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL
    agentxx_ffi_drain_logs(AgentxxFFIAgent* a, AgentxxString* out, AgentxxString* log);

/* ==================== 客户端插件界面 (嵌入方专用) ====================
 *
 * 这一组让嵌入方程序画出客户端插件声明的界面 (状态行 / 侧栏面板 / Info 段落 / 工具行 /
 * 浮层 / toast), 接收插件给的 `/` 命令与快捷键, 并把用户的点击、控件值回传给插件。
 * 插件由本库加载 (config_json 的 `clientPlugins` / `plugins[].sides`), 嵌入方程序不自己打开
 * 插件动态库; 终端客户端 (TUI) 在进程内直接调管理器, 不走这里。
 *
 * 为什么这一组用结构体入参: 动作、工具行请求、区域上报的字段固定。导出结构体与枚举后,
 * 各语言的绑定生成器能给出带类型的签名 (与 §具名入口 的方向一致)。
 *
 * 出参为什么还是 JSON: 注册表条目数量与字段随上游演进, 结构体数组反而更容易和库
 * 版本对不上, 而内容本体本身就是 JSON。界线是**入参结构化, 数据走 JSON**。
 *
 * 线程与异步:
 * - 全部函数在任何线程可调; 内部不等待插件的生成函数 (生成在插件的执行线程里跑);
 * - 注册表与内容的变化经 AGENTXX_FFI_EVENT_CLIENT_PLUGIN 事件送达;
 * - 没启用客户端插件 (config_json 的 `clientPlugins` 为 false) 或管理器还没建出来时,
 *   函数返回 AGENTXX_FFI_OK 并给出"空结果" (`enabled:false` / `found:false` /
 *   `handled:false` / `matched:false`), 调用方不必按错误处理, 也不必先探测能力。
 *
 * 入参校验 (启用插件时):
 * - 必填 id / name / keys / tool_call_id 为空、枚举越界、尺寸为负 → AGENTXX_FFI_ERROR_INVALID
 *   (嵌入方程序的拼接错误不会被当成"插件没内容"静默吞掉)
 * - args_json / value_json 语法错 → AGENTXX_FFI_ERROR_JSON; args_json 不是 JSON 对象 →
 *   AGENTXX_FFI_ERROR_INVALID
 * - 句柄已停止 → AGENTXX_FFI_ERROR_STATE
 */

/// 动作类型 (FFI 面自己的取值; 与描述层的动作种类一一对应)
typedef enum AgentxxClientUiActionKind {
    AGENTXX_CLIENT_UI_ACTION_CALL  = 0, ///< 调用能力 (按钮 / 控件 / 提交行)
    AGENTXX_CLIENT_UI_ACTION_ROUTE = 1, ///< 路由 (如 ext://<插件>/<内容 id>), 由嵌入方程序自己打开
    AGENTXX_CLIENT_UI_ACTION_NONE  = 2, ///< 无动作
} AgentxxClientUiActionKind;

/// 一次动作派发 (按钮点击、控件值提交、`__submit` / `__cancel`)
///
/// 字段来源 (嵌入方程序怎么填):
/// - [plugin]    内容归属的插件名; 空串时从 [owner_id] 的全名 `plugin.<插件 id>.<短名>` 推导
/// - [target_id] 归属键: 面板 / Info 段落 / 工具行的 id (空串 = 该插件的实例级默认绑定)
/// - [owner_id]  触发这个动作的内容全名 (嵌入方程序从内容快照里拿)
/// - [name]      CALL 的能力名 / 提交行动作 id (`__submit` / `__cancel`) / ROUTE 的地址
///   (CALL / ROUTE 必填; NONE 可空)
/// - [args_json] 动作参数 (JSON 对象文本; 可空)
/// - [value_json] 控件当前值 (JSON; 对象时与 [args_json] 浅合并, 后者的同名键被覆盖;
///   非对象时放进 `value` 字段). 表单提交约定传 `{"values": {控件 id: 值}}`
typedef struct AgentxxClientUiAction {
    uint32_t                  struct_size; ///< = sizeof(AgentxxClientUiAction)
    AgentxxClientUiActionKind kind;
    AgentxxStringView         plugin;
    AgentxxStringView         target_id;
    AgentxxStringView         owner_id;
    AgentxxStringView         name;
    AgentxxStringView         args_json;
    AgentxxStringView         value_json;
} AgentxxClientUiAction;

/// 工具行请求的是哪一部分
typedef enum AgentxxClientUiToolPart {
    AGENTXX_CLIENT_UI_TOOL_SUMMARY = 0, ///< 折叠头一行 (出参是纯文本)
    AGENTXX_CLIENT_UI_TOOL_BODY    = 1, ///< 展开体 (出参是块树 JSON)
} AgentxxClientUiToolPart;

/// 一次工具行渲染请求 (字符串只在调用期间借用)
typedef struct AgentxxClientUiToolRowRequest {
    uint32_t                struct_size; ///< = sizeof(AgentxxClientUiToolRowRequest)
    AgentxxStringView       tool_call_id;
    AgentxxStringView       tool_name;
    AgentxxStringView       args_json;   ///< 这次调用的参数 (原始文本)
    AgentxxStringView       result_text; ///< 结果文本 (未完成时为空)
    uint8_t                 finished;    ///< 0/1
    uint8_t                 error;       ///< 0/1
    int32_t                 max_width;   ///< 可用宽度 (列; 0 = 未知)
    AgentxxClientUiToolPart part;
} AgentxxClientUiToolRowRequest;

/// 全量注册表快照: 插件 / 声明项 / 内容 / 插件自建插槽 / 命令 / 快捷键
///
/// 出参 JSON: `{"enabled","state","loaded","error","kind","animationLevel","capabilities",
/// "plugins":[{name,version,description,enabled,path,commands[],interfaces{require,optional}}],
/// "skipped":[{name,reason}],"entries":[{plugin,id,shortId,slot,data,order}],
/// "contents":[{plugin,fullId,id,slot,title,depict,deps,order,rev,hasResult}],
/// "slots":[{plugin,id,kind}],"commands":[{plugin,name,description}],
/// "keybinds":[{plugin,keys,description}]}`
/// - `state` 是 `disabled` / `loading` / `load_failed` / `loaded`: 没启用与启用后创建或加载
///   失败分得开; `error` 是失败原因 (空串 = 没有失败); `loaded` 等价于 `state=="loaded"`
/// - 内容本体不在这里 (可能接近 1 MiB), 用 agentxx_ffi_client_ui_content 单取
/// - 首屏、重连、换会话、收到 `*_changed` / `plugins_loaded` 事件后各取一次
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_snapshot(
    AgentxxFFIAgent* a,
    AgentxxString*   out,
    AgentxxString*   log
);

/// 一份内容的最新结果
///
/// 出参 JSON: `{"found":true,"id","shortId","slot","title","rev","hasResult",
/// "hasContent","documentVersion","hasAnimation","error","json","data"}`
/// - [id] 内容全名 (`plugin.<插件 id>.<短名>`); 给短名时按"唯一命中"解析
/// - `json` 是求值后的界面描述文本 (嵌入方程序自己解析); `data` 是同一次的附带数据
/// - `hasResult` 为 false 表示还没生成出结果, 此时 `json` 为空串 (界面不占位)
/// - `hasContent` 为 true 表示 `json` 是一份有效内容; `error` 是最近一次生成失败的原因
///   (空串 = 没有失败; 失败时 `json` 还是上一次成功那份)
/// - `documentVersion` 每换一份求值后的文档 +1; `hasAnimation` 表示文档里有没有动画
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_content(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    AgentxxString*           out,
    AgentxxString*           log
);

/// 催一次内容生成 (结果一定走事件, 返回值只表示受理)
///
/// 出参 JSON: `{"accepted":true}`
/// - 库内按内容去重: 同一份内容同时只跑一次生成, 正在生成时再催不会重复执行
///   ([force] 预留给以后的强制刷新, 当前不改变去重行为)
/// - 只在"面板首次可见 / 变量变化 / 用户点刷新"时调, 不要每帧调
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_request(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    uint8_t                  force,
    AgentxxString*           out,
    AgentxxString*           log
);

/// 派发一次动作 (按钮 / 控件 / 提交行)
///
/// 出参 JSON: `{"handled":true,"accepted":true,"pending":true,"plugin":"<插件名>","reason":""}`
/// - `handled` 与 `accepted` 同义: 已交给插件 (投递到插件的执行线程), 不是"插件已经处理完";
///   `pending` 在受理后为 true, 插件处理完的动作 (发消息 / toast / 重新生成内容) 照常走事件
/// - `plugin` 是命中的插件名; 没受理时 `handled` / `accepted` / `pending` 都是 false,
///   `reason` 给出原因: `route_or_none` / `disabled` / `no_plugin`
/// - `kind` 为 ROUTE / NONE 时 `reason` 是 `route_or_none` (那两类由嵌入方程序自己处理)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_action(
    AgentxxFFIAgent*              a,
    const AgentxxClientUiAction*  action,
    AgentxxString*                out,
    AgentxxString*                log
);

/// 执行一个 `/` 命令 (命中插件注册的命令就交给它, 不发给模型)
///
/// 出参 JSON: `{"handled":true,"accepted":true,"pending":true,"plugin":"<插件名>","reason":""}`
/// - `plugin` 是注册这条命令的插件; 没命中时 `handled:false`, `reason` 为
///   `unknown_command` / `disabled`
/// - [args_json] 命令参数 (JSON 对象文本; 空 = `{}`); 命令行习惯传 `{"text":"..."}`
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_command(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* name,
    const AgentxxStringView* args_json,
    AgentxxString*           out,
    AgentxxString*           log
);

/// 派发一个快捷键 (交给插件注册的处理函数)
///
/// 出参 JSON: `{"handled":true,"accepted":true,"pending":true,"plugin":"<插件名>","reason":""}`
/// - `plugin` 是注册这个快捷键的插件; 没命中时 `handled:false`, `reason` 为
///   `unknown_keybind` / `disabled`
/// - [keys] 必须是规范化后的组合键描述 (小写、修饰键顺序 ctrl/alt/shift/super,
///   `control`→`ctrl`、`cmd`/`win`/`meta`→`super`、`return`→`enter`), 例如 `ctrl+shift+p`;
///   与注册表快照里的 `keybinds[].keys` 同一格式
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_keybind(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* keys,
    AgentxxString*           out,
    AgentxxString*           log
);

/// 工具行 (折叠头 / 展开体) 的插件内容
///
/// 出参 JSON (折叠头): `{"matched","pending","isDecor","text"}`
/// 出参 JSON (展开体): `{"matched","pending","isDecor","items":[...]}`
/// - `matched` 为 false 表示插件没给内容 → 嵌入方程序用自己的默认渲染
/// - `pending` 为 true 表示这次还没算出来 (本次用 `text` / `items` 里的上一份内容);
///   结果到达时会有 `tool_render_updated` 事件, 届时重新问一次
/// - 结果按 (调用 id, 折叠/展开) 由库缓存, 嵌入方程序不必自己拼缓存键
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_tool_row(
    AgentxxFFIAgent*                        a,
    const AgentxxClientUiToolRowRequest*    request,
    AgentxxString*                          out,
    AgentxxString*                          log
);

/// 上报一个展示区域的尺寸与可见性 (写入 `agentxx.client.regions`，并供定时器的可见性门控使用)
///
/// - [id] 区域归属 id (面板 / Info 段落 / 工具行的 id)
/// - [width]/[height] 可用宽高 (列/行; 0 = 未知)
/// - [visible] 该区域当前是否可见: 不可见时声明了 `pause_when_hidden` 的定时器暂停
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_region(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* id,
    int32_t                  width,
    int32_t                  height,
    uint8_t                  visible,
    AgentxxString*           log
);

/// 上报嵌入方程序自己的连接状态 (写入 `agentxx.client.state` 与 `get_client_state()`)
///
/// - [conn_state] 连接状态: `connecting` / `ready` / `reconnecting` / `stopped`
///   (空 = 未上报, 按 `connecting` 处理; 其它取值回 `AGENTXX_FFI_ERROR_INVALID`)
/// - [startup_progress] 启动进度 (可空)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_client_state(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* conn_state,
    const AgentxxStringView* startup_progress,
    AgentxxString*           log
);

/* ---- 按插槽的内容通道 (挂载点激活 / 取消激活 / 作用域 / 选中 / 路由 / 候选) ----
 *
 * 跨进程界面 (Flutter 等) 用这一组把内容运行时当成插件内容来源: 按挂载点激活插槽,
 * 拿到整份条目后只收变化 (slot_changed 事件), 不再每次去问注册表快照。
 *
 * 与前面几个导出不同, 这一组的函数走“提交 + 应答”: 返回 requestId, 结果经 `EVENT_RESULT`
 * 回来 (op 名在应答的 `op` 字段, 与 `client_ui.*` 同名 op 共用同一份实现)。
 * 原因是内容运行时只在主程序的 client io 线程上修改, 调用线程不能同步等它。
 * 入参校验在受理前完成: 不合法的入参返回错误码且不写 out_request_id, 也不发应答。
 */

/// 一次插槽激活 (跨进程界面按挂载点激活; 每次激活得到自己的句柄)
///
/// 句柄用来改作用域与取消激活; 之后的条目变化经 `AGENTXX_FFI_EVENT_CLIENT_PLUGIN` 的
/// `slot_changed` 事件推送 (只推激活中的插槽, 只带变了的条目与删掉的条目)。
typedef struct AgentxxClientUiActivate {
    uint32_t          struct_size; ///< = sizeof(AgentxxClientUiActivate)
    AgentxxStringView slot;        ///< 插槽全名 (必填; 短名按主程序的插槽目录补全)
    AgentxxStringView ids_json;    ///< 只关心这几个内容全名 (JSON 字符串数组文本; 可空 = 这个插槽全部)
    AgentxxStringView args_json;   ///< 作用域 args (JSON 对象文本; 可空)
    AgentxxStringView values_json; ///< 作用域 values (JSON 对象文本; 可空)
    int64_t           parent;      ///< 嵌套时的外层句柄 (0 = 顶层; 负数非法)
} AgentxxClientUiActivate;

/// 改一次激活的作用域两段 (没给的段保留原值)
typedef struct AgentxxClientUiScopeUpdate {
    uint32_t          struct_size; ///< = sizeof(AgentxxClientUiScopeUpdate)
    int64_t           handle;      ///< `agentxx_ffi_client_ui_activate` 给的句柄 (必填, > 0)
    AgentxxStringView args_json;   ///< 新 args (JSON 对象文本; 空 = 保留原值)
    AgentxxStringView values_json; ///< 新 values (JSON 对象文本; 空 = 保留原值)
} AgentxxClientUiScopeUpdate;

/// 激活一个插槽 (`client_ui.activate`)
///
/// 挂载点创建时调一次, 结束 (销毁) 时用返回的句柄调 `agentxx_ffi_client_ui_deactivate`。
/// 应答的 result: `{handle, slot, valid, slotVersion, items[]}`
/// - `valid` 为 false 表示这次激活不能用 (嵌套超限 / 循环 / 不能嵌): 调用方画回退, `items` 为空
/// - `items` 是这个插槽此刻生效的整份条目 (字段见 ffi.md 4.13); 之后的变化走 `slot_changed`
/// - 未启用客户端插件时回 `{handle:0, valid:false, items:[]}`
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_activate(
    AgentxxFFIAgent*               a,
    const AgentxxClientUiActivate* request,
    uint64_t*                      out_request_id,
    AgentxxString*                 log
);

/// 取消一次激活 (`client_ui.deactivate`)
///
/// 应答的 result: `{slot}` (句柄未知时 `slot` 为空串)。同一句柄重复调用安全。
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_deactivate(
    AgentxxFFIAgent* a,
    int64_t          handle,
    uint64_t*        out_request_id,
    AgentxxString*   log
);

/// 改一次激活的作用域 (`client_ui.update_scope`)
///
/// 应答的 result: `{valid}` (句柄无效时为 false)。改完值后需要重新生成的内容由运行时
/// 按需再请插件生成一次。
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_update_scope(
    AgentxxFFIAgent*                  a,
    const AgentxxClientUiScopeUpdate* request,
    uint64_t*                         out_request_id,
    AgentxxString*                    log
);

/// 设置可选样式插槽当前选中的内容 (`client_ui.set_selected`)
///
/// 应答的 result: `{slot, selected}` (`selected` 是解析后的内容全名; 空 = 都不选)。
/// [item_id] 可给全名或这个插槽上的短名。
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_selected(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* item_id,
    uint64_t*                out_request_id,
    AgentxxString*           log
);

/// 设置页面背景插槽当前所在的路由 (`client_ui.set_route`)
///
/// 应答的 result: `{slot, route}`
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_set_route(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    const AgentxxStringView* route,
    uint64_t*                out_request_id,
    AgentxxString*           log
);

/// 一个插槽上的注册候选 (`client_ui.registrations`)
///
/// 应答的 result: `{slot, items[]}`; 每个候选项是
/// `{itemId, id, plugin, slot, title?, subtitle?, routes?, order, seq, minIntervalMs,
/// inputs[], rev, error?}` (还没生成也能列出来)
AGENTXX_FFI_EXPORT int32_t AGENTXX_FFI_CALL agentxx_ffi_client_ui_registrations(
    AgentxxFFIAgent*         a,
    const AgentxxStringView* slot,
    uint64_t*                out_request_id,
    AgentxxString*           log
);

#pragma pack(pop)

#ifdef __cplusplus
}
#endif

/* ==================== C/C++ 便捷内联函数 ====================
 *
 * 语言链接说明: 本区位于 extern "C" 之外。原因 —— C++ 下含成员函数的
 * struct (AgentxxStringView/AgentxxString) 是与 C 不兼容的类型, 带 C 链接
 * 的函数按值返回它们会触发 MSVC C4190 (warning C4190)。这些 static
 * inline 便捷工具仅供调用方源码内部使用, 不参与跨边界 ABI (无跨 TU
 * 符号); 纯 C 编译下本区等价普通 C 顶层函数 (类型为纯 POD), 语义与
 * 可用性不受影响。
 */

static inline AgentxxStringView agentxx_string_view(const char* s, uint64_t size) {
    AgentxxStringView sv;
    sv.data = s;
    sv.size = size;
    return sv;
}

static inline AgentxxStringView agentxx_string_view_cstr(const char* s) {
    AgentxxStringView sv;
    sv.data = s;
    sv.size = 0;
    if (s != NULL) {
        while (s[sv.size] != '\0') {
            sv.size++;
        }
    }
    return sv;
}

static inline AgentxxString agentxx_string_empty(void) {
    AgentxxString s;
    s.data = NULL;
    s.size = 0;
    return s;
}

#ifdef __cplusplus
static inline void agentxx_ffi_string_free(AgentxxString& str) {
    agentxx_ffi_string_free(&str);
}
#endif

#endif /* AGENTXX_FFI_API_H */
