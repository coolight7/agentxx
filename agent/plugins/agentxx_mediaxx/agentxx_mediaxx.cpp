/// agentxx_mediaxx —— libmediaxx 媒体工具插件
///
/// 插件随自己分发三个文件 (`bin/` 下): `ffmpeg.exe`、`ffprobe.exe`、`libmediaxx.dll`。
/// 提供:
/// - 工具 `mediaxx_ffmpeg_path` / `mediaxx_ffprobe_path`: 两个可执行文件的绝对路径
///   (需要独立进程、进度输出时交给命令工具跑);
/// - 工具 `mediaxx_execute_ffmpeg` / `mediaxx_execute_ffprobe` / `mediaxx_cancel_ffmpeg`:
///   进程内调用 libmediaxx 的命令行入口, 取消走库自己的 fftools 取消;
/// - 工具 `mediaxx_audio_visualization` / `mediaxx_analyse_audio_chorus` /
///   `mediaxx_analyse_picture_color`: 频谱波形、副歌区间、封面主色;
/// - 功能埋点 `agentxx.agent.media.prepare` / `.media.detect`: 附件投递前的格式转换与
///   类型识别 (bmp 一类格式转 png、音频转 mp3、按内容识别 MIME);
/// - 同名的 8 条能力 (短名, 主程序补 `plugin.agentxx_mediaxx.`), 供其它插件与
///   脚本调用。能力与端无关: agent 入口与 client 入口都登记这 8 条 (工具 / 权限 /
///   附件埋点仍只在 agent 侧)。
///
/// 所有库调用都在插件自己的单线程队列上执行 (见 `mediaxx_worker.h`): libmediaxx
/// 的 ffmpeg 入口内部本来就串行, 同时进库还会互相改动 libav 的全局日志与输出流。
/// 插件执行线程只负责参数解析与注册, 阻塞等待发生在主程序工作池线程上。
///
/// 配置来自插件参数 (yaml `plugin.list[].args`), 挂载参数可覆盖, 见 `mediaxx_config.h`。
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "agentxx/plugin/api/agentxx_point_ids.h"
#include "agentxx/plugin/api/client_plugin_kit.h"
#include "utilxx_base/json.h"

#include "mediaxx_config.h"
#include "mediaxx_attachment.h"
#include "mediaxx_library.h"
#include "mediaxx_ops.h"
#include "mediaxx_paths.h"
#include "mediaxx_worker.h"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>

using namespace agentxx::plugin;

