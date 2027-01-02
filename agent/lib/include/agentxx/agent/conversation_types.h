#pragma once

#include <filesystem>
#include <memory>

#include "agentxx/base/media_attachment.h"
#include "agentxx/base/input_types.h"
#include "agentxx/util/invisible_text.h"
#include "agentxx/util/tool_result.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

/// UI 展示消息 (server Session::viewMessages / wire Sync / client 渲染共用)
///
/// 设计: 通用字段 (role/text/时间戳/折叠) 平铺, 角色专属字段按 role 放入
/// optional 子结构, 避免单结构背负所有角色的字段:
/// - Role::Tool:      tool (toolName/toolCallId/toolResult/toolFinished/diff)
/// - Role::Tip:       tip (tipLevel/running/interrupt/turnStats)
///
/// 角色只决定**展示**形态, 与 LLM 上下文里的角色无关: 事件中心投递的输入在上下文里
/// 仍是 user 消息, 展示历史里是 Role::Event (见 [roleOfInputSource])。
///
/// 注意: 纯 UI 交互状态 (输入框编辑文本/选中项/校验提示/结果回传通道等) 不属于
/// 消息内容, 由渲染端 (如 TUI MessageListComponent) 独立维护, 不进入本结构。
///
/// 序列化 (toJson/fromJson) 供 wire Sync 与链式哈希使用; 角色专属字段只在
/// 对应 role 时输出/解析。
struct ViewMessage {
    enum class Role : uint8_t {
        User,
        Assistant,
        Think,
        System,
        Tool,
        /// 消息提示 (也用于“等待中断处理”的提示消息, 附 [TipInterrupt])
        Tip,
        /// 事件中心投递的输入 (展示专用; 上下文里仍是 user 消息)
        /// - 正文是事件中心渲染好的 `[Event] ...` 文本, 事件名取结构化来源字段 `source`
        /// - 正文通常很长, 默认折叠展示 (见 [makeText])
        Event
    };
    /// 提示消息级别 (Role::Tip 使用)
    enum class TipLevel : uint8_t {
        Info,
        Warning,
        Error
    };
    /// 提示消息里中断的状态 (只有 `Pending` 的条目算待处理中断)
    enum class TipInterruptStatus : uint8_t {
        Pending,   ///< 等待用户处理
        Handled,   ///< 已提交 (resultText 是结果展示文本)
        Canceled,  ///< 用户取消了这份中断
        Timeout,   ///< 等待超时
        Invalid    ///< 失效 (源会话已终止/回收)
    };
    /// 提示消息附带的中断信息 (等待用户处理的中断)
    struct TipInterrupt {
        int64_t            interruptId = 0; ///< 待处理中断的 id (全局唯一)
        std::string        node;          ///< 中断源节点名
        std::string        handle;        ///< 中断 handle 名
        TipInterruptStatus status = TipInterruptStatus::Pending; ///< 中断状态
        std::string        resultText;    ///< 终态时的结果摘要
    };

    // ---- Role::Tool 专属 ----
    struct ToolData {
        std::string toolName;
        std::string toolCallId;
        std::string toolResult;
        /// edit 工具参数 unified diff (server 生成预留; 当前渲染端自行计算, 未处理)
        std::string diff;
        bool        toolFinished = false;
        /// 本次工具调用的终态 (由执行层给出, 不看结果文本)
        /// - 来源: 工具返回的 `ToolResult.status` / 执行期异常 / 工具不存在 /
        ///   参数非法 / 权限拒绝 / 重复调用被拒 / 插件终态 / 插件超时 / MCP isError
        /// - 客户端**不认识的取值一律按 `Ok` 处理** (向前兼容)
        agentxx::util::ToolStatus status = agentxx::util::ToolStatus::Ok;
    };

