#pragma once

#include "agentxx/agent/conversation_types.h"
#include "asio/awaitable.hpp"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace agentxx {
namespace agent {

// ---------------------------------------------------------------------------
// WireMessage: 两个 AgentIOBase 端点之间传递的结构化消息
// - Channel 传输: 直接传递 C++ 对象 (免序列化)
// - WS 传输: 内部负责 JSON 编解码, 调用方不需要关心
//
// 协议 v6 约定 (一条连接属于 AgentHost, 会话只是连接关注的对象):
// - 请求带 `reqId` (非 0), 处理完成后必回一条 [WireReply] (同 reqId)
// - 推送不带 reqId, 只表达状态
// - 地址字段由作用域决定: 会话级消息带 agentId + sessionId; agent 级消息带 agentId;
//   host 级消息不带地址
// ---------------------------------------------------------------------------

/// 输入受理状态 (user_input 应答 data 里的 status)
///
/// 客户端据此展示"已开始 / 已排队 / 已注入 / 被拒绝", 不再从 delta 猜测。
struct InputStatus {
    inline static constexpr std::string_view Started = "started";   ///< 已立即开始新轮次
    inline static constexpr std::string_view Queued  = "queued";    ///< 已受理, 排队等待
    inline static constexpr std::string_view Steered = "steered";   ///< 已注入当前轮次
    inline static constexpr std::string_view Rejected = "rejected"; ///< 未受理 (原因见 reason)
};

/// 输入被拒绝的结构化原因 (user_input 应答 data 里的 reason; 与展示文本 detail 分开)
struct InputRejectReason {
    /// 文本与附件都为空
    inline static constexpr std::string_view EmptyContent = "empty_content";
    /// 会话不可用 (agent 已释放/会话无法创建)
    inline static constexpr std::string_view SessionNotFound = "session_not_found";
    /// 服务端已停止接受输入
    inline static constexpr std::string_view ServerStopped = "server_stopped";
    /// 投递模式取值非法
    inline static constexpr std::string_view BadDelivery = "bad_delivery";
    /// 队列在本次输入提交前被清空 (collect 合并窗口内的输入被丢弃)
    inline static constexpr std::string_view QueueCleared = "queue_cleared";
    /// 附件超出大小限制
    inline static constexpr std::string_view AttachmentTooLarge = "attachment_too_large";
    /// 附件条数超出上限 (单条消息允许的附件个数)
    inline static constexpr std::string_view TooManyAttachments = "too_many_attachments";
};

/// 服务端消息队列状态 (取代"两个 bool"的隐式状态)
///
/// 状态含义与转移:
/// - `Idle`:     无进行中轮次; 队列为空时等待用户输入, 非空时即将开始执行
/// - `Running`:  有进行中轮次, 队列中消息将在本轮正常结束后按序继续
/// - `Paused`:   上一轮以取消/异常/中断结束, 队列暂停不自动继续;
///               只有新的用户输入或"打断并运行下一条"能解除
/// - `Draining`: 暂停解除后正在按序消化积压队列 (诊断/界面区分用, 与 Running
///               同义但表示"队列非空且刚开始消化")
enum class SessionQueueState : uint8_t {
    Idle = 0,
    Running,
    Paused,
    Draining,
};

/// 队列状态文本 (Wire 传输与日志用; 客户端按字符串识别, 未知值按 Idle 处理)
inline std::string_view sessionQueueStateText(SessionQueueState state) noexcept {
    switch (state) {
        case SessionQueueState::Running:
            return "running";
        case SessionQueueState::Paused:
            return "paused";
        case SessionQueueState::Draining:
            return "draining";
        case SessionQueueState::Idle:
        default:
            return "idle";
    }
}

/// 解析队列状态文本 (未知/空 → Idle)
inline SessionQueueState sessionQueueStateFromText(std::string_view text) noexcept {
    if (text == "running") {
        return SessionQueueState::Running;
    }
    if (text == "paused") {
        return SessionQueueState::Paused;
    }
    if (text == "draining") {
        return SessionQueueState::Draining;
    }
    return SessionQueueState::Idle;
}

/// 协议版本与能力协商
///
/// - 版本号只在**破坏性变更**时递增: 对端版本不在可接受范围时明确拒绝 (回
///   `WireHelloAck{ok=false, error=…}`), 不做静默降级;
/// - 能力用字符串列表声明 (见下方常量); 只表达"是否支持某功能", 不用于字段降级。
struct WireProtocol {
    /// 当前协议版本
    /// - v2: 工具结果状态位 (`delta.status` 取代 `delta.hasError`)
    /// - v3: 插件数据改为主题化 (`plugin_data` / `plugin_data_up` 只带 `topic` + `data`)
    /// - v4: 展示历史单写者 (六个消息级 op, 消息 id 必填)
    /// - v5: 展示历史窗口化 (删链式哈希, 新增历史尾窗声明)
    /// - v6: 连接上移到 AgentHost 级 —— 地址带 `agentId`, 连接不绑定会话 (关注集合),
    ///   请求/应答/推送三类边界固定, 应答统一为 `reply`
    inline static constexpr int kVersion = 6;
    /// 兼容的最低版本 (v6 起不兼容旧对端: 地址、绑定方式与应答形状都变了)
    inline static constexpr int kMinVersion = 6;

