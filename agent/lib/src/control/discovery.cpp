#include "agentxx/control/discovery.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/identity.h"
#include "agentxx/control/mdns.h"
#include "agentxx/control/net_peer.h"
#include "agentxx/util/exception.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "utilxx/http_client.h"
#include "utilxx/udp.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <array>
#include <chrono>

namespace agentxx {
namespace control {

namespace {

/// 单条 TXT 字段的长度上限 (协议限制)
constexpr size_t kTxtEntryLimit = 255;

} // namespace

const char* Discovery::Device::appTypeName(int appType) noexcept {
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

utilxx_base::Json Discovery::Device::toJson() const {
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

Discovery::Discovery(asio::any_io_executor ex, Config config) :
    ex_(std::move(ex)),
    config_(std::move(config)) {}

Discovery::~Discovery() {
    // 析构时不会再有人持有本对象: 直接关 socket。
    // 这里不能走 stop(): 它要用 shared_from_this() 发 goodbye, 已经没有 shared_ptr 可拿
    running_.store(false, std::memory_order_release);
    if (socket_) {
        socket_->abort();
        socket_.reset();
    }
}

std::shared_ptr<Discovery> Discovery::create(asio::any_io_executor ex, Config config) {
    return std::shared_ptr<Discovery>(new Discovery(std::move(ex), std::move(config)));
}

bool Discovery::advertising() const {
    return advertising_.load(std::memory_order_acquire);
}

bool Discovery::browseAvailable() const {
    return browseAvailable_.load(std::memory_order_acquire);
}

void Discovery::setManualPeers(std::vector<ManualPeer> peers) {
    std::lock_guard<std::mutex> lock(mutex_);
    manual_ = std::move(peers);
}

std::vector<Discovery::Device> Discovery::devices() const {
    std::vector<Device> out;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out.reserve(devices_.size());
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
            device.cid      = "manual:" + peer.address;
            device.name     = peer.name.empty() ? peer.address : peer.name;
            device.address  = peer.address;
            device.manual   = true;
            device.lastSeenMs = peer.addedAtMs;
            out.push_back(std::move(device));
        }
    }
    std::sort(out.begin(), out.end(), [](const Device& a, const Device& b) {
        return a.lastSeenMs > b.lastSeenMs;
    });
    return out;
}

void Discovery::touchDevice(std::string_view cid) {
    const auto now = nowUnixMs();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = devices_.find(std::string{cid});
    if (it == devices_.end()) {
        return;
    }
    it->second.lastSeenMs = now;
    it->second.offline    = false;
}

void Discovery::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    scheduleStart();
}

void Discovery::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    const bool wasAdvertising = advertising_.exchange(false, std::memory_order_acq_rel);
    // 把 socket 从成员上摘下来: 后续接收循环看到 socket_ 为空就自然结束
    auto socket = std::move(socket_);
    if (!socket) {
        return;
    }
    if (!wasAdvertising) {
        socket->abort();
        return;
    }
    // goodbye: TTL=0 的记录让对端立刻把我们从列表里拿掉。
    // 发送与关闭放在同一个协程里排队, 避免 socket 在报文发出去之前就被关掉
    auto data = buildAnnouncement(true);
    if (data.empty()) {
        socket->abort();
        return;
    }
    auto keep = std::shared_ptr<utilxx::UdpSocket>(std::move(socket));
    asio::co_spawn(
        ex_,
        [keep, data = std::move(data)]() -> asio::awaitable<void> {
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await keep->sendTo(data, std::string{kMdnsMulticastAddress}, kMdnsPort);
                    co_return true;
                },
                [](std::string errmsg) -> asio::awaitable<bool> {
                    XX_LOGD("[control] mDNS goodbye send failed: {}", errmsg);
                    co_return false;
                }
            );
            keep->abort();
            co_return;
        },
        asio::detached
    );
}

void Discovery::scheduleStart() {
    asio::co_spawn(
        ex_,
        [self = shared_from_this()]() -> asio::awaitable<void> {
            utilxx::UdpConfig udpConfig;
            udpConfig.address      = "0.0.0.0";
            udpConfig.port         = kMdnsPort;
            udpConfig.reuseAddress = true;
            udpConfig.reusePort    = true;
            // mDNS 要求组播 TTL 为 255; 接收方会丢弃 TTL 不对的报文
            udpConfig.multicastTtl = 255;
            udpConfig.broadcast    = false;

            auto opened = co_await utilxx::UdpSocket::open(
                co_await asio::this_coro::executor,
                udpConfig
            );
            if (!opened.has_value()) {
                XX_LOGW(
                    "[control] mDNS unavailable ({}); discovery falls back to the registry file "
                    "and manually added devices",
                    opened.error()
                );
                co_return;
            }
            self->socket_ = std::move(opened.value());
            if (auto joined = self->socket_->joinMulticast(std::string{kMdnsMulticastAddress});
                !joined.has_value()) {
                XX_LOGW("[control] join multicast group failed: {}", joined.error());
            } else {
                self->browseAvailable_.store(true, std::memory_order_release);
            }
            self->recvLoop();
            self->tickLoop();
            co_return;
        },
        asio::detached
    );
}

