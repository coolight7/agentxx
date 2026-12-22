#pragma once

#include "ftxui/component/component_base.hpp"
#include <functional>
#include <utility>

namespace agentxx::client {

/// 弹窗组件公共基类: 统一的关闭请求约定
///
/// 弹窗关闭不能在组件自己的事件处理 (OnEvent) 或动作回调里直接执行:
/// onClose 回调会移除模态, 正在执行的组件对象随之进入待释放状态,
/// 之后继续访问成员或回调闭包都会出问题。约定:
/// - 组件只调用 requestClose() 记下"请求关闭" (可同时调用 ctx_.postRedraw())
/// - TUI 事件循环在本次事件处理返回后统一调用 flushClose(): 先执行 onClose
///   (移除模态并清状态), 再调用 closeFinished() 做后续动作
/// - 测试直接调用 OnEvent 后同样调用 flushClose() 观察关闭结果
class OverlayComponent : public ftxui::ComponentBase {
public:

    void onClose(std::function<void()> fn) {
        onClose_ = std::move(fn);
    }

    /// 请求关闭 (只置标志; 同一事件内多次请求只关闭一次)
    void requestClose() {
        closeRequested_ = true;
    }

    /// 是否已请求关闭 (尚未执行)
    bool closeRequested() const {
        return closeRequested_;
    }

    /// 执行待处理的关闭 (无请求时什么也不做)
    void flushClose() {
        if (!closeRequested_) {
            return;
        }
        closeRequested_ = false;
        // 拷贝一份: onClose 会移除模态, 回调执行后不再访问可能已释放的成员
        auto fn = onClose_;
        if (fn) {
            fn();
        }
        closeFinished();
    }

protected:

    /// 关闭后的后续动作 (子类按需重写; 此时模态已移除)
    /// 约定: onClose 回调只移除模态或排队动作, 不在这里立即析构本对象
    virtual void closeFinished() {}

    std::function<void()> onClose_;

private:

    bool closeRequested_ = false;
};

} // namespace agentxx::client
