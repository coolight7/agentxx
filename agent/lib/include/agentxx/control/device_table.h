/// 局域网发现的设备表
///
/// 写操作 (更新设备、刷新可见时间、改手工设备、清理) 把表置脏; 读 `devices()` 时
/// 才合并手工设备、按最近可见时间降序排序并缓存结果, 表未变时直接返回缓存。
#pragma once

#include "agentxx/control/peer_store.h"
#include "utilxx_base/json.h"
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace control {

class DeviceTable {
public:

    /// 发现到的一台设备
    struct Device {
        std::string              cid;
        std::string              name;
        /// TXT 里的 `app` 字段 (音乐系不写这个字段, 所以常为空)
        std::string              app;
        std::string              platform;
        std::string              mode;
        std::string              address;
        std::vector<std::string> capabilities;
        int                      appType = 0;
        int                      version = 1;
        uint16_t                 port    = 0;
        int64_t                  lastSeenMs = 0;
        bool                     offline    = false;
        bool                     manual     = false;
        bool                     self       = false;

        utilxx_base::Json toJson() const;

        /// 按 `appType` 给出应用名 (`musicxx` / `lumenxx` / `agentxx`; 0 = `unknown`)
        /// - 音乐系不在 TXT 里写 `app`, 列表与目标选择靠这个值分辨对方是谁
        static const char* appTypeName(int appType) noexcept;
    };

    /// 设置手工添加的设备 (与发现结果合并; 手工项不可被清理删掉)
    void setManualPeers(std::vector<ManualPeer> peers);

    /// 当前设备表 (含离线项; 按最近可见时间降序); 表未变时返回缓存副本
    std::vector<Device> devices() const;

    /// 按设备键 (实例全名) 取 / 建设备并修改
    template<typename Fn>
    void upsert(std::string_view key, Fn&& fn) {
        std::lock_guard<std::mutex> lock(mutex_);
        fn(devices_[std::string{key}]);
        dirty_ = true;
    }

    /// 只更新已存在的设备 (晚到的 SRV / TXT / A 记录)
    template<typename Fn>
    void updateExisting(std::string_view key, Fn&& fn) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = devices_.find(key);
        if (it == devices_.end()) {
            return;
        }
        fn(it->second);
        dirty_ = true;
    }

    /// 记一次通信成功 (刷新可见时间)
    bool touch(std::string_view key, int64_t nowMs);

    /// 探测前挑出要探测的设备 (key, `地址:端口`), 最多 `maxCount` 个
    /// - 已判离线的、没有地址或端口的跳过
    /// - `nowMs - lastSeenMs < intervalMs` 的设备刚有广播, 不必探测
    std::vector<std::pair<std::string, std::string>>
        probeTargets(int64_t nowMs, int64_t intervalMs, size_t maxCount) const;

    /// 清理: 超过 `forgetMs` 没联系的删掉, 超过 `offlineMs` 的标成离线
    void cleanup(int64_t nowMs, int64_t offlineMs, int64_t forgetMs);

private:

    mutable std::mutex                          mutex_;
    mutable bool                                dirty_ = true;
    mutable std::vector<Device>                 cache_;
    std::map<std::string, Device, std::less<>>  devices_;
    std::vector<ManualPeer>                     manual_;
};

} // namespace control
} // namespace agentxx