    // ---- Role::Tip 专属 ----
    /// 轮次统计提示的结构化数据 (轮次结束时由 agent 写入)
    /// - 展示端据此特化渲染; text 里同时保留一份单行摘要, 供不认识本字段的对端显示
    /// - 耗时与时间取自消息自身的 durationMs / startTimeMs (完成时刻 = 两者之和)
    struct TurnStats {
        /// 本轮使用 (最后使用) 的模型名; 空 = 没有模型名
        std::string modelName;
        /// 本轮 LLM API 平均生成速度 (token/s, 估算值); 0 = 本轮无流式输出
        double tps = 0.0;
        /// 本轮输入 (prompt) token 合计; 含命中缓存与写入缓存的输入
        int64_t promptTokens = 0;
        /// 本轮输出 (completion) token 合计
        int64_t completionTokens = 0;
        /// 本轮合计 (prompt + completion)
        int64_t totalTokens = 0;
        /// 本轮其中命中 prompt 缓存的 token 合计 (命中率 = 它与 promptTokens 之比)
        int64_t cachedPromptTokens = 0;
        /// 本轮触发上下文压缩的次数
        uint32_t compactionCount = 0;
    };

    struct TipData {
        TipLevel tipLevel = TipLevel::Info;
        /// 提示对应的工作仍在进行 (典型: "正在压缩上下文")
        /// - 界面据此在折叠标记处显示加载动画; 动画等级不足时退回静态标记
        /// - 由发起方在同一条消息 (同一 id) 的两次写入上置位/清除: 开始插入时
        ///   置 true, 结束时随结果文本一起更新为 false
        /// - 从会话库读回的历史消息一律按 false 处理 (见 SessionStore 加载),
        ///   避免进程退出时未结束的提示重开后一直转动
        bool running = false;
        /// 等待用户处理的中断 (没有时为 nullopt)
        /// - 客户端看到有值时按中断提示渲染状态, 不渲染可点击表单
        std::optional<TipInterrupt> interrupt = std::nullopt;
        /// 轮次统计提示的结构化数据 (没有时为 nullopt)
        std::optional<TurnStats> turnStats = std::nullopt;
    };

    // ---- Role::Think 专属 ----
    struct ThinkData {
        int  reasoningTokens = 0;     ///< 思考消耗 token 数 (若网关提供)
        bool isEncrypted     = false; ///< 是否为加密 thinking 内容
    };

    std::optional<ToolData> tool = std::nullopt; ///< Role::Tool 有效

    // ---- 成员: 按对齐/尺寸从大到小排列, 减少结构体内填充字节 ----
    // ---- 通用字段 (所有 role) ----
    /// 历史消息 id (服务端 appendViewMessage 分配, 全端一致)
    std::string id;
    /// 正文: User/Assistant/Think/System 消息文本; Tool 消息为工具参数
    /// (arguments JSON 字符串, 与渲染侧现有约定一致)
    std::string text;

    /// 来源标记 (空 = 用户自己输入的)
    /// - `event:<事件名>`: 事件中心投递的事件输入 (见 [events.md](/docs/zh-cn/design/events.md)),
    ///   此时角色为 Role::Event (见 [roleOfInputSource]); 处理路径与用户输入相同
    /// - 正文已经是渲染好的 `[Event] ...` 文本, 带结构化来源是为了让渲染端
    ///   不必解析正文
    std::string source;

    /// 多模态媒体附件列表
    std::vector<MediaAttachment> attachments;
    int64_t                      startTimeMs = 0; ///< 开始时间戳 (毫秒, Unix 时间戳)
    int64_t                      durationMs  = 0; ///< 运行时长 (毫秒)
    std::optional<ThinkData>     think       = std::nullopt; ///< Role::Think 有效
    std::optional<TipData>       tip         = std::nullopt; ///< Role::Tip 有效
    Role                         role        = Role::User;
    /// 折叠展示 (User/Think/Tool/System/Tip/Event 消息; 点击可折叠/展开)
    bool collapsed = false;

    /// 便捷构造: 纯文本消息 (User/Assistant/Think/System/Tip/Event)
    /// - Tip 消息自动创建 tip 子结构 (tipLevel 默认 Info), 且默认折叠展示
    ///   (提示类消息内容通常较长, 折叠避免占据消息列表空间, 点击可展开)
    /// - Event 消息同样默认折叠: 事件正文是事件中心渲染好的多行文本, 展开了一屏放不下
    static ViewMessage
        makeText(Role role, std::string text, int64_t startTimeMs = 0, int64_t durationMs = 0) {
        ViewMessage m;
        m.role        = role;
        m.text        = std::move(text);
        m.startTimeMs = startTimeMs;
        m.durationMs  = durationMs;
        if (role == Role::Tip) {
            m.tip = TipData{};
        }
        if (role == Role::Tip || role == Role::Event) {
            m.collapsed = true;
        }
        return m;
    }