namespace {

constexpr std::string_view kPluginName = "agentxx_mediaxx";

constexpr std::string_view kToolFfmpegPath    = "mediaxx_ffmpeg_path";
constexpr std::string_view kToolFfprobePath   = "mediaxx_ffprobe_path";
constexpr std::string_view kToolExecuteFfmpeg = "mediaxx_execute_ffmpeg";
constexpr std::string_view kToolExecuteFfprobe = "mediaxx_execute_ffprobe";
constexpr std::string_view kToolCancel        = "mediaxx_cancel_ffmpeg";
constexpr std::string_view kToolVisualization = "mediaxx_audio_visualization";
constexpr std::string_view kToolChorus        = "mediaxx_analyse_audio_chorus";
constexpr std::string_view kToolPictureColor  = "mediaxx_analyse_picture_color";

// 能力用短名: 主程序按 `plugin.<插件 id>.<短名>` 补全并自行声明
constexpr std::string_view kCapFfmpegPath     = "ffmpeg_path";
constexpr std::string_view kCapFfprobePath    = "ffprobe_path";
constexpr std::string_view kCapExecuteFfmpeg  = "execute_ffmpeg";
constexpr std::string_view kCapExecuteFfprobe = "execute_ffprobe";
constexpr std::string_view kCapCancel         = "fftools_cancel";
constexpr std::string_view kCapVisualization  = "audio_visualization";
constexpr std::string_view kCapChorus         = "analyse_audio_chorus";
constexpr std::string_view kCapPictureColor   = "analyse_picture_color";

constexpr std::string_view kFfmpegPathDepict
    = "Return the absolute path of the ffmpeg executable that this plugin ships. Use it when "
      "ffmpeg must run as its own process (progress output, long jobs, piping through another "
      "tool) instead of the in-process mediaxx_execute_ffmpeg.";

constexpr std::string_view kFfprobePathDepict
    = "Return the absolute path of the ffprobe executable that this plugin ships. Use it when "
      "ffprobe must run as its own process instead of the in-process mediaxx_execute_ffprobe.";

constexpr std::string_view kExecuteFfmpegDepict
    = "Run ffmpeg inside the agent process through libmediaxx and return its stdout and stderr. "
      "Pass the command line arguments as an array, without the program name (a leading `-` is "
      "fine, the library adds `ffmpeg` itself). Writes to files: give absolute output paths and "
      "add `-y` to overwrite. A non-zero statusCode is a normal result: read stderr to fix the "
      "arguments. Calls from all sessions share one first-in-first-out queue.";

constexpr std::string_view kExecuteFfprobeDepict
    = "Run ffprobe inside the agent process through libmediaxx and return its stdout and stderr. "
      "Pass the command line arguments as an array, without the program name. A non-zero "
      "statusCode is a normal result: read stderr to fix the arguments. Calls share one "
      "first-in-first-out queue with ffmpeg.";

constexpr std::string_view kCancelDepict
    = "Ask libmediaxx to cancel the ffmpeg or ffprobe call that is currently running in this "
      "plugin. The canceled call ends with status 255; files it already wrote are kept and the "
      "caller must delete them. Calling it when nothing runs has no effect.";

constexpr std::string_view kVisualizationDepict
    = "Analyse an audio file and write its spectrum and waveform data to files: the spectrum has "
      "256 bytes per frame (0..255 maps -80..0 dB), the waveform has 1 byte per frame (RMS "
      "loudness), 10 frames per second. Returns the file paths, frame count and duration. Feed "
      "the files to mediaxx_analyse_audio_chorus, or read them with other tools; they are not "
      "returned inline because a song produces megabytes of data.";

constexpr std::string_view kChorusDepict
    = "Detect the chorus (the loudest, most repeated part) of a song. Give either an audio file "
      "(the plugin computes the spectrum first) or the spectrum/waveform files produced by "
      "mediaxx_audio_visualization. Returns JSON with sections (start/end in milliseconds, "
      "confidence, energy, repeat, similarity), totalDuration and analyseTimeMs; an empty "
      "sections array means the song has no chorus.";

constexpr std::string_view kPictureColorDepict
    = "Analyse the main colours of a picture file (cover art, screenshot) and return the "
      "library's JSON result.";

constexpr std::string_view kArgsArgDepict
    = "ffmpeg arguments as an array of strings, without the program name, e.g. "
      "[\"-i\", \"D:/in.mp3\", \"-y\", \"D:/out.wav\"]. Values are passed through unchanged.";

constexpr std::string_view kMaxOutputDepict
    = "Characters kept per stream (stdout and stderr). Default from plugin args `output.max_chars` "
      "(30000); the middle part is cut when the output is longer.";

constexpr std::string_view kFileDepict
    = "Path of the input file. Relative paths are resolved against the session working directory.";

constexpr std::string_view kOutputDirDepict
    = "Directory that receives the spectrum and waveform files. Default from plugin args "
      "`output.dir`, else the plugin data directory. Relative paths are resolved against the "
      "session working directory.";

constexpr std::string_view kMaxDurationDepict
    = "Only analyse the first N seconds; 0 (default) reads the whole file.";

constexpr std::string_view kAudioDepict
    = "Audio file to analyse. Give this or spectrums_file; with an audio file the plugin "
      "computes the spectrum itself.";

constexpr std::string_view kSpectrumsDepict
    = "Existing spectrum file written by mediaxx_audio_visualization (256 bytes per frame).";

constexpr std::string_view kWaveformDepict
    = "Existing waveform file written by mediaxx_audio_visualization (1 byte per frame). "
      "Optional; without it the library estimates loudness from the spectrum.";

constexpr std::string_view kDurationDepict
    = "Song duration in milliseconds; 0 (default) derives it from the frame count.";

constexpr std::string_view kChorusConfigDepict
    = "Analysis parameters as a JSON object (bandCount, hopFrames, windowFrames, "
      "minRepeatLagSeconds, segmentSimilarity, minSegmentSeconds, maxSegmentSeconds, "
      "mergeGapSeconds, maxSegments). Omit to use the library defaults.";

/// 插件实例状态 (多实例约定: 状态只放这里; agent / client 两端各有一份)
struct MediaxxInstance {
    std::mutex                                      configMutex;
    agentxx_mediaxx::MediaxxConfig                  config;
    std::string                                     pluginPath;
    std::string                                     dataDir;
    agentxx_mediaxx::MediaxxLocation                location;
    std::unique_ptr<agentxx_mediaxx::MediaxxLibrary> library;
    std::unique_ptr<agentxx_mediaxx::MediaxxWorker>  worker;
};

/// agent 侧上下文: 除状态外还提供工具 / 权限 / 埋点注册
struct MediaxxPluginCtx : public PluginBase, public MediaxxInstance {};

/// client 侧上下文: 只登记能力 (工具与埋点留在 agent 侧)
struct MediaxxClientCtx : public ClientPluginBase, public MediaxxInstance {};

namespace mx = agentxx_mediaxx;

template<typename Ctx>
mx::MediaxxConfig snapshotConfig(Ctx& ctx) {
    std::lock_guard<std::mutex> lock(ctx.configMutex);
    return ctx.config;
}

/// 从 `get_own_info` 的摘要 JSON 里取一个字符串字段
std::string ownInfoField(std::string_view json, std::string_view key) {
    if (json.empty()) {
        return {};
    }
    try {
        const auto parsed = utilxx_base::Json::parse(std::string{json});
        if (parsed.is_object()) {
            return parsed.value(std::string{key}, std::string{});
        }
    } catch (...) {
    }
    return {};
}

asio::awaitable<std::string> ownInfoJsonAsync(MediaxxPluginCtx& ctx) {
    if (!ctx.iface.plugins || !ctx.iface.plugins->get_own_info) {
        co_return std::string{};
    }
    auto result = co_await tableOpAsync(
        ctx,
        [&ctx](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return ctx.iface.plugins->get_own_info(ctx.host, cb, ud, err);
        }
    );
    co_return result.ok() ? std::string{result.text()} : std::string{};
}

/// client 侧取自己的摘要 JSON: 走客户端自己的 `agentxx.client.self` 表
/// (`ClientPluginBase::dataDirAsync` 用的也是它; 返回 JSON 同样带 `path` / `dataDir`)
asio::awaitable<std::string> ownInfoJsonAsync(MediaxxClientCtx& ctx) {
    if (!ctx.iface.self || !ctx.iface.self->get_own_info) {
        co_return std::string{};
    }
    auto result = co_await clientTableOpAsync(
        ctx,
        [&ctx](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return ctx.iface.self->get_own_info(ctx.host, cb, ud, err);
        }
    );
    co_return result.ok() ? std::string{result.text()} : std::string{};
}

/// 库没准备好时给调用方看的原因
template<typename Ctx>
std::string libraryErrorText(Ctx& ctx) {
    if (ctx.library && ctx.library->loaded()) {
        return {};
    }
    if (ctx.location.complete()) {
        return "libmediaxx is not loaded: " + ctx.location.libraryPath;
    }
    return mx::describeMissing(ctx.location);
}

/// 可执行文件路径的工具结果 (纯文本: 模型只需要这个路径)
ToolResult pathToolResult(MediaxxPluginCtx& ctx, bool ffmpeg) {
    const std::string& path = ffmpeg ? ctx.location.ffmpegPath : ctx.location.ffprobePath;
    if (path.empty()) {
        return ToolResult::fail(mx::describeMissing(ctx.location));
    }
    return ToolResult::ok(path);
}

template<typename Ctx>
std::string pathResultJson(Ctx& ctx, bool ffmpeg) {
    const std::string& path = ffmpeg ? ctx.location.ffmpegPath : ctx.location.ffprobePath;
    utilxx_base::Json  json = utilxx_base::Json::object();
    json["ok"]              = !path.empty();
    json["path"]            = path;
    if (path.empty()) {
        json["error"] = mx::describeMissing(ctx.location);
    }
    return json.dump();
}

/// 调用结果 -> 工具结果
/// - ffmpeg / ffprobe 的命令失败 (`commandFailed`) 仍是成功结果: 正文里有 stdout/stderr
ToolResult toToolResult(const mx::MediaxxOutcome& outcome) {
    if (outcome.canceled) {
        return ToolResult::canceled(outcome.text.empty() ? std::string{"canceled"} : outcome.text);
    }
    if (outcome.ok || outcome.commandFailed) {
        return ToolResult::ok(outcome.text);
    }
    return ToolResult::fail(outcome.text.empty() ? std::string{"mediaxx call failed"} : outcome.text);
}

/// 调用结果 -> 能力结果 (能力只返回文本, 失败也走 JSON)
std::string toCapabilityResult(const mx::MediaxxOutcome& outcome) {
    if (outcome.ok || outcome.commandFailed) {
        return outcome.text;
    }
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = false;
    json["canceled"]       = outcome.canceled;
    json["error"]          = outcome.text.empty() ? std::string{"mediaxx call failed"} : outcome.text;
    return json.dump();
}

/// 把任务交给排队线程并等结果 (在调用方线程上阻塞)
template<typename Ctx>
mx::MediaxxOutcome runQueued(
    Ctx&                                 ctx,
    mx::MediaxxJobKind                   kind,
    std::function<mx::MediaxxOutcome()>  work,
    const PluginxxCancelToken*           token,
    int                                  pollMs
) {
    auto* worker = ctx.worker.get();
    if (worker == nullptr) {
        return mx::MediaxxOutcome::failure("mediaxx worker is not running");
    }
    auto job = worker->submit(kind, std::move(work));
    if (!job) {
        return mx::MediaxxOutcome::failure("mediaxx worker is not running");
    }
    mx::MediaxxLibrary* library = ctx.library.get();
    return mx::MediaxxWorker::waitFor(
        job,
        [token]() { return pluginxx_cancel_is_requested(token) != 0; },
        pollMs,
        [library]() {
            if (library != nullptr && library->fftoolsCancel != nullptr) {
                library->fftoolsCancel();
            }
        }
    );
}

/// 相对路径按会话工作目录展开 (库在工作线程上跑, 进程当前目录不是会话目录)
std::string resolveAgainst(std::string_view path, std::string_view baseDir) {
    if (path.empty()) {
        return {};
    }
    return utilxx_base::toCurrentSystemAbsolutePath(path, baseDir);
}

/// 解析 `execute_ffmpeg` / `execute_ffprobe` 的参数
mx::FftoolsRequest parseFftoolsRequest(
    std::string_view     argsJson,
    const mx::MediaxxConfig& config,
    std::string&         error
) {
    mx::FftoolsRequest request;
    ArgReader          reader(argsJson);
    auto               args = reader.get<std::vector<std::string>>("args");
    if (!args.has_value() || args->empty()) {
        error = "args is required: an array of command line arguments (without the program name)";
        return request;
    }
    request.args           = *args;
    request.maxOutputChars = reader.value<int>("max_output_chars", config.maxOutputChars);
    return request;
}

/// 执行 ffmpeg / ffprobe (阻塞体, 在主程序工作池线程上跑)
ToolResult runFftoolsTool(
    MediaxxPluginCtx&          ctx,
    const mx::MediaxxConfig&   config,
    bool                       ffmpeg,
    std::string_view           argsJson,
    const PluginxxCancelToken* token
) {
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        return ToolResult::fail(libraryError);
    }
    std::string        error;
    mx::FftoolsRequest request = parseFftoolsRequest(argsJson, config, error);
    if (!error.empty()) {
        return ToolResult::fail(error);
    }
    mx::MediaxxLibrary* library = ctx.library.get();
    const auto          outcome = runQueued(
        ctx,
        ffmpeg ? mx::MediaxxJobKind::Ffmpeg : mx::MediaxxJobKind::Ffprobe,
        [library, request, ffmpeg]() { return mx::runFftools(*library, ffmpeg, request); },
        token,
        config.cancelPollMs
    );
    return toToolResult(outcome);
}

