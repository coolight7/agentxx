#pragma once

#include "agentxx-client/io/tui/model/history_window.h"
#include "agentxx-client/io/tui/model/queue_mirror.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/agent/io/view_replica.h"
#include "agentxx/plugin/client/client_plugin_manager.h"
#include "asio/experimental/concurrent_channel.hpp"
#include "neograph/api.h"
#include "neograph/define.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx::client {

/// TUI 消息模型: 统一使用 agentxx::agent::ViewMessage
/// (与 server Session::viewMessages / wire Sync 同型, 见
/// [conversation_types.h](/agent/lib/include/agentxx/agent/conversation_types.h))
///
/// 设计说明:
/// - 通用字段 (role/text/startTimeMs/durationMs/collapsed) 平铺,
///   角色专属字段按 role 放入 optional 子结构 (tool/tip)
/// - 待处理中断列表 (来自服务端的全量推送) 放在 [TUIRenderState::pendingInterrupts],
///   不放进单条消息: 中断弹窗与输入框计数都读那一份
using TUIMessage = agentxx::agent::ViewMessage;

/// 用户消息按正文折成折叠态的阈值 (见 [shouldCollapseUserMessage])
inline constexpr size_t kUserMessageFoldMaxNewlines = 5;
inline constexpr size_t kUserMessageFoldMaxChars    = 200;

/// 用户消息是否按折叠态展示 (TUI 收到消息时判定一次)
///
/// 判据 (任一命中即折叠):
/// - 正文含**超过** [kUserMessageFoldMaxNewlines] 个换行符 (即 6 行及以上)
/// - 正文按 unicode 码点计**超过** [kUserMessageFoldMaxChars] 字
///   (中文按 1 字计, 不按字节或显示列计)
///
/// 只用于消息**创建**时的初始状态 (接收/同步/补拉/历史分页/本地行):
/// 长消息展开后一屏放不下, 先给单行预览; 之后用户在界面上的展开/折叠点击
/// 不会被后续更新覆盖 (客户端只在这一个时刻替 agent 决定默认值)
///
/// - `args`:
///     - [text] 用户消息正文 (UTF-8)
///
/// - `return` 初始状态应为折叠时返回 true
inline bool shouldCollapseUserMessage(std::string_view text) noexcept {
    size_t newlines = 0;
    for (const char c : text) {
        if (c == '\n' && ++newlines > kUserMessageFoldMaxNewlines) {
            return true;
        }
    }
    return utilxx_base::utf8GetLength(text) > kUserMessageFoldMaxChars;
}

/// 排队等待发送的用户输入 (服务端消息队列在客户端的镜像)
struct TUIPendingInput {
    std::string                                  id;
    std::string                                  text;
    std::string                                  model;
    std::vector<agentxx::agent::MediaAttachment> attachments;
    int64_t                                      createdAtMs = 0;
    bool                                         expanded    = false;
};

/// 信息侧边栏「后台任务」段的一条 (`WireContextStats.asyncWorks` 下发)
/// - 只给界面展示: 显示状态与已跑时长, 不提供取消/重试入口
///   (取消走模型工具 `agentxx_async_manager {opt:"cancel", id:"<id>"}`)
struct TUIAsyncWorkItem {
    /// 任务 id (`asyncId`)
    std::string id;
    /// 任务名 (工具任务为工具名)
    std::string name;
    /// 状态文本 (`queued` / `running` / `done` / `failed` / `canceled`)
    std::string state;
    /// 已运行时长 (毫秒); 排队中为 0
    int64_t elapsedMs = 0;
    /// 同队列里在它前面的条数 (仅排队时有意义)
    /// - 随线消息下发保留, 但信息侧边栏不再显示 (排队段的条目顺序即先后)
    int32_t queueAhead = 0;
};

/// agent-io 连接状态 (消息列表 banner 显示 + 输入发送限制)
/// - Connecting: 服务尚未就绪 (本地模式 init 中 / 远程模式连接握手前),
///   禁止发送消息, banner 显示"启动中"
/// - Connected:  服务就绪, 输入直接发送
/// - Failed:     连接失败, banner 显示失败提示 + 可点击的"重试"按钮
enum class ConnState : uint8_t {
    Connecting,
    Connected,
    Failed,
};