    /// 按输入来源得到展示角色
    /// - 事件中心投递的输入 (`event:<事件名>`) 用 Role::Event, 其余 (用户自己输入、
    ///   内部注入) 用 Role::User
    /// - 服务端写入展示历史与客户端 TurnStart 回显共用这一份判定
    ///
    /// - `args`:
    ///     - [source] 来源标记 (空 = 用户自己输入)
    ///
    /// - `return` 展示角色 (Role::Event / Role::User)
    static Role roleOfInputSource(std::string_view source) noexcept {
        return eventNameOfInputSource(source).empty() ? Role::User : Role::Event;
    }

    /// 该消息是否有可展示的内容 (写入/加载时用它过滤"看不见"的消息)
    ///
    /// 判据 (只含空白/零宽占位符的正文视为无内容):
    /// - 带附件的消息恒为有内容 (附件卡片本身可见)
    /// - Think: 正文可见, 或带有加密思考/token 统计 (头部会展示这些信息);
    ///   **只有耗时的空思考不算** —— 它渲染出来只剩一个 `[思考]` 头部行,
    ///   看上去就是一条空消息
    /// - Tool / Event: 恒为有内容 (工具头部名称/参数与事件头部行始终可见)
    /// - Tip: 带中断信息时恒为有内容; 其余正文可见即算有内容
    /// - 其余角色 (User/Assistant/System): 正文可见即算有内容
    ///
    /// - `return` 该消息值得出现在展示历史里时为 true
    bool hasVisibleContent() const {
        if (!attachments.empty()) {
            return true;
        }
        switch (role) {
            case Role::Tool:
            case Role::Event:
                return true;
            case Role::Tip:
                if (tip && (tip->interrupt.has_value() || tip->turnStats.has_value())) {
                    return true;
                }
                return !agentxx::util::isVisuallyBlank(text);
            case Role::Think:
                if (think && (think->isEncrypted || think->reasoningTokens > 0)) {
                    return true;
                }
                return !agentxx::util::isVisuallyBlank(text);
            case Role::User:
            case Role::Assistant:
            case Role::System:
                return !agentxx::util::isVisuallyBlank(text);
        }
        return true;
    }

    /// 序列化为 wire/哈希 JSON (角色专属字段按 role 输出)
    utilxx_base::Json toJson() const;
    /// 从 wire/哈希 JSON 解析; 非法 role 或缺省字段时按默认值解析。
    /// - 有专属子结构的 role (Tool/Tip/Interrupt/Think) 在该 role 下保证子结构非空
    ///   (JSON 里缺字段就按默认值构造)
    /// - User/System/Assistant/Event 没有专属子结构, 对应成员保持为空
    static ViewMessage fromJson(const utilxx_base::Json& j);
};

/// 轮次统计提示的单行摘要: 「模型 · 速度 · 耗时 · 时间」
/// - 折叠态预览与 Tip 的回退文本 (text) 共用, 保持旧版单行格式
/// - 空模型名与 0 速度直接省略, 不留下空的分隔符
///
/// - `args`:
///     - [stats]      结构化轮次统计
///     - [startTimeMs] 轮次开始时间 (毫秒时间戳)
///     - [durationMs]  轮次耗时 (毫秒)
///
/// - `return` 拼好的单行摘要文本
inline std::string viewMessageTurnStatsSummary(
    const ViewMessage::TurnStats& stats,
    int64_t                       startTimeMs,
    int64_t                       durationMs
) {
    std::string out;
    auto        append = [&out](std::string_view part) {
        if (part.empty()) {
            return;
        }
        if (!out.empty()) {
            out += " · ";
        }
        out.append(part);
    };
    if (!stats.modelName.empty()) {
        append(stats.modelName);
    }
    if (stats.tps > 0.0) {
        append(fmt::format("{:.1f}t/s", stats.tps));
    }
    append(utilxx_base::formatDurationMilliseconds(durationMs));
    append(utilxx_base::formatTimestampMilliseconds(startTimeMs + durationMs));
    return out;
}

