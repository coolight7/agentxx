#pragma once

#include "agentxx/agent/io/wire_protocol.h"
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace client {

/// 消息队列镜像 (从 TUI 抽出的可单测模型, 无 FTXUI/无 IO 依赖)
///
/// 背景: 服务端把排队输入 (busy 期间收到的用户输入/插件注入) 以
/// `WireMessageQueueUpdate` 整体下发, 客户端界面据此展示"待发送队列"; 输入受理
/// 应答 (`WireInputAck`) 则给出每条输入的投递结果。这两处的判定原先写在 TUI
/// 端点里, 混着渲染状态与线程代码, 无法单独测试。
///
/// 本模型只保存服务端下发的快照, 客户端不自己增删条目 (服务端是唯一权威,
/// 这样多个客户端看到的队列一致):
/// - **快照应用**: 用服务端下发的队列替换本地镜像;
/// - **队列状态**: idle/running/paused/draining 的镜像 (未知文本按 idle 处理);
/// - **应答记账**: 按 requestId 记录最近一次投递结果, 供界面"同一请求只提示一次"
///   (重复应答/迟到应答不会重复打扰用户), 记账表容量有上限。
class MessageQueueMirror {
public:

    /// 一条排队输入 (服务端 `MessageQueueItem` 的镜像; 附件元数据不含内容)
    struct Entry {
        std::string                                  id;
        std::string                                  text;
        std::string                                  model;
        std::vector<agentxx::agent::MediaAttachment> attachments;
        int64_t                                      createdAtMs = 0;
    };

    /// 投递结果 (与 `agentxx::agent::InputStatus` 同取值, 用文本保存以便原样转发)
    struct AckRecord {
        uint64_t    requestId = 0;
        std::string status; ///< started / queued / steered / rejected
        std::string reason; ///< 拒绝原因 (其余状态为空)
        std::string detail; ///< 人类可读补充说明
        std::string itemId; ///< 对应队列条目 (无则空)
    };

    /// 已记录的投递应答上限 (超过后按最旧淘汰, 记账只服务于"是否已提示")
    static constexpr size_t kAckHistoryLimit = 32;

    /// 应用服务端队列快照 (整体替换; 条目顺序以服务端为准)
    void applySnapshot(const std::vector<Entry>& items);
    /// 应用服务端队列快照 + 队列状态
    void applySnapshot(const std::vector<Entry>& items, std::string_view queueState);

    /// 清空 (切换会话时清掉上一个会话的镜像)
    void clear();

    /// 队列状态镜像 (未知/空文本视为 idle)
    const std::string& state() const noexcept {
        return state_;
    }

    bool idle() const noexcept {
        return state_ == "idle" || state_.empty();
    }

    bool paused() const noexcept {
        return state_ == "paused";
    }

    const std::vector<Entry>& entries() const noexcept {
        return entries_;
    }

    bool empty() const noexcept {
        return entries_.empty();
    }

    size_t size() const noexcept {
        return entries_.size();
    }

    /// 按 id 查找 (未命中返回 nullptr)
    const Entry* find(std::string_view id) const;

    /// 记录一条投递应答
    /// - `return` true = 本次是新应答 (调用方据此提示用户一次);
    ///   false = 同一 requestId 已记录过 (重复/迟到应答, 不再提示)
    bool noteInputAck(const AckRecord& ack);
    /// 最近的投递应答 (未命中返回 nullptr)
    const AckRecord* lastAck(uint64_t requestId) const;

    size_t ackCount() const noexcept {
        return acks_.size();
    }

private:

    std::vector<Entry>         entries_;
    std::string                state_ = "idle";
    std::deque<AckRecord>      acks_;
    std::map<uint64_t, size_t> ackIndex_; ///< requestId → acks_ 下标 (随淘汰重建)
};

} // namespace client
} // namespace agentxx
