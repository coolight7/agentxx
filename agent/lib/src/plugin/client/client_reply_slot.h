/// 回答型回调的一次性完成通知 (命令 execute / 工具行内容生成共用; 实现细节)
///
/// 这些回调不是表成员, 但同样走 `PluginxxOperatorNotify*` 约定: 插件返回 0 表示已受理,
/// 内容经 `done(status, payload)` 恰好一次交回。本对象负责
/// - **恰好一次**: 重复 `done` 只生效第一次;
/// - **快路径**: 插件在回调里立即 `done` 时 (常态) 就在本次调用栈上收尾,
///   与改造前同步出参一样当帧拿到内容;
/// - **晚到路径**: 插件从自己的线程 `done` 时投递回 client IO 线程再收尾。
///
/// 生命周期: 由第一次 `done` 自己释放 (每个请求一对象, 不常驻)。插件既不 `done`
/// 也不返回就是违约, 对象会留下一个 (与框架对违约的处理一致: 只记日志, 不崩溃)。
#pragma once

#include "agentxx/plugin/client/client_plugin_manager.h"

#include "utilxx_base/log.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace agentxx {
namespace plugin {

class ClientReplySlot : public std::enable_shared_from_this<ClientReplySlot> {
public:

    /// 收尾回调: `status` + 结果正文 (晚到路径下正文已拷成自有字符串)
    using Finalize = std::function<void(int32_t, std::string_view)>;

    ClientReplySlot(std::weak_ptr<ClientPluginManager> mgr, std::string label, Finalize fn) :
        mgr_(std::move(mgr)),
        label_(std::move(label)),
        finalize_(std::move(fn)) {}

    /// 创建并登记一个回调槽; 登记表持有引用, 直到回调或失败路径把它取走
    static ClientReplySlot* create(
        std::weak_ptr<ClientPluginManager> mgr,
        std::string                        label,
        Finalize                           fn
    ) {
        auto            slot = std::make_shared<ClientReplySlot>(
            std::move(mgr),
            std::move(label),
            std::move(fn)
        );
        ClientReplySlot* raw = slot.get();
        std::lock_guard<std::mutex> lock(tableMutex());
        table()[raw] = std::move(slot);
        return raw;
    }

    /// 交给插件的完成通知 (`done` 保证恰好一次)
    PluginxxOperatorNotify notify() {
        return PluginxxOperatorNotify{&ClientReplySlot::onDone, this};
    }

    static void PLUGINXX_CALL onDone(
        void*                     ud,
        int32_t                   status,
        const PluginxxStringView* payload
    ) {
        auto slot = take(ud);
        if (!slot) {
            XX_LOGW("[client_plugin] completion for an unknown or repeated reply slot ignored");
            return;
        }
        slot->deliver(status, payload);
    }

private:

    /// 从登记表取走槽 (重复完成 / 迟到完成取不到, 不访问原对象)
    static std::shared_ptr<ClientReplySlot> take(void* ud) {
        if (ud == nullptr) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(tableMutex());
        auto                        it = table().find(ud);
        if (it == table().end()) {
            return nullptr;
        }
        auto slot = std::move(it->second);
        table().erase(it);
        return slot;
    }

    static std::mutex& tableMutex() {
        static std::mutex mutex;
        return mutex;
    }

    static std::unordered_map<const void*, std::shared_ptr<ClientReplySlot>>& table() {
        static std::unordered_map<const void*, std::shared_ptr<ClientReplySlot>> slots;
        return slots;
    }

    void deliver(int32_t status, const PluginxxStringView* payload) {
        std::string text;
        if (payload != nullptr && payload->data != nullptr) {
            text.assign(payload->data, static_cast<size_t>(payload->size));
        }
        auto mgr = mgr_.lock();
        if (!mgr) {
            return;
        }
        if (mgr->isIoThread()) {
            finish(status, text);
            return;
        }
        // 插件从自己的线程完成: 收尾统一回到 client IO 线程 (界面状态归它)
        try {
            mgr->postToIo([self = shared_from_this(), status, text = std::move(text)]() mutable {
                self->finish(status, text);
            });
        } catch (const std::exception& e) {
            XX_LOGW("[client_plugin] `{}` completion dropped: {}", label_, e.what());
        }
    }

    void finish(int32_t status, std::string_view text) {
        try {
            finalize_(status, text);
        } catch (const std::exception& e) {
            XX_LOGW("[client_plugin] `{}` completion handler threw: {}", label_, e.what());
        } catch (...) {
            XX_LOGW("[client_plugin] `{}` completion handler threw", label_);
        }
    }

    std::weak_ptr<ClientPluginManager> mgr_;
    std::string                        label_;
    Finalize                           finalize_;
};

} // namespace plugin
} // namespace agentxx
