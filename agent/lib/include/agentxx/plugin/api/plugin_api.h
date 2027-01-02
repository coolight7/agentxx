/// agentxx 插件系统纯 C ABI 约定 (agent 侧业务表 + 插件框架通用部分)
///
/// ════════════════════════════════════════════════════════════════════
/// 架构: COM 风格接口表查询
/// ════════════════════════════════════════════════════════════════════
/// - 明确字节对齐: 全部跨边界 ABI 结构体严格遵循 8 字节对齐 (#pragma pack(push, 8))
/// - 明确基本类型: 统一使用定长基本类型 (int32_t, int64_t, uint64_t)
/// - 明确函数调用约定: 接口表函数指针、入口符号与回调全部显式标注 PLUGINXX_CALL
/// - 结构体传递与返回值规范: 入参用指针, 返回值用出参 + int32_t 状态码
/// - 版本策略: 全局 PLUGINXX_API_VERSION + 每张表四项齐全 (IID / `struct_size` /
///   `version` - `_VERSION` / `_MIN_VERSION` / `_BASELINE_SIZE`), 判定规则与追加策略
///   见 `pluginxx/api/tables.h` 的文件头说明与 docs/zh-cn/design/plugins.md §9
/// - 跨边界结构体 (spec): 填充方填 `struct_size`, 读取方按它 gate (见
///   `agentxx/plugin/api/plugin_spec.h`); 新增可选字段只能加在结构体尾部
/// - 平台判定: 本目录与 `pluginxx/api/**` 是"只给头文件就能用"的 C ABI 接口,
///   因此这些头里的条件编译继续用编译器内置宏 (`_WIN32` / `_MSC_VER` / `__GNUC__`),
///   **不**用主工程构建体系给的 `XX_IS_*_D` (第三方插件不经过本项目的 CMake)
///
/// ════════════════════════════════════════════════════════════════════
/// 归属分层 (插件框架已拆分为 cxx_pluginxx 独立工程)
/// ════════════════════════════════════════════════════════════════════
/// - 插件框架的通用部分 (与主程序业务无关): `pluginxx/api/abi.h` / `pluginxx/api/tables.h`
///   (本头已包含, 插件源码只需包含本头即可拿到全部声明)
/// - **本头只声明 agent 业务表**: 工具 (agentxx.agent.tools)、工具权限声明
///   (agentxx.agent.permission)、会话访问
///   (agentxx.agent.session)、主模型配置 (agentxx.agent.model)、主程序提示词读写
///   (agentxx.agent.prompt)、会话资源贡献 (agentxx.agent.resources)、执行图
///   (agentxx.agent.graph)、agent 类型模板 (agentxx.agent.agent_type)、挂载查询
///   (agentxx.agent.mount)、会话运行时 (agentxx.agent.runtime)、命令表 (agentxx.agent.control)
/// - client 侧业务表见 `agentxx/plugin/api/client_plugin_api.h`
///
/// ════════════════════════════════════════════════════════════════════
/// 调用模型: 表成员一律是**异步操作约定**
/// ════════════════════════════════════════════════════════════════════
/// 绝大多数成员形如
/// ```c
/// PluginxxOperatorHandle*(PLUGINXX_CALL* member)(
///     const PluginxxHost*      host,
///     ... 业务参数 ...,
///     PluginxxOperatorCallback cb,        ///< 完成回调, 可传 NULL (不关心结果)
///     void*                    ud,        ///< 原样回传给 cb
///     PluginxxString*          error_out  ///< 未受理时写原因
/// );
/// ```
/// - 返回 `NULL` = **未受理** (参数错 / 作用域失效 / 实例正在关闭), 原因写进
///   `error_out`, 且 `cb` 不会被调用; 写错参数仍然立刻可见, 不用等一次往返;
/// - 返回非 NULL = 已受理, 结果经 `cb` **恰好一次**交回, 回调在**插件自己的执行线程**
///   发出 (主程序起了独立插件线程时是那条线程, 否则是主程序 io 线程);
///   `payload` 就是旧版出参 `out` 的内容 (JSON / 纯文本 / `1` 与 `0` 等标记), 语义不变;
/// - `status` 取 `PLUGINXX_OPERATOR_OK` / `PLUGINXX_OPERATOR_FAILED` /
///   `PLUGINXX_OPERATOR_CANCELED`; `OK` 时 `payload` 是结果, 其它值时可以是原因;
/// - `cb` 传 `NULL` 时主程序只受理、不回程 (fire-and-forget), 适用于 `show_toast` /
///   `publish_broadcast` / `update_*` / `unregister_*` 一类不关心结果的成员;
/// - 未完成的调用可经 `pluginxx.cancel.op_cancel` 取消 (协作式)。
///
/// 顺序: 同一实例的调用按**受理顺序**执行 (FIFO)。注册类调用必须先 `co_await`
/// (或等回调) 完成再继续,"登记后立刻可见"的语义不变。
///
/// 少数成员保持同步, 只因为它们能在调用方线程当场算完、根本不跨执行体:
/// `agentxx.agent.session.is_canceled` (本地原子标记) 与
/// `pluginxx.scheduler.is_io_thread` (线程本地判定; 有独立插件线程时回答的是
/// "当前线程是不是插件自己的执行线程")。
///
/// C++ 侧消费形态在 `agentxx/plugin/api/agent_plugin_kit.h` (agent 侧) 与 `client_plugin_kit.h` (client 侧):
/// `co_await tableOp(ctx, ...)` / `tableOpCallback(ctx, ..., done)` /
/// `co_await tableOp(...)` (同步等待形态已删除; 本表的结果一律在协程里取)
/// 它会拒绝等待 —— 完成回调要投回那条线程, 而它正阻塞在那里)。
#ifndef AGENTXX_PLUGIN_API_H
#define AGENTXX_PLUGIN_API_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "pluginxx/api/abi.h"
#include "pluginxx/api/tables.h"

#include "agentxx/plugin/api/agentxx_result.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 插件入口符号名 (主程序自定义, 插件框架不再提供) ==================== */
/* 插件框架只定义"主程序怎么交出符号名"的扩展点 (pluginxx/api/entry.h); 符号名属于主程序命名空间。
 *
 * 分组与业务表一致: `<应用名>_<端>_plugin_*` (agent 侧 `agentxx_agent_plugin_*`,
 * client 侧 `agentxx_client_plugin_*`)。create 已合并为"构造 + 注册", 所以没有 start。
 */
#define AGENTXX_AGENT_PLUGIN_SYMBOL_GET_INFO "agentxx_agent_plugin_get_info"
#define AGENTXX_AGENT_PLUGIN_SYMBOL_CREATE   "agentxx_agent_plugin_create"
#define AGENTXX_AGENT_PLUGIN_SYMBOL_STOP     "agentxx_agent_plugin_stop"
#define AGENTXX_AGENT_PLUGIN_SYMBOL_DESTROY  "agentxx_agent_plugin_destroy"
/// 挂载 / 卸载入口 (每个 agent 一次; 缺失 = 本插件无 agent 侧能力)
#define AGENTXX_AGENT_PLUGIN_SYMBOL_MOUNT   "agentxx_agent_plugin_mount"
#define AGENTXX_AGENT_PLUGIN_SYMBOL_UNMOUNT "agentxx_agent_plugin_unmount"

/// agent 业务表 IID: `AGENTXX_TABLE_ID("agent_tools")` → `"agentxx_agent_tools"`
///
/// 与通用表 `<应用名>_plugin_*` 同一套拼法 (下划线), 只是业务表的域名是 `agent`。
#define AGENTXX_TABLE_ID(name) PLUGINXX_TABLE_ID(name)

/// 本 SDK 要求的**最低主程序版本**: 导出宏把它填进 `PluginxxInfo.min_api_version`,
/// 加载时校验 `min_api_version <= 主程序支持的版本` (见 pluginxx/api/entry.h)。
/// agent 侧的代次就是全局 `PLUGINXX_API_VERSION` (由构建配置抬高)。
#define AGENTXX_PLUGIN_MIN_API_VERSION PLUGINXX_MIN_API_VERSION

/// 需要 agent 引用的接口上, 引用缺失/无效/指向已卸载的挂载/序号不匹配
///
/// - 注册类接口返回 `AGENTXX_RESULT_ERROR_NO_AGENT`, 且**不产生任何副作用**;
/// - 典型成因: 在 `start` 里注册 (那时还没有任何挂载), 或保存了上一轮挂载的旧引用。
/// - 返回码表见 `agentxx_result.h` (`AGENTXX_RESULT_OK` / `AGENTXX_RESULT_ERROR_*`)。

#pragma pack(push, 8)

/* ==================== 挂载参数 (每个 agent 一次) ==================== */

/// 主程序侧 agent 挂载参数
///
/// - 字符串均为**借用视图**, 仅在本次调用期间有效; 需要就自己拷进 per-agent 状态;
/// - `config_json` 是本挂载的配置 (加载表 args 与 `plugin.mount[].args` 的合并结果);
/// - `mount_seq` 每次挂载都不同: 同一 `agent_id` 卸载后重新挂载会拿到新序号,
///   上一轮留在插件里的旧引用自动失效。
typedef struct AgentxxPluginAgentMountSpec {
    /// 本结构体字节数 (`sizeof(AgentxxPluginAgentMountSpec)`); `0` = 基线布局
    uint32_t struct_size;
    uint32_t flags; ///< 预留 (0)
    /// agent 标识 (如 "root" / "sub:3" / "ext:qq:1")
    PluginxxStringView agent_id;
    /// agent 展示名 (AgentConfig::agentName)
    PluginxxStringView agent_name;
    /// 工作目录 (绝对路径, UTF-8)
    PluginxxStringView work_dir;
    /// 语言代码 ("zh-cn" / "en")
    PluginxxStringView language;
    /// 当前模型配置 JSON
    PluginxxStringView model_json;
    /// 本挂载的插件配置 JSON (加载 args ⊕ plugin.mount[].args)
    PluginxxStringView config_json;
    /// 主程序内单调递增的挂载序号 (防 id 复用)
    uint64_t mount_seq;
} AgentxxPluginAgentMountSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_AGENT_MOUNT_SPEC_BASELINE_SIZE sizeof(AgentxxPluginAgentMountSpec)

/// 挂载入口 (与 create/stop 同一套操作约定): 同步完成时先 `notify->done(OK)`
/// 再返回 per-agent 状态 (即 mount_ud, 可为 NULL); 失败返回 NULL 并写 `out_error`。
typedef void*(PLUGINXX_CALL* AgentxxPluginAgentMountFn)(
    void*                              plugin_ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    out_error
);

/// 卸载入口 (与 create/stop 同一套约定, **不再用返回值表示成败**):
/// `mount_ud` 就是 mount 的返回值; 只释放该 agent 的状态,
/// 主程序会自动撤销注册 (工具/权限/提示词/能力行/图/资源/事件)。
typedef void(PLUGINXX_CALL* AgentxxPluginAgentUnmountFn)(
    void*                         plugin_ctx,
    void*                         mount_ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               out_error
);

/* ==================== 工具定义 ==================== */

