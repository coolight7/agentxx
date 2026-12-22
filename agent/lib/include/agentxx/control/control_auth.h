/// 控制面鉴权: 三种凭据 + 频率限制 + 远程令牌
///
/// 三种凭据 (请求里用同一个位置携带, 值可以是密码也可以是令牌):
/// - 本机令牌: 每个 runtime 启动时生成, 写在注册文件里, 全权限
/// - 密码: 配置 `server.agentServer.password` (`--password` 覆盖), 全权限
/// - 远程令牌: 本机用户同意后签发, 按范围 (`read` / `chat` / `full`) 限制
///
/// 检查顺序: 本机来源 → 本机令牌 → 密码 → 远程令牌 (范围够) → 询问本机用户 → 拒绝。
///
/// 为什么远程访问固定为"密码或令牌", 没有"公开"档: 远程 `input.send` 等于让远端
/// 驱动一个带全部工具的 agent。权限中间件管的是"模型发起的工具调用", 不是进程隔离。
#pragma once

#include "agentxx/control/command.h"
#include "utilxx_base/json.h"
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace util {
class SettingsDb;
}

namespace control {

/// 凭据类型
enum class AuthKind {
    Denied      = 0,
    Local       = 1,
    LocalToken  = 2,
    Password    = 3,
    RemoteToken = 4,
};

std::string_view authKindName(AuthKind kind);

/// 一次鉴权的结果
struct AuthResult {
    bool        ok = false;
    AuthKind    kind = AuthKind::Denied;
    /// 远程令牌 id (审计用; 其他凭据为空)
    std::string tokenId;
    /// 远程令牌范围 (`read` / `chat` / `full`)
    std::string scope;
    /// 失败原因: `needToken` / `badToken` / `askDenied` / `askTimeout` /
    /// `askUnavailable`
    std::string reason;
};

/// 一次鉴权请求
struct AuthRequest {
    /// 对端地址 (`1.2.3.4:5678`; 空 = 进程内/本机)
    std::string peer;
    /// 请求里带的凭据 (可能为空)
    std::string credential;
    /// 来源是否已经判定为本机 (由调用方经 `net_peer.h` 判定)
    bool local = false;
    /// 是否允许弹本机询问 (没有界面时不允许)
    bool allowAsk = false;
    /// 本次要执行的安全级别 (用于判断令牌范围够不够)
    CommandSafety safety = CommandSafety::RemoteSafe;
};

/// 一条签发给远端设备的令牌
struct RemoteToken {
    std::string id;
    std::string name;
    /// `read` / `chat` / `full`
    std::string scope = "chat";
    std::string token;
    int64_t     issuedAtMs = 0;
};

/// 远程令牌表 (存在 `{data_dir}/sqlite/global.db` 的设置表里)
class RemoteTokenStore {
public:

    /// 绑定设置库 (为空 = 只在内存里, 重启后失效)
    void attach(std::shared_ptr<util::SettingsDb> db);

    /// 读全部令牌 (首次调用时从数据库加载一次)
    std::vector<RemoteToken> list() const;

    /// 按令牌值找 (找不到返回 nullopt)
    std::optional<RemoteToken> findByToken(std::string_view token) const;

    /// 签发一枚新令牌
    /// - 存储读取失败或保存失败时返回 `id` 为空的令牌, 调用方据此报错
    RemoteToken issue(std::string_view name, std::string_view scope);

    /// 撤销 (按 id)
    bool revoke(std::string_view id);

private:

    /// 首次访问时读库; 读到的内容不是 JSON 数组时记 `loadFailed_` 并返回 false
    bool ensureLoaded() const;
    bool persist() const;

    mutable std::mutex        mutex_;
    mutable bool              loaded_ = false;
    mutable bool              loadFailed_ = false;
    mutable std::vector<RemoteToken> tokens_;
    std::shared_ptr<util::SettingsDb> db_;
};

/// 限流等待毫秒数 → `Retry-After` 头的秒数 (向上取整, 至少 1 秒)
inline int64_t retryAfterSeconds(int64_t retryAfterMs) {
    if (retryAfterMs <= 0) {
        return 1;
    }
    return (retryAfterMs + 999) / 1000;
}

/// 控制面的鉴权与频率限制
class ControlAuth {
public:

    ControlAuth();

    /// 本机令牌 (每进程一枚, 写在注册文件里)
    void setLocalToken(std::string token);

    /// 长期密码 (空 = 没有配置密码, 只剩本机令牌与远程令牌)
    void setPassword(std::string password);

    /// 远程令牌表 (为空时远程令牌一律不通过)
    void setTokenStore(std::shared_ptr<RemoteTokenStore> store);

    const std::string& localToken() const {
        return localToken_;
    }

    bool hasPassword() const {
        return !password_.empty();
    }

    /// 鉴权 (顺序见文件头)
    AuthResult authorize(const AuthRequest& request) const;

    /// 频率限制: 每分钟 `limit` 次
    /// - `retryAfterMs` 在超限时给出建议的等待时间
    bool allowRateLimited(
        std::string_view key,
        int              limitPerMinute,
        int64_t*         retryAfterMs = nullptr
    );

    /// 远程令牌的范围是否够本次命令
    /// - `read`: 只读命令
    /// - `chat`: 加上输入类命令
    /// - `full`: 全部命令 (远程仍不能调 `local` 命令)
    static bool scopeAllows(std::string_view scope, CommandSafety safety);

    /// 清理过期的频率计数 (每分钟调一次即可; 由控制面的定时任务调用)
    void pruneRateLimit();

private:

    mutable std::mutex mutex_;
    std::string        localToken_;
    std::string        password_;
    std::shared_ptr<RemoteTokenStore> tokenStore_;

    /// 频率限制: 每个键最近的请求时间点
    std::map<std::string, std::vector<std::chrono::steady_clock::time_point>, std::less<>>
         rateLimit_;
};

} // namespace control
} // namespace agentxx