void Discovery::refresh() {
    sendQuery();
    probeDevices();
}

void Discovery::scheduleRefresh() {
    sendQuery();
}

void Discovery::recvLoop() {
    if (!socket_ || !running_.load(std::memory_order_acquire)) {
        return;
    }
    asio::co_spawn(
        ex_,
        [self = shared_from_this()]() -> asio::awaitable<void> {
            while (self->running_.load(std::memory_order_acquire) && self->socket_) {
                auto received = co_await self->socket_->recv();
                if (!received.has_value()) {
                    break; // socket 关闭 (正常退出)
                }
                self->handleDatagram(received->data, received->fromAddress);
            }
            co_return;
        },
        asio::detached
    );
}

void Discovery::tickLoop() {
    asio::co_spawn(
        ex_,
        [self = shared_from_this()]() -> asio::awaitable<void> {
            auto ex = co_await asio::this_coro::executor;
            int64_t elapsedMs = 0;
            // 启动时立即广播一次, 查询由 [startupBurst] 连发几次
            self->sendAnnouncement(false);
            self->startupBurst();
            while (self->running_.load(std::memory_order_acquire)) {
                asio::steady_timer timer(ex);
                timer.expires_after(std::chrono::seconds{1});
                utilxx_base::AsioErrorCode ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec) {
                    break;
                }
                elapsedMs += 1000;
                if (elapsedMs % (static_cast<int64_t>(kMdnsQueryPeriodSeconds) * 1000) == 0) {
                    self->sendQuery();
                    self->probeDevices();
                }
                if (elapsedMs % (static_cast<int64_t>(kMdnsAnnouncePeriodSeconds) * 1000) == 0
                    && self->config_.advertise && self->browseAvailable_.load()) {
                    self->sendAnnouncement(false);
                }
                if (elapsedMs % kDeviceCleanupMs == 0) {
                    self->cleanupDevices();
                }
            }
            co_return;
        },
        asio::detached
    );
}

void Discovery::startupBurst() {
    // 启动时的查询密集一些: 对端要过一会儿才回, 早问几次能让设备列表尽快出来
    // (第一个应答通常在 20~150 ms 内到达, 所以差距在启动后的第一秒就能看出来)
    static constexpr std::array<int64_t, 4> kDelaysMs{0, 200, 800, 3000};
    asio::co_spawn(
        ex_,
        [self = shared_from_this()]() -> asio::awaitable<void> {
            auto ex = co_await asio::this_coro::executor;
            int64_t sent = 0;
            for (const auto delayMs : kDelaysMs) {
                if (!self->running_.load(std::memory_order_acquire)) {
                    co_return;
                }
                if (delayMs > sent) {
                    asio::steady_timer timer(ex);
                    timer.expires_after(std::chrono::milliseconds{delayMs - sent});
                    utilxx_base::AsioErrorCode ec;
                    co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                    if (ec) {
                        co_return;
                    }
                    sent = delayMs;
                }
                self->sendQuery();
                if (delayMs >= 800) {
                    // 启动 1 秒后再广播一次: 丢第一个包的对端仍能很快看到
                    self->sendAnnouncement(false);
                }
            }
            co_return;
        },
        asio::detached
    );
}

void Discovery::sendQuery() {
    if (!socket_ || !browseAvailable_.load(std::memory_order_acquire)) {
        return;
    }
    mdns::Message message;
    message.id    = 0;
    message.flags = 0;
    mdns::Question question;
    question.name  = mdns::serviceTypeName(kMdnsServiceType);
    question.qtype = mdns::type::PTR;
    // 请对端单播回复: 不用等组播的随机延迟, 也对局域网里其它主机更安静
    // (mDNS 规范要求应答方支持 QU 位; 不支持的一方照旧组播回复, 同样能收到)
    question.unicast = true;
    message.questions.push_back(std::move(question));

    auto bytes = mdns::encode(message);
    if (bytes.empty()) {
        return;
    }
    const std::string data{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    asio::co_spawn(
        ex_,
        [self = shared_from_this(), data]() -> asio::awaitable<void> {
            if (!self->socket_) {
                co_return;
            }
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await self->socket_->sendTo(
                        data,
                        std::string{kMdnsMulticastAddress},
                        kMdnsPort
                    );
                    co_return true;
                },
                [&](std::string errmsg) -> asio::awaitable<bool> {
                    XX_LOGD("[control] mDNS query send failed: {}", errmsg);
                    co_return false;
                }
            );
            co_return;
        },
        asio::detached
    );
}

