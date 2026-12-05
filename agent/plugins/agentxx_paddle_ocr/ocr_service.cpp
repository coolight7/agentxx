/// OCR 调用流程的实现
#include "ocr_service.h"

#include "http_util.h"
#include "image_io.h"
#include "ocr_layout.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace agentxx_paddle_ocr {

namespace {

std::filesystem::path pathFromUtf8(std::string_view text) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size())
    );
}

std::string currentDirectory() {
    std::error_code code;
    const auto      path = std::filesystem::current_path(code);
    if (code) {
        return {};
    }
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string lowerCase(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch));
    }
    return out;
}

bool readFileBytes(const std::string& path, std::vector<uint8_t>& bytes, std::string& error) {
    std::ifstream file(pathFromUtf8(path), std::ios::binary);
    if (!file) {
        error = "cannot open image file: " + path;
        return false;
    }
    bytes.assign(
        std::istreambuf_iterator<char>(file),
        std::istreambuf_iterator<char>()
    );
    if (bytes.empty()) {
        error = "image file is empty: " + path;
        return false;
    }
    return true;
}

/// 读入图片字节; 网络图片经主程序网络接口取回
bool loadImageBytes(
    const OcrRuntime&     runtime,
    const std::string&    image,
    const std::string&    workDir,
    std::vector<uint8_t>& bytes,
    std::string&          error
) {
    if (isHttpUrl(image)) {
        const HttpResult result = httpFetch(
            runtime.host,
            runtime.net,
            runtime.scheduler,
            image,
            "GET",
            {},
            "{}",
            "bytes",
            30000
        );
        if (!result.accepted) {
            error = "cannot download image: "
                    + (result.error.empty() ? std::string{"request rejected"} : result.error);
            return false;
        }
        if (result.status != 200) {
            error = "cannot download image: HTTP " + std::to_string(result.status);
            return false;
        }
        if (result.bodyBase64.empty() || !base64Decode(result.bodyBase64, bytes)) {
            error = "downloaded image body is empty or not valid base64";
            return false;
        }
        return true;
    }
    const std::string fullPath = isAbsolutePath(image) ? image : resolvePath(workDir, image);
    return readFileBytes(fullPath, bytes, error);
}

std::string resolveModelDir(const OcrConfig& config) {
    if (isAbsolutePath(config.modelDir)) {
        return config.modelDir;
    }
    return resolvePath(currentDirectory(), config.modelDir);
}

/// VL 服务地址: 配置优先; 自动启动时用本机端口
std::string vlAddress(const VlConfig& config) {
    const std::string configured = trimSpace(config.baseUrl);
    if (!configured.empty()) {
        return configured;
    }
    return "http://127.0.0.1:" + std::to_string(config.port) + "/v1";
}

std::string vlPrompt(bool markdown) {
    if (markdown) {
        return "Convert the document in the image to Markdown. Keep the reading order, "
               "headings, lists, tables and formulas. Output only the Markdown, without "
               "code fences or explanations.";
    }
    return "Extract all text from the image in reading order. Output only the text, "
           "without explanations.";
}

utilxx_base::Json linesToJson(const std::vector<TextLine>& lines) {
    utilxx_base::Json array = utilxx_base::Json::array();
    for (const auto& line : lines) {
        if (line.text.empty()) {
            continue;
        }
        utilxx_base::Json item = utilxx_base::Json::object();
        item["text"]  = line.text;
        item["score"] = static_cast<double>(line.score);
        item["box"]   = utilxx_base::Json::array({
            static_cast<double>(line.box.x1),
            static_cast<double>(line.box.y1),
            static_cast<double>(line.box.x2),
            static_cast<double>(line.box.y2),
        });
        array.push_back(std::move(item));
    }
    return array;
}

} // namespace

