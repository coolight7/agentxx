/// ONNX Runtime 封装实现
#include "onnx_engine.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <stdexcept>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <limits.h>
#include <unistd.h>
#endif

#include "onnxruntime_c_api.h"

namespace agentxx_paddle_ocr {

namespace {

#if XX_IS_WIN_D
using LibraryHandle = HMODULE;
#else
using LibraryHandle = void*;
#endif

const char* kDllName =
#if XX_IS_WIN_D
    "onnxruntime.dll";
#elif XX_IS_MACOS_D
    "libonnxruntime.dylib";
#else
    "libonnxruntime.so";
#endif

/// 动态库里的入口: 返回 C API 表的查询对象
using OrtGetApiBaseFn = const OrtApiBase*(ORT_API_CALL*)();

LibraryHandle openLibrary(const std::wstring& path) {
#if XX_IS_WIN_D
    return ::LoadLibraryW(path.c_str());
#else
    (void)path;
    return nullptr;
#endif
}

std::string libraryError() {
#if XX_IS_WIN_D
    return "error code " + std::to_string(static_cast<unsigned long>(::GetLastError()));
#else
    const char* reason = ::dlerror();
    return reason != nullptr ? std::string{reason} : std::string{"unknown error"};
#endif
}

} // namespace

std::wstring utf8ToWide(std::string_view text) {
#if XX_IS_WIN_D
    if (text.empty()) {
        return {};
    }
    const int len = ::MultiByteToWideChar(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        nullptr,
        0
    );
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8,
        0,
        text.data(),
        static_cast<int>(text.size()),
        out.data(),
        len
    );
    return out;
#else
    return std::wstring(text.begin(), text.end());
#endif
}

std::string moduleDirectory() {
#if XX_IS_WIN_D
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&moduleDirectory),
            &module
        )) {
        return {};
    }
    wchar_t buffer[MAX_PATH];
    const DWORD length = ::GetModuleFileNameW(module, buffer, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return {};
    }
    const std::filesystem::path path(std::wstring(buffer, length));
    const std::u8string         text = path.parent_path().u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
#else
    Dl_info info{};
    if (::dladdr(reinterpret_cast<const void*>(&moduleDirectory), &info) == 0
        || info.dli_fname == nullptr) {
        return {};
    }
    const std::filesystem::path path(info.dli_fname);
    const std::u8string         text = path.parent_path().u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
#endif
}

OnnxEngine::~OnnxEngine() {
    unload();
}

void OnnxEngine::unload() {
    std::lock_guard<std::mutex> lock(mutex_);
    unloadLocked();
}

void OnnxEngine::unloadLocked() {
    if (api_ != nullptr) {
        if (session_ != nullptr) {
            api_->ReleaseSession(session_);
            session_ = nullptr;
        }
        if (options_ != nullptr) {
            api_->ReleaseSessionOptions(options_);
            options_ = nullptr;
        }
        if (env_ != nullptr) {
            api_->ReleaseEnv(env_);
            env_ = nullptr;
        }
    }
#if XX_IS_WIN_D
    if (library_ != nullptr) {
        ::FreeLibrary(static_cast<HMODULE>(library_));
    }
#else
    if (library_ != nullptr) {
        ::dlclose(library_);
    }
#endif
    library_        = nullptr;
    api_            = nullptr;
    inputName_.clear();
    outputNames_.clear();
    loadedModelPath_.clear();
    loadedLibraryPath_.clear();
}

bool OnnxEngine::loadLibrary(const std::string& path, std::string& error) {
#if XX_IS_WIN_D
    if (!path.empty()) {
        library_ = openLibrary(utf8ToWide(path));
        if (library_ == nullptr) {
            error = "cannot load onnxruntime dynamically loaded library: " + path + " ("
                    + libraryError() + ")";
            return false;
        }
        loadedLibraryPath_ = path;
        return true;
    }
    // 先找插件目录, 再交给系统搜索顺序
    const std::string beside = moduleDirectory();
    if (!beside.empty()) {
        const std::string candidate = beside + "/" + kDllName;
        if (std::filesystem::exists(std::filesystem::path(utf8ToWide(candidate)))) {
            library_ = openLibrary(utf8ToWide(candidate));
            if (library_ != nullptr) {
                loadedLibraryPath_ = candidate;
                return true;
            }
        }
    }
    library_ = ::LoadLibraryW(L"onnxruntime.dll");
    if (library_ == nullptr) {
        error = std::string{"cannot load onnxruntime.dll: put it next to the plugin, in the "
                            "application directory, or on PATH ("}
                + libraryError() + ")";
        return false;
    }
    loadedLibraryPath_ = "onnxruntime.dll";
    return true;
#else
    std::string candidate = path;
    if (candidate.empty()) {
        const std::string beside = moduleDirectory();
        candidate = beside.empty() ? std::string{kDllName} : beside + "/" + kDllName;
    }
    library_ = ::dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (library_ == nullptr && path.empty()) {
        library_ = ::dlopen(kDllName, RTLD_NOW | RTLD_LOCAL);
        candidate = kDllName;
    }
    if (library_ == nullptr) {
        error = "cannot load " + candidate + " (" + libraryError() + ")";
        return false;
    }
    loadedLibraryPath_ = candidate;
    return true;
#endif
}