/// 频谱 / 波形 (阻塞体)
ToolResult runVisualizationTool(
    MediaxxPluginCtx&          ctx,
    const mx::MediaxxConfig&   config,
    std::string_view           argsJson,
    std::string_view           workDir,
    const PluginxxCancelToken* token
) {
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        return ToolResult::fail(libraryError);
    }
    ArgReader reader(argsJson);
    auto      file = reader.get<std::string>("file");
    if (!file.has_value() || file->empty()) {
        return ToolResult::fail("file is required");
    }
    mx::VisualizationRequest request;
    request.file = resolveAgainst(*file, workDir);
    request.maxDurationSeconds = reader.value<int>("max_duration_seconds", 0);

    auto outputDir = reader.value<std::string>("output_dir", "");
    if (!outputDir.empty()) {
        request.outputDir = resolveAgainst(outputDir, workDir);
    } else if (!config.outputDir.empty()) {
        request.outputDir = resolveAgainst(config.outputDir, workDir);
    } else {
        request.outputDir = mx::defaultVisualizationDir(ctx.dataDir);
    }
    if (request.outputDir.empty()) {
        return ToolResult::fail(
            "no output directory for the spectrum files: pass output_dir or configure "
            "output.dir (the plugin data directory is not available in this process)"
        );
    }

    mx::MediaxxLibrary* library = ctx.library.get();
    const auto          outcome = runQueued(
        ctx,
        mx::MediaxxJobKind::Other,
        [library, request]() { return mx::runAudioVisualization(*library, request); },
        token,
        config.cancelPollMs
    );
    return toToolResult(outcome);
}