    /// 对端版本与本端可接受范围的关系
    enum class VersionCheck {
        Ok = 0,
        TooNew, ///< 对端更新: 它可能依赖本端不认识的消息
        TooOld, ///< 对端过老: 它按旧规则理解数据
    };

    /// 检查对端声明的协议版本能否与本端通信
    /// - 双方 (服务端收 Hello / 客户端收 HelloAck) 用同一份判定, 避免一边放行一边拒绕
    inline static VersionCheck checkVersion(int remoteVersion) noexcept {
        if (remoteVersion > kVersion) {
            return VersionCheck::TooNew;
        }
        if (remoteVersion < kMinVersion) {
            return VersionCheck::TooOld;
        }
        return VersionCheck::Ok;
    }

    /// 版本不合格时给对端读的原因 (可直接写进 `WireHelloAck::error` 或日志)
    /// - "this program" 是产生这句的一端, "remote program" 是对端
    inline static std::string versionRejectReason(VersionCheck check, int remoteVersion) {
        switch (check) {
            case VersionCheck::TooNew:
                return fmt::format(
                    "protocol version {} is newer than the local {}; please update this program",
                    remoteVersion,
                    kVersion
                );
            case VersionCheck::TooOld:
                return fmt::format(
                    "protocol version {} is older than the minimum {}; please update the remote program",
                    remoteVersion,
                    kMinVersion
                );
            case VersionCheck::Ok:
            default:
                return {};
        }
    }

