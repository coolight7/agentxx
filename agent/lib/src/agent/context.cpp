#include "agentxx/agent/context.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/model_registry.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/plugin/plugin_manager.h"
#include "agentxx/verify/runtime.h"
#include "utilxx/async_offload.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>
#include <filesystem>

namespace agentxx {
namespace agent {

namespace {

/// 拼接提示词段 (空段跳过; 段间用一个空行分隔)
void appendPromptSegment(std::string& combined, const std::string& segment) {
    if (segment.empty()) {
        return;
    }
    if (!combined.empty()) {
        if (combined.back() != (char)0x0a) {
            combined += "\n";
        }
        if (combined.size() < 2 || combined.compare(combined.size() - 2, 2, "\n\n") != 0) {
            combined += "\n";
        }
    }
    combined += segment;
}

/// 受检会话模块与展示历史核对（中等）: 直播槽占着 ↔ 模型 `streamOpen`
/// - 只有接入会话库（日志写入）时才跟踪流式状态, 内存会话不比
void verifySessionStream(
    const verify::SessionModule& mod, bool hasStoreHooks, bool productStreaming
) {
    if constexpr (verify::kRuntimeChecks) {
        if (!hasStoreHooks) {
            return;
        }
        const bool modelOpen = mod.record().streamOpen;
        if (modelOpen == productStreaming) {
            return;
        }
        verify::reportMismatch(
            verify::CheckLevel::Medium,
            "session model record",
            "session",
            fmt::format("streamOpen model={} product={}", modelOpen, productStreaming)
        );
    }
}

/// 受检会话模块与流式定稿核对（中等）
/// - 定稿结束流式输出, 并为这条消息占下一条日志序号（`pending` 且 `pendingCount = 1`）
/// - 没提交就先把占下的位置还回去的场合（已刷出待写队列）不核对
void verifySessionStreamFinalized(const verify::SessionModule& mod) {
    if constexpr (verify::kRuntimeChecks) {
        const auto& rec = mod.record();
        if (rec.streamOpen || !rec.pending || rec.pendingCount != 1) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "session model record",
                "session",
                fmt::format(
                    "stream finalize: streamOpen={} pending={} pendingCount={}",
                    rec.streamOpen,
                    rec.pending,
                    rec.pendingCount
                )
            );
        }
    }
}

} // namespace

AgentContext::AgentContext() = default;

asio::awaitable<bool> AgentContext::shutdownPluginsAsync(std::chrono::milliseconds timeout) {
    if (!pluginManager) {
        co_return true;
    }
    // 先拆本 agent 的挂载 (驱动插件 unmount + 摘 agent 级注册 + 从主程序的挂载表移除)
    if (pluginMount) {
        co_await pluginManager->unmountAgentAsync(pluginMount->agentId());
        pluginMount.reset();
    }
    // 管理器是共享的 (容器/主程序注入, pluginManagerOwned=false) 时到此为止:
    // `shutdownAsync` 是把管理器里的**全部**插件实例卸掉, 一旦对共享管理器调用,
    // 销毁任何一个 agent (包括插件自己建的人设根) 都会把创建它的插件一起卸掉。
    // 共享管理器的关闭由它的主人负责 (AgentHost / 主程序调用 shutdownAsync)。
    if (!pluginManagerOwned) {
        co_return true;
    }
    co_return co_await pluginManager->shutdownAsync(timeout);
}

AgentContext::~AgentContext() {
    // 挂载必须随 agent 一起拆: 残留的挂载会让插件以为这个 agent 还在
    if (pluginMount) {
        XX_LOGW(
            "AgentContext destroyed with plugin mount '{}' still attached; "
            "the owner should await agent->shutdownAsync() first",
            pluginMount->agentId()
        );
        pluginMount.reset();
    }
    // 插件管理器先卸载全部插件, 断开中间件↔实例循环引用
    // (handles 由 middlewareHandleContext 持有, 其析构晚于 pluginManager)
    // - 只处理自建的管理器: 共享管理器 (AgentHost 注入) 属于主程序,
    //   其它 agent 还在用它, 不能随本上下文卸掉全部插件
    if (pluginManager && pluginManagerOwned) {
        pluginManager->shutdownAll();
        if (pluginManager->hasPendingClose()) {
            // 析构无法等待异步 stop 事务: 这些实例保持 CloseFailed 并保留
            // 上下文/动态库。owner 应在停止 IO executor 前 await shutdownAsync()。
            XX_LOGW("AgentContext destroyed with plugins still closing; owner should await "
                    "agent->shutdownAsync() before stopping the agent IO executor");
        }
    }
}

