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
#include "agentxx/util/exception.h"
#include "pluginxx/ui/value.h"
#include "asio/as_tuple.hpp"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "asio/post.hpp"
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

// 界面状态与动作分发 (UI 线程): 弹窗/菜单的开关、侧边栏 tab、语言切换、
// toast 与重绘投递; 协议与请求应答在 agent_tui_endpoint.cpp, 插件界面适配在
// tui_plugin_ui_adapter.cpp, 线程与组件树生命周期在 agent_tui.cpp

Element TUIClientAgentIO::applyToastOverlay(Element content) {
    // 无提示: 原样返回 (不产生任何额外元素, 不影响布局)
    if (toastText_.empty()) {
        return content;
    }
    // 渲染时检查超时: 超过 kToastDuration 清除提示
    // (toastText_/toastShownAt_ 为 UI 线程独占, 仅在本帧渲染中读写, 无跨线程竞争)
    if (std::chrono::steady_clock::now() - toastShownAt_ >= kToastDuration) {
        toastText_.clear();
        return content;
    }
    const auto surfaceStyle = TuiSurfaceStyle::fromTheme(theme_);
    // 仿照弹窗背景面性风格: 上下左右各 1 格内边距, 四角为 '+' 角标,
    // 以弹窗内容区背景色 (theme_.surfaceColor) 显示提示文字;
    // 显示期间以 dbox 叠加在整棵树之上, 水平居中、垂直靠顶
    // (vbox 顶部 + filler 撑满), 与主界面一致加粗
    return dbox({
        std::move(content),
        vbox({
            text(" "),
            hbox({
                filler(),
                tuiSurfaceToast(surfaceStyle, toastText_),
                filler(),
            }),
            filler(),
        }) | bold,
    });
}

void TUIClientAgentIO::enqueueUiAction(std::function<void()> fn) {
    if (!fn) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(uiActionsMutex_);
        uiActions_.push_back(std::move(fn));
    }
    postRedraw();
}

