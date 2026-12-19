#pragma once

#include "utilxx_base/log.h"
#include <atomic>
#include <cassert>
#include <string>
#include <thread>

namespace agentxx {
namespace agent {

/// 单线程约束: 状态绑定到一个线程后, 其它线程访问会失败
///
/// 会话的可变状态 (展示历史 / LLM 上下文 / 元数据) 只在 agent io 线程读写;
/// 未绑定时允许初始化阶段与单线程场景调用。
class IoThreadBound {
public:
    IoThreadBound() = default;

    /// 绑定当前线程为 io 线程 (只首次调用生效)
    void bindIoThread() noexcept {
        auto expected = std::thread::id{};
        ioThreadId_.compare_exchange_strong(expected, std::this_thread::get_id());
    }

    /// 当前线程是否为已绑定的 io 线程
    /// - 未绑定时返回 true, 允许初始化阶段/单线程使用
    bool isIoThread() const noexcept {
        auto bound = ioThreadId_.load(std::memory_order_relaxed);
        return bound == std::thread::id{} || bound == std::this_thread::get_id();
    }

    /// 断言当前线程为已绑定的 io 线程
    /// - 未绑定时不触发, 允许初始化阶段使用
    /// - 已绑定后, 非 io 线程调用在 Debug 下断言失败, Release 下记录错误并返回
    void assertIoThread() const {
        auto bound = ioThreadId_.load(std::memory_order_relaxed);
        if (bound == std::thread::id{} || bound == std::this_thread::get_id()) {
            return;
        }
#ifndef NDEBUG
        assert(false && "mutable state must only be accessed on the bound io thread");
#else
        XX_LOGE(
            "mutable state accessed off io thread (bound={}, current={})",
            bound == std::thread::id{} ? std::string{"unbound"} : std::string{"bound"},
            std::this_thread::get_id() == std::thread::id{} ? std::string{"unknown"}
                                                            : std::string{"other"}
        );
#endif
    }

private:
    /// 绑定的 io 线程 id (std::thread::id{} 表示未绑定)
    std::atomic<std::thread::id> ioThreadId_{std::thread::id{}};
};

} // namespace agent
} // namespace agentxx
