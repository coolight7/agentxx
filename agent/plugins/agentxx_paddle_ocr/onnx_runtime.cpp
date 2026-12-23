/// ONNX Runtime 封装的实现
#include "onnx_runtime.h"

#include "onnxruntime_c_api.h"

#include <mutex>

#if XX_IS_WIN_D
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace agentxx_paddle_ocr {

namespace {

/// 运行库提供的 API 表: 头文件与运行库版本不同时向下找一个双方都支持的版本
const OrtApi* resolveOrtApi() {
    const OrtApiBase* base = OrtGetApiBase();
    if (base == nullptr) {
        return static_cast<const OrtApi*>(nullptr);
    }
    for (int version = ORT_API_VERSION; version >= 16; --version) {
        if (const OrtApi* found = base->GetApi(static_cast<uint32_t>(version)); found != nullptr) {
            return found;
        }
    }
    return static_cast<const OrtApi*>(nullptr);
}

std::string statusMessage(const OrtApi* api, OrtStatus* status, const std::string& what) {
    std::string message = what + ": ";
    message += api->GetErrorMessage(status);
    api->ReleaseStatus(status);
    return message;
}

/// 返回是否成功; 失败时把状态里的文字写进 [error]
bool okStatus(const OrtApi* api, OrtStatus* status, std::string& error, const std::string& what) {
    if (status == nullptr) {
        return true;
    }
    error = statusMessage(api, status, what);
    return false;
}

std::string joinShape(const std::vector<int64_t>& shape) {
    std::string text{"["};
    for (size_t i = 0; i < shape.size(); ++i) {
        if (i > 0) {
            text += ", ";
        }
        text += std::to_string(shape[i]);
    }
    text += "]";
    return text;
}

/// 取某个输入的类型信息; 调用方用完 [infoOut] 后必须 ReleaseTypeInfo([typeInfoOut])
bool inputTensorInfo(
    const OrtApi*                       api,
    OrtSession*                         session,
    size_t                              index,
    OrtTypeInfo**                       typeInfoOut,
    const OrtTensorTypeAndShapeInfo**   infoOut
) {
    *typeInfoOut = nullptr;
    *infoOut     = nullptr;
    OrtTypeInfo* typeInfo = nullptr;
    if (api->SessionGetInputTypeInfo(session, index, &typeInfo) != nullptr) {
        return false;
    }
    const OrtTensorTypeAndShapeInfo* info = nullptr;
    OrtStatus* castStatus = api->CastTypeInfoToTensorInfo(typeInfo, &info);
    if (castStatus != nullptr) {
        api->ReleaseStatus(castStatus);
        api->ReleaseTypeInfo(typeInfo);
        return false;
    }
    *typeInfoOut = typeInfo;
    *infoOut     = info;
    return info != nullptr;
}

} // namespace

std::wstring utf8ToWide(const std::string& text) {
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

struct OrtRuntime::State {
    std::mutex    mutex;
    const OrtApi* api      = nullptr;
    bool          apiTried = false;
    OrtEnv*       env      = nullptr;
    bool          envTried = false;
    std::string   envError;
};

OrtRuntime::OrtRuntime()
    : state_(std::make_unique<State>()) {}

OrtRuntime::~OrtRuntime() = default;

const OrtApi* OrtRuntime::api(std::string* error) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->apiTried) {
        state_->api      = resolveOrtApi();
        state_->apiTried = true;
    }
    if (state_->api == nullptr && error != nullptr) {
        *error = "ONNX Runtime API is unavailable (header and runtime mismatch?)";
    }
    return state_->api;
}

