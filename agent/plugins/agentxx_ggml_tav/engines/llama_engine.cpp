#include "llama_engine.h"

#include "runtime/path_util.h"

#include "llama.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace agentxx_ggml_tav {

namespace {

/// llama.cpp 的日志回调是进程级的；这里用一个全局落点把日志转给插件日志。
/// 多个插件实例只会影响“日志写到哪”，不参与模型状态，因此用互斥量保护即可。
std::mutex g_logMutex;
LogFn      g_logSink;
/// 上一条转发的日志是否是警告以上；用于决定连续行（CONT）是否跟着转发
bool g_logSinkOpen = false;

void llamaLogTrampoline(ggml_log_level level, const char* text, void*) {
    if (text == nullptr) {
        return;
    }
    // 模型加载时会打上千行 INFO；只把警告与错误送到插件日志，
    // 否则 TUI 里会被日志冲满。
    const bool isWarn = level == GGML_LOG_LEVEL_WARN || level == GGML_LOG_LEVEL_ERROR;
    const bool isCont = level == GGML_LOG_LEVEL_CONT;
    LogFn      sink;
    bool       forward = false;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        sink    = g_logSink;
        forward = isWarn || (isCont && g_logSinkOpen);
        if (!isCont) {
            g_logSinkOpen = isWarn;
        }
    }
    if (!sink || !forward) {
        return;
    }
    // 上游日志常带换行；去掉尾部空行，避免插件日志里出现空行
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
    g_logSink      = std::move(sink);
    g_logSinkOpen = false;
}

struct AbortState {
    const CancelCheck* cancel = nullptr;
};

bool abortCallback(void* userData) {
    auto* state = static_cast<AbortState*>(userData);
    return state != nullptr && state->cancel != nullptr && (*state->cancel)();
}