/// 副歌分析 (阻塞体)
ToolResult runChorusTool(
    MediaxxPluginCtx&          ctx,
    const mx::MediaxxConfig&   config,
    std::string_view           argsJson,
    std::string_view           workDir,
    const PluginxxCancelToken* token
) {
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        return ToolResult::fail(libraryError);
    }
    ArgReader reader(argsJson);
    mx::ChorusRequest       request;
    request.audioFile       = resolveAgainst(reader.value<std::string>("audio", ""), workDir);
    request.spectrumFile    = resolveAgainst(reader.value<std::string>("spectrums_file", ""), workDir);
    request.waveformFile    = resolveAgainst(reader.value<std::string>("waveform_file", ""), workDir);
    request.durationMs      = reader.value<long long>("duration_ms", 0);
    request.maxDurationSeconds = reader.value<int>("max_duration_seconds", 0);
    if (auto chorusConfig = reader.get<utilxx_base::Json>("config"); chorusConfig.has_value()) {
        request.configJson = chorusConfig->dump();
    }
    if (request.audioFile.empty() && request.spectrumFile.empty()) {
        return ToolResult::fail("audio or spectrums_file is required");
    }

    mx::MediaxxLibrary* library = ctx.library.get();
    const auto          outcome = runQueued(
        ctx,
        mx::MediaxxJobKind::Other,
        [library, request]() { return mx::runAudioChorus(*library, request); },
        token,
        config.cancelPollMs
    );
    return toToolResult(outcome);
}

/// 图片主色 (阻塞体)
ToolResult runPictureColorTool(
    MediaxxPluginCtx&          ctx,
    const mx::MediaxxConfig&   config,
    std::string_view           argsJson,
    std::string_view           workDir,
    const PluginxxCancelToken* token
) {
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        return ToolResult::fail(libraryError);
    }
    ArgReader reader(argsJson);
    auto      file = reader.get<std::string>("file");
    if (!file.has_value() || file->empty()) {
        return ToolResult::fail("file is required");
    }
    const std::string   path    = resolveAgainst(*file, workDir);
    mx::MediaxxLibrary* library = ctx.library.get();
    const auto          outcome = runQueued(
        ctx,
        mx::MediaxxJobKind::Other,
        [library, path]() { return mx::runPictureColor(*library, path); },
        token,
        config.cancelPollMs
    );
    return toToolResult(outcome);
}

/// 取消正在跑的调用
///
/// 直接调库, 不进队列: 排队的话会排在目标调用之后, 一点用也没有。
ToolResult runCancelTool(MediaxxPluginCtx& ctx) {
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        return ToolResult::fail(libraryError);
    }
    mx::MediaxxLibrary* library  = ctx.library.get();
    mx::MediaxxWorker*  worker   = ctx.worker.get();
    const bool          running  = worker != nullptr && worker->fftoolsRunning();
    const auto          queued   = worker != nullptr ? worker->pending() : size_t{0};
    if (library->fftoolsCancel != nullptr) {
        library->fftoolsCancel();
    }
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]               = true;
    json["fftoolsRunning"]   = running;
    json["queuedJobs"]       = static_cast<int64_t>(queued);
    json["cancelRequested"]  = true;
    json["note"]             = running
                                   ? std::string{"cancel requested for the running call"}
                                   : std::string{"nothing was running; the request is dropped when the "
                                          "next call starts"};
    return ToolResult::ok(json.dump());
}

