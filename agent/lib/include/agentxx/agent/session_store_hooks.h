#pragma once

#include "agentxx/agent/conversation_types.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace agent {

class Session;
class SessionStore;

/// 会话持久化回调 (由 SessionsManager 创建 Session 时注入, 解耦 sqlite 依赖)
/// - 所有回调仅做"尽力而为"持久化, 内部已捕获异常并记录日志, 不中断主流程
struct SessionStoreHooks {
    /// 追加展示历史消息后调用 (msg 已含分配 id; msgIdCounter 为追加后计数,
    /// 供重启恢复时延续 id 分配; seq 为该消息的持久化序号, 见
    /// [ViewHistory::lastViewSeq], 供重连增量补拉)
    /// - `return` 是否写库成功（日志已提交）；展示增量只在提交成功后发出
    std::function<bool(const ViewMessage&, uint64_t msgIdCounter, uint64_t seq)>
        onAppendViewMessage;

    /// 更新一条已持久化历史消息后调用 (msg 已含分配 id; 如 tool 结果写回)
    /// - `return` 是否写库成功（日志已提交）
    std::function<bool(const ViewMessage&)> onUpdateViewMessage;

    /// 读取展示历史页 `[start, start + count)` (绝对下标区间)
    /// - 由会话在"请求的范围超出内存窗口"时调用 (窗口化后更早的页只能回库取)
    /// - 实现见 [SessionStore::loadViewMessagesPage]; 无会话库时为空 (不淘汰)
    std::function<std::vector<ViewMessage>(uint64_t start, uint32_t count)> onLoadViewPage;

    /// 保存 LLM 上下文消息 (每轮对话结束时调用)
    /// - 传入的是已序列化的 JSON 数组**文本**, 不是 DOM: 写入磁盘只需要文本,
    ///   会话侧直接给出文本可以少构造一份与上下文等大的 DOM
    std::function<void(std::string_view)> onSaveLlmMessages;

    /// 整段替换展示历史后调用 (插件接口表 `set_view_messages`)
    /// - 消息已含分配 id; `msgIdCounter` / `viewSeqCounter` 为替换后的计数,
    ///   与追加路径同意义 (供重启恢复延续 id 分配与增量补拉)
    /// - 实现应删掉会话库里的旧行再按传入顺序写回 (一次事务)
    std::function<
        void(const std::vector<ViewMessage>&, uint64_t msgIdCounter, uint64_t viewSeqCounter)>
        onRewriteViewMessages;

    /// 写一条会话库 meta 键值 (值为空时删掉该键; 无会话库时为空)
    std::function<bool(std::string_view key, std::string_view value)> onSaveMetaText;

    /// 读一条会话库 meta 键值 (不存在 / 无会话库时为空串)
    std::function<std::string(std::string_view key)> onLoadMetaText;
};

/// 按当前工具 schema 修正工具行里的参数文本 (更早的历史行是模型原文)
void normalizeToolViewArgsIn(
    const std::function<std::string(std::string_view, std::string_view)>& normalizer,
    std::vector<ViewMessage>&                                            rows
);

/// 用会话库构造一组持久化回调 (所有写入都转给 [SessionStore])
SessionStoreHooks makeSessionStoreHooks(
    const std::shared_ptr<SessionStore>& store,
    std::string                          sessionId,
    const std::shared_ptr<Session>&      session,
    std::function<std::string(std::string_view, std::string_view)> toolArgsNormalizer
);

/// 用受检会话模块包住一次日志写入：准备一条追加 → 写库 → 提交或归还
/// - 流式定稿已经占好一条（`stream_finalize` 留下的 `pendingCount = 1`）时这次写入直接提交它
/// - session 为空时直接写库（不跟踪）；判定码不是 Ok 只记日志，不改变写库本身
bool writeSessionJournalEvent(
    const std::shared_ptr<Session>& session,
    const std::function<bool()>&    write
);

/// 把受检会话模块的写入代次记到会话库 meta（只增不减；无会话库时为空操作）
void syncSessionWriterEpoch(
    const std::shared_ptr<SessionStore>& store,
    std::string_view                     sessionId,
    const Session&                       session
);

} // namespace agent
} // namespace agentxx
