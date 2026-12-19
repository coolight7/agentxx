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

namespace agentxx::client {

using namespace ftxui;

namespace {

/// 本地行 id: 客户端自造的行统一带 `local_` 前缀 (agent 的消息级 op 永不命中它们)
std::string nextLocalRowId(TUIRenderState& st, std::string_view kind) {
    return fmt::format("local_{}_{}", kind, ++st.localRowSeq);
}

/// 单行版本: 一条行的初始折叠状态 (规则与限制见 [foldLongUserMessages])
void foldLongUserMessage(TUIMessage& row) {
    if (row.role != TUIMessage::Role::User) {
        return;
    }
    if (row.id.starts_with(agentxx::agent::kLocalRowIdPrefix)) {
        return; // 本地行: 创建时已定好, 不在这里改写 (可能被上一帧快照共享)
    }
    if (shouldCollapseUserMessage(row.text)) {
        row.collapsed = true;
    }
}

/// 用户消息的初始折叠状态 (TUI 收到消息时判定一次; 判据见 tui_state.h 的
/// [shouldCollapseUserMessage])
///
/// 应用时机只能是行**刚由副本创建**的那一刻 (插入/同步/补拉/分页前插):
/// 此时行对象由副本独占 (还没有帧快照引用它), 直接改写安全; 之后用户点击
/// 产生的展开/折叠状态也不会再被覆盖。
/// - 本地行 (`local_` 前缀) 跳过: 它们可能被上一帧快照共享 (onSync 整体替换时
///   被搬到新状态里), 改写会与 UI 线程竞争; 本地用户行在创建时就已按同一
///   规则定好初始状态
void foldLongUserMessages(
    const std::vector<std::shared_ptr<TUIMessage>>& rows,
    size_t                                          begin,
    size_t                                          end
) {
    end = std::min(end, rows.size());
    for (size_t i = begin; i < end; ++i) {
        if (rows[i]) {
            foldLongUserMessage(*rows[i]);
        }
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 析构
// ---------------------------------------------------------------------------

TUIClientAgentIO::TUIClientAgentIO(
    asio::any_io_executor ex,
    std::string           sessionId,
    TUITheme              theme
) :
    theme_(theme),
    sessionId_(std::move(sessionId)),
    ex_(ex),
    inputChannel_(std::make_shared<LineChannel>(ex, 64)),
    logSink_(std::make_shared<TUILogSink>()) {
    clientDeviceId_ = utilxx::getDeviceId();
    // 注意: TUI 是纯 client 端点, 不持有 AgentContext/Session (属于 server-io
    // 线程); 模型名/上下文统计等所有 agent 侧信息均经 Wire 消息 (WireModelInfo /
    // WireContextStats) 由服务端推送获取, cachedModelName 初始为空,
    // 收到 WireModelInfo 后更新 (调用方在连接建立后发送 WireGetModel 请求)
}

TUIClientAgentIO::~TUIClientAgentIO() {
    stop();
}

// ---------------------------------------------------------------------------
// postRedraw / enqueueUiAction
// ---------------------------------------------------------------------------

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
    if (!toastTimer_) {
        toastTimer_ = std::make_shared<asio::steady_timer>(ex_);
    }
    // 取消上一次挂起的等待 (连续提示时以最后一次为准重新计时)
    toastTimer_->cancel();
    toastTimer_->expires_after(kToastDuration);
    // 回调仅触发重绘, 不写 UI 状态 (toastText_ 为 UI 线程独占, 无锁);
    // 超时清除由 UI 线程下一帧渲染时执行, 避免跨线程数据竞争
    toastTimer_->async_wait([this](utilxx_base::AsioErrorCode ec) {
        if (!ec) {
            postRedraw();
        }
    });
}

// ---------------------------------------------------------------------------
// 插件适配器接口 (TuiPluginAdapter 调用; 任意线程安全)
// ---------------------------------------------------------------------------

void TUIClientAgentIO::uiToast(std::string text, int level) {
    (void)level; // 一期统一样式; 后续可按级别着色
    // toastText_/toastShownAt_ 为 UI 线程独占, 投递到 UI 线程执行
    enqueueUiAction([this, text = std::move(text)]() {
        showToast(std::move(text));
    });
}

void TUIClientAgentIO::sendPluginUserInput(std::string text) {
    if (text.empty()) {
        return;
    }
    // 与用户输入同排队语义 (见 start() 中 inputCfg.onSend 的分支逻辑):
    // - 中断等待输入: 直接投递到输入通道 (由中断流程处理)
    // - 未连接 (Connecting/Failed): 进待发送队列
    // - 流式中: 进待发送队列 (轮次结束后分发)
    // - 空闲: 立即发送
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (awaitingInterruptInput_.load(std::memory_order_acquire)) {
            // 先吸附底部再追加: 追加触发的本地条数清理检查据此判定"用户正跟随
            // 最新内容" (见 [applyLocalTrimCheck])
            enqueueUiAction([this]() {
                if (messageList_) {
                    messageList_->setStickToBottom(true);
                }
            });
            auto localUser = TUIMessage::makeText(TUIMessage::Role::User, text);
            localUser.id   = nextLocalRowId(st, "input");
            // 长输入先折叠展示 (与 agent 下发的用户行同一规则; 见 pushLocalRowLocked)
            localUser.collapsed = shouldCollapseUserMessage(text);
            pushLocalRowLocked(st, std::move(localUser));
            inputChannel_->async_send(
                utilxx_base::AsioErrorCode{},
                std::move(text),
                [](utilxx_base::AsioErrorCode) {}
            );
            return; // 中断输入不触发事件接收器 (属于中断响应, 非用户消息)
        }
        if (st.connState != ConnState::Connected) {
            XX_LOGW("[tui] sendPluginUserInput dropped: server-io not connected");
            return;
        }
        sendUserInputLocked(st, std::move(text)); // 内部通知事件接收器
    }
    postRedraw();
}

bool TUIClientAgentIO::sendPluginDataUp(const std::string& topic, const std::string& json) {
    // client io 线程调用 (adapter); 未连接时 sendToPeer 丢弃并记日志
    if (!transport_ || !transport_->alive()) {
        XX_LOGW("[tui] sendPluginDataUp dropped (no transport): {}", topic);
        return false;
    }
    agentxx::agent::WirePluginDataUp up;
    up.topic = topic;
    up.data  = json;
    sendToPeer(std::move(up));
    return true;
}

void TUIClientAgentIO::sendBroadcastWatch(
    const std::vector<std::string>& watch,
    const std::vector<std::string>& unwatch
) {
    if (watch.empty() && unwatch.empty()) {
        return;
    }
    if (!transport_ || !transport_->alive()) {
        // 未连接: 不发也不报错 (重连后 onReady 会重发整个集合)
        return;
    }
    agentxx::agent::WireBroadcastWatch msg;
    msg.watch   = watch;
    msg.unwatch = unwatch;
    sendToPeer(std::move(msg));
}

void TUIClientAgentIO::notifyUserInputSent(const std::string& sessionId, const std::string& text) {
    // 事件接收器回调须在 client io 线程 (ClientEventSink 约定):
    // - 本函数可能被 client 线程 (sendUserInputLocked ← dispatchNextPendingInput)
    //   或 UI 线程 (inputCfg.onSend) 调用; 统一 post 到 io 线程执行
    //   (低频事件, post 延迟一个事件循环 tick 可接受)
    auto self = shared_from_this();
    asio::post(ex_, [self, tid = sessionId, t = text]() mutable {
        self->emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
            sink.onUserInput(tid, t);
        });
    });
}

void TUIClientAgentIO::reportSidebarRegionVisibility() {
    auto mgr = pluginManager_;
    if (!mgr || !sidebar_) {
        return;
    }
    bool panelActive = false;
    // 面板: 只有当前激活 tab 的内容被渲染 (其余"不可见" → 关联定时器暂停)
    if (auto uiSnap = mgr->uiContentSnapshot()) {
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotPanel)) {
            const bool active = sidebar_->isTabActive(content->id);
            mgr->reportRegionVisible(content->id, active);
            panelActive = panelActive || active;
        }
        // Info 段落: 侧边栏 Info tab 激活时整体可见
        const bool infoVisible = sidebar_->isTabActive(kInfoTabId);
        for (const auto& content : uiSnap->contentsOn(agentxx::plugin::kClientUiSlotInfo)) {
            mgr->reportRegionVisible(content->id, infoVisible);
        }
    }
    // 面板打开才请插件生成内容（关掉后撤下）；没有面板 tab 被激活时一并撤下
    syncPluginPanelSlotMount(panelActive);
}

void TUIClientAgentIO::syncPluginPanelSlotMount(bool mounted) {
    if (pluginPanelSlotMounted_ == mounted) {
        return;
    }
    pluginPanelSlotMounted_ = mounted;
    auto mgr                = pluginManager_;
    if (!mgr) {
        return;
    }
    // 管理器把调用投到 client io 线程（内容运行时只在那边用）
    if (mounted) {
        mgr->attachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    } else {
        mgr->detachUiSlot(agentxx::plugin::kClientUiSlotPanel);
    }
}

void TUIClientAgentIO::refreshRenderContext() {
    ctx_.state      = &sharedState_;
    ctx_.frameState = sharedState_.readSnapshot();
    if (ctx_.frameState) {
        // client 插件 UI 注册表快照 (命令/快捷键/动作绑定/工具消息装饰; 渲染期无锁读)
        ctx_.frameState->pluginRegistry
            = pluginManager_ ? pluginManager_->uiRegistrySnapshot() : nullptr;
        // 声明式界面快照 (状态栏 / 面板 / Info 段落的内容)
        ctx_.frameState->uiContent
            = pluginManager_ ? pluginManager_->uiContentSnapshot() : nullptr;
    }
}

void TUIClientAgentIO::reportOverlayVisible(bool visible) {
    auto mgr = pluginManager_;
    if (!mgr) {
        return;
    }
    mgr->reportRegionVisible(std::string{AGENTXX_CLIENT_OVERLAY_OWNER}, visible);
}

void TUIClientAgentIO::addPluginPanelTab(const std::string& id, const std::string& title) {
    // UI 线程调用 (适配器经 postToUi 投递); sidebar_ 为 UI 线程独占组件
    if (!sidebar_ || sidebar_->hasTab(id)) {
        return;
    }
    sidebar_->addTab(id, title, [this, id]() {
        return renderPluginPanel(id);
    });
    postRedraw();
}

void TUIClientAgentIO::removePluginPanelTab(const std::string& id) {
    // UI 线程调用 (适配器经 postToUi 投递); sidebar_ 为 UI 线程独占组件
    if (!sidebar_) {
        return;
    }
    sidebar_->removeTab(id);
    // 内容已不存在: 连同它的渲染缓存一起释放 (元素与 markdown 渲染器)
    uiContentCache_.erase(std::string{agentxx::plugin::kClientUiSlotPanel} + "|" + id);
    pluginContentFrameValues_.erase(std::string{agentxx::plugin::kClientUiSlotPanel} + "|" + id);
    postRedraw();
}

const UiContentRender& TUIClientAgentIO::pluginContentRender(
    const agentxx::plugin::ClientUiContentView& content,
    int                                         width,
    const agentxx::plugin::ClientUiRegistry*    registry
) {
    // 缓存键: 插槽 + 内容 id (同一短名可能同时出现在面板与 Info 两个插槽上)
    const std::string contentKey = content.slot + "|" + content.id;

    UiContentKey inputs;
    inputs.rev         = content.rev;
    // 文档变了（同版本但引用到的值变了）也要重建：快照按值记忆化，
    // 同一份输入是同一个文档版本（不用指针，地址会被新文档重用）
    inputs.documentVersion = content.documentVersion;
    inputs.width       = width;
    inputs.uiVersion   = uiContentVersion_;
    inputs.registry    = registry;
    // 表单状态版本要在判定缓存前读: 用户改了控件值/勾选/选中项或焦点移动,
    // 下一帧就要按新状态重建 (控件值由主程序维护, 内容版本不会因此变化)
    const auto formIt  = pluginForms_.find(content.id);
    inputs.formVersion = (formIt == pluginForms_.end()) ? 0 : formIt->second.state.version;
    // 有每帧值的内容每帧重建一次: 否则值定格在构建时的那一帧
    const auto framesIt = pluginContentFrameValues_.find(contentKey);
    if (framesIt != pluginContentFrameValues_.end() && framesIt->second) {
        inputs.frame = ++pluginContentFrameSerial_;
    }

    return uiContentCache_.get(contentKey, inputs, [&](UiContentRender& out) {
        // 表单状态: 按最新描述初始化并保留用户已编辑的值 (含控件状态清理)
        static const std::vector<pluginxx::ui::Item> kNoBlocks;
        const std::vector<pluginxx::ui::Item>& blocks
            = content.document ? content.document->blocks : kNoBlocks;
        auto& form = formFor(content.id, content.plugin, blocks);
        // 记下这份内容要不要每帧重建 (下一次求缓存键时用)
        pluginContentFrameValues_[contentKey] = pluginxx::ui::hasPerFrameValues(form.items);

        agentxx::client::UiRenderCtx rc;
        rc.theme            = &theme_;
        rc.width            = width;
        rc.indent           = 0;
        rc.plugin           = content.plugin;
        rc.ownerId          = content.id;
        rc.registry         = registry;
        rc.form             = &form.state;
        rc.collapseExpanded = [this, ownerId = content.id](const std::string& id, bool defaultValue) {
            return collapseExpanded(ownerId, id, defaultValue);
        };

        agentxx::client::UiRenderResult res;
        renderItems(form.items, rc, res);

        size_t lines = 0;
        out.builders = std::move(res.builders);
        out.items.reserve(res.rows.size());
        for (auto& row : res.rows) {
            lines += std::max<size_t>(1, row.lines);
            ScrollItem item;
            item.element = std::move(row.element);
            item.hits    = std::move(row.regions);
            out.items.push_back(std::move(item));
        }
        // 上报可用尺寸: 值变化时主程序向插件投递 UI_LAYOUT 事件 (插件按宽度重排)。
        // 只在重建时上报 —— 尺寸由内容与宽度决定, 两者都在缓存键里。
        if (auto mgr = pluginManager_) {
            mgr->reportRegionSize(content.id, width, static_cast<int>(lines));
        }
    });
}

