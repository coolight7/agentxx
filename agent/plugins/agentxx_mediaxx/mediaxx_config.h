/// 插件参数
///
/// 参数来自 yaml `plugin.list[].args` (整个实例一份), 挂载参数
/// (`plugin.mount[].args`) 可以再覆盖。写法与其它插件一致, 按用途分组:
///
/// ```yaml
/// plugin:
///   list:
///     - name: agentxx_mediaxx
///       args:
///         bin:
///           dir: "D:/tools/mediaxx"     # 不写就用插件目录下的 bin/
///           library: ""                 # 不写就在 bin 目录里找 libmediaxx.dll
///         output:
///           dir: ""                     # 频谱/波形默认写到插件数据目录的缓存下
///           max_chars: 30000            # ffmpeg stdout / stderr 单路保留的字符数
///         cancel:
///           poll_ms: 50                 # 取消检查间隔
///         wait:
///           timeout_ms: 1800000         # 单次调用的最长等待 (0 = 不限)
/// ```
#ifndef AGENTXX_MEDIAXX_CONFIG_H
#define AGENTXX_MEDIAXX_CONFIG_H

#include <string>
#include <string_view>

namespace agentxx_mediaxx {

struct MediaxxConfig {
    /// 存放 ffmpeg.exe / ffprobe.exe / libmediaxx.dll 的目录
    /// - 空 = 自动查找 (插件目录下的 bin/ → 插件目录 → 可执行文件目录)
    std::string binDir;
    /// libmediaxx 动态库文件; 空 = 在 [binDir] 里按平台文件名查找
    std::string libraryFile;
    /// 频谱 / 波形文件的默认写出根目录; 空 = `<插件数据目录>/cache/audio_visualization`
    std::string outputDir;
    /// ffmpeg / ffprobe 单路输出保留的字符数, 超出后截断并标注
    int maxOutputChars = 30000;
    /// 取消检查间隔 (毫秒)
    int cancelPollMs = 50;
    /// 单次调用的最长等待 (毫秒; 0 = 不限): 超过后不再等, 按超时失败返回
    int waitTimeoutMs = 30 * 60 * 1000;
};

/// 解析插件参数; 非法 JSON 只报错不抛异常 (其余字段保留默认值)
MediaxxConfig parseConfig(std::string_view json, std::string& error);

/// 把挂载参数覆盖到当前配置 (只覆盖出现的字段)
void applyConfigJson(std::string_view json, MediaxxConfig& config);

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_CONFIG_H */