/// 会话列表条目摘要 (会话选择弹窗展示用)
/// - sessionId:     会话唯一标识
/// - title:        会话名称 (取首条用户消息的单行预览; 无用户消息时为空, 展示端回退 sessionId)
/// - lastActiveMs: 最近活动时间 (毫秒时间戳; 取末条消息开始时间, 无消息时为 0)
struct SessionInfo {
    std::string sessionId;
    std::string title;
    int64_t     lastActiveMs = 0;
    /// 会话种类 (会话库 meta session_kind: `agent` 根会话 / `subagent` 派生会话)
    std::string kind;
    /// 派生会话的 agent 类型名 (根会话为空)
    std::string agentType;
    /// 派生会话的创建者会话 id (根会话为空)
    std::string creatorSessionId;
    /// 会话占用磁盘字节数 (目录下全部文件之和; 内存会话为 0)
    /// - 界面用它决定要不要清理, 不参与排序或过滤
    uint64_t storeBytes = 0;
    /// 检索命中片段 (仅检索结果填充, 普通列表为空)
    /// - 正文命中时为关键词附近的文本片段; 标题命中时为空 (标题本身即命中处)
    std::string snippet;
};

/// 加载组件通知：显示加载的插件/MCP/Skill/Memory 信息
struct AppendComponentNotification {
    enum class Type : uint8_t {
        Mcp,    // MCP 工具
        Skill,  // Skill
        Memory, // Memory 文件
        Plugin, // Agent 侧加载的插件
    };
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
    std::string name;         // 名称 (MCP 命名空间 / Skill 名 / Memory 文件名)
    std::string errorMessage; // 失败时的错误信息

    Type type;
    bool success; // 是否加载成功
};

struct WireDelta {
    /// 生成阶段 (GenStatus 使用): 模型节点执行期间 UI 占位提示的位置
    ///
    /// 占位提示只用于填补"节点已开始执行但尚无任何可见输出"的空档:
    /// - [Waiting]: 请求已发出, 首个 token 未到达 → UI 展示"等待响应"
    /// - [ToolCall]: 正在接收工具调用参数 (参数不完整, 内容无法展示) → UI 展示"正在调用工具"
    /// - [Done]: 生成结束 (节点结束/出错/取消) → UI 清除占位提示
    ///
    /// 首个正文/思考 token 或历史行 (insert_message) 到达时, UI 自行清除占位提示
    /// (占位内容所在位置被真实消息取代)
    enum class GenPhase : uint8_t {
        Waiting,
        ToolCall,
        Done,
    };

    /// 会话增量操作 (展示历史单写者: 服务端生成, 客户端只按 id 应用)
    ///
    /// 一条展示消息怎么成型只有一处实现 (服务端): 消息边界、正文归组、耗时、
    /// 可见性、折叠默认值、提示与中断表单都由服务端构造并分配 id, 客户端只做三种
    /// 动作 —— 按 id 追加文本 (token)、整条 upsert (insert/update)、丢弃流式项
    /// (stream_end)。
    ///
    /// 常规一轮的 op 顺序:
    /// ```text
    /// insert_message(user) -> turn_start -> gen_status
    /// -> stream_begin -> text_token* -> insert_message(定稿行)
    /// -> insert_message(tool 行) -> update_message(tool 结果)
    /// -> ... -> turn_end
    /// ```
    enum class Type : uint8_t {
        /// 一段流式消息开始 (客户端在末尾起一条流式项)
        StreamBegin,
        /// 往该 msgId 追加正文
        TextToken,
        /// 往该 msgId 追加思考
        ThinkToken,
        /// 历史里出现一行 (分段定稿 / 用户输入 / 工具行 / 提示 / 中断头); 按 id upsert
        InsertMessage,
        /// 按 id 整条覆盖 (工具结果写回 / 定稿对账 / 提示运行标记)
        UpdateMessage,
        /// 该流到此为止且没有历史行 (整段视觉为空): 客户端丢弃该流式项
        StreamEnd,
        /// 轮次开始标记 (用户行本身走 InsertMessage)
        TurnStart,
        TurnEnd,
        NodeStart,
        NodeEnd,
        /// 模型生成阶段 (占位提示; 仅 UI 展示, 不入会话历史)
        /// - 由 agent 在模型节点开始执行 (GenPhase::Waiting) 与开始接收工具调用
        ///   参数 (GenPhase::ToolCall) 时下发, 生成结束下发 GenPhase::Done
        /// - toolName: ToolCall 阶段已解析出的工具名 (可能为空: 工具名尚未到达)
        GenStatus,
    };

    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节

