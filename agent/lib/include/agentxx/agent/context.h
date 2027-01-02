#pragma once

#include "agentxx/agent/agent_type.h"
#include "agentxx/agent/config.h"
#include "agentxx/agent/conversation_types.h"
#include "agentxx/agent/io/session_inbox.h"
#include "agentxx/agent/llm_context.h"
#include "agentxx/agent/prompt_sources.h"
#include "agentxx/agent/session_meta.h"
#include "agentxx/agent/session_queue.h"
#include "agentxx/agent/session_store_hooks.h"
#include "agentxx/agent/view_history.h"
#include "agentxx/verify/session_module.h"
#include "agentxx/feature/points_interrupt.h"
#include "agentxx/feature/points_media.h"
#include "agentxx/plugin/session_cancel_snapshot.h"
#include "asio/awaitable.hpp"
#include "asio/thread_pool.hpp"
#include "utilxx_base/log.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <neograph/json.h>
#include <neograph/types.h>
#include <string>
#include <thread>
#include <vector>

namespace agentxx::events {
class EventBus;
/// 事件中心 (值 / 状态 / 等待; 见
/// [hub.h](/agent/lib/include/agentxx/event/hub.h))
class EventHub;
} // namespace agentxx::events

namespace neograph::graph {
class CancelToken;
class GraphEngine;
class GraphRegistry;
} // namespace neograph::graph

namespace neograph {
class Tool;
} // namespace neograph

namespace agentxx {
namespace middleware {
class MiddlewareContext;
class PermissionGroupState;
class SubagentManagerMiddlewareHandle;
} // namespace middleware

namespace plugin {
class ToolRegistry;
class PluginManager;
class PluginMount;
} // namespace plugin

namespace feature {
/// 功能埋点注册表 (点 / 实现 / 调用; 详见
/// [feature.h](/agent/lib/include/agentxx/feature/feature.h))
class Registry;
} // namespace feature

namespace util {
class KeyMetrics;
class TaskScope;
} // namespace util

namespace tools {
class SubAgentManagerTool;
}

namespace control {
class RuntimeRegistry;
class ControlPlane;
} // namespace control

namespace store {
class ValueStore;
} // namespace store

namespace agent {

class SessionIO;
class ModelProviderRegistry;
class SessionStore;
class AgentHost;
/// 会话输入入口 (由当前驱动这个会话的端点实现)
class SessionInputSink;
/// 会话资源应用器 (Skill/Memory/MCP 扩展; 完整定义见
/// [resource_applier.h](/agent/lib/include/agentxx/agent/resource_applier.h))
class AgentResourceApplier;

/// 本会话已消耗的 token 累计量 (供 UI 显示; 与上下文占用不是一回事)
///
/// - 与 [ContextStats::contextTokens] 的区别: 后者是"当前装了多少" (随压缩回落),
///   这里是"累计花掉多少", 只增不减
/// - 每次模型调用结算时累加 (见 nodes/modelcall.cpp 的用量记账)
/// - 会话第一次加载时由用量记录 (SessionStore 的 usage 表聚合) 恢复, 因此跨进程
///   重启后继续累计; 本结构自身不单独写入数据库, 重启后的数值由用量记录重新聚合得到
/// - 字段含义与 wire 协议 [agentxx::agent::WireContextStats] 的用量段一致
struct SessionUsageTotals {
    /// 输入 (prompt) token 累计; 含命中缓存与写入缓存的输入
    int64_t promptTokens{0};

    /// 输出 (completion) token 累计
    int64_t completionTokens{0};

    /// 合计 (prompt + completion)
    int64_t totalTokens{0};

    /// 其中命中 prompt 缓存的 token 累计
    /// - 缓存命中率 = cachedPromptTokens / promptTokens
    int64_t cachedPromptTokens{0};
};

/// 上下文统计 (供 UI 显示上下文占用与已消耗用量)
/// - 占用由 SummarizationMiddlewareHandle 在每次 modelcall 前更新
/// - 累计用量由模型调用结算处 (nodes/modelcall.cpp) 累加
struct ContextStats {
    /// 当前上下文占用的 token 数
    size_t contextTokens{0};

    /// 模型支持的最大 token 数
    size_t maxContextTokens{0};

    /// 当前 ModelCall 的平均生成速度 (token/s, 估算值)
    ///
    /// - 由 `EventBridge` 维护: 流式期间按推送间隔更新, 模型调用流结束 (节点结束/出错/
    ///   换轮) 清零
    /// - 这是界面速度显示的唯一来源: 服务端每次推送上下文统计都带上它, 因此后台任务
    ///   刷新、工具结果、压缩完成这类推送不会把显示的速度抹掉
    /// - `0` 表示当前不在模型调用流里 (或流还没有速度可报)
    double tps{0.0};

    /// 本会话已消耗的 token 累计量
    SessionUsageTotals usage;

    /// 本轮已消耗的 token 用量 (轮开始清零; 累加规则与 usage 相同)
    /// - 轮末写入轮次统计提示 (ViewMessage::TurnStats)
    /// - 子代理把用量记到父会话时也累加到父会话的本轮用量
    SessionUsageTotals turnUsage;

    /// 本轮触发的上下文压缩次数 (轮开始清零)
    uint32_t turnCompactionCount{0};

    /// 会话标题 (空 = 未命名/尚未写入)
    /// - 来源是会话库的 `meta.title`: 首条用户消息的预览 (自动) 或用户改名
    /// - 随上下文统计一并发给界面 (WireContextStats::sessionTitle), 界面的信息
    ///   侧边栏据此显示当前会话标题; 会话加载时从会话库恢复, 自动标题/改名后刷新
    std::string title;
};

/// 会话上一轮的结果
/// - `Completed`: 正常跑完一轮
/// - `Canceled`: 本轮被取消
/// - `Failed`: 本轮出错结束 (模型错误 / 异常 / 中断未解决)
/// - `None`: 还没跑过轮次
enum class SessionTurnOutcome : uint8_t {
    None = 0,
    Completed,
    Canceled,
    Failed,
};

/// 会话当前活动状态
enum class SessionActivity : uint8_t {
    Idle,
    Streaming,     /// LLM 正在输出 token
    ExecutingTool, /// 工具正在执行
    WaitingInput,  /// 等待用户输入 (中断/权限)
};

/// 单个会话的独立状态 (按 sessionId 区分)
/// - 设计目标：单线程/多协程交错执行多会话，会话间状态彼此隔离
/// - io/bus/contextStats 在 agent 线程 (io_context) 上访问，无需额外同步
/// - 展示历史 / LLM 上下文 / 元数据分别在 [ViewHistory] / [LlmContext] /
///   [SessionMeta] 里; Session 是它们的聚合门面, 查询与写入转发到对应部件
/// - 仅 ioContext 线程读写, 通过 bindIoThread() 绑定 io 线程, assertIoThread() 强制校验。
///   client/UI 不直接读取, 需要时由 io 线程拷贝后经 Wire 消息 (Sync/WireDelta) 传输,
///   因此无需快照/锁同步
/// - UI 线程的取消/切模型操作通过 Wire 消息 (WireCancel/WireSelectModel) 发往 agent 线程处理
class Session : public IoThreadBound {
public:

    Session();
    ~Session();

    /// 本会话的输出口
    std::shared_ptr<SessionIO> io = nullptr;

    /// 当前驱动这个会话的端点的输入入口 (事件投递用它往会话里塞一轮输入)
    /// - 弱引用: 端点停止时必须清空, 否则会话会握着已停的端点
    /// - 仅 io 线程读写 (与 io/messages 同一约束)
    std::weak_ptr<SessionInputSink> inputSink;

