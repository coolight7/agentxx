#include "agentxx/event/hub.h"

#include "agentxx/base/input_types.h"
#include "agentxx/event/event_bus.h"
#include "agentxx/event/events.h"
#include "agentxx/event/naming.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/observability.h"
#include "agentxx/verify/runtime.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/redirect_error.hpp"
#include "asio/steady_timer.hpp"
#include "asio/use_awaitable.hpp"
#include "fmt/format.h"
#include "neograph/graph/cancel.h"
#include "utilxx_base/asio_error.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <string>
#include <utility>
#include <vector>

namespace agentxx {
namespace events {

namespace {

/// 系统时间毫秒 (创建/更新时间的展示用)
int64_t systemNowMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()
    )
                                    .count());
}

/// 值是否满足等待的值过滤 (顶层字段相等匹配; 空过滤 = 都满足)
bool waitMatchesSpec(const EventWaitSpec& spec, const Json& value) {
    if (spec.match.empty()) {
        return true;
    }
    if (!value.is_object()) {
        return false;
    }
    for (const auto& [key, expected] : spec.match.items()) {
        if (!value.contains(key) || value[key] != expected) {
            return false;
        }
    }
    return true;
}

/// 值的字节数 (紧凑 JSON 文本长度; 未构造文本时按 0)
size_t valueBytesOf(const Json& value) {
    if (value.is_null()) {
        return 0;
    }
    return value.dump().size();
}

/// 终态等待在表里保留多久 (供事后查询)
constexpr int64_t kTerminalWaitLingerMs = 60 * 1000;
/// 超时/回收检查周期
constexpr int64_t kSweepPeriodMs = 500;

/// `await` 轮询周期: 值到达没有回调唤醒时的兜底检查 (同时检查取消令牌)
constexpr int64_t kAwaitPollMs = 25;

/// 受检事件模块 (verify::EventModule) 里的状态名 (核对报告的说明文字用)
const char* verifyEventStateName(verify::EventState state) {
    switch (state) {
        case verify::EventState::Open:
            return "open";
        case verify::EventState::Ended:
            return "ended";
        case verify::EventState::Removed:
            return "removed";
    }
    return "?";
}

/// 受检事件模块 (verify::EventModule) 里的等待状态名 (核对报告的说明文字用)
const char* verifyWaitStateName(verify::WaitState state) {
    switch (state) {
        case verify::WaitState::None:
            return "none";
        case verify::WaitState::Pending:
            return "pending";
        case verify::WaitState::Fulfilled:
            return "fulfilled";
        case verify::WaitState::Expired:
            return "expired";
        case verify::WaitState::Canceled:
            return "canceled";
    }
    return "?";
}

/// 受检事件模块里归属编号的起点 (0..2 留给发布者角色, 不和归属编号冲突)
constexpr uint32_t kVerifyOwnerBase = 32;

/// 发布者角色在受检事件模块里的编号 (与 PublishMask 的位一致: Model=0, Plugin=1, Builtin=2)
uint32_t verifyRoleId(PublishRole role) {
    switch (role) {
        case PublishRole::Model:
            return 0;
        case PublishRole::Plugin:
            return 1;
        case PublishRole::Builtin:
            return 2;
    }
    return 2;
}

/// 受检事件模块的容量: 跟随事件表的预算 (至少默认容量, 不超过模块上限)
uint32_t eventModelCapacity(const EventHub::Config& cfg) {
    const auto want = static_cast<uint64_t>(cfg.maxEvents == 0 ? 1 : cfg.maxEvents);
    const auto size = std::max<uint64_t>(want, verify::EventModule::kDefaultCapacity);
    return static_cast<uint32_t>(std::min<uint64_t>(size, verify::EventModule::kMaxCapacity));
}

/// 定时源事件名前缀 (`agentxx.agent.event.timer.`)
constexpr std::string_view kTimerEventPrefix = "agentxx.agent.event.timer.";

/// 定时源事件名: `agentxx.agent.event.timer.<名字>`
/// - 两种写法都接受: 完整事件名, 或只是 `<名字>` (以及旧习惯的 `timer.<名字>`)
std::string timerEventName(std::string_view name) {
    if (name.starts_with(naming::kAgentEventPrefix)) {
        return std::string{name};
    }
    constexpr std::string_view kTimerSegment{"timer."};
    auto                       shortName = name;
    if (shortName.starts_with(kTimerSegment)) {
        shortName = shortName.substr(kTimerSegment.size());
    }
    return std::string{kTimerEventPrefix} + std::string{shortName};
}

/// 定时源短名 (`agentxx.agent.event.timer.` 之后的那个名字)
std::string timerShortName(std::string_view eventName) {
    if (eventName.starts_with(kTimerEventPrefix)) {
        return std::string{eventName.substr(kTimerEventPrefix.size())};
    }
    return std::string{eventName};
}

/// 是否是后台任务结果事件 (`agentxx.agent.async.*`)
/// - 这类值由框架自己产出 (工具输出 / 子代理回答), 投递时按"已完成的事"处理:
///   会话空闲时即使停在暂停态 (上一轮失败/取消留下的) 也要把它放进上下文
bool isAsyncResultEvent(std::string_view eventName) {
    return eventName.starts_with(naming::kAgentAsyncPrefix);
}

/// 后台任务结果正文的投递由 `AsyncWorkManager` 直接交给会话 (见 `finishEntry`),
/// 事件中心这里只把它们当普通事件广播 / 普通等待处理。

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 生命周期
// ---------------------------------------------------------------------------

EventHub::Config EventHub::defaultConfig() {
    return Config{};
}

EventHub::EventHub(asio::any_io_executor ex, Config cfg) :
    executor_(std::move(ex)),
    hubThreadId_(std::this_thread::get_id()),
    cfg_(std::move(cfg)),
    eventModule_(eventModelCapacity(cfg_)) {}

bool EventHub::isHubThread() const noexcept {
    return std::this_thread::get_id() == hubThreadId_;
}

EventHub::~EventHub() {
    // 定时器句柄随成员释放; 已在等待的 async_wait 处理器只持有 weak_ptr, 不会回调本对象
    for (auto& [_, src] : timers_) {
        if (src.timer) {
            src.timer->cancel();
        }
    }
    if (sweepTimer_) {
        sweepTimer_->cancel();
    }
}

void EventHub::attachBus(const std::shared_ptr<agentxx::events::EventBus>& bus) {
    if (!bus) {
        return;
    }
    // 总线只用于事件中心自己发强类型主题 (`Topic::HubValue` / `HubEnded`);
    // 插件发来的值现在走广播, 由 [publishPluginValue] 转入
    bus_ = bus;
}

void EventHub::attachBroadcasts(
    const std::shared_ptr<pluginxx::BroadcastRegistry>& broadcasts
) {
    broadcasts_ = broadcasts;
}

bool EventHub::publishPluginValue(
    std::string_view name,
    std::string_view valueJson,
    std::string_view owner
) {
    if (closed_ || name.empty()) {
        return false;
    }
    // 没人等、也没声明过的主题不当成值事件: 插件之间的普通消息
    // (面板刷新/数据通道) 不应在事件表里各占一条记录
    if (!wants(name)) {
        return false;
    }
    Json       value     = Json(std::string{valueJson});
    const bool looksJson = !valueJson.empty()
                           && (valueJson.front() == '{' || valueJson.front() == '['
                               || valueJson.front() == '"');
    if (looksJson) {
        auto parsed = agentxx::util::catchError<std::optional<Json>>(
            [&]() -> std::optional<Json> {
                return Json::parse(valueJson);
            },
            [&](std::string errmsg) -> std::optional<Json> {
                XX_LOGD("[event_hub] broadcast payload for `{}` is not JSON: {}", name, errmsg);
                return std::nullopt;
            }
        );
        if (parsed.has_value()) {
            value = std::move(*parsed);
        }
    }
    std::string err;
    // 广播没有发送者身份: 插件族的主题按名字推断归属 (`plugin.<名>.x` → `plugin:<名>`)
    if (!publishValue(name, std::move(value), ownerOfName(name, owner), &err)) {
        XX_LOGW("[event_hub] publish from broadcast `{}` rejected: {}", name, err);
        return false;
    }
    return true;
}

void EventHub::detachBus() {
    bus_.reset();
}

void EventHub::closeAll(std::string_view reason) {
    if (closed_) {
        return;
    }
    closed_ = true;
    cancelAllWaits(reason.empty() ? "closed" : reason);
    cancelAllTimers();
    if (sweepTimer_) {
        sweepTimer_->cancel();
    }
    detachBus();
}

void EventHub::cancelAllWaits(std::string_view reason) {
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state == WaitState::Armed) {
            finishWait(entry, WaitState::Canceled, reason, true);
        }
    }
}

// ---------------------------------------------------------------------------
// 记录表
// ---------------------------------------------------------------------------

EventHub::RecordEntry* EventHub::findRecord(std::string_view name) {
    auto it = records_.find(name);
    return it == records_.end() ? nullptr : &it->second;
}

const EventHub::RecordEntry* EventHub::findRecord(std::string_view name) const {
    auto it = records_.find(name);
    return it == records_.end() ? nullptr : &it->second;
}

