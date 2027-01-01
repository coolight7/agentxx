#include "agentxx/agent/io/input_ledger.h"

#include "agentxx/agent/session_store.h"
#include "agentxx/agent/session_store_hooks.h"
#include "agentxx/util/exception.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include <algorithm>
#include <chrono>

namespace agentxx {
namespace agent {

InputLedger::InputLedger(std::string sessionId) : sessionId_(std::move(sessionId)) {}

void InputLedger::persistAdmitted(
    const std::shared_ptr<SessionStore>& store,
    const std::shared_ptr<Session>&      session,
    const MessageQueueItem&              item,
    uint64_t                             requestId,
    int64_t                              admittedSeq
) {
    if (!item.id.empty()) {
        locallyAdmitted_.insert(item.id);
    }
    if (!store || item.id.empty()) {
        XX_LOGD("[session] inbox disabled for input {} (persistence off or invalid id)", item.id);
        return;
    }
    SessionStore::SessionInputRecord record;
    record.id       = item.id;
    record.delivery = item.delivery;
    record.status   = std::string{SessionStore::SessionInputStatus::Admitted};
    record.createdMs
        = item.createdAtMs > 0
              ? item.createdAtMs
              : static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch()
              )
                                         .count());
    utilxx_base::Json payload{
        {"text",     item.text    },
        {"model",    item.model   },
        {"delivery", item.delivery},
    };
    if (requestId != 0) {
        payload["requestId"] = requestId;
    }
    if (!item.attachments.empty()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& att : item.attachments) {
            auto meta = att;
            meta.dataUrl.clear();
            arr.push_back(meta.toJson());
        }
        payload["attachments"] = std::move(arr);
    }
    record.payload     = utilxx_base::Json(payload).dump();
    record.admittedSeq = admittedSeq;
    writeSessionJournalEvent(session, [&]() {
        return store->addSessionInput(sessionId_, record);
    });
    XX_LOGD(
        "[session] inbox admitted input {} (session={}, delivery={})",
        record.id,
        sessionId_,
        record.delivery
    );
}

void InputLedger::persistStatus(
    const std::shared_ptr<SessionStore>& store,
    const std::shared_ptr<Session>&      session,
    std::string_view                     id,
    std::string_view                     status,
    uint64_t                             promotedSeq
) {
    if (!store || id.empty()) {
        return;
    }
    if (status == SessionStore::SessionInputStatus::Promoted) {
        writeSessionJournalEvent(session, [&]() {
            return store->markSessionInputPromoted(sessionId_, id, promotedSeq);
        });
    } else {
        writeSessionJournalEvent(session, [&]() {
            return store->setSessionInputStatus(sessionId_, id, status);
        });
    }
}

std::vector<MessageQueueItem> InputLedger::loadPending(
    const std::shared_ptr<SessionStore>& store,
    const std::shared_ptr<Session>&      session,
    const std::vector<std::string>&      queuedIds
) {
    std::vector<MessageQueueItem> out;
    if (!store) {
        return out;
    }
    auto rows = store->listSessionInputs(sessionId_, SessionStore::SessionInputStatus::Admitted);
    if (rows.empty()) {
        return out;
    }
    for (auto& row : rows) {
        if (locallyAdmitted_.count(row.id) != 0) {
            continue;
        }
        if (std::find(queuedIds.begin(), queuedIds.end(), row.id) != queuedIds.end()) {
            continue;
        }
        MessageQueueItem item;
        item.id          = row.id;
        item.delivery    = row.delivery.empty() ? std::string{InputDelivery::NextTurn} : row.delivery;
        item.recovered   = true;
        item.createdAtMs = row.createdMs;
        agentxx::util::catchError<bool>(
            [&]() -> bool {
                auto payload = utilxx_base::Json::parse(row.payload);
                item.text    = payload.value("text", std::string{});
                item.model   = payload.value("model", std::string{});
                if (payload.contains("attachments") && payload["attachments"].is_array()) {
                    for (const auto& att : payload["attachments"]) {
                        item.attachments.push_back(MediaAttachment::fromJson(att));
                    }
                }
                return true;
            },
            [&](std::string errmsg) -> bool {
                XX_LOGW(
                    "[session] recovered input {} payload unreadable ({}): {}",
                    row.id,
                    sessionId_,
                    errmsg
                );
                return false;
            }
        );
        if (item.text.empty() && item.attachments.empty()) {
            writeSessionJournalEvent(session, [&]() {
                return store->setSessionInputStatus(
                    sessionId_,
                    row.id,
                    SessionStore::SessionInputStatus::Dropped
                );
            });
            continue;
        }
        out.push_back(std::move(item));
    }
    locallyAdmitted_.clear();
    return out;
}

} // namespace agent
} // namespace agentxx
