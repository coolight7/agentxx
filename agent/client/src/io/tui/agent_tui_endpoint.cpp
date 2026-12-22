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
#include "agentxx/middlewares/interrupt_handle_arg.h"
#include "agentxx/ui_desc/interrupt_ui.h"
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

// 客户端端点与请求应答 (client io 线程):
// - 协议收发: onPeerMessage / onDelta / onSync 及各类服务端推送
// - 请求登记与应答配对: notePendingReply / takePendingReply / onReply
// - 会话与历史请求: 分页拉取 / 改名 / 目录列举 / 输入发送与队列状态
// - 连接状态与重试: setConnState / onServerReady / waitRetry / requestRetry
// 界面状态与动作分发在 agent_tui_ui_actions.cpp, 插件界面适配在
// tui_plugin_ui_adapter.cpp, 更新检查在 agent_tui_update.cpp,
// 线程与组件树生命周期在 agent_tui.cpp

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
    ConnState previous = ConnState::Connecting;
    {
        std::lock_guard<std::mutex> lock(sharedState_.mutex());
        auto&                       st = sharedState_.mutableState();
        previous                       = st.connState;
        st.connState                   = state;
    }
    // 连接离开 Connected: 等待应答的请求不会再收到回复, 整张请求表按失败清掉
    if (previous == ConnState::Connected && state != ConnState::Connected) {
        clearPendingRequests(std::string{tr("toast.connectionClosed")});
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

void TUIClientAgentIO::pushLocalRowLocked(TUIRenderState& st, TUIMessage row) {
    if (!st.replica.upsertLocalRow(std::move(row))) {
        return;
    }
    if (st.replica.rows().size() > agentxx::client::kLocalMessageLimit) {
        scheduleLocalTrimCheck();
    }
}

// ---------------------------------------------------------------------------
// 本地消息条数上限 (client 线程投递 + UI 线程执行; 见 model/message_window.h)
//
// 为什么判定在 UI 线程: "哪些消息可以安全清理"取决于消息列表当前的滚动位置
// (视口顶行所在消息), 这只有 UI 线程独占的组件知道。client 线程在末尾追加消息时
// 只投递一次检查 (原子去重), 清理在帧首动作队列里执行, 同帧的布局/渲染随即按
// 新列表 (与收缩后的并行数组) 进行。
// ---------------------------------------------------------------------------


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

/// 增量补拉: 追加服务端回补的展示消息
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
    {
        std::lock_guard<std::mutex> lock(pendingReplyMutex_);
        pendingReplies_[reqId] = std::move(pending);
    }
    // 超时定时器在客户端执行器上创建 (定时器操作只在该线程进行)
    auto weak = weak_from_this();
    asio::post(ex_, [weak, reqId]() {
        auto self = weak.lock();
        if (!self) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(self->pendingReplyMutex_);
            if (self->pendingReplies_.find(reqId) == self->pendingReplies_.end()) {
                return; // 已被应答或清理
            }
        }
        auto timer = std::make_shared<asio::steady_timer>(self->ex_);
        timer->expires_after(kPendingReplyTimeout);
        timer->async_wait([weak, reqId, timer](utilxx_base::AsioErrorCode ec) {
            if (ec) {
                return; // 已取消
            }
            if (auto owner = weak.lock()) {
                owner->onPendingReplyTimeout(reqId);
            }
        });
    });
}

void TUIClientAgentIO::onPendingReplyTimeout(uint64_t reqId) {
    PendingReply pending;
    {
        std::lock_guard<std::mutex> lock(pendingReplyMutex_);
        auto                        it = pendingReplies_.find(reqId);
        if (it == pendingReplies_.end()) {
            return; // 已被应答或清理
        }
        pending = std::move(it->second);
        pendingReplies_.erase(it);
    }
    const std::string error{tr("toast.requestTimeout")};
    XX_LOGW("[tui] request {} timed out: {}", reqId, error);
    failPendingReply(reqId, pending, error);
}

void TUIClientAgentIO::failPendingReply(
    uint64_t            reqId,
    const PendingReply& pending,
    const std::string&  error
) {
    switch (pending.kind) {
        case PendingReplyKind::AppendComponents:
            XX_LOGW("[tui] get_append_component_info failed: {}", error);
            break;
        case PendingReplyKind::ViewMessagesPage:
            XX_LOGW("[tui] get_view_messages failed: {}", error);
            resumeHistoryScroll();
            break;
        case PendingReplyKind::SessionList:
            onSessionListPage(agentxx::agent::WireDataSessionList{}, error);
            break;
        case PendingReplyKind::RenameSession:
            onSessionRenameResult(pending.sessionId, pending.title, false, error);
            break;
        case PendingReplyKind::UserInput: {
            auto data   = agentxx::agent::io::replyDataUserInputFromJson(utilxx_base::Json::object());
            data.status = std::string{agentxx::agent::InputStatus::Rejected};
            data.detail = error;
            onInputReply(data);
        } break;
        case PendingReplyKind::AddModel: {
            enqueueUiAction([this, error] {
                pendingNewModel_.clear();
                showToast(trf("toast.modelAddFailed", error));
            });
            postRedraw();
        } break;
        case PendingReplyKind::ListDir: {
            ServerListDirResult res;
            res.ok    = false;
            res.error = error;
            std::function<void(const ServerListDirResult&)> cb;
            {
                std::lock_guard<std::mutex> lock(listDirMutex_);
                auto                        it = pendingListDirCallbacks_.find(reqId);
                if (it != pendingListDirCallbacks_.end()) {
                    cb = std::move(it->second);
                    pendingListDirCallbacks_.erase(it);
                }
            }
            if (cb) {
                enqueueUiAction([cb = std::move(cb), res = std::move(res)]() { cb(res); });
            }
        } break;
        case PendingReplyKind::Other:
        default:
            XX_LOGW("[tui] request {} failed: {}", reqId, error);
            break;
    }
}

void TUIClientAgentIO::clearPendingRequests(const std::string& reason) {
    std::unordered_map<uint64_t, PendingReply> pending;
    {
        std::lock_guard<std::mutex> lock(pendingReplyMutex_);
        pending.swap(pendingReplies_);
    }
    for (auto& [reqId, entry] : pending) {
        failPendingReply(reqId, entry, reason);
    }
    // 回调表里剩下的 (请求表中已没有对应项) 同样按失败回调, 不留在表里
    std::unordered_map<uint64_t, std::function<void(const ServerListDirResult&)>> callbacks;
    {
        std::lock_guard<std::mutex> lock(listDirMutex_);
        callbacks.swap(pendingListDirCallbacks_);
    }
    for (auto& [reqId, cb] : callbacks) {
        (void)reqId;
        ServerListDirResult res;
        res.ok    = false;
        res.error = reason;
        if (cb) {
            enqueueUiAction([cb = std::move(cb), res = std::move(res)]() { cb(res); });
        }
    }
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