/// 跨同步保留的状态 (作为 [TUIRenderState] 的基类)
///
/// 这些字段与会话内容无关: 模型清单与多模态能力、插件启动通知、连接状态、
/// 启动进度。收到完整 Sync 时新快照只拷这一段 (整体赋值), 之后新增字段
/// 也不用回到 onSync 补一条拷贝。
struct TUISyncKeptState {
    /// 当前进行中的 agent 启动步骤 (如 "加载 MCP server: xxx"); 由
    /// onServerProgress (agent 线程 → sharedState) 更新, Connecting 期间
    /// banner 逐步展示; 启动完成 (onServerReady) 后清空
    std::string startupProgress;

    std::string cachedModelName;

    std::vector<std::string> modelNames;

    std::vector<agentxx::agent::AppendComponentNotification> appendComponents;

    /// 上下文消息快照 (弹窗展示用); 为 null 表示尚未获取
    std::shared_ptr<utilxx_base::Json> contextMessages;

    /// 各模型多模态能力 (WireModelInfo 填充)
    std::map<std::string, agentxx::agent::ModelCapabilityInfo> modelCapabilities;

    /// agent-io 连接状态 (默认 Connecting: TUI 启动后、服务就绪前输入受限,
    /// banner 显示"启动中"; 连接建立后由 mode_runners 置 Connected)
    ConnState connState = ConnState::Connecting;
    /// 是否已收到服务端模型信息响应 (WireModelInfo):
    /// - false: 模型列表数据尚未加载 (弹窗应显示 loading)
    /// - true:  已收到响应 (若列表仍为空则说明确实无可用模型)
    bool modelInfoLoaded = false;
};

/// 跨线程共享的渲染状态 (COW 语义)
///
/// 所有被 client 线程 (onDelta/onSync) 和 UI 线程 (渲染/事件) 并发访问的数据
/// 集中在此结构, 经 shared_ptr + mutex 保护:
/// - 写方: 短锁 + COW (mutableState) 后修改
/// - 读方: 短锁拷贝 shared_ptr 快照, 之后无锁渲染
///
/// 性能设计 (流式输出的热路径):
/// - 消息行与尾部流式项由 [ViewReplica] 持有: 行是 shared_ptr (整份状态 COW 只拷
///   指针), 流式文本是 shared_ptr<string> (每 token 只在 UI 持有快照时复制本体)
/// - contextMessages 为 shared_ptr<json>: utilxx_base::Json 拷贝是深拷贝
///   (yyjson_mut_val_mut_copy 全树复制), 若放在 COW 整份拷贝内,
///   每 token 都会复制整个上下文 JSON; 指针化后 COW 拷贝仅 O(1)
struct TUIRenderState : TUISyncKeptState {
    // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节

    /// 待发送队列的展示列表 (由 [queue] 镜像 + 界面展开态派生)
    std::deque<TUIPendingInput> pendingInputs;

    /// 启动更新检查发现的新版本标签 (空 = 未发现更新/未开启检查/检查失败)
    /// - 由 TUIClientAgentIO::applyUpdateCheckResult 写入 (client io 线程 → UI 快照)
    /// - Info 侧边栏底部据此显示"发现新版本"提示行 (见 kUpdateNoticeHitId)
    std::string availableUpdateTag;
    /// 新版本发布页 URL (availableUpdateTag 非空时有效; 点击提示行复制该链接)
    std::string availableUpdateUrl;

    std::string currentNodeName;

    /// 正在接收文本增量的已定稿行 id (空 = 没有这样的行)
    ///
    /// 正常情况下流式文本落在尾部流式项 (直播槽) 上; 但中断后重试、中断段定稿这类
    /// 路径上, 流式段已经先定稿成行, 后续 token 按 id 追加到那一行
    /// (见 ViewReplica::appendToken)。这一行虽然在展示历史里, 输出还没结束 ——
    /// 界面据此在行头部继续显示加载动画, 而不是变回静止的已定稿行
    /// (思考行尤其明显: 否则点阵会消失, 只看到文本在长)。
    ///
    /// 生命周期: 文本落进已定稿行时置位; 新流开始 (StreamBegin)、进入生成等待
    /// (GenStatus)、节点/轮次结束时清空。只在客户端内存里, 不进协议、不写入磁盘。
    std::string liveRowId;

    /// 是否还有未加载的更早历史 (窗口上方非空; 判定在 [HistoryWindow] 内)
    bool hasMoreHistory() const noexcept {
        return history.hasMore();
    }

    /// 待应用模型选择:
    /// 模型选择弹窗确认后写入, 随下一次发送的用户消息 (WireUserInput.model)
    /// 携带; BaseAgent 执行新一轮会话时自动切换。发送时取走并清空,
    /// 仅对"选择之后发送的下一条消息"生效 (重复选择以最后一次为准)
    std::string pendingModel;