    /// 本会话的事件总线 (会话级事件: interrupt/permission/tool 等)
    std::shared_ptr<agentxx::events::EventBus> bus = nullptr;

    /// 本会话的上下文统计
    std::shared_ptr<ContextStats> contextStats = std::make_shared<ContextStats>();

    /// 当前活动状态 (io 通过此字段知道状态变化)
    SessionActivity activity = SessionActivity::Idle;

    // -------------------------------------------------------------------
    // 状态部件 (实现见各自头文件)
    // -------------------------------------------------------------------

    /// 展示历史 (尾部窗口 + 分页 + 持久化队列 + 直播槽)
    ViewHistory& viewHistory() noexcept {
        return viewHistory_;
    }
    const ViewHistory& viewHistory() const noexcept {
        return viewHistory_;
    }

    /// LLM 上下文 (messages + 消息 id + JSON 缓存 + 节流写入)
    LlmContext& llmContext() noexcept {
        return llmContext_;
    }
    const LlmContext& llmContext() const noexcept {
        return llmContext_;
    }

    /// 会话元数据 (语言 / 模型名 / worktree / 取消令牌 / deltaSeq / 稳定前缀指纹)
    SessionMeta& meta() noexcept {
        return meta_;
    }
    const SessionMeta& meta() const noexcept {
        return meta_;
    }

    /// 受检会话模块 (verify::SessionModule, 对应 Lean 模型 M1Session)
    /// - 只在会话所在的 io 线程访问, 不加锁; 中断询问占的位置与写入代次记在这里
    verify::SessionModule& sessionModule() noexcept {
        return sessionModule_;
    }
    const verify::SessionModule& sessionModule() const noexcept {
        return sessionModule_;
    }

    // -------------------------------------------------------------------
    // 标题 (与 ContextStats::title 是同一份值)
    // -------------------------------------------------------------------

    /// 会话标题 (空 = 未命名)
    /// - 自动标题 (首条 user 消息预览) 与用户改名都写到这里
    /// - 与 [ContextStats::title] 共用同一份存储
    const std::string& title() const noexcept;

    void setTitle(std::string title);

    // -------------------------------------------------------------------
    // 消息队列 (排队等下一轮的消息与队列状态; 仅 io 线程)
    // -------------------------------------------------------------------

    SessionQueue& queue() noexcept {
        return *queue_;
    }
    const SessionQueue& queue() const noexcept {
        return *queue_;
    }
    std::shared_ptr<SessionQueue> queuePtr() const noexcept {
        return queue_;
    }

    /// 把另一份队列的内容并进本会话的队列 (会话加载前先收下的队列条目)
    void adoptQueue(std::shared_ptr<SessionQueue> other);

    size_t queueSize() const noexcept {
        return queue_ ? queue_->size() : 0;
    }

    // -------------------------------------------------------------------
    // 轮次状态与上一轮结果 (仅 io 线程)
    // -------------------------------------------------------------------

    /// 是否有一轮正在跑 (或驱动循环正在处理队列)
    bool turnActive() const noexcept {
        return turnActive_;
    }

    void setTurnActive(bool active) noexcept {
        turnActive_ = active;
    }

    /// 上一轮的结果 (没有跑过轮次时为 `None`)
    SessionTurnOutcome lastOutcome() const noexcept {
        return lastOutcome_;
    }

    /// 上一轮的错误说明 (成功时为上次失败留下的值; `Failed` 时必非空)
    const std::string& lastError() const noexcept {
        return lastError_;
    }

    /// 记下一轮的结果: 成功记 Completed; 出错按是否被取消记 Canceled / Failed
    void noteTurnOutcome(bool hasError, bool canceled, std::string error);

    /// 申请一个中断询问的请求编号 (每次询问取一个新的)
    uint64_t nextInterruptRequestId() noexcept {
        return ++interruptRequestSeq_;
    }

    // -------------------------------------------------------------------
    // 线程绑定
    // -------------------------------------------------------------------

    /// 绑定 io 线程 (在 BaseAgent::runTurnAsync 首次使用时调用)
    /// - 仅首次调用生效; 三个状态部件一并绑定
    /// - `isIoThread()` / `assertIoThread()` 沿用 IoThreadBound 的实现
    void bindIoThread() {
        IoThreadBound::bindIoThread();
        viewHistory_.bindIoThread();
        llmContext_.bindIoThread();
        meta_.bindIoThread();
    }

    // -------------------------------------------------------------------
    // 展示历史 (转发到 [ViewHistory])
    // -------------------------------------------------------------------

    /// 内存里的展示历史窗口 (只读借用; **不是**完整历史)
    const std::vector<ViewMessage>& viewWindow() const noexcept {
        return viewHistory_.window();
    }

    /// 窗口首条的绝对下标 (= 首条消息的 seq - 1)
    size_t viewWindowBase() const noexcept {
        return static_cast<size_t>(viewHistory_.windowBase());
    }

    /// 窗口条数上限 (0 = 不淘汰, 内存模式)
    size_t viewWindowCap() const noexcept {
        return viewHistory_.windowCap();
    }

    /// 展示历史总条数 (绝对下标空间大小; 不是窗口条数)
    size_t viewMessageCount() const {
        return viewHistory_.messageCount();
    }

    /// 按绝对下标取窗口内的消息; 不在内存 (已淘汰或超范围) 时返回 nullptr
    const ViewMessage* viewMessageAt(uint64_t absIndex) const {
        return viewHistory_.messageAt(absIndex);
    }

    /// 按消息 id 取窗口内的消息; 不在窗口内返回 nullptr
    const ViewMessage* viewMessageById(std::string_view id) const {
        return viewHistory_.messageById(id);
    }

    /// 取 [start, end) 区间 (绝对下标): 内存优先、缺口回库读
    bool collectViewRange(uint64_t start, uint64_t end, std::vector<ViewMessage>& out) {
        return viewHistory_.collectRange(start, end, out);
    }

    /// 设置窗口条数上限 (0 = 不淘汰)
    void setViewWindowCap(size_t cap) noexcept {
        viewHistory_.setWindowCap(cap);
    }

    /// 注入关键指标 (可选; 分页/淘汰计数写进同一份)
    void setMetrics(std::weak_ptr<agentxx::util::KeyMetrics> metrics) noexcept {
        viewHistory_.setMetrics(std::move(metrics));
    }

    /// 向展示历史追加一条消息 (入窗口 + 压持久化队列) 并返回分配的 msgId
    std::string appendViewMessage(ViewMessage msg, std::string_view reuseId = {}) {
        return viewHistory_.append(std::move(msg), reuseId);
    }

    /// 更新一条已存在的历史消息 (按 msg.id 定位)
    /// - `announceDelta` false: 只更新内存与持久化，提交后不发 UpdateMessage 增量
    ///   （流式文本追加这类已经有 token 增量的更新用）
    void updateViewMessage(ViewMessage msg, bool announceDelta = true) {
        viewHistory_.update(std::move(msg), announceDelta);
    }

    /// 整段替换展示历史 (插件接口表 `set_view_messages`)
    std::vector<std::string> replaceViewMessages(std::vector<ViewMessage> msgs) {
        return viewHistory_.replaceAll(std::move(msgs));
    }

    /// 开始一段流式消息 (直播槽); 返回本段预留的消息 id
    /// - 受检会话模块同时记一段打开的流式输出 (stream_begin)
    std::string beginStreamingView(ViewMessage skeleton);

