#include "ocr_graph.h"

#include "ocr_hostops.h"

#include "ggml-alloc.h"
#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "ggml.h"
#include "gguf.h"

#include "fmt/format.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace agentxx_ggml::ocr {

namespace {

// ---------------------------------------------------------------------------
// 形状工具
// ---------------------------------------------------------------------------

int64_t numel(const std::vector<int64_t>& shape) {
    int64_t n = 1;
    for (const auto d : shape) {
        n *= d;
    }
    return n;
}

/// 逻辑形状（ONNX 顺序）到 ggml 的四个维度
///
/// ggml 的 ne[0] 是逻辑上最后一维。维数超过 4 时，把值为 1 的维度从最外层开始丢掉
/// （张量都是单样本，批维恒为 1，丢掉不影响数值）。
struct ShapeMap {
    int     rank     = 0;
    int     ggmlRank = 0;
    int64_t ne[4]    = {1, 1, 1, 1};
    int     pos[8]   = {-1, -1, -1, -1, -1, -1, -1, -1}; ///< 逻辑维 → ggml 维位置（-1 = 丢掉）
};

bool mapShape(const std::vector<int64_t>& shape, ShapeMap& out, std::string& error) {
    if (shape.size() > 8) {
        error = "too many dimensions";
        return false;
    }
    out.rank = static_cast<int>(shape.size());
    for (auto& p : out.pos) {
        p = -1;
    }
    for (int i = 0; i < 4; ++i) {
        out.ne[i] = 1;
    }
    std::vector<int> keep(shape.size());
    for (size_t i = 0; i < shape.size(); ++i) {
        keep[i] = static_cast<int>(i);
    }
    while (keep.size() > 4) {
        int drop = -1;
        for (size_t k = 0; k < keep.size(); ++k) {
            if (shape[static_cast<size_t>(keep[k])] == 1) {
                drop = static_cast<int>(k);
                break;
            }
        }
        if (drop < 0) {
            error = "rank above 4 without a unit dimension to drop";
            return false;
        }
        keep.erase(keep.begin() + drop);
    }
    out.ggmlRank = static_cast<int>(keep.size());
    for (size_t j = 0; j < keep.size(); ++j) {
        const int logical = keep[j];
        const int p        = static_cast<int>(keep.size()) - 1 - static_cast<int>(j);
        out.pos[logical]   = p;
        out.ne[p]          = shape[static_cast<size_t>(logical)];
    }
    return true;
}

/// 这个逻辑形状能不能装进 ggml 的四个维度（五是五维六维里必须有值为 1 的维可丢）
bool shapeFitsGgml(const std::vector<int64_t>& shape) {
    ShapeMap    map;
    std::string error;
    return mapShape(shape, map, error);
}

bool neMatches(const ggml_tensor* t, const ShapeMap& m) {
    for (int i = 0; i < 4; ++i) {
        if (t->ne[i] != m.ne[i]) {
            return false;
        }
    }
    return true;
}

/// 张量能否按 [ne] 重复（每个维度都要整除）
bool canRepeatInto(const ggml_tensor* a, const int64_t ne[4]) {
    for (int i = 0; i < 4; ++i) {
        if (ne[i] % a->ne[i] != 0) {
            return false;
        }
    }
    return true;
}

std::string joinInts(const std::vector<int64_t>& values) {
    std::string out;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out += ",";
        }
        out += std::to_string(values[i]);
    }
    return out;
}

bool broadcastShape(const std::vector<int64_t>& a, const std::vector<int64_t>& b,
                    std::vector<int64_t>& out, std::string& error) {
    const size_t rank = std::max(a.size(), b.size());
    out.assign(rank, 1);
    for (size_t i = 0; i < rank; ++i) {
        const int64_t da = i + a.size() < rank ? 1 : a[i + a.size() - rank];
        const int64_t db = i + b.size() < rank ? 1 : b[i + b.size() - rank];
        if (da == db) {
            out[i] = da;
        } else if (da == 1) {
            out[i] = db;
        } else if (db == 1) {
            out[i] = da;
        } else {
            error = fmt::format("shapes [{}] and [{}] cannot broadcast", joinInts(a), joinInts(b));
            return false;
        }
    }
    return true;
}

std::string shapeStr(const std::vector<int64_t>& shape) {
    return "[" + joinInts(shape) + "]";
}

// ---------------------------------------------------------------------------
// JSON 属性小工具
// ---------------------------------------------------------------------------

int64_t jInt(const utilxx_base::Json& o, const char* key, int64_t fallback) {
    if (!o.is_object() || !o.contains(key)) {
        return fallback;
    }
    const auto& v = o[key];
    if (v.is_number_integer() || v.is_number()) {
        return static_cast<int64_t>(v.get<double>());
    }
    if (v.is_bool()) {
        return v.get<bool>() ? 1 : 0;
    }
    return fallback;
}

double jNum(const utilxx_base::Json& o, const char* key, double fallback) {
    if (!o.is_object() || !o.contains(key)) {
        return fallback;
    }
    const auto& v = o[key];
    if (v.is_number()) {
        return v.get<double>();
    }
    return fallback;
}

std::string jStr(const utilxx_base::Json& o, const char* key, const char* fallback) {
    if (!o.is_object() || !o.contains(key)) {
        return fallback;
    }
    const auto& v = o[key];
    if (v.is_string()) {
        return std::string{v.get_string_view()};
    }
    return fallback;
}

bool hasKey(const utilxx_base::Json& o, const char* key) {
    return o.is_object() && o.contains(key);
}

/// 读整型数组属性；没有该键或格式不对时保持 [out] 不变（调用方预设的默认值仍然有效）
bool jInts(const utilxx_base::Json& o, const char* key, std::vector<int64_t>& out) {
    if (!o.is_object() || !o.contains(key)) {
        return false;
    }
    const auto& v = o[key];
    if (!v.is_array()) {
        return false;
    }
    std::vector<int64_t> values;
    values.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        const auto& item = v[i];
        if (item.is_number_integer() || item.is_number()) {
            values.push_back(static_cast<int64_t>(item.get<double>()));
        } else {
            return false;
        }
    }
    out = std::move(values);
    return true;
}

bool jNums(const utilxx_base::Json& o, const char* key, std::vector<double>& out) {
    if (!o.is_object() || !o.contains(key)) {
        return false;
    }
    const auto& v = o[key];
    if (!v.is_array()) {
        return false;
    }
    std::vector<double> values;
    values.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        const auto& item = v[i];
        if (item.is_number()) {
            values.push_back(item.get<double>());
        } else {
            return false;
        }
    }
    out = std::move(values);
    return true;
}

// ---------------------------------------------------------------------------
// 值
// ---------------------------------------------------------------------------

struct Value {
    enum class Kind { None, Float, HostFloat, Int };

    Kind                        kind = Kind::None;
    bool                        weight = false; ///< 来自 GGUF 的权重张量
    ggml_tensor*                t = nullptr;    ///< Kind::Float
    std::vector<int64_t>        shape;          ///< 逻辑形状
    std::vector<float>          floats;         ///< Kind::HostFloat
    IntTensor                   ival;           ///< Kind::Int
};

} // namespace

// ---------------------------------------------------------------------------
// 模型实现
// ---------------------------------------------------------------------------

struct GraphModel::Impl {
    Program program;
    std::vector<std::string> dict;
    std::vector<std::string> labels;
    std::vector<std::string> tableDict;
    std::string arch;
    std::string usedDevice;

    gguf_context* wctx_gguf = nullptr;
    ggml_context* wctx      = nullptr;
    ggml_backend_buffer_t wbuf = nullptr;
    std::unordered_map<std::string, ggml_tensor*> weights;
    /// 主机侧算子用到的权重拷一份到这里：模型缓冲区里的权重只能按字节读
    std::unordered_map<std::string, std::vector<float>> hostWeights;

    ggml_backend_t primary = nullptr;
    ggml_backend_t cpu     = nullptr;
    ggml_backend_sched_t sched = nullptr;
    size_t maxNodes = 0;
    bool   loaded   = false;

    ~Impl() { unload(); }

    void unload() {
        if (sched != nullptr) {
            ggml_backend_sched_free(sched);
            sched = nullptr;
        }
        if (wbuf != nullptr) {
            ggml_backend_buffer_free(wbuf);
            wbuf = nullptr;
        }
        if (wctx != nullptr) {
            ggml_free(wctx);
            wctx = nullptr;
        }
        if (wctx_gguf != nullptr) {
            gguf_free(wctx_gguf);
            wctx_gguf = nullptr;
        }
        if (primary != nullptr && primary != cpu) {
            ggml_backend_free(primary);
        }
        primary = nullptr;
        if (cpu != nullptr) {
            ggml_backend_free(cpu);
            cpu = nullptr;
        }
        weights.clear();
        hostWeights.clear();
        loaded = false;
    }
};

namespace {

bool readMetaString(const gguf_context* gctx, const char* key, std::string& out, bool required,
                    std::string& error) {
    const int64_t id = gguf_find_key(gctx, key);
    if (id < 0) {
        if (required) {
            error = fmt::format("gguf is missing metadata key {}", key);
            return false;
        }
        out.clear();
        return true;
    }
    if (gguf_get_kv_type(gctx, id) != GGUF_TYPE_STRING) {
        error = fmt::format("gguf metadata {} is not a string", key);
        return false;
    }
    out = gguf_get_val_str(gctx, id);
    return true;
}

bool readMetaStrings(const gguf_context* gctx, const char* key, std::vector<std::string>& out,
                     std::string& error) {
    out.clear();
    const int64_t id = gguf_find_key(gctx, key);
    if (id < 0) {
        return true;
    }
    if (gguf_get_kv_type(gctx, id) != GGUF_TYPE_ARRAY) {
        error = fmt::format("gguf metadata {} is not an array", key);
        return false;
    }
    const size_t n = gguf_get_arr_n(gctx, id);
    for (size_t i = 0; i < n; ++i) {
        out.emplace_back(gguf_get_arr_str(gctx, id, i));
    }
    return true;
}

std::string lowerCase(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch));
    }
    return out;
}