Session::Session() {
    // 展示增量由 ViewHistory 在写入生效后回调发出：持久化模式 = 日志写库成功之后，
    // 内存模式 = 写入内存窗口后（见 [ViewHistory::append] / [ViewHistory::update]）
    viewHistory_.setDeltaSink([this](const ViewMessage& msg, bool isAppend) {
        emitViewDelta(msg, isAppend);
    });
}

Session::~Session() = default;

const std::string& Session::title() const noexcept {
    static const std::string kEmpty;
    return contextStats ? contextStats->title : kEmpty;
}

void Session::setTitle(std::string title) {
    if (contextStats) {
        contextStats->title = std::move(title);
    }
}

void Session::adoptQueue(std::shared_ptr<SessionQueue> other) {
    assertIoThread();
    if (!other || other == queue_) {
        return;
    }
    queue_->mergeFrom(*other);
}

void Session::noteTurnOutcome(bool hasError, bool canceled, std::string error) {
    assertIoThread();
    if (!hasError) {
        lastOutcome_ = SessionTurnOutcome::Completed;
        lastError_.clear();
        return;
    }
    lastOutcome_ = canceled ? SessionTurnOutcome::Canceled : SessionTurnOutcome::Failed;
    lastError_   = std::move(error);
}

void Session::emitViewDelta(const ViewMessage& msg, bool isAppend) {
    if (!io) {
        return;
    }
    // 增量发的是日志里那一行：附件只留元数据（dataUrl 不入增量，与日志载荷同一规则）
    ViewMessage out = msg;
    for (auto& att : out.attachments) {
        att.dataUrl.clear();
    }
    WireDelta delta;
    delta.message = std::make_shared<ViewMessage>(std::move(out));
    delta.type    = isAppend ? WireDelta::Type::InsertMessage : WireDelta::Type::UpdateMessage;
    delta.seq     = nextDeltaSeq();
    io->sendToPeer(std::move(delta));
}

void Session::setStoreHooks(SessionStoreHooks hooks) {
    assertIoThread();
    llmContext_.setSaveHook(std::move(hooks.onSaveLlmMessages));
    saveMetaText_ = std::move(hooks.onSaveMetaText);
    loadMetaText_ = std::move(hooks.onLoadMetaText);
    viewHistory_.setStoreHooks(std::move(hooks));
}

bool Session::setMetaText(std::string_view key, std::string_view value) {
    assertIoThread();
    if (!saveMetaText_) {
        return false;
    }
    return saveMetaText_(key, value);
}

std::string Session::metaText(std::string_view key) const {
    if (!loadMetaText_) {
        return {};
    }
    return loadMetaText_(key);
}

std::string Session::beginStreamingView(ViewMessage skeleton) {
    assertIoThread();
    // 受检会话模块: 流式输出一次只能开一个, 开始后收到分块不占日志序号
    // (只有启用持久化时才跟踪: 内存会话没有日志写入去提交定稿占下的位置)
    if constexpr (verify::kRuntimeChecks) {
        if (viewHistory_.hasStoreHooks()) {
            verify::check(
                verify::CheckLevel::Low,
                "session model stream_begin",
                "session",
                sessionModule_.stream_begin()
            );
        }
    }
    const auto id = viewHistory_.beginStreaming(std::move(skeleton));
    verifySessionStream(
        sessionModule_,
        viewHistory_.hasStoreHooks(),
        viewHistory_.streamingView.has_value()
    );
    return id;
}

void Session::appendStreamingText(std::string_view text) {
    assertIoThread();
    // 只有直播槽开着且确实收到正文时才算一个分块
    if constexpr (verify::kRuntimeChecks) {
        if (viewHistory_.streamingView.has_value() && !text.empty()
            && sessionModule_.record().streamOpen) {
            verify::check(
                verify::CheckLevel::Low,
                "session model stream_chunk",
                "session",
                sessionModule_.stream_chunk()
            );
        }
    }
    viewHistory_.appendStreamingText(text);
}