OrtEnv* OrtRuntime::env(std::string& error) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->envTried) {
        state_->envTried = true;
        if (!state_->apiTried) {
            state_->api      = resolveOrtApi();
            state_->apiTried = true;
        }
        if (state_->api == nullptr) {
            state_->envError = "ONNX Runtime API is unavailable (header and runtime mismatch?)";
        } else {
            OrtStatus* status = state_->api->CreateEnv(
                ORT_LOGGING_LEVEL_WARNING,
                "agentxx_paddle_ocr",
                &state_->env
            );
            if (status != nullptr) {
                state_->envError
                    = std::string{"CreateEnv failed: "} + state_->api->GetErrorMessage(status);
                state_->api->ReleaseStatus(status);
                state_->env = nullptr;
            }
        }
    }
    if (state_->env == nullptr) {
        error = state_->envError.empty()
                    ? std::string{"ONNX Runtime environment is unavailable"}
                    : state_->envError;
        return nullptr;
    }
    return state_->env;
}

struct OrtModel::Impl {
    std::shared_ptr<OrtRuntime> runtime = std::make_shared<OrtRuntime>();
    OrtSession*              session = nullptr;
    OrtMemoryInfo*           memory  = nullptr;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::string              modelPath;
    std::mutex               mutex;

    /// 释放会话与内存 (调用方已持有 mutex)
    void unloadLocked() {
        const OrtApi* api = runtime->api();
        if (api != nullptr) {
            if (session != nullptr) {
                api->ReleaseSession(session);
                session = nullptr;
            }
            if (memory != nullptr) {
                api->ReleaseMemoryInfo(memory);
                memory = nullptr;
            }
        }
        inputs.clear();
        outputs.clear();
        modelPath.clear();
    }
};

OrtModel::OrtModel()
    : impl_(std::make_unique<Impl>()) {}

OrtModel::~OrtModel() {
    unload();
}

void OrtModel::useRuntime(const std::shared_ptr<OrtRuntime>& runtime) {
    if (runtime == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->session != nullptr) {
        return; // 已经加载的会话建在旧环境上，不替换
    }
    impl_->runtime = runtime;
}

bool OrtModel::loaded() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->session != nullptr;
}

const std::string& OrtModel::modelPath() const noexcept {
    return impl_->modelPath;
}

std::vector<std::string> OrtModel::inputNames() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->inputs;
}

std::vector<std::string> OrtModel::outputNames() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->outputs;
}

std::vector<int64_t> OrtModel::inputShape(size_t index) const {
    std::vector<int64_t> shape;
    const OrtApi* api = impl_->runtime->api();
    if (api == nullptr || impl_->session == nullptr || index >= impl_->inputs.size()) {
        return shape;
    }
    OrtTypeInfo*                       typeInfo = nullptr;
    const OrtTensorTypeAndShapeInfo*   info     = nullptr;
    if (inputTensorInfo(api, impl_->session, index, &typeInfo, &info)) {
        size_t     count  = 0;
        OrtStatus* status = api->GetDimensionsCount(info, &count);
        if (status == nullptr && count > 0) {
            shape.assign(count, -1);
            status = api->GetDimensions(info, shape.data(), count);
        }
        if (status != nullptr) {
            api->ReleaseStatus(status);
            shape.clear();
        }
    }
    if (typeInfo != nullptr) {
        api->ReleaseTypeInfo(typeInfo);
    }
    return shape;
}

TensorDtype OrtModel::inputType(size_t index) const {
    const OrtApi* api = impl_->runtime->api();
    if (api == nullptr || impl_->session == nullptr || index >= impl_->inputs.size()) {
        return TensorDtype::Other;
    }
    OrtTypeInfo*                     typeInfo = nullptr;
    const OrtTensorTypeAndShapeInfo* info     = nullptr;
    if (!inputTensorInfo(api, impl_->session, index, &typeInfo, &info)) {
        if (typeInfo != nullptr) {
            api->ReleaseTypeInfo(typeInfo);
        }
        return TensorDtype::Other;
    }
    ONNXTensorElementDataType type   = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    OrtStatus*                status = api->GetTensorElementType(info, &type);
    api->ReleaseTypeInfo(typeInfo);
    if (status != nullptr) {
        api->ReleaseStatus(status);
        return TensorDtype::Other;
    }
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        return TensorDtype::Float32;
    }
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
        return TensorDtype::Int64;
    }
    return TensorDtype::Other;
}

void OrtModel::unload() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->unloadLocked();
}

