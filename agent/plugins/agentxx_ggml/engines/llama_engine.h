/// llama.cpp 适配：文本生成。
#pragma once

#include "runtime/engine.h"

#include <memory>
#include <string>

namespace agentxx_ggml {

class LlamaEngine {
public:
    explicit LlamaEngine(int32_t threads, LogFn log);
    ~LlamaEngine();

    /// 加载一个 GGUF 模型；失败时写 `error`
    std::unique_ptr<LlmModel> load(const ModelSpec& spec, std::string& error);

    /// 上游版本字符串（状态工具展示用）
    static std::string version();

private:
    int32_t threads_ = 0;
    LogFn   log_;
    UpstreamLogState logState_; ///< llama 日志回调要用的状态
    bool    logInstalled_ = false;
};

} // namespace agentxx_ggml