    /// 往直播槽追加正文/思考文本 (无槽时忽略); 收到内容时受检会话模块记一个分块
    void appendStreamingText(std::string_view text);

    /// 合并思考元数据 (加密标记取或, reasoning_tokens 取大); 同样记一个分块
    void mergeStreamingThink(const ViewMessage::ThinkData& data);

    /// 定稿直播槽: 用预留 id 走正常追加 (受检会话模块按 stream_finalize 占好一条日志)
    std::string finalizeStreamingView(ViewMessage finalMsg);

    /// 放弃直播槽 (整段视觉为空): 不写历史 (受检会话模块 stream_abort 归还位置)
    void clearStreamingView();

    /// 绑定持久化回调 (由 SessionsManager 创建 Session 时注入; 测试可不绑定)
    /// - 展示历史回调交给 [ViewHistory], 上下文保存回调交给 [LlmContext]
    void setStoreHooks(SessionStoreHooks hooks);

    /// 写一条会话库 meta 键值 (值为空时删掉该键)
    /// - 无会话库 (内存模式 / 测试未绑定) 时为空操作, 返回 false
    bool setMetaText(std::string_view key, std::string_view value);

    /// 读一条会话库 meta 键值 (不存在 / 未绑定回调时返回空串)
    std::string metaText(std::string_view key) const;

    /// 从持久化状态恢复: 加载尾部窗口 + 总数 + msgIdCounter
    void restore(
        std::vector<ViewMessage> messages,
        uint64_t                 msgIdCounter,
        uint64_t                 lastViewSeq = 0
    ) {
        viewHistory_.restore(std::move(messages), msgIdCounter, lastViewSeq);
    }

    /// 从持久化状态恢复尾部窗口 (窗口化加载路径)
    void restoreWindow(
        std::vector<ViewMessage> messages,
        uint64_t                 base,
        uint64_t                 total,
        uint64_t                 msgIdCounter
    ) {
        viewHistory_.restoreWindow(std::move(messages), base, total, msgIdCounter);
    }

    /// 展示历史持久化序号 (= 历史总条数)
    uint64_t lastViewSeq() const {
        return viewHistory_.lastViewSeq();
    }

    /// 立即补存节流窗口内未写入磁盘的 viewMessages 操作 (轮末统一调用)
    void flushViewMessages() {
        viewHistory_.flushPendingWrites();
    }

    // -------------------------------------------------------------------
    // LLM 上下文 (转发到 [LlmContext]; 会话为唯一权威)
    // -------------------------------------------------------------------

    /// 读取当前 LLM 上下文 (typed 权威)
    const std::vector<neograph::ChatMessage>& messages() const {
        return llmContext_.messages();
    }

    /// 上下文版本号 (每次变更 +1, 单调递增)
    uint64_t messagesVersion() const noexcept {
        return llmContext_.messagesVersion();
    }

    /// 上下文条数
    /// - 可在任意线程读: 插件接口表的会话查询与诊断导出会在非 io 线程调用
    size_t messagesCount() const noexcept {
        return llmContext_.messagesCount();
    }

    /// 单条上下文消息的 id (与 messages() 同下标)
    const std::string& messageIdAt(size_t index) const {
        return llmContext_.messageIdAt(index);
    }

    /// 追加消息到上下文末尾
    void appendMessages(std::vector<neograph::ChatMessage> msgs, bool persistThrottled = true) {
        llmContext_.append(std::move(msgs), persistThrottled);
    }

    /// 整体替换上下文 (压缩回写 / 会话播种 / 恢复)
    void replaceMessages(std::vector<neograph::ChatMessage> msgs, bool persistThrottled = true) {
        llmContext_.replace(std::move(msgs), persistThrottled);
    }

    /// 设置/替换首条 system 消息
    void setSystemMessage(neograph::ChatMessage msg, bool persistThrottled = false) {
        llmContext_.setSystem(std::move(msg), persistThrottled);
    }

    /// 用 Json 形态整体替换上下文 (sqlite 加载 / Wire 边界形态)
    void replaceMessagesFromJson(const utilxx_base::Json& msgs) {
        llmContext_.replaceFromJson(msgs);
    }

    /// 截断上下文到 [count] 条 (快照回滚用)
    void truncateMessages(size_t count, bool persistThrottled = true) {
        llmContext_.truncate(count, persistThrottled);
    }

    /// 取 Json 形态的上下文 (惰性生成并缓存)
    const utilxx_base::Json& llmMessagesJson() const {
        return llmContext_.json();
    }

    /// 取上下文 JSON 数组的文本形态 (惰性生成并缓存; 写入磁盘路径专用)
    const std::string& llmMessagesJsonText() const {
        return llmContext_.jsonText();
    }

    /// 取上下文 JSON 数组文本, 每条附带 `id` 字段 (插件接口表 `get_llm_messages`)
    std::string llmMessagesJsonWithIds() const {
        return llmContext_.jsonWithIds();
    }

    /// 追加上下文消息并返回分配的 id (插件接口表 `append_llm_messages`)
    std::vector<std::string> appendMessagesWithIds(std::vector<neograph::ChatMessage> msgs) {
        return llmContext_.appendWithIds(std::move(msgs));
    }

    /// 整体替换上下文并返回分配的 id (插件接口表 `set_llm_messages`)
    std::vector<std::string> replaceMessagesWithIds(std::vector<neograph::ChatMessage> msgs) {
        return llmContext_.replaceWithIds(std::move(msgs));
    }

    /// 按 id 更新上下文消息的结果 (插件接口表 `update_llm_messages`)
    using LlmMessageUpdateResult = LlmContext::MessageUpdateResult;

    /// 按 id 逐条替换上下文消息 (插件接口表 `update_llm_messages`)
    LlmMessageUpdateResult
        updateMessagesByIds(std::vector<std::pair<std::string, neograph::ChatMessage>> updates) {
        return llmContext_.updateByIds(std::move(updates));
    }

    /// 持久化 LLM 上下文消息 (每轮对话结束时由 BaseAgent 调用)
    void saveLlmMessages() {
        llmContext_.save();
    }

    /// 追加一批 Json 形态的已结算消息 (边界形态入口)
    void appendSettledLlmMessages(const utilxx_base::Json& settledMsgs) {
        llmContext_.appendSettledJson(settledMsgs);
    }

    /// 请求节流保存当前上下文 (首次触发立即写入磁盘, 窗口内合并)
    void requestSaveLlmMessages() {
        llmContext_.requestSaveThrottled();
    }

    /// 最近一次已提示的持久化失败原因 (空 = 尚未提示过)
    /// - 同一原因只提示一次, 避免每次写入失败都刷屏
    std::string lastPersistWarning() const {
        assertIoThread();
        return lastPersistWarning_;
    }

    /// 记录"已提示"的持久化失败原因 (由持久化回调在推送警告后调用)
    void setLastPersistWarning(std::string reason) {
        assertIoThread();
        lastPersistWarning_ = std::move(reason);
    }

    // -------------------------------------------------------------------
    // 持久化 (两个部件一起; 仅 io 线程)
    // -------------------------------------------------------------------

    /// 立即写入磁盘: LLM 上下文 + 待写入磁盘的展示历史操作 (失败由持久化降级提示负责)
    void persistNow(std::string_view reason);

    /// 节流写入磁盘: 展示历史按既有窗口压队, LLM 上下文超窗口时立即保存
    void persistThrottled(std::string_view reason);

    // -------------------------------------------------------------------
    // 会话元数据 (转发到 [SessionMeta])
    // -------------------------------------------------------------------

