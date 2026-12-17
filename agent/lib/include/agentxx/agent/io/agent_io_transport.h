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
// ---------------------------------------------------------------------------

/// 输入受理状态 (`WireInputAck.status`)
///
/// 客户端据此展示"已开始 / 已排队 / 已注入 / 被拒绝", 不再从 delta 猜测。
struct InputStatus {
    inline static constexpr std::string_view Started = "started";   ///< 已立即开始新轮次
    inline static constexpr std::string_view Queued  = "queued";    ///< 已受理, 排队等待
    inline static constexpr std::string_view Steered = "steered";   ///< 已注入当前轮次
    inline static constexpr std::string_view Rejected = "rejected"; ///< 未受理 (原因见 reason)
};

/// 输入被拒绝的结构化原因 (`WireInputAck.reason`; 与展示文本 detail 分开)
struct InputRejectReason {
    /// 文本与附件都为空
    inline static constexpr std::string_view EmptyContent = "empty_content";
    /// 会话不可用 (agent 已释放/会话无法创建)
    inline static constexpr std::string_view SessionNotFound = "session_not_found";
    /// 请求携带的会话 ID 与本端点绑定的会话不一致
    inline static constexpr std::string_view SessionMismatch = "session_mismatch";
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
/// - 版本号只在**破坏性变更**时递增: 对端版本更高时明确拒绝 (回
///   `WireHelloAck{ok=false, error=…}`) 而不是静默降级 —— 静默降级会让新客户端
///   以为老服务端支持某能力, 行为难以排查;
/// - 老客户端不带 `protocolVersion` (解析为 0): 低于 `kMinVersion` 时被拒绝
///   (本版本不兼容按旧规则理解数据的对端);
/// - 能力用字符串列表声明 (见下方常量); 未声明即"对端可能不支持", 调用方按最
///   保守方式降级。能力名只在双方都认识时才有意义, 未知名字忽略即可。
struct WireProtocol {
    /// 当前协议版本
    /// - v2: 工具结果状态位 (`delta.status` 取代 `delta.hasError`)
    /// - v3: 插件数据改为主题化 (`plugin_data` / `plugin_data_up` 只带 `topic` +
    ///   `data`, 不再拆 `plugin`/`event`)
    /// - v4: 展示历史单写者 (`stream_begin` / `text_token` / `thinking_token` /
    ///   `insert_message` / `update_message` / `stream_end` 六个消息级 op,
    ///   消息 id 必填; 删除了 `tool_start` / `tool_end` / `TurnStart.text` 等旧字段)
    // - v5: 展示历史窗口化 —— 删除链式哈希 (`tailHash`), 新增
    ///   `WireHello.historyTail` (客户端声明首次接入要多少条历史)
    inline static constexpr int kVersion = 5;
    /// 兼容的最低版本
    /// - v4 起不再接受旧对端: 旧版客户端自行拼接消息 (无 id、靠 ToolEnd 回扫),
    ///   新版不再下发那些增量, 连上也无法正确显示
    /// - v5 起同样不兼容 v4: 展示历史的下标空间与快照字段变了
    inline static constexpr int kMinVersion = 5;

    /// 对端版本与本端可接受范围的关系
    enum class VersionCheck {
        Ok = 0,
        TooNew, ///< 对端更新: 它可能依赖本端不认识的消息
        TooOld, ///< 对端过老: 它可能按旧规则理解数据 (如只看结果文本判成败)
    };

    /// 检查对端声明的协议版本能否与本端通信
    /// - 双方 (服务端收 Hello / 客户端收 HelloAck) 用同一份判定, 避免一边放行一边拒绕
    /// - `args`:
    ///     - [remoteVersion] 对端声明版本 (缺字段时解析为 0)
    /// - `return` 判定结果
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
    /// - 两侧共用一句: 报出对端版本与本端范围, 并指出该更新哪一端 ——
    ///   "this program" 是产生这句的一端, "remote program" 是对端
    /// - `args`:
    ///     - [check] 判定结果 (为 `Ok` 时返回空串)
    ///     - [remoteVersion] 对端声明版本
    /// - `return` 一句可执行的说明; `Ok` 时为空串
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

