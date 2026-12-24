#include "agentxx/control/identity.h"

#include "agentxx/control/constants.h"
#include "agentxx/control/json_util.h"
#include "agentxx/version.h"
#include "utilxx/crypto.h"
#include "utilxx_base/env.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <system_error>

#if XX_IS_WIN_D
#include <windows.h>
#else
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace agentxx {
namespace control {

namespace fs = std::filesystem;

namespace {

/// 系统墙上时钟 (毫秒; 跨进程比较要用它, steady_clock 起点不保证一致)
int64_t wallClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()
    )
        .count();
}

/// 随机字节来源: random_device 在少数环境会抛异常, 退回时钟 + 计数器
void fillRandomBytes(uint8_t* out, size_t count) {
    static std::atomic<uint64_t> counter{0};
    bool                         ok = false;
    try {
        std::random_device rd;
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<uint8_t>(rd());
        }
        ok = true;
    } catch (...) {
        ok = false;
    }
    if (ok) {
        return;
    }
    const uint64_t seed = static_cast<uint64_t>(std::chrono::high_resolution_clock::now()
                                                    .time_since_epoch()
                                                    .count())
                          ^ (counter.fetch_add(1, std::memory_order_relaxed) << 32);
    for (size_t i = 0; i < count; ++i) {
        out[i] = static_cast<uint8_t>((seed >> ((i % 8) * 8)) & 0xFFu);
    }
}

std::string hexEncode(const uint8_t* data, size_t count) {
    static const char* kHex = "0123456789abcdef";
    std::string        out;
    out.reserve(count * 2);
    for (size_t i = 0; i < count; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

/// 建目录并尽量收紧权限 (POSIX 0700; Windows 依赖 %TEMP% 的用户隔离)
bool ensureDirectory(const fs::path& dir) {
    std::error_code ec;
    if (dir.empty()) {
        return false;
    }
    fs::create_directories(dir, ec);
    if (ec) {
        XX_LOGW("[control] create runtime dir failed: {} ({})", dir.generic_string(), ec.message());
        return false;
    }
#if !XX_IS_WIN_D
    ::chmod(dir.c_str(), 0700);
#endif
    return true;
}

#if !XX_IS_WIN_D
void setFilePermission600(const fs::path& file) {
    ::chmod(file.c_str(), 0600);
}
#else
void setFilePermission600(const fs::path& /*file*/) {}
#endif

} // namespace

// ---------------------------------------------------------------------------
// 基础取值
// ---------------------------------------------------------------------------

int64_t nowUnixMs() {
    return wallClockMs();
}

std::string generateHexToken(size_t bytes) {
    std::vector<uint8_t> buf(bytes == 0 ? 1 : bytes);
    fillRandomBytes(buf.data(), buf.size());
    return hexEncode(buf.data(), buf.size());
}

std::string generateRuntimeId(std::string_view directory) {
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint8_t bytes[4];
        fillRandomBytes(bytes, sizeof(bytes));
        std::string id{kRuntimeIdPrefix};
        id += hexEncode(bytes, sizeof(bytes));
        if (directory.empty() || !fs::exists(runtimeFilePath(id, directory))) {
            return id;
        }
    }
    // 连续 16 次重名 (实际不会发生): 退回时间戳, 至少保证唯一
    uint8_t fallback[4];
    const auto now = static_cast<uint64_t>(wallClockMs());
    for (size_t i = 0; i < 4; ++i) {
        fallback[i] = static_cast<uint8_t>((now >> (i * 8)) & 0xFFu);
    }
    std::string id{kRuntimeIdPrefix};
    id += hexEncode(fallback, sizeof(fallback));
    return id;
}

std::string currentPlatformName() {
#if XX_IS_WIN_D
    return "windows";
#elif XX_IS_ANDROID_D
    return "android";
#elif XX_IS_MACOS_D || XX_IS_IOS_D
    return "macos";
#else
    return "linux";
#endif
}

std::string currentHostName() {
#if XX_IS_WIN_D
    char  buf[256] = {};
    DWORD size     = static_cast<DWORD>(sizeof(buf));
    if (::GetComputerNameA(buf, &size) && size > 0) {
        return std::string{buf, size};
    }
    return {};
#else
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) {
        return std::string{buf};
    }
    return {};