    /// 会话地址 (agentId = 根 id; sessionId = 该根下的会话 id)
    /// - 一条连接可以同时关注多个根、多个会话, 客户端按这两个字段分流
    std::string agentId;
    std::string sessionId;

    /// token 文本 (TextToken/ThinkToken 追加的正文)
    std::string text;

    /// 所有消息级操作 (token/insert/update/stream_begin/stream_end) 的寻址键,
    /// 非空且由服务端分配
    std::string msgId;

    /// GenStatus 专用: ToolCall 阶段已解析出的工具名 (其余操作为空)
    std::string toolName;

    std::string nodeName;

    uint64_t seq = 0;

    // 运行时长统计
    int64_t startTimeMs = 0; // 开始时间戳 (毫秒; StreamBegin/TurnStart/TurnEnd)
    int64_t durationMs  = 0; // 运行时长 (毫秒; TurnEnd)

    // 轮次统计 (TurnEnd 使用): 本轮会话 LLM API 平均生成速度 (token/s, 估算值)
    // - 0 = 本轮无 LLM 流式输出 (如纯工具错误轮)
    double tps = 0.0;

    /// 完整 ViewMessage 载荷 (InsertMessage / UpdateMessage 使用, id 必填)
    std::shared_ptr<ViewMessage> message = nullptr;

    /// StreamBegin 的段角色 (Assistant / Think)
    ViewMessage::Role streamRole = ViewMessage::Role::Assistant;

    /// StreamBegin 携带的思考元数据 (加密思考/token 统计; 其余操作为空)
    std::optional<ViewMessage::ThinkData> think = std::nullopt;

    Type type = Type::TextToken;

    // GenStatus: 模型生成阶段 (占位提示)
    GenPhase genPhase = GenPhase::Done;
};

/// 会话消息队列状态 (取代"两个 bool"的隐式状态)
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

/// 排队等待发送的消息条目 (服务端按会话维护, 同步到客户端展示)
struct MessageQueueItem {
    std::string id;    ///< 条目唯一标识 (如 "q-1")
    std::string text;  ///< 消息内容
    std::string model; ///< 本条消息指定的待应用模型 (空 = 默认/当前)
    std::vector<MediaAttachment> attachments;     ///< 排队项保留附件
    int64_t                      createdAtMs = 0; ///< 创建时间戳 (毫秒)
    /// 投递模式 (取值见 agentxx::agent::InputDelivery; 空 = next-turn)
    std::string delivery;
    /// 来源标记 (`event:<名字>` 等; 用户输入为空)
    /// - 只在服务端内部使用, **不进 wire 序列化** (客户端结构与协议不变)
    std::string source;
    /// 是否为进程重启后恢复的待确认输入:
    /// 恢复项不会自动执行, 由用户确认 (发送新输入解除暂停) 或删除
    bool recovered = false;
    /// 提交方要求"结果必须进上下文" (事件投递的后台任务结果等)
    /// - 轮次还在跑时提出, 所以到轮末才知道本次轮次是否要置暂停: 有条目带了
    ///   这个标记就不置暂停, 否则它要等到用户下次发消息才被执行
    bool resumeRequested = false;
};

/// 会话内待注入的输入 (next-step / inject) 复用 [MessageQueueItem] 这一种待处理输入类型
/// - 排队条目等待"下一个轮次", 待注入输入等待"下一个安全的 modelcall 边界"
/// - 待注入输入存在 [Session] 自己身上 (不随会话运行时停止而丢), 不进入消息队列
/// - 字段使用约定: 只用到 id / text / model / source / delivery / attachments / createdAtMs

/// 带持久化序号的展示历史消息
/// - `seq` 为该消息在会话库 `view_message.seq` 中的序号 (会话内单调递增)
/// - 断线重连增量补拉时按序号取差量 (见 SessionStore::loadViewMessagesAfter)
struct SequencedViewMessage {
    uint64_t    seq = 0;
    ViewMessage message;
};

struct WireSyncPayload {
    /// 本批 messages 首条在服务端完整展示历史中的绝对下标
    /// - 完整同步: 0
    /// - 尾窗同步 (历史分页): 窗口起始下标 (>0 表示上方还有更早消息未同步),
    ///   客户端据此支持"向上滚动加载更早历史"
    uint64_t                 fromIndex = 0;
    std::vector<ViewMessage> messages;
    /// 服务端会话总消息数 (0 = 未提供/未知; 完整同步时 == messages.size())
    uint64_t                      totalMessages = 0;
    std::vector<MessageQueueItem> messageQueue;

