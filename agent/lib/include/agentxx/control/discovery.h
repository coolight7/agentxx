/// 局域网发现 (与 musicxx / lumenxx 同一个 mDNS 服务)
///
/// 服务类型 `_boolxx-service._udp`: 两个应用本来就不按 appType 过滤列表, 因此
/// agentxx 出现在它们的设备列表里; 声明 `appType=3` 让它们标成"不是同一个 APP",
/// 不给控制入口 —— 这正是想要的, 不误导用户去点一个做不到的按钮。
///
/// 存活取值与 musicxx 一致 (30 秒探测、7 分钟判离线、60 秒清理), 两个应用在同一个
/// 列表里显示的状态才对得上。
///
/// 探测只在设备还没判离线时进行: 对端退出后继续每 30 秒连一次没有意义。探测失败
/// 属于正常结果 (对端关机、没开 HTTP 服务), 只写调试日志, 不写告警; 30 分钟没有
/// 任何联系的设备直接从表里删掉。
///
/// 线程: 全部状态在创建时给的 executor 线程上读写 (控制面跑在 agent io 线程);
/// [devices] / [advertising] 可以从别的线程调用。
#pragma once

#include "agentxx/control/peer_store.h"
#include "utilxx_base/asio_error.h"
#include "asio/any_io_executor.hpp"
#include "utilxx_base/json.h"
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace utilxx {
class UdpSocket;
}

namespace agentxx {
namespace control {

class Discovery : public std::enable_shared_from_this<Discovery> {
public:

    struct Config {
        std::string runtimeId;
        std::string displayName;
        std::string deviceId;
        std::string mode;
        std::string platform;
        std::string appVersion;
        /// 控制面端口 (写进 SRV / TXT)
        uint16_t httpPort = 0;
        /// 是否广播自己 (绑定回环地址时为 false: 广播出去也没人连得上)
        bool advertise = true;
    };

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

    static std::shared_ptr<Discovery>
        create(asio::any_io_executor ex, Config config);

    ~Discovery();

    Discovery(const Discovery&)            = delete;
    Discovery& operator=(const Discovery&) = delete;

    /// 开始广播与浏览 (幂等)
    void start();

    /// 停止 (发 goodbye 后关 socket)
    void stop();

    /// 设置手工添加的设备 (与发现结果合并; 手工项不可被清理删掉)
    void setManualPeers(std::vector<ManualPeer> peers);

    /// 当前设备表 (含离线项; 按最近可见时间降序)
    std::vector<Device> devices() const;

    /// 是否正在广播 (绑定回环地址或端口被占用时为 false)
    bool advertising() const;

    /// 浏览是否可用 (5353 被别的程序独占时为 false)
    bool browseAvailable() const;

    /// 立刻发一轮查询并探测已知设备
    void refresh();

    /// 记一次通信成功 (刷新可见时间): 由 `lan.send` 与命令行调用后触发
    void touchDevice(std::string_view cid);

private:

    Discovery(asio::any_io_executor ex, Config config);

    void scheduleStart();
    void scheduleRefresh();
    /// 报文接收循环
    void recvLoop();
    /// 定时: 广播 / 浏览 / 探测 / 清理
    void tickLoop();
    /// 启动后的一连串查询 (0 / 200 / 800 / 3000 ms), 让设备表尽快出来
    void startupBurst();
    void sendAnnouncement(bool goodbye);
    /// 拼广播报文 (不含发送); 编码失败时返回空串
    std::string buildAnnouncement(bool goodbye) const;
    void sendQuery();
    void probeDevices();
    void cleanupDevices();
    void handleDatagram(std::string_view data, std::string_view fromAddress);

    asio::any_io_executor        ex_;
    Config                       config_;
    std::unique_ptr<utilxx::UdpSocket> socket_;
    std::atomic<bool>            running_{false};
    std::atomic<bool>            advertising_{false};
    std::atomic<bool>            browseAvailable_{false};

    mutable std::mutex                          mutex_;
    std::map<std::string, Device, std::less<>>  devices_;
    /// 手工设备 (address -> name)
    std::vector<ManualPeer>                     manual_;
};

} // namespace control
} // namespace agentxx