#endif
}

// ---------------------------------------------------------------------------
// 路径
// ---------------------------------------------------------------------------

std::string runtimeDirPath(std::string_view override) {
    if (!override.empty()) {
        return fs::path{override}.lexically_normal().generic_string();
    }
    if (auto envDir = utilxx_base::getEnv(std::string{kRuntimeDirEnv});
        envDir.has_value() && !envDir->empty()) {
        return fs::path{*envDir}.lexically_normal().generic_string();
    }
    std::error_code ec;
    auto            temp = fs::temp_directory_path(ec);
    if (ec || temp.empty()) {
        temp = fs::current_path(ec);
        if (ec) {
            return std::string{kRuntimeDirName};
        }
    }
    return (temp / std::string{kRuntimeDirName}).lexically_normal().generic_string();
}

std::string runtimeFilePath(std::string_view runtimeId, std::string_view directory) {
    return (fs::path{runtimeDirPath(directory)} / (std::string{runtimeId} + std::string{kRuntimeFileSuffix}))
        .lexically_normal()
        .generic_string();
}

// ---------------------------------------------------------------------------
// JSON 编解码
// ---------------------------------------------------------------------------

utilxx_base::Json runtimeIdentityToJson(const RuntimeIdentity& identity) {
    utilxx_base::Json j = utilxx_base::Json::object();
    j["runtimeId"]       = identity.runtimeId;
    j["deviceId"]        = identity.deviceId;
    j["displayName"]     = identity.displayName;
    j["workDir"]         = identity.workDir;
    j["mode"]            = identity.mode;
    j["platform"]        = identity.platform;
    j["appVersion"]      = identity.appVersion;
    j["httpAddress"]     = identity.httpAddress;
    j["token"]           = identity.token;
    j["pid"]             = identity.pid;
    j["appTypeId"]       = identity.appTypeId;
    j["controlProtocol"] = identity.controlProtocol;
    j["startedAtMs"]     = identity.startedAtMs;
    j["uiActiveMs"]      = identity.uiActiveMs;
    j["httpPort"]        = static_cast<int>(identity.httpPort);
    j["hasUi"]           = identity.hasUi;
    j["capabilities"]    = utilxx_base::Json::array();
    for (const auto& cap : identity.capabilities) {
        j["capabilities"].push_back(cap);
    }
    return j;
}

