#include "agentxx-client/io/tui/agent_tui.h"
#include "agentxx-client/io/tui/components/input_bar.h"
#include "agentxx-client/io/tui/components/message_list.h"
#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/components/sidebar.h"
#include "agentxx-client/io/tui/components/status_bar.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/framework/tui_settings.h"
#include "agentxx-client/io/tui/plugin_ui_items.h"
#include "agentxx-client/io/tui/surface.h"
#include "agentxx-client/io/tui/tui_keybind.h"
#include "agentxx-client/mode_runners.h"
#include "agentxx-client/update_check.h"
#include "agentxx-client/util/clipboard.h"
#include "agentxx-client/util/console_state.h"
#include "agentxx-client/util/open_url.h"
#include "agentxx/agent/config_static.h"
#include "agentxx/agent/config_writer.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/middlewares/permission.h"
#include "agentxx/util/exception.h"
#include "pluginxx/ui/value.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "ftxui/component/event.hpp"
#include "ftxui/component/loop.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "neograph/graph/cancel.h"
#include "utilxx/crypto.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <tuple>

#include "agent_tui_internal.h"

namespace agentxx::client {

using namespace ftxui;
using namespace agentxx::client::tui_detail;

// 更新检查的界面部分: 启动检查与设置弹窗里的即时检查的结果展示与弹窗; 网络
// 探测在 update_check.{h,cpp}, 线程与组件树生命周期在 agent_tui.cpp

// ---------------------------------------------------------------------------
// 启动更新检查 (GitHub Release)
// ---------------------------------------------------------------------------


void TUIClientAgentIO::startUpdateCheck() {
    if (!TUISettings::instance().checkUpdateOnStartup()) {
        XX_LOGD("[tui] update check disabled by settings (check on startup: off)");
        return;
    }
    auto weak = weak_from_this();
    asio::co_spawn(
        ex_,
        [weak]() -> asio::awaitable<void> {
            auto self = weak.lock();
            if (!self) {
                co_return;
            }
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(kUpdateCheckDelay);
            co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));

            auto result = co_await agentxx::client::checkLatestReleaseForCurrentVersion();

            // 结果应用 (须在 UI 线程): 期间 TUI 可能已退出, 退出后不再改动界面
            auto keepAlive = weak.lock();
            if (!keepAlive || !keepAlive->running()) {
                co_return;
            }
            keepAlive->applyUpdateCheckResult(std::move(result));
            co_return;
        },
        asio::detached
    );
}

void TUIClientAgentIO::applyUpdateCheckResult(agentxx::client::UpdateCheckResult result) {
    if (!result.ok) {
        // 附加提示: 检查失败 (无网络/超时/端点变更) 只记日志, 不打扰用户
        XX_LOGD("[tui] update check failed: {}", result.error);
        return;
    }
    XX_LOGI(
        "[tui] update check: current={} latest={} hasUpdate={}",
        kAgentxxVersion,
        result.latestTag,
        result.hasUpdate
    );
    if (!result.hasUpdate) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.availableUpdateTag          = result.latestTag;
        st.availableUpdateUrl          = result.url;
    }
    uiToast(trf("toast.updateAvailable", result.latestTag, std::string{kAgentxxVersion}), 0);
    postRedraw();
}

// ---------------------------------------------------------------------------
// 即时更新检查 (设置弹窗"检查更新"条目)
//
// 与启动检查共用同一个探测实现, 差别在触发方式与结果呈现:
// - 启动检查是附加提示 (失败静默, 只在界面角落留一行提示);
// - 即时检查是用户明确要求的动作, 无论成功/无更新/失败都必须有反馈:
//   有新版本直接弹窗 (含发布页链接与"前往下载"按钮), 无更新/失败用 toast 说明。
// ---------------------------------------------------------------------------