    /// 能力: 输入投递模式 `next-step` / `inject` / `collect`
    inline static constexpr std::string_view kCapInputDelivery = "input.delivery";
    /// 能力: 关注会话后下发一次队列快照
    /// - 控制面要它: `input.queue.list` 靠这份快照回答, 不能等到第一次排队变化
    inline static constexpr std::string_view kCapQueueSnapshot = "queue.snapshot";
    /// 能力: 展示历史增量补拉 (`afterViewSeq`)
    inline static constexpr std::string_view kCapViewAfterSeq = "view.after_seq";
    /// 能力: 会话重命名与搜索 (服务端提供时客户端显示入口)
    inline static constexpr std::string_view kCapSessionSearch = "session.search";
    /// 能力: 界面组件描述层 (agentxx.ui.item; 客户端声明)
    inline static constexpr std::string_view kCapUiItems = "ui.items";
    /// 能力: 声明式表单 (多字段提交 / `__submit` / `__cancel`; 客户端声明)
    inline static constexpr std::string_view kCapUiForm = "ui.form";
    /// 能力: 插件面板与 overlay (客户端声明)
    inline static constexpr std::string_view kCapUiPanels = "ui.panels";
    /// 能力: 客户端注册并执行主程序工具 (host_tool_call; 客户端声明)
    inline static constexpr std::string_view kCapHostTools = "host_tools";
};

/// 服务端声明支持的能力 (hello ack 里回传)
inline std::vector<std::string> serverWireCapabilities() {
    return {
        std::string{WireProtocol::kCapInputDelivery},
        std::string{WireProtocol::kCapQueueSnapshot},
        std::string{WireProtocol::kCapViewAfterSeq},
        std::string{WireProtocol::kCapSessionSearch},
    };
}

// ---------------------------------------------------------------------------
// 地址与清单
// ---------------------------------------------------------------------------

/// 一个可寻址的根 (host 端点里挂着的 agent)
struct WireAgentInfo {
    std::string agentId; ///< 根 id (`root` 或插件根 `ext:<owner>:<n>`)
    std::string name;    ///< 根的名字 (agentName)
    std::string owner;   ///< 归属者 (插件名; 内置根为空)
    bool        primary = false; ///< 是否内置根 (客户端默认选它)
};

/// 服务端已加载的一个 agent 侧插件
struct WirePluginInfo {
    std::string              name;
    std::string              version;
    std::vector<std::string> interfaces;
};

// ---------------------------------------------------------------------------
// 连接级消息 (不带地址)
// ---------------------------------------------------------------------------

struct WireHello {
    std::string token;
    /// 协议版本: 客户端按自身实现上报
    int protocolVersion = WireProtocol::kVersion;
    /// 客户端能力声明 (取值见 [WireProtocol])
    std::vector<std::string> capabilities;
};

struct WireHelloAck {
    bool                     ok = false;
    /// 拒绝原因 (仅 ok=false 时有值; 如协议版本不受支持)
    std::string              error;
    /// 服务端协议版本与能力声明
    int                      protocolVersion = WireProtocol::kVersion;
    std::vector<std::string> capabilities;
    /// 服务端设备唯一标识 (32 位全小写十六进制 MD5)
    std::string              deviceId;
    /// 服务端已加载的 agent 侧插件列表
    std::vector<WirePluginInfo> plugins;
    /// 可寻址的根清单 (客户端取 primary 的那个作为默认根)
    std::vector<WireAgentInfo> agents;
};

/// 统一应答 (Server -> Client, 以及客户端回给 `host_tool_call`)
///
/// - 每个请求恰好一条应答, `reqId` 原样回显
/// - `ok == false` 时 `reason` 是机器可读原因 ([WireReplyReason]), `error` 是给人看的说明
/// - `data` 按请求约定 (见 [WireReplyData*]); 没有数据时不写
struct WireReply {
    uint64_t          reqId = 0;
    bool              ok    = false;
    std::string       reason;
    std::string       error;
    utilxx_base::Json data;
};

/// `WireReply.reason` 的固定取值 (机器可读)
struct WireReplyReason {
    /// 参数缺失/越界/格式不对
    inline static constexpr std::string_view InvalidArgs = "invalid_args";
    /// `agentId` 找不到对应的根
    inline static constexpr std::string_view AgentNotFound = "agent_not_found";
    /// 模型名不存在
    inline static constexpr std::string_view ModelNotFound = "model_not_found";
    /// 模型正被删除方以外的当前会话/默认使用
    inline static constexpr std::string_view ModelInUse = "model_in_use";
    /// 中断 id 不存在 (已结束/已过期)
    inline static constexpr std::string_view InterruptNotFound = "interrupt_not_found";
    /// 队列条目不存在
    inline static constexpr std::string_view ItemNotFound = "item_not_found";
    /// host tool 调用 id 不存在
    inline static constexpr std::string_view CallNotFound = "call_not_found";
    /// 客户端执行 host tool 失败 (`error` 为原因)
    inline static constexpr std::string_view ToolFailed = "tool_failed";
    /// 该根没有权限中间件
    inline static constexpr std::string_view NoPermissionMiddleware = "no_permission_middleware";
    /// 该根不支持此操作 (如没有对应中间件)
    inline static constexpr std::string_view Unsupported = "unsupported";
    /// 写盘/读盘失败 (模型配置、会话库)
    inline static constexpr std::string_view IoError = "io_error";
    /// 当前状态不允许 (如握手前)
    inline static constexpr std::string_view InvalidState = "invalid_state";
    /// 解码不出的消息类型
    inline static constexpr std::string_view UnknownType = "unknown_type";
    /// 其他内部错误
    inline static constexpr std::string_view Internal = "internal";
};

/// 连接级错误码 (`WireError::code`; 只用于连接级错误, 请求失败走 [WireReply])
struct WireErrorCode {
    /// 握手完成前只接受 hello, 其它消息按此拒绝
    inline static constexpr std::string_view NotHandshaken = "not_handshaken";
    /// 解码不出的消息类型
    inline static constexpr std::string_view UnknownType = "unknown_type";
    /// 帧格式/解码失败
    inline static constexpr std::string_view BadFrame = "bad_frame";
    /// 其他内部错误
    inline static constexpr std::string_view Internal = "internal";
};

/// 连接级错误 (Server -> Client 推送; 不针对某条请求)
struct WireError {
    std::string code;
    std::string message;
};

/// 服务端日志转发 (Server -> Client 推送)
struct WireLog {
    int         level = 0;
    std::string message;
};

/// 客户端要 / 不要 agent 端广播的当前值与后续更新 (请求)
struct WireBroadcastWatch {
    uint64_t                 reqId = 0;
    /// 要当前值与后续更新的广播 id
    std::vector<std::string> watch;
    /// 不再需要的广播 id
    std::vector<std::string> unwatch;
};

/// 进程级广播值 (Server -> Client 推送)
/// - `topic` 是广播 id (如 `agentxx.client.theme`), `data` 是值的 JSON 文本
struct WireBroadcastValue {
    std::string topic;
    std::string data;
};

/// 根清单变化 (Server -> Client 推送; 挂载/卸载/改名后广播)
struct WireAgentList {
    std::vector<WireAgentInfo> agents;
};

// ---------------------------------------------------------------------------
// 关注 (地址 agentId + sessionId)
// ---------------------------------------------------------------------------

/// 把一个会话加入关注集合 (请求; 已在集合里则刷新参数)
/// - 回 `reply{data:{workDir, title}}`, 随后向本连接推送该会话的状态
struct WireSessionFocus {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
    /// 客户端已持有的增量序号: >0 时服务端按增量重放 delta
    uint64_t    lastSeq = 0;
    /// 客户端已持有的展示历史序号: >0 时按"该序号之后的消息"增量补拉
    uint64_t    afterViewSeq = 0;
    /// 展示历史尾窗条数: -1 = 未声明 (用服务端默认值), 0 = 完整同步, >0 = 只下发末尾这么多条
    int32_t     historyTail = -1;
    /// 界面/客户端指定使用的语言 (默认 "en", 不支持 auto)
    std::string language = "en";
};

/// 把一个会话移出关注集合 (请求; 回空 data 的 reply)
struct WireSessionUnfocus {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
};

// ---------------------------------------------------------------------------
// agent 级消息 (地址 agentId)
// ---------------------------------------------------------------------------

/// 请求持久化会话列表 (Client -> Server 请求)
/// - 支持分页 (keyset 游标): 客户端先请求最新一页, 浏览到末尾时按游标续取
/// - `keyword` 非空时按标题/展示历史正文的子串检索 (忽略游标字段)
struct WireListSessions {
    std::string agentId;
    /// 游标: 仅返回排序位于该时间点之后的会话 (毫秒时间戳); <= 0 = 从最新开始
    int64_t     beforeMs = 0;
    /// 游标平局裁决: 与 beforeMs 相同时间戳的会话按 sessionId 升序排列
    std::string beforeId;
    /// 页大小; 0 = 全部列举
    uint32_t    limit = 0;
    /// 关键词: 非空时按标题/展示历史正文的子串检索
    std::string keyword;
    uint64_t    reqId = 0;
};

/// 重命名会话 (Client -> Server 请求)
/// - 标题持久化到会话库 `meta.title`, 来源标记为用户命名; 空标题被拒绝
/// - `reply.data`: `{title}`; 成功后向关注该会话的连接推 `session_title`
struct WireRenameSession {
    std::string agentId;
    std::string sessionId;
    std::string title;
    uint64_t    reqId = 0;
};

/// 新增模型配置 (Client -> Server 请求; `sessionId` 非空时注册成功后该会话切到新模型)
/// - 字段语义与 yaml `model.list` 条目一致 (见 agentxx::agent::ModelConfig)
struct WireModelAdd {
    std::string agentId;
    std::string sessionId;
    std::string name;      ///< 模型名称 (配置键; 必填且不可与已有模型重名)
    std::string modelType; ///< openai / openai-responses / anthropic (空 = openai)
    std::string baseUrl;   ///< API 地址 (与 apiKey 至少给出其一)
    std::string apiPath;   ///< 自定义 API 路径 (可空 = 按类型用默认路径)
    std::string apiKey;    ///< API Key (无鉴权服务填 EMPTY)
    std::string modelName; ///< 请求体里的 model 字段值
    uint64_t    modelContextMaxToken     = 0;
    uint64_t    maxConcurrentConnections = 5;
    int32_t     connectTimeoutSeconds    = 16;
    int32_t     readChunkTimeoutSeconds  = 60;
    int8_t      sslVerify                = -1; ///< -1 未指定 / 0 不验证 / 1 验证
    bool        sendThinking             = false;
    bool        requestReasoningSummary  = true;
    bool        imageInput               = false;
    bool        audioInput               = false;
    bool        videoInput               = false;
    /// 额外请求体参数 (yaml `extra_api_config`; 空对象 = 未指定)
    utilxx_base::Json extraApiConfig;
    /// 额外请求头 (yaml `extra_headers`; 空对象 = 未指定)
    utilxx_base::Json extraHeaders;
    uint64_t          reqId = 0;
};

/// 删除模型配置 (Client -> Server 请求)
struct WireModelRemove {
    std::string agentId;
    std::string sessionId;
    std::string name; ///< 待删除的模型名称
    uint64_t    reqId = 0;
};

/// 设置"完全授权"状态 (Client -> Server 请求)
/// - `reply.data`: `{fullAuth}`; 随后向所有连接推 `permission_state`
struct WirePermissionSet {
    std::string agentId;
    /// true = 完全授权 (后续不再询问权限), false = 恢复询问
    bool        fullAuth = true;
    uint64_t    reqId    = 0;
};

/// 主程序/客户端注册的工具元数据
struct WireHostToolInfo {
    std::string       name;              ///< 工具名
    std::string       description;       ///< 工具描述
    utilxx_base::Json inputSchema;       ///< JSON Schema 对象
    uint32_t          timeoutSec    = 0; ///< 超时秒数 (0 = 不限)
    uint32_t          maxConcurrent = 0; ///< 最大并发数 (0 = 默认)
};

/// 客户端注册 host tool (Client -> Server 请求)
/// - `reply.data`: `{registered[], failed[{name, error}]}`
struct WireHostToolRegister {
    std::string                   agentId;
    std::vector<WireHostToolInfo> tools;
    uint64_t                      reqId = 0;
};

/// 客户端注销 host tool (Client -> Server 请求)
/// - `reply.data`: `{removed[]}`
struct WireHostToolUnregister {
    std::string              agentId;
    std::vector<std::string> names;
    uint64_t                 reqId = 0;
};

/// client 插件事件上行 (Client -> Server 请求)
/// - 服务端把**同一个主题**发布到该根的事件总线, 由 agent 侧插件按名订阅
struct WirePluginDataUp {
    std::string agentId;
    std::string topic;
    std::string data;
    uint64_t    reqId = 0;
};

/// 获取会话启动信息 (Client -> Server 请求; 已加载的 MCP/Skill/Memory/插件清单)
/// - `reply.data`: `{notifications[]}`
struct WireGetAppendComponentInfo {
    std::string agentId;
    uint64_t    reqId = 0;
};

/// 单个模型的多模态输入能力描述
struct ModelCapabilityInfo {
    std::string name;
    bool        imageInput = false;
    bool        audioInput = false;
    bool        videoInput = false;

