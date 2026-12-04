#include "agentxx/store/value_store.h"

#include "agentxx/agent/session_store.h"

namespace agentxx {
namespace store {

namespace {

/// 淘汰最旧的条目, 直到进程内副本回到字节上限以内 (调用方持 [MemoryStore::mutex])
void trimMemoryLocked(MemoryStore& memory) {
    while (memory.bytes > kMemoryStoreMaxBytes && !memory.order.empty()) {
        const auto oldest = memory.order.begin();
        const auto [key, id] = oldest->second;
        auto namespaceIt     = memory.namespaces.find(key);
        if (namespaceIt != memory.namespaces.end()) {
            auto itemIt = namespaceIt->second.items.find(id);
            if (itemIt != namespaceIt->second.items.end()) {
                memory.bytes -= itemIt->second.value.size();
                namespaceIt->second.items.erase(itemIt);
            }
        }
        memory.order.erase(oldest);
    }
}

} // namespace

ValueStore::ValueStore(
    std::shared_ptr<agentxx::agent::SessionStore> sessionStore,
    std::string                                   pinnedSessionId
) :
    sessionStore_(std::move(sessionStore)),
    memory_(std::make_shared<MemoryStore>()),
    pinnedSessionId_(std::move(pinnedSessionId)) {}

std::string_view ValueStore::sessionOf(std::string_view sessionId) const {
    if (!pinnedSessionId_.empty()) {
        return std::string_view{pinnedSessionId_};
    }
    return sessionId;
}

std::string ValueStore::memoryKey(std::string_view sessionId, StoreNamespace ns) {
    std::string key{sessionId};
    key += '/';
    key += toText(ns);
    return key;
}

std::optional<std::string>
    ValueStore::get(std::string_view sessionId, StoreNamespace ns, size_t id) {
    if (0 == id) {
        return std::nullopt;
    }
    const auto sid = sessionOf(sessionId);
    if (sid.empty()) {
        return std::nullopt;
    }
    if (sessionStore_) {
        return sessionStore_->getShareStoreItem(sid, toText(ns), id);
    }
    // 没有会话库: 用进程内副本 (只保证本进程可见)
    std::lock_guard<std::mutex> lock(memory_->mutex);
    auto                        namespaceIt = memory_->namespaces.find(memoryKey(sid, ns));
    if (namespaceIt == memory_->namespaces.end()) {
        return std::nullopt;
    }
    auto itemIt = namespaceIt->second.items.find(id);
    if (itemIt == namespaceIt->second.items.end()) {
        return std::nullopt;
    }
    return itemIt->second.value;
}

size_t ValueStore::put(std::string_view sessionId, StoreNamespace ns, std::string_view value) {
    const auto sid = sessionOf(sessionId);
    if (sid.empty()) {
        return 0;
    }
    if (sessionStore_) {
        return sessionStore_->addShareStoreItem(sid, toText(ns), value);
    }
    std::lock_guard<std::mutex> lock(memory_->mutex);
    const auto                  key           = memoryKey(sid, ns);
    auto&                       namespaceData = memory_->namespaces[key];
    const auto                  id            = ++namespaceData.lastId;
    const auto                  seq           = ++memory_->seq;
    namespaceData.items.emplace(id, MemoryStore::Item{std::string{value}, seq});
    memory_->order.emplace(seq, std::make_pair(key, id));
    memory_->bytes += value.size();
    trimMemoryLocked(*memory_);
    return id;
}

bool ValueStore::replace(
    std::string_view sessionId,
    StoreNamespace   ns,
    size_t           id,
    std::string_view value
) {
    if (0 == id) {
        return false;
    }
    const auto sid = sessionOf(sessionId);
    if (sid.empty()) {
        return false;
    }
    if (sessionStore_) {
        return sessionStore_->updateShareStoreItem(sid, toText(ns), id, value).value_or(false);
    }
    std::lock_guard<std::mutex> lock(memory_->mutex);
    auto                        namespaceIt = memory_->namespaces.find(memoryKey(sid, ns));
    if (namespaceIt == memory_->namespaces.end()) {
        return false;
    }
    auto itemIt = namespaceIt->second.items.find(id);
    if (itemIt == namespaceIt->second.items.end()) {
        return false;
    }
    memory_->bytes -= itemIt->second.value.size();
    itemIt->second.value = std::string{value};
    memory_->bytes += itemIt->second.value.size();
    trimMemoryLocked(*memory_);
    return true;
}

size_t ValueStore::lastId(std::string_view sessionId, StoreNamespace ns) {
    const auto sid = sessionOf(sessionId);
    if (sid.empty()) {
        return 0;
    }
    if (sessionStore_) {
        return sessionStore_->shareStoreLastId(sid, toText(ns));
    }
    std::lock_guard<std::mutex> lock(memory_->mutex);
    auto                        namespaceIt = memory_->namespaces.find(memoryKey(sid, ns));
    if (namespaceIt == memory_->namespaces.end()) {
        return 0;
    }
    return namespaceIt->second.lastId;
}

std::shared_ptr<ValueStore> ValueStore::forSessionTree(std::string_view sessionId) const {
    auto out       = std::make_shared<ValueStore>(sessionStore_, std::string{sessionId});
    out->memory_   = memory_;
    return out;
}

} // namespace store
} // namespace agentxx