/// 工具结果的两段上报: 正文与元数据分开传, **不要**把两段拼成一段 JSON
///
/// 为什么要分开 (而不是一个 `{text, attachments}` 信封):
/// - 正文是工具的原始输出, 可能是本地代码页的字节 (命令行输出、本地日志),
///   而 JSON 只接受合法 UTF-8 —— 进一次 JSON 序列化, 非法字节就被替换成 U+FFFD,
///   主程序再也无法做编码探测与无损转码;
/// - 正文动辄几百 KB, JSON 转义/反转义是额外的整份内存与 CPU 开销。
///
/// 约定:
/// - `result` = 正文 (对应 `agentxx::util::ToolResult::text`), 原样字节, 允非 UTF-8;
/// - `payload` = 正文以外的结构化元数据 (JSON 对象), 目前是多模态附件
///   `{"attachments":[…]}`; 没有元数据就传 NULL 或空视图, 不产生任何解析开销。

/// 工具完成通知器 (主程序在 `execute_start` 时下发; 工具终结时被调方须【恰好回调一次】)
///
/// - 可从插件的任意线程回调; 主程序内部投递回 io 线程
/// - `status` 取 `PLUGINXX_OPERATOR_OK` / `FAILED` / `CANCELED`;
///   `FAILED` 时正文只写错误内容, 不加 `[Error: …]` 前缀 (主程序统一排版)
/// - 三个字符串视图都是只读借用, 仅在本次回调期间有效
/// - 三选一都能用: 普通工具用 `done`; 插件 SDK 在只有一段可用的位置用
///   `done_text` / `done_frame` (两个都在主程序侧实现, 插件直接挂函数指针即可)
typedef struct AgentxxPluginToolNotify {
    /// 两段完成 (正文 + 元数据) —— 常规用法
    void(PLUGINXX_CALL* done)(
        void*                     host_ud,
        int32_t                   status,
        const PluginxxStringView* result,
        const PluginxxStringView* payload
    );
    /// 只有正文的完成 (元数据为空)
    /// - 签名与 `PluginxxOperatorNotify.done` 完全一致, 因此可以整接插给
    ///   插件框架的协程根 (那里只传一段): 典型用法见 SDK 的 `tool` (Task 型工具)
    void(PLUGINXX_CALL* done_text)(
        void*                     host_ud,
        int32_t                   status,
        const PluginxxStringView* result
    );
    /// 整帧完成: `frame` 是工具 SDK 拼好的两段帧 (见 `agentxx/plugin/tool_result_frame.h`)
    /// - 同样与 `PluginxxOperatorNotify.done` 签名一致, 给受控轮询工具的根直接挂上
    ///   (那个根也只能传一段字符串, 由 SDK 在插件侧把两段拼成帧)
    /// - 普通插件不需要它
    void(PLUGINXX_CALL* done_frame)(
        void*                     host_ud,
        int32_t                   status,
        const PluginxxStringView* frame
    );
    void* host_ud;
} AgentxxPluginToolNotify;

/// 工具调用完成回调 (插件互调 `call_tool` 使用; 两段含义同上)
/// - 主程序保证在**调用方** io 线程派发, 且只派发一次
/// - 字符串视图只读借用, 仅本次回调内有效
typedef void(PLUGINXX_CALL* AgentxxPluginToolCallback)(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* result,
    const PluginxxStringView* payload
);

#define AGENTXX_PLUGIN_TOOL_FLAG_NONE         0
#define AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY (1 << 0) ///< 输出超限时自动压缩 (经 share_store 卸载)
/// 该工具的执行体可与其他声明了本标志的工具**并发执行**
/// - 只应给"只读、不写会话、不改插件内部共享状态"的工具置位; 未置位=独占
///   (写文件、命令执行、交互询问类工具必须保持独占)
/// - 并发只发生在同一条 assistant 消息声明的工具调用之间, 结果仍按声明顺序写回
/// - 主程序侧并发上限见 [AgentConfig::toolParallelMaxConcurrency]
#define AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE (1 << 1)
/// 连续相同调用重复检查 (与内置工具 [agentxx::tools::XXToolBase::repeatCallCheck] 同语义)
/// - 置位: 同一 llm <-> tool 交替链内 (无用户消息打断) 连续多次 (阈值
///   [AgentConfig::toolcallRepeatCheckThreshold], 默认 5 次) 相同工具 + 相同参数
///   调用时, 主程序经用户确认通道询问, 确认后才继续执行, 拒绝则中止本次调用
/// - 未置位 = 关闭 (默认): 只给"模型可能以同一参数反复调用"的工具置位
#define AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK (1 << 2)
/// 启动方式: 只能直接调用, 不能经 `agentxx_async_run` 放后台
/// - 同时置位 SYNCHRONOUS_ONLY 与 ASYNCHRONOUS_ONLY 时按 SYNCHRONOUS_ONLY 处理
#define AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY (1 << 3)
/// 启动方式: 只能经 `agentxx_async_run` 放后台, 模型直接调用被拒绝
/// - 两个启动方式位都未置位 = both (直接调用与放后台都可以, 默认)
#define AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY (1 << 4)

/// 工具调用上下文 (一次工具调用的入参侧; 供 `execute_start_invoke` 使用)
///
/// 与 `execute_start` 的区别: 除参数/会话/调用 id 以外, 还带入**调用期上下文**
/// (会话工作目录 / 插件参数), 插件不必再为拿运行上下文去查表 —— 那是一次表调用,
/// 会占住插件执行线程。
///
/// - 所有视图只在本次调用期间有效 (主程序的下一次调用可能重用同一块缓冲)
/// - `struct_size` 由主程序填写; 以后追加字段时读取方先用
///   `agentxx::plugin::specSizeOk<AgentxxPluginToolInvoke>` 判定
typedef struct AgentxxPluginToolInvoke {
    uint32_t struct_size;
    uint32_t _reserved; ///< 8 字节补齐

    const PluginxxStringView* args_json;    ///< 工具参数 JSON
    const PluginxxStringView* session_id;   ///< 会话 id (可为空视图)
    const PluginxxStringView* tool_call_id; ///< 工具调用 id
    /// 会话生效的工作目录 (空视图 = 未提供: 主程序未配置工作目录或解析失败)
    const PluginxxStringView* work_dir;
    /// 插件参数 JSON (实例级; 无参数时为 `{}`)
    const PluginxxStringView* plugin_args;
    /// 完成通知器 (恰好回调一次)
    const AgentxxPluginToolNotify* notify;
} AgentxxPluginToolInvoke;

typedef struct AgentxxPluginToolSpec {
    /// 本结构体字节数 (`sizeof(AgentxxPluginToolSpec)`); `0` = 基线布局
    /// - 以后往尾部追加可选字段时, 主程序读该字段前先用
    ///   `agentxx::plugin::specHas<&AgentxxPluginToolSpec::字段>(spec->struct_size)` 判定
    uint32_t           struct_size;
    uint32_t           _reserved; ///< 8 字节补齐
    PluginxxStringView name; ///< 须全局唯一 (与内置工具/MCP 工具同名将注册失败)
    PluginxxStringView description;
    PluginxxStringView parameters_json; ///< JSON Schema 字符串 (json object)

    /// 启动执行 (【主程序 io 线程调用】, 非阻塞; 操作约定):
    /// - 入参均为指针传递 (只读借用, 仅本次调用有效)
    /// - 结果分两段上报 (正文 + 元数据), 见 [AgentxxPluginToolNotify]:
    ///   快同步工具算完 → `notify->done(PLUGINXX_OPERATOR_OK, &result_sv, &payload_sv)`
    ///   → 返回 NULL
    /// - 锚定协程/自管异步: 创建/挂起任务 → 返回 op 句柄
    /// - 失败: 返回 NULL 且 *error_out 输出错误 (跨边界堆分配字符串, host->alloc 分配)
    void*(PLUGINXX_CALL* execute_start)(
        void*                          user_data,
        const PluginxxStringView*      args_json,
        const PluginxxStringView*      session_id,
        const PluginxxStringView*      tool_call_id,
        const AgentxxPluginToolNotify* notify,
        PluginxxString*                error_out
    );
    /// 协作式取消请求 (io 线程, 非阻塞; 不可取消可留 NULL)
    void(PLUGINXX_CALL* execute_cancel)(void* user_data, void* op);

    void*   user_data;
    int64_t default_timeout_ms; ///< 0 = 不限制 (定长 64 位整型)
    int32_t flags;              ///< AGENTXX_PLUGIN_TOOL_FLAG_*

    /// 启动执行 (带调用期上下文)
    /// - 与 `execute_start` 二选一即可; 两个都填时主程序**优先用本项**
    /// - 入参 [AgentxxPluginToolInvoke] 已含参数/会话/调用 id, 因此不必再用旧签名
    /// - 完成协议与 `execute_start` 完全一致 (返回 op 句柄或 NULL + error_out)
    void*(PLUGINXX_CALL* execute_start_invoke)(
        void*                          user_data,
        const AgentxxPluginToolInvoke* invoke,
        PluginxxString*                error_out
    );
} AgentxxPluginToolSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_TOOL_SPEC_BASELINE_SIZE offsetof(AgentxxPluginToolSpec, execute_start_invoke)

/* ==================== 接口表: 工具 (agentxx.agent.tools) ==================== */

#define AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS             AGENTXX_TABLE_ID("agent_tools")
/// v2: 全部成员增加 `agent` 参数; 删除 `op_cancel` (统一用 `pluginxx.cancel` 的取消)
/// v3: 工具结果的成败由最终通知的状态位表达 (`PLUGINXX_OPERATOR_OK`/`FAILED`/`CANCELED`),
///     结果文本只给模型读 —— 插件不要再把 `[Error: ...]` 之类前缀写进 payload,
///     失败时只给错误内容 (主程序统一排版); 布局未变 (基线不变)
/// v4: 工具结果改成**两段上报** (`result` 正文 + `payload` 元数据), 完成通知器由
///     `PluginxxOperatorNotify` 换成 [AgentxxPluginToolNotify], 插件互调回调换成
///     [AgentxxPluginToolCallback]; 成员顺序不变, 但两处签名变了 = 破坏性改动
///     (旧插件重建后才能加载; 全局 API 代次同步 +1)
/// v5: `register_tool` / `unregister_tool` 改成异步操作约定 (见 plugin_api.h 文件头);
///     `call_tool_async` 更名为 `call_tool` (异步已是默认, 名字不再带后缀);
///     基线与最低版本重置
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_VERSION     5
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_MIN_VERSION 5
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_BASELINE_SIZE sizeof(AgentxxPluginToolsInterface)

