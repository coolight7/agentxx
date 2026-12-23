#include "audio_engine.h"

#include "runtime/path_util.h"

#include "audiocpp.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx_ggml {

namespace {

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

void removeDevicesOf(AudioLogState& state, std::string_view backend) {
    state.devices.erase(
        std::remove_if(
            state.devices.begin(),
            state.devices.end(),
            [backend](const AudioDevice& device) { return device.backend == backend; }
        ),
        state.devices.end()
    );
}

void addDevice(AudioLogState& state, std::string backend, int32_t index, std::string name) {
    for (auto& device : state.devices) {
        if (device.backend == backend && device.device == index) {
            device.name = std::move(name);
            return;
        }
    }
    AudioDevice device;
    device.backend = std::move(backend);
    device.device  = index;
    device.name    = std::move(name);
    state.devices.push_back(std::move(device));
}

/// 从一段文本里取开头的十进制数；不是数字时返回 -1
int32_t leadingNumber(std::string_view text, size_t& used) {
    size_t pos = 0;
    while (pos < text.size() && text[pos] == ' ') {
        ++pos;
    }
    int32_t value    = 0;
    bool    hasDigit = false;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        value    = value * 10 + (text[pos] - '0');
        hasDigit = true;
        ++pos;
    }
    used = pos;
    return hasDigit ? value : -1;
}