    bool hasMultimodalInput() const noexcept {
        return imageInput || audioInput || videoInput;
    }
};

/// 模型清单 (Server -> Client 推送; 关注该根第一个会话时发一次, 模型增删后广播)
struct WireModelList {
    std::string                      agentId;
    std::vector<std::string>         models;
    std::vector<ModelCapabilityInfo> capabilities; ///< 各模型的多模态能力清单
};

/// 权限状态 (Server -> Client 推送; 关注某根第一个会话时补一次, 变更时广播)
struct WirePermissionState {
    std::string agentId;
    bool        fullAuth = false;
};

/// 根总线事件转发 (Server -> Client 推送)
/// - 插件经事件总线发布的事件原样转发, **主题一路不变**: 插件主题为
///   `plugin.<插件名>.<事件>`, 主程序约定事件为 `agentxx.agent.host.<事件>`
struct WirePluginData {
    std::string agentId;
    /// 总线主题 (如 `plugin.agentxx_codegraph.progress`)
    std::string topic;
    /// JSON 载荷字符串 (语义由插件定义)
    std::string data;
};

// ---------------------------------------------------------------------------
// 会话级消息 (地址 agentId + sessionId)
// ---------------------------------------------------------------------------

struct WireUserInput {
    std::string agentId;
    std::string sessionId;
    std::string text;
    /// 本条消息携带的模型选择 (空 = 不切换): 随下一次用户消息携带,
    /// BaseAgent 执行该轮会话开始时自动切换
    std::string                  model;
    std::vector<MediaAttachment> attachments; ///< 携带附件
    /// 投递模式 (取值见 [InputDelivery]; 空 = next-turn)
    std::string delivery;
    uint64_t    reqId = 0;
};

struct WireCancel {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
};

struct WireSelectModel {
    std::string agentId;
    std::string sessionId;
    std::string model;
    uint64_t    reqId = 0;
};

struct WireInterruptRequest {
    std::string agentId;
    std::string sessionId;
    int64_t     id = 0;
    std::string node;
    std::string value;
    std::string argJson;
};

struct WireInterruptResponse {
    std::string       agentId;
    std::string       sessionId;
    int64_t           id = 0;
    utilxx_base::Json result;
    uint64_t          reqId = 0;
};

/// 服务端通知中断已过期 (超时/会话取消)
/// - id 对应 WireInterruptRequest.id; 客户端应将对应未操作的中断消息标记为过期
struct WireInterruptExpired {
    std::string agentId;
    std::string sessionId;
    int64_t     id = 0;
};

struct WireTurnResult {
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    std::string agentId;
    std::string sessionId;
    std::string errorMessage;
    int64_t     startTimeMs = 0; // 轮次开始时间戳 (毫秒)
    int64_t     durationMs  = 0; // 运行时长 (毫秒)
    bool        hasError    = false;
    bool        interrupted = false;
};

/// 信息侧边栏「后台任务」段的一条 (`async_works` 推送)
struct WireAsyncWorkItem {
    /// 任务 id (`asyncId`; 也是任务 agent 的 sessionId)
    std::string id;
    /// 种类文本 (`agent` / `tool`)
    std::string kind;
    /// 任务名 (子代理模板名)
    std::string name;
    /// 状态文本 (`queued` / `running` / `done` / `failed` / `canceled`)
    std::string state;
    /// 已运行时长 (毫秒); 排队中为 0
    int64_t elapsedMs = 0;
    /// 同队列里在它前面的条数 (仅排队时有意义, 0 = 下一个就跑)
    int32_t queueAhead = 0;
};

/// 会话后台任务清单 (Server -> Client 推送; 任务表变化时发)
struct WireAsyncWorks {
    std::string                    agentId;
    std::string                    sessionId;
    std::vector<WireAsyncWorkItem> items;
};

struct WireContextStats {
    std::string agentId;
    std::string sessionId;
    uint64_t    contextTokens    = 0;
    uint64_t    maxContextTokens = 0;
    /// 当前 ModelCall 平均生成速度 (token/s, 估算值); 0 = 无流式/无数据
    double tps = 0.0;