    /// 本快照对应的服务端增量序号 (SessionMeta::deltaSeq):
    /// 快照已包含 seq <= deltaSeq 的全部增量, 客户端据此重置去重用的序号。
    /// - 服务端进程重启/会话重建后 seq 从 0 重新计数, 客户端若保留旧序号
    ///   (如 5000) 则会把新会话的 seq=1,2,... 全部判为重复并丢弃 (界面不再刷新)
    /// - 0 = 未提供/无会话 (客户端按"复位为 0"处理, 放行后续全部增量)
    uint64_t deltaSeq = 0;

    /// 消息队列状态 (取值见 SessionQueueState; 空 = 旧服务端未提供)
    std::string queueState;

    /// 本快照最后一条展示消息的持久化序号 (0 = 无消息/未提供)
    /// - 客户端记录后在重连 hello 中回传 (`WireHello::afterViewSeq`), 请求
    ///   "该序号之后"的增量补拉, 避免重连时重传整个尾窗
    uint64_t lastViewSeq = 0;

    /// 本批消息是否为**增量补拉**
    /// - true: `messages` 是既有历史尾部的追加内容, 客户端应按 msg.id 去重后追加,
    ///   不得整体替换本地历史
    /// - false (默认): 全部或尾窗快照, 客户端整体替换本地历史
    bool incremental = false;

    /// 进行中的流式消息 (直播槽 Session::viewHistory().streamingView): 完整/尾窗同步时携带,
    /// 供"中途接入"的客户端补上这半截内容
    /// - 空 = 当前没有进行中的流
    /// - 不在 messages 里, 也不计入 fromIndex/totalMessages/lastViewSeq
    std::optional<ViewMessage> streaming;

    /// 本份快照的会话地址 (agentId = 根 id; sessionId = 该根下的会话 id)
    /// - 一条连接可以同时关注多个会话, 客户端按这两个字段分流
    std::string agentId;
    std::string sessionId;
};

// ---------------------------------------------------------------------------
// ViewMessage <-> json (wire Sync / 链式哈希共用)
// ---------------------------------------------------------------------------

inline std::string_view viewMessageRoleToString(ViewMessage::Role role) noexcept {
    using R = ViewMessage::Role;
    switch (role) {
        case R::User:
            return "user";
        case R::Assistant:
            return "assistant";
        case R::Think:
            return "thinking";
        case R::System:
            return "system";
        case R::Tip:
            return "tip";
        case R::Tool:
            return "tool";
        case R::Event:
            return "event";
    }
    return "user";
}

inline std::optional<ViewMessage::Role> viewMessageRoleFromString(std::string_view s) noexcept {
    using R = ViewMessage::Role;
    if (s == "user") {
        return R::User;
    }
    if (s == "assistant") {
        return R::Assistant;
    }
    if (s == "thinking") {
        return R::Think;
    }
    if (s == "system") {
        return R::System;
    }
    if (s == "tip") {
        return R::Tip;
    }
    if (s == "tool") {
        return R::Tool;
    }
    if (s == "event") {
        return R::Event;
    }
    return std::nullopt;
}

inline std::string_view viewMessageTipLevelToString(ViewMessage::TipLevel l) noexcept {
    using T = ViewMessage::TipLevel;
    switch (l) {
        case T::Warning:
            return "warning";
        case T::Error:
            return "error";
        case T::Info:
            return "info";
    }
    return "info";
}

inline ViewMessage::TipLevel viewMessageTipLevelFromString(std::string_view s) noexcept {
    using T = ViewMessage::TipLevel;
    if (s == "warning") {
        return T::Warning;
    }
    if (s == "error") {
        return T::Error;
    }
    return T::Info;
}

inline std::string_view viewMessageTipInterruptStatusToString(
    ViewMessage::TipInterruptStatus s
) noexcept {
    using S = ViewMessage::TipInterruptStatus;
    switch (s) {
        case S::Handled:
            return "handled";
        case S::Canceled:
            return "canceled";
        case S::Timeout:
            return "timeout";
        case S::Invalid:
            return "invalid";
        case S::Pending:
        default:
            return "pending";
    }
}