std::vector<ScrollItem> TUIClientAgentIO::renderPluginPanel(const std::string& panelId) {
    // UI 线程调用 (侧边栏 tab render 回调); 读取注册表快照 (短锁拷贝 shared_ptr)
    // 内容渲染统一走共享组件层 (ui_components.h): 面板与 Info 段落/装饰/overlay/
    // 中断内容块使用同一实现, 新增组件只需改那一处
    auto mgr = pluginManager_;
    if (!mgr) {
        return {};
    }
    auto reg = mgr->uiRegistrySnapshot();
    // 内容来源: 声明式注册表 (面板 tab 按同一个内容 id 建)
    std::shared_ptr<const agentxx::plugin::ClientUiSnapshot> uiSnap = mgr->uiContentSnapshot();
    const agentxx::plugin::ClientUiContentView* content
        = uiSnap ? uiSnap->contentOf(agentxx::plugin::kClientUiSlotPanel, panelId) : nullptr;
    if (content == nullptr) {
        return {};
    }

    // 可用宽度: 内容区宽度 (已扣除侧边栏内边距与滚动条占位)
    int avail = 0;
    if (sidebar_) {
        if (auto* scroll = sidebar_->contentScrollable(); scroll != nullptr) {
            avail = scroll->contentWidth();
        }
    }
    if (avail <= 0) {
        avail = sidebar_ ? sidebar_->width() - 4 : 40;
    }

    // 复制一份子项: 元素指针是与缓存共用的同一批 (元素本身不重建), 滚动容器的
    // 高度缓存因此保持有效
    return pluginContentRender(*content, avail, reg.get()).items;
}

// ---------------------------------------------------------------------------
// 复制鼠标选中的文本
// ---------------------------------------------------------------------------

bool TUIClientAgentIO::copySelectionToClipboard() {
    std::shared_ptr<ScreenInteractive> s;
    {
        std::lock_guard<std::mutex> lock(screenMutex_);
        s = screen_;
    }
    if (!s) {
        return false;
    }
    // GetSelection(): 返回上一次绘制帧中累积的选中文本 (FTXUI 在每帧
    // Render 时按当前 Selection 收集各文本节点选中的部分);
    // TUI 为全屏模式, selection 坐标为屏幕绝对坐标, 无需校正
    const std::string text = s->GetSelection();
    if (text.empty()) {
        return false;
    }
    const bool ok = agentxx::client::copyTextToSystemClipboard(text);
    if (ok) {
        showToast(trf("toast.copied", text.size()));
    } else {
        showToast(std::string(tr("toast.copyFailed")));
    }
    postRedraw();
    return true;
}

// ---------------------------------------------------------------------------
// start / stop
// ---------------------------------------------------------------------------

