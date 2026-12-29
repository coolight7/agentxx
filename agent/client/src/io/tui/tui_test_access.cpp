/// TUI 组件的测试辅助方法实现
///
/// 这些方法的声明只在测试构建里出现 (`AGENTXX_TUI_TEST_ACCESS`); 实现放在单独
/// 文件里, 构建 client 静态库时只对这个文件打开该宏。正式可执行程序不会引用这些
/// 符号, 链接静态库时也不会把对应的目标文件带进来; 测试程序定义同名宏后链接同一份
/// 静态库即可使用。
#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/components/overlays/context_overlay.h"
#include "agentxx-client/io/tui/components/overlays/file_picker_overlay.h"
#include "agentxx-client/io/tui/components/overlays/keybind_list_overlay.h"
#include "agentxx-client/io/tui/components/overlays/model_config_overlay.h"
#include "agentxx-client/io/tui/components/overlays/model_selector_overlay.h"
#include "agentxx-client/io/tui/components/overlays/update_notice_overlay.h"
#include "agentxx-client/io/tui/components/status_bar.h"
#include "agentxx-client/io/tui/framework/ui_hit.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx::client {

ftxui::Box FilePickerOverlay::hitBox(std::string_view id) const {
    for (const auto& entry : hits_.entries()) {
        if (entry.payload.id == id) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

ftxui::Box FilePickerOverlay::itemBox(size_t index) const {
    return hitBox(itemHitId(activeTab_, index));
}

ftxui::Box FilePickerOverlay::tabButtonBox(bool serverTab) const {
    return hitBox(serverTab ? kServerTabHitId : kLocalTabHitId);
}

ftxui::Box InputComponent::hitBox(std::string_view id) const {
    for (const auto& entry : hits_.entries()) {
        if (entry.payload.id == id) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

ftxui::Box MessageListComponent::navButtonBox(NavButton button) const {
    const size_t index = static_cast<size_t>(button);
    return index < kNavButtonCount ? navStrip_->boxes[index] : kNoBox;
}

ftxui::Box MessageListComponent::retryButtonBox() const {
    // banner 命中表只登记 [重试] 按钮一项
    const auto& entries = bannerHits_.entries();
    if (entries.empty()) {
        return agentxx::client::kNoBox;
    }
    return *entries.front().box;
}

size_t KeybindListOverlay::keybindCount() const {
    if (!ctx_.pluginManager) {
        return 0;
    }
    auto snapshot = ctx_.pluginManager->uiRegistrySnapshot();
    return snapshot ? snapshot->keybinds.size() : 0;
}

std::vector<std::string> ModelSelectorOverlay::itemIds() const {
    std::vector<std::string> out;
    for (const auto& item : list_.items()) {
        out.push_back(item.id);
    }
    return out;
}

void ModelConfigOverlay::setControlText(std::string_view id, std::string textValue) {
    auto& state       = form_.ensure(id);
    state.initialized = true;
    state.edited      = true;
    state.editText    = std::move(textValue);
    ++form_.version;
}

bool ModelConfigOverlay::submitByTest() {
    submitForm();
    const bool accepted = closeRequested();
    flushClose();
    return accepted;
}

void ModelConfigOverlay::cancelByTest() {
    requestClose();
    flushClose();
}

std::vector<ftxui::Box> ContextOverlay::headerBoxes() const {
    // 由 Scrollable 上一帧的可见子项区域反推各消息折叠头的屏幕区域 (载荷 =
    // 消息下标): 未被布局的子项 (视口外) 区域为空, 点击不会误命中
    const auto&             msgsPtr = ctx_.frameState->contextMessages;
    const size_t            nMsgs   = (msgsPtr && msgsPtr->is_array()) ? msgsPtr->size() : 0;
    std::vector<ftxui::Box> boxes(nMsgs, agentxx::client::kNoBox);

    const auto&  vboxes = scrollable_->visibleBoxes();
    const size_t n      = std::min(vboxes.size(), itemMessages_.size());
    for (size_t i = 0; i < n; ++i) {
        const size_t msgIndex = itemMessages_[i];
        if (msgIndex < boxes.size() && !vboxes[i].IsEmpty()) {
            boxes[msgIndex] = vboxes[i];
        }
    }
    return boxes;
}

ftxui::Box UpdateNoticeOverlay::downloadButtonBox() const {
    for (const auto& entry : hits_.entries()) {
        if (std::string_view{entry.payload.id} == kDownloadHitId) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

ftxui::Box StatusBarComponent::hitBox(std::string_view id) const {
    for (const auto& entry : hits_.entries()) {
        if (entry.payload.id == id) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

} // namespace agentxx::client
