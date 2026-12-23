#include "mediaxx_library.h"

#include "utilxx_base/string_util.h"

#include <filesystem>
#include <functional>
#include <utility>

#if XX_IS_WIN_D
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

namespace agentxx_mediaxx {

namespace {

#if XX_IS_WIN_D
std::string winErrorText(unsigned long code) {
    char*  buffer = nullptr;
    const auto len = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        code,
        0,
        reinterpret_cast<wchar_t*>(&buffer),
        0,
        nullptr
    );
    std::string text;
    if (len > 0 && buffer != nullptr) {
        // 系统消息是宽字符: 转成 UTF-8, 顺带去掉尾部换行
        const std::wstring wide(reinterpret_cast<const wchar_t*>(buffer), len);
        std::string        utf8;
        const int          need = ::WideCharToMultiByte(
            CP_UTF8,
            0,
            wide.data(),
            static_cast<int>(wide.size()),
            nullptr,
            0,
            nullptr,
            nullptr
        );
        if (need > 0) {
            utf8.resize(static_cast<size_t>(need));
            ::WideCharToMultiByte(
                CP_UTF8,
                0,
                wide.data(),
                static_cast<int>(wide.size()),
                utf8.data(),
                need,
                nullptr,
                nullptr
            );
        }
        while (!utf8.empty() && (utf8.back() == '\r' || utf8.back() == '\n' || utf8.back() == ' ')) {
            utf8.pop_back();
        }
        text = std::move(utf8);
    }
    if (buffer != nullptr) {
        ::LocalFree(buffer);
    }
    if (text.empty()) {
        text = "error code " + std::to_string(code);
    }
    return text;
}
#endif

} // namespace

std::string_view fftoolsStatusName(int status) {
    switch (status) {
        case 0:
            return "ok";
        case 1:
            return "error";
        case 2:
            return "aborted";
        case -1:
            return "bad_args";
        case 255:
            return "canceled";
        default:
            return "unknown";
    }
}

MediaxxLibrary::~MediaxxLibrary() { unload(); }

bool MediaxxLibrary::complete() const noexcept {
    return executeFfmpeg != nullptr && executeFfprobe != nullptr && fftoolsCancel != nullptr
           && audioVisualization != nullptr && analyseAudioChorus != nullptr
           && analysePictureColor != nullptr && freeBuffer != nullptr;
}

void MediaxxLibrary::clearEntries() {
    executeFfmpeg       = nullptr;
    executeFfprobe      = nullptr;
    fftoolsCancel       = nullptr;
    audioVisualization  = nullptr;
    analyseAudioChorus  = nullptr;
    analysePictureColor = nullptr;
    freeBuffer          = nullptr;
}

bool MediaxxLibrary::load(std::string_view filePath, std::string& error) {
    if (loaded()) {
        return true;
    }
    error.clear();
    if (filePath.empty()) {
        error = "library path is empty";
        return false;
    }
    // 统一成绝对路径: Windows 下 LOAD_WITH_ALTERED_SEARCH_PATH 要求绝对路径,
    // 之后报错信息里的路径也便于排查
    const std::string absolute = utilxx_base::toCurrentSystemAbsolutePath(filePath);
    if (absolute.empty()) {
        error = "library path is invalid";
        return false;
    }
    if (!std::filesystem::exists(utilxx_base::utf8ToPath(absolute))) {
        error = "library file not found: " + absolute;
        return false;
    }

#if XX_IS_WIN_D
    // 用 LOAD_WITH_ALTERED_SEARCH_PATH: 先搜库自己所在目录, 再按系统顺序,
    // 这样库同目录的依赖也能找到 (插件目录不在默认搜索路径里)
    HMODULE module = ::LoadLibraryExW(
        utilxx_base::utf8ToPath(absolute).c_str(),
        nullptr,
        LOAD_WITH_ALTERED_SEARCH_PATH
    );
    if (module == nullptr) {
        error = "cannot load `" + absolute + "`: " + winErrorText(::GetLastError());
        return false;
    }
    handle_ = reinterpret_cast<void*>(module);

    auto bind = [module](const char* name) -> void* {
        return reinterpret_cast<void*>(::GetProcAddress(module, name));
    };
#else
    void* module = ::dlopen(absolute.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (module == nullptr) {
        const char* why = ::dlerror();
        error = "cannot load `" + absolute + "`: " + (why != nullptr ? std::string{why}
                                                                     : std::string{"unknown error"});
        return false;
    }
    handle_ = module;

    auto bind = [module](const char* name) -> void* {
        return ::dlsym(module, name);
    };
#endif

    std::string missing;
    auto        take = [&missing, &bind](const char* name, auto& target) {
        target = reinterpret_cast<std::decay_t<decltype(target)>>(bind(name));
        if (target == nullptr) {
            if (!missing.empty()) {
                missing += ", ";
            }
            missing += name;
        }
    };
    take("mediaxx_execute_ffmpeg", executeFfmpeg);
    take("mediaxx_execute_ffprobe", executeFfprobe);
    take("mediaxx_execute_fftools_cancel", fftoolsCancel);
    take("mediaxx_get_audio_visualization", audioVisualization);
    take("mediaxx_analyse_audio_chorus", analyseAudioChorus);
    take("mediaxx_analyse_picture_color", analysePictureColor);
    take("mediaxx_free", freeBuffer);

    if (!missing.empty()) {
        // 少入口的老库不能继续用: 卸载后按"版本不匹配"报错, 以免调用处逐个判空
        error = "`" + absolute + "` is missing exports: " + missing;
        unload();
        return false;
    }
#if XX_IS_WIN_D
    // fftools 执行权: 同一个进程里的插件实例 (agent / client) 共用一份库的全局状态,
    // 用名字带库路径与进程号的系统互斥量让它们排队进库
    {
        const std::string gateName
            = "Local\\agentxx_mediaxx_fftools_" + std::to_string(::GetCurrentProcessId()) + "_"
              + std::to_string(std::hash<std::string>{}(absolute));
        HANDLE gate = ::CreateMutexW(
            nullptr,
            FALSE,
            utilxx_base::utf8ToPath(gateName).c_str()
        );
        if (gate != nullptr) {
            fftoolsGate_ = gate;
        }
    }
#endif
    path_ = absolute;
    return true;
}

bool MediaxxLibrary::acquireFftools(int waitMs) {
#if XX_IS_WIN_D
    if (fftoolsGate_ == nullptr) {
        return true;
    }
    const DWORD wait = waitMs < 0 ? INFINITE : static_cast<DWORD>(waitMs);
    const DWORD r    = ::WaitForSingleObject(static_cast<HANDLE>(fftoolsGate_), wait);
    // WAIT_ABANDONED: 上一个持有者没释放就退出了, 互斥量现在归我们
    return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
#else
    (void)waitMs;
    return true;
#endif
}

void MediaxxLibrary::releaseFftools() {
#if XX_IS_WIN_D
    if (fftoolsGate_ != nullptr) {
        ::ReleaseMutex(static_cast<HANDLE>(fftoolsGate_));
    }
#endif
}

void MediaxxLibrary::unload() {
    clearEntries();
    path_.clear();
#if XX_IS_WIN_D
    if (fftoolsGate_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(fftoolsGate_));
        fftoolsGate_ = nullptr;
    }
#endif
    if (handle_ == nullptr) {
        return;
    }
#if XX_IS_WIN_D
    ::FreeLibrary(reinterpret_cast<HMODULE>(handle_));
#else
    ::dlclose(handle_);
#endif
    handle_ = nullptr;
}

} // namespace agentxx_mediaxx
