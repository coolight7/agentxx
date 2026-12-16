#include "agentxx/control/uri_scheme.h"
#include "utilxx_base/log.h"
#include "fmt/format.h"
#include <filesystem>
#include <system_error>

#if XX_IS_WIN_D
#include <windows.h>
#elif XX_IS_LINUX_D
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#else
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#endif

namespace agentxx {
namespace control {

namespace fs = std::filesystem;

namespace {

#if XX_IS_WIN_D
constexpr wchar_t kProtocolKey[] = L"Software\\Classes\\agentxx";
constexpr wchar_t kCommandKey[]  = L"Software\\Classes\\agentxx\\shell\\open\\command";
constexpr wchar_t kIconKey[]     = L"Software\\Classes\\agentxx\\DefaultIcon";

std::wstring toWide(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int need = ::MultiByteToWideChar(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0
    );
    if (need <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(need), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        out.data(),
        need
    );
    return out;
}

std::string toUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int need = ::WideCharToMultiByte(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0,
        nullptr,
        nullptr
    );
    if (need <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(need), '\0');
    ::WideCharToMultiByte(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        out.data(),
        need,
        nullptr,
        nullptr
    );
    return out;
}

/// 写一个 REG_SZ 值 (项不存在时连同父项一起创建)
bool setValue(std::wstring_view subKey, std::wstring_view name, std::wstring_view value) {
    HKEY       key     = nullptr;
    const auto keyName = std::wstring{subKey};
    const LONG created = ::RegCreateKeyExW(
        HKEY_CURRENT_USER,
        keyName.c_str(),
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_WRITE,
        nullptr,
        &key,
        nullptr
    );
    if (created != ERROR_SUCCESS) {
        return false;
    }
    const auto  valueName = std::wstring{name};
    const DWORD bytes     = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    const LONG  written   = ::RegSetValueExW(
        key,
        valueName.c_str(),
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(value.data()),
        bytes
    );
    ::RegCloseKey(key);
    return written == ERROR_SUCCESS;
}

/// 读一个 REG_SZ 值 (不存在时返回空串)
std::wstring queryValue(std::wstring_view subKey, std::wstring_view name) {
    HKEY       key     = nullptr;
    const auto keyName = std::wstring{subKey};
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, keyName.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return {};
    }
    const auto valueName = std::wstring{name};
    DWORD      type      = 0;
    DWORD      size      = 0;
    std::wstring out;
    if (::RegQueryValueExW(key, valueName.c_str(), nullptr, &type, nullptr, &size)
            == ERROR_SUCCESS
        && type == REG_SZ && size > 0) {
        out.resize(size / sizeof(wchar_t));
        if (::RegQueryValueExW(
                key,
                valueName.c_str(),
                nullptr,
                &type,
                reinterpret_cast<BYTE*>(out.data()),
                &size
            )
            != ERROR_SUCCESS) {
            out.clear();
        } else {
            while (!out.empty() && out.back() == L'\0') {
                out.pop_back();
            }
        }
    }
    ::RegCloseKey(key);
    return out;
}
#endif

#if XX_IS_LINUX_D
/// desktop 文件路径 (`XDG_DATA_HOME` 缺省时用 `~/.local/share`)
std::string desktopFilePath() {
    if (const char* dataHome = std::getenv("XDG_DATA_HOME"); dataHome != nullptr && *dataHome) {
        return fmt::format("{}/applications/agentxx-handler.desktop", dataHome);
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home) {
        return fmt::format("{}/.local/share/applications/agentxx-handler.desktop", home);
    }
    return {};
}

std::string desktopFileContent(std::string_view exePath) {
    return fmt::format(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=agentxx\n"
        "Comment=agentxx 深链接处理\n"
        "Exec={} cli open %u\n"
        "MimeType=x-scheme-handler/agentxx;\n"
        "NoDisplay=true\n"
        "Terminal=false\n",
        exePath
    );
}
#endif

/// 本进程认为应该注册的命令行 (空 = 本平台不注册)
std::string expectedCommandFor(std::string_view exePath) {
    if (exePath.empty()) {
        return {};
    }
#if XX_IS_WIN_D
    return fmt::format("\"{}\" cli open \"%1\"", exePath);
#elif XX_IS_LINUX_D
    return fmt::format("{} cli open %u", exePath);
#else
    return {};
#endif
}

} // namespace

std::string currentExecutablePath() {
#if XX_IS_WIN_D
    std::wstring    buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size()) {
            buf.resize(len);
            break;
        }
        // 缓冲不足 (长路径): 扩容重试
        buf.resize(buf.size() * 2);
    }
    return fs::path(buf).generic_string();
#elif XX_IS_MACOS_D
    // 终端程序没有 .app 包, 这里不需要链接处理器的可执行文件路径
    return {};
#elif XX_IS_LINUX_D
    std::error_code ec;
    auto            exe = fs::read_symlink("/proc/self/exe", ec);
    if (ec) {
        return {};
    }
    return exe.generic_string();
#else
    return {};
#endif
}