    /// 展示历史副本 (agent 是唯一写者; 本端只按 id 追加文本 / 整条 upsert /
    /// 丢弃流式项)
    agentxx::agent::ViewReplica replica;

    /// 消息行 (只读视图; 渲染与命中都从这里取)
    const std::vector<std::shared_ptr<TUIMessage>>& messages() const noexcept {
        return replica.rows();
    }

    /// 尾部流式项 (agent 端 Session::streamingView 的客户端副本)
    const agentxx::agent::ViewStreamTail& stream() const noexcept {
        return replica.stream();
    }

    /// 持久化会话列表 (会话选择弹窗数据源, WireSessionList 响应填充)
    /// - 分页加载: 打开弹窗时先请求最新一页 (keyset 游标), 用户浏览到末尾时
    ///   以上一条为游标续取; sessionList 始终保持按最近活动时间降序的已加载区间
    /// - sessionListLoaded: false = 列表请求已发出但首页响应未到达 (弹窗显示
    ///   loading); true = 已收到响应 (列表为空则确实无持久化会话)
    std::vector<agentxx::agent::SessionInfo> sessionList;

    /// client 插件 UI 注册表快照 (工具消息装饰等; 每帧开头由主渲染器从
    /// ClientPluginManager 拉取, 渲染/事件期间无锁读取; 无插件管理器时为空)
    /// - 测试可直接经 mutate 注入假注册表, 驱动装饰渲染路径
    std::shared_ptr<const agentxx::plugin::ClientUiRegistry> pluginRegistry;
    /// client 插件的声明式界面快照 (状态栏 / 面板 / Info 段落的内容都从这里读)
    /// - 每帧开头由主渲染器从 ClientPluginManager 拉取 (插件注册的声明项 + 内容
    ///   都在管理器里写进同一套注册表)
    /// - 测试可直接经 mutate 注入假快照, 驱动内容渲染路径
    std::shared_ptr<const agentxx::plugin::ClientUiSnapshot> uiContent;

    // ---- 历史分页窗口状态 (服务端 viewMessages 尾窗同步 + 分页拉取) ----
    /// 历史分页窗口 (上下边界/未完成的请求/序号连续性都在模型内,
    /// 见 [HistoryWindow]); 完整同步后 windowStart()==0, 尾窗同步后 > 0
    HistoryWindow history;

    /// 持久化会话总数 (WireSessionList.totalCount; 0 = 未知, 供弹窗展示 x/y)
    uint64_t sessionListTotalCount = 0;
    /// 上下文统计 (WireContextStats 响应填充; 状态栏/Info 侧边栏显示用)
    /// - TUI 不持有 server-io 的 Session, 统计经 Wire 消息获取后存于此
    /// - 0/0 表示尚未收到服务端推送
    size_t contextTokens    = 0;
    size_t maxContextTokens = 0;
    double tps              = 0.0;

    /// 当前会话标题 (关注应答的 data.title 与 session_title 推送; 空 = 未命名/老服务端)
    /// - 信息侧边栏顶部显示当前会话标题; 标题来自会话库 meta.title
    ///   (首条用户消息预览或用户改名), 会话加载/自动命名/改名后更新
    /// - 服务端未提供标题 (老服务端/新会话首条消息未写入磁盘) 时保持原值不清空;
    ///   会话切换时清空, 避免短暂显示上一个会话的标题
    std::string sessionTitle;

    /// 本会话已消耗的 token 累计量 (WireContextStats 同一条消息下发)
    /// - 与 contextTokens 的区别: 后者是"当前装了多少" (随压缩回落), 这里是
    ///   "累计花掉多少", 只增不减; Info 侧边栏的 Context 段据此显示
    /// - sessionUsageKnown 为 false 表示服务端尚未推送过 (老服务端或无数据),
    ///   此时 Context 段显示无数据而不是一串 0
    uint64_t                             sessionPromptTokens       = 0;
    uint64_t                             sessionCompletionTokens   = 0;
    uint64_t                             sessionTotalTokens        = 0;
    uint64_t                             sessionCachedPromptTokens = 0;
    bool                                 sessionUsageKnown         = false;

    /// 本会话创建的后台任务 (WireContextStats.asyncWorks 下发; 空 = 无任务)
    /// - 信息侧边栏在 Context 段之后、Append 段之前显示「后台任务」段
    /// - 服务端没有任务时不下发该字段, 这里保持空数组 (界面显示"( 无 )")
    std::vector<TUIAsyncWorkItem> asyncWorks;