/// 截到第一个 `" ("` 或 `", "` 之前（去掉驱动名与参数尾巴）
std::string trimDeviceName(std::string_view text) {
    const size_t paren = text.find(" (");
    if (paren != std::string_view::npos) {
        text = text.substr(0, paren);
    }
    const size_t comma = text.find(',');
    if (comma != std::string_view::npos) {
        text = text.substr(0, comma);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return std::string{text};
}

/// 认一行后端日志里的设备信息
///
/// audiocpp 的 C ABI 没有列设备的接口，但它的 ggml 初始化时会打印：
///   ggml_vulkan: Found 2 Vulkan devices:
///   ggml_vulkan: 0 = AMD Radeon(TM) Graphics (AMD proprietary driver) | uma: 1 | ...
/// 这里把名字与序号记下来，面板的可选设备就能列出显卡。
void rememberDeviceLine(AudioLogState& state, std::string_view line) {
    if (line.find("Vulkan devices") != std::string_view::npos) {
        state.deviceBlock = "vulkan";
        removeDevicesOf(state, "vulkan");
        return;
    }
    if (line.find("Metal devices") != std::string_view::npos) {
        state.deviceBlock = "metal";
        removeDevicesOf(state, "metal");
        return;
    }
    if (state.deviceBlock.empty()) {
        return;
    }
    // Metal：`ggml_metal: device 0: Apple M1`，名字在冒号后面
    if (startsWith(line, "Device ") || line.find("  Device ") != std::string_view::npos) {
        const size_t start = line.find("Device ");
        size_t       used  = 0;
        const int32_t index = leadingNumber(line.substr(start + 7), used);
        if (index >= 0) {
            const size_t colon = line.find(':', start + 7 + used);
            if (colon != std::string_view::npos) {
                addDevice(state, state.deviceBlock, index, trimDeviceName(line.substr(colon + 1)));
            }
        }
        return;
    }
    // Vulkan：`ggml_vulkan: 1 = NVIDIA GeForce RTX 4060 Ti (NVIDIA) | uma: 0 | ...`
    const size_t equals = line.find(" = ");
    if (equals != std::string_view::npos) {
        size_t        used  = 0;
        const int32_t index = leadingNumber(line.substr(equals + 3), used);
        if (index >= 0) {
            addDevice(state, state.deviceBlock, index, trimDeviceName(line.substr(equals + 3)));
        }
    }
}

void audioLogTrampoline(audiocpp_log_level level, const char* text, void* userData) {
    if (text == nullptr || userData == nullptr) {
        return;
    }
    auto& state = *static_cast<AudioLogState*>(userData);
    // 识别与合成时上游会打不少 INFO；只把警告与错误送到插件日志
    const bool isWarn = level == AUDIOCPP_LOG_LEVEL_WARN || level == AUDIOCPP_LOG_LEVEL_ERROR;
    const bool isCont = level == AUDIOCPP_LOG_LEVEL_CONT;
    LogFn      sink;
    bool       forward = false;
    {
        std::lock_guard<std::mutex> lock(state.log.mutex);
        // 设备名藏在 INFO 日志里：先认下来，再决定要不要转发给插件日志
        if (!isCont) {
            rememberDeviceLine(state, text);
        }
        sink    = state.log.sink;
        forward = isWarn || (isCont && state.log.sinkOpen);
        if (!isCont) {
            state.log.sinkOpen = isWarn;
        }
    }
    if (!sink || !forward) {
        return;
    }
    std::string_view line{text};
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    if (!line.empty()) {
        sink(line);
    }
}

struct WavData {
    std::vector<float> samples; ///< 交错排列
    int32_t            sampleRate = 0;
    int32_t            channels   = 0;
    int64_t            frames     = 0;
};

uint16_t readU16(const uint8_t* data) {
    return static_cast<uint16_t>(data[0] | (data[1] << 8));
}

uint32_t readU32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8)
           | (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

/// 读 WAV：支持 PCM 8/16/24/32 位与 32 位浮点。
bool readWav(const std::string& path, WavData& out, std::string& error) {
    std::ifstream file(pathFromUtf8(path), std::ios::binary);
    if (!file) {
        error = "cannot open audio file: " + path;
        return false;
    }
    std::vector<uint8_t> bytes(
        (std::istreambuf_iterator<char>(file)),
        std::istreambuf_iterator<char>()
    );
    if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0
        || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0) {
        error = "not a WAV file: " + path;
        return false;
    }

    uint16_t format        = 0;
    uint16_t channels      = 0;
    uint32_t sampleRate    = 0;
    uint16_t bitsPerSample = 0;
    const uint8_t* data    = nullptr;
    size_t         dataSize = 0;

    size_t offset = 12;
    while (offset + 8 <= bytes.size()) {
        const uint8_t* chunk = bytes.data() + offset;
        const uint32_t size  = readU32(chunk + 4);
        const size_t   body  = offset + 8;
        if (body + size > bytes.size()) {
            break;
        }
        if (std::memcmp(chunk, "fmt ", 4) == 0 && size >= 16) {
            format        = readU16(bytes.data() + body);
            channels      = readU16(bytes.data() + body + 2);
            sampleRate    = readU32(bytes.data() + body + 4);
            bitsPerSample = readU16(bytes.data() + body + 14);
            if (format == 0xFFFE && size >= 26) {
                format = readU16(bytes.data() + body + 24);
            }
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            data     = bytes.data() + body;
            dataSize = size;
        }
        offset = body + size + (size & 1);
    }

    if (format == 0 || channels == 0 || sampleRate == 0 || data == nullptr || dataSize == 0) {
        error = "WAV file has no usable audio data: " + path;
        return false;
    }
    if (format != 1 && format != 3) {
        error = "unsupported WAV encoding (only PCM and float are supported)";
        return false;
    }
    const int32_t bytesPerSample = bitsPerSample / 8;
    if (bytesPerSample <= 0) {
        error = "invalid WAV sample size";
        return false;
    }
    const size_t frames = dataSize / (static_cast<size_t>(bytesPerSample) * channels);
    out.samples.resize(frames * channels);
    out.sampleRate = static_cast<int32_t>(sampleRate);
    out.channels   = static_cast<int32_t>(channels);
    out.frames     = static_cast<int64_t>(frames);

    for (size_t i = 0; i < frames * channels; ++i) {
        const uint8_t* sample = data + i * bytesPerSample;
        float          value  = 0.0f;
        if (format == 3 && bitsPerSample == 32) {
            float raw = 0.0f;
            std::memcpy(&raw, sample, sizeof(raw));
            value = raw;
        } else if (bitsPerSample == 8) {
            value = (static_cast<int>(sample[0]) - 128) / 128.0f;
        } else if (bitsPerSample == 16) {
            value = static_cast<int16_t>(readU16(sample)) / 32768.0f;
        } else if (bitsPerSample == 24) {
            const uint32_t raw = (static_cast<uint32_t>(sample[0]) << 8)
                                 | (static_cast<uint32_t>(sample[1]) << 16)
                                 | (static_cast<uint32_t>(sample[2]) << 24);
            value = static_cast<int32_t>(raw) / 2147483648.0f;
        } else if (bitsPerSample == 32) {
            value = static_cast<int32_t>(readU32(sample)) / 2147483648.0f;
        }
        out.samples[i] = std::clamp(value, -1.0f, 1.0f);
    }
    return true;
}