void TUIClientAgentIO::start() {
    running_ = true;
    if (logSink_) {
        utilxx_base::LogDispatcher::instance().addSink(logSink_);
    }

    uiThread_ = std::thread([this]() {
        auto screen = std::make_shared<ScreenInteractive>(ScreenInteractive::Fullscreen());
        {
            std::lock_guard<std::mutex> lock(screenMutex_);
            screen_ = screen;
        }

        // 构建组件共享上下文
        ctx_.state      = &sharedState_;
        ctx_.frameState = sharedState_.readSnapshot();
        ctx_.postRedraw = [this] {
            postRedraw();
        };
        // 历史分页回调: MessageListComponent 滚动接近窗口顶部时触发
        // (requestOlderHistory 内部做请求去重与边界判断; sendToPeer 经
        // transport 写队列投递, 线程安全)
        ctx_.requestMoreHistory = [this] {
            requestOlderHistory();
        };
        // 会话列表分页回调: SessionSelectorOverlay 选择项接近已加载列表末尾时
        // 触发预取下一页 (requestNextSessionListPage 内部做请求去重与边界判断)
        ctx_.requestMoreSessions = [this] {
            requestNextSessionListPage();
        };
        // 会话改名回调: 弹窗内确认改名后发送 WireRenameSession, 结果经
        // onSessionRenameResult 写回列表标题/提示
        ctx_.renameSession = [this](std::string sessionId, std::string title) {
            const uint64_t reqId = requestRenameSession(sessionId, title);
            notePendingReply(
                reqId,
                PendingReply{PendingReplyKind::RenameSession, sessionId, title}
            );
        };
        ctx_.requestServerListDir
            = [this](
                  std::string                                      path,
                  std::vector<std::string>                         allowedExtensions,
                  std::function<void(const ServerListDirResult&)> callback
              ) {
                  requestServerListDir(
                      std::move(path),
                      std::move(allowedExtensions),
                      std::move(callback)
                  );
              };
        ctx_.showToast = [this](std::string msg) {
            showToast(std::move(msg));
        };
        ctx_.theme          = &theme_;
        ctx_.sessionId      = currentSessionId();
        ctx_.remoteUrl      = remoteUrl_;
        ctx_.dataDir        = dataDir_;
        ctx_.workDir        = workDir_;
        ctx_.clientDeviceId = clientDeviceId_;
        ctx_.serverDeviceId = serverDeviceId_;
        ctx_.serverWorkDir  = serverWorkDir_;
        ctx_.pluginManager  = pluginManager_;
        // 注意: 不设置 ctx_.session —— TUI 不持有 Session (属于 server-io 线程),
        // 上下文统计经 WireContextStats → onContextStats → sharedState_ 更新,
        // 状态栏等组件从 frameState 读取 (见
        // [status_bar.cpp](/agent/client/src/io/tui/components/status_bar.cpp))

        // 创建组件
        messageList_ = std::make_shared<MessageListComponent>(ctx_);
        // 连接失败 banner 的 [重试] 按钮: 点击重新发起连接 (同 requestRetry)
        messageList_->setOnRetryClick([this] {
            requestRetry();
        });
        statusBar_ = std::make_shared<StatusBarComponent>(
            ctx_,
            // 状态栏点击动作 (与 F2/F3/F4 快捷键同一实现)
            StatusBarComponent::Config{
                .onModelClick =
                    [this] {
                        openModelSelector();
                    },
                .onSessionsClick =
                    [this] {
                        openSessionSelector();
                    },
                .onSettingsClick =
                    [this] {
                        openSettings();
                    },
            }
        );
        sidebar_ = std::make_shared<SidebarComponent>(ctx_);

        // tabs 竖向列表的常驻标签: Info/Logs 始终显示 (对应 tab 未创建时点击经
        // ensure 回调创建并激活; 已激活再点一次取消激活隐藏内容区)
        // 标题随界面语言变化 (语言切换时经 refreshLanguage 重新设置)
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

        InputComponent::Config inputCfg;
        inputCfg.onSend = [this](
                              std::string                                  text,
                              std::vector<agentxx::agent::MediaAttachment> attachments
                          ) -> bool {
            // ---- 插件命令拦截 (UI 线程) ----
            // 输入以 "/" 开头且匹配插件注册的命令时, 拦截并投递到 client io
            // 线程执行命令回调 (execute 返回动作 JSON, 由主程序解释执行);
            // 未命中命令照常作为普通消息发送
            if (pluginManager_ && !text.empty() && text[0] == '/') {
                const auto spacePos = text.find(' ');
                const auto cmdName  = text.substr(
                    1,
                    spacePos == std::string::npos ? std::string::npos : spacePos - 1
                );
                if (!cmdName.empty() && pluginManager_->hasCommand(cmdName)) {
                    // 参数: 剩余部分整体作为 {"text": "..."} 传入 (语义由插件定义)
                    std::string argsText
                        = spacePos == std::string::npos ? std::string{} : text.substr(spacePos + 1);
                    utilxx_base::Json args = utilxx_base::Json::object();
                    args["text"]           = argsText;
                    pluginManager_->postCommandInvocation(cmdName, args.dump());
                    return true;
                }
            }
            std::lock_guard<std::mutex> lock(sharedState_.mutex());
            auto&                       st = sharedState_.mutableState();
            if (awaitingInterruptInput_.load(std::memory_order_acquire)) {
                // 先吸附底部再追加 (本回调已在 UI 线程): 追加触发的本地条数
                // 清理检查据此判定"用户正跟随最新内容"
                messageList_->setStickToBottom(true);
                auto localUser = TUIMessage::makeText(TUIMessage::Role::User, text);
                localUser.id   = nextLocalRowId(st, "input");
                // 长输入同 agent 下发的用户行一样先折叠展示 (本地行不经过
                // foldLongUserMessages, 在这里按同一规则定初始状态)
                localUser.collapsed = shouldCollapseUserMessage(text);
                pushLocalRowLocked(st, std::move(localUser));
                inputChannel_->async_send(
                    utilxx_base::AsioErrorCode{},
                    std::move(text),
                    [](utilxx_base::AsioErrorCode) {}
                );
                return true;
            } else if (st.connState != ConnState::Connected) {
                // server-io 未初始化完成前不允许发送消息, 且不清空输入框
                showToast(std::string(tr("toast.notReady")));
                postRedraw();
                return false;
            } else {
                sendUserInputLocked(st, std::move(text), std::move(attachments));
                return true;
            }
        };
        inputCfg.isAwaitingInterrupt = [this] {
            return awaitingInterruptInput_.load(std::memory_order_acquire);
        };
        inputCfg.isStreaming = [this] {
            return ctx_.frameState && ctx_.frameState->isStreaming;
        };
        inputCfg.canAttach = [this] {
            if (!ctx_.frameState) {
                return false;
            }
            return ctx_.frameState->currentModelCapability().hasMultimodalInput();
        };
        inputCfg.onOpenAttachPicker = [this] {
            openFilePickerOverlay();
        };
        // 待发队列计数点击 → 打开待发送队列弹窗 (清空 / 删除 / 展开)
        inputCfg.onOpenPendingQueue = [this] {
            auto overlay = std::make_shared<PendingInputsOverlay>(ctx_);
            overlay->onClear([this] {
                if (transport_) {
                    sendSessionRequest(agentxx::agent::WireClearMessageQueue{});
                }
            });
            overlay->onDeleteItem([this](std::string itemId) {
                if (transport_) {
                    agentxx::agent::WireRemoveQueueItem remove;
                    remove.itemId = std::move(itemId);
                    sendSessionRequest(std::move(remove));
                }
            });
            overlay->onClose([this] {
                modal_->popModal();
            });
            modal_->pushModal(overlay);
            postRedraw();
        };
        // 待发队列 [立即发送] → 中断当前轮次并让队列下一条立即执行
        inputCfg.onRunNextPending = [this] {
            if (transport_) {
                sendSessionRequest(agentxx::agent::WireInterruptAndRunNext{});
            }
            postRedraw();
        };
        inputBar_ = std::make_shared<InputComponent>(ctx_, std::move(inputCfg));

        // 屏幕足够宽时默认展开信息侧边栏
        // (Info/Logs 标签无论如何都常驻显示于 tabs 竖向列表)
        if (Terminal::Size().dimx >= kInfoSidebarMinWidth) {
            ensureInfoSidebarTab();
        }

        // 侧边栏底部 [Menu] 按钮与 Info 侧边栏 [view] 按钮属于 shell 级动作
        // (跨组件, 动作实现需要访问 transport/modal): 渲染期登记到 shellHits_,
        // 点击由全局鼠标事件经 handleShellHit 分发 (见下方 CatchEvent)

        // 主布局: Stacked 让子组件接收事件, Renderer 组合渲染
        auto       stacked = Container::Stacked({messageList_, sidebar_, inputBar_, statusBar_});
        const bool collectFrameStats = agentxx::agent::AgentConfigStatic::benchmarkEnabled();
        auto       mainRenderer      = Renderer(stacked, [&]() -> Element {
            // 帧统计只在启用 [AgentConfigStatic::enableBenchmark] 时采集:
            // 关闭时 (正常使用) 不读时钟、不累加计数, 渲染路径零额外开销
            const auto frameBegin = collectFrameStats ? std::chrono::steady_clock::now()
                                                                 : std::chrono::steady_clock::time_point{};
            // 控制台状态自检 (见 util/console_state.h): 工具子进程 (`chcp` 等)
            // 会改掉共享控制台的输出代码页/控制台模式 —— 一旦被改, 本 TUI 的
            // UTF-8 输出会整屏乱码, 且列宽假设失效导致画面逐帧错位、底部累积
            // 空白 (看起来像最新消息间距异常)。改动过就现场改回来, 并先清屏 +
            // 回原点让本帧重新对齐 (FTXUI 的帧首定位是相对上移, 错位后只能靠
            // 全清恢复)。正常运行时只多一次 GetConsoleOutputCP 查询。
            // 只在真正写回成功 (needResync) 时清屏: 写不回去时自检器会停止重试,
            // 不会每帧清屏闪烁。
            if (const auto consoleFix = consoleStateGuard_.check(); consoleFix.needResync) {
                std::cout << consoleRealignSequence() << std::flush;
                // 日志限频: 首次 + 每 100 次记一条 (脚本里反复 chcp 时不刷屏)
                if (consoleStateRepairCount_++ % 100 == 0) {
                    XX_LOGW(
                        "[tui] console state was changed by another process (output code page={}, console mode rewritten={}), "
                        "restored UTF-8 and redrew the screen; a child process inheriting the console can change the shared state "
                        "(total {} times)",
                        consoleFix.previousOutputCodePage,
                        consoleFix.modeRepaired,
                        consoleStateRepairCount_
                    );
                }
            }
            // 本帧状态快照 + client 插件 UI 注册表快照 (渲染期无锁读)
            refreshRenderContext();
            // 本帧终端尺寸: 同帧内所有组件读同一尺寸 (避免帧中途 resize 造成布局错位),
            // 且每帧只查询一次 (Terminal::Size 在 Linux 上是 ioctl)
            ctx_.refreshFrameSize();
            // 插件展示区域可见性上报 (面板/Info 段落: 供 is_visible 与"不可见时
            // 暂停的定时器"门控; 管理器按值变化去重, 无变化时零开销)
            reportSidebarRegionVisibility();
            // 命中表: 每帧重建 (渲染期登记, 仅存本帧真正渲染出来的可点项;
            // 缩放/滚动/伸缩/隐藏导致坐标与可见性每帧变动)
            shellHits_.beginFrame();

            auto mainWidget = vbox({
                messageList_->Render() | flex,
                inputBar_->Render(),
                statusBar_->Render(),
                text(" "),
            });

            // 侧边栏 tabs 竖向列表常驻显示 (Info/Logs 固定标签),
            // 故始终参与布局; 无激活 tab 时其内容区自动隐藏、仅显示列表
            Element body = hbox({
                mainWidget | flex,
                sidebar_->Render(),
            });
            // toast 提示不在此叠加: 它在模态层之上 (见 applyToastOverlay) ——
            // 弹窗打开时主界面整棵树不参与渲染, 画在这里会被弹窗盖住
            auto rendered = body | bold | bgcolor(theme_.backgroundColor);
            // 帧统计: 组件树构建耗时 (不含终端输出), 供性能基准/诊断读取
            if (collectFrameStats) {
                recordFrameStats(std::chrono::steady_clock::now() - frameBegin);
            }
            return rendered;
        });

        // 模态容器: 主布局 + 弹窗层
        // 背景色用 surfaceScrimColor: 弹窗打开时铺满屏幕, 衬托弹窗表面
        modal_ = ModalContainer::Create(mainRenderer);
        modal_->setBgColor(theme_.surfaceScrimColor);

        // 根组件: 模态层之上再叠一层 toast 提示
        // 提示不能画在主界面里 —— 弹窗打开时主界面整棵树不参与渲染 (见
        // ModalContainer), 提示会被弹窗盖住 (如设置弹窗里点"检查更新"的进行中
        // 与结果提示); 叠在模态层之上后任何界面状态下提示都可见
        auto root = Renderer(modal_, [this]() -> Element {
            return applyToastOverlay(modal_->Render());
        });

        // 全局快捷键 + 鼠标 (F2/F3/F4/F12/Escape/点击): 组件未处理的事件到此处理
        auto handler = CatchEvent(root, [&](Event event) -> bool {
            // 全局退出快捷键: 优先处理, 弹窗打开时也放行 (否则模态期间 Ctrl+C 被
            // 弹窗 OnEvent 无条件处理, 无法退出程序)
            if (event == Event::CtrlC) {
                running_ = false;
                // 关闭 transport 以打断可能阻塞中的 connect/重连/recv 循环,
                // 使主协程能尽快走到退出分支 (尤其远程模式 server 不可达时 connect 会无限重连)
                if (transport_) {
                    transport_->close();
                }
                screen->Exit();
                return true;
            }
            // 鼠标事件: 拖选跟踪在任何状态下生效 (弹窗内文本同样支持拖选复制)
            if (event.is_mouse()) {
                const auto& mouse = event.mouse();
                // ---- 拖选跟踪 (松开即复制) ----
                // Windows Terminal 等终端会拦截 Ctrl+Insert 作为终端复制 (不转发给
                // 应用), 故以"左键按下并拖动后松开"作为主要复制入口:
                // - Pressed:   记录按下 (单击判定起点)
                // - Moved:     SGR 拖动事件仅在按键按下并移动时上报, 出现即视为拖选
                // - Released:  发生过拖动 -> 自动复制选中文本 (GetSelection 取上一
                //               绘制帧累积的选择, 已含本次拖动终点) + toast 提示
                // - 单击 (无拖动): 不复制, 保持原有的点击交互 (按钮/折叠/拖拽条等)
                if (mouse.button == Mouse::Left) {
                    if (mouse.motion == Mouse::Pressed) {
                        mouseDown_    = true;
                        mouseDragged_ = false;
                    } else if (mouse.motion == Mouse::Moved) {
                        if (mouseDown_) {
                            mouseDragged_ = true;
                        }
                    } else if (mouse.motion == Mouse::Released) {
                        const bool wasDrag = mouseDragged_;
                        mouseDown_         = false;
                        mouseDragged_      = false;
                        if (wasDrag) {
                            // 拖选松开即复制 (无选中文本时该函数自己跳过, 不弹提示)
                            copySelectionToClipboard();
                            // 清除选中高亮: 懒加载列表跳过 FTXUI 每帧
                            // ComputeRequirement, Text 节点的选中反色不会
                            // 自动复位, 需显式清除 (见 resetSelectionHighlight)
                            if (messageList_) {
                                messageList_->clearSelectionHighlight();
                            }
                            if (sidebar_) {
                                sidebar_->clearSelectionHighlight();
                            }
                            // 拖选释放一律拦截事件: 不应触发下方按钮/折叠点击;
                            // 返回 true 后 FTXUI 会清空选择状态 (弹窗内容同样走这里),
                            // 因此补一次重绘让高亮随本帧消失
                            postRedraw();
                            return true;
                        }
                    }
                }
                // 模态弹窗打开时: 主界面不可见 (命中 box 为残留值), 跳过主界面
                // 按钮点击检测, 事件交予弹窗组件处理
                if (modal_->hasModal()) {
                    return false;
                }
                if (mouse.button == Mouse::Left && mouse.motion == Mouse::Released) {
                    // shell 级按钮 (Info 侧边栏 [view] / Logs 底部 [Menu]):
                    // 由渲染期登记的命中表定位, 未渲染的按钮不在表中
                    if (const auto* hit = shellHits_.findClick(mouse)) {
                        handleShellHit(hit->payload.id);
                        return true;
                    }
                    // 插件注册的本地渲染器与通用动作派发, 见 [ClientPluginManager]
                    if (handleSidebarRegionClick(mouse)) {
                        return true;
                    }
                    // 其余主界面按钮由各组件自身在组件树中处理
                    // (消息列表: 折叠/装饰按钮/中断控件/重试; 输入栏: 附件/待发队列;
                    //  状态栏: 模型/会话/设置; 侧边栏: tab 与拖拽), 此处不再按坐标判定
                }
                return false;
            }
            // 模态弹窗打开时: 键盘优先让弹窗处理 (Escape 关闭弹窗等), 不拦截
            if (modal_->hasModal()) {
                return false;
            }
            // 插件全局快捷键 (agentxx.client.keybind): 全局优先级最高, 有注册时
            // 拦截按键并投递到插件执行线程 (默认 = client io 线程) 执行回调。无修饰键的可打印字符
            // 不参与匹配 (见 tui_keybind.h), 因此不影响输入框打字。
            if (pluginManager_) {
                const std::string keys = agentxx::client::keybindOfEvent(event);
                if (!keys.empty() && pluginManager_->hasKeybind(keys)) {
                    pluginManager_->postKeybindInvocation(keys);
                    return true;
                }
            }
            // 侧边栏表单焦点 (面板/Info 段落内的控件): 有焦点时输入先进入表单,
            // 避免字符被输入栏抢走; 未处理再走全局快捷键与输入栏
            if (formFocusedOwner_.size() > 0 && handleSidebarFormKey(event)) {
                return true;
            }
            if (event == Event::F2) {
                openModelSelector();
                return true;
            }
            if (event == Event::F3) {
                openSessionSelector();
                return true;
            }
            if (event == Event::F4) {
                openSettings();
                return true;
            }
            if (event == Event::F12) {
                toggleLogWindow();
                return true;
            }
            if (event == Event::Escape) {
                std::lock_guard<std::mutex> lock(sharedState_.mutex());
                auto                        snap = sharedState_.snapshot();
                if (snap->isStreaming) {
                    auto& st = sharedState_.mutableState();
                    cancelCurrentRunLocked(st);
                    postRedraw();
                    return true;
                }
            }
            return false;
        });

        // 自定义 Loop: 每帧 pump 日志
        {
            Loop loop(screen.get(), handler);
            // 启用括号粘贴 (bracketed paste, \x1B[?2004h): 终端将粘贴内容包裹于
            // \x1B[200~ ... \x1B[201~ 之间, InputComponent 据此拦截多行粘贴,
            // 粘贴的换行不会触发发送。与 FTXUI 的 Install() 一致, 控制序列
            // 无条件发送 (其自身亦不判断 stdout 是否为 tty)。
            std::cout << "\x1B[?2004h" << std::flush;
            while (!loop.HasQuitted()) {
                // 本帧请求基线: 帧期间到达 (被合并进本帧渲染) 的重绘请求在帧结束后补帧,
                // 保证用最新 frameState 重绘。必须在帧开头记录 —— 若在 RunOnceBlocking
                // 之后才记录, 帧开头到记录点之间到达的请求会丢失。
                const uint64_t frameBaseline = redrawSeq_.load(std::memory_order_acquire);
                // 每帧开头获取状态快照: 事件处理 (CatchEvent/组件 OnEvent) 与渲染
                // 期间 frameState 始终有效 (含 client 插件 UI 注册表快照)
                refreshRenderContext();
                // 处理 client 线程投递的 UI 动作 (弹窗开关/消息列表吸附等):
                // 必须在渲染之前执行, 使本帧渲染反映其效果;
                // 动作仅访问 UI 线程独占组件 (modal_/messageList_), 不依赖本帧快照
                {
                    std::vector<std::function<void()>> actions;
                    {
                        std::lock_guard<std::mutex> lock(uiActionsMutex_);
                        actions.swap(uiActions_);
                    }
                    for (auto& fn : actions) {
                        fn();
                    }
                }
                // 日志 sink 排空 (丢弃防护: 不处理则生产者可能丢弃新日志):
                // 仅当 Logs tab 存在且为当前激活 tab 时才触发重绘 —— agent 运行时
                // 日志量很大, 若 tab 未打开, 日志变化不影响任何可见 UI, 每批日志
                // 都触发整帧渲染 (布局 + 全屏 ToString + stdout 写) 是纯浪费
                if (logSink_ && logSink_->pump() > 0 && sidebar_
                    && sidebar_->isTabActive(kLogTabId)) {
                    screen->Post(Event::Custom);
                }
                // 日志不是当前 tab 时释放已构建的渲染树 (每行一个 Element):
                // 不看日志时没必要占这份内存, 重新打开时按需重建 (行数/淘汰计数清零
                // 后, renderLogWindow 会重新 snapshot)
                if (logSink_ && sidebar_ && !sidebar_->isTabActive(kLogTabId)
                    && (!logLineCache_.empty() || logCacheLineCount_ != 0)) {
                    logLineCache_.clear();
                    logCacheLineCount_   = 0;
                    logCachePoppedCount_ = 0;
                }
                loop.RunOnceBlocking();
                // 整帧渲染/事件处理完成: 释放本帧状态快照。
                // 关键性能点: 若帧间隙持续持有快照, client 线程 (onDelta 流式追加)
                // 每次 mutableState() 都会 COW 深拷贝整个 TUIRenderState (use_count>1),
                // 每 token 一次整份拷贝; 释放后渲染间隙 use_count==1,
                // client 线程可原地修改 state, 拷贝成本降为零。
                // Element 树在 OnRender 中已自包含 (文本已复制), 布局/绘制不依赖快照。
                ctx_.frameState.reset();
                // 帧完成: 本帧处理的待处理 Custom 已对应一次渲染 (frameState 为本帧开头快照)。
                // 清除待处理标记, 使新的 postRedraw 能重新 Post;
                // 若帧期间有新请求被合并 (计数 != 帧基线), 说明本帧渲染可能未反映其
                // 状态变更 (快照取于帧开头), 补 Post 一帧, 保证以最新快照重绘。
                // 注意: 不能在帧开头 reset —— FTXUI 的 RunUntilIdle 会在同一帧内处理
                // 事件处理期间 Post 的 Custom, 帧开头 reset 后帧中到达的请求会因合并
                // 标记为真而被丢弃且无待处理事件, 导致重绘丢失 (如模型弹窗列表不刷新)。
                redrawPosted_.store(false, std::memory_order_release);
                if (redrawSeq_.load(std::memory_order_acquire) != frameBaseline
                    && !redrawPosted_.exchange(true, std::memory_order_acq_rel)) {
                    screen->Post(Event::Custom);
                }
            }
        }
        // Loop 析构已触发 PostMain/Uninstall 恢复终端 (termios);
        // 但 2004 括号粘贴模式是终端模拟器状态而非 termios, 需在此显式关闭,
        // 否则残留模式会使后续程序粘贴时收到 \x1B[200~ 标记。
        std::cout << "\x1B[?2004l" << std::flush;
        {
            std::lock_guard<std::mutex> lock(screenMutex_);
            screen_ = nullptr;
        }
    });

    // 启动更新检查 (设置项 `启动时检查更新` 关闭时不发起):
    // - 在 client io 线程的协程中延迟若干秒后发一次请求, 不阻塞 UI 线程
    // - 结果经 applyUpdateCheckResult 记录到共享状态并在 Info 侧边栏底部提示
    startUpdateCheck();
    // 加载动画的逐帧重绘
    startUiAnimationTicker();
}

TUIClientAgentIO::FrameStats TUIClientAgentIO::frameStats() const {
    FrameStats out;
    out.frames        = frameCount_.load(std::memory_order_relaxed);
    out.totalRenderMs = static_cast<double>(frameTotalNs_.load(std::memory_order_relaxed)) / 1e6;
    out.maxRenderMs   = static_cast<double>(frameMaxNs_.load(std::memory_order_relaxed)) / 1e6;
    return out;
}

void TUIClientAgentIO::recordFrameStats(std::chrono::steady_clock::duration elapsed) noexcept {
    const auto ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()
    );
    frameCount_.fetch_add(1, std::memory_order_relaxed);
    frameTotalNs_.fetch_add(ns, std::memory_order_relaxed);
    // 最大帧耗时: 仅在新值更大时替换 (比较与写入之间可能有其他线程/帧更新,
    // 失败则带上最新值重试, 避免丢掉真正的最大值)
    uint64_t prevMax = frameMaxNs_.load(std::memory_order_relaxed);
    while (ns > prevMax && !frameMaxNs_.compare_exchange_weak(prevMax, ns)) {
    }
}

void TUIClientAgentIO::resetFrameStats() {
    frameCount_.store(0, std::memory_order_relaxed);
    frameTotalNs_.store(0, std::memory_order_relaxed);
    frameMaxNs_.store(0, std::memory_order_relaxed);
}

