#include "agentxx/agent/checkpoint_store.h"

#include "agentxx/agent/session_store.h"

#include <neograph/json.h>

#include <algorithm>
#include <set>

namespace agentxx {
namespace agent {

using neograph::graph::Checkpoint;
using neograph::graph::PendingWrite;

// =========================================================================
// SingleCheckpointStore — 模板方法: 保存最新 checkpoint + 淘汰历史
// =========================================================================
//
// 裁剪安全性依据 (neograph graph_coordinator.cpp / graph_engine.cpp):
// - engine 恢复执行仅通过 load_latest 读取最新 checkpoint, 并仅读取挂载在
//   [最新 checkpoint id] 上的 pending writes (CheckpointCoordinator::
//   load_for_resume_async → get_writes(sessionId, latest.id));
// - 一次成功的 super-step 完成后, engine 会调用 clear_pending_writes(旧 cp id),
//   即旧 cp 上的 writes 本就会被清理; 这里只是在 save 时提前完成同样的清理;
// - super-step 执行中途崩溃/中断时并不会触发 save, 因此彼时挂载在 [当时最新 cp]
//   上的 writes 不会被 evict 误删, 崩溃恢复 (replay) 语义不受影响。
//
// 已知取舍: 并行扇出中某节点中断时, 同 super-step 内已完成兄弟节点的 writes
// 挂载在父 cp 上, 会随父 cp 一并淘汰。但 neograph 的 resume 只读取最新 cp 的
// writes bucket (该场景下为空), 本来就会重放这些兄弟节点, 故淘汰不改变行为。

void SingleCheckpointStore::save(const Checkpoint& cp) {
    // 先持久化为该 session 的最新 checkpoint
    saveImpl(cp);
    // 再淘汰该 session 除最新 checkpoint 外的全部历史数据
    evictImpl(cp.thread_id, cp.id);
}

// =========================================================================
// InMemorySingleCheckpointStore
// =========================================================================

void InMemorySingleCheckpointStore::saveImpl(const Checkpoint& cp) {
    std::lock_guard lock(mutex_);
    // 每个 session 仅保留最新 checkpoint, 直接覆盖
    latest_[cp.thread_id] = cp;
}

void InMemorySingleCheckpointStore::evictImpl(std::string_view sessionId, std::string_view keepId) {
    std::lock_guard   lock(mutex_);
    const std::string tid{sessionId};
    const std::string keep{keepId};
    // 清理挂载在历史 (非 keepId) checkpoint 上的 pending writes
    for (auto it = pending_.begin(); it != pending_.end();) {
        const auto& [t, cpId] = it->first;
        if (t == tid && cpId != keep) {
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
}

std::optional<Checkpoint> InMemorySingleCheckpointStore::load_latest(const std::string& sessionId) {
    std::lock_guard lock(mutex_);
    auto            it = latest_.find(sessionId);
    if (it == latest_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<Checkpoint> InMemorySingleCheckpointStore::load_by_id(const std::string& id) {
    std::lock_guard lock(mutex_);
    // 仅可能命中某个 session 的最新 checkpoint; 历史 id 已被淘汰
    for (const auto& [tid, cp] : latest_) {
        if (cp.id == id) {
            return cp;
        }
    }
    return std::nullopt;
}

std::vector<Checkpoint>
    InMemorySingleCheckpointStore::list(const std::string& sessionId, int limit) {
    std::lock_guard         lock(mutex_);
    std::vector<Checkpoint> result;
    if (limit <= 0) {
        return result;
    }
    auto it = latest_.find(sessionId);
    if (it != latest_.end()) {
        result.push_back(it->second);
    }
    return result;
}

void InMemorySingleCheckpointStore::delete_thread(const std::string& sessionId) {
    std::lock_guard lock(mutex_);
    latest_.erase(sessionId);
    // 同步清理该 session 的全部 pending writes
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->first.first == sessionId) {
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
}

void InMemorySingleCheckpointStore::put_writes(
    const std::string&  sessionId,
    const std::string&  parentCheckpointId,
    const PendingWrite& write
) {
    std::lock_guard lock(mutex_);
    pending_[{sessionId, parentCheckpointId}].push_back(write);
}

std::vector<PendingWrite> InMemorySingleCheckpointStore::get_writes(
    const std::string& sessionId,
    const std::string& parentCheckpointId
) {
    std::lock_guard lock(mutex_);
    auto            it = pending_.find({sessionId, parentCheckpointId});
    if (it == pending_.end()) {
        return {};
    }
    return it->second;
}

void InMemorySingleCheckpointStore::clear_writes(
    const std::string& sessionId,
    const std::string& parentCheckpointId
) {
    std::lock_guard lock(mutex_);
    pending_.erase({sessionId, parentCheckpointId});
}

std::size_t InMemorySingleCheckpointStore::size() const {
    std::lock_guard lock(mutex_);
    return latest_.size();
}

std::size_t InMemorySingleCheckpointStore::pending_writes_count(
    const std::string& sessionId,
    const std::string& parentCheckpointId
) const {
    std::lock_guard lock(mutex_);
    auto            it = pending_.find({sessionId, parentCheckpointId});
    if (it == pending_.end()) {
        return 0;
    }
    return it->second.size();
}

// =========================================================================
// SessionCheckpointStore — 会话库 meta 里的持久 checkpoint
// =========================================================================

namespace {

/// 会话库 meta 键: 最新 checkpoint (JSON)
constexpr std::string_view kMetaGraphCheckpoint = "graph_checkpoint";
/// 会话库 meta 键: 挂在各 checkpoint 上的 pending writes (JSON 对象)
constexpr std::string_view kMetaGraphPendingWrites = "graph_pending_writes";

neograph::json checkpointToJson(const Checkpoint& cp) {
    neograph::json j     = neograph::json::object();
    j["id"]                = cp.id;
    j["thread_id"]         = cp.thread_id;
    j["channel_values"]    = cp.channel_values;
    j["channel_versions"]  = cp.channel_versions;
    j["parent_id"]         = cp.parent_id;
    j["current_node"]      = cp.current_node;
    neograph::json next   = neograph::json::array();
    for (const auto& node : cp.next_nodes) {
        next.push_back(node);
    }
    j["next_nodes"]    = next;
    j["interrupt_phase"] = neograph::graph::to_string(cp.interrupt_phase);
    neograph::json barrier = neograph::json::object();
    for (const auto& [node, ups] : cp.barrier_state) {
        neograph::json arr = neograph::json::array();
        for (const auto& up : ups) {
            arr.push_back(up);
        }
        barrier[node] = arr;
    }
    j["barrier_state"]  = barrier;
    j["metadata"]       = cp.metadata;
    j["step"]           = cp.step;
    j["timestamp"]      = cp.timestamp;
    j["schema_version"] = static_cast<uint64_t>(cp.schema_version);
    return j;
}

Checkpoint checkpointFromJson(const neograph::json& j) {
    Checkpoint cp;
    cp.id           = j.value("id", std::string{});
    cp.thread_id    = j.value("thread_id", std::string{});
    cp.parent_id    = j.value("parent_id", std::string{});
    cp.current_node = j.value("current_node", std::string{});
    if (j.contains("channel_values")) {
        cp.channel_values = j.at("channel_values");
    }
    if (j.contains("channel_versions")) {
        cp.channel_versions = j.at("channel_versions");
    }
    if (j.contains("next_nodes") && j["next_nodes"].is_array()) {
        for (const auto& item : j["next_nodes"]) {
            if (item.is_string()) {
                cp.next_nodes.push_back(item.get<std::string>());
            }
        }
    }
    if (j.contains("interrupt_phase") && j["interrupt_phase"].is_string()) {
        try {
            cp.interrupt_phase
                = neograph::graph::parse_checkpoint_phase(j["interrupt_phase"].get<std::string>());
        } catch (...) {
            cp.interrupt_phase = neograph::graph::CheckpointPhase::Completed;
        }
    }
    if (j.contains("barrier_state") && j["barrier_state"].is_object()) {
        for (const auto& [node, ups] : j["barrier_state"].items()) {
            if (!ups.is_array()) {
                continue;
            }
            std::set<std::string> set;
            for (const auto& up : ups) {
                if (up.is_string()) {
                    set.insert(up.get<std::string>());
                }
            }
            cp.barrier_state[node] = std::move(set);
        }
    }
    if (j.contains("metadata")) {
        cp.metadata = j.at("metadata");
    }
    cp.step           = j.value("step", int64_t{0});
    cp.timestamp      = j.value("timestamp", int64_t{0});
    cp.schema_version = static_cast<uint32_t>(j.value("schema_version", uint64_t{0}));
    return cp;
}

neograph::json pendingWriteToJson(const PendingWrite& w) {
    neograph::json j = neograph::json::object();
    j["task_id"]    = w.task_id;
    j["task_path"]  = w.task_path;
    j["node_name"]  = w.node_name;
    j["writes"]     = w.writes;
    j["command"]    = w.command;
    j["sends"]      = w.sends;
    j["step"]       = w.step;
    j["timestamp"]  = w.timestamp;
    return j;
}

PendingWrite pendingWriteFromJson(const neograph::json& j) {
    PendingWrite w;
    w.task_id   = j.value("task_id", std::string{});
    w.task_path = j.value("task_path", std::string{});
    w.node_name = j.value("node_name", std::string{});
    if (j.contains("writes")) {
        w.writes = j.at("writes");
    }
    if (j.contains("command")) {
        w.command = j.at("command");
    }
    if (j.contains("sends")) {
        w.sends = j.at("sends");
    }
    w.step      = j.value("step", int64_t{0});
    w.timestamp = j.value("timestamp", int64_t{0});
    return w;
}

neograph::json parseGraphJson(std::string_view text) {
    if (text.empty()) {
        return neograph::json{};
    }
    try {
        return neograph::json::parse(text);
    } catch (...) {
        return neograph::json{};
    }
}

} // namespace

SessionCheckpointStore::SessionCheckpointStore(std::shared_ptr<SessionStore> store) :
    store_(std::move(store)) {}

void SessionCheckpointStore::saveImpl(const Checkpoint& cp) {
    if (!store_ || cp.thread_id.empty()) {
        return;
    }
    store_->setMetaText(cp.thread_id, kMetaGraphCheckpoint, checkpointToJson(cp).dump());
}

void SessionCheckpointStore::evictImpl(std::string_view sessionId, std::string_view keepId) {
    if (!store_ || sessionId.empty()) {
        return;
    }
    // 只留挂最新 checkpoint 的 pending writes, 其余一并清掉
    const auto raw = store_->metaText(sessionId, kMetaGraphPendingWrites);
    if (raw.empty()) {
        return;
    }
    auto root = parseGraphJson(raw);
    if (!root.is_object()) {
        return;
    }
    neograph::json kept   = neograph::json::object();
    bool           changed = false;
    for (const auto& [cpId, writes] : root.items()) {
        if (cpId == keepId) {
            kept[cpId] = writes;
        } else {
            changed = true;
        }
    }
    if (changed) {
        store_->setMetaText(
            sessionId,
            kMetaGraphPendingWrites,
            kept.empty() ? std::string{} : kept.dump()
        );
    }
}

std::optional<Checkpoint> SessionCheckpointStore::load_latest(const std::string& sessionId) {
    if (!store_ || sessionId.empty()) {
        return std::nullopt;
    }
    const auto raw = store_->metaText(sessionId, kMetaGraphCheckpoint);
    if (raw.empty()) {
        return std::nullopt;
    }
    auto j = parseGraphJson(raw);
    if (!j.is_object()) {
        return std::nullopt;
    }
    return checkpointFromJson(j);
}

std::optional<Checkpoint> SessionCheckpointStore::load_by_id(const std::string& /*id*/) {
    return std::nullopt;
}

std::vector<Checkpoint> SessionCheckpointStore::list(const std::string& sessionId, int limit) {
    std::vector<Checkpoint> out;
    if (limit <= 0) {
        return out;
    }
    if (auto cp = load_latest(sessionId); cp.has_value()) {
        out.push_back(std::move(*cp));
    }
    return out;
}

void SessionCheckpointStore::delete_thread(const std::string& sessionId) {
    if (!store_ || sessionId.empty()) {
        return;
    }
    store_->setMetaText(sessionId, kMetaGraphCheckpoint, {});
    store_->setMetaText(sessionId, kMetaGraphPendingWrites, {});
}

void SessionCheckpointStore::put_writes(
    const std::string&  sessionId,
    const std::string&  parentCheckpointId,
    const PendingWrite& write
) {
    if (!store_ || sessionId.empty()) {
        return;
    }
    auto root = parseGraphJson(store_->metaText(sessionId, kMetaGraphPendingWrites));
    if (!root.is_object()) {
        root = neograph::json::object();
    }
    neograph::json arr = neograph::json::array();
    if (root.contains(parentCheckpointId) && root[parentCheckpointId].is_array()) {
        arr = root[parentCheckpointId];
    }
    arr.push_back(pendingWriteToJson(write));
    root[parentCheckpointId] = std::move(arr);
    store_->setMetaText(sessionId, kMetaGraphPendingWrites, root.dump());
}

std::vector<PendingWrite> SessionCheckpointStore::get_writes(
    const std::string& sessionId,
    const std::string& parentCheckpointId
) {
    std::vector<PendingWrite> out;
    if (!store_ || sessionId.empty()) {
        return out;
    }
    auto root = parseGraphJson(store_->metaText(sessionId, kMetaGraphPendingWrites));
    if (!root.is_object() || !root.contains(parentCheckpointId)
        || !root[parentCheckpointId].is_array()) {
        return out;
    }
    for (const auto& item : root[parentCheckpointId]) {
        if (item.is_object()) {
            out.push_back(pendingWriteFromJson(item));
        }
    }
    return out;
}

void SessionCheckpointStore::clear_writes(
    const std::string& sessionId,
    const std::string& parentCheckpointId
) {
    if (!store_ || sessionId.empty()) {
        return;
    }
    auto root = parseGraphJson(store_->metaText(sessionId, kMetaGraphPendingWrites));
    if (!root.is_object() || !root.contains(parentCheckpointId)) {
        return;
    }
    neograph::json kept = neograph::json::object();
    for (const auto& [cpId, writes] : root.items()) {
        if (cpId != parentCheckpointId) {
            kept[cpId] = writes;
        }
    }
    store_->setMetaText(
        sessionId,
        kMetaGraphPendingWrites,
        kept.empty() ? std::string{} : kept.dump()
    );
}

} // namespace agent
} // namespace agentxx