typedef struct AgentxxPluginToolsInterface {
    int32_t  version;     ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_TOOLS_VERSION
    uint32_t struct_size; ///< 主程序填 sizeof(AgentxxPluginToolsInterface) 或更大的已知表长

    /// 注册工具 (**异步**)
    /// - `agent` 必须非空 (引用无效时不受理);
    /// - `spec` 里的字符串视图只在本次调用期间有效, 主程序先拷贝再执行;
    /// - 完成时工具已生效, 处于同一事件循环里的后续查询能查到它。
    ///
    /// `status` = `PLUGINXX_OPERATOR_OK` 表示成功; 失败时 `payload` 给原因
    /// (重名 `ERROR_CONFLICT` / 参数非法 `ERROR_ARG` / 没有挂载 `ERROR_NO_AGENT` 的名字)
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_tool)(
        const PluginxxHost*          host,
        const PluginxxScopeRef*      agent,
        const AgentxxPluginToolSpec* spec,
        PluginxxOperatorCallback     cb,
        void*                        ud,
        PluginxxString*              error_out
    );
    /// 注销工具 (**异步**; 按名称, 只允许注销本挂载注册的工具)
    /// - 完成时工具已从注册表移除
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_tool)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- 插件互调: 完成回调形 ---- */
    /// 调用该 agent 工具表里的一个工具 (异步; 取消用 `pluginxx.cancel.op_cancel`)
    /// - 结果按两段给 `cb` (正文 + 元数据), 与工具自己的上报形状一致
    PluginxxOperatorHandle*(PLUGINXX_CALL* call_tool)(
        const PluginxxHost*        host,
        const PluginxxScopeRef*    agent,
        const PluginxxStringView*  name,
        const PluginxxStringView*  args_json,
        const PluginxxStringView*  session_id,
        AgentxxPluginToolCallback  cb,
        void*                      ud,
        PluginxxString*            error_out
    );
} AgentxxPluginToolsInterface;

/* ==================== 接口表: 命令 (agentxx.agent.control) ==================== */

/// 为什么要这张表: 命令有名字、参数结构、安全级别与统一信封, 与工具 (给模型调) 和
/// capability (取值) 都不是一类。插件既需要把自己的功能开放给脚本 / MCP / 命令行,
/// 也需要触发一条动作 (包括别的插件注册的命令)。
///
/// 注册进去的命令与内置命令同表、同参数检查、同安全级别、同答复信封;
/// 只允许根 agent 在 `mount` 回调里注册 (与工具、权限、提示词一致)。
#define AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL             AGENTXX_TABLE_ID("agent_control")
#define AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_VERSION     1
#define AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_MIN_VERSION 1
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_BASELINE_SIZE sizeof(AgentxxPluginControlInterface)

/// 安全级别: 默认本机与远程都能调 (远程要令牌范围够)
#define AGENTXX_PLUGIN_COMMAND_SAFETY_REMOTE_SAFE 0
/// 安全级别: 只接受本机来源 (远程一律 `permission_denied`)
#define AGENTXX_PLUGIN_COMMAND_SAFETY_LOCAL 1

/// 出口位 (按位或): 命令能从哪些地方调到
#define AGENTXX_PLUGIN_COMMAND_FACE_HTTP   (1u << 0)
#define AGENTXX_PLUGIN_COMMAND_FACE_MCP    (1u << 1)
#define AGENTXX_PLUGIN_COMMAND_FACE_FFI    (1u << 2)
/// 插件互调位: 不能去掉, 否则插件之间没法互相配合
#define AGENTXX_PLUGIN_COMMAND_FACE_PLUGIN (1u << 3)
#define AGENTXX_PLUGIN_COMMAND_FACE_ALL                                              \
    (AGENTXX_PLUGIN_COMMAND_FACE_HTTP | AGENTXX_PLUGIN_COMMAND_FACE_MCP              \
     | AGENTXX_PLUGIN_COMMAND_FACE_FFI | AGENTXX_PLUGIN_COMMAND_FACE_PLUGIN)

/// 命令完成回调 (`call_command` 用)
///
/// - `status` = `PLUGINXX_OPERATOR_OK` 表示命令执行完毕, 业务结果看信封里的 `ok`;
/// - `PLUGINXX_OPERATOR_FAILED` 表示命令没执行 (名字不存在 / 参数不合法 / 来源不允许),
///   原因在信封的 `error` 里;
/// - `PLUGINXX_OPERATOR_CANCELED` 表示被取消, 或命令所在的 agent 正在收尾;
/// - `result_json` 是 CLI 信封 (`{"ok":true,"cmd":"…","runtimeId":"…","data":{…}}`)。
/// 同步回答命令时返回的句柄
///
/// `AgentxxPluginCommandExecute` 用"是否为 NULL"区分受理与否; 已经当场回答完 (还没有
/// 返回就调了 `cb`) 时没有可取消的操作, 返回这个哨兵值即可。主程序只判空, 不解引用。
#define AGENTXX_PLUGIN_COMMAND_SYNC_HANDLE \
    ((PluginxxOperatorHandle*) (uintptr_t) 1)

typedef void (PLUGINXX_CALL* AgentxxPluginCommandCallback)(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* result_json
);

/// 命令的执行体 (`execute` 成员; 插件自己决定在哪个线程 / 怎么异步)
/// - 返回 NULL = 没受理: 命令按 `internal` 失败, `error_out` 的内容带进信封的
///   `error.message`;
/// - 受理后 `cb` **恰好一次** (在插件自己的线程上);
typedef PluginxxOperatorHandle*(PLUGINXX_CALL* AgentxxPluginCommandExecute)(
    void*                     user_data,
    const PluginxxStringView* args_json,
    const PluginxxStringView* context_json,
    AgentxxPluginCommandCallback cb,
    void*                     cb_ud
);

/// 一条命令的注册内容
/// - 字符串视图只在本次调用期间有效, 主程序先拷贝再执行;
/// - `target_json` 为空时必须给 `execute`
typedef struct AgentxxPluginCommandSpec {
    /// `sizeof(AgentxxPluginCommandSpec)`; 0 = 基线布局
    uint32_t struct_size;
    uint32_t _reserved;

    /// 短名 (如 `messages.list`); 对外全名是 `plugin.<插件 id>.<短名>`
    PluginxxStringView name;
    /// 一行说明 (出现在命令表与 MCP 工具描述里)
    PluginxxStringView summary;
    /// 参数结构 (JSON Schema 片段; 空视图 = 不带参数)
    PluginxxStringView params_json;
    /// 安全级别 (`AGENTXX_PLUGIN_COMMAND_SAFETY_*`)
    int32_t safety;
    /// 出口位 (`AGENTXX_PLUGIN_COMMAND_FACE_*` 的按位或; 0 = 全部出口)
    uint32_t faces;
    /// 非 0: 在 MCP 里单独成一个工具 (否则只经通用入口调)
    int32_t mcp_tool;
    /// 谁执行: 把已有的能力或广播直接暴露成命令 (二选一, 空 = 用 `execute`)
    /// - `{"kind":"capability","id":"agentxx.xxx"}`
    /// - `{"kind":"broadcast","id":"plugin.<插件 id>.<频道>"}`
    PluginxxStringView target_json;

    AgentxxPluginCommandExecute execute;
    void*                       execute_ud;
    /// 命令默认超时毫秒 (0 = 用主程序默认等待上限; <0 = 不限)
    int64_t timeout_ms;
} AgentxxPluginCommandSpec;

/// 一次命令调用 (与 HTTP `/cli` 的三种请求体一致)
typedef struct AgentxxPluginCommandRequest {
    uint32_t struct_size;
    uint32_t _reserved;

    /// 命令名 (与下面三者选一)
    PluginxxStringView cmd;
    /// 参数 JSON 对象
    PluginxxStringView args_json;
    /// 深链接写法 (`agentxx://send/?text=…`)
    PluginxxStringView uri;
    /// 命令行写法 (`["send","hello"]`)
    PluginxxStringView argv_json;
    /// 要落在哪个会话 (空 = 控制面的默认会话)
    PluginxxStringView session_id;
    /// 超时毫秒 (0 = 用命令自己的默认: `input.send` 一类没有上限)
    int64_t timeout_ms;
} AgentxxPluginCommandRequest;

/// 命令表 (agentxx.agent.control)
typedef struct AgentxxPluginControlInterface {
    int32_t  version;     ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_CONTROL_VERSION
    uint32_t struct_size; ///< 主程序填 sizeof(AgentxxPluginControlInterface)

    /// 注册一条命令 (**异步**)
    /// - 完成时命令已生效, 随后 `call_command` 能查到它;
    /// - 短名只允许小写字母、数字、`_` 与 `.`, 不能带 `plugin.` 前缀;
    /// - 不能覆盖内置命令; 同一 agent 里短名重复回 `ERROR_CONFLICT`;
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_command)(
        const PluginxxHost*             host,
        const PluginxxScopeRef*         agent,
        const AgentxxPluginCommandSpec* spec,
        PluginxxOperatorCallback        cb,
        void*                           ud,
        PluginxxString*                 error_out
    );

    /// 注销本挂载注册的命令 (**异步**; 按全名或短名)
    /// - 只能注销自己注册的: 别家的命令回 `ERROR_NOT_OWNER`
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_command)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 调用一条命令 (**异步**; 内置命令与插件命令同一个入口)
    /// - 来源记为 `plugin.<插件 id>`, 等同本机来源 (审计里查得到是谁发的);
    /// - 嵌套深度上限 8; 插件命令重入自身回 `permission_denied`;
    /// - 取消用 `pluginxx.cancel` 的 `op_cancel`
    PluginxxOperatorHandle*(PLUGINXX_CALL* call_command)(
        const PluginxxHost*                host,
        const PluginxxScopeRef*            agent,
        const AgentxxPluginCommandRequest* request,
        AgentxxPluginCommandCallback       cb,
        void*                              ud,
        PluginxxString*                    error_out
    );
} AgentxxPluginControlInterface;

/* ==================== 接口表: 工具权限声明 (agentxx.agent.permission) ==================== */

#define AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION             AGENTXX_TABLE_ID("agent_permission")
/// v2: 全部成员增加 `agent` 参数 (权限中间件与工作区都是 per-agent)
/// v3: 全部成员改成异步操作约定 (`check_paths` 的判定数组经 `payload` 以 JSON 数组交回);
///     基线与最低版本重置
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION     3
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_MIN_VERSION 3
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_BASELINE_SIZE sizeof(AgentxxPluginPermissionInterface)

/// 权限作用域 (读/写各自一套规则表, 互不影响)
#define AGENTXX_PLUGIN_PERMISSION_SCOPE_READ  1
#define AGENTXX_PLUGIN_PERMISSION_SCOPE_WRITE 2

/// 权限目标来源
#define AGENTXX_PLUGIN_PERMISSION_TARGET_NONE 0 ///< 无目标 (仅工具级判定)
#define AGENTXX_PLUGIN_PERMISSION_TARGET_PATH 1 ///< 参数值为路径 (按会话工作目录规范化后匹配规则)
#define AGENTXX_PLUGIN_PERMISSION_TARGET_TEXT 2 ///< 参数值为普通文本 (如命令/网址; 原样匹配规则)

/// 路径权限判定结果 (check_paths 出参; 三态)
#define AGENTXX_PLUGIN_PERMISSION_DECISION_DENY  0 ///< 已明确拒绝 (黑名单/记住的拒绝/写边界)
#define AGENTXX_PLUGIN_PERMISSION_DECISION_ALLOW 1 ///< 已明确允许 (白名单/工作目录/完全授权等)
#define AGENTXX_PLUGIN_PERMISSION_DECISION_ASK   2 ///< 未获批准 (本查询不发起询问)

