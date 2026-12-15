#include "agentxx/plugin/client_plugin_manager.h"

#include "client_plugin_ui_binding.h"

#include "agentxx/plugin/api/agentxx_ui_blocks.g.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/client_ui_content.h"
#include "asio/post.hpp"
#include "pluginxx/api/ui.h"
#include "pluginxx/host/table_op.h"
#include "pluginxx/host/ui_content.h"
#include "pluginxx/host/ui_generate.h"
#include "pluginxx/runtime/instance_base.h"
#include "pluginxx/ui/expr.h"
#include "pluginxx/ui/parse.h"
#include "pluginxx/ui/resolve.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <utility>

namespace agentxx {
namespace plugin {

namespace {

using utilxx_base::Json;

/// ABI 字符串视图 → std::string (入参是借用视图, 必须自己拷一份)
std::string viewToStr(const PluginxxStringView& view) {
    if (!view.data) {
        return {};
    }
    return std::string{view.data, static_cast<size_t>(view.size)};
}

/// std::string_view → ABI 字符串视图 (借用, 只在调用内有效)
PluginxxStringView strToView(std::string_view text) {
    return PluginxxStringView{text.data(), static_cast<uint64_t>(text.size())};
}

/// 安全解析 (失败给空 JSON)
Json parseSafe(std::string_view text) {
    if (text.empty()) {
        return Json{};
    }
    try {
        return Json::parse(text);
    } catch (...) {
        return Json{};
    }
}

/// 插件给的常量数据 (`local.data`; 非对象按空对象)
Json dataOfContent(const pluginxx::host::UiContent& content) {
    const Json data = parseSafe(content.lastData);
    return data.is_object() ? data : Json::object();
}

/// 插件 id: client 侧的实例名就是插件 id (与 agent 侧同一约定)
std::string_view uiInstancePluginId(std::string_view instanceName) {
    return instanceName;
}

/// 短名统一为全名 `plugin.<插件 id>.<短名>`
/// - 已带自己的命名空间前缀 → 原样;
/// - 带别人的前缀 → 空串 (拒绝);
/// - 没前缀 → 补上。
///
/// 规则用共享库的同一套（`pluginxx::isIdOfPlugin` / `qualifyOwnedId`）。
std::string fullUiIdOf(std::string_view pluginId, std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    if (pluginxx::isPluginScopedId(raw)) {
        return pluginxx::isIdOfPlugin(raw, pluginId) ? std::string{raw} : std::string{};
    }
    return pluginxx::qualifyOwnedId(pluginId, raw);
}

/// 全名去掉 `plugin.<插件 id>.` 前缀
std::string shortUiIdOf(std::string_view pluginId, std::string_view full) {
    return pluginxx::unqualifyOwnedId(pluginId, full);
}

/// 表成员的业务失败原因 (插件看到的就是这段文本)
const char* uiReasonOf(int32_t rc) {
    switch (rc) {
        case PLUGINXX_RESULT_ERR_ARG:
            return "arg";
        case PLUGINXX_RESULT_ERR_PERMISSION:
            return "namespace";
        case PLUGINXX_RESULT_ERR_NOT_DECLARED:
            return "unknown_slot";
        case PLUGINXX_RESULT_ERR_NOT_FOUND:
            return "not_found";
        default:
            return "state";
    }
}

/// 业务失败统一抛 [pluginxx::TableOpError]
[[noreturn]] void throwUiFailure(const char* what, int32_t rc) {
    throw pluginxx::TableOpError(std::string{what} + ": " + uiReasonOf(rc));
}

/// 工具行生成 → 渲染回调的一次交接
///
/// - `outer` 按值持有: 插件可以稍后才交回结果, 那时外层栈帧已经不在了
/// - `called` 与调用方共享: 回调里已经把本对象释放了, 调用方只能看这个标记
struct ToolContentDoneState {
    PluginxxOperatorNotify             outer{};
    std::shared_ptr<std::atomic<bool>> called = std::make_shared<std::atomic<bool>>(false);
};

/// 生成函数不可用时的失败原因
///
/// 插件停用中 / 内容刚被撤销时会出现: 只用来结束运行时的那次请求，不算生成失败。
constexpr std::string_view kUiGeneratorUnavailable = "content generator unavailable";

/// 这份内容走不走内容运行时
///
/// 工具行内容不走: 它按 (调用, 折叠/展开) 每次生成一份，由工具行渲染器管；
/// 只推不算的内容也不走（没有生成函数就没有请求）。
bool usesUiRuntime(const pluginxx::host::UiContent& content) {
    return content.spec.generate != nullptr && content.slot != kClientUiSlotTool;
}

/// 这个位置是不是“界面挂上才生成内容”
///
/// 面板按 tab 打开: 没打开时不请插件生成，关掉后也不再订阅值变化；
/// 状态栏 / Info 段落常驻显示、插件自建位置由主程序自己决定什么时候画，
/// 它们仍是注册即可生成。
bool uiSlotNeedsMount(std::string_view slot) {
    return slot == kClientUiSlotPanel;
}

/// 注册表里的一条内容 → 运行时的注册
///
/// `inputs` 来自 `deps_json`（生成时要读的广播），`routes` 来自 `routes_json`。
pluginxx::ui::ContentRegistration runtimeRegistrationOf(const pluginxx::host::UiContent& content) {
    pluginxx::ui::ContentRegistration reg;
    reg.slot          = content.slot;
    reg.itemId        = content.fullId;
    reg.plugin        = content.pluginId;
    reg.id            = content.id;
    reg.title         = content.title;
    reg.subtitle      = content.depict;
    reg.inputs        = content.inputs();
    reg.order         = content.order;
    reg.minIntervalMs = content.minIntervalMs;
    reg.seq           = static_cast<std::int64_t>(content.seq);
    if (!content.routesJson.empty()) {
        const Json routes = parseSafe(content.routesJson);
        if (routes.is_array()) {
            for (const auto& route : routes) {
                if (route.is_string()) {
                    reg.routes.push_back(route.get<std::string>());
                }
            }
        }
    }
    return reg;
}

} // namespace

// =====================================================================
// 插槽目录与快照 (界面线程只读)
// =====================================================================

void installAgentxxUiDefinition() {
    // 生成物里的安装函数按定义文件装一份（重复调用等价）
    agentxx::ui::blocks::installClientBlocks();
}

std::string clientUiFullName(std::string_view instanceName, std::string_view raw) {
    return fullUiIdOf(uiInstancePluginId(instanceName), raw);
}

pluginxx::host::UiSlotCatalog buildClientUiSlotCatalog() {
    std::vector<pluginxx::host::UiSlotDecl> slots;
    slots.push_back({"agentxx.client.status", "insert"});
    slots.push_back({"agentxx.client.panel", "insert"});
    slots.push_back({"agentxx.client.info", "insert"});
    slots.push_back({"agentxx.client.tool", "insert"});
    // 不再有变量清单: 界面里的值全部来自广播（文档 `broadcasts` 表）与 `local`。
    // 目录仍保留变量表这个位置（共享框架与 musicxx 在用），这里传空。
    return pluginxx::host::UiSlotCatalog(kClientUiSlotPrefix, std::move(slots), {});
}

void ClientUiSnapshot::buildContentIndex() {
    contentsBySlot.clear();
    contentByShortName.clear();
    contentByFullId.clear();
    for (const auto& content : contents) {
        if (content == nullptr) {
            continue;
        }
        contentsBySlot[content->slot].push_back(content.get());
        // 同一 (插槽, 短名) 有多份时保留先出现的那份（与逐项扫描的结果一致）
        contentByShortName[content->slot].emplace(content->id, content.get());
        contentByFullId.emplace(content->fullId, content.get());
    }
}

const ClientUiContentView* ClientUiSnapshot::contentOf(
    std::string_view slot,
    std::string_view id
) const {
    if (!contentByShortName.empty()) {
        const auto slotIt = contentByShortName.find(slot);
        if (slotIt == contentByShortName.end()) {
            return nullptr;
        }
        const auto contentIt = slotIt->second.find(id);
        return contentIt == slotIt->second.end() ? nullptr : contentIt->second;
    }
    // 手动构造的快照（测试）没有建查找表：逐项扫描
    for (const auto& content : contents) {
        if (content->slot == slot && content->id == id) {
            return content.get();
        }
    }
    return nullptr;
}

std::vector<const ClientUiContentView*> ClientUiSnapshot::contentsOn(std::string_view slot) const {
    if (!contentsBySlot.empty()) {
        const auto it = contentsBySlot.find(slot);
        if (it == contentsBySlot.end()) {
            return {};
        }
        return it->second;
    }
    std::vector<const ClientUiContentView*> out;
    for (const auto& content : contents) {
        if (content->slot == slot) {
            out.push_back(content.get());
        }
    }
    return out;
}

const ClientUiContentView* ClientUiSnapshot::contentByFullIdOf(std::string_view fullId) const {
    if (!contentByFullId.empty()) {
        const auto it = contentByFullId.find(fullId);
        return it == contentByFullId.end() ? nullptr : it->second;
    }
    for (const auto& content : contents) {
        if (content->fullId == fullId) {
            return content.get();
        }
    }
    return nullptr;
}

const ClientUiEntryView* ClientUiSnapshot::entryOf(
    std::string_view type,
    std::string_view shortId
) const {
    for (const auto& entry : entries) {
        if (entry->type == type && entry->shortId == shortId) {
            return entry.get();
        }
    }
    return nullptr;
}

// =====================================================================
// 注册表写入 (client io 线程)
// =====================================================================

std::shared_ptr<const ClientUiSnapshot> ClientPluginManager::uiContentSnapshot() const {
    std::lock_guard<std::mutex> lock(uiContentMutex_);
    return uiContentSnapshot_;
}

namespace {

/// 把一组广播 id 追加进集合（重复的不加）
void appendTopics(std::vector<std::string>& into, const std::vector<std::string>& from) {
    for (const auto& id : from) {
        if (!id.empty() && std::find(into.begin(), into.end(), id) == into.end()) {
            into.push_back(id);
        }
    }
}

} // namespace

bool ClientPluginManager::topicsContain(
    const std::vector<std::string>& topics,
    std::string_view                id
) {
    return std::find(topics.begin(), topics.end(), id) != topics.end();
}

/// 运行时的取值与订阅
ClientPluginManager::UiContentVariables::UiContentVariables(ClientPluginManager& owner) :
    owner_(owner) {}

std::optional<Json> ClientPluginManager::UiContentVariables::read(
    std::string_view             id,
    const pluginxx::ui::UiScope* scope
) const {
    if (id.rfind("scope:", 0) == 0) {
        pluginxx::ui::ExprValue value;
        if (pluginxx::ui::readScopeValue(scope, id, value)) {
            return value.toJson();
        }
        return std::nullopt;
    }
    return owner_.uiVariables().read(id);
}

void ClientPluginManager::UiContentVariables::watch(std::string_view id) {
    if (watched_.emplace(id).second) {
        owner_.rebuildWatchDemand();
    }
}

void ClientPluginManager::UiContentVariables::unwatch(std::string_view id) {
    if (watched_.erase(std::string{id}) > 0) {
        owner_.rebuildWatchDemand();
    }
}

void ClientPluginManager::UiContentVariables::watchMany(const std::vector<std::string>& ids) {
    bool changed = false;
    for (const auto& id : ids) {
        if (watched_.emplace(id).second) {
            changed = true;
        }
    }
    if (changed) {
        owner_.rebuildWatchDemand();
    }
}

void ClientPluginManager::UiContentVariables::unwatchMany(const std::vector<std::string>& ids) {
    bool changed = false;
    for (const auto& id : ids) {
        if (watched_.erase(std::string{id}) > 0) {
            changed = true;
        }
    }
    if (changed) {
        owner_.rebuildWatchDemand();
    }
}

void ClientPluginManager::rebuildWatchDemand() {
    // 四种界面读到的广播并成一张表: overlay / 内容（含生成输入） / 装饰 / 工具行
    std::vector<std::string> topics;
    if (uiOverlay_) {
        appendTopics(topics, uiOverlay_->topics.all);
    }
    for (const auto& [fullId, contentTopics] : contentTopics_) {
        (void)fullId;
        appendTopics(topics, contentTopics.all);
    }
    {
        std::lock_guard<std::mutex> lock(uiMutex_);
        for (const auto& decor : uiRegistry_->toolDecors) {
            appendTopics(topics, decor.topics.all);
        }
    }
    if (toolRenderCache_) {
        toolRenderCache_->appendTopics(topics);
    }
    // 内容运行时订阅的值（生成输入 + 只重画的值）
    appendRuntimeWatchDemand(topics);
    watchDesired_.clear();
    for (auto& id : topics) {
        watchDesired_.insert(std::move(id));
    }
    syncBroadcastWatch();
}

void ClientPluginManager::appendRuntimeWatchDemand(std::vector<std::string>& topics) const {
    if (!uiContentVariables_) {
        return;
    }
    for (const auto& id : uiContentVariables_->watched()) {
        if (!id.empty() && std::find(topics.begin(), topics.end(), id) == topics.end()) {
            topics.push_back(id);
        }
    }
}

void ClientPluginManager::syncBroadcastWatch() {
    if (!uiAdapter_) {
        return;
    }
    auto                     registry = broadcasts();
    std::vector<std::string> watch;
    std::vector<std::string> unwatch;
    for (const auto& id : watchDesired_) {
        if (watchSent_.contains(id)) {
            continue;
        }
        // 本端自己发的（client 族）不向远端要
        if (id.rfind("agentxx.client.", 0) == 0) {
            continue;
        }
        // 本端已有值（插件自己发的 / 刚收到的）不重复订阅
        std::string value;
        if (registry && registry->declares(id) && registry->read(id, &value)) {
            continue;
        }
        watch.push_back(id);
    }
    for (auto it = watchSent_.begin(); it != watchSent_.end();) {
        if (!watchDesired_.contains(*it)) {
            unwatch.push_back(*it);
            it = watchSent_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& id : watch) {
        watchSent_.insert(id);
    }
    if (!watch.empty() || !unwatch.empty()) {
        uiAdapter_->watchBroadcasts(watch, unwatch);
    }
}

void ClientPluginManager::resendBroadcastWatch() {
    watchSent_.clear();
    syncBroadcastWatch();
}

void ClientPluginManager::refreshContentTopics(pluginxx::host::UiContent& content) {
    ContentTopics topics;
    // 生成输入: 注册时声明要读的广播 id (框架的 `deps_json`, kit 由 `inputs` 给)
    appendTopics(topics.input, content.inputs());
    // 结果里引用到的值: 运行时自己会从结果里收，这里只为把名字并进远端需求
    if (usesUiRuntime(content)) {
        if (uiRuntime_) {
            if (const auto* refs = uiRuntime_->refsOf(content.fullId)) {
                appendTopics(topics.all, refs->all);
            }
        }
    } else if (!content.lastJson.empty()) {
        // 工具行内容不进入运行时: 仍按最近一份 JSON 自己收
        const auto collected = ui::refsOfDocument(content.lastJson);
        appendTopics(topics.all, collected.all);
    }
    appendTopics(topics.all, topics.input);
    contentTopics_[content.fullId] = std::move(topics);
    rebuildWatchDemand();
}

void ClientPluginManager::forgetContentTopics(std::string_view fullId) {
    if (contentTopics_.erase(std::string{fullId}) == 0) {
        return;
    }
    rebuildWatchDemand();
}

std::string ClientPluginManager::clientUiContextJson(const pluginxx::host::UiContent& content) {
    Json ctx = Json::object();
    for (const auto& dep : content.inputs()) {
        const auto value = uiVariables().read(dep);
        ctx[dep]         = value ? *value : Json{};
    }
    const UiScope uiScope = UiScope::content(
        content.plugin,
        content.id,
        content.slot,
        content.title,
        dataOfContent(content),
        content.order
    );
    // 生成函数看到的就是求值作用域的三段（不再叫 `local`）
    ctx["args"]   = uiScope.shared().args;
    ctx["values"] = uiScope.shared().values;
    ctx["data"]   = uiScope.shared().data;
    return ctx.dump();
}

std::string ClientPluginManager::toolUiContextJson(
    const ClientToolContentBinding& binding,
    const ClientUiToolScope&        scope
) {
    Json ctx = Json::object();
    for (const auto& dep : binding.deps) {
        const auto value = uiVariables().read(dep);
        ctx[dep]         = value ? *value : Json{};
    }
    const UiScope uiScope = UiScope::tool(
        binding.plugin,
        scope.toolCallId,
        scope.summary ? "summary" : "body",
        toolLocalJson(
            scope.toolName,
            scope.argsJson,
            scope.resultText,
            scope.finished,
            scope.error,
            scope.width
        ),
        Json::object()
    );
    ctx["args"]   = uiScope.shared().args;
    ctx["values"] = uiScope.shared().values;
    ctx["data"]   = uiScope.shared().data;
    return ctx.dump();
}

utilxx_base::Json ClientPluginManager::toolLocalJson(
    std::string_view toolName,
    std::string_view argsJson,
    std::string_view resultText,
    bool             finished,
    bool             error,
    int              width
) {
    // 参数与结果保持原文文本 (`argsJson` / `resultText`): 生成函数与 kit 都按文本读
    Json tool     = Json::object();
    tool["name"]   = toolName;
    tool["args"]   = argsJson;
    tool["result"] = resultText;
    tool["width"]  = width;
    tool["state"]  = !finished ? "running" : (error ? "error" : "finished");
    return tool;
}

void ClientPluginManager::publishUiContentSnapshot() {
    auto snapshot = std::make_shared<ClientUiSnapshot>();
    snapshot->entries.reserve(uiContent_.entries().size());
    for (const auto& [id, entry] : uiContent_.entries()) {
        (void)id;
        const std::string shortId  = shortUiIdOf(uiInstancePluginId(entry.plugin), entry.id);
        const auto        cachedIt = uiContentEntryCache_.find(entry.id);
        if (cachedIt != uiContentEntryCache_.end() && cachedIt->second != nullptr) {
            const ClientUiEntryView& old = *cachedIt->second;
            if (old.plugin == entry.plugin && old.shortId == shortId && old.type == entry.type
                && old.dataJson == entry.dataJson && old.order == entry.order
                && old.seq == entry.seq) {
                // 声明项没变：复用上次发布的条目（不重建也不拷字符串）
                snapshot->entries.push_back(cachedIt->second);
                continue;
            }
        }
        auto view      = std::make_shared<ClientUiEntryView>();
        view->plugin   = entry.plugin;
        view->id       = entry.id;
        view->shortId  = shortId;
        view->type     = entry.type;
        view->dataJson = entry.dataJson;
        view->order    = entry.order;
        view->seq      = entry.seq;
        uiContentEntryCache_[entry.id] = view;
        snapshot->entries.push_back(std::move(view));
    }
    std::sort(
        snapshot->entries.begin(),
        snapshot->entries.end(),
        [](const auto& a, const auto& b) {
            if (a->type != b->type) {
                return a->type < b->type;
            }
            if (a->order != b->order) {
                return a->order < b->order;
            }
            return a->seq < b->seq;
        }
    );
    snapshot->contents.reserve(uiContent_.contents().size());
    for (const auto& [fullId, content] : uiContent_.contents()) {
        (void)fullId;
        // 求值与解析走内容运行时（按 rev 与它引用到的值记忆化）：同版本、同值的多次
        // 快照拿到同一个文档对象，界面可以拿指针比"变没变"，也不必逐帧解析文本。
        // 工具行内容不在这里（它按 (调用, 折叠/展开) 生成，结果不进快照）。
        std::shared_ptr<const pluginxx::ui::Document> document;
        const std::uint64_t callsBefore
            = uiContentPipeline_ ? uiContentPipeline_->calls() : 0;
        if (!content.lastJson.empty() && usesUiRuntime(content)) {
            const UiScope scope = UiScope::content(
                content.plugin,
                content.id,
                content.slot,
                content.title,
                dataOfContent(content),
                content.order
            );
            if (const auto* entry = uiRuntime().cachedEntryOf(content.slot, fullId)) {
                document = uiRuntime().render(*entry, &scope.shared());
            }
        }
        const auto cachedIt = uiContentViewCache_.find(fullId);
        if (cachedIt != uiContentViewCache_.end() && cachedIt->second.valid
            && cachedIt->second.view != nullptr) {
            const ClientUiContentView& old = *cachedIt->second.view;
            // 元数据、版本与文档对象都没变：复用上次发布的不可变条目，
            // 不重建也不拷字符串
            if (old.plugin == content.plugin && old.fullId == content.fullId
                && old.id == content.id && old.slot == content.slot
                && old.title == content.title && old.depict == content.depict
                && old.depsJson == content.depsJson && old.order == content.order
                && old.rev == content.rev && old.seq == content.seq
                && old.hasResult == content.hasResult && old.data == content.lastData
                && cachedIt->second.document == document) {
                snapshot->contents.push_back(cachedIt->second.view);
                continue;
            }
        }
        auto view       = std::make_shared<ClientUiContentView>();
        view->plugin    = content.plugin;
        view->fullId    = content.fullId;
        view->id        = content.id;
        view->slot      = content.slot;
        view->title     = content.title;
        view->depict    = content.depict;
        view->depsJson  = content.depsJson;
        view->order     = content.order;
        view->rev       = content.rev;
        view->seq       = content.seq;
        view->hasResult = content.hasResult;
        view->json      = content.lastJson;
        view->data      = content.lastData;
        if (!content.lastJson.empty()) {
            view->document = document;
            const bool sameDocument = cachedIt != uiContentViewCache_.end()
                                      && cachedIt->second.valid
                                      && cachedIt->second.document == document
                                      && cachedIt->second.view != nullptr;
            if (sameDocument) {
                // 文档没变（只是元数据变了）：沿用上次的求值文本、动画标记与文档版本，
                // 不为没变的内容再算一遍
                view->json            = cachedIt->second.view->json;
                view->hasAnimation    = cachedIt->second.view->hasAnimation;
                view->documentVersion = cachedIt->second.view->documentVersion;
            } else {
                view->documentVersion = ++uiContentDocumentSerial_;
                view->hasAnimation
                    = document != nullptr && pluginxx::ui::runsAnimation(*document);
                // 求值文本：管线这次真的重算了才拿得到（与原文相同时为空，保留原文本）
                const bool recomputed = uiContentPipeline_ != nullptr
                                        && uiContentPipeline_->calls() != callsBefore;
                if (recomputed && !uiContentPipeline_->resolvedText().empty()) {
                    view->json = uiContentPipeline_->resolvedText();
                }
            }
        }
        CachedContentView cached;
        cached.valid    = true;
        cached.document = document;
        cached.view     = view;
        uiContentViewCache_[std::string{fullId}] = std::move(cached);
        snapshot->contents.push_back(std::move(view));
    }
    // 丢掉已不在注册表里的缓存条目（内容撤销 / 插件卸载）
    for (auto it = uiContentViewCache_.begin(); it != uiContentViewCache_.end();) {
        if (uiContent_.contents().find(it->first) == uiContent_.contents().end()) {
            it = uiContentViewCache_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = uiContentEntryCache_.begin(); it != uiContentEntryCache_.end();) {
        if (uiContent_.entries().find(it->first) == uiContent_.entries().end()) {
            it = uiContentEntryCache_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(
        snapshot->contents.begin(),
        snapshot->contents.end(),
        [](const auto& a, const auto& b) {
            if (a->slot != b->slot) {
                return a->slot < b->slot;
            }
            if (a->order != b->order) {
                return a->order < b->order;
            }
            return a->seq < b->seq;
        }
    );
    snapshot->slots.reserve(uiContent_.pluginSlots().size());
    for (const auto& [id, slot] : uiContent_.pluginSlots()) {
        (void)id;
        const auto cachedIt = uiContentSlotCache_.find(slot.id);
        if (cachedIt != uiContentSlotCache_.end() && cachedIt->second != nullptr
            && cachedIt->second->plugin == slot.plugin && cachedIt->second->kind == slot.kind
            && cachedIt->second->seq == slot.seq) {
            snapshot->slots.push_back(cachedIt->second);
            continue;
        }
        auto view    = std::make_shared<ClientUiSlotView>();
        view->plugin = slot.plugin;
        view->id     = slot.id;
        view->kind   = slot.kind;
        view->seq    = slot.seq;
        uiContentSlotCache_[slot.id] = view;
        snapshot->slots.push_back(std::move(view));
    }
    for (auto it = uiContentSlotCache_.begin(); it != uiContentSlotCache_.end();) {
        if (uiContent_.pluginSlots().find(it->first) == uiContent_.pluginSlots().end()) {
            it = uiContentSlotCache_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(
        snapshot->slots.begin(),
        snapshot->slots.end(),
        [](const auto& a, const auto& b) { return a->seq < b->seq; }
    );
    // 建好查找表：界面线程按 (插槽, 短名) / 全名查内容时不再逐项扫描
    snapshot->buildContentIndex();
    {
        std::lock_guard<std::mutex> lock(uiContentMutex_);
        uiContentSnapshot_ = std::move(snapshot);
    }
}

// =====================================================================
// 声明项
// =====================================================================

int32_t ClientPluginManager::registerUiEntry(
    ClientPluginInstance*      inst,
    const PluginxxUiEntrySpec* spec
) {
    if (!inst || !spec) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      type     = uiSlotCatalog_.fullName(viewToStr(spec->type));
    if (!uiSlotCatalog_.contains(type)) {
        XX_LOGW("[client_plugin] `{}` register_ui_item: unknown slot `{}`", inst->name, type);
        return PLUGINXX_RESULT_ERR_NOT_DECLARED;
    }
    const std::string fullId = fullUiIdOf(pluginId, viewToStr(spec->item_id));
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    const std::string dataJson = viewToStr(spec->data_json);
    if (!dataJson.empty() && !parseSafe(dataJson).is_object()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string shortId = shortUiIdOf(pluginId, fullId);
    auto              it      = uiContent_.entries().find(fullId);
    if (it != uiContent_.entries().end()) {
        // 替换: 位置信息可以换, 注册顺序保留 (界面上的次序不跳)
        it->second.type     = type;
        it->second.dataJson = dataJson.empty() ? std::string{"{}"} : dataJson;
        it->second.order    = spec->order;
        it->second.rev += 1;
    } else {
        pluginxx::host::UiEntry entry;
        entry.plugin   = inst->name;
        entry.pluginId = std::string{pluginId};
        entry.id       = shortId.empty() ? fullId : fullId;
        entry.type     = type;
        entry.dataJson = dataJson.empty() ? std::string{"{}"} : dataJson;
        entry.order    = spec->order;
        entry.seq      = uiContent_.nextEntrySeq();
        uiContent_.entries().emplace(fullId, std::move(entry));
    }
    publishUiContentSnapshot();
    // 有新位置了: 让它的内容按当前变量生成一次 (没有内容时什么也不做)
    requestUiContent(fullId);
    // 工具行的位置信息 (data.tool / data.displayName) 变了, 同步一次渲染器
    syncToolContentRenderer(inst, fullId);
    return PLUGINXX_RESULT_OK;
}

int32_t ClientPluginManager::unregisterUiEntry(
    ClientPluginInstance* inst,
    std::string_view      itemId
) {
    if (!inst || itemId.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), itemId);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    if (uiContent_.entries().erase(fullId) == 0) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    publishUiContentSnapshot();
    return PLUGINXX_RESULT_OK;
}

std::string ClientPluginManager::listUiEntries(ClientPluginInstance* inst) const {
    return uiContent_.entriesJson(inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

// =====================================================================
// 内容
// =====================================================================

int32_t ClientPluginManager::registerUiContent(
    ClientPluginInstance*        inst,
    const PluginxxUiContentSpec* spec
) {    if (!inst || !spec || !spec->generate) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      id       = viewToStr(spec->id);
    if (id.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string fullId = fullUiIdOf(pluginId, id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    // 插槽: 目录里的, 或插件自己声明过的
    std::string slot = uiSlotCatalog_.fullName(viewToStr(spec->slot));
    if (!uiSlotCatalog_.contains(slot)
        && uiContent_.pluginSlots().find(slot) == uiContent_.pluginSlots().end()) {
        XX_LOGW("[client_plugin] `{}` register_ui_content: unknown slot `{}`", inst->name, slot);
        return PLUGINXX_RESULT_ERR_NOT_DECLARED;
    }
    // 依赖: 生成时要读的广播 id（框架的 `deps_json`）。
    // 对端 / 本端插件可能稍后才声明这条广播，因此"登记表里还没有"只记一条警告，
    // 不拒绝注册；真读不到值时生成上下文里是 `null`。
    const std::string        depsJson = viewToStr(spec->deps_json);
    if (!depsJson.empty()) {
        const Json parsed = parseSafe(depsJson);
        if (!parsed.is_array()) {
            return PLUGINXX_RESULT_ERR_ARG;
        }
        for (const auto& dep : parsed) {
            if (!dep.is_string()) {
                return PLUGINXX_RESULT_ERR_ARG;
            }
            const std::string name = dep.get<std::string>();
            if (name.empty()) {
                return PLUGINXX_RESULT_ERR_ARG;
            }
            if (broadcasts() && !broadcasts()->declares(name)) {
                XX_LOGW(
                    "[client_plugin] `{}` register_ui_content: broadcast `{}` not declared yet",
                    inst->name,
                    name
                );
            }
        }
    }
    const std::string shortId = shortUiIdOf(pluginId, fullId);
    auto              it      = uiContent_.contents().find(fullId);
    if (it != uiContent_.contents().end()) {
        pluginxx::host::UiContent& content = it->second;
        content.slot        = slot;
        content.title       = viewToStr(spec->title);
        content.depict      = viewToStr(spec->depict);
        content.routesJson  = viewToStr(spec->routes_json);
        content.depsJson    = depsJson.empty() ? std::string{"[]"} : depsJson;
        content.order       = spec->order;
        content.minIntervalMs = spec->min_interval_ms;
        content.spec        = *spec;
    } else {
        pluginxx::host::UiContent content;
        content.plugin       = inst->name;
        content.pluginId     = std::string{pluginId};
        content.id           = shortId;
        content.fullId       = fullId;
        content.slot         = slot;
        content.title        = viewToStr(spec->title);
        content.depict       = viewToStr(spec->depict);
        content.routesJson   = viewToStr(spec->routes_json);
        content.depsJson     = depsJson.empty() ? std::string{"[]"} : depsJson;
        content.order        = spec->order;
        content.minIntervalMs = spec->min_interval_ms;
        content.seq          = uiContent_.nextContentSeq();
        content.spec         = *spec;
        uiContent_.contents().emplace(fullId, std::move(content));
    }
    if (auto* content = uiContent_.findContent(fullId)) {
        if (usesUiRuntime(*content)) {
            // 注册交给运行时: 它会按串行与最短间隔发第一次请求。
            // 常驻位置（状态栏 / Info 段落 / 插件自建）此时就激活；面板要等界面
            // 挂上（attachUiSlot）才激活
            ensureUiRuntimeSlot(content->slot);
            uiRuntime().applyChange(
                pluginxx::ui::ContentChange::registered(runtimeRegistrationOf(*content))
            );
            scheduleUiPump();
        }
        refreshContentTopics(*content);
    }
    publishUiContentSnapshot();
    // 工具行内容: 接成按工具名的渲染器 (结果进按调用分键的缓存)
    syncToolContentRenderer(inst, fullId);
    if (uiAdapter_) {
        if (const auto* registered = uiContent_.findContent(fullId)) {
            uiAdapter_->onContentRegistered(registered->slot, registered->id, registered->title);
        }
    }
    return PLUGINXX_RESULT_OK;
}

int32_t ClientPluginManager::unregisterUiContent(
    ClientPluginInstance* inst,
    std::string_view      id
) {
    if (!inst || id.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    const auto*       content = uiContent_.findContent(fullId);
    const std::string slot    = content != nullptr ? content->slot : std::string{};
    const std::string shortId = content != nullptr ? content->id : std::string{};
    const bool        generated = content != nullptr && usesUiRuntime(*content);
    if (uiContent_.contents().erase(fullId) == 0) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    if (generated) {
        // 先让运行时撤掉注册（顺带退掉只有它需要的订阅），再重算远端需求
        uiRuntime().applyChange(pluginxx::ui::ContentChange::unregistered(slot, fullId));
    }
    forgetContentTopics(fullId);
    removeToolContentRenderer(fullId);
    publishUiContentSnapshot();
    if (uiAdapter_ && !slot.empty()) {
        uiAdapter_->onContentRemoved(slot, shortId);
    }
    return PLUGINXX_RESULT_OK;
}

int32_t ClientPluginManager::pushUiContent(
    ClientPluginInstance* inst,
    std::string_view      id,
    std::string_view      contentJson
) {
    if (!inst || id.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    if (uiContent_.findContent(fullId) == nullptr) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    if (!acceptUiJsonSize(contentJson, "push_ui_content", inst->name)) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const Json body = parseSafe(contentJson);
    if (!body.is_object()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    // 存结果并把解好的 JSON 直接交给运行时: 不再为了拼载荷把刚写下的
    // lastJson / lastData 文本重新解析一遍
    Json docJson;
    Json dataJson;
    if (!uiContent_.storeContentResult(fullId, contentJson, {}, &docJson, &dataJson)) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    if (auto* content = uiContent_.findContent(fullId)) {
        if (usesUiRuntime(*content)) {
            // 推来的内容也交给运行时: 快照里的文档从运行时的缓存出，
            // 否则推一次之后快照还是上一次的结果
            uiRuntime().applyChange(pluginxx::ui::ContentChange::result(
                content->slot,
                fullId,
                static_cast<std::uint64_t>(content->rev),
                std::move(docJson),
                std::move(dataJson)
            ));
        }
        refreshContentTopics(*content);
    }
    publishUiContentSnapshot();
    if (uiAdapter_) {
        if (const auto* content = uiContent_.findContent(fullId)) {
            uiAdapter_->onContentUpdated(content->slot, content->id);
        }
    }
    return PLUGINXX_RESULT_OK;
}

std::string ClientPluginManager::listUiContents(ClientPluginInstance* inst) const {
    return uiContent_.contentsJson(inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

int32_t ClientPluginManager::updateUiSlot(
    ClientPluginInstance* inst,
    std::string_view      slotRaw,
    std::string_view      idsJson
) {
    if (!inst || slotRaw.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string slot = uiSlotCatalog_.fullName(slotRaw);
    std::vector<std::string> wanted;
    if (!idsJson.empty()) {
        const Json parsed = parseSafe(idsJson);
        if (!parsed.is_array()) {
            return PLUGINXX_RESULT_ERR_ARG;
        }
        for (const auto& item : parsed) {
            if (item.is_string()) {
                wanted.push_back(item.get<std::string>());
            }
        }
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    std::vector<std::string> targets;
    for (const auto& [fullId, content] : uiContent_.contents()) {
        (void)fullId;
        if (content.pluginId != pluginId || content.slot != slot) {
            continue;
        }
        if (!wanted.empty()) {
            const bool hit = std::any_of(
                wanted.begin(),
                wanted.end(),
                [&](const std::string& want) { return want == content.id; }
            );
            if (!hit) {
                continue;
            }
        }
        targets.push_back(content.fullId);
    }
    for (const auto& fullId : targets) {
        // 插件明确要求更新: 面板没打开也照样生成一份（下次打开直接看到）
        requestUiContent(fullId, true);
    }
    return PLUGINXX_RESULT_OK;
}

// =====================================================================
// 插件自建插槽
// =====================================================================

int32_t ClientPluginManager::defineUiSlot(
    ClientPluginInstance*     inst,
    const PluginxxUiSlotSpec* spec
) {
    if (!inst || !spec) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      id       = viewToStr(spec->id);
    const std::string      own      = "plugin." + std::string{pluginId} + ".ui.";
    if (id.rfind(own, 0) != 0 || id.size() == own.size()) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    const std::string kind = viewToStr(spec->kind);
    if (kind != "insert" && kind != "replace") {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    auto it = uiContent_.pluginSlots().find(id);
    if (it != uiContent_.pluginSlots().end()) {
        if (it->second.pluginId != pluginId) {
            return PLUGINXX_RESULT_ERR_PERMISSION;
        }
        it->second.kind = kind;
    } else {
        pluginxx::host::UiSlot item;
        item.plugin   = inst->name;
        item.pluginId = std::string{pluginId};
        item.id       = id;
        item.kind     = kind;
        item.seq      = uiContent_.nextSlotSeq();
        uiContent_.pluginSlots().emplace(id, std::move(item));
    }
    publishUiContentSnapshot();
    return PLUGINXX_RESULT_OK;
}

int32_t ClientPluginManager::undefineUiSlot(
    ClientPluginInstance* inst,
    std::string_view      slot
) {
    if (!inst || slot.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    auto it = uiContent_.pluginSlots().find(slot);
    if (it == uiContent_.pluginSlots().end()) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    if (it->second.pluginId != uiInstancePluginId(inst->name)) {
        return PLUGINXX_RESULT_ERR_PERMISSION;
    }
    const std::string id = it->second.id;
    uiContent_.pluginSlots().erase(it);
    // 挂在这个插槽上的内容一起失效
    std::vector<std::pair<std::string, std::string>> removed; // (插槽, 短名)
    for (auto contentIt = uiContent_.contents().begin();
         contentIt != uiContent_.contents().end();) {
        if (contentIt->second.slot == id) {
            removed.emplace_back(contentIt->second.slot, contentIt->second.id);
            if (usesUiRuntime(contentIt->second)) {
                uiRuntime().applyChange(
                    pluginxx::ui::ContentChange::unregistered(id, contentIt->first)
                );
            }
            forgetContentTopics(contentIt->first);
            removeToolContentRenderer(contentIt->first);
            contentIt = uiContent_.contents().erase(contentIt);
        } else {
            ++contentIt;
        }
    }
    publishUiContentSnapshot();
    if (uiAdapter_) {
        for (const auto& [slotId, shortId] : removed) {
            uiAdapter_->onContentRemoved(slotId, shortId);
        }
    }
    return PLUGINXX_RESULT_OK;
}

std::string ClientPluginManager::listUiSlots(ClientPluginInstance* inst) const {
    return uiContent_.slotsJson(uiSlotCatalog_, inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

bool ClientPluginManager::requestUiContentRefresh(std::string_view fullId) {
    if (fullId.empty()) {
        return false;
    }
    // 先按快照确认内容存在 (任意线程读快照), 以免每次都往 io 线程投一条无用任务
    bool exists = false;
    if (auto snapshot = uiContentSnapshot()) {
        for (const auto& content : snapshot->contents) {
            if (content->fullId == fullId) {
                exists = true;
                break;
            }
        }
    }
    if (!exists) {
        return false;
    }
    auto              self = shared_from_this();
    const std::string id{fullId};
    asio::post(ioExecutor(), [self, id]() {
        // 调用方明确要一份: 面板没挂上也照样生成
        self->requestUiContent(id, true);
    });
    return true;
}

// =====================================================================
// 生成 (投递到插件执行线程; 界面永远不等)
// =====================================================================

void ClientPluginManager::requestUiContent(std::string_view fullId, bool explicitRequest) {
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr || !usesUiRuntime(*content)) {
        return;
    }
    // 面板没挂上时不自动生成: 注册与输入变化先记着，挂上时 activate 会按当前值
    // 请求一遍；主程序或插件明确要一份（刷新 / 要求更新）才马上发
    if (!explicitRequest && uiSlotNeedsMount(content->slot)
        && uiSlotAttachCounts_.find(std::string{content->slot}) == uiSlotAttachCounts_.end()) {
        return;
    }
    // 串行、只保留最新一份待发、最短间隔都在运行时里生效
    ensureUiRuntimeSlot(content->slot);
    uiRuntime().requestUpdate(content->slot, {std::string{fullId}});
    scheduleUiPump();
}

// =====================================================================
// 内容运行时 (共享库): 注册 / 激活 / 订阅 / 串行请求 / 最短间隔
// =====================================================================

pluginxx::ui::ContentRuntime& ClientPluginManager::uiRuntime() {
    if (uiRuntime_) {
        return *uiRuntime_;
    }
    if (!uiContentVariables_) {
        uiContentVariables_ = std::make_unique<UiContentVariables>(*this);
    }
    if (!uiContentPipeline_) {
        // 共享库的默认管线：换值位置 → 解析；求值后的文本由它留下（快照的 `json` 字段读它）
        uiContentPipeline_ = std::make_unique<pluginxx::ui::DefaultContentPipeline>(
            nullptr,
            [](std::string_view message) {
                XX_LOGW("[client_plugin] content binding: {}", message);
            }
        );
    }
    pluginxx::ui::ContentRuntime::Options options;
    // 位置形态: 本端没有“同一时刻只画一份”的取舍（画哪几份由界面按声明项决定），
    // 一律按 insert 处理，让每份注册过的内容都能生成
    options.slotOf = [](std::string_view) -> std::optional<pluginxx::ui::SlotInfo> {
        return pluginxx::ui::SlotInfo{"insert", true, false};
    };
    options.variables = uiContentVariables_.get();
    // 求值 + 解析：结果文档留给快照用，求值后的 JSON 文本也由它留下
    options.pipeline  = uiContentPipeline_.get();
    options.log       = [](std::string_view message) {
        XX_LOGD("[client_plugin] ui runtime: {}", message);
    };
    options.send = [this](const pluginxx::ui::ContentRequest& request) {
        if (dispatchUiGeneration(request.itemId)) {
            return;
        }
        // 没有可用的生成函数（插件已停用 / 内容刚被撤销）: 回一个失败把这次请求结束掉,
        // 否则运行时一直以为它在进行中, 之后再也不请求
        auto              self = shared_from_this();
        const std::string key{request.itemId};
        asio::post(ioExecutor(), [self, key]() {
            self->finishUiGeneration(key, {}, std::string{kUiGeneratorUnavailable});
        });
    };
    uiRuntime_ = std::make_unique<pluginxx::ui::ContentRuntime>(std::move(options));
    return *uiRuntime_;
}

void ClientPluginManager::ensureUiRuntimeSlot(std::string_view slot) {
    if (slot.empty() || uiRuntimeSlots_.find(slot) != uiRuntimeSlots_.end()) {
        return;
    }
    // 面板是挂上才生成的位置: 界面还没挂上就先不激活
    if (uiSlotNeedsMount(slot)
        && uiSlotAttachCounts_.find(std::string{slot}) == uiSlotAttachCounts_.end()) {
        return;
    }
    pluginxx::ui::ContentRuntime::ActivateRequest request;
    request.slot = std::string{slot};
    const std::string key{slot};
    uiRuntimeSlots_.emplace(key, uiRuntime().activate(request));
    // 值变化时运行时通知挂载点: 只有被通知到的位置才重画快照（见 onBroadcastChanged）
    uiSlotListeners_[key] = uiRuntime().addSlotListener(key, [this, key]() {
        if (uiValueNotifying_) {
            uiPendingSlots_.insert(key);
        }
    });
}

// =====================================================================
// 挂载 (界面打开 / 关闭)
// =====================================================================

void ClientPluginManager::attachUiSlot(std::string_view slot) {
    if (slot.empty()) {
        return;
    }
    auto              self = shared_from_this();
    const std::string key{slot};
    asio::post(ioExecutor(), [self, key]() { self->attachUiSlotOnIo(key); });
}

void ClientPluginManager::detachUiSlot(std::string_view slot) {
    if (slot.empty()) {
        return;
    }
    auto              self = shared_from_this();
    const std::string key{slot};
    asio::post(ioExecutor(), [self, key]() { self->detachUiSlotOnIo(key); });
}

void ClientPluginManager::attachUiSlotOnIo(std::string_view slot) {
    const std::string key{slot};
    int&              count = uiSlotAttachCounts_[key];
    ++count;
    if (count > 1) {
        return; // 已经有挂载点在画: 订阅与上一份内容都还在
    }
    // 第一次挂上: 激活位置（订阅 + 按当前值请插件生成一份）
    ensureUiRuntimeSlot(key);
}

void ClientPluginManager::detachUiSlotOnIo(std::string_view slot) {
    const std::string key{slot};
    const auto        it = uiSlotAttachCounts_.find(key);
    if (it == uiSlotAttachCounts_.end()) {
        return;
    }
    if (--it->second > 0) {
        return;
    }
    uiSlotAttachCounts_.erase(it);
    if (!uiSlotNeedsMount(key)) {
        return; // 注册即可生成的位置不受挂载影响
    }
    const auto slotIt = uiRuntimeSlots_.find(key);
    if (slotIt == uiRuntimeSlots_.end()) {
        return;
    }
    if (uiRuntime_) {
        // 取消激活: 退掉这个位置的订阅（上一份内容留在缓存里）
        uiRuntime_->deactivate(slotIt->second);
        const auto listenerIt = uiSlotListeners_.find(key);
        if (listenerIt != uiSlotListeners_.end()) {
            uiRuntime_->removeSlotListener(key, listenerIt->second);
            uiSlotListeners_.erase(listenerIt);
        }
    }
    uiRuntimeSlots_.erase(slotIt);
    uiPendingSlots_.erase(key);
}

void ClientPluginManager::scheduleUiPump() {
    if (!uiRuntime_) {
        return;
    }
    const std::int64_t due = uiRuntime_->nextDueInMs();
    if (due < 0) {
        return;
    }
    if (!uiPumpTimer_) {
        uiPumpTimer_ = std::make_shared<asio::steady_timer>(ioExecutor());
    }
    uiPumpTimer_->expires_after(std::chrono::milliseconds(due));
    // 弱引用: 定时器还没到点时管理器可以正常销毁
    std::weak_ptr<ClientPluginManager> weak = weak_from_this();
    uiPumpTimer_->async_wait([weak](const std::error_code& ec) {
        if (ec) {
            return;
        }
        auto self = weak.lock();
        if (!self || !self->uiRuntime_) {
            return;
        }
        self->uiRuntime_->pump();
        self->scheduleUiPump();
    });
}

bool ClientPluginManager::dispatchUiGeneration(std::string_view fullId) {
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr || !usesUiRuntime(*content)) {
        return false;
    }
    auto inst = find(content->plugin);
    if (!inst || !inst->enabled) {
        return false;
    }
    const std::string contextJson = clientUiContextJson(*content);
    auto generate  = content->spec.generate;
    void* userData = content->spec.user_data;
    auto  self     = shared_from_this();
    const std::string key{fullId};
    // 一次生成的共享状态: 同步的 notify、晚到的 notify、异常与非空 error_out 都经它收尾,
    // 只有第一次生效 (见共享库 ui_generate.h)
    auto state    = std::make_shared<pluginxx::host::UiGenerateState>();
    state->finish = [self, key](int32_t status, std::string_view payload) {
        std::string text{payload};
        std::string error;
        if (status != PLUGINXX_OPERATOR_OK) {
            error = text.empty() ? std::string{"the generate function reported a failure"} : text;
            text.clear();
        } else if (text.empty()) {
            error = "the generate function answered nothing";
        }
        asio::post(
            self->ioExecutor(),
            [self, key, text = std::move(text), error = std::move(error)]() {
                self->finishUiGeneration(key, text, error);
            }
        );
    };
    const auto host = inst->hostView();
    // 投不到插件执行线程时返回 false, 调用方 (uiRuntime 的 options.send) 会按失败收尾
    return pluginxx::dispatchToPlugin(
        inst,
        "client ui content " + key,
        [host, generate, userData, contextJson, state]() {
            pluginxx::host::runUiGenerate(
                generate,
                host,
                userData,
                contextJson,
                state,
                &pluginxx::hostMemoryFree
            );
        }
    );
}

void ClientPluginManager::finishUiGeneration(
    std::string fullId,
    std::string jsonText,
    std::string error
) {
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr) {
        // 内容已经撤销: 运行时那边的注册也一起撤了, 不需要再收尾
        return;
    }
    const std::string slot    = content->slot;
    const std::string shortId = content->id;
    const std::string plugin  = content->plugin;
    if (error == kUiGeneratorUnavailable) {
        // 插件停用中 / 内容刚被撤销: 只结束这次请求，不动注册表（撤销由 detach 统一做）
        uiRuntime().applyChange(pluginxx::ui::ContentChange::failure(slot, fullId, error));
        scheduleUiPump();
        return;
    }
    if (!error.empty()) {
        XX_LOGW(
            "[client_plugin] `{}` content `{}` failed to generate: {}",
            plugin,
            fullId,
            error
        );
        // 失败保留上一份内容, 只推进版本号让界面知道试过了
        uiContent_.storeContentResult(fullId, {}, error);
        uiRuntime().applyChange(pluginxx::ui::ContentChange::failure(slot, fullId, error));
        scheduleUiPump();
        return;
    }
    if (!acceptUiJsonSize(jsonText, "ui content", plugin)) {
        // 超限按"这一份不采用"处理: 保留上一份内容, 不让它进快照
        uiRuntime().applyChange(pluginxx::ui::ContentChange::failure(
            slot,
            fullId,
            "content too large"
        ));
        scheduleUiPump();
        return;
    }
    // 写注册表（升 rev、存原文）并拿回解好的那份文档 JSON: 一次解析，
    // 不再为了拼载荷与再解一遍 `lastJson`（结果直接交运行时）
    Json docJson;
    Json dataJson;
    if (!uiContent_.storeContentResult(fullId, jsonText, {}, &docJson, &dataJson)) {
        return;
    }
    content = uiContent_.findContent(fullId);
    if (content == nullptr) {
        return;
    }
    // 运行时也收下这一次结果: 它自己记串行状态与“已处理到哪一版”
    // （版本用注册表里刚更新过的 `rev`: 两者对同一份内容单调递增）
    uiRuntime().applyChange(pluginxx::ui::ContentChange::result(
        slot,
        fullId,
        static_cast<std::uint64_t>(content->rev),
        std::move(docJson),
        std::move(dataJson)
    ));
    // 文档变了: 绑定集合与远端需求跟着变
    refreshContentTopics(*content);
    publishUiContentSnapshot();
    if (uiAdapter_) {
        uiAdapter_->onContentUpdated(slot, shortId);
    }
    scheduleUiPump();
}

/// 停用 / 卸载: 声明项、内容与自建插槽一起撤销
void ClientPluginManager::detachUiContent(std::string_view instanceName) {
    std::vector<std::pair<std::string, std::string>> removed; // (插槽, 短名)
    for (auto it = uiContent_.contents().begin(); it != uiContent_.contents().end();) {
        if (it->second.plugin == instanceName) {
            removed.emplace_back(it->second.slot, it->second.id);
            forgetContentTopics(it->first);
            removeToolContentRenderer(it->first);
            it = uiContent_.contents().erase(it);
        } else {
            ++it;
        }
    }
    // 运行时那边按插件一次撤掉（它的注册、待发与订阅）；没有内容时不必建它
    if (uiRuntime_) {
        uiRuntime_->applyChange(pluginxx::ui::ContentChange::pluginDetached(
            std::string{instanceName}
        ));
    }
    uiContent_.detachOwner(instanceName);
    publishUiContentSnapshot();
    if (uiAdapter_) {
        for (const auto& [slot, shortId] : removed) {
            uiAdapter_->onContentRemoved(slot, shortId);
        }
    }
}

// =====================================================================
// 工具行内容: 注册一份内容 → 按 (调用, 折叠/展开) 各生成一份
// =====================================================================

int ClientPluginManager::registerBuiltinToolContent(
    std::string_view     toolName,
    std::string_view     displayName,
    ClientToolRowContent content
) {
    if (toolName.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string fullId = fullUiIdOf(kBuiltinRendererOwner, toolName);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERR_ARG;
    }
    const std::string title
        = displayName.empty() ? std::string{toolName} : std::string{displayName};

    // 声明项: `agentxx.client.tool` 上的 {"tool":"…","displayName":"…"}
    Json data = Json::object();
    data["tool"]        = std::string{toolName};
    data["displayName"] = title;
    const std::string dataJson = data.dump();
    {
        auto it = uiContent_.entries().find(fullId);
        if (it != uiContent_.entries().end()) {
            it->second.type     = std::string{kClientUiSlotTool};
            it->second.dataJson = dataJson;
            it->second.rev += 1;
        } else {
            pluginxx::host::UiEntry entry;
            entry.plugin   = std::string{kBuiltinRendererOwner};
            entry.pluginId = std::string{kBuiltinRendererOwner};
            entry.id       = fullId;
            entry.type     = std::string{kClientUiSlotTool};
            entry.dataJson = dataJson;
            entry.seq      = uiContent_.nextEntrySeq();
            uiContent_.entries().emplace(fullId, std::move(entry));
        }
    }

    // 内容: 生成函数留空 (主程序在 client io 线程同步算), 不声明依赖
    // (这次调用的数据全在 `args.tool` 里)
    const std::string        depsJson = "[]";
    {
        auto it = uiContent_.contents().find(fullId);
        if (it != uiContent_.contents().end()) {
            it->second.slot  = std::string{kClientUiSlotTool};
            it->second.title = title;
            it->second.depsJson = depsJson;
            it->second.rev += 1;
        } else {
            pluginxx::host::UiContent entry;
            entry.plugin   = std::string{kBuiltinRendererOwner};
            entry.pluginId = std::string{kBuiltinRendererOwner};
            entry.id       = std::string{toolName};
            entry.fullId   = fullId;
            entry.slot     = std::string{kClientUiSlotTool};
            entry.title    = title;
            entry.depsJson = depsJson;
            entry.seq      = uiContent_.nextContentSeq();
            uiContent_.contents().emplace(fullId, std::move(entry));
        }
    }

    builtinToolRows_[fullId] = std::move(content);
    publishUiContentSnapshot();
    // 接成按工具名的渲染器 (内容同步算, 不投递到插件线程)
    syncToolContentRenderer(nullptr, fullId);
    if (uiAdapter_) {
        if (const auto* registered = uiContent_.findContent(fullId)) {
            uiAdapter_->onContentRegistered(registered->slot, registered->id, registered->title);
        }
    }
    return PLUGINXX_RESULT_OK;
}

void ClientPluginManager::syncToolContentRenderer(
    ClientPluginInstance* inst,
    std::string_view      fullId
) {
    if (fullId.empty()) {
        return;
    }
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr || content->slot != kClientUiSlotTool) {
        removeToolContentRenderer(fullId);
        return;
    }
    // `inst` 为空 = 主程序内置工具行 (无实例与租约, 内容由 `builtinToolRows_` 同步算)
    const bool builtin = (inst == nullptr);
    const auto rowIt   = builtinToolRows_.find(fullId);
    const bool hasRow  = builtin && rowIt != builtinToolRows_.end();
    if (!hasRow && content->spec.generate == nullptr) {
        removeToolContentRenderer(fullId);
        return;
    }
    // 工具名与显示名在声明项的 data 里 ({"tool":"…","displayName":"…"})
    std::string toolName;
    std::string displayName;
    if (const auto entryIt = uiContent_.entries().find(fullId);
        entryIt != uiContent_.entries().end()) {
        const Json data = parseSafe(entryIt->second.dataJson);
        if (data.is_object()) {
            toolName    = data.value("tool", std::string{});
            displayName = data.value("displayName", std::string{});
        }
    }
    if (toolName.empty()) {
        XX_LOGW(
            "[client_plugin] tool content `{}` ignored: its declaration item needs "
            "{{\"tool\":\"…\"}}",
            content->id
        );
        return;
    }
    // 适配数据按全名复用 (内容撤销后不释放: 已投递的生成回调还会读它)
    auto& bound = toolContentBindings_[std::string{fullId}];
    if (!bound) {
        bound = std::make_shared<ClientToolContentBinding>();
    }
    if (bound->lease) {
        bound->lease->alive.store(false, std::memory_order_release);
    }
    bound->manager         = this;
    bound->plugin          = builtin ? std::string{kBuiltinRendererOwner} : inst->name;
    bound->toolName        = toolName;
    bound->displayName     = displayName.empty() ? toolName : displayName;
    bound->deps            = content->inputs();
    bound->row             = hasRow ? rowIt->second : ClientToolRowContent{};
    bound->generate        = builtin ? nullptr : content->spec.generate;
    bound->generateUd      = builtin ? nullptr : content->spec.user_data;
    bound->hostView        = builtin ? nullptr : inst->hostView();
    bound->lease           = builtin ? nullptr : std::make_shared<ClientToolRendererLease>();
    if (bound->lease) {
        bound->lease->instance = inst->self;
    }
    bound->active.store(true, std::memory_order_release);

    ClientToolRenderReg reg;
    reg.plugin      = bound->plugin;
    reg.toolName    = toolName;
    reg.displayName = bound->displayName;
    reg.binding     = bound;
    {
        std::lock_guard<std::mutex> lock(uiMutex_);
        auto                        cur      = std::make_shared<ClientUiRegistry>(*uiRegistry_);
        bool                        replaced = false;
        for (auto& r : cur->toolRenderers) {
            if (r.plugin == reg.plugin && r.toolName == toolName) {
                // 后注册的生效
                if (r.binding && r.binding->lease) {
                    r.binding->lease->alive.store(false, std::memory_order_release);
                }
                r        = reg;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            cur->toolRenderers.push_back(reg);
        }
        uiRegistry_ = std::move(cur);
    }
}

void ClientPluginManager::removeToolContentRenderer(std::string_view fullId) {
    const auto it = toolContentBindings_.find(std::string{fullId});
    if (it == toolContentBindings_.end() || !it->second) {
        return;
    }
    const auto& binding = it->second;
    if (!binding->active.exchange(false, std::memory_order_acq_rel)) {
        return; // 已经摘过了
    }
    if (binding->lease) {
        binding->lease->alive.store(false, std::memory_order_release);
    }
    void* const                 raw = binding.get();
    std::lock_guard<std::mutex> lock(uiMutex_);
    auto                        cur = std::make_shared<ClientUiRegistry>(*uiRegistry_);
    cur->toolRenderers.erase(
        std::remove_if(
            cur->toolRenderers.begin(),
            cur->toolRenderers.end(),
            [raw](const ClientToolRenderReg& r) { return r.binding.get() == raw; }
        ),
        cur->toolRenderers.end()
    );
    uiRegistry_ = std::move(cur);
}

int32_t ClientPluginManager::toolContentRender(
    void*                        user_data,
    const ClientToolRenderInput* input,
    const PluginxxOperatorNotify* notify,
    PluginxxString*              error_out,
    bool                         summary
) {
    auto* binding = static_cast<ClientToolContentBinding*>(user_data);
    if (binding == nullptr || binding->manager == nullptr || binding->generate == nullptr
        || !binding->active.load(std::memory_order_acquire)) {
        pluginxx::setTableOpError(error_out, "tool content renderer is not registered");
        return AGENTXX_RESULT_ERR_STATE;
    }
    if (input == nullptr || notify == nullptr || notify->done == nullptr) {
        pluginxx::setTableOpError(error_out, "tool content renderer needs input and notify");
        return AGENTXX_RESULT_ERR_ARG;
    }
    ClientUiToolScope scope;
    scope.toolCallId = std::string{input->toolCallId};
    scope.toolName   = std::string{input->toolName};
    scope.argsJson   = std::string{input->argsJson};
    scope.resultText = std::string{input->resultText};
    scope.width      = input->maxWidth;
    scope.finished   = input->finished;
    scope.error      = input->error;
    scope.summary    = summary;
    const std::string contextJson = binding->manager->toolUiContextJson(*binding, scope);

    auto*                   state = new ToolContentDoneState();
    state->outer                  = *notify;
    auto                    called = state->called;
    PluginxxOperatorNotify  forward{&ClientPluginManager::toolContentDone, state};
    const PluginxxStringView ctxView{contextJson.data(), static_cast<uint64_t>(contextJson.size())};
    PluginxxString          error{nullptr, 0};
    try {
        binding->generate(binding->hostView, &ctxView, binding->generateUd, &forward, &error);
    } catch (const std::exception& e) {
        pluginxx::setTableOpError(error_out, e.what());
        if (!called->load(std::memory_order_acquire)) {
            delete state;
        }
        return AGENTXX_RESULT_ERR_INTERNAL;
    } catch (...) {
        pluginxx::setTableOpError(error_out, "the generate function threw");
        if (!called->load(std::memory_order_acquire)) {
            delete state;
        }
        return AGENTXX_RESULT_ERR_INTERNAL;
    }
    if (error.data != nullptr) {
        const std::string reason{error.data, static_cast<size_t>(error.size)};
        pluginxx::hostMemoryFree(error.data);
        pluginxx::setTableOpError(error_out, reason);
        if (!called->load(std::memory_order_acquire)) {
            delete state;
        }
        return AGENTXX_RESULT_ERR_INTERNAL;
    }
    return PLUGINXX_RESULT_OK;
}

void PLUGINXX_CALL ClientPluginManager::toolContentDone(
    void*                     user_data,
    int32_t                   status,
    const PluginxxStringView* payload
) {
    std::unique_ptr<ToolContentDoneState> state{static_cast<ToolContentDoneState*>(user_data)};
    if (!state) {
        return;
    }
    state->called->store(true, std::memory_order_release);
    // 原文交给 client io 线程: 那里按 `local.tool` 求值（静态生成器也能写绑定）
    // 再折成折叠头一行 / 展开体块数组
    std::string text;
    if (status == PLUGINXX_OPERATOR_OK && payload != nullptr && payload->data != nullptr) {
        text.assign(payload->data, static_cast<size_t>(payload->size));
    }
    const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
    if (state->outer.done != nullptr) {
        state->outer.done(state->outer.host_ud, status, &view);
    }
}

} // namespace plugin
} // namespace agentxx
