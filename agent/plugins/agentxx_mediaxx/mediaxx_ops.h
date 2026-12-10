/// libmediaxx 的六个操作
///
/// 这里只做"准备参数 → 调库 → 记录出参 → 组结果", 不关心线程与排队
/// (排队见 `mediaxx_worker.h`, 调用方在插件自己的排队线程上执行这些函数)。
///
/// 所有出参都由库用 `mediaxx_free` 分配, 这里统一经 `MediaxxLibrary::freeBuffer`
/// 释放: 库自带 CRT, 用本进程的 `free` 会崩。
#ifndef AGENTXX_MEDIAXX_OPS_H
#define AGENTXX_MEDIAXX_OPS_H

#include "mediaxx_library.h"
#include "mediaxx_worker.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_mediaxx {

/// ffmpeg / ffprobe 调用参数
struct FftoolsRequest {
    /// 命令行参数 (不含程序名; 首项以 `-` 开头时库自动补)
    std::vector<std::string> args;
    /// stdout / stderr 单路保留的字符数
    int maxOutputChars = 30000;
};

/// 执行一次 ffmpeg / ffprobe (ffmpeg 为 true 时调 `mediaxx_execute_ffmpeg`)
/// - 结果 JSON: `ok` / `statusCode` / `status` / `stdout` / `stderr` / 截断标记
/// - 库返回非 0 也是"调用成功、命令失败": `ok` 为 false, `text` 仍是结果 JSON
MediaxxOutcome runFftools(MediaxxLibrary& library, bool ffmpeg, const FftoolsRequest& request);

/// 音频频谱 / 波形
struct VisualizationData {
    /// 每帧 256 字节, 值 0~255 表示 -80~0 dB
    std::string spectrums;
    /// 每帧 1 字节 (RMS 响度)
    std::string waveform;
    size_t      bytesPerFrame = 256;
    /// 库的帧率 (10 帧/秒); 没有接口可取, 按库约定写死
    size_t framesPerSecond = 10;

    size_t frames() const noexcept {
        return bytesPerFrame == 0 ? 0 : spectrums.size() / bytesPerFrame;
    }
};

/// 只采集数据 (不写入文件); 成功返回 true
bool collectVisualization(
    MediaxxLibrary&       library,
    std::string_view      file,
    int                   maxDurationSeconds,
    VisualizationData&    out,
    std::string&          error
);

/// 可视化并把两份数据写到文件
struct VisualizationRequest {
    std::string file;
    /// 写出目录; 空 = 用 [defaultVisualizationDir]
    std::string outputDir;
    /// 只分析前 N 秒 (`<= 0` = 全曲)
    int maxDurationSeconds = 0;
};

/// 频谱 / 波形的默认写出根目录 (`<插件数据目录>/cache/audio_visualization`)
/// - 没配数据目录时返回空串, 由调用方报错
std::string defaultVisualizationDir(std::string_view dataDir);

MediaxxOutcome
    runAudioVisualization(MediaxxLibrary& library, const VisualizationRequest& request);

/// 副歌分析
struct ChorusRequest {
    /// 音频文件; 给了就先做可视化再分析
    std::string audioFile;
    /// 已有频谱文件 (每帧 256 字节); 与 [audioFile] 二选一
    std::string spectrumFile;
    /// 已有波形文件 (可选, 每帧 1 字节)
    std::string waveformFile;
    /// [audioFile] 模式下可视化的时长上限 (`<= 0` = 全曲)
    int maxDurationSeconds = 0;
    /// 时长 (毫秒); `<= 0` 时按帧数推算
    long long durationMs = 0;
    /// 分析参数 JSON (键名同库文档); 空 = 库默认值
    std::string configJson;
};

/// 分析副歌区间; 结果 JSON 原样来自库
MediaxxOutcome runAudioChorus(MediaxxLibrary& library, const ChorusRequest& request);

/// 图片主色分析 (按文件路径)
MediaxxOutcome runPictureColor(MediaxxLibrary& library, std::string_view file);

/// 读文件 (二进制); 失败时 `error` 给出原因
bool readBinaryFile(std::string_view file, std::string& out, std::string& error);

/// 给库返回的结果 JSON 补一个 `ok` 字段 (不是 JSON 对象时包一层 `result`)
std::string withOkField(std::string_view jsonText);

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_OPS_H */
