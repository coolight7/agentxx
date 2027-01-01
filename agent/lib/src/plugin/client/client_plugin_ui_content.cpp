#include "agentxx/plugin/client/client_plugin_manager.h"

#include "client_plugin_services.h"
#include "client_plugin_ui_binding.h"
#include "client_ui_content_controller.h"

#include "agentxx/plugin/api/agentxx_ui_blocks.g.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/client/client_ui_content.h"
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
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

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

/// 把作用域链（不含最内层）上的 values 由外层到内层合进 [into]（同一个 id 内层覆盖外层）
///
/// 文档求值时 `scope:` 变量沿 `values` 向上找；这里把链摊平成一份，文档里能取到父级
/// （嵌套插槽外层）的变量，而且求值记忆化的同作用域比较不用再管父级指针。
void mergeParentScopeValues(const pluginxx::ui::UiScope& scope, Json& into) {
    std::vector<const pluginxx::ui::UiScope*> chain;
    for (const pluginxx::ui::UiScope* node = scope.parent; node != nullptr; node = node->parent) {
        chain.push_back(node);
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (!(*it)->values.is_object()) {
            continue;
        }
        for (const auto& [key, value] : (*it)->values.items()) {
            into[std::string{key}] = value;
        }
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
        case PLUGINXX_RESULT_ERROR_ARG:
            return "arg";
        case PLUGINXX_RESULT_ERROR_PERMISSION:
            return "namespace";
        case PLUGINXX_RESULT_ERROR_NOT_DECLARED:
            return "unknown_slot";
        case PLUGINXX_RESULT_ERROR_NOT_FOUND:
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

std::mutex& toolContentStateMutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<const void*, std::shared_ptr<ToolContentDoneState>>& toolContentStates() {
    static std::unordered_map<const void*, std::shared_ptr<ToolContentDoneState>> states;
    return states;
}

std::shared_ptr<ToolContentDoneState> takeToolContentState(void* ud) {
    if (ud == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(toolContentStateMutex());
    auto                        it = toolContentStates().find(ud);
    if (it == toolContentStates().end()) {
        return nullptr;
    }
    auto state = std::move(it->second);
    toolContentStates().erase(it);
    return state;
}

void releaseToolContentState(const ToolContentDoneState* key) {
    if (key == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(toolContentStateMutex());
    toolContentStates().erase(key);
}

/// 生成函数不可用的失败原因在共享库 (`pluginxx::ui::kUiGeneratorUnavailable`)：
/// 插件停用中 / 内容刚被撤销时用它结束运行时的那次请求，不算生成失败。
constexpr std::string_view kUiGeneratorUnavailable = pluginxx::ui::kUiGeneratorUnavailable;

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

} // namespace

ClientUiContentController::ClientUiContentController(ClientPluginManager& mgr) :
    mgr_(&mgr),
    uiSlotCatalog_(buildClientUiSlotCatalog()) {}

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

std::shared_ptr<const ClientUiSnapshot> ClientUiContentController::uiContentSnapshot() const {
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

void ClientUiContentController::appendWatchTopics(std::vector<std::string>& topics) const {
    for (const auto& [fullId, contentTopics] : contentTopics_) {
        (void)fullId;
        appendTopics(topics, contentTopics.all);
    }
    // 内容运行时订阅的值（生成输入 + 只重画的值）
    if (!uiContentVariables_) {
        return;
    }
    for (const auto& id : uiContentVariables_->watched()) {
        if (!id.empty() && std::find(topics.begin(), topics.end(), id) == topics.end()) {
            topics.push_back(id);
        }
    }
}

void ClientUiContentController::notifyBroadcastChanged(std::string_view id) {
    if (!uiHost_ || uiContent_.contents().empty()) {
        return;
    }
    // 内容: 交给运行时通知值变化 —— 它自己记着哪些内容引用到这个值，
    // 引用到的（含生成要读的输入）由它标脏、通知挂载点并按需再请求插件生成
    auto before       = uiContentSnapshot();
    uiPendingSlots_.clear();
    uiValueNotifying_ = true;
    uiHost_->notifyVariableChanged(id);
    uiValueNotifying_ = false;
    if (uiPendingSlots_.empty()) {
        return;
    }
    // 先按当前值重算全部内容, 只通知“内容真的变了”的那几张
    // （比较对象是快照本身: 值变了但求值结果相同也算没变）
    const std::set<std::string, std::less<>> pending = std::move(uiPendingSlots_);
    uiPendingSlots_.clear();
    publishUiContentSnapshot();
    auto after = uiContentSnapshot();
    if (!mgr_->uiAdapter_ || !after) {
        return;
    }
    for (const auto& slot : pending) {
        for (const ClientUiContentView* view : after->contentsOn(slot)) {
            // 按全名配对（短名在不同插件间可能重名）
            const ClientUiContentView* previous
                = before ? before->contentByFullIdOf(view->fullId) : nullptr;
            if (previous != nullptr && previous->json == view->json) {
                continue;
            }
            mgr_->uiAdapter_->onContentUpdated(slot, view->id);
        }
    }
}

/// 运行时的取值与订阅由共享库的 `BroadcastContentVariables` 提供（见 `uiHost()`）。

void ClientUiContentController::refreshContentTopics(pluginxx::host::UiContent& content) {
    ContentTopics topics;
    // 生成输入: 注册时声明要读的广播 id (框架的 `deps_json`, kit 由 `inputs` 给)
    appendTopics(topics.input, content.inputs());
    // 结果里引用到的值: 运行时自己会从结果里收，这里只为把名字并进远端需求
    if (usesUiRuntime(content)) {
        if (uiHost_) {
            if (const auto* refs = uiHost_->refsOf(content.fullId)) {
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
    mgr_->rebuildWatchDemand();
}

void ClientUiContentController::forgetContentTopics(std::string_view fullId) {
    if (contentTopics_.erase(std::string{fullId}) == 0) {
        return;
    }
    mgr_->rebuildWatchDemand();
}

std::string ClientUiContentController::clientUiContextJson(const pluginxx::host::UiContent& content) {
    Json ctx = Json::object();
    for (const auto& dep : content.inputs()) {
        const auto value = mgr_->uiVariables().read(dep);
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

void ClientUiContentController::publishUiContentSnapshot() {
    auto snapshot = std::make_shared<ClientUiSnapshot>();
    buildUiSnapshotEntries(*snapshot);
    buildUiSnapshotContents(*snapshot);
    buildUiSnapshotSlots(*snapshot);
    // 建好查找表：界面线程按 (插槽, 短名) / 全名查内容时不再逐项扫描
    snapshot->buildContentIndex();
    {
        std::lock_guard<std::mutex> lock(uiContentMutex_);
        uiContentSnapshot_ = std::move(snapshot);
    }
}

void ClientUiContentController::buildUiSnapshotEntries(ClientUiSnapshot& snapshot) {
    snapshot.entries.reserve(uiContent_.entries().size());
    for (const auto& [id, entry] : uiContent_.entries()) {
        (void)id;
        // 版本 = 注册序号 + 重绘计数（替换注册时加一）：没变就复用上次发布的条目
        const auto cachedIt = uiContentEntryCache_.find(entry.id);
        if (cachedIt != uiContentEntryCache_.end() && cachedIt->second.view != nullptr
            && cachedIt->second.seq == entry.seq && cachedIt->second.rev == entry.rev) {
            snapshot.entries.push_back(cachedIt->second.view);
            continue;
        }
        auto view      = std::make_shared<ClientUiEntryView>();
        view->plugin   = entry.plugin;
        view->id       = entry.id;
        view->shortId  = shortUiIdOf(uiInstancePluginId(entry.plugin), entry.id);
        view->type     = entry.type;
        view->dataJson = entry.dataJson;
        view->order    = entry.order;
        view->seq      = entry.seq;
        uiContentEntryCache_[entry.id] = CachedEntryView{entry.seq, entry.rev, view};
        snapshot.entries.push_back(std::move(view));
    }
    // 丢掉已不在注册表里的缓存条目（内容撤销 / 插件卸载）
    for (auto it = uiContentEntryCache_.begin(); it != uiContentEntryCache_.end();) {
        if (uiContent_.entries().find(it->first) == uiContent_.entries().end()) {
            it = uiContentEntryCache_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(
        snapshot.entries.begin(),
        snapshot.entries.end(),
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
}

void ClientUiContentController::buildUiSnapshotContents(ClientUiSnapshot& snapshot) {
    snapshot.contents.reserve(uiContent_.contents().size());
    for (const auto& [fullId, content] : uiContent_.contents()) {
        (void)fullId;
        // 求值、文档对象与版本由共享库的 ContentHost 给（按 rev、引用到的值与作用域记忆化）：
        // 同版本、同值的多次快照拿到同一个文档对象与同一个文档版本，界面不用逐帧解析文本。
        // 工具行内容不在这里（它按 (调用, 折叠/展开) 生成，结果不进快照）。
        const pluginxx::ui::RenderedContent rendered = uiHost().rendered(fullId);
        ContentViewStamp stamp;
        stamp.rev             = content.rev;
        stamp.documentVersion = rendered.documentVersion;
        stamp.hasError        = rendered.hasError;
        stamp.error           = rendered.error;
        const auto cachedIt   = uiContentViewCache_.find(fullId);
        if (cachedIt != uiContentViewCache_.end() && cachedIt->second.view != nullptr
            && cachedIt->second.stamp == stamp) {
            // 版本戳没变：复用上次发布的不可变条目，不重建也不拷字符串
            snapshot.contents.push_back(cachedIt->second.view);
            continue;
        }
        auto view             = std::make_shared<ClientUiContentView>();
        view->plugin          = content.plugin;
        view->fullId          = content.fullId;
        view->id              = content.id;
        view->slot            = content.slot;
        view->title           = content.title;
        view->depict          = content.depict;
        view->depsJson        = content.depsJson;
        view->order           = content.order;
        view->rev             = content.rev;
        view->seq             = content.seq;
        view->hasResult       = content.hasResult;
        view->json            = rendered.json;
        view->data            = rendered.data;
        view->document        = rendered.document;
        view->documentVersion = rendered.documentVersion;
        view->hasAnimation    = rendered.hasAnimation;
        view->hasError        = rendered.hasError;
        view->error           = rendered.error;
        uiContentViewCache_[std::string{fullId}] = CachedContentView{std::move(stamp), view};
        snapshot.contents.push_back(std::move(view));
    }
    // 丢掉已不在注册表里的缓存条目（内容撤销 / 插件卸载）
    for (auto it = uiContentViewCache_.begin(); it != uiContentViewCache_.end();) {
        if (uiContent_.contents().find(it->first) == uiContent_.contents().end()) {
            it = uiContentViewCache_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = uiContentScopes_.begin(); it != uiContentScopes_.end();) {
        if (uiContent_.contents().find(it->first) == uiContent_.contents().end()) {
            it = uiContentScopes_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(
        snapshot.contents.begin(),
        snapshot.contents.end(),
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
}

void ClientUiContentController::buildUiSnapshotSlots(ClientUiSnapshot& snapshot) {
    snapshot.slots.reserve(uiContent_.pluginSlots().size());
    for (const auto& [id, slot] : uiContent_.pluginSlots()) {
        (void)id;
        const auto stampIt        = uiSlotStamps_.find(slot.id);
        const std::uint64_t stamp = stampIt == uiSlotStamps_.end() ? 0 : stampIt->second;
        const auto cachedIt       = uiContentSlotCache_.find(slot.id);
        if (cachedIt != uiContentSlotCache_.end() && cachedIt->second.view != nullptr
            && cachedIt->second.stamp == stamp) {
            snapshot.slots.push_back(cachedIt->second.view);
            continue;
        }
        auto view    = std::make_shared<ClientUiSlotView>();
        view->plugin = slot.plugin;
        view->id     = slot.id;
        view->kind   = slot.kind;
        view->seq    = slot.seq;
        uiContentSlotCache_[slot.id] = CachedSlotView{stamp, view};
        snapshot.slots.push_back(std::move(view));
    }
    // 丢掉已不在注册表里的缓存条目（插槽撤销 / 插件卸载）
    for (auto it = uiContentSlotCache_.begin(); it != uiContentSlotCache_.end();) {
        if (uiContent_.pluginSlots().find(it->first) == uiContent_.pluginSlots().end()) {
            it = uiContentSlotCache_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = uiSlotStamps_.begin(); it != uiSlotStamps_.end();) {
        if (uiContent_.pluginSlots().find(it->first) == uiContent_.pluginSlots().end()) {
            it = uiSlotStamps_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(
        snapshot.slots.begin(),
        snapshot.slots.end(),
        [](const auto& a, const auto& b) { return a->seq < b->seq; }
    );
}

// =====================================================================
// 声明项
// =====================================================================

int32_t ClientUiContentController::registerUiEntry(
    ClientPluginInstance*      inst,
    const PluginxxUiEntrySpec* spec
) {
    if (!inst || !spec) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      type     = uiSlotCatalog_.fullName(viewToStr(spec->type));
    if (!uiSlotCatalog_.contains(type)) {
        XX_LOGW("[client_plugin] `{}` register_entry: unknown slot `{}`", inst->name, type);
        return PLUGINXX_RESULT_ERROR_NOT_DECLARED;
    }
    const std::string fullId = fullUiIdOf(pluginId, viewToStr(spec->item_id));
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    const std::string dataJson = viewToStr(spec->data_json);
    if (!dataJson.empty() && !parseSafe(dataJson).is_object()) {
        return PLUGINXX_RESULT_ERROR_ARG;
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
        entry.id       = fullId;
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

int32_t ClientUiContentController::unregisterUiEntry(
    ClientPluginInstance* inst,
    std::string_view      itemId
) {
    if (!inst || itemId.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), itemId);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    if (uiContent_.entries().erase(fullId) == 0) {
        return PLUGINXX_RESULT_ERROR_NOT_FOUND;
    }
    publishUiContentSnapshot();
    return PLUGINXX_RESULT_OK;
}

std::string ClientUiContentController::listUiEntries(ClientPluginInstance* inst) const {
    return uiContent_.entriesJson(inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

// =====================================================================
// 内容
// =====================================================================

int32_t ClientUiContentController::registerUiContent(
    ClientPluginInstance*        inst,
    const PluginxxUiContentSpec* spec
) {    if (!inst || !spec || !spec->generate) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      id       = viewToStr(spec->id);
    if (id.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string fullId = fullUiIdOf(pluginId, id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    // 插槽: 目录里的, 或插件自己声明过的
    std::string slot = uiSlotCatalog_.fullName(viewToStr(spec->slot));
    if (!uiSlotCatalog_.contains(slot)
        && uiContent_.pluginSlots().find(slot) == uiContent_.pluginSlots().end()) {
        XX_LOGW("[client_plugin] `{}` register_content: unknown slot `{}`", inst->name, slot);
        return PLUGINXX_RESULT_ERROR_NOT_DECLARED;
    }
    // 注册期公共校验与字段拷贝 (与 musicxx 共用同一份规则)
    pluginxx::host::UiContent content;
    std::string                 specError;
    if (!pluginxx::host::applyContentSpec(content, *spec, &specError)) {
        XX_LOGW(
            "[client_plugin] `{}` register_content: {}",
            inst->name,
            specError
        );
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    // 依赖: 生成时要读的广播 id（框架的 `deps_json`）。
    // 对端 / 本端插件可能稍后才声明这条广播，因此"登记表里还没有"只记一条警告，
    // 不拒绝注册；真读不到值时生成上下文里是 `null`。
    for (const std::string& name : content.inputs()) {
        if (mgr_->broadcasts() && !mgr_->broadcasts()->declares(name)) {
            XX_LOGW(
                "[client_plugin] `{}` register_content: broadcast `{}` not declared yet",
                inst->name,
                name
            );
        }
    }
    content.plugin   = inst->name;
    content.pluginId = std::string{pluginId};
    content.id       = shortUiIdOf(pluginId, fullId);
    content.fullId   = fullId;
    content.slot     = slot;
    if (usesUiRuntime(content)) {
        // 常驻位置（状态栏 / Info 段落 / 插件自建）此时就激活；面板要等界面挂上
        // （attachUiSlot）才激活
        ensureUiRuntimeSlot(content.slot);
    }
    // 写注册表并交给运行时（覆盖注册沿用注册顺序与上一次结果；位置已激活时
    // 运行时会按串行与最短间隔发第一次请求）
    uiHost().registerContent(std::move(content));
    // 覆盖注册会改内容的信息但不改 `rev` / `seq`：按内容记忆的缓存作废，下次发布与求值重建
    uiContentViewCache_.erase(fullId);
    uiContentScopes_.erase(fullId);
    if (auto* stored = uiContent_.findContent(fullId)) {
        refreshContentTopics(*stored);
    }
    publishUiContentSnapshot();
    // 工具行内容: 接成按工具名的渲染器 (结果进按调用分键的缓存)
    syncToolContentRenderer(inst, fullId);
    if (mgr_->uiAdapter_) {
        if (const auto* registered = uiContent_.findContent(fullId)) {
            mgr_->uiAdapter_->onContentRegistered(registered->slot, registered->id, registered->title);
        }
    }
    return PLUGINXX_RESULT_OK;
}

int32_t ClientUiContentController::unregisterUiContent(
    ClientPluginInstance* inst,
    std::string_view      id
) {
    if (!inst || id.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    const auto* content = uiContent_.findContent(fullId);
    if (content == nullptr) {
        return PLUGINXX_RESULT_ERROR_NOT_FOUND;
    }
    const std::string slot    = content->slot;
    const std::string shortId = content->id;
    // 注册表与运行时一起撤（运行时顺带退掉只有它需要的订阅）
    uiHost().unregisterContent(fullId);
    forgetContentTopics(fullId);
    removeToolContentRenderer(fullId);
    publishUiContentSnapshot();
    if (mgr_->uiAdapter_ && !slot.empty()) {
        mgr_->uiAdapter_->onContentRemoved(slot, shortId);
    }
    return PLUGINXX_RESULT_OK;
}

int32_t ClientUiContentController::pushUiContent(
    ClientPluginInstance* inst,
    std::string_view      id,
    std::string_view      contentJson
) {
    if (!inst || id.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string fullId = fullUiIdOf(uiInstancePluginId(inst->name), id);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    if (uiContent_.findContent(fullId) == nullptr) {
        return PLUGINXX_RESULT_ERROR_NOT_FOUND;
    }
    if (!acceptUiJsonSize(contentJson, "push_content", inst->name)) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const Json body = parseSafe(contentJson);
    if (!body.is_object()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    // 写结果并交给运行时（快照里的文档从运行时的缓存出，否则推一次之后快照还是上一次的结果）
    if (!uiHost().pushContent(fullId, contentJson)) {
        return PLUGINXX_RESULT_ERROR_NOT_FOUND;
    }
    if (auto* content = uiContent_.findContent(fullId)) {
        refreshContentTopics(*content);
    }
    publishUiContentSnapshot();
    if (mgr_->uiAdapter_) {
        if (const auto* content = uiContent_.findContent(fullId)) {
            mgr_->uiAdapter_->onContentUpdated(content->slot, content->id);
        }
    }
    return PLUGINXX_RESULT_OK;
}

std::string ClientUiContentController::listUiContents(ClientPluginInstance* inst) const {
    return uiContent_.contentsJson(inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

int32_t ClientUiContentController::updateUiSlot(
    ClientPluginInstance* inst,
    std::string_view      slotRaw,
    std::string_view      idsJson
) {
    if (!inst || slotRaw.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string slot = uiSlotCatalog_.fullName(slotRaw);
    std::vector<std::string> wanted;
    if (!idsJson.empty()) {
        const Json parsed = parseSafe(idsJson);
        if (!parsed.is_array()) {
            return PLUGINXX_RESULT_ERROR_ARG;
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

int32_t ClientUiContentController::defineUiSlot(
    ClientPluginInstance*     inst,
    const PluginxxUiSlotSpec* spec
) {
    if (!inst || !spec) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string_view pluginId = uiInstancePluginId(inst->name);
    const std::string      id       = viewToStr(spec->id);
    const std::string      own      = "plugin." + std::string{pluginId} + ".ui.";
    if (id.rfind(own, 0) != 0 || id.size() == own.size()) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    const std::string kind = viewToStr(spec->kind);
    if (kind != "insert" && kind != "replace") {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    auto it = uiContent_.pluginSlots().find(id);
    if (it != uiContent_.pluginSlots().end()) {
        if (it->second.pluginId != pluginId) {
            return PLUGINXX_RESULT_ERROR_PERMISSION;
        }
        if (it->second.kind != kind) {
            it->second.kind = kind;
            // 类型变了才有新版本：快照按这个版本号决定要不要重建插槽的视图
            uiSlotStamps_[id] = ++uiSlotStampSeq_;
        }
    } else {
        pluginxx::host::UiSlot item;
        item.plugin   = inst->name;
        item.pluginId = std::string{pluginId};
        item.id       = id;
        item.kind     = kind;
        item.seq      = uiContent_.nextSlotSeq();
        uiContent_.pluginSlots().emplace(id, std::move(item));
        uiSlotStamps_[id] = ++uiSlotStampSeq_;
    }
    publishUiContentSnapshot();
    return PLUGINXX_RESULT_OK;
}

int32_t ClientUiContentController::undefineUiSlot(
    ClientPluginInstance* inst,
    std::string_view      slot
) {
    if (!inst || slot.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    auto it = uiContent_.pluginSlots().find(slot);
    if (it == uiContent_.pluginSlots().end()) {
        return PLUGINXX_RESULT_ERROR_NOT_FOUND;
    }
    if (it->second.pluginId != uiInstancePluginId(inst->name)) {
        return PLUGINXX_RESULT_ERROR_PERMISSION;
    }
    const std::string id = it->second.id;
    uiContent_.pluginSlots().erase(it);
    // 挂在这个插槽上的内容一起失效
    std::vector<std::pair<std::string, std::string>> removed; // (插槽, 短名)
    std::vector<std::string> doomed;
    for (const auto& [fullId, content] : uiContent_.contents()) {
        if (content.slot == id) {
            doomed.push_back(fullId);
        }
    }
    for (const auto& fullId : doomed) {
        const auto* content = uiContent_.findContent(fullId);
        if (content == nullptr) {
            continue;
        }
        removed.emplace_back(content->slot, content->id);
        forgetContentTopics(fullId);
        removeToolContentRenderer(fullId);
        // 注册表与运行时一起撤（运行时顺带退掉只有它需要的订阅）
        uiHost().unregisterContent(fullId);
    }
    publishUiContentSnapshot();
    if (mgr_->uiAdapter_) {
        for (const auto& [slotId, shortId] : removed) {
            mgr_->uiAdapter_->onContentRemoved(slotId, shortId);
        }
    }
    return PLUGINXX_RESULT_OK;
}

std::string ClientUiContentController::listUiSlots(ClientPluginInstance* inst) const {
    return uiContent_.slotsJson(uiSlotCatalog_, inst ? uiInstancePluginId(inst->name) : std::string_view{});
}

bool ClientUiContentController::requestUiContentRefresh(std::string_view fullId) {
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
    auto              self = mgr_->shared_from_this();
    const std::string id{fullId};
    asio::post(mgr_->ioExecutor(), [self, id]() {
        // 调用方明确要一份: 面板没挂上也照样生成
        self->content_->requestUiContent(id, true);
    });
    return true;
}

// =====================================================================
// 生成 (投递到插件执行线程; 界面永远不等)
// =====================================================================

void ClientUiContentController::requestUiContent(std::string_view fullId, bool explicitRequest) {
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
    uiHost().requestUpdate(content->slot, {std::string{fullId}});
}

// =====================================================================
// 内容运行时 (共享库): 注册 / 激活 / 订阅 / 串行请求 / 最短间隔
// =====================================================================

const pluginxx::ui::UiScope& ClientUiContentController::contentBaseScope(
    const pluginxx::host::UiContent& content
) {
    const auto it = uiContentScopes_.find(content.fullId);
    // 注册信息变了由 `registerUiContent` / `registerBuiltinToolContent` 作废这一项；
    // 这里只看常量数据变没变（`dataOfContent` 要解析一次 JSON，每次快照都重做不划算）
    if (it != uiContentScopes_.end() && it->second.lastData == content.lastData) {
        return it->second.scope;
    }
    ContentScopeCache next;
    next.lastData = content.lastData;
    next.scope    = UiScope::content(
        content.plugin,
        content.id,
        content.slot,
        content.title,
        dataOfContent(content),
        content.order
    )
                        .shared();
    const auto inserted = uiContentScopes_.insert_or_assign(content.fullId, std::move(next));
    return inserted.first->second.scope;
}

std::optional<pluginxx::ui::UiScope> ClientUiContentController::renderScopeOfContent(
    const pluginxx::host::UiContent&  content,
    const pluginxx::ui::ContentHost::Handle handle
) {
    pluginxx::ui::UiScope scope = contentBaseScope(content);
    // 这个挂载点有作用域时，`activate` / `update_scope` 给的 args 与 values 也进文档：
    // 生成函数的上下文看得到它们，文档里的 `scope:agentxx.slot.args` 与自定义的
    // `scope:agentxx.<名字>` 同样要读得到。每个挂载点按自己的句柄各算一份文档
    //（同一位置多个挂载点时互不影响）。不带句柄的读取（快照 / 内容查询）用这个
    // 位置最后激活的那一份。
    const pluginxx::ui::UiScope* active =
        handle != 0 ? uiHost().scopeOf(handle) : uiHost().activeScope(content.slot);
    if (active == nullptr) {
        return scope;
    }
    scope.args = active->args;
    // values 的顺序：父级链上的（外层先）→ 本层激活的 → 内容自己的信息（以内容为准）
    Json values = Json::object();
    mergeParentScopeValues(*active, values);
    if (active->values.is_object()) {
        for (const auto& [key, value] : active->values.items()) {
            values[std::string{key}] = value;
        }
    }
    if (scope.values.is_object()) {
        for (const auto& [key, value] : scope.values.items()) {
            values[std::string{key}] = value;
        }
    }
    scope.values = std::move(values);
    return scope;
}

pluginxx::ui::ContentHost& ClientUiContentController::uiHost() {
    if (uiHost_) {
        return *uiHost_;
    }
    if (!uiContentVariables_) {
        // 取值与订阅走共享库的实现: 全局值读广播表、`scope:` 走运行时给的作用域；
        // 订阅集合变了就重建远端广播需求
        uiContentVariables_
            = std::make_unique<pluginxx::ui::BroadcastContentVariables>(mgr_->broadcasts());
        uiContentVariables_->onWatchedChanged = [this]() { mgr_->rebuildWatchDemand(); };
    }
    pluginxx::ui::ContentHost::Options options;
    options.registry = &uiContent_;
    // 位置形态: 本端没有“同一时刻只画一份”的取舍（画哪几份由界面按声明项决定），
    // 一律按 insert 处理，让每份注册过的内容都能生成
    options.slotOf = [](std::string_view) -> std::optional<pluginxx::ui::SlotInfo> {
        return pluginxx::ui::SlotInfo{"insert", true, false};
    };
    options.runsInRuntime = [](const pluginxx::host::UiContent& content) {
        return usesUiRuntime(content);
    };
    // 内容渲染的作用域：内容自己的信息（surface / plugin / id / slot / title / order）
    // 与插件给的常量数据，加上这次求值的挂载点句柄的作用域里的 args 与 values
    // （见 [renderScopeOfContent]）
    options.renderScopeOf = [this](
                               const pluginxx::host::UiContent& content,
                               const pluginxx::ui::ContentHost::Handle handle
                           ) -> std::optional<pluginxx::ui::UiScope> {
        return renderScopeOfContent(content, handle);
    };
    options.variables = uiContentVariables_.get();
    options.log       = [](std::string_view message) {
        XX_LOGD("[client_plugin] ui runtime: {}", message);
    };
    options.generate = [this](
                           const pluginxx::ui::ContentRequest& request,
                           pluginxx::ui::ContentHost::CompleteFn complete
                       ) {
        // 传一份拷贝进去: 没投递成功时手上的这份还要用来结束请求
        if (dispatchUiGeneration(request.itemId, complete)) {
            return;
        }
        // 没有可用的生成函数（插件已停用 / 内容刚被撤销）: 回一个失败把这次请求结束掉，
        // 否则运行时一直以为它在进行中，之后再也不请求
        auto self = mgr_->shared_from_this();
        asio::post(mgr_->ioExecutor(), [self, complete = std::move(complete)]() {
            complete({}, std::string{kUiGeneratorUnavailable});
        });
    };
    options.schedulePump = [this](std::int64_t dueMs) { armUiPumpTimer(dueMs); };
    uiHost_ = std::make_unique<pluginxx::ui::ContentHost>(std::move(options));
    return *uiHost_;
}

void ClientUiContentController::ensureUiRuntimeSlot(std::string_view slot) {
    if (slot.empty() || uiRuntimeSlots_.find(slot) != uiRuntimeSlots_.end()) {
        return;
    }
    // 面板是挂上才生成的位置: 界面还没挂上就先不激活
    if (uiSlotNeedsMount(slot)
        && uiSlotAttachCounts_.find(std::string{slot}) == uiSlotAttachCounts_.end()) {
        return;
    }
    const std::string key{slot};
    uiRuntimeSlots_.emplace(key, uiHost().activate(slot));
    // 值变化时运行时通知挂载点: 只有被通知到的位置才重画快照（见 onBroadcastChanged）
    uiSlotListeners_[key] = uiHost().addSlotListener(key, [this, key]() {
        if (uiValueNotifying_) {
            uiPendingSlots_.insert(key);
        }
    });
}

// =====================================================================
// 挂载 (界面打开 / 关闭)
// =====================================================================

void ClientUiContentController::attachUiSlot(std::string_view slot) {
    if (slot.empty()) {
        return;
    }
    auto              self = mgr_->shared_from_this();
    const std::string key{slot};
    asio::post(mgr_->ioExecutor(), [self, key]() { self->content_->attachUiSlotOnIo(key); });
}

void ClientUiContentController::detachUiSlot(std::string_view slot) {
    if (slot.empty()) {
        return;
    }
    auto              self = mgr_->shared_from_this();
    const std::string key{slot};
    asio::post(mgr_->ioExecutor(), [self, key]() { self->content_->detachUiSlotOnIo(key); });
}

void ClientUiContentController::attachUiSlotOnIo(std::string_view slot) {
    const std::string key{slot};
    int&              count = uiSlotAttachCounts_[key];
    ++count;
    if (count > 1) {
        return; // 已经有挂载点在画: 订阅与上一份内容都还在
    }
    // 第一次挂上: 激活位置（订阅 + 按当前值请插件生成一份）
    ensureUiRuntimeSlot(key);
}

void ClientUiContentController::detachUiSlotOnIo(std::string_view slot) {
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
    if (uiHost_) {
        // 取消激活: 退掉这个位置的订阅（上一份内容留在缓存里）
        uiHost_->deactivate(slotIt->second);
        const auto listenerIt = uiSlotListeners_.find(key);
        if (listenerIt != uiSlotListeners_.end()) {
            uiHost_->removeSlotListener(key, listenerIt->second);
            uiSlotListeners_.erase(listenerIt);
        }
    }
    uiRuntimeSlots_.erase(slotIt);
    uiPendingSlots_.erase(key);
}

// =====================================================================
// 插槽激活与条目推送 (FFI 界面用)
// =====================================================================

Json ClientUiContentController::uiSlotItemJson(
    const pluginxx::ui::ContentEntry& entry,
    const pluginxx::ui::ContentHost::Handle handle
) {
    // 与 musicxx 主程序同形的条目: 注册信息 + 按这个挂载点句柄求值后的界面描述文本
    // + 版本与动画标记
    const pluginxx::ui::RenderedContent rendered = uiHost().rendered(entry.itemId, handle);
    Json                             item     = Json::object();
    item["itemId"]          = entry.itemId;
    item["id"]              = entry.id;
    item["plugin"]          = entry.plugin;
    item["slot"]            = entry.slot;
    if (const auto* content = uiContent_.findContent(entry.itemId)) {
        if (!content->title.empty()) {
            item["title"] = content->title;
        }
        if (!content->depict.empty()) {
            item["subtitle"] = content->depict;
        }
    }
    item["order"]           = entry.order;
    item["seq"]             = entry.seq;
    item["rev"]             = rendered.rev;
    item["documentVersion"] = rendered.documentVersion;
    item["hasResult"]       = rendered.hasResult;
    item["hasContent"]      = rendered.hasContent;
    item["hasAnimation"]    = rendered.hasAnimation;
    if (rendered.hasContent) {
        // 求值后的界面描述文本 (`{"var": …}` / `$bind` / 插值都已换好值)
        item["json"] = rendered.json;
    }
    if (!rendered.data.empty()) {
        const Json data = parseSafe(rendered.data);
        if (!data.is_null()) {
            item["data"] = data;
        }
    }
    if (rendered.hasError) {
        item["error"] = rendered.error;
    }
    return item;
}

void ClientUiContentController::activateUiSlot(
    std::string                            slot,
    std::vector<std::string>               ids,
    utilxx_base::Json                      args,
    utilxx_base::Json                      values,
    std::uint64_t                          parent,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self,
         slot = std::move(slot),
         ids = std::move(ids),
         args = std::move(args),
         values = std::move(values),
         parent,
         done = std::move(done)]() mutable {
            self->content_->activateUiSlotOnIo(
                std::move(slot),
                std::move(ids),
                std::move(args),
                std::move(values),
                parent,
                std::move(done)
            );
        }
    );
}

void ClientUiContentController::deactivateUiSlot(
    std::uint64_t                          handle,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self, handle, done = std::move(done)]() mutable {
            self->content_->deactivateUiSlotOnIo(handle, std::move(done));
        }
    );
}

void ClientUiContentController::updateUiSlotScope(
    std::uint64_t                          handle,
    bool                                   hasArgs,
    utilxx_base::Json                      args,
    bool                                   hasValues,
    utilxx_base::Json                      values,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self,
         handle,
         hasArgs,
         args = std::move(args),
         hasValues,
         values = std::move(values),
         done = std::move(done)]() mutable {
            self->content_->updateUiSlotScopeOnIo(
                handle,
                hasArgs,
                std::move(args),
                hasValues,
                std::move(values),
                std::move(done)
            );
        }
    );
}

void ClientUiContentController::setUiSlotSelected(
    std::string                            slot,
    std::string                            itemId,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self,
         slot = std::move(slot),
         itemId = std::move(itemId),
         done = std::move(done)]() mutable {
            self->content_->setUiSlotSelectedOnIo(
                std::move(slot),
                std::move(itemId),
                std::move(done)
            );
        }
    );
}

void ClientUiContentController::setUiSlotRoute(
    std::string                            slot,
    std::string                            route,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self,
         slot = std::move(slot),
         route = std::move(route),
         done = std::move(done)]() mutable {
            self->content_->setUiSlotRouteOnIo(
                std::move(slot),
                std::move(route),
                std::move(done)
            );
        }
    );
}

void ClientUiContentController::listUiSlotRegistrations(
    std::string                            slot,
    std::function<void(utilxx_base::Json)> done
) {
    auto self = mgr_->shared_from_this();
    asio::post(
        mgr_->ioExecutor(),
        [self, slot = std::move(slot), done = std::move(done)]() mutable {
            self->content_->listUiSlotRegistrationsOnIo(std::move(slot), std::move(done));
        }
    );
}

void ClientUiContentController::activateUiSlotOnIo(
    std::string                            slot,
    std::vector<std::string>               ids,
    utilxx_base::Json                      args,
    utilxx_base::Json                      values,
    std::uint64_t                          parent,
    std::function<void(utilxx_base::Json)> done
) {
    const std::string slotFull = uiSlotCatalog_.fullName(slot);
    auto&             host     = uiHost();
    if (!args.is_object()) {
        args = Json::object();
    }
    if (!values.is_object()) {
        values = Json::object();
    }
    const auto handle = host.activate(
        slotFull,
        ids,
        std::move(args),
        std::move(values),
        static_cast<pluginxx::ui::ContentHost::Handle>(parent)
    );
    uiSlotHandleSlots_[handle] = slotFull;
    const bool    valid = host.scopeValid(handle);
    Json          items = Json::array();
    std::uint64_t version = 0;
    if (valid) {
        // 有效激活才有条目流: 无效句柄 (嵌套超限 / 循环 / 不能嵌) 不会订阅与请求
        UiHandleStream& stream = uiHandleStreams_[handle];
        stream.slot    = slotFull;
        stream.version = 1;
        version        = stream.version;
        uiSlotHandles_[slotFull].push_back(handle);
        if (uiHandleStreamListeners_.find(slotFull) == uiHandleStreamListeners_.end()) {
            uiHandleStreamListeners_[slotFull]
                = host.addSlotListener(slotFull, [this, slotFull]() {
                      markUiSlotStreamDirty(slotFull);
                  });
        }
        // 这次给这个句柄整份快照并记下来: 之后的增量只发它变了的条目与删掉的条目
        stream.items.clear();
        for (const pluginxx::ui::ContentEntry& entry : host.contents(slotFull)) {
            Json        envelope = uiSlotItemJson(entry, handle);
            std::string text     = envelope.dump();
            stream.items.emplace(entry.itemId, std::move(text));
            items.push_back(std::move(envelope));
        }
    }
    Json out           = Json::object();
    out["handle"]      = static_cast<std::int64_t>(handle);
    out["slot"]        = slotFull;
    out["valid"]       = valid;
    out["slotVersion"] = static_cast<std::int64_t>(version);
    out["items"]       = std::move(items);
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::deactivateUiSlotOnIo(
    std::uint64_t                          handle,
    std::function<void(utilxx_base::Json)> done
) {
    std::string slot;
    if (const auto it = uiSlotHandleSlots_.find(handle); it != uiSlotHandleSlots_.end()) {
        slot = it->second;
        uiSlotHandleSlots_.erase(it);
    }
    const auto scopeId     = static_cast<pluginxx::ui::ContentHost::Handle>(handle);
    const bool validHandle = uiHost_ && uiHost_->scopeValid(scopeId);
    if (uiHost_) {
        uiHost_->deactivate(scopeId);
    }
    // 无效句柄激活时没有条目流 (见 activateUiSlotOnIo), 取消时也没有这一条
    if (validHandle) {
        uiHandleStreams_.erase(scopeId);
        const auto listIt = uiSlotHandles_.find(slot);
        if (listIt != uiSlotHandles_.end()) {
            auto& handles = listIt->second;
            handles.erase(std::remove(handles.begin(), handles.end(), scopeId), handles.end());
            if (handles.empty()) {
                // 这个位置没有经 FFI 激活的挂载点了: 监听摘掉 (不推事件)。
                // 挂载点的版本号跟着句柄一起没了: 重新激活是新句柄，自己的版本从 1 起
                uiSlotHandles_.erase(listIt);
                uiDirtySlotStreams_.erase(slot);
                if (uiHost_) {
                    const auto listenIt = uiHandleStreamListeners_.find(slot);
                    if (listenIt != uiHandleStreamListeners_.end()) {
                        uiHost_->removeSlotListener(slot, listenIt->second);
                        uiHandleStreamListeners_.erase(listenIt);
                    }
                }
            }
        }
    }
    Json out     = Json::object();
    out["slot"]   = slot;
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::updateUiSlotScopeOnIo(
    std::uint64_t                          handle,
    bool                                   hasArgs,
    utilxx_base::Json                      args,
    bool                                   hasValues,
    utilxx_base::Json                      values,
    std::function<void(utilxx_base::Json)> done
) {
    bool valid = false;
    if (uiHost_) {
        auto&                        host    = *uiHost_;
        const auto                   scopeId = static_cast<pluginxx::ui::ContentHost::Handle>(handle);
        const pluginxx::ui::UiScope* scope   = host.scopeOf(scopeId);
        if (scope != nullptr) {
            Json nextArgs   = hasArgs ? std::move(args) : scope->args;
            Json nextValues = hasValues ? std::move(values) : scope->values;
            valid           = host.updateScope(scopeId, nextArgs, nextValues);
        }
    }
    Json out    = Json::object();
    out["valid"] = valid;
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::setUiSlotSelectedOnIo(
    std::string                            slot,
    std::string                            itemId,
    std::function<void(utilxx_base::Json)> done
) {
    const std::string slotFull = uiSlotCatalog_.fullName(slot);
    std::string       selected;
    if (!itemId.empty()) {
        selected = itemId;
        // 允许传短名: 在这个插槽的注册里找到对应的全名
        if (selected.rfind("plugin.", 0) != 0) {
            for (const auto& reg : uiHost().registrations(slotFull)) {
                if (reg.id == selected || reg.itemId == selected) {
                    selected = reg.itemId;
                    break;
                }
            }
        }
    }
    uiHost().setSelected(slotFull, selected);
    Json out       = Json::object();
    out["slot"]     = slotFull;
    out["selected"] = selected;
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::setUiSlotRouteOnIo(
    std::string                            slot,
    std::string                            route,
    std::function<void(utilxx_base::Json)> done
) {
    const std::string slotFull = uiSlotCatalog_.fullName(slot);
    uiHost().setRoute(slotFull, route);
    Json out    = Json::object();
    out["slot"]  = slotFull;
    out["route"] = route;
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::listUiSlotRegistrationsOnIo(
    std::string                            slot,
    std::function<void(utilxx_base::Json)> done
) {
    const std::string slotFull = uiSlotCatalog_.fullName(slot);
    auto&             host     = uiHost();
    Json              items    = Json::array();
    for (const pluginxx::ui::ContentRegistration& reg : host.registrations(slotFull)) {
        Json item      = Json::object();
        item["itemId"]  = reg.itemId;
        item["id"]      = reg.id;
        item["plugin"]  = reg.plugin;
        item["slot"]    = reg.slot;
        if (!reg.title.empty()) {
            item["title"] = reg.title;
        }
        if (!reg.subtitle.empty()) {
            item["subtitle"] = reg.subtitle;
        }
        if (!reg.routes.empty()) {
            Json routes = Json::array();
            for (const std::string& route : reg.routes) {
                routes.push_back(route);
            }
            item["routes"] = std::move(routes);
        }
        item["order"]         = reg.order;
        item["seq"]           = reg.seq;
        item["minIntervalMs"] = reg.minIntervalMs;
        Json inputs = Json::array();
        for (const std::string& input : reg.inputs) {
            inputs.push_back(input);
        }
        item["inputs"] = std::move(inputs);
        const pluginxx::ui::RenderedContent rendered = host.rendered(reg.itemId);
        item["rev"] = rendered.rev;
        if (rendered.hasError) {
            item["error"] = rendered.error;
        }
        items.push_back(std::move(item));
    }
    Json out    = Json::object();
    out["slot"]  = slotFull;
    out["items"] = std::move(items);
    if (done) {
        done(std::move(out));
    }
}

void ClientUiContentController::markUiSlotStreamDirty(std::string_view slot) {
    const auto it = uiSlotHandles_.find(slot);
    if (it == uiSlotHandles_.end() || it->second.empty()) {
        return; // 没有经 FFI 激活的挂载点: 不推增量
    }
    uiDirtySlotStreams_.insert(std::string{slot});
    if (uiSlotFlushPosted_) {
        return;
    }
    uiSlotFlushPosted_ = true;
    auto self          = mgr_->shared_from_this();
    // 同一条处理里的多次通知合并到下一次事件循环再推
    asio::post(mgr_->ioExecutor(), [self]() { self->content_->flushUiSlotStreams(); });
}

void ClientUiContentController::flushUiSlotStreams() {
    uiSlotFlushPosted_ = false;
    if (!uiHost_ || uiDirtySlotStreams_.empty()) {
        uiDirtySlotStreams_.clear();
        return;
    }
    std::set<std::string, std::less<>> dirty;
    dirty.swap(uiDirtySlotStreams_);
    for (const std::string& slot : dirty) {
        const auto listIt = uiSlotHandles_.find(slot);
        if (listIt == uiSlotHandles_.end() || listIt->second.empty()) {
            continue;
        }
        // 每个挂载点句柄按自己的作用域各算一方条目: 同一位置的多个挂载点互不影响
        const std::vector<std::uint64_t> handles = listIt->second;
        for (const std::uint64_t handle : handles) {
            const auto streamIt = uiHandleStreams_.find(handle);
            if (streamIt == uiHandleStreams_.end()) {
                continue;
            }
            UiHandleStream& stream = streamIt->second;
            std::map<std::string, std::string, std::less<>> next;
            Json                                            items = Json::array();
            for (const pluginxx::ui::ContentEntry& entry : uiHost_->contents(slot)) {
                Json        envelope = uiSlotItemJson(entry, handle);
                std::string text     = envelope.dump();
                next.emplace(entry.itemId, text);
                const auto previous = stream.items.find(entry.itemId);
                if (previous == stream.items.end() || previous->second != text) {
                    items.push_back(std::move(envelope));
                }
            }
            Json removed = Json::array();
            for (const auto& [itemId, text] : stream.items) {
                (void)text;
                if (next.find(itemId) == next.end()) {
                    removed.push_back(itemId);
                }
            }
            if (items.empty() && removed.empty()) {
                continue; // 值变了但文档没变 (或变化不影响这个挂载点): 不推
            }
            ++stream.version;
            stream.items = std::move(next);
            if (!mgr_->uiAdapter_) {
                continue;
            }
            Json delta           = Json::object();
            delta["handle"]      = static_cast<std::int64_t>(handle);
            delta["slot"]        = slot;
            delta["slotVersion"] = static_cast<std::int64_t>(stream.version);
            delta["items"]       = std::move(items);
            delta["removed"]     = std::move(removed);
            mgr_->uiAdapter_->onSlotChanged(delta);
        }
    }
}

void ClientUiContentController::scheduleUiPump() {
    if (!uiHost_) {
        return;
    }
    uiHost_->schedulePump();
}

void ClientUiContentController::armUiPumpTimer(std::int64_t dueMs) {
    if (!uiPumpTimer_) {
        uiPumpTimer_ = std::make_shared<asio::steady_timer>(mgr_->ioExecutor());
    }
    uiPumpTimer_->expires_after(std::chrono::milliseconds(dueMs));
    // 弱引用: 定时器还没到点时管理器可以正常销毁
    std::weak_ptr<ClientPluginManager> weak = mgr_->weak_from_this();
    uiPumpTimer_->async_wait([weak](const std::error_code& ec) {
        if (ec) {
            return;
        }
        auto self = weak.lock();
        if (!self || !self->content_->uiHost_) {
            return;
        }
        // pump 之后 ContentHost 会自己再按“还差多久”排一次定时器
        self->content_->uiHost_->pump();
    });
}

bool ClientUiContentController::dispatchUiGeneration(
    std::string_view                      fullId,
    pluginxx::ui::ContentHost::CompleteFn complete
) {
    auto* content = uiContent_.findContent(fullId);
    if (content == nullptr || !usesUiRuntime(*content)) {
        return false;
    }
    auto inst = mgr_->find(content->plugin);
    if (!inst || !inst->enabled) {
        return false;
    }
    const std::string contextJson = clientUiContextJson(*content);
    auto generate  = content->spec.generate;
    void* userData = content->spec.user_data;
    auto  self     = mgr_->shared_from_this();
    const std::string key{fullId};
    // 一次生成的共享状态: 同步的 notify、晚到的 notify、异常与非空 error_out 都经它收尾,
    // 只有第一次生效 (见共享库 ui_generate.h)
    auto state    = std::make_shared<pluginxx::host::UiGenerateState>();
    state->finish = [self, key, complete = std::move(complete)](
                        int32_t status, std::string_view payload
                    ) mutable {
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
            [self,
             key,
             text = std::move(text),
             error = std::move(error),
             complete = std::move(complete)]() mutable {
                self->content_->finishUiGeneration(
                    key,
                    std::move(text),
                    std::move(error),
                    std::move(complete)
                );
            }
        );
    };
    const auto host = inst->hostView();
    // 投不到插件执行线程时返回 false, 调用方 (ContentHost 的 generate 回调) 会按失败收尾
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

void ClientUiContentController::finishUiGeneration(
    std::string                           fullId,
    std::string                           jsonText,
    std::string                           error,
    pluginxx::ui::ContentHost::CompleteFn complete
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
        complete({}, error);
        return;
    }
    if (!error.empty()) {
        XX_LOGW(
            "[client_plugin] `{}` content `{}` failed to generate: {}",
            plugin,
            fullId,
            error
        );
        // 失败保留上一份内容, 只记失败原因
        complete({}, error);
        return;
    }
    if (!acceptUiJsonSize(jsonText, "ui content", plugin)) {
        // 超限按"这一份不采用"处理: 保留上一份内容, 不让它进快照
        complete({}, "content too large");
        return;
    }
    // 写注册表（升 rev、存原文）并交给运行时（它自己记串行状态与“已处理到哪一版”）
    complete(jsonText, {});
    content = uiContent_.findContent(fullId);
    if (content == nullptr) {
        return;
    }
    // 文档变了: 绑定集合与远端需求跟着变
    refreshContentTopics(*content);
    publishUiContentSnapshot();
    if (mgr_->uiAdapter_) {
        mgr_->uiAdapter_->onContentUpdated(slot, shortId);
    }
}

/// 停用 / 卸载: 声明项、内容与自建插槽一起撤销
void ClientUiContentController::detachUiContent(std::string_view instanceName) {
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
    if (uiHost_) {
        uiHost_->detachPlugin(instanceName);
    }
    uiContent_.detachOwner(instanceName);
    publishUiContentSnapshot();
    if (mgr_->uiAdapter_) {
        for (const auto& [slot, shortId] : removed) {
            mgr_->uiAdapter_->onContentRemoved(slot, shortId);
        }
    }
}

// =====================================================================
// 工具行内容: 注册一份内容 → 按 (调用, 折叠/展开) 各生成一份
// =====================================================================

int ClientUiContentController::registerBuiltinToolContent(
    std::string_view     toolName,
    std::string_view     displayName,
    ClientToolRowContent content
) {
    if (toolName.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
    }
    const std::string fullId = fullUiIdOf(kBuiltinRendererOwner, toolName);
    if (fullId.empty()) {
        return PLUGINXX_RESULT_ERROR_ARG;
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
    // 覆盖注册会改内容的信息（插槽 / 显示名 / 依赖）：基础作用域的缓存作废
    uiContentScopes_.erase(fullId);
    publishUiContentSnapshot();
    // 接成按工具名的渲染器 (内容同步算, 不投递到插件线程)
    syncToolContentRenderer(nullptr, fullId);
    if (mgr_->uiAdapter_) {
        if (const auto* registered = uiContent_.findContent(fullId)) {
            mgr_->uiAdapter_->onContentRegistered(registered->slot, registered->id, registered->title);
        }
    }
    return PLUGINXX_RESULT_OK;
}

void ClientUiContentController::syncToolContentRenderer(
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
    // 适配数据按全名复用；撤销时移出表，进行中的生成任务自己持有 shared_ptr
    auto& bound = toolContentBindings_[std::string{fullId}];
    if (!bound) {
        bound = std::make_shared<ClientToolContentBinding>();
    }
    if (bound->lease) {
        bound->lease->alive.store(false, std::memory_order_release);
    }
    bound->manager         = mgr_;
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
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur      = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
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
        mgr_->uiRegistry_ = std::move(cur);
    }
}

void ClientUiContentController::removeToolContentRenderer(std::string_view fullId) {
    const auto it = toolContentBindings_.find(std::string{fullId});
    if (it == toolContentBindings_.end() || !it->second) {
        return;
    }
    // 先移出表：进行中的生成任务各自持有绑定对象的 shared_ptr（并靠 active 判活），
    // 最后一份引用释放后对象回收；同一全名再注册时重建
    const auto binding = std::move(it->second);
    toolContentBindings_.erase(it);
    if (!binding->active.exchange(false, std::memory_order_acq_rel)) {
        return; // 已经摘过了
    }
    if (binding->lease) {
        binding->lease->alive.store(false, std::memory_order_release);
    }
    void* const                 raw = binding.get();
    std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
    auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
    cur->toolRenderers.erase(
        std::remove_if(
            cur->toolRenderers.begin(),
            cur->toolRenderers.end(),
            [raw](const ClientToolRenderReg& r) { return r.binding.get() == raw; }
        ),
        cur->toolRenderers.end()
    );
    mgr_->uiRegistry_ = std::move(cur);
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
        return AGENTXX_RESULT_ERROR_STATE;
    }
    if (input == nullptr || notify == nullptr || notify->done == nullptr) {
        pluginxx::setTableOpError(error_out, "tool content renderer needs input and notify");
        return AGENTXX_RESULT_ERROR_ARG;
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

    auto                    state  = std::make_shared<ToolContentDoneState>();
    state->outer                   = *notify;
    auto                    called = state->called;
    {
        std::lock_guard<std::mutex> lock(toolContentStateMutex());
        toolContentStates()[state.get()] = state;
    }
    PluginxxOperatorNotify  forward{&ClientPluginManager::toolContentDone, state.get()};
    const PluginxxStringView ctxView{contextJson.data(), static_cast<uint64_t>(contextJson.size())};
    PluginxxString          error{nullptr, 0};
    try {
        binding->generate(binding->hostView, &ctxView, binding->generateUd, &forward, &error);
    } catch (const std::exception& e) {
        pluginxx::setTableOpError(error_out, e.what());
        if (!called->load(std::memory_order_acquire)) {
            releaseToolContentState(state.get());
        }
        return AGENTXX_RESULT_ERROR_INTERNAL;
    } catch (...) {
        pluginxx::setTableOpError(error_out, "the generate function threw");
        if (!called->load(std::memory_order_acquire)) {
            releaseToolContentState(state.get());
        }
        return AGENTXX_RESULT_ERROR_INTERNAL;
    }
    if (error.data != nullptr) {
        const std::string reason{error.data, static_cast<size_t>(error.size)};
        pluginxx::hostMemoryFree(error.data);
        pluginxx::setTableOpError(error_out, reason);
        if (!called->load(std::memory_order_acquire)) {
            releaseToolContentState(state.get());
        }
        return AGENTXX_RESULT_ERROR_INTERNAL;
    }
    return PLUGINXX_RESULT_OK;
}

void PLUGINXX_CALL ClientPluginManager::toolContentDone(
    void*                     user_data,
    int32_t                   status,
    const PluginxxStringView* payload
) {
    auto state = takeToolContentState(user_data);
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

// =====================================================================
// 管理器对外入口 (转发给内容控制器)
// =====================================================================

std::shared_ptr<const ClientUiSnapshot> ClientPluginManager::uiContentSnapshot() const {
    return content_->uiContentSnapshot();
}

int32_t ClientPluginManager::registerUiEntry(
    ClientPluginInstance*      inst,
    const PluginxxUiEntrySpec* spec
) {
    return content_->registerUiEntry(inst, spec);
}

int32_t ClientPluginManager::unregisterUiEntry(
    ClientPluginInstance* inst,
    std::string_view      itemId
) {
    return content_->unregisterUiEntry(inst, itemId);
}

std::string ClientPluginManager::listUiEntries(ClientPluginInstance* inst) const {
    return content_->listUiEntries(inst);
}

int32_t ClientPluginManager::registerUiContent(
    ClientPluginInstance*        inst,
    const PluginxxUiContentSpec* spec
) {
    return content_->registerUiContent(inst, spec);
}

int32_t ClientPluginManager::unregisterUiContent(
    ClientPluginInstance* inst,
    std::string_view      id
) {
    return content_->unregisterUiContent(inst, id);
}

int32_t ClientPluginManager::pushUiContent(
    ClientPluginInstance* inst,
    std::string_view      id,
    std::string_view      contentJson
) {
    return content_->pushUiContent(inst, id, contentJson);
}

std::string ClientPluginManager::listUiContents(ClientPluginInstance* inst) const {
    return content_->listUiContents(inst);
}

int32_t ClientPluginManager::updateUiSlot(
    ClientPluginInstance* inst,
    std::string_view      slot,
    std::string_view      idsJson
) {
    return content_->updateUiSlot(inst, slot, idsJson);
}

int32_t ClientPluginManager::defineUiSlot(
    ClientPluginInstance*     inst,
    const PluginxxUiSlotSpec* spec
) {
    return content_->defineUiSlot(inst, spec);
}

int32_t ClientPluginManager::undefineUiSlot(ClientPluginInstance* inst, std::string_view slot) {
    return content_->undefineUiSlot(inst, slot);
}

std::string ClientPluginManager::listUiSlots(ClientPluginInstance* inst) const {
    return content_->listUiSlots(inst);
}

bool ClientPluginManager::requestUiContentRefresh(std::string_view fullId) {
    return content_->requestUiContentRefresh(fullId);
}

void ClientPluginManager::attachUiSlot(std::string_view slot) {
    content_->attachUiSlot(slot);
}

void ClientPluginManager::detachUiSlot(std::string_view slot) {
    content_->detachUiSlot(slot);
}

void ClientPluginManager::activateUiSlot(
    std::string                            slot,
    std::vector<std::string>               ids,
    utilxx_base::Json                      args,
    utilxx_base::Json                      values,
    std::uint64_t                          parent,
    std::function<void(utilxx_base::Json)> done
) {
    content_->activateUiSlot(
        std::move(slot),
        std::move(ids),
        std::move(args),
        std::move(values),
        parent,
        std::move(done)
    );
}

void ClientPluginManager::deactivateUiSlot(
    std::uint64_t                          handle,
    std::function<void(utilxx_base::Json)> done
) {
    content_->deactivateUiSlot(handle, std::move(done));
}

void ClientPluginManager::updateUiSlotScope(
    std::uint64_t                          handle,
    bool                                   hasArgs,
    utilxx_base::Json                      args,
    bool                                   hasValues,
    utilxx_base::Json                      values,
    std::function<void(utilxx_base::Json)> done
) {
    content_->updateUiSlotScope(
        handle,
        hasArgs,
        std::move(args),
        hasValues,
        std::move(values),
        std::move(done)
    );
}

void ClientPluginManager::setUiSlotSelected(
    std::string                            slot,
    std::string                            itemId,
    std::function<void(utilxx_base::Json)> done
) {
    content_->setUiSlotSelected(std::move(slot), std::move(itemId), std::move(done));
}

void ClientPluginManager::setUiSlotRoute(
    std::string                            slot,
    std::string                            route,
    std::function<void(utilxx_base::Json)> done
) {
    content_->setUiSlotRoute(std::move(slot), std::move(route), std::move(done));
}

void ClientPluginManager::listUiSlotRegistrations(
    std::string                            slot,
    std::function<void(utilxx_base::Json)> done
) {
    content_->listUiSlotRegistrations(std::move(slot), std::move(done));
}

int ClientPluginManager::registerBuiltinToolContent(
    std::string_view     toolName,
    std::string_view     displayName,
    ClientToolRowContent content
) {
    return content_->registerBuiltinToolContent(toolName, displayName, std::move(content));
}

} // namespace plugin
} // namespace agentxx
