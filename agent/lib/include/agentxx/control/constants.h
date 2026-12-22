/// 控制面的固定参数
///
/// 这里只放"写死在代码里、测试也要引用"的取值。配置项不放这里 (只有
/// `server.host` / `server.agentServer.public` / `server.agentServer.password` 三个键,
/// 见 docs/zh-cn/design/configuration.md)。
///
/// 为什么不做成配置: 这些取值的调整空间很小, 但配错时表现像"功能坏了"
/// (例如 mDNS 的 TTL 不对, 别的设备会直接丢掉报文), 所以固定在代码里。
#pragma once

#include <cstdint>
#include <string_view>

namespace agentxx {
namespace control {

/// 控制面协议版本 (`/cli/ping` 与 TXT 记录里对外声明)
inline constexpr int kControlProtocolVersion = 1;

/// 局域网里的应用类型编号 (0 未知 / 1 musicxx / 2 lumenxx / 3 agentxx)
inline constexpr int kAppTypeAgentxx = 3;

/// 对外显示的应用名 (`/active` 的 `app` 字段与命令行显示统一用它)
inline constexpr std::string_view kAppName = "agentxx";

/// 深链接 scheme
inline constexpr std::string_view kDeeplinkScheme = "agentxx";

/// 覆盖注册目录的环境变量 (agent 端与命令行都读它, 排障用)
inline constexpr std::string_view kRuntimeDirEnv = "AGENTXX_RUNTIME_DIR";

/// 注册目录: {系统临时目录}/agentxx/runtime
/// - 不放 `data_dir`: 同机不同进程可以用不同 `data_dir`, 临时目录是它们共同的、
///   按用户隔离的位置 (与 musicxx 的接入点文件做法一致)
inline constexpr std::string_view kRuntimeDirName = "agentxx/runtime";

/// 注册文件名后缀 (文件名 = `<runtimeId>.json`)
inline constexpr std::string_view kRuntimeFileSuffix = ".json";

/// runtime ID 前缀 (形如 `ax-7f3c9a12`)
inline constexpr std::string_view kRuntimeIdPrefix = "ax-";

/// `server` 形态的默认监听端口 (其余形态用 0 = 系统分配)
inline constexpr uint16_t kServerDefaultPort = 7007;

/// 本机令牌字节数 (hex 输出后是两倍长度)
inline constexpr size_t kLocalTokenBytes = 32;

/// mDNS 服务类型 (与 musicxx / lumenxx 相同, 才会出现在同一个设备列表里)
inline constexpr std::string_view kMdnsServiceType = "_boolxx-service._udp";

/// mDNS 实例名前缀 (完整名 = `boolxx agentxx service-<runtimeId 后 8 位>`)
inline constexpr std::string_view kMdnsInstancePrefix = "boolxx agentxx service-";

/// mDNS 组播地址与端口
inline constexpr std::string_view kMdnsMulticastAddress = "224.0.0.251";
inline constexpr uint16_t         kMdnsPort             = 5353;

/// mDNS 记录 TTL 与重发周期 (秒)
inline constexpr uint32_t kMdnsRecordTtlSeconds = 120;
inline constexpr uint32_t kMdnsAnnouncePeriodSeconds = 60;

/// mDNS 浏览周期 (秒): 启动后 0 / 1 / 3 秒各发一次, 之后按周期重复
inline constexpr uint32_t kMdnsQueryPeriodSeconds = 30;

/// 设备离线判定 (毫秒): 这么久没有任何通信就标为 offline
inline constexpr int64_t kDeviceOfflineMs = 7 * 60 * 1000;

/// 设备记录删除时限 (毫秒): 离线超过这么久的设备从发现表里删掉, 列表只留近期出现过的
///
/// 大于 [kDeviceOfflineMs] 与广播周期: 设备只要还在广播就会刷新可见时间, 不会误删
inline constexpr int64_t kDeviceForgetMs = 30 * 60 * 1000;

/// 设备清理周期 (毫秒)
inline constexpr int64_t kDeviceCleanupMs = 60 * 1000;

/// 设备存活探测间隔与超时 (毫秒)
inline constexpr int64_t kDeviceProbeIntervalMs = 30 * 1000;
inline constexpr int64_t kDeviceProbeTimeoutMs  = 3 * 1000;

/// 命令行一次局域网浏览的等待上限 (毫秒)
inline constexpr int64_t kBrowseWindowMs = 1500;

/// 询问本机用户的最长等待 (毫秒)
inline constexpr int64_t kAskTimeoutMs = 30 * 1000;

/// 没有事件订阅者时等待中断应答的上限 (毫秒)
inline constexpr int64_t kInterruptWaitMs = 30 * 1000;

/// 事件流心跳间隔 (毫秒)
inline constexpr int64_t kStreamHeartbeatMs = 15 * 1000;

/// 频率限制: `/cli` 与 `/auth/token` 每分钟次数
inline constexpr int kCliRateLimitPerMinute = 60;
inline constexpr int kAuthRateLimitPerMinute = 10;

/// 注册文件的过期判断上限 (毫秒): 启动超过这么久且连不上就删文件
inline constexpr int64_t kRuntimeFileMaxAgeMs = 7LL * 24 * 60 * 60 * 1000;

/// 界面活跃时间的写盘节流 (毫秒)
inline constexpr int64_t kUiActiveWriteThrottleMs = 5000;

/// 界面活跃多久之内算"用户正在用的终端" (毫秒)
inline constexpr int64_t kUiActiveRecentMs = 5 * 60 * 1000;

/// 深链接长度上限 (字节)
inline constexpr size_t kDeeplinkMaxLength = 8 * 1024;

/// 插件命令嵌套调用深度上限
inline constexpr int kCommandNestingLimit = 8;

/// 插件命令处理函数的等待上限 (毫秒): 插件受理后迟迟不回调时按 `timeout` 失败
inline constexpr int64_t kPluginCommandWaitTimeoutMs = 60 * 1000;

/// 命令名长度上限 (含插件前缀)
inline constexpr size_t kCommandNameMaxLength = 128;

/// 手工设备与"别人签给我们的令牌"文件相对 `data_dir` 的路径
inline constexpr std::string_view kPeerStoreRelativePath = "control/peers.json";

/// HTTP 路由
inline constexpr std::string_view kRouteActive     = "/active";
inline constexpr std::string_view kRouteInfo       = "/info";
inline constexpr std::string_view kRouteHelp       = "/help";
inline constexpr std::string_view kRouteCli        = "/cli";
inline constexpr std::string_view kRouteCliPing    = "/cli/ping";
inline constexpr std::string_view kRouteCliList    = "/cli/list";
inline constexpr std::string_view kRouteCliStream  = "/cli/stream";
inline constexpr std::string_view kRouteAuthToken  = "/auth/token";
inline constexpr std::string_view kRouteMcp        = "/mcp";
inline constexpr std::string_view kRouteAgent      = "/agent";

/// 项目地址与文档 ( `/info` 与 `/help` 里对外公布)
inline constexpr std::string_view kRepoUrl = "https://github.com/coolight7/agentxx";
inline constexpr std::string_view kDocsUrl
    = "https://github.com/coolight7/agentxx/blob/main/docs/zh-cn/design/control-plane.md";

/// 客户端标记请求头 (只用于日志, 不参与鉴权)
inline constexpr std::string_view kHeaderClientKind = "X-Agentxx-Client";

/// 远端令牌在响应里的回写头
inline constexpr std::string_view kHeaderIssuedToken = "X-Agentxx-Token";

} // namespace control
} // namespace agentxx