bool writeWav(const std::string& path, const float* samples, size_t frames, int32_t channels, int32_t sampleRate, std::string& error) {
    if (samples == nullptr || frames == 0 || channels <= 0 || sampleRate <= 0) {
        error = "no audio to write";
        return false;
    }
    std::error_code ec;
    const auto      parent = pathFromUtf8(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream file(pathFromUtf8(path), std::ios::binary);
    if (!file) {
        error = "cannot create output file: " + path;
        return false;
    }
    const uint32_t dataSize = static_cast<uint32_t>(frames * channels * 2);
    const uint32_t riffSize = 36 + dataSize;
    auto           put32    = [&file](uint32_t value) {
        const uint8_t bytes[4] = {
            static_cast<uint8_t>(value & 0xFF),
            static_cast<uint8_t>((value >> 8) & 0xFF),
            static_cast<uint8_t>((value >> 16) & 0xFF),
            static_cast<uint8_t>((value >> 24) & 0xFF),
        };
        file.write(reinterpret_cast<const char*>(bytes), 4);
    };
    auto put16 = [&file](uint16_t value) {
        const uint8_t bytes[2] = {
            static_cast<uint8_t>(value & 0xFF),
            static_cast<uint8_t>((value >> 8) & 0xFF),
        };
        file.write(reinterpret_cast<const char*>(bytes), 2);
    };
    file.write("RIFF", 4);
    put32(riffSize);
    file.write("WAVE", 4);
    file.write("fmt ", 4);
    put32(16);
    put16(1); // PCM
    put16(static_cast<uint16_t>(channels));
    put32(static_cast<uint32_t>(sampleRate));
    put32(static_cast<uint32_t>(sampleRate * channels * 2));
    put16(static_cast<uint16_t>(channels * 2));
    put16(16);
    file.write("data", 4);
    put32(dataSize);
    for (size_t i = 0; i < frames * static_cast<size_t>(channels); ++i) {
        const float   clamped = std::clamp(samples[i], -1.0f, 1.0f);
        const int16_t value   = static_cast<int16_t>(std::lround(clamped * 32767.0f));
        put16(static_cast<uint16_t>(value));
    }
    return true;
}

std::string takeAudioError(audiocpp_status status) {
    const char* detail = audiocpp_last_error();
    if (detail != nullptr && *detail != '\0') {
        return detail;
    }
    const char* name = audiocpp_status_string(status);
    return name != nullptr ? name : "audio.cpp call failed";
}

/// 把 JSON 选项表的标量值转成 audio.cpp 需要的字符串键值对
std::vector<std::pair<std::string, std::string>> flattenOptions(const utilxx_base::Json& values) {
    std::vector<std::pair<std::string, std::string>> entries;
    if (!values.is_object()) {
        return entries;
    }
    for (auto [key, value] : values.items()) {
        std::string text;
        if (value.is_string()) {
            text = std::string{value.get_string_view()};
        } else if (value.is_boolean()) {
            text = value.get<bool>() ? "true" : "false";
        } else if (value.is_number_integer()) {
            text = std::to_string(value.get<long long>());
        } else if (value.is_number()) {
            text = std::to_string(value.get<double>());
        } else {
            continue;
        }
        entries.emplace_back(std::string{key}, std::move(text));
    }
    return entries;
}

/// 把请求里的键值对变成会话选项。
/// 选项在 `audiocpp_session_create` 里被拷走，所以调用方用完直接释放即可。
audiocpp_options* buildSessionOptions(const std::vector<std::pair<std::string, std::string>>& entries) {
    if (entries.empty()) {
        return nullptr;
    }
    audiocpp_options* options = audiocpp_options_create();
    if (options == nullptr) {
        return nullptr;
    }
    for (const auto& [key, value] : entries) {
        audiocpp_options_set(options, key.c_str(), value.c_str());
    }
    return options;
}

/// 把模型的请求选项（--request-option）写到这次请求上
///
/// 有的族只在请求选项里读某个键（cosyvoice3 的 `template_name`、`reference_text`），
/// 写到会话选项上等于没写，族会按默认值跑。键名写错时族会直接报错，所以错误原样往上传。
void applyRequestOptions(
    audiocpp_request*        req,
    const utilxx_base::Json& options,
    audiocpp_status&         status
) {
    if (status != AUDIOCPP_OK || !options.is_object()) {
        return;
    }
    for (const auto& [key, value] : flattenOptions(options)) {
        const audiocpp_status set = audiocpp_request_set_option(req, key.c_str(), value.c_str());
        if (set != AUDIOCPP_OK) {
            status = set;
            return;
        }
    }
}

class AudioModelImpl final : public AudioModel {
public:
    AudioModelImpl(
        audiocpp_model*                   model,
        std::string                       task,
        std::string                       mode,
        std::string                       backend,
        int32_t                           device,
        int32_t                           threads,
        utilxx_base::Json                 options,
        utilxx_base::Json                 requestOptions,
        std::string                       language,
        std::string                       voiceId,
        std::string                       voiceRef
    )
        : model_(model),
          task_(std::move(task)),
          mode_(std::move(mode)),
          backend_(std::move(backend)),
          device_(device),
          threads_(threads),
          options_(std::move(options)),
          requestOptions_(std::move(requestOptions)),
          language_(std::move(language)),
          voiceId_(std::move(voiceId)),
          voiceRef_(std::move(voiceRef)) {}

    ~AudioModelImpl() override {
        if (model_ != nullptr) {
            audiocpp_model_free(model_);
            model_ = nullptr;
        }
    }

    bool transcribe(
        const AsrRequest&  request,
        AsrResult&         result,
        const CancelCheck& cancel,
        std::string&       error
    ) override {
        if (cancel && cancel()) {
            error = "canceled";
            return false;
        }
        WavData audio;
        if (!readWav(request.audioPath, audio, error)) {
            return false;
        }
        if (cancel && cancel()) {
            error = "canceled";
            return false;
        }
        std::vector<std::pair<std::string, std::string>> entries = flattenOptions(options_);
        entries.insert(entries.end(), request.options.begin(), request.options.end());
        audiocpp_backend_config backend{backend_.c_str(), device_, threads_};
        audiocpp_options*       options = buildSessionOptions(entries);
        audiocpp_session*       session = nullptr;
        audiocpp_status         status  = audiocpp_session_create(
            model_,
            task_.c_str(),
            mode_.c_str(),
            &backend,
            options,
            &session
        );
        audiocpp_options_free(options);
        if (status != AUDIOCPP_OK || session == nullptr) {
            error = takeAudioError(status);
            return false;
        }
        audiocpp_request* req = audiocpp_request_create();
        if (req == nullptr) {
            audiocpp_session_free(session);
            error = "failed to create an audio request";
            return false;
        }
        status = audiocpp_request_set_audio(
            req,
            audio.samples.data(),
            static_cast<size_t>(audio.frames),
            audio.sampleRate,
            audio.channels
        );
        if (status == AUDIOCPP_OK && !request.language.empty()) {
            status = audiocpp_request_set_text_language(req, request.language.c_str());
        } else if (status == AUDIOCPP_OK && !language_.empty()) {
            status = audiocpp_request_set_text_language(req, language_.c_str());
        }
        applyRequestOptions(req, requestOptions_, status);
        audiocpp_result* audioResult = nullptr;
        if (status == AUDIOCPP_OK && cancel && cancel()) {
            // audiocpp_session_run 是阻塞调用, 只能先查一次取消
            audiocpp_request_free(req);
            audiocpp_session_free(session);
            error = "canceled";
            return false;
        }
        if (status == AUDIOCPP_OK) {
            status = audiocpp_session_run(session, req, &audioResult);
        }
        audiocpp_request_free(req);
        audiocpp_session_free(session);
        if (cancel && cancel()) {
            // 运行期间到达的取消: 上游阻塞调用没有中止入口, 结束后的结果不再交给调用方
            if (audioResult != nullptr) {
                audiocpp_result_free(audioResult);
            }
            error = "canceled";
            return false;
        }
        if (status != AUDIOCPP_OK || audioResult == nullptr) {
            error = takeAudioError(status);
            if (audioResult != nullptr) {
                audiocpp_result_free(audioResult);
            }
            return false;
        }
        const char* text     = nullptr;
        const char* language = nullptr;
        status               = audiocpp_result_text(audioResult, &text, &language);
        if (status != AUDIOCPP_OK || text == nullptr) {
            error = takeAudioError(status);
            audiocpp_result_free(audioResult);
            return false;
        }
        result.text = text;
        if (language != nullptr) {
            result.language = language;
        }
        result.seconds = audio.sampleRate > 0
                             ? static_cast<double>(audio.frames)
                                   / static_cast<double>(audio.sampleRate)
                             : 0.0;
        audiocpp_result_free(audioResult);
        return true;
    }

    bool speak(
        const TtsRequest&  request,
        TtsResult&         result,
        const CancelCheck& cancel,
        std::string&       error
    ) override {
        if (cancel && cancel()) {
            error = "canceled";
            return false;
        }
        audiocpp_backend_config backend{backend_.c_str(), device_, threads_};
        std::vector<std::pair<std::string, std::string>> entries = flattenOptions(options_);
        entries.insert(entries.end(), request.options.begin(), request.options.end());
        audiocpp_options*       options = buildSessionOptions(entries);
        audiocpp_session*       session = nullptr;
        audiocpp_status         status  = audiocpp_session_create(
            model_,
            task_.c_str(),
            mode_.c_str(),
            &backend,
            options,
            &session
        );
        audiocpp_options_free(options);
        if (status != AUDIOCPP_OK || session == nullptr) {
            error = takeAudioError(status);
            return false;
        }
        audiocpp_request* req = audiocpp_request_create();
        if (req == nullptr) {
            audiocpp_session_free(session);
            error = "failed to create an audio request";
            return false;
        }
        status = audiocpp_request_set_text(
            req,
            request.text.c_str(),
            !request.language.empty() ? request.language.c_str()
                                      : (language_.empty() ? nullptr : language_.c_str())
        );
        const std::string& voiceId   = request.voiceId.empty() ? voiceId_ : request.voiceId;
        const std::string& voicePath = request.voicePath.empty() ? voiceRef_ : request.voicePath;
        if (status == AUDIOCPP_OK && !voiceId.empty()) {
            status = audiocpp_request_set_voice_id(req, voiceId.c_str());
        }
        if (status == AUDIOCPP_OK && !voicePath.empty()) {
            WavData voice;
            std::string voiceError;
            if (!readWav(voicePath, voice, voiceError)) {
                audiocpp_request_free(req);
                audiocpp_session_free(session);
                error = voiceError;
                return false;
            }
            status = audiocpp_request_set_voice_audio(
                req,
                voice.samples.data(),
                static_cast<size_t>(voice.frames),
                voice.sampleRate,
                voice.channels
            );
            if (status == AUDIOCPP_OK && cancel && cancel()) {
                audiocpp_request_free(req);
                audiocpp_session_free(session);
                error = "canceled";
                return false;
            }
        }
        applyRequestOptions(req, requestOptions_, status);
        audiocpp_result* audioResult = nullptr;
        if (status == AUDIOCPP_OK && cancel && cancel()) {
            // audiocpp_session_run 是阻塞调用, 只能先查一次取消
            audiocpp_request_free(req);
            audiocpp_session_free(session);
            error = "canceled";
            return false;
        }
        if (status == AUDIOCPP_OK) {
            status = audiocpp_session_run(session, req, &audioResult);
        }
        audiocpp_request_free(req);
        audiocpp_session_free(session);
        if (cancel && cancel()) {
            // 运行期间到达的取消: 上游阻塞调用没有中止入口, 结束后的结果不再交给调用方
            if (audioResult != nullptr) {
                audiocpp_result_free(audioResult);
            }
            error = "canceled";
            return false;
        }
        if (status != AUDIOCPP_OK || audioResult == nullptr) {
            error = takeAudioError(status);
            if (audioResult != nullptr) {
                audiocpp_result_free(audioResult);
            }
            return false;
        }
        const float* samples    = nullptr;
        size_t       frames     = 0;
        int          sampleRate = 0;
        int          channels   = 0;
        status = audiocpp_result_audio(audioResult, &samples, &frames, &sampleRate, &channels);
        if (status != AUDIOCPP_OK || samples == nullptr || frames == 0) {
            error = takeAudioError(status);
            audiocpp_result_free(audioResult);
            return false;
        }
        if (cancel && cancel()) {
            audiocpp_result_free(audioResult);
            error = "canceled";
            return false;
        }
        if (!writeWav(request.outputPath, samples, frames, channels, sampleRate, error)) {
            audiocpp_result_free(audioResult);
            return false;
        }
        result.path       = request.outputPath;
        result.sampleRate = sampleRate;
        result.channels   = channels;
        result.seconds    = sampleRate > 0
                                ? static_cast<double>(frames) / static_cast<double>(sampleRate)
                                : 0.0;
        audiocpp_result_free(audioResult);
        return true;
    }

private:
    audiocpp_model*  model_ = nullptr;
    std::string      task_;
    std::string      mode_;
    std::string      backend_;
    int32_t          device_  = 0;
    int32_t          threads_ = 0;
    utilxx_base::Json options_;   ///< --session-option 与带点键
    utilxx_base::Json requestOptions_; ///< --request-option，设到每个请求上
    std::string      language_;   ///< --language 默认值
    std::string      voiceId_;    ///< --voice-id 默认值
    std::string      voiceRef_;   ///< --voice-ref 默认值
};

} // namespace

