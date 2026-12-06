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

namespace agentxx_ggml_tav {

namespace {

/// sd.cpp 的日志回调也是进程级的，处理和 llama 一样：只影响日志去向。
std::mutex g_logMutex;
LogFn      g_logSink;

void sdLogTrampoline(sd_log_level_t level, const char* text, void*) {
    if (text == nullptr) {
        return;
    }
    // 只转发警告与错误：加载模型时上游会输出大量进度行。
    if (level != SD_LOG_WARN && level != SD_LOG_ERROR) {
        return;
    }
    LogFn sink;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        sink = g_logSink;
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

void setProcessLogSink(LogFn sink) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink = std::move(sink);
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

} // namespace

SdEngine::SdEngine(int32_t threads, std::string backend, LogFn log)
    : threads_(threads), backend_(std::move(backend)), log_(std::move(log)) {
    if (log_) {
        setProcessLogSink(log_);
        sd_set_log_callback(sdLogTrampoline, nullptr);
        logInstalled_ = true;
    }
}

SdEngine::~SdEngine() {
    if (logInstalled_) {
        setProcessLogSink({});
        sd_set_log_callback(nullptr, nullptr);
    }
}

std::unique_ptr<ImageModel> SdEngine::load(const ModelSpec& spec, std::string& error) {
    auto model = std::make_unique<SdModelImpl>();
    if (!model->load(spec, threads_, backend_, error)) {
        return nullptr;
    }
    return model;
}

std::string SdEngine::version() {
    const char* version = sd_version();
    return version != nullptr ? version : "";
}

} // namespace agentxx_ggml_tav
