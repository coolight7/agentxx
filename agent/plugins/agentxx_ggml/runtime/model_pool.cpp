#include "model_pool.h"

#include "ggml_env.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace agentxx_ggml {

namespace {

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string formatBytes(int64_t bytes) {
    if (bytes <= 0) {
        return "0MB";
    }
    char buffer[64];
    std::snprintf(
        buffer,
        sizeof(buffer),
        "%.1fMB",
        static_cast<double>(bytes) / (1024.0 * 1024.0)
    );
    return buffer;
}

} // namespace

ModelPool::ModelPool(TavConfig config, EngineSet engines, std::string baseDir)
    : config_(std::move(config)), engines_(std::move(engines)), baseDir_(std::move(baseDir)) {
    // 启动时按配置与当前可用内存算一次预算；运行中不再变化，避免同一个会话里
    // 预算忽大忽小导致模型反复换入换出。
    const int64_t available = GgmlEnv::hostAvailableBytes();
    const int64_t total     = GgmlEnv::hostTotalBytes();
    int64_t       budget    = config_.memory.ramBudgetBytes;
    if (budget <= 0) {
        const int64_t base = available > 0 ? available : total / 2;
        budget = static_cast<int64_t>(static_cast<double>(base) * config_.memory.ramBudgetRatio);
    }
    if (config_.memory.reserveBytes > 0 && budget > config_.memory.reserveBytes) {
        budget -= config_.memory.reserveBytes;
    }
    budgetBytes_ = std::max<int64_t>(budget, 0);

    for (const auto& model : config_.models) {
        auto entry           = std::make_unique<Entry>();
        entry->spec          = model;
        entries_.push_back(std::move(entry));
    }
    // 估算放到所有条目就位之后算：模型可能引用列表里另一个模型的文件
    for (auto& entry : entries_) {
        entry->estimatedBytes = estimateEntryBytesLocked(entry->spec);
    }
}

ModelPool::~ModelPool() {
    unloadAll();
}

ModelPool::Entry* ModelPool::findEntryLocked(std::string_view name) {
    for (auto& entry : entries_) {
        if (entry->spec.name == name) {
            return entry.get();
        }
    }
    return nullptr;
}

const ModelPool::Entry* ModelPool::findEntryLocked(std::string_view name) const {
    for (const auto& entry : entries_) {
        if (entry->spec.name == name) {
            return entry.get();
        }
    }
    return nullptr;
}

std::unique_ptr<ResidentModel> ModelPool::loadEntry(
    const ModelSpec& resolved,
    int64_t          estimatedBytes,
    std::string&     error
) {
    const ModelSpec& spec = resolved;

    auto model      = std::make_unique<ResidentModel>();
    model->loadedAtMs = nowMs();
    model->lastUsedMs = model->loadedAtMs;

    switch (spec.engine) {
        case EngineKind::LlamaCpp:
            if (!engines_.loadLlm) {
                error = "llama engine is not available";
                return nullptr;
            }
            model->llm = engines_.loadLlm(resolved, error);
            if (!model->llm) {
                return nullptr;
            }
            break;
        case EngineKind::StableDiffusionCpp:
            if (spec.kind == ModelKind::Video) {
                if (!engines_.loadVideo) {
                    error = "stable-diffusion video engine is not available";
                    return nullptr;
                }
                model->video = engines_.loadVideo(resolved, error);
                if (!model->video) {
                    return nullptr;
                }
                break;
            }
            if (!engines_.loadImage) {
                error = "stable-diffusion engine is not available";
                return nullptr;
            }
            model->image = engines_.loadImage(resolved, error);
            if (!model->image) {
                return nullptr;
            }
            break;
        case EngineKind::AudioCpp:
            if (!engines_.loadAudio) {
                error = "audio engine is not available";
                return nullptr;
            }
            model->audio = engines_.loadAudio(resolved, error);
            if (!model->audio) {
                return nullptr;
            }
            break;
        case EngineKind::PaddleOcr:
            if (!engines_.loadOcr) {
                error = "paddle-ocr engine is not available";
                return nullptr;
            }
            model->ocr = engines_.loadOcr(resolved, error);
            if (!model->ocr) {
                return nullptr;
            }
            break;
        default:
            error = "unknown engine for model '" + spec.name + "'";
            return nullptr;
    }
    model->bytes = estimatedBytes > 0 ? estimatedBytes : 0;
    return model;
}