void Session::mergeStreamingThink(const ViewMessage::ThinkData& data) {
    assertIoThread();
    if constexpr (verify::kRuntimeChecks) {
        if (viewHistory_.streamingView.has_value() && sessionModule_.record().streamOpen) {
            verify::check(
                verify::CheckLevel::Low,
                "session model stream_chunk",
                "session",
                sessionModule_.stream_chunk()
            );
        }
    }
    viewHistory_.mergeStreamingThink(data);
}

std::string Session::finalizeStreamingView(ViewMessage finalMsg) {
    assertIoThread();
    if constexpr (verify::kRuntimeChecks) {
        if (viewHistory_.streamingView.has_value() && sessionModule_.record().streamOpen) {
            // 上一条定稿占下的日志位置可能还留在待写入队列里 (展示历史按窗口合并写入):
            // 先写出去, 让那次定稿把位置提交掉; 队列已被清掉时把这个位置还回去
            if (sessionModule_.record().pending) {
                viewHistory_.flushPendingWrites();
                if (sessionModule_.record().pending) {
                    verify::check(
                        verify::CheckLevel::Low,
                        "session model stream_release",
                        "session",
                        sessionModule_.release()
                    );
                }
            }
            // 定稿为整条消息占好一条日志序号 (pendingCount = 1), 这条消息写入日志时
            // 直接提交这一条
            const auto finalizeCode = sessionModule_.stream_finalize();
            verify::check(
                verify::CheckLevel::Low,
                "session model stream_finalize",
                "session",
                finalizeCode
            );
            if (finalizeCode == verify::Code::Ok) {
                verifySessionStreamFinalized(sessionModule_);
            }
        }
    }
    const auto id = viewHistory_.finalizeStreaming(std::move(finalMsg));
    verifySessionStream(
        sessionModule_,
        viewHistory_.hasStoreHooks(),
        viewHistory_.streamingView.has_value()
    );
    return id;
}

void Session::clearStreamingView() {
    assertIoThread();
    if constexpr (verify::kRuntimeChecks) {
        if (viewHistory_.streamingView.has_value() && sessionModule_.record().streamOpen) {
            verify::check(
                verify::CheckLevel::Low,
                "session model stream_abort",
                "session",
                sessionModule_.stream_abort()
            );
        }
    }
    viewHistory_.clearStreaming();
    verifySessionStream(
        sessionModule_,
        viewHistory_.hasStoreHooks(),
        viewHistory_.streamingView.has_value()
    );
}

void Session::persistNow(std::string_view reason) {
    assertIoThread();
    if (!llmContext_.hasSaveHook() && !viewHistory_.hasStoreHooks()) {
        // 内存模式 (未启用持久化): 无写入磁盘内容, 也不产生日志噪音
        return;
    }
    // 空会话不写入磁盘: 只连接/切换过、还没产生任何消息的会话写入磁盘会建出空的会话库,
    // 会话列表里随后多出一条无内容条目; 第一条消息写入时 (appendViewMessage /
    // saveLlmMessages) 才建立会话库。进程退出时的整体刷盘也走本入口
    if (viewHistory_.empty() && llmContext_.empty()) {
        return;
    }
    XX_LOGD("Session: persist now ({})", reason);
    llmContext_.save();
    viewHistory_.flushPendingWrites();
}

void Session::persistThrottled(std::string_view reason) {
    assertIoThread();
    if (!llmContext_.hasSaveHook() && !viewHistory_.hasStoreHooks()) {
        return;
    }
    XX_LOGT("Session: persist throttled ({})", reason);
    // 上下文按既有节流窗口 (首次/超窗口立即写)
    llmContext_.requestSaveThrottled();
    // 展示历史: 追加时已入待写入磁盘队列, 这里只在窗口外补一次刷出
    viewHistory_.flushThrottled();
}

void Session::enqueuePendingInput(MessageQueueItem input) {
    assertIoThread();
    if (input.delivery.empty()) {
        input.delivery = std::string{InputDelivery::NextTurn};
    }
    pendingInputs_.push_back(std::move(input));
}

