#pragma once

#include "agentxx/agent/io_thread_bound.h"
#include "agentxx/agent/persist_throttle.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <functional>
#include <neograph/types.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace agent {

/// 会话的 LLM 上下文 (会话为唯一权威; 仅 io 线程)
///
/// 持有哪些状态:
/// - typed 消息列表 (messages) 与每条消息的 id (插件接口表按 id 定位要更新的消息);
/// - Json / Json 文本镜像 (惰性生成并缓存, 下一次变更前有效);
/// - 写入磁盘的节流: 首次触发立即保存, 距上次保存不足一个窗口的后续触发合并,
///   等下一次触发或轮末 [save]。
///
/// 所有变更经 append / replace / truncate 等入口, 保证 messagesVersion 单调递增
/// (中断/异常快照与回滚依赖该版本号)。
class LlmContext : public IoThreadBound {
public:
    LlmContext() = default;

    /// 注入上下文写入磁盘的回调 (空 = 不持久化)
    void setSaveHook(std::function<void(std::string_view)> onSave) {
        onSave_ = std::move(onSave);
    }

    /// 是否绑定了写入磁盘的回调
    bool hasSaveHook() const noexcept {
        return static_cast<bool>(onSave_);
    }

    /// 读取当前 LLM 上下文 (typed 权威)
    /// - 只读借用: 仅在本次调用/direct 语句内使用, 不得跨 co_await 持有
    ///   (期间可能有 append/replace 使引用失效)
    const std::vector<neograph::ChatMessage>& messages() const {
        assertIoThread();
        return messages_;
    }

    /// 上下文版本号 (每次变更 +1, 单调递增)
    /// - 供中断/异常路径记录 O(1) 快照 (版本 + 条数), 回滚时按条数截断
    uint64_t messagesVersion() const noexcept {
        assertIoThread();
        return messagesVersion_;
    }

    /// 上下文条数
    /// - **可在任意线程读**: 插件接口表的会话查询 (agentxx.agent.session 的
    ///   count_llm_messages) 与诊断导出会在非 io 线程调用; 并发写入期间读到的是近似值
    ///   (可能比实际少一两条), 只用于展示/估算, 不要据此做写入决策
    size_t messagesCount() const noexcept {
        return messages_.size();
    }

    /// 单条上下文消息的 id (与 messages() 同下标)
    /// - 插件接口表按它定位要更新的消息 (`update_llm_messages`); 会话内唯一,
    ///   消息还在原位置时不变
    /// - 只在进程内稳定: 不写入数据库, 重启/重新加载后按加载顺序重新分配
    /// - 仅 io 线程调用
    const std::string& messageIdAt(size_t index) const;

    // -------------------------------------------------------------------
    // 写入 (仅 io 线程)
    // -------------------------------------------------------------------

    /// 追加消息到上下文末尾 (assistant 回复 / tool 结果 / 补充提示)
    /// - persistThrottled=true 时请求一次节流写入磁盘 (进程中途被杀最多丢一个窗口)
    void append(std::vector<neograph::ChatMessage> msgs, bool persistThrottled = true);

    /// 整体替换上下文 (压缩回写 / 会话播种 / 恢复)
    void replace(std::vector<neograph::ChatMessage> msgs, bool persistThrottled = true);

    /// 设置/替换首条 system 消息 (每轮重建系统提示词的快路径)
    /// - 首条已是 system: 就地改内容 (不搬整个上下文); 否则插到开头
    /// - 内容未变化时什么都不做 (版本号不递增, 写入磁盘缓存不失效)
    /// - 只在 io 线程调用 (与其它上下文写入接口一致)
    ///
    /// - `args`:
    ///     - [msg] 新的 system 消息 (role 应为 "system"; 其余字段保留旧的/new 的均可)
    ///     - [persistThrottled] 是否请求一次节流写入磁盘 (系统提示词属派生内容, 通常 false)
    void setSystem(neograph::ChatMessage msg, bool persistThrottled = false);

    /// 用 Json 形态整体替换上下文 (sqlite 加载 / Wire 边界形态)
    void replaceFromJson(const utilxx_base::Json& msgs);

    /// 截断上下文到 [count] 条 (快照回滚用; count >= 当前条数时不变更)
    void truncate(size_t count, bool persistThrottled = true);

    // -------------------------------------------------------------------
    // 边界形态
    // -------------------------------------------------------------------

    /// 取 Json 形态的上下文 (惰性生成并缓存)
    /// - 供 WireGetContext / 子代理播种 / 插件查询等边界形态使用;
    ///   返回引用在下一次上下文变更前有效
    const utilxx_base::Json& json() const;