EventHub::RecordEntry*
    EventHub::ensureRecord(std::string_view name, std::string_view owner, std::string_view groupKey) {
    if (auto* found = findRecord(name)) {
        return found;
    }
    if (records_.size() >= cfg_.maxEvents) {
        // 先按结束时间淘汰最旧的已结束记录, 腾不出位置就明确拒绝 (由调用方给出错误文本)
        // - 记录不再按时间回收: 活到进程结束或被这里的预算淘汰
        while (records_.size() >= cfg_.maxEvents) {
            auto oldest = records_.end();
            for (auto it = records_.begin(); it != records_.end(); ++it) {
                if (it->second.rec.state == EventState::Open) {
                    continue;
                }
                if (oldest == records_.end()
                    || it->second.rec.endedAtMs < oldest->second.rec.endedAtMs) {
                    oldest = it;
                }
            }
            if (oldest == records_.end()) {
                break;
            }
            ++stats_.eventsEvicted;
            releaseRetained(retainedBytesOf(oldest->second.rec));
            if constexpr (verify::kRuntimeChecks) {
                verifyForgetRecord(oldest->second, oldest->second.verifyOwner);
            }
            records_.erase(oldest);
        }
        if (records_.size() >= cfg_.maxEvents) {
            return nullptr;
        }
    }
    RecordEntry entry;
    entry.rec.name          = std::string{name};
    entry.rec.kind          = EventKind::Stream;
    entry.rec.state         = EventState::Open;
    entry.rec.owner         = std::string{owner};
    entry.rec.groupKey = std::string{groupKey};
    entry.rec.createdAtMs   = systemNowMs();
    entry.rec.updatedAtMs   = entry.rec.createdAtMs;
    auto& stored            = records_[std::string{name}];
    stored                  = std::move(entry);
    stored.verifyKey        = ++verifyKeySeq_;
    return &stored;
}

std::string EventHub::ownerOfName(std::string_view name, std::string_view owner) {
    if (!owner.empty()) {
        return std::string{owner};
    }
    // 插件族按主题归因: 这样插件禁用/卸载时它的记录能整批回收
    if (const auto plugin = naming::pluginNameOfTopic(name); !plugin.empty()) {
        return "plugin:" + std::string{plugin};
    }
    return std::string{};
}

PublishRole publishRoleOf(std::string_view publisherOwner) {
    // 插件的归属记作 `plugin:<插件名>` (事件中心里所有插件记录都用这个前缀)
    if (publisherOwner.starts_with("plugin:") || publisherOwner.starts_with(naming::kPluginRoot)) {
        return PublishRole::Plugin;
    }
    if (publisherOwner == "tool") {
        return PublishRole::Model;
    }
    return PublishRole::Builtin;
}

std::string_view publishRoleName(PublishRole role) {
    switch (role) {
        case PublishRole::Model:
            return "model";
        case PublishRole::Plugin:
            return "plugin";
        case PublishRole::Builtin:
            return "builtin";
    }
    return "unknown";
}

namespace {

/// 框架自己的事件段 (`agentxx.agent.event.*` / `agentxx.agent.async.*`)
/// - 段内的记录由多个内置源共同使用 (轮次 / 工具结束 / 定时器 / 后台任务),
///   不能因为某一条记录先被别人建了就拦住内置源
bool isFrameworkEventName(std::string_view name) {
    return name.starts_with(naming::kAgentEventPrefix)
           || name.starts_with(naming::kAgentAsyncPrefix);
}

/// 掩码里是否开了某一类发布者
bool hasPublishBit(PublishMask mask, PublishRole role) {
    const auto bit = role == PublishRole::Model    ? PublishMask::Model
                     : role == PublishRole::Plugin ? PublishMask::Plugin
                                                   : PublishMask::Builtin;
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(bit)) != 0;
}

} // namespace

std::string publishMaskText(PublishMask mask) {
    const auto bits = static_cast<uint32_t>(mask);
    if (bits == 0) {
        return "owner";
    }
    if (bits == static_cast<uint32_t>(PublishMask::Any)) {
        return "any";
    }
    std::string out = "owner";
    for (const auto role : {PublishRole::Model, PublishRole::Plugin, PublishRole::Builtin}) {
        if (hasPublishBit(mask, role)) {
            out += "+";
            out += publishRoleName(role);
        }
    }
    return out;
}

bool mayPublish(const EventRecord& rec, std::string_view publisherOwner) {
    if (publisherOwner == rec.owner) {
        return true;
    }
    const auto role = publishRoleOf(publisherOwner);
    // 内置源在框架自己的事件段里总是可以发布 (同一段被轮次/工具/定时器/后台任务
    // 共同使用, 也不应因为记录先被别的代码建了就拦下来)
    if (role == PublishRole::Builtin && isFrameworkEventName(rec.name)) {
        return true;
    }
    return hasPublishBit(rec.publishMask, role);
}

bool mayCreateByPublish(std::string_view name, std::string_view publisherOwner) {
    switch (publishRoleOf(publisherOwner)) {
        case PublishRole::Model:
            // 模型只能在自建事件段里建, 且不能占内建保留子段
            return name.starts_with(naming::kAgentEventPrefix)
                   && !naming::isReservedEventSegment(name);
        case PublishRole::Plugin:
            return naming::isPluginTopic(name);
        case PublishRole::Builtin:
            return name.starts_with(naming::kAgentEventPrefix)
                   || name.starts_with(naming::kAgentAsyncPrefix);
    }
    return false;
}

// ---------------------------------------------------------------------------
// 受检事件模块 (verify::EventModule, 对应 Lean 模型 M4Event)
// ---------------------------------------------------------------------------

uint32_t EventHub::verifyOwnerId(std::string_view owner) {
    auto it = verifyOwnerIds_.find(owner);
    if (it != verifyOwnerIds_.end()) {
        return it->second;
    }
    const auto id = static_cast<uint32_t>(kVerifyOwnerBase + verifyOwnerIds_.size());
    verifyOwnerIds_.emplace(std::string{owner}, id);
    return id;
}

uint32_t EventHub::verifyWhoFor(std::string_view publisher, const RecordEntry& rec) const {
    if (publisher == rec.rec.owner) {
        return rec.verifyOwner; // 记录自己的归属 (登记时分配的编号, 不随后续变更)
    }
    return verifyRoleId(publishRoleOf(publisher));
}

void EventHub::verifyDefineRecord(RecordEntry& entry) {
    if constexpr (verify::kRuntimeChecks) {
        const uint32_t ownerId = verifyOwnerId(entry.rec.owner);
        // 发布者掩码的 3 个位正好对应角色编号 0..2
        uint32_t mask = static_cast<uint32_t>(entry.rec.publishMask) & 0x7u;
        // 框架自己的事件段对内置源总是放行 (与 mayPublish 一致)
        if (isFrameworkEventName(entry.rec.name)) {
            mask |= static_cast<uint32_t>(PublishMask::Builtin);
        }
        if (entry.verifyDefined) {
            if (ownerId == entry.verifyOwner && mask == entry.verifyMask) {
                return; // 重复登记但归属与名单都没变: 模块里已经是这条记录
            }
            // 产品重复登记时可以改归属、放宽发布名单 (只升不降), 模型的 define 不能改
            // 已有记录: 按「移除 → 丢弃 → 重新登记」重新对齐一次, 结束状态与跟踪中的
            // 等待按产品当前状态补回
            (void)eventModule_.remove(entry.verifyKey, entry.verifyOwner);
            (void)eventModule_.forget(entry.verifyKey);
            entry.verifyOwner = ownerId;
            entry.verifyMask  = mask;
            verify::check(
                verify::CheckLevel::Low,
                "event model define",
                entry.rec.name,
                eventModule_.define(entry.verifyKey, entry.verifyOwner, mask)
            );
            if (entry.rec.state != EventState::Open) {
                verify::check(
                    verify::CheckLevel::Low,
                    "event model end",
                    entry.rec.name,
                    eventModule_.end(entry.verifyKey, entry.verifyOwner)
                );
            }
            if (!entry.verifyWaitId.empty()) {
                verify::check(
                    verify::CheckLevel::Low,
                    "event model watch",
                    entry.rec.name,
                    eventModule_.watch(entry.verifyKey)
                );
            }
            verifyReconcileRecord(entry, "define");
            return;
        }
        entry.verifyDefined = true; // 只登记一次 (表满时也不再重试)
        entry.verifyOwner   = ownerId;
        entry.verifyMask    = mask;
        verify::check(
            verify::CheckLevel::Low,
            "event model define",
            entry.rec.name,
            eventModule_.define(entry.verifyKey, entry.verifyOwner, mask)
        );
        verifyReconcileRecord(entry, "define");
    }
}

void EventHub::verifyForgetRecord(RecordEntry& entry, uint32_t who) {
    if constexpr (verify::kRuntimeChecks) {
        verify::check(
            verify::CheckLevel::Low,
            "event model remove",
            entry.rec.name,
            eventModule_.remove(entry.verifyKey, who)
        );
        (void)eventModule_.forget(entry.verifyKey);
    }
}