std::string Discovery::buildAnnouncement(bool goodbye) const {
    const auto serviceName  = mdns::serviceTypeName(kMdnsServiceType);
    const auto instanceId   = config_.runtimeId.size() > 8
                                  ? config_.runtimeId.substr(config_.runtimeId.size() - 8)
                                  : config_.runtimeId;
    const auto instanceName = std::string{kMdnsInstancePrefix} + instanceId;
    const auto fullName     = mdns::instanceFullName(instanceName, kMdnsServiceType);
    const auto hostName     = config_.displayName.empty() ? std::string{"agentxx"} : config_.displayName;
    const auto hostFullName = hostName + ".local";
    const uint32_t ttl      = goodbye ? 0 : kMdnsRecordTtlSeconds;

    mdns::Message message;
    message.flags = 0x8400; // response + authoritative

    mdns::Record ptr;
    ptr.name   = serviceName;
    ptr.rtype  = mdns::type::PTR;
    ptr.ttl    = ttl;
    ptr.target = fullName;
    message.answers.push_back(std::move(ptr));

    mdns::Record srv;
    srv.name        = fullName;
    srv.rtype       = mdns::type::SRV;
    srv.ttl         = ttl;
    srv.cacheFlush  = true;
    srv.srvPort     = config_.httpPort;
    srv.srvPriority = 0;
    srv.srvWeight   = 0;
    srv.target      = hostFullName;
    message.answers.push_back(std::move(srv));

    mdns::Record txt;
    txt.name       = fullName;
    txt.rtype      = mdns::type::TXT;
    txt.ttl        = ttl;
    txt.cacheFlush = true;
    auto addTxt    = [&txt](std::string_view key, std::string_view value) {
        if (key.size() + value.size() + 2 > kTxtEntryLimit) {
            return;
        }
        txt.txt.emplace_back(std::string{key}, std::string{value});
    };
    addTxt("cid", config_.runtimeId);
    addTxt("httpPort", std::to_string(config_.httpPort));
    addTxt("appType", std::to_string(kAppTypeAgentxx));
    addTxt("app", kAppName);
    addTxt("ver", std::to_string(kControlProtocolVersion));
    addTxt("name", config_.displayName);
    addTxt("viewName", config_.displayName);
    addTxt("plat", config_.platform);
    addTxt("dev", config_.deviceId);
    addTxt("mode", config_.mode);
    addTxt("cap", "agent,sessions,mcp,events");
    addTxt("lanType", "2");
    addTxt("ctrlType", "2");
    addTxt("uid", "-1");
    message.answers.push_back(std::move(txt));

    // A 记录: 取本机第一个 IPv4 网卡地址, 让对端不必再按主机名解析
    for (const auto& address : localInterfaceAddresses()) {
        if (address.find('.') == std::string::npos || isLoopbackAddress(address)) {
            continue;
        }
        mdns::Record a;
        a.name       = hostFullName;
        a.rtype      = mdns::type::A;
        a.ttl        = ttl;
        a.cacheFlush = true;
        a.address    = address;
        message.additionals.push_back(std::move(a));
        break;
    }

    auto bytes = mdns::encode(message);
    if (bytes.empty()) {
        return {};
    }
    return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void Discovery::sendAnnouncement(bool goodbye) {
    if (!socket_) {
        return;
    }
    if (!goodbye && (!config_.advertise || config_.httpPort == 0)) {
        return;
    }
    auto data = buildAnnouncement(goodbye);
    if (data.empty()) {
        return;
    }
    advertising_.store(!goodbye, std::memory_order_release);
    asio::co_spawn(
        ex_,
        [self = shared_from_this(), data = std::move(data)]() -> asio::awaitable<void> {
            if (!self->socket_) {
                co_return;
            }
            co_await agentxx::util::catchErrorAsync<bool>(
                [&]() -> asio::awaitable<bool> {
                    co_await self->socket_->sendTo(
                        data,
                        std::string{kMdnsMulticastAddress},
                        kMdnsPort
                    );
                    co_return true;
                },
                [](std::string errmsg) -> asio::awaitable<bool> {
                    XX_LOGD("[control] mDNS announcement send failed: {}", errmsg);
                    co_return false;
                }
            );
            co_return;
        },
        asio::detached
    );
}

void Discovery::handleDatagram(std::string_view data, std::string_view fromAddress) {
    auto parsed = mdns::decode(data);
    if (!parsed.has_value()) {
        return;
    }
    if ((parsed->flags & 0x8000) == 0) {
        return; // 查询报文, 本项目只处理应答
    }

    // 同一报文里通常同时带 PTR/SRV/TXT/A: 先建名字索引, 再按 PTR 的目标拼设备
    std::map<std::string, const mdns::Record*, std::less<>> byName;
    for (const auto& record : parsed->answers) {
        byName.emplace(record.name + "#" + std::to_string(record.rtype), &record);
    }
    for (const auto& record : parsed->additionals) {
        byName.emplace(record.name + "#" + std::to_string(record.rtype), &record);
    }
    auto lookup = [&byName](std::string_view name, uint16_t rtype) -> const mdns::Record* {
        auto it = byName.find(std::string{name} + "#" + std::to_string(rtype));
        return it == byName.end() ? nullptr : it->second;
    };

    // TXT 字段应用到设备记录 (两种报文形态共用一份解析)
    auto applyTxt = [](Device& device, const mdns::Record& txt) {
        device.address.clear();
        device.capabilities.clear();
        for (const auto& [key, value] : txt.txt) {
            if (key == "cid") {
                if (!value.empty()) {
                    device.cid = value;
                }
            } else if (key == "name" || key == "viewName") {
                if (device.name.empty() || key == "name") {
                    device.name = value;
                }
            } else if (key == "app") {
                device.app = value;
            } else if (key == "appType") {
                try {
                    device.appType = std::stoi(value);
                } catch (...) {
                    device.appType = 0;
                }
            } else if (key == "ver") {
                try {
                    device.version = std::stoi(value);
                } catch (...) {
                    device.version = 0;
                }
            } else if (key == "plat") {
                device.platform = value;
            } else if (key == "mode") {
                device.mode = value;
            } else if (key == "httpPort") {
                try {
                    const int port = std::stoi(value);
                    if (port > 0 && port < 65536) {
                        device.port = static_cast<uint16_t>(port);
                    }
                } catch (...) {
                }
            } else if (key == "cap") {
                size_t pos = 0;
                while (pos <= value.size()) {
                    auto comma = value.find(',', pos);
                    auto item  = value.substr(
                        pos,
                        comma == std::string::npos ? std::string::npos : comma - pos
                    );
                    if (!item.empty()) {
                        device.capabilities.push_back(item);
                    }
                    if (comma == std::string::npos) {
                        break;
                    }
                    pos = comma + 1;
                }
            }
        }
    };

    const auto serviceName = mdns::serviceTypeName(kMdnsServiceType);
    const auto now         = nowUnixMs();
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& record : parsed->answers) {
        if (record.rtype != mdns::type::PTR) {
            continue;
        }
        if (record.name != serviceName && record.name != std::string{kMdnsServiceType}) {
            continue;
        }
        const auto fullName = record.target;
        auto       txt      = lookup(fullName, mdns::type::TXT);
        auto       srv      = lookup(fullName, mdns::type::SRV);

        // 有些实现只回 PTR (或者把 TXT 放在单独一条报文里): 记下实例名, 等后续报文补齐
        std::string cid;
        if (txt != nullptr) {
            for (const auto& [key, value] : txt->txt) {
                if (key == "cid") {
                    cid = value;
                }
            }
        }
        if (cid.empty()) {
            cid = fullName; // 还没拿到身份: 先用实例名占位
        }
        if (cid == config_.runtimeId) {
            continue; // 自己的广播
        }

        auto& device       = devices_[fullName];
        device.cid         = cid;
        device.lastSeenMs  = now;
        device.offline     = false;
        if (srv != nullptr) {
            device.port = srv->srvPort;
        } else if (device.port == 0) {
            device.port = kServerDefaultPort;
        }
        if (device.address.empty()) {
            device.address = std::string{fromAddress};
        }
        if (txt != nullptr) {
            applyTxt(device, *txt);
        }
        if (device.address.empty()) {
            device.address = std::string{fromAddress};
        }
    }

    // 应答被拆成多个报文: 后续报文只有 SRV/TXT/A, 没有 PTR
    // - 名字能对上一个已知实例时照样补齐 (以前这类报文直接丢掉, 设备只能显示实例名)
    auto applyLateRecord = [&](const mdns::Record& record) {
        if (record.rtype != mdns::type::SRV && record.rtype != mdns::type::TXT
            && record.rtype != mdns::type::A) {
            return;
        }
        auto it = devices_.find(record.name);
        if (it == devices_.end()) {
            return;
        }
        auto& device      = it->second;
        device.lastSeenMs = now;
        device.offline    = false;
        if (record.rtype == mdns::type::SRV) {
            if (record.srvPort != 0) {
                device.port = record.srvPort;
            }
        } else if (record.rtype == mdns::type::TXT) {
            applyTxt(device, record);
        }
        if (device.address.empty()) {
            device.address = record.rtype == mdns::type::A ? record.address
                                                           : std::string{fromAddress};
        }
    };
    for (const auto& record : parsed->answers) {
        applyLateRecord(record);
    }
    for (const auto& record : parsed->additionals) {
        applyLateRecord(record);
    }
}

