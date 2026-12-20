/// 插件挂载: 会话消息与共享存储的读写实现 (agentxx.agent.session 的数据来源)
///
/// 展示历史 / LLM 上下文的 get/count/set/append/update 与 share store 的读写在主程序
/// IO 线程执行, 入参 JSON 先拷成自有字符串; 失败抛 TableOpError 由 vtable 层按 FAILED 交回。
#include "agentxx/plugin/plugin_mount.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/plugin/plugin_framework.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/store/value_store.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <string>
#include <utility>
#include <vector>

namespace agentxx {
namespace plugin {

namespace {

/// 解析入参消息数组 (JSON 数组文本); 非法时抛 [TableOpError]
utilxx_base::Json parseMessageArray(std::string_view messages_json, std::string_view label) {
    utilxx_base::Json arr;
    try {
        arr = utilxx_base::Json::parse(messages_json);
    } catch (const std::exception& e) {
        throw TableOpError(
            fmt::format("{}: messages_json is not valid JSON: {}", label, e.what())
        );
    }
    if (!arr.is_array()) {
        throw TableOpError(fmt::format("{}: messages_json must be a JSON array", label));
    }
    return arr;
}

/// 展示历史消息数组 → ViewMessage 列表
std::vector<agentxx::agent::ViewMessage>
    parseViewMessagesJson(std::string_view messages_json, std::string_view label) {
    const auto                               arr = parseMessageArray(messages_json, label);
    std::vector<agentxx::agent::ViewMessage> out;
    out.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_object()) {
            throw TableOpError(fmt::format("{}: every message must be a JSON object", label));
        }
        out.push_back(agentxx::agent::ViewMessage::fromJson(item));
    }
    return out;
}

/// LLM 上下文消息数组 → `(id, ChatMessage)` 列表
/// - 元素里的 `id` 是读时附加的定位字段, 转成 ChatMessage 时被忽略
std::vector<std::pair<std::string, neograph::ChatMessage>>
    parseLlmMessagesJson(std::string_view messages_json, std::string_view label) {
    const auto arr = parseMessageArray(messages_json, label);
    std::vector<std::pair<std::string, neograph::ChatMessage>> out;
    out.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_object()) {
            throw TableOpError(fmt::format("{}: every message must be a JSON object", label));
        }
        neograph::json         one = agentxx::util::toNeographJson(item);
        neograph::ChatMessage  msg;
        neograph::from_json(one, msg);
        out.emplace_back(item.value("id", std::string{}), std::move(msg));
    }
    return out;
}

/// id 列表 → JSON 数组文本
std::string idArrayJson(const std::vector<std::string>& ids) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& id : ids) {
        arr.push_back(id);
    }
    return arr.dump();
}

/// 更新结果 → `{"updated":N,"missing":[...]}`
std::string updateResultJson(size_t updated, const std::vector<std::string>& missing) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& id : missing) {
        arr.push_back(id);
    }
    utilxx_base::Json j = utilxx_base::Json::object();
    j["updated"]        = static_cast<int64_t>(updated);
    j["missing"]        = std::move(arr);
    return j.dump();
}
} // namespace

PluginxxString PluginMount::getShareStore(
    PluginInstance*    inst,
    PluginxxStringView session_id,
    std::string_view   ns,
    int64_t            id
) {
    if (!inst || id < 0) {
        return PluginxxString{nullptr, 0};
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->store) {
        return PluginxxString{nullptr, 0};
    }
    std::string sid = svToStr(session_id);
    // 空的 ns 按 tool 命名空间处理 (与旧接口兼容)
    const auto nsValue = ns.empty() ? agentxx::store::StoreNamespace::Tool
                                    : agentxx::store::parseNamespace(ns).value_or(
                                          agentxx::store::StoreNamespace::Tool
                                      );
    auto val = ctx->store->get(sid, nsValue, static_cast<size_t>(id));
    if (!val.has_value()) {
        return PluginxxString{nullptr, 0};
    }
    return agentxx::plugin::hostMemoryCreateString(*val);
}

