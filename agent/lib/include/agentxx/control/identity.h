/// 进程身份与注册文件
///
/// 同一台机器上可以同时跑多个 agentxx 进程 (不同工作目录、不同 `data_dir`),
/// 命令行要能找到"那个跑着我这个项目的进程"。为此每个进程的 agent 端有一个
/// runtime ID, 并把身份写进 `{系统临时目录}/agentxx/runtime/<runtimeId>.json`。
///
/// 两份数据用途不同, 不要混在一起:
/// - **注册文件**: 本机发现 (命令行直接读目录), 含本机令牌, 只对本机同用户可读
/// - **mDNS TXT**: 局域网发现, 不含令牌 (含令牌等于把凭据广播出去)
///
/// 写盘不占 agent io 线程: 身份由 [RuntimeRegistry] 持有, 它有一条小的写线程,
/// 短时间内多次变化只写最后一次; io 线程只更新内存。
#pragma once

#include "utilxx_base/json.h"
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace agentxx {
namespace control {

/// 一个进程 agent 端的身份
struct RuntimeIdentity {
    /// `ax-` + 8 位十六进制, 进程存活期内不变
    std::string runtimeId;
    /// 机器标识 (`utilxx::getDeviceId()`; 同一台机器相同)
    std::string deviceId;
    /// 给人看的名字 (主机名; 本轮不提供改名)
    std::string displayName;
    /// 会话工作目录 (命令行据此猜默认目标)
    std::string workDir;
    /// 运行形态: `tui` / `stdio` / `server`
    std::string mode;
    /// windows / linux / macos / android
    std::string platform;
    /// 软件版本 (`agentxx::kVersion`)
    std::string appVersion;
    /// 实际监听地址
    std::string httpAddress;
    /// 本机令牌 (只写注册文件, 不出现在 `/active` 与 TXT)
    std::string token;
    /// 能力声明 (`agent` / `sessions` / `models` / `mcp` / `events`)
    std::vector<std::string> capabilities;

    /// 进程号
    int32_t pid = 0;
    /// 局域网声明用的应用类型 (1 musicxx / 2 lumenxx / 3 agentxx)
    int appTypeId = 0;
    /// 控制面协议版本
    int controlProtocol = 0;
    /// 启动时间 (系统墙上时钟; 跨进程比较才对得上)
    int64_t startedAtMs = 0;
    /// 界面最后一次收到用户输入的时间 (0 = 从未收到)
    int64_t uiActiveMs = 0;
    /// 控制面端口 (0 = 还没监听)
    uint16_t httpPort = 0;
    /// 这个进程有没有可交互界面 (tui / stdio 且连着终端)
    bool hasUi = false;
};

/// 生成一枚新的 runtime ID (`ax-` + 8 位十六进制)
/// - 由系统随机数生成; 与注册目录里已有文件重名时调用方重试
std::string generateRuntimeId(std::string_view directory = {});

/// 生成指定字节数的十六进制随机串 (本机令牌用)
std::string generateHexToken(size_t bytes);

/// 当前平台名 (`windows` / `linux` / `macos` / `android`)
std::string currentPlatformName();

/// 主机名 (取不到时返回空串, 由调用方回落成 runtime ID)
std::string currentHostName();

/// 注册目录 (为空 = 读环境变量 `AGENTXX_RUNTIME_DIR`, 再不行用系统临时目录)
std::string runtimeDirPath(std::string_view override = {});

/// 注册文件路径 (`<dir>/<runtimeId>.json`)
std::string runtimeFilePath(std::string_view runtimeId, std::string_view directory = {});

/// 身份 ↔ JSON (注册文件内容)
utilxx_base::Json runtimeIdentityToJson(const RuntimeIdentity& identity);
std::optional<RuntimeIdentity> runtimeIdentityFromJson(const utilxx_base::Json& json);

/// 写注册文件 (目录与文件按 POSIX 0700 / 0600 创建并创建缺失的父目录)
/// - Windows 依赖 `%TEMP%` 的用户隔离, 不再单独设权限
bool writeRuntimeFile(const RuntimeIdentity& identity, std::string_view directory = {});

/// 删除注册文件 (不存在时返回 true)
bool removeRuntimeFile(std::string_view runtimeId, std::string_view directory = {});

/// 读取一个注册文件
std::optional<RuntimeIdentity> readRuntimeFile(std::string_view path);

/// 列出注册目录里的全部注册文件 (目录不存在时返回空)
/// - 返回值的第一项是文件路径, 便于调用方删除过期文件
std::vector<std::pair<std::string, RuntimeIdentity>>
    listRuntimeFiles(std::string_view directory = {});

/// 进程是否还活着
/// - POSIX: `kill(pid, 0)`; Windows: `OpenProcess` + `GetExitCodeProcess`
bool isProcessAlive(int32_t pid);

/// 注册文件是否过期
/// - `pid` 已不存在 → 过期
/// - 启动时间早于 7 天前 → 过期 (处理 pid 被复用的情况)
/// - `nowMs` 为系统墙上时钟毫秒
bool isRuntimeFileStale(const RuntimeIdentity& identity, int64_t nowMs);

/// 当前系统墙上时钟 (毫秒)
int64_t nowUnixMs();

/// 身份证持有者: 内存里的身份 + 一条按需写盘的写线程
///
/// 线程约定:
/// - [start] / [stop] 可在任意线程调用
/// - 各 `set*` / `touch*` 可在任意线程调用 (只改内存并唤醒写线程)
/// - [snapshot] 返回拷贝, 调用方拿到的不会在背后变化
class RuntimeRegistry {
public:

    RuntimeRegistry();
    ~RuntimeRegistry();

    RuntimeRegistry(const RuntimeRegistry&)            = delete;
    RuntimeRegistry& operator=(const RuntimeRegistry&) = delete;

    /// 开始写注册文件 (幂等): 内部启动写线程并立刻写一次
    void start(RuntimeIdentity identity);

    /// 停止写线程并删除注册文件 (幂等; 也由析构调用)
    void stop();

    bool started() const noexcept;

    /// 当前身份 (拷贝)
    RuntimeIdentity snapshot() const;

    /// runtime ID (未启动时为空串)
    std::string runtimeId() const;

    void setHttpEndpoint(std::string address, uint16_t port);
    void setMode(std::string mode);
    void setHasUi(bool hasUi);
    /// 界面收到一次用户输入: 刷新活跃时间并请求写盘 (写线程按 5 秒节流)
    void touchUiActive();
    void setCapabilities(std::vector<std::string> capabilities);

    /// 请求立刻写一次 (不阻塞调用方)
    void flush();

private:

    void writerLoop();
    void markDirty();
    void writeNow(const RuntimeIdentity& identity);

    mutable std::mutex      mutex_;
    std::condition_variable cv_;
    RuntimeIdentity         identity_;
    bool                    started_   = false;
    bool                    dirty_     = false;
    bool                    immediate_ = false;
    bool                    stopping_  = false;
    int64_t                 lastWriteMs_ = 0;
    std::thread             writer_;
    /// 最后一次写出的路径 (stop 时删它, 不用重新拼)
    std::string writtenPath_;
};

} // namespace control
} // namespace agentxx