void TUIClientAgentIO::requestUpdateCheckNow() {
    // 点击反馈: 探测最长可能耗到连接/读块超时 (各 8 秒), 期间必须有提示
    showToast(std::string{tr("toast.updateChecking")});
    if (updateChecking_.exchange(true, std::memory_order_acq_rel)) {
        // 已有检查在跑: 不重复发请求 (结果仍在路上, 到达时照常提示)
        XX_LOGD("[tui] update check already in flight, skip duplicate request");
        return;
    }
    auto weak = weak_from_this();
    asio::co_spawn(
        ex_,
        [weak]() -> asio::awaitable<void> {
            auto self = weak.lock();
            if (!self) {
                co_return;
            }
            auto result = co_await agentxx::client::checkLatestReleaseForCurrentVersion();

            // 结果处理留在 client io 线程 (弹窗/toast 由 applyManualUpdateCheckResult
            // 投递到 UI 线程); 期间 TUI 可能已退出, 退出后只复位标志
            auto keepAlive = weak.lock();
            if (!keepAlive) {
                co_return;
            }
            keepAlive->applyManualUpdateCheckResult(std::move(result));
            co_return;
        },
        asio::detached
    );
}

void TUIClientAgentIO::applyManualUpdateCheckResult(agentxx::client::UpdateCheckResult result) {
    // 先复位进行中标志: 用户可在结果提示后立即再点一次"检查更新"
    updateChecking_.store(false, std::memory_order_release);

    if (result.ok && result.hasUpdate) {
        // 与启动检查共用同一状态: Info 侧边栏底部的"发现新版本"提示行
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.availableUpdateTag          = result.latestTag;
        st.availableUpdateUrl          = result.url;
    }
    XX_LOGI(
        "[tui] manual update check: ok={} current={} latest={} hasUpdate={} error={}",
        result.ok,
        kAgentxxVersion,
        result.latestTag,
        result.hasUpdate,
        result.error
    );

    // 结果呈现 (弹窗/toast) 与组件树一样属于 UI 线程独占操作
    enqueueUiAction([this, result = std::move(result)]() {
        showUpdateCheckResult(result);
    });
}

void TUIClientAgentIO::showUpdateCheckResult(const agentxx::client::UpdateCheckResult& result) {
    if (!result.ok) {
        showToast(trf("toast.updateCheckFailed", result.error));
        return;
    }
    if (!result.hasUpdate) {
        showToast(std::string{tr("toast.updateLatest")});
        return;
    }
    XX_LOGI("[tui] update available: {} -> {}", kAgentxxVersion, result.latestTag);
    openUpdateNotice(result.latestTag, result.url);
}

void TUIClientAgentIO::openUpdateNotice(std::string latestTag, std::string url) {
    if (!modal_) {
        // 无模态容器 (TUI 未启动或已退出): 结果已写入共享状态与日志, 不再弹窗
        XX_LOGW("[tui] skip update notice overlay: modal container unavailable");
        return;
    }
    // 打开浏览器用的链接副本: 弹窗持有的是形参 move 后的值, 动作闭包存在弹窗内,
    // 因此按值捕获即可 (生命周期随弹窗)
    const std::string target  = url;
    auto              overlay = std::make_shared<UpdateNoticeOverlay>(
        ctx_,
        std::string{kAgentxxVersion},
        std::move(latestTag),
        std::move(url)
    );
    overlay->onClose([this] {
        modal_->popModal();
    });
    // 打开动作由主程序实现 (弹窗只负责展示与命中)
    overlay->onDownload([this, target] {
        if (!agentxx::client::openUrlInBrowser(target)) {
            // 链接未通过校验 (不会发起任何命令): 保留弹窗 (链接可拖选复制) 并提示
            showToast(std::string{tr("toast.updateOpenFail")});
            return;
        }
        // 已交给系统默认程序打开: 关闭弹窗。关闭经 UI 动作队列延后到本次事件
        // 处理返回之后执行 —— 在弹窗自己的事件处理中 popModal() 会析构正在执行
        // 的弹窗对象 (见 ModalContainer::OnEvent 的说明)
        enqueueUiAction([this] {
            if (modal_) {
                modal_->popModal();
            }
            postRedraw();
        });
    });
    modal_->pushModal(overlay);
    postRedraw();
}

} // namespace agentxx::client