void EventHub::verifyWaitClosed(WaitEntry& entry, WaitState state) {
    if constexpr (verify::kRuntimeChecks) {
        auto* rec = findRecord(entry.wait.spec.event);
        if (nullptr == rec || rec->verifyWaitId != entry.wait.waitId) {
            return; // 没跟踪这条等待, 或者记录已经不在表里
        }
        rec->verifyWaitId.clear();
        verify::Code code = verify::Code::Ok;
        switch (state) {
            case WaitState::Satisfied:
                code = eventModule_.fulfill(rec->verifyKey);
                break;
            case WaitState::TimedOut:
                code = eventModule_.expire(rec->verifyKey);
                break;
            case WaitState::Canceled:
                code = eventModule_.cancel_wait(rec->verifyKey);
                break;
            case WaitState::Armed:
                return;
        }
        verify::check(verify::CheckLevel::Low, "event model wait", entry.wait.spec.event, code);
        verifyReconcileRecord(*rec, "wait");
    }
}

void EventHub::verifyReconcileRecord(const RecordEntry& entry, std::string_view what) {
    if constexpr (verify::kRuntimeChecks) {
        if (!verify::levelEnabled(verify::CheckLevel::Medium)) {
            return; // 单条核对是等级 中 的检查
        }
        const auto* mod = eventModule_.find(entry.verifyKey);
        if (nullptr == mod) {
            return; // 模块里没有这条记录 (登记时表满被拒, 见 verifyDefineRecord)
        }
        // 登记信息: 已登记、归属与发布名单与产品一致
        if (!mod->defined || mod->owner != entry.verifyOwner
            || mod->publishMask != entry.verifyMask) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "event model record",
                entry.rec.name,
                fmt::format(
                    "{}: defined={} owner={} mask={:#x} (product owner={} mask={:#x})",
                    what,
                    mod->defined,
                    mod->owner,
                    mod->publishMask,
                    entry.verifyOwner,
                    entry.verifyMask
                )
            );
        }
        // 事件状态: 产品 Open ↔ 模块 Open; 产品 Ended / Expired ↔ 模块 Ended
        const bool productOpen  = entry.rec.state == EventState::Open;
        const bool modelOpen    = mod->ev == verify::EventState::Open;
        const bool modelRemoved = mod->ev == verify::EventState::Removed;
        if (modelRemoved || productOpen != modelOpen) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "event model state",
                entry.rec.name,
                fmt::format(
                    "{}: product={} model={}",
                    what,
                    productOpen ? "open" : "ended",
                    verifyEventStateName(mod->ev)
                )
            );
        }
        // 等待: 模块里一条记录只有一份等待状态; 跟踪中的等待在模块里必须是等待中
        const bool modelPending = mod->wait == verify::WaitState::Pending;
        if (modelPending != !entry.verifyWaitId.empty()) {
            verify::reportMismatch(
                verify::CheckLevel::Medium,
                "event model wait",
                entry.rec.name,
                fmt::format(
                    "{}: productWait={} modelWait={}",
                    what,
                    entry.verifyWaitId.empty() ? "-" : entry.verifyWaitId,
                    verifyWaitStateName(mod->wait)
                )
            );
        }
    }
}

void EventHub::verifyReconcileAll() {
    if constexpr (verify::kRuntimeChecks) {
        if (!verify::levelEnabled(verify::CheckLevel::High)) {
            return; // 全表核对是等级 高 的检查
        }
        size_t missing = 0;
        for (const auto& [_, entry] : records_) {
            const auto* mod = eventModule_.find(entry.verifyKey);
            if (nullptr == mod) {
                ++missing;
                continue;
            }
            verifyReconcileRecord(entry, "sweep");
            // 定时器: 产品表里有这条定时源 ↔ 模块侧装着定时器
            // - 只在全表核对里比: 一次性定时器触发时, 产品要在发布返回值之后才把定时源
            //   从表里删掉, 单条核对放在转移之后会看到中间状态
            const bool productArmed = timers_.find(entry.rec.name) != timers_.end();
            if (productArmed != mod->timerArmed) {
                verify::reportMismatch(
                    verify::CheckLevel::High,
                    "event model timer",
                    entry.rec.name,
                    fmt::format(
                        "sweep: productArmed={} modelArmed={}",
                        productArmed,
                        mod->timerArmed
                    )
                );
            }
        }
        // 模块表装得下全部记录时, 每条记录都应当在模块里有一份
        if (missing > 0 && records_.size() <= eventModule_.capacity()) {
            verify::reportMismatch(
                verify::CheckLevel::High,
                "event model records",
                "records",
                fmt::format("records={} missingInModel={}", records_.size(), missing)
            );
        }
    }
}

bool EventHub::define(const EventDefineSpec& spec, std::string* err) {
    auto fail = [&](std::string msg) {
        if (err) {
            *err = std::move(msg);
        }
        return false;
    };
    if (closed_) {
        return fail("event hub is closed");
    }
    std::string nameErr;
    if (!naming::validateEventName(spec.name, &nameErr)) {
        return fail(nameErr);
    }
    auto* existing = findRecord(spec.name);
    if (existing) {
        if (existing->rec.kind != spec.kind) {
            XX_LOGW(
                "[event_hub] event `{}` already defined as {} by `{}`, rejecting redefinition as {} "
                "by `{}`",
                spec.name,
                existing->rec.kind == EventKind::Single ? "single" : "stream",
                existing->rec.owner,
                spec.kind == EventKind::Single ? "single" : "stream",
                spec.owner
            );
            return fail("event already defined with a different kind");
        }
        // 同为流式: 只补充说明/历史条数等元信息, 不打断已有等待
        if (existing->rec.description.empty()) {
            existing->rec.description = spec.description;
        }
        if (!spec.owner.empty()) {
            existing->rec.owner = spec.owner;
        }
        // 权限只升不降: 后来者可以放宽, 但不收窄 (收窄会打断已在用的发布方)
        existing->rec.publishMask = static_cast<PublishMask>(
            static_cast<uint32_t>(existing->rec.publishMask)
            | static_cast<uint32_t>(spec.publishMask)
        );
        // 受检事件模块: 归属或发布名单变了就重新对齐这条记录 (见 verifyDefineRecord)
        if constexpr (verify::kRuntimeChecks) {
            verifyDefineRecord(*existing);
        }
        return true;
    }
    auto* created = ensureRecord(spec.name, ownerOfName(spec.name, spec.owner), spec.groupKey);
    if (nullptr == created) {
        return fail(fmt::format(
            "too many events (limit {})",
            cfg_.maxEvents
        ));
    }
    created->rec.kind         = spec.kind;
    created->rec.description  = spec.description;
    created->rec.historyLimit = spec.historyLimit;
    created->rec.publishMask  = spec.publishMask;
    if (spec.kind == EventKind::Single || spec.historyLimit == 0) {
        created->rec.historyLimit = 1;
    }
    verifyDefineRecord(*created);
    return true;
}

bool EventHub::publishValue(std::string_view name, Json value, std::string* err) {
    return publishValue(name, std::move(value), std::string_view{}, err);
}

bool EventHub::publishValue(
    std::string_view name,
    Json             value,
    std::string_view owner,
    std::string*     err
) {
    auto outcome = publishValueEx(name, std::move(value), owner);
    if (outcome.has_value()) {
        return true;
    }
    if (err) {
        *err = outcome.error();
    }
    return false;
}