    // ---- 会话累计用量 (由各端点的会话统计 Session::contextStats::usage 填充) ----

    /// 输入 (prompt) token 累计; 含命中缓存与写入缓存的输入
    uint64_t promptTokens = 0;
    /// 输出 (completion) token 累计
    uint64_t completionTokens = 0;
    /// 合计 (prompt + completion)
    uint64_t totalTokens = 0;
    /// 其中命中 prompt 缓存的 token 累计 (缓存命中率 = 它与 promptTokens 之比)
    uint64_t cachedPromptTokens = 0;
};

/// 会话当前模型 (Server -> Client 推送; 切换模型/轮次携带模型后发)
struct WireModelInfo {
    std::string agentId;
    std::string sessionId;
    std::string currentModel;
};

/// 会话标题变化 (Server -> Client 推送; 改名或自动标题变化时发)
struct WireSessionTitle {
    std::string agentId;
    std::string sessionId;
    std::string title;
};

/// 会话上下文压缩请求 (Client -> Server 请求; 在压缩完成后回 reply)
struct WireCompactContext {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 请求当前会话 LLM 上下文消息 (Client -> Server 请求; `reply.data`: `{messages}`)
struct WireGetContext {
    std::string agentId;
    std::string sessionId;
    /// 只回最近这么多条上下文 (0 = 整份)
    uint32_t    tail = 0;
    uint64_t    reqId = 0;
};

/// 服务端消息队列同步 (Server -> Client 推送)
struct WireMessageQueueUpdate {
    std::string                   agentId;
    std::string                   sessionId;
    std::vector<MessageQueueItem> items;
    /// 队列状态 (取值见 SessionQueueState; 客户端据此区分"正在排队执行"与"已暂停")
    std::string state;
};

/// 请求清空消息队列 (Client -> Server 请求)
struct WireClearMessageQueue {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 请求删除单条排队消息 (Client -> Server 请求; 条目不存在 → `item_not_found`)
struct WireRemoveQueueItem {
    std::string agentId;
    std::string sessionId;
    std::string itemId;
    uint64_t    reqId = 0;
};

/// 请求打断当前会话执行并立即运行消息队列首条 (Client -> Server 请求)
struct WireInterruptAndRunNext {
    std::string agentId;
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 请求 viewMessages 历史分页 (Client -> Server 请求)
/// - 语义: 请求绝对下标区间 [max(0, beforeIndex - count), beforeIndex) 的消息
/// - beforeIndex == 0 视为 "从末尾向前取 count 条"
struct WireGetViewMessages {
    std::string agentId;
    std::string sessionId;
    /// 请求该绝对下标之前的消息 (exclusive 上界); 0 = 从末尾向前取
    uint64_t    beforeIndex = 0;
    /// 请求条数; 0 = 服务端使用默认页大小
    uint32_t    count = 0;
    uint64_t    reqId = 0;
};

/// 目录条目 (客户端-服务端文件浏览; name 为纯文件名/目录名不含图标)
struct WireDirEntry {
    std::string name;     ///< 文件名或目录名 (纯名称, 不含图标)
    std::string fullPath; ///< 服务端绝对路径
    uint64_t    sizeBytes = 0;
    bool        isDir     = false;
    bool        supported = true; ///< 当前模型是否支持该文件类型
    MediaType   mediaType = MediaType::Image;
};

/// 请求列举服务端目录 (Client -> Server 请求; `reply.data`: `{currentDir, parentDir, entries}`)
struct WireListDir {
    std::string              agentId;
    std::string              sessionId;
    uint64_t                 reqId = 0; ///< 请求自增序号
    std::string              path;      ///< 服务端绝对路径 (空则使用会话工作目录)
    std::vector<std::string> allowedExtensions; ///< 当前模型支持的文件扩展名白名单
};

// ---------------------------------------------------------------------------
// 服务端发起的请求 (S->C)
// ---------------------------------------------------------------------------

/// 服务端请求客户端执行 host tool (Server -> Client 请求)
/// - `reqId` 由服务端在自己的序号空间内分配; 客户端回一条 [WireReply]:
///   成功 `data:{result}` (工具结果, 任意 JSON), 失败 `ok=false, reason="tool_failed"`
struct WireHostToolCall {
    uint64_t    reqId = 0;
    std::string agentId;
    std::string sessionId;
    std::string name;
    std::string argsJson;
    uint32_t    timeoutSec = 0;
};

/// 所有可能的线消息类型 (tagged variant)
using WireMessage = std::variant<
    WireHello,
    WireHelloAck,
    WireReply,
    WireError,
    WireLog,
    WireBroadcastWatch,
    WireBroadcastValue,
    WireAgentList,
    WireSessionFocus,
    WireSessionUnfocus,
    WireListSessions,
    WireRenameSession,
    WireModelAdd,
    WireModelRemove,
    WirePermissionSet,
    WireHostToolRegister,
    WireHostToolUnregister,
    WireHostToolCall,
    WirePluginDataUp,
    WireGetAppendComponentInfo,
    WireModelList,
    WirePermissionState,
    WirePluginData,
    WireUserInput,
    WireCancel,
    WireSelectModel,
    WireInterruptRequest,
    WireInterruptResponse,
    WireInterruptExpired,
    WireDelta,
    WireSyncPayload,
    WireTurnResult,
    WireContextStats,
    WireModelInfo,
    WireMessageQueueUpdate,
    WireSessionTitle,
    WireAsyncWorks,
    WireCompactContext,
    WireGetContext,
    WireClearMessageQueue,
    WireRemoveQueueItem,
    WireInterruptAndRunNext,
    WireGetViewMessages,
    WireListDir>;

// ---------------------------------------------------------------------------
// 带数据应答的 data 结构 (WireReply.data 的载荷; 每项有 toJson / fromJson)
// ---------------------------------------------------------------------------

/// `session_focus` 的应答数据
struct WireDataFocus {
    std::string workDir;
    std::string title;
};

/// `user_input` 的应答数据 (被拒绝时 `status = rejected`, `reason` 为 [InputRejectReason])
struct WireDataUserInput {
    std::string status;
    std::string delivery;
    std::string itemId;
    std::string reason;
    std::string detail;
};

/// `select_model` 的应答数据
struct WireDataModel {
    std::string model;
};

/// `list_sessions` 的应答数据
struct WireDataSessionList {
    std::vector<SessionInfo> sessions;
    uint64_t                 totalCount = 0;
    bool                     hasMore    = false;
    uint64_t                 totalBytes = 0;
};

/// `rename_session` / `model_add` / `model_remove` 的应答数据
struct WireDataName {
    std::string name;
};

/// `rename_session` 的应答数据
struct WireDataTitle {
    std::string title;
};

/// `permission_set` 的应答数据
struct WireDataPermission {
    bool fullAuth = false;
};

/// `host_tool_register` 的应答数据
struct WireDataHostToolRegister {
    std::vector<std::string> registered;
    struct Failed {
        std::string name;
        std::string error;
    };
    std::vector<Failed> failed;
};

/// `host_tool_unregister` 的应答数据
struct WireDataHostToolUnregister {
    std::vector<std::string> removed;
};

/// `get_append_component_info` 的应答数据
struct WireDataAppendComponents {
    std::vector<AppendComponentNotification> notifications;
};

/// `get_context` 的应答数据
struct WireDataContextMessages {
    utilxx_base::Json messages;
};

/// `get_view_messages` 的应答数据
struct WireDataViewMessages {
    uint64_t                 startIndex = 0;
    uint64_t                 totalCount = 0;
    std::vector<ViewMessage> messages;
};

/// `list_dir` 的应答数据
struct WireDataListDir {
    std::string               currentDir;
    std::string               parentDir;
    std::vector<WireDirEntry> entries;
};

/// `host_tool_call` 的应答数据 (客户端回给服务端)
struct WireDataHostToolResult {
    /// 工具结果 (任意 JSON; 调用方按 host tool 的约定解释)
    utilxx_base::Json result;
};

/// 连接阶段
///
/// 传输层用它表达"现在能不能收发业务消息", 端点据此在错误阶段回连接级错误
/// 而不是静默丢弃或按正常流程处理。进程内传输 (Channel) 建立即可用, 因此恒为
/// [Ready]; WS 传输按握手/重连/关闭流转。
/// - v6 起连接不再绑定会话, 所以没有"已握手但未绑定"这一档
enum class WireConnectionStage : uint8_t {
    /// 传输已建立但握手未完成: 只接受 hello, 其余业务消息回连接级错误
    Unhandshaken = 0,
    /// 可正常收发业务消息
    Ready = 1,
    /// 断线重连中: 实时片段可能丢失, 由增量补拉/完整同步补齐后回到 Ready
    Reconnecting = 2,
    /// 正在关闭: 不再受理新请求
    Draining = 3,
};

/// 连接阶段文本 (日志、诊断与 Wire 传输用; 未知文本按 [WireConnectionStage::Unhandshaken]
/// 处理 —— 认不出阶段时按最保守的"未就绪"看待)
inline std::string_view wireConnectionStageText(WireConnectionStage stage) noexcept {
    switch (stage) {
        case WireConnectionStage::Ready:
            return "ready";
        case WireConnectionStage::Reconnecting:
            return "reconnecting";
        case WireConnectionStage::Draining:
            return "draining";
        case WireConnectionStage::Unhandshaken:
            break;
    }
    return "unhandshaken";
}

/// 连接阶段文本 -> 枚举 (未知文本返回 nullopt)
inline std::optional<WireConnectionStage> wireConnectionStageFromText(std::string_view text) {
    if (text == "unhandshaken") {
        return WireConnectionStage::Unhandshaken;
    }
    if (text == "ready") {
        return WireConnectionStage::Ready;
    }
    if (text == "reconnecting") {
        return WireConnectionStage::Reconnecting;
    }
    if (text == "draining") {
        return WireConnectionStage::Draining;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// AgentIOTransportBase: 两个 AgentIOBase 端点之间的协议传输层
//
// 设计原则:
// - 对调用方隐藏传输细节 (编解码/重连/心跳/序列化)
// - Channel 实现: 进程内线程间, 直接传递 WireMessage 对象, 无序列化开销
// - WS 实现: 内部处理 JSON 编解码、hello 握手、心跳、断线重连
// - 语义: 至多一个 outstanding recv + 一个 outstanding send
// ---------------------------------------------------------------------------

class AgentIOTransportBase {
public:

    virtual ~AgentIOTransportBase() = default;

    /// 发送结构化消息到对端
    /// - Channel: 直接 move 到 channel (零拷贝)
    /// - WS: 内部序列化为 JSON 帧发送
    virtual void send(WireMessage msg) = 0;

    /// 接收对端发来的下一条消息 (协程阻塞直到有消息)
    /// - 返回 nullopt 表示传输已关闭/对端断开 (不可恢复)
    /// - WS 实现内部处理重连; 重连成功时调用方不需要关心, 重连失败才返回 nullopt
    virtual asio::awaitable<std::optional<WireMessage>> recv() = 0;

    /// 建立连接 (WS: TCP+握手+hello; Channel: 构造时已连通, 此为 no-op)
    /// - 返回 false 表示连接/鉴权失败
    virtual asio::awaitable<bool> connect(const WireHello& hello) {
        (void)hello;
        co_return true;
    }

    /// 关闭传输 (线程安全; 使挂起的 recv 返回 nullopt)
    virtual void close() = 0;

    /// 传输是否仍然存活
    virtual bool alive() const noexcept = 0;

    /// 输入是否已结束 (recv 不会再给新消息, 但 send 仍能写出)
    /// - 默认 false: recv 返回 nullopt 就是传输关闭/对端断开 (不可恢复)
    /// - JSONL 这类"对端只关写入端"的传输覆写: 输入结束后连接继续保留,
    ///   会话推送照常写出 (等 close 或 alive 变 false 再收掉)
    virtual bool inputEnded() const noexcept {
        return false;
    }

    /// 连接阶段
    /// - 进程内 Channel 传输建立即可用, 默认返回 [WireConnectionStage::Ready]
    /// - WS 传输覆写为真实阶段 (握手/重连/关闭)
    virtual WireConnectionStage stage() const noexcept {
        return WireConnectionStage::Ready;
    }

    /// 更新连接阶段 (默认忽略: 进程内传输没有阶段变化)
    /// - 由端点在对端握手完成、版本被拒、关闭时调用; WS 实现记录并打日志
    /// - 线程安全: 可从任意线程调用
    virtual void setStage(WireConnectionStage /*stage*/, std::string_view /*reason*/) {}

    /// 已收到的最大 delta 序号 (0 = 尚未收到)
    /// - 客户端端点重连后据此填 `session_focus.lastSeq`, 服务端只重放其后的增量
    /// - 默认 0: 进程内/JSONL 传输不会重连
    virtual uint64_t lastDeltaSeq() const noexcept {
        return 0;
    }

    /// 已持有的展示历史序号 (0 = 尚未收到快照)
    /// - 客户端端点重连后据此填 `session_focus.afterViewSeq`, 只补拉该序号之后的消息
    virtual uint64_t lastViewSeq() const noexcept {
        return 0;
    }
};

} // namespace agent
} // namespace agentxx
