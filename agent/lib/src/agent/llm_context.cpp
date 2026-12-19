#include "agentxx/agent/llm_context.h"

#include "agentxx/agent/persist_throttle.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <neograph/json.h>

namespace agentxx {
namespace agent {

namespace {

/// Json 边界形态 -> typed 上下文 (逐条 ChatMessage JSON 反序列化)
std::vector<neograph::ChatMessage> messagesFromJson(const utilxx_base::Json& msgs) {
    std::vector<neograph::ChatMessage> typed;
    if (!msgs.is_array()) {
        return typed;
    }
    typed.reserve(msgs.size());
    for (const auto& item : msgs) {
        neograph::ChatMessage msg;
        auto                  neoItem = agentxx::util::toNeographJson(item);
        neograph::from_json(neoItem, msg);
        typed.push_back(std::move(msg));
    }
    return typed;
}

} // namespace

std::string LlmContext::nextMessageId() {
    return fmt::format("llm_{:06d}", ++llmMsgIdCounter_);
}

void LlmContext::markChanged() {
    ++messagesVersion_;
    llmMessagesJsonDirty_     = true;
    llmMessagesJsonTextDirty_ = true;
}

const std::string& LlmContext::messageIdAt(size_t index) const {
    static const std::string kEmpty;
    if (index >= messageIds_.size()) {
        return kEmpty;
    }
    return messageIds_[index];
}

void LlmContext::append(std::vector<neograph::ChatMessage> msgs, bool persistThrottled) {
    assertIoThread();
    if (msgs.empty()) {
        return;
    }
    // id 与消息同寿命: 先给新消息分配 id 再搬进上下文 (两段长度恒等)
    messageIds_.reserve(messageIds_.size() + msgs.size());
    for (size_t i = 0; i < msgs.size(); ++i) {
        messageIds_.push_back(nextMessageId());
    }
    messages_.insert(
        messages_.end(),
        std::make_move_iterator(msgs.begin()),
        std::make_move_iterator(msgs.end())
    );
    markChanged();
    if (persistThrottled) {
        requestSaveThrottled();
    }
}

void LlmContext::replace(std::vector<neograph::ChatMessage> msgs, bool persistThrottled) {
    assertIoThread();
    messages_ = std::move(msgs);
    // 整段替换后按新布局重新分配 id (老 id 指向的内容已不存在)
    messageIds_.clear();
    messageIds_.reserve(messages_.size());
    for (size_t i = 0; i < messages_.size(); ++i) {
        messageIds_.push_back(nextMessageId());
    }
    markChanged();
    if (persistThrottled) {
        requestSaveThrottled();
    }
}

void LlmContext::replaceFromJson(const utilxx_base::Json& msgs) {
    assertIoThread();
    replace(messagesFromJson(msgs), false);
}

void LlmContext::appendSettledJson(const utilxx_base::Json& settledMsgs) {
    assertIoThread();
    append(messagesFromJson(settledMsgs));
}

void LlmContext::setSystem(neograph::ChatMessage msg, bool persistThrottled) {
    assertIoThread();
    if (!messages_.empty() && messages_.front().role == "system") {
        // 内容相同 (每轮重建的系统提示词大多数时候不变) 就不动版本号,
        // 避免无谓的缓存失效与写入磁盘
        if (messages_.front().content == msg.content) {
            return;
        }
        messages_.front() = std::move(msg);
        // 就地改内容: id 跟着这一行不变 (插件持有的 id 仍然有效)
    } else {
        messages_.insert(messages_.begin(), std::move(msg));
        messageIds_.insert(messageIds_.begin(), nextMessageId());
    }
    markChanged();
    if (persistThrottled) {
        requestSaveThrottled();
    }
}

void LlmContext::truncate(size_t count, bool persistThrottled) {
    assertIoThread();
    if (count >= messages_.size()) {
        return;
    }
    messages_.resize(count);
    if (messageIds_.size() > count) {
        messageIds_.resize(count);
    }
    markChanged();
    if (persistThrottled) {
        requestSaveThrottled();
    }
}

std::vector<std::string> LlmContext::appendWithIds(std::vector<neograph::ChatMessage> msgs) {
    assertIoThread();
    std::vector<std::string> ids;
    if (msgs.empty()) {
        return ids;
    }
    ids.reserve(msgs.size());
    for (size_t i = 0; i < msgs.size(); ++i) {
        ids.push_back(nextMessageId());
    }
    messageIds_.insert(messageIds_.end(), ids.begin(), ids.end());
    messages_.insert(
        messages_.end(),
        std::make_move_iterator(msgs.begin()),
        std::make_move_iterator(msgs.end())
    );
    markChanged();
    requestSaveThrottled();
    return ids;
}

std::vector<std::string> LlmContext::replaceWithIds(std::vector<neograph::ChatMessage> msgs) {
    assertIoThread();
    messages_ = std::move(msgs);
    messageIds_.clear();
    messageIds_.reserve(messages_.size());
    for (size_t i = 0; i < messages_.size(); ++i) {
        messageIds_.push_back(nextMessageId());
    }
    markChanged();
    requestSaveThrottled();
    return messageIds_;
}

LlmContext::MessageUpdateResult LlmContext::updateByIds(
    std::vector<std::pair<std::string, neograph::ChatMessage>> updates
) {
    assertIoThread();
    MessageUpdateResult result;
    if (updates.empty()) {
        return result;
    }
    for (auto& [id, message] : updates) {
        if (id.empty()) {
            result.missing.emplace_back();
            continue;
        }
        const auto it = std::find(messageIds_.begin(), messageIds_.end(), id);
        if (it == messageIds_.end()) {
            result.missing.push_back(id);
            continue;
        }
        const auto index = static_cast<size_t>(std::distance(messageIds_.begin(), it));
        messages_[index] = std::move(message);
        // id 跟着这一行不变 (同一条消息换了内容, 插件可以再按同一个 id 改回来)
        ++result.updated;
    }
    if (result.updated > 0) {
        markChanged();
        requestSaveThrottled();
    }
    return result;
}

const utilxx_base::Json& LlmContext::json() const {
    assertIoThread();
    if (llmMessagesJsonDirty_) {
        // 逐条转图边界 JSON 再转业务 JSON: 复用 neograph 的 ChatMessage 序列化,
        // 保证与写入数据库/传输的历史形态完全一致
        neograph::json arr = neograph::json::array();
        for (const auto& m : messages_) {
            neograph::json one;
            neograph::to_json(one, m);
            arr.push_back(std::move(one));
        }
        llmMessagesJsonCache_ = agentxx::util::fromNeographJson(arr);
        llmMessagesJsonDirty_ = false;
    }
    return llmMessagesJsonCache_;
}

const std::string& LlmContext::jsonText() const {
    assertIoThread();
    if (llmMessagesJsonTextDirty_) {
        // 逐条消息序列化后单独 dump 再拼成数组: 与"先构造整段数组 DOM 再 dump"
        // 的输出逐字节一致 (JSON 数组就是 `[` + 元素以 `,` 连接 + `]`),
        // 但不需要在内存里同时持有整段数组 DOM
        std::string& out = llmMessagesJsonTextCache_;
        out.clear();
        if (messages_.empty()) {
            out = "[]";
        } else {
            out.push_back('[');
            for (size_t i = 0; i < messages_.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                // 每条消息一个临时 json: 只保留单条消息的转换结果, 不构造整段数组
                neograph::json one;
                neograph::to_json(one, messages_[i]);
                out += agentxx::util::fromNeographJson(one).dump();
            }
            out.push_back(']');
        }
        llmMessagesJsonTextDirty_ = false;
    }
    return llmMessagesJsonTextCache_;
}

std::string LlmContext::jsonWithIds() const {
    assertIoThread();
    std::string out;
    if (messages_.empty()) {
        return "[]";
    }
    out.push_back('[');
    for (size_t i = 0; i < messages_.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        neograph::json one;
        neograph::to_json(one, messages_[i]);
        auto j = agentxx::util::fromNeographJson(one);
        if (!j.is_object()) {
            j = utilxx_base::Json::object();
        }
        j["id"] = messageIdAt(i);
        out += j.dump();
    }
    out.push_back(']');
    return out;
}

void LlmContext::save() {
    assertIoThread();
    if (onSave_) {
        onSave_(jsonText());
        // 记录写入磁盘时刻供节流判定 (轮末权威保存同样刷新窗口)
        llmLastSaveMs_ = persistClockMs();
    }
}

void LlmContext::requestSaveThrottled() {
    assertIoThread();
    if (!onSave_) {
        return;
    }
    const auto nowMs = persistClockMs();
    if (llmLastSaveMs_ == 0 || nowMs - llmLastSaveMs_ >= kPersistThrottleMs) {
        // 首次触发 / 距上次写入磁盘已超窗口: 立即保存
        save();
    }
    // 窗口内: 仅更新内存 (llm 内容本身在 messages_ 中, 无需单独排队),
    // 待下次结算触发或轮末 save() 统一写入磁盘
}

} // namespace agent
} // namespace agentxx