    /// 能力: 输入投递模式 `next-step` / `inject`
    inline static constexpr std::string_view kCapInputDelivery = "input.delivery";
    /// 能力: 输入受理应答 (`WireInputAck`)
    inline static constexpr std::string_view kCapInputAck = "input.ack";
    /// 能力: 队列状态 (排队/暂停/消化)
    inline static constexpr std::string_view kCapQueueState = "queue.state";
    /// 能力: 握手时下发一次队列快照
    /// - 控制面要它: `input.queue.list` 靠这份快照回答, 不能等到第一次排队变化
    /// - 界面侧不需要: 之后的推送已经能保持同步, 多一帧打乱“握手后按序读消息”的假定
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
};

/// 服务端声明支持的能力 (hello ack 里回传)
inline std::vector<std::string> serverWireCapabilities() {
    return {
        std::string{WireProtocol::kCapInputDelivery},
        std::string{WireProtocol::kCapInputAck},
        std::string{WireProtocol::kCapQueueState},
        std::string{WireProtocol::kCapViewAfterSeq},
    };
}

struct WireHello {
    std::string sessionId;
    std::string token;
    uint64_t    lastSeq = 0;
    std::string model;
    std::string language = "en"; ///< 界面/客户端指定使用的语言 (默认 "en", 不支持 auto)
    /// 已持有的展示历史序号: >0 时服务端按"该序号之后的消息"增量补拉
    /// (见 WireSyncPayload::incremental), 0 = 未提供 (完整/尾窗同步)
    uint64_t afterViewSeq = 0;
    /// 首次接入/切换会话时希望的展示历史尾窗条数
    /// - `-1` = 未声明 (用服务端默认值 `initialSyncTailCount`)
    /// - `0`  = 完整同步 (stdio / jsonl / FFI 等没有"向上翻页"的界面)
    /// - `>0` = 只下发末尾这么多条, 更早的由 `get_view_messages` 按页拉取
    /// - 服务端记住该值, 之后每次 Sync (含切换会话) 都用它
    /// - 声明值超过会话历史时自然退化为完整同步; JSON 不携带该字段时为 -1
    int32_t historyTail = -1;
    /// 协议版本: 客户端按自身实现上报; 老客户端缺字段 → 0
    int protocolVersion = WireProtocol::kVersion;
    /// 客户端能力声明 (取值见 [WireProtocol]; 缺省 = 老客户端, 服务端按最保守处理)
    std::vector<std::string> capabilities;
};

struct WireHelloAck {
    bool                     ok = false;
    std::string              sessionId;
    std::vector<std::string> models;
    /// 拒绝原因 (仅 ok=false 时有值; 如协议版本不受支持)
    std::string error;
    /// 服务端协议版本与能力声明
    int                      protocolVersion = WireProtocol::kVersion;
    std::vector<std::string> capabilities;

    /// 单个服务端插件的声明信息
    struct PluginInfo {
        std::string name;
        std::string version;
        /// 插件清单声明的接口名 (interfaces.require ∪ optional; 见
        /// [plugin_interfaces.h](/agent/lib/include/agentxx/plugin/plugin_interfaces.h)
        /// 接口协商节), client 插件据此知道对端能力
        std::vector<std::string> interfaces;
    };

    /// 服务端已加载的 agent 侧插件列表 (client 插件判断对端可用性/能力的
    /// 正式通道; 服务端不携带该字段 → 反序列化为空数组, 客户端按"未知"处理)
    std::vector<PluginInfo> plugins;

    /// 服务端设备唯一标识 (32 位全小写十六进制 MD5)
    std::string deviceId;

