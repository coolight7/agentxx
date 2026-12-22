/// 手工设备与"别人签给我们的令牌"
///
/// 存放位置: `{data_dir}/control/peers.json`。为什么放在数据目录而不是注册目录:
/// 注册目录在系统临时目录里, 只适合放"进程还活着"这类会过期的信息; 手工添加的
/// 设备与令牌是用户设置, 要跨重启保留。
///
/// 文件结构:
/// ```json
/// {
///   "manual": [{"address": "192.168.1.20:7007", "name": "台式机"}],
///   "peers":  {"<cid>": {"token": "...", "address": "...", "lastPort": 7007, "app": "musicxx"}}
/// }
/// ```
/// - `manual`: 手工添加的设备 (多网卡或 5353 被占用时仍能连上)
/// - `peers`: 别人签给我们的令牌 (按对方的设备 id 存), 端口不缓存太久 (对方默认随机端口)
#pragma once

#include "utilxx_base/json.h"
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace control {

/// 手工添加的一台设备
struct ManualPeer {
    std::string address; ///< `ip:port`
    std::string name;    ///< 显示名 (可空)
    int64_t     addedAtMs = 0;
};

/// 别人签给我们的令牌
struct PeerCredential {
    std::string cid;
    std::string token;
    std::string address;
    std::string app;     ///< `musicxx` / `lumenxx` / `agentxx`
    uint16_t    lastPort  = 0;
    int64_t     savedAtMs = 0;
};

class PeerStore {
public:

    /// `dataDir` 为空 = 只在内存里 (不写盘)
    explicit PeerStore(std::string dataDir);

    const std::string& path() const noexcept {
        return path_;
    }

    std::vector<ManualPeer> manualPeers() const;

    bool addManualPeer(std::string address, std::string name = {});

    bool removeManualPeer(std::string_view address);

    std::vector<PeerCredential> credentials() const;

    std::optional<PeerCredential> credential(std::string_view cid) const;

    bool saveCredential(PeerCredential credential);

    bool removeCredential(std::string_view cid);

private:

    /// 首次访问时读盘; 读文件或解析失败时返回 false (此时不写盘, 避免覆盖原文件)
    bool load() const;
    bool save() const;

    std::string                        path_;
    mutable std::mutex                 mutex_;
    mutable bool                       loaded_ = false;
    mutable bool                       loadFailed_ = false;
    mutable std::vector<ManualPeer>    manual_;
    mutable std::vector<PeerCredential> credentials_;
};

} // namespace control
} // namespace agentxx