std::expected<PublishOutcome, std::string>
    EventHub::publishValueEx(std::string_view name, Json value, std::string_view owner) {
    if (closed_) {
        return std::unexpected{std::string{"event hub is closed"}};
    }
    std::string nameErr;
    if (!naming::validateEventName(name, &nameErr)) {
        return std::unexpected{nameErr};
    }
    const auto bytes = valueBytesOf(value);
    if (cfg_.valueHardBytes > 0 && bytes > cfg_.valueHardBytes) {
        XX_LOGW(
            "[event_hub] value for `{}` rejected: {} bytes > hard limit {}",
            name,
            bytes,
            cfg_.valueHardBytes
        );
        return std::unexpected{
            fmt::format("value too large ({} bytes > {} bytes)", bytes, cfg_.valueHardBytes)
        };
    }
    // 发布者身份: 显式给了就按它判定 (模型工具 / 插件 / 内置源);
    // 没给说明是事件中心内部代码直接调用, 视为记录自己的归属 (与旧行为一致, 不做拦截)
    auto*      existing  = findRecord(name);
    const auto publisher = (owner.empty() && nullptr != existing) ? existing->rec.owner
                                                                  : ownerOfName(name, owner);
    const auto role      = publishRoleOf(publisher);
    if (existing) {
        if (!mayPublish(existing->rec, publisher)) {
            return std::unexpected{fmt::format(
                "`{}` belongs to `{}` and only allows publishing by {} (this call is {})",
                name,
                existing->rec.owner.empty() ? std::string_view{"-"} : existing->rec.owner,
                publishMaskText(existing->rec.publishMask),
                publishRoleName(role)
            )};
        }
    } else if (!mayCreateByPublish(name, publisher)) {
        // 名字没建过, 且当前发布者没资格建它: 把"找创建者"这条出路写进错误文本
        return std::unexpected{fmt::format(
            "event `{}` is not defined, and {} may not create it (ask whoever owns it to define "
            "the event, or use `agentxx.agent.event.<name>` for your own)",
            name,
            publishRoleName(role)
        )};
    }

    PublishOutcome outcome;
    outcome.created = (nullptr == existing);
    auto* rec        = ensureRecord(name, publisher, "");
    if (nullptr == rec) {
        return std::unexpected{fmt::format("too many events (limit {})", cfg_.maxEvents)};
    }
    if (outcome.created) {
        verifyDefineRecord(*rec);
    }
    // 受检事件模块: 发布权限与状态由模块再核一次 (判定码上报见 verify/runtime.h)
    if constexpr (verify::kRuntimeChecks) {
        verify::check(
            verify::CheckLevel::Low,
            "event model publish",
            name,
            eventModule_.publish(rec->verifyKey, verifyWhoFor(publisher, *rec))
        );
    }
    if (rec->rec.kind == EventKind::Single && rec->rec.published > 0) {
        ++rec->rec.overwritten;
        XX_LOGW("[event_hub] single-value event `{}` got another value, overwriting", name);
        releaseRetained(retainedBytesOf(rec->rec));
        rec->rec.history.clear();
    }
    const size_t historyLimit = rec->rec.historyLimit == 0 ? 1 : rec->rec.historyLimit;
    if (rec->rec.history.size() >= historyLimit) {
        releaseRetained(rec->rec.history.front().bytes);
        rec->rec.history.pop_front();
        ++rec->rec.droppedForHistory;
    }
    // 历史记录保留正文本身 (事件值只活在进程内存里), 投递到会话时才决定是否写该会话的库
    // - **不管当前有没有等待者都留**: 后注册的等待靠记录回放
    EventValue storedValue;
    storedValue.bytes = bytes;
    storedValue.value = value;
    rec->rec.history.push_back(std::move(storedValue));
    retainedBytes_ += bytes;
    ++rec->rec.published;
    ++stats_.valueCount;
    rec->rec.updatedAtMs = systemNowMs();
    // 已被 end 的事件再收到值: 记录保留, 但重新打开 (流式事件允许"续上")
    if (rec->rec.state != EventState::Open) {
        rec->rec.state     = EventState::Open;
        rec->rec.endedAtMs = 0;
        XX_LOGD("[event_hub] event `{}` got a value after end, reopened", name);
    }
    if constexpr (verify::kRuntimeChecks) {
        verifyReconcileRecord(*rec, "publish");
    }
    const auto nameCopy = rec->rec.name;
    const auto count    = rec->rec.published;
    outcome.deliveries  = dispatchValue(*rec, value);
    outcome.delivered   = outcome.deliveries.size();
    outcome.published   = count;
    // 内存预算: 超过时淘汰旧记录 (事件值没有等待者时也跟着释放)
    trimRetainedBytes();
    if (rec->rec.kind == EventKind::Single) {
        // 单值事件发完就收尾: 以记录自己的归属收尾, 不受本次发布者影响
        std::string endErr;
        if (endEvent(nameCopy, Json::object(), rec->rec.owner, &endErr)) {
            outcome.endedNow = true;
        }
    }
    const auto remaining = std::count_if(waits_.begin(), waits_.end(), [&](const auto& item) {
        return item.second.wait.state == WaitState::Armed && item.second.wait.spec.event == nameCopy;
    });
    outcome.remainingWaits = static_cast<size_t>(remaining);
    // 通知面: 同名广播频道 (值原样给出; 已结束的频道由 endEvent 处理)
    if (broadcasts_) {
        // 频道按需声明: 事件名是运行期才知道的, 未声明就补一条 (幂等)
        if (!broadcasts_->declares(nameCopy)) {
            pluginxx::BroadcastDecl decl;
            decl.id      = nameCopy;
            decl.cache   = pluginxx::BroadcastCache_e::Latest;
            decl.publish = pluginxx::BroadcastPublisher_e::Owner;
            decl.scope   = pluginxx::BroadcastScope_e::App;
            broadcasts_->declare(decl, nullptr);
        }
        std::string reason;
        if (!broadcasts_->publish(nameCopy, value.dump(), std::string{}, &reason)
            && !reason.empty()) {
            XX_LOGD("[event_hub] broadcast `{}` not published: {}", nameCopy, reason);
        }
    }
    if (bus_ && bus_->hasListeners<EventHubValue>(Topic::HubValue)) {
        EventHubValue ev{.name = nameCopy, .valueJson = value.dump(), .valueCount = count};
        auto          bus = bus_;
        asio::co_spawn(
            executor_,
            [bus, ev]() -> asio::awaitable<void> {
                co_await bus->publish(Topic::HubValue, ev);
            },
            asio::detached
        );
    }
    return outcome;
}

void EventHub::postValue(std::string_view name, Json value) {
    postValue(name, std::move(value), std::string_view{});
}

void EventHub::postValue(std::string_view name, Json value, std::string_view owner) {
    auto self     = weak_from_this();
    auto n        = std::string{name};
    auto ownerStr = std::string{owner};
    asio::post(
        executor_,
        [self, n = std::move(n), ownerStr = std::move(ownerStr), value = std::move(value)]() mutable {
            if (auto locked = self.lock()) {
                std::string err;
                if (!locked->publishValue(n, std::move(value), ownerStr, &err)) {
                    XX_LOGW("[event_hub] posted value for `{}` rejected: {}", n, err);
                }
            }
        }
    );
}

void EventHub::postEnd(std::string_view name, Json summary) {
    postEnd(name, std::move(summary), std::string_view{});
}

void EventHub::postEnd(std::string_view name, Json summary, std::string_view owner) {
    auto self     = weak_from_this();
    auto n        = std::string{name};
    auto ownerStr = std::string{owner};
    asio::post(
        executor_,
        [self, n = std::move(n), summary = std::move(summary), ownerStr = std::move(ownerStr)](
        ) mutable {
            if (auto locked = self.lock()) {
                std::string err;
                if (!locked->endEvent(n, std::move(summary), ownerStr, &err)) {
                    XX_LOGW("[event_hub] posted end for `{}` rejected: {}", n, err);
                }
            }
        }
    );
}

bool EventHub::endEvent(std::string_view name, Json summary, std::string* err) {
    return endEvent(name, std::move(summary), std::string_view{}, err);
}

bool EventHub::endEvent(
    std::string_view name,
    Json             summary,
    std::string_view owner,
    std::string*     err
) {
    auto outcome = endEventEx(name, std::move(summary), owner);
    if (outcome.has_value()) {
        return true;
    }
    if (err) {
        *err = outcome.error();
    }
    return false;
}

std::expected<EndOutcome, std::string>
    EventHub::endEventEx(std::string_view name, Json summary, std::string_view owner) {
    auto* rec = findRecord(name);
    if (nullptr == rec) {
        return std::unexpected{fmt::format("event not found: {}", name)};
    }
    const auto publisher = owner.empty()
                               ? rec->rec.owner
                               : ownerOfName(name, owner);
    if (!mayPublish(rec->rec, publisher)) {
        return std::unexpected{fmt::format(
            "`{}` belongs to `{}` and only allows publishing by {} (this call is {})",
            name,
            rec->rec.owner.empty() ? std::string_view{"-"} : rec->rec.owner,
            publishMaskText(rec->rec.publishMask),
            publishRoleName(publishRoleOf(publisher))
        )};
    }
    EndOutcome outcome;
    outcome.published = rec->rec.published;
    if (rec->rec.state != EventState::Open) {
        // 幂等: 第二次 end 是 no-op
        outcome.alreadyEnded = true;
        return outcome;
    }
    // 这次收尾会让多少等待结束: 与 dispatchEnded 同一过滤条件 (带值过滤的等待不收)
    outcome.closedWaits = static_cast<size_t>(std::count_if(
        waits_.begin(),
        waits_.end(),
        [&](const auto& item) {
            return item.second.wait.state == WaitState::Armed
                   && item.second.wait.spec.event == name && item.second.wait.spec.match.empty();
        }
    ));
    rec->rec.state       = EventState::Ended;
    rec->rec.endedAtMs   = systemNowMs();
    rec->rec.updatedAtMs = rec->rec.endedAtMs;
    rec->rec.summary     = summary.is_null() ? Json::object() : std::move(summary);
    // 受检事件模块: 核对结束只对开着的事件生效
    // - 产品按发布名单 (mayPublish) 放行结束事件, 模型只允许 owner 结束 (两边的差别
    //   写在 docs/zh-cn/design/verification.md 的模型与实现差异一节): 这里以记录归属
    //   的身份调用, 核对的是状态转移 (开着 → 已结束, 已结束再结束被拒)
    if constexpr (verify::kRuntimeChecks) {
        verify::check(
            verify::CheckLevel::Low,
            "event model end",
            name,
            eventModule_.end(rec->verifyKey, rec->verifyOwner)
        );
    }
    if constexpr (verify::kRuntimeChecks) {
        verifyReconcileRecord(*rec, "end");
    }
    const auto nameCopy    = rec->rec.name;
    const auto count       = rec->rec.published;
    const auto summaryText = rec->rec.summary.dump();
    dispatchEnded(*rec);
    // 广播面: 同一个名字的频道也结束 (订阅方收到 on_end; 再次发布会被拒)
    if (broadcasts_ && broadcasts_->declares(nameCopy)) {
        std::string reason;
        if (!broadcasts_->end(nameCopy, summaryText, std::string{}, &reason) && !reason.empty()) {
            XX_LOGD("[event_hub] broadcast `{}` not ended: {}", nameCopy, reason);
        }
    }
    if (bus_ && bus_->hasListeners<EventHubEnded>(Topic::HubEnded)) {
        EventHubEnded ev{.name = nameCopy, .summaryJson = summaryText, .valueCount = count};
        auto          bus = bus_;
        asio::co_spawn(
            executor_,
            [bus, ev]() -> asio::awaitable<void> {
                co_await bus->publish(Topic::HubEnded, ev);
            },
            asio::detached
        );
    }
    return outcome;
}