int64_t ModelPool::estimateEntryBytesLocked(const ModelSpec& spec) const {
    int64_t total = estimateModelBytes(spec, baseDir_);
    if (spec.engine != EngineKind::StableDiffusionCpp) {
        return total;
    }
    // 图片 / 视频模型的文本编码器可以引用列表里另一个模型条目：sd.cpp 用自己的
    // 加载器再读一遍那个文件，所以把它也计入占用
    for (const auto& entry : entries_) {
        const bool referenced = (!spec.llmModel.empty() && entry->spec.name == spec.llmModel) ||
                                (!spec.llmVisionModel.empty() && entry->spec.name == spec.llmVisionModel);
        if (!referenced) {
            continue;
        }
        ModelSpec ref = entry->spec;
        ref.path      = resolveModelPath(ref, baseDir_);
        total += estimateModelBytes(ref);
    }
    return total;
}

bool ModelPool::resolveReferencesLocked(
    const Entry& entry,
    ModelSpec&   resolved,
    std::string& error
) const {
    const ModelSpec& spec = entry.spec;
    if (spec.engine != EngineKind::StableDiffusionCpp) {
        return true;
    }
    const auto apply = [&](const std::string& refName,
                           const char*        optionKey,
                           const char*        argName) -> bool {
        if (refName.empty()) {
            return true;
        }
        // args 里显式写了路径时以它为准，引用不再生效
        const utilxx_base::Json& options = resolved.options;
        if (options.is_object() && options.contains(optionKey) &&
            options[optionKey].is_string() && !options[optionKey].get_string_view().empty()) {
            return true;
        }
        const ModelSpec* referenced = nullptr;
        for (const auto& other : entries_) {
            if (other->spec.name == refName) {
                referenced = &other->spec;
                break;
            }
        }
        if (referenced == nullptr) {
            error = "model '" + spec.name + "' uses " + argName + " '" + refName
                    + "', which is not a configured model name";
            return false;
        }
        if (!resolved.options.is_object()) {
            resolved.options = utilxx_base::Json::object();
        }
        resolved.options[std::string{optionKey}] = resolveModelPath(*referenced, baseDir_);
        return true;
    };
    return apply(spec.llmModel, "llm_path", "llm-model") &&
           apply(spec.llmVisionModel, "llm_vision_path", "llm-vision-model");
}

bool ModelPool::ensureCapacityLocked(int64_t needBytes, std::string_view name, std::string& error) {
    if (needBytes <= 0) {
        return true;
    }
    const bool overBudget = budgetBytes_ > 0 && residentBytes_ + needBytes > budgetBytes_;
    if (overBudget && !config_.memory.allowOverBudget) {
        // 先按策略换出空闲模型，再看是否仍然放不下
        while (budgetBytes_ > 0 && residentBytes_ + needBytes > budgetBytes_) {
            Entry* victim = pickVictimLocked();
            if (victim == nullptr) {
                break;
            }
            unloadLocked(*victim);
        }
        if (residentBytes_ + needBytes > budgetBytes_) {
            error = "not enough memory budget for model '" + std::string{name} + "': needs "
                    + formatBytes(needBytes) + ", budget " + formatBytes(budgetBytes_)
                    + ", resident " + formatBytes(residentBytes_)
                    + "; set memory.allow_over_budget to load anyway";
            return false;
        }
    }

    // 物理内存检查：预算只是准入控制，真正加载前再看一眼系统剩余内存，
    // 不够就先换出空闲模型，仍不够则拒绝，避免整机开始换页。
    const int64_t reserve = config_.memory.reserveBytes;
    const int64_t available = GgmlEnv::hostAvailableBytes();
    if (available > 0 && reserve > 0 && available < needBytes + reserve) {
        while (true) {
            const int64_t nowAvailable = GgmlEnv::hostAvailableBytes();
            if (nowAvailable <= 0 || nowAvailable >= needBytes + reserve) {
                break;
            }
            Entry* victim = pickVictimLocked();
            if (victim == nullptr) {
                break;
            }
            unloadLocked(*victim);
        }
        const int64_t finalAvailable = GgmlEnv::hostAvailableBytes();
        if (finalAvailable > 0 && finalAvailable < needBytes + reserve) {
            error = "not enough free memory for model '" + std::string{name} + "': needs "
                    + formatBytes(needBytes) + ", available " + formatBytes(finalAvailable)
                    + ", reserve " + formatBytes(reserve)
                    + "; close other programs or lower memory.reserve_mb";
            return false;
        }
    }
    return true;
}