inline ViewMessage::TipInterruptStatus
    viewMessageTipInterruptStatusFromString(std::string_view s) noexcept {
    using S = ViewMessage::TipInterruptStatus;
    if (s == "handled") {
        return S::Handled;
    }
    if (s == "canceled") {
        return S::Canceled;
    }
    if (s == "timeout") {
        return S::Timeout;
    }
    if (s == "invalid") {
        return S::Invalid;
    }
    return S::Pending;
}

inline utilxx_base::Json ViewMessage::toJson() const {
    utilxx_base::Json j = utilxx_base::Json::object();
    if (!id.empty()) {
        j["id"] = id;
    }
    j["role"]        = std::string(viewMessageRoleToString(role));
    j["text"]        = text;
    j["startTimeMs"] = startTimeMs;
    j["durationMs"]  = durationMs;
    if (!source.empty()) {
        j["source"] = source;
    }
    if (collapsed) {
        j["collapsed"] = true;
    }
    if (tool) {
        utilxx_base::Json t = utilxx_base::Json::object();
        if (!tool->toolName.empty()) {
            t["tool_name"] = tool->toolName;
        }
        if (!tool->toolCallId.empty()) {
            t["tool_call_id"] = tool->toolCallId;
        }
        if (!tool->toolResult.empty()) {
            t["tool_result"] = tool->toolResult;
        }
        if (!tool->diff.empty()) {
            t["diff"] = tool->diff;
        }
        if (tool->toolFinished) {
            t["tool_finished"] = true;
        }
        // 终态只在非 Ok 时写入 (键为字符串名, 客户端不认识的取值按 Ok 处理)
        if (tool->status != agentxx::util::ToolStatus::Ok) {
            t["status"] = std::string{agentxx::util::toolStatusName(tool->status)};
        }
        j["tool"] = std::move(t);
    }
    if (tip) {
        utilxx_base::Json t = utilxx_base::Json::object();
        t["tip_level"]      = std::string(viewMessageTipLevelToString(tip->tipLevel));
        if (tip->running) {
            t["running"] = true;
        }
        if (tip->interrupt) {
            const auto&       in = *tip->interrupt;
            utilxx_base::Json it = utilxx_base::Json::object();
            it["interrupt_id"]   = in.interruptId;
            it["node"]           = in.node;
            it["handle"]         = in.handle;            it["status"]         = std::string(viewMessageTipInterruptStatusToString(in.status));
            if (!in.resultText.empty()) {
                it["result_text"] = in.resultText;
            }
            t["interrupt"] = std::move(it);
        }
        if (tip->turnStats) {
            const auto&       ts  = *tip->turnStats;
            utilxx_base::Json tsj = utilxx_base::Json::object();
            if (!ts.modelName.empty()) {
                tsj["model"] = ts.modelName;
            }
            if (ts.tps > 0.0) {
                tsj["tps"] = ts.tps;
            }
            if (ts.promptTokens != 0) {
                tsj["prompt_tokens"] = ts.promptTokens;
            }
            if (ts.completionTokens != 0) {
                tsj["completion_tokens"] = ts.completionTokens;
            }
            if (ts.totalTokens != 0) {
                tsj["total_tokens"] = ts.totalTokens;
            }
            if (ts.cachedPromptTokens != 0) {
                tsj["cached_prompt_tokens"] = ts.cachedPromptTokens;
            }
            if (ts.compactionCount != 0) {
                tsj["compaction_count"] = static_cast<int64_t>(ts.compactionCount);
            }
            t["turn_stats"] = std::move(tsj);
        }
        j["tip"] = std::move(t);
    }
    if (think) {
        utilxx_base::Json th = utilxx_base::Json::object();
        if (think->reasoningTokens > 0) {
            th["reasoning_tokens"] = think->reasoningTokens;
        }
        if (think->isEncrypted) {
            th["is_encrypted"] = true;
        }
        if (!th.empty()) {
            j["think"] = std::move(th);
        }
    }
    if (!attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& a : attachments) {
            arr.push_back(a.toJson());
        }
        j["attachments"] = std::move(arr);
    }
    return j;
}