bool EventHub::removeEvent(std::string_view name) {
    return removeEvent(name, std::string_view{}, nullptr);
}

bool EventHub::removeEvent(std::string_view name, std::string_view owner, std::string* err) {
    auto it = records_.find(name);
    if (it == records_.end()) {
        if (err) {
            *err = fmt::format("event not found: {}", name);
        }
        return false;
    }
    const auto publisher = owner.empty() ? it->second.rec.owner : ownerOfName(name, owner);
    if (!mayPublish(it->second.rec, publisher)) {
        if (err) {
            *err = fmt::format(
                "`{}` belongs to `{}` and only allows publishing by {} (this call is {})",
                name,
                it->second.rec.owner.empty() ? std::string_view{"-"} : it->second.rec.owner,
                publishMaskText(it->second.rec.publishMask),
                publishRoleName(publishRoleOf(publisher))
            );
        }
        return false;
    }
    // 事件被移除: 还挂在上面的等待按"事件已结束且无值"收尾, 否则会永远等下去
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state == WaitState::Armed && entry.wait.spec.event == name) {
            flushWait(entry, "ended-empty");
            finishWait(entry, WaitState::Satisfied, "event-removed", true);
        }
    }
    if constexpr (verify::kRuntimeChecks) {
        verifyForgetRecord(it->second, verifyWhoFor(publisher, it->second));
    }
    releaseRetained(retainedBytesOf(it->second.rec));
    records_.erase(it);
    return true;
}

bool EventHub::wants(std::string_view name) const {
    if (findRecord(name)) {
        return true;
    }
    return std::any_of(waits_.begin(), waits_.end(), [&](const auto& item) {
        return item.second.wait.state == WaitState::Armed && item.second.wait.spec.event == name;
    });
}

size_t EventHub::removeEventsOfOwner(std::string_view owner) {
    if (owner.empty()) {
        return 0;
    }
    // 先收集名字再逐个删: removeEvent 会同时把挂着它的等待收尾, 不能边遍历边 erase
    std::vector<std::string> names;
    for (const auto& [name, entry] : records_) {
        if (entry.rec.owner == owner) {
            names.push_back(name);
        }
    }
    for (const auto& name : names) {
        removeEvent(name);
    }
    if (!names.empty()) {
        XX_LOGI("[event_hub] removed {} event(s) of owner `{}`", names.size(), owner);
    }
    return names.size();
}

size_t EventHub::cancelWaitsOfOwner(std::string_view owner, std::string_view reason) {
    if (owner.empty()) {
        return 0;
    }
    size_t canceled = 0;
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state != WaitState::Armed || entry.wait.spec.owner != owner) {
            continue;
        }
        finishWait(entry, WaitState::Canceled, reason.empty() ? "owner-removed" : reason, true);
        ++canceled;
    }
    if (canceled != 0) {
        XX_LOGI("[event_hub] canceled {} wait(s) of owner `{}`", canceled, owner);
    }
    return canceled;
}

size_t EventHub::eventCountOfOwner(std::string_view owner) const {
    if (owner.empty()) {
        return 0;
    }
    return static_cast<size_t>(std::count_if(records_.begin(), records_.end(), [&](const auto& item) {
        return item.second.rec.owner == owner;
    }));
}

size_t EventHub::waitCountOfOwner(std::string_view owner) const {
    if (owner.empty()) {
        return 0;
    }
    return static_cast<size_t>(std::count_if(waits_.begin(), waits_.end(), [&](const auto& item) {
        return item.second.wait.state == WaitState::Armed && item.second.wait.spec.owner == owner;
    }));
}

size_t EventHub::removeOwned(std::string_view owner, std::string_view reason) {
    if (owner.empty()) {
        return 0;
    }
    auto       ownerCopy  = std::string{owner};
    auto       reasonCopy = std::string{reason};
    auto       count      = std::make_shared<size_t>(0);
    // 结果放在堆上: 即使等超时了, 后到的执行也不会写坏调用方的栈
    callSync([ownerCopy, reasonCopy, count](EventHub& hub) {
        *count = hub.cancelWaitsOfOwner(ownerCopy, reasonCopy) + hub.removeEventsOfOwner(ownerCopy);
    });
    return *count;
}

std::pair<size_t, size_t> EventHub::ownedCounts(std::string_view owner) {
    if (owner.empty()) {
        return {0, 0};
    }
    auto ownerCopy = std::string{owner};
    auto counts    = std::make_shared<std::pair<size_t, size_t>>(0, 0);
    callSync([ownerCopy, counts](EventHub& hub) {
        *counts = {hub.eventCountOfOwner(ownerCopy), hub.waitCountOfOwner(ownerCopy)};
    });
    return *counts;
}

// ---------------------------------------------------------------------------
// 值 → 等待 → 投递
// ---------------------------------------------------------------------------

Json EventHub::dispatchValue(RecordEntry& rec, const Json& value) {
    const auto bytes      = valueBytesOf(value);
    Json       deliveries = Json::array();
    for (auto& [_, entry] : waits_) {
        auto& wait = entry.wait;
        if (wait.state != WaitState::Armed || wait.spec.event != rec.rec.name) {
            continue;
        }
        // 值过滤: 不匹配的值不消耗等待 (别人的任务完成不能把"我等的那一条"取走)
        if (!waitMatchesSpec(wait.spec, value)) {
            continue;
        }
        auto& spec = wait.spec;
        wait.lastValueAtMs = systemNowMs();
        if (spec.mode == "first") {
            wait.values = {value};
            wait.bytes  = bytes;
            // 值保留在等待里: 查询与 `awaitOnce` 的返回值都靠它
            flushWait(entry, "value", /*resetValues=*/false);
            deliveries.push_back({{ "waitId", wait.waitId }, { "delivery", wait.spec.delivery }});
            finishWait(entry, WaitState::Satisfied, "delivered", true);
            continue;
        }
        if (spec.mode == "each") {
            if (spec.coalesce.count() > 0) {
                entry.coalesced.push_back(value);
                entry.coalescedBytes += bytes;
                if (entry.coalesceUntilMs == 0) {
                    entry.coalesceUntilMs = nowSteadyMs() + spec.coalesce.count();
                }
                const bool reached = (spec.maxItems > 0 && entry.coalesced.size() >= spec.maxItems)
                                     || (spec.maxBytes > 0 && entry.coalescedBytes >= spec.maxBytes);
                if (reached) {
                    wait.values = std::move(entry.coalesced);
                    entry.coalesced.clear();
                    entry.coalescedBytes  = 0;
                    entry.coalesceUntilMs = 0;
                    flushWait(entry, "values");
                    deliveries.push_back(
                        { { "waitId", wait.waitId }, { "delivery", wait.spec.delivery } }
                    );
                }
                continue;
            }
            wait.values     = {value};
            wait.bytes      = bytes;
            flushWait(entry, "value");
            deliveries.push_back({ { "waitId", wait.waitId }, { "delivery", wait.spec.delivery } });
            continue;
        }
        // all: 累积到上限就整体投递一次, 之后继续累积
        wait.values.push_back(value);
        wait.bytes += bytes;
        const bool reached = (spec.maxItems > 0 && wait.values.size() >= spec.maxItems)
                             || (spec.maxBytes > 0 && wait.bytes >= spec.maxBytes);
        if (reached) {
            flushWait(entry, "values");
            deliveries.push_back({ { "waitId", wait.waitId }, { "delivery", wait.spec.delivery } });
        }
    }
    return deliveries;
}

void EventHub::dispatchEnded(RecordEntry& rec) {
    for (auto& [_, entry] : waits_) {
        auto& wait = entry.wait;
        if (wait.state != WaitState::Armed || wait.spec.event != rec.rec.name) {
            continue;
        }
        // 带值过滤的等待不随事件结束收尾: 共用一个事件名的多条流里,
        // 别人的流结束不代表我要的那条有结果
        if (!wait.spec.match.empty()) {
            continue;
        }
        if (!entry.coalesced.empty()) {
            wait.values = std::move(entry.coalesced);
            entry.coalesced.clear();
            entry.coalescedBytes  = 0;
            entry.coalesceUntilMs = 0;
            flushWait(entry, "values");
        }
        if (wait.spec.mode == "all") {
            // 流结束: 把攒下来的值一次给出 (可能为空)
            flushWait(entry, wait.values.empty() ? "ended-empty" : "stream-ended");
            finishWait(entry, WaitState::Satisfied, "event-ended", true);
        } else if (wait.spec.mode == "first") {
            // 一个值都没等到: 明确告诉模型"结束了也没有值", 否则它会永远挂着
            flushWait(entry, "ended-empty");
            finishWait(entry, WaitState::Satisfied, "event-ended", true);
        } else {
            // each: 值都投过了, 静默收尾
            finishWait(entry, WaitState::Satisfied, "event-ended", true);
        }
    }
}