void TUIClientAgentIO::stop() {
    if (logSink_) {
        utilxx_base::LogDispatcher::instance().removeSink(logSink_);
    }
    running_ = false;
    // 关闭 transport, 使 runTransportLoop/connect/重连循环退出, io_context 得以排空
    if (transport_) {
        transport_->close();
    }
    // 关闭输入通道: 打断 handleInterrupt 中挂起在 getInput() 上的
    // async_receive, 使其尽快返回并结束协程 —— 否则中断等待输入期间退出时,
    // detached 协程残留挂起操作会阻塞 client io_context 的 run(), 进程无法退出。
    // (close 幂等; 之后 async_send/async_receive 以 channel_closed 错误返回)
    inputChannel_->close();
    // 同上: 关闭所有进行中中断的结果回传通道, 打断 handleInterrupt 中挂起在
    // async_receive 上的等待, 避免退出时残留挂起操作阻塞 io_context
    for (auto& [id, ch] : activeInterrupts_) {
        ch->close();
    }
    activeInterrupts_.clear();
    std::shared_ptr<ScreenInteractive> s;
    {
        std::lock_guard<std::mutex> lock(screenMutex_);
        s = std::move(screen_);
        screen_.reset();
    }
    if (s) {
        s->Exit();
    }
    if (uiThread_.joinable()) {
        uiThread_.join();
    }
    // 取消 toast 超时定时器: 避免退出后残留挂起等待触发 use-after-free
    // (回调捕获 this; cancel 后回调以 operation_aborted 返回, 不访问 this)
    if (toastTimer_) {
        toastTimer_->cancel();
    }
    // 同理取消历史分页看门狗 (回调持弱引用, cancel 只是不留下无意义的等待)
    if (historyPageTimer_) {
        historyPageTimer_->cancel();
        historyPageTimer_.reset();
    }
}

// ---------------------------------------------------------------------------
// agent-io 连接状态管理
//
// 覆盖场景:
// - 本地一体模式: TUI 启动后 agent 线程仍在 init() (MCP 连接等可能耗时数秒),
//   期间 connState=Connecting, banner 显示"启动中", 用户输入进入待发送队列;
//   LocalHostRuntime 会话驱动循环启动前经 onServerReady() 置 Connected 并刷新队列
// - 远程模式: WS 连接握手期间 connState=Connecting; 连接失败置 Failed,
//   banner 显示失败 + [重试] 按钮, 用户点击后 requestRetry() 唤醒连接协程重试
// ---------------------------------------------------------------------------

void TUIClientAgentIO::setConnState(ConnState state) {
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.connState                   = state;
    }
    postRedraw();
    // 通知事件接收器 (client 插件系统订阅连接状态事件)
    const char* stateName = state == ConnState::Connected
                                ? "connected"
                                : (state == ConnState::Failed ? "failed" : "connecting");
    emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
        sink.onConnStateChanged(stateName, {});
    });
}

void TUIClientAgentIO::onServerReady() {
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.connState                   = ConnState::Connected;
        // 启动完成: 清空进行中的启动步骤 (banner 切换到"启动完成 + 按键提示")
        st.startupProgress.clear();
    }
    // 拉取启动信息 (MCP/Skill/Memory/插件清单): 服务端 init 完成之后才会齐全,
    // 所以在这里请求一次 (应答经 onReply 按 reqId 配对)
    if (transport_ && !componentsRequested_.exchange(true, std::memory_order_acq_rel)) {
        const uint64_t reqId = requestAppendComponentInfo(currentSessionId());
        notePendingReply(
            reqId,
            PendingReply{PendingReplyKind::AppendComponents, currentSessionId()}
        );
    }
    postRedraw();
    // 通知事件接收器: 服务端就绪 (基类默认实现)
    agentxx::agent::AgentIOBase::onServerReady();
}

void TUIClientAgentIO::onServerProgress(std::string_view step) {
    // agent 线程同步调用 (initNotifier → onServerProgress):
    // 只更新当前步骤文本, 不触碰其他字段; 经 sharedState 锁避免与 UI 快照竞争
    std::string stepCopy{step};
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.startupProgress             = stepCopy;
    }
    postRedraw();
    // 通知事件接收器 (agent 线程 → post 到 client io 线程)
    auto self = shared_from_this();
    asio::post(ex_, [self, step = std::move(stepCopy)]() mutable {
        self->emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
            sink.onConnStateChanged("connecting", step);
        });
    });
}

void TUIClientAgentIO::requestRetry() {
    retryRequested_.store(true, std::memory_order_release);
    // 立即回到"启动中"提示: 连接协程 waitRetry 返回后会重新发起连接
    setConnState(ConnState::Connecting);
}

asio::awaitable<void> TUIClientAgentIO::waitRetry() {
    // 轮询等待用户点击 banner 的"重试"按钮 (requestRetry 置 retryRequested_):
    // - 100ms 轮询间隔, 点击延迟察觉不到
    // - 每次轮询检查 running_: 连接失败期间用户可能退出 TUI, 等待协程须尽快
    //   返回, 否则 runner 协程永久挂起会阻塞 client io_context 的 run() 使进程无法退出
    asio::steady_timer timer(ex_);
    for (;;) {
        if (retryRequested_.exchange(false, std::memory_order_acq_rel)) {
            co_return;
        }
        if (!running_.load(std::memory_order_acquire)) {
            co_return;
        }
        timer.expires_after(std::chrono::milliseconds(100));
        auto [ec] = co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
        (void)ec;
    }
}

// ---------------------------------------------------------------------------
// 模态管理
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

bool TUIClientAgentIO::collapseExpanded(
    const std::string& ownerId,
    const std::string& id,
    bool               defaultValue
) {
    const std::string key = ownerId + ":" + id;
    auto              it  = collapseStates_.find(key);
    if (it != collapseStates_.end()) {
        return it->second;
    }
    // 首次渲染时按描述缺省值登记 (点击切换后以登记值为准)
    collapseStates_.emplace(key, defaultValue);
    return defaultValue;
}

TUIClientAgentIO::PluginFormData& TUIClientAgentIO::formFor(
    const std::string&              ownerId,
    const std::string&              plugin,
    std::vector<pluginxx::ui::Item> items
) {
    auto& data  = pluginForms_[ownerId];
    data.plugin = plugin;
    data.items  = std::move(items);
    // 按描述补齐控件状态 (已初始化的控件保留用户输入)
    agentxx::client::initFormState(data.state, data.items);
    // 清理描述中已不存在的控件状态 (内容更新后不残留)
    const auto ids = agentxx::client::collectControlIds(data.items);
    for (auto it = data.state.controls.begin(); it != data.state.controls.end();) {
        const bool exists = std::find(ids.begin(), ids.end(), it->first) != ids.end();
        it                = exists ? std::next(it) : data.state.controls.erase(it);
    }
    if (!data.state.focusedId.empty()
        && std::find(ids.begin(), ids.end(), data.state.focusedId) == ids.end()) {
        data.state.focusedId.clear();
    }
    return data;
}

bool TUIClientAgentIO::submitSidebarForm(const std::string& ownerId, const std::string& plugin) {
    auto it = pluginForms_.find(ownerId);
    if (it == pluginForms_.end()) {
        return false;
    }
    auto& form = it->second;
    if (!agentxx::client::validateForm(form.items, form.state)) {
        postRedraw();
        return true;
    }
    const std::string values = agentxx::client::formValues(form.items, form.state).dump();
    if (auto mgr = pluginManager_) {
        auto           reg = mgr->uiRegistrySnapshot();
        const uint64_t gen = reg ? reg->generationOf(plugin) : 0;
        mgr->dispatchAction(
            plugin,
            ownerId,
            std::string{agentxx::client::kFormSubmitActionId},
            values,
            gen
        );
    }
    return true;
}

bool TUIClientAgentIO::cancelSidebarForm(const std::string& ownerId, const std::string& plugin) {
    if (auto mgr = pluginManager_) {
        auto           reg = mgr->uiRegistrySnapshot();
        const uint64_t gen = reg ? reg->generationOf(plugin) : 0;
        mgr->dispatchAction(
            plugin,
            ownerId,
            std::string{agentxx::client::kFormCancelActionId},
            "{}",
            gen
        );
    }
    return true;
}

bool TUIClientAgentIO::handleSidebarFormKey(const ftxui::Event& event) {
    if (formFocusedOwner_.empty()) {
        return false;
    }
    auto it = pluginForms_.find(formFocusedOwner_);
    if (it == pluginForms_.end() || it->second.state.focusedId.empty()) {
        formFocusedOwner_.clear();
        return false;
    }
    auto& form = it->second;
    // 回车: 焦点在控件上时视为提交整份表单
    if (event == Event::Return) {
        const std::string owner  = formFocusedOwner_;
        const std::string plugin = form.plugin;
        formFocusedOwner_.clear();
        submitSidebarForm(owner, plugin);
        postRedraw();
        return true;
    }
    if (agentxx::client::handleFormKeyInput(form.items, form.state, event)) {
        if (form.state.focusedId.empty()) {
            formFocusedOwner_.clear();
        }
        postRedraw();
        return true;
    }
    return false;
}

bool TUIClientAgentIO::handleSidebarRegionClick(const ftxui::Mouse& mouse) {
    if (!sidebar_) {
        return false;
    }
    auto* scroll = sidebar_->contentScrollable();
    if (scroll == nullptr) {
        return false;
    }
    size_t index  = 0;
    int    localX = 0;
    int    localY = 0;
    if (!scroll->hitTestItem(mouse.x, mouse.y, index, localX, localY)) {
        return false;
    }
    const auto& items = scroll->items();
    if (index >= items.size()) {
        return false;
    }
    const auto* region = matchUiHitRegion(items[index].hits, localX, localY);
    if (region == nullptr) {
        return false;
    }
    if (region->kind == UiHitRegionKind::Collapse) {
        // 折叠标题: 翻转主程序维护的展开状态, 下一帧按新状态渲染
        const std::string key = region->ownerId + ":" + region->id;
        auto              it  = collapseStates_.find(key);
        const bool        cur = (it == collapseStates_.end()) ? true : it->second;
        collapseStates_[key]  = !cur;
        // 展开状态是插件内容渲染的一项输入 (内容版本与表单版本都不会变)
        touchUiContentVersion();
        postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::Action) {
        if (auto mgr = pluginManager_) {
            // 实例代次从当前快照复查: 插件重载后旧点击被丢弃
            auto           reg = mgr->uiRegistrySnapshot();
            const uint64_t gen = reg ? reg->generationOf(region->plugin) : 0;
            mgr->dispatchAction(region->plugin, region->ownerId, region->id, region->arg, gen);
        }
        return true;
    }
    // 表单控件与提交行: 状态由主程序维护, 结果经动作通道回传
    auto formIt = pluginForms_.find(region->ownerId);
    if (formIt == pluginForms_.end()) {
        return false;
    }
    auto& form = formIt->second;
    if (region->kind == UiHitRegionKind::Form) {
        const auto action = agentxx::client::handleFormControlHit(
            form.items,
            form.state,
            region->id,
            region->sub
        );
        if (action == agentxx::client::UiFormAction::None) {
            return false;
        }
        formFocusedOwner_ = region->ownerId;
        if (action == agentxx::client::UiFormAction::Submit) {
            // 点击即提交 (commitOnPick): 先校验再回传
            submitSidebarForm(region->ownerId, region->plugin);
        }
        postRedraw();
        return true;
    }
    if (region->kind == UiHitRegionKind::FormSubmit) {
        const auto action = agentxx::client::handleFormSubmitHit(region->id);
        formFocusedOwner_.clear();
        if (action == agentxx::client::UiFormAction::Submit) {
            submitSidebarForm(region->ownerId, region->plugin);
        } else if (action == agentxx::client::UiFormAction::Cancel) {
            cancelSidebarForm(region->ownerId, region->plugin);
        }
        postRedraw();
        return true;
    }
    return false;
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
            overlayComponent_.reset();
            // Esc/底栏关闭同样要撤销 overlay 区域的可见性 (插件定时器据此恢复暂停)
            overlayOwnerPlugin_.clear();
            reportOverlayVisible(false);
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
    overlayOwnerPlugin_ = owner;
    overlayComponent_   = std::dynamic_pointer_cast<agentxx::client::CustomOverlay>(overlay);
    // 打开时的那份内容是第一个版本 (与 ClientPluginManager 侧一致)
    overlayRev_ = 1;
    modal_->pushModal(std::move(overlay));
    // overlay 已上屏: 关联区域视为可见 (插件可据 `is_visible` 决定是否刷新内容)
    reportOverlayVisible(true);
    postRedraw();
}

void TUIClientAgentIO::updateOverlay(std::string plugin, std::string payload, uint64_t rev) {
    // UI 线程调用 (适配器经 postToUi 投递)
    auto overlay = overlayComponent_.lock();
    const bool onScreen = overlay && overlayOwnerPlugin_ == plugin;
    if (!onScreen) {
        // 弹窗已经不在屏幕上：不要凭空打开一个新的，只把"已关闭"回传一次
        if (auto mgr = pluginManager_) {
            mgr->notifyOverlayDismissed(plugin);
        }
        return;
    }
    // 投递到 UI 线程的过程中可能已经上屏了更新的内容: 晚到的旧内容直接丢掉
    if (rev <= overlayRev_) {
        return;
    }
    overlayRev_ = rev;
    overlay->setDocument(agentxx::client::overlayBlocksOf(payload));
    postRedraw();
}

