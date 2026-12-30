#include "agentxx/agent/session_store_hooks.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/io/agent_io.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/verify/runtime.h"
#include "utilxx_base/log.h"
#include <fmt/format.h>

namespace agentxx {
namespace agent {

namespace {

/// 受检会话模块与一次日志写入核对（中等）: 写入结束后不能还留着没提交的准备
void verifySessionJournalIdle(const verify::SessionModule& model, std::string_view when) {
    if constexpr (verify::kRuntimeChecks) {
        const auto& rec = model.record();
        if (rec.pending || rec.pendingCount != 0) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "session model record",
                fmt::format("journal at {}", when),
                fmt::format("pending={} pendingCount={}", rec.pending, rec.pendingCount)
            );
        }
    }
}

/// 持久化写入失败时提示一次
///
/// - 仅在"同一失败原因尚未提示过"时向展示历史追加一条 `Role::Tip` 行并下发
///   `InsertMessage` 增量, 避免每次写失败都刷屏
/// - 该函数由持久化回调内部调用, 追加行会再次触发持久化回调:
///   - 先记下 `lastPersistWarning`, 同一失败原因不会再次追加
///   - ViewHistory 的刷出过程对重入做了处理 (先把待写队列取走再遍历), 回调里
///     新入队的行会在本轮之后接着刷
/// - io 线程调用 (与 Session 写入同一线程)
void reportPersistFailure(
    const std::shared_ptr<Session>&      session,
    const std::shared_ptr<SessionStore>& store,
    std::string_view                     sessionId
) {
    if (!session || !store) {
        return;
    }
    const auto err = store->lastWriteError(sessionId);
    if (err.empty() || err == session->lastPersistWarning()) {
        return;
    }
    session->setLastPersistWarning(err);
    XX_LOGW("Session: persistence degraded ({}): {}", session->lastPersistWarning(), err);
    if (!session->io) {
        return;
    }
    auto vm = ViewMessage::makeText(
        ViewMessage::Role::Tip,
        fmt::format("Persistence degraded: {} (changes may not be saved)", err)
    );
    vm.tip->tipLevel = ViewMessage::TipLevel::Warning;
    vm.collapsed     = true;
    vm.id            = session->appendViewMessage(vm);
    // 写库已失败: 这条提示行本身不会（在这一次）写进日志，不能等“提交后再发”，
    // 这里直接发给对端
    auto delta = WireDelta{
        .message = std::make_shared<ViewMessage>(std::move(vm)),
        .type    = WireDelta::Type::InsertMessage,
    };
    delta.seq = session->nextDeltaSeq();
    session->io->sendToPeer(std::move(delta));
}

} // namespace

bool writeSessionJournalEvent(
    const std::shared_ptr<Session>& session,
    const std::function<bool()>&    write
) {
    if (!session) {
        return write();
    }
    if constexpr (!verify::kRuntimeChecks) {
        // 编译开关关闭: 只写库, 不核对模型
        return write();
    } else {
        auto&      model    = session->sessionModule();
        bool       prepared = false;
        const auto rec      = model.record();
        if (rec.pending && rec.pendingCount == 1) {
            // 流式定稿已经占好一条: 这一次写入就是它
        } else if (const auto code = model.prepare_append(1); code != verify::Code::Ok) {
            verify::check(
                verify::CheckLevel::Low,
                "session model prepare_append",
                "session",
                code
            );
        } else {
            prepared = true;
        }
        const bool ok = write();
        if (ok) {
            if (const auto code = model.commit(1); code != verify::Code::Ok) {
                verify::check(verify::CheckLevel::Low, "session model commit", "session", code);
            } else {
                verifySessionJournalIdle(model, "commit");
            }
        } else if (prepared) {
            (void)model.release();
            verifySessionJournalIdle(model, "release");
        }
        return ok;
    }
}

void syncSessionWriterEpoch(
    const std::shared_ptr<SessionStore>& store,
    std::string_view                     sessionId,
    const Session&                       session
) {
    if (!store || sessionId.empty()) {
        return;
    }
    if constexpr (verify::kRuntimeChecks) {
        store->noteWriterEpoch(sessionId, session.sessionModule().record().writerEpoch);
    }
}

