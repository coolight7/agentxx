#include "agentxx/control/device_table.h"

#include "fmt/format.h"
#include "utilxx_base/log.h"
#include <algorithm>

namespace agentxx {
namespace control {

const char* DeviceTable::Device::appTypeName(int appType) noexcept {
    switch (appType) {
        case 1:
            return "musicxx";
        case 2:
            return "lumenxx";
        case 3:
            return "agentxx";
        default:
            return "unknown";
    }
}

utilxx_base::Json DeviceTable::Device::toJson() const {
    utilxx_base::Json out = utilxx_base::Json::object();
    out["cid"]             = cid;
    out["name"]            = name;
    out["app"]             = app;
    out["appType"]         = appType;
    // 音乐系不在 TXT 里写 app, 列表靠 appType 分辨对方是谁
    out["appName"]         = appTypeName(appType);
    out["platform"]        = platform;
    out["mode"]            = mode;
    out["address"]         = address;
    out["port"]            = static_cast<int>(port);
    out["version"]         = version;
    out["lastSeenMs"]      = lastSeenMs;
    out["offline"]         = offline;
    out["manual"]          = manual;
    out["self"]            = self;
    out["capabilities"]    = utilxx_base::Json::array();
    for (const auto& cap : capabilities) {
        out["capabilities"].push_back(cap);
    }
    return out;
}

void DeviceTable::setManualPeers(std::vector<ManualPeer> peers) {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_ = std::move(peers);
    dirty_  = true;
}

std::vector<DeviceTable::Device> DeviceTable::devices() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!dirty_) {
        return cache_;
    }
    std::vector<Device> out;
    out.reserve(devices_.size() + manual_.size());
    for (const auto& [key, device] : devices_) {
        (void)key;
        out.push_back(device);
    }
    // 手工添加的设备也进列表 (address 作为 cid 键)
    for (const auto& peer : manual_) {
        const bool known = std::any_of(out.begin(), out.end(), [&](const Device& device) {
            return device.address == peer.address;
        });
        if (known) {
            continue;
        }
        Device device;
        device.cid        = "manual:" + peer.address;
        device.name       = peer.name.empty() ? peer.address : peer.name;
        device.address    = peer.address;
        device.manual     = true;
        device.lastSeenMs = peer.addedAtMs;
        out.push_back(std::move(device));
    }
    std::sort(out.begin(), out.end(), [](const Device& a, const Device& b) {
        return a.lastSeenMs > b.lastSeenMs;
    });
    cache_ = out;
    dirty_ = false;
    return out;
}

bool DeviceTable::touch(std::string_view key, int64_t nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = devices_.find(key);
    if (it == devices_.end()) {
        return false;
    }
    it->second.lastSeenMs = nowMs;
    it->second.offline    = false;
    dirty_                = true;
    return true;
}

std::vector<std::pair<std::string, std::string>>
    DeviceTable::probeTargets(int64_t nowMs, int64_t intervalMs, size_t maxCount) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<std::string, std::string>> targets;
    for (const auto& [key, device] : devices_) {
        // 已判离线的设备不再探测: 对端多半已经退出, 每 30 秒连一次只是白费流量
        // (重新广播会把它改回在线, 不需要靠探测恢复)
        if (device.offline || device.port == 0 || device.address.empty()) {
            continue;
        }
        // 刚收到过广播的设备不必再探: 广播本身就是存活证据
        if (nowMs - device.lastSeenMs < intervalMs) {
            continue;
        }
        targets.emplace_back(key, fmt::format("{}:{}", device.address, device.port));
    }
    if (targets.size() > maxCount) {
        targets.resize(maxCount);
    }
    return targets;
}

void DeviceTable::cleanup(int64_t nowMs, int64_t offlineMs, int64_t forgetMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = devices_.begin(); it != devices_.end();) {
        const auto idleMs = nowMs - it->second.lastSeenMs;
        if (idleMs > forgetMs) {
            // 长期没有联系: 记录删掉, 只留最近出现过的设备
            XX_LOGD(
                "[control] forget device {} ({}:{}) after {} ms without contact",
                it->second.cid,
                it->second.address,
                it->second.port,
                idleMs
            );
            it     = devices_.erase(it);
            dirty_ = true;
            continue;
        }
        if (idleMs > offlineMs && !it->second.offline) {
            it->second.offline = true;
            dirty_             = true;
        }
        ++it;
    }
}

} // namespace control
} // namespace agentxx