void TUIClientAgentIO::closeOverlay() {
    // UI 线程调用 (适配器经 postToUi 投递)
    // 只关自己的弹窗：插件关自己的 overlay 时不能把设置页这类核心弹窗一起关掉
    auto overlay = overlayComponent_.lock();
    if (overlay && modal_ && modal_->activeModal() == overlay) {
        modal_->popModal();
    }
    overlayComponent_.reset();
    overlayOwnerPlugin_.clear();
    reportOverlayVisible(false);
    postRedraw();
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
        st.showContextOverlay = false;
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

// ---------------------------------------------------------------------------
// requestCancel / setPendingModel
// ---------------------------------------------------------------------------

uint64_t TUIClientAgentIO::requestCancel(std::string sessionId) {
    if (!transport_) {
        return 0;
    }
    return AgentIOBase::requestCancel(std::move(sessionId));
}

uint64_t TUIClientAgentIO::requestAddModel(const agentxx::agent::ModelConfig& mc) {
    if (!transport_) {
        return 0;
    }
    auto add  = agentxx::agent::io::modelAddOfConfig(agentId(), currentSessionId(), mc);
    add.reqId = nextReqId();
    const uint64_t reqId = add.reqId;
    notePendingReply(
        reqId,
        PendingReply{PendingReplyKind::AddModel, currentSessionId(), {}, mc.name}
    );
    sendToPeer(std::move(add));
    return reqId;
}

void TUIClientAgentIO::setPendingModel(std::string model) {
    if (model.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.cachedModelName             = model;
        st.pendingModel                = std::move(model);
    }
    // 锁外推值广播（推值会进插件广播登记表，不占 sharedState 锁）
    publishModelNameValue();
}

void TUIClientAgentIO::publishModelNameValue() {
    const auto mgr = pluginManager_;
    if (!mgr) {
        return;
    }
    // readSnapshot 自己加锁: 这里再套一层会在同一把非递归锁上死锁
    mgr->setModelName(sharedState_.readSnapshot()->cachedModelName);
}

// ---------------------------------------------------------------------------
// onPeerMessage (client 线程)
// ---------------------------------------------------------------------------

void TUIClientAgentIO::onPeerMessage(agentxx::agent::WireMessage msg) {
    std::visit(
        [this](auto&& m) {
            using T = std::decay_t<decltype(m)>;
            if constexpr (std::is_same_v<T, agentxx::agent::WireDelta>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                // 通知事件接收器 (client 插件系统订阅 delta 事件)
                emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
                    sink.onDelta(m);
                });
                onDelta(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireSyncPayload>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onSync(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireTurnResult>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                // 通知事件接收器 (client 插件系统订阅轮次结束事件)
                emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
                    sink.onTurnResult(m);
                });
                onTurnResult(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireContextStats>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onContextStats(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireAsyncWorks>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onAsyncWorks(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireSessionTitle>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onSessionTitle(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireInterruptRequest>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                auto self = shared_from_this();
                asio::co_spawn(
                    ex_,
                    [self, req = std::move(m)]() mutable -> asio::awaitable<void> {
                        // 记录 wire id 供 handleInterrupt 使用 (同线程顺序执行);
                        // 过期通知 (WireInterruptExpired) 按该 id 匹配并终止等待
                        self->interruptWireId_ = req.id;
                        const std::string agentId = self->agentId();
                        auto result            = co_await self->handleInterrupt(
                            req.sessionId,
                            req.node,
                            req.value,
                            req.argJson
                        );
                        self->sendToPeer(agentxx::agent::WireInterruptResponse{
                            .agentId   = agentId,
                            .sessionId = req.sessionId,
                            .id        = req.id,
                            .result    = std::move(result),
                            .reqId     = self->nextReqId(),
                        });
                    },
                    asio::detached
                );
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireInterruptExpired>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                // server 通知中断已过期 (超时/会话取消): 将对应未操作的中断消息
                // 标记为过期, 并关闭结果回传通道终止 handleInterrupt 的等待
                // (其返回已收集的结果, 不再等待用户操作)
                const auto expiredId = m.id;
                {
                    std::lock_guard<std::mutex> lock(sharedState_.mutex());
                    auto&                       st = sharedState_.mutableState();
                    for (size_t i = 0; i < st.replica.rows().size(); ++i) {
                        const auto& msg = *st.replica.rows()[i];
                        if (msg.role == TUIMessage::Role::Interrupt && msg.interrupt
                            && msg.interrupt->interruptId == expiredId
                            && msg.interrupt->interruptStatus
                                   == TUIMessage::InterruptStatus::Waiting) {
                            auto& mm                      = sharedState_.mutableMessage(st, i);
                            mm.interrupt->interruptStatus = TUIMessage::InterruptStatus::Expired;
                            // 状态落定即自动折叠成一行摘要 (与提交/取消同一形态规则)
                            mm.collapsed = true;
                        }
                    }
                }
                auto it = activeInterrupts_.find(expiredId);
                if (it != activeInterrupts_.end()) {
                    it->second->close();
                }
                postRedraw();
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireLog>) {
                utilxx_base::LogDispatcher::instance().dispatch(
                    static_cast<utilxx_base::LogLevel>(m.level),
                    m.message
                );
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireModelList>) {
                onModelList(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireModelInfo>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onModelInfo(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WirePermissionState>) {
                onPermissionState(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WirePluginData>) {
                // 插件事件转发 (WirePluginData): 原样通知事件接收器 (client
                // 插件系统订阅跨端插件数据事件)。渲染由各插件的 client 侧
                // 入口完成 (如 agentxx_codegraph 经订阅更新侧边栏面板、
                // agentxx_system_monitor 周期采集的 usage 事件更新状态栏项),
                // TUI 不再解析/保存插件载荷
                emitEventSink([&](agentxx::agent::ClientEventSink& sink) {
                    sink.onPluginData(m);
                });
                postRedraw();
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireHelloAck>) {
                onHelloAck(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireAgentList>) {
                // 根清单变化: 本端只用默认根 (取 primary 的那个); 根消失时记日志,
                // 之后的请求会收到 agent_not_found 的应答
                onAgentList(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireError>) {
                XX_LOGW("[tui] server error: {} ({})", m.message, m.code);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireMessageQueueUpdate>) {
                if (!isCurrentSessionPush(m.sessionId)) {
                    return;
                }
                onMessageQueueUpdate(m);
            } else if constexpr (std::is_same_v<T, agentxx::agent::WireReply>) {
                // 所有请求的应答 (按 reqId 配对): 分页 / 会话列表 / 改名 / 输入 /
                // 模型 / 目录 / 启动信息等
                onReply(m);
            }
        },
        std::move(msg)
    );
}

// ---------------------------------------------------------------------------
// 协议处理辅助 (调用方须持有 sharedState_.mutex())
// ---------------------------------------------------------------------------

void TUIClientAgentIO::cancelCurrentRunLocked(TUIRenderState& st) {
    requestCancel(currentSessionId());
    // 取消提示由 agent 线程确认取消后插入 (客户端不再本地造消息)
    st.isStreaming = false;
}

void TUIClientAgentIO::sendUserInputLocked(
    TUIRenderState&                              st,
    std::string                                  text,
    std::vector<agentxx::agent::MediaAttachment> attachments
) {
    // 事件接收器通知用原文 (inputChannel 分支会 move text, 提前拷贝)
    const std::string notifyText = text;
    // 待应用模型选择: 取走后随本条消息携带给 server-io (WireUserInput.model),
    // BaseAgent 执行新一轮会话时自动切换; 清空使模型选择仅对"选择之后发送的
    // 下一条消息"生效
    std::string pendingModel = std::move(st.pendingModel);
    st.pendingModel.clear();
    if (transport_) {
        const std::string sessionId = currentSessionId();
        agentxx::agent::WireUserInput msg;
        msg.agentId     = agentId();
        msg.sessionId   = sessionId;
        msg.text        = text;
        msg.model       = std::move(pendingModel);
        msg.attachments = std::move(attachments);
        msg.delivery    = std::string{agentxx::agent::InputDelivery::NextTurn};
        msg.reqId       = nextReqId();
        notePendingReply(msg.reqId, PendingReply{PendingReplyKind::UserInput, sessionId});
        sendToPeer(std::move(msg));
    } else {
        // 无 transport (遗留直连模式): 输入经本地 channel 送达, 无法携带
        // 模型选择, 已取走的 pendingModel 直接丢弃 (该模式下不切换模型)
        inputChannel_->async_send(
            utilxx_base::AsioErrorCode{},
            std::move(text),
            [](utilxx_base::AsioErrorCode) {}
        );
    }
    // 通知事件接收器 (用户输入事件; 任意线程安全, 内部按需 post 到 io 线程)
    notifyUserInputSent(currentSessionId(), notifyText);
}

void TUIClientAgentIO::onMessageQueueUpdate(const agentxx::agent::WireMessageQueueUpdate& update) {
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (st.pendingInputs.empty() && update.items.empty()) {
            return;
        }
        // 界面展开态按"条目 id(空则文本)"保留: 队列快照整体替换时不能让用户
        // 正在查看的条目被折回
        std::map<std::string, bool> expandedMap;
        for (const auto& pi : st.pendingInputs) {
            auto key         = pi.id.empty() ? pi.text : pi.id;
            expandedMap[key] = pi.expanded;
        }
        // 服务端队列是唯一权威: 先应用快照 (含队列状态), 展示列表由镜像派生
        std::vector<agentxx::client::MessageQueueMirror::Entry> entries;
        entries.reserve(update.items.size());
        for (const auto& item : update.items) {
            entries.push_back(agentxx::client::MessageQueueMirror::Entry{
                item.id,
                item.text,
                item.model,
                item.attachments,
                item.createdAtMs,
            });
        }
        st.queue.applySnapshot(entries, update.state);
        st.pendingInputs.clear();
        for (const auto& entry : st.queue.entries()) {
            TUIPendingInput pi;
            pi.id          = entry.id;
            pi.text        = entry.text;
            pi.model       = entry.model;
            pi.attachments = entry.attachments;
            pi.createdAtMs = entry.createdAtMs;
            auto key       = pi.id.empty() ? pi.text : pi.id;
            if (expandedMap.count(key)) {
                pi.expanded = expandedMap[key];
            }
            st.pendingInputs.push_back(std::move(pi));
        }
    }
    postRedraw();
}

// ---------------------------------------------------------------------------
// 本地消息条数上限 (client 线程投递 + UI 线程执行; 见 model/message_window.h)
//
// 为什么判定在 UI 线程: "哪些消息可以安全清理"取决于消息列表当前的滚动位置
// (视口顶行所在消息), 这只有 UI 线程独占的组件知道。client 线程在末尾追加消息时
// 只投递一次检查 (原子去重), 清理在帧首动作队列里执行, 同帧的布局/渲染随即按
// 新列表 (与收缩后的并行数组) 进行。
// ---------------------------------------------------------------------------

void TUIClientAgentIO::pushLocalRowLocked(TUIRenderState& st, TUIMessage row) {
    if (!st.replica.upsertLocalRow(std::move(row))) {
        return;
    }
    if (st.replica.rows().size() > agentxx::client::kLocalMessageLimit) {
        scheduleLocalTrimCheck();
    }
}

void TUIClientAgentIO::scheduleLocalTrimCheck() {
    if (localTrimCheckQueued_.exchange(true, std::memory_order_acq_rel)) {
        return; // 已有未执行的检查: 一帧内多次 push 共用一次
    }
    enqueueUiAction([this]() {
        applyLocalTrimCheck();
    });
}

void TUIClientAgentIO::applyLocalTrimCheck() {
    // UI 线程 (帧首动作, 渲染之前): 读到的是上一帧实际显示的视口
    localTrimCheckQueued_.store(false, std::memory_order_release);
    if (!messageList_) {
        // 无消息列表组件 (未启动界面/基准端点): 无"正在显示的内容"可言, 不清理
        return;
    }
    size_t messageCount = 0;
    {
        auto snap    = sharedState_.readSnapshot();
        messageCount = snap->messages().size();
    }
    // 清理范围只由视口位置决定: 保留 max(末尾上限条数, 视口及其上方的几条)。
    // 不看是否吸附底部 —— 用户上滚查看历史时, 视口之前的更早消息同样被清理
    // (视口内容本身不动, 见 planLocalMessageTrim)
    const size_t visible = messageList_->trimSafeHeadCount(messageCount);
    size_t       dropped = 0;
    size_t       left    = 0;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 复查: 动作排队期间列表可能已被整体替换 (onSync / 会话切换) 或已缩短,
        // 按最新条数重算可清理条数 (视口下标只会因头部删除而前移, 这里无需修正)
        const size_t count   = st.replica.rows().size();
        const size_t planned = agentxx::client::planLocalMessageTrim(count, visible);
        if (planned > 0) {
            dropped = st.replica.trimHead(planned);
            // 历史窗口记账: 已加载区间首条右移 (这些消息在服务端仍在),
            // 用户上滚到窗口顶部时按页重新拉回
            st.history.noteTrimmedHead(dropped);
            left = st.replica.rows().size();
        }
    }
    if (dropped == 0) {
        return;
    }
    // 消息列表同步收缩: 并行数组头删 + 被清理条目的渲染缓存立即释放,
    // 锚点随索引前移 (视口顶行仍指向同一条消息, 画面零跳变)
    messageList_->onHistoryTrimmed(dropped);
    XX_LOGD(
        "[tui] local message limit: dropped {} head messages (limit={}, left={})",
        dropped,
        agentxx::client::kLocalMessageLimit,
        left
    );
    postRedraw();
    // 仍超上限 (视口在更深处, 只清理到视口上方的保留条数) 时下一帧再判一次:
    // 那时锚点已前移到视口位置, 判定结果为 0 即自然停止
    if (left > agentxx::client::kLocalMessageLimit) {
        scheduleLocalTrimCheck();
    }
}

// ---------------------------------------------------------------------------
// 历史分页 (client 线程)
//
// 长会话恢复时服务端仅同步末尾窗口 (WireSyncPayload.fromIndex = 窗口起始绝对
// 下标), 用户向上滚动到已加载窗口顶部时经 WireGetViewMessages 分页拉取
// 更早历史; 页响应在此前插到本地窗口上方并做滚动锚定。
// viewMessages 为 append-only, 绝对下标恒定, 前插不影响既有下标。
// ---------------------------------------------------------------------------

void TUIClientAgentIO::onViewMessagesPage(
    const std::string&                         sessionId,
    const agentxx::agent::WireDataViewMessages& page
) {
    size_t prependedCount = 0;
    bool   anchored       = false;
    bool   applied        = false;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 页响应判定集中在窗口模型 (迟到会话/空页/不连续页/重复响应)
        const auto outcome = st.history.applyPage(
            sessionId,
            page.startIndex,
            page.messages.size(),
            page.totalCount
        );
        if (outcome == agentxx::client::HistoryWindow::PageOutcome::StaleSession) {
            XX_LOGW(
                "[tui] drop stale history page (session {} != {})",
                sessionId,
                currentSessionId()
            );
        } else if (outcome == agentxx::client::HistoryWindow::PageOutcome::Empty) {
            // 空页 = 上方没有更早历史: 窗口起点已归零, 不会再请求下一页
        } else if (outcome == agentxx::client::HistoryWindow::PageOutcome::NonContiguous) {
            XX_LOGW(
                "[tui] drop non-contiguous history page (start={}, count={}, window start={})",
                page.startIndex,
                page.messages.size(),
                st.history.windowStart()
            );
        } else {
            applied        = true;
            anchored       = !st.replica.rows().empty();
            // 本页消息按页内顺序整体前插到窗口上方 (副本内部按 id 去重并过滤空行)
            // 返回值是实际前插条数 (不是"有没有改动"): 滚动锚定靠它在头部平移
            // 视口条目的下标, 一页算成 1 条时视口会跳到刚加载出来的那一段开头
            prependedCount = st.replica.prependRows(page.messages);
            // 用户消息按正文长短定初始折叠状态 (刚前插的行)
            foldLongUserMessages(st.replica.rows(), 0, prependedCount);
            // 窗口起点左移到本页起始下标, 条数按实际入列表条数累加
            st.history.notePrepended(page.startIndex, prependedCount);
        }
    }
    if (applied) {
        // 滚动锚定: LazyScrollable 为 UI 线程独占, 经动作队列在帧间执行。
        // anchored=false 表示首屏填充 (前插前无消息), 无需稳定旧视口内容
        enqueueUiAction([this, prependedCount, anchored]() {
            if (messageList_ && anchored) {
                messageList_->onHistoryPrepended(prependedCount);
            }
        });
    }
    // 请求已结束 (页已应用 / 已丢弃 / 空页): 恢复滚轮。
    // 队列是 FIFO, 恢复动作排在前插动作之后 —— 本帧渲染时两者都已落实
    resumeHistoryScroll();
    postRedraw();
}

void TUIClientAgentIO::requestOlderHistory() {
    uint64_t beforeIndex = 0;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 边界判断 + 请求去重 (UI 线程滚动事件可能高频触发)
        if (!st.history.beginOlderPageRequest()) {
            return;
        }
        beforeIndex = st.history.windowStart();
    }
    // 请求在飞期间屏遮滚轮: 在这段窗口里攒下的行数都是按"新增区高度尚未补齐"
    // 的列表算的, 页面前插后一落实会直接跨过刚加载出来的那一段 (看起来就是
    // "跳到新加载消息的开头")。页响应处理完后恢复 (见 onViewMessagesPage),
    // 响应丢了由看门狗放开 (见 onHistoryPageTimeout)
    suspendHistoryScroll();
    const std::string sessionId = currentSessionId();
    const uint64_t    reqId
        = requestViewMessagesPage(sessionId, beforeIndex, kHistoryPageSize);
    notePendingReply(reqId, PendingReply{PendingReplyKind::ViewMessagesPage, sessionId});
}

void TUIClientAgentIO::suspendHistoryScroll() {
    enqueueUiAction([this]() {
        if (messageList_) {
            messageList_->setScrollSuspended(true);
        }
    });
    // 看门狗: 只持弱引用与该次请求的代次, 实例析构 / 请求已结束后回调什么都不做
    auto     weak = weak_from_this();
    const uint64_t seq = ++historyPageSeq_;
    historyPageTimer_ = std::make_shared<asio::steady_timer>(ex_);
    historyPageTimer_->expires_after(kHistoryPageTimeout);
    historyPageTimer_->async_wait([weak, seq](utilxx_base::AsioErrorCode ec) {
        if (ec) {
            return; // 已取消 (恢复滚动时 cancel)
        }
        auto self = weak.lock();
        if (self && self->historyPageSeq_ == seq) {
            self->onHistoryPageTimeout();
        }
    });
}

void TUIClientAgentIO::resumeHistoryScroll() {
    ++historyPageSeq_; // 旧看门狗作废
    if (historyPageTimer_) {
        historyPageTimer_->cancel();
        historyPageTimer_.reset();
    }
    enqueueUiAction([this]() {
        if (messageList_) {
            messageList_->setScrollSuspended(false);
        }
    });
}

void TUIClientAgentIO::onHistoryPageTimeout() {
    historyPageTimer_.reset();
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        // 请求标志复位: 下一次上滑到窗口顶部时重新发起 (响应真的丢了, 不能一直等)
        sharedState_.mutableState().history.abortLoading();
    }
    XX_LOGW(
        "[tui] history page request timed out after {} ms; scroll re-enabled",
        kHistoryPageTimeout.count()
    );
    enqueueUiAction([this]() {
        if (messageList_) {
            messageList_->setScrollSuspended(false);
        }
    });
    postRedraw();
}

void TUIClientAgentIO::onHelloAck(const agentxx::agent::WireHelloAck& ack) {
    serverDeviceId_     = ack.deviceId;
    ctx_.serverDeviceId = serverDeviceId_;
    // 默认根: 取服务端标 primary 的那个 (缺省 root); 之后的请求都带它
    std::string primaryId;
    for (const auto& info : ack.agents) {
        if (info.primary) {
            primaryId = info.agentId;
            break;
        }
    }
    if (!primaryId.empty()) {
        setAgentId(primaryId);
    }
    // 传输层内部重连后会再收到 hello_ack: 新连接在服务端眼里是新的, 旧连接的
    // 关注集合已随断开清掉, 这里重新关注当前会话 (带上次的序号续传)。
    // 首次 hello_ack 不重发: 本地模式由运行壳发了 focus, 远程模式由连接协程发。
    if (helloAckSeen_ && transport_) {
        const std::string sessionId = currentSessionId();
        if (!sessionId.empty()) {
            agentxx::agent::WireSessionFocus focus;
            focus.agentId      = agentId();
            focus.sessionId    = sessionId;
            focus.reqId        = nextReqId();
            focus.lastSeq      = transport_->lastDeltaSeq();
            focus.afterViewSeq = transport_->lastViewSeq();
            focus.historyTail  = static_cast<int32_t>(kHistoryPageSize);
            focus.language     = TUISettings::instance().languageCode();
            XX_LOGI(
                "[tui] hello ack after reconnect: refocus session {} (lastSeq={}, afterViewSeq={})",
                sessionId,
                focus.lastSeq,
                focus.afterViewSeq
            );
            sendToPeer(std::move(focus));
        }
    }
    helloAckSeen_ = true;
    XX_LOGI(
        "[tui] hello ack: serverDeviceId={}, agent={}, isServerDifferentDevice={}",
        serverDeviceId_,
        agentId(),
        ctx_.isServerDifferentDevice()
    );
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

// ---------------------------------------------------------------------------
// 启动更新检查 (GitHub Release)
// ---------------------------------------------------------------------------

namespace {
/// 启动后到发起更新请求的等待时长: 不与首屏渲染/agent 初始化争抢网络与 CPU
/// (检查只为附加提示, 晚几秒到达无影响)
constexpr auto kUpdateCheckDelay = std::chrono::seconds{3};

/// 加载动画的重绘间隔（渲染层按 90ms 一帧取图，重绘跟得上就够）
constexpr auto kUiAnimationTick = std::chrono::milliseconds{90};
} // namespace

void TUIClientAgentIO::startUiAnimationTicker() {
    auto weak = weak_from_this();
    asio::co_spawn(
        ex_,
        [weak]() -> asio::awaitable<void> {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            for (;;) {
                timer.expires_after(kUiAnimationTick);
                co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
                auto self = weak.lock();
                if (!self || !self->running()) {
                    co_return;
                }
                // 动画等级关闭时不白耗 CPU（与插件定时器的门控一致）
                if (!TUISettings::instance().isAnimationEnabled(AnimationLevel::Low)) {
                    continue;
                }
                if (!self->hasUiAnimation()) {
                    continue;
                }
                self->postRedraw();
            }
        },
        asio::detached
    );
}

bool TUIClientAgentIO::hasUiAnimation() const {
    const auto mgr = pluginManager_;
    if (!mgr) {
        return false;
    }
    // 弹窗里的加载动画（Spinner / Collapse.loading）也要按帧重绘
    if (mgr->uiOverlayHasAnimation()) {
        return true;
    }
    const auto snapshot = mgr->uiContentSnapshot();
    if (!snapshot) {
        return false;
    }
    // 内容在推快照时已按块树算好这个标记, 这里只看标志
    for (const auto& content : snapshot->contents) {
        if (content->hasAnimation) {
            return true;
        }
    }
    return false;
}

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

void TUIClientAgentIO::requestServerListDir(
    std::string                                     path,
    std::vector<std::string>                        allowedExtensions,
    std::function<void(const ServerListDirResult&)> callback
) {
    const uint64_t reqId = nextReqId();
    if (callback) {
        std::lock_guard<std::mutex> lock(listDirMutex_);
        pendingListDirCallbacks_[reqId] = std::move(callback);
    }
    notePendingReply(
        reqId,
        PendingReply{PendingReplyKind::ListDir, currentSessionId()}
    );
    sendToPeer(agentxx::agent::WireListDir{
        .agentId           = agentId(),
        .sessionId         = currentSessionId(),
        .reqId             = reqId,
        .path              = std::move(path),
        .allowedExtensions = std::move(allowedExtensions),
    });
}

// ---------------------------------------------------------------------------
// 会话列表分页 (client 线程)
//
// 会话选择弹窗数据源按 keyset 游标分页加载: 打开弹窗时请求最新一页, 用户浏览
// 到已加载列表末尾时以上一页最后一条为游标续取 (SessionSelectorOverlay 经
// ctx_.requestMoreSessions 触发), 避免会话很多时一次性加载/渲染全部。
// ---------------------------------------------------------------------------

void TUIClientAgentIO::onSessionListPage(
    const agentxx::agent::WireDataSessionList& resp,
    std::string                                error
) {
    // 取数失败: 应答带原因 (sessions 为空)。不只当空列表处理,
    // 否则用户会以为"一个会话都没有"
    if (!error.empty()) {
        uiToast(trf("toast.sessionListFailed", error), 2);
    }
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 加载标志复位 (无论本页是否可用, 请求生命周期已结束)
        st.sessionListLoadingMore = false;
        // 取数失败原因 (空 = 本页可用); 首页失败时上一次的旧列表不再可信
        st.sessionListError = error;
        // 兼容: 响应无分页元数据 (totalCount==0 && !hasMore) 时视为
        // 完整列表, 直接替换本地列表
        const bool legacyFullList = (resp.totalCount == 0 && !resp.hasMore);
        if (!st.sessionListLoaded || legacyFullList || st.sessionList.empty()) {
            // 首页 / 完整响应: 替换
            st.sessionList = resp.sessions;
        } else {
            // 后续页: 追加 (服务端保证不与已收页重叠; 双重防御跳过重复项)
            for (const auto& s : resp.sessions) {
                bool dup = false;
                for (const auto& e : st.sessionList) {
                    if (e.sessionId == s.sessionId) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    st.sessionList.push_back(s);
                }
            }
        }
        st.sessionListLoaded = true;
        if (resp.totalCount > 0) {
            st.sessionListTotalCount = resp.totalCount;
        }
        // hasMore 边界: 服务端标志 + 空页防御 (keyset 边界处可能多给一页空响应,
        // 此时终止续取) + 已加载数达到总数时停止
        st.sessionListHasMore = resp.hasMore && !resp.sessions.empty()
                                && (st.sessionListTotalCount == 0
                                    || st.sessionList.size() < st.sessionListTotalCount);
    }
    postRedraw();
}

void TUIClientAgentIO::requestNextSessionListPage() {
    int64_t     beforeMs = 0;
    std::string beforeId;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 边界判断 + 请求去重 (UI 线程滚动事件可能高频触发)
        if (!st.sessionListLoaded || !st.sessionListHasMore || st.sessionListLoadingMore
            || st.sessionList.empty()) {
            return;
        }
        st.sessionListLoadingMore = true;
        // 游标取已加载列表最后一条 (排序最旧), 服务端返回严格排在其后的至多一页
        beforeMs = st.sessionList.back().lastActiveMs;
        beforeId = st.sessionList.back().sessionId;
    }
    const uint64_t reqId = requestSessionListPage(
        beforeMs,
        std::move(beforeId),
        kSessionListPageSize
    );
    notePendingReply(
        reqId,
        PendingReply{PendingReplyKind::SessionList, currentSessionId()}
    );
}

void TUIClientAgentIO::onSessionRenameResult(
    const std::string& sessionId,
    const std::string& title,
    bool               ok,
    const std::string& error
) {
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (ok) {
            // 就地更新标题: 列表项与状态栏随下一帧刷新 (无需重新请求列表)
            for (auto& s : st.sessionList) {
                if (s.sessionId == sessionId) {
                    s.title = title;
                    break;
                }
            }
            // 改的是当前会话: 信息侧边栏顶部的标题同步更新
            // (服务端也会回推一次标题, 这里让界面先跟随)
            if (sessionId == currentSessionId()) {
                st.sessionTitle = title;
            }
        }
    }
    if (!ok) {
        // 失败原因来自服务端 (空标题/会话不存在/无持久化), 直接提示给用户
        const std::string msg = error.empty() ? std::string{tr("session.renameFailed")} : error;
        enqueueUiAction([this, msg] {
            showToast(msg);
        });
    }
    postRedraw();
}

// ---------------------------------------------------------------------------
// onDelta (client 线程)
// ---------------------------------------------------------------------------

void TUIClientAgentIO::onDelta(const agentxx::agent::WireDelta& delta) {
    using Type = agentxx::agent::WireDelta::Type;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 清除生成占位提示 (等待响应 / 正在调用工具):
        // 真实输出 (正文/思考/历史行) 到达或生成结束时调用 —— 占位项所在位置
        // 被真实内容取代 (见 TUIRenderState::genPhase 注释)
        auto clearGenPlaceholder = [&st]() {
            st.genPhase = agentxx::agent::WireDelta::GenPhase::Done;
            st.genToolName.clear();
        };
        switch (delta.type) {
            // ---- 消息级 op: 一律交给副本按 id 应用, 本端不判断消息边界 ----
            case Type::StreamBegin: {
                clearGenPlaceholder();
                // 新的一段流: 上一流的思考折叠覆盖态随之失效
                if (st.replica.stream().id != delta.msgId) {
                    st.streamThinkOverride = -1;
                }
                st.replica.applyDelta(delta);
                st.isStreaming = true;
            } break;
            case Type::TextToken:
            case Type::ThinkToken: {
                clearGenPlaceholder();
                st.replica.applyDelta(delta);
                st.isStreaming = true;
            } break;
            case Type::InsertMessage: {
                clearGenPlaceholder();
                if (delta.message) {
                    // 用户自己的新消息与事件行: 先恢复吸附底部 (用户要能看到自己刚
                    // 发的消息及其后的回复), 再追加
                    if (delta.message->role == TUIMessage::Role::User
                        || delta.message->role == TUIMessage::Role::Event) {
                        enqueueUiAction([this]() {
                            if (messageList_) {
                                messageList_->setStickToBottom(true);
                            }
                        });
                    }
                    // 定稿行落定当前流: 把用户对流式思考的折叠点击写到行上
                    // (等价于改造前的"流提交时写入")
                    const bool finalizesStream
                        = st.replica.hasStream() && st.replica.stream().id == delta.message->id;
                    st.replica.applyDelta(delta);
                    if (finalizesStream) {
                        if (st.streamThinkOverride >= 0) {
                            st.replica.setRowCollapsed(
                                delta.message->id,
                                st.streamThinkOverride != 1
                            );
                        }
                        st.streamThinkOverride = -1;
                    } else if (delta.message->role == TUIMessage::Role::User) {
                        // 用户行刚写入副本: 按正文长短定初始折叠状态 (长输入折叠展示)
                        if (auto row = st.replica.rowById(delta.message->id)) {
                            foldLongUserMessage(*row);
                        }
                    }
                    // 新行入列即参与本地条数上限判定 (与本地行同一条路径)
                    if (st.replica.rows().size() > agentxx::client::kLocalMessageLimit) {
                        scheduleLocalTrimCheck();
                    }
                }
            } break;
            case Type::UpdateMessage:
            case Type::StreamEnd: {
                st.replica.applyDelta(delta);
            } break;
            case Type::NodeStart: {
                st.currentNodeName = delta.nodeName;
            } break;
            case Type::NodeEnd: {
                // 节点结束即该节点的生成结束: 补充清除占位提示 (正常已由首个
                // 正文/思考 token 或历史行清除; agent 侧同时会下发 GenStatus::Done)
                clearGenPlaceholder();
                if (st.currentNodeName == delta.nodeName) {
                    st.currentNodeName.clear();
                }
                // 消息时长由 agent 端在定稿行上给出, 客户端不再写回
            } break;
            case Type::MessageUITip: {
                // 通用瞬态提示: 不进历史, 造一条本地行 (id 带 local_ 前缀,
                // 不会被 agent 的消息级 op 命中)
                auto msg       = std::make_shared<TUIMessage>();
                msg->id        = fmt::format("local_tip_{}", ++st.localRowSeq);
                msg->role      = TUIMessage::Role::Tip;
                msg->text      = delta.text;
                msg->tip       = TUIMessage::TipData{};
                msg->collapsed = true;
                switch (delta.tipType) {
                    case agentxx::agent::WireDelta::TipType::Info:
                        msg->tip->tipLevel = TUIMessage::TipLevel::Info;
                        break;
                    case agentxx::agent::WireDelta::TipType::Warning:
                        msg->tip->tipLevel = TUIMessage::TipLevel::Warning;
                        break;
                    case agentxx::agent::WireDelta::TipType::Error:
                        msg->tip->tipLevel = TUIMessage::TipLevel::Error;
                        break;
                }
                if (st.replica.upsertLocalRow(std::move(*msg))) {
                    if (st.replica.rows().size() > agentxx::client::kLocalMessageLimit) {
                        scheduleLocalTrimCheck();
                    }
                }
                st.isStreaming = true;
            } break;
            case Type::GenStatus: {
                // 生成阶段提示 (agent 侧 GenStatus 增量): 模型节点开始执行但尚无
                // 可见输出时, 消息列表末尾展示占位项; 首个正文/思考 token 或历史行
                // 到达即由本函数清除 (见 TUIRenderState::genPhase 注释)
                st.genPhase    = delta.genPhase;
                st.genToolName = delta.genPhase == agentxx::agent::WireDelta::GenPhase::ToolCall
                                     ? delta.toolName
                                     : std::string{};
                if (delta.genPhase != agentxx::agent::WireDelta::GenPhase::Done) {
                    st.isStreaming = true;
                }
            } break;
            case Type::TurnStart: {
                clearGenPlaceholder();
                st.isStreaming = true;
            } break;
            case Type::TurnEnd: {
                clearGenPlaceholder();
                st.currentNodeName.clear();
                st.streamThinkOverride = -1;
                st.isStreaming         = false;
            } break;
        }
    }
    postRedraw();
}