namespace {

std::string jsonString(const utilxx_base::Json& j, std::string_view key) {
    auto it = j.find(std::string{key});
    if (it == j.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

int64_t jsonInt(const utilxx_base::Json& j, std::string_view key, int64_t fallback = 0) {
    auto it = j.find(std::string{key});
    if (it == j.end() || !it->is_number()) {
        return fallback;
    }
    return it->get<int64_t>();
}

bool jsonBool(const utilxx_base::Json& j, std::string_view key, bool fallback = false) {
    auto it = j.find(std::string{key});
    if (it == j.end() || !it->is_boolean()) {
        return fallback;
    }
    return it->get<bool>();
}

} // namespace

std::optional<RuntimeIdentity> runtimeIdentityFromJson(const utilxx_base::Json& json) {
    if (!json.is_object()) {
        return std::nullopt;
    }
    RuntimeIdentity identity;
    identity.runtimeId       = jsonString(json, "runtimeId");
    identity.deviceId        = jsonString(json, "deviceId");
    identity.displayName     = jsonString(json, "displayName");
    identity.workDir         = jsonString(json, "workDir");
    identity.mode            = jsonString(json, "mode");
    identity.platform        = jsonString(json, "platform");
    identity.appVersion      = jsonString(json, "appVersion");
    identity.httpAddress     = jsonString(json, "httpAddress");
    identity.token           = jsonString(json, "token");
    identity.pid             = static_cast<int32_t>(jsonInt(json, "pid"));
    identity.appTypeId       = static_cast<int>(jsonInt(json, "appTypeId", kAppTypeAgentxx));
    identity.controlProtocol = static_cast<int>(jsonInt(json, "controlProtocol", kControlProtocolVersion));
    identity.startedAtMs     = jsonInt(json, "startedAtMs");
    identity.uiActiveMs      = jsonInt(json, "uiActiveMs");
    identity.httpPort        = static_cast<uint16_t>(jsonInt(json, "httpPort"));
    identity.hasUi           = jsonBool(json, "hasUi");
    if (auto it = json.find("capabilities"); it != json.end() && it->is_array()) {
        for (const auto& item : *it) {
            if (item.is_string()) {
                identity.capabilities.push_back(item.get<std::string>());
            }
        }
    }
    if (identity.runtimeId.empty()) {
        return std::nullopt;
    }
    return identity;
}

// ---------------------------------------------------------------------------
// 注册文件读写
// ---------------------------------------------------------------------------

bool writeRuntimeFile(const RuntimeIdentity& identity, std::string_view directory) {
    if (identity.runtimeId.empty()) {
        return false;
    }
    const auto dir = fs::path{runtimeDirPath(directory)};
    if (!ensureDirectory(dir)) {
        return false;
    }
    const auto path = runtimeFilePath(identity.runtimeId, directory);
    // 先写临时文件再改名: 读方永远看不到写了一半的内容
    const auto tmpPath = path + ".tmp";
    const auto text    = runtimeIdentityToJson(identity).dump();
    {
        std::ofstream out{tmpPath, std::ios::binary | std::ios::trunc};
        if (!out) {
            XX_LOGW("[control] open runtime file failed: {}", tmpPath);
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out.good()) {
            XX_LOGW("[control] write runtime file failed: {}", tmpPath);
            return false;
        }
    }
    setFilePermission600(tmpPath);
    std::error_code ec;
    fs::rename(tmpPath, path, ec);
    if (ec) {
        // 目标被占用 (Windows 上另一个进程正在读) 时退回直接覆盖
        fs::remove(tmpPath, ec);
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        if (!out) {
            XX_LOGW("[control] write runtime file failed: {}", path);
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out.good()) {
            return false;
        }
    }
    setFilePermission600(path);
    return true;
}

bool removeRuntimeFile(std::string_view runtimeId, std::string_view directory) {
    if (runtimeId.empty()) {
        return true;
    }
    std::error_code ec;
    fs::remove(runtimeFilePath(runtimeId, directory), ec);
    return !ec;
}

std::optional<RuntimeIdentity> readRuntimeFile(std::string_view path) {
    std::ifstream in{std::string{path}, std::ios::binary};
    if (!in) {
        return std::nullopt;
    }
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (text.empty()) {
        return std::nullopt;
    }
    auto parsed = parseJsonSafe(text);
    if (parsed.is_null()) {
        return std::nullopt;
    }
    return runtimeIdentityFromJson(parsed);
}

std::vector<std::pair<std::string, RuntimeIdentity>> listRuntimeFiles(std::string_view directory) {
    std::vector<std::pair<std::string, RuntimeIdentity>> out;
    const auto                                           dir = runtimeDirPath(directory);
    std::error_code                                      ec;
    if (!fs::is_directory(dir, ec)) {
        return out;
    }
    for (const auto& entry : fs::directory_iterator{dir, ec}) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const auto name = entry.path().filename().generic_string();
        if (!name.ends_with(std::string{kRuntimeFileSuffix})) {
            continue;
        }
        if (name.ends_with(".tmp" + std::string{kRuntimeFileSuffix})) {
            continue;
        }
        auto identity = readRuntimeFile(entry.path().generic_string());
        if (!identity.has_value()) {
            continue;
        }
        out.emplace_back(entry.path().generic_string(), std::move(*identity));
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.second.startedAtMs < b.second.startedAtMs;
    });
    return out;
}

bool isProcessAlive(int32_t pid) {
    if (pid <= 0) {
        return false;
    }
#if XX_IS_WIN_D
    HANDLE handle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        // 打不开可能是权限不足 (别的用户), 这种进程确实在跑; 只把"确实不存在"当死
        return ::GetLastError() != ERROR_INVALID_PARAMETER;
    }
    DWORD exitCode = 0;
    bool  alive    = ::GetExitCodeProcess(handle, &exitCode) != 0 && exitCode == STILL_ACTIVE;
    ::CloseHandle(handle);
    return alive;
