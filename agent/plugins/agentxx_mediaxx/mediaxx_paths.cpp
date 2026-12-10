#include "mediaxx_paths.h"

#include "utilxx_base/string_util.h"

#include <algorithm>
#include <filesystem>

#if XX_IS_WIN_D
#  include <windows.h>
#elif XX_IS_LINUX_D
#  include <unistd.h>
#endif

namespace agentxx_mediaxx {

namespace {

#if XX_IS_WIN_D
constexpr std::string_view kFfmpegName  = "ffmpeg.exe";
constexpr std::string_view kFfprobeName = "ffprobe.exe";
constexpr std::string_view kLibraryName = "libmediaxx.dll";
#elif XX_IS_MACOS_D || XX_IS_IOS_D
constexpr std::string_view kFfmpegName  = "ffmpeg";
constexpr std::string_view kFfprobeName = "ffprobe";
constexpr std::string_view kLibraryName = "libmediaxx.dylib";
#else
constexpr std::string_view kFfmpegName  = "ffmpeg";
constexpr std::string_view kFfprobeName = "ffprobe";
constexpr std::string_view kLibraryName = "libmediaxx.so";
#endif

std::filesystem::path toPath(std::string_view utf8) {
    return utilxx_base::utf8ToPath(utf8);
}

std::string toUtf8(const std::filesystem::path& path) {
    return utilxx_base::pathToUtf8Generic(path);
}

bool isFile(std::string_view utf8Path) {
    if (utf8Path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(toPath(utf8Path), ec);
}

bool isDirectory(std::string_view utf8Path) {
    if (utf8Path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(toPath(utf8Path), ec);
}

/// dir + name; dir 为空时返回空串
std::string joinPath(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return {};
    }
    std::filesystem::path base = toPath(dir);
    base /= toPath(name);
    return toUtf8(base.lexically_normal());
}

/// 绝对化: 空串原样返回; 相对路径按进程当前目录展开
std::string absolutePath(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    return utilxx_base::toCurrentSystemAbsolutePath(path);
}

} // namespace

std::string executableDir() {
#if XX_IS_WIN_D
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return {};
        }
        if (len < buffer.size()) {
            buffer.resize(len);
            break;
        }
        // 缓冲区不够: 翻倍重试 (路径被截断时 Windows 返回的长度等于缓冲区大小)
        buffer.resize(buffer.size() * 2);
    }
    const auto path = std::filesystem::path(buffer).parent_path();
    return toUtf8(path);
#elif XX_IS_LINUX_D
    std::string buffer(4096, '\0');
    for (;;) {
        const auto len = ::readlink("/proc/self/exe", buffer.data(), buffer.size());
        if (len <= 0) {
            return {};
        }
        if (static_cast<size_t>(len) < buffer.size()) {
            buffer.resize(static_cast<size_t>(len));
            break;
        }
        buffer.resize(buffer.size() * 2);
    }
    return toUtf8(std::filesystem::path(buffer).parent_path());
#else
    // macOS 等平台取自身路径的接口各不相同, 这里交给"插件目录"那几项
    return {};
#endif
}

std::string pluginDirOf(std::string_view pluginPath) {
    if (pluginPath.empty()) {
        return {};
    }
    // 形如 `builtin://agentxx_mediaxx` 的路径不在文件系统里
    if (pluginPath.find("://") != std::string_view::npos) {
        return {};
    }
    if (isDirectory(pluginPath)) {
        return toUtf8(toPath(pluginPath).lexically_normal());
    }
    if (isFile(pluginPath)) {
        return toUtf8(toPath(pluginPath).parent_path().lexically_normal());
    }
    // 文件已经不在了 (只给了路径): 按扩展名猜它是不是文件
    const std::filesystem::path path = toPath(pluginPath);
    if (!path.has_extension()) {
        return toUtf8(path.lexically_normal());
    }
    return toUtf8(path.parent_path().lexically_normal());
}

MediaxxLocation resolveLocation(const MediaxxConfig& config, std::string_view pluginPath) {
    MediaxxLocation location;
    location.pluginDir = pluginDirOf(pluginPath);

    // 候选目录: 保持顺序, 去掉重复与空项
    std::vector<std::string> candidates;
    auto                     addCandidate = [&candidates](std::string dir) {
        if (dir.empty()) {
            return;
        }
        const std::string normalized = toUtf8(toPath(dir).lexically_normal());
        if (std::find(candidates.begin(), candidates.end(), normalized) == candidates.end()) {
            candidates.push_back(normalized);
        }
    };

    if (!config.binDir.empty()) {
        addCandidate(absolutePath(config.binDir));
    }
    if (!location.pluginDir.empty()) {
        addCandidate(joinPath(location.pluginDir, "bin"));
        addCandidate(location.pluginDir);
    }
    const std::string execDir = executableDir();
    if (!execDir.empty()) {
        addCandidate(joinPath(execDir, "plugins/agentxx_mediaxx/bin"));
        addCandidate(execDir);
    }

    // 显式指定的动态库优先; 相对路径按当前目录展开
    const std::string explicitLibrary = absolutePath(config.libraryFile);

    // 逐个目录打分: 三个文件都在就立即采用, 否则记住命中最多的那个
    int bestScore = 0;
    for (const auto& dir : candidates) {
        location.searched.push_back(dir);
        if (!isDirectory(dir)) {
            continue;
        }
        const std::string ffmpeg  = joinPath(dir, kFfmpegName);
        const std::string ffprobe = joinPath(dir, kFfprobeName);
        const std::string library
            = explicitLibrary.empty() ? joinPath(dir, kLibraryName) : explicitLibrary;

        int score = 0;
        if (isFile(ffmpeg)) {
            ++score;
        }
        if (isFile(ffprobe)) {
            ++score;
        }
        if (isFile(library)) {
            ++score;
        }
        if (score == 0 || score <= bestScore) {
            continue;
        }
        bestScore             = score;
        location.binDir       = dir;
        location.ffmpegPath   = isFile(ffmpeg) ? ffmpeg : std::string{};
        location.ffprobePath  = isFile(ffprobe) ? ffprobe : std::string{};
        location.libraryPath  = isFile(library) ? library : std::string{};
        if (score == 3) {
            break;
        }
    }

    // 显式给了库路径但哪个目录都没命中时, 仍然把库路径留着 (调用方据此报错更准确)
    if (location.libraryPath.empty() && isFile(explicitLibrary)) {
        location.libraryPath = explicitLibrary;
    }
    return location;
}

std::string describeMissing(const MediaxxLocation& location) {
    std::string text = "mediaxx binaries were not found (need ";
    text += std::string{kFfmpegName};
    text += ", ";
    text += std::string{kFfprobeName};
    text += ", ";
    text += std::string{kLibraryName};
    text += " in one directory)";
    if (!location.searched.empty()) {
        text += "; searched: ";
        for (size_t i = 0; i < location.searched.size(); ++i) {
            if (i > 0) {
                text += ", ";
            }
            text += location.searched[i];
        }
    }
    if (!location.binDir.empty()) {
        text += "; best match: " + location.binDir;
        if (location.ffmpegPath.empty()) {
            text += " (missing " + std::string{kFfmpegName} + ")";
        }
        if (location.ffprobePath.empty()) {
            text += " (missing " + std::string{kFfprobeName} + ")";
        }
        if (location.libraryPath.empty()) {
            text += " (missing " + std::string{kLibraryName} + ")";
        }
    }
    return text;
}

} // namespace agentxx_mediaxx
