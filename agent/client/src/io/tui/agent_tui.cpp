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

namespace {

/// 模态弹窗的关闭请求在事件处理返回后才执行 (见 OverlayComponent 的关闭约定)
///
/// FTXUI 把事件逐层交给组件处理; 本组件包在根组件外层: 子组件 (含当前模态
/// 弹窗) 的 OnEvent 返回后, 再执行它记下的"请求关闭"
class OverlayCloseFlusher : public ftxui::ComponentBase {
public:

    OverlayCloseFlusher(ftxui::Component child, std::function<void()> flush) :
        flush_(std::move(flush)) {
        Add(std::move(child));
    }

    bool OnEvent(ftxui::Event event) override {
        const bool handled = ComponentBase::OnEvent(event);
        flush_();
        return handled;
    }

private:

    std::function<void()> flush_;
};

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
    // 插件界面适配: 它需要的能力以 lambda 传入 (适配器不认识 TUIClientAgentIO)
    pluginUiAdapter_ = std::make_shared<TuiPluginUiAdapter>(
        TuiPluginUiHost{
            [this] { return pluginManager_; },
            [this] { return sidebar_; },
            [this]() -> const TUITheme& { return theme_; },
            [this] { postRedraw(); },
            [this] { return ex_; },
            [this] { return running(); },
        },
        pluginUi_
    );
    clientDeviceId_ = utilxx::getDeviceId();
    // 注意: TUI 是纯 client 端点, 不持有 AgentContext/Session (属于 server-io
    // 线程); 模型名/上下文统计等所有 agent 侧信息均经 Wire 消息 (WireModelInfo /
    // WireContextStats) 由服务端推送获取, cachedModelName 初始为空,
    // 收到 WireModelInfo 后更新 (调用方在连接建立后发送 WireGetModel 请求)
}

TUIClientAgentIO::~TUIClientAgentIO() {
    stop();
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
// start / stop (UI 线程生命周期: 线程管理 + 组件树构建)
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
        // 界面线程之外的阻塞工作 (目录扫描 / 附件读取): 投到 client io 线程执行,
        // 完成回调经 enqueueUiAction 回到界面线程
        auto weakSelf = weak_from_this();
        ctx_.postBackgroundTask = [weakSelf, ex = ex_](std::function<void()> fn) {
            if (!fn) {
                return;
            }
            auto task = std::make_shared<std::function<void()>>(std::move(fn));
            try {
                asio::post(ex, [weakSelf, task]() {
                    if (!weakSelf.lock()) {
                        return;
                    }
                    try {
                        (*task)();
                    } catch (...) {
                    }
                });
            } catch (...) {
            }
        };
        ctx_.postUiTask = [this](std::function<void()> fn) {
            enqueueUiAction(std::move(fn));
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
            pluginUiAdapter_->reportSidebarRegionVisibility();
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
                    if (pluginUiAdapter_->handleSidebarRegionClick(mouse)) {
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
            if (pluginUi_.formFocusedOwner.size() > 0
                && pluginUiAdapter_->handleSidebarFormKey(event)) {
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
            // 弹窗关闭请求在每次事件处理返回后统一执行 (见 OverlayComponent)
            auto rootWithClose = std::make_shared<OverlayCloseFlusher>(handler, [this] {
                flushClosedModal();
            });
            Loop loop(screen.get(), rootWithClose);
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
                    // 弹窗也可能在 UI 动作 (如后台读取完成) 里请求关闭: 动作执行完同样执行
                    flushClosedModal();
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
    pluginUiAdapter_->startUiAnimationTicker();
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
    // 历史分页看门狗 (回调持弱引用, cancel 只是不留下无意义的等待)
    if (historyPageTimer_) {
        historyPageTimer_->cancel();
        historyPageTimer_.reset();
    }
}

} // namespace agentxx::client