#else
    return ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool isRuntimeFileStale(const RuntimeIdentity& identity, int64_t nowMs) {
    if (!isProcessAlive(identity.pid)) {
        return true;
    }
    if (identity.startedAtMs > 0 && nowMs > identity.startedAtMs
        && nowMs - identity.startedAtMs > kRuntimeFileMaxAgeMs) {
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// RuntimeRegistry
// ---------------------------------------------------------------------------

RuntimeRegistry::RuntimeRegistry() = default;

RuntimeRegistry::~RuntimeRegistry() {
    stop();
}

bool RuntimeRegistry::started() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_;
}

void RuntimeRegistry::start(RuntimeIdentity identity) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) {
            identity_ = std::move(identity);
            dirty_    = true;
            cv_.notify_all();
            return;
        }
        identity_    = std::move(identity);
        started_     = true;
        stopping_    = false;
        dirty_       = true;
        immediate_   = true;
        lastWriteMs_ = 0;
    }
    writer_ = std::thread([this]() {
        writerLoop();
    });
    cv_.notify_all();
}

void RuntimeRegistry::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            return;
        }
        stopping_ = true;
    }
    cv_.notify_all();
    if (writer_.joinable()) {
        writer_.join();
    }
    std::string id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        id       = identity_.runtimeId;
        started_ = false;
    }
    removeRuntimeFile(id);
    std::lock_guard<std::mutex> lock(mutex_);
    writtenPath_.clear();
}

RuntimeIdentity RuntimeRegistry::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return identity_;
}

std::string RuntimeRegistry::runtimeId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return identity_.runtimeId;
}

void RuntimeRegistry::setHttpEndpoint(std::string address, uint16_t port) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_.httpAddress = std::move(address);
        identity_.httpPort    = port;
    }
    flush();
}

void RuntimeRegistry::setMode(std::string mode) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_.mode = std::move(mode);
    }
    flush();
}

void RuntimeRegistry::setHasUi(bool hasUi) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_.hasUi = hasUi;
        if (hasUi && identity_.uiActiveMs == 0) {
            // 界面就绪时先写一次: 刚打开的终端也算"用户可能正在这里"
            identity_.uiActiveMs = wallClockMs();
        }
    }
    flush();
}

void RuntimeRegistry::touchUiActive() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_.uiActiveMs = wallClockMs();
        dirty_               = true;
    }
    cv_.notify_all();
}

void RuntimeRegistry::setCapabilities(std::vector<std::string> capabilities) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        identity_.capabilities = std::move(capabilities);
    }
    flush();
}

void RuntimeRegistry::flush() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dirty_     = true;
        immediate_ = true;
    }
    cv_.notify_all();
}

void RuntimeRegistry::writerLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        if (!dirty_) {
            cv_.wait_for(lock, std::chrono::milliseconds{500});
            continue;
        }
        const int64_t now      = wallClockMs();
        const int64_t minGapMs = kUiActiveWriteThrottleMs;
        // 立即写: 关键字段变化 (端口/形态/能力) 不能等节流窗口
        // 按节流写: 界面活跃时间这类高频变化, 写太勤没有意义
        if (!immediate_ && lastWriteMs_ != 0 && now - lastWriteMs_ < minGapMs) {
            const auto waitMs = std::chrono::milliseconds{minGapMs - (now - lastWriteMs_)};
            cv_.wait_for(lock, waitMs);
            continue;
        }
        RuntimeIdentity copy = identity_;
        dirty_               = false;
        immediate_           = false;
        lastWriteMs_         = now;
        lock.unlock();
        writeNow(copy);
        lock.lock();
    }
    // 收尾: 有未写的变化就再写一次 (stop() 随后删文件, 这里只保证最后一次内容写入磁盘)
    if (dirty_) {
        RuntimeIdentity copy = identity_;
        lock.unlock();
        writeNow(copy);
        lock.lock();
    }
}

void RuntimeRegistry::markDirty() {
    std::lock_guard<std::mutex> lock(mutex_);
    dirty_ = true;
}

void RuntimeRegistry::writeNow(const RuntimeIdentity& identity) {
    if (writeRuntimeFile(identity)) {
        std::lock_guard<std::mutex> lock(mutex_);
        writtenPath_ = runtimeFilePath(identity.runtimeId);
    } else {
        XX_LOGW("[control] write runtime registry file failed (runtimeId={})", identity.runtimeId);
    }
}

} // namespace control
} // namespace agentxx
