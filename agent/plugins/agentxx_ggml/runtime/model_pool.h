/// 模型池：按配置管理模型驻留、重复使用、按预算换出。
///
/// 线程约定：
/// - 所有改状态的方法（acquire / release / releaseIdle / addModels /
///   replaceModelSpec / unloadIfIdle / unloadAll）内部持 `mutex_`，可从任意线程调用；
/// - 加载在锁外进行：期间条目标 `loading`，另一个 acquire 等它结束；
/// - 加载完成时按条目代号重查：加载期间声明变了就丢弃这次结果并按新声明重试。
#pragma once

#include "engine.h"
#include "tav_config.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_ggml {

/// 一个模型的运行态（`states()` 返回的普通数据，不指向池内对象）
struct ModelState {
    std::string name;
    bool        resident = false;
    bool        loading  = false;
    int32_t     refs     = 0;
    int64_t     estimatedBytes = 0;
    int64_t     loadedAtMs     = 0;
    int64_t     lastUsedMs     = 0;
    std::string error; ///< 上次加载失败原因
};

/// 一个已经加载的模型；指针在池存活期间有效
struct ResidentModel {
    std::unique_ptr<LlmModel>   llm;
    std::unique_ptr<ImageModel> image;
    std::unique_ptr<VideoModel> video;
    std::unique_ptr<AudioModel> audio;
    std::unique_ptr<OcrModel>   ocr;

    /// 同一个模型的多个任务靠它排队：任务执行期间锁住，结束时放开
    std::mutex useMutex;

    int64_t bytes      = 0; ///< 估算占用
    int64_t loadedAtMs = 0;
    int64_t lastUsedMs = 0;
    int32_t refs       = 0; ///< 正在使用的任务数
};

class ModelPool {
public:
    ModelPool(TavConfig config, EngineSet engines, std::string baseDir);
    ~ModelPool();

    ModelPool(const ModelPool&)            = delete;
    ModelPool& operator=(const ModelPool&) = delete;

    /// 取一个模型；必要时加载或换出其他模型。返回的指针用完必须 [release]
    ResidentModel* acquire(std::string_view name, std::string& error);

    /// 追加或更新模型声明（某个 agent 在挂载时覆盖模型表）
    /// - 新增的名字直接加入；已有且未驻留的更新声明；已驻留或正在加载的保留当前声明
    void addModels(const std::vector<ModelSpec>& models);

    /// 强制更新一个模型的声明（设备切换用）
    /// - 已驻留且空闲：立即卸掉旧实例，下次按新声明加载；正在被任务使用则只记下新声明，
    ///   等它释放后被空闲释放或换出
    /// - 正在加载：加载完成时发现声明变了，丢弃结果并按新声明重试
    /// - 返回是否真的卸掉了驻留实例
    bool replaceModelSpec(const ModelSpec& model);

    /// 引用计数减一
    void release(ResidentModel* model);

    /// 释放空闲超时且不常驻的模型；返回是否真的释放了至少一个
    bool releaseIdle(int64_t nowMs);

    /// 卸掉一个没人在用的模型；返回是否真的卸了
    ///
    /// 给“换运行设备”用：模型正在被任务使用（或者正在加载）时不动它，
    /// 返回 false，下一次加载自然会用新声明。
    bool unloadIfIdle(std::string_view name);

    /// 释放全部模型（停止插件时调用）
    void unloadAll();

    /// 逐条模型的运行态（内部加锁，任意线程可读）
    std::vector<ModelState> states() const;

    /// 状态快照（JSON）
    std::string statusJson() const;

    int64_t budgetBytes() const;
    int64_t residentBytes() const;

private:
    struct Entry {
        ModelSpec                  spec;
        int64_t                    estimatedBytes = 0;
        std::unique_ptr<ResidentModel> resident;
        std::string                error;
        bool                       loading = false;
        /// 声明代号：每次声明变化加一；加载完成后据此判断是否按新声明重试
        uint64_t                   generation = 1;
    };

    Entry*       findEntryLocked(std::string_view name);
    const Entry* findEntryLocked(std::string_view name) const;

    /// 为即将加载的模型腾出空间；失败时写 `error`
    bool ensureCapacityLocked(int64_t needBytes, std::string_view name, std::string& error);

    /// 把模型里的引用（`llm_model` / `llm_vision_model`）换成对应模型文件的路径；
    /// 返回 false 时写 `error`（引用的名字不存在）
    bool resolveReferencesLocked(const Entry& entry, ModelSpec& resolved, std::string& error) const;

    /// 一条模型的占用估算：模型自己 + 它引用的其他模型文件（sd.cpp 会再读一遍权重）
    int64_t estimateEntryBytesLocked(const ModelSpec& spec) const;

    /// 选一个可换出的模型（不常驻、无人使用）；没有则返回 nullptr
    Entry* pickVictimLocked();

    /// 卸载一个条目；调用方已持锁
    void unloadLocked(Entry& entry);

    /// 解析路径并调用引擎加载；调用时不持锁，只读已解好引用的 `resolved` 与当时的占用估算
    std::unique_ptr<ResidentModel> loadEntry(
        const ModelSpec& resolved,
        int64_t          estimatedBytes,
        std::string&     error
    );

    mutable std::mutex          mutex_;
    /// 有加载结束时唤醒（在 `mutex_` 下等待与通知）
    std::condition_variable     loadCv_;
    TavConfig                   config_;
    EngineSet                   engines_;
    std::string                 baseDir_;
    std::vector<std::unique_ptr<Entry>> entries_;
    int64_t                     residentBytes_ = 0;
    int64_t                     budgetBytes_   = 0;
};

} // namespace agentxx_ggml