    void setCancelToken(std::shared_ptr<neograph::graph::CancelToken> token) {
        meta_.setCancelToken(std::move(token));
    }

    std::shared_ptr<neograph::graph::CancelToken> getCancelToken() {
        return meta_.getCancelToken();
    }

    void setModelName(std::string_view name) {
        meta_.setModelName(name);
    }

    std::string getModelName() const {
        return meta_.getModelName();
    }

    void setWorktreeBinding(WorktreeBinding binding) {
        meta_.setWorktreeBinding(std::move(binding));
    }

    void clearWorktreeBinding() {
        meta_.clearWorktreeBinding();
    }

    const WorktreeBinding& getWorktreeBinding() const {
        return meta_.getWorktreeBinding();
    }

    void setLanguage(std::string_view lang) {
        meta_.setLanguage(lang);
    }

    std::string getLanguage() const {
        return meta_.getLanguage();
    }

    uint64_t nextDeltaSeq() {
        return meta_.nextDeltaSeq();
    }

    bool noteStablePrefixHash(uint64_t hash) {
        return meta_.noteStablePrefixHash(hash);
    }

    uint64_t stablePrefixHash() const {
        return meta_.stablePrefixHash();
    }

    uint64_t stablePrefixChanges() const {
        return meta_.stablePrefixChanges();
    }

    // -------------------------------------------------------------------
    // 待注入输入 (next-step / inject; 仅 io 线程)
    //
    // 与消息队列的区别: 队列条目等待"下一个轮次", 待注入输入等待"下一个安全的
    // modelcall 边界"。两者都不写入上下文, 直到被取用:
    // - next-step: 取用时作为 user 消息追加到权威上下文与展示历史
    // - inject:    取用时只作为本次请求的额外消息, 不改写权威上下文
    // -------------------------------------------------------------------

    /// 登记一条待注入输入 (保持登记顺序; 不唤醒会话, 不进入消息队列)
    void enqueuePendingInput(MessageQueueItem input);

    /// 取走并清空指定投递模式的待注入输入
    /// - `return` 按登记顺序返回; 无匹配时为空
    std::vector<MessageQueueItem> takePendingInputs(std::string_view delivery);

    /// 待注入输入条数 (诊断/测试)
    /// - `sourcePrefix` 非空时只数来源匹配的条目 (事件投递用 `event:` 统计背压)
    size_t pendingInputCount(std::string_view sourcePrefix = {}) const;

private:
    /// 待注入输入 (next-step / inject; 仅 io 线程; 与消息队列同一种条目类型)
    std::vector<MessageQueueItem> pendingInputs_;

    /// 发一条展示增量（追加 / 更新）
    /// - 由 ViewHistory 在写入生效后回调（持久化模式 = 日志提交成功之后）
    /// - 没有 io（headless）时丢弃
    void emitViewDelta(const ViewMessage& msg, bool isAppend);

    /// 最近一次已提示的持久化失败原因 (去重)
    std::string lastPersistWarning_;

    /// 会话库 meta 键值读写回调 (由 SessionStoreHooks 注入; 未绑定为空)
    std::function<bool(std::string_view, std::string_view)> saveMetaText_;
    std::function<std::string(std::string_view)>           loadMetaText_;

    /// 会话消息队列 (排队等下一轮的消息与队列状态)
    std::shared_ptr<SessionQueue> queue_ = std::make_shared<SessionQueue>();

    /// 上一轮的错误说明
    std::string lastError_;

    /// 是否有一轮正在跑
    bool turnActive_ = false;

    /// 上一轮的结果
    SessionTurnOutcome lastOutcome_ = SessionTurnOutcome::None;

    /// 展示历史 (尾部窗口 + 持久化队列 + 直播槽)
    ViewHistory viewHistory_;
    /// LLM 上下文 (messages + 消息 id + JSON 缓存 + 节流写入)
    LlmContext llmContext_;
    /// 会话元数据 (语言 / 模型名 / worktree / 取消令牌 / deltaSeq / 稳定前缀指纹)
    SessionMeta meta_;
    /// 受检会话模块 (verify::SessionModule, 对应 Lean 模型 M1Session)
    verify::SessionModule sessionModule_;
    /// 下一条中断询问的请求编号
    uint64_t interruptRequestSeq_ = 0;
};

/// 会话存储: 按 sessionId 取/建 Session
/// - 仅在 agent io_context 线程访问, 无需锁保护
/// - UI 线程通过 Wire 消息间接操作, 不直接访问此存储
class SessionsManager {
public:

    /// 获取或创建指定 sessionId 的会话 (同步版本: 若未加载且有 sessionStore 则同步加载,
    /// 供非协程上下文使用)
    std::shared_ptr<Session> getOrCreate(std::string_view sessionId);

    /// 获取或创建指定 sessionId 的会话 (异步版本: 若未加载且有 pool, 卸载 loadSession 到线程池,
    /// 避免卡住 io 线程)
    asio::awaitable<std::shared_ptr<Session>>
        getOrCreateAsync(std::string_view sessionId, asio::thread_pool* pool = nullptr);

    /// 获取指定 sessionId 的会话; 不存在时返回 nullptr
    std::shared_ptr<Session> get(std::string_view sessionId);

    /// 遍历全部已加载会话 ({sessionId, session}; 关闭时刷盘用)
    const std::map<std::string, std::shared_ptr<Session>, std::less<>>& all() const noexcept {
        return sessions_;
    }

    void remove(std::string_view sessionId);

    /// 已加载会话数 (诊断/测试用)
    size_t size() const noexcept {
        return sessions_.size();
    }

    /// - 会话 SQLite 持久化 (AgentConfig::enableSessionStore 开启时由
    /// BaseAgent 创建并注入; 为空表示不持久化)
    /// - 仅 io 线程读写, 无需锁
    /// - 数据目录: {dataDir}/sqlite/sessions/{sessionId}/
    std::shared_ptr<SessionStore> sessionStore = nullptr;

    /// 展示历史常驻条数上限 (0 = 不淘汰, 全量常驻)
    /// - 取自 `session.view_window_messages`; 由 BaseAgent 初始化时写入,
    ///   每个会话恢复时使用 (运行期不再改变)
    /// - 没有会话库 (内存模式) 时不会淘汰: 数据不在别处, 删了就丢了
    size_t viewWindowMessages = 0;

    /// 关键指标 (可选; 由 BaseAgent 注入), 会话侧记账展示历史的分页/淘汰
    /// - 弱引用: 指标对象属于 AgentContext, 会话不应延长它的寿命
    std::weak_ptr<agentxx::util::KeyMetrics> metrics;

    /// 工具行参数自愈回调 (由 BaseAgent 注入; 无注入时历史参数原样保留)
    /// - 入参: 工具名 + 参数 JSON 文本; 返回修正后的文本 (无该工具 schema 时即原文本)
    /// - 作用于恢复尾窗与分页读取的工具行, 使老会话的展示参数与实时路径用同一套类型
    ///   (实例见 BaseAgent::init: 捕获 ToolRegistry 后调 util::autoFixedToolArgsJson)
    std::function<std::string(std::string_view toolName, std::string_view argsJson)>
        toolArgsNormalizer;

private:

    /// 就地修正展示历史里工具行的参数文本 (无回调/无 schema/无变化时行保持原样)
    void normalizeToolViewArgs(std::vector<ViewMessage>& rows) const;