// ---------------------------------------------------------------------------
// onSync (client 线程)
// ---------------------------------------------------------------------------

void TUIClientAgentIO::onSync(const agentxx::agent::WireSyncPayload& payload) {
    // 连接不再绑定会话: 本端只关注一个会话, 其他会话的同步在 onPeerMessage
    // 已经按会话 id 丢弃; 这里不再有"跟随服务端切换会话"
    // 增量补拉: 服务端只回补"客户端已持有序号之后"的消息,
    // 按 msg.id 去重后追加到本地历史尾部, 不重置本地窗口 (也不清空待输入等状态)
    if (payload.incremental) {
        onIncrementalSync(payload);
        return;
    }
    {
        // 单次 mutate (内部加锁): 不得在持锁状态下再调 mutate() ——
        // 如果先 lock_guard 再调 mutate() 会对同一非递归 mutex 二次加锁,
        // 造成客户端线程死锁 (TUI 启动握手即触发, 界面冻结)
        sharedState_.mutate([&](TUIRenderState& cur) {
            auto st              = std::make_shared<TUIRenderState>();
            auto prev            = sharedState_.snapshot();
            st->cachedModelName  = prev->cachedModelName;
            st->modelNames       = prev->modelNames;
            st->appendComponents = prev->appendComponents;
            st->contextMessages  = prev->contextMessages;
            st->isStreaming      = false;
            // 模型能力表 (多模态输入支持) 与会话无关, 来自 agent 配置的
            // availableModels, 不随 Sync 重置: 切换会话时服务端先回推 Sync
            // 再回推 WireModelInfo, 若此处清空, 重置后能力表为空 ->
            // 输入栏的附件按钮消失 (直到客户端再次拉取模型信息才恢复)
            st->modelCapabilities = prev->modelCapabilities;
            // 模型列表加载标志同理: 已收到过服务端模型信息就不应退回"加载中"
            st->modelInfoLoaded = prev->modelInfoLoaded;
            // 连接状态不随 Sync 重置: 握手后服务端回推完整 Sync 时若被重置回
            // Connecting (默认值), banner 会错误地回到"启动中"
            st->connState = prev->connState;
            // 启动进度不随 Sync 重置: 本地模式下握手后 init 仍在进行,
            // 期间服务端回推的早期 Sync 不应清空正在展示的启动步骤
            st->startupProgress = prev->startupProgress;

            // 消息队列同步 (服务端排队消息镜像)
            st->pendingInputs.clear();
            for (const auto& item : payload.messageQueue) {
                TUIPendingInput pi;
                pi.id          = item.id;
                pi.text        = item.text;
                pi.model       = item.model;
                pi.attachments = item.attachments;
                pi.createdAtMs = item.createdAtMs;
                st->pendingInputs.push_back(std::move(pi));
            }

            // 展示历史: 整体替换为服务端快照 (本地行 local_ 保留),
            // 中途接入时 payload.streaming 写入尾部流式项
            st->replica.reset(payload);
            // 用户消息按正文长短定初始折叠状态 (同步重建的行视为新创建; 本地行跳过)
            foldLongUserMessages(st->replica.rows(), 0, st->replica.rows().size());
            st->streamThinkOverride = -1;
            // 历史分页窗口元数据: fromIndex = 本批消息的起始绝对下标
            // (尾窗同步时 > 0, 上方还有更早历史待分页拉取; 完整同步时为 0);
            // 未返回的分页请求随整体替换作废 (loading 复位), 尾部序号作为新基线
            st->history.resetForSession(std::string{currentSessionId()});
            st->history.reset(
                payload.fromIndex,
                payload.totalMessages != 0 ? payload.totalMessages : payload.messages.size(),
                st->replica.rows().size()
            );
            st->history.observeTailSeq(payload.lastViewSeq);
            if (st->replica.hasStream()) {
                st->isStreaming = true;
            }
            // 队列镜像同步 (服务端排队消息镜像; 队列状态随快照到达)
            {
                std::vector<agentxx::client::MessageQueueMirror::Entry> entries;
                entries.reserve(payload.messageQueue.size());
                for (const auto& item : payload.messageQueue) {
                    entries.push_back(agentxx::client::MessageQueueMirror::Entry{
                        item.id,
                        item.text,
                        item.model,
                        item.attachments,
                        item.createdAtMs,
                    });
                }
                st->queue.applySnapshot(entries, payload.queueState);
            }
            // 直接替换 (旧快照由 UI 线程持有, 自然释放)
            cur = std::move(*st);
        });
    }
    // 消息列表吸附到底部 + 清理中断 UI 状态 + 重置历史分页锚定 (消息整体
    // 替换, 旧状态随之失效): 组件由 UI 线程独占, 经动作队列投递
    enqueueUiAction([this]() {
        if (messageList_) {
            messageList_->setStickToBottom(true);
            messageList_->clearInterruptUiState();
            messageList_->resetHistoryPagination();
            // 整体替换: 未返回的分页请求已作废 (history 已 resetForSession),
            // 滚动屏蔽随之解除
            messageList_->setScrollSuspended(false);
        }
    });
    // 看门狗也一并取消 (它只服务分页请求)
    if (historyPageTimer_) {
        historyPageTimer_->cancel();
        historyPageTimer_.reset();
    }
    postRedraw();
}