bool OnnxEngine::bindApi(std::string& error) {
#if XX_IS_WIN_D
    auto* symbol = ::GetProcAddress(static_cast<HMODULE>(library_), "OrtGetApiBase");
#else
    auto* symbol = ::dlsym(library_, "OrtGetApiBase");
#endif
    if (symbol == nullptr) {
        error = "loaded onnxruntime library has no OrtGetApiBase";
        return false;
    }
    const auto getBase = reinterpret_cast<OrtGetApiBaseFn>(symbol);
    const OrtApiBase* base = getBase();
    if (base == nullptr) {
        error = "OrtGetApiBase returned null";
        return false;
    }
    // 头文件可能比运行库新: 从最高版本往下找一个双方都支持的版本
    for (int version = ORT_API_VERSION; version >= 16; --version) {
        api_ = base->GetApi(static_cast<uint32_t>(version));
        if (api_ != nullptr) {
            return true;
        }
    }
    error = "onnxruntime library is too old (API version " + std::to_string(ORT_API_VERSION)
            + " required)";
    return false;
}

bool OnnxEngine::createSession(const std::string& modelPath, std::string& error) {
    OrtStatus* status = api_->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "agentxx_paddle_ocr", &env_);
    if (status != nullptr) {
        error = std::string{"CreateEnv failed: "} + api_->GetErrorMessage(status);
        api_->ReleaseStatus(status);
        return false;
    }
    status = api_->CreateSessionOptions(&options_);
    if (status != nullptr) {
        error = std::string{"CreateSessionOptions failed: "} + api_->GetErrorMessage(status);
        api_->ReleaseStatus(status);
        return false;
    }
    api_->SetSessionGraphOptimizationLevel(options_, ORT_ENABLE_ALL);

#if XX_IS_WIN_D
    const std::wstring widePath = utf8ToWide(modelPath);
    status = api_->CreateSession(env_, widePath.c_str(), options_, &session_);
#else
    status = api_->CreateSession(env_, modelPath.c_str(), options_, &session_);
#endif
    if (status != nullptr) {
        error = "CreateSession failed: " + std::string{api_->GetErrorMessage(status)};
        api_->ReleaseStatus(status);
        return false;
    }

    OrtAllocator* allocator = nullptr;
    if (api_->GetAllocatorWithDefaultOptions(&allocator) != nullptr || allocator == nullptr) {
        error = "GetAllocatorWithDefaultOptions failed";
        return false;
    }

    size_t inputCount = 0;
    if (api_->SessionGetInputCount(session_, &inputCount) != nullptr || inputCount == 0) {
        error = "model has no input";
        return false;
    }
    char* inputName = nullptr;
    if (api_->SessionGetInputName(session_, 0, allocator, &inputName) != nullptr
        || inputName == nullptr) {
        error = "cannot read model input name";
        return false;
    }
    inputName_ = inputName;
    api_->AllocatorFree(allocator, inputName);

    size_t outputCount = 0;
    if (api_->SessionGetOutputCount(session_, &outputCount) != nullptr || outputCount == 0) {
        error = "model has no output";
        return false;
    }
    outputNames_.reserve(outputCount);
    for (size_t i = 0; i < outputCount; ++i) {
        char* name = nullptr;
        if (api_->SessionGetOutputName(session_, i, allocator, &name) != nullptr
            || name == nullptr) {
            error = "cannot read model output name";
            return false;
        }
        outputNames_.emplace_back(name);
        api_->AllocatorFree(allocator, name);
    }
    return true;
}

bool OnnxEngine::load(
    const std::string& libraryPath,
    const std::string& modelPath,
    std::string&       error
) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_ != nullptr && loadedModelPath_ == modelPath && loadedLibraryPath_ == libraryPath) {
        return true;
    }
    // 同一个函数里已经持有锁: 内部释放走 unloadLocked
    unloadLocked();
    if (modelPath.empty()) {
        error = "model path is empty";
        return false;
    }
    const bool modelExists =
#if XX_IS_WIN_D
        std::filesystem::exists(std::filesystem::path(utf8ToWide(modelPath)));
#else
        std::filesystem::exists(std::filesystem::path(modelPath));