    /// 用会话库加载结果恢复会话 (展示历史窗口 / LLM 上下文 / 持久化回调 / 用量与标题)
    /// - 加载结果逐项传入: 会话库类型不在本头文件引入 (避免把头文件依赖拉宽)
    void restoreSessionFrom(
        const std::shared_ptr<Session>&      session,
        std::string_view                     sessionId,
        const std::shared_ptr<SessionStore>& store,
        std::vector<ViewMessage>             viewMessages,
        uint64_t                             viewWindowBase,
        uint64_t                             lastViewSeq,
        uint64_t                             msgIdCounter,
        const utilxx_base::Json&             llmMessages,
        const SessionUsageTotals&            usage,
        const std::string&                   title,
        uint64_t                             journalSeq,
        uint64_t                             writerEpoch
    ) const;

    /// 本次加载的展示历史尾窗条数 (0 = 全量)
    size_t viewTailCount() const noexcept {
        return sessionStore ? viewWindowMessages : 0;
    }

    std::map<std::string, std::shared_ptr<Session>, std::less<>> sessions_;
};

/// 加载组件信息容器
struct AgentAppendComponentInfo {
    /// 已成功加载的 MCP 工具命名空间列表
    std::vector<std::string> mcpTools;

    /// 成功加载的 Skill 名称列表
    std::vector<std::string> skills;

    /// 成功加载的 Memory 文件路径列表
    std::vector<std::string> memoryFiles;

    /// 加载失败的组件记录 (success=false + errorMessage; 供客户端 "Failed"
    /// 组统计与弹窗详情展示)
    /// - 与上方成功列表分离: 失败项不参与运行期资源增删 (resource_applier) 管理,
    ///   仅在启动加载阶段由各加载点写入 (MCP 连接失败 / Skill 目录不存在 /
    ///   Memory 文件不存在等)
    std::vector<AppendComponentNotification> failedComponents;
};

/// 单个工具的加载记录
///
/// 记录"加载期看到的事实", 供启动加载快照与诊断输出使用:
/// 工具是否进入执行图, 来自哪里, 有哪些行为开关;
/// 被工具白名单过滤掉的工具也保留一条记录 (filtered=true), 便于回答
/// "为什么模型看不到这个工具"。
struct ToolAssemblyRecord {
    /// 工具名 (LLM 请求里看到的名称)
    std::string name;
    /// 来源: `builtin` / `middleware:<中间件名>` / `plugin:<插件名>` / `mcp:<命名空间>` / `dynamic`
    std::string source;
    /// 是否被工具白名单过滤掉 (未进入执行图)
    bool filtered = false;
    /// 过滤原因 (仅 filtered 为 true 时有值)
    std::string filterReason;
    /// 工具行为开关 (与 agentxx::tools::XXToolBase 的构造参数对应)
    bool   autoSummaryOutput = false;
    bool   canDelayLoad      = false;
    bool   repeatCallCheck   = false;
    bool   supportsParallel  = false;
    size_t maxRetry          = 0;
};

class AgentContext {
public:

    AgentContext();
    ~AgentContext();

    /// 分阶段关闭: 标记"正在关闭"
    /// - 置位后端点不再受理新的用户输入 (应答给出 `server_stopped`)
    /// - 只影响新输入, **不等待也不取消正在跑的轮次** (退出时间不被长工具拖住)
    void markShuttingDown() noexcept {
        shuttingDown_ = true;
    }

    /// 是否正在关闭
    bool isShuttingDown() const noexcept {
        return shuttingDown_;
    }

    /// 在所属 IO executor 仍运行时安全关闭本上下文的全部插件。
    asio::awaitable<bool>
        shutdownPluginsAsync(std::chrono::milliseconds timeout = std::chrono::seconds{30});

    std::shared_ptr<agentxx::agent::AgentConfig>            agentConfig             = nullptr;
    std::shared_ptr<agentxx::middleware::MiddlewareContext> middlewareHandleContext = nullptr;

    /// 事件总线
    /// - 由 BaseAgent 构造时创建 (插件加载阶段就要订阅进程级事件), init() 只确认
    ///   存在; 节点/middleware/tool 经 weak_ptr<AgentContext> 取用
    /// - 完整定义在使用点 ([base_agent.h](/agent/lib/include/agentxx/agent/base_agent.h)) 引入
    std::shared_ptr<agentxx::events::EventBus> bus = nullptr;

    /// 事件中心 (值 / 状态 / 等待句柄 / 投递)
    /// - 由 BaseAgent::init 的 `event_hub` 步骤创建 (晚于 event_bus 与
    ///   middleware_context: 投递超长值时要经中间件上下文取会话 share store)
    /// - 订阅 agent 总线的 `plugin.` 前缀; 关闭时随 agent 一并清空
    /// - 子代理沿用父/根的同一份 (host 注入): `eventHubOwned` 为 false
    std::shared_ptr<agentxx::events::EventHub> eventHub = nullptr;

    /// `eventHub` 是否由本 agent 创建 (true = 关停/回滚时由本 agent 关闭)
    /// - 子代理复制父上下文的事件中心时置 false: 共用父/根的事件表, 关停时不能关掉它
    bool eventHubOwned = false;

    /// 无驱动端时"自起一轮"的回调 (由 BaseAgent::initEventHub 注入)
    /// - 事件投递目标回调遇到"会话没有驱动端且 `eventAllowHeadlessTurn`"时用它起轮
    /// - 参数: 会话 id、投递文本、输入来源标记 (`event:<事件名>`, 与 SessionPendingInput::source 同一套取值)
    /// - 弱引用捕获 BaseAgent, 不延长其寿命
    std::function<void(std::string sessionId, std::string text, std::string source)>
        eventHeadlessTurn;

    /// 共享存储入口 (作用域 + 命名空间 + id)
    /// - 由 BaseAgent::init 创建: 会话作用域写会话库, agent / 主程序作用域写
    ///   `{dataDir}/sqlite/store/` 下的库文件
    /// - 子代理 (同上下文派生) 由 `AgentHost::spawnOneTask` 直接继承父级的指针:
    ///   写入的 id 与父会话在同一份 id 空间里
    std::shared_ptr<agentxx::store::ValueStore> store = nullptr;

    /// 模型 Provider 注册表 (共享)
    /// - 容器 (`AgentHost`) 注入的是**进程唯一那一份**: 所有根/子代理/后台任务共用
    ///   provider 实例 (HTTP 连接池本来就是进程级单例) 与同一份模型清单 —— 运行时
    ///   `AddModel` / `RemoveModel` 对所有人立即生效
    /// - 独立 `BaseAgent` (无容器) 在 `init()` 里自建一份, 行为与旧版一致
    /// - 含可用模型与默认模型; 各会话的当前选择记录在 Session 中
    std::shared_ptr<ModelProviderRegistry> modelRegistry = nullptr;

    /// 会话存储：按 sessionId 取/建 Session
    std::shared_ptr<SessionsManager> sessions = std::make_shared<SessionsManager>();

    /// 用量记账目标 (子代理把用量算到父/根会话): 为空时按本 agent 自己的会话记账
    /// - 由 `AgentHost::spawnOneTask` 派生 subagent 时填入父上下文的 sessions 与
    ///   父会话 id: 子代理 (含上下文压缩) 的模型调用计入用户看得见的会话,
    ///   用量记录 `usage` 表与会话累计用量都落在父会话上
    /// - 子代理自己的 SessionsManager 没有 sessionStore, 不设这个目标就记不下来
    std::shared_ptr<SessionsManager> usageAccountSessions = nullptr;
    /// 用量记账的会话 id (usageAccountSessions 非空时生效)
    std::string usageAccountSessionId;

    /// 组件加载信息
    AgentAppendComponentInfo appendComponentInfo;