inline ViewMessage ViewMessage::fromJson(const utilxx_base::Json& j) {
    ViewMessage m;
    m.id          = j.value("id", std::string{});
    m.text        = j.value("text", std::string{});
    m.source      = j.value("source", std::string{});
    m.startTimeMs = j.value("startTimeMs", j.value("start_time_ms", int64_t{0}));
    m.durationMs  = j.value("durationMs", j.value("duration_ms", int64_t{0}));
    m.collapsed   = j.value("collapsed", false);
    if (auto role = viewMessageRoleFromString(j.value("role", std::string{}))) {
        m.role = *role;
    } else {
        m.role = ViewMessage::Role::User;
    }
    // 角色专属子结构: 有子结构的 role 在该 role 下保证非空 (渲染端可直接解引用),
    // 缺字段按默认值构造; User/System/Assistant/Event 没有子结构, 不构造
    switch (m.role) {
        case ViewMessage::Role::Tool: {
            ViewMessage::ToolData t;
            if (j.contains("tool")) {
                const auto& tj = j["tool"];
                t.toolName     = tj.value("tool_name", std::string{});
                t.toolCallId   = tj.value("tool_call_id", std::string{});
                t.toolResult   = tj.value("tool_result", std::string{});
                t.diff         = tj.value("diff", std::string{});
                t.toolFinished = tj.value("tool_finished", false);
                t.status = agentxx::util::toolStatusFromName(tj.value("status", std::string{}));
                // 旧会话字段 (只有布尔): 没有 status 时按 has_error 生日映射, 只影响历史
                // 消息的颜色; 新数据一律写入 status。待旧会话数据淘汰后可删。
                if (t.status == agentxx::util::ToolStatus::Ok && tj.value("has_error", false)) {
                    t.status = agentxx::util::ToolStatus::Failed;
                }
            }
            m.tool = std::move(t);
            break;
        }
        case ViewMessage::Role::Tip: {
            ViewMessage::TipData s;
            if (j.contains("tip")) {
                const auto& tj = j["tip"];
                s.tipLevel
                    = viewMessageTipLevelFromString(tj.value("tip_level", std::string{}));
                s.running = tj.value("running", false);
                if (tj.contains("interrupt") && tj["interrupt"].is_object()) {
                    const auto&               ij = tj["interrupt"];
                    ViewMessage::TipInterrupt in;
                    in.interruptId = ij.value("interrupt_id", int64_t{0});
                    in.node        = ij.value("node", std::string{});
                    in.handle      = ij.value("handle", std::string{});
                    in.status      = viewMessageTipInterruptStatusFromString(
                        ij.value("status", std::string{})
                    );
                    in.resultText  = ij.value("result_text", std::string{});
                    s.interrupt    = std::move(in);
                }
                if (tj.contains("turn_stats") && tj["turn_stats"].is_object()) {
                    const auto&             tsj = tj["turn_stats"];
                    ViewMessage::TurnStats ts;
                    ts.modelName          = tsj.value("model", std::string{});
                    ts.tps                = tsj.value("tps", 0.0);
                    ts.promptTokens       = tsj.value("prompt_tokens", int64_t{0});
                    ts.completionTokens   = tsj.value("completion_tokens", int64_t{0});
                    ts.totalTokens        = tsj.value("total_tokens", int64_t{0});
                    ts.cachedPromptTokens = tsj.value("cached_prompt_tokens", int64_t{0});
                    ts.compactionCount    = static_cast<uint32_t>(
                        tsj.value("compaction_count", int64_t{0})
                    );
                    s.turnStats = std::move(ts);
                }
            }
            m.tip = std::move(s);
            break;
        }
        case ViewMessage::Role::Think: {
            // 无 token 且非加密的思考消息也要有子结构 (保证非空), 字段取默认值
            ViewMessage::ThinkData th;
            if (j.contains("think") && j["think"].is_object()) {
                th.reasoningTokens = j["think"].value("reasoning_tokens", 0);
                th.isEncrypted     = j["think"].value("is_encrypted", false);
            }
            m.think = std::move(th);
            break;
        }
        case ViewMessage::Role::User:
        case ViewMessage::Role::System:
        case ViewMessage::Role::Assistant:
        case ViewMessage::Role::Event:
            break;
    }
    if (j.contains("attachments") && j["attachments"].is_array()) {
        for (const auto& aj : j["attachments"]) {
            m.attachments.push_back(MediaAttachment::fromJson(aj));
        }
    }
    return m;
}

} // namespace agent
} // namespace agentxx
