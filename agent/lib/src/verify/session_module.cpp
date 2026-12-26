#include "agentxx/verify/session_module.h"

#include <algorithm>

namespace agentxx::verify {

bool SessionModule::cutSafe(uint64_t cut) const noexcept {
    // 没有未配对的调用，或者 cut 不晚于它的位置
    return !rec_.hasOpenPair || cut <= rec_.openPairAt;
}

Code SessionModule::open(uint64_t epoch, uint64_t lastSeq, uint64_t committedSeq) noexcept {
    if (epoch < rec_.writerEpoch || lastSeq < committedSeq || committedSeq < rec_.committedSeq) {
        return Code::WrongEpoch;
    }
    rec_.writerEpoch  = epoch;
    rec_.lastSeq      = lastSeq;
    rec_.committedSeq = committedSeq;
    return Code::Ok;
}

Code SessionModule::prepare_append(uint32_t count) noexcept {
    if (rec_.pending) {
        return Code::WrongPhase;
    }
    if (count == 0) {
        return Code::WrongPhase;
    }
    rec_.pending      = true;
    rec_.pendingCount = count;
    rec_.lastSeq      = std::max(rec_.lastSeq, rec_.committedSeq + count);
    return Code::Ok;
}

Code SessionModule::commit(uint32_t count) noexcept {
    if (!rec_.pending) {
        return Code::StaleToken;
    }
    if (rec_.pendingCount != count) {
        return Code::StaleToken;
    }
    if (count == 0) {
        return Code::StaleToken;
    }
    rec_.pending      = false;
    rec_.pendingCount = 0;
    rec_.committedSeq += count;
    return Code::Ok;
}

Code SessionModule::release() noexcept {
    if (!rec_.pending) {
        return Code::Stale;
    }
    rec_.pending      = false;
    rec_.pendingCount = 0;
    return Code::Ok;
}

void SessionModule::cancel() noexcept {
    rec_.writerEpoch += 1;
    rec_.turnActive  = false;
    rec_.stepOpen    = false;
    rec_.callsDeclared = 0;
    rec_.callsSettled  = 0;
    rec_.streamOpen    = false;
    rec_.interruptOpen = false;
}

Code SessionModule::begin_turn(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (rec_.turnActive) {
        return Code::WrongPhase;
    }
    rec_.turnActive    = true;
    rec_.turnEpoch     = epoch;
    rec_.turnStep      = 0;
    rec_.stepOpen      = false;
    rec_.callsDeclared = 0;
    rec_.callsSettled  = 0;
    rec_.hasOpenPair   = false;
    return Code::Ok;
}

Code SessionModule::start_step(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (!rec_.turnActive || rec_.stepOpen) {
        return Code::WrongPhase;
    }
    rec_.turnStep += 1;
    rec_.stepOpen      = true;
    rec_.callsDeclared = 0;
    rec_.callsSettled  = 0;
    rec_.hasOpenPair   = false;
    return Code::Ok;
}

Code SessionModule::end_step(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (!rec_.turnActive || !rec_.stepOpen) {
        return Code::WrongPhase;
    }
    if (rec_.callsDeclared != rec_.callsSettled) {
        return Code::MissingCalls;
    }
    rec_.stepOpen    = false;
    rec_.hasOpenPair = false;
    return Code::Ok;
}

Code SessionModule::end_turn(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (!rec_.turnActive || rec_.stepOpen) {
        return Code::WrongPhase;
    }
    rec_.turnActive = false;
    return Code::Ok;
}

Code SessionModule::declare_tool(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (!rec_.turnActive || !rec_.stepOpen) {
        return Code::WrongPhase;
    }
    rec_.callsDeclared += 1;
    // 记下未配对调用的位置（用当前日志序号）
    rec_.hasOpenPair = true;
    rec_.openPairAt  = rec_.lastSeq;
    return Code::Ok;
}

Code SessionModule::settle_tool(uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (!rec_.turnActive || !rec_.stepOpen) {
        return Code::WrongPhase;
    }
    if (!(rec_.callsSettled < rec_.callsDeclared)) {
        return Code::WrongPhase;
    }
    rec_.callsSettled += 1;
    // 本步的调用全部结算之后清除未配对标记
    rec_.hasOpenPair = rec_.callsSettled < rec_.callsDeclared;
    return Code::Ok;
}

Code SessionModule::compaction_begin(uint64_t cut, uint64_t spanEnd) noexcept {
    if (rec_.compacting) {
        return Code::WrongPhase;
    }
    rec_.compacting  = true;
    rec_.compactCut  = cut;
    rec_.compactSpan = spanEnd;
    return Code::Ok;
}

Code SessionModule::compaction_commit(uint64_t cut, uint64_t spanEnd,
                                      uint64_t newUsage) noexcept {
    if (!rec_.compacting || rec_.compactCut != cut || rec_.compactSpan != spanEnd) {
        return Code::Stale;
    }
    if (!cutSafe(cut)) {
        return Code::PairingBroken;
    }
    rec_.compacting = false;
    rec_.usage      = newUsage;
    return Code::Ok;
}

Code SessionModule::compaction_abort() noexcept {
    if (!rec_.compacting) {
        return Code::Stale;
    }
    rec_.compacting = false;
    return Code::Ok;
}

Code SessionModule::stream_begin() noexcept {
    if (rec_.streamOpen) {
        return Code::Duplicate;
    }
    rec_.streamOpen   = true;
    rec_.streamChunks = 0;
    return Code::Ok;
}

Code SessionModule::stream_chunk() noexcept {
    if (!rec_.streamOpen) {
        return Code::WrongPhase;
    }
    rec_.streamChunks += 1;
    return Code::Ok;
}

Code SessionModule::stream_finalize() noexcept {
    if (!rec_.streamOpen) {
        return Code::Stale;
    }
    if (rec_.pending) {
        return Code::WrongPhase;
    }
    rec_.streamOpen   = false;
    rec_.pending      = true;
    rec_.pendingCount = 1;
    rec_.lastSeq      = std::max(rec_.lastSeq, rec_.committedSeq + 1);
    return Code::Ok;
}

Code SessionModule::stream_abort() noexcept {
    if (!rec_.streamOpen) {
        return Code::Stale;
    }
    rec_.streamOpen = false;
    return Code::Ok;
}

Code SessionModule::enqueue_input(uint32_t count) noexcept {
    if (count == 0) {
        return Code::WrongPhase;
    }
    rec_.inboxQueued += count;
    return Code::Ok;
}

Code SessionModule::claim_input() noexcept {
    if (rec_.claimOpen) {
        return Code::WrongPhase;
    }
    if (rec_.inboxQueued == 0) {
        return Code::NoSuchItem;
    }
    rec_.claimOpen     = true;
    rec_.claimGen      += 1;
    rec_.inboxClaimed  += rec_.inboxQueued;
    rec_.inboxQueued    = 0;
    return Code::Ok;
}

Code SessionModule::commit_claim() noexcept {
    if (!rec_.claimOpen) {
        return Code::Stale;
    }
    rec_.claimOpen = false;
    rec_.inboxPromoted += rec_.inboxClaimed;
    rec_.inboxClaimed  = 0;
    return Code::Ok;
}

Code SessionModule::drop_claim() noexcept {
    if (!rec_.claimOpen) {
        return Code::Stale;
    }
    rec_.claimOpen    = false;
    rec_.inboxClaimed = 0;
    return Code::Ok;
}

Code SessionModule::open_interrupt(uint64_t requestId, uint64_t epoch) noexcept {
    if (epoch != rec_.writerEpoch) {
        return Code::WrongEpoch;
    }
    if (rec_.interruptOpen) {
        return Code::WrongPhase;
    }
    rec_.interruptOpen  = true;
    rec_.interruptId    = requestId;
    rec_.interruptEpoch = epoch;
    return Code::Ok;
}

Code SessionModule::resolve_interrupt(uint64_t requestId, uint64_t epoch) noexcept {
    if (!rec_.interruptOpen) {
        return Code::Stale;
    }
    if (requestId != rec_.interruptId || epoch != rec_.writerEpoch
        || epoch != rec_.interruptEpoch) {
        return Code::Stale;
    }
    rec_.interruptOpen = false;
    return Code::Ok;
}

} // namespace agentxx::verify
