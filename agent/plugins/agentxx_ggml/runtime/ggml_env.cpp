#include "ggml_env.h"

#include "runtime/ggml_log.h"

#include "llama.h"
#include "ggml-backend.h"

#include <cstdio>
#include <string>

#if XX_IS_WIN_D
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <psapi.h>
#else
#  include <unistd.h>
#  include <fstream>
#endif

namespace agentxx_ggml {

GgmlEnv::~GgmlEnv() {
    if (logInstalled_) {
        clearGgmlLogSink(logState_);
    }
}

void GgmlEnv::ensureInitialized(const LogFn& log) {
    if (initialized_) {
        return;
    }
    // 后端注册会打 register_backend / register_device 两行，默认回调直接写 stderr；
    // 先换成插件日志，TUI 画面才不会被顶乱
    if (log) {
        installGgmlLogSink(logState_, log);
        logInstalled_ = true;
    }
    // llama_backend_init 会初始化时间函数与 f16 表，并在后端尚未加载时加载后端；
    // 重复调用不会再注册一遍。
    llama_backend_init();
    initialized_ = true;
}

std::vector<GgmlDevice> GgmlEnv::devices() const {
    std::vector<GgmlDevice> result;
    const size_t            count = ggml_backend_dev_count();
    result.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        ggml_backend_dev_t device = ggml_backend_dev_get(i);
        if (device == nullptr) {
            continue;
        }
        GgmlDevice info;
        info.name        = ggml_backend_dev_name(device) ? ggml_backend_dev_name(device) : "";
        info.description = ggml_backend_dev_description(device)
                               ? ggml_backend_dev_description(device)
                               : "";
        info.type = static_cast<int>(ggml_backend_dev_type(device));
        size_t freeBytes  = 0;
        size_t totalBytes = 0;
        ggml_backend_dev_memory(device, &freeBytes, &totalBytes);
        if (totalBytes > 0) {
            info.freeBytes  = static_cast<int64_t>(freeBytes);
            info.totalBytes = static_cast<int64_t>(totalBytes);
        }
        result.push_back(std::move(info));
    }
    return result;
}

bool GgmlEnv::hasGpu() const {
    for (const auto& device : devices()) {
        if (device.type == GGML_BACKEND_DEVICE_TYPE_GPU ||
            device.type == GGML_BACKEND_DEVICE_TYPE_IGPU) {
            return true;
        }
    }
    return false;
}

int64_t GgmlEnv::hostTotalBytes() {
#if XX_IS_WIN_D
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        return static_cast<int64_t>(status.ullTotalPhys);
    }
    return 0;
#else
    std::ifstream file("/proc/meminfo");
    std::string   key;
    int64_t       value = 0;
    std::string   unit;
    while (file >> key >> value >> unit) {
        if (key == "MemTotal:") {
            return value * 1024;
        }
        file.ignore(4096, '\n');
    }
    return 0;
#endif
}

int64_t GgmlEnv::hostAvailableBytes() {
#if XX_IS_WIN_D
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) != 0) {
        return static_cast<int64_t>(status.ullAvailPhys);
    }
    return 0;
#else
    std::ifstream file("/proc/meminfo");
    std::string   key;
    int64_t       value = 0;
    std::string   unit;
    while (file >> key >> value >> unit) {
        if (key == "MemAvailable:") {
            return value * 1024;
        }
        file.ignore(4096, '\n');
    }
    return GgmlEnv::hostTotalBytes() / 2;
#endif
}

int64_t GgmlEnv::processResidentBytes() {
#if XX_IS_WIN_D
    PROCESS_MEMORY_COUNTERS_EX counters{};
    if (K32GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
            sizeof(counters))
        != 0) {
        return static_cast<int64_t>(counters.WorkingSetSize);
    }
    return 0;
#else
    std::ifstream file("/proc/self/statm");
    long long     totalPages = 0;
    long long     residentPages = 0;
    if (file >> totalPages >> residentPages) {
        return static_cast<int64_t>(residentPages) * static_cast<int64_t>(sysconf(_SC_PAGESIZE));
    }
    return 0;
#endif
}

std::string GgmlEnv::summary() const {
    std::string text;
    for (const auto& device : devices()) {
        if (!text.empty()) {
            text += ", ";
        }
        text += device.name;
        if (!device.description.empty()) {
            text += " (";
            text += device.description;
            text += ")";
        }
        if (device.totalBytes > 0) {
            text += " ";
            text += std::to_string(device.totalBytes / (1024LL * 1024LL));
            text += "MB";
        }
    }
    if (text.empty()) {
        return "no ggml device";
    }
    return text;
}

} // namespace agentxx_ggml