void EventHub::flushWait(WaitEntry& entry, std::string_view status, bool resetValues) {
    auto&      wait    = entry.wait;
    const auto content = contentText(wait.spec.event, wait.values);
    std::string note;
    if (status == "stream-ended" || status == "ended-empty") {
        if (const auto* rec = findRecord(wait.spec.event)) {
            note = fmt::format("stream ended with {} value(s)", rec->rec.published);
        }
        if (wait.values.empty()) {
            note = "the event ended without any value";
        }
    }
    EventDelivery delivery;
    delivery.groupKey      = wait.spec.groupKey;
    delivery.text          = renderEventText(wait, status, content, note);
    delivery.source        = std::string{agentxx::base::kInputSourceEventPrefix}
                             + wait.spec.event;
    delivery.delivery      = wait.spec.delivery;
    delivery.waitId        = wait.waitId;
    delivery.eventName     = wait.spec.event;
    delivery.mode          = wait.spec.mode;
    delivery.ref           = wait.spec.ref;
    delivery.owner         = wait.spec.owner;
    delivery.unpausePaused = wait.spec.unpausePaused;
    delivery.dropIfBusy    = wait.spec.dropIfBusy;

    // 投递目标由登记方给的回调决定; delivery == "none" 的只查询等待没有回调
    EventDeliveryOutcome outcome;
    if (wait.spec.delivery == "none" || !entry.target.deliver) {
        outcome = EventDeliveryOutcome{DeliverResult::Deferred, "delivery-none"};
    } else {
        outcome = entry.target.deliver(delivery);
    }
    const auto result = outcome.result;
    const auto reason = outcome.reason;
    switch (result) {
        case DeliverResult::Queued:
            ++stats_.delivered;
            break;
        case DeliverResult::Deferred:
            ++stats_.deferred;
            break;
        case DeliverResult::Dropped:
            ++stats_.dropped;
            ++stats_.droppedByReason[reason.empty() ? std::string{"dropped"} : reason];
            XX_LOGW("[event_hub] event input dropped: {}", reason);
            break;
    }
    ++wait.deliveries;
    if (result == DeliverResult::Dropped) {
        wait.closeReason = "dropped:" + reason;
    }
    XX_LOGD(
        "[event_hub] wait {} ({} {}) delivered status={} result={}{}",
        wait.waitId,
        wait.spec.event,
        wait.spec.mode,
        status,
        static_cast<int>(result),
        reason.empty() ? std::string{} : fmt::format(" reason={}", reason)
    );
    if (resetValues) {
        wait.values.clear();
        wait.bytes = 0;
    }
}

void EventHub::finishWait(
    WaitEntry&       entry,
    WaitState        state,
    std::string_view reason,
    bool             notify
) {
    auto& wait = entry.wait;
    if (wait.state != WaitState::Armed) {
        return;
    }
    wait.state              = state;
    wait.closedAtSteadyMs   = nowSteadyMs();
    if (wait.closeReason.empty() || reason != "delivered") {
        wait.closeReason = std::string{reason};
    }
    if (notify && entry.onSatisfied) {
        auto callback       = std::move(entry.onSatisfied);
        entry.onSatisfied   = nullptr;
        const auto snapshot = wait;
        callback(snapshot);
    }
    verifyWaitClosed(entry, state);
}

std::string EventHub::contentText(std::string_view eventName, const std::vector<Json>& values) {
    // 值按原样输出 (别人的 JSON 不改); 只有框架自己的后台任务结果事件把正文字段原文给出
    // 超长内容不在这里裁剪: 投递到会话后由输入队列按配置统一转存共享存储
    return renderEventValuesText(values, eventTextPayloadField(eventName));
}

const Json& EventHub::resolveValue(const EventValue& value) const {
    return value.value;
}

size_t EventHub::retainedBytesOf(const EventRecord& rec) {
    size_t total = 0;
    for (const auto& value : rec.history) {
        total += value.bytes;
    }
    return total;
}

void EventHub::releaseRetained(size_t bytes) {
    retainedBytes_ = retainedBytes_ >= bytes ? retainedBytes_ - bytes : 0;
}

void EventHub::trimRetainedBytes() {
    if (cfg_.maxRetainedBytes == 0 || retainedBytes_ <= cfg_.maxRetainedBytes) {
        return;
    }
    while (retainedBytes_ > cfg_.maxRetainedBytes && !records_.empty()) {
        // 先淘汰最旧的已结束记录; 全是打开状态时淘汰最旧一条, 否则内存会一直涨
        auto oldest = records_.end();
        for (auto it = records_.begin(); it != records_.end(); ++it) {
            if (it->second.rec.state == EventState::Open) {
                continue;
            }
            if (oldest == records_.end()
                || it->second.rec.endedAtMs < oldest->second.rec.endedAtMs) {
                oldest = it;
            }
        }
        if (oldest == records_.end()) {
            oldest = records_.begin();
        }
        XX_LOGW(
            "[event_hub] retained values exceeded {} bytes, evicting event `{}`",
            cfg_.maxRetainedBytes,
            oldest->second.rec.name
        );
        ++stats_.eventsEvicted;
        releaseRetained(retainedBytesOf(oldest->second.rec));
        if constexpr (verify::kRuntimeChecks) {
            verifyForgetRecord(oldest->second, oldest->second.verifyOwner);
        }
        records_.erase(oldest);
    }
}

// ---------------------------------------------------------------------------
// 等待
// ---------------------------------------------------------------------------

std::expected<EventWait, std::string> EventHub::watch(EventWaitSpec spec, EventTarget target) {
    if (closed_) {
        return std::unexpected{std::string{"event hub is closed"}};
    }
    std::string err;
    if (!naming::validateEventName(spec.event, &err)) {
        return std::unexpected{err};
    }
    if (spec.mode != "first" && spec.mode != "each" && spec.mode != "all") {
        return std::unexpected{
            fmt::format("mode must be first|each|all, got `{}`", spec.mode)
        };
    }
    if (spec.delivery.empty()) {
        spec.delivery = cfg_.deliveryDefault;
    }
    if (spec.delivery != "none" && !agentxx::base::InputDelivery::known(spec.delivery)) {
        return std::unexpected{
            fmt::format("delivery must be next-step|inject|next-turn|none, got `{}`", spec.delivery)
        };
    }
    if (spec.delivery != "none" && !target.deliver) {
        return std::unexpected{std::string{"delivery target is empty"}};
    }
    // 等待规格未指定分组时采用目标的分组（主程序约定 `session:<sessionId>`）
    if (spec.groupKey.empty()) {
        spec.groupKey = target.groupKey;
    }
    if (waits_.size() >= cfg_.maxWaits) {
        return std::unexpected{fmt::format("too many waits (limit {})", cfg_.maxWaits)};
    }
    if (spec.timeout.count() <= 0 && cfg_.waitTimeoutDefault.count() > 0) {
        spec.timeout = cfg_.waitTimeoutDefault;
    }
    if (spec.mode == "first") {
        spec.maxItems = 1;
    }

    // 有人在等这个事件: 建一条记录 (即使发布方还没 define), 否则查询与
    // 回放都看不到它
    auto* watchRecord = ensureRecord(
        spec.event,
        ownerOfName(spec.event, spec.owner.empty() ? "watch" : spec.owner),
        spec.groupKey
    );
    if (nullptr == watchRecord) {
        return std::unexpected{fmt::format("too many events (limit {})", cfg_.maxEvents)};
    }
    // 新记录在受检事件模块里登记 (已有记录不重复登记)
    verifyDefineRecord(*watchRecord);
    XX_LOGI(
        "[event_hub] watch {}: events={} waits={}",
        spec.event,
        records_.size(),
        waits_.size()
    );

    WaitEntry entry;
    entry.target          = std::move(target);
    entry.wait.waitId     = fmt::format("w-{}", ++waitSeq_);
    entry.wait.armedAtMs  = systemNowMs();
    entry.wait.state      = WaitState::Armed;
    if (spec.timeout.count() > 0) {
        entry.deadlineMs = nowSteadyMs() + spec.timeout.count();
    }
    const auto waitId = entry.wait.waitId;
    entry.wait.spec   = std::move(spec);
    auto& stored      = waits_[waitId];
    stored            = std::move(entry);

    // 受检事件模块: 一条记录只跟踪一个等待 (模型里一条记录只有一份等待状态)
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(stored.wait.spec.event);
            nullptr != rec && rec->verifyDefined && !rec->verifyWaitUsed) {
            const auto code = eventModule_.watch(rec->verifyKey);
            verify::check(
                verify::CheckLevel::Low,
                "event model watch",
                stored.wait.spec.event,
                code
            );
            if (code == verify::Code::Ok) {
                rec->verifyWaitUsed = true;
                rec->verifyWaitId   = stored.wait.waitId;
            }
            verifyReconcileRecord(*rec, "watch");
        }
    }

    // 回放: 注册之前到达的值也要给 (减少"我明明发了它却没收到"的往返)
    if (stored.wait.spec.replay) {
        if (auto* rec = findRecord(stored.wait.spec.event); rec && !rec->rec.history.empty()) {
            std::vector<Json> replay;
            replay.reserve(rec->rec.history.size());
            for (const auto& value : rec->rec.history) {
                if (waitMatchesSpec(stored.wait.spec, value.value)) {
                    replay.push_back(value.value);
                }
            }
            if (replay.empty()) {
                // 历史里没有匹配的值: 不回放, 继续等新值
            } else if (stored.wait.spec.mode == "all") {
                for (auto& value : replay) {
                    stored.wait.bytes += valueBytesOf(value);
                    stored.wait.values.push_back(std::move(value));
                    if ((stored.wait.spec.maxItems > 0
                         && stored.wait.values.size() >= stored.wait.spec.maxItems)
                        || (stored.wait.spec.maxBytes > 0
                            && stored.wait.bytes >= stored.wait.spec.maxBytes)) {
                        break;
                    }
                }
            } else {
                // first / each: 历史值合并成一次投递 (逐条投会把注册瞬间变成刷屏)
                stored.wait.values.clear();
                stored.wait.bytes = valueBytesOf(replay.back());
                stored.wait.values.push_back(std::move(replay.back()));
                if (stored.wait.spec.mode == "first") {
                    flushWait(stored, "value", /*resetValues=*/false);
                    finishWait(stored, WaitState::Satisfied, "delivered", true);
                } else {
                    flushWait(stored, stored.wait.values.size() > 1 ? "values" : "value");
                }
            }
        }
    }

    // 事件已经结束: 不再等
    // - 带值过滤的等待除外: 它是多任务共用一个事件名时的定向等待, 只看值
    if (stored.wait.state == WaitState::Armed && stored.wait.spec.match.empty()) {
        if (auto* rec = findRecord(stored.wait.spec.event);
            rec && rec->rec.state != EventState::Open) {
            if (stored.wait.spec.mode == "first") {
                flushWait(stored, "ended-empty");
                finishWait(stored, WaitState::Satisfied, "event-ended", true);
            } else if (stored.wait.spec.mode == "all") {
                flushWait(stored, stored.wait.values.empty() ? "ended-empty" : "stream-ended");
                finishWait(stored, WaitState::Satisfied, "event-ended", true);
            } else {
                finishWait(stored, WaitState::Satisfied, "event-ended", true);
            }
        }
    }
    armSweepTimer();
    return stored.wait;
}