    /// 服务端当前会话工作目录绝对路径
    std::string workDir;
};

struct WireUserInput {
    std::string sessionId;
    std::string text;
    /// 本条消息携带的模型选择 (空 = 不切换): TUI 切模型不再即时发送
    /// WireSelectModel, 而是随下一次用户消息携带, BaseAgent 执行该轮会话
    /// 开始时 (runTurnAsync 内 selectModel) 自动切换
    std::string                  model;
    std::vector<MediaAttachment> attachments; ///< 携带附件
    /// 投递模式 (取值见 [InputDelivery]; 空 = next-turn, 兼容旧客户端)
    std::string delivery;
    /// 客户端请求序号: >0 时服务端回 [WireInputAck] 明确受理结果;
    /// 0 = 不需要应答 (旧客户端; 服务端不回, 避免对端不认识新消息类型)
    uint64_t requestId = 0;
};

/// 输入受理应答 (Server -> Client)
///
/// 仅在 `WireUserInput.requestId > 0` 时发送: 老客户端不认识本消息类型,
/// WS 解码遇到未知类型会断开连接, 因此不能用"总是应答"的方式。
struct WireInputAck {
    uint64_t    requestId = 0; ///< 回显请求序号 (客户端据此关联本地输入)
    std::string sessionId;
    std::string delivery; ///< 规范化后的投递模式 ([InputDelivery])
    std::string status;   ///< 受理状态 ([InputStatus])
    std::string reason;   ///< 拒绝原因 ([InputRejectReason]; 仅 rejected)
    std::string detail;   ///< 给人看的说明 (可本地化/含细节)
    std::string itemId;   ///< 队列条目 id (queued/started 时有值)
};

/// 请求/应答相关性字段的取值约定 (所有 wire 请求/应答共用)
///
/// - `reqId == 0`: 请求方不关心应答 (旧客户端/TUI 的既有行为), 服务端不回
///   `WireAck`, 应答消息也不带 `reqId` 字段
/// - `reqId != 0`: 请求方按序号等应答, 服务端在应答 (typed 应答或通用
///   [WireAck]) 里原样回显该序号, 调用方据此把应答配给发起的调用
/// - 一个连接上可以同时有任意多个未完成请求 (各自带不同的 reqId)
struct WireCancel {
    std::string sessionId;
    uint64_t    reqId = 0;
};

struct WireSelectModel {
    std::string sessionId;
    std::string model;
    /// >0 时服务端回 [WireAck] (data 里带生效后的模型名); 0 = 不回
    uint64_t reqId = 0;
};

struct WireInterruptRequest {
    int64_t     id = 0;
    std::string sessionId;
    std::string node;
    std::string value;
    std::string argJson;
};

struct WireInterruptResponse {
    int64_t           id = 0;
    utilxx_base::Json result;
    /// >0 时服务端回 [WireAck] (未知中断 id → `interrupt_not_found`); 0 = 不回
    uint64_t reqId = 0;
};

/// 服务端通知中断已过期 (超时/会话取消) (Server -> Client)
/// - id 对应 WireInterruptRequest.id; 客户端应将对应未操作的中断消息标记为过期
struct WireInterruptExpired {
    int64_t     id = 0;
    std::string sessionId;
};

struct WireTurnResult {
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    std::string sessionId;
    std::string errorMessage;
    int64_t     startTimeMs = 0; // 轮次开始时间戳 (毫秒)
    int64_t     durationMs  = 0; // 运行时长 (毫秒)
    bool        hasError    = false;
    bool        interrupted = false;
};

/// 信息侧边栏「后台任务」段的一条 (`WireContextStats.asyncWorks` 下发)
/// - 只用于界面展示: 客户不据此做任何判断, 不参与取消/重试等动作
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

struct WireContextStats {
    uint64_t contextTokens    = 0;
    uint64_t maxContextTokens = 0;
    /// 当前 ModelCall 平均生成速度 (token/s, 估算值); 0 = 无流式/无数据
    double tps = 0.0;

    // ---- 会话累计用量 (追加在末尾; 老对端不认识这些字段时按 0 处理) ----
    // 与 contextTokens 的区别: 后者是"当前装了多少" (随压缩回落), 这里是"累计
    // 花掉多少", 只增不减; 由各端点的会话统计 (Session::contextStats::usage) 填充

    /// 输入 (prompt) token 累计; 含命中缓存与写入缓存的输入
    uint64_t promptTokens = 0;
    /// 输出 (completion) token 累计
    uint64_t completionTokens = 0;
    /// 合计 (prompt + completion)
    uint64_t totalTokens = 0;
    /// 其中命中 prompt 缓存的 token 累计 (缓存命中率 = 它与 promptTokens 之比)
    uint64_t cachedPromptTokens = 0;

    // ---- 会话标识 (追加在末尾; 老对端不认识时按空串处理) ----

    /// 当前会话标题 (空 = 未命名/老对端未提供)
    /// - 界面 (TUI 信息侧边栏) 据此显示当前会话标题; 内容与改名/自动标题同步
    std::string sessionTitle;

