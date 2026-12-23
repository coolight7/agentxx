#include "mediaxx_ops.h"

#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace agentxx_mediaxx {

namespace {

/// 库返回的 C 字符串交给调用方, 并把库的那份内存还回去
std::string takeLibraryString(MediaxxLibrary& library, const char* text) {
    if (text == nullptr) {
        return {};
    }
    std::string copied{text};
    if (library.freeBuffer != nullptr) {
        library.freeBuffer(text);
    }
    return copied;
}

/// 库返回的二进制块; [size] 由调用方从返回值推算
std::string takeLibraryBuffer(MediaxxLibrary& library, const char* data, size_t size) {
    if (data == nullptr) {
        return {};
    }
    std::string copied{data, size};
    if (library.freeBuffer != nullptr) {
        library.freeBuffer(data);
    }
    return copied;
}

/// 超过上限时保留头尾, 中间替换成一行说明
///
/// ffmpeg 的错误原因通常在最末尾, 而命令回显在最前面, 两头都留才有用;
/// 只留一头会让模型看不出发生了什么。
std::string truncateMiddle(std::string_view text, size_t limit, bool& truncated) {
    truncated = false;
    if (text.size() <= limit) {
        return std::string{text};
    }
    truncated          = true;
    const size_t head  = limit * 2 / 5;
    const size_t tail  = limit - head;
    std::string  result;
    result.reserve(limit + 64);
    result.append(text.substr(0, head));
    result += "\n[... ";
    result += std::to_string(text.size() - limit);
    result += " characters truncated ...]\n";
    result.append(text.substr(text.size() - tail));
    return result;
}

std::string absolutePath(std::string_view path, std::string_view baseDir) {
    if (path.empty()) {
        return {};
    }
    return utilxx_base::toCurrentSystemAbsolutePath(path, baseDir);
}

/// 目录不存在就建; 失败时 `error` 给出原因
bool ensureDirectory(std::string_view dir, std::string& error) {
    if (dir.empty()) {
        error = "output directory is empty";
        return false;
    }
    std::error_code ec;
    const auto      path = utilxx_base::utf8ToPath(dir);
    if (std::filesystem::is_directory(path, ec)) {
        return true;
    }
    std::filesystem::create_directories(path, ec);
    if (ec) {
        error = "cannot create directory `" + std::string{dir} + "`: " + ec.message();
        return false;
    }
    return true;
}

bool writeBinaryFile(std::string_view file, std::string_view data, std::string& error) {
    std::ofstream stream(
        utilxx_base::utf8ToPath(file),
        std::ios::binary | std::ios::trunc
    );
    if (!stream.is_open()) {
        error = "cannot open `" + std::string{file} + "` for writing";
        return false;
    }
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!stream.good()) {
        error = "cannot write `" + std::string{file} + "`";
        return false;
    }
    return true;
}

/// 目录名用微秒时间戳: 同一首歌重复分析不会互相覆盖
std::string timestampName() {
    const auto now   = std::chrono::system_clock::now();
    const auto since = now.time_since_epoch();
    const auto us    = std::chrono::duration_cast<std::chrono::microseconds>(since).count();
    return std::to_string(us);
}

} // namespace