AudioEngine::AudioEngine(std::string backend, int32_t device, int32_t threads, LogFn log)
    : backend_(std::move(backend)), device_(device), threads_(threads), log_(std::move(log)) {
    if (log_) {
        // audiocpp 默认把 ggml 与引擎日志写到 stderr，TUI 里会打乱画面；
        // 换回调要在建注册表（第一次碰 ggml）之前
        {
            std::lock_guard<std::mutex> lock(logState_.log.mutex);
            logState_.log.sink     = log_;
            logState_.log.sinkOpen = false;
        }
        audiocpp_log_set(audioLogTrampoline, &logState_);
        logInstalled_ = true;
    }
}

AudioEngine::~AudioEngine() {
    if (registry_ != nullptr) {
        audiocpp_registry_free(registry_);
        registry_ = nullptr;
    }
    if (logInstalled_) {
        {
            std::lock_guard<std::mutex> lock(logState_.log.mutex);
            logState_.log.sink     = {};
            logState_.log.sinkOpen = false;
        }
        audiocpp_log_set(nullptr, nullptr);
    }
}

bool AudioEngine::initialize(std::string& error) {
    const audiocpp_status status = audiocpp_registry_create(nullptr, &registry_);
    if (status != AUDIOCPP_OK || registry_ == nullptr) {
        error = takeAudioError(status);
        return false;
    }
    return true;
}