/// 工具权限声明 (插件在注册工具后为自身工具声明权限限制; 由主程序统一判定)
typedef struct AgentxxPluginToolPermissionSpec {
    /// 目标工具名 (须为本实例已注册的工具)
    PluginxxStringView tool_name;
    /// 权限作用域 (AGENTXX_PLUGIN_PERMISSION_SCOPE_*)
    int32_t scope;
    /// 权限目标来源 (AGENTXX_PLUGIN_PERMISSION_TARGET_*)
    int32_t target_kind;
    /// 目标参数名 (工具 args JSON 中的字段名; TARGET_NONE 时可留空)
    /// - 目标值按**参数实际 JSON 类型**处理: 字符串视为单个目标, 数组则逐项判定
    ///   (无需声明形态)
    PluginxxStringView target_arg;
    /// 本结构体字节数 (sizeof(AgentxxPluginToolPermissionSpec)); 0 = 基线布局
    uint32_t struct_size;
    uint32_t _reserved; ///< 8 字节补齐
    /// 权限分类文本 (权限询问卡片上显示; 留空则按作用域生成)
    PluginxxStringView category;
} AgentxxPluginToolPermissionSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_TOOL_PERMISSION_SPEC_BASELINE_SIZE sizeof(AgentxxPluginToolPermissionSpec)

/// 路径权限批量查询入参 (check_paths; 三态判定, 不发起询问)
typedef struct AgentxxPluginPermissionPathQuery {
    /// 本结构体字节数 (sizeof(AgentxxPluginPermissionPathQuery)); 0 = 基线布局
    uint32_t struct_size;
    /// 权限作用域 (AGENTXX_PLUGIN_PERMISSION_SCOPE_READ / _WRITE)
    int32_t scope;
    /// paths 元素个数 (须 > 0 且不超过主程序上限)
    int32_t  path_count;
    uint32_t _reserved; ///< 8 字节补齐
    /// 会话 (解析会话工作目录与工作区隔离边界; 可为空, 为空时按进程工作目录解析)
    PluginxxStringView session_id;
    /// 待查路径数组 (只读借用, 仅本次调用有效): 绝对路径优先; 相对路径按会话工作目录解析
    const PluginxxStringView* paths;
} AgentxxPluginPermissionPathQuery;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_PERMISSION_PATH_QUERY_BASELINE_SIZE sizeof(AgentxxPluginPermissionPathQuery)

typedef struct AgentxxPluginPermissionInterface {
    int32_t version;      ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_PERMISSION_VERSION
    uint32_t struct_size; ///< 主程序填 sizeof(AgentxxPluginPermissionInterface) 或更大的已知表长

    /// 声明工具权限限制 (**异步**; 工具注册后调用, 同工具重复声明为覆盖)
    /// - 未声明的工具不参与权限判定 (直接放行); 声明后由主程序按权限规则
    ///   (白/黑名单、permission.mode、记住的选择、工作区隔离) 统一判定
    /// - 权限声明属于附加能力: 主程序未加载权限中间件时完成回调给失败, 插件可忽略
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_tool_permission)(
        const PluginxxHost*                    host,
        const PluginxxScopeRef*                agent,
        const AgentxxPluginToolPermissionSpec* spec,
        PluginxxOperatorCallback               cb,
        void*                                  ud,
        PluginxxString*                        error_out
    );
    /// 撤销工具权限声明 (**异步**; 工具注销/插件禁用/卸载时由主程序自动撤销, 一般无需手动调用)
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_tool_permission)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* tool_name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 批量查询路径权限判定 (**异步**; advisory, 只读已生效规则)
    /// - **不发起权限询问、不产生中断、不弹任何界面、不做阻塞等待**: 纯只读判定,
    ///   用于支持模式/前缀参数的插件工具 (如 glob/grep) 在枚举出实际路径后逐项过滤
    /// - 判定规则与工具调用权限检查一致 (工作区隔离 → 配置拒绝 → 会话有效授权策略
    ///   → 规则表 → noRuleOperator); 区别仅在于"应询问(INTERRUPT)"以 ASK 返回而不询问
    /// - 工具侧建议: DENY 丢弃; ASK 表示"未获批准"同样不应访问 (按未批准处理)
    /// - 单次批量不宜过大, 建议按需分批 (如 512 项)
    ///
    /// 完成时 `payload` 是**判定数组的 JSON 文本** (与 `paths` 等长、顺序一致),
    /// 元素为 `AGENTXX_PLUGIN_PERMISSION_DECISION_*` 的十进制值, 如 `[1,0,2]`。
    /// `status` 非 OK 时调用方应跳过过滤, 按原行为处理
    PluginxxOperatorHandle*(PLUGINXX_CALL* check_paths)(
        const PluginxxHost*                     host,
        const PluginxxScopeRef*                 agent,
        const AgentxxPluginPermissionPathQuery* query,
        PluginxxOperatorCallback                cb,
        void*                                   ud,
        PluginxxString*                         error_out
    );
} AgentxxPluginPermissionInterface;

/* ==================== 接口表: 会话访问 (agentxx.agent.session) ==================== */

/* ==================== 接口表: 会话访问 (agentxx.agent.session2) ==================== */

/// v5 (`agent_session`) 与其后的重建版本都已取代: 共享存储两个成员先增加了作用域与
/// 命名空间参数 (`agent_session2`), 随后随"存储只属于会话"删掉了 `scope` 参数
/// (`agent_session3`); 改签名按规则必须换 IID。
#define AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION             AGENTXX_TABLE_ID("agent_session3")
/// v2: 全部成员增加 `agent` 参数 (会话属于某个 agent)
/// v3: 表尾追加会话工作目录与"是否已取消"查询 (原在插件框架通用表里的业务成员);
///     基线随本代重置为完整布局
/// v4: 改成异步操作约定 (`get_share_store` / `emit_message_tip` /
///     `add_share_store` / `get_session_work_dir`); `is_canceled` 保持同步
///     (本地原子标记, 任意线程直接读); 基线与最低版本重置
/// v5: 补齐会话消息读写 —— 删除 `emit_message_tip` (提示消息改用
///     `append_view_messages` 写一条 tip 角色消息), 表尾追加展示历史与 LLM 上下文的
///     `get` / `count` / `set` / `append` / `update` 十项; 原 `agentxx.agent.context`
///     表的 `get_messages` / `messages_count` 并入这里 (该表已删除);
///     基线与最低版本重置 (删成员属于破坏性改动)
/// v6: 共享存储只属于会话 —— 删掉 `get_share_store` / `add_share_store` 的 `scope`
///     参数 (改签名按规则换 IID, 基线随本代重置为完整布局)
/// v7: 表尾追加会话临时目录查询 (`get_session_temp_dir`); 基线改为
///     `offsetof(第一个追加成员)`
/// v8: 表尾追加会话控制 7 项 (`list_sessions` / `focus_session` / `unfocus_session` /
///     `submit_input` / `cancel_session` / `query_session` / `run_agent_session`);
///     读取这些成员须用 `interfaceHas`
#define AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_VERSION     3
#define AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_MIN_VERSION 1
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_BASELINE_SIZE \
    offsetof(AgentxxPluginSessionInterface, get_session_temp_dir)