ModelPool::Entry* ModelPool::pickVictimLocked() {
    if (config_.memory.policy == "none") {
        return nullptr;
    }
    Entry*  victim = nullptr;
    int64_t best   = 0;
    for (auto& entry : entries_) {
        if (!entry->resident || entry->resident->refs > 0 || entry->spec.keepResident) {
            continue;
        }
        const int64_t key = config_.memory.policy == "fifo" ? entry->resident->loadedAtMs
                                                            : entry->resident->lastUsedMs;
        if (victim == nullptr || key < best) {
            victim = entry.get();
            best   = key;
        }
    }
    return victim;
}

void ModelPool::unloadLocked(Entry& entry) {
    if (!entry.resident) {
        return;
    }
    residentBytes_ -= entry.resident->bytes;
    if (residentBytes_ < 0) {
        residentBytes_ = 0;
    }
    entry.resident.reset();
}

void ModelPool::addModels(const std::vector<ModelSpec>& models) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& model : models) {
        Entry* existing = findEntryLocked(model.name);
        if (existing == nullptr) {
            auto entry  = std::make_unique<Entry>();
            entry->spec = model;
            entries_.push_back(std::move(entry));
            continue;
        }
        if (existing->resident || existing->loading) {
            // 已加载 / 加载中: 不改声明，避免把正在跑的任务破坏
            continue;
        }
        existing->spec = model;
        existing->generation++;
        existing->error.clear();
    }
    // 引用关系可能因为这次追加而成立，重算所有条目的估算
    for (auto& entry : entries_) {
        entry->estimatedBytes = estimateEntryBytesLocked(entry->spec);
    }
}

bool ModelPool::replaceModelSpec(const ModelSpec& model) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry*                      entry = findEntryLocked(model.name);
    if (entry == nullptr) {
        auto created  = std::make_unique<Entry>();
        created->spec = model;
        entries_.push_back(std::move(created));
        for (auto& item : entries_) {
            item->estimatedBytes = estimateEntryBytesLocked(item->spec);
        }
        return false;
    }
    entry->spec = model;
    entry->generation++;
    entry->error.clear();
    // 引用关系可能因这次声明变化而成立，重算所有条目的估算
    for (auto& item : entries_) {
        item->estimatedBytes = estimateEntryBytesLocked(item->spec);
    }
    if (entry->resident && entry->resident->refs == 0 && !entry->loading) {
        unloadLocked(*entry);
        return true;
    }
    return false;
}

ResidentModel* ModelPool::acquire(std::string_view name, std::string& error) {
    std::unique_lock<std::mutex> lock(mutex_);
    Entry*                      entry = findEntryLocked(name);
    if (entry == nullptr) {
        error = "unknown model '" + std::string{name} + "'";
        return nullptr;
    }
    for (;;) {
        if (entry->resident) {
            entry->resident->refs++;
            entry->resident->lastUsedMs = nowMs();
            return entry->resident.get();
        }
        if (entry->loading) {
            // 另一个调用正在加载同一模型: 等它结束再重查
            loadCv_.wait(lock);
            continue;
        }
        if (!ensureCapacityLocked(entry->estimatedBytes, name, error)) {
            return nullptr;
        }

        // 把模型里的引用（llm-model / llm-vision-model）解成模型文件路径，
        // 这一步要查其它条目，所以就在持锁时做
        ModelSpec resolved = entry->spec;
        resolved.path      = resolveModelPath(entry->spec, baseDir_);
        if (resolved.engine == EngineKind::PaddleOcr) {
            resolveOcrStagePaths(resolved.ocr, baseDir_);
        }
        if (!resolveReferencesLocked(*entry, resolved, error)) {
            entry->error = error;
            return nullptr;
        }
        // 加载期间可能有人换声明: 记下代号与占用估算，完成后对比
        const uint64_t generation = entry->generation;
        const int64_t  estimate   = entry->estimatedBytes;

        // 加载可能持续几十秒：先放开锁，状态工具在加载期间仍能看到 "loading"。
        entry->loading = true;
        entry->error.clear();
        lock.unlock();

        std::string loadError;
        auto        model = loadEntry(resolved, estimate, loadError);

        lock.lock();
        entry->loading = false;
        loadCv_.notify_all();
        if (entry->generation != generation) {
            // 加载期间声明变了: 丢掉这份结果，按新声明重试
            continue;
        }
        if (!model) {
            entry->error = loadError;
            error        = loadError;
            return nullptr;
        }
        residentBytes_ += model->bytes;
        model->refs     = 1;
        ResidentModel* result = model.get();
        entry->resident       = std::move(model);
        return result;
    }
}