/// 能力实现: 参数 JSON 进, 结果 JSON 出
template<typename Ctx>
asio::awaitable<std::string>
    runCapabilityAsync(Ctx& ctx, std::string_view name, std::string_view payload) {
    if (name == kCapFfmpegPath) {
        co_return pathResultJson(ctx, true);
    }
    if (name == kCapFfprobePath) {
        co_return pathResultJson(ctx, false);
    }
    const std::string libraryError = libraryErrorText(ctx);
    if (!libraryError.empty()) {
        utilxx_base::Json json = utilxx_base::Json::object();
        json["ok"]             = false;
        json["error"]          = libraryError;
        co_return json.dump();
    }
    const auto config = snapshotConfig(ctx);
    if (name == kCapCancel) {
        // 取消要在别的线程上做才有意义: 直接调库 (库自己保证线程安全)
        mx::MediaxxLibrary* library = ctx.library.get();
        const bool running = ctx.worker != nullptr && ctx.worker->fftoolsRunning();
        if (library->fftoolsCancel != nullptr) {
            library->fftoolsCancel();
        }
        utilxx_base::Json json = utilxx_base::Json::object();
        json["ok"]             = true;
        json["fftoolsRunning"] = running;
        co_return json.dump();
    }

    ArgReader        reader(payload);
    mx::MediaxxLibrary* library = ctx.library.get();
    if (name == kCapExecuteFfmpeg || name == kCapExecuteFfprobe) {
        std::string        error;
        mx::FftoolsRequest request = parseFftoolsRequest(payload, config, error);
        if (!error.empty()) {
            utilxx_base::Json json = utilxx_base::Json::object();
            json["ok"]             = false;
            json["error"]          = error;
            co_return json.dump();
        }
        const bool ffmpeg  = name == kCapExecuteFfmpeg;
        const auto outcome = co_await offloadAsync(
            ctx,
            [&ctx, library, request, ffmpeg]() {
                return runQueued(
                    ctx,
                    ffmpeg ? mx::MediaxxJobKind::Ffmpeg : mx::MediaxxJobKind::Ffprobe,
                    [library, request, ffmpeg]() { return mx::runFftools(*library, ffmpeg, request); },
                    nullptr,
                    snapshotConfig(ctx).cancelPollMs
                );
            }
        );
        co_return toCapabilityResult(outcome);
    }
    if (name == kCapVisualization) {
        auto file = reader.get<std::string>("file");
        if (!file.has_value() || file->empty()) {
            utilxx_base::Json json = utilxx_base::Json::object();
            json["ok"]             = false;
            json["error"]          = "file is required";
            co_return json.dump();
        }
        mx::VisualizationRequest request;
        request.file               = resolveAgainst(*file, {});
        request.maxDurationSeconds = reader.value<int>("max_duration_seconds", 0);
        auto outputDir = reader.value<std::string>("output_dir", "");
        request.outputDir = resolveAgainst(
            outputDir.empty() ? config.outputDir : outputDir,
            {}
        );
        if (request.outputDir.empty()) {
            request.outputDir = mx::defaultVisualizationDir(ctx.dataDir);
        }
        if (request.outputDir.empty()) {
            utilxx_base::Json json = utilxx_base::Json::object();
            json["ok"]             = false;
            json["error"]          = "no output directory: plugin data directory is not available";
            co_return json.dump();
        }
        const auto outcome = co_await offloadAsync(ctx, [&ctx, library, request]() {
            return runQueued(
                ctx,
                mx::MediaxxJobKind::Other,
                [library, request]() { return mx::runAudioVisualization(*library, request); },
                nullptr,
                snapshotConfig(ctx).cancelPollMs
            );
        });
        co_return toCapabilityResult(outcome);
    }
    if (name == kCapChorus) {
        mx::ChorusRequest request;
        request.audioFile      = resolveAgainst(reader.value<std::string>("audio", ""), {});
        request.spectrumFile   = resolveAgainst(reader.value<std::string>("spectrums_file", ""), {});
        request.waveformFile   = resolveAgainst(reader.value<std::string>("waveform_file", ""), {});
        request.durationMs     = reader.value<long long>("duration_ms", 0);
        request.maxDurationSeconds = reader.value<int>("max_duration_seconds", 0);
        if (auto chorusConfig = reader.get<utilxx_base::Json>("config"); chorusConfig.has_value()) {
            request.configJson = chorusConfig->dump();
        }
        if (request.audioFile.empty() && request.spectrumFile.empty()) {
            utilxx_base::Json json = utilxx_base::Json::object();
            json["ok"]             = false;
            json["error"]          = "audio or spectrums_file is required";
            co_return json.dump();
        }
        const auto outcome = co_await offloadAsync(ctx, [&ctx, library, request]() {
            return runQueued(
                ctx,
                mx::MediaxxJobKind::Other,
                [library, request]() { return mx::runAudioChorus(*library, request); },
                nullptr,
                snapshotConfig(ctx).cancelPollMs
            );
        });
        co_return toCapabilityResult(outcome);
    }
    if (name == kCapPictureColor) {
        auto file = reader.get<std::string>("file");
        if (!file.has_value() || file->empty()) {
            utilxx_base::Json json = utilxx_base::Json::object();
            json["ok"]             = false;
            json["error"]          = "file is required";
            co_return json.dump();
        }
        const std::string path = resolveAgainst(*file, {});
        const auto        outcome = co_await offloadAsync(ctx, [&ctx, library, path]() {
            return runQueued(
                ctx,
                mx::MediaxxJobKind::Other,
                [library, path]() { return mx::runPictureColor(*library, path); },
                nullptr,
                snapshotConfig(ctx).cancelPollMs
            );
        });
        co_return toCapabilityResult(outcome);
    }
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = false;
    json["error"]          = "unknown capability: " + std::string{name};
    co_return json.dump();
}