void Discovery::probeDevices() {
    std::vector<std::pair<std::string, std::string>> targets; // (key, 地址)
    const auto                                        probeStartedMs = nowUnixMs();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [key, device] : devices_) {
            // 已判离线的设备不再探测: 对端多半已经退出, 每 30 秒连一次只是白费流量
            // (重新广播会把它改回在线, 不需要靠探测恢复)
            if (device.offline || device.port == 0 || device.address.empty()) {
                continue;
            }
            // 刚收到过广播的设备不必再探: 广播本身就是存活证据
            if (probeStartedMs - device.lastSeenMs < kDeviceProbeIntervalMs) {
                continue;
            }
            targets.emplace_back(key, fmt::format("{}:{}", device.address, device.port));
        }
    }
    if (targets.empty()) {
        return;
    }
    // 并发探测: 每个设备一条协程, 一个不回应的设备不会拖住其它设备
    // - 串行时每个设备最多占 kDeviceProbeTimeoutMs, 设备一多就变成十几秒
    // - 一轮最多探 kDeviceProbeMaxPerRound 个, 避免设备表异常大时同时开太多连接
    constexpr size_t kDeviceProbeMaxPerRound = 16;
    if (targets.size() > kDeviceProbeMaxPerRound) {
        targets.resize(kDeviceProbeMaxPerRound);
    }
    auto self = shared_from_this();
    for (const auto& [key, address] : targets) {
        asio::co_spawn(
            ex_,
            [self, key, address]() -> asio::awaitable<void> {
                utilxx::RequestConfig config;
                config.connectTimeout   = std::chrono::milliseconds{kDeviceProbeTimeoutMs};
                config.readChunkTimeout = std::chrono::milliseconds{kDeviceProbeTimeoutMs};
                // 探测是后台存活检查: 对端关机、退出、没开 HTTP 服务都是正常情况,
                // 失败不能写告警日志, 否则一张设备表会让日志每 30 秒响一次
                config.logConnectFailure = false;
                auto response = co_await agentxx::util::catchErrorAsync<
                    std::expected<utilxx::HttpResponse, std::string>>(
                    [&]() -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
                        co_return co_await utilxx::HttpClient::requestAsync(
                            "GET",
                            "http://" + address + "/active",
                            "",
                            "",
                            {},
                            config
                        );
                    },
                    [&](std::string errmsg)
                        -> asio::awaitable<std::expected<utilxx::HttpResponse, std::string>> {
                        co_return std::unexpected(std::move(errmsg));
                    }
                );
                if (!response.has_value() || response->status != 200) {
                    // 只留调试日志: 设备可能刚离开, 也常年不回应探测
                    XX_LOGD(
                        "[control] probe {} failed: {}",
                        address,
                        response.has_value() ? fmt::format("HTTP {}", response->status)
                                            : response.error()
                    );
                    co_return;
                }
                const auto          now = nowUnixMs();
                std::lock_guard<std::mutex> lock(self->mutex_);
                auto                        it = self->devices_.find(key);
                if (it != self->devices_.end()) {
                    it->second.lastSeenMs = now;
                    it->second.offline    = false;
                }
                co_return;
            },
            asio::detached
        );
    }
}

void Discovery::cleanupDevices() {
    const auto now = nowUnixMs();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = devices_.begin(); it != devices_.end();) {
        const auto idleMs = now - it->second.lastSeenMs;
        if (idleMs > kDeviceForgetMs) {
            // 长期没有联系: 记录删掉, 只留最近出现过的设备
            XX_LOGD(
                "[control] forget device {} ({}:{}) after {} ms without contact",
                it->second.cid,
                it->second.address,
                it->second.port,
                idleMs
            );
            it = devices_.erase(it);
            continue;
        }
        if (idleMs > kDeviceOfflineMs) {
            it->second.offline = true;
        }
        ++it;
    }
}

} // namespace control
} // namespace agentxx
