#pragma once

#include "agentxx/agent/conversation_types.h"
#include "agentxx/event/event_bus.h"
#include "neograph/graph/types.h"
#include "neograph/types.h"
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace agentxx {
namespace agent {

class AgentContext;
class AgentIOBase;
class Session;

} // namespace agent

namespace events {

/// GraphEvent -> 会话增量 WireDelta + EventBus 适配器
/// - 接替 [agentxx::agent::BaseAgent] 的 llm callback 职责: 把 neograph 的 GraphStreamCallback
/// 翻译成:
///   1. 会话增量 WireDelta (六个消息级 op + 界面状态标记), 经 emitDelta 发送到对端
///      (TUI/stdio), 并写入会话历史 (appendViewMessage)
///   2. 强类型总线事件发布 (EventBus: ModelToken/Error 等)
///   3. 可选转发到原始 callback (origCb)
/// - **展示历史的唯一写者**: 消息边界与内容 (按步骤归组、耗时、可见性、
///   折叠默认值、id 分配) 全部在这里决定; 客户端只按 id 应用 op, 不做任何归组/合并
/// - 归组规则: 一次模型调用 (一个模型节点, 即一次 NODE_START..NODE_END) 里思考/正文
///   各至多一条行; 上游把两者交替送出时 (思考 → 正文 → 思考 → 正文), 后一段并回
///   同角色的那条行, 不切成多条 (与"一个 assistant 消息 = 一条思考 + 一条正文"一致)
/// - 有状态: 内部维护流式段 (直播槽) / 段内的已定稿行 (/stepRows_/) / WireDelta seq
/// - 新增 GraphEvent 处理时只需扩展本类, 无需修改 BaseAgent
/// - 调用者保证 AgentContext 及其 bus、Session、io 在回调期间存活
///   (makeCallback 内部经 shared_from_this 持有本对象)
class EventBridge : public std::enable_shared_from_this<EventBridge> {
public:

    /// - [agentName] 当前 agent 名 (事件 source)
    /// - [sessionId] 当前会话 id
    /// - [ctx]       AgentContext (取 bus; 若 bus 为空则只做 WireDelta 翻译/转发)
    /// - [session]   会话 (appendViewMessage/contextStats/deltaSeq)
    /// - [io]        server-io (发送 WireDelta/ContextStats; 为空表示 headless 场景)
    /// - [origCb]    原始回调 (可空)
    EventBridge(
        std::string                                  agentName,
        std::string                                  sessionId,
        std::weak_ptr<agentxx::agent::AgentContext>  ctx,
        std::shared_ptr<agentxx::agent::Session>     session,
        std::shared_ptr<agentxx::agent::AgentIOBase> io,
        neograph::graph::GraphStreamCallback         origCb = nullptr
    );

    /// 处理一个 GraphEvent (GraphStreamCallback 调用入口)
    void operator()(const neograph::graph::GraphEvent& event);

    /// 发送增量 WireDelta 到对端 (分配会话单调递增 seq; io 为空时丢弃)
    /// - 会话外的增量 (TurnStart/TurnEnd) 也可经此发送, 保证 seq 全局单调
    void emitDelta(agentxx::agent::WireDelta delta);

    /// 包装为 GraphStreamCallback (shared_from_this 持有, 回调期间本对象存活)
    neograph::graph::GraphStreamCallback makeCallback();

    /// 设置 tps 推送间隔 (秒); 默认 1 秒 (流式开始 1 秒后即开始显示), 测试可调小以缩短等待
    void setTpsPushInterval(double seconds) {
        tpsPushIntervalSec_ = seconds;
    }

    /// 当前 tps 推送间隔 (秒); 见 [setTpsPushInterval]
    double tpsPushInterval() const {
        return tpsPushIntervalSec_;
    }

    /// 记录一轮会话开始: 重置轮级 tps 统计
    /// - 由 BaseAgent 在发送 TurnStart WireDelta 前调用
    void handleTurnStart();

    /// 取走本轮会话的 LLM API 平均生成速度 (token/s) 并重置轮级统计
    /// - 由 BaseAgent 在发送 TurnEnd WireDelta 前调用, 结果填入 WireDelta::tps
    /// - 计算方式: 本轮所有 ModelCall 的累计估算 token / 累计流式耗时;
    ///   无 LLM 流式输出时返回 0
    double takeTurnTps();

    /// 结束当前打开的流式段 (段结束/角色切换/节点结束/轮末都调)
    /// - 可见 → 定稿成正式行 (appendViewMessage + InsertMessage)
    /// - 整段视觉为空 → 丢弃直播槽 + StreamEnd (客户端丢弃该流式项)
    /// - 没有打开段时为 no-op (幂等); 对外开放是为了让 BaseAgent 在取消/错误/
    ///   轮末在 "/持久化之前"统一收尾
    void flushOpenStream();

    /// 轮末收尾: 定稿当前段 + 清空本步骤的行索引
    void finishTurn();

private:

    void handleLLMToken(const neograph::graph::GraphEvent& event);
    void handleChannelWrite(const neograph::graph::GraphEvent& event);
    void handleNodeStart(const neograph::graph::GraphEvent& event);
    void handleNodeEnd(const neograph::graph::GraphEvent& event);
    void handleError(const neograph::graph::GraphEvent& event);

    /// 处理生成阶段标记 chunk (非模型输出文本; 见 protocol/provider_common.h):
    /// 映射为 GenStatus 增量 (等待响应 / 正在调用工具), 由 client 展示占位提示
    /// - 思考流未结束时先定稿 (工具调用开始即思考结束), client 先收到 Think 行再收占位
    void handleGenStatusChunk(const neograph::ChatStreamChunk& chunk);

    /// 当前打开的流式段所属角色 (None = 无)
    enum class OpenStreamKind : uint8_t {
        None,
        Think,
        Assistant,
    };

    /// 本步骤内已定稿的段行 (按定稿顺序;
    /// 供定稿对账判断"本步骤内该角色有几段")
    /// - 正常情况下思考/正文各至多一条: 上游把思考与正文交替送出时 (思考 → 正文 →
    ///   思考 → 正文), 切回已出现过的角色会把文本并回这一条, 不新起一段
    struct StepRow {
        agentxx::agent::ViewMessage::Role role = agentxx::agent::ViewMessage::Role::Assistant;
        /// 行的消息 id (展示历史窗口化后不再记下标: 淘汰会让下标失效)
        std::string msgId;
    };

    /// 本步骤内某角色已定稿的行
    /// - 思考/正文各至多一条 (见 [StepRow]); 该角色在本步骤还没出现时返回 nullptr
    const StepRow* findStepRow(agentxx::agent::ViewMessage::Role role) const;

    /// 把一段流式文本接到本步骤对应角色的行上
    /// - 直播槽正是该角色 → 追加到直播槽 (常规路径)
    /// - 该角色在本步骤已定稿 (交错返回的后一段) → 追加到那条行, 只下发该 id 的 token 增量
    /// - 该角色还没出现 → 先定稿当前段, 再新开一段
    void routeStreamText(std::string_view text, bool thinking);

    /// 把思考元数据 (加密标记/token 统计) 并到本步骤的思考行
    /// - 直播槽是思考 → 并入直播槽; 已定稿 → 整条覆盖下发; 还没出现 → 新开思考段
    void routeStreamThink(const agentxx::agent::ViewMessage::ThinkData& data);

    /// 追加文本到一条已定稿的段行 (交错返回的后一段走这里)
    /// - 同时刷新该行的耗时 (从该段起点到本次追加) 并下发 token 增量
    /// - 客户端按 id 追加 (直播槽 id 之外的 token 落到同 id 的那条行上)
    void appendToStepRow(
        const StepRow&   row,
        std::string_view text,
        bool             thinking
    );

    /// 开一段流式消息 (角色切换时先定稿上一段)
    /// - headless (无对端) 会话不建直播槽: 不逐 token 累积, 也不发 stream_begin/token
    /// - `meta` 为思考元数据 (加密思考/token 统计), 仅 "开始时就已知" 时给
    void beginStream(
        agentxx::agent::ViewMessage::Role                            role,
        const std::optional<agentxx::agent::ViewMessage::ThinkData>& meta = std::nullopt
    );

    /// 往当前段追加文本 (无打开段时忽略)
    void appendStreamText(std::string_view text, bool thinking);

    /// 合并当前段的思考元数据 (无打开段时忽略)
    void mergeStreamThink(const agentxx::agent::ViewMessage::ThinkData& data);

    /// 下发生成阶段 (占位提示): 同时维护 genStatusActive_ (生成是否仍在进行)
    /// - [phase] 为 Done 时清除占位提示, 其余阶段展示占位提示
    /// - [toolName] 仅 ToolCall 阶段使用 (已解析出的工具名, 可为空)
    void emitGenStatus(agentxx::agent::WireDelta::GenPhase phase, std::string_view toolName = {});

    /// 把一个已定稿的段写成历史行并广播 InsertMessage
    /// - `row` 的 id 必须是直播槽预留的 id (定稿路径复用)
    /// - `return` 写入数据库后的消息 id
    std::string commitStreamRow(agentxx::agent::ViewMessage row, bool usedStreamingSlot);

    /// 估算 UTF-8 字符串对应的 token 数
    /// - 优先使用 EventBus 上注册的 TokenCount 服务 (由 SummarizationMiddleware 提供,
    ///   上下文压缩/上下文统计共用同一套规则)
    /// - 无注册时 (如测试/裸 EventBridge) 回退内置估算:
    ///   ascii ≈ 4 字符/token, 非 ascii ≈ 1.1 字符/token
    double countTokens(std::string_view text);

    /// 每 [tpsPushIntervalSec_] 秒推送一次最近窗口内的平均生成速度 (token/s) 到对端
    /// - 速度先写进会话统计 ([agentxx::agent::ContextStats::tps]), 再随上下文统计下发:
    ///   其它推送点也读这份值, 所以界面在两次推送之间不会掉回 0
    /// - 窗口内没有新 token 时保留上一次的速度 (模型停顿不让显示闪烁);
    ///   流结束时由 [settleCurrentStream] 清零
    /// - 无对端 (headless) 或无会话统计时静默跳过
    void pushTpsIfDue();

    /// 结算当前进行中的 ModelCall 流: 将流耗时累加到轮级统计, 并重置流级计数
    /// - 在节点结束 (handleNodeEnd) / 出错 (handleError) 时调用, 保证每个流
    ///   的耗时恰好结算一次
    /// - 同时把 [agentxx::agent::ContextStats::tps] 清零 (模型调用流已结束)
    /// - `return`: 清零前确实有速度 (调用方据此补推一次统计, 让界面不再显示旧值)
    bool settleCurrentStream();

    /// 发布总线事件: LLM_TOKEN -> EventModelToken (无订阅者时跳过, 避免无效协程创建)
    void publishModelToken(const std::string& token, std::string_view kind);
    /// 发布总线事件: ERROR -> EventError (无订阅者时跳过)
    void publishError(std::string message, std::string where);

    std::string                                  agentName_;
    std::string                                  sessionId_;
    std::weak_ptr<agentxx::agent::AgentContext>  ctx_;
    std::shared_ptr<agentxx::agent::Session>     session_;
    std::shared_ptr<agentxx::agent::AgentIOBase> io_;
    neograph::graph::GraphStreamCallback         origCb_;

    /// 最近一次 LLM 流式 chunk 类型 (用于 think 流段切换检测)
    int lastChatChunkType_ = neograph::ChatStreamChunk::TYPE_UNKNOWN;
    /// 是否已下发"生成进行中"的占位提示 (GenStatus::Waiting/ToolCall):
    /// 节点结束/出错时据此补发 GenStatus::Done 清除 client 侧占位提示
    bool genStatusActive_ = false;
    /// 当前节点开始计时 (NODE_START 重置)
    std::chrono::system_clock::time_point nodeStartTime_{};
    int64_t                               nodeStartTimeMs_ = 0;

    /// 当前打开的流式段 (直播槽): 角色/预留 id/段起点
    OpenStreamKind openKind_    = OpenStreamKind::None;
    std::string    openId_;     ///< = Session::streamingView->id
    int64_t        openStartMs_ = 0;

    /// 本步骤内已定稿的流式段行 (NODE_START 清空); 定稿对账用它判断
    /// "该角色在这一步里有几段"
    std::vector<StepRow> stepRows_;

    /// toolCallId → 工具行的 msgId 映射 (加速 tool 结果写回定位)
    /// - assistant(tool_calls) 消息登记, tool 结果按 id 找行, 避免每结果
    ///   从历史末尾线性回扫 O(n²); 未命中时回扫补充 (如历史来自更早轮次)
    /// - 记 id 而不是下标: 展示历史窗口会淘汰旧行, 下标会整体前移
    std::unordered_map<std::string, std::string> toolCallMsgIds_;

    /// tps (token/s) 统计: 从每次 ModelCall 流式开始 (节点开始后首个 token) 计时,
    /// 累计估算 token 数, 每 [tpsPushIntervalSec_] 秒推送一次到对端 (WireContextStats.tps)
    /// - 推送方式为"最近一个窗口 (推送间隔) 内的平均生成速度":
    ///   窗口内 token 增量 / 窗口时长, 而非自流开始以来的累计平均
    ///   (长时间流的速度波动不会被早期数据平滑掉, 反映当前实际生成速度)
    /// - 新流开始判定: handleLLMToken 进入时 lastChatChunkType_ == TYPE_UNKNOWN
    ///   (handleNodeStart/handleNodeEnd/handleError 都会重置该标记)
    /// - 仅在 io 线程访问, 无需同步
    std::chrono::steady_clock::time_point tpsStartTime_{};
    double                                tpsTokenCount_ = 0.0; ///< 当前流累计估算 token 数
    std::string                           tpsPendingText_{};    ///< 批量估算待折算文本
    double                                tpsLastPushSec_ = 0.0; ///< 上次推送时的累计秒数
    double tpsLastPushToken_   = 0.0; ///< 上次推送时的累计 token 数
    /// 推送间隔 (秒): 1 秒使界面在刚开始流式时 (1 秒后) 就能显示生成速度,
    /// 而不是等整段生成结束或更长的固定周期; 窗口=该间隔, 速度反映最近 1 秒
    double tpsPushIntervalSec_ = 1.0;

    /// 轮级 tps (token/s) 统计: 一轮会话内所有 ModelCall 的累计估算 token 与
    /// 累计流式耗时 (仅计 LLM 流式期间, 不含 tool 执行等间隔)
    /// - handleTurnStart 重置; 每个流结束 (settleCurrentStream) 累加;
    ///   takeTurnTps 取平均值并重置
    double turnTpsTokenCount_  = 0.0; ///< 本轮累计估算 token 数
    double turnTpsDurationSec_ = 0.0; ///< 本轮累计流式耗时 (秒)
};

} // namespace events
} // namespace agentxx