OcrOutcome runOcr(
    const OcrRuntime&  runtime,
    const OcrRequest&  request,
    const CancelCheck& canceled
) {
    const auto begin = std::chrono::steady_clock::now();
    OcrOutcome out;
    auto finish = [&out, begin]() {
        out.elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - begin
        )
                            .count();
        return out;
    };

    if (request.image.empty()) {
        out.error = "image is required";
        return finish();
    }
    if (canceled && canceled()) {
        out.error = "canceled";
        return finish();
    }

    std::vector<uint8_t> bytes;
    std::string          error;
    if (!loadImageBytes(runtime, request.image, request.workDir, bytes, error)) {
        out.error = error;
        return finish();
    }

    Image image;
    if (!decodeImage(bytes.data(), bytes.size(), image, error)) {
        out.error = error;
        return finish();
    }

    const std::string backend = lowerCase(trimSpace(request.backend));
    const bool        wantVl  = backend == "vl"
                     || (backend != "ppocr" && request.markdown
                         && vlConfigured(runtime.config.vl));
    if (wantVl && runtime.vlServer != nullptr) {
        // 服务进程只起一份: 同一实例的 VL 调用串行进行
        std::unique_lock<std::mutex> vlLock;
        if (runtime.vlMutex != nullptr) {
            vlLock = std::unique_lock<std::mutex>(*runtime.vlMutex);
        }
        std::string vlError;
        if (!runtime.vlServer->ensureRunning(
                runtime.config.vl,
                resolveModelDir(runtime.config),
                runtime.host,
                runtime.net,
                runtime.scheduler,
                vlError
            )) {
            out.vlError = vlError;
            if (backend == "vl") {
                out.error = vlError;
                return finish();
            }
        } else {
            VlRequest vlRequest;
            vlRequest.baseUrl    = vlAddress(runtime.config.vl);
            vlRequest.model      = runtime.config.vl.model;
            vlRequest.prompt     = vlPrompt(request.markdown);
            vlRequest.mimeType   = guessImageMime(request.image, bytes.data(), bytes.size());
            vlRequest.imageBase64 = base64Encode(bytes.data(), bytes.size());
            vlRequest.timeoutMs  = runtime.config.vl.timeoutMs;
            const VlResult vlResult = callVlServer(
                runtime.host,
                runtime.net,
                runtime.scheduler,
                vlRequest
            );
            if (vlResult.ok) {
                out.ok      = true;
                out.text    = vlResult.text;
                out.backend = "vl";
                return finish();
            }
            out.vlError = vlResult.error;
            if (backend == "vl") {
                out.error = vlResult.error;
                return finish();
            }
        }
    } else if (backend == "vl") {
        out.error = "VL backend is unavailable in this plugin instance";
        return finish();
    }

    if (runtime.engine == nullptr) {
        out.error = "PP-OCRv6 engine is unavailable";
        return finish();
    }
    if (canceled && canceled()) {
        out.error = "canceled";
        return finish();
    }
    if (!runtime.engine->recognize(
            image,
            runtime.config,
            resolveModelDir(runtime.config),
            out.lines,
            error,
            canceled
        )) {
        out.error = error;
        return finish();
    }
    TextBuildOptions options;
    options.keepStructure = request.keepStructure;
    options.markdown      = request.markdown;
    out.text              = renderText(out.lines, options);
    out.ok                = true;
    out.backend           = "ppocr";
    return finish();
}

std::string formatOcrText(const OcrOutcome& outcome, bool withBoxes) {
    if (!outcome.ok) {
        return outcome.error;
    }
    std::string text = outcome.text;
    if (text.empty()) {
        text = "No text detected in the image.";
    }
    if (withBoxes && !outcome.lines.empty()) {
        utilxx_base::Json lines = linesToJson(outcome.lines);
        text += "\n\n[text boxes]\n" + lines.dump();
    }
    return text;
}

std::string ocrOutcomeToJson(const OcrOutcome& outcome) {
    utilxx_base::Json json = utilxx_base::Json::object();
    json["ok"]             = outcome.ok;
    if (!outcome.ok) {
        json["error"] = outcome.error;
        return json.dump();
    }
    json["backend"]   = outcome.backend;
    json["text"]      = outcome.text;
    json["elapsedMs"] = outcome.elapsedMs;
    json["lines"]     = linesToJson(outcome.lines);
    if (!outcome.vlError.empty()) {
        json["vlError"] = outcome.vlError;
    }
    return json.dump();
}

} // namespace agentxx_paddle_ocr