bool OrtModel::load(const std::string& modelPath, std::string& error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->session != nullptr && impl_->modelPath == modelPath) {
        return true;
    }
    const OrtApi* api = impl_->runtime->api();
    if (api == nullptr) {
        error = "ONNX Runtime API is unavailable";
        return false;
    }
    std::string envError;
    OrtEnv*     env = impl_->runtime->env(envError);
    if (env == nullptr) {
        error = envError;
        return false;
    }
    if (impl_->session != nullptr) {
        impl_->unloadLocked();
    }

    OrtSessionOptions* options = nullptr;
    OrtStatus* status = api->CreateSessionOptions(&options);
    if (!okStatus(api, status, error, "CreateSessionOptions failed")) {
        return false;
    }
    api->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL);
    api->SetSessionExecutionMode(options, ORT_SEQUENTIAL);

#if XX_IS_WIN_D
    const std::wstring widePath = utf8ToWide(modelPath);
    status = api->CreateSession(env, widePath.c_str(), options, &impl_->session);
#else
    status = api->CreateSession(env, modelPath.c_str(), options, &impl_->session);
#endif
    api->ReleaseSessionOptions(options);
    if (!okStatus(api, status, error, "cannot load model " + modelPath)) {
        return false;
    }

    OrtMemoryInfo* memory = nullptr;
    status = api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &memory);
    if (!okStatus(api, status, error, "CreateCpuMemoryInfo failed")) {
        impl_->unloadLocked();
        return false;
    }
    impl_->memory = memory;

    // 输入/输出名只在加载时取一次
    OrtAllocator* allocator = nullptr;
    api->GetAllocatorWithDefaultOptions(&allocator);
    size_t inputCount = 0;
    status            = api->SessionGetInputCount(impl_->session, &inputCount);
    if (status != nullptr) {
        api->ReleaseStatus(status);
    }
    for (size_t i = 0; i < inputCount; ++i) {
        char* name = nullptr;
        if (api->SessionGetInputName(impl_->session, i, allocator, &name) != nullptr) {
            continue;
        }
        impl_->inputs.emplace_back(name);
        allocator->Free(allocator, name);
    }
    size_t outputCount = 0;
    status             = api->SessionGetOutputCount(impl_->session, &outputCount);
    if (status != nullptr) {
        api->ReleaseStatus(status);
    }
    for (size_t i = 0; i < outputCount; ++i) {
        char* name = nullptr;
        if (api->SessionGetOutputName(impl_->session, i, allocator, &name) != nullptr) {
            continue;
        }
        impl_->outputs.emplace_back(name);
        allocator->Free(allocator, name);
    }
    impl_->modelPath = modelPath;
    if (impl_->inputs.empty()) {
        error = "model has no inputs: " + modelPath;
        impl_->unloadLocked();
        return false;
    }
    return true;
}

