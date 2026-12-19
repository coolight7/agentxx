#pragma once

#include "agentxx/agent/config.h"
#include "agentxx/agent/io_thread_bound.h"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace neograph::graph {
class CancelToken;
} // namespace neograph::graph

namespace agentxx {
namespace agent {

/// 会话绑定的 git worktree (worktree 模式; 由 agentxx_git_worktree 工具维护)
/// - 绑定后该会话的相对路径基准、权限隔离边界均切换到 worktree
/// - 底层 git 操作封装见 [worktree.h](/agent/lib/include/agentxx/tools/worktree.h),
///   工具实现见 [git_worktree.h](/agent/lib/include/agentxx/tools/git_worktree.h)
struct WorktreeBinding {
    /// worktree 名称 (目录名与自动分支名来源)
    std::string name;
    /// worktree 绝对路径 ({repoRoot}/.agentxx/agent/worktrees/{name})
    std::string path;
    /// 关联分支名 (agentxx/wt-{name})
    std::string branch;
    /// 主检出仓库根绝对路径
    std::string repoRoot;
};

/// 会话元数据 (语言 / 模型名 / worktree / 取消令牌 / deltaSeq / 稳定前缀指纹; 仅 io 线程)
class SessionMeta : public IoThreadBound {
public:
    /// WireDelta 流序号 (单调递增; 仅 io 线程读写)
    /// - 由 EventBridge / [nextDeltaSeq] 统一分配, 服务端增量重放缓冲依赖 seq
    ///   单调性; 除重放路径外, 新产出的 WireDelta 必须经 nextDeltaSeq 分配
    uint64_t deltaSeq = 0;

    // -------------------------------------------------------------------
    // 轮次取消令牌
    // -------------------------------------------------------------------

    /// 设置本会话当前轮次的取消令牌 (仅 io 线程)
    void setCancelToken(std::shared_ptr<neograph::graph::CancelToken> token) {
        assertIoThread();
        cancelToken_ = std::move(token);
    }

    /// 获取本会话当前轮次的取消令牌 (仅 io 线程)
    std::shared_ptr<neograph::graph::CancelToken> getCancelToken() {
        assertIoThread();
        return cancelToken_;
    }

    // -------------------------------------------------------------------
    // 模型选择
    // -------------------------------------------------------------------

    /// 设置本会话选择的模型名 (仅 io 线程)
    /// - 为空表示使用 ModelProviderRegistry 的默认模型
    void setModelName(std::string_view name) {
        assertIoThread();
        modelName_ = name;
    }

    /// 获取本会话选择的模型名 (仅 io 线程)
    std::string getModelName() const {
        assertIoThread();
        return modelName_;
    }

    // -------------------------------------------------------------------
    // worktree 绑定 (worktree 模式; 仅 io 线程读写)
    // - path 非空表示已绑定: 该会话的相对路径解析基准/权限隔离边界切换到 worktree
    // -------------------------------------------------------------------

    /// 设置会话绑定的 worktree (仅 io 线程)
    void setWorktreeBinding(WorktreeBinding binding) {
        assertIoThread();
        worktreeBinding_ = std::move(binding);
    }

    /// 清除绑定 (如删除当前 worktree 后; 仅 io 线程)
    void clearWorktreeBinding() {
        assertIoThread();
        worktreeBinding_ = {};
    }

    /// 获取当前绑定 (仅 io 线程; path 为空 = 未绑定)
    const WorktreeBinding& getWorktreeBinding() const {
        assertIoThread();
        return worktreeBinding_;
    }

    // -------------------------------------------------------------------
    // 语言
    // -------------------------------------------------------------------

    /// 设置本会话使用的语言 (仅 io 线程; 不支持 auto, 空或 auto 回退 "en")
    void setLanguage(std::string_view lang) {
        assertIoThread();
        language_ = normalizeLanguage(lang);
    }

    /// 获取本会话使用的语言 (仅 io 线程, 为空表示未单独设置)
    std::string getLanguage() const {
        assertIoThread();
        return language_;
    }

    // -------------------------------------------------------------------
    // WireDelta 流序号
    // -------------------------------------------------------------------

    /// 分配下一个 WireDelta 流序号 (仅 io 线程调用)
    /// - 会话级单调递增; EventBridge 与 SessionRuntime 共用此入口,
    ///   保证所有新产出的 WireDelta 都分配 seq (重放缓冲依赖 seq 单调性,
    ///   未分配 seq (=0) 的 WireDelta 不会入缓冲, 断线重连增量重放会丢失)
    uint64_t nextDeltaSeq() {
        assertIoThread();
        return ++deltaSeq;
    }

    // -------------------------------------------------------------------
    // 稳定提示前缀指纹 (仅 io 线程)
    //
    // 请求加载时对"稳定段" (system 消息 + 工具 schema) 取指纹: 连续请求中它不变,
    // provider 的前缀缓存才有效。变化时计数并记日志, 供排查"缓存命中率突然下降"。
    // -------------------------------------------------------------------

    /// 记录本次请求的稳定段指纹
    /// - `return` 是否与上一次不同 (true = 前缀变化, 缓存前缀失效)
    bool noteStablePrefixHash(uint64_t hash) {
        assertIoThread();
        const bool changed = stablePrefixHash_ != 0 && stablePrefixHash_ != hash;
        if (changed) {
            ++stablePrefixChanges_;
        }
        stablePrefixHash_ = hash;
        return changed;
    }

    /// 最近一次请求的稳定段指纹 (0 = 尚未取过)
    uint64_t stablePrefixHash() const {
        assertIoThread();
        return stablePrefixHash_;
    }

    /// 稳定段变化次数 (诊断/测试)
    uint64_t stablePrefixChanges() const {
        assertIoThread();
        return stablePrefixChanges_;
    }

private:
    /// worktree 绑定 (仅 io 线程读写; path 为空 = 未绑定)
    WorktreeBinding worktreeBinding_;

    std::shared_ptr<neograph::graph::CancelToken> cancelToken_ = nullptr;
    std::string                                   modelName_;
    std::string                                   language_;

    /// 稳定提示前缀指纹与变化次数 (仅 io 线程)
    uint64_t stablePrefixHash_    = 0;
    uint64_t stablePrefixChanges_ = 0;
};

} // namespace agent
} // namespace agentxx