MediaxxOutcome runFftools(MediaxxLibrary& library, bool ffmpeg, const FftoolsRequest& request) {
    if (request.args.empty()) {
        return MediaxxOutcome::failure("args is empty");
    }
    using ExecuteFn = MediaxxLibrary::ExecuteFftoolsFn;
    ExecuteFn execute = ffmpeg ? library.executeFfmpeg : library.executeFfprobe;
    if (execute == nullptr) {
        return MediaxxOutcome::failure("libmediaxx entry is not available");
    }

    // 库读的是 JSON 字符串数组; 这里按原样序列化, 参数里的引号/反斜杠交给 JSON 转义
    utilxx_base::Json argsJson = utilxx_base::Json::array();
    for (const auto& arg : request.args) {
        argsJson.push_back(arg);
    }
    const std::string argsText = argsJson.dump();

    const char* outStdout = nullptr;
    const char* outStderr = nullptr;
    const char* outLog    = nullptr;
    const int   status    = execute(
        argsText.c_str(),
        argsText.size(),
        &outStdout,
        &outStderr,
        &outLog
    );
    std::string stdoutText = takeLibraryString(library, outStdout);
    std::string stderrText = takeLibraryString(library, outStderr);
    const std::string logText = takeLibraryString(library, outLog);

    bool stdoutTruncated = false;
    bool stderrTruncated = false;
    const size_t limit
        = request.maxOutputChars > 0 ? static_cast<size_t>(request.maxOutputChars) : size_t{30000};
    stdoutText = truncateMiddle(stdoutText, limit, stdoutTruncated);
    stderrText = truncateMiddle(stderrText, limit, stderrTruncated);
    if (!logText.empty() && stderrText.empty()) {
        // 库偶尔只在 outLog 里给原因 (例如日志回调被占) —— 别把它丢了; 同样按上限截断
        stderrText = truncateMiddle(logText, limit, stderrTruncated);
    }

    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]              = status == static_cast<int>(FftoolsStatus::Ok);
    json["statusCode"]      = status;
    json["status"]          = std::string{fftoolsStatusName(status)};
    json["stdout"]          = stdoutText;
    json["stderr"]          = stderrText;
    json["stdoutTruncated"] = stdoutTruncated;
    json["stderrTruncated"] = stderrTruncated;

    MediaxxOutcome outcome;
    outcome.ok   = status == static_cast<int>(FftoolsStatus::Ok);
    outcome.text = json.dump();
    if (status == static_cast<int>(FftoolsStatus::Canceled)) {
        outcome.canceled = true;
    } else if (!outcome.ok) {
        // 参数不对 / 命令失败也算“调用完成”: 结果 JSON 里有 stdout 与 stderr
        outcome.commandFailed = true;
    }
    return outcome;
}

bool collectVisualization(
    MediaxxLibrary&    library,
    std::string_view   file,
    int                maxDurationSeconds,
    VisualizationData& out,
    std::string&       error
) {
    error = "";
    out   = VisualizationData{};
    if (library.audioVisualization == nullptr) {
        error = "libmediaxx entry is not available";
        return false;
    }
    if (file.empty()) {
        error = "audio file is empty";
        return false;
    }
    const std::string path{file};
    const char*       outSpectrums = nullptr;
    const char*       outWaveform  = nullptr;
    const char*       outLog       = nullptr;
    const int         bytes        = library.audioVisualization(
        path.c_str(),
        &outSpectrums,
        &outWaveform,
        &outLog,
        maxDurationSeconds
    );
    const std::string logText = takeLibraryString(library, outLog);
    if (bytes <= 0 || outSpectrums == nullptr) {
        if (outSpectrums != nullptr) {
            library.freeBuffer(outSpectrums);
        }
        if (outWaveform != nullptr) {
            library.freeBuffer(outWaveform);
        }
        error = logText.empty() ? "cannot analyse the audio file" : logText;
        return false;
    }
    out.spectrums = takeLibraryBuffer(library, outSpectrums, static_cast<size_t>(bytes));
    // 波形是每帧 1 字节, 帧数与频谱一致
    const size_t frames = out.spectrums.size() / out.bytesPerFrame;
    out.waveform        = takeLibraryBuffer(library, outWaveform, frames);
    if (out.waveform.size() != frames) {
        // 波形数量与帧数不一致时按"没有波形"处理, 库自己会用频谱能量估响度
        out.waveform.clear();
    }
    return true;
}

std::string defaultVisualizationDir(std::string_view dataDir) {
    if (dataDir.empty()) {
        return {};
    }
    std::filesystem::path path = utilxx_base::utf8ToPath(dataDir);
    path /= "cache";
    path /= "audio_visualization";
    return utilxx_base::pathToUtf8Generic(path);
}