int64_t PluginMount::addShareStore(
    PluginInstance*    inst,
    PluginxxStringView session_id,
    std::string_view   ns,
    PluginxxStringView content
) {
    if (!inst || agentxx::plugin::PluginStringView::empty(&session_id)) {
        return -1;
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->store) {
        return -1;
    }
    std::string sid  = svToStr(session_id);
    std::string text = svToStr(content);
    auto        nsValue = ns.empty() ? agentxx::store::StoreNamespace::Tool
                                     : agentxx::store::parseNamespace(ns).value_or(
                                           agentxx::store::StoreNamespace::Tool
                                       );
    return static_cast<int64_t>(ctx->store->put(sid, nsValue, text));
}

std::shared_ptr<agentxx::agent::Session> PluginMount::findSession(std::string_view session_id) {
    if (session_id.empty()) {
        return nullptr;
    }
    auto ctx = agent_.lock();
    if (!ctx || !ctx->sessions) {
        return nullptr;
    }
    // 只认已加载的会话: 插件拿着不存在的 id 时要拿到错误, 不能额外建一个空会话
    return ctx->sessions->get(session_id);
}

PluginxxString PluginMount::getViewMessages(PluginxxStringView session_id) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("get_view_messages: session '{}' not found", sid));
    }
    const uint64_t     total = static_cast<uint64_t>(session->viewMessageCount());
    utilxx_base::Json arr   = utilxx_base::Json::array();
    if (total > 0) {
        // 内存里只有尾部窗口, 更早的历史回库读 (与端点做完整同步走同一入口)
        std::vector<agentxx::agent::ViewMessage> rows;
        if (!session->collectViewRange(0, total, rows)) {
            throw TableOpError(fmt::format(
                "get_view_messages: history of session '{}' is incomplete (store unavailable)",
                sid
            ));
        }
        for (const auto& row : rows) {
            arr.push_back(row.toJson());
        }
    }
    return agentxx::plugin::hostMemoryCreateString(arr.dump());
}

int64_t PluginMount::countViewMessages(PluginxxStringView session_id) {
    auto session = findSession(svToStr(session_id));
    if (!session) {
        return -1;
    }
    return static_cast<int64_t>(session->viewMessageCount());
}

std::string
    PluginMount::setViewMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("set_view_messages: session '{}' not found", sid));
    }
    if (session->viewHistory().streamingView.has_value()) {
        throw TableOpError(
            "set_view_messages: a streaming segment is still open, retry when the turn finishes"
        );
    }
    auto msgs = parseViewMessagesJson(messages_json, "set_view_messages");
    // 视觉为空的消息不写 (与主程序写入侧同一判据), 否则消息列表里会多出空白行
    std::vector<agentxx::agent::ViewMessage> kept;
    kept.reserve(msgs.size());
    for (auto& msg : msgs) {
        if (!msg.hasVisibleContent()) {
            XX_LOGD("set_view_messages: drop a visually blank message (role={})", int(msg.role));
            continue;
        }
        kept.push_back(std::move(msg));
    }
    auto ids = session->replaceViewMessages(std::move(kept));
    // 旧行与 id 全换, 客户端只能整体重建
    if (session->io) {
        session->io->onViewMessagesReplaced();
    }
    return idArrayJson(ids);
}

std::string
    PluginMount::appendViewMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("append_view_messages: session '{}' not found", sid));
    }
    auto                     msgs = parseViewMessagesJson(messages_json, "append_view_messages");
    std::vector<std::string> ids;
    ids.reserve(msgs.size());
    for (auto& msg : msgs) {
        if (!msg.hasVisibleContent()) {
            XX_LOGD("append_view_messages: drop a visually blank message (role={})", int(msg.role));
            continue;
        }
        // 发出去的副本要先带好 id (下面 move 进了会话)
        auto       out = msg;
        const auto id  = session->appendViewMessage(std::move(msg));
        out.id         = id;
        ids.push_back(id);
        if (session->io) {
            agentxx::agent::WireDelta delta;
            delta.type    = agentxx::agent::WireDelta::Type::InsertMessage;
            delta.message = std::make_shared<agentxx::agent::ViewMessage>(std::move(out));
            delta.seq     = session->nextDeltaSeq();
            session->io->sendToPeer(std::move(delta));
        }
    }
    return idArrayJson(ids);
}