std::vector<MessageQueueItem> Session::takePendingInputs(std::string_view delivery) {
    assertIoThread();
    std::vector<MessageQueueItem> out;
    auto                             it = pendingInputs_.begin();
    while (it != pendingInputs_.end()) {
        if (it->delivery == delivery) {
            out.push_back(std::move(*it));
            it = pendingInputs_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

size_t Session::pendingInputCount(std::string_view sourcePrefix) const {
    assertIoThread();
    if (sourcePrefix.empty()) {
        return pendingInputs_.size();
    }
    return static_cast<size_t>(std::count_if(
        pendingInputs_.begin(),
        pendingInputs_.end(),
        [&](const MessageQueueItem& input) {
            return std::string_view{input.source}.starts_with(sourcePrefix);
        }
    ));
}

/// 用量记录聚合 → 会话累计用量 (界面展示"已消耗 token"用)
static SessionUsageTotals usageTotalsOf(const SessionStore::UsageSummary& summary) {
    SessionUsageTotals out;
    out.promptTokens       = summary.promptTokens;
    out.completionTokens   = summary.completionTokens;
    out.totalTokens        = summary.totalTokens;
    out.cachedPromptTokens = summary.cachedPromptTokens;
    return out;
}

void SessionsManager::restoreSessionFrom(
    const std::shared_ptr<Session>&      session,
    std::string_view                     sessionId,
    const std::shared_ptr<SessionStore>& store,
    std::vector<ViewMessage>             viewMessages,
    uint64_t                             viewWindowBase,
    uint64_t                             lastViewSeq,
    uint64_t                             msgIdCounter,
    const utilxx_base::Json&             llmMessages,
    const SessionUsageTotals&            usage,
    const std::string&                   title,
    uint64_t                             journalSeq,
    uint64_t                             writerEpoch
) const {
    // 恢复的工具行参数按当前工具 schema 修正 (库里存的是模型原文)
    normalizeToolViewArgs(viewMessages);
    session->setViewWindowCap(viewWindowMessages);
    session->restoreWindow(
        std::move(viewMessages),
        viewWindowBase,
        lastViewSeq,
        msgIdCounter
    );
    session->replaceMessagesFromJson(llmMessages);
    // 受检会话模块: 按日志的已提交序号对齐进度 (已分配序号与已提交序号都从它起算);
    // 写入代次取会话库 meta 里的 writer_epoch (模块自己已经前进过时保留较大的值)
    if constexpr (verify::kRuntimeChecks) {
        const auto openCode = session->sessionModule().open(
            std::max(session->sessionModule().record().writerEpoch, writerEpoch),
            journalSeq,
            journalSeq
        );
        verify::checkf(
            verify::CheckLevel::Low,
            "session model open",
            openCode,
            "session=`{}` seq={}",
            sessionId,
            journalSeq
        );
        if (openCode == verify::Code::Ok) {
            // 中等核对: 打开之后三个进度字段对齐到库里读到的值
            const auto& rec = session->sessionModule().record();
            if (rec.lastSeq != journalSeq || rec.committedSeq != journalSeq
                || rec.writerEpoch < writerEpoch) {
                verify::reportMismatch(
                    verify::CheckLevel::Medium,
                    "session model record",
                    fmt::format("session=`{}` at open", sessionId),
                    fmt::format(
                        "lastSeq={} committedSeq={} writerEpoch={} (journal={} epoch={})",
                        rec.lastSeq,
                        rec.committedSeq,
                        rec.writerEpoch,
                        journalSeq,
                        writerEpoch
                    )
                );
            }
        }
    }
    session->setStoreHooks(
        makeSessionStoreHooks(store, std::string{sessionId}, session, toolArgsNormalizer)
    );
    // 累计用量与标题从会话库恢复: 界面显示"本会话已消耗多少 token"与标题跨进程重启连续
    if (session->contextStats) {
        session->contextStats->usage = usage;
        session->contextStats->title = title;
    }
}

std::shared_ptr<Session> SessionsManager::getOrCreate(std::string_view sessionId) {
    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        return it->second;
    }
    auto session    = std::make_shared<Session>();
    auto localStore = this->sessionStore;
    if (localStore) {
        // 从 SQLite 恢复该 session 的展示历史尾窗/LLM 上下文, 并绑定持久化回调
        auto loaded = localStore->loadSession(sessionId, viewTailCount());
        restoreSessionFrom(
            session,
            sessionId,
            localStore,
            std::move(loaded.viewMessages),
            loaded.viewWindowBase,
            loaded.lastViewSeq,
            loaded.msgIdCounter,
            loaded.llmMessages,
            usageTotalsOf(loaded.usage),
            loaded.title,
            loaded.journalSeq,
            loaded.writerEpoch
        );
    }
    session->setMetrics(metrics);
    utilxx_base::insertHeterogeneous(sessions_, std::string{sessionId}, session);
    return session;
}

asio::awaitable<std::shared_ptr<Session>>
    SessionsManager::getOrCreateAsync(std::string_view sessionId, asio::thread_pool* pool) {
    auto it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        co_return it->second;
    }

    auto                        localStore = this->sessionStore;
    const size_t                tailCount  = viewTailCount();
    SessionStore::LoadedSession loaded;
    if (localStore) {
        if (pool) {
            loaded = co_await utilxx::offloadAsync<SessionStore::LoadedSession>(
                *pool,
                [localStore, tailCount, sid = std::string(sessionId)]()
                    -> asio::awaitable<SessionStore::LoadedSession> {
                    co_return localStore->loadSession(sid, tailCount);
                }
            );
        } else {
            loaded = localStore->loadSession(sessionId, tailCount);
        }
    }

    it = sessions_.find(sessionId);
    if (it != sessions_.end()) {
        co_return it->second;
    }

    auto session = std::make_shared<Session>();
    if (localStore) {
        restoreSessionFrom(
            session,
            sessionId,
            localStore,
            std::move(loaded.viewMessages),
            loaded.viewWindowBase,
            loaded.lastViewSeq,
            loaded.msgIdCounter,
            loaded.llmMessages,
            usageTotalsOf(loaded.usage),
            loaded.title,
            loaded.journalSeq,
            loaded.writerEpoch
        );
    }
    session->setMetrics(metrics);
    utilxx_base::insertHeterogeneous(sessions_, std::string{sessionId}, session);
    co_return session;
}
std::shared_ptr<Session> SessionsManager::get(std::string_view sessionId) {
    auto it = sessions_.find(sessionId);
    return it == sessions_.end() ? nullptr : it->second;
}

void SessionsManager::normalizeToolViewArgs(std::vector<ViewMessage>& rows) const {
    normalizeToolViewArgsIn(toolArgsNormalizer, rows);
}

void SessionsManager::remove(std::string_view sessionId) {
    // 异构查找删除, 免除 string_view→string 拷贝 (libc++ 无 C++23 异构 erase)
    utilxx_base::eraseHeterogeneous(sessions_, sessionId);
}

std::shared_ptr<Session> AgentContext::getSession(std::string_view sessionId) {
    return sessions->getOrCreate(sessionId);
}

asio::awaitable<std::shared_ptr<Session>> AgentContext::getSessionAsync(std::string_view sessionId
) {
    if (sessions) {
        co_return co_await sessions->getOrCreateAsync(sessionId, threadPool.get());
    }
    co_return nullptr;
}

void AgentContext::setSessionWorkDir(std::string_view sessionId, std::string_view absWorkDir) {
    if (sessionId.empty()) {
        return;
    }
    // mutex 保护: 端点线程 (如 ACP HTTP handler) 与 io 线程并发读写安全
    std::lock_guard lk(sessionWorkDirMu_);
    if (absWorkDir.empty()) {
        utilxx_base::eraseHeterogeneous(sessionWorkDirs_, sessionId);
        return;
    }
    utilxx_base::insertOrAssignHeterogeneous(
        sessionWorkDirs_,
        std::string{sessionId},
        std::string{absWorkDir}
    );
}

void AgentContext::clearSessionWorkDir(std::string_view sessionId) {
    std::lock_guard lk(sessionWorkDirMu_);
    utilxx_base::eraseHeterogeneous(sessionWorkDirs_, sessionId);
}

std::string AgentContext::getSessionBaseWorkDir(std::string_view sessionId) const {
    // 会话工作目录覆写 (各会话独立, 如 ACP 客户端注入的 cwd;
    // mutex 保护, 任意线程可读)
    {
        std::lock_guard lk(sessionWorkDirMu_);
        if (auto it = sessionWorkDirs_.find(sessionId); it != sessionWorkDirs_.end()) {
            return it->second;
        }
    }
    // 回退 agent 级配置 (yaml work_dir / 进程 cwd), 沿用旧行为
    if (agentConfig) {
        auto wd = agentConfig->resolvedWorkDir();
        if (!wd.empty()) {
            return wd;
        }
    }
    return {};
}

std::string AgentContext::getSessionWorkDir(std::string_view sessionId) const {
    // worktree 绑定优先 (worktree 模式; Session 可变状态仅 io 线程读写,
    // 本方法约定在 io 线程调用 —— 插件的 work_dir 表入口就在该线程执行工作体)
    auto session = sessions->get(sessionId);
    if (session) {
        const auto& wb = session->getWorktreeBinding();
        if (!wb.path.empty()) {
            return wb.path;
        }
    }
    return getSessionBaseWorkDir(sessionId);
}

std::string AgentContext::sessionTempDir(std::string_view sessionId) {
    std::error_code ec;
    auto            tempRoot = std::filesystem::temp_directory_path(ec);
    if (ec) {
        XX_LOGW("AgentContext::sessionTempDir: temp dir unavailable: {}", ec.message());
        return {};
    }
    // 目录段与会话数据目录同一套清洗规则: 空 ID 记为 "default", 非法字符替换,
    // 超长截断, 避免不同会话落到同一目录或路径穿越
    auto dir = tempRoot / "agentxx" / SessionStore::sanitizeSessionId(sessionId);
    return dir.generic_string();
}

std::string AgentContext::getSessionCurrentModelName(std::string_view sessionId) const {
    std::string selected;
    auto        session = sessions ? sessions->get(sessionId) : nullptr;
    if (session) {
        selected = session->getModelName();
    }
    // 表里已有模型时由它做权威解析: 会话没选模型 / 选了已下架的模型 → 默认模型
    // - 判定必须是 size() > 0 而不是"指针非空": 进程共享的注册表在 `AgentHost::create`
    //   里就挂到上下文上了 (插件 `start` 里挂的根也要能查模型), 但模型要到 `init()`
    //   才注册。客户端握手后立刻发 `WireGetModel` (见 mode_runners 的
    //   onTransportStarted), 那会儿表是空的, 当成"有表但在里面找不到"会解析出空串,
    //   状态栏于是显示"未选择", 而配置里的 `model.use.default` 明明有值
    if (modelRegistry && modelRegistry->size() > 0) {
        return modelRegistry->resolveModelName(selected);
    }
    // 表还没建 (init 之前 / 测试嵌入场景): 回退到配置选定的模型
    // - 会话已选过模型 (从会话库恢复): 直接用该名称 (selectModel 只记 registry 内的条目名)
    // - 否则用配置决定的默认条目名 (与 init 建表后定下的默认模型同一规则), 客户端启动时
    //   显示的模型名就是用户在 yaml 里写的那一个, 而不是上游 model_name
    if (!selected.empty()) {
        return selected;
    }
    if (agentConfig) {
        return agentConfig->defaultModelName();
    }
    return {};
}

const ModelConfig& AgentContext::getSessionCurrentModelConfig(std::string_view sessionId) const {
    // 与 getSessionCurrentModelName 同一处判定: 表空着 (init 之前) 不算"有表",
    // 否则会拿到 ModelConfig::defaultModelConfig (空配置) 而不是配置里的模型
    if (modelRegistry && modelRegistry->size() > 0) {
        return modelRegistry->getModelConfig(getSessionCurrentModelName(sessionId));
    }
    // 表还没建 (init 之前 / 测试嵌入场景): 用配置里同一条目的配置, 找不到再用主模型
    if (agentConfig) {
        auto it = agentConfig->availableModels.find(getSessionCurrentModelName(sessionId));
        if (it != agentConfig->availableModels.end()) {
            return it->second;
        }
        return agentConfig->model;
    }
    return ModelConfig::defaultModelConfig;
}

std::vector<std::pair<std::string, std::string>>
    AgentContext::buildStableContextSections(std::string_view sessionId) const {
    std::vector<std::pair<std::string, std::string>> out;
    if (!promptSources) {
        return out;
    }
    // 运行时段由来源注册表持有 (不再经 graphData 中转): 顺序 (order, 键名) 稳定,
    // 内容只在 model call 的 start 回调里按标记重取
    for (const auto& section : promptSources->stableSections(sessionId)) {
        out.emplace_back(std::string{section.key}, std::string{section.text});
    }
    return out;
}

std::vector<std::pair<std::string, std::string>>
    AgentContext::buildDynamicContextSections(std::string_view sessionId) const {
    std::vector<std::pair<std::string, std::string>> out;
    if (!promptSources) {
        return out;
    }
    for (const auto& section : promptSources->dynamicSections(sessionId)) {
        out.emplace_back(std::string{section.key}, std::string{section.text});
    }
    return out;
}

std::vector<PromptSectionView> AgentContext::promptSectionViews(std::string_view sessionId) const {
    std::vector<PromptSectionView> out;
    // 配置作用域静态段 (只读引用 AgentPrompt 内部存储, 只在本次调用内有效)
    if (agentConfig) {
        for (const auto& section : agentConfig->prompt.orderedAppendSections()) {
            out.push_back(PromptSectionView{
                .key   = section.key,
                .text  = section.text,
                .order = section.order,
                .owner = section.source,
                .scope = PromptSectionScope::Config,
                .slot  = PromptSectionSlot::Stable,
            });
        }
    }
    // 接下来是运行时段 (会话作用域)
    if (promptSources) {
        for (const auto& section : promptSources->stableSections(sessionId)) {
            out.push_back(section);
        }
        for (const auto& section : promptSources->dynamicSections(sessionId)) {
            out.push_back(section);
        }
    }
    return out;
}

std::string AgentContext::renderPromptVars(std::string text, std::string_view sessionId) const {
    // - 拼接完成后统一替换, 自定义 systemPrompt 与各附加段都生效
    // - 工作目录取基准值 (不含 worktree 绑定): 进出 worktree 由工具在会话内切换,
    //   模型从工具结果得知, 系统提示词不跟着变化
    // - 会话 ID 为空时按 "default" 参与替换, 与 sessionTempDir 的目录名一致
    PromptSessionVars vars;
    vars.sessionId = sessionId.empty() ? std::string{"default"} : std::string{sessionId};
    vars.workDir   = getSessionBaseWorkDir(sessionId);
    vars.tempDir   = sessionTempDir(sessionId);
#if XX_IS_WIN_D
    vars.platform = "Windows";
#elif XX_IS_LINUX_D
    vars.platform = "Linux";
#elif XX_IS_MACOS_D
    vars.platform = "macOS";
#elif XX_IS_ANDROID_D
    vars.platform = "Android";
#elif XX_IS_IOS_D
    vars.platform = "iOS";
#else
    vars.platform = "Unknown";
#endif
    return AgentPrompt::renderVars(text, vars);
}

std::string AgentContext::buildSystemPromptStable(std::string_view sessionId) const {
    if (!agentConfig) {
        return "";
    }
    std::string combined;
    appendPromptSegment(combined, agentConfig->prompt.systemPrompt);
    // 静态附加段: 按段落 order 排序, 同 order 按键名字典序稳定排列
    for (const auto& section : agentConfig->prompt.orderedAppendSections()) {
        appendPromptSegment(combined, std::string{section.text});
    }
    // 运行时稳定附加段 (记忆文件内容 / 技能清单): 随 system 消息一起进稳定前缀,
    // 上游的 KV/前缀缓存能命中; 文本由来源注册表持有, 只在 model call 的 start
    // 回调里按标记重取 (首次 / 压缩完成 / 资源变更 / 显式请求)
    for (const auto& [source, text] : buildStableContextSections(sessionId)) {
        (void)source;
        appendPromptSegment(combined, text);
    }
    return renderPromptVars(std::move(combined), sessionId);
}

std::string AgentContext::buildSystemPrompt(std::string_view sessionId) const {
    if (!agentConfig) {
        return "";
    }
    std::string combined;
    appendPromptSegment(combined, agentConfig->prompt.systemPrompt);
    for (const auto& section : agentConfig->prompt.orderedAppendSections()) {
        appendPromptSegment(combined, std::string{section.text});
    }
    // 稳定附加段与动态段都保留在末尾 (完整提示词仅供 UI 查看): 请求加载时稳定
    // 附加段随 system 消息下发, 动态段作为请求末尾的独立消息附加 (见 modelcall)
    for (const auto& [source, text] : buildStableContextSections(sessionId)) {
        (void)source;
        appendPromptSegment(combined, text);
    }
    for (const auto& [source, text] : buildDynamicContextSections(sessionId)) {
        (void)source;
        appendPromptSegment(combined, text);
    }
    return renderPromptVars(std::move(combined), sessionId);
}

} // namespace agent
} // namespace agentxx