MediaxxOutcome runAudioVisualization(
    MediaxxLibrary&                library,
    const VisualizationRequest&    request
) {
    const std::string file = absolutePath(request.file, {});
    if (file.empty()) {
        return MediaxxOutcome::failure("file is required");
    }
    if (!std::filesystem::exists(utilxx_base::utf8ToPath(file))) {
        return MediaxxOutcome::failure("audio file not found: " + file);
    }

    VisualizationData data;
    std::string       error;
    if (!collectVisualization(library, file, request.maxDurationSeconds, data, error)) {
        return MediaxxOutcome::failure(error);
    }

    const std::string outputDir = absolutePath(request.outputDir, {});
    if (outputDir.empty()) {
        return MediaxxOutcome::failure("output directory is not available");
    }
    std::filesystem::path dir = utilxx_base::utf8ToPath(outputDir);
    dir /= timestampName();
    const std::string dirText = utilxx_base::pathToUtf8Generic(dir);
    if (!ensureDirectory(dirText, error)) {
        return MediaxxOutcome::failure(error);
    }

    std::filesystem::path spectrumPath = utilxx_base::utf8ToPath(dirText);
    spectrumPath /= "spectrums.bin";
    std::filesystem::path waveformPath = utilxx_base::utf8ToPath(dirText);
    waveformPath /= "waveform.bin";
    const std::string spectrumText = utilxx_base::pathToUtf8Generic(spectrumPath);
    const std::string waveformText = utilxx_base::pathToUtf8Generic(waveformPath);

    if (!writeBinaryFile(spectrumText, data.spectrums, error)) {
        return MediaxxOutcome::failure(error);
    }
    if (!data.waveform.empty() && !writeBinaryFile(waveformText, data.waveform, error)) {
        return MediaxxOutcome::failure(error);
    }

    const size_t frames = data.frames();
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]                    = true;
    json["spectrumPath"]          = spectrumText;
    json["spectrumBytes"]         = static_cast<int64_t>(data.spectrums.size());
    json["waveformPath"]          = data.waveform.empty() ? std::string{} : waveformText;
    json["waveformBytes"]         = static_cast<int64_t>(data.waveform.size());
    json["frameCount"]            = static_cast<int64_t>(frames);
    json["framesPerSecond"]       = static_cast<int64_t>(data.framesPerSecond);
    json["bytesPerSpectrumFrame"] = static_cast<int64_t>(data.bytesPerFrame);
    json["durationMs"]            = static_cast<int64_t>(frames * 1000 / data.framesPerSecond);
    return MediaxxOutcome::success(json.dump());
}

MediaxxOutcome runAudioChorus(MediaxxLibrary& library, const ChorusRequest& request) {
    if (library.analyseAudioChorus == nullptr) {
        return MediaxxOutcome::failure("libmediaxx entry is not available");
    }

    VisualizationData data;
    std::string       error;
    if (!request.spectrumFile.empty()) {
        const std::string spectrumPath = absolutePath(request.spectrumFile, {});
        if (!readBinaryFile(spectrumPath, data.spectrums, error)) {
            return MediaxxOutcome::failure(error);
        }
        if (data.spectrums.empty() || data.spectrums.size() % data.bytesPerFrame != 0) {
            return MediaxxOutcome::failure(
                "spectrum file size must be a multiple of 256 bytes: " + spectrumPath
            );
        }
        if (!request.waveformFile.empty()) {
            const std::string waveformPath = absolutePath(request.waveformFile, {});
            if (!readBinaryFile(waveformPath, data.waveform, error)) {
                return MediaxxOutcome::failure(error);
            }
            if (data.waveform.size() != data.frames()) {
                return MediaxxOutcome::failure(
                    "waveform file size must equal the spectrum frame count ("
                    + std::to_string(data.frames()) + " bytes): " + waveformPath
                );
            }
        }
    } else {
        const std::string audioPath = absolutePath(request.audioFile, {});
        if (audioPath.empty()) {
            return MediaxxOutcome::failure(
                "either audio or spectrums_file is required"
            );
        }
        if (!std::filesystem::exists(utilxx_base::utf8ToPath(audioPath))) {
            return MediaxxOutcome::failure("audio file not found: " + audioPath);
        }
        if (!collectVisualization(library, audioPath, request.maxDurationSeconds, data, error)) {
            return MediaxxOutcome::failure(error);
        }
    }

    long long durationMs = request.durationMs;
    if (durationMs <= 0) {
        durationMs = static_cast<long long>(data.frames() * 1000 / data.framesPerSecond);
    }
    const char* configJson = request.configJson.empty() ? nullptr : request.configJson.c_str();
    const char* outResult  = nullptr;
    const char* outLog     = nullptr;
    const int   ok         = library.analyseAudioChorus(
        data.spectrums.data(),
        data.spectrums.size(),
        data.waveform.empty() ? nullptr : data.waveform.data(),
        data.waveform.size(),
        durationMs,
        configJson,
        &outResult,
        &outLog
    );
    const std::string result = takeLibraryString(library, outResult);
    const std::string log    = takeLibraryString(library, outLog);
    if (ok == 0) {
        return MediaxxOutcome::failure(log.empty() ? "chorus analysis failed" : log);
    }
    if (result.empty()) {
        return MediaxxOutcome::failure("chorus analysis returned an empty result");
    }
    return MediaxxOutcome::success(withOkField(result));
}