std::unique_ptr<AudioModel> AudioEngine::load(const ModelSpec& spec, std::string& error) {
    if (registry_ == nullptr) {
        error = "audio registry is not initialized";
        return nullptr;
    }
    if (!std::filesystem::exists(pathFromUtf8(spec.path))) {
        error = "model path does not exist: " + spec.path;
        return nullptr;
    }
    audiocpp_model_config config{};
    if (!spec.family.empty()) {
        config.family_hint = spec.family.c_str();
    }
    // --load-option 只在加载模型时生效
    audiocpp_options* modelOptions = buildSessionOptions(flattenOptions(spec.loadOptions));
    audiocpp_model*   model        = nullptr;
    const audiocpp_status status   = audiocpp_model_load(
        registry_,
        spec.path.c_str(),
        &config,
        modelOptions,
        &model
    );
    audiocpp_options_free(modelOptions);
    if (status != AUDIOCPP_OK || model == nullptr) {
        error = takeAudioError(status);
        return nullptr;
    }
    std::string task = spec.task.empty()
                           ? (spec.kind == ModelKind::Tts ? std::string{"tts"} : std::string{"asr"})
                           : spec.task;
    std::string mode = spec.mode.empty() ? "offline" : spec.mode;
    std::string defaultBackend;
    int32_t     defaultDevice = 0;
    {
        std::lock_guard<std::mutex> lock(deviceMutex_);
        defaultBackend = backend_;
        defaultDevice  = device_;
    }
    std::string backend = spec.backend.empty() ? defaultBackend : spec.backend;
    // 模型条目写了自己的 device 就用它，否则用插件级的默认设备
    const int32_t device  = spec.device >= 0 ? spec.device : defaultDevice;
    const int32_t threads = spec.threads > 0 ? spec.threads : threads_;
    return std::make_unique<AudioModelImpl>(
        model,
        std::move(task),
        std::move(mode),
        std::move(backend),
        device,
        threads,
        spec.options,
        spec.requestOptions,
        spec.language,
        spec.voiceId,
        spec.voiceRef
    );
}

std::string AudioEngine::version() {
    const char* version = audiocpp_build_version();
    return version != nullptr ? version : "";
}

void AudioEngine::setDefaultDevice(std::string backend, int32_t device) {
    std::lock_guard<std::mutex> lock(deviceMutex_);
    backend_ = std::move(backend);
    device_  = device;
}

std::vector<AudioDevice> AudioEngine::devices() const {
    std::lock_guard<std::mutex> lock(logState_.log.mutex);
    return logState_.devices;
}

} // namespace agentxx_ggml