    // ---- 本会话创建的后台任务 (追加在末尾; 老对端不认识时按空数组处理) ----
    // 运行 / 排队 / 最近完成项 (最多 10 条), 只给信息侧边栏「后台任务」段展示,
    // 不参与任何判定; 服务端没有任务时不带该字段, 界面保持"( 无 )"
    std::vector<WireAsyncWorkItem> asyncWorks;
};

/// Wire 层错误码 (`WireError::code`)
///
/// 展示文本与机器错误码分开: `message` 给人看 (可本地化/含细节), `code` 供程序判断
/// (客户端按码决定"重试 / 提示 / 忽略")。**未知码按 [Internal] 处理**, 不要因为
/// 对端新增了码就报错或丢弃消息。
struct WireErrorCode {
    /// 其他内部错误 (未知码按默认处理)
    inline static constexpr int Internal = 0;
    /// 当前状态不允许该请求 (如未完成握手就发业务消息)
    inline static constexpr int InvalidState = 1;
    /// 会话不存在 (已删除/未创建)
    inline static constexpr int SessionNotFound = 2;
    /// 请求的会话 ID 与本端点绑定的会话不一致
    inline static constexpr int SessionMismatch = 3;
    /// 请求参数不合法 (缺字段/取值越界)
    inline static constexpr int InvalidArgs = 4;
    /// 引用的对象不存在 (如要删除的消息队列条目/消息 id 已不在)
    inline static constexpr int MessageNotFound = 5;
};

/// 连接阶段
///
/// 传输层用它表达"现在能不能收发业务消息", 端点据此在错误阶段回 `InvalidState`
/// 而不是静默丢弃或按正常流程处理。进程内传输 (Channel) 建立即可用, 因此恒为
/// [Ready]; WS 传输按握手/重连/关闭流转。
enum class WireConnectionStage : uint8_t {
    /// 传输已建立但握手未完成: 只接受 hello, 其余业务消息按 `InvalidState` 拒绝
    Unhandshaken = 0,
    /// 握手完成但尚未绑定会话 (对端还没确定 sessionId)
    Unbound = 1,
    /// 可正常收发业务消息
    Ready = 2,
    /// 断线重连中: 实时片段可能丢失, 由增量补拉/完整同步补齐后回到 Ready
    Reconnecting = 3,
    /// 正在关闭: 不再受理新请求
    Draining = 4,
};

/// 连接阶段文本 (日志、诊断与 Wire 传输用; 未知文本按 [WireConnectionStage::Unhandshaken]
/// 处理 —— 认不出阶段时按最保守的"未就绪"看待, 不去猜"可以对端发业务消息")
inline std::string_view wireConnectionStageText(WireConnectionStage stage) noexcept {
    switch (stage) {
        case WireConnectionStage::Unbound:
            return "unbound";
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

/// 连接阶段文本 -> 枚举 (未知文本返回 nullopt, 由调用方决定默认取值)
inline std::optional<WireConnectionStage> wireConnectionStageFromText(std::string_view text) {
    if (text == "unhandshaken") {
        return WireConnectionStage::Unhandshaken;
    }
    if (text == "unbound") {
        return WireConnectionStage::Unbound;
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

struct WireError {
    int         code = 0;
    std::string message;
};

/// 服务端日志转发 (Server -> Client)
struct WireLog {
    int         level = 0;
    std::string message;
};

/// 客户端请求当前模型信息 (Client -> Server)
struct WireGetModel {
    std::string sessionId;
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

/// 服务端模型信息响应 (Server -> Client)
struct WireModelInfo {
    std::string                      currentModel;
    std::vector<std::string>         models;
    std::vector<ModelCapabilityInfo> capabilities; ///< 各模型的多模态能力清单
    /// 回显请求的 reqId (0 = 本应答不对应某个请求, 属于广播)
    uint64_t reqId = 0;
    /// 是否为 agent-io 主动通告的模型变更 (切换模型/增删模型/切换会话/轮次携带模型)
    /// - true: 客户端应采用 `currentModel` (其它 client-io 的操作已改变服务端状态)
    /// - false: 查询应答或接入/切换时的状态快照, 客户端按自己的本地选择处理
    bool changed = false;
};

/// 客户端请求会话启动信息 (Client -> Server): 拉取已加载的 MCP/Skill/Memory 列表
struct WireGetAppendComponentInfo {
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 服务端加载组件响应 (Server -> Client): collectAppendComponentInfo 收集的结果
struct WireAppendComponentInfo {
    std::vector<AppendComponentNotification> notifications;
    uint64_t                                 reqId = 0;
};

/// 客户端请求当前会话 LLM 上下文消息 (Client -> Server)
struct WireGetContext {
    std::string sessionId;
    /// 只回最近这么多条上下文 (0 = 整份): 长上下文下调用方常常只需要尾部几条
    uint32_t tail = 0;
    uint64_t reqId = 0;
};

/// 服务端 LLM 上下文消息响应 (Server -> Client)
struct WireContextMessages {
    utilxx_base::Json messages;
    uint64_t          reqId = 0;
};

/// 客户端请求压缩当前会话上下文 (Client -> Server)
struct WireCompactContext {
    std::string sessionId;
    /// >0 时服务端在压缩**完成后**回 [WireAck] (data `{ok}`); 0 = 不回
    uint64_t reqId = 0;
};

/// 客户端请求持久化会话列表 (Client -> Server): 会话选择弹窗数据源
/// - 不携带 sessionId: 列举全部持久化会话, 与当前连接会话无关
/// - 支持分页 (keyset 游标): 客户端先请求最新一页, 浏览到末尾时按游标续取,
///   避免会话很多时一次性扫描/传输/渲染全部; limit == 0 为全部
struct WireListSessions {
    /// 游标: 仅返回排序位于该时间点之后的会话 (毫秒时间戳); <= 0 = 从最新开始
    int64_t beforeMs = 0;
    /// 游标平局裁决: 与 beforeMs 相同时间戳的会话按 sessionId 升序排列,
    /// 游标取"上一页最后一条"的 (lastActiveMs, sessionId)
    std::string beforeId;
    /// 页大小; 0 = 全部列举 (旧行为)
    uint32_t limit = 0;
    /// 关键词: 非空时按标题/展示历史正文的子串检索
    /// - 检索模式下忽略游标字段, 服务端按最近活动降序返回命中项 (含命中片段)
    /// - 老服务端不认识该字段: 忽略并返回普通列表 (客户端按未检索处理)
    std::string keyword;
    uint64_t    reqId = 0;
};

/// 服务端持久化会话列表响应 (Server -> Client)
/// - sessions 按最近活动时间降序排列 (最新在前); 分页响应仅含一页
struct WireSessionList {
    std::vector<SessionInfo> sessions;
    /// 持久化会话总数 (供客户端展示 x/y 与判断加载完成); 旧版服务端无此字段 → 0
    uint64_t totalCount = 0;
    /// 是否还有未加载的更早会话; 旧版服务端无此字段 → false (视为完整响应)
    bool hasMore = false;
    /// 全部持久化会话的占用字节数 (供界面显示存储占用与清理决策); 旧版服务端无此字段 → 0
    uint64_t totalBytes = 0;
    /// 取数失败的原因 (库打不开/目录读不了等); 空 = 本响应可用
    ///
    /// 失败时仍然回这一帧 (sessions 为空), 调用方据此区分“真的没有会话”与“没读出
    /// 来”; 旧版服务端无此字段 → 空 (按可用处理)
    std::string error;
    uint64_t    reqId = 0;
};

/// 客户端请求切换当前连接的会话 (Client -> Server): 将会话端点重新绑定到
/// 目标 sessionId, 服务端加载其历史并回推 Sync/模型/上下文统计 (见
/// SessionServerAgentIO::switchSession)
struct WireSwitchSession {
    std::string sessionId;
    /// >0 时服务端在切换**提交后**回 [WireAck] (data `{sessionId}`); 0 = 不回
    uint64_t reqId = 0;
};

/// 插件事件转发 (Server -> Client)
/// - 插件经事件总线发布的事件原样转发, **主题一路不变**: 插件主题为
///   `plugin.<插件名>.<事件>`, 主程序约定事件为 `agentxx.agent.host.<事件>`
/// - 客户端插件收到的是同一个字符串, 按主题前缀/全名过滤即可 (与 agent 端同一
///   套命名约定, 见 `agentxx/event/naming.h`)
/// - 主程序不解析载荷语义; 频率由插件自身控制
struct WirePluginData {
    /// 总线主题 (如 `plugin.agentxx_codegraph.progress`)
    std::string topic;
    /// JSON 载荷字符串 (语义由插件定义; 如 {"processed","total","current_file"})
    std::string data;
};

/// 客户端要 / 不要 agent 端广播的当前值与后续更新 (Client -> Server)
///
/// 客户端只登记界面真正读到的广播名: 服务端按名单读初值 + 订阅, 值变化时
/// 以 [WirePluginData] 转发过来。不抬协议版本: 旧服务端不认这个消息, 忽略即可。
struct WireBroadcastWatch {
    /// 要当前值与后续更新的广播 id
    std::vector<std::string> watch;
    /// 不再需要的广播 id
    std::vector<std::string> unwatch;
};

/// client 插件事件上行 (Client -> Server)
/// - client 侧插件 (`agentxx_client_plugin_create`) 经 `send_plugin_data` 发出的跨端事件;
///   服务端收到后把**同一个主题**发布到 agent 事件总线, 由 agent 侧插件按名订阅
/// - 主题归属 client 族: 插件数据 `agentxx.client.plugin.<插件名>.<事件>`,
///   主程序约定事件 `agentxx.client.host.<事件>` (服务端原样转发, 不会环回客户端)
/// - 主程序不解析载荷语义; 频率由插件自身控制 (与 WirePluginData 对称)
struct WirePluginDataUp {
    /// 主题 (client 族全名, 见上)
    std::string topic;
    /// JSON 载荷字符串 (语义由插件定义)
    std::string data;
    /// >0 时服务端在发布到 agent 总线后回 [WireAck]; 0 = 不回
    uint64_t reqId = 0;
};

/// 服务端消息队列同步 (Server -> Client)
struct WireMessageQueueUpdate {
    std::string                   sessionId;
    std::vector<MessageQueueItem> items;
    /// 队列状态 (取值见 SessionQueueState::text: idle/running/paused/draining;
    /// 空 = 旧服务端未提供). 客户端据此区分"正在排队执行"与"已暂停不再自动执行"
    std::string state;
};

/// 客户端请求清空消息队列 (Client -> Server)
struct WireClearMessageQueue {
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 客户端请求删除单条排队消息 (Client -> Server)
struct WireRemoveQueueItem {
    std::string sessionId;
    std::string itemId;
    /// >0 时回 [WireAck] (条目不存在 → `item_not_found`); 0 = 不回
    uint64_t reqId = 0;
};

/// 客户端请求打断当前会话执行并立即运行消息队列首条 (Client -> Server)
struct WireInterruptAndRunNext {
    std::string sessionId;
    uint64_t    reqId = 0;
};

/// 客户端请求 viewMessages 历史分页 (Client -> Server)
///
/// 背景: 长会话恢复时服务端仅同步末尾窗口 (SessionServerAgentIO::Config
/// ::initialSyncTailCount), 客户端 (TUI) 用户向上滚动到窗口顶部时经本消息
/// 分页拉取更早历史, 服务端以 WireViewMessagesPage 回应。
/// - 语义: 请求绝对下标区间 [max(0, beforeIndex - count), beforeIndex) 的消息
///   (viewMessages 为 append-only, 绝对下标恒定, 无竞态)
/// - beforeIndex == 0 视为 "从末尾向前取 count 条" (客户端首次加载时的默认请求;
///   正常分页流程中窗口顶部为 0 时已无更早消息, 客户端不应再请求)
struct WireGetViewMessages {
    std::string sessionId;
    /// 请求该绝对下标之前的消息 (exclusive 上界); 0 = 从末尾向前取
    uint64_t beforeIndex = 0;
    /// 请求条数; 0 = 服务端使用默认页大小
    uint32_t count = 0;
    uint64_t reqId = 0;
};

/// 服务端 viewMessages 历史分页响应 (Server -> Client)
/// - 携带绝对下标区间 [startIndex, startIndex + messages.size()) 的消息,
///   客户端前插到本地已加载窗口上方并按 (startIndex 差值) 做滚动锚定
struct WireViewMessagesPage {
    std::string sessionId;
    /// 本页首条消息在服务端完整 viewMessages 中的绝对下标
    uint64_t startIndex = 0;
    /// 服务端会话总消息数 (供客户端判断 hasMore: startIndex > 0 即还有更早消息)
    uint64_t                 totalCount = 0;
    std::vector<ViewMessage> messages;
    uint64_t                 reqId = 0;
};

/// 目录条目 (客户端-服务端文件浏览; name 为纯文件名/目录名不含图标, 图标由 UI 自主渲染)
struct WireDirEntry {
    std::string name;     ///< 文件名或目录名 (纯名称, 不含图标)
    std::string fullPath; ///< 服务端绝对路径
    uint64_t    sizeBytes = 0;
    bool        isDir     = false;
    bool        supported = true; ///< 当前模型是否支持该文件类型
    MediaType   mediaType = MediaType::Image;
};

/// 客户端请求列举服务端目录 (Client -> Server)
struct WireListDir {
    uint64_t    reqId = 0; ///< 请求自增序号
    std::string path;      ///< 服务端绝对路径 (空则使用服务端工作空间目录)
    std::vector<std::string> allowedExtensions; ///< 当前模型支持的文件扩展名白名单 (.png, .jpg 等)
};

/// 服务端列举目录响应 (Server -> Client)
struct WireListDirResult {
    uint64_t                  reqId = 0;
    bool                      ok    = false;
    std::string               currentDir;
    std::string               parentDir;
    std::vector<WireDirEntry> entries;
    std::string               error;
};

/// 客户端查询当前权限状态 (Client -> Server; 无载荷)
///
/// 界面 (TUI Info 侧边栏) 需要展示"完全授权"状态且用户可以切换, 而该状态
/// 由 agent 侧权限中间件持有, 因此客户端经本消息主动查询一次
/// (接入握手后 + 用户点击切换后), 服务端以 [WirePermissionState] 回应。
struct WireGetPermissionState {
    uint64_t reqId = 0;
};

/// 客户端设置"完全授权"状态 (Client -> Server)
struct WireSetFullAuth {
    /// true = 完全授权 (后续不再询问权限), false = 恢复询问
    bool fullAuth = true;
    /// >0 时服务端把生效后的状态回给发起方 (其余客户端仍收广播); 0 = 只广播
    uint64_t reqId = 0;
};

/// 服务端权限状态 (Server -> Client)
///
/// 三种来源共用同一消息: 查询响应 / 切换后的广播 / 状态变更广播
/// (用户在权限询问卡片勾选"完全授权所有权限"后, agent 侧中间件发布事件,
/// 服务端据此广播给所有已连接客户端, 多端界面保持一致)。
struct WirePermissionState {
    /// 是否已完全授权 (对应 PermissionMiddlewareHandle::isFullAuthorized)
    bool fullAuth = false;
    /// 回显请求的 reqId (0 = 状态变更广播, 不对应某个请求)
    uint64_t reqId = 0;
};

/// 客户端新增模型配置 (Client -> Server; TUI 选择模型弹窗顶部的"添加模型配置")
///
/// 服务端以此注册一个运行时可用的模型 (立即出现在模型列表、可切换) 并把配置
/// 写入数据目录的 `agentxx-config.yaml` (文件不存在则创建), 使其重启后仍可用。
/// 字段语义与 yaml `model.list` 条目一致 (见 agentxx::agent::ModelConfig)。
struct WireAddModel {
    std::string sessionId; ///< 发起请求的会话 (注册成功后该会话立即切换为新模型)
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

/// 新增模型配置的结果 (Server -> Client)
struct WireAddModelResult {
    bool        ok = false;
    std::string name;  ///< 新增的模型名 (ok=true 时客户端据此立即切换)
    std::string error; ///< 失败原因 (给用户看的文本; ok=true 时为空)
    uint64_t    reqId = 0;
};

// ---------------------------------------------------------------------------
// 会话重命名
// ---------------------------------------------------------------------------

/// 客户端重命名会话 (Client -> Server)
/// - 标题持久化到会话库 `meta.title`, 来源标记为用户命名 (不会被后续消息的自动
///   标题覆盖); 空标题被服务端拒绝
struct WireRenameSession {
    std::string sessionId;
    std::string title; ///< 新标题 (单行; 服务端按原样去首尾空白后保存)
    uint64_t    reqId = 0;
};

/// 服务端重命名结果 (Server -> Client)
struct WireRenameSessionResult {
    std::string sessionId;
    std::string title; ///< 生效后的标题 (ok=true 时非空)
    std::string error; ///< 失败原因 (给用户看的文本; ok=true 时为空)
    bool        ok    = false;
    uint64_t    reqId = 0;
};

/// 客户端请求删除模型配置 (Client -> Server)
struct WireRemoveModel {
    std::string sessionId;
    std::string name; ///< 待删除的模型名称
    uint64_t    reqId = 0;
};

/// 删除模型配置的结果 (Server -> Client)
struct WireRemoveModelResult {
    std::string name;
    bool        ok = false;
    std::string error; ///< 失败原因 (给用户看的文本; ok=true 时为空)
    uint64_t    reqId = 0;
};

/// 主程序/客户端注册的工具元数据
struct WireHostToolInfo {
    std::string       name;              ///< 工具名
    std::string       description;       ///< 工具描述
    utilxx_base::Json inputSchema;       ///< JSON Schema 对象
    uint32_t          timeoutSec    = 0; ///< 超时秒数 (0 = 不限)
    uint32_t          maxConcurrent = 0; ///< 最大并发数 (0 = 默认)
};

/// 客户端注册 host tool (Client -> Server)
struct WireHostToolRegister {
    std::string                   sessionId;
    std::vector<WireHostToolInfo> tools;
    /// >0 时回 [WireAck] (data `{registered[], failed[{name,error}]}`); 0 = 不回
    uint64_t reqId = 0;
};

/// 客户端注销 host tool (Client -> Server)
struct WireHostToolUnregister {
    std::string              sessionId;
    std::vector<std::string> names;
    /// >0 时回 [WireAck] (data `{removed[]}`); 0 = 不回
    uint64_t reqId = 0;
};

/// 服务端请求客户端执行 host tool (Server -> Client)
struct WireHostToolCall {
    int64_t     callId = 0;
    std::string sessionId;
    std::string name;
    std::string argsJson;
    uint32_t    timeoutSec = 0;
};

/// 客户端返回 host tool 执行结果 (Client -> Server)
struct WireHostToolResult {
    int64_t     callId = 0;
    bool        ok     = false;
    std::string resultJson;
    std::string errorMessage;
    /// >0 时回 [WireAck] (未知 callId → `call_not_found`); 0 = 不回
    uint64_t reqId = 0;
};

/// 命令类请求的通用应答 (Server -> Client)
///
/// 请求方在请求里带 `reqId != 0` 时, 服务端在处理完成后回一条本消息: 没有
/// 专属应答类型的命令 (`cancel` / `select_model` / `switch_session` /
/// `compact_context` / `host_tool_register` 等) 都用它表达"已处理"与失败原因。
///
/// - `reqId == 0` 不回 (旧客户端不认识本消息类型, WS 解码遇到未知类型会断开)
/// - `ok == false` 时 `reason` 是机器可读的失败原因 (`model_not_found` /
///   `interrupt_not_found` / `session_mismatch` / `item_not_found` /
///   `call_not_found` / `no_permission_middleware` ...), `error` 是给人看的说明
/// - `data` 按请求类型约定 (如 `select_model` 给 `{model}`, `host_tool_register`
///   给 `{registered[], failed[]}`); 没有数据时为 null
struct WireAck {
    uint64_t          reqId = 0;
    bool              ok    = false;
    std::string       reason;
    std::string       error;
    utilxx_base::Json data;
};

/// 所有可能的线消息类型 (tagged variant)
using WireMessage = std::variant<
    WireHello,
    WireHelloAck,
    WireUserInput,
    WireInputAck,
    WireCancel,
    WireSelectModel,
    WireInterruptRequest,
    WireInterruptResponse,
    WireInterruptExpired,
    WireDelta,
    WireSyncPayload,
    WireTurnResult,
    WireContextStats,
    WireError,
    WireLog,
    WireGetModel,
    WireModelInfo,
    WireGetAppendComponentInfo,
    WireAppendComponentInfo,
    WireGetContext,
    WireCompactContext,
    WireContextMessages,
    WireListSessions,
    WireSessionList,
    WireSwitchSession,
    WirePluginData,
    WirePluginDataUp,
    WireBroadcastWatch,
    WireMessageQueueUpdate,
    WireClearMessageQueue,
    WireRemoveQueueItem,
    WireInterruptAndRunNext,
    WireGetViewMessages,
    WireViewMessagesPage,
    WireListDir,
    WireListDirResult,
    WireGetPermissionState,
    WireSetFullAuth,
    WirePermissionState,
    WireAddModel,
    WireAddModelResult,
    /// 会话重命名 (追加在末尾保持既有变体下标稳定)
    WireRenameSession,
    WireRenameSessionResult,
    /// 模型删除与 host tool
    WireRemoveModel,
    WireRemoveModelResult,
    WireHostToolRegister,
    WireHostToolUnregister,
    WireHostToolCall,
    WireHostToolResult,
    /// 命令类请求的通用应答 (追加在末尾保持既有变体下标稳定)
    WireAck>;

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

    /// 会话切换通知: 更新客户端重连时握手携带的 sessionId, 并复位增量重放状态
    /// (新会话的 delta seq 独立编号, 旧会话的 seq 不再适用)。
    /// - WS 客户端模式: 覆写实现 (见 WsAgentIOTransport)
    /// - Channel/服务端模式: 无重连, 默认 no-op
    /// 线程安全: 可从任意线程调用 (实现内部投递回自身 executor)
    virtual void updateReconnectSessionId(std::string /*newSessionId*/) {}

    /// 当前连接阶段
    /// - 进程内 Channel 传输建立即可用, 默认返回 [WireConnectionStage::Ready]
    /// - WS 传输覆写为真实阶段 (握手/重连/关闭)
    virtual WireConnectionStage stage() const noexcept {
        return WireConnectionStage::Ready;
    }

    /// 更新连接阶段 (默认忽略: 进程内传输没有阶段变化)
    /// - 由端点在对端握手完成、版本被拒、关闭时调用; WS 实现记录并打日志
    /// - 线程安全: 可从任意线程调用
    virtual void setStage(WireConnectionStage /*stage*/, std::string_view /*reason*/) {}
};

} // namespace agent
} // namespace agentxx