    /// 服务端全部会话的待处理中断 (WirePendingInterrupts 全量列表)
    /// - 任何增删改服务端都重推整份列表, 这里也整份替换
    /// - 输入框上方的"待处理中断"行与中断列表弹窗读这一份
    std::vector<agentxx::agent::WirePendingInterrupt> pendingInterrupts;
    /// 待处理中断列表的修订号 (服务端每次变化加一)
    uint64_t pendingInterruptsRevision = 0;

    /// 流式末尾 Think 折叠态的用户点击覆盖 (tri-state; UI 线程写, client 线程读):
    /// - -1 = 用户未点击 (跟随 TUISettings::tailThinkingMode 设置)
    /// - 0  = 用户点击折叠
    /// - 1  = 用户点击展开
    ///
    /// 作用范围 = 当前流 (`replica.stream().id` 标识): 用户点击展开后, 定稿行
    /// (insert_message, id 等于当前流 id) 到达时把该值写到行上 (`collapsed`),
    /// 思考结束不会自动折回; 定稿与新流开始时重置为 -1, 使下一次思考回到
    /// 设置模式的默认展示。
    ///
    /// 放在共享状态而非 UI 组件内: 定稿行应用发生在 client 线程, 需要读到用户
    /// 在 UI 线程点击的结果 (双方经 sharedState 的 mutex + COW 访问)。
    int streamThinkOverride = -1;
    /// 消息队列镜像 (队列快照/状态/投递应答记账见 [MessageQueueMirror])
    MessageQueueMirror queue;

    /// 根默认授权策略 (服务端 WirePermissionState 下发/广播): ask / allow / deny
    /// - 由 agent 侧权限组持有 (侧边栏授权按钮或权限询问卡片勾选 allowAll 切换的是它)
    /// - Info 侧边栏底部的授权按钮显示与点击切换依据此值
    std::string accessPolicy = "ask";
    bool isStreaming    = false;

    // ---- 生成占位提示 (服务端 GenStatus 增量) ----
    /// 模型生成阶段: 模型节点开始执行后, 首个正文/思考 token 或工具消息到达前,
    /// 消息列表末尾展示占位提示 ("等待响应..."/"正在调用工具..."), 到达后清除
    /// - GenPhase::Done 表示无占位提示 (其余取值见 WireDelta::GenPhase)
    /// - genToolName: 正在接收的工具调用对应的工具名 (可能为空: 工具名尚未到达)
    agentxx::agent::WireDelta::GenPhase genPhase = agentxx::agent::WireDelta::GenPhase::Done;
    std::string                         genToolName;

    bool sessionListLoaded  = false;
    /// 会话列表种类筛选: `agent` (根会话, 默认) / `subagent` (派生会话)
    /// - 弹窗里切换筛选后重新请求首页 (服务端按 kinds 过滤)
    std::string sessionListKind = "agent";
    /// 会话列表取数失败的原因 (WireSessionList.error; 空 = 列表可用)
    /// - 弹窗在列表为空时优先显示这句, 而不是"没有会话"
    std::string sessionListError;
    /// 是否还有未加载的更早会话 (WireSessionList.hasMore; 旧版服务端完整响应
    /// 时恒为 false); 末尾空页防御: 收到空页即置 false 终止续取
    bool sessionListHasMore = false;
    /// 是否有未返回的会话列表分页请求 (预取去重, 防止滚动事件高频重复请求)
    bool sessionListLoadingMore = false;

    /// 应用服务端下发的队列快照 (服务端是唯一权威，客户端不改本地队列数据)
    /// - `queue` 镜像整份替换 (条目顺序与队列状态以服务端为准)
    /// - `pendingInputs` 展示列表由镜像重建，界面展开态按条目 id (空则按正文) 保留
    ///
    /// - `args`:
    ///     - [items] 服务端 `WireMessageQueueUpdate.items` 或 `WireSyncPayload.messageQueue`
    ///     - [queueState] 队列状态文本 (`idle` / `running` / `paused` / `draining`; 空按 idle)
    void applyQueueSnapshot(
        const std::vector<agentxx::agent::MessageQueueItem>& items,
        std::string_view                                     queueState
    ) {
        // 正在查看的条目不能被快照折回: 按 id (空则正文) 记下展开态
        std::map<std::string, bool> expanded;
        for (const auto& pi : pendingInputs) {
            expanded[pi.id.empty() ? pi.text : pi.id] = pi.expanded;
        }
        std::vector<MessageQueueMirror::Entry> entries;
        entries.reserve(items.size());
        for (const auto& item : items) {
            entries.push_back(MessageQueueMirror::Entry{
                item.id,
                item.text,
                item.model,
                item.attachments,
                item.createdAtMs,
            });
        }
        queue.applySnapshot(entries, queueState);
        pendingInputs.clear();
        for (const auto& entry : queue.entries()) {
            TUIPendingInput pi;
            pi.id          = entry.id;
            pi.text        = entry.text;
            pi.model       = entry.model;
            pi.attachments = entry.attachments;
            pi.createdAtMs = entry.createdAtMs;
            const auto key = pi.id.empty() ? pi.text : pi.id;
            if (auto it = expanded.find(key); it != expanded.end()) {
                pi.expanded = it->second;
            }
            pendingInputs.push_back(std::move(pi));
        }
    }