MediaxxOutcome runPictureColor(MediaxxLibrary& library, std::string_view file) {
    if (library.analysePictureColor == nullptr) {
        return MediaxxOutcome::failure("libmediaxx entry is not available");
    }
    const std::string path = absolutePath(file, {});
    if (path.empty()) {
        return MediaxxOutcome::failure("file is required");
    }
    if (!std::filesystem::exists(utilxx_base::utf8ToPath(path))) {
        return MediaxxOutcome::failure("picture file not found: " + path);
    }
    const char* outResult = nullptr;
    const char* outLog    = nullptr;
    const int   ok        = library.analysePictureColor(path.c_str(), nullptr, 0, &outResult, &outLog);
    const std::string result = takeLibraryString(library, outResult);
    const std::string log    = takeLibraryString(library, outLog);
    if (ok == 0) {
        return MediaxxOutcome::failure(log.empty() ? "picture colour analysis failed" : log);
    }
    if (result.empty()) {
        return MediaxxOutcome::failure("picture colour analysis returned an empty result");
    }
    return MediaxxOutcome::success(withOkField(result));
}

bool readBinaryFile(std::string_view file, std::string& out, std::string& error) {
    out.clear();
    error.clear();
    if (file.empty()) {
        error = "file path is empty";
        return false;
    }
    std::ifstream stream(utilxx_base::utf8ToPath(file), std::ios::binary);
    if (!stream.is_open()) {
        error = "cannot open `" + std::string{file} + "`";
        return false;
    }
    stream.seekg(0, std::ios::end);
    const auto size = stream.tellg();
    if (size < 0) {
        error = "cannot read `" + std::string{file} + "`";
        return false;
    }
    stream.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    if (!out.empty()) {
        stream.read(out.data(), static_cast<std::streamsize>(out.size()));
        if (!stream.good()) {
            error = "cannot read `" + std::string{file} + "`";
            out.clear();
            return false;
        }
    }
    return true;
}

std::string withOkField(std::string_view jsonText) {
    try {
        auto json = utilxx_base::Json::parse(std::string{jsonText});
        if (json.is_object()) {
            if (!json.contains("ok")) {
                json["ok"] = true;
            }
            return json.dump();
        }
        utilxx_base::Json wrapper = utilxx_base::Json::object();
        wrapper["ok"]     = true;
        wrapper["result"] = json;
        return wrapper.dump();
    } catch (...) {
        utilxx_base::Json wrapper = utilxx_base::Json::object();
        wrapper["ok"]     = true;
        wrapper["result"] = std::string{jsonText};
        return wrapper.dump();
    }
}

} // namespace agentxx_mediaxx