void ModelPool::release(ResidentModel* model) {
    if (model == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (model->refs > 0) {
        model->refs--;
    }
    model->lastUsedMs = nowMs();
}

bool ModelPool::releaseIdle(int64_t now) {
    std::lock_guard<std::mutex> lock(mutex_);
    bool                        unloaded = false;
    for (auto& entry : entries_) {
        if (!entry->resident || entry->resident->refs > 0 || entry->spec.keepResident) {
            continue;
        }
        int64_t idleMs = entry->spec.idleReleaseMs;
        if (idleMs < 0) {
            idleMs = config_.memory.idleReleaseMs;
        }
        if (idleMs > 0 && now - entry->resident->lastUsedMs >= idleMs) {
            unloadLocked(*entry);
            unloaded = true;
        }
    }
    return unloaded;
}

void ModelPool::unloadAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& entry : entries_) {
        unloadLocked(*entry);
    }
    residentBytes_ = 0;
}

bool ModelPool::unloadIfIdle(std::string_view name) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry*                      entry = findEntryLocked(name);
    if (entry == nullptr || !entry->resident) {
        // 没加载，或者正在加载（loading 期间 resident 是空的）：
        // 下次加载会读当前声明，这里什么都不用做
        return false;
    }
    if (entry->resident->refs > 0) {
        // 有任务正拿着它：不在这儿强拆，等它释放后由空闲释放或下次换出处理
        return false;
    }
    unloadLocked(*entry);
    return true;
}

std::string ModelPool::statusJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    utilxx_base::Json           root = utilxx_base::Json::object();
    root["budget_mb"]              = static_cast<double>(budgetBytes_) / (1024.0 * 1024.0);
    root["resident_mb"]            = static_cast<double>(residentBytes_) / (1024.0 * 1024.0);
    root["host_available_mb"] =
        static_cast<double>(GgmlEnv::hostAvailableBytes()) / (1024.0 * 1024.0);
    root["host_total_mb"] = static_cast<double>(GgmlEnv::hostTotalBytes()) / (1024.0 * 1024.0);
    root["process_rss_mb"] =
        static_cast<double>(GgmlEnv::processResidentBytes()) / (1024.0 * 1024.0);
    root["policy"] = config_.memory.policy;

    utilxx_base::Json models = utilxx_base::Json::array();
    for (const auto& entry : entries_) {
        utilxx_base::Json item = utilxx_base::Json::object();
        item["name"]    = entry->spec.name;
        item["engine"]  = std::string{engineName(entry->spec.engine)};
        item["kind"]    = std::string{modelKindName(entry->spec.kind)};
        item["path"]    = entry->spec.path;
        item["estimated_mb"] =
            static_cast<double>(entry->estimatedBytes) / (1024.0 * 1024.0);
        item["keep_resident"] = entry->spec.keepResident;
        if (entry->resident) {
            item["state"]    = "resident";
            item["refs"]     = entry->resident->refs;
            item["last_used_ms_ago"] =
                nowMs() - entry->resident->lastUsedMs;
        } else if (entry->loading) {
            item["state"] = "loading";
        } else {
            item["state"] = entry->error.empty() ? "unloaded" : "error";
        }
        if (!entry->error.empty()) {
            item["error"] = entry->error;
        }
        models.push_back(std::move(item));
    }
    root["models"] = std::move(models);
    return root.dump(2);
}

std::vector<ModelState> ModelPool::states() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ModelState>     out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) {
        ModelState state;
        state.name           = entry->spec.name;
        state.resident       = entry->resident != nullptr;
        state.loading        = entry->loading;
        state.refs           = entry->resident ? entry->resident->refs : 0;
        state.estimatedBytes = entry->estimatedBytes;
        state.loadedAtMs     = entry->resident ? entry->resident->loadedAtMs : 0;
        state.lastUsedMs     = entry->resident ? entry->resident->lastUsedMs : 0;
        state.error          = entry->error;
        out.push_back(std::move(state));
    }
    return out;
}

int64_t ModelPool::budgetBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return budgetBytes_;
}

int64_t ModelPool::residentBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return residentBytes_;
}

} // namespace agentxx_ggml