std::optional<EventWait> EventHub::queryWait(std::string_view waitId) const {
    auto it = waits_.find(waitId);
    if (it == waits_.end()) {
        return std::nullopt;
    }
    return it->second.wait;
}

std::vector<EventWait>
    EventHub::listWaits(std::string_view groupKey, std::string_view event) const {
    std::vector<EventWait> out;
    for (const auto& [_, entry] : waits_) {
        if (!groupKey.empty() && entry.wait.spec.groupKey != groupKey) {
            continue;
        }
        if (!event.empty() && entry.wait.spec.event != event) {
            continue;
        }
        out.push_back(entry.wait);
    }
    return out;
}

bool EventHub::cancelWait(std::string_view waitId, std::string_view reason) {
    auto it = waits_.find(waitId);
    if (it == waits_.end()) {
        return false;
    }
    if (it->second.wait.state != WaitState::Armed) {
        return false;
    }
    finishWait(it->second, WaitState::Canceled, reason, true);
    return true;
}

size_t EventHub::cancelWaitsOfGroup(std::string_view groupKey, std::string_view reason) {
    size_t Canceled = 0;
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state != WaitState::Armed) {
            continue;
        }
        if (!groupKey.empty() && entry.wait.spec.groupKey != groupKey) {
            continue;
        }
        finishWait(entry, WaitState::Canceled, reason, true);
        ++Canceled;
    }
    return Canceled;
}

// ---------------------------------------------------------------------------
// 查询
// ---------------------------------------------------------------------------

std::optional<EventRecord> EventHub::queryEvent(std::string_view name) const {
    const auto* rec = findRecord(name);
    if (nullptr == rec) {
        return std::nullopt;
    }
    EventRecord copy = rec->rec;
    copy.waitCount   = static_cast<size_t>(std::count_if(
        waits_.begin(),
        waits_.end(),
        [&](const auto& item) {
            return item.second.wait.state == WaitState::Armed && item.second.wait.spec.event == name;
        }
    ));
    return copy;
}

Json EventHub::listEventsJson(std::string_view prefix) const {
    Json list = Json::array();
    for (const auto& [name, entry] : records_) {
        if (!prefix.empty() && !std::string_view{name}.starts_with(prefix)) {
            continue;
        }
        Json item = Json::object();
        item["name"]        = name;
        item["kind"]        = entry.rec.kind == EventKind::Single ? "single" : "stream";
        item["state"]       = entry.rec.state == EventState::Open      ? "open"
                              : entry.rec.state == EventState::Ended   ? "ended"
                                                                      : "expired";
        item["owner"]       = entry.rec.owner;
        item["description"] = entry.rec.description;
        item["publishTo"]   = publishMaskText(entry.rec.publishMask);
        item["published"]   = entry.rec.published;
        item["history"]     = entry.rec.history.size();
        size_t retainedBytes = 0;
        for (const auto& value : entry.rec.history) {
            retainedBytes += value.bytes;
        }
        item["bytes"]       = retainedBytes;
        item["waits"]       = std::count_if(
            waits_.begin(),
            waits_.end(),
            [&](const auto& w) {
                return w.second.wait.state == WaitState::Armed
                       && w.second.wait.spec.event == name;
            }
        );
        if (!entry.rec.history.empty()) {
            item["last"] = entry.rec.history.back().value;
        }
        list.push_back(std::move(item));
    }
    Json out    = Json::object();
    out["count"] = list.size();
    out["events"] = std::move(list);
    return out;
}

Json EventHub::listWaitsJson(std::string_view groupKey) const {
    Json list = Json::array();
    for (const auto& [waitId, entry] : waits_) {
        if (!groupKey.empty() && entry.wait.spec.groupKey != groupKey) {
            continue;
        }
        Json item = Json::object();
        item["wait"]     = waitId;
        item["event"]    = entry.wait.spec.event;
        item["mode"]     = entry.wait.spec.mode;
        item["delivery"] = entry.wait.spec.delivery;
        item["state"]    = entry.wait.state == WaitState::Armed     ? "armed"
                           : entry.wait.state == WaitState::Satisfied ? "satisfied"
                           : entry.wait.state == WaitState::Canceled ? "Canceled"
                                                                      : "timed-out";
        item["values"]     = entry.wait.values.size();
        item["deliveries"] = entry.wait.deliveries;
        if (!entry.wait.closeReason.empty()) {
            item["reason"] = entry.wait.closeReason;
        }
        list.push_back(std::move(item));
    }
    Json out      = Json::object();
    out["count"]  = list.size();
    out["waits"]  = std::move(list);
    return out;
}

Json EventHub::statsJson() const {
    Json out                    = Json::object();
    out["events"]                = records_.size();
    out["waits"]                 = waits_.size();
    out["delivered"]             = stats_.delivered;
    out["deferred"]              = stats_.deferred;
    out["dropped"]               = stats_.dropped;
    out["waitsTimedOut"]         = stats_.waitsTimedOut;
    out["values"]                = stats_.valueCount;
    out["eventsEvicted"]         = stats_.eventsEvicted;
    out["closed"]                = closed_;
    Json reasons                 = Json::object();
    for (const auto& [reason, count] : stats_.droppedByReason) {
        reasons[reason] = count;
    }
    out["droppedByReason"] = std::move(reasons);
    return out;
}

// ---------------------------------------------------------------------------
// 定时源
// ---------------------------------------------------------------------------

bool EventHub::armTimer(std::string_view name, int64_t afterMs, int64_t intervalMs) {
    if (closed_ || afterMs <= 0) {
        return false;
    }
    const auto  eventName = timerEventName(name);
    const auto  shortName = timerShortName(eventName);
    std::string err;
    if (shortName.empty()) {
        XX_LOGW("[event_hub] armTimer: timer name is empty");
        return false;
    }
    if (!naming::validateAgentEventName(eventName, &err)) {
        XX_LOGW("[event_hub] invalid timer name `{}`: {}", eventName, err);
        return false;
    }
    std::string defineErr;
    EventDefineSpec spec;
    spec.name        = eventName;
    spec.kind        = EventKind::Stream;
    spec.owner       = "timer";
    spec.description = fmt::format("timer source `{}`", shortName);
    spec.historyLimit = 1;
    define(spec, &defineErr);
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(eventName)) {
            verify::check(
                verify::CheckLevel::Low,
                "event model armTimer",
                eventName,
                eventModule_.arm_timer(rec->verifyKey)
            );
        }
    }

    TimerSource src;
    src.eventName  = eventName;
    src.intervalMs = intervalMs;
    src.nextFireMs = nowSteadyMs() + afterMs;
    src.timer      = std::make_shared<asio::steady_timer>(executor_);
    auto& stored   = timers_[eventName];
    stored         = std::move(src);
    scheduleTimer(eventName);
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(eventName)) {
            verifyReconcileRecord(*rec, "armTimer");
        }
    }
    return true;
}

