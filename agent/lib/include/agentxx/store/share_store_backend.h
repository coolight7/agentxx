#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

namespace agentxx {
namespace store {

/// 共享存储的数据库后端
///
/// - 由 agent 模块的会话库 (SessionStore, 写 `{dataDir}/sqlite/sessions/{会话}/session.db`
///   的 `store` 表) 实现; ValueStore 只经这个声明读写会话库, store 模块因此不依赖 agent 模块
/// - 没有后端 (关闭持久化) 时 ValueStore 退回进程内副本
/// - 各命名空间 (`tool` / `call` / `input` / `event`) 的 id 各自从 1 开始编号
class ShareStoreBackend {
public:

    virtual ~ShareStoreBackend() = default;

    /// 读取条目; 不存在/打开失败返回 nullopt
    virtual std::optional<std::string>
        getShareStoreItem(std::string_view sessionId, std::string_view ns, size_t id) = 0;

    /// 覆盖已有条目 (不新建)
    /// - `return` 空 = 写失败; true = 已更新; false = 这一 id 没有条目
    virtual std::optional<bool> updateShareStoreItem(
        std::string_view sessionId,
        std::string_view ns,
        size_t           id,
        std::string_view value
    ) = 0;

    /// 插入新条目并返回分配的 id (该命名空间现有最大 id + 1, 单调递增且重启后延续)
    /// - 失败返回 0
    virtual size_t
        addShareStoreItem(std::string_view sessionId, std::string_view ns, std::string_view value)
        = 0;

    /// 已分配 id 的最大值 (空存储/目录不存在/读取失败返回 0)
    virtual size_t shareStoreLastId(std::string_view sessionId, std::string_view ns) = 0;
};

} // namespace store
} // namespace agentxx