typedef struct AgentxxPluginSessionInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_SESSION_VERSION
    uint32_t struct_size;

    /// 读取共享存储条目 (**异步**)
    /// - `ns` 取值 `tool` / `call` / `input` / `event` (空 = `tool`)
    /// - 内容属于 `session_id` 这个会话; 同一个 id 在不同会话里是不同内容
    /// - 成功时 `payload` 是条目正文; 条目不存在时
    ///   `status = PLUGINXX_OPERATOR_FAILED` 并给出原因文本
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_share_store)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* ns,
        int64_t                   id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 写一条共享存储条目 (**异步**; 成功时 `payload` 是十进制 id)
    ///
    /// `ns` 同上 (空值按 `tool`)。旧版直接返回 `int64_t` id (失败 `-1`); 现在经回调
    /// 正文交回, 用 `TableOpResult::integer(-1)` 读。
    PluginxxOperatorHandle*(PLUGINXX_CALL* add_share_store)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* ns,
        const PluginxxStringView* content,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// (v3) 指定会话生效的工作目录 (**异步**; 成功时 `payload` 是绝对路径):
    /// - `agent` 必须非空 (引用无效时入口返回 NULL 并记警告): 会话属于某个 agent
    /// - session_id 非空: 会话级覆写优先 (worktree 绑定), 未设置时回退主程序默认工作目录
    /// - session_id 为空: 返回解析后的默认会话工作目录
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_session_work_dir)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// (v3) 查询会话当前轮次是否已取消 (**同步**; advisory 定位, 权威通知始终是取消回调):
    /// - 保留同步: 主程序在开轮时把取消令牌登记进一份跨线程快照, 这里读的就是
    ///   那份快照 + 令牌自己的原子标志 —— 任意线程直接读, 不跨执行体、不产生等待
    /// - `agent` 必须非空 (引用无效返回 0 并记警告)
    /// - 返回 1 已取消 / 0 未取消
    int32_t(PLUGINXX_CALL* is_canceled)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* thread_id
    );

    /* ---- (v5) 展示历史 (view messages: 客户端看到的那份) ----
     *
     * 消息形态 = `ViewMessage` 的 JSON: `id` / `role` (user|assistant|thinking|
     * system|tool|tip|interrupt|event) / `text` / `startTimeMs` / `durationMs` /
     * `collapsed` / `source`, 以及角色专属子结构 (`tool` / `tip` / `think` /
     * `interrupt` / `attachments`); 与 wire 同步里的消息是同一形态。
     *
     * 写入约束:
     * - 视觉为空的消息 (`hasVisibleContent` 为假: 只有空白/零宽字符且无附件) 被丢弃,
     *   与主程序自己的写入侧同一判据 —— 否则会在消息列表里留下空白行;
     * - `id` 由会话分配 (`msg_000001` 递增), 写入时传的 `id` 被忽略;
     * - 提示消息 = `{"role":"tip","text":"…","tip":{"tip_level":"info"}}`;
     * - 写入后主程序立即广播增量 (`insert_message` / `update_message`) 给已连接的
     *   客户端; `set_view_messages` 是整段替换, 客户端按一次完整同步重建副本。
     */

    /// 读取会话展示历史 (**异步**; 完成时 `payload` 是 ViewMessage JSON 数组文本)
    /// - 全量返回 (含已从内存窗口淘汰、仍在会话库里的历史行)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_view_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 展示历史条数 (**异步**; `payload` 是十进制整数文本)
    /// - 只取条数时用它, 避免为读一个数字拉取整段历史
    PluginxxOperatorHandle*(PLUGINXX_CALL* count_view_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 整段替换展示历史 (**异步**; `payload` 是分配到的 id 数组文本, 与入参同序)
    /// - 旧行从会话库删除后按入参顺序重写, id 全部重新分配
    /// - 正在输出一段未定稿内容 (直播槽非空) 时按失败交回: 覆盖会让定稿那段接错位置
    PluginxxOperatorHandle*(PLUGINXX_CALL* set_view_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 追加多条展示历史消息 (**异步**; `payload` 是分配到的 id 数组文本, 与入参同序)
    PluginxxOperatorHandle*(PLUGINXX_CALL* append_view_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 按 id 更新多条展示历史消息 (**异步**)
    /// - `messages_json` 是对象数组, 每个元素带 `id` 与要改的字段
    ///   (按整条消息替换语义: 没给的字段回到默认值, 建议先 get 再改);
    /// - 完成时 `payload` 是 `{"updated":N,"missing":["id",…]}` —— 找不到的 id
    ///   不算失败 (可能已随历史改写消失), 调用方据 `missing` 自行处理
    PluginxxOperatorHandle*(PLUGINXX_CALL* update_view_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- (v5) LLM 上下文 (view messages 之外的另一份: 真正发给模型的那个数组) ----
     *
     * 消息形态 = `ChatMessage` 的 JSON: `role` (user|assistant|tool|system) /
     * `content` / `tool_calls` / `tool_call_id` / `tool_name` / `tool_status` /
     * `image_urls` / `audio_urls` / `video_urls` / `reasoning_content` / `extra` 等。
     *
     * 读时每条多一个 `id` (`llm_000001` 递增), 写时忽略; id 只在进程内稳定
     * (不写入数据库, 重启后按加载顺序重新分配)。
     *
     * 写入相当于直接改会话上下文: 主程序不做结构校验 (tool_calls 与 tool 结果是否
     * 配对、是否有 system 开头等由插件自己负责)。写入后下一轮模型调用就能看到。
     */

    /// 读取会话 LLM 上下文 (**异步**; `payload` 是 ChatMessage JSON 数组文本, 每条带 `id`)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_llm_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// LLM 上下文条数 (**异步**; `payload` 是十进制整数文本)
    PluginxxOperatorHandle*(PLUGINXX_CALL* count_llm_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 整体替换 LLM 上下文 (**异步**; `payload` 是分配到的 id 数组文本, 与入参同序)
    /// - 入参里带的 `id` 被忽略, 所有消息重新分配
    PluginxxOperatorHandle*(PLUGINXX_CALL* set_llm_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 追加多条 LLM 上下文消息 (**异步**; `payload` 是分配到的 id 数组文本, 与入参同序)
    PluginxxOperatorHandle*(PLUGINXX_CALL* append_llm_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 按 id 更新多条 LLM 上下文消息 (**异步**)
    /// - `messages_json` 是对象数组, 每个元素带 `id` 与整条新消息内容;
    /// - 完成时 `payload` 是 `{"updated":N,"missing":["id",…]}` —— 找不到的 id
    ///   不算失败 (可能已被压缩换掉), 调用方据 `missing` 自行处理
    PluginxxOperatorHandle*(PLUGINXX_CALL* update_llm_messages)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* messages_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- (v7) 会话临时目录 ---- */

    /// 指定会话的临时目录 (**异步**; 成功时 `payload` 是绝对路径):
    /// - 路径 `{系统临时目录}/agentxx/{会话 ID}/`, 目录段按会话 id 清洗规则处理
    ///   (空 id 记为 `default`); 与系统提示词里的 Temp 目录是同一个
    /// - **只拼路径不建目录**: 写入方自己建父目录 (转换类插件在临时目录下再分一层子目录)
    /// - `agent` 必须非空 (引用无效时入口返回 NULL 并记警告)
    /// - 插件把自己的中间产物放这里: 目录随会话临时空间清理, 不用自己删旧文件
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_session_temp_dir)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- (v8) 会话控制: 列表 / 关注 / 输入 / 取消 / 查询 / 运行 ----
     *
     * 七项都追加在表尾: 旧主程序按 `struct_size` 不覆盖这些成员, 插件读取前须用
     * `interfaceHas<&AgentxxPluginSessionInterface::成员>(iface)` 判定。
     * 全部成员是异步操作约定: 受理即返回句柄, 结果经完成回调交回一个 payload;
     * 执行期失败时 `status = PLUGINXX_OPERATOR_FAILED`, payload 是可读原因。
     * `agent` 指向插件所挂的挂载: 会话属于该挂载所在的根。
     */

    /// 列出作用域所在根的会话 (**异步**; payload 是会话条目 JSON 数组文本)
    /// - `params_json` 是参数对象文本 (空 = 默认参数):
    ///   {"kinds":["agent","subagent"],"keyword":"","beforeMs":0,
    ///    "beforeId":"","limit":0}
    /// - `kinds` 空或缺失 = 默认列表 (只列根会话 `agent`); 带 `subagent` 才列派生会话;
    ///   `kinds` 必须是字符串数组
    /// - `limit` > 0 时按 `beforeMs` + `beforeId` 游标分页 (取上一页最后一条的
    ///   `lastActiveMs` / `sessionId` 当游标); `keyword` 非空时按内容检索 (不分页)
    /// - 条目字段与线协议会话列表一致: sessionId / title / lastActiveMs / kind /
    ///   agentType / creatorSessionId / storeBytes / snippet
    /// - 会话索引不兼容 (重构前的旧数据) 时按失败交回原因
    PluginxxOperatorHandle*(PLUGINXX_CALL* list_sessions)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* params_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 关注一个会话 (**异步**; 成功时 payload 为空)
    /// - 关注期间回收跳过该会话 (空闲超时与 LRU 都不会回收它); 重复关注同一会话幂等
    /// - 只登记关注, 不要求会话已经存在 (会话出现后生效)
    /// - 插件禁用 / 卸载时本实例的关注项自动清掉
    PluginxxOperatorHandle*(PLUGINXX_CALL* focus_session)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 取消关注一个会话 (**异步**; 成功时 payload 为空)
    /// - 取消不存在的关注项无副作用
    PluginxxOperatorHandle*(PLUGINXX_CALL* unfocus_session)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 向会话投递一条用户输入 (**异步**; payload 是 user_input 应答数据 JSON 文本:
    /// {"status":"started","delivery":"next-turn","itemId":"..."})
    /// - `status` 取值 started / queued / steered, 含义同 user_input 应答的 status
    /// - `input_json` 形态同 user_input 的输入: {"text","attachments","model","delivery"}
    /// - 派生会话 (agent 会话) 必须已经在运行 (运行时不在, 或被回收后只剩会话库时按失败);
    ///   根会话没有运行时就在这个根上建一个: 会话库里有这个会话就接着跑, 没有就是新会话
    /// - 输入被拒绝 (队列满等) 按失败交回原因
    PluginxxOperatorHandle*(PLUGINXX_CALL* submit_input)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        const PluginxxStringView* input_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 取消会话当前轮次 (**异步**; 成功时 payload 为空)
    /// - 只取消当前轮, 队列置暂停 (不会自动开下一轮), 与界面上的取消一致
    /// - 会话没有在跑轮次时按失败交回
    PluginxxOperatorHandle*(PLUGINXX_CALL* cancel_session)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 查询会话状态 (**异步**; payload 是状态 JSON 对象文本)
    /// ```text
    /// {"sessionId":"...","kind":"agent"|"subagent","agentType":"...",
    ///  "state":"running"|"interrupted"|"idle"|"not_found",
    ///  "running":true|false,"queueSize":0,"title":"...",
    ///  "lastOutcome":"none"|"completed"|"canceled"|"failed","lastError":"..."}
    /// ```
    /// - 不建运行时也不加载冷会话: 只在会话库里的会话状态为 `idle`, 标题与类型取自会话库
    PluginxxOperatorHandle*(PLUGINXX_CALL* query_session)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 建立并运行一个 agent 会话 (**异步**; 等这一轮跑完后交回结果 JSON):
    /// {"agentSessionId":"...","content":"...","canceled":false,"interrupted":false}
    /// - `params_json` 字段与 `events::RequestAgentRun` 一一对应 (全部可空):
    ///   agent_session_id / agent_type / message / attachments / session_kind /
    ///   enable_session_store / accept_external_input / messages / same_context_session_id /
    ///   inherit / model / system_prompt / tools_json / enable_summarization /
    ///   keep_provided_system_message / inherit_request_tools / tool_execution_disabled /
    ///   plugin_mount_json / mcp_servers_json / skills_json / memory_files_json /
    ///   rag_documents_json / working_directory / language / access_policy /
    ///   caller_session_id
    /// - `access_policy` 是派生会话的授权策略覆盖 (ask / allow / deny), 缺省 = 继承创建者
    /// - `*_json` 字段既可以是 JSON 文本, 也可以直接写 JSON 值 (数组 / 对象);
    ///   `inherit` 是对象 {"plugins":bool,"mcp":bool,"skills":bool,"memory":bool,"rag":bool}
    ///   或缺省 (缺省 = 全继承)
    /// - `accept_external_input` 不能为 false: 本入口建立的会话必须可寻址
    /// - 与模型工具 `agentxx_agent_run` 共用同一份创建实现: `agent_session_id` 非空时
    ///   在已有会话上续跑
    /// - 会话失败 (模型错误等) 按失败交回原因; 完成回调在整轮结束后才交回
    PluginxxOperatorHandle*(PLUGINXX_CALL* run_agent_session)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* params_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginSessionInterface;

/* ==================== 接口表: 主模型配置 (agentxx.agent.model) ==================== */

#define AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL             AGENTXX_TABLE_ID("agent_model")
/// v2: `get_config` 增加 `agent` 参数
/// v3: `get_config` 改成异步操作约定
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_VERSION     3
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_MIN_VERSION 3
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_BASELINE_SIZE sizeof(AgentxxPluginModelInterface)

typedef struct AgentxxPluginModelInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_MODEL_VERSION
    uint32_t struct_size;
    /// 该 agent 的主模型及关联配置 JSON (**异步**; 未加载时 `payload` 为空串)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_config)(
        const PluginxxHost*      host,
        const PluginxxScopeRef*  agent,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );
} AgentxxPluginModelInterface;

/* ==================== 接口表: 主程序提示词读写 (agentxx.agent.prompt) ==================== */

#define AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT             AGENTXX_TABLE_ID("agent_prompt")
/// v2: 全部成员增加 `agent` 参数 (提示词按 agent 贡献/合成)
/// v3: 表尾追加工具提示词查询 (原在插件框架通用表里的业务成员);
///     基线随本代重置为完整布局
/// v4: 全部成员改成异步操作约定
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_VERSION     4
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_MIN_VERSION 4
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_BASELINE_SIZE sizeof(AgentxxPluginPromptInterface)

typedef struct AgentxxPluginPromptInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_PROMPT_VERSION
    uint32_t struct_size;

    /// 读当前完整提示词 JSON (**异步**; `payload` = 提示词 JSON 文本)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_prompt)(
        const PluginxxHost*      host,
        const PluginxxScopeRef*  agent,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );
    /// 写回本插件贡献的提示词段 (**异步**; 完成时已生效)
    PluginxxOperatorHandle*(PLUGINXX_CALL* set_prompt)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* prompt_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 指定工具的提示词配置 JSON (**异步**)
    /// - `payload`: {"depict": "...", "args": {"参数名": "参数说明", ...}}
    /// - 未配置该工具时按失败交回 (`payload` 给原因)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_tool_prompt)(
        const PluginxxHost*       host,
        const PluginxxStringView* tool_name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginPromptInterface;

/* ==================== 接口表: 会话资源贡献 (agentxx.agent.resources) ==================== */

#define AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES             AGENTXX_TABLE_ID("agent_resources")
/// v2: 全部成员增加 `agent` 参数 (资源按挂载应用, 每个 agent 各一份)
/// v3: 全部成员改成异步操作约定 (登记类完成时已生效, `get_own_resources` 的清单经
///     `payload` 交回)
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_VERSION     3
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_MIN_VERSION 3
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_BASELINE_SIZE sizeof(AgentxxPluginResourcesInterface)

typedef struct AgentxxPluginResourcesInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_RESOURCES_VERSION
    uint32_t struct_size;

    /// 登记技能目录 (**异步**; 完成时已生效: 主程序已完成目录扫描与索引)
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_skill_dir)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* path,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_skill_dir)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* path,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 登记记忆文件 (**异步**; 完成时已读入并校验)
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_memory_file)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* path,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_memory_file)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* path,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 登记 MCP 服务器 (**异步**; 可能要建连接/握手, 完成时已可用)
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_mcp_server)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* spec_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_mcp_server)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* name_space,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 本插件向该 agent 贡献的资源清单 (**异步**; `payload` 为 JSON)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_own_resources)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginResourcesInterface;