SchemeStatus schemeStatus(std::string_view exePath) {
    SchemeStatus status;
    const auto   exe = exePath.empty() ? currentExecutablePath() : std::string{exePath};
    status.expectedCommand = expectedCommandFor(exe);

#if XX_IS_WIN_D
    status.supported         = true;
    status.registeredCommand = toUtf8(queryValue(kCommandKey, L""));
    status.installed
        = !status.registeredCommand.empty() && status.registeredCommand == status.expectedCommand;
    if (status.installed) {
        status.detail = "HKCU\\Software\\Classes\\agentxx 已指向本可执行文件";
    } else if (status.registeredCommand.empty()) {
        status.detail = "未注册 (HKCU\\Software\\Classes\\agentxx 不存在)";
    } else {
        status.detail = "注册项指向别的可执行文件";
    }
#elif XX_IS_LINUX_D
    status.supported = true;
    const auto path  = desktopFilePath();
    if (path.empty()) {
        status.detail = "取不到 XDG_DATA_HOME / HOME, 无法定位 desktop 文件";
        return status;
    }
    std::error_code ec;
    status.installed = fs::is_regular_file(path, ec);
    if (status.installed) {
        status.registeredCommand = status.expectedCommand;
        status.detail            = fmt::format("desktop 文件已写入: {}", path);
    } else {
        status.detail = fmt::format("未注册 (缺少 {})", path);
    }
#else
    status.supported = false;
    status.detail
        = "本平台不注册链接处理器: 终端程序没有 .app 包, 系统不会把链接投给它";
#endif
    return status;
}

bool installScheme(std::string& error, std::string_view exePath) {
    error.clear();
    const auto status = schemeStatus(exePath);
    if (!status.supported) {
        error = status.detail;
        return false;
    }
    if (status.installed) {
        return true;
    }
#if XX_IS_WIN_D
    const auto wideExe = toWide(exePath.empty() ? currentExecutablePath() : std::string{exePath});
    if (wideExe.empty()) {
        error = "取不到本可执行文件路径";
        return false;
    }
    if (!setValue(kProtocolKey, L"", L"URL:agentxx protocol")
        || !setValue(kProtocolKey, L"URL Protocol", L"")) {
        error = "写 HKCU\\Software\\Classes\\agentxx 失败";
        return false;
    }
    if (!setValue(kIconKey, L"", wideExe + L",0")) {
        error = "写 DefaultIcon 失败";
        return false;
    }
    if (!setValue(kCommandKey, L"", toWide(status.expectedCommand))) {
        error = "写 shell\\open\\command 失败";
        return false;
    }
    // 资源管理器缓存了关联, 广播后才会重新读取
    ::SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"Software\\Classes"),
        SMTO_ABORTIFHUNG,
        3000,
        nullptr
    );
    return true;
#elif XX_IS_LINUX_D
    const auto path = desktopFilePath();
    if (path.empty()) {
        error = "取不到 XDG_DATA_HOME / HOME";
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        error = fmt::format("写入失败: {}", path);
        return false;
    }
    const auto content = desktopFileContent(
        exePath.empty() ? currentExecutablePath() : std::string{exePath}
    );
    const auto written = std::fwrite(content.data(), 1, content.size(), file);
    std::fclose(file);
    if (written != content.size()) {
        error = fmt::format("写入不完整: {}", path);
        return false;
    }
    // 让 xdg-mime 记住默认程序; 命令不在时只警告, desktop 文件本身仍然有效
    const int rc = std::system(
        "xdg-mime default agentxx-handler.desktop x-scheme-handler/agentxx "
        ">/dev/null 2>&1"
    );
    if (rc != 0) {
        XX_LOGW("[control] xdg-mime did not succeed (rc={}), the default program has to be picked manually in the desktop environment", rc);
    }
    return true;
#else
    error = status.detail;
    return false;
#endif
}

bool uninstallScheme(std::string& error) {
    error.clear();
#if XX_IS_WIN_D
    const LONG removed = ::RegDeleteTreeW(HKEY_CURRENT_USER, kProtocolKey);
    if (removed != ERROR_SUCCESS && removed != ERROR_FILE_NOT_FOUND) {
        error = fmt::format("删除注册表项失败 (错误码 {})", removed);
        return false;
    }
    ::SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"Software\\Classes"),
        SMTO_ABORTIFHUNG,
        3000,
        nullptr
    );
    return true;
#elif XX_IS_LINUX_D
    const auto path = desktopFilePath();
    if (path.empty()) {
        error = "取不到 XDG_DATA_HOME / HOME";
        return false;
    }
    std::error_code ec;
    fs::remove(path, ec);
    if (ec) {
        error = fmt::format("删除失败: {}", ec.message());
        return false;
    }
    return true;
#else
    error = "本平台不注册链接处理器";
    return false;
#endif
}

void ensureSchemeRegistered() {
    const auto status = schemeStatus();
    if (!status.supported) {
        XX_LOGI("[control] agentxx:// link handler: {}", status.detail);
        return;
    }
    if (status.installed) {
        XX_LOGD("[control] agentxx:// link handler is registered: {}", status.registeredCommand);
        return;
    }
    std::string error;
    if (!installScheme(error)) {
        XX_LOGW("[control] failed to register the agentxx:// link handler: {}", error);
        return;
    }
    XX_LOGI("[control] registered the agentxx:// link handler: {}", status.expectedCommand);
}

} // namespace control
} // namespace agentxx
