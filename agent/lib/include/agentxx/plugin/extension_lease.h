#pragma once

#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/verify/runtime.h"
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace agentxx {
namespace plugin {

/// 受检扩展模块 verify::ExtensionModule 的租约守卫。
///
/// 插件代码开始执行时构造，同时取一个租约；结束时析构归还，取消与异常结束也一样。
/// 租约记不上不阻止插件执行，这时守卫保持空闲，[held] 为 false。
class ExtensionLease {
public:

    ExtensionLease() = default;

    /// 从插件实例所属的管理器取一个租约
    /// - `recordId` 为 0 或者租约记不上时，守卫保持空闲；0 表示没登记
    ExtensionLease(
        const std::weak_ptr<PluginManager>& manager,
        uint64_t                            recordId,
        std::string_view                    pluginName
    ) {
        // 编译开关关闭: 不取租约 (守卫保持空闲)
        if constexpr (verify::kRuntimeChecks) {
            if (recordId != 0) {
                auto locked = manager.lock();
                if (locked && locked->extensionAcquireLease(recordId, pluginName)) {
                    manager_  = std::move(locked);
                    recordId_ = recordId;
                    pluginName_.assign(pluginName);
                }
            }
        }
    }

    ~ExtensionLease() {
        if constexpr (verify::kRuntimeChecks) {
            if (manager_ && recordId_ != 0) {
                manager_->extensionReleaseLease(recordId_, pluginName_);
            }
        }
    }

    ExtensionLease(const ExtensionLease&)            = delete;
    ExtensionLease& operator=(const ExtensionLease&) = delete;

    /// 是否取到了租约
    bool held() const noexcept {
        return manager_ != nullptr;
    }

private:

    std::shared_ptr<PluginManager> manager_;
    uint64_t                       recordId_ = 0;
    std::string                    pluginName_;
};

} // namespace plugin
} // namespace agentxx