    /// 获取当前活动模型的能力描述
    agentxx::agent::ModelCapabilityInfo currentModelCapability() const {
        std::string active = !pendingModel.empty() ? pendingModel : cachedModelName;
        auto        it     = modelCapabilities.find(active);
        if (it != modelCapabilities.end()) {
            return it->second;
        }
        return agentxx::agent::ModelCapabilityInfo{.name = active};
    }

    /// 切到另一个会话: 清掉属于上一个会话的内容, 当前模型记为待应用选择
    /// (随新会话的下一条消息携带, 不随会话切换重置)
    void resetForNewSession(const std::string& sessionId) {
        history.resetForSession(sessionId);
        queue.clear();
        pendingInputs.clear();
        contextMessages.reset();
        // 新会话标题随 session_focus 的应答到达; 先清空避免显示旧标题
        sessionTitle.clear();
        if (!cachedModelName.empty()) {
            pendingModel = cachedModelName;
        }
    }
};

/// COW 共享状态容器 (封装 mutex + shared_ptr + COW 辅助)
///
/// 线程模型:
/// - client 线程: 经 mutableState() 短锁 COW 写入
/// - UI 线程渲染: 经 snapshot() 短锁拷贝 shared_ptr, 之后无锁读取
/// - UI 线程事件: 经 mutableState() 短锁 COW 写入
class TUISharedState {
public:

    TUISharedState() :
        state_(std::make_shared<TUIRenderState>()) {}

    /// COW 写入: 获取可写引用; 若被快照共享 (use_count > 1) 则深拷贝结构
    /// 调用方须持有 lock()
    TUIRenderState& mutableState() {
        if (state_.use_count() > 1) {
            state_ = std::make_shared<TUIRenderState>(*state_);
        }
        return *state_;
    }

    /// COW 写入单条消息: 总是复制消息对象
    /// 调用方须持有 lock()
    ///
    /// 为什么总是复制 (而非 use_count > 1 时才复制):
    /// 1. 消除 use_count 读取与修改之间的数据竞争 —— UI 线程渲染结束释放快照时
    ///    (shared_ptr 析构) 与 client 线程读 use_count 无锁并发, 是未定义行为
    /// 2. 保证 "消息内容变化 -> 消息对象指针变化" 恒成立: 消息列表渲染缓存
    ///    以消息指针为失效 key, 指针不变即内容未变, 可直接复用缓存的 Element,
    ///    免去每帧对全部消息文本重新哈希的开销
    /// 复制成本: 低频事件 (Tool 结束 / 节点结束 / 折叠点击) 才触发, 可接受
    TUIMessage& mutableMessage(TUIRenderState& st, size_t idx) {
        auto copy = std::make_shared<TUIMessage>(*st.replica.rows()[idx]);
        st.replica.replaceRow(idx, copy);
        return *copy;
    }

    /// 快照: 拷贝 shared_ptr (纳秒级), 供 UI 线程本帧无锁渲染
    /// 调用方须持有 lock()
    std::shared_ptr<TUIRenderState> snapshot() {
        return state_;
    }

    std::mutex& mutex() {
        return mutex_;
    }

    /// 便捷: 加锁 + COW 写入 + 解锁
    void mutate(std::function<void(TUIRenderState&)> fn) {
        std::lock_guard<std::mutex> lock(mutex_);
        fn(mutableState());
    }

    /// 便捷: 加锁 + 读取快照 + 解锁
    std::shared_ptr<TUIRenderState> readSnapshot() {
        std::lock_guard<std::mutex> lock(mutex_);
        return snapshot();
    }

private:

    std::mutex                      mutex_;
    std::shared_ptr<TUIRenderState> state_;
};

} // namespace agentxx::client
