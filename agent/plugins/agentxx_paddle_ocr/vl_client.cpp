/// PaddleOCR-VL 客户端与 llama-server 进程管理
#include "vl_client.h"

#include "http_util.h"
#include "image_io.h"
#include "onnx_engine.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace agentxx_paddle_ocr {

namespace {

/// 去掉首尾空白
std::string trim(std::string_view text) {
    size_t begin = 0;
    size_t end   = text.size();
    auto   space = [](char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
    while (begin < end && space(text[begin])) {
        ++begin;
    }
    while (end > begin && space(text[end - 1])) {
        --end;
    }
    return std::string{text.substr(begin, end - begin)};
}

/// 去掉模型输出外层的 ``` 围栏
std::string stripCodeFence(std::string text) {
    text = trim(text);
    if (text.rfind("```", 0) != 0) {
        return text;
    }
    const size_t firstLineEnd = text.find('\n');
    if (firstLineEnd == std::string::npos) {
        return text;
    }
    std::string inner = text.substr(firstLineEnd + 1);
    const size_t closing = inner.rfind("```");
    if (closing != std::string::npos) {
        inner = inner.substr(0, closing);
    }
    return trim(inner);
}

/// 服务根地址 (去掉末尾的 /v1) 与 health 地址
std::string serviceRoot(std::string_view baseUrl) {
    std::string root{baseUrl};
    while (!root.empty() && root.back() == '/') {
        root.pop_back();
    }
    if (root.size() >= 3 && root.compare(root.size() - 3, 3, "/v1") == 0) {
        root.resize(root.size() - 3);
    }
    return root;
}

/// Windows 命令行参数加引号
std::string quoteArg(std::string_view value) {
    const bool needQuote = value.find_first_of(" \t\"") != std::string_view::npos;
    if (!needQuote) {
        return std::string{value};
    }
    std::string out{"\""};
    for (const char ch : value) {
        if (ch == '"') {
            out += "\\\"";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}

} // namespace

bool vlConfigured(const VlConfig& config) {
    return !trim(config.baseUrl).empty() || config.autoStart;
}

std::string buildVlRequestJson(const VlRequest& request) {
    using utilxx_base::Json;
    Json content = Json::array();
    Json textPart = Json::object();
    textPart["type"] = "text";
    textPart["text"] = request.prompt;
    content.push_back(std::move(textPart));
    Json imagePart = Json::object();
    imagePart["type"] = "image_url";
    Json imageUrl = Json::object();
    imageUrl["url"] = "data:" + request.mimeType + ";base64," + request.imageBase64;
    imagePart["image_url"] = std::move(imageUrl);
    content.push_back(std::move(imagePart));

    Json message = Json::object();
    message["role"]    = "user";
    message["content"] = std::move(content);

    Json messages = Json::array();
    messages.push_back(std::move(message));

    Json body = Json::object();
    body["model"]       = request.model;
    body["messages"]    = std::move(messages);
    body["temperature"] = 0.0;
    body["max_tokens"]  = 8192;
    body["stream"]      = false;
    return body.dump();
}

bool parseVlResponse(std::string_view responseJson, std::string& text, std::string& error) {
    text.clear();
    if (responseJson.empty()) {
        error = "VL server returned an empty response";
        return false;
    }
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(std::string{responseJson});
    } catch (const std::exception& e) {
        error = std::string{"cannot parse VL response: "} + e.what();
        return false;
    }
    if (!parsed.is_object()) {
        error = "VL response is not a JSON object";
        return false;
    }
    // 服务端报错时 OpenAI 兼容接口会返回 error 字段
    if (parsed.contains("error")) {
        try {
            const auto& err = parsed["error"];
            if (err.is_string()) {
                error = err.get<std::string>();
            } else if (err.is_object() && err.contains("message")) {
                error = err["message"].get<std::string>();
            } else {
                error = err.dump();
            }
        } catch (...) {
            error = "VL server returned an error";
        }
        return false;
    }
    if (!parsed.contains("choices") || !parsed["choices"].is_array()
        || parsed["choices"].empty()) {
        error = "VL response has no choices";
        return false;
    }
    const auto& choice = parsed["choices"][0];
    std::string content;
    try {
        if (choice.contains("message") && choice["message"].is_object()
            && choice["message"].contains("content")) {
            const auto& value = choice["message"]["content"];
            if (value.is_string()) {
                content = value.get<std::string>();
            } else if (value.is_array()) {
                for (const auto& part : value) {
                    if (part.is_object() && part.contains("text") && part["text"].is_string()) {
                        content += part["text"].get<std::string>();
                    }
                }
            }
        } else if (choice.contains("text") && choice["text"].is_string()) {
            content = choice["text"].get<std::string>();
        }
    } catch (const std::exception& e) {
        error = std::string{"cannot read VL response content: "} + e.what();
        return false;
    }
    text = stripCodeFence(content);
    if (text.empty()) {
        error = "VL server returned empty text";
        return false;
    }
    return true;
}

VlResult callVlServer(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    const VlRequest&              request
) {
    VlResult out;
    std::string baseUrl = trim(request.baseUrl);
    while (!baseUrl.empty() && baseUrl.back() == '/') {
        baseUrl.pop_back();
    }
    if (baseUrl.empty()) {
        out.error = "VL backend address is empty";
        return out;
    }
    const std::string url  = baseUrl + "/chat/completions";
    const std::string body = buildVlRequestJson(request);
    const HttpResult  http = httpFetch(
        host,
        net,
        scheduler,
        url,
        "POST",
        body,
        R"({"Content-Type":"application/json"})",
        "text",
        request.timeoutMs
    );
    if (!http.accepted) {
        out.error = "cannot reach VL server at " + url + ": "
                    + (http.error.empty() ? std::string{"request rejected"} : http.error);
        return out;
    }
    if (http.status != 200) {
        out.error = "VL server returned HTTP " + std::to_string(http.status);
        if (!http.body.empty()) {
            out.error += ": " + http.body.substr(0, 300);
        } else if (!http.error.empty()) {
            out.error += ": " + http.error;
        }
        return out;
    }
    if (!parseVlResponse(http.body, out.text, out.error)) {
        return out;
    }
    out.ok = true;
    return out;
}

bool VlServerProcess::healthOk(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string_view              baseUrl,
    int                           timeoutMs
) {
    std::string root = serviceRoot(trim(baseUrl));
    if (root.empty()) {
        return false;
    }
    if (!root.empty() && root.back() == '/') {
        root.pop_back();
    }
    const HttpResult result = httpFetch(
        host,
        net,
        scheduler,
        root + "/health",
        "GET",
        {},
        "{}",
        "text",
        timeoutMs
    );
    return result.accepted && result.status == 200;
}

VlServerProcess::~VlServerProcess() {
    stop();
}

bool VlServerProcess::ensureRunning(
    const VlConfig&               config,
    const std::string&            modelDir,
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string&                  error
) {
    const std::string configuredAddress = trim(config.baseUrl);
    // 已经能连上 (外部启动的服务, 或本实例之前启动的) 就直接用
    if (!configuredAddress.empty()
        && healthOk(host, net, scheduler, configuredAddress, 3000)) {
        return true;
    }
    if (!config.autoStart) {
        if (configuredAddress.empty()) {
            error = "VL backend is not configured: set vl.base_url or enable vl.auto_start";
        } else {
            error = "VL server is not reachable at " + configuredAddress;
        }
        return false;
    }
    if (running_) {
        // 自己启动过但 health 不通: 先结束再重来
        stop();
    }

    const std::string modelPath  = resolvePath(modelDir, config.modelPath);
    const std::string mmprojPath = resolvePath(modelDir, config.mmprojPath);
    if (!std::filesystem::exists(std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(modelPath.data()), modelPath.size())
        ))) {
        error = "VL model file not found: " + modelPath;
        return false;
    }
    std::string exe = trim(config.serverExe);
    if (exe.empty()) {
        exe = "llama-server";
    }
    const std::string port = std::to_string(config.port);
    const std::string gpuLayers = std::to_string(config.gpuLayers);
    std::vector<std::string> args = {
        "--model", modelPath,
        "--mmproj", mmprojPath,
        "--alias", config.model,
        "--host", "127.0.0.1",
        "--port", port,
        "--ctx-size", "16384",
        "--n-gpu-layers", gpuLayers,
        "--parallel", "1",
    };

#if XX_IS_WIN_D
    std::wstring commandLine = utf8ToWide(quoteArg(exe));
    for (const auto& arg : args) {
        commandLine += L" ";
        commandLine += utf8ToWide(quoteArg(arg));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    const std::wstring application = utf8ToWide(exe);
    if (!::CreateProcessW(
            application.c_str(),
            commandLine.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &startup,
            &process
        )) {
        error = "cannot start llama-server (" + exe + "): error code "
                + std::to_string(static_cast<unsigned long>(::GetLastError()));
        return false;
    }
    ::CloseHandle(process.hThread);
    process_   = process.hProcess;
    processId_ = process.dwProcessId;
#else
    std::vector<std::string> argv;
    argv.push_back(exe);
    for (const auto& arg : args) {
        argv.push_back(arg);
    }
    std::vector<char*> raw;
    raw.reserve(argv.size() + 1);
    for (auto& item : argv) {
        raw.push_back(item.data());
    }
    raw.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    const int rc = posix_spawnp(&pid, exe.c_str(), &actions, nullptr, raw.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) {
        error = "cannot start llama-server (" + exe + "): " + std::strerror(rc);
        return false;
    }
    processId_ = static_cast<int>(pid);
#endif
    running_ = true;

    // 等 health 通过; 模型加载通常要几秒到几十秒
    const int waitMs = std::max(1000, config.startTimeoutMs);
    const auto deadline = std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(waitMs);
    std::string address = configuredAddress;
    if (address.empty()) {
        address = "http://127.0.0.1:" + port + "/v1";
    }
    while (std::chrono::steady_clock::now() < deadline) {
        if (healthOk(host, net, scheduler, address, 2000)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    stop();
    error = "llama-server did not become ready within " + std::to_string(waitMs) + " ms";
    return false;
}

void VlServerProcess::stop() {
    if (!running_) {
        return;
    }
#if XX_IS_WIN_D
    if (process_ != nullptr) {
        auto handle = static_cast<HANDLE>(process_);
        ::TerminateProcess(handle, 0);
        ::WaitForSingleObject(handle, 5000);
        ::CloseHandle(handle);
        process_ = nullptr;
    }
#else
    if (processId_ > 0) {
        ::kill(processId_, SIGTERM);
        // 给 2 秒退出时间, 超时再强杀
        for (int i = 0; i < 20; ++i) {
            int status = 0;
            const pid_t done = ::waitpid(processId_, &status, WNOHANG);
            if (done == processId_ || done < 0) {
                processId_ = 0;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (processId_ > 0) {
            ::kill(processId_, SIGKILL);
            int status = 0;
            ::waitpid(processId_, &status, 0);
            processId_ = 0;
        }
    }
#endif
    running_ = false;
}

} // namespace agentxx_paddle_ocr
