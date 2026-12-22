/// stable-diffusion.cpp 适配：图片 / 视频生成。
#pragma once

#include "runtime/engine.h"

#include <memory>
#include <string>

namespace agentxx_ggml {

class SdEngine {
public:
    SdEngine(int32_t threads, std::string backend, LogFn log);
    ~SdEngine();

    std::unique_ptr<ImageModel> load(const ModelSpec& spec, std::string& error);
    std::unique_ptr<VideoModel> loadVideo(const ModelSpec& spec, std::string& error);

    static std::string version();

private:
    int32_t         threads_ = 0;
    std::string     backend_;
    LogFn           log_;
    UpstreamLogState logState_; ///< sd 日志回调要用的状态
    bool            logInstalled_ = false;
};

} // namespace agentxx_ggml