#endif
    if (!modelExists) {
        error = "model file not found: " + modelPath;
        return false;
    }
    if (!loadLibrary(libraryPath, error)) {
        return false;
    }
    if (!bindApi(error)) {
        unloadLocked();
        return false;
    }
    if (!createSession(modelPath, error)) {
        unloadLocked();
        return false;
    }
    loadedModelPath_ = modelPath;
    return true;
}

bool OnnxEngine::run(
    const FloatTensor&         input,
    std::vector<FloatTensor>&  outputs,
    std::string&               error
) {
    std::lock_guard<std::mutex> lock(mutex_);
    outputs.clear();
    if (api_ == nullptr || session_ == nullptr) {
        error = "model is not loaded";
        return false;
    }
    if (input.data.empty() || input.shape.empty()) {
        error = "input tensor is empty";
        return false;
    }

    OrtMemoryInfo* memoryInfo = nullptr;
    OrtStatus*     status = api_->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memoryInfo);
    if (status != nullptr || memoryInfo == nullptr) {
        if (status != nullptr) {
            error = std::string{"CreateCpuMemoryInfo failed: "} + api_->GetErrorMessage(status);
            api_->ReleaseStatus(status);
        } else {
            error = "CreateCpuMemoryInfo returned null";
        }
        return false;
    }

    OrtValue* inputValue = nullptr;
    status               = api_->CreateTensorWithDataAsOrtValue(
        memoryInfo,
        const_cast<float*>(input.data.data()),
        input.data.size() * sizeof(float),
        input.shape.data(),
        input.shape.size(),
        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
        &inputValue
    );
    api_->ReleaseMemoryInfo(memoryInfo);
    if (status != nullptr || inputValue == nullptr) {
        if (status != nullptr) {
            error = std::string{"CreateTensorWithDataAsOrtValue failed: "}
                    + api_->GetErrorMessage(status);
            api_->ReleaseStatus(status);
        } else {
            error = "CreateTensorWithDataAsOrtValue returned null";
        }
        return false;
    }

    const char* inputNames[1] = {inputName_.c_str()};
    std::vector<const char*> outputNames;
    outputNames.reserve(outputNames_.size());
    for (const auto& name : outputNames_) {
        outputNames.push_back(name.c_str());
    }
    std::vector<OrtValue*> outputValues(outputNames.size(), nullptr);
    status = api_->Run(
        session_,
        nullptr,
        inputNames,
        const_cast<const OrtValue**>(&inputValue),
        1,
        outputNames.data(),
        outputValues.size(),
        outputValues.data()
    );
    api_->ReleaseValue(inputValue);
    if (status != nullptr) {
        error = std::string{"inference failed: "} + api_->GetErrorMessage(status);
        api_->ReleaseStatus(status);
        for (auto* value : outputValues) {
            if (value != nullptr) {
                api_->ReleaseValue(value);
            }
        }
        return false;
    }

    bool ok = true;
    for (auto* value : outputValues) {
        if (value == nullptr) {
            error = "inference returned no output";
            ok    = false;
            break;
        }
        OrtTensorTypeAndShapeInfo* info = nullptr;
        if (api_->GetTensorTypeAndShape(value, &info) != nullptr || info == nullptr) {
            error = "cannot read output tensor info";
            ok    = false;
            break;
        }
        size_t dims = 0;
        if (api_->GetDimensionsCount(info, &dims) != nullptr) {
            error = "cannot read output dimension count";
            ok    = false;
            api_->ReleaseTensorTypeAndShapeInfo(info);
            break;
        }
        FloatTensor tensor;
        tensor.shape.resize(dims);
        if (dims > 0 && api_->GetDimensions(info, tensor.shape.data(), dims) != nullptr) {
            error = "cannot read output dimensions";
            ok    = false;
            api_->ReleaseTensorTypeAndShapeInfo(info);
            break;
        }
        size_t elements = 0;
        if (api_->GetTensorShapeElementCount(info, &elements) != nullptr) {
            error = "cannot read output element count";
            ok    = false;
            api_->ReleaseTensorTypeAndShapeInfo(info);
            break;
        }
        void* raw = nullptr;
        if (api_->GetTensorMutableData(value, &raw) != nullptr || raw == nullptr) {
            error = "cannot read output data";
            ok    = false;
            api_->ReleaseTensorTypeAndShapeInfo(info);
            break;
        }
        tensor.data.assign(static_cast<float*>(raw), static_cast<float*>(raw) + elements);
        api_->ReleaseTensorTypeAndShapeInfo(info);
        outputs.push_back(std::move(tensor));
    }
    for (auto* value : outputValues) {
        if (value != nullptr) {
            api_->ReleaseValue(value);
        }
    }
    return ok;
}

} // namespace agentxx_paddle_ocr