void TUIClientAgentIO::postRedraw() {
    // 合并同一时刻的多次重绘请求: 流式输出时 client 线程每 token 调用一次,
    // 若每次 Post 都触发完整渲染, 渲染成本被 token 到达频率放大。
    // - redrawPosted_: 合并标记, 仅当无待处理 Custom 事件时才 Post
    // - redrawSeq_: 请求计数, UI 线程在帧结束时据此补帧 (见 start() 帧循环):
    //   帧期间到达的请求可能被合并进本帧渲染, 而本帧 frameState 快照取自帧开头,
    //   渲染结果可能未反映其状态变更, 需要补一帧以最新快照重绘
    redrawSeq_.fetch_add(1, std::memory_order_acq_rel);
    if (redrawPosted_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::shared_ptr<ScreenInteractive> s;
    {
        std::lock_guard<std::mutex> lock(screenMutex_);
        s = screen_;
    }
    if (s) {
        s->Post(Event::Custom);
    }
}

void TUIClientAgentIO::showToast(std::string text) {
    // UI 线程独占状态 (openSessionSelector 等 UI 事件处理中调用):
    // 设置文本与起始时刻, 由渲染帧检查超时并清除 (见 start() 主渲染器)
    toastText_    = std::move(text);
    toastShownAt_ = std::chrono::steady_clock::now();
    // 定时器只在 client io 执行器上创建与等待 (不跨线程碰 asio 对象);
    // 超时只触发一次重绘, 清除由 UI 线程下一帧渲染检查 toastShownAt_ 完成
    auto weak = weak_from_this();
    try {
        asio::post(ex_, [weak]() {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            auto timer = std::make_shared<asio::steady_timer>(self->ex_, kToastDuration);
            timer->async_wait([weak, timer](utilxx_base::AsioErrorCode ec) {
                if (ec) {
                    return;
                }
                if (auto keep = weak.lock()) {
                    keep->postRedraw();
                }
            });
        });
    } catch (...) {
    }
}

void TUIClientAgentIO::uiToast(std::string text, int level) {
    (void)level; // 一期统一样式; 后续可按级别着色
    // toastText_/toastShownAt_ 为 UI 线程独占, 投递到 UI 线程执行
    enqueueUiAction([this, text = std::move(text)]() {
        showToast(std::move(text));
    });
}

// ---------------------------------------------------------------------------
// 模态管理 (打开各类弹窗)
// ---------------------------------------------------------------------------


void TUIClientAgentIO::openModelSelector() {
    // server-io 未就绪时请求会被 transport 丢弃 (远程模式写队列未创建/
    // 本地模式服务尚未启动), 弹窗将永远显示 loading; 提示用户等待连接完成
    if (ctx_.frameState && ctx_.frameState->connState != ConnState::Connected) {
        showToast(std::string(tr("toast.notReady")));
        postRedraw();
        return;
    }
    // 模型清单与当前模型由服务端在关注会话时推送 (model_list / model_info),
    // 不需要客户端再单独请求
    // 弹窗自身会把选中项对齐到当前使用中的模型 (首次渲染时按 cachedModelName)
    auto overlay = std::make_shared<ModelSelectorOverlay>(ctx_);
    // 刚提交过新增模型时: 该模型已出现在列表里就选中它 (应答先到时
    // cachedModelName 已更新, 由弹窗自身的对齐逻辑选中)
    overlay->selectModelAfterLoad(pendingNewModel_);
    // 顶部条目「添加模型配置」: 打开表单模态 (替换本弹窗; 取消后重新打开列表)
    overlay->onAddModel([this] {
        openModelConfigForm();
    });
    // 确认选择: 记录为待应用选择 (setPendingModel), 同时立即向服务端发送
    // select_model 同步当前会话的模型设定。
    // 状态栏显示已由弹窗确认时更新 cachedModelName
    overlay->onConfirm([this](std::string model) {
        setPendingModel(model);
        if (transport_) {
            (void)requestSelectModel(currentSessionId(), std::move(model));
        }
    });
    overlay->onClose([this] {
        modal_->popModal();
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openModelConfigForm() {
    // server-io 未就绪时无法把配置交给 agent 侧 (边填边等更糟): 先提示再打开
    if (ctx_.frameState && ctx_.frameState->connState != ConnState::Connected) {
        showToast(std::string(tr("toast.notReady")));
        postRedraw();
        return;
    }
    auto overlay = std::make_shared<ModelConfigOverlay>(ctx_);
    // 提交: 与 agent 侧同一套校验规则 (重名/类型/地址/数值范围) 先在本端拦一遍,
    // 通过后发 model_add —— 由 agent 侧写入到 {data_dir}/agentxx-config.yaml、
    // 注册到模型列表并让当前会话立即切换使用; 结果经 reply 回来
    overlay->onSubmit([this](const agentxx::agent::ModelConfig& mc) -> std::string {
        if (!transport_) {
            return std::string{tr("model.form.errSend")};
        }
        std::set<std::string, std::less<>> names;
        {
            auto snap = sharedState_.readSnapshot();
            for (const auto& name : snap->modelNames) {
                names.insert(name);
            }
        }
        if (auto check = agentxx::agent::validateNewModelConfig(mc, names); !check.has_value()) {
            return check.error();
        }
        pendingNewModel_ = mc.name;
        (void)requestAddModel(mc);
        return {};
    });
    // 关闭 (保存成功或取消) 后回到模型选择弹窗: 重开在下一帧执行, 不在当前
    // 弹窗的事件回调里重建模态栈
    overlay->onClose([this] {
        modal_->popModal();
        enqueueUiAction([this] {
            openModelSelector();
        });
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openSettings() {
    auto overlay = std::make_shared<SettingsOverlay>(ctx_);
    overlay->onClose([this] {
        modal_->popModal();
    });
    // 主题变化后清空消息缓存与日志行缓存 (设置弹窗保持打开, 主题立即生效)。
    // 注意: 必须在 popModal() 之前访问成员 —— popModal() 会释放 overlay,
    // 而当前闭包存储在该 overlay 内, pop 之后闭包已析构, 再访问捕获变量属于 use-after-free。
    overlay->onThemeChange([this] {
        if (messageList_) {
            messageList_->invalidateCache();
        }
        // 主题也是一条值广播（`agentxx.ui.theme`）: 改了立即推
        if (pluginManager_) {
            pluginManager_->setUiTheme(
                TUISettings::instance().themeKind() == TUISettings::kThemeLight ? "light" : "dark"
            );
        }
        // 插件内容 (面板 / Info 段落) 的元素按主题色着色: 主题一变整体重建
        touchUiContentVersion();
        // 日志行缓存: 已按旧主题着色, 整体清空并重置计数,
        // 使 renderLogWindow 下次渲染时按新主题重建全部日志行
        // (仅 clear 不清计数会因行数未变跳过重建, 导致日志侧边栏显示 [Empty])
        logLineCache_.clear();
        logCacheLineCount_   = 0;
        logCachePoppedCount_ = 0;
        // 模态容器背景色: setBgColor 仅在 start() 时设置一次, 主题切换后
        // 若不更新, 设置弹窗背景仍是旧主题背景色 (弹窗内部元素每帧重建,
        // 已自动使用新主题; 背景由 ModalContainer 的 bgColor_ 提供)
        if (modal_) {
            modal_->setBgColor(theme_.surfaceScrimColor);
        }
    });
    // 日志等级变化: 清空已收集日志行 (重新按新等级收集);
    // logLineCache_ 因行数骤减在下次渲染时自动整体失效
    overlay->onLogLevelChange([this] {
        if (logSink_) {
            logSink_->clear();
        }
    });
    // 动画等级变化: 同步插件定时器门控 (Disabled 时新的定时器不再注册)
    overlay->onAnimationLevelChange([this] {
        if (pluginManager_) {
            pluginManager_->setAnimationEnabled(
                TUISettings::instance().isAnimationEnabled(AnimationLevel::Low)
            );
        }
    });
    // 界面语言变化: 刷新随语言缓存的静态文本/缓存 (消息列表 banner 缓存、
    // 日志缓存、侧边栏标签、输入框占位符), 语言立即生效
    overlay->onLanguageChange([this] {
        refreshLanguage();
    });
    overlay->onAbout([this] {
        openAbout();
    });
    overlay->onKeybindList([this] {
        openKeybindList();
    });
    // "检查更新"条目: 立即检查一次 (client io 线程协程; 结果回 UI 线程弹窗/toast)
    overlay->onCheckUpdate([this] {
        requestUpdateCheckNow();
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openAbout() {
    auto overlay = std::make_shared<AboutOverlay>(ctx_);
    overlay->onClose([this] {
        modal_->popModal();
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openKeybindList() {
    auto overlay = std::make_shared<KeybindListOverlay>(ctx_);
    overlay->onClose([this] {
        modal_->popModal();
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openLogsMenu() {
    if (!modal_ || modal_->hasModal()) {
        return;
    }
    auto menu = std::make_shared<LogMenuOverlay>(ctx_);
    menu->onClose([this] {
        modal_->popModal();
    });
    menu->onLlmContext([this] {
        modal_->popModal();
        if (transport_) {
            sendSessionRequest(agentxx::agent::WireGetContext{});
        }
        if (modal_ && !modal_->hasModal()) {
            auto overlay = std::make_shared<ContextOverlay>(ctx_);
            overlay->onClose([this] {
                modal_->popModal();
            });
            modal_->pushModal(overlay);
        }
    });
    menu->onSummyContext([this] {
        if (ctx_.frameState && ctx_.frameState->connState != ConnState::Connected) {
            showToast(std::string(tr("toast.notReady")));
            postRedraw();
            return;
        }
        const bool busy = (ctx_.frameState && ctx_.frameState->isStreaming)
                          || awaitingInterruptInput_.load(std::memory_order_acquire);
        if (busy) {
            showToast(std::string(tr("toast.stopCurrent")));
            postRedraw();
            return;
        }

        modal_->popModal();
        if (transport_) {
            sendSessionRequest(agentxx::agent::WireCompactContext{});
        }
    });
    menu->onClearLogs([this] {
        modal_->popModal();
        if (logSink_) {
            logSink_->clear();
        }
        logLineCache_.clear();
        postRedraw();
    });
    modal_->pushModal(menu);
    postRedraw();
}

void TUIClientAgentIO::handleShellHit(std::string_view id) {
    // shell 级按钮 (跨组件; 命中表由渲染期登记, 见 mainRenderer)
    if (id == kFailedViewHitId) {
        openFailedAppendComponents();
        return;
    }
    if (id == kLogsMenuHitId) {
        openLogsMenu();
        return;
    }
    if (id == kLogsSessionIdHitId) {
        // 点击日志侧边栏底部的 session-id: 复制到剪贴板 (便于在日志/报告里引用会话)
        const std::string sessionId = currentSessionId();
        if (sessionId.empty()) {
            return;
        }
        if (agentxx::client::copyTextToSystemClipboard(sessionId)) {
            showToast(trf("toast.copied", sessionId));
        } else {
            showToast(std::string(tr("toast.copyFailed")));
        }
        postRedraw();
        return;
    }
    if (id == kAuthToggleHitId) {
        toggleFullAuth();
        return;
    }
    if (id == kUpdateNoticeHitId) {
        // 点击"发现新版本"提示行: 复制发布页链接 (TUI 不便直接打开浏览器)
        const std::string url
            = (ctx_.frameState != nullptr) ? ctx_.frameState->availableUpdateUrl : std::string{};
        if (url.empty()) {
            return;
        }
        if (agentxx::client::copyTextToSystemClipboard(url)) {
            showToast(trf("toast.copied", url));
        } else {
            showToast(std::string(tr("toast.copyFailed")));
        }
        postRedraw();
        return;
    }
}

void TUIClientAgentIO::ensureInfoSidebarTab() {
    if (!sidebar_->hasTab(kInfoTabId)) {
        sidebar_->addTab(
            kInfoTabId,
            tr("sidebar.info"),
            [this]() {
                return renderInfoSidebar();
            },
            [this]() {
                return renderInfoSidebarFooter();
            }
        );
    }
}

void TUIClientAgentIO::ensureLogSidebarTab() {
    if (!sidebar_->hasTab(kLogTabId)) {
        sidebar_->addTab(
            kLogTabId,
            tr("sidebar.logs"),
            [this]() {
                return renderLogWindow();
            },
            [this]() {
                return renderLogSidebarFooter();
            }
        );
    }
}

void TUIClientAgentIO::toggleLogWindow() {
    if (sidebar_->hasTab(kLogTabId)) {
        sidebar_->removeTab(kLogTabId);
    } else {
        ensureLogSidebarTab();
    }
    postRedraw();
}

void TUIClientAgentIO::refreshLanguage() {
    // 界面语言切换: 静态文本按语言缓存的位置逐项刷新 (语言切换频率极低,
    // 全部清理成本可忽略; 其余组件文本在渲染时实时查翻译表, 无需处理)
    // 插件内容的文案经语言表解析, 语言一变就要按新语言重建
    touchUiContentVersion();
    if (messageList_) {
        // banner (空状态) 文本随语言缓存: 失效后下次渲染按新语言重建
        messageList_->invalidateCache();
    }
    // 日志行缓存: 与语言无关 (行内容为日志原文), 但 [Empty] 等空状态标签
    // 随语言变化; 行数未变时缓存不会自动重建, 故整体清空
    logLineCache_.clear();
    logCacheLineCount_   = 0;
    logCachePoppedCount_ = 0;
    // 侧边栏常驻标签 (Info/Logs) 与已建 tab 标题
    refreshSidebarTabTitles();
    // 输入框占位符 (绑定引用, 内部即时刷新)
    if (inputBar_) {
        inputBar_->refreshLanguage();
    }
    postRedraw();
}

void TUIClientAgentIO::refreshSidebarTabTitles() {
    if (!sidebar_) {
        return;
    }
    // 常驻标签标题 (tabs 竖向列表顶部固定按钮): 语言切换后重新设置
    sidebar_->setPinnedTabs({
        {std::string(kInfoTabId),
         std::string(tr("sidebar.info")),
         [this]() {
             ensureInfoSidebarTab();
         }},
        {std::string(kLogTabId),
         std::string(tr("sidebar.logs")),
         [this]() {
             ensureLogSidebarTab();
         }},
    });
    // 已创建 tab 的标题同步更新 (未创建时由 ensure 回调按新语言创建)
    if (sidebar_->hasTab(kInfoTabId)) {
        sidebar_->setTabTitle(kInfoTabId, tr("sidebar.info"));
    }
    if (sidebar_->hasTab(kLogTabId)) {
        sidebar_->setTabTitle(kLogTabId, tr("sidebar.logs"));
    }
}

void TUIClientAgentIO::openFailedAppendComponents() {
    if (modal_ && !modal_->hasModal()) {
        auto overlay = std::make_shared<FailedComponentsOverlay>(ctx_);
        overlay->onClose([this] {
            modal_->popModal();
        });
        modal_->pushModal(overlay);
    }
    postRedraw();
}

void TUIClientAgentIO::openOverlay(
    int         kind,
    std::string title,
    std::string payload,
    std::string optionsJson,
    std::string ownerPlugin
) {
    // UI 线程调用 (适配器经 postToUi 投递)
    // 已有 overlay/核心弹窗时的策略由 options_json 的 `stack` 决定 (见 plan/overlays.h):
    // - 缺省 (stack=false): 替换当前 overlay (last-wins, 与接口注释一致)
    // - stack=true: 保留现有 overlay, 丢弃本次请求 (TUI 无排队语义, 记日志)
    const auto options = agentxx::client::OverlayOptions::fromJson(optionsJson);
    if (!modal_) {
        return;
    }
    if (modal_->hasModal() && options.stack) {
        XX_LOGW("[tui] open_overlay ignored (modal already open, stack=true)");
        return;
    }
    // 先建内容再顶掉旧弹窗：内容建不出来时当前界面保持不变
    const std::string owner = ownerPlugin;
    auto              overlay = createUniversalOverlay(
        ctx_,
        kind,
        title,
        payload,
        optionsJson,
        owner,
        [this, owner] {
            modal_->popModal();
            pluginUi_.overlayComponent.reset();
            // Esc/底栏关闭同样要撤销 overlay 区域的可见性 (插件定时器据此恢复暂停)
            pluginUi_.overlayOwnerPlugin.clear();
            pluginUiAdapter_->reportOverlayVisible(false);
            // 回传一次：管理器据此删掉登记，后续广播不再写这个已关闭的弹窗
            if (auto mgr = pluginManager_) {
                mgr->notifyOverlayDismissed(owner);
            }
        }
    );
    if (!overlay) {
        XX_LOGW("[tui] open_overlay failed: payload could not be built (kind {})", kind);
        return;
    }
    if (modal_->hasModal()) {
        modal_->popModal();
    }
    pluginUi_.overlayOwnerPlugin = owner;
    pluginUi_.overlayComponent   = std::dynamic_pointer_cast<agentxx::client::CustomOverlay>(overlay);
    // 打开时的那份内容是第一个版本 (与 ClientPluginManager 侧一致)
    pluginUi_.overlayRev = 1;
    modal_->pushModal(std::move(overlay));
    // overlay 已上屏: 关联区域视为可见 (插件可据 `is_visible` 决定是否刷新内容)
    pluginUiAdapter_->reportOverlayVisible(true);
    postRedraw();
}

void TUIClientAgentIO::updateOverlay(std::string plugin, std::string payload, uint64_t rev) {
    // UI 线程调用 (适配器经 postToUi 投递)
    auto overlay = pluginUi_.overlayComponent.lock();
    const bool onScreen = overlay && pluginUi_.overlayOwnerPlugin == plugin;
    if (!onScreen) {
        // 弹窗已经不在屏幕上：不要凭空打开一个新的，只把"已关闭"回传一次
        if (auto mgr = pluginManager_) {
            mgr->notifyOverlayDismissed(plugin);
        }
        return;
    }
    // 投递到 UI 线程的过程中可能已经上屏了更新的内容: 晚到的旧内容直接丢掉
    if (rev <= pluginUi_.overlayRev) {
        return;
    }
    pluginUi_.overlayRev = rev;
    overlay->setDocument(agentxx::client::overlayBlocksOf(payload));
    postRedraw();
}

void TUIClientAgentIO::closeOverlay() {
    // UI 线程调用 (适配器经 postToUi 投递)
    // 只关自己的弹窗：插件关自己的 overlay 时不能把设置页这类核心弹窗一起关掉
    auto overlay = pluginUi_.overlayComponent.lock();
    if (overlay && modal_ && modal_->activeModal() == overlay) {
        modal_->popModal();
    }
    pluginUi_.overlayComponent.reset();
    pluginUi_.overlayOwnerPlugin.clear();
    pluginUiAdapter_->reportOverlayVisible(false);
    postRedraw();
}

void TUIClientAgentIO::flushClosedModal() {
    if (!modal_) {
        return;
    }
    // 局部持有: onClose 会把模态从容器里移除
    auto active = modal_->activeModal();
    if (!active) {
        return;
    }
    auto* overlay = dynamic_cast<OverlayComponent*>(active.get());
    if (overlay != nullptr && overlay->closeRequested()) {
        overlay->flushClose();
    }
}

void TUIClientAgentIO::openSessionSelector() {
    if (!modal_ || modal_->hasModal()) {
        return;
    }
    // server-io 未就绪时 WireListSessions/WireSwitchSession 无法送达,
    // 会话列表将永远显示 loading; 提示用户等待连接完成
    if (ctx_.frameState && ctx_.frameState->connState != ConnState::Connected) {
        showToast(std::string(tr("toast.notReady")));
        postRedraw();
        return;
    }
    // 仅当前会话非运行状态时可切换: 轮次进行中切换会话会使 WireDelta/输入错投,
    // 请先停止当前会话 (Esc 或点击停止)
    // 提示以屏幕上方 toast 展示 (3 秒自动消失), 不插入消息列表
    const bool busy = (ctx_.frameState && ctx_.frameState->isStreaming)
                      || awaitingInterruptInput_.load(std::memory_order_acquire);
    if (busy) {
        showToast(std::string(tr("toast.stopToSwitch")));
        postRedraw();
        return;
    }
    // 请求服务端持久化会话列表首页 (WireSessionList 异步写回 sharedState);
    // 重置分页状态使弹窗先显示 loading; keyset 游标 beforeMs=0 表示从最新开始,
    // 仅取 kSessionListPageSize 条, 浏览到末尾时经 ctx.requestMoreSessions 续取
    sharedState_.mutate([](TUIRenderState& st) {
        st.sessionList.clear();
        st.sessionListLoaded      = false;
        st.sessionListHasMore     = false;
        st.sessionListLoadingMore = false;
        st.sessionListTotalCount  = 0;
    });
    requestSessionListPage(0, "", kSessionListPageSize);

    auto overlay = std::make_shared<SessionSelectorOverlay>(ctx_);
    overlay->onClose([this] {
        modal_->popModal();
    });
    overlay->onSelect([this](std::string sessionId) {
        switchToSession(std::move(sessionId));
    });
    overlay->onNewSession([this] {
        // 新建会话: 生成全新 sessionId 并切换 (无历史, 服务端回推空 Sync)
        const auto newThreadId = agentxx::client::generateUniqueSessionId();
        XX_LOGI("[tui] new session: {}", newThreadId);
        switchToSession(newThreadId);
    });
    // 会话改名: 发 rename_session, 结果经 onSessionRenameResult 写回
    overlay->onRename([this](std::string sessionId, std::string title) {
        const uint64_t reqId = requestRenameSession(sessionId, title);
        notePendingReply(
            reqId,
            PendingReply{PendingReplyKind::RenameSession, sessionId, title}
        );
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::openFilePickerOverlay() {
    if (!modal_ || modal_->hasModal()) {
        return;
    }
    // 获取当前模型多模态能力
    agentxx::agent::ModelCapabilityInfo cap;
    if (ctx_.frameState) {
        cap = ctx_.frameState->currentModelCapability();
    }
    if (!cap.hasMultimodalInput()) {
        showToast(std::string(tr("toast.attachNotSupported")));
        postRedraw();
        return;
    }
    // 检查附件数量限制
    if (inputBar_ && inputBar_->attachments().size() >= agentxx::agent::kMaxAttachmentsPerMessage) {
        showToast(std::string(tr("toast.attachLimit")));
        postRedraw();
        return;
    }

    auto overlay = std::make_shared<FilePickerOverlay>(ctx_, cap);
    overlay->startInitialScan();
    overlay->onClose([this] {
        modal_->popModal();
    });
    overlay->onSelectAttachment([this](agentxx::agent::MediaAttachment att) {
        if (inputBar_) {
            inputBar_->addAttachment(std::move(att));
        }
        postRedraw();
    });
    modal_->pushModal(overlay);
    postRedraw();
}

void TUIClientAgentIO::switchToSession(std::string newThreadId) {
    if (newThreadId.empty() || newThreadId == currentSessionId()) {
        return;
    }
    const std::string oldThreadId = currentSessionId();
    XX_LOGI("[tui] switching session: {} -> {}", oldThreadId, newThreadId);
    setCurrentSessionId(newThreadId);
    // 更新组件共享上下文: 状态栏/会话弹窗据此标记 current 会话
    ctx_.sessionId = newThreadId;
    // 注意: TUI 不持有 Session (属于 host 端点线程), 切换后服务端回推
    // 新会话的尾窗同步 + 模型 + 上下文统计 (session_focus 处理路径),
    // 客户端界面 (消息历史/模型名/上下文统计) 随之整体更新
    // 清理上一会话遗留的消息列表吸附/中断 UI 状态;
    // 消息历史由服务端回推的完整 Sync 整体替换 (onSync)
    if (messageList_) {
        messageList_->setStickToBottom(true);
        messageList_->clearInterruptUiState();
        // 上一会话遗留的分页屏遮/看门狗随会话切换作废
        messageList_->setScrollSuspended(false);
        resetHistoryScrollSuspension();
    }
    awaitingInterruptInput_.store(false, std::memory_order_release);
    // 清理上一会话遗留的排队输入与上下文弹窗数据 (正常路径下切换前
    // isStreaming == false 时排队输入已清空, 此处补充防御), 避免串扰新会话;
    // 保持当前选定模型不变 (不随会话切换自动重置), 记录为新会话的 pendingModel
    std::string currentModel;
    sharedState_.mutate([&](TUIRenderState& st) {
        // 历史窗口与队列镜像随会话切换作废 (旧会话的迟到响应/快照据此被丢弃)
        st.history.resetForSession(newThreadId);
        st.queue.clear();
        st.pendingInputs.clear();
        st.contextMessages.reset();
        // 新会话标题随 session_focus 的 reply.data 到达; 先清空避免显示旧标题
        st.sessionTitle.clear();
        currentModel = st.cachedModelName;
        if (!currentModel.empty()) {
            st.pendingModel = currentModel;
        }
    });
    // 会话切换 = 取消关注旧会话 + 关注新会话 (一条连接看多个会话, 不重连);
    // 新会话的尾窗条数与本地 TUI 首次关注时一致
    if (transport_) {
        (void)requestSessionUnfocus(oldThreadId);
        (void)requestSessionFocus(
            newThreadId,
            static_cast<int32_t>(kHistoryPageSize),
            TUISettings::instance().languageCode()
        );
        if (!currentModel.empty()) {
            (void)requestSelectModel(newThreadId, currentModel);
        }
    }
    postRedraw();
    // 通知事件接收器: 会话切换 (post 到 client io 线程)
    {
        auto self = shared_from_this();
        asio::post(ex_, [self, tid = newThreadId]() mutable {
            self->emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
                sink.onSessionSwitched(tid);
            });
        });
    }
}

void TUIClientAgentIO::toggleFullAuth() {
    const bool next = !(ctx_.frameState && ctx_.frameState->fullAuthorized);
    // 乐观更新本地界面: 按钮即刻切换 (服务端应用后经 permission_state
    // 广播真实状态, 二者一致)
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.fullAuthorized              = next;
    }
    if (transport_) {
        agentxx::agent::WirePermissionSet set;
        set.agentId  = agentId();
        set.fullAuth = next;
        set.reqId    = nextReqId();
        sendToPeer(std::move(set));
    }
    uiToast(next ? std::string{tr("toast.fullAuthOn")} : std::string{tr("toast.fullAuthOff")}, 0);
    postRedraw();
}

} // namespace agentxx::client
