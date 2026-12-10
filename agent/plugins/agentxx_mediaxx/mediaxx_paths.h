/// 随插件分发的媒体程序位置解析
///
/// 三个文件要放在同一目录: `ffmpeg.exe` / `ffprobe.exe` 的导入表里有
/// `libmediaxx.dll`, 分开放时子进程会因找不到库而启动失败。
///
/// 查找顺序 (第一个命中的为准):
/// 1. 插件参数 `bin.dir`
/// 2. 插件文件所在目录下的 `bin/`
/// 3. 插件文件所在目录
/// 4. 可执行文件所在目录下的 `plugins/agentxx_mediaxx/bin/`
/// 5. 可执行文件所在目录
///
/// 第 4、5 项用于内置编译模式 (插件代码在 libagentxx 里, 没有自己的文件路径)。
#ifndef AGENTXX_MEDIAXX_PATHS_H
#define AGENTXX_MEDIAXX_PATHS_H

#include "mediaxx_config.h"

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_mediaxx {

/// 解析结果
struct MediaxxLocation {
    /// 插件文件所在目录 (取不到为空)
    std::string pluginDir;
    /// 实际采用的目录 (三个文件里命中至少一个时非空)
    std::string binDir;
    /// 三个文件的绝对路径, 未找到时为空
    std::string ffmpegPath;
    std::string ffprobePath;
    std::string libraryPath;
    /// 查过的目录 (未找到时写进错误信息, 省去用户猜路径)
    std::vector<std::string> searched;

    /// 三个文件都找到了
    bool complete() const noexcept {
        return !ffmpegPath.empty() && !ffprobePath.empty() && !libraryPath.empty();
    }
};

/// 解析位置 (幂等, 不访问网络)
MediaxxLocation resolveLocation(const MediaxxConfig& config, std::string_view pluginPath);

/// 插件路径所在的目录; `pluginPath` 是目录时返回它本身, 是文件时返回父目录
/// - 空串、`builtin://...` 这类非文件系统路径返回空串
std::string pluginDirOf(std::string_view pluginPath);

/// 当前可执行文件所在目录 (UTF-8, 无尾部分隔符; 取不到返回空串)
std::string executableDir();

/// 未找到时的说明: 列出查过的目录与缺哪些文件
std::string describeMissing(const MediaxxLocation& location);

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_PATHS_H */