// ---------------------------------------------------------------------------
// onTurnResult / onContextStats (client 线程)
// ---------------------------------------------------------------------------

/// 增量补拉: 追加服务端回补的展示消息
///
/// - 按 msg.id 去重 (既有历史里已存在则跳过): 断线期间经 delta 已收到的消息
///   不会重复插入
/// - 历史窗口起点保持不变 (只追加), 总数按服务端给出的值更新
/// - 若本地历史为空 (如首次接入即拿到增量, 不应发生), 退化为整体替换语义,
///   由调用方按普通 Sync 处理
void TUIClientAgentIO::onIncrementalSync(const agentxx::agent::WireSyncPayload& payload) {
    bool applied = false;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (!st.replica.rows().empty()) {
            const size_t messagesBefore = st.replica.rows().size();
            // 按 msg.id 去重后追加 (断线期间经 delta 已收到的行不会重复)
            st.replica.appendIncremental(payload);
            // 用户消息按正文长短定初始折叠状态 (新追加的行)
            foldLongUserMessages(
                st.replica.rows(),
                messagesBefore,
                st.replica.rows().size()
            );
            // 序号连续性: 增量补拉的尾部序号应当接着上次观察到的值
            // (断号说明中间还有未收到的消息; 下一次重连的 afterViewSeq 补拉会补齐,
            //  这里先记警告并把序号基线推进到新值, 供诊断与后续判断使用)
            const auto seqOutcome = st.history.observeTailSeq(payload.lastViewSeq);
            if (seqOutcome == agentxx::client::HistoryWindow::SeqOutcome::Gap) {
                XX_LOGW(
                    "[tui] incremental sync seq gap: received {}, expected {}",
                    payload.lastViewSeq,
                    st.history.lastSeq()
                );
            }
            st.history.noteTailAppended(st.replica.rows().size() - messagesBefore,
                                        payload.totalMessages);
            // 补拉后同样按视口位置清理过旧的头部消息 (超出本地上限时)
            if (st.replica.rows().size() > agentxx::client::kLocalMessageLimit) {
                scheduleLocalTrimCheck();
            }
            applied = true;
        }
    }
    if (applied) {
        postRedraw();
        return;
    }
    // 本地无历史 (异常组合): 按普通 Sync 的整体替换语义处理
    agentxx::agent::WireSyncPayload full = payload;
    full.incremental                     = false;
    onSync(full);
}

void TUIClientAgentIO::onTurnResult(const agentxx::agent::WireTurnResult& /*result*/) {
    // 轮次终态只影响界面状态: 消息内容已由 agent 逐 op 下发 (无本地拼接可收)
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.isStreaming = false;
    }
    postRedraw();
}

void TUIClientAgentIO::onInputReply(const agentxx::agent::WireDataUserInput& ack) {
    // 输入受理应答: 界面不再从 delta 猜测投递结果
    // - rejected: 明确提示用户 (文本/原因由服务端给出)
    // - started/queued/steered: 正常路径 (排队状态由 MessageQueueUpdate 展示)
    if (ack.status != agentxx::agent::InputStatus::Rejected) {
        return;
    }
    const std::string detail = ack.detail.empty() ? ack.reason : ack.detail;
    enqueueUiAction([this, detail] {
        showToast(trf("toast.inputRejected", detail));
    });
    postRedraw();
}

void TUIClientAgentIO::onContextStats(const agentxx::agent::WireContextStats& stats) {
    // 上下文统计写入 sharedState_ (TUI 不持有 Session, 它属于 host 端点线程);
    // 状态栏/Info 侧边栏等组件从 frameState 读取。会话切换后服务端推送
    // 新会话的 context_stats, 显示自动跟随新会话
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.contextTokens               = stats.contextTokens;
        st.maxContextTokens            = stats.maxContextTokens;
        st.tps                         = stats.tps;
        // 会话累计用量 (Info 侧边栏 Context 段): 服务端每次推送都是"当前累计值",
        // 直接覆盖
        st.sessionPromptTokens       = stats.promptTokens;
        st.sessionCompletionTokens   = stats.completionTokens;
        st.sessionTotalTokens        = stats.totalTokens;
        st.sessionCachedPromptTokens = stats.cachedPromptTokens;
        st.sessionUsageKnown
            = (stats.promptTokens > 0 || stats.completionTokens > 0 || stats.totalTokens > 0
               || stats.cachedPromptTokens > 0);
    }
    postRedraw();
}

void TUIClientAgentIO::onModelList(const agentxx::agent::WireModelList& list) {
    // 模型清单 (agent 级推送): 关注该根第一个会话时来一次, 增删模型后重推
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.modelNames                  = list.models;
        for (const auto& cap : list.capabilities) {
            st.modelCapabilities[cap.name] = cap;
        }
        st.modelInfoLoaded = true;
    }
    postRedraw();
}

void TUIClientAgentIO::onModelInfo(const agentxx::agent::WireModelInfo& info) {
    // 当前模型 (会话级推送): 服务端给出的就是该会话的当前值
    // (关注会话时、切换模型后、其它连接改了模型后都会推一条)
    if (info.currentModel.empty()) {
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (st.cachedModelName != info.currentModel) {
            st.cachedModelName = info.currentModel;
            changed            = true;
        }
        // 本地尚未随输入发出的选择作废: 服务端已把当前模型定下来了
        st.pendingModel.clear();
    }
    if (changed) {
        publishModelNameValue();
    }
    postRedraw();
}