bool EventHub::cancelTimer(std::string_view name) {
    auto key = timerEventName(name);
    auto it  = timers_.find(key);
    if (it == timers_.end()) {
        return false;
    }
    if (it->second.timer) {
        it->second.timer->cancel();
    }
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(key)) {
            verify::check(
                verify::CheckLevel::Low,
                "event model cancelTimer",
                key,
                eventModule_.cancel_timer(rec->verifyKey)
            );
        }
    }
    timers_.erase(it);
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(key)) {
            verifyReconcileRecord(*rec, "cancelTimer");
        }
    }
    return true;
}

void EventHub::cancelAllTimers() {
    for (auto& [_, src] : timers_) {
        if (src.timer) {
            src.timer->cancel();
        }
        if constexpr (verify::kRuntimeChecks) {
            if (auto* rec = findRecord(src.eventName)) {
                verify::check(
                    verify::CheckLevel::Low,
                    "event model cancelTimer",
                    src.eventName,
                    eventModule_.cancel_timer(rec->verifyKey)
                );
            }
        }
    }
    timers_.clear();
}

void EventHub::scheduleTimer(std::string_view key) {
    auto it = timers_.find(key);
    if (it == timers_.end()) {
        return;
    }
    auto& src = it->second;
    if (nullptr == src.timer) {
        return;
    }
    const auto delayMs = std::max<int64_t>(0, src.nextFireMs - nowSteadyMs());
    src.timer->expires_after(std::chrono::milliseconds{delayMs});
    auto weak = weak_from_this();
    src.timer->async_wait([weak, key = std::string{key}](const utilxx_base::AsioErrorCode& ec) {
        if (ec) {
            return;
        }
        if (auto locked = weak.lock()) {
            locked->fireTimer(key);
        }
    });
}

void EventHub::fireTimer(std::string_view key) {
    auto it = timers_.find(key);
    if (it == timers_.end()) {
        return;
    }
    auto& src = it->second;
    const bool repeating = src.intervalMs > 0;
    if constexpr (verify::kRuntimeChecks) {
        if (auto* rec = findRecord(src.eventName)) {
            verify::check(
                verify::CheckLevel::Low,
                "event model fireTimer",
                src.eventName,
                eventModule_.fire_timer(rec->verifyKey)
            );
            if (repeating) {
                // 重复定时器: 产品把定时源留在表里接着触发, 模块侧重新装上
                verify::check(
                    verify::CheckLevel::Low,
                    "event model armTimer",
                    src.eventName,
                    eventModule_.arm_timer(rec->verifyKey)
                );
            }
        }
    }
    ++src.fired;
    Json value = Json::object();
    value["name"]      = timerShortName(src.eventName);
    value["n"]         = src.fired;
    value["firedAtMs"] = systemNowMs();
    const auto eventName = src.eventName;
    std::string err;
    if (!publishValue(eventName, std::move(value), "timer", &err)) {
        XX_LOGW("[event_hub] timer `{}` publish failed: {}", eventName, err);
        timers_.erase(it);
        return;
    }
    if (!repeating) {
        timers_.erase(it);
        return;
    }
    auto again = timers_.find(key);
    if (again == timers_.end()) {
        return;
    }
    again->second.nextFireMs = nowSteadyMs() + again->second.intervalMs;
    scheduleTimer(key);
}

// ---------------------------------------------------------------------------
// 超时 / 回收
// ---------------------------------------------------------------------------

int64_t EventHub::nowSteadyMs() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch()
    )
                                    .count());
}

void EventHub::armSweepTimer() {
    if (closed_ || sweepArmed_) {
        return;
    }
    if (!sweepTimer_) {
        sweepTimer_ = std::make_shared<asio::steady_timer>(executor_);
    }
    sweepArmed_ = true;
    sweepTimer_->expires_after(std::chrono::milliseconds{kSweepPeriodMs});
    auto weak = weak_from_this();
    sweepTimer_->async_wait([weak](const utilxx_base::AsioErrorCode& ec) {
        if (ec) {
            return;
        }
        auto locked = weak.lock();
        if (!locked) {
            return;
        }
        // 到期后清标记, 由 sweepExpired 末尾按需重新安排
        locked->sweepArmed_ = false;
        locked->sweepExpired();
    });
}

size_t EventHub::sweepExpired(int64_t steadyNowMs) {
    const auto now = steadyNowMs < 0 ? nowSteadyMs() : steadyNowMs;
    size_t     handled = 0;

    // 合并窗口到点: 把攒着的值投出去
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state != WaitState::Armed || entry.coalesceUntilMs == 0) {
            continue;
        }
        if (now < entry.coalesceUntilMs) {
            continue;
        }
        entry.wait.values = std::move(entry.coalesced);
        entry.coalesced.clear();
        entry.coalescedBytes  = 0;
        entry.coalesceUntilMs = 0;
        if (!entry.wait.values.empty()) {
            flushWait(entry, entry.wait.values.size() > 1 ? "values" : "value");
            ++handled;
        }
    }

    // 等待超时
    for (auto& [_, entry] : waits_) {
        if (entry.wait.state != WaitState::Armed || entry.deadlineMs <= 0 || now < entry.deadlineMs) {
            continue;
        }
        ++stats_.waitsTimedOut;
        if (entry.target.onWaitTimeout) {
            entry.target.onWaitTimeout();
        }
        if (entry.wait.spec.notifyOnTimeout) {
            entry.wait.values.clear();
            entry.wait.bytes = 0;
            flushWait(entry, "timeout");
        }
        finishWait(entry, WaitState::TimedOut, "timeout", true);
        ++handled;
    }

    // 回收终态等待
    for (auto it = waits_.begin(); it != waits_.end();) {
        const bool terminal = it->second.wait.state != WaitState::Armed
                              && it->second.wait.closedAtSteadyMs > 0
                              && now - it->second.wait.closedAtSteadyMs > kTerminalWaitLingerMs;
        it = terminal ? waits_.erase(it) : std::next(it);
    }

    // 受检事件模块: 全表核对 (等级 高; 等级不够时 verifyReconcileAll 直接返回)
    if constexpr (verify::kRuntimeChecks) {
        verifyReconcileAll();
    }
    if (!closed_) {
        armSweepTimer();
    }
    return handled;
}

// ---------------------------------------------------------------------------
// 阻塞等待 (事件中心的便捷取值入口; `agentxx_async_await` 走任务表等待)
// ---------------------------------------------------------------------------

asio::awaitable<EventWait>
    EventHub::awaitOnce(EventWaitSpec spec, std::shared_ptr<neograph::graph::CancelToken> ct) {
    spec.delivery = "none";
    spec.dropIfBusy = false;
    // 工具自己会把"超时"作为结果返回, 临时等待不需要再往会话投提示
    spec.notifyOnTimeout = false;
    struct SharedResult {
        std::optional<EventWait> wait;
    };
    auto shared = std::make_shared<SharedResult>();

    auto watched = watch(std::move(spec));
    if (!watched.has_value()) {
        throw std::invalid_argument{watched.error()};
    }
    if (watched->state != WaitState::Armed) {
        // 已回放/已结束: 直接给出结果 (不留等待记录)
        auto it = waits_.find(watched->waitId);
        if (it != waits_.end() && it->second.wait.state != WaitState::Armed) {
            waits_.erase(it);
        }
        co_return *watched;
    }

    const auto waitId     = watched->waitId;
    const auto deadlineMs = watched->spec.timeout.count() > 0
                                ? nowSteadyMs() + watched->spec.timeout.count()
                                : 0;
    if (auto it = waits_.find(waitId); it != waits_.end()) {
        it->second.onSatisfied = [shared](const EventWait& finalWait) {
            shared->wait = finalWait;
        };
    }

    auto cleanup = [this, waitId]() {
        auto it = waits_.find(waitId);
        if (it != waits_.end() && it->second.wait.state != WaitState::Armed) {
            waits_.erase(it);
        }
    };

    while (true) {
        if (shared->wait.has_value()) {
            auto result = std::move(*shared->wait);
            cleanup();
            co_return result;
        }
        if (closed_) {
            cancelWait(waitId, "closed");
            throw neograph::graph::CancelledException{"event hub closed"};
        }
        if (ct && ct->is_cancelled()) {
            cancelWait(waitId, "Canceled");
            cleanup();
            throw neograph::graph::CancelledException{"event await Canceled"};
        }
        if (deadlineMs > 0 && nowSteadyMs() >= deadlineMs) {
            auto it = waits_.find(waitId);
            if (it != waits_.end()) {
                if (it->second.wait.state == WaitState::Armed) {
                    // 工具自己会把"超时"文本作为结果返回, 因此不投递超时提示
                    ++stats_.waitsTimedOut;
                    finishWait(it->second, WaitState::TimedOut, "timeout", false);
                }
                auto result = it->second.wait;
                cleanup();
                co_return result;
            }
            auto fallback = *watched;
            fallback.state      = WaitState::TimedOut;
            fallback.closeReason = "timeout";
            co_return fallback;
        }
        asio::steady_timer timer(executor_, std::chrono::milliseconds{kAwaitPollMs});
        utilxx_base::AsioErrorCode ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
}

} // namespace events
} // namespace agentxx