    /// 插件工具注册表 (动态热插拔工具; ToolcallWrapNode 查找优先,
    /// ModelCallWrapNode 生成 LLM 侧工具 schema)
    /// - 由 BaseAgent::init 创建并注入
    std::shared_ptr<plugin::ToolRegistry> toolRegistry = nullptr;

    /// 本 agent 实际加载的工具名列表 (BaseAgent::init 构建执行图时填充)
    /// - 供子代理"全部继承父 agent 工具" (tools=["*"]) 使用:
    ///   AgentHost 据此填充子代理的 toolWhitelist
    std::vector<std::string> toolNames;

    /// 内置工具索引 (名称 → 图引擎持有的工具对象)
    /// - 内置工具 (share_store / 事件发布 / 后台任务族 / 中间件贡献的) 没有进
    ///   [toolRegistry], 由执行图引擎持有; 后台任务 (`kind=tool`) 要按名字把它们拿出来跑,
    ///   所以在这里留一份只借不持有的索引 (BaseAgent::init 的 `bind_tools` 步骤填充)
    /// - **有效期凭 [engine] 保证**: 先锁住引擎再取指针; 引擎没了就先清空索引
    std::map<std::string, neograph::Tool*, std::less<>> builtinToolIndex;

    /// 执行图引擎 (弱引用)
    /// - 工具对象归引擎所有 (engine->own_tools), 引擎活着工具就活着;
    ///   后台任务靠它判"创建者还在不在"，并把工具寿命锁到任务结束
    std::weak_ptr<neograph::graph::GraphEngine> engine;

    /// 工具加载记录 (含被白名单过滤掉的工具; BaseAgent::init 填充)
    /// - 供启动加载快照、工具清单诊断与 --dump-config 使用
    std::vector<ToolAssemblyRecord> toolAssembly;

    /// 工具来源提示 (工具名 → 来源): 加载期由中间件工具收集处写入,
    /// 创建加载记录时优先取这里的值, 取不到再按插件/MCP/内置推断
    std::map<std::string, std::string, std::less<>> toolSourceHints;

    /// 插件管理器 (生命周期/热插拔; 进程内唯一)
    /// - 由 BaseAgent::init 取得或自建并注入
    std::shared_ptr<plugin::PluginManager> pluginManager = nullptr;

    /// 本上下文是否"拥有"[pluginManager] (自建时为 true, 外部注入共享管理器时置 false)
    /// - 只有拥有者才会在上下文析构时调 `shutdownAll()`; 共享管理器属于主程序,
    ///   单个 agent 退出不能把全进程的插件都卸掉
    bool pluginManagerOwned = true;

    /// 会话取消状态快照 (插件线程查 `is_canceled` 时读它)
    ///
    /// - 会话与取消令牌归 IO 线程, 插件在自己的线程上问"这个会话取消了吗"时
    ///   不能同步等一次 IO (会把插件卡住), 因此改读这份快照:
    ///   开轮时由 IO 线程登记令牌 (`base_agent.cpp` 的 runTurn 开头);
    /// - 构造时就建好, 插件任何时候查都不为空 (没有登记的会话按未取消)
    std::shared_ptr<plugin::SessionCancelSnapshot> sessionCancelSnapshot
        = std::make_shared<plugin::SessionCancelSnapshot>();

    /// 本 agent 的插件挂载 (agent 级注册实体都在这里)
    /// - `plugin_mount` 步骤由主程序建立并赋值; 插件工具/提示词/功能埋点/图/资源
    ///   都挂在这份挂载上, 关闭时随它一并拆掉
    std::shared_ptr<plugin::PluginMount> pluginMount = nullptr;

    /// agent 标识 (`root` / `sub:<n>` / `ext:<源>:<n>`)
    /// - 由启动方 / AgentHost 指定; 插件引用里的 `agent_id` 就是它
    /// - 为空时主程序按 `root` 处理
    std::string agentId = "root";

    /// 后台任务登记表
    /// - fire-and-forget 的短后台任务 (事件发布 / 进度通知) 统一登记,
    ///   关闭时先取消再等待结束 (见 [agentxx::util::TaskScope])
    /// - 由 BaseAgent::init 创建并注入; 未创建时这些调用点退化为直接 co_spawn
    std::shared_ptr<agentxx::util::TaskScope> taskScope = nullptr;

    /// 关键指标: 轮次/首 token 延迟/模型调用与用量/工具终态/压缩次数
    /// - 由 BaseAgent::init 创建 (与事件总线同一生命周期), 诊断包与加载快照可读
    /// - 只记"发生了什么"的计数与耗时, 不含任何内容, 因此可安全导出 (见 diagnostics.h)
    std::shared_ptr<agentxx::util::KeyMetrics> metrics = nullptr;

    /// 权限组 (规则表 / 权限模式 / 授权策略 / 会话隔离)
    /// - 根 agent 建权限中间件时新建一份; 派生 agent 在 init 之前拿到创建者的
    ///   同一份 (同一个指针), 所以主会话的改动立即对派生会话生效
    /// - 没挂权限中间件的上下文为空
    std::shared_ptr<agentxx::middleware::PermissionGroupState> permissionGroup = nullptr;

    /// 功能埋点注册表 (点 / 实现 / 调用; 见
    /// [feature.h](/agent/lib/include/agentxx/feature/feature.h))
    /// - 由 BaseAgent::init 创建 (早于中间件加载, 因此中间件可以声明核心点;
    ///   也早于插件加载, 因此插件登记实现时点已存在)
    /// - 随本 AgentContext 一份: 多 agent 实例互不影响, 不使用全局变量
    std::shared_ptr<agentxx::feature::Registry> features = nullptr;

    /// 附件处理的两个功能埋点 (`media.prepare` / `media.detect`)
    /// - 由 BaseAgent::init 声明 (早于插件加载, 插件登记实现行时点已存在);
    /// - 指针为空表示没有功能埋点, 调用方按扩展名判断后原样发送
    agentxx::feature::MediaPoints mediaPoints;

    /// 权限与中断询问的处理链 (`agentxx.agent.interrupt`)
    /// - 由 BaseAgent::init 声明 (早于权限中间件与插件加载); 权限组在根的注册表上
    ///   用它求值, 所以同一根下派生会话的询问也能被根上挂载的插件实现行处理
    /// - 指针为空表示没有声明这个点, 询问直接交给界面
    agentxx::feature::ProvidePoint<
        agentxx::feature::InterruptRequest,
        agentxx::feature::InterruptValue>* interruptPoint = nullptr;

    /// agent 类型模板注册表 (`agentxx_agent_run` 的 `agent_type` 取值; 每个 agent 一份)
    /// - 构造即有一份并登记内置 `agentxx.agent_task`; 插件经 `agentxx.agent.agent_type`
    ///   表登记 `plugin.<段>.<名字>` (只要求 `plugin.` 根), 拆挂载时按 owner 撤销
    std::shared_ptr<AgentTypeRegistry> agentTypes = std::make_shared<AgentTypeRegistry>();

    /// 运行时提示词来源注册表 (记忆文件 / 技能清单 / 将来的插件来源)
    /// - 构造 AgentContext 时即创建 (早于中间件构造与插件加载), 中间件在构造函数里
    ///   登记来源, 插件禁用/卸载时按 owner 撤销
    /// - 段落文本只在这里持有 (不再经 graphData 中转); 唯一的读盘入口是 model call
    ///   的 start 回调 (见 agentxx/middlewares/prompt_source_refresh.h)
    std::shared_ptr<PromptSourceRegistry> promptSources = std::make_shared<PromptSourceRegistry>();