std::string trimSuffix(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

/// 优先用请求指定的模板，其次模型自带；都没有时退回简单的对话格式
std::string buildPrompt(const llama_model* model, const LlmRequest& request) {
    const char* tmpl = request.chatTemplate.empty()
                           ? llama_model_chat_template(model, nullptr)
                           : request.chatTemplate.c_str();
    if (tmpl == nullptr) {
        std::string prompt;
        if (!request.system.empty()) {
            prompt += request.system;
            prompt += "\n\n";
        }
        prompt += "User: ";
        prompt += request.prompt;
        prompt += "\nAssistant:";
        return prompt;
    }

    std::vector<llama_chat_message> messages;
    if (!request.system.empty()) {
        messages.push_back({"system", request.system.c_str()});
    }
    messages.push_back({"user", request.prompt.c_str()});

    const int32_t needed = llama_chat_apply_template(
        tmpl,
        messages.data(),
        messages.size(),
        true,
        nullptr,
        0
    );
    if (needed <= 0) {
        return request.prompt;
    }
    std::string formatted(static_cast<size_t>(needed), '\0');
    const int32_t written = llama_chat_apply_template(
        tmpl,
        messages.data(),
        messages.size(),
        true,
        formatted.data(),
        needed
    );
    if (written < 0) {
        return request.prompt;
    }
    formatted.resize(static_cast<size_t>(written));
    return formatted;
}

bool tokenize(const llama_vocab* vocab, std::string_view text, bool addBos, std::vector<llama_token>& out, std::string& error) {
    const int32_t count = -llama_tokenize(
        vocab,
        text.data(),
        static_cast<int32_t>(text.size()),
        nullptr,
        0,
        addBos,
        true
    );
    if (count <= 0) {
        error = "failed to tokenize the prompt";
        return false;
    }
    out.resize(static_cast<size_t>(count));
    const int32_t written = llama_tokenize(
        vocab,
        text.data(),
        static_cast<int32_t>(text.size()),
        out.data(),
        static_cast<int32_t>(out.size()),
        addBos,
        true
    );
    if (written < 0) {
        error = "failed to tokenize the prompt";
        return false;
    }
    out.resize(static_cast<size_t>(written));
    return true;
}

/// 一批 token 从 `pos0` 开始写入 batch；需要时把最后一个 token 标成输出 logits。
/// 返回 false 表示 batch 放不下这批 token。
bool fillBatch(
    llama_batch_ext* batch,
    const llama_token* tokens,
    int32_t count,
    llama_pos pos0,
    bool logitsLast
) {
    llama_batch_ext_clear(batch);
    for (int32_t i = 0; i < count; ++i) {
        const int32_t   index = llama_batch_ext_add_token(batch, 0, tokens[i]);
        const llama_pos pos   = pos0 + i;
        if (index < 0 || !llama_batch_ext_set_pos(batch, index, &pos)) {
            return false;
        }
    }
    if (logitsLast) {
        return llama_batch_ext_set_output_logits(batch, count - 1, true);
    }
    return true;
}

/// 配置里的加载方式对应回调 llama 的 --load-mode / --mmap / --mlock
llama_load_mode mapLoadMode(ModelLoadMode mode) {
    switch (mode) {
        case ModelLoadMode::Mmap:
            return LLAMA_LOAD_MODE_MMAP;
        case ModelLoadMode::Mlock:
            return LLAMA_LOAD_MODE_MLOCK;
        case ModelLoadMode::MmapMlock:
            return LLAMA_LOAD_MODE_MMAP_MLOCK;
        case ModelLoadMode::DirectIo:
            return LLAMA_LOAD_MODE_DIRECT_IO;
        case ModelLoadMode::None:
            return LLAMA_LOAD_MODE_NONE;
        case ModelLoadMode::Auto:
        default:
            return LLAMA_LOAD_MODE_AUTO;
    }
}

class LlamaModelImpl final : public LlmModel {
public:
    ~LlamaModelImpl() override {
        if (context_ != nullptr) {
            llama_free(context_);
            context_ = nullptr;
        }
        if (model_ != nullptr) {
            llama_model_free(model_);
            model_ = nullptr;
        }
    }

    bool load(const ModelSpec& spec, int32_t threads, std::string& error) {
        if (!std::filesystem::exists(pathFromUtf8(spec.path))) {
            error = "model file does not exist: " + spec.path;
            return false;
        }
        llama_model_params params = llama_model_default_params();
        params.n_gpu_layers        = spec.gpuLayers; // 负数表示全部放到显存
        params.load_mode           = mapLoadMode(spec.loadMode);
        model_ = llama_model_load_from_file(spec.path.c_str(), params);
        if (model_ == nullptr) {
            error = "failed to load llama model: " + spec.path;
            return false;
        }
        vocab_ = llama_model_get_vocab(model_);

        llama_context_params ctxParams = llama_context_default_params();
        ctxParams.n_ctx     = static_cast<uint32_t>(spec.context > 0 ? spec.context : 32768);
        // 一次最多送多少 token：提示长度超过它时分批送，见 generate()
        ctxParams.n_batch   = static_cast<uint32_t>(spec.batchSize > 0 ? spec.batchSize : 2048);
        ctxParams.n_ubatch  = static_cast<uint32_t>(
            spec.ubatchSize > 0 ? spec.ubatchSize : static_cast<int32_t>(ctxParams.n_batch)
        );
        const int32_t modelThreads = spec.threads > 0 ? spec.threads : threads;
        ctxParams.n_threads        = modelThreads;
        ctxParams.n_threads_batch  = spec.threadsBatch > 0 ? spec.threadsBatch : modelThreads;
        ctxParams.flash_attn_type  = spec.flashAttn < 0
                                         ? LLAMA_FLASH_ATTN_TYPE_AUTO
                                         : (spec.flashAttn == 0 ? LLAMA_FLASH_ATTN_TYPE_DISABLED
                                                                : LLAMA_FLASH_ATTN_TYPE_ENABLED);
        ctxParams.no_perf          = true;
        context_ = llama_init_from_model(model_, ctxParams);
        if (context_ == nullptr) {
            error = "failed to create llama context (context length "
                    + std::to_string(ctxParams.n_ctx) + ")";
            return false;
        }
        nCtx_   = static_cast<int32_t>(llama_n_ctx(context_));
        nBatch_ = static_cast<int32_t>(ctxParams.n_batch);
        return true;
    }

    bool generate(
        const LlmRequest&  request,
        LlmResult&         result,
        const CancelCheck& cancel,
        std::string&       error
    ) override {
        if (context_ == nullptr) {
            error = "model is not loaded";
            return false;
        }
        const std::string prompt = buildPrompt(model_, request);
        std::vector<llama_token> promptTokens;
        if (!tokenize(vocab_, prompt, llama_vocab_get_add_bos(vocab_), promptTokens, error)) {
            return false;
        }
        if (static_cast<int32_t>(promptTokens.size()) >= nCtx_) {
            error = "prompt is longer than the context (" + std::to_string(promptTokens.size())
                    + " tokens, context " + std::to_string(nCtx_) + ")";
            return false;
        }

        int32_t maxTokens = request.maxTokens > 0 ? request.maxTokens : 512;
        maxTokens = std::min(maxTokens, nCtx_ - static_cast<int32_t>(promptTokens.size()));
        if (maxTokens <= 0) {
            error = "no room left in the context for generation";
            return false;
        }

        llama_memory_clear(llama_get_memory(context_), true);

        llama_sampler* sampler = llama_sampler_chain_init(llama_sampler_chain_default_params());
        if (sampler == nullptr) {
            error = "failed to create the sampler chain";
            return false;
        }
        if (request.temperature <= 0.0f) {
            llama_sampler_chain_add(sampler, llama_sampler_init_greedy());
        } else {
            llama_sampler_chain_add(sampler, llama_sampler_init_top_k(std::max<int32_t>(request.topK, 0)));
            llama_sampler_chain_add(
                sampler,
                llama_sampler_init_top_p(std::min(std::max(request.topP, 0.0f), 1.0f), 1)
            );
            llama_sampler_chain_add(sampler, llama_sampler_init_temp(request.temperature));
            llama_sampler_chain_add(
                sampler,
                llama_sampler_init_dist(request.seed == 0 ? LLAMA_DEFAULT_SEED : request.seed)
            );
        }

        llama_batch_ext* batch = llama_batch_ext_init(context_);
        if (batch == nullptr) {
            llama_sampler_free(sampler);
            error = "failed to create the token batch";
            return false;
        }

        AbortState abortState{&cancel};
        llama_set_abort_callback(context_, abortCallback, &abortState);

        std::string text;
        bool        ok         = true;
        int32_t     generated  = 0;
        llama_pos   position   = 0;

        // 提示可能比一次能送的最大 token 数长，按 nBatch_ 分批送入，只有最后一批要 logits。
        for (size_t done = 0; done < promptTokens.size();) {
            const int32_t chunk = std::min<int32_t>(
                nBatch_,
                static_cast<int32_t>(promptTokens.size() - done)
            );
            const bool last = done + static_cast<size_t>(chunk) >= promptTokens.size();
            if (!fillBatch(batch, promptTokens.data() + done, chunk, position, last)) {
                error = "failed to add the prompt tokens to the batch";
                ok    = false;
                break;
            }
            if (llama_process(context_, LLAMA_PROCESS_TYPE_DECODE, batch) != 0) {
                error = cancel() ? "canceled" : "llama_process failed on the prompt";
                ok    = false;
                break;
            }
            done += static_cast<size_t>(chunk);
            position += static_cast<llama_pos>(chunk);
        }

        while (ok && generated < maxTokens) {
            if (cancel()) {
                error = "canceled";
                ok    = false;
                break;
            }
            // 先用上一步留下的 logits 采样；提示刚送完时取的就是提示最后一个 token 的 logits
            const llama_token token = llama_sampler_sample(sampler, context_, -1);
            if (llama_vocab_is_eog(vocab_, token)) {
                break;
            }
            char        buffer[512];
            const int32_t pieceLength = llama_token_to_piece(
                vocab_,
                token,
                buffer,
                static_cast<int32_t>(sizeof(buffer)),
                0,
                true
            );
            if (pieceLength < 0) {
                error = "failed to convert a token to text";
                ok    = false;
                break;
            }
            text.append(buffer, static_cast<size_t>(pieceLength));
            generated++;

            bool stopped = false;
            for (const auto& stop : request.stop) {
                if (!stop.empty() && text.size() >= stop.size()
                    && text.compare(text.size() - stop.size(), stop.size(), stop) == 0) {
                    text.resize(text.size() - stop.size());
                    stopped = true;
                    break;
                }
            }
            if (stopped || generated >= maxTokens) {
                break;
            }

            // 把刚采样的 token 送回上下文，为下一次采样准备 logits
            if (!fillBatch(batch, &token, 1, position, true)) {
                error = "failed to add the generated token to the batch";
                ok    = false;
                break;
            }
            position += 1;
            if (llama_process(context_, LLAMA_PROCESS_TYPE_DECODE, batch) != 0) {
                error = cancel() ? "canceled" : "llama_process failed";
                ok    = false;
                break;
            }
        }

        llama_set_abort_callback(context_, nullptr, nullptr);
        llama_batch_ext_free(batch);
        llama_sampler_free(sampler);

        if (!ok) {
            return false;
        }
        result.text         = trimSuffix(std::move(text));
        result.promptTokens = static_cast<int32_t>(promptTokens.size());
        result.outputTokens = generated;
        return true;
    }

private:
    llama_model*       model_   = nullptr;
    llama_context*     context_ = nullptr;
    const llama_vocab* vocab_   = nullptr;
    int32_t            nCtx_    = 0;
    int32_t            nBatch_  = 0;
};

} // namespace

LlamaEngine::LlamaEngine(int32_t threads, LogFn log)
    : threads_(threads), log_(std::move(log)) {
    if (log_) {
        setProcessLogSink(log_);
        llama_log_set(llamaLogTrampoline, nullptr);
        logInstalled_ = true;
    }
}

LlamaEngine::~LlamaEngine() {
    if (!logInstalled_) {
        return;
    }
    // 插件实例很快销毁时不该再有日志回调指向已释放的日志对象。
    // 多个实例共用同一个上游回调时，这里清掉的是最近一次安装的落点，
    // 只影响日志输出，不影响模型状态。
    setProcessLogSink({});
    llama_log_set(nullptr, nullptr);
}

std::unique_ptr<LlmModel> LlamaEngine::load(const ModelSpec& spec, std::string& error) {
    auto model = std::make_unique<LlamaModelImpl>();
    if (!model->load(spec, threads_, error)) {
        return nullptr;
    }
    return model;
}

std::string LlamaEngine::version() {
    const char* version = llama_version();
    return version != nullptr ? version : "";
}

} // namespace agentxx_ggml_tav