void normalizeToolViewArgsIn(
    const std::function<std::string(std::string_view, std::string_view)>& normalizer,
    std::vector<ViewMessage>&                                            rows
) {
    if (!normalizer) {
        return;
    }
    for (auto& row : rows) {
        if (row.role != ViewMessage::Role::Tool || !row.tool || row.text.empty()) {
            continue;
        }
        auto fixed = normalizer(std::string_view{row.tool->toolName}, std::string_view{row.text});
        if (fixed != row.text) {
            row.text = std::move(fixed);
        }
    }
}

SessionStoreHooks makeSessionStoreHooks(
    const std::shared_ptr<SessionStore>& store,
    std::string                          sessionId,
    const std::shared_ptr<Session>&      session,
    std::function<std::string(std::string_view, std::string_view)> toolArgsNormalizer
) {
    std::weak_ptr<Session> weakSession = session;
    return SessionStoreHooks{
        .onAppendViewMessage =
            [store, sessionId, weakSession](
                const ViewMessage& msg,
                uint64_t           counter,
                uint64_t           seq
            ) -> bool {
                const auto sessionPtr = weakSession.lock();
                const bool ok         = writeSessionJournalEvent(sessionPtr, [&]() {
                    return store->appendViewMessage(sessionId, msg, counter, seq);
                });
                // 自动标题 (首条用户消息预览) 上一步已随消息写入会话库: 同步到会话统计,
                // 使界面 (信息侧边栏) 无需等下次从库里取就能显示标题
                // (已有标题时不覆盖: 改名优先, 且缓存已非空)
                // 事件投递的输入同样算作输入消息, 否则事件开头的会话永远没有标题
                if ((msg.role == ViewMessage::Role::User
                     || msg.role == ViewMessage::Role::Event)
                    && !msg.text.empty()) {
                    if (sessionPtr && sessionPtr->title().empty()) {
                        auto title = sessionTitlePreview(msg.text);
                        if (!title.empty()) {
                            sessionPtr->setTitle(std::move(title));
                        }
                    }
                }
                reportPersistFailure(sessionPtr, store, sessionId);
                return ok;
            },
        .onUpdateViewMessage =
            [store, sessionId, weakSession](const ViewMessage& msg) -> bool {
                const auto sessionPtr = weakSession.lock();
                const bool ok         = writeSessionJournalEvent(sessionPtr, [&]() {
                    return store->updateViewMessage(sessionId, msg);
                });
                reportPersistFailure(sessionPtr, store, sessionId);
                return ok;
            },
        .onLoadViewPage =
            [store, sessionId, toolArgsNormalizer = std::move(toolArgsNormalizer)](
                uint64_t start,
                uint32_t count
            ) {
                auto page = store->loadViewMessagesPage(sessionId, start, count);
                // 分页读出的工具行与恢复尾窗同一处理: 更早的历史也按当前工具 schema
                // 修正参数类型 (库内旧行是模型原文)
                normalizeToolViewArgsIn(toolArgsNormalizer, page);
                return page;
            },
        .onSaveLlmMessages =
            [store, sessionId, weakSession](std::string_view msgsText) {
                writeSessionJournalEvent(weakSession.lock(), [&]() {
                    return store->saveLlmMessages(sessionId, msgsText);
                });
                reportPersistFailure(weakSession.lock(), store, sessionId);
            },
        .onRewriteViewMessages =
            [store, sessionId, weakSession](
                const std::vector<ViewMessage>& msgs,
                uint64_t                        msgIdCounter,
                uint64_t                        viewSeqCounter
            ) {
                writeSessionJournalEvent(weakSession.lock(), [&]() {
                    return store->rewriteViewMessages(
                        sessionId,
                        msgs,
                        msgIdCounter,
                        viewSeqCounter
                    );
                });
                reportPersistFailure(weakSession.lock(), store, sessionId);
            },
        .onSaveMetaText =
            [store, sessionId](std::string_view key, std::string_view value) -> bool {
                return store->setMetaText(sessionId, key, value);
            },
        .onLoadMetaText =
            [store, sessionId](std::string_view key) -> std::string {
                return store->metaText(sessionId, key);
            },
    };
}

} // namespace agent
} // namespace agentxx