void TUIClientAgentIO::onPermissionState(const agentxx::agent::WirePermissionState& state) {
    // 权限状态推送: 关注该根第一个会话时补一次, 切换后广播
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        if (st.fullAuthorized != state.fullAuth) {
            st.fullAuthorized = state.fullAuth;
            changed           = true;
        }
    }
    if (changed) {
        postRedraw();
    }
}

void TUIClientAgentIO::onAsyncWorks(const agentxx::agent::WireAsyncWorks& works) {
    // 本会话创建的后台任务 (Info 侧边栏「后台任务」段): 每次推送都是当前快照,
    // 直接覆盖 —— 任务表状态变化 (排队/起跑/终态) 后服务端会主动重推, 运行期间
    // 每秒一次 (已跑时长跟着走); 完成后条目仍在表里, 照常带出供回看
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.asyncWorks.clear();
        st.asyncWorks.reserve(works.items.size());
        for (const auto& work : works.items) {
            st.asyncWorks.push_back(TUIAsyncWorkItem{
                .id         = work.id,
                .kind       = work.kind,
                .name       = work.name,
                .state      = work.state,
                .elapsedMs  = work.elapsedMs,
                .queueAhead = work.queueAhead,
            });
        }
    }
    postRedraw();
}

void TUIClientAgentIO::onSessionTitle(const agentxx::agent::WireSessionTitle& title) {
    // 会话标题变化 (改名 / 自动标题): 服务端取不到标题时不带该字段, 保留已有显示
    if (title.title.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        st.sessionTitle                = title.title;
    }
    postRedraw();
}

bool TUIClientAgentIO::isCurrentSessionPush(const std::string& sessionId) const {
    // 连接不再绑定会话: 同一条连接只关注一个会话, 旧会话的迟到推送按会话 id 丢弃
    if (sessionId.empty()) {
        return true;
    }
    return sessionId == currentSessionId();
}

void TUIClientAgentIO::onAgentList(const agentxx::agent::WireAgentList& list) {
    // 本端只用一个根: 当前根还在就不动; 不在了换成 primary 的那个
    const std::string current = agentId();
    std::string       primary;
    bool              currentAlive = false;
    for (const auto& info : list.agents) {
        if (info.agentId == current) {
            currentAlive = true;
        }
        if (info.primary) {
            primary = info.agentId;
        }
    }
    if (!currentAlive && !primary.empty()) {
        XX_LOGW("[tui] agent '{}' is gone, switch to primary '{}'", current, primary);
        setAgentId(primary);
    }
}

void TUIClientAgentIO::notePendingReply(uint64_t reqId, PendingReply pending) {
    if (reqId == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(pendingReplyMutex_);
    pendingReplies_[reqId] = std::move(pending);
}

std::optional<TUIClientAgentIO::PendingReply>
    TUIClientAgentIO::takePendingReply(uint64_t reqId) {
    std::lock_guard<std::mutex> lock(pendingReplyMutex_);
    auto                        it = pendingReplies_.find(reqId);
    if (it == pendingReplies_.end()) {
        return std::nullopt;
    }
    auto pending = std::move(it->second);
    pendingReplies_.erase(it);
    return pending;
}

void TUIClientAgentIO::onReply(const agentxx::agent::WireReply& reply) {
    auto pending = takePendingReply(reply.reqId);
    if (!pending.has_value()) {
        // 不是本端登记的请求:
        // - 关注会话的应答 (data = {workDir, title}): 记下服务端工作目录
        // - 其余 (选模型 / 取消 / 清队列) 不需要处理应答, 失败时只记日志
        if (reply.ok && reply.data.is_object() && reply.data.contains("workDir")) {
            const auto data     = agentxx::agent::io::replyDataFocusFromJson(reply.data);
            serverWorkDir_      = data.workDir;
            ctx_.serverWorkDir  = serverWorkDir_;
            if (!data.title.empty()) {
                std::lock_guard<std::mutex> lock(sharedState_.mutex());
                sharedState_.mutableState().sessionTitle = data.title;
            }
            postRedraw();
        } else if (!reply.ok) {
            XX_LOGW(
                "[tui] request {} failed: {} ({})",
                reply.reqId,
                reply.error,
                reply.reason
            );
        }
        return;
    }
    switch (pending->kind) {
        case PendingReplyKind::AppendComponents: {
            if (!reply.ok) {
                XX_LOGW("[tui] get_append_component_info failed: {}", reply.error);
                return;
            }
            const auto data
                = agentxx::agent::io::replyDataAppendComponentsFromJson(reply.data);
            {
                std::lock_guard<std::mutex> lock(sharedState_.mutex());
                auto&                       st = sharedState_.mutableState();
                for (const auto& notif : data.notifications) {
                    st.appendComponents.push_back(notif);
                }
            }
            postRedraw();
        } break;
        case PendingReplyKind::ViewMessagesPage: {
            if (!reply.ok) {
                // 请求失败也要放开滚轮 (否则看门狗要等超时)
                XX_LOGW("[tui] get_view_messages failed: {}", reply.error);
                resumeHistoryScroll();
                return;
            }
            onViewMessagesPage(
                pending->sessionId,
                agentxx::agent::io::replyDataViewMessagesFromJson(reply.data)
            );
        } break;
        case PendingReplyKind::SessionList: {
            if (!reply.ok) {
                const std::string err
                    = reply.error.empty() ? reply.reason : reply.error;
                onSessionListPage(agentxx::agent::WireDataSessionList{}, err);
                return;
            }
            onSessionListPage(
                agentxx::agent::io::replyDataSessionListFromJson(reply.data),
                {}
            );
        } break;
        case PendingReplyKind::RenameSession: {
            std::string title = pending->title;
            if (reply.ok) {
                const auto data = agentxx::agent::io::replyDataTitleFromJson(reply.data);
                if (!data.title.empty()) {
                    title = data.title;
                }
            }
            onSessionRenameResult(pending->sessionId, title, reply.ok, reply.error);
        } break;
        case PendingReplyKind::UserInput: {
            auto data = agentxx::agent::io::replyDataUserInputFromJson(reply.data);
            if (!reply.ok) {
                data.status = std::string{agentxx::agent::InputStatus::Rejected};
                data.detail = reply.error;
            }
            onInputReply(data);
        } break;
        case PendingReplyKind::AddModel: {
            const bool  ok   = reply.ok;
            std::string name = pending->name;
            if (ok) {
                const auto data = agentxx::agent::io::replyDataNameFromJson(reply.data);
                if (!data.name.empty()) {
                    name = data.name;
                }
                // 新增成功: 立即使用该模型 (状态栏 + 下一条消息携带)
                setPendingModel(name);
            }
            const std::string err = reply.error.empty() ? reply.reason : reply.error;
            // 提示与"待选中模型"清理属 UI 线程独占状态: 投递到 UI 线程执行
            enqueueUiAction([this, ok, name, err] {
                pendingNewModel_.clear();
                if (ok) {
                    showToast(trf("toast.modelAdded", name));
                } else {
                    showToast(trf("toast.modelAddFailed", err));
                }
            });
            postRedraw();
        } break;
        case PendingReplyKind::ListDir: {
            ServerListDirResult res;
            res.ok = reply.ok;
            if (reply.ok) {
                auto data      = agentxx::agent::io::replyDataListDirFromJson(reply.data);
                res.currentDir = std::move(data.currentDir);
                res.parentDir  = std::move(data.parentDir);
                res.entries    = std::move(data.entries);
            } else {
                res.error = reply.error.empty() ? reply.reason : reply.error;
            }
            std::function<void(const ServerListDirResult&)> cb;
            {
                std::lock_guard<std::mutex> lock(listDirMutex_);
                auto                        it = pendingListDirCallbacks_.find(reply.reqId);
                if (it != pendingListDirCallbacks_.end()) {
                    cb = std::move(it->second);
                    pendingListDirCallbacks_.erase(it);
                }
            }
            if (cb) {
                enqueueUiAction([cb = std::move(cb), res = std::move(res)]() {
                    cb(res);
                });
            }
        } break;
        case PendingReplyKind::Other:
        default:
            if (!reply.ok) {
                XX_LOGW(
                    "[tui] request {} failed: {} ({})",
                    reply.reqId,
                    reply.error,
                    reply.reason
                );
            }
            break;
    }
}

// ---------------------------------------------------------------------------
// handleInterrupt (client 线程, co_spawn)
//
// 中断表单直接渲染在消息列表中 (Role::Interrupt 消息内嵌交互控件), 不弹窗:
// - 一条中断请求 = 一条消息 = 一份表单 (描述 ui.items 内可含多个输入控件),
//   结果经通道回传 (经 MessageListComponent attachInterruptChannel 注入 UI 线程)
// - 消息携带 agent 侧声明的 UI 描述 (InterruptHandleArg.ui): 控件形态
//   (值按钮/输入框/枚举/勾选项/确认行) 完全由描述数据决定, 客户端不含任何
//   具体询问 (含权限) 的特化分支
// - UI 线程提交/取消后经通道回传 InterruptFormSubmit {Canceled, values, options};
//   规则注册等业务语义由 agent 侧处理结果完成 (客户端只回传表单值/选项)
// - 本协程等待一次提交或取消; 通道关闭 (server 过期通知 / TUI 退出) 时终止,
//   返回已收集结果 (空 values = 未应答)
// ---------------------------------------------------------------------------

asio::awaitable<utilxx_base::Json> TUIClientAgentIO::handleInterrupt(
    std::string_view sessionId,
    std::string_view /*interruptNode*/,
    std::string_view /*interruptValue*/,
    std::string_view interruptArgJson
) {
    std::optional<agentxx::middleware::InterruptHandleArg> argOpt;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            argOpt = agentxx::middleware::InterruptHandleArg::fromJson(
                utilxx_base::Json::parse(interruptArgJson)
            );
            return true;
        },
        [](std::string errinfo) -> bool {
            XX_LOGE("TUIClientAgentIO::handleInterrupt json::parse failed: {}", errinfo);
            return true;
        }
    );
    if (!argOpt.has_value()) {
        co_return utilxx_base::Json::object();
    }
    const auto& handleArg = argOpt.value();
    // 中断 UI 描述 (HIL 中断必填, 见 InterruptHandleArg::ui): 一份描述对应
    // 一份表单 (一条消息); 缺失/非法时留空, 客户端渲染诊断行且不可交互
    const utilxx_base::Json uiJson
        = handleArg.ui.empty() ? utilxx_base::Json{} : handleArg.ui.toJson();

    awaitingInterruptInput_.store(true, std::memory_order_release);

    // 中断头消息已由 agent 线程插入会话历史并经 MessageTip WireDelta 送达
    // (在发起中断请求前插入, 顺序先于本函数的中断表单消息), 此处不再构造

    // 一条中断请求 = 一条消息 = 一份表单 (共享结果通道)
    const int64_t wireId      = interruptWireId_;
    auto          ch          = std::make_shared<InterruptResultChannel>(ex_, 64);
    activeInterrupts_[wireId] = ch;

    // 结果回传通道注入 UI 线程 (MessageListComponent 中断视图):
    // 通道由 client 线程创建, UI 线程交互 (提交/取消) 需经其发送结果
    enqueueUiAction([this, wireId, ch]() {
        if (messageList_) {
            messageList_->attachInterruptChannel(wireId, ch);
        }
    });

    {
        auto m                    = std::make_shared<TUIMessage>();
        m->role                   = TUIMessage::Role::Interrupt;
        m->id                     = fmt::format("local_interrupt_{}", wireId);
        m->interrupt              = TUIMessage::InterruptData{};
        m->interrupt->interruptId = wireId;
        // 表单形态完全由描述数据决定 (各控件字段自包含); 编辑文本/选中项/
        // 勾选项等纯 UI 状态由 InterruptView 按描述惰性初始化, 不存于消息
        m->interrupt->ui = uiJson;
        // 新建的请求恒为未处理: 整份展开且不可折叠 (处理完成后由提交/取消/
        // 过期三处置 true 自动折叠成摘要行)
        m->collapsed = false;
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        // 中断表单消息同样按本地条数上限记账 (它在列表末尾, 吸附底部时必然
        // 在视口内, 不会被清理)
        pushLocalRowLocked(st, std::move(*m));
    }
    postRedraw();

    // 等待一次提交或取消 (通道关闭 = server 过期通知 / TUI 退出 → 按未应答返回)
    // - 结果逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    //   (`auto [a, b] = co_await ...`) 误报为 -Wmaybe-uninitialized
    auto values    = utilxx_base::Json::object();
    auto received  = co_await ch->async_receive(asio::as_tuple(asio::use_awaitable));
    auto ec        = std::get<0>(received);
    auto gotSubmit = std::move(std::get<1>(received));
    if (!ec && !gotSubmit.Canceled) {
        // 一次提交: values 为控件 id → 值 的对象 (控件形态决定值类型);
        // 语义由 agent 侧处理 (客户端只回传表单值, 不解释业务含义)
        if (gotSubmit.values.is_object()) {
            values = std::move(gotSubmit.values);
        }
    }

    // 结果形态: 恒为对象 {"values": {控件 id: 值}} (见 makeInterruptResult;
    // 未提交/取消 = 空对象 —— 处理方按未应答处理)
    const utilxx_base::Json result = agentxx::middleware::makeInterruptResult(values);

    activeInterrupts_.erase(wireId);
    awaitingInterruptInput_.store(false, std::memory_order_release);
    // 中断流程结束 (提交/取消/过期): 清理 UI 线程的 channel 映射与该请求的
    // 表单状态 (消息已固定为 Confirmed/Canceled/Expired)
    enqueueUiAction([this, wireId]() {
        if (messageList_) {
            messageList_->releaseInterruptChannel(wireId);
        }
    });
    co_return result;
}

asio::awaitable<std::optional<std::string>> TUIClientAgentIO::getInput() {
    // 结果逐项取值而不是结构化绑定: GCC 在 -O3 下会把协程帧里的结构化绑定
    // (`auto [a, b] = co_await ...`) 误报为 -Wmaybe-uninitialized
    auto received = co_await inputChannel_->async_receive(asio::as_tuple(asio::use_awaitable));
    if (std::get<0>(received)) {
        co_return std::nullopt;
    }
    co_return std::optional<std::string>(std::move(std::get<1>(received)));
}

} // namespace agentxx::client