    /// 本 agent 上一次请求实际发送的工具定义
    /// - 由 modelcall 加载请求时写入; 供"同上下文子代理"保持请求前缀一致
    ///   (上下文压缩: 工具定义一致, 上游前缀缓存才命中)
    /// - 工具定义只与 agent 配置相关、与会话无关, 因此一份即可; 子代理经
    ///   shared_ptr 共享, 零拷贝
    std::shared_ptr<const std::vector<neograph::ChatTool>> lastRequestTools = nullptr;

    /// per-agent 节点注册表 (支持多 Agent 实例, 不依赖全局 NodeFactory)
    /// - 由 BaseAgent::init 创建并注入; 插件经 graph 接口表注册自定义节点类型
    /// - 非 const: 插件注册需修改; 图编译后引擎持有内部快照, 运行期不再读取
    std::shared_ptr<neograph::graph::GraphRegistry> graphRegistry = nullptr;

    /// 当前执行图 JSON 定义 (插件可经 graph 接口表查看/修改)
    /// - 初始为 BaseAgent::initGraphDefinition() 的默认图 (名称 "agentxx.default");
    ///   插件加载后可 set_graph_json 覆盖; BaseAgent 在构建 engine 前处理此值,
    ///   插件修改非法时回退默认图并记日志
    neograph::json graphDefinitionJson = neograph::json::object();

    /// 会话资源应用器 (插件向主程序贡献 Skill/Memory/MCP 的实现接口)
    /// - 由 CodeAgent::initMiddleware 构造注入 (单一具体实现,
    ///   见 [resource_applier.h](/agent/lib/include/agentxx/agent/resource_applier.h));
    ///   BaseAgent 场景无中间件 → 保持 nullptr,
    ///   此时插件的资源注册 vtable API 返回非 0 (不支持)
    /// - 插件声明式资源在 entry 成功后经 PluginManager 调 applyDecls 应用,
    ///   卸载/禁用时移除 (所有权语义见
    ///   [resource_applier.h](/agent/lib/include/agentxx/agent/resource_applier.h))
    std::shared_ptr<AgentResourceApplier> resourceApplier = nullptr;

    /// agent 节点容器引用 (由 AgentHost attachRoot/派生时注入; 无容器时为空)
    /// - 节点/工具可经此访问主程序 (如查询子代理模板、发起跨 agent 消息)
    std::weak_ptr<AgentHost> host;

    /// 本进程的 runtime 身份 (agent 端进程一份, 由主程序启动时注入)
    /// - 界面 (TUI 状态栏)、`/cli/ping`、`/active`、MCP 的 `serverInfo` 都读同一份
    /// - 未注入时为空 (jsonl / acp / train 这类不对外提供控制入口的形态不建)
    std::shared_ptr<control::RuntimeRegistry> runtimeRegistry = nullptr;

    /// 本进程的控制面 (HTTP / MCP / 局域网发现; 由 agent 端启动时注入)
    /// - 未注入时为空: 命令表、事件流等按"没有控制面"处理
    std::shared_ptr<control::ControlPlane> controlPlane = nullptr;

    /// 线程安全的启动进度通知器包装:
    /// 允许跨线程安全赋值 (client 线程注册) 与调用 (agent 线程上报),
    /// 消除数据竞争隐患
    struct ThreadSafeInitNotifier {
        mutable std::mutex                    mtx;
        std::function<void(std::string_view)> fn;

        ThreadSafeInitNotifier() = default;

        ThreadSafeInitNotifier(const ThreadSafeInitNotifier& other) {
            std::lock_guard<std::mutex> lock(other.mtx);
            fn = other.fn;
        }

        ThreadSafeInitNotifier& operator=(const ThreadSafeInitNotifier& other) {
            if (this != &other) {
                std::scoped_lock lock(mtx, other.mtx);
                fn = other.fn;
            }
            return *this;
        }

        ThreadSafeInitNotifier& operator=(std::function<void(std::string_view)> newFn) {
            std::lock_guard<std::mutex> lock(mtx);
            fn = std::move(newFn);
            return *this;
        }

        void operator()(std::string_view step) const {
            std::function<void(std::string_view)> copyFn;
            {
                std::lock_guard<std::mutex> lock(mtx);
                copyFn = fn;
            }
            if (copyFn) {
                copyFn(step);
            }
        }

        explicit operator bool() const noexcept {
            std::lock_guard<std::mutex> lock(mtx);
            return static_cast<bool>(fn);
        }
    };

    /// agent 启动进度通知回调 (由客户端端点 (TUI) 注册; 无注册则为空, no-op)
    /// - 调用方: BaseAgent::init() / CodeAgent::initTools() 各启动阶段
    ///   (agent 线程, 同步调用, 不阻塞启动流程)
    /// - 语义: 报告当前正在执行的启动操作 (如 "加载 MCP server: xxx"),
    ///   供 TUI 在"启动中"banner 中逐步展示
    /// - 线程安全: 包装为 ThreadSafeInitNotifier, 跨线程读写安全
    /// - 捕获的只能是 client 端点的 **弱引用**: 端点绑定在 client io_context 上, 而
    ///   agent 往往比那个 io_context 活得久; 强持有会让端点在 io_context 销毁后才析构,
    ///   使 channel 析构访问已释放的 asio service (Linux 上表现为收尾卡死/断言 abort)。
    ///   已失效时直接跳过通知即可
    ThreadSafeInitNotifier initNotifier;

    /// 阻塞操作执行线程池 (文件系统遍历、glob、DNS 解析等同步阻塞操作)
    /// - 通过 utilxx::offloadAsync / offloadCancellableAsync 使用
    /// - 避免阻塞操作卡住 io_context 事件循环
    std::shared_ptr<asio::thread_pool> threadPool
        = std::make_shared<asio::thread_pool>(std::max(2u, std::thread::hardware_concurrency() / 2)
        );

    /// 便捷方法：获取或创建指定 sessionId 的会话 (同步)
    std::shared_ptr<Session> getSession(std::string_view sessionId);

    /// 便捷方法：异步获取或创建指定 sessionId 的会话 (自动利用 threadPool 卸载 SQLite 阻塞 IO)
    asio::awaitable<std::shared_ptr<Session>> getSessionAsync(std::string_view sessionId);

    /// 会话工作目录取值入口 (工具与权限判定的相对路径基准; 全部使用方经此取值,
    /// 不直接读进程 cwd / AgentConfig::workDir):
    /// - 会话已绑定 worktree 时返回 worktree 路径 (worktree 模式)
    /// - 否则同 [getSessionBaseWorkDir] (会话覆写 > agent 配置 / 进程 cwd)
    /// - 均不可用时返回空串 (调用方自行处理)
    /// - 线程约束: worktree 绑定读取沿用 Session 的 io 线程约定 (插件经
    ///   `agentxx.agent.session` 的 work_dir 入口取, 工作体在 io 线程执行);
    ///   覆写表经 mutex 保护, 任意线程可读写
    /// - const: 只读取状态 (覆写表/互斥量按 mutable 处理), 供只读场景使用
    std::string getSessionWorkDir(std::string_view sessionId) const;