/// 登记 8 条能力 (agent / client 两端调用; 进程级作用域, 调用方写短名)
template<typename Ctx>
asio::awaitable<void> registerCapabilitiesAsync(Ctx& ctx) {
    if (!ctx.iface.capabilities || !ctx.iface.capabilities->register_capability) {
        ctx.log.info(std::string{kPluginName} + ": capabilities iface unavailable");
        co_return;
    }
    constexpr std::string_view capabilityNames[] = {
        kCapFfmpegPath,
        kCapFfprobePath,
        kCapExecuteFfmpeg,
        kCapExecuteFfprobe,
        kCapCancel,
        kCapVisualization,
        kCapChorus,
        kCapPictureColor,
    };
    for (const auto name : capabilityNames) {
        const std::string captured{name};
        auto              result = co_await capabilityAsync(
            ctx,
            name,
            [captured](
                Ctx& c,
                const PluginxxHost*,
                std::string_view,
                std::string_view payload
            ) -> asio::awaitable<std::string> {
                co_return co_await runCapabilityAsync(c, captured, payload);
            }
        );
        if (!result.ok()) {
            ctx.log.warn(
                std::string{kPluginName} + ": cannot register capability `" + captured + "`: "
                + (result.accepted() ? std::string{result.text()} : result.startError)
            );
        }
    }
    co_return;
}

/// 启动阶段: 读参数、解析文件位置、加载库、起工作线程、登记能力
/// (两端同形: client 侧复用同一套库与工作线程, 只是不注册工具 / 权限 / 埋点)
template<typename Ctx>
static asio::awaitable<void> startSetupAsync(Ctx& ctx) {
    std::string rawArgs = co_await ctx.argsJsonAsync();
    std::string parseError;
    mx::MediaxxConfig config = mx::parseConfig(rawArgs, parseError);
    if (!parseError.empty()) {
        ctx.log.warn(std::string{kPluginName} + ": " + parseError + "; using defaults");
    }

    const std::string ownInfo = co_await ownInfoJsonAsync(ctx);
    ctx.pluginPath            = ownInfoField(ownInfo, "path");
    ctx.dataDir               = agentxx::plugin::dataDirOfOwnInfo(ownInfo);
    {
        std::lock_guard<std::mutex> lock(ctx.configMutex);
        ctx.config = config;
    }
    ctx.location = mx::resolveLocation(config, ctx.pluginPath);

    ctx.library = std::make_unique<mx::MediaxxLibrary>();
    std::string libraryError;
    if (ctx.location.libraryPath.empty()) {
        ctx.log.warn(std::string{kPluginName} + ": " + mx::describeMissing(ctx.location));
    } else if (!ctx.library->load(ctx.location.libraryPath, libraryError)) {
        ctx.log.warn(std::string{kPluginName} + ": " + libraryError);
    } else {
        ctx.log.info(
            std::string{kPluginName} + ": loaded " + ctx.library->path()
        );
    }
    if (!ctx.location.ffmpegPath.empty() || !ctx.location.ffprobePath.empty()) {
        ctx.log.info(
            std::string{kPluginName} + ": ffmpeg=" + ctx.location.ffmpegPath + ", ffprobe="
            + ctx.location.ffprobePath
        );
    }

    ctx.worker = std::make_unique<mx::MediaxxWorker>();
    std::string workerError;
    if (!ctx.worker->start(workerError)) {
        throw std::runtime_error(workerError);
    }

    co_await registerCapabilitiesAsync(ctx);
    co_return;
}

