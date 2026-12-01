#include "agentxx/control/peer_store.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/json_util.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace agentxx {
namespace control {

namespace fs = std::filesystem;

PeerStore::PeerStore(std::string dataDir) {
    if (dataDir.empty()) {
        return;
    }
    path_ = (fs::path{dataDir} / fs::path{std::string{kPeerStoreRelativePath}})
                .lexically_normal()
                .generic_string();
}

void PeerStore::load() const {
    if (loaded_) {
        return;
    }
    loaded_ = true;
    manual_.clear();
    credentials_.clear();
    if (path_.empty()) {
        return;
    }
    std::ifstream in{path_, std::ios::binary};
    if (!in) {
        return;
    }
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (text.empty()) {
        return;
    }
    auto parsed = parseJsonSafe(text);
    if (!parsed.is_object()) {
        XX_LOGW("[control] peers.json is not a JSON object, ignored: {}", path_);
        return;
    }
    if (auto it = parsed.find("manual"); it != parsed.end() && it->is_array()) {
        for (const auto& item : *it) {
            if (!item.is_object()) {
                continue;
            }
            ManualPeer peer;
            peer.address   = item.value("address", std::string{});
            peer.name      = item.value("name", std::string{});
            peer.addedAtMs = item.value("addedAtMs", int64_t{0});
            if (!peer.address.empty()) {
                manual_.push_back(std::move(peer));
            }
        }
    }
    if (auto it = parsed.find("peers"); it != parsed.end() && it->is_object()) {
        for (const auto& [cid, value] : it->items()) {
            if (!value.is_object()) {
                continue;
            }
            PeerCredential credential;
            credential.cid       = cid;
            credential.token     = value.value("token", std::string{});
            credential.address   = value.value("address", std::string{});
            credential.app       = value.value("app", std::string{});
            credential.lastPort  = static_cast<uint16_t>(value.value("lastPort", 0));
            credential.savedAtMs = value.value("savedAtMs", int64_t{0});
            if (!credential.cid.empty()) {
                credentials_.push_back(std::move(credential));
            }
        }
    }
}

void PeerStore::save() const {
    if (path_.empty()) {
        return;
    }
    std::error_code ec;
    fs::create_directories(fs::path{path_}.parent_path(), ec);
    utilxx_base::Json root   = utilxx_base::Json::object();
    utilxx_base::Json manual = utilxx_base::Json::array();
    for (const auto& peer : manual_) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["address"]        = peer.address;
        item["name"]           = peer.name;
        item["addedAtMs"]      = peer.addedAtMs;
        manual.push_back(std::move(item));
    }
    root["manual"]           = std::move(manual);
    utilxx_base::Json peers  = utilxx_base::Json::object();
    for (const auto& credential : credentials_) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["token"]          = credential.token;
        item["address"]        = credential.address;
        item["app"]            = credential.app;
        item["lastPort"]       = static_cast<int>(credential.lastPort);
        item["savedAtMs"]      = credential.savedAtMs;
        peers[credential.cid]  = std::move(item);
    }
    root["peers"] = std::move(peers);

    std::ofstream out{path_, std::ios::binary | std::ios::trunc};
    if (!out) {
        XX_LOGW("[control] open peers file failed: {}", path_);
        return;
    }
    const auto text = root.dump();
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
#if !XX_IS_WIN_D
    // 文件里有令牌, 收紧权限 (Windows 依赖目录的用户隔离)
    std::error_code chmodEc;
    fs::permissions(
        path_,
        fs::perms::owner_read | fs::perms::owner_write,
        fs::perm_options::replace,
        chmodEc
    );
#endif
}

std::vector<ManualPeer> PeerStore::manualPeers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    return manual_;
}

bool PeerStore::addManualPeer(std::string address, std::string name) {
    if (address.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    for (const auto& peer : manual_) {
        if (peer.address == address) {
            return true; // 已在表里: 不算失败
        }
    }
    manual_.push_back(ManualPeer{std::move(address), std::move(name), nowUnixMs()});
    save();
    return true;
}

bool PeerStore::removeManualPeer(std::string_view address) {
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    auto it = std::remove_if(manual_.begin(), manual_.end(), [&](const ManualPeer& peer) {
        return peer.address == address;
    });
    if (it == manual_.end()) {
        return false;
    }
    manual_.erase(it, manual_.end());
    save();
    return true;
}

std::vector<PeerCredential> PeerStore::credentials() const {
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    return credentials_;
}

std::optional<PeerCredential> PeerStore::credential(std::string_view cid) const {
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    for (const auto& credential : credentials_) {
        if (credential.cid == cid) {
            return credential;
        }
    }
    return std::nullopt;
}

bool PeerStore::saveCredential(PeerCredential credential) {
    if (credential.cid.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    credential.savedAtMs = nowUnixMs();
    for (auto& item : credentials_) {
        if (item.cid == credential.cid) {
            item = std::move(credential);
            save();
            return true;
        }
    }
    credentials_.push_back(std::move(credential));
    save();
    return true;
}

bool PeerStore::removeCredential(std::string_view cid) {
    std::lock_guard<std::mutex> lock(mutex_);
    load();
    auto it = std::remove_if(
        credentials_.begin(),
        credentials_.end(),
        [&](const PeerCredential& credential) {
            return credential.cid == cid;
        }
    );
    if (it == credentials_.end()) {
        return false;
    }
    credentials_.erase(it, credentials_.end());
    save();
    return true;
}

} // namespace control
} // namespace agentxx
