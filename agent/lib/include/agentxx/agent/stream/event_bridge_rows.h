#pragma once

#include "agentxx/agent/conversation_types.h"
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace agentxx {
namespace events {

/// 本步骤内已定稿的段行 (按定稿顺序)
/// - 正常情况下思考/正文各至多一条: 上游把思考与正文交替送出时 (思考 → 正文 →
///   思考 → 正文), 切回已出现过的角色会把文本并回这一条, 不新起一段
struct StepRow {
    agentxx::agent::ViewMessage::Role role = agentxx::agent::ViewMessage::Role::Assistant;
    /// 行的消息 id (展示历史窗口化后不再记下标: 淘汰会让下标失效)
    std::string msgId;
};

/// 一个步骤 (节点) 内定稿的段行表: 按角色查找与追加
/// - 步骤开始 (NODE_START) 时清空, 所以不记录跨步骤的行
class StepRowTable {
public:
    void clear() {
        rows_.clear();
    }

    void add(agentxx::agent::ViewMessage::Role role, std::string msgId) {
        rows_.push_back(StepRow{role, std::move(msgId)});
    }

    /// 该角色在本步骤最近定稿的一行; 还没出现时返回空
    const StepRow* findLast(agentxx::agent::ViewMessage::Role role) const {
        for (auto it = rows_.rbegin(); it != rows_.rend(); ++it) {
            if (it->role == role) {
                return &*it;
            }
        }
        return nullptr;
    }

    /// 按定稿顺序的全部行
    const std::vector<StepRow>& rows() const noexcept {
        return rows_;
    }

private:
    std::vector<StepRow> rows_;
};

/// toolCallId → 工具行 msgId 映射 (加速 tool 结果写回定位)
/// - assistant(tool_calls) 消息登记, tool 结果按 id 找行, 避免每结果
///   从历史末尾线性回扫 O(n²); 未命中时回扫补充 (如历史来自更早轮次)
/// - 记 id 而不是下标: 展示历史窗口会淘汰旧行, 下标会整体前移
class ToolRowMap {
public:
    void set(std::string_view toolCallId, const std::string& msgId) {
        if (!toolCallId.empty() && !msgId.empty()) {
            ids_[std::string{toolCallId}] = msgId;
        }
    }

    /// 已登记的工具行 msgId; 未登记返回空
    const std::string* find(std::string_view toolCallId) const {
        auto it = ids_.find(std::string{toolCallId});
        return it == ids_.end() ? nullptr : &it->second;
    }

private:
    std::unordered_map<std::string, std::string> ids_;
};

} // namespace events
} // namespace agentxx