/// 挂载事务: 注册 8 个工具与路径权限
static asio::awaitable<void> mountSetupAsync(
    MediaxxPluginCtx&                  ctx,
    ScopeRef                           ref,
    std::shared_ptr<mx::MediaxxConfig> config
) {
    const std::string emptySchema = ToolSchemaBuilder{}.build();

    // ---- 可执行文件路径 ----
    co_await toolAsync(
        ctx,
        ref,
        kToolFfmpegPath,
        kFfmpegPathDepict,
        emptySchema,
        [](MediaxxPluginCtx&              c,
           std::string_view,
           std::string_view,
           std::string_view,
           const PluginxxCancelToken*) -> asio::awaitable<ToolResult> {
            co_return pathToolResult(c, true);
        }
    );
    co_await toolAsync(
        ctx,
        ref,
        kToolFfprobePath,
        kFfprobePathDepict,
        emptySchema,
        [](MediaxxPluginCtx&              c,
           std::string_view,
           std::string_view,
           std::string_view,
           const PluginxxCancelToken*) -> asio::awaitable<ToolResult> {
            co_return pathToolResult(c, false);
        }
    );

    // ---- 进程内 ffmpeg / ffprobe ----
    const std::string executeSchema = ToolSchemaBuilder{}
                                          .array("args", kArgsArgDepict, "string", /*required=*/true)
                                          .integer(
                                              "max_output_chars",
                                              kMaxOutputDepict,
                                              /*required=*/false
                                          )
                                          .build();
    co_await toolAsync(
        ctx,
        ref,
        kToolExecuteFfmpeg,
        kExecuteFfmpegDepict,
        executeSchema,
        onWorkerAsync(
            [config](
                MediaxxPluginCtx&          c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view,
                const PluginxxCancelToken* token
            ) -> ToolResult { return runFftoolsTool(c, *config, true, argsJson, token); }
        )
    );
    co_await toolAsync(
        ctx,
        ref,
        kToolExecuteFfprobe,
        kExecuteFfprobeDepict,
        executeSchema,
        onWorkerAsync(
            [config](
                MediaxxPluginCtx&          c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view,
                const PluginxxCancelToken* token
            ) -> ToolResult { return runFftoolsTool(c, *config, false, argsJson, token); }
        )
    );
    co_await toolAsync(
        ctx,
        ref,
        kToolCancel,
        kCancelDepict,
        emptySchema,
        onWorkerAsync(
            [](MediaxxPluginCtx& c, std::string_view, std::string_view, std::string_view,
               const PluginxxCancelToken*) -> ToolResult { return runCancelTool(c); }
        )
    );

    // ---- 分析类 ----
    const std::string visualizationSchema
        = ToolSchemaBuilder{}
              .string("file", kFileDepict, /*required=*/true)
              .string("output_dir", kOutputDirDepict, /*required=*/false)
              .integer("max_duration_seconds", kMaxDurationDepict, /*required=*/false)
              .build();
    co_await toolAsync(
        ctx,
        ref,
        kToolVisualization,
        kVisualizationDepict,
        visualizationSchema,
        onWorkerAsync(
            [config](
                MediaxxPluginCtx&          c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view           workDir,
                const PluginxxCancelToken* token
            ) -> ToolResult { return runVisualizationTool(c, *config, argsJson, workDir, token); }
        )
    );

    const std::string chorusSchema
        = ToolSchemaBuilder{}
              .string("audio", kAudioDepict, /*required=*/false)
              .string("spectrums_file", kSpectrumsDepict, /*required=*/false)
              .string("waveform_file", kWaveformDepict, /*required=*/false)
              .integer("duration_ms", kDurationDepict, /*required=*/false)
              .integer("max_duration_seconds", kMaxDurationDepict, /*required=*/false)
              .object("config", kChorusConfigDepict, /*required=*/false, /*valueType=*/"")
              .build();
    co_await toolAsync(
        ctx,
        ref,
        kToolChorus,
        kChorusDepict,
        chorusSchema,
        onWorkerAsync(
            [config](
                MediaxxPluginCtx&          c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view           workDir,
                const PluginxxCancelToken* token
            ) -> ToolResult { return runChorusTool(c, *config, argsJson, workDir, token); }
        )
    );

    const std::string pictureSchema
        = ToolSchemaBuilder{}.string("file", kFileDepict, /*required=*/true).build();
    co_await toolAsync(
        ctx,
        ref,
        kToolPictureColor,
        kPictureColorDepict,
        pictureSchema,
        onWorkerAsync(
            [config](
                MediaxxPluginCtx&          c,
                std::string_view           argsJson,
                std::string_view,
                std::string_view           workDir,
                const PluginxxCancelToken* token
            ) -> ToolResult { return runPictureColorTool(c, *config, argsJson, workDir, token); }
        )
    );

    // ---- 路径权限声明: 读输入文件 ----
    // 写作用域没有一起声明: 一个工具只能登记一条声明 (主程序按工具名覆盖),
    // 频谱文件的输出目录由调用方用 output_dir 指定到会话目录内。
    struct PermissionDecl {
        std::string_view tool;
        std::string_view arg;
    };
    constexpr PermissionDecl readPermissions[] = {
        {kToolVisualization, "file"},
        {kToolChorus, "audio"},
        {kToolPictureColor, "file"},
    };
    for (const auto& decl : readPermissions) {
        auto permission = co_await registerReadPathPermissionAsync(ctx, ref, decl.tool, decl.arg);
        if (!permission.ok()) {
            ctx.log.info(
                std::string{kPluginName} + ": path permission for `" + std::string{decl.tool}
                + "` not registered ("
                + (permission.accepted() ? std::string{permission.text()} : permission.startError)
                + ")"
            );
        }
    }

    // ---- 附件格式准备 / 识别 (功能埋点) ----
    // - 阻塞体在主程序工作池线程上跑, libmediaxx 的调用再排到插件自己的队列;
    // - 转换结果写会话临时目录 (`get_session_temp_dir`): 目录随会话清理,
    //   插件不用自己删旧文件;
    // - 库不可用就回 `{}` (没意见), 主程序按扩展名判断后原样发送。
    co_await providePointAsync(
        ctx,
        ref,
        agentxx::plugin::points::MediaPrepare,
        [config, ref](
            MediaxxPluginCtx& c,
            std::string_view  payload
        ) -> asio::awaitable<std::string> {
            const std::string copy = std::string{payload};
            // 先问会话临时目录 (目录按会话 id 分): 没拿到就退回插件数据目录
            const std::string sid     = mx::sessionIdOfPayload(copy);
            const auto        dirRes  = co_await c.tempDir(c, ref, sid);
            const std::string tempDir = dirRes.ok() ? std::string{dirRes.text()} : std::string{};
            co_return co_await offloadAsync(c, [&c, copy, tempDir]() -> std::string {
                if (!c.library) {
                    return std::string{"{}"};
                }
                return mx::prepareAttachmentValue(*c.library, c.dataDir, tempDir, copy);
            });
        },
        PointImplOptions{.timeoutMs = 30000, .ownerTag = "attachment"}
    );
    co_await providePointAsync(
        ctx,
        ref,
        agentxx::plugin::points::MediaDetect,
        [](MediaxxPluginCtx& c, std::string_view payload) -> asio::awaitable<std::string> {
            const std::string copy{payload};
            co_return co_await offloadAsync(c, [&c, copy]() -> std::string {
                if (!c.library) {
                    return std::string{"{}"};
                }
                return mx::detectAttachmentValue(*c.library, copy);
            });
        },
        PointImplOptions{.timeoutMs = 10000, .ownerTag = "attachment"}
    );
    co_return;
}

