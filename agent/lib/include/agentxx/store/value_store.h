#pragma once

#include "agentxx/store/store_types.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace agentxx {
namespace agent {
class SessionStore;
}
} // namespace agentxx

namespace agentxx {
namespace store {

/// 没有会话库时的进程内副本
///
/// 只在"不持久化"的配置里用 (会话库关闭): 此时同一个 id 只有这一份内容,
/// 不会与库里的条目混淆。写库失败**不会**落到这里 —— 那会让同一个 id
/// 可能对应两份内容。
struct MemoryStore {
    /// 条目
    struct Item {
        std::string value;
        /// 写入序号 (容量超限时淘汰最旧的)
        uint64_t seq = 0;
    };

    /// 每个 (会话, 命名空间) 的条目与已分配 id
    struct Namespace {
        std::map<size_t, Item> items;
        size_t                 lastId = 0;
    };

    std::mutex mutex;
    /// 键 = 会话 id + '/' + 命名空间文本
    std::map<std::string, Namespace, std::less<>> namespaces;
    /// 写入序号 -> (键, id); 容量超限时按序号从小到大淘汰
    std::map<uint64_t, std::pair<std::string, size_t>> order;
    size_t                                            bytes = 0;
    uint64_t                                          seq   = 0;
};

/// 进程内副本保留的正文总字节上限 (超出时淘汰最旧的条目)
inline constexpr size_t kMemoryStoreMaxBytes = 32 * 1024 * 1024;

/// 一个 agent 看到的共享存储入口
///
/// - 内容写当前会话的会话库 (`{dataDir}/sqlite/sessions/{sessionId}/session.db`
///   的 `store` 表); id 由库内按命名空间分配, 同一会话里单调递增且不重号
/// - 没有会话库 (关闭持久化) 时退回 [MemoryStore]: 只保证本进程可见
/// - [pinnedSessionId] 非空时所有调用都落到这个会话: 会话树里的子代理与父会话共用
///   一份存储, 子代理写下的正文, 父会话按同一个句柄就能读到
/// - 有会话库但写失败 (磁盘满 / 写租约被别人持有) 时 [put] 返回 0, 调用方按
///   "没有转存"继续; 不退回内存, 否则同一个 id 可能对应两份内容
class ValueStore {
public:
    /// - [sessionStore] 会话库 (可为空 = 用进程内副本)
    /// - [pinnedSessionId] 固定使用的会话 id (空 = 用调用方传入的)
    explicit ValueStore(
        std::shared_ptr<agentxx::agent::SessionStore> sessionStore,
        std::string                                   pinnedSessionId = {}
    );

    /// 读取条目; 条目不存在返回 nullopt
    std::optional<std::string> get(std::string_view sessionId, StoreNamespace ns, size_t id);

    /// 分配新 id 并写入; `return` 新 id, 无法写入返回 0
    size_t put(std::string_view sessionId, StoreNamespace ns, std::string_view value);

    /// 覆盖已有条目的内容
    /// - `return` true = 已写入, false = 条目不存在或写失败
    bool replace(std::string_view sessionId, StoreNamespace ns, size_t id, std::string_view value);

    /// 该命名空间已分配 id 的最大值 (没有条目或无法读取返回 0)
    size_t lastId(std::string_view sessionId, StoreNamespace ns);

    /// 是否用会话库存储 (false = 进程内副本)
    bool persistent() const noexcept {
        return sessionStore_ != nullptr;
    }

    /// 会话树: 共享同一份后端, 所有调用都落到 [sessionId]
    std::shared_ptr<ValueStore> forSessionTree(std::string_view sessionId) const;

private:
    /// 实际使用的会话 id: 固定了会话时用固定的, 否则用调用方给的
    std::string_view sessionOf(std::string_view sessionId) const;

    /// 进程内副本里这个 (会话, 命名空间) 的键
    static std::string memoryKey(std::string_view sessionId, StoreNamespace ns);

    std::shared_ptr<agentxx::agent::SessionStore> sessionStore_;
    std::shared_ptr<MemoryStore>                  memory_;
    std::string                                   pinnedSessionId_;
};

} // namespace store
} // namespace agentxx