bool OrtModel::run(
    const std::vector<OrtTensor>& inputs,
    std::vector<OrtTensor>&       outputs,
    std::string&                  error
) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // 调用方常复用同一个 error 字符串: 本次的结果只由本次调用决定
    error.clear();
    outputs.clear();
    const OrtApi* api = impl_->runtime->api();
    if (api == nullptr || impl_->session == nullptr) {
        error = "model is not loaded";
        return false;
    }
    if (inputs.size() != impl_->inputs.size()) {
        error = "model expects " + std::to_string(impl_->inputs.size()) + " inputs, got "
                + std::to_string(inputs.size());
        return false;
    }

    std::vector<OrtValue*> values(inputs.size(), nullptr);
    std::vector<const char*> names;
    names.reserve(inputs.size());
    for (size_t i = 0; i < impl_->inputs.size(); ++i) {
        names.push_back(impl_->inputs[i].c_str());
    }
    for (size_t i = 0; i < inputs.size(); ++i) {
        const OrtTensor& input    = inputs[i];
        const size_t     shapeLen = input.shape.size();
        OrtStatus*       status   = nullptr;
        if (input.integral()) {
            status = api->CreateTensorWithDataAsOrtValue(
                impl_->memory,
                const_cast<int64_t*>(input.ints.data()),
                input.ints.size() * sizeof(int64_t),
                input.shape.data(),
                shapeLen,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64,
                &values[i]
            );
        } else {
            status = api->CreateTensorWithDataAsOrtValue(
                impl_->memory,
                const_cast<float*>(input.floats.data()),
                input.floats.size() * sizeof(float),
                input.shape.data(),
                shapeLen,
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                &values[i]
            );
        }
        if (status != nullptr) {
            error = statusMessage(
                api,
                status,
                "cannot create input tensor " + std::to_string(i) + " " + joinShape(input.shape)
            );
            for (OrtValue* value : values) {
                if (value != nullptr) {
                    api->ReleaseValue(value);
                }
            }
            return false;
        }
    }

    std::vector<OrtValue*>   results(impl_->outputs.size(), nullptr);
    std::vector<const char*> outputNames;
    outputNames.reserve(impl_->outputs.size());
    for (const auto& name : impl_->outputs) {
        outputNames.push_back(name.c_str());
    }
    OrtStatus* status = api->Run(
        impl_->session,
        nullptr,
        names.data(),
        values.data(),
        values.size(),
        outputNames.data(),
        outputNames.size(),
        results.data()
    );
    for (OrtValue* value : values) {
        api->ReleaseValue(value);
    }
    if (status != nullptr) {
        error = statusMessage(api, status, "ONNX Runtime run failed for " + impl_->modelPath);
        return false;
    }

    outputs.clear();
    outputs.resize(results.size());
    for (size_t i = 0; i < results.size(); ++i) {
        OrtTensorTypeAndShapeInfo* info = nullptr;
        status = api->GetTensorTypeAndShape(results[i], &info);
        if (!okStatus(api, status, error, "GetTensorTypeAndShape failed")) {
            break;
        }
        ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
        status = api->GetTensorElementType(info, &type);
        if (status != nullptr) {
            api->ReleaseStatus(status);
        }
        size_t dimCount = 0;
        status          = api->GetDimensionsCount(info, &dimCount);
        if (status != nullptr) {
            api->ReleaseStatus(status);
        }
        std::vector<int64_t>& shape = outputs[i].shape;
        shape.assign(dimCount, 0);
        if (dimCount > 0) {
            status = api->GetDimensions(info, shape.data(), dimCount);
            if (status != nullptr) {
                api->ReleaseStatus(status);
            }
        }
        size_t count = 0;
        status       = api->GetTensorShapeElementCount(info, &count);
        if (status != nullptr) {
            api->ReleaseStatus(status);
        }
        api->ReleaseTensorTypeAndShapeInfo(info);

        void* data = nullptr;
        status     = api->GetTensorMutableData(results[i], &data);
        if (!okStatus(api, status, error, "GetTensorMutableData failed")) {
            break;
        }
        if (data == nullptr) {
            error = "output tensor has no data";
            break;
        }
        if (count == 0) {
            continue;
        }
        if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            const float* source = static_cast<const float*>(data);
            outputs[i].floats.assign(source, source + count);
        } else if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
            const int64_t* source = static_cast<const int64_t*>(data);
            outputs[i].ints.assign(source, source + count);
        } else if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32) {
            // 部分导出会把 token 下标存成 int32, 统一转成 int64 交给上层
            const int32_t* source = static_cast<const int32_t*>(data);
            outputs[i].ints.assign(source, source + count);
        } else {
            error = "unsupported output tensor type for output " + std::to_string(i);
            break;
        }
    }
    for (OrtValue* value : results) {
        if (value != nullptr) {
            api->ReleaseValue(value);
        }
    }
    if (!error.empty()) {
        outputs.clear();
        return false;
    }
    return true;
}

bool OrtModel::run(const OrtTensor& input, std::vector<OrtTensor>& outputs, std::string& error) {
    return run(std::vector<OrtTensor>{input}, outputs, error);
}

} // namespace agentxx_paddle_ocr