    /// 取上下文 JSON 数组的**文本**形态 (惰性生成并缓存)
    ///
    /// - 与 `json().dump()` 逐字节一致 (逐条消息 `to_json` 后单独 dump,
    ///   与整段 dump 的输出相同), 但**不构造整段数组 DOM**
    /// - 写入磁盘路径专用: 长会话下每轮都要把整段上下文写库, 走 DOM 形态会在每轮同时
    ///   留下"整段 DOM + 整段文本"两份与上下文等大的临时内存, 并把整段 DOM 长期缓存;
    ///   文本形态只保留一份文本
    /// - 返回引用在下一次上下文变更前有效
    const std::string& jsonText() const;

    /// 取上下文 JSON 数组文本, 每条消息附带 `id` 字段 (插件接口表 `get_llm_messages`)
    /// - 内容与 [jsonText] 相同, 只是每条多一个 `id` (= [messageIdAt])
    /// - 不缓存: 只有插件查询走这条路径, 频次远低于写入磁盘
    std::string jsonWithIds() const;

    // -------------------------------------------------------------------
    // 按 id 写入 (插件接口表)
    // -------------------------------------------------------------------

    /// 追加上下文消息并返回分配的 id (插件接口表 `append_llm_messages`)
    /// - 写入磁盘节流与 [append] 一致
    /// - `return` 与入参同序的 id
    std::vector<std::string> appendWithIds(std::vector<neograph::ChatMessage> msgs);

    /// 整体替换上下文并返回分配的 id (插件接口表 `set_llm_messages`)
    /// - 语义与 [replace] 一致, 所有消息重新分配 id
    std::vector<std::string> replaceWithIds(std::vector<neograph::ChatMessage> msgs);

    /// 按 id 更新上下文消息的结果 (插件接口表 `update_llm_messages`)
    struct MessageUpdateResult {
        size_t                   updated = 0; ///< 命中的条数
        std::vector<std::string> missing;     ///< 找不到的 id (顺序与输入一致)
    };

    /// 按 id 逐条替换上下文消息 (插件接口表 `update_llm_messages`)
    /// - 找不到的 id 不算失败, 记在 `missing` 里: 插件可能持有压缩前的旧 id
    /// - 有命中时递增上下文版本号并按既有节流写入磁盘
    MessageUpdateResult
        updateByIds(std::vector<std::pair<std::string, neograph::ChatMessage>> updates);

    // -------------------------------------------------------------------
    // 持久化 (仅 io 线程)
    // -------------------------------------------------------------------

    /// 保存当前上下文 (轮末权威保存; 未绑定回调时为 no-op)
    void save();

    /// 追加一批 Json 形态的已结算消息 (边界形态入口; 等价于 append + 节流写入磁盘)
    void appendSettledJson(const utilxx_base::Json& settledMsgs);

    /// 请求节流保存当前上下文 (首次触发立即写入磁盘, 窗口内合并)
    /// - 由消息写入方 (节点/中间件) 经 EventBridge 触发: 进程在轮次中途被杀/崩溃
    ///   时, 已结算的上下文最多丢失一个节流窗口 (kPersistThrottleMs) 而非整轮
    void requestSaveThrottled();

    /// 上下文是否为空 (空会话不写盘的判定)
    bool empty() const noexcept {
        return messages_.empty();
    }

private:
    /// 分配一个新的上下文消息 id
    std::string nextMessageId();

    /// 标记上下文已变更: 版本号递增 + Json 镜像失效
    void markChanged();

    /// 上下文消息 (typed 权威存储)
    std::vector<neograph::ChatMessage> messages_;

    /// 上下文消息 id (与 messages_ 一一对应, 插件接口表按它定位更新)
    /// - 只能在维护 messages_ 的同一处改 (append/replace/truncate/setSystem)
    std::vector<std::string> messageIds_;

    /// 写入磁盘回调 (空 = 不持久化)
    std::function<void(std::string_view)> onSave_;

    /// 上下文 Json 镜像 (惰性生成: 仅边界形态需要时构造, 避免每次写入都深拷贝)
    mutable utilxx_base::Json llmMessagesJsonCache_ = utilxx_base::Json::array();
    /// 上下文 Json 数组文本镜像 (惰性生成; 写入磁盘路径专用, 与上者内容一致但更省内存)
    mutable std::string llmMessagesJsonTextCache_;

    /// 上下文消息 id 计数器 (`llm_000001` 递增; 不写入数据库)
    uint64_t llmMsgIdCounter_ = 0;

    /// 上下文版本号 (每次变更 +1)
    uint64_t messagesVersion_ = 0;

    /// 节流写盘状态 (首次/超窗口立即保存, 窗口内合并)
    ThrottledPersist persist_;

    mutable bool llmMessagesJsonDirty_     = true;
    /// 文本镜像的脏标记 (与 Json 镜像独立维护: 两条路径各自惰性生成)
    mutable bool llmMessagesJsonTextDirty_ = true;
};

} // namespace agent
} // namespace agentxx