    /// 会话工作目录的基准值 (不含 worktree 绑定):
    /// - 会话工作目录覆写 (setSessionWorkDir 注入, 如 ACP session/new 携带的
    ///   客户端 cwd) —— 各会话可绑定不同项目目录, 彼此独立
    /// - 未设置时回退 AgentConfig::resolvedWorkDir() (yaml work_dir / 进程
    ///   cwd); 默认语义: 未做任何配置时与旧版行为完全一致
    /// - 均不可用时返回空串 (调用方自行处理)
    /// - 用途: 展示会话"真实所在目录"的位置 —— 系统提示词的工作目录占位符
    ///   (${work_dir}) 取此值: worktree 绑定是运行期经工具切换的临时状态,
    ///   进出 worktree 时该值不变, 系统提示词也就不会跟着反复变化
    /// - 线程安全: 覆写表经 mutex 保护, 任意线程可读
    std::string getSessionBaseWorkDir(std::string_view sessionId) const;

    /// 会话临时目录: {系统临时目录}/agentxx/{会话 ID}/
    /// - 系统提示词里的 Temp 目录 (让模型把临时文件写在这里, 不污染工作目录)
    /// - 目录段复用 [SessionStore::sanitizeSessionId] 的清洗规则, 与会话数据目录
    ///   命名保持一致 (空 ID 记为 "default"); 取不到系统临时目录时返回空串
    /// - 只做路径拼接, 不创建目录 (需要时由写入方创建父目录)
    static std::string sessionTempDir(std::string_view sessionId);

    /// 设置会话工作目录覆写 (会话级独立工作目录):
    /// - absWorkDir 应为绝对路径 (相对路径/`~` 由调用方按需规范化, 如 ACP 侧
    ///   经 toCurrentSystemAbsolutePath); 空串等价 clearSessionWorkDir
    /// - 供端点在会话运行前/外注入 (如 ACP session/new), 与 Session 可变状态
    ///   的 io 线程约束解耦 —— mutex 保护, 任意线程可调用
    void setSessionWorkDir(std::string_view sessionId, std::string_view absWorkDir);

    /// 清除会话工作目录覆写 (该会话回退 AgentConfig::resolvedWorkDir)
    void clearSessionWorkDir(std::string_view sessionId);

    /// 获取语言: 优先返回指定 session 的语言, 若为空改用 agentConfig->language, 最后用 "en"
    std::string getLanguage(std::string_view sessionId = "") const {
        if (!sessionId.empty() && sessions) {
            auto sess = sessions->get(sessionId);
            if (sess) {
                auto l = sess->getLanguage();
                if (!l.empty()) {
                    return l;
                }
            }
        }
        if (agentConfig && !agentConfig->language.empty()) {
            return agentConfig->language;
        }
        return "en";
    }

    /// 设置语言: 不支持 auto, 空或 auto 统一为 "en"
    /// 若 sessionId 非空则设置会话独立语言, 同时同步更新 agentConfig->language; 若 sessionId
    /// 为空则仅更新 agentConfig->language
    void setLanguage(std::string_view lang, std::string_view sessionId = "") {
        auto norm = normalizeLanguage(lang);
        if (!sessionId.empty() && sessions) {
            auto sess = sessions->get(sessionId);
            if (sess) {
                sess->setLanguage(norm);
            }
        }
        if (agentConfig) {
            agentConfig->language = norm;
        }
    }

    /// 会话语言是否由配置显式指定 (yaml `language` / FFI 配置 JSON 的 language 键)
    /// - 为 true 时连接端点不再用客户端界面语言覆盖会话语言 (见
    ///   HostEndpoint::handleHello); 客户端界面语言是各端本机偏好,
    ///   会话语言是可分发配置, 两者互不覆盖
    bool isLanguageExplicit() const {
        return agentConfig && agentConfig->languageExplicit;
    }

    std::string getSessionCurrentModelName(std::string_view sessionId) const;
    // 可能会变，建议仅在同步代码中使用
    const ModelConfig& getSessionCurrentModelConfig(std::string_view sessionId) const;

    /// 拼接指定会话的完整系统提示词 (systemPrompt + appendSystemPrompts + 动态 appendSystemMessage)
    /// - 供 modelcall 节点及上下文查看 (WireGetContext / TUI LLMContext) 使用
    /// - 最后统一替换会话级占位符 (`${work_dir}` / `${temp_dir}` / `${session_id}`,
    ///   见 AgentPrompt::renderVars), 覆盖自定义 systemPrompt 与各附加段
    /// - `${work_dir}` 取 [getSessionBaseWorkDir] (不含 worktree 绑定), 使进出
    ///   worktree 不改变系统提示词
    std::string buildSystemPrompt(std::string_view sessionId = "") const;

    // -------------------------------------------------------------------
    // 稳定段 / 动态段分离
    //
    // 提示词分两部分, 请求加载时分别放置, 保证连续请求的前缀稳定:
    // - 稳定段 (`buildSystemPromptStable`): systemPrompt + 静态附加段
    //   (appendSystemPrompts, 按 order 排序) + 运行时稳定段
    //   (记忆文件内容 / 技能清单, 由 PromptSourceRegistry 按会话持有) —— 全部进
    //   system 消息, 属于稳定前缀, 上游的 KV/前缀缓存可命中 (每轮不重复计费)
    // - 动态段 (`buildDynamicContextSections`): 每轮都可能变化的片段, 由
    //   modelcall 作为**请求末尾的独立消息**附加 —— 位置在稳定前缀之外, 每次
    //   调用都要重新发送且命中不了缓存, 只留给"确实每轮都变"的插件/今后功能
    // -------------------------------------------------------------------

    /// 稳定段文本 (systemPrompt + 静态附加段 + 运行时稳定附加段; 已做会话级占位符替换)
    std::string buildSystemPromptStable(std::string_view sessionId = "") const;

    /// 运行时稳定附加段 (来源 → 正文; 按 (order, 键名) 稳定排列)
    /// - 取自 [promptSources] 的稳定段视图; 会话内不变 (只在 model call 的
    ///   start 回调里按标记重取): 拼进 system 末尾, 与 static 段一起进前缀
    std::vector<std::pair<std::string, std::string>>
        buildStableContextSections(std::string_view sessionId = "") const;

    /// 动态段片段 (来源 → 正文; 按 (order, 键名) 稳定排列)
    /// - 取自 [promptSources] 的动态段视图
    /// - 由 modelcall 附加在请求末尾, 不写进 system 消息 (会明显降低缓存命中率)
    std::vector<std::pair<std::string, std::string>>
        buildDynamicContextSections(std::string_view sessionId = "") const;

    /// 段落视图 (按加载顺序: 配置作用域静态段在前, 运行时段在后)
    /// - 供加载快照与诊断需要"某段是谁提供的、什么顺序"时使用
    std::vector<PromptSectionView> promptSectionViews(std::string_view sessionId = "") const;

    /// 替换提示词里的会话级占位符 (工作目录 / 临时目录 / 会话 ID)
    std::string renderPromptVars(std::string text, std::string_view sessionId) const;

private:

    /// 会话级工作目录覆写 ({sessionId → 绝对路径}; 见 getSessionWorkDir)
    /// - 与 Session 可变状态的 io 线程约束解耦: 端点线程 (如 ACP HTTP handler)
    ///   在会话运行前注入, mutex 保护跨线程访问; 不随 Session 销毁自动清理
    ///   (与 sessions_ 的常驻语义一致, 量级为活跃会话数)
    /// - mutable: 只读入口 (getSessionWorkDir) 为 const, 仍需加锁读该表
    mutable std::mutex                                      sessionWorkDirMu_;
    mutable std::map<std::string, std::string, std::less<>> sessionWorkDirs_;

    /// 正在关闭 (见 markShuttingDown / isShuttingDown)
    /// - 端点入口可能在任意线程读 (取消/输入受理), 用原子量避免数据竞争
    std::atomic<bool> shuttingDown_{false};
};

} // namespace agent
} // namespace agentxx
