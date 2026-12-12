#include "agentxx/plugin/client_plugin_manager.h"

#include "client_plugin_ui_binding.h"

#include "agentxx/plugin/api/agentxx_ui_blocks.g.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/client_ui_content.h"
#include "asio/post.hpp"
#include "pluginxx/api/ui.h"
#include "pluginxx/host/table_op.h"
#include "pluginxx/host/ui_content.h"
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
std::string fullUiIdOf(std::string_view pluginId, std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    if (raw.rfind("plugin.", 0) == 0) {
        const std::string own = "plugin." + std::string{pluginId} + ".";
        if (raw.rfind(own, 0) != 0 || raw.size() == own.size()) {
            return {};
        }
        return std::string{raw};
    }
    return "plugin." + std::string{pluginId} + "." + std::string{raw};
}

/// 全名去掉 `plugin.<插件 id>.` 前缀
std::string shortUiIdOf(std::string_view pluginId, std::string_view full) {
    const std::string own = "plugin." + std::string{pluginId} + ".";
    if (full.rfind(own, 0) == 0) {
        return std::string{full.substr(own.size())};
    }
    return std::string{full};
}

/// 一次生成完成的等待者 (插件调用 notify 时释放)
struct GenerateWaiter {
    std::function<void(int32_t, std::string_view)> finish;
};

/// 生成完成通知: 只负责取出文本并收尾 (不做注册表写入)
void PLUGINXX_CALL generateDoneTrampoline(
    void*                     ud,
    int32_t                   status,
    const PluginxxStringView* payload
) {
    std::unique_ptr<GenerateWaiter> waiter{static_cast<GenerateWaiter*>(ud)};
    if (!waiter) {
        return;
    }
    const std::string_view text = (payload && payload->data)
                                      ? std::string_view{
                                            payload->data,
                                            static_cast<size_t>(payload->size)
                                        }
                                      : std::string_view{};
    if (waiter->finish) {
        waiter->finish(status, text);
    }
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
    bool                               summary = false;
    std::shared_ptr<std::atomic<bool>> called  = std::make_shared<std::atomic<bool>>(false);
};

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

const ClientUiContentView* ClientUiSnapshot::contentOf(
    std::string_view slot,
    std::string_view id
) const {
    for (const auto& content : contents) {
        if (content.slot == slot && content.id == id) {
            return &content;
        }
    }
    return nullptr;
}

std::vector<const ClientUiContentView*> ClientUiSnapshot::contentsOn(std::string_view slot) const {
    std::vector<const ClientUiContentView*> out;
    for (const auto& content : contents) {
        if (content.slot == slot) {
            out.push_back(&content);
        }
    }
    return out;
}

