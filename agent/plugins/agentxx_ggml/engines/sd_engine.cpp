#include "sd_engine.h"

#include "runtime/path_util.h"

#include "stable-diffusion.h"
#include "stb_image_write.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

namespace agentxx_ggml {

namespace {

void sdLogTrampoline(sd_log_level_t level, const char* text, void* userData) {
    if (text == nullptr || userData == nullptr) {
        return;
    }
    // 只转发警告与错误：加载模型时上游会输出大量进度行。
    if (level != SD_LOG_WARN && level != SD_LOG_ERROR) {
        return;
    }
    auto& state = *static_cast<UpstreamLogState*>(userData);
    LogFn sink;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        sink = state.sink;
    }
    if (!sink) {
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

/// 把稳定的选项类型写进 sd 的字符串键选项表
void applyOptions(sd_opt_t* options, const utilxx_base::Json& values) {
    if (options == nullptr || !values.is_object()) {
        return;
    }
    for (auto [key, value] : values.items()) {
        if (value.is_string()) {
            const std::string text{value.get_string_view()};
            sd_opt_set_string(options, key.c_str(), text.c_str());
        } else if (value.is_boolean()) {
            sd_opt_set_bool(options, key.c_str(), value.get<bool>());
        } else if (value.is_number_integer()) {
            sd_opt_set_int(options, key.c_str(), value.get<long long>());
        } else if (value.is_number()) {
            sd_opt_set_float(options, key.c_str(), value.get<double>());
        }
    }
}

/// 图片张量是 U8 [通道, 宽, 高]；转成 stb 需要的交错排列
bool writeImage(const sd_tensor_t* tensor, const std::string& path, std::string& error) {
    if (tensor == nullptr) {
        error = "the engine returned no image";
        return false;
    }
    if (sd_tensor_type(tensor) != SD_TENSOR_U8 || sd_tensor_rank(tensor) != 3) {
        error = "unsupported image tensor (expected U8 with rank 3)";
        return false;
    }
    const int64_t channels = sd_tensor_dim(tensor, 0);
    const int64_t width    = sd_tensor_dim(tensor, 1);
    const int64_t height   = sd_tensor_dim(tensor, 2);
    if (channels < 1 || channels > 4 || width <= 0 || height <= 0) {
        error = "invalid image tensor shape";
        return false;
    }
    const auto* data = static_cast<const uint8_t*>(sd_tensor_data(tensor));
    if (data == nullptr) {
        error = "image tensor has no data";
        return false;
    }

    const int outChannels = channels == 1 ? 3 : static_cast<int>(channels);
    std::vector<uint8_t> pixels(static_cast<size_t>(width * height * outChannels));
    const size_t plane = static_cast<size_t>(width * height);
    for (int64_t y = 0; y < height; ++y) {
        for (int64_t x = 0; x < width; ++x) {
            const size_t source = static_cast<size_t>(y * width + x);
            uint8_t*     target = pixels.data() + source * static_cast<size_t>(outChannels);
            if (channels == 1) {
                const uint8_t gray = data[source];
                target[0] = gray;
                target[1] = gray;
                target[2] = gray;
            } else {
                for (int64_t c = 0; c < channels; ++c) {
                    target[c] = data[static_cast<size_t>(c) * plane + source];
                }
            }
        }
    }

    std::error_code ec;
    const auto      parent = pathFromUtf8(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    if (stbi_write_png(path.c_str(), static_cast<int>(width), static_cast<int>(height), outChannels, pixels.data(), static_cast<int>(width * outChannels)) == 0) {
        error = "failed to write image: " + path;
        return false;
    }
    return true;
}

/// DGL 字符串字面量转义（路径里的引号、反斜杠）
std::string escapeDglString(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (const char ch : text) {
        if (ch == '\\' || ch == '"') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

/// 用 sd.cpp 的 DGL `video::save` 把结果写成文件（扩展名决定容器：avi / webm / webp / mp4）。
///
/// C 接口只把帧和音频交给调用方，没有保存函数；DGL 的 video::save 会选容器、编码并
/// 按需裁剪音频，这里把结果张量当输入传进去。
bool saveVideoViaDgl(
    sd_ctx_t*          context,
    const sd_video_t*  video,
    const sd_audio_t*  audio,
    const std::string& path,
    std::string&       error
) {
    if (context == nullptr || video == nullptr || video->data == nullptr) {
        error = "the engine returned no video frames";
        return false;
    }
    sd_dgl_ctx_t* dgl = sd_ctx_get_dgl_ctx(context);
    if (dgl == nullptr) {
        error = "the stable-diffusion context has no DGL context";
        return false;
    }
    const int32_t fps = video->fps > 0 ? video->fps : 16;
    const bool    withAudio =
        audio != nullptr && audio->data != nullptr && audio->sample_rate > 0;

    // 路径统一用正斜杠，以免反斜杠在 DGL 字符串里被当成转义
    std::string dglPath = path;
    for (char& ch : dglPath) {
        if (ch == '\\') {
            ch = '/';
        }
    }

    std::string source = "# version: 0.0.0\n\nfn main(frames";
    if (withAudio) {
        source += ", samples";
    }
    source += ") {\n";
    source += "    video = {frames = frames, fps_num = " + std::to_string(fps) + ", fps_den = 1}\n";
    if (withAudio) {
        source += "    audio = {samples = samples, sample_rate = "
                  + std::to_string(audio->sample_rate) + "}\n";
        source += "    video::save(\"" + escapeDglString(dglPath)
                  + "\", video, audio = audio, trim_audio = true)\n";
    } else {
        source += "    video::save(\"" + escapeDglString(dglPath) + "\", video)\n";
    }
    source += "}\n";

    sd_dgl_input_t inputs[2] = {};
    size_t         count     = 0;
    inputs[count].name         = "frames";
    inputs[count].kind         = SD_DGL_INPUT_TENSOR;
    inputs[count].value.tensor = video->data;
    ++count;
    if (withAudio) {
        inputs[count].name         = "samples";
        inputs[count].kind         = SD_DGL_INPUT_TENSOR;
        inputs[count].value.tensor = audio->data;
        ++count;
    }

    sd_dgl_result_t*  result = nullptr;
    const sd_status_t status = sd_dgl_run(dgl, source.c_str(), inputs, count, &result);
    if (result != nullptr) {
        sd_dgl_result_free(result);
    }
    if (status != SD_STATUS_OK) {
        const char* reason = sd_dgl_error();
        if (reason == nullptr || *reason == '\0') {
            reason = sd_get_last_error();
        }
        error = reason != nullptr && *reason != '\0' ? reason : "failed to write the video file";
        return false;
    }
    return true;
}

class SdModelImpl final : public ImageModel {
public:
    ~SdModelImpl() override {
        if (context_ != nullptr) {
            sd_ctx_free(context_);
            context_ = nullptr;
        }
    }

    bool load(const ModelSpec& spec, int32_t threads, const std::string& backend, std::string& error) {
        if (!std::filesystem::exists(pathFromUtf8(spec.path))) {
            error = "model path does not exist: " + spec.path;
            return false;
        }
        sd_ctx_opt_t* options = sd_ctx_opt_create();
        if (options == nullptr) {
            error = "failed to create stable-diffusion options";
            return false;
        }
        sd_opt_set_string(options, "model_path", spec.path.c_str());
        sd_opt_set_int(options, "n_threads", spec.threads > 0 ? spec.threads : threads);
        if (!backend.empty() && backend != "auto") {
            sd_opt_set_string(options, "backend", backend.c_str());
        }
        applyOptions(options, spec.options);
        modelOptions_  = spec.options;
        const sd_status_t status = sd_ctx_create(options, &context_);
        sd_opt_free(options);
        if (status != SD_STATUS_OK || context_ == nullptr) {
            const char* reason = sd_get_last_error();
            error = reason != nullptr ? reason : "failed to create the stable-diffusion context";
            return false;
        }
        return true;
    }

    bool generate(
        const ImageRequest& request,
        ImageResult&        result,
        const CancelCheck&  cancel,
        std::string&       error
    ) override {
        if (context_ == nullptr) {
            error = "model is not loaded";
            return false;
        }
        sd_img_gen_opt_t* options = sd_img_gen_opt_create();
        if (options == nullptr) {
            error = "failed to create image generation options";
            return false;
        }
        // 先铺模型 args 里的选项表键，再覆盖工具显式给出的值
        applyOptions(options, modelOptions_);
        sd_opt_set_string(options, "prompt", request.prompt.c_str());
        sd_opt_set_string(options, "negative_prompt", request.negativePrompt.c_str());
        if (request.width > 0) {
            sd_opt_set_int(options, "width", request.width);
        }
        if (request.height > 0) {
            sd_opt_set_int(options, "height", request.height);
        }
        if (request.batchCount > 0) {
            sd_opt_set_int(options, "batch_count", request.batchCount);
        }
        if (request.seed != ImageRequest::kSeedUnset) {
            sd_opt_set_int(options, "seed", request.seed);
        }
        if (request.steps > 0) {
            sd_opt_set_int(options, "sample.steps", request.steps);
        }
        if (request.cfgScale > 0.0f) {
            sd_opt_set_float(options, "sample.guidance.txt_cfg", request.cfgScale);
        }
        if (!request.sampler.empty()) {
            sd_opt_set_string(options, "sample.method", request.sampler.c_str());
        }

        // 取消：sd 的取消接口要在另一个线程调用，这里起一个轻量观察线程
        std::atomic<bool> finished{false};
        std::thread       watcher;
        if (static_cast<bool>(cancel)) {
            watcher = std::thread([this, &cancel, &finished] {
                while (!finished.load()) {
                    if (cancel()) {
                        sd_cancel_generation(context_, SD_CANCEL_ALL);
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            });
        }

        sd_result_t*      generated = nullptr;
        const sd_status_t status    = sd_generate_image(context_, options, &generated);
        sd_opt_free(options);

        finished.store(true);
        if (watcher.joinable()) {
            watcher.join();
        }

        if (status != SD_STATUS_OK || generated == nullptr) {
            const char* reason = sd_get_last_error();
            error = reason != nullptr ? reason : "image generation failed";
            if (generated != nullptr) {
                sd_result_free(generated);
            }
            return false;
        }

        const size_t count = sd_result_get_image_count(generated);
        if (count == 0) {
            sd_result_free(generated);
            error = "the engine returned no image";
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            std::string path = request.outputPath;
            if (count > 1) {
                const auto dot = path.find_last_of('.');
                const std::string suffix = "-" + std::to_string(i + 1);
                if (dot == std::string::npos) {
                    path += suffix;
                } else {
                    path.insert(dot, suffix);
                }
            }
            if (!writeImage(sd_result_get_image(generated, i), path, error)) {
                sd_result_free(generated);
                return false;
            }
            result.paths.push_back(path);
        }
        const sd_tensor_t* first = sd_result_get_image(generated, 0);
        result.width  = static_cast<int32_t>(sd_tensor_dim(first, 1));
        result.height = static_cast<int32_t>(sd_tensor_dim(first, 2));
        sd_result_free(generated);
        return true;
    }

private:
    sd_ctx_t*            context_ = nullptr;
    utilxx_base::Json    modelOptions_; ///< 模型 args 里的选项表键，生成时作默认值
};

/// 视频生成：和图片共用加载方式（同是 sd 上下文与选项表），只是调 sd_generate_video
class SdVideoModelImpl final : public VideoModel {
public:
    ~SdVideoModelImpl() override {
        if (context_ != nullptr) {
            sd_ctx_free(context_);
            context_ = nullptr;
        }
    }

    bool load(const ModelSpec& spec, int32_t threads, const std::string& backend, std::string& error) {
        if (!std::filesystem::exists(pathFromUtf8(spec.path))) {
            error = "model path does not exist: " + spec.path;
            return false;
        }
        sd_ctx_opt_t* options = sd_ctx_opt_create();
        if (options == nullptr) {
            error = "failed to create stable-diffusion options";
            return false;
        }
        sd_opt_set_string(options, "model_path", spec.path.c_str());
        sd_opt_set_int(options, "n_threads", spec.threads > 0 ? spec.threads : threads);
        if (!backend.empty() && backend != "auto") {
            sd_opt_set_string(options, "backend", backend.c_str());
        }
        applyOptions(options, spec.options);
        modelOptions_         = spec.options;
        const sd_status_t status = sd_ctx_create(options, &context_);
        sd_opt_free(options);
        if (status != SD_STATUS_OK || context_ == nullptr) {
            const char* reason = sd_get_last_error();
            error = reason != nullptr ? reason : "failed to create the stable-diffusion context";
            return false;
        }
        return true;
    }

    bool generate(
        const VideoRequest& request,
        VideoResult&        result,
        const CancelCheck&  cancel,
        std::string&       error
    ) override {
        if (context_ == nullptr) {
            error = "model is not loaded";
            return false;
        }
        sd_vid_gen_opt_t* options = sd_vid_gen_opt_create();
        if (options == nullptr) {
            error = "failed to create video generation options";
            return false;
        }
        // 先铺模型 args 里的选项表键，再覆盖工具显式给出的值
        applyOptions(options, modelOptions_);
        sd_opt_set_string(options, "prompt", request.prompt.c_str());
        sd_opt_set_string(options, "negative_prompt", request.negativePrompt.c_str());
        if (request.width > 0) {
            sd_opt_set_int(options, "width", request.width);
        }
        if (request.height > 0) {
            sd_opt_set_int(options, "height", request.height);
        }
        if (request.videoFrames > 0) {
            sd_opt_set_int(options, "video_frames", request.videoFrames);
        }
        if (request.fps > 0) {
            sd_opt_set_int(options, "fps", request.fps);
        }
        if (request.seed != VideoRequest::kSeedUnset) {
            sd_opt_set_int(options, "seed", request.seed);
        }
        if (request.steps > 0) {
            sd_opt_set_int(options, "sample.steps", request.steps);
        }
        if (request.cfgScale > 0.0f) {
            sd_opt_set_float(options, "sample.guidance.txt_cfg", request.cfgScale);
        }
        if (!request.sampler.empty()) {
            sd_opt_set_string(options, "sample.method", request.sampler.c_str());
        }

        // 取消：和图片一样，另起一个轻量线程定期检查后调取消接口
        std::atomic<bool> finished{false};
        std::thread       watcher;
        if (static_cast<bool>(cancel)) {
            watcher = std::thread([this, &cancel, &finished] {
                while (!finished.load()) {
                    if (cancel()) {
                        sd_cancel_generation(context_, SD_CANCEL_ALL);
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            });
        }

        sd_result_t*      generated = nullptr;
        const sd_status_t status    = sd_generate_video(context_, options, &generated);
        sd_opt_free(options);

        finished.store(true);
        if (watcher.joinable()) {
            watcher.join();
        }

        if (status != SD_STATUS_OK || generated == nullptr) {
            const char* reason = sd_get_last_error();
            error = reason != nullptr ? reason : "video generation failed";
            if (generated != nullptr) {
                sd_result_free(generated);
            }
            return false;
        }

        const sd_video_t* video = sd_result_get_video(generated);
        const sd_audio_t* audio = sd_result_get_audio(generated);
        if (video == nullptr || video->data == nullptr) {
            sd_result_free(generated);
            error = "the engine returned no video";
            return false;
        }

        std::error_code ec;
        const auto      parent = pathFromUtf8(request.outputPath).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
        }

        std::string saveError;
        if (!saveVideoViaDgl(context_, video, audio, request.outputPath, saveError)) {
            sd_result_free(generated);
            error = saveError;
            return false;
        }

        const sd_tensor_t* frames = video->data;
        result.path               = request.outputPath;
        result.width              = static_cast<int32_t>(sd_tensor_dim(frames, 1));
        result.height             = static_cast<int32_t>(sd_tensor_dim(frames, 2));
        result.frames             = static_cast<int32_t>(sd_tensor_dim(frames, 3));
        result.fps                = sd_result_get_fps(generated);
        if (result.fps <= 0) {
            result.fps = video->fps;
        }
        if (result.fps > 0) {
            result.seconds = static_cast<double>(result.frames) / static_cast<double>(result.fps);
        }
        if (audio != nullptr && audio->data != nullptr && audio->sample_rate > 0) {
            result.hasAudio        = true;
            result.audioSampleRate = static_cast<int32_t>(audio->sample_rate);
            result.audioChannels   = static_cast<int32_t>(sd_tensor_dim(audio->data, 0));
            const int64_t samples   = sd_tensor_dim(audio->data, 1);
            result.audioSeconds    = static_cast<double>(samples) / static_cast<double>(audio->sample_rate);
        }
        sd_result_free(generated);
        return true;
    }

private:
    sd_ctx_t*         context_ = nullptr;
    utilxx_base::Json modelOptions_; ///< 模型 args 里的选项表键，生成时作默认值
};

} // namespace

SdEngine::SdEngine(int32_t threads, std::string backend, LogFn log)
    : threads_(threads), backend_(std::move(backend)), log_(std::move(log)) {
    if (log_) {
        {
            std::lock_guard<std::mutex> lock(logState_.mutex);
            logState_.sink = log_;
        }
        sd_set_log_callback(sdLogTrampoline, &logState_);
        logInstalled_ = true;
    }
}

SdEngine::~SdEngine() {
    if (!logInstalled_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(logState_.mutex);
        logState_.sink = {};
    }
    sd_set_log_callback(nullptr, nullptr);
}

std::unique_ptr<ImageModel> SdEngine::load(const ModelSpec& spec, std::string& error) {
    auto model = std::make_unique<SdModelImpl>();
    if (!model->load(spec, threads_, backend_, error)) {
        return nullptr;
    }
    return model;
}

std::unique_ptr<VideoModel> SdEngine::loadVideo(const ModelSpec& spec, std::string& error) {
    auto model = std::make_unique<SdVideoModelImpl>();
    if (!model->load(spec, threads_, backend_, error)) {
        return nullptr;
    }
    return model;
}

std::string SdEngine::version() {
    const char* version = sd_version();
    return version != nullptr ? version : "";
}

} // namespace agentxx_ggml