/* ==================== 接口表: 执行图 (agentxx.agent.graph) ==================== */

/// 插件节点执行函数 (【主程序 io 线程调用】, 非阻塞):
/// - node_name/config_json/state_json/thread_id: 只读借用, 仅本次调用有效
/// - state_json 为 GraphState::serialize() 的结果: {"channels": {<ch名>: {"value": ..., "version":
/// N}}, "global_version": N}
///   (插件只读; 修改须经返回的 writes)
/// - 完成时 notify->done(OK, payload): payload 为节点输出 JSON (host->alloc):
///   {"writes": [{"channel": "...", "value": ..., "mode": "reduce"|"overwrite"}],
///    "command": {"goto_node": "...", "updates": [...]} | null,
///    "sends": [{"target_node": "...", "input": {...}}]}
/// - 快同步节点: 算完 → done → 返回 NULL; 锚定协程/自管异步: 返回 op 句柄
/// - 失败: 返回 NULL 且 *error_out 输出错误 (host->alloc 分配)
typedef void*(PLUGINXX_CALL* AgentxxPluginGraphNodeRunStartFn)(
    void*                         user_data,
    const PluginxxStringView*     node_name,
    const PluginxxStringView*     config_json,
    const PluginxxStringView*     state_json,
    const PluginxxStringView*     thread_id,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error_out
);

/// 协作式取消请求 (io 线程, 非阻塞; 不可取消可留 NULL)
typedef void(PLUGINXX_CALL* AgentxxPluginGraphNodeRunCancelFn)(void* user_data, void* op);

/// 插件节点类型注册规格
typedef struct AgentxxPluginGraphNodeTypeSpec {
    /// 本结构体字节数 (sizeof(AgentxxPluginGraphNodeTypeSpec)); 0 = 基线布局
    uint32_t                          struct_size;
    uint32_t                          _reserved;  ///< 8 字节补齐
    PluginxxStringView                type;       ///< 节点类型名 (须全局唯一)
    AgentxxPluginGraphNodeRunStartFn  run_start;  ///< 节点执行 (操作约定)
    AgentxxPluginGraphNodeRunCancelFn run_cancel; ///< 可空
    void*                             user_data;  ///< 原样转给 run_start/run_cancel
    /// 可选节点 config JSON Schema (Draft 2020-12 片段; 仅供导出/文档, 引擎不校验)
    PluginxxStringView config_schema_json;
} AgentxxPluginGraphNodeTypeSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_GRAPH_NODE_TYPE_SPEC_BASELINE_SIZE sizeof(AgentxxPluginGraphNodeTypeSpec)

/// 执行图接口表: 插件注册自定义节点类型 + 读写主程序执行图 JSON 定义
/// - 节点类型注册进 per-agent GraphRegistry (多实例隔离), 图编译时按类型名
///   实例化; 卸载插件后不再编译新图 (engine 已构建), 注册残留无害
/// - get/set graph JSON 用于插件查看/修改主程序执行图 (默认名 "agentxx.default");
///   修改后的 JSON 在主程序构建 engine 前生效 (插件须保证图合法性, 非法时主程序
///   回退默认图并记日志)
#define AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH             AGENTXX_TABLE_ID("agent_graph")
/// v2: 全部成员增加 `agent` 参数 (图注册表与图定义都是 per-agent)
/// v3: 全部成员改成异步操作约定 (注册类完成时已生效, 读取类结果经 `payload` 交回)
#define AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_VERSION     3
#define AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_MIN_VERSION 3
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_BASELINE_SIZE sizeof(AgentxxPluginGraphInterface)

typedef struct AgentxxPluginGraphInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_GRAPH_VERSION
    uint32_t struct_size;

    /// 注册节点类型 (**异步**; 类型名冲突时完成回调给失败)
    /// - 完成时已生效, 之后的建图能看到该类型
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_node_type)(
        const PluginxxHost*                   host,
        const PluginxxScopeRef*               agent,
        const AgentxxPluginGraphNodeTypeSpec* spec,
        PluginxxOperatorCallback              cb,
        void*                                 ud,
        PluginxxString*                       error_out
    );
    /// 注销节点类型 (**异步**; 按类型名, 挂载卸载时主程序自动清理)
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_node_type)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* type,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 获取该 agent 当前执行图 JSON 定义 (**异步**; `payload` 为图定义 JSON)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_graph_json)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 获取当前执行图名称 (**异步**; 默认 "agentxx.default")
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_graph_name)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
    /// 设置执行图 JSON 定义 (**异步**; 覆盖, 主程序构建 engine 前生效)
    /// - JSON 非法时完成回调给失败
    PluginxxOperatorHandle*(PLUGINXX_CALL* set_graph_json)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* graph_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginGraphInterface;


/* ==================== 接口表: 挂载查询 (agentxx.agent.mount) ==================== */

/// 挂载查询: 让插件看清"我在这几个 agent 上挂好了"
///
/// 插件自己就拿着 agent 引用 (挂载时下发), 不需要问主程序"我在谁身上";
/// 本表的用途是诊断与自查 (例如启动日志、测试断言)。
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT             AGENTXX_TABLE_ID("agent_mount")
/// v2: 两个成员改成异步操作约定 (摘要在完成回调的 `payload` 里)
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_VERSION     2
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_MIN_VERSION 2
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_BASELINE_SIZE sizeof(AgentxxPluginMountInterface)

typedef struct AgentxxPluginMountInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_MOUNT_VERSION
    uint32_t struct_size;

    /// 全部挂载的摘要 (**异步**; `payload` 为 JSON 数组)
    /// 每项: {"agentId","agentName","workDir","language","mountSeq","plugins":[...]}
    PluginxxOperatorHandle*(PLUGINXX_CALL* list)(
        const PluginxxHost*      host,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );
    /// 按 agentId 查一个挂载的摘要 (**异步**; 没有这个挂载时完成回调给失败)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get)(
        const PluginxxHost*       host,
        const PluginxxStringView* agent_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginMountInterface;

/* ==================== 接口表: 会话运行时 (agentxx.agent.runtime) ==================== */

/// 会话运行时: 让插件挂载自己的根 agent, 并在上面开关会话通道
///
/// 为什么需要这张表: 插件要"换一整套人设/工具集/插件挂载"只能在 `AgentConfig`
/// 级说, 会话级表达不了; 而插件实例全程只有一份 (`create`/`start` 各一次),
/// 所以它不是"再加载一次插件", 而是**把自己的根挂到现有容器上**。
///
/// 概念的三个层次:
/// - **根 (root)**: 挂到容器的根 agent, 各自一份 `AgentConfig` (提示词/白名单/挂载);
/// - **通道 (channel)**: 一个 `sessionId` 的驱动通道 (输入/事件/中断/状态);
/// - **触发器 (trigger) / 定时器 (timer)**: 把事件或时间转成通道输入。
///
/// 边界: 本表用句柄寻址 (`root_id` / `channel_id`), 因此**不带** agent 引用参数 ——
/// 它是容器级接口, 不是"当前 agent"接口。`root_id` 与该根的 `agentId` 是同一个值,
/// 需要 agent 级操作 (查挂了哪些插件等) 时直接当 agentId 用。
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME             AGENTXX_TABLE_ID("agent_runtime2")
/// v2: 表尾追加 4 个后台任务入口 (submit/cancel/get/list_async_work)
/// v3: 21 个成员全部改成异步操作约定 (受理即返回, 结果经 cb 交回; 基线重置为整表长度)
/// v4: `submit_async_work` 的参数结构 `AgentxxPluginAsyncWorkSpec` 只保留工具任务字段
///     (删 `kind` 与子代理字段): 参数布局破坏性改动, 按规则换 IID; 版本与基线重置
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_VERSION     4
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_MIN_VERSION 4
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_BASELINE_SIZE sizeof(AgentxxPluginRuntimeInterface)

/* ---- 返回码 ---- */
/*
 * 全部入口共用 `agentxx_result.h` 的码表 (`AGENTXX_RESULT_OK` / `AGENTXX_RESULT_ERROR_*`):
 * - `ERROR_ARG`: 配置派生失败 / 字段越界 / `struct_size` 低于基线
 * - `ERROR_STATE`: 未就绪 / 关闭中 / 在 `mount` 里调只能 `start` 用的入口
 * - `ERROR_NOT_FOUND`: root / channel / trigger / timer / 任务 id 不存在
 * - `ERROR_LIMIT`: 超预算 (根数 / 通道数 / 触发器数 / 定时器数)
 * - `ERROR_CONFLICT`: (存储根, sessionId) 已被占用
 * - `ERROR_UNSUPPORTED`: 主程序未提供运行时能力
 * - `ERROR_FAILED`: 执行失败 (init 失败等)
 * 句柄类入口 (`open_channel` / `register_trigger` / `register_timer`) 返回 id, 失败给 `-1`。
 */