const ClientUiEntryView* ClientUiSnapshot::entryOf(
    std::string_view type,
    std::string_view shortId
) const {
    for (const auto& entry : entries) {
        if (entry.type == type && entry.shortId == shortId) {
            return &entry;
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

/// 内容里有没有正在跑的加载动画（`Spinner` 的 `active`、`Collapse.loading`）
///
/// 界面线程按它决定要不要按帧重绘；只看解析后的块树，不受 JSON 文本格式影响。
/// 容器范围（子块 / 列表项自定义内容 / 列表头尾 / 工具条 / 插槽回退块 / 客户端块
/// 字段）与求值一致，实现在 `client_plugin_ui_binding.h`，四处界面共用。
bool hasAnimationBlock(const Json& node) {
    return agentxx::plugin::ui::hasUiAnimation(node);
}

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

void ClientPluginManager::retainRemoteTopics(const std::vector<std::string>& topics) {
    for (const auto& id : topics) {
        if (!id.empty()) {
            ++watchDemand_[id];
        }
    }
    syncBroadcastWatch();
}

void ClientPluginManager::releaseRemoteTopics(const std::vector<std::string>& topics) {
    for (const auto& id : topics) {
        const auto it = watchDemand_.find(id);
        if (it == watchDemand_.end()) {
            continue;
        }
        if (--it->second <= 0) {
            watchDemand_.erase(it);
        }
    }
    syncBroadcastWatch();
}

void ClientPluginManager::syncBroadcastWatch() {
    if (!uiAdapter_) {
        return;
    }
    auto registry = broadcasts();
    std::vector<std::string> watch;
    std::vector<std::string> unwatch;
    for (const auto& [id, count] : watchDemand_) {
        if (count <= 0 || watchSent_.contains(id)) {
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
        const auto demand = watchDemand_.find(*it);
        if (demand == watchDemand_.end() || demand->second <= 0) {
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
    // 生成输入: 注册时声明要读的广播 id (框架的 `deps_json`, kit 由 `broadcasts` 表生成)
    appendTopics(topics.input, content.deps);
    // 绑定: 最近一份 JSON 的 `broadcasts` 表 (= 全部) 与其中会触发重算的部分 (= live)
    if (!content.lastJson.empty()) {
        const auto collected = ui::topicsOfDocument(content.lastJson);
        appendTopics(topics.all, collected.all);
        appendTopics(topics.live, collected.live);
    }
    // 生成输入虽然不靠 `follow` 控制触发, 但值变化要能让插件重算, 也算进 all
    appendTopics(topics.all, topics.input);
    // 远端需求: 旧集合先退, 新集合再要（内容重新注册 / 推送后依赖可能变了）
    const auto old = contentTopics_.find(content.fullId);
    if (old != contentTopics_.end()) {
        releaseRemoteTopics(old->second.all);
    }
    contentTopics_[content.fullId] = std::move(topics);
    retainRemoteTopics(contentTopics_[content.fullId].all);
}

void ClientPluginManager::forgetContentTopics(std::string_view fullId) {
    const auto it = contentTopics_.find(fullId);
    if (it == contentTopics_.end()) {
        return;
    }
    const auto topics = it->second;
    contentTopics_.erase(it);
    releaseRemoteTopics(topics.all);
}

std::string ClientPluginManager::clientUiContextJson(const pluginxx::host::UiContent& content) {
    Json ctx = Json::object();
    for (const auto& dep : content.deps) {
        const auto value = uiVariables().read(dep);
        ctx[dep]         = value ? *value : Json{};
    }
    ctx["local"] = UiScope::content(
                        content.plugin,
                        content.id,
                        content.slot,
                        content.title,
                        dataOfContent(content),
                        content.order
    )
                        .toJson();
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
    // 参数与结果保持原文文本 (`argsJson` / `resultText`): 生成函数与 kit 都按文本读
    Json tool = Json::object();
    tool["name"]   = scope.toolName;
    tool["args"]   = scope.argsJson;
    tool["result"] = scope.resultText;
    tool["width"]  = scope.width;
    tool["state"]  = !scope.finished ? "running" : (scope.error ? "error" : "finished");
    ctx["local"] = UiScope::tool(binding.plugin, scope.toolCallId, scope.summary ? "summary" : "body",
                                  std::move(tool), Json::object())
                        .toJson();
    return ctx.dump();
}

void ClientPluginManager::publishUiContentSnapshot() {
    auto snapshot = std::make_shared<ClientUiSnapshot>();
    snapshot->entries.reserve(uiContent_.entries().size());
    for (const auto& [id, entry] : uiContent_.entries()) {
        (void)id;
        ClientUiEntryView view;
        view.plugin   = entry.plugin;
        view.id       = entry.id;
        view.shortId  = shortUiIdOf(uiInstancePluginId(entry.plugin), entry.id);
        view.type     = entry.type;
        view.dataJson = entry.dataJson;
        view.order    = entry.order;
        view.seq      = entry.seq;
        snapshot->entries.push_back(std::move(view));
    }
    std::sort(
        snapshot->entries.begin(),
        snapshot->entries.end(),
        [](const ClientUiEntryView& a, const ClientUiEntryView& b) {
            if (a.type != b.type) {
                return a.type < b.type;
            }
            if (a.order != b.order) {
                return a.order < b.order;
            }
            return a.seq < b.seq;
        }
    );
    snapshot->contents.reserve(uiContent_.contents().size());
    for (const auto& [fullId, content] : uiContent_.contents()) {
        (void)fullId;
        ClientUiContentView view;
        view.plugin    = content.plugin;
        view.fullId    = content.fullId;
        view.id        = content.id;
        view.slot      = content.slot;
        view.title     = content.title;
        view.depict    = content.depict;
        view.depsJson  = content.depsJson;
        view.order     = content.order;
        view.rev       = content.rev;
        view.seq       = content.seq;
        view.hasResult = content.hasResult;
        view.json      = content.lastJson;
        if (!content.lastJson.empty()) {
            // 界面每帧都用它: 推快照时解析一次, 不在渲染线程里反复解析文本。
            // 有属性绑定时在这里按当前的广播值求值一次（插件不需要重发 JSON）。
            view.parsed = ui::resolveUiDocument(
                uiVariables(),
                content.lastJson,
                UiScope::content(
                    content.plugin,
                    content.id,
                    content.slot,
                    content.title,
                    dataOfContent(content),
                    content.order
                ),
                {},
                "content"
            );
            if (!view.parsed.is_array() && !view.parsed.is_object()) {
                view.parsed = Json::array();
            } else if (view.parsed.dump() != parseSafe(content.lastJson).dump()) {
                // 求值结果与原文不同: 让读文本的一方也看到当前值
                view.json = view.parsed.dump();
            }
        }
        view.data = content.lastData;
        view.hasAnimation = hasAnimationBlock(view.parsed);
        snapshot->contents.push_back(std::move(view));
    }
    std::sort(
        snapshot->contents.begin(),
        snapshot->contents.end(),
        [](const ClientUiContentView& a, const ClientUiContentView& b) {
            if (a.slot != b.slot) {
                return a.slot < b.slot;
            }
            if (a.order != b.order) {
                return a.order < b.order;
            }
            return a.seq < b.seq;
        }
    );
    snapshot->slots.reserve(uiContent_.pluginSlots().size());
    for (const auto& [id, slot] : uiContent_.pluginSlots()) {
        (void)id;
        ClientUiSlotView view;
        view.plugin = slot.plugin;
        view.id     = slot.id;
        view.kind   = slot.kind;
        view.seq    = slot.seq;
        snapshot->slots.push_back(std::move(view));
    }
    std::sort(
        snapshot->slots.begin(),
        snapshot->slots.end(),
        [](const ClientUiSlotView& a, const ClientUiSlotView& b) { return a.seq < b.seq; }
    );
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
    if (uiSlotCatalog_.kindOf(type) == pluginxx::host::UiSlotKind::Unknown) {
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
    if (uiSlotCatalog_.kindOf(slot) == pluginxx::host::UiSlotKind::Unknown
        && uiContent_.pluginSlots().find(slot) == uiContent_.pluginSlots().end()) {
        XX_LOGW("[client_plugin] `{}` register_ui_content: unknown slot `{}`", inst->name, slot);
        return PLUGINXX_RESULT_ERR_NOT_DECLARED;
    }
    // 依赖: 生成时要读的广播 id（框架的 `deps_json`）。
    // 对端 / 本端插件可能稍后才声明这条广播，因此"登记表里还没有"只记一条警告，
    // 不拒绝注册；真读不到值时生成上下文里是 `null`。
    std::vector<std::string> deps;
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
            deps.push_back(name);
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
        content.deps        = std::move(deps);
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
        content.deps         = std::move(deps);
        content.order        = spec->order;
        content.minIntervalMs = spec->min_interval_ms;
        content.seq          = uiContent_.nextContentSeq();
        content.spec         = *spec;
        uiContent_.contents().emplace(fullId, std::move(content));
    }
    if (auto* content = uiContent_.findContent(fullId)) {
        refreshContentTopics(*content);
    }
    publishUiContentSnapshot();
    requestUiContent(fullId);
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
    if (uiContent_.contents().erase(fullId) == 0) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    uiGenerating_.erase(fullId);
    uiRefreshPending_.erase(fullId);
    uiRefreshTimers_.erase(fullId);
    uiGeneratedAt_.erase(fullId);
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
    const std::string payload = uiContent_.buildContentPayload(fullId, contentJson, {});
    if (payload.empty()) {
        return PLUGINXX_RESULT_ERR_NOT_FOUND;
    }
    if (auto* content = uiContent_.findContent(fullId)) {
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
        requestUiContent(fullId);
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
    for (auto contentIt = uiContent_.contents().begin();
         contentIt != uiContent_.contents().end();) {
        if (contentIt->second.slot == id) {
            uiGenerating_.erase(contentIt->first);
            forgetContentTopics(contentIt->first);
            removeToolContentRenderer(contentIt->first);
            contentIt = uiContent_.contents().erase(contentIt);
        } else {
            ++contentIt;
        }
    }
    publishUiContentSnapshot();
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
            if (content.fullId == fullId) {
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
        self->requestUiContent(id);
    });
    return true;
}

// =====================================================================
// 生成 (投递到插件执行线程; 界面永远不等)
// =====================================================================

void ClientPluginManager::requestUiContent(std::string_view fullId) {
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr || !content->spec.generate) {
        return;
    }
    // 同一个内容同时只跑一次: 界面每帧都可能问, 没有这条会让生成函数堆积
    if (!uiGenerating_.emplace(std::string{fullId}).second) {
        // 正在生成: 记一个待刷新, 这一轮结束后再跑一次 (只保留最新)
        uiRefreshPending_.emplace(fullId);
        return;
    }
    // 两次生成至少相隔 `min_interval_ms`: 没到就记待刷新 + 一个一次性定时器
    if (content->minIntervalMs > 0) {
        const auto now = std::chrono::steady_clock::now();
        const auto it  = uiGeneratedAt_.find(fullId);
        if (it != uiGeneratedAt_.end()) {
            const auto due = it->second + std::chrono::milliseconds(content->minIntervalMs);
            if (now < due) {
                uiGenerating_.erase(std::string{fullId});
                if (uiRefreshTimers_.find(fullId) == uiRefreshTimers_.end()) {
                    auto timer = std::make_shared<asio::steady_timer>(ioExecutor());
                    timer->expires_after(due - now);
                    auto              self = shared_from_this();
                    const std::string key{fullId};
                    timer->async_wait([self, key, timer](const std::error_code& ec) {
                        self->uiRefreshTimers_.erase(key);
                        if (ec) {
                            return;
                        }
                        self->requestUiContent(key);
                    });
                    uiRefreshTimers_.emplace(std::string{fullId}, std::move(timer));
                }
                return;
            }
        }
    }
    auto inst = find(content->plugin);
    if (!inst || !inst->enabled) {
        uiGenerating_.erase(std::string{fullId});
        return;
    }
    uiGeneratedAt_[std::string{fullId}] = std::chrono::steady_clock::now();
    const std::string contextJson       = clientUiContextJson(*content);
    auto generate  = content->spec.generate;
    void* userData = content->spec.user_data;
    auto  self     = shared_from_this();
    const std::string key{fullId};
    auto              waiter = new GenerateWaiter();
    waiter->finish = [self, key](int32_t status, std::string_view payload) {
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
    const bool queued = pluginxx::dispatchToPlugin(
        inst,
        "client ui content " + key,
        [host, generate, userData, contextJson, waiter]() mutable {
            // 等待者归完成通知所有 (trampoline 里 delete): 本函数再持有就是双重释放
            std::unique_ptr<GenerateWaiter> holder{waiter};
            holder.release();
            const PluginxxStringView        ctxView{
                contextJson.data(),
                static_cast<uint64_t>(contextJson.size())
            };
            PluginxxOperatorNotify notify{&generateDoneTrampoline, waiter};
            PluginxxString         errorOut{};
            try {
                generate(host, &ctxView, userData, &notify, &errorOut);
            } catch (const std::exception& e) {
                if (errorOut.data) {
                    pluginxx::hostMemoryFree(errorOut.data);
                    errorOut = PluginxxString{};
                }
                // 异常也要收尾: 否则只有不了结的一次生成
                const std::string        reason{e.what()};
                const PluginxxStringView reasonView{reason.data(), reason.size()};
                generateDoneTrampoline(notify.host_ud, PLUGINXX_OPERATOR_FAILED, &reasonView);
                return;
            } catch (...) {
                if (errorOut.data) {
                    pluginxx::hostMemoryFree(errorOut.data);
                    errorOut = PluginxxString{};
                }
                const std::string        reason{"the generate function threw an unknown exception"};
                const PluginxxStringView reasonView{reason.data(), reason.size()};
                generateDoneTrampoline(notify.host_ud, PLUGINXX_OPERATOR_FAILED, &reasonView);
                return;
            }
            if (errorOut.data) {
                const std::string reason{errorOut.data, static_cast<size_t>(errorOut.size)};
                pluginxx::hostMemoryFree(errorOut.data);
                // 未受理: 插件不会再调 notify, 这里按失败收尾
                const PluginxxStringView reasonView{reason.data(), reason.size()};
                generateDoneTrampoline(notify.host_ud, PLUGINXX_OPERATOR_FAILED, &reasonView);
            }
        }
    );
    if (!queued) {
        delete waiter;
        uiGenerating_.erase(key);
    }
}

void ClientPluginManager::finishUiGeneration(
    std::string fullId,
    std::string jsonText,
    std::string error
) {
    uiGenerating_.erase(fullId);
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr) {
        uiRefreshPending_.erase(fullId);
        return;
    }
    const std::string slot    = content->slot;
    const std::string shortId = content->id;
    if (!error.empty()) {
        XX_LOGW(
            "[client_plugin] `{}` content `{}` failed to generate: {}",
            content->plugin,
            fullId,
            error
        );
        // 失败保留上一份内容, 只推进版本号让界面知道试过了
        const std::string payload = uiContent_.buildContentPayload(fullId, {}, error);
        (void)payload;
    } else if (!acceptUiJsonSize(jsonText, "ui content", content->plugin)) {
        // 超限按"这一份不采用"处理: 保留上一份内容, 不让它进快照
    } else {
        const std::string payload = uiContent_.buildContentPayload(fullId, jsonText, {});
        if (!payload.empty()) {
            content = uiContent_.findContent(fullId);
            if (content != nullptr) {
                refreshContentTopics(*content);
            }
            publishUiContentSnapshot();
            if (uiAdapter_) {
                uiAdapter_->onContentUpdated(slot, shortId);
            }
        }
    }
    // 生成期间又被催过: 只补跑一次, 不累积 (新的请求保留在集合里等这一轮跑完)
    if (uiRefreshPending_.erase(fullId) > 0) {
        requestUiContent(fullId);
    }
}

/// 停用 / 卸载: 声明项、内容与自建插槽一起撤销
void ClientPluginManager::detachUiContent(std::string_view instanceName) {
    std::vector<std::pair<std::string, std::string>> removed; // (插槽, 短名)
    for (auto it = uiContent_.contents().begin(); it != uiContent_.contents().end();) {
        if (it->second.plugin == instanceName) {
            removed.emplace_back(it->second.slot, it->second.id);
            uiGenerating_.erase(it->first);
            forgetContentTopics(it->first);
            removeToolContentRenderer(it->first);
            it = uiContent_.contents().erase(it);
        } else {
            ++it;
        }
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
    // (这次调用的数据全在 `local.tool` 里)
    std::vector<std::string> deps;
    const std::string        depsJson = "[]";
    {
        auto it = uiContent_.contents().find(fullId);
        if (it != uiContent_.contents().end()) {
            it->second.slot  = std::string{kClientUiSlotTool};
            it->second.title = title;
            it->second.deps  = deps;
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
            entry.deps     = deps;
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
    bound->deps            = content->deps;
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
    state->summary                = summary;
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
    std::string text;
    if (status == PLUGINXX_OPERATOR_OK && payload != nullptr && payload->data != nullptr) {
        const std::string_view raw{payload->data, static_cast<size_t>(payload->size)};
        const Json             parsed = parseSafe(raw);
        // 生成函数按内容约定交回 `{"json": <文档>}`; 裸文档也接受
        const Json doc = (parsed.is_object() && parsed.contains("json")) ? parsed["json"] : parsed;
        if (state->summary) {
            // 折叠头只要一行: 取内容的纯文本
            std::string plain = pluginxx::ui::plainTextJson(doc);
            if (const auto nl = plain.find('\n'); nl != std::string::npos) {
                plain.resize(nl);
            }
            text = std::move(plain);
        } else if (doc.is_array()) {
            text = doc.dump();
        } else if (doc.is_object()) {
            const auto it = doc.find("blocks");
            if (it != doc.end() && it->is_array()) {
                text = it->dump();
            }
        }
    }
    const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
    if (state->outer.done != nullptr) {
        state->outer.done(state->outer.host_ud, status, &view);
    }
}

} // namespace plugin
} // namespace agentxx