/// 按配置的设备名选一个 ggml 设备；空/"auto" 时优先 GPU
ggml_backend_dev_t pickDevice(const std::string& deviceName, std::string& usedName) {
    const std::string want = lowerCase(deviceName);
    ggml_backend_dev_t cpuDev = nullptr;
    ggml_backend_dev_t gpuDev = nullptr;
    std::vector<ggml_backend_dev_t> matches;
    const size_t count = ggml_backend_dev_count();
    for (size_t i = 0; i < count; ++i) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        if (dev == nullptr) {
            continue;
        }
        const auto type = ggml_backend_dev_type(dev);
        const std::string name = lowerCase(ggml_backend_dev_name(dev) ? ggml_backend_dev_name(dev) : "");
        if (type == GGML_BACKEND_DEVICE_TYPE_CPU) {
            if (cpuDev == nullptr) {
                cpuDev = dev;
            }
            continue;
        }
        if (gpuDev == nullptr) {
            gpuDev = dev;
        }
        if (!want.empty() && want != "auto" && name.rfind(want, 0) == 0) {
            matches.push_back(dev);
        }
    }
    if (want.empty() || want == "auto") {
        ggml_backend_dev_t chosen = gpuDev != nullptr ? gpuDev : cpuDev;
        usedName = ggml_backend_dev_name(chosen);
        return chosen;
    }
    if (want == "cpu") {
        if (cpuDev == nullptr) {
            return nullptr;
        }
        usedName = ggml_backend_dev_name(cpuDev);
        return cpuDev;
    }
    if (!matches.empty()) {
        usedName = ggml_backend_dev_name(matches.front());
        return matches.front();
    }
    if (gpuDev == nullptr && cpuDev != nullptr) {
        usedName = ggml_backend_dev_name(cpuDev);
        return cpuDev;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// 执行器
// ---------------------------------------------------------------------------

class Runner {
public:
    explicit Runner(GraphModel::Impl& model) : m_(model) {}
    ~Runner() {
        if (ctx_ != nullptr) {
            ggml_free(ctx_);
            ctx_ = nullptr;
        }
    }

    bool run(const std::vector<GraphInput>& inputs, std::vector<GraphOutput>& outputs,
             std::string& error);

private:
    // ---- 基础设施 ----
    bool fail(std::string message) {
        error_ = std::move(message);
        return false;
    }
    const std::string& error() const { return error_; }

    Value* find(const std::string& name);
    bool   mat(Value& v); // 把 HostFloat 变成 ggml 张量（并登记上传）
    bool   asFloat(const std::string& name, Value*& out);
    bool   asInt(const std::string& name, Value*& out);
    bool   asIntList(const std::string& name, std::vector<int64_t>& shape, std::vector<int64_t>& data);
    bool   setFloat(const std::string& name, ggml_tensor* t, std::vector<int64_t> shape);
    bool   setFloatNoCheck(const std::string& name, ggml_tensor* t, std::vector<int64_t> shape);
    bool   setInt(const std::string& name, IntTensor value);
    void   addNode(ggml_tensor* t);
    ggml_tensor* scalarTensor(float value);
    ggml_tensor* makeTensor(const std::vector<int64_t>& shape, const std::vector<float>& data);

    bool flushSegment();
    bool flushAndFetch(const std::vector<std::string>& wants);
    bool fetchHost(const std::vector<std::string>& names);
    bool weightHost(const std::string& name, const std::vector<float>*& out);

    // ---- 算子 ----
    bool execOp(const ProgramOp& op);
    bool opConv(const ProgramOp& op, bool transpose);
    bool opBn(const ProgramOp& op);
    bool opMatmul(const ProgramOp& op);
    bool opBinary(const ProgramOp& op, int which);
    bool opUnary(const ProgramOp& op, int which);
    bool opHardSigmoid(const ProgramOp& op);
    bool opPrelu(const ProgramOp& op);
    bool opClip(const ProgramOp& op);
    bool opSoftmax(const ProgramOp& op);
    bool opReduce(const ProgramOp& op, int kind);
    bool opPool(const ProgramOp& op, bool isMax);
    bool opResize(const ProgramOp& op);
    bool opConcat(const ProgramOp& op);
    bool opReshape(const ProgramOp& op);
    bool opTranspose(const ProgramOp& op);
    bool opSqueeze(const ProgramOp& op, bool unsqueeze);
    bool opSlice(const ProgramOp& op);
    bool opPad(const ProgramOp& op);
    bool opExpand(const ProgramOp& op);
    bool opTile(const ProgramOp& op);
    bool opSplit(const ProgramOp& op);
    bool opCast(const ProgramOp& op);
    bool opWhere(const ProgramOp& op);
    bool opShape(const ProgramOp& op);
    bool opRange(const ProgramOp& op);
    bool opMod(const ProgramOp& op);
    bool opGather(const ProgramOp& op);
    bool opTopK(const ProgramOp& op);
    bool opGatherNd(const ProgramOp& op);
    bool opGridSample(const ProgramOp& op);
    bool opSlanetDecoder(const ProgramOp& op);

    // 共用的切片实现
    bool sliceGgml(ggml_tensor* t, const std::vector<int64_t>& shape,
                   const std::vector<int64_t>& starts, const std::vector<int64_t>& lens,
                   ggml_tensor*& out, std::vector<int64_t>& newShape);
    bool sliceInt(const IntTensor& in, const std::vector<int64_t>& starts,
                  const std::vector<int64_t>& lens, IntTensor& out);

    GraphModel::Impl&                        m_;
    ggml_context*                            ctx_   = nullptr;
    ggml_cgraph*                             graph_ = nullptr;
    std::vector<uint8_t>                     arena_;
    std::unordered_map<std::string, Value>   values_;
    std::unordered_map<std::string, int>     lastUse_;
    std::unordered_map<float, std::shared_ptr<std::vector<float>>> scalarData_;
    size_t                                   opIndex_ = 0;
    bool                                     dirty_   = false;

    struct Upload {
        ggml_tensor*                        t;
        std::shared_ptr<std::vector<float>> data;
    };
    struct Fetch {
        std::string         name;
        ggml_tensor*        t;
        std::vector<float>  data;
    };
    std::vector<Upload> uploads_;
    std::vector<Fetch>  pendingFetch_;
    std::string         error_;
};

Value* Runner::find(const std::string& name) {
    const auto it = values_.find(name);
    return it == values_.end() ? nullptr : &it->second;
}

void Runner::addNode(ggml_tensor* t) {
    ggml_build_forward_expand(graph_, t);
    dirty_ = true;
}

bool Runner::mat(Value& v) {
    if (v.kind == Value::Kind::Float) {
        return true;
    }
    if (v.kind != Value::Kind::HostFloat) {
        return fail("value is not a float tensor");
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(v.shape, map, error)) {
        return fail(fmt::format("materialize {}: {}", shapeStr(v.shape), error));
    }
    ggml_tensor* t = ggml_new_tensor_4d(ctx_, GGML_TYPE_F32, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    // 上传的张量要打上输入标记：否则它作为视图的 view_src 时调度器不给它分配后端
    ggml_set_input(t);
    auto data = std::make_shared<std::vector<float>>(std::move(v.floats));
    uploads_.push_back(Upload{t, std::move(data)});
    v.floats.clear();
    v.t    = t;
    v.kind = Value::Kind::Float;
    return true;
}

bool Runner::asFloat(const std::string& name, Value*& out) {
    Value* v = find(name);
    if (v == nullptr) {
        return fail(fmt::format("unknown value {}", name));
    }
    if (v->kind == Value::Kind::Int) {
        return fail(fmt::format("value {} is integer, float expected", name));
    }
    if (!mat(*v)) {
        return false;
    }
    out = v;
    return true;
}

bool Runner::asInt(const std::string& name, Value*& out) {
    Value* v = find(name);
    if (v == nullptr) {
        return fail(fmt::format("unknown value {}", name));
    }
    if (v->kind != Value::Kind::Int) {
        return fail(fmt::format("value {} is not integer", name));
    }
    out = v;
    return true;
}

bool Runner::asIntList(const std::string& name, std::vector<int64_t>& shape, std::vector<int64_t>& data) {
    Value* v = nullptr;
    if (!asInt(name, v)) {
        return false;
    }
    shape = v->ival.shape;
    data  = v->ival.data;
    return true;
}

bool Runner::setFloat(const std::string& name, ggml_tensor* t, std::vector<int64_t> shape) {
    ShapeMap map;
    std::string error;
    if (!mapShape(shape, map, error)) {
        return fail(fmt::format("op result {}: {}", name, error));
    }
    if (!neMatches(t, map)) {
        return fail(fmt::format("op result {} shape mismatch: logical {} ne=[{}, {}, {}, {}] got ne=[{}, {}, {}, {}]",
                                name, shapeStr(shape), map.ne[0], map.ne[1], map.ne[2], map.ne[3],
                                t->ne[0], t->ne[1], t->ne[2], t->ne[3]));
    }
    return setFloatNoCheck(name, t, std::move(shape));
}

bool Runner::setFloatNoCheck(const std::string& name, ggml_tensor* t, std::vector<int64_t> shape) {
    Value v;
    v.kind  = Value::Kind::Float;
    v.t     = t;
    v.shape = std::move(shape);
    values_[name] = std::move(v);
    addNode(t);
    return true;
}

bool Runner::setInt(const std::string& name, IntTensor value) {
    Value v;
    v.kind  = Value::Kind::Int;
    v.shape = value.shape;
    v.ival  = std::move(value);
    values_[name] = std::move(v);
    return true;
}

ggml_tensor* Runner::makeTensor(const std::vector<int64_t>& shape, const std::vector<float>& data) {
    ShapeMap map;
    std::string error;
    if (!mapShape(shape, map, error)) {
        return nullptr;
    }
    ggml_tensor* t = ggml_new_tensor_4d(ctx_, GGML_TYPE_F32, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    ggml_set_input(t);
    uploads_.push_back(Upload{t, std::make_shared<std::vector<float>>(data)});
    return t;
}

ggml_tensor* Runner::scalarTensor(float value) {
    auto it = scalarData_.find(value);
    if (it == scalarData_.end()) {
        auto data = std::make_shared<std::vector<float>>(1, value);
        it        = scalarData_.emplace(value, std::move(data)).first;
        ggml_tensor* t = ggml_new_tensor_4d(ctx_, GGML_TYPE_F32, 1, 1, 1, 1);
        ggml_set_input(t);
        uploads_.push_back(Upload{t, it->second});
        return t;
    }
    ggml_tensor* t = ggml_new_tensor_4d(ctx_, GGML_TYPE_F32, 1, 1, 1, 1);
    ggml_set_input(t);
    uploads_.push_back(Upload{t, it->second});
    return t;
}

bool Runner::flushSegment() {
    if (!dirty_) {
        return true;
    }
    // 要拷回主机的张量打上图输出标记：否则它占的内存可以被后面的算子复用，算完读回来就是别的值
    for (const auto& f : pendingFetch_) {
        ggml_set_output(f.t);
    }
    if (!ggml_backend_sched_alloc_graph(m_.sched, graph_)) {
        return fail("ggml graph allocation failed");
    }
    for (auto& up : uploads_) {
        ggml_backend_tensor_set(up.t, up.data->data(), 0, up.data->size() * sizeof(float));
    }
    uploads_.clear();
    const ggml_status status = ggml_backend_sched_graph_compute(m_.sched, graph_);
    if (status != GGML_STATUS_SUCCESS) {
        return fail(fmt::format("ggml compute failed: status {}", static_cast<int>(status)));
    }
    for (auto& f : pendingFetch_) {
        ggml_backend_tensor_get(f.t, f.data.data(), 0, f.data.size() * sizeof(float));
    }
    ggml_backend_sched_reset(m_.sched);
    ggml_graph_clear(graph_);
    dirty_ = false;
    return true;
}

bool Runner::flushAndFetch(const std::vector<std::string>& wants) {
    std::vector<std::string> names;
    auto add = [&](const std::string& name) {
        if (std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
        }
    };
    for (const auto& name : wants) {
        Value* v = find(name);
        if (v != nullptr && v->kind == Value::Kind::Float && !v->weight) {
            add(name);
        }
    }
    // 段结束后图里的张量内存会被复用：遍历所有值，把程序输入和跨段还要用的值都拷回主机
    for (const auto& kv : values_) {
        const Value& v = kv.second;
        if (v.kind != Value::Kind::Float || v.weight) {
            continue;
        }
        const auto it  = lastUse_.find(kv.first);
        const int last = it == lastUse_.end() ? -1 : it->second;
        if (last >= static_cast<int>(opIndex_)) {
            add(kv.first);
        }
    }
    pendingFetch_.clear();
    for (const auto& name : names) {
        Value* v = find(name);
        Fetch f;
        f.name = name;
        f.t    = v->t;
        f.data.assign(static_cast<size_t>(numel(v->shape)), 0.0f);
        pendingFetch_.push_back(std::move(f));
    }
    if (!flushSegment()) {
        return false;
    }
    for (auto& f : pendingFetch_) {
        Value* v      = find(f.name);
        v->kind       = Value::Kind::HostFloat;
        v->t          = nullptr;
        v->floats     = std::move(f.data);
    }
    pendingFetch_.clear();
    // 没被拷回也没被再用的值已经失效，标记为 None
    for (auto& kv : values_) {
        Value& v = kv.second;
        if (v.kind != Value::Kind::Float || v.weight) {
            continue;
        }
        const auto it  = lastUse_.find(kv.first);
        const int last = it == lastUse_.end() ? -1 : it->second;
        if (last < static_cast<int>(opIndex_)) {
            v.kind = Value::Kind::None;
            v.t    = nullptr;
        }
    }
    return true;
}

// 取指定浮点值在主机上的数据；值还在图里时先把当前段算完再拷回
bool Runner::fetchHost(const std::vector<std::string>& names) {
    std::vector<std::string> want;
    for (const auto& name : names) {
        Value* v = find(name);
        if (v == nullptr) {
            return fail(fmt::format("unknown value {}", name));
        }
        if (v->kind == Value::Kind::Int) {
            return fail(fmt::format("value {} is integer, float expected", name));
        }
        if (v->kind == Value::Kind::Float) {
            if (v->weight) {
                // 权重在模型缓冲区里，直接读一份出来，不进图
                const std::vector<float>* data = nullptr;
                if (!weightHost(name, data)) {
                    return false;
                }
                Value* w  = find(name);
                w->floats = *data;
                w->kind   = Value::Kind::HostFloat;
                w->t      = nullptr;
                continue;
            }
            want.push_back(name);
        }
    }
    if (!want.empty() && !flushAndFetch(want)) {
        return false;
    }
    for (const auto& name : names) {
        Value* v = find(name);
        if (v->kind != Value::Kind::HostFloat) {
            return fail(fmt::format("value {} has no host data", name));
        }
    }
    return true;
}

/// 取权重在主机上的数据；每个权重只拷一次
bool Runner::weightHost(const std::string& name, const std::vector<float>*& out) {
    auto it = m_.hostWeights.find(name);
    if (it == m_.hostWeights.end()) {
        const auto wit = m_.weights.find(name);
        if (wit == m_.weights.end()) {
            return fail(fmt::format("unknown weight {}", name));
        }
        ggml_tensor*      wt   = wit->second;
        const int64_t     num  = ggml_nelements(wt);
        std::vector<float> data(static_cast<size_t>(num));
        ggml_backend_tensor_get(wt, data.data(), 0, data.size() * sizeof(float));
        it = m_.hostWeights.emplace(name, std::move(data)).first;
    }
    out = &it->second;
    return true;
}

// ---------------------------------------------------------------------------
// 共用切片
// ---------------------------------------------------------------------------

bool Runner::sliceGgml(ggml_tensor* t, const std::vector<int64_t>& shape,
                       const std::vector<int64_t>& starts, const std::vector<int64_t>& lens,
                       ggml_tensor*& out, std::vector<int64_t>& newShape) {
    newShape.assign(shape.size(), 0);
    for (size_t i = 0; i < shape.size(); ++i) {
        newShape[i] = lens[i];
    }
    if (numel(newShape) == 0) {
        return fail("empty slice is not supported");
    }
    ShapeMap inMap;
    ShapeMap outMap;
    std::string error;
    if (!mapShape(shape, inMap, error) || !mapShape(newShape, outMap, error)) {
        return fail(fmt::format("slice: {}", error));
    }
    // 起点和长度按输入形状的维映射来算：五维形状里会丢掉一个值为 1 的维，
    // 结果形状丢掉的可能是另一个维，只看结果形状会把被丢掉的那一维的起点算漏
    int64_t ne[4]  = {inMap.ne[0], inMap.ne[1], inMap.ne[2], inMap.ne[3]};
    size_t  nb[4]  = {t->nb[0], t->nb[1], t->nb[2], t->nb[3]};
    size_t  offset = 0;
    for (size_t i = 0; i < shape.size(); ++i) {
        const int p = inMap.pos[i];
        if (p < 0) {
            continue;
        }
        ne[p] = lens[i];
        offset += static_cast<size_t>(starts[i]) * t->nb[p];
    }
    for (int i = 0; i < 4; ++i) {
        if (ne[i] != outMap.ne[i]) {
            return fail(fmt::format("slice result {} does not match the ggml shape", shapeStr(newShape)));
        }
    }
    ggml_tensor* view = ggml_view_4d(ctx_, t, ne[0], ne[1], ne[2], ne[3], nb[1], nb[2], nb[3], offset);
    if (ne[0] != t->ne[0] || ne[1] != t->ne[1] || ne[2] != t->ne[2] || ne[3] != t->ne[3]) {
        view = ggml_cont(ctx_, view);
    }
    out = view;
    return true;
}

bool Runner::sliceInt(const IntTensor& in, const std::vector<int64_t>& starts,
                      const std::vector<int64_t>& lens, IntTensor& out) {
    const size_t rank = in.shape.size();
    std::vector<int64_t> stride(rank, 1);
    for (int i = static_cast<int>(rank) - 2; i >= 0; --i) {
        stride[static_cast<size_t>(i)] = stride[static_cast<size_t>(i) + 1] * in.shape[static_cast<size_t>(i) + 1];
    }
    out.shape = lens;
    const int64_t total = numel(lens);
    out.data.assign(static_cast<size_t>(total), 0);
    std::vector<int64_t> coord(rank, 0);
    for (int64_t i = 0; i < total; ++i) {
        int64_t src = 0;
        for (size_t d = 0; d < rank; ++d) {
            src += (coord[d] + starts[d]) * stride[d];
        }
        out.data[static_cast<size_t>(i)] = in.data[static_cast<size_t>(src)];
        for (int d = static_cast<int>(rank) - 1; d >= 0; --d) {
            const size_t ud = static_cast<size_t>(d);
            coord[ud] += 1;
            if (coord[ud] < lens[ud]) {
                break;
            }
            coord[ud] = 0;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// 算子实现
// ---------------------------------------------------------------------------

bool Runner::opConv(const ProgramOp& op, bool transpose) {
    Value* x = nullptr;
    Value* w = nullptr;
    if (!asFloat(op.in[0], x) || !asFloat(op.in[1], w)) {
        return false;
    }
    if (x->shape.size() != 4) {
        return fail(fmt::format("conv input must be 4d, got {}", shapeStr(x->shape)));
    }
    const int64_t n = x->shape[0];
    const int64_t c = x->shape[1];
    const int64_t h = x->shape[2];
    const int64_t wd = x->shape[3];

    std::vector<int64_t> strides   = {1, 1};
    std::vector<int64_t> dilations = {1, 1};
    std::vector<int64_t> pads      = {0, 0, 0, 0};
    jInts(op.attrs, "strides", strides);
    jInts(op.attrs, "dilations", dilations);
    const bool hasPads = jInts(op.attrs, "pads", pads);
    const std::string autoPad = jStr(op.attrs, "auto_pad", "");
    const int64_t group = jInt(op.attrs, "group", 1);

    ggml_tensor* input = x->t;
    ggml_tensor* kernel = w->t;

    if (transpose) {
        if (group != 1 || strides[0] != strides[1] || pads[0] != 0 || pads[1] != 0 || pads[2] != 0
            || pads[3] != 0 || dilations[0] != 1 || dilations[1] != 1) {
            return fail("conv_transpose only supports stride 2x2, pads 0, group 1");
        }
        ggml_tensor* out = ggml_conv_transpose_2d_p0(ctx_, kernel, input, static_cast<int>(strides[0]));
        std::vector<int64_t> outShape = {n, out->ne[2], out->ne[1], out->ne[0]};
        if (op.in.size() > 2 && !op.in[2].empty()) {
            Value* b = nullptr;
            if (!asFloat(op.in[2], b)) {
                return false;
            }
            out = ggml_add(ctx_, out, b->t);
        }
        return setFloat(op.out[0], out, outShape);
    }

    const int64_t kw = kernel->ne[0];
    const int64_t kh = kernel->ne[1];
    const int64_t ic = kernel->ne[2];
    const int64_t oc = kernel->ne[3];
    // 深度卷积的权重按每通道一个存，ic 是 1 而不是输入通道数
    const bool depthwise = group == c && ic == 1;
    if (group != 1 && !depthwise) {
        return fail(fmt::format("grouped conv with group {} is not supported", group));
    }
    if (group == 1 && ic != c) {
        return fail(fmt::format("conv channels mismatch: input {} kernel {}", c, ic));
    }

    // 补边：SAME_UPPER 这类按输入尺寸在运行时算；不对称的补边先用 pad 补再卷积
    int64_t pt = pads[0];
    int64_t pl = pads[1];
    int64_t pb = pads[2];
    int64_t pr = pads[3];
    const int64_t sh = strides[0];
    const int64_t sw = strides[1];
    const int64_t dh = dilations[0];
    const int64_t dw = dilations[1];
    int64_t outH = 0;
    int64_t outW = 0;
    if (autoPad == "SAME_UPPER" || autoPad == "SAME_LOWER") {
        outH = (h + sh - 1) / sh;
        outW = (wd + sw - 1) / sw;
        const int64_t totalH = std::max<int64_t>(0, (outH - 1) * sh + (kh - 1) * dh + 1 - h);
        const int64_t totalW = std::max<int64_t>(0, (outW - 1) * sw + (kw - 1) * dw + 1 - wd);
        if (autoPad == "SAME_UPPER") {
            pt = totalH / 2;
            pb = totalH - pt;
            pl = totalW / 2;
            pr = totalW - pl;
        } else {
            pb = totalH / 2;
            pt = totalH - pb;
            pr = totalW / 2;
            pl = totalW - pr;
        }
    } else if (autoPad == "VALID") {
        pt = pl = pb = pr = 0;
        outH = (h - ((kh - 1) * dh + 1)) / sh + 1;
        outW = (wd - ((kw - 1) * dw + 1)) / sw + 1;
    } else {
        if (!hasPads) {
            return fail("conv has neither pads nor auto_pad");
        }
        outH = (h + pt + pb - ((kh - 1) * dh + 1)) / sh + 1;
        outW = (wd + pl + pr - ((kw - 1) * dw + 1)) / sw + 1;
    }
    if (outH <= 0 || outW <= 0) {
        return fail("conv output size is not positive");
    }

    ggml_tensor* work = input;
    if (pl != 0 || pr != 0 || pt != 0 || pb != 0) {
        work = ggml_pad_ext(ctx_, work, static_cast<int>(pl), static_cast<int>(pr),
                            static_cast<int>(pt), static_cast<int>(pb), 0, 0, 0, 0);
    }
    ggml_tensor* out = nullptr;
    if (group == 1) {
        out = ggml_conv_2d_direct(ctx_, kernel, work, static_cast<int>(sw), static_cast<int>(sh), 0, 0,
                                  static_cast<int>(dw), static_cast<int>(dh));
    } else {
        out = ggml_conv_2d_dw_direct(ctx_, kernel, work, static_cast<int>(sw), static_cast<int>(sh), 0, 0,
                                     static_cast<int>(dw), static_cast<int>(dh));
    }
    if (op.in.size() > 2 && !op.in[2].empty()) {
        Value* b = nullptr;
        if (!asFloat(op.in[2], b)) {
            return false;
        }
        out = ggml_add(ctx_, out, b->t);
    }
    return setFloat(op.out[0], out, {n, oc, outH, outW});
}

/// BatchNormalization 折成的仿射变换：按通道乘系数再加偏移
///
/// 系数在 GGUF 里是一维数组，而通道是输入的第 1 维；这里按输入实际的秩把系数
/// reshape 成只有通道维非 1 的形状再乘。reshape 不改数据，因为其余维都是 1。
bool Runner::opBn(const ProgramOp& op) {
    Value* x     = nullptr;
    Value* scale = nullptr;
    Value* bias  = nullptr;
    if (!asFloat(op.in[0], x) || !asFloat(op.in[1], scale) || !asFloat(op.in[2], bias)) {
        return false;
    }
    if (x->shape.size() < 2) {
        return fail(fmt::format("bn input needs at least 2 dims, got {}", shapeStr(x->shape)));
    }
    const int64_t c = x->shape[1];
    ShapeMap map;
    std::string error;
    if (!mapShape(x->shape, map, error)) {
        return fail(fmt::format("bn: {}", error));
    }
    const int pos = map.pos[1];
    if (pos < 0) {
        return fail("bn: the channel dimension was dropped");
    }
    int64_t ne[4] = {1, 1, 1, 1};
    ne[pos]       = c;
    auto align = [&](ggml_tensor* t, const char* what) -> ggml_tensor* {
        if (ggml_nelements(t) != c) {
            fail(fmt::format("bn {} has {} values, channel count is {}", what, ggml_nelements(t), c));
            return nullptr;
        }
        if (t->ne[0] == ne[0] && t->ne[1] == ne[1] && t->ne[2] == ne[2] && t->ne[3] == ne[3]) {
            return t;
        }
        return ggml_reshape_4d(ctx_, t, ne[0], ne[1], ne[2], ne[3]);
    };
    ggml_tensor* ts = align(scale->t, "scale");
    if (ts == nullptr) {
        return false;
    }
    ggml_tensor* tb = align(bias->t, "shift");
    if (tb == nullptr) {
        return false;
    }
    ggml_tensor* out = ggml_add(ctx_, ggml_mul(ctx_, x->t, ts), tb);
    return setFloat(op.out[0], out, x->shape);
}

bool Runner::opMatmul(const ProgramOp& op) {
    Value* a = nullptr;
    Value* b = nullptr;
    if (!asFloat(op.in[0], a) || !asFloat(op.in[1], b)) {
        return false;
    }
    if (hasKey(op.attrs, "swap")) {
        return fail("matmul with constant first operand is not supported");
    }
    if (a->shape.size() < 2) {
        return fail("matmul requires operands with rank >= 2");
    }
    const size_t ra = a->shape.size();
    const int64_t m  = a->shape[ra - 2];
    const int64_t k  = a->shape[ra - 1];
    if (a->t->ne[0] != k) {
        return fail(fmt::format("matmul first operand ne0 {} != K {}", a->t->ne[0], k));
    }
    ggml_tensor*         aOp = nullptr;
    int64_t              n   = 0;
    std::vector<int64_t> batchB;
    if (b->weight) {
        // 常量权重在转换时已经按 ggml 的 [K, N]（ne）存好，直接就是乘法要的形状
        if (b->t->ne[0] != k) {
            return fail(fmt::format("matmul weight inner dim {} != K {}", b->t->ne[0], k));
        }
        if (b->t->ne[2] != 1 || b->t->ne[3] != 1) {
            return fail("matmul weight must be a matrix");
        }
        n   = b->t->ne[1];
        aOp = b->t;
    } else {
        if (b->shape.size() < 2) {
            return fail("matmul requires both operands with rank >= 2");
        }
        const size_t rb = b->shape.size();
        const int64_t kb = b->shape[rb - 2];
        n = b->shape[rb - 1];
        if (k != kb) {
            return fail(fmt::format("matmul inner dims mismatch: {} vs {}", k, kb));
        }
        if (b->t->ne[0] == k && b->t->ne[1] == n) {
            aOp = b->t;
        } else {
            aOp = ggml_cont(ctx_, ggml_transpose(ctx_, b->t));
        }
        if (aOp->ne[0] != k) {
            return fail(fmt::format("matmul second operand cannot be viewed as [K={}, N={}]", k, n));
        }
        batchB.assign(b->shape.begin(), b->shape.end() - 2);
    }
    ggml_tensor* out = ggml_mul_mat(ctx_, aOp, a->t);

    // 批维按 numpy 规则广播
    std::vector<int64_t> batchA(a->shape.begin(), a->shape.end() - 2);
    std::vector<int64_t> batch;
    if (!broadcastShape(batchA, batchB, batch, error_)) {
        return false;
    }
    std::vector<int64_t> outShape = batch;
    outShape.push_back(m);
    outShape.push_back(n);
    return setFloat(op.out[0], out, outShape);
}

namespace {
enum BinaryOp { kBinAdd, kBinSub, kBinMul, kBinDiv, kBinMax, kBinMin };
enum UnaryOp { kUnRelu, kUnSigmoid, kUnTanh, kUnExp, kUnSqrt, kUnLog, kUnAbs, kUnNeg, kUnFloor, kUnSqr, kUnGelu, kUnHardSwish, kUnSilu };
} // namespace

bool Runner::opBinary(const ProgramOp& op, int which) {
    Value* a0 = find(op.in[0]);
    Value* b0 = find(op.in[1]);
    if (a0 == nullptr || b0 == nullptr) {
        return fail(fmt::format("binary op operand not found: {} {}", op.in[0], op.in[1]));
    }
    if (a0->kind == Value::Kind::Int || b0->kind == Value::Kind::Int) {
        // 整型算术（形状计算）：两个操作数都必须是整型，按 numpy 规则广播
        Value* ia = nullptr;
        Value* ib = nullptr;
        if (!asInt(op.in[0], ia) || !asInt(op.in[1], ib)) {
            return false;
        }
        IntTensor out;
        if (!broadcastShape(ia->ival.shape, ib->ival.shape, out.shape, error_)) {
            return false;
        }
        const int64_t total = numel(out.shape);
        out.data.resize(static_cast<size_t>(total));
        auto strideOf = [](const std::vector<int64_t>& shape) {
            std::vector<int64_t> stride(shape.size(), 1);
            for (int i = static_cast<int>(shape.size()) - 2; i >= 0; --i) {
                stride[static_cast<size_t>(i)] =
                    stride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
            }
            return stride;
        };
        const auto strideA = strideOf(ia->ival.shape);
        const auto strideB = strideOf(ib->ival.shape);
        std::vector<int64_t> coord(out.shape.size(), 0);
        for (int64_t i = 0; i < total; ++i) {
            int64_t offA = 0;
            int64_t offB = 0;
            for (size_t d = 0; d < out.shape.size(); ++d) {
                if (d + ia->ival.shape.size() >= out.shape.size()) {
                    const size_t own = d + ia->ival.shape.size() - out.shape.size();
                    if (ia->ival.shape[own] != 1) {
                        offA += coord[d] * strideA[own];
                    }
                }
                if (d + ib->ival.shape.size() >= out.shape.size()) {
                    const size_t own = d + ib->ival.shape.size() - out.shape.size();
                    if (ib->ival.shape[own] != 1) {
                        offB += coord[d] * strideB[own];
                    }
                }
            }
            const int64_t va = ia->ival.data[static_cast<size_t>(offA)];
            const int64_t vb = ib->ival.data[static_cast<size_t>(offB)];
            int64_t r = 0;
            switch (which) {
                case kBinAdd: r = va + vb; break;
                case kBinSub: r = va - vb; break;
                case kBinMul: r = va * vb; break;
                case kBinDiv: r = vb == 0 ? 0 : va / vb; break;
                case kBinMax: r = std::max(va, vb); break;
                case kBinMin: r = std::min(va, vb); break;
                default: return fail("unknown binary op");
            }
            out.data[static_cast<size_t>(i)] = r;
            for (int d = static_cast<int>(out.shape.size()) - 1; d >= 0; --d) {
                const size_t ud = static_cast<size_t>(d);
                coord[ud] += 1;
                if (coord[ud] < out.shape[ud]) {
                    break;
                }
                coord[ud] = 0;
            }
        }
        return setInt(op.out[0], std::move(out));
    }
    if (!shapeFitsGgml(a0->shape) || !shapeFitsGgml(b0->shape)) {
        // 逻辑维数超过 ggml 四维的值留在主机上算
        int hostOp = -1;
        switch (which) {
            case kBinAdd: hostOp = 0; break;
            case kBinSub: hostOp = 1; break;
            case kBinMul: hostOp = 2; break;
            case kBinDiv: hostOp = 3; break;
            default: break;
        }
        if (hostOp < 0) {
            return fail("elementwise max/min on a value with rank above four dims is not supported");
        }
        if (!fetchHost({op.in[0], op.in[1]})) {
            return false;
        }
        Value* fa = find(op.in[0]);
        Value* fb = find(op.in[1]);
        std::vector<float>   out;
        std::vector<int64_t> outShape;
        if (!host::binaryBroadcast(hostOp, fa->floats, fa->shape, fb->floats, fb->shape, out, outShape)) {
            return fail("broadcast " + op.op + " host op failed");
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = outShape;
        nv.floats = std::move(out);
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    Value* a = nullptr;
    Value* b = nullptr;
    if (!asFloat(op.in[0], a) || !asFloat(op.in[1], b)) {
        return false;
    }
    ggml_tensor* ta = a->t;
    ggml_tensor* tb = b->t;
    // 按 numpy 规则求广播后的形状：每一维要么两边相等，要么一边是 1
    int64_t tn[4] = {1, 1, 1, 1};
    for (int i = 0; i < 4; ++i) {
        const int64_t na = ta->ne[i];
        const int64_t nb = tb->ne[i];
        if (na != nb && na != 1 && nb != 1) {
            return fail(fmt::format("binary op operands cannot broadcast: ne a=[{}, {}, {}, {}] ne b=[{}, {}, {}, {}]",
                                    ta->ne[0], ta->ne[1], ta->ne[2], ta->ne[3],
                                    tb->ne[0], tb->ne[1], tb->ne[2], tb->ne[3]));
        }
        tn[i] = std::max(na, nb);
    }
    // 把两个操作数都展开到目标形状（已经一样的不动）
    auto expandTo = [&](ggml_tensor* t) -> ggml_tensor* {
        if (t->ne[0] == tn[0] && t->ne[1] == tn[1] && t->ne[2] == tn[2] && t->ne[3] == tn[3]) {
            return t;
        }
        return ggml_repeat_4d(ctx_, t, tn[0], tn[1], tn[2], tn[3]);
    };
    ta = expandTo(ta);
    tb = expandTo(tb);
    ggml_tensor* out = nullptr;
    switch (which) {
        case kBinAdd: out = ggml_add(ctx_, ta, tb); break;
        case kBinSub: out = ggml_sub(ctx_, ta, tb); break;
        case kBinMul: out = ggml_mul(ctx_, ta, tb); break;
        case kBinDiv: out = ggml_div(ctx_, ta, tb); break;
        case kBinMax:
        case kBinMin:
            return fail("elementwise max/min is not available in this ggml build");
        default: return fail("unknown binary op");
    }
    std::vector<int64_t> shape;
    if (!broadcastShape(a->shape, b->shape, shape, error_)) {
        return false;
    }
    return setFloat(op.out[0], out, std::move(shape));
}

bool Runner::opUnary(const ProgramOp& op, int which) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ggml_tensor* out = nullptr;
    switch (which) {
        case kUnRelu: out = ggml_relu(ctx_, x->t); break;
        case kUnSigmoid: out = ggml_sigmoid(ctx_, x->t); break;
        case kUnTanh: out = ggml_tanh(ctx_, x->t); break;
        case kUnExp: out = ggml_exp(ctx_, x->t); break;
        case kUnSqrt: out = ggml_sqrt(ctx_, x->t); break;
        case kUnLog: out = ggml_log(ctx_, x->t); break;
        case kUnAbs: out = ggml_abs(ctx_, x->t); break;
        case kUnNeg: out = ggml_neg(ctx_, x->t); break;
        case kUnFloor: out = ggml_floor(ctx_, x->t); break;
        case kUnSqr: out = ggml_sqr(ctx_, x->t); break;
        case kUnGelu: out = ggml_gelu_erf(ctx_, x->t); break;
        case kUnHardSwish: out = ggml_hardswish(ctx_, x->t); break;
        case kUnSilu: out = ggml_silu(ctx_, x->t); break;
        default: return fail("unknown unary op");
    }
    return setFloat(op.out[0], out, x->shape);
}

bool Runner::opHardSigmoid(const ProgramOp& op) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    const float alpha = static_cast<float>(jNum(op.attrs, "alpha", 0.2));
    const float beta  = static_cast<float>(jNum(op.attrs, "beta", 0.5));
    ggml_tensor* out = ggml_clamp(ctx_, ggml_scale_bias(ctx_, x->t, alpha, beta), 0.0f, 1.0f);
    return setFloat(op.out[0], out, x->shape);
}

bool Runner::opPrelu(const ProgramOp& op) {
    Value* x = nullptr;
    Value* slope = nullptr;
    if (!asFloat(op.in[0], x) || !asFloat(op.in[1], slope)) {
        return false;
    }
    ggml_tensor* positive = ggml_relu(ctx_, x->t);
    ggml_tensor* negative = ggml_neg(ctx_, x->t);
    ggml_tensor* negRelu  = ggml_relu(ctx_, negative);
    ggml_tensor* scaled   = ggml_mul(ctx_, negRelu, slope->t);
    ggml_tensor* out      = ggml_sub(ctx_, positive, scaled);
    return setFloat(op.out[0], out, x->shape);
}

bool Runner::opClip(const ProgramOp& op) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    const float lo = static_cast<float>(jNum(op.attrs, "min", -std::numeric_limits<float>::infinity()));
    const float hi = static_cast<float>(jNum(op.attrs, "max", std::numeric_limits<float>::infinity()));
    ggml_tensor* out = ggml_clamp(ctx_, x->t, lo, hi);
    return setFloat(op.out[0], out, x->shape);
}

bool Runner::opSoftmax(const ProgramOp& op) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    int64_t axis = jInt(op.attrs, "axis", -1);
    const int64_t rank = static_cast<int64_t>(x->shape.size());
    if (axis < 0) {
        axis += rank;
    }
    if (axis < 0 || axis >= rank) {
        return fail("softmax axis out of range");
    }
    if (axis == rank - 1) {
        ggml_tensor* out = ggml_soft_max(ctx_, x->t);
        return setFloat(op.out[0], out, x->shape);
    }
    // 非最后一维：把该维转到 ne0，算完再转回来
    ShapeMap map;
    std::string error;
    if (!mapShape(x->shape, map, error)) {
        return fail(error);
    }
    const int targetPos = map.pos[axis];
    if (targetPos < 0) {
        return fail("softmax axis was dropped as a unit dimension");
    }
    // ggml_permute 的参数是“源维挪到哪个目标位置”：把要 softmax 的维挪到 ne0
    int axisPerm[4] = {0, 1, 2, 3};
    axisPerm[targetPos] = 0;
    int dest = 1;
    for (int p = 0; p < 4; ++p) {
        if (p == targetPos) {
            continue;
        }
        axisPerm[p] = dest++;
    }
    ggml_tensor* permuted = ggml_cont(ctx_, ggml_permute(ctx_, x->t, axisPerm[0], axisPerm[1], axisPerm[2], axisPerm[3]));
    ggml_tensor* soft = ggml_soft_max(ctx_, permuted);
    int inv[4] = {0, 1, 2, 3};
    for (int i = 0; i < 4; ++i) {
        inv[axisPerm[i]] = i;
    }
    ggml_tensor* back = ggml_cont(ctx_, ggml_permute(ctx_, soft, inv[0], inv[1], inv[2], inv[3]));
    return setFloat(op.out[0], back, x->shape);
}

bool Runner::opReduce(const ProgramOp& op, int kind) {
    // 这里不先 asFloat：走主机侧的分支只读形状，把主机上的数据上传成孤立张量会让调度器找不到缓冲区
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (x->kind == Value::Kind::Int) {
        return fail(fmt::format("value {} is integer, float expected", op.in[0]));
    }
    std::vector<int64_t> axes;
    if (!jInts(op.attrs, "axes", axes) || axes.empty()) {
        return fail("reduce op without axes");
    }
    const bool keepdims = jInt(op.attrs, "keepdims", 1) != 0;
    const int64_t rank = static_cast<int64_t>(x->shape.size());
    std::vector<bool> reduced(static_cast<size_t>(rank), false);
    for (auto& a : axes) {
        if (a < 0) {
            a += rank;
        }
        if (a < 0 || a >= rank) {
            return fail("reduce axis out of range");
        }
        reduced[static_cast<size_t>(a)] = true;
    }
    std::vector<int64_t> outShape;
    for (int64_t i = 0; i < rank; ++i) {
        if (!reduced[static_cast<size_t>(i)]) {
            outShape.push_back(x->shape[static_cast<size_t>(i)]);
        } else if (keepdims) {
            outShape.push_back(1);
        }
    }
    int64_t reducedCount = 0;
    int64_t keepCount    = 0;
    for (int64_t i = 0; i < rank; ++i) {
        if (reduced[static_cast<size_t>(i)]) {
            reducedCount += 1;
        } else {
            keepCount += 1;
        }
    }

    // 常见的“归约最内层连续的几维”（如 axis=-1、NCHW 的 [2,3]）直接压平后用求和/求均值
    bool innerContiguous = true;
    for (int64_t i = rank - reducedCount; i < rank; ++i) {
        if (!reduced[static_cast<size_t>(i)]) {
            innerContiguous = false;
            break;
        }
    }
    if (innerContiguous && reducedCount > 0) {
        if (kind == 2) {
            // reduce_max 走主机侧
            if (!fetchHost({op.in[0]})) {
                return false;
            }
            Value* host = find(op.in[0]);
            std::vector<float> out;
            std::vector<int64_t> hostShape;
            if (!host::reduceMax(host->floats, x->shape, axes, keepdims, out, hostShape)) {
                return fail("reduce_max host op failed");
            }
            Value nv;
            nv.kind   = Value::Kind::HostFloat;
            nv.shape  = hostShape;
            nv.floats = std::move(out);
            values_[op.out[0]] = std::move(nv);
            return true;
        }
        if (!asFloat(op.in[0], x)) {
            return false;
        }
        // 逻辑形状 [keep..., red...] -> ggml ne = [red..., keep...]
        ShapeMap map;
        std::string error;
        if (!mapShape(x->shape, map, error)) {
            return fail(error);
        }
        std::vector<int64_t> flatShape;
        flatShape.push_back(numel(std::vector<int64_t>(x->shape.begin(), x->shape.end() - reducedCount)));
        flatShape.push_back(numel(std::vector<int64_t>(x->shape.end() - reducedCount, x->shape.end())));
        ShapeMap flatMap;
        if (!mapShape(flatShape, flatMap, error)) {
            return fail(error);
        }
        ggml_tensor* flat = x->t;
        if (flatMap.ne[0] != map.ne[0] || flatMap.ne[1] != map.ne[1] || flatMap.ne[2] != map.ne[2]
            || flatMap.ne[3] != map.ne[3]) {
            flat = ggml_reshape_4d(ctx_, x->t, flatMap.ne[0], flatMap.ne[1], flatMap.ne[2], flatMap.ne[3]);
        }
        ggml_tensor* reducedTensor = kind == 0 ? ggml_sum_rows(ctx_, flat) : ggml_mean(ctx_, flat);
        // reducedTensor ne = [1, keepCount...]；按 keepdims 要求重排成输出形状
        ShapeMap outMap;
        if (!mapShape(outShape, outMap, error)) {
            return fail(error);
        }
        if (reducedTensor->ne[0] != outMap.ne[0] || reducedTensor->ne[1] != outMap.ne[1]
            || reducedTensor->ne[2] != outMap.ne[2] || reducedTensor->ne[3] != outMap.ne[3]) {
            reducedTensor = ggml_reshape_4d(ctx_, reducedTensor, outMap.ne[0], outMap.ne[1], outMap.ne[2], outMap.ne[3]);
        }
        return setFloat(op.out[0], reducedTensor, std::move(outShape));
    }

    // 一般情形：先把非归约维挪到前面，压成 2 维再归约
    std::vector<int> order;
    for (int64_t i = 0; i < rank; ++i) {
        if (!reduced[static_cast<size_t>(i)]) {
            order.push_back(static_cast<int>(i));
        }
    }
    std::vector<int> redOrder;
    for (int64_t i = 0; i < rank; ++i) {
        if (reduced[static_cast<size_t>(i)]) {
            redOrder.push_back(static_cast<int>(i));
        }
    }
    std::vector<int64_t> permShape;
    for (const int i : order) {
        permShape.push_back(x->shape[static_cast<size_t>(i)]);
    }
    for (const int i : redOrder) {
        permShape.push_back(x->shape[static_cast<size_t>(i)]);
    }
    ShapeMap srcMap;
    std::string error;
    if (!mapShape(x->shape, srcMap, error)) {
        return fail(error);
    }
    ShapeMap permMap;
    if (!mapShape(permShape, permMap, error)) {
        return fail(error);
    }
    // 构造 ggml 的排列：参数是“源维挪到哪个目标位置”
    int axisPerm[4] = {0, 1, 2, 3};
    {
        // permShape[j] 来自 x->shape[source[j]]
        std::vector<int> source(permShape.size());
        size_t idx = 0;
        for (const int i : order) {
            source[idx++] = i;
        }
        for (const int i : redOrder) {
            source[idx++] = i;
        }
        bool mapped[4] = {false, false, false, false}; // 源维已安排好去向
        bool taken[4]  = {false, false, false, false}; // 目标位置已占用
        for (size_t j = 0; j < permShape.size(); ++j) {
            const int q = permMap.pos[j];
            if (q < 0) {
                continue;
            }
            const int p = srcMap.pos[static_cast<size_t>(source[j])];
            if (p < 0) {
                return fail("reduce permute maps a dropped dimension");
            }
            axisPerm[p] = q;
            mapped[p]   = true;
            taken[q]    = true;
        }
        // 被丢掉的 1 维：源和目标各剩一个位置，按顺序配上
        int dest = 0;
        for (int p = 0; p < 4; ++p) {
            if (mapped[p]) {
                continue;
            }
            while (dest < 4 && taken[dest]) {
                ++dest;
            }
            if (dest >= 4) {
                return fail("reduce permute cannot be built");
            }
            axisPerm[p] = dest;
            taken[dest] = true;
        }
    }
    if (kind == 2) {
        return fail("reduce_max with non-inner axes is not supported");
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ggml_tensor* permuted = ggml_cont(ctx_, ggml_permute(ctx_, x->t, axisPerm[0], axisPerm[1], axisPerm[2], axisPerm[3]));
    std::vector<int64_t> flatShape;
    flatShape.push_back(numel(std::vector<int64_t>(permShape.begin(), permShape.end() - static_cast<long>(redOrder.size()))));
    flatShape.push_back(numel(std::vector<int64_t>(permShape.end() - static_cast<long>(redOrder.size()), permShape.end())));
    ShapeMap flatMap;
    if (!mapShape(flatShape, flatMap, error)) {
        return fail(error);
    }
    ggml_tensor* flat = ggml_reshape_4d(ctx_, permuted, flatMap.ne[0], flatMap.ne[1], flatMap.ne[2], flatMap.ne[3]);
    ggml_tensor* reducedTensor = kind == 0 ? ggml_sum_rows(ctx_, flat) : ggml_mean(ctx_, flat);
    ShapeMap outMap;
    if (!mapShape(outShape, outMap, error)) {
        return fail(error);
    }
    reducedTensor = ggml_reshape_4d(ctx_, reducedTensor, outMap.ne[0], outMap.ne[1], outMap.ne[2], outMap.ne[3]);
    return setFloat(op.out[0], reducedTensor, std::move(outShape));
}

bool Runner::opPool(const ProgramOp& op, bool isMax) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    if (x->shape.size() != 4) {
        return fail("pool input must be 4d");
    }
    std::vector<int64_t> kernel  = {2, 2};
    std::vector<int64_t> strides = {1, 1};
    std::vector<int64_t> pads    = {0, 0, 0, 0};
    jInts(op.attrs, "kernel", kernel);
    jInts(op.attrs, "strides", strides);
    const bool hasPads = jInts(op.attrs, "pads", pads);
    const std::string autoPad = jStr(op.attrs, "auto_pad", "");
    const bool ceilMode = jInt(op.attrs, "ceil_mode", 0) != 0;

    const int64_t n = x->shape[0];
    const int64_t c = x->shape[1];
    const int64_t h = x->shape[2];
    const int64_t w = x->shape[3];
    const int64_t kh = kernel[0];
    const int64_t kw = kernel[1];
    const int64_t sh = strides[0];
    const int64_t sw = strides[1];
    int64_t pt = pads[0];
    int64_t pl = pads[1];
    int64_t pb = pads[2];
    int64_t pr = pads[3];
    int64_t outH = 0;
    int64_t outW = 0;
    if (autoPad == "SAME_UPPER" || autoPad == "SAME_LOWER") {
        outH = (h + sh - 1) / sh;
        outW = (w + sw - 1) / sw;
        const int64_t totalH = std::max<int64_t>(0, (outH - 1) * sh + kh - h);
        const int64_t totalW = std::max<int64_t>(0, (outW - 1) * sw + kw - w);
        if (autoPad == "SAME_UPPER") {
            pt = totalH / 2;
            pb = totalH - pt;
            pl = totalW / 2;
            pr = totalW - pl;
        } else {
            pb = totalH / 2;
            pt = totalH - pb;
            pr = totalW / 2;
            pl = totalW - pr;
        }
    } else if (autoPad == "VALID") {
        pt = pl = pb = pr = 0;
        outH = (h - kh) / sh + 1;
        outW = (w - kw) / sw + 1;
    } else {
        if (!hasPads) {
            return fail("pool has neither pads nor auto_pad");
        }
        auto outSize = [](int64_t in, int64_t k, int64_t s, int64_t p0, int64_t p1, bool ceil) {
            const double numer = static_cast<double>(in + p0 + p1 - k);
            int64_t out = ceil ? static_cast<int64_t>(std::ceil(numer / static_cast<double>(s))) + 1
                               : static_cast<int64_t>(std::floor(numer / static_cast<double>(s))) + 1;
            if (ceil && (out - 1) * s >= in + p0) {
                --out;
            }
            return out;
        };
        outH = outSize(h, kh, sh, pt, pb, ceilMode);
        outW = outSize(w, kw, sw, pl, pr, ceilMode);
    }
    if (outH <= 0 || outW <= 0) {
        return fail("pool output size is not positive");
    }
    ggml_tensor* work = x->t;
    if (pl != 0 || pr != 0 || pt != 0 || pb != 0) {
        if (!isMax) {
            return fail("avg_pool with padding is not supported");
        }
        // 零填充对最大值池化不对：先用掩码把补出来的位置压到很小的值
        ggml_tensor* padded = ggml_pad_ext(ctx_, x->t, static_cast<int>(pl), static_cast<int>(pr),
                                           static_cast<int>(pt), static_cast<int>(pb), 0, 0, 0, 0);
        ggml_tensor* ones   = ggml_fill(ctx_, x->t, 1.0f);
        ggml_tensor* mask   = ggml_pad_ext(ctx_, ones, static_cast<int>(pl), static_cast<int>(pr),
                                           static_cast<int>(pt), static_cast<int>(pb), 0, 0, 0, 0);
        ggml_tensor* one    = scalarTensor(1.0f);
        ggml_tensor* big    = scalarTensor(1e30f);
        // 掩码里补出来的位置是 0，算出来 delta = -1，加上 big 后得到 -1e30
        ggml_tensor* delta  = ggml_sub(ctx_, mask, one);
        work = ggml_add(ctx_, padded, ggml_mul(ctx_, delta, big));
    }
    ggml_tensor* out = ggml_pool_2d(ctx_, work, isMax ? GGML_OP_POOL_MAX : GGML_OP_POOL_AVG,
                                    static_cast<int>(kw), static_cast<int>(kh),
                                    static_cast<int>(sw), static_cast<int>(sh), 0.0f, 0.0f);
    return setFloat(op.out[0], out, {n, c, outH, outW});
}

bool Runner::opResize(const ProgramOp& op) {
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    if (x->shape.size() != 4) {
        return fail("resize input must be 4d");
    }
    const int64_t n  = x->shape[0];
    const int64_t c  = x->shape[1];
    const int64_t h  = x->shape[2];
    const int64_t w  = x->shape[3];
    const std::string mode = jStr(op.attrs, "mode", "nearest");
    const std::string coord = jStr(op.attrs, "coord", "asymmetric");
    const std::string nearestMode = jStr(op.attrs, "nearest_mode", "floor");

    int64_t outH = 0;
    int64_t outW = 0;
    std::vector<int64_t> sizes;
    if (jInts(op.attrs, "sizes", sizes) && sizes.size() == 4) {
        outH = sizes[2];
        outW = sizes[3];
        if (sizes[0] != n || sizes[1] != c) {
            return fail("resize sizes change N or C, which is not supported");
        }
    } else if (!op.in.empty() && op.in.size() > 1 && !op.in[1].empty()) {
        std::vector<int64_t> shape;
        std::vector<int64_t> data;
        if (!asIntList(op.in[1], shape, data) || data.size() != 4) {
            return fail("resize sizes operand is not a 4-element integer tensor");
        }
        outH = data[2];
        outW = data[3];
        if (data[0] != n || data[1] != c) {
            return fail("resize sizes change N or C, which is not supported");
        }
    } else {
        std::vector<double> scales;
        if (!jNums(op.attrs, "scales", scales) || scales.size() != 4) {
            return fail("resize has neither sizes nor scales");
        }
        outH = static_cast<int64_t>(std::floor(static_cast<double>(h) * scales[2]));
        outW = static_cast<int64_t>(std::floor(static_cast<double>(w) * scales[3]));
    }
    if (outH <= 0 || outW <= 0) {
        return fail("resize output size is not positive");
    }
    uint32_t modeFlags = 0;
    if (mode == "nearest") {
        if (coord != "asymmetric" || nearestMode != "floor") {
            return fail(fmt::format("resize nearest with coord={} nearest_mode={} is not supported",
                                    coord, nearestMode));
        }
        modeFlags = GGML_SCALE_MODE_NEAREST;
    } else if (mode == "bilinear") {
        modeFlags = GGML_SCALE_MODE_BILINEAR;
        if (coord == "align_corners") {
            modeFlags |= GGML_SCALE_FLAG_ALIGN_CORNERS;
        } else if (coord != "half_pixel") {
            return fail(fmt::format("resize bilinear with coord={} is not supported", coord));
        }
    } else {
        return fail(fmt::format("resize mode {} is not supported", mode));
    }
    ggml_tensor* out = ggml_interpolate(ctx_, x->t, outW, outH, c, n, modeFlags);
    return setFloat(op.out[0], out, {n, c, outH, outW});
}

bool Runner::opConcat(const ProgramOp& op) {
    if (op.in.empty()) {
        return fail("concat without inputs");
    }
    const int64_t axisAttr = jInt(op.attrs, "axis", 0);
    Value* first = find(op.in[0]);
    if (first == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (op.in[0] == "") {
        return fail("empty input name");
    }
    if (first->kind == Value::Kind::Int) {
        // 整型拼接：逐项拷贝
        const size_t rank = first->ival.shape.size();
        int64_t axis = axisAttr;
        if (axis < 0) {
            axis += static_cast<int64_t>(rank);
        }
        if (axis < 0 || axis >= static_cast<int64_t>(rank)) {
            return fail("concat axis out of range");
        }
        const size_t ax = static_cast<size_t>(axis);
        std::vector<IntTensor> parts;
        int64_t axisLen = 0;
        for (const auto& name : op.in) {
            Value* v = nullptr;
            if (!asInt(name, v)) {
                return false;
            }
            if (v->ival.shape.size() != rank) {
                return fail("concat rank mismatch");
            }
            for (size_t d = 0; d < rank; ++d) {
                if (d != ax && v->ival.shape[d] != first->ival.shape[d]) {
                    return fail("concat shape mismatch");
                }
            }
            axisLen += v->ival.shape[ax];
            parts.push_back(v->ival);
        }
        const int64_t before = numel(std::vector<int64_t>(first->ival.shape.begin(), first->ival.shape.begin() + static_cast<long>(ax)));
        const int64_t after = numel(std::vector<int64_t>(first->ival.shape.begin() + static_cast<long>(ax) + 1, first->ival.shape.end()));
        IntTensor out;
        out.shape = first->ival.shape;
        out.shape[ax] = axisLen;
        out.data.assign(static_cast<size_t>(before * axisLen * after), 0);
        const int64_t partLen = axisLen;
        size_t slot = 0;
        int64_t axisOffset = 0;
        for (const auto& part : parts) {
            const int64_t len = part.shape[ax];
            for (int64_t i = 0; i < before; ++i) {
                const size_t dst = static_cast<size_t>((i * partLen + axisOffset) * after);
                const size_t src = static_cast<size_t>(i * len * after);
                std::copy_n(part.data.begin() + static_cast<long>(src), static_cast<size_t>(len * after),
                            out.data.begin() + static_cast<long>(dst));
            }
            axisOffset += len;
            ++slot;
        }
        return setInt(op.out[0], std::move(out));
    }
    // 浮点拼接：先按逻辑形状算出结果形状，再决定走 ggml 还是主机侧
    const int64_t rank = static_cast<int64_t>(first->shape.size());
    int64_t       axis = axisAttr;
    if (axis < 0) {
        axis += rank;
    }
    if (axis < 0 || axis >= rank) {
        return fail("concat axis out of range");
    }
    std::vector<int64_t> outShape = first->shape;
    bool                 highRank = !shapeFitsGgml(first->shape);
    for (size_t i = 1; i < op.in.size(); ++i) {
        Value* v = find(op.in[i]);
        if (v == nullptr) {
            return fail(fmt::format("unknown value {}", op.in[i]));
        }
        if (v->kind == Value::Kind::Int) {
            return fail("concat mixes integer and float inputs");
        }
        if (v->shape.size() != first->shape.size()) {
            return fail("concat rank mismatch");
        }
        for (size_t d = 0; d < first->shape.size(); ++d) {
            if (static_cast<int64_t>(d) != axis && v->shape[d] != first->shape[d]) {
                return fail(fmt::format("concat shape mismatch at dim {}: {} vs {}", d,
                                        first->shape[d], v->shape[d]));
            }
        }
        if (!shapeFitsGgml(v->shape)) {
            highRank = true;
        }
        outShape[static_cast<size_t>(axis)] += v->shape[static_cast<size_t>(axis)];
    }
    if (highRank || !shapeFitsGgml(outShape)) {
        // 逻辑维数超过 ggml 四维的值留在主机上拼接
        if (!fetchHost(op.in)) {
            return false;
        }
        std::vector<std::vector<float>>   parts;
        std::vector<std::vector<int64_t>> shapes;
        for (const auto& name : op.in) {
            Value* v = find(name);
            parts.push_back(v->floats);
            shapes.push_back(v->shape);
        }
        std::vector<float>   out;
        std::vector<int64_t> hostShape;
        if (!host::concatAny(parts, shapes, axis, out, hostShape)) {
            return fail("concat host op failed");
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = hostShape;
        nv.floats = std::move(out);
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(outShape, map, error)) {
        return fail(error);
    }
    const int dim = map.pos[static_cast<size_t>(axis)];
    if (dim < 0) {
        return fail("concat axis was dropped from the ggml shape");
    }
    Value* acc = nullptr;
    if (!asFloat(op.in[0], acc)) {
        return false;
    }
    ggml_tensor* cur = acc->t;
    for (size_t i = 1; i < op.in.size(); ++i) {
        Value* next = nullptr;
        if (!asFloat(op.in[i], next)) {
            return false;
        }
        cur = ggml_concat(ctx_, cur, next->t, dim);
    }
    return setFloat(op.out[0], cur, outShape);
}

bool Runner::opReshape(const ProgramOp& op) {
    if (op.in.size() < 2) {
        return fail("reshape requires a shape operand");
    }
    std::vector<int64_t> shapeValues;
    std::vector<int64_t> data;
    if (!asIntList(op.in[1], shapeValues, data)) {
        return false;
    }
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    const std::vector<int64_t>& inShape = x->shape;
    std::vector<int64_t> target(data.size(), 0);
    int64_t inferred = -1;
    int64_t known    = 1;
    for (size_t i = 0; i < data.size(); ++i) {
        int64_t v = data[i];
        if (v == 0) {
            if (i < inShape.size()) {
                v = inShape[i];
            } else if (inShape.size() == 1) {
                v = inShape[0];
            } else {
                return fail("reshape 0 dimension out of range");
            }
            target[i] = v;
            known *= v;
        } else if (v == -1) {
            if (inferred >= 0) {
                return fail("reshape has more than one -1");
            }
            inferred = static_cast<int64_t>(i);
        } else {
            target[i] = v;
            known *= v;
        }
    }
    const int64_t total = numel(inShape);
    if (inferred >= 0) {
        if (known == 0 || total % known != 0) {
            return fail("reshape cannot infer -1 dimension");
        }
        target[static_cast<size_t>(inferred)] = total / known;
        known = total;
    }
    if (known != total) {
        return fail(fmt::format("reshape element count mismatch: {} vs {}", known, total));
    }
    if ((x->kind == Value::Kind::HostFloat && !shapeFitsGgml(x->shape))
        || !shapeFitsGgml(target)) {
        // 逻辑维数超过 ggml 四维：数据留在主机上，只换形状
        if (x->kind == Value::Kind::Float) {
            if (!fetchHost({op.in[0]})) {
                return false;
            }
            x = find(op.in[0]);
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = target;
        nv.floats = x->floats;
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(target, map, error)) {
        return fail(error);
    }
    if (x->kind == Value::Kind::Int) {
        IntTensor out = x->ival;
        out.shape     = target;
        return setInt(op.out[0], std::move(out));
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ggml_tensor* t = x->t;
    if (t->ne[0] != map.ne[0] || t->ne[1] != map.ne[1] || t->ne[2] != map.ne[2] || t->ne[3] != map.ne[3]) {
        t = ggml_reshape_4d(ctx_, t, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    }
    return setFloat(op.out[0], t, target);
}

bool Runner::opTranspose(const ProgramOp& op) {
    Value* x0 = find(op.in[0]);
    if (x0 == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (x0->kind == Value::Kind::HostFloat && !shapeFitsGgml(x0->shape)) {
        // 逻辑维数超过 ggml 四维的值留在主机上转置
        std::vector<int64_t> hostPerm;
        if (!jInts(op.attrs, "perm", hostPerm) || hostPerm.size() != x0->shape.size()) {
            hostPerm.resize(x0->shape.size());
            for (size_t i = 0; i < hostPerm.size(); ++i) {
                hostPerm[i] = static_cast<int64_t>(x0->shape.size() - 1 - i);
            }
        }
        std::vector<float>   out;
        std::vector<int64_t> outShape;
        if (!host::transposeAny(x0->floats, x0->shape, hostPerm, out, outShape)) {
            return fail("transpose host op failed");
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = outShape;
        nv.floats = std::move(out);
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    Value* x = nullptr;
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    std::vector<int64_t> perm;
    if (!jInts(op.attrs, "perm", perm) || perm.size() != x->shape.size()) {
        // 没给 perm 时反转所有维
        perm.resize(x->shape.size());
        for (size_t i = 0; i < perm.size(); ++i) {
            perm[i] = static_cast<int64_t>(x->shape.size() - 1 - i);
        }
    }
    const size_t rank = x->shape.size();
    std::vector<int64_t> outShape(rank, 0);
    for (size_t i = 0; i < rank; ++i) {
        const int64_t p = perm[i] < 0 ? perm[i] + static_cast<int64_t>(rank) : perm[i];
        if (p < 0 || p >= static_cast<int64_t>(rank)) {
            return fail("transpose perm out of range");
        }
        perm[i] = p;
        outShape[i] = x->shape[static_cast<size_t>(p)];
    }
    ShapeMap srcMap;
    ShapeMap dstMap;
    std::string error;
    if (!mapShape(x->shape, srcMap, error) || !mapShape(outShape, dstMap, error)) {
        return fail(error);
    }
    // ggml_permute 的参数是“源维挪到哪个目标位置”
    int  axis[4]   = {0, 1, 2, 3};
    bool mapped[4] = {false, false, false, false}; // 源维已安排好去向
    bool taken[4]  = {false, false, false, false}; // 目标位置已占用
    for (size_t j = 0; j < rank; ++j) {
        const int q = dstMap.pos[j];
        if (q < 0) {
            continue;
        }
        const int p = srcMap.pos[static_cast<size_t>(perm[j])];
        if (p < 0) {
            return fail("transpose maps a dropped dimension into a kept one");
        }
        axis[p]   = q;
        mapped[p] = true;
        taken[q]  = true;
    }
    int dest = 0;
    for (int p = 0; p < 4; ++p) {
        if (mapped[p]) {
            continue;
        }
        while (dest < 4 && taken[dest]) {
            ++dest;
        }
        if (dest >= 4) {
            return fail("transpose permute cannot be built");
        }
        axis[p]     = dest;
        taken[dest] = true;
    }
    ggml_tensor* t = ggml_cont(ctx_, ggml_permute(ctx_, x->t, axis[0], axis[1], axis[2], axis[3]));
    return setFloat(op.out[0], t, outShape);
}

bool Runner::opSqueeze(const ProgramOp& op, bool unsqueeze) {
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    std::vector<int64_t> axes;
    if (op.in.size() > 1 && !op.in[1].empty()) {
        std::vector<int64_t> shapeValues;
        std::vector<int64_t> data;
        if (!asIntList(op.in[1], shapeValues, data)) {
            return false;
        }
        axes = data;
    }
    std::vector<int64_t> outShape;
    if (unsqueeze) {
        const int64_t outRank = static_cast<int64_t>(x->shape.size()) + static_cast<int64_t>(axes.size());
        for (auto& a : axes) {
            if (a < 0) {
                a += outRank;
            }
            if (a < 0 || a >= outRank) {
                return fail("unsqueeze axis out of range");
            }
        }
        std::sort(axes.begin(), axes.end());
        outShape = x->shape;
        for (const auto a : axes) {
            outShape.insert(outShape.begin() + static_cast<long>(a), 1);
        }
    } else {
        if (axes.empty()) {
            for (const auto d : x->shape) {
                if (d != 1) {
                    outShape.push_back(d);
                }
            }
        } else {
            const int64_t rank = static_cast<int64_t>(x->shape.size());
            std::vector<bool> drop(static_cast<size_t>(rank), false);
            for (auto& a : axes) {
                if (a < 0) {
                    a += rank;
                }
                if (a < 0 || a >= rank) {
                    return fail("squeeze axis out of range");
                }
                if (x->shape[static_cast<size_t>(a)] != 1) {
                    return fail("squeeze axis is not a unit dimension");
                }
                drop[static_cast<size_t>(a)] = true;
            }
            for (int64_t i = 0; i < rank; ++i) {
                if (!drop[static_cast<size_t>(i)]) {
                    outShape.push_back(x->shape[static_cast<size_t>(i)]);
                }
            }
        }
    }
    if (x->kind == Value::Kind::Int) {
        IntTensor out = x->ival;
        out.shape     = outShape;
        return setInt(op.out[0], std::move(out));
    }
    if (x->kind == Value::Kind::HostFloat && !shapeFitsGgml(x->shape)) {
        // 逻辑维数超过 ggml 四维的值只改形状，数据留在主机上
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = outShape;
        nv.floats = x->floats;
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(outShape, map, error)) {
        return fail(error);
    }
    ggml_tensor* t = x->t;
    if (t->ne[0] != map.ne[0] || t->ne[1] != map.ne[1] || t->ne[2] != map.ne[2] || t->ne[3] != map.ne[3]) {
        t = ggml_reshape_4d(ctx_, t, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    }
    return setFloat(op.out[0], t, outShape);
}

bool Runner::opSlice(const ProgramOp& op) {
    if (op.in.size() < 3) {
        return fail("slice requires starts and ends");
    }
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    const size_t rank = x->shape.size();
    std::vector<int64_t> starts;
    std::vector<int64_t> ends;
    std::vector<int64_t> axes;
    std::vector<int64_t> steps;
    {
        std::vector<int64_t> s, d;
        if (!asIntList(op.in[1], s, starts) || !asIntList(op.in[2], s, ends)) {
            return false;
        }
    }
    if (op.in.size() > 3 && !op.in[3].empty()) {
        std::vector<int64_t> s, d;
        if (!asIntList(op.in[3], s, axes)) {
            return false;
        }
    } else {
        for (size_t i = 0; i < starts.size(); ++i) {
            axes.push_back(static_cast<int64_t>(i));
        }
    }
    if (op.in.size() > 4 && !op.in[4].empty()) {
        std::vector<int64_t> s, d;
        if (!asIntList(op.in[4], s, steps)) {
            return false;
        }
        for (const auto st : steps) {
            if (st != 1) {
                return fail("slice with step != 1 is not supported");
            }
        }
    }
    if (starts.size() != ends.size() || starts.size() != axes.size()) {
        return fail("slice starts/ends/axes length mismatch");
    }
    std::vector<int64_t> begin(rank, 0);
    std::vector<int64_t> lens(rank);
    for (size_t i = 0; i < rank; ++i) {
        lens[i] = x->shape[i];
    }
    for (size_t i = 0; i < axes.size(); ++i) {
        int64_t axis = axes[i];
        if (axis < 0) {
            axis += static_cast<int64_t>(rank);
        }
        if (axis < 0 || axis >= static_cast<int64_t>(rank)) {
            return fail("slice axis out of range");
        }
        const size_t ud   = static_cast<size_t>(axis);
        const int64_t dim = x->shape[ud];
        int64_t start = starts[i];
        int64_t end   = ends[i];
        if (start < 0) {
            start += dim;
        }
        if (end < 0) {
            end += dim;
        }
        start = std::clamp<int64_t>(start, 0, dim);
        end   = std::clamp<int64_t>(end, 0, dim);
        if (end < start) {
            end = start;
        }
        begin[ud] = start;
        lens[ud]  = end - start;
    }
    if (x->kind == Value::Kind::Int) {
        IntTensor out;
        if (!sliceInt(x->ival, begin, lens, out)) {
            return false;
        }
        return setInt(op.out[0], std::move(out));
    }
    if (x->kind == Value::Kind::HostFloat && !shapeFitsGgml(x->shape)) {
        // 逻辑维数超过 ggml 四维的值留在主机上切片
        std::vector<int64_t> axesAll(rank);
        std::vector<int64_t> endsAll(rank);
        for (size_t i = 0; i < rank; ++i) {
            axesAll[i] = static_cast<int64_t>(i);
            endsAll[i] = begin[i] + lens[i];
        }
        std::vector<float>   out;
        std::vector<int64_t> outShape;
        if (!host::sliceFloat(x->floats, x->shape, begin, endsAll, axesAll, out, outShape)) {
            return fail("slice host op failed");
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = outShape;
        nv.floats = std::move(out);
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ggml_tensor* out = nullptr;
    std::vector<int64_t> newShape;
    if (!sliceGgml(x->t, x->shape, begin, lens, out, newShape)) {
        return false;
    }
    return setFloat(op.out[0], out, newShape);
}

bool Runner::opPad(const ProgramOp& op) {
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (x->kind == Value::Kind::Int) {
        return fail(fmt::format("value {} is integer, float expected", op.in[0]));
    }
    std::vector<int64_t> pads;
    if (!jInts(op.attrs, "pads", pads)) {
        if (op.in.size() < 2) {
            return fail("pad without pads");
        }
        std::vector<int64_t> s, d;
        if (!asIntList(op.in[1], s, pads)) {
            return false;
        }
    }
    const std::string mode = jStr(op.attrs, "mode", "constant");
    const double value = jNum(op.attrs, "value", 0.0);
    const size_t rank  = x->shape.size();
    if (pads.size() != rank * 2) {
        return fail("pad pads length mismatch");
    }
    std::vector<int64_t> outShape(rank, 0);
    for (size_t i = 0; i < rank; ++i) {
        outShape[i] = x->shape[i] + pads[i] + pads[rank + i];
    }
    if (mode == "reflect") {
        // 主机侧实现
        if (!fetchHost({op.in[0]})) {
            return false;
        }
        Value* host = find(op.in[0]);
        std::vector<float> out;
        std::vector<int64_t> hostShape;
        if (!host::padReflect(host->floats, x->shape, pads, out, hostShape)) {
            return fail("pad reflect host op failed");
        }
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = hostShape;
        nv.floats = std::move(out);
        values_[op.out[0]] = std::move(nv);
        return true;
    }
    if (mode != "constant") {
        return fail(fmt::format("pad mode {} is not supported", mode));
    }
    if (value != 0.0) {
        return fail("pad with a non-zero constant is not supported");
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(outShape, map, error) || !mapShape(x->shape, map, error)) {
        return fail(error);
    }
    ShapeMap inMap;
    if (!mapShape(x->shape, inMap, error)) {
        return fail(error);
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    int lp[4] = {0, 0, 0, 0};
    int rp[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < rank; ++i) {
        const int p = inMap.pos[i];
        if (p < 0) {
            continue;
        }
        lp[p] = static_cast<int>(pads[i]);
        rp[p] = static_cast<int>(pads[rank + i]);
    }
    ggml_tensor* out = ggml_pad_ext(ctx_, x->t, lp[0], rp[0], lp[1], rp[1], lp[2], rp[2], lp[3], rp[3]);
    return setFloat(op.out[0], out, outShape);
}

bool Runner::opExpand(const ProgramOp& op) {
    if (op.in.size() < 2) {
        return fail("expand requires a shape operand");
    }
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    std::vector<int64_t> s, shapeValues;
    if (!asIntList(op.in[1], s, shapeValues)) {
        return false;
    }
    std::vector<int64_t> outShape;
    if (!broadcastShape(x->shape, shapeValues, outShape, error_)) {
        return false;
    }
    const int64_t total = numel(outShape);
    if (total == 0) {
        return fail("expand to an empty shape is not supported");
    }
    if (x->kind == Value::Kind::Int) {
        IntTensor out;
        out.shape = outShape;
        out.data.assign(static_cast<size_t>(total), 0);
        // 按广播规则逐元素取
        const std::vector<int64_t>& srcShape = x->ival.shape;
        std::vector<int64_t> stride(srcShape.size(), 1);
        for (int i = static_cast<int>(srcShape.size()) - 2; i >= 0; --i) {
            stride[static_cast<size_t>(i)] =
                stride[static_cast<size_t>(i) + 1] * srcShape[static_cast<size_t>(i) + 1];
        }
        std::vector<int64_t> coord(outShape.size(), 0);
        for (int64_t i = 0; i < total; ++i) {
            int64_t src = 0;
            for (size_t d = 0; d < outShape.size(); ++d) {
                if (d + srcShape.size() >= outShape.size()) {
                    const size_t own = d + srcShape.size() - outShape.size();
                    if (srcShape[own] != 1) {
                        src += coord[d] * stride[own];
                    }
                }
            }
            out.data[static_cast<size_t>(i)] = x->ival.data[static_cast<size_t>(src)];
            for (int d = static_cast<int>(outShape.size()) - 1; d >= 0; --d) {
                const size_t ud = static_cast<size_t>(d);
                coord[ud] += 1;
                if (coord[ud] < outShape[ud]) {
                    break;
                }
                coord[ud] = 0;
            }
        }
        return setInt(op.out[0], std::move(out));
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(outShape, map, error)) {
        return fail(error);
    }
    if (!canRepeatInto(x->t, map.ne)) {
        return fail("expand can only repeat unit dimensions");
    }
    ggml_tensor* t = ggml_repeat_4d(ctx_, x->t, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    return setFloat(op.out[0], t, outShape);
}

bool Runner::opTile(const ProgramOp& op) {
    if (op.in.size() < 2) {
        return fail("tile requires a repeats operand");
    }
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    std::vector<int64_t> s, repeats;
    if (!asIntList(op.in[1], s, repeats)) {
        return false;
    }
    if (repeats.size() != x->shape.size()) {
        return fail("tile repeats length mismatch");
    }
    std::vector<int64_t> outShape(x->shape.size(), 0);
    for (size_t i = 0; i < repeats.size(); ++i) {
        outShape[i] = x->shape[i] * repeats[i];
    }
    if (x->kind == Value::Kind::Int) {
        // 整型值按维循环拷贝，例如 layout 模型最后用 tile 复制常量
        IntTensor out;
        out.shape = outShape;
        const size_t rank = x->shape.size();
        out.data.assign(static_cast<size_t>(numel(outShape)), 0);
        std::vector<size_t> inStride(rank, 1);
        for (size_t i = rank; i-- > 1;) {
            inStride[i - 1] = inStride[i] * static_cast<size_t>(x->shape[i]);
        }
        const int64_t total = numel(outShape);
        for (int64_t lin = 0; lin < total; ++lin) {
            int64_t rem = lin;
            size_t src  = 0;
            for (size_t d = rank; d-- > 0;) {
                const int64_t dimOut = outShape[d];
                const int64_t dimIn  = x->shape[d];
                const int64_t coord  = dimOut > 0 ? (rem % dimOut) : 0;
                rem                  = dimOut > 0 ? rem / dimOut : 0;
                if (dimIn > 0) {
                    src += static_cast<size_t>(coord % dimIn) * inStride[d];
                }
            }
            out.data[static_cast<size_t>(lin)] = x->ival.data[src];
        }
        return setInt(op.out[0], std::move(out));
    }
    if (!asFloat(op.in[0], x)) {
        return false;
    }
    ShapeMap map;
    std::string error;
    if (!mapShape(outShape, map, error)) {
        return fail(error);
    }
    if (!canRepeatInto(x->t, map.ne)) {
        return fail("tile only supports repeating unit dimensions");
    }
    ggml_tensor* t = ggml_repeat_4d(ctx_, x->t, map.ne[0], map.ne[1], map.ne[2], map.ne[3]);
    return setFloat(op.out[0], t, outShape);
}

bool Runner::opSplit(const ProgramOp& op) {
    if (op.out.empty()) {
        return fail("split without outputs");
    }
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    const int64_t rank = static_cast<int64_t>(x->shape.size());
    int64_t axis = jInt(op.attrs, "axis", 0);
    if (axis < 0) {
        axis += rank;
    }
    if (axis < 0 || axis >= rank) {
        return fail("split axis out of range");
    }
    const size_t ud   = static_cast<size_t>(axis);
    const int64_t dim = x->shape[ud];
    std::vector<int64_t> sizes;
    if (op.in.size() > 1 && !op.in[1].empty()) {
        std::vector<int64_t> s;
        if (!asIntList(op.in[1], s, sizes)) {
            return false;
        }
    } else {
        const int64_t n = static_cast<int64_t>(op.out.size());
        if (n <= 0 || dim % n != 0) {
            return fail("split cannot divide the dimension evenly");
        }
        sizes.assign(static_cast<size_t>(n), dim / n);
    }
    if (sizes.size() != op.out.size()) {
        return fail("split sizes count mismatch");
    }
    int64_t offset = 0;
    for (size_t i = 0; i < op.out.size(); ++i) {
        std::vector<int64_t> begin(static_cast<size_t>(rank), 0);
        std::vector<int64_t> lens  = x->shape;
        begin[ud] = offset;
        lens[ud]  = sizes[i];
        offset += sizes[i];
        if (x->kind == Value::Kind::Int) {
            IntTensor out;
            if (!sliceInt(x->ival, begin, lens, out)) {
                return false;
            }
            if (!setInt(op.out[i], std::move(out))) {
                return false;
            }
        } else {
            if (!asFloat(op.in[0], x)) {
                return false;
            }
            ggml_tensor* out = nullptr;
            std::vector<int64_t> newShape;
            if (!sliceGgml(x->t, x->shape, begin, lens, out, newShape)) {
                return false;
            }
            if (!setFloat(op.out[i], out, newShape)) {
                return false;
            }
        }
    }
    return true;
}

bool Runner::opCast(const ProgramOp& op) {
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    const std::string to = jStr(op.attrs, "to", "float");
    if (to == "float") {
        if (x->kind == Value::Kind::Int) {
            Value nv;
            nv.kind  = Value::Kind::HostFloat;
            nv.shape = x->shape;
            nv.floats.resize(x->ival.data.size());
            for (size_t i = 0; i < x->ival.data.size(); ++i) {
                nv.floats[i] = static_cast<float>(x->ival.data[i]);
            }
            values_[op.out[0]] = std::move(nv);
            return true;
        }
        if (!asFloat(op.in[0], x)) {
            return false;
        }
        return setFloat(op.out[0], x->t, x->shape);
    }
    if (to == "int" || to == "bool") {
        if (x->kind == Value::Kind::Int) {
            IntTensor out = x->ival;
            if (to == "bool") {
                for (auto& v : out.data) {
                    v = v != 0 ? 1 : 0;
                }
            }
            return setInt(op.out[0], std::move(out));
        }
        // 浮点转整型/布尔：需要把数据拷回主机
        if (!fetchHost({op.in[0]})) {
            return false;
        }
        Value* host = find(op.in[0]);
        if (host->kind != Value::Kind::HostFloat) {
            return fail("cast source is not a float value");
        }
        IntTensor out;
        out.shape = host->shape;
        out.data.resize(host->floats.size());
        for (size_t i = 0; i < host->floats.size(); ++i) {
            if (to == "bool") {
                out.data[i] = host->floats[i] != 0.0f ? 1 : 0;
            } else {
                out.data[i] = static_cast<int64_t>(host->floats[i]);
            }
        }
        return setInt(op.out[0], std::move(out));
    }
    return fail(fmt::format("cast to {} is not supported", to));
}

bool Runner::opWhere(const ProgramOp& op) {
    Value* cond = nullptr;
    if (!asInt(op.in[0], cond)) {
        return false;
    }
    Value* a = find(op.in[1]);
    Value* b = find(op.in[2]);
    if (a == nullptr || b == nullptr) {
        return fail("where operand not found");
    }
    // 输入可能是浮点或整型；同为浮点时走浮点选择
    if ((a->kind == Value::Kind::Int) || (b->kind == Value::Kind::Int)) {
        Value* ai = nullptr;
        Value* bi = nullptr;
        if (!asInt(op.in[1], ai) || !asInt(op.in[2], bi)) {
            return false;
        }
        IntTensor out;
        std::vector<int64_t> outShape;
        if (!host::whereSelectInt(cond->ival.data, cond->ival.shape, ai->ival.data, ai->ival.shape,
                                  bi->ival.data, bi->ival.shape, out.data, outShape)) {
            return fail("where host op failed");
        }
        out.shape = outShape;
        return setInt(op.out[0], std::move(out));
    }
    if (!fetchHost({op.in[1], op.in[2]})) {
        return false;
    }
    Value* af = find(op.in[1]);
    Value* bf = find(op.in[2]);
    std::vector<float> out;
    std::vector<int64_t> outShape;
    if (!host::whereSelect(cond->ival.data, cond->ival.shape, af->floats, af->shape, bf->floats, bf->shape,
                           out, outShape)) {
        return fail("where host op failed");
    }
    Value nv;
    nv.kind   = Value::Kind::HostFloat;
    nv.shape  = outShape;
    nv.floats = std::move(out);
    values_[op.out[0]] = std::move(nv);
    return true;
}

bool Runner::opShape(const ProgramOp& op) {
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    IntTensor out;
    out.shape = {static_cast<int64_t>(x->shape.size())};
    out.data  = x->shape;
    return setInt(op.out[0], std::move(out));
}

bool Runner::opRange(const ProgramOp& op) {
    if (op.in.size() < 3) {
        return fail("range requires 3 inputs");
    }
    std::vector<int64_t> s0, d0, s1, d1, s2, d2;
    if (!asIntList(op.in[0], s0, d0) || !asIntList(op.in[1], s1, d1) || !asIntList(op.in[2], s2, d2)) {
        return false;
    }
    if (d0.empty() || d1.empty() || d2.empty()) {
        return fail("range input is empty");
    }
    const int64_t start = d0[0];
    const int64_t limit = d1[0];
    const int64_t delta = d2[0];
    if (delta == 0) {
        return fail("range delta is zero");
    }
    IntTensor out;
    const int64_t count = limit > start ? (limit - start + delta - 1) / delta : 0;
    out.shape = {count};
    out.data.resize(static_cast<size_t>(count));
    for (int64_t i = 0; i < count; ++i) {
        out.data[static_cast<size_t>(i)] = start + i * delta;
    }
    return setInt(op.out[0], std::move(out));
}

bool Runner::opMod(const ProgramOp& op) {
    Value* a = nullptr;
    Value* b = nullptr;
    if (!asInt(op.in[0], a) || !asInt(op.in[1], b)) {
        return false;
    }
    const bool fmod = jInt(op.attrs, "fmod", 0) != 0;
    IntTensor out;
    std::vector<int64_t> sa = a->ival.shape;
    std::vector<int64_t> sb = b->ival.shape;
    if (!broadcastShape(sa, sb, out.shape, error_)) {
        return false;
    }
    const int64_t total = numel(out.shape);
    out.data.resize(static_cast<size_t>(total));
    auto strideOf = [](const std::vector<int64_t>& shape) {
        std::vector<int64_t> stride(shape.size(), 1);
        for (int i = static_cast<int>(shape.size()) - 2; i >= 0; --i) {
            stride[static_cast<size_t>(i)] = stride[static_cast<size_t>(i) + 1] * shape[static_cast<size_t>(i) + 1];
        }
        return stride;
    };
    const auto strideA = strideOf(sa);
    const auto strideB = strideOf(sb);
    std::vector<int64_t> coord(out.shape.size(), 0);
    auto offsetOf = [&](const std::vector<int64_t>& shape, const std::vector<int64_t>& stride) {
        int64_t off = 0;
        for (size_t d = 0; d < out.shape.size(); ++d) {
            // 短的形状靠右对齐，前面多出来的维没有对应
            if (d + shape.size() < out.shape.size()) {
                continue;
            }
            const size_t own = d + shape.size() - out.shape.size();
            if (shape[own] != 1) {
                off += coord[d] * stride[own];
            }
        }
        return off;
    };
    for (int64_t i = 0; i < total; ++i) {
        const int64_t va = a->ival.data[static_cast<size_t>(offsetOf(sa, strideA))];
        const int64_t vb = b->ival.data[static_cast<size_t>(offsetOf(sb, strideB))];
        int64_t r = 0;
        if (vb != 0) {
            if (fmod) {
                r = va % vb;
            } else {
                r = ((va % vb) + vb) % vb;
            }
        }
        out.data[static_cast<size_t>(i)] = r;
        for (int d = static_cast<int>(out.shape.size()) - 1; d >= 0; --d) {
            coord[static_cast<size_t>(d)] += 1;
            if (coord[static_cast<size_t>(d)] < out.shape[static_cast<size_t>(d)]) {
                break;
            }
            coord[static_cast<size_t>(d)] = 0;
        }
    }
    return setInt(op.out[0], std::move(out));
}

bool Runner::opGather(const ProgramOp&) {
    return fail("gather op is not implemented");
}

bool Runner::opTopK(const ProgramOp& op) {
    Value* x = find(op.in[0]);
    if (x == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (x->kind == Value::Kind::Int) {
        return fail(fmt::format("value {} is integer, float expected", op.in[0]));
    }
    std::vector<int64_t> s, kData;
    if (!asIntList(op.in[1], s, kData) || kData.empty()) {
        return fail("topk k operand is invalid");
    }
    const int64_t k       = kData[0];
    const int64_t axisRaw = jInt(op.attrs, "axis", -1);
    const bool largest    = jInt(op.attrs, "largest", 1) != 0;
    const bool sorted     = jInt(op.attrs, "sorted", 1) != 0;
    const std::vector<int64_t> inShape = x->shape;
    if (!fetchHost({op.in[0]})) {
        return false;
    }
    Value* host = find(op.in[0]);
    std::vector<float> values;
    std::vector<int64_t> indices;
    if (!host::topK(host->floats, inShape, axisRaw, k, largest, sorted, values, indices)) {
        return fail("topk host op failed");
    }
    std::vector<int64_t> outShape = inShape;
    const int64_t rank = static_cast<int64_t>(outShape.size());
    int64_t axis = axisRaw < 0 ? axisRaw + rank : axisRaw;
    if (axis < 0 || axis >= rank) {
        return fail("topk axis out of range");
    }
    outShape[static_cast<size_t>(axis)] = k;

    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = outShape;
        nv.floats = std::move(values);
        values_[op.out[0]] = std::move(nv);
    }
    if (op.out.size() > 1) {
        IntTensor out;
        out.shape = outShape;
        out.data  = std::move(indices);
        if (!setInt(op.out[1], std::move(out))) {
            return false;
        }
    }
    return true;
}

bool Runner::opGatherNd(const ProgramOp& op) {
    Value* data = find(op.in[0]);
    Value* idx  = nullptr;
    if (data == nullptr) {
        return fail(fmt::format("unknown value {}", op.in[0]));
    }
    if (!asInt(op.in[1], idx)) {
        return false;
    }
    const int64_t batchDims = jInt(op.attrs, "batch_dims", 0);
    std::vector<float> out;
    std::vector<int64_t> outShape;
    if (data->kind == Value::Kind::Int) {
        std::vector<float> dataF(data->ival.data.begin(), data->ival.data.end());
        if (!host::gatherNd(dataF, data->shape, idx->ival.data, idx->ival.shape, batchDims, out, outShape)) {
            return fail("gather_nd host op failed");
        }
        IntTensor res;
        res.shape = outShape;
        res.data.assign(out.size(), 0);
        for (size_t i = 0; i < out.size(); ++i) {
            res.data[i] = static_cast<int64_t>(out[i]);
        }
        return setInt(op.out[0], std::move(res));
    }
    if (!fetchHost({op.in[0]})) {
        return false;
    }
    data = find(op.in[0]);
    if (!host::gatherNd(data->floats, data->shape, idx->ival.data, idx->ival.shape, batchDims, out, outShape)) {
        return fail("gather_nd host op failed");
    }
    Value nv;
    nv.kind   = Value::Kind::HostFloat;
    nv.shape  = outShape;
    nv.floats = std::move(out);
    values_[op.out[0]] = std::move(nv);
    return true;
}

bool Runner::opGridSample(const ProgramOp& op) {
    Value* x = find(op.in[0]);
    Value* grid = find(op.in[1]);
    if (x == nullptr || grid == nullptr) {
        return fail("grid_sample input not found");
    }
    if (x->kind == Value::Kind::Int || grid->kind == Value::Kind::Int) {
        return fail("grid_sample input is integer");
    }
    if (x->shape.size() != 4 || grid->shape.size() != 4) {
        return fail("grid_sample expects 4d input and grid");
    }
    if (grid->shape[3] != 2) {
        return fail("grid_sample grid last dim must be 2");
    }
    const std::string mode = jStr(op.attrs, "mode", "bilinear");
    const std::string padding = jStr(op.attrs, "padding_mode", "zeros");
    if (mode != "bilinear" || padding != "zeros") {
        return fail(fmt::format("grid_sample mode={} padding_mode={} is not supported", mode, padding));
    }
    const bool alignCorners = jInt(op.attrs, "align_corners", 0) != 0;
    const int64_t n  = x->shape[0];
    const int64_t c  = x->shape[1];
    const int64_t h  = x->shape[2];
    const int64_t w  = x->shape[3];
    const int64_t oh = grid->shape[1];
    const int64_t ow = grid->shape[2];
    if (grid->shape[0] != n) {
        return fail("grid_sample batch mismatch");
    }
    if (!fetchHost({op.in[0], op.in[1]})) {
        return false;
    }
    x    = find(op.in[0]);
    grid = find(op.in[1]);
    std::vector<float> out;
    host::gridSample(x->floats, n, c, h, w, grid->floats, oh, ow, alignCorners, out);
    Value nv;
    nv.kind   = Value::Kind::HostFloat;
    nv.shape  = {n, c, oh, ow};
    nv.floats = std::move(out);
    values_[op.out[0]] = std::move(nv);
    return true;
}

/// 表格模型的解码循环：把 ONNX 里的 Loop 整体搬到这里，每一步在主机上算
///
/// 每一步：拿卷积特征做注意力读出，和上一步的类别拼起来过 GRU，
/// 再算结构类别与单元格位置两个头，结果按步号写进三个定长数组；
/// 写出 eos 或步数到上限就停。
bool Runner::opSlanetDecoder(const ProgramOp& op) {
    if (op.out.size() < 9) {
        return fail("slanet_decoder needs 9 outputs");
    }
    if (!fetchHost({op.in[0]})) {
        return false;
    }
    Value* mem = find(op.in[0]);
    if (mem == nullptr || mem->shape.size() != 3 || mem->shape[0] != 1) {
        return fail("slanet_decoder expects a [1, S, C] memory tensor");
    }
    const int64_t depth    = jInt(op.attrs, "depth", 50);
    const int64_t eos      = jInt(op.attrs, "eos", 49);
    const int64_t maxSteps = jInt(op.attrs, "max_steps", 501);
    const int64_t hidden   = jInt(op.attrs, "hidden", 256);
    if (depth <= 0 || maxSteps <= 0 || hidden <= 0) {
        return fail("slanet_decoder has invalid shape attributes");
    }
    const int64_t seq  = mem->shape[1];
    const int64_t chan = mem->shape[2];
    // 后面写输出会往 values_ 里插入，先拷一份输入，不用悬空指针
    const std::vector<float> memory = mem->floats;

    auto weightName = [&](const char* role) -> std::string {
        const auto& wobj = op.attrs["weights"];
        if (!wobj.is_object() || !wobj.contains(role)) {
            return {};
        }
        return std::string{ wobj[role].get_string_view() };
    };
    auto load = [&](const char* role, int64_t rows, int64_t cols) -> const float* {
        const std::string name = weightName(role);
        if (name.empty()) {
            fail(fmt::format("slanet_decoder weights attr misses {}", role));
            return nullptr;
        }
        const std::vector<float>* data = nullptr;
        if (!weightHost(name, data)) {
            return nullptr;
        }
        if (static_cast<int64_t>(data->size()) != rows * cols) {
            fail(fmt::format("slanet_decoder weight {} has {} values, expected {}x{}", name,
                             data->size(), rows, cols));
            return nullptr;
        }
        return data->data();
    };
    const float* attKey    = load("att_key", chan, hidden);
    const float* attQuery  = load("att_query", hidden, hidden);
    const float* attQueryB = load("att_query_b", 1, hidden);
    const float* attScore  = load("att_score", hidden, 1);
    const int64_t gruIn    = chan + depth;
    const int64_t gruCols  = 3 * hidden;
    const float*  gruXW    = load("gru_x_w", gruIn, gruCols);
    const float*  gruXB    = load("gru_x_b", 1, gruCols);
    const float*  gruHW    = load("gru_h_w", hidden, gruCols);
    const float*  gruHB    = load("gru_h_b", 1, gruCols);
    const float*  struW    = load("fc_stru_w", hidden, hidden);
    const float*  struB    = load("fc_stru_b", 1, hidden);
    const float*  clsW     = load("fc_cls_w", hidden, depth);
    const float*  clsB     = load("fc_cls_b", 1, depth);
    const float*  loc1W    = load("fc_loc1_w", hidden, hidden);
    const float*  loc1B    = load("fc_loc1_b", 1, hidden);
    const float*  loc2W    = load("fc_loc2_w", hidden, 8);
    const float*  loc2B    = load("fc_loc2_b", 1, 8);
    if (attKey == nullptr || attQuery == nullptr || attQueryB == nullptr || attScore == nullptr
        || gruXW == nullptr || gruXB == nullptr || gruHW == nullptr || gruHB == nullptr
        || struW == nullptr || struB == nullptr || clsW == nullptr || clsB == nullptr
        || loc1W == nullptr || loc1B == nullptr || loc2W == nullptr || loc2B == nullptr) {
        return false;
    }

    // 特征到键的投影权重与步号无关，放在循环外面算一次
    std::vector<float> attPre(static_cast<size_t>(seq * hidden), 0.0f);
    for (int64_t s = 0; s < seq; ++s) {
        const float* src = memory.data() + s * chan;
        float*       dst = attPre.data() + s * hidden;
        for (int64_t c = 0; c < chan; ++c) {
            const float  v   = src[c];
            const float* row = attKey + c * hidden;
            for (int64_t j = 0; j < hidden; ++j) {
                dst[j] += v * row[j];
            }
        }
    }

    std::vector<int64_t> tokens(static_cast<size_t>(maxSteps), 0);
    std::vector<float>   boxes(static_cast<size_t>(maxSteps) * 8, 0.0f);
    std::vector<float>   logits(static_cast<size_t>(maxSteps * depth), 0.0f);
    std::vector<float>   h(static_cast<size_t>(hidden), 0.0f);
    std::vector<float>   qProj(static_cast<size_t>(hidden));
    std::vector<float>   score(static_cast<size_t>(seq));
    std::vector<float>   ctx(static_cast<size_t>(chan));
    std::vector<float>   gruInput(static_cast<size_t>(gruIn));
    std::vector<float>   gates(static_cast<size_t>(gruCols));
    std::vector<float>   gatesH(static_cast<size_t>(gruCols));
    std::vector<float>   newH(static_cast<size_t>(hidden));
    std::vector<float>   stru(static_cast<size_t>(hidden));
    std::vector<float>   cls(static_cast<size_t>(depth));
    std::vector<float>   loc1(static_cast<size_t>(hidden));
    std::vector<float>   box(static_cast<size_t>(8));
    auto sigmoid = [](float v) { return 1.0f / (1.0f + std::exp(-v)); };

    int64_t step    = 0;
    int64_t prev    = 0;
    bool    stopped = false;
    bool    cond    = true;
    while (cond) {
        // 注意力的查询分量：隐藏状态经查询投影权重得到
        for (int64_t j = 0; j < hidden; ++j) {
            float sum = attQueryB[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sum += h[static_cast<size_t>(k)] * attQuery[k * hidden + j];
            }
            qProj[static_cast<size_t>(j)] = sum;
        }
        // 每个位置的打分做 softmax
        float best = -std::numeric_limits<float>::infinity();
        for (int64_t s = 0; s < seq; ++s) {
            const float* pre = attPre.data() + s * hidden;
            float        dot = 0.0f;
            for (int64_t j = 0; j < hidden; ++j) {
                dot += std::tanh(pre[j] + qProj[static_cast<size_t>(j)]) * attScore[j];
            }
            score[static_cast<size_t>(s)] = dot;
            best                          = std::max(best, dot);
        }
        float total = 0.0f;
        for (int64_t s = 0; s < seq; ++s) {
            const float w                 = std::exp(score[static_cast<size_t>(s)] - best);
            score[static_cast<size_t>(s)] = w;
            total += w;
        }
        std::fill(ctx.begin(), ctx.end(), 0.0f);
        for (int64_t s = 0; s < seq; ++s) {
            const float  p   = total > 0.0f ? score[static_cast<size_t>(s)] / total : 0.0f;
            const float* src = memory.data() + s * chan;
            for (int64_t c = 0; c < chan; ++c) {
                ctx[static_cast<size_t>(c)] += p * src[c];
            }
        }
        // GRU 输入：注意力读出的向量，后面接上一步类别的 one-hot
        for (int64_t c = 0; c < chan; ++c) {
            gruInput[static_cast<size_t>(c)] = ctx[static_cast<size_t>(c)];
        }
        for (int64_t d = 0; d < depth; ++d) {
            gruInput[static_cast<size_t>(chan + d)] = d == prev ? 1.0f : 0.0f;
        }
        for (int64_t j = 0; j < gruCols; ++j) {
            float sum = gruXB[j];
            for (int64_t k = 0; k < gruIn; ++k) {
                sum += gruInput[static_cast<size_t>(k)] * gruXW[k * gruCols + j];
            }
            gates[static_cast<size_t>(j)] = sum;
            float sumH = gruHB[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sumH += h[static_cast<size_t>(k)] * gruHW[k * gruCols + j];
            }
            gatesH[static_cast<size_t>(j)] = sumH;
        }
        for (int64_t j = 0; j < hidden; ++j) {
            const float r = sigmoid(gates[static_cast<size_t>(j)] + gatesH[static_cast<size_t>(j)]);
            const float u
                = sigmoid(gates[static_cast<size_t>(hidden + j)] + gatesH[static_cast<size_t>(hidden + j)]);
            const float cand = std::tanh(gates[static_cast<size_t>(2 * hidden + j)]
                                         + r * gatesH[static_cast<size_t>(2 * hidden + j)]);
            newH[static_cast<size_t>(j)] = (h[static_cast<size_t>(j)] - cand) * u + cand;
        }
        h.swap(newH);
        // 结构类别头
        for (int64_t j = 0; j < hidden; ++j) {
            float sum = struB[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sum += h[static_cast<size_t>(k)] * struW[k * hidden + j];
            }
            stru[static_cast<size_t>(j)] = sum;
        }
        int64_t token = 0;
        float   top   = 0.0f;
        for (int64_t j = 0; j < depth; ++j) {
            float sum = clsB[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sum += stru[static_cast<size_t>(k)] * clsW[k * depth + j];
            }
            cls[static_cast<size_t>(j)] = sum;
            if (j == 0 || sum > top) {
                top   = sum;
                token = j;
            }
        }
        // 单元格位置头
        for (int64_t j = 0; j < hidden; ++j) {
            float sum = loc1B[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sum += h[static_cast<size_t>(k)] * loc1W[k * hidden + j];
            }
            loc1[static_cast<size_t>(j)] = sum;
        }
        for (int64_t j = 0; j < 8; ++j) {
            float sum = loc2B[j];
            for (int64_t k = 0; k < hidden; ++k) {
                sum += loc1[static_cast<size_t>(k)] * loc2W[k * 8 + j];
            }
            box[static_cast<size_t>(j)] = sigmoid(sum);
        }
        // 按步号写进三个定长数组
        if (step < maxSteps) {
            tokens[static_cast<size_t>(step)] = token;
            std::copy_n(box.begin(), 8, boxes.begin() + static_cast<long>(step * 8));
            std::copy_n(cls.begin(), static_cast<size_t>(depth),
                        logits.begin() + static_cast<long>(step * depth));
        }
        if (token == eos) {
            stopped = true;
        }
        prev = token;
        ++step;
        cond = step < maxSteps && !stopped;
    }

    // 输出顺序按 ONNX Loop：停机标志、隐藏状态、步数、单元格位置序列、上一步类别、
    // 类别序列、结构得分序列、上一步位置、上一步得分
    {
        IntTensor flag;
        flag.data = {stopped ? 1 : 0};
        if (!setInt(op.out[0], std::move(flag))) {
            return false;
        }
    }
    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = {1, hidden};
        nv.floats = h;
        values_[op.out[1]] = std::move(nv);
    }
    {
        IntTensor steps;
        steps.data = {step};
        if (!setInt(op.out[2], std::move(steps))) {
            return false;
        }
    }
    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = {1, maxSteps, 8};
        nv.floats = boxes;
        values_[op.out[3]] = std::move(nv);
    }
    {
        IntTensor last;
        last.shape = {1};
        last.data  = {prev};
        if (!setInt(op.out[4], std::move(last))) {
            return false;
        }
    }
    {
        IntTensor all;
        all.shape = {1, maxSteps};
        all.data  = tokens;
        if (!setInt(op.out[5], std::move(all))) {
            return false;
        }
    }
    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = {1, maxSteps, depth};
        nv.floats = logits;
        values_[op.out[6]] = std::move(nv);
    }
    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = {1, 8};
        nv.floats = box;
        values_[op.out[7]] = std::move(nv);
    }
    {
        Value nv;
        nv.kind   = Value::Kind::HostFloat;
        nv.shape  = {1, depth};
        nv.floats = cls;
        values_[op.out[8]] = std::move(nv);
    }
    return true;
}

bool Runner::execOp(const ProgramOp& op) {
    const std::string& name = op.op;
    if (name == "slanet_decoder") {
        return opSlanetDecoder(op);
    }
    if (name == "conv") {
        return opConv(op, false);
    }
    if (name == "bn") return opBn(op);
    if (name == "conv_transpose") {
        return opConv(op, true);
    }
    if (name == "matmul") {
        return opMatmul(op);
    }
    if (name == "add") {
        return opBinary(op, kBinAdd);
    }
    if (name == "sub") return opBinary(op, kBinSub);
    if (name == "mul") return opBinary(op, kBinMul);
    if (name == "div") return opBinary(op, kBinDiv);
    if (name == "max") return opBinary(op, kBinMax);
    if (name == "min") return opBinary(op, kBinMin);
    if (name == "relu") return opUnary(op, kUnRelu);
    if (name == "sigmoid") return opUnary(op, kUnSigmoid);
    if (name == "tanh") return opUnary(op, kUnTanh);
    if (name == "exp") return opUnary(op, kUnExp);
    if (name == "sqrt") return opUnary(op, kUnSqrt);
    if (name == "log") return opUnary(op, kUnLog);
    if (name == "abs") return opUnary(op, kUnAbs);
    if (name == "neg") return opUnary(op, kUnNeg);
    if (name == "floor") return opUnary(op, kUnFloor);
    if (name == "sqr") return opUnary(op, kUnSqr);
    if (name == "gelu") return opUnary(op, kUnGelu);
    if (name == "hard_swish") return opUnary(op, kUnHardSwish);
    if (name == "silu") return opUnary(op, kUnSilu);
    if (name == "hard_sigmoid") return opHardSigmoid(op);
    if (name == "prelu") return opPrelu(op);
    if (name == "clip") return opClip(op);
    if (name == "softmax") return opSoftmax(op);
    if (name == "reduce_mean") return opReduce(op, 1);
    if (name == "reduce_sum") return opReduce(op, 0);
    if (name == "reduce_max") return opReduce(op, 2);
    if (name == "max_pool") return opPool(op, true);
    if (name == "avg_pool") return opPool(op, false);
    if (name == "resize") return opResize(op);
    if (name == "concat") return opConcat(op);
    if (name == "reshape") return opReshape(op);
    if (name == "transpose") return opTranspose(op);
    if (name == "squeeze") return opSqueeze(op, false);
    if (name == "unsqueeze") return opSqueeze(op, true);
    if (name == "slice") return opSlice(op);
    if (name == "pad") return opPad(op);
    if (name == "expand") return opExpand(op);
    if (name == "tile") return opTile(op);
    if (name == "split") return opSplit(op);
    if (name == "cast") return opCast(op);
    if (name == "where") return opWhere(op);
    if (name == "shape") return opShape(op);
    if (name == "range") return opRange(op);
    if (name == "mod") return opMod(op);
    if (name == "gather") return opGather(op);
    if (name == "topk") return opTopK(op);
    if (name == "gather_nd") return opGatherNd(op);
    if (name == "grid_sample") return opGridSample(op);
    return fail(fmt::format("unsupported op {}", name));
}

bool Runner::run(const std::vector<GraphInput>& inputs, std::vector<GraphOutput>& outputs,
                 std::string& error) {
    const Program& prog = m_.program;
    // 要取回主机的张量：程序输出
    std::vector<std::string> outNames = prog.outputs;
    // 元数据区：张量对象与图对象的开销都在这里
    const size_t ops = prog.ops.size();
    const size_t arenaSize = 2 * 1024 * 1024 + ops * 4096;
    arena_.assign(arenaSize, 0);
    ggml_init_params params{arenaSize, arena_.data(), /*no_alloc=*/true};
    ctx_ = ggml_init(params);
    if (ctx_ == nullptr) {
        error = "cannot create ggml context";
        return false;
    }
    const size_t maxNodes = ops * 3 + 256;
    graph_ = ggml_new_graph_custom(ctx_, maxNodes, false);

    // 整型常量与权重先放进来
    for (const auto& kv : prog.iconsts) {
        Value v;
        v.kind  = Value::Kind::Int;
        v.shape = kv.second.shape;
        v.ival  = kv.second;
        values_[kv.first] = std::move(v);
    }
    for (const auto& kv : m_.weights) {
        Value v;
        v.kind   = Value::Kind::Float;
        v.t      = kv.second;
        v.weight = true;
        // 逻辑形状用转换时记下的 ONNX 形状；没有记录就按 ne 反转成 4 维
        const auto it = prog.weightShapes.find(kv.first);
        if (it != prog.weightShapes.end()) {
            v.shape = it->second;
        } else {
            v.shape = {kv.second->ne[3], kv.second->ne[2], kv.second->ne[1], kv.second->ne[0]};
        }
        values_[kv.first] = std::move(v);
    }
    // 输入
    for (const auto& decl : prog.inputs) {
        const GraphInput* found = nullptr;
        for (const auto& item : inputs) {
            if (item.name == decl.name) {
                found = &item;
                break;
            }
        }
        if (found == nullptr) {
            error = fmt::format("missing input {}", decl.name);
            return false;
        }
        Value v;
        v.shape = found->shape;
        if (decl.isFloat) {
            v.kind   = Value::Kind::HostFloat;
            v.floats = found->floats;
        } else {
            v.kind  = Value::Kind::Int;
            v.ival.shape = found->shape;
            v.ival.data  = found->ints;
        }
        values_[decl.name] = std::move(v);
    }
    // 每个值最后一次被用到的地方
    for (size_t i = 0; i < ops; ++i) {
        for (const auto& in : prog.ops[i].in) {
            lastUse_[in] = static_cast<int>(i);
        }
    }
    for (const auto& out : outNames) {
        auto it = lastUse_.find(out);
        if (it == lastUse_.end() || it->second < static_cast<int>(ops)) {
            lastUse_[out] = static_cast<int>(ops);
        }
    }

    for (opIndex_ = 0; opIndex_ < ops; ++opIndex_) {
        const ProgramOp& op = prog.ops[opIndex_];
        if (!execOp(op)) {
            error = fmt::format("op {} ({}): {}", opIndex_, op.op, error_);
            return false;
        }
    }

    // 取输出
    std::vector<std::string> wantFloat;
    for (const auto& outName : outNames) {
        Value* v = find(outName);
        if (v != nullptr && v->kind == Value::Kind::Float) {
            wantFloat.push_back(outName);
        }
    }
    if (!wantFloat.empty()) {
        // 程序末尾：把要输出的浮点值拷回主机
        for (const auto& name : wantFloat) {
            Value* v = find(name);
            Fetch f;
            f.name = name;
            f.t    = v->t;
            f.data.assign(static_cast<size_t>(numel(v->shape)), 0.0f);
            pendingFetch_.push_back(std::move(f));
        }
        if (!flushSegment()) {
            error = error_;
            return false;
        }
        for (auto& f : pendingFetch_) {
            Value* v  = find(f.name);
            v->kind   = Value::Kind::HostFloat;
            v->t      = nullptr;
            v->floats = std::move(f.data);
        }
        pendingFetch_.clear();
    }
    outputs.clear();
    for (const auto& outName : outNames) {
        Value* v = find(outName);
        if (v == nullptr) {
            error = fmt::format("output {} not found", outName);
            return false;
        }
        GraphOutput out;
        out.name  = outName;
        out.shape = v->shape;
        if (v->kind == Value::Kind::Int) {
            out.isFloat = false;
            out.ints    = v->ival.data;
        } else if (v->kind == Value::Kind::HostFloat) {
            out.isFloat = true;
            out.floats  = v->floats;
        } else {
            error = fmt::format("output {} was not materialized", outName);
            return false;
        }
        outputs.push_back(std::move(out));
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// GraphModel
// ---------------------------------------------------------------------------

GraphModel::GraphModel() : impl_(std::make_unique<Impl>()) {}
GraphModel::~GraphModel() = default;

bool GraphModel::loaded() const noexcept {
    return impl_->loaded;
}

const std::string& GraphModel::deviceName() const noexcept {
    return impl_->usedDevice;
}

const Program& GraphModel::program() const noexcept {
    return impl_->program;
}

const std::vector<std::string>& GraphModel::dict() const noexcept {
    return impl_->dict;
}

const std::vector<std::string>& GraphModel::labels() const noexcept {
    return impl_->labels;
}

const std::vector<std::string>& GraphModel::tableDict() const noexcept {
    return impl_->tableDict;
}

const std::string& GraphModel::arch() const noexcept {
    return impl_->arch;
}

void GraphModel::unload() {
    impl_->unload();
}

bool GraphModel::load(const std::string& path, const std::string& deviceName, int threads,
                      std::string& error) {
    impl_->unload();
    Impl& m = *impl_;

    // ---- 读 GGUF 元数据与张量描述 ----
    gguf_init_params gparams{};
    gparams.no_alloc = true;
    gparams.ctx      = &m.wctx;
    gguf_context* gctx = gguf_init_from_file(path.c_str(), gparams);
    if (gctx == nullptr) {
        error = fmt::format("cannot read gguf file {}", path);
        return false;
    }
    m.wctx_gguf = gctx;

    if (!readMetaString(gctx, "agentxx.paddle_ocr.arch", m.arch, true, error)) {
        m.unload();
        return false;
    }
    std::string programJson;
    if (!readMetaString(gctx, "agentxx.paddle_ocr.program", programJson, true, error)) {
        m.unload();
        return false;
    }
    if (!readMetaStrings(gctx, "agentxx.paddle_ocr.chars", m.dict, error)
        || !readMetaStrings(gctx, "agentxx.paddle_ocr.labels", m.labels, error)
        || !readMetaStrings(gctx, "agentxx.paddle_ocr.table.dict", m.tableDict, error)) {
        m.unload();
        return false;
    }
    if (!m.program.parse(programJson, error)) {
        m.unload();
        return false;
    }

    // ---- 设备与后端 ----
    std::string usedName;
    ggml_backend_dev_t dev = pickDevice(deviceName, usedName);
    if (dev == nullptr) {
        m.unload();
        error = fmt::format("no ggml device matches '{}'", deviceName);
        return false;
    }
    m.usedDevice = usedName;
    m.cpu = ggml_backend_dev_init(ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU), nullptr);
    if (m.cpu == nullptr) {
        m.unload();
        error = "cannot create ggml cpu backend";
        return false;
    }
    if (ggml_backend_dev_type(dev) != GGML_BACKEND_DEVICE_TYPE_CPU) {
        m.primary = ggml_backend_dev_init(dev, nullptr);
        if (m.primary == nullptr) {
            // GPU 建不起来就退回 CPU
            m.primary = m.cpu;
            m.usedDevice = ggml_backend_dev_name(ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU));
        }
    } else {
        m.primary = m.cpu;
    }
    if (threads > 0 && m.cpu != nullptr) {
        ggml_backend_cpu_set_n_threads(m.cpu, threads);
    }
    if (m.primary == m.cpu) {
        // CPU 作为主后端时也按线程数设置
        if (threads > 0) {
            ggml_backend_cpu_set_n_threads(m.primary, threads);
        }
    }

    // ---- 权重放到主后端的缓冲区 ----
    ggml_backend_buffer_type_t buft = ggml_backend_get_default_buffer_type(m.primary);
    m.wbuf = ggml_backend_alloc_ctx_tensors_from_buft(m.wctx, buft);
    if (m.wbuf == nullptr) {
        m.unload();
        error = "cannot allocate the weight buffer";
        return false;
    }
    ggml_backend_buffer_set_usage(m.wbuf, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);

    // 逐个张量从文件读入
    {
        const int64_t tensorCount = gguf_get_n_tensors(gctx);
        const size_t  dataOffset  = gguf_get_data_offset(gctx);
        FILE* file = std::fopen(path.c_str(), "rb");
        if (file == nullptr) {
            m.unload();
            error = fmt::format("cannot open {}", path);
            return false;
        }
        std::vector<uint8_t> buffer;
        for (int64_t i = 0; i < tensorCount; ++i) {
            const char* name = gguf_get_tensor_name(gctx, i);
            ggml_tensor* t = ggml_get_tensor(m.wctx, name);
            if (t == nullptr) {
                continue;
            }
            const size_t offset = dataOffset + gguf_get_tensor_offset(gctx, i);
            const size_t bytes  = ggml_nbytes(t);
            buffer.resize(bytes);
            if (std::fseek(file, static_cast<long>(offset), SEEK_SET) != 0
                || std::fread(buffer.data(), 1, bytes, file) != bytes) {
                std::fclose(file);
                m.unload();
                error = fmt::format("cannot read tensor {} from {}", name, path);
                return false;
            }
            ggml_backend_tensor_set(t, buffer.data(), 0, bytes);
            m.weights.emplace(name, t);
        }
        std::fclose(file);
    }

    // ---- 调度器 ----
    std::vector<ggml_backend_t> backends;
    if (m.primary != m.cpu) {
        backends.push_back(m.primary);
    }
    backends.push_back(m.cpu);
    std::vector<ggml_backend_buffer_type_t> bufts;
    for (auto b : backends) {
        bufts.push_back(ggml_backend_get_default_buffer_type(b));
    }
    m.maxNodes = m.program.ops.size() * 3 + 256;
    m.sched = ggml_backend_sched_new(backends.data(), bufts.data(), static_cast<int>(backends.size()),
                                     m.maxNodes, /*parallel=*/false, /*op_offload=*/false);
    if (m.sched == nullptr) {
        m.unload();
        error = "cannot create the ggml scheduler";
        return false;
    }
    m.loaded = true;
    return true;
}

bool GraphModel::run(const std::vector<GraphInput>& inputs, std::vector<GraphOutput>& outputs,
                     std::string& error) {
    if (!impl_->loaded) {
        error = "model is not loaded";
        return false;
    }
    Runner runner(*impl_);
    return runner.run(inputs, outputs, error);
}

std::vector<std::string> listDevices() {
    std::vector<std::string> out;
    const size_t count = ggml_backend_dev_count();
    for (size_t i = 0; i < count; ++i) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        if (dev == nullptr) {
            continue;
        }
        out.emplace_back(ggml_backend_dev_name(dev));
    }
    return out;
}

} // namespace agentxx_ggml::ocr