static void startEntry(
    MediaxxPluginCtx&             ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_mediaxx start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_mediaxx start: host has no pluginxx.tasks");
        }
        return;
    }
    auto later = finishLater(notify);
    ctx.spawn([later](MediaxxPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await startSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
    return;
}

static void* mountEntry(
    MediaxxPluginCtx&                  ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_mediaxx mount: notify required");
        }
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_mediaxx mount: host has no pluginxx.tasks");
        }
        return nullptr;
    }
    auto later  = finishLater(notify);
    auto config = std::make_shared<mx::MediaxxConfig>(snapshotConfig(ctx));
    if (spec != nullptr && spec->config_json.data != nullptr && spec->config_json.size > 0) {
        mx::applyConfigJson(
            std::string_view(spec->config_json.data, static_cast<size_t>(spec->config_json.size)),
            *config
        );
    }
    const AgentRef agentRef(*spec);
    ctx.spawn([later, agentRef, config](MediaxxPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await mountSetupAsync(c, agentRef, config);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

static void unmountEntry(
    MediaxxPluginCtx&,
    void*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

/// 停止工作线程并卸载库 (两端 stop 共用)
template<typename Ctx>
static void shutdownMediaxx(Ctx& ctx) {
    // 先让正在跑的 ffmpeg 停下, 否则 join 会一直等它
    if (ctx.library && ctx.library->fftoolsCancel != nullptr) {
        ctx.library->fftoolsCancel();
    }
    if (ctx.worker) {
        // 只停线程, 不释放对象: 万一还有收尾中的调用拿着它, 提交会拿到 "worker is not running"
        ctx.worker->stop();
    }
    if (ctx.library) {
        ctx.library->unload();
    }
}

static void stopEntry(MediaxxPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    shutdownMediaxx(ctx);
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_AGENT_PLUGIN_EXPORT(
    MediaxxPluginCtx,
    "agentxx_mediaxx",
    "1.0.0",
    "libmediaxx media tools: bundled ffmpeg/ffprobe (in-process calls, paths), audio spectrum "
    "and chorus analysis, picture colour analysis (8 tools, matching capabilities)",
    startEntry,
    stopEntry,
    mountEntry,
    unmountEntry
)

// =====================================================================
// client 侧入口: 只登记 8 条能力 (工具 / 路径权限 / 附件埋点留在 agent 侧)
//
// 与 agent 侧共用同一份动态库与同一套实例状态 / 应用逻辑:
// - client 进程加载时同样读参数、加载 libmediaxx、起工作线程;
// - 8 条能力登记在 client 主程序的能力表里 (进程级作用域, 调用方写短名
//   `ffmpeg_path` / `execute_ffmpeg` …)。
// =====================================================================

namespace {

static void mediaxxClientStart(
    MediaxxClientCtx&             ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_mediaxx client start: notify required");
        }
        return;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        if (error) {
            PluginString::set(
                ctx.host,
                error,
                "agentxx_mediaxx client start: host has no pluginxx.tasks"
            );
        }
        return;
    }
    auto later = finishLater(notify);
    ctx.spawn([later](MediaxxClientCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await startSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    later.provider();
    return;
}

static void mediaxxClientStop(
    MediaxxClientCtx&             ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    shutdownMediaxx(ctx);
    if (notify) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

} // namespace

AGENTXX_CLIENT_PLUGIN_EXPORT(
    MediaxxClientCtx,
    "agentxx_mediaxx",
    "1.0.0",
    "libmediaxx media capabilities on the client side: ffmpeg/ffprobe (in-process calls, "
    "paths), audio spectrum and chorus analysis, picture colour analysis",
    mediaxxClientStart,
    mediaxxClientStop
)