std::string
    PluginMount::updateViewMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("update_view_messages: session '{}' not found", sid));
    }
    const auto arr = parseMessageArray(messages_json, "update_view_messages");
    size_t     updated = 0;
    std::vector<std::string> missing;
    missing.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_object()) {
            throw TableOpError("update_view_messages: every message must be a JSON object");
        }
        auto msg = agentxx::agent::ViewMessage::fromJson(item);
        if (msg.id.empty()) {
            throw TableOpError("update_view_messages: every message needs an `id`");
        }
        // 内存窗口外的行只在会话库里: 先问库是否还有这一行, 有就只改库
        const bool inWindow = session->viewMessageById(msg.id) != nullptr;
        bool       persisted = false;
        if (!inWindow) {
            auto ctx = agent_.lock();
            if (ctx && ctx->sessions && ctx->sessions->sessionStore) {
                persisted = ctx->sessions->sessionStore->viewMessageExists(sid, msg.id);
            }
        }
        if (!inWindow && !persisted) {
            missing.push_back(msg.id);
            continue;
        }
        auto out = msg;
        session->updateViewMessage(std::move(msg));
        ++updated;
        if (inWindow && session->io) {
            agentxx::agent::WireDelta delta;
            delta.type    = agentxx::agent::WireDelta::Type::UpdateMessage;
            delta.message = std::make_shared<agentxx::agent::ViewMessage>(std::move(out));
            delta.seq     = session->nextDeltaSeq();
            session->io->sendToPeer(std::move(delta));
        }
    }
    return updateResultJson(updated, missing);
}

PluginxxString PluginMount::getLlmMessages(PluginxxStringView session_id) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("get_llm_messages: session '{}' not found", sid));
    }
    // 每条消息附带 id (插件按 id 更新), 与写入磁盘形态一致, 只是多一个字段
    return agentxx::plugin::hostMemoryCreateString(session->llmMessagesJsonWithIds());
}

int64_t PluginMount::countLlmMessages(PluginxxStringView session_id) {
    auto session = findSession(svToStr(session_id));
    if (!session) {
        return -1;
    }
    return static_cast<int64_t>(session->messagesCount());
}

std::string
    PluginMount::setLlmMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("set_llm_messages: session '{}' not found", sid));
    }
    auto parsed = parseLlmMessagesJson(messages_json, "set_llm_messages");
    std::vector<neograph::ChatMessage> msgs;
    msgs.reserve(parsed.size());
    for (auto& [id, msg] : parsed) {
        (void)id; // 整体替换: 入参里的 id 一律忽略, 全部重新分配
        msgs.push_back(std::move(msg));
    }
    return idArrayJson(session->replaceMessagesWithIds(std::move(msgs)));
}

std::string
    PluginMount::appendLlmMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("append_llm_messages: session '{}' not found", sid));
    }
    auto parsed = parseLlmMessagesJson(messages_json, "append_llm_messages");
    std::vector<neograph::ChatMessage> msgs;
    msgs.reserve(parsed.size());
    for (auto& [id, msg] : parsed) {
        (void)id; // 追加的消息没有 id (由会话分配)
        msgs.push_back(std::move(msg));
    }
    return idArrayJson(session->appendMessagesWithIds(std::move(msgs)));
}

std::string
    PluginMount::updateLlmMessages(PluginxxStringView session_id, std::string_view messages_json) {
    const auto sid     = svToStr(session_id);
    auto       session = findSession(sid);
    if (!session) {
        throw TableOpError(fmt::format("update_llm_messages: session '{}' not found", sid));
    }
    auto parsed = parseLlmMessagesJson(messages_json, "update_llm_messages");
    for (const auto& [id, msg] : parsed) {
        (void)msg;
        if (id.empty()) {
            throw TableOpError("update_llm_messages: every message needs an `id`");
        }
    }
    auto result = session->updateMessagesByIds(std::move(parsed));
    return updateResultJson(result.updated, result.missing);
}

} // namespace plugin
} // namespace agentxx