/// 通道事件类型 (回调的 `kind` 取值)
///
/// 顺序是有意义的: 新增类型只能追加在 `AGENTXX_PLUGIN_CHANNEL_EVENT_COUNT` 之前。
typedef enum AgentxxPluginChannelEventKind {
    AGENTXX_PLUGIN_CHANNEL_EVENT_READY = 0,          ///< 通道可用 (payload 带 rootId/sessionId/model)
    AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_START,         ///< 一轮开始 (text = 用户输入回显)
    AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_TEXT,         ///< 正文增量 (text)
    AGENTXX_PLUGIN_CHANNEL_EVENT_DELTA_THINKING,     ///< 思考增量 (text)
    AGENTXX_PLUGIN_CHANNEL_EVENT_TOOL_START,         ///< 工具开始
    AGENTXX_PLUGIN_CHANNEL_EVENT_TOOL_END,           ///< 工具结束
    AGENTXX_PLUGIN_CHANNEL_EVENT_GENERATION_STATUS,  ///< 生成阶段 (waiting/tool_call/done)
    AGENTXX_PLUGIN_CHANNEL_EVENT_TURN_END,           ///< 一轮结束 (text = 最终回答)
    AGENTXX_PLUGIN_CHANNEL_EVENT_CONTEXT_STATISTICS, ///< 上下文统计与累计用量
    AGENTXX_PLUGIN_CHANNEL_EVENT_INPUT_ACK,          ///< 输入受理应答
    AGENTXX_PLUGIN_CHANNEL_EVENT_QUEUE_STATE,        ///< 队列状态
    AGENTXX_PLUGIN_CHANNEL_EVENT_INTERRUPT,          ///< 需要人工答复 (interrupt_id + payload)
    AGENTXX_PLUGIN_CHANNEL_EVENT_INTERRUPT_EXPIRED,  ///< 询问已过期
    AGENTXX_PLUGIN_CHANNEL_EVENT_TIP,                ///< 提示 (错误/警告文本)
    AGENTXX_PLUGIN_CHANNEL_EVENT_ERROR,              ///< 运行时错误 (payload.code/message)
    AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED,             ///< 通道已关闭 (回调的最后一条)
    AGENTXX_PLUGIN_CHANNEL_EVENT_COUNT
} AgentxxPluginChannelEventKind;

/// 一条通道事件
///
/// - 字符串都是**借用视图**, 只在回调期间有效; 要留着就自己拷
/// - `payload_json` 的形状见插件设计文档"通道事件载荷"一节
/// - `struct_size` 由主程序填 `sizeof(...)`; 以后追加字段时插件先判长度
typedef struct AgentxxPluginChannelEvent {
    uint32_t struct_size; ///< 本结构体字节数; 0 = 基线布局
    int32_t  kind;        ///< AgentxxPluginChannelEventKind
    int64_t  channel_id;
    int64_t  interrupt_id;         ///< 仅 INTERRUPT / INTERRUPT_EXPIRED 有效
    PluginxxStringView text;         ///< 增量 / 回显 / 最终回答 / 提示
    PluginxxStringView payload_json; ///< 结构化载荷
} AgentxxPluginChannelEvent;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_CHANNEL_EVENT_BASELINE_SIZE sizeof(AgentxxPluginChannelEvent)

/// 通道事件回调 (**在该根所属 io 线程上调用, 必须快速返回**)
/// - 不得在此同步阻塞 (等待网络/人工答复): 整个进程的会话都在这条线程上
/// - 事件只在回调期间有效
/// - 通道关闭时最后一条必为 `AGENTXX_PLUGIN_CHANNEL_EVENT_CLOSED`
/// - `user_data` 为 [AgentxxPluginChannelSpec::user_data]
typedef void(PLUGINXX_CALL* AgentxxPluginChannelEventFn)(
    void*                            user_data,
    const AgentxxPluginChannelEvent* event
);

/// 挂载一个根 agent (带自己的配置)
typedef struct AgentxxPluginMountRootSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginMountRootSpec); 0 = 基线布局
    /// 展示名 (也用于生成 root id: "qq" → "ext:qq:1")
    PluginxxStringView name;
    /// `AgentConfig` 覆盖 JSON (字段与规则见设计文档"根配置"一节)
    /// - 空 = 只用派生默认值 (输出为 coding 人设)
    /// - 应在里面显式给 `prompt.systemPrompt`
    PluginxxStringView config_json;
    /// 该根的插件挂载策略 JSON (与 yaml `plugin.mount` 同构):
    /// `{"mode":"none|all|listed","list":["agentxx_filesystem"],"args":{...}}`
    /// - 空 = `none`: 根只有内置工具 (share_store / subagent / git_worktree)
    /// - 要文件/命令工具就必须给 `listed` (或 `all`)
    PluginxxStringView mount_plugins;
    /// 0 = 创建者插件**不**挂到该根 (默认, 切断递归);
    /// 1 = 挂 (想让根也能调本插件的工具时, 配合 `mount_plugins` 使用)
    int32_t include_creator;
    int32_t _reserved;
} AgentxxPluginMountRootSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_MOUNT_ROOT_SPEC_BASELINE_SIZE sizeof(AgentxxPluginMountRootSpec)

/// 打开一个会话通道 (绑定某个根)
typedef struct AgentxxPluginChannelSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginChannelSpec); 0 = 基线布局
    int32_t  _reserved;
    /// 根 id (必需; `mount_root` 返回的那个)
    PluginxxStringView root_id;
    /// 会话 id
    /// - 空 = 框架生成
    /// - 非空时 **(会话存储根, sessionId)** 在进程内必须唯一: 两个通道驱动同一个
    ///   会话会静默互盖数据, 因此有冲突就直接拒绝
    PluginxxStringView session_id;
    /// 会话标题 (可空)
    PluginxxStringView title;
    /// 初始模型 (可空 = 用根的默认模型)
    PluginxxStringView model;
    /// 输入队列上限 (0 = 默认 100)
    int32_t max_queue;
    int32_t _reserved2;
    /// 中断等待上限 (毫秒; 0 = 不限; >0 = 到点按取消应答)
    int64_t interrupt_timeout_ms;
    /// 事件回调 (必需)
    AgentxxPluginChannelEventFn on_event;
    void*                        user_data;
} AgentxxPluginChannelSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_CHANNEL_SPEC_BASELINE_SIZE sizeof(AgentxxPluginChannelSpec)

/* ---- 触发器投递策略 ---- */
#define AGENTXX_PLUGIN_TRIGGER_POLICY_QUEUE        0 ///< 每条立即投 (会话队列保证串行)
#define AGENTXX_PLUGIN_TRIGGER_POLICY_COALESCE     1 ///< 窗口内合并成一条
#define AGENTXX_PLUGIN_TRIGGER_POLICY_DROP_IF_BUSY 2 ///< 通道在忙时丢弃

/// 登记一个触发器 (订阅一个主题, 按策略转成通道输入)
typedef struct AgentxxPluginTriggerSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginTriggerSpec); 0 = 基线布局
    int32_t  policy;      ///< AGENTXX_PLUGIN_TRIGGER_POLICY_*
    /// COALESCE 的合并窗口 (毫秒; 0 = 默认 300)
    int32_t debounce_ms;
    /// 合并后待投递上限 (0 = 默认 20)
    int32_t max_queue;
    int32_t _reserved;
    /// 主题 (不以 `plugin.` / `client.` 开头时自动补 `plugin.`)
    PluginxxStringView topic;
    int64_t            channel_id;
    /// 投递模式 (空 = next-turn; 另见 next-step / inject / collect)
    PluginxxStringView delivery;
} AgentxxPluginTriggerSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_TRIGGER_SPEC_BASELINE_SIZE sizeof(AgentxxPluginTriggerSpec)

/// 登记一个定时触发 (一次性或周期)
typedef struct AgentxxPluginTimerSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginTimerSpec); 0 = 基线布局
    int32_t  policy;      ///< AGENTXX_PLUGIN_TRIGGER_POLICY_* (默认 DROP_IF_BUSY)
    int64_t  channel_id;
    /// 首次触发延迟 (毫秒; 相对时间, 不用绝对时间戳以免各进程时钟不一致)
    int64_t first_delay_ms;
    /// 周期间隔 (毫秒; 0 = 一次性)
    int64_t interval_ms;
    /// 投递的输入 JSON (形状同 `send_input`)
    PluginxxStringView input_json;
} AgentxxPluginTimerSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_TIMER_SPEC_BASELINE_SIZE sizeof(AgentxxPluginTimerSpec)

/* ---- 后台任务 (async work) ---- */

/// 任务事件阶段 (回调的 `phase` 参数)
/// - `QUEUED`: 已受理排队 (`payload_json` 带 `queueAhead`)
/// - `STARTED`: 从队列起跑
/// - `FINISHED` / `CANCELED`: 终态 (取消优先: 取消时即使带错误也按 CANCELED 上报)
#define AGENTXX_PLUGIN_ASYNC_WORK_EVENT_QUEUED   0
#define AGENTXX_PLUGIN_ASYNC_WORK_EVENT_STARTED  1
#define AGENTXX_PLUGIN_ASYNC_WORK_EVENT_FINISHED 2
#define AGENTXX_PLUGIN_ASYNC_WORK_EVENT_CANCELED 3

/// 任务事件回调 (**在容器 io 线程调用, 必须快速返回**)
/// - 不得在此同步阻塞 (等待网络/人工答复): 整个进程的会话都在这条线程上
/// - `payload_json` 与其中的字符串只在回调期间有效; 要留着就自己拷
/// - 插件禁用/卸载后不再回调 (主程序解绑时同时取消该插件提交的任务)
typedef void(PLUGINXX_CALL* AgentxxPluginAsyncWorkEventFn)(
    void*                     user_data,
    int32_t                   phase,
    const PluginxxStringView* payload_json
);

/// 提交一个后台任务 (`submit_async_work` 的参数)
///
/// 后台任务只有一种: 把一次工具调用放到后台跑。语义与 C++ 侧
/// `agentxx::agent::AsyncWorkSpec` 一致: 提交即入队, 结果发到固定事件
/// `agentxx.protect.event.async.done` (值里用 `asyncId` 区分), 标识不另传。
/// 字段全是可选/有默认; 新字段只能追加在尾部 (读取方用 `specSizeOk` 判)。
/// 要起带自定义配置的后台 agent 会话, 用会话入口建 `subagent` 会话并发输入。
typedef struct AgentxxPluginAsyncWorkSpec {
    uint32_t struct_size; ///< sizeof(AgentxxPluginAsyncWorkSpec); 0 = 基线布局
    int32_t  _reserved;
    /// 运行时限 (`AsyncWorkSpec::runTimeout`): 从起跑算起, 0 = 不限
    /// - 到点置取消令牌并叫醒等待方, 任务按取消收尾 (`canceled` 状态, 错误写明运行超时)
    /// - 工具如果不认识取消, 执行体可能继续跑 (结果丢弃)
    int64_t run_timeout_ms;
    /// 创建者会话: 结果事件与结果投递都按它找创建者; 空 = 不关联会话
    PluginxxStringView session_id;
    /// 排队与额度分组; 空 = 创建者 agentId
    PluginxxStringView queue_key;
    PluginxxStringView name;
    /// 结果额外投递到创建者会话: 空 = 不投递; `next-step` / `inject` / `next-turn`
    PluginxxStringView notify_delivery;
    /// 任务事件回调 (可空)
    AgentxxPluginAsyncWorkEventFn on_event;
    void*                          user_data;
    /// 要后台执行的工具名 (在**插件自己挂的那个根/会话**的工具表里查; 必填)
    PluginxxStringView tool_name;
    /// 工具参数 JSON 对象原文 (空 = `{}`); 不是对象时按 `ERROR_ARG` 拒
    PluginxxStringView tool_args_json;
    /// 起跑延时 (毫秒; <= 0 = 不延时): 到点之前任务一直是 `queued`, 不占名额
    /// - 提交后没有改延时的成员: 要改就 `cancel_async_work` 后重新提交
    int64_t delay_ms;
    /// 排队时限 (毫秒; <= 0 = 不限): 计时起点是**延时结束那一刻** (无延时 = 提交时)
    /// - 到点还没拿到名额: 任务出队并按 `failed` 收尾 (`error` 写 queue timeout)
    int64_t queue_timeout_ms;
} AgentxxPluginAsyncWorkSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_ASYNC_WORK_SPEC_BASELINE_SIZE sizeof(AgentxxPluginAsyncWorkSpec)

typedef struct AgentxxPluginRuntimeInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_RUNTIME_VERSION
    uint32_t struct_size;

    /* ---- 根 agent ---- */

    /// 挂载一个带自己配置的根 (异步 init, 受理后经 `payload` 交回根 id)
    ///
    /// - 只能在 `start` (或其它容器级时机) 调用; **在 `mount` 回调里调用按
    ///   `invalid_state` 失败** —— 否则新根又要挂载一次, 形成无限嵌套
    /// - 配置非法 / 模型不存在 / 挂载策略非法按 `invalid_argument` 失败;
    ///   超根数上限按 `limit_exceeded`; 主程序没有容器 (未 attach) 按 `unsupported`
    /// - 新根由主程序强注入容器那份插件管理器, 按 `mount_plugins` 策略挂载已加载的插件
    /// - init 完成前对该根 `open_channel` 会排队, 就绪后自动继续
    /// - 完成时 `payload` 是框架分配的根 id (= 该根的 agentId)
    PluginxxOperatorHandle*(PLUGINXX_CALL* mount_root)(
        const PluginxxHost*               host,
        const AgentxxPluginMountRootSpec* spec,
        PluginxxOperatorCallback          cb,
        void*                             ud,
        PluginxxString*                   error_out
    );

    /// 卸载根 (其下通道先全部关闭, 不等待收尾)
    /// - 内置根、别的实例的根、已卸载的 id 都按 `not_found` 失败
    PluginxxOperatorHandle*(PLUGINXX_CALL* unmount_root)(
        const PluginxxHost*       host,
        const PluginxxStringView* root_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- 会话通道 ---- */

    /// 打开通道 (异步就绪; 就绪后回调收到 `EVENT_READY`)
    /// - 同一个 `sessionId` 开两个通道按 `conflict` 失败
    /// - 超每根通道数上限按 `limit_exceeded` 失败
    /// - 完成时 `payload` 是框架分配的 channel id (十进制文本)
    PluginxxOperatorHandle*(PLUGINXX_CALL* open_channel)(
        const PluginxxHost*             host,
        const AgentxxPluginChannelSpec* spec,
        PluginxxOperatorCallback        cb,
        void*                           ud,
        PluginxxString*                 error_out
    );

    /// 关闭通道 (不等待; 回调最后一条是 `EVENT_CLOSED`)
    PluginxxOperatorHandle*(PLUGINXX_CALL* close_channel)(
        const PluginxxHost*      host,
        int64_t                  channel_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /* ---- 输入与控制 ---- */

    /// 投递一条输入 (输入 JSON: `{"text","attachments","model","delivery"}`)
    PluginxxOperatorHandle*(PLUGINXX_CALL* send_input)(
        const PluginxxHost*       host,
        int64_t                   channel_id,
        const PluginxxStringView* input_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 取消通道当前轮次
    PluginxxOperatorHandle*(PLUGINXX_CALL* cancel)(
        const PluginxxHost*      host,
        int64_t                  channel_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /// 切换通道的模型
    PluginxxOperatorHandle*(PLUGINXX_CALL* select_model)(
        const PluginxxHost*       host,
        int64_t                   channel_id,
        const PluginxxStringView* model_name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 应答一个中断 (values_json 必须是 `{"values":{...}}` 对象形态)
    PluginxxOperatorHandle*(PLUGINXX_CALL* respond_interrupt)(
        const PluginxxHost*       host,
        int64_t                   channel_id,
        int64_t                   interrupt_id,
        const PluginxxStringView* values_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- 查询 ---- */

    /// 通道状态 JSON (不含消息正文)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_channel_state)(
        const PluginxxHost*      host,
        int64_t                  channel_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /// 通道会话的 LLM 上下文 (JSON 数组文本; `host->alloc`)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_context_messages)(
        const PluginxxHost*      host,
        int64_t                  channel_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /// 运行时清单: `[{"rootId","name","state","configSummary":{...},"channels":[...]}]`
    PluginxxOperatorHandle*(PLUGINXX_CALL* list_runtime)(
        const PluginxxHost*      host,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /* ---- 事件驱动 ---- */

    /// 登记触发器
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_trigger)(
        const PluginxxHost*             host,
        const AgentxxPluginTriggerSpec* spec,
        PluginxxOperatorCallback        cb,
        void*                           ud,
        PluginxxString*                 error_out
    );

    /// 注销触发器
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_trigger)(
        const PluginxxHost*      host,
        int64_t                  trigger_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /// 发布一条事件 (任意线程, 立即返回)
    PluginxxOperatorHandle*(PLUGINXX_CALL* emit_event)(
        const PluginxxHost*       host,
        const PluginxxStringView* topic,
        const PluginxxStringView* payload_json,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /* ---- 定时触发 ---- */

    /// 登记定时器
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_timer)(
        const PluginxxHost*           host,
        const AgentxxPluginTimerSpec* spec,
        PluginxxOperatorCallback      cb,
        void*                         ud,
        PluginxxString*               error_out
    );

    /// 注销定时器
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_timer)(
        const PluginxxHost*      host,
        int64_t                  timer_id,
        PluginxxOperatorCallback cb,
        void*                    ud,
        PluginxxString*          error_out
    );

    /* ---- 后台任务 (v2 尾部追加, v3 起改为异步操作约定) ---- */

    /// 提交一个后台工具任务 (入队即返回; 结果发到 `agentxx.protect.event.async.done`)
    /// - 只校验参数, 不因额度/排队被拒 (额度只影响何时起跑)
    /// - 完成时 `payload` 是框架分配的 id (`async-<n>`)
    /// - 插件禁用/卸载时本实例提交的任务会被取消 (终态照常记录)
    PluginxxOperatorHandle*(PLUGINXX_CALL* submit_async_work)(
        const PluginxxHost*               host,
        const AgentxxPluginAsyncWorkSpec* spec,
        PluginxxOperatorCallback          cb,
        void*                             ud,
        PluginxxString*                   error_out
    );

    /// 取消一条后台任务 (排队中直接出队; 运行中置取消令牌)
    PluginxxOperatorHandle*(PLUGINXX_CALL* cancel_async_work)(
        const PluginxxHost*       host,
        const PluginxxStringView* async_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 单条任务 JSON (不存在或不是本实例提交的按 `not_found` 失败)
    PluginxxOperatorHandle*(PLUGINXX_CALL* get_async_work)(
        const PluginxxHost*       host,
        const PluginxxStringView* async_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );

    /// 任务清单 JSON (数组; `session_id` 空 = 本实例提交的全部)
    PluginxxOperatorHandle*(PLUGINXX_CALL* list_async_work)(
        const PluginxxHost*       host,
        const PluginxxStringView* session_id,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginRuntimeInterface;

/* ==================== 接口表: agent 类型模板 (agentxx.agent.agent_type) ==================== */

/// agent 类型模板登记: `agentxx_agent_run` 的 `agent_type` 取值
///
/// 名字分两族，由插件写全，主程序只校验不补前缀：
/// - 内置/代码注册: `agentxx.<名字>`
/// - 插件注册:     `plugin.<插件名>.<名字>`（插件名段不限定等于本实例名，与事件名同规则）
///
/// 登记项属于收到 `agent` 引用的那个挂载: 只在该 agent 上可见, 拆挂载 / 禁用 /
/// 卸载时自动撤销。
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE             AGENTXX_TABLE_ID("agent_type")
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_VERSION     1
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_MIN_VERSION 1
/* 基线: 重置时 = 完整布局; 以后追加成员保持不变 (改为 offsetof(第一个追加成员)) */
#define AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_BASELINE_SIZE sizeof(AgentxxPluginAgentTypeInterface)

/// agent 类型模板登记规格
typedef struct AgentxxPluginAgentTypeSpec {
    /// 本结构体字节数 (`sizeof(AgentxxPluginAgentTypeSpec)`); `0` = 基线布局
    uint32_t           struct_size;
    uint32_t           _reserved;     ///< 8 字节补齐
    PluginxxStringView name;          ///< 全名, 必须 `plugin.<插件名>.<名字>`
    PluginxxStringView depict;        ///< 一行说明 (写在工具参数的 enum 描述里)
    PluginxxStringView system_prompt; ///< 新会话的系统提示词 (空 = 沿用调用会话的)
} AgentxxPluginAgentTypeSpec;

/* 基线: 重置时 = 完整布局; 以后追加字段保持不变 (改为 offsetof(第一个追加字段)) */
#define AGENTXX_PLUGIN_AGENT_TYPE_SPEC_BASELINE_SIZE sizeof(AgentxxPluginAgentTypeSpec)

typedef struct AgentxxPluginAgentTypeInterface {
    int32_t  version; ///< 主程序填 AGENTXX_PLUGIN_INTERFACE_AGENT_TYPE_VERSION
    uint32_t struct_size;

    /// 登记 agent 类型模板 (**异步**; 完成时已生效)
    /// - 名字不是 `plugin.<插件名>.<名字>` → 完成回调给 `ERROR_ARG`
    /// - 同名已存在 (含本插件重复登记) → 完成回调给 `ERROR_CONFLICT`
    PluginxxOperatorHandle*(PLUGINXX_CALL* register_agent_type)(
        const PluginxxHost*               host,
        const PluginxxScopeRef*           agent,
        const AgentxxPluginAgentTypeSpec* spec,
        PluginxxOperatorCallback          cb,
        void*                             ud,
        PluginxxString*                   error_out
    );
    /// 注销 agent 类型模板 (**异步**; 只能注销自己登记的)
    /// - 不是本实例登记的 → 完成回调给 `ERROR_NOT_OWNER`
    PluginxxOperatorHandle*(PLUGINXX_CALL* unregister_agent_type)(
        const PluginxxHost*       host,
        const PluginxxScopeRef*   agent,
        const PluginxxStringView* name,
        PluginxxOperatorCallback  cb,
        void*                     ud,
        PluginxxString*           error_out
    );
} AgentxxPluginAgentTypeInterface;

#pragma pack(pop)

#ifdef __cplusplus
}
#endif

/* C++ 侧: 本头各表的 InterfaceMeta 特化 (最低版本 + 基线字节数), 供
 * `pluginxx::validateInterface` / `interfaceHas` 使用。必须放在表声明之后,
 * 且纯 C 编译单元不参与 (本块被 `__cplusplus` 排除)。 */
#ifdef __cplusplus
#include "agentxx/plugin/api/plugin_interface_meta.h"
#include "agentxx/plugin/api/plugin_spec.h"
#endif

#endif /* AGENTXX_PLUGIN_API_H */
