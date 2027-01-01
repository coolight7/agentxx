#include "ffi_client_plugin.h"

#include "ffi_client_io.h"
#include "ffi_runtime.h"

#include "agentxx/plugin/client/builtin_tool_renderers.h"
#include "agentxx/plugin/client/client_plugin_manager.h"

#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/post.hpp"
#include "asio/use_future.hpp"
#include "fmt/format.h"
#include "utilxx_base/log.h"

#include <chrono>
#include <exception>
#include <future>
#include <utility>

namespace agentxx {
namespace ffi {

namespace {

using utilxx_base::Json;

/// AgentxxStringView → std::string (空视图给空串)
std::string strOf(const AgentxxStringView& sv) {
    return std::string{toSv(&sv)};
}

/// JSON 文本 → JSON 值; 解析失败时退回原文 (对象/数组字段用, 让诊断页能看出原文)
Json parseOrText(std::string_view text) {
    if (text.empty()) {
        return Json(nullptr);
    }
    try {
        return Json::parse(text);
    } catch (...) {
        return std::string{text};
    }
}

/// 发一条客户端插件事件 (仅 client io 线程; 端点已释放时丢弃)
///
/// payload 是对象: 这里补上 `kind` 字段, 其余字段由调用方给。
void emitClientUiEvent(
    const std::weak_ptr<FfiClientAgentIO>& io,
    std::string_view                       kind,
    Json                                   fields
) {
    auto endpoint = io.lock();
    if (!endpoint) {
        return;
    }
    if (!fields.is_object()) {
        fields = Json::object();
    }
    fields["kind"] = std::string{kind};
    endpoint->emitEvent(AGENTXX_FFI_EVENT_CLIENT_PLUGIN, fields.dump());
}

/// 客户端插件 UI 适配器: 管理器信号 → FFI 事件
///
/// 回调都在 client io 线程 (客户端插件的执行线程默认就是这条线), 因此直接发事件,
/// 不做跨线程投递。嵌入方程序 (Flutter) 收到事件后自己决定重绘 / 取内容 / 弹浮层。
class FfiPluginUiAdapter final : public plugin::PluginUiAdapter {
public:

    FfiPluginUiAdapter(
        std::weak_ptr<FfiClientAgentIO>            io,
        std::string                                capabilitiesJson,
        std::weak_ptr<plugin::ClientPluginManager> manager
    ) :
        io_(std::move(io)),
        capabilitiesJson_(std::move(capabilitiesJson)),
        manager_(std::move(manager)) {}

    // ---- 声明层: 支持哪些接口 + 能画什么 ----

    /// 支持的客户端接口表与子能力: 与 TUI 同一份完整客户端界面集
    /// (清单在 plugin_interfaces 里; 定时器/快捷键由本库实现, 区域尺寸由嵌入方程序
    /// 经 agentxx_ffi_client_ui_region 上报)
    plugin::InterfaceSet supportedInterfaces() const override {
        return plugin::clientUiFullInterfaceSet();
    }

    /// 能力段: 由嵌入方程序在 config_json 的 `clientUi.capabilities` 里如实给出
    /// (空串 = 不发布, 插件按"描述层全支持"处理)
    std::string uiCapabilitiesJson() const override {
        return capabilitiesJson_;
    }

    // ---- 信号回调 (client io 线程; 快速返回) ----

    void onContentRegistered(
        const std::string& slot,
        const std::string& shortId,
        const std::string& title
    ) override {
        emit("content_registered", Json{{"slot", slot}, {"id", shortId}, {"title", title}});
    }

    void onContentRemoved(const std::string& slot, const std::string& shortId) override {
        emit("content_removed", Json{{"slot", slot}, {"id", shortId}});
    }

    void onContentUpdated(const std::string& slot, const std::string& shortId) override {
        Json fields = Json{{"slot", slot}, {"id", shortId}};
        // 原有字段 slot / id 不变; 再附这一份的版本与失败原因, 嵌入方程序不必再取一次内容
        if (auto mgr = manager_.lock()) {
            if (auto snapshot = mgr->uiContentSnapshot()) {
                if (const auto* content = snapshot->contentOf(slot, shortId)) {
                    fields["fullId"]          = content->fullId;
                    fields["rev"]             = content->rev;
                    fields["documentVersion"] = content->documentVersion;
                    fields["hasResult"]       = content->hasResult;
                    fields["hasContent"]      = !content->json.empty();
                    fields["hasAnimation"]    = content->hasAnimation;
                    fields["error"]           = content->error;
                }
            }
        }
        emit("content_updated", std::move(fields));
    }

    /// 激活中的插槽有条目变化: 原样转成 `slot_changed` 事件
    void onSlotChanged(const Json& delta) override {
        emit("slot_changed", delta);
    }

    void onToast(const std::string& text, int level) override {
        emit("toast", Json{{"text", text}, {"level", level}});
    }

    /// 插件要求代发一条用户消息 (与用户自己输入同排队语义);
    /// 由嵌入方程序用 input.send 一类操作真正发出, 本层只转发
    void sendPluginMessage(const std::string& text) override {
        emit("send_message", Json{{"text", text}});
    }

    /// 插件请求取消当前轮次 (等价于用户按 Esc)
    void requestCancel(const std::string& sessionId) override {
        emit("request_cancel", Json{{"sessionId", sessionId}});
    }

    /// client → agent 的跨端插件数据; 嵌入方程序收到后发给对端
    /// 返回 true = 已交给嵌入方程序 (本层不等结果)
    bool sendPluginData(const std::string& topic, const std::string& json) override {
        emit("plugin_data", Json{{"topic", topic}, {"json", json}});
        return true;
    }

    void onOverlayOpen(
        const std::string& plugin,
        int                kind,
        const std::string& title,
        const std::string& payload,
        const std::string& extraJson
    ) override {
        emit(
            "overlay_open",
            Json{
                {"plugin",    plugin   },
                {"kind",      kind     },
                {"title",     title    },
                {"payload",   payload  },
                {"extraJson", extraJson}
        }
        );
    }

    void onOverlayUpdated(const std::string& plugin, const std::string& payload, uint64_t rev)
        override {
        emit(
            "overlay_updated",
            Json{
                {"plugin",  plugin },
                {"payload", payload},
                {"rev",     rev    },
        }
        );
    }

    void onOverlayClose(const std::string& plugin) override {
        emit("overlay_close", Json{{"plugin", plugin}});
    }

    void onToolRenderUpdated(const std::string& toolCallId, const std::string& toolName) override {
        emit(
            "tool_render_updated",
            Json{{"toolCallId", toolCallId}, {"toolName", toolName}}
        );
    }

private:

    void emit(std::string_view kind, Json fields) {
        emitClientUiEvent(io_, kind, std::move(fields));
    }

    std::weak_ptr<FfiClientAgentIO>            io_;
    std::string                                capabilitiesJson_;
    /// 取内容快照用 (`content_updated` 里带上这一份的版本与失败原因)
    std::weak_ptr<plugin::ClientPluginManager> manager_;
};

} // namespace

// ---------------------------------------------------------------------------
// 构造 / 创建
// ---------------------------------------------------------------------------

FfiClientPluginService::FfiClientPluginService(
    asio::any_io_executor           ex,
    std::weak_ptr<FfiClientAgentIO> io,
    FfiClientPluginOptions          options
) :
    ex_(std::move(ex)),
    io_(std::move(io)),
    options_(std::move(options)) {
    if (!options_.enabled) {
        return; // 回退开关: 不建管理器, 状态 = disabled, 全部入口给"空结果"
    }
    try {
        setManager(std::make_shared<plugin::ClientPluginManager>(ex_, options_.workerThreads));
        setState(State::Loading);
    } catch (const std::exception& e) {
        XX_LOGE("[ffi] client plugin manager create failed: {}", e.what());
        setState(State::LoadFailed, e.what());
    } catch (...) {
        XX_LOGE("[ffi] client plugin manager create failed: unknown exception");
        setState(State::LoadFailed, "unknown exception");
    }
}

FfiClientPluginService::~FfiClientPluginService() {
    // 正常路径下 stop() 已经卸载完并把管理器交回 client io 线程释放;
    // 走到这里还有引用说明没启动成功, 直接释放即可 (没有任何插件回调在跑)
    setManager(nullptr);
}

const char* FfiClientPluginService::stateName(State state) noexcept {
    switch (state) {
        case State::Disabled:
            return "disabled";
        case State::Loading:
            return "loading";
        case State::LoadFailed:
            return "load_failed";
        case State::Loaded:
            return "loaded";
    }
    return "unknown";
}

FfiClientPluginService::State FfiClientPluginService::state() const {
    std::lock_guard<std::mutex> lock(managerMutex_);
    return state_;
}

std::string FfiClientPluginService::loadError() const {
    std::lock_guard<std::mutex> lock(managerMutex_);
    return loadError_;
}

std::shared_ptr<plugin::ClientPluginManager> FfiClientPluginService::manager() const {
    std::lock_guard<std::mutex> lock(managerMutex_);
    return manager_;
}

void FfiClientPluginService::setManager(std::shared_ptr<plugin::ClientPluginManager> mgr) {
    std::lock_guard<std::mutex> lock(managerMutex_);
    manager_ = std::move(mgr);
}

void FfiClientPluginService::setState(State state, std::string error) {
    std::lock_guard<std::mutex> lock(managerMutex_);
    state_     = state;
    loadError_ = std::move(error);
}

std::shared_ptr<FfiClientPluginService> FfiClientPluginService::create(
    asio::any_io_executor           ex,
    std::weak_ptr<FfiClientAgentIO> io,
    FfiClientPluginOptions          options
) {
    return std::shared_ptr<FfiClientPluginService>(
        new FfiClientPluginService(std::move(ex), std::move(io), std::move(options))
    );
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

void FfiClientPluginService::start() {
    if (!manager()) {
        return; // 没启用或管理器创建失败: 状态与原因已经在 snapshot 里
    }
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto self = shared_from_this();
    asio::co_spawn(
        ex_,
        [self]() -> asio::awaitable<void> {
            co_await self->loadAsync();
        },
        asio::detached
    );
}

asio::awaitable<void> FfiClientPluginService::loadAsync() {
    auto mgr = manager();
    if (!mgr) {
        co_return;
    }
    std::string failure;
    try {
        // 适配器要在加载之前注入: 加载时会读能力段, 插件注册的回调也经它转发
        mgr->setUiAdapter(
            std::make_shared<FfiPluginUiAdapter>(
                io_,
                options_.capabilitiesJson,
                std::weak_ptr<plugin::ClientPluginManager>{mgr}
            )
        );
        mgr->setSessionId(options_.sessionId);
        mgr->setDataDir(options_.dataDir);
        mgr->setLanguage(options_.language);
        // 动画等级: disabled 时插件注册定时器一律失败 (插件据此降级成静态展示)
        mgr->setAnimationEnabled(options_.animationLevel != "disabled");
        // lib 内置工具 (没有对应插件) 的工具行内容, 须在任何工具消息渲染前登记
        plugin::registerBuiltinToolRows(*mgr);
        // 端点事件 (会话/连接/增量/跨端数据) → 插件订阅分发
        if (auto endpoint = io_.lock()) {
            endpoint->setEventSink(mgr);
        }
        if (!options_.plugins.empty()) {
            co_await mgr->loadConfiguredClientPlugins(options_.plugins);
        }
    } catch (const std::exception& e) {
        failure = e.what();
        XX_LOGE("[ffi] client plugin load failed: {}", failure);
    } catch (...) {
        failure = "unknown exception";
        XX_LOGE("[ffi] client plugin load failed: unknown exception");
    }

    setState(failure.empty() ? State::Loaded : State::LoadFailed, failure);

    // 加载结束 (含失败): 让嵌入方程序重取一次快照
    // (插件在 start 事务里注册的声明项/内容此时才齐全)
    Json names   = Json::array();
    Json skipped = Json::array();
    for (const auto& item : mgr->list()) {
        names.push_back(item.name);
    }
    for (const auto& [name, reason] : mgr->skippedPlugins()) {
        skipped.push_back(Json{{"name", name}, {"reason", reason}});
    }
    Json payload = Json::object();
    payload["count"]   = names.size();
    payload["plugins"] = std::move(names);
    payload["skipped"] = std::move(skipped);
    payload["state"]   = stateName(state());
    if (!failure.empty()) {
        payload["error"] = failure;
    }
    emitEvent("plugins_loaded", payload.dump());
    if (!failure.empty()) {
        // 失败原因单独发一条, 只等 `load_failed` 的嵌入方程序也能看到
        emitEvent("load_failed", Json{{"error", failure}, {"state", stateName(state())}}.dump());
    }
}

std::future<bool> FfiClientPluginService::stop() {
    auto mgr = manager();
    if (!mgr) {
        return {};
    }
    // 管理器从这里起由卸载协程持有: 卸载在 client io 线程上跑, 协程结束时
    // 在那条线程上释放它, 不再靠投递空函数决定析构发生在哪条线程
    setManager(nullptr);
    // 卸载要跑在 client io 线程上 (插件的 stop/destroy 回调在那条线执行);
    // 调用方在停 client io 之前等这个 future
    return asio::co_spawn(
        ex_,
        [mgr]() -> asio::awaitable<bool> {
            co_return co_await mgr->shutdownAsync(std::chrono::seconds{20});
        },
        asio::use_future
    );
}

void FfiClientPluginService::setSessionId(std::string sessionId) {
    auto mgr = manager();
    if (!mgr) {
        return;
    }
    asio::post(ex_, [mgr, id = std::move(sessionId)]() { mgr->setSessionId(id); });
}

void FfiClientPluginService::setLanguage(std::string language) {
    auto mgr = manager();
    if (!mgr) {
        return;
    }
    asio::post(ex_, [mgr, lang = std::move(language)]() { mgr->setLanguage(lang); });
}

void FfiClientPluginService::emitEvent(std::string_view kind, std::string payloadJson) {
    Json fields;
    try {
        fields = Json::parse(payloadJson);
    } catch (...) {
        fields = Json::object();
    }
    emitClientUiEvent(io_, kind, std::move(fields));
}

// ---------------------------------------------------------------------------
// 查询与交互 (任意线程)
// ---------------------------------------------------------------------------

std::string FfiClientPluginService::fullIdOf(
    std::string_view                id,
    const plugin::ClientUiSnapshot& snapshot
) {
    if (id.empty()) {
        return {};
    }
    if (const auto* content = snapshot.contentByFullIdOf(id)) {
        return content->fullId;
    }
    if (id.find('.') != std::string_view::npos) {
        return {}; // 带点的按全名处理, 不再当短名猜
    }
    // 短名: 只有唯一命中才算 (多个插件用同一个短名时不猜)
    std::string hit;
    if (!snapshot.contentByShortName.empty()) {
        // 快照已建好查找表: 每个插槽按短名查一次, 跨插槽仍按全名判重
        for (const auto& [slot, byShort] : snapshot.contentByShortName) {
            (void)slot;
            const auto it = byShort.find(id);
            if (it == byShort.end()) {
                continue;
            }
            if (!hit.empty() && hit != it->second->fullId) {
                return {};
            }
            hit = it->second->fullId;
        }
        return hit;
    }
    // 手动构造的快照 (测试) 没有建查找表: 逐项扫描
    for (const auto& content : snapshot.contents) {
        if (content->id != id) {
            continue;
        }
        if (!hit.empty() && hit != content->fullId) {
            return {};
        }
        hit = content->fullId;
    }
    return hit;
}

std::string FfiClientPluginService::fullIdOf(std::string_view id) const {
    auto mgr = manager();
    if (!mgr || id.empty()) {
        return {};
    }
    auto snapshot = mgr->uiContentSnapshot();
    if (!snapshot) {
        return {};
    }
    return fullIdOf(id, *snapshot);
}

utilxx_base::Json FfiClientPluginService::buildSnapshotLists(
    const plugin::ClientUiSnapshot* snapshot,
    const plugin::ClientUiRegistry* registry
) const {
    Json entries  = Json::array();
    Json contents = Json::array();
    Json slots    = Json::array();
    Json commands = Json::array();
    Json keybinds = Json::array();
    if (snapshot != nullptr) {
        for (const auto& entry : snapshot->entries) {
            entries.push_back(
                Json{
                    {"plugin",  entry->plugin                          },
                    {"id",      entry->id                              },
                    {"shortId", entry->shortId                         },
                    {"slot",    entry->type                            },
                    {"data",    parseOrText(entry->dataJson)           },
                    {"order",   entry->order                           },
            }
            );
        }
        for (const auto& content : snapshot->contents) {
            contents.push_back(
                Json{
                    {"plugin",          content->plugin                        },
                    {"fullId",          content->fullId                        },
                    {"id",              content->id                            },
                    {"slot",            content->slot                          },
                    {"title",           content->title                         },
                    {"depict",          content->depict                        },
                    {"deps",            parseOrText(content->depsJson)          },
                    {"order",           content->order                         },
                    {"seq",             content->seq                           },
                    {"rev",             content->rev                           },
                    {"hasResult",       content->hasResult                     },
                    {"hasContent",      !content->json.empty()               },
                    {"documentVersion", content->documentVersion             },
                    {"hasAnimation",    content->hasAnimation                  },
                    {"error",           content->error                         },
            }
            );
        }
        for (const auto& slot : snapshot->slots) {
            slots.push_back(
                Json{{"plugin", slot->plugin}, {"id", slot->id}, {"kind", slot->kind}}
            );
        }
    }
    if (registry != nullptr) {
        for (const auto& command : registry->commands) {
            commands.push_back(
                Json{
                    {"plugin",      command.plugin     },
                    {"name",        command.name       },
                    {"description", command.description}
            }
            );
        }
        // 快捷键取自同一份注册表快照 (与 commands 一致), 不再单独查一次管理器
        for (const auto& keybind : registry->keybinds) {
            keybinds.push_back(
                Json{
                    {"plugin",      keybind.plugin     },
                    {"keys",        keybind.keys       },
                    {"description", keybind.description}
            }
            );
        }
    }
    Json out       = Json::object();
    out["entries"]  = std::move(entries);
    out["contents"] = std::move(contents);
    out["slots"]    = std::move(slots);
    out["commands"] = std::move(commands);
    out["keybinds"] = std::move(keybinds);
    return out;
}

std::string FfiClientPluginService::snapshotJson() const {
    Json out = Json::object();
    out["enabled"]        = options_.enabled;
    // 状态与失败原因: "没启用"与"启用了但创建/加载失败"分得开 (加载中也有明确标记)
    out["state"]          = stateName(state());
    out["loaded"]         = state() == State::Loaded;
    out["error"]          = loadError();
    out["kind"]           = options_.kind;
    out["animationLevel"] = options_.animationLevel;
    out["capabilities"]   = parseOrText(options_.capabilitiesJson);

    Json plugins = Json::array();
    Json skipped = Json::array();
    // 五个列表 (声明项 / 内容 / 插槽 / 命令 / 快捷键) 依赖管理器的两份 COW 快照:
    // 快照没换时复用上次拼好的结果, 不再遍历一遍管理器状态
    Json lists;
    if (auto mgr = manager()) {
        for (const auto& item : mgr->list()) {
            plugins.push_back(
                Json{
                    {"name",        item.name                                        },
                    {"version",     item.version                                     },
                    {"description", item.description                                 },
                    {"path",        item.path                                        },
                    {"enabled",     item.enabled                                     },
                    {"commands",    item.commands                                     },
                    {"interfaces",
                     Json{
                            {"require",  item.requiredInterfaces},
                            {"optional", item.optionalInterfaces}
                     }}
            }
            );
        }
        for (const auto& [name, reason] : mgr->skippedPlugins()) {
            skipped.push_back(Json{{"name", name}, {"reason", reason}});
        }

        auto content  = mgr->uiContentSnapshot();
        auto registry = mgr->uiRegistrySnapshot();
        {
            std::lock_guard<std::mutex> lock(snapshotCacheMutex_);
            if (snapshotCache_.valid && snapshotCache_.content == content
                && snapshotCache_.registry == registry) {
                lists = snapshotCache_.lists;
            }
        }
        if (!lists.is_object()) {
            lists = buildSnapshotLists(content.get(), registry.get());
            std::lock_guard<std::mutex> lock(snapshotCacheMutex_);
            snapshotCache_.content  = std::move(content);
            snapshotCache_.registry = std::move(registry);
            snapshotCache_.lists    = lists;
            snapshotCache_.valid    = true;
        }
    }

    out["plugins"]  = std::move(plugins);
    out["skipped"]  = std::move(skipped);
    out["entries"]  = lists.is_object() ? std::move(lists["entries"]) : Json::array();
    out["contents"] = lists.is_object() ? std::move(lists["contents"]) : Json::array();
    out["slots"]    = lists.is_object() ? std::move(lists["slots"]) : Json::array();
    out["commands"] = lists.is_object() ? std::move(lists["commands"]) : Json::array();
    out["keybinds"] = lists.is_object() ? std::move(lists["keybinds"]) : Json::array();
    return out.dump();
}

std::string FfiClientPluginService::contentJson(std::string_view id) const {
    Json out     = Json::object();
    out["found"] = false;
    auto mgr     = manager();
    if (!mgr) {
        return out.dump();
    }
    // 一份快照里把"解析全名"和"取内容"都做完 (查找表 O(1), 不再逐项扫描)
    auto snapshot = mgr->uiContentSnapshot();
    if (!snapshot) {
        return out.dump();
    }
    const std::string fullId = fullIdOf(id, *snapshot);
    if (fullId.empty()) {
        return out.dump();
    }
    const auto* content = snapshot->contentByFullIdOf(fullId);
    if (content == nullptr) {
        return out.dump();
    }
    out["found"]           = true;
    out["id"]              = content->fullId;
    out["shortId"]         = content->id;
    out["slot"]            = content->slot;
    out["title"]           = content->title;
    out["rev"]             = content->rev;
    out["hasResult"]       = content->hasResult;
    out["hasContent"]      = !content->json.empty();
    out["documentVersion"] = content->documentVersion;
    out["hasAnimation"]    = content->hasAnimation;
    out["error"]           = content->error;
    // 内容本体保持原文: 嵌入方程序用描述层自己解析, 库不重复解析一遍
    out["json"] = content->json;
    out["data"] = content->data;
    return out.dump();
}

bool FfiClientPluginService::requestContent(std::string_view id) {
    auto mgr = manager();
    if (!mgr) {
        return false;
    }
    const std::string fullId = fullIdOf(id);
    if (fullId.empty()) {
        XX_LOGD("[ffi] client ui request: unknown content `{}`", id);
        return false;
    }
    return mgr->requestUiContentRefresh(fullId);
}

int32_t FfiClientPluginService::dispatchAction(
    const AgentxxClientUiAction& action,
    DispatchResult&              result
) {
    result = {};
    if (action.kind != AGENTXX_CLIENT_UI_ACTION_CALL) {
        // ROUTE / NONE 由嵌入方程序自己处理, 不算没命中插件
        result.reason = "route_or_none";
        return AGENTXX_FFI_OK;
    }
    // 未启用客户端插件: 回空结果 (与 ffi_api.h 的约定一致, 不做参数校验)
    auto mgr = manager();
    if (!mgr) {
        result.reason = "disabled";
        return AGENTXX_FFI_OK;
    }

    // 动作参数: args_json 与 value_json 浅合并 (控件值覆盖同名键)
    // - 入参是文本, 只在这里解析一次; 语法错与形状不对都回错, 不再静默当空对象
    Json              args      = Json::object();
    const std::string argsJson  = strOf(action.args_json);
    const std::string valueJson = strOf(action.value_json);
    if (!argsJson.empty()) {
        try {
            auto parsed = Json::parse(argsJson);
            if (!parsed.is_object()) {
                XX_LOGD("[ffi] client ui action: args_json must be a JSON object");
                return AGENTXX_FFI_ERROR_INVALID;
            }
            args = std::move(parsed);
        } catch (const std::exception& e) {
            XX_LOGD("[ffi] client ui action: invalid args_json ({})", e.what());
            return AGENTXX_FFI_ERROR_JSON;
        }
    }
    if (!valueJson.empty()) {
        try {
            auto parsed = Json::parse(valueJson);
            if (parsed.is_object()) {
                for (const auto& [key, value] : parsed.items()) {
                    args[key] = value;
                }
            } else {
                args["value"] = std::move(parsed);
            }
        } catch (const std::exception& e) {
            XX_LOGD("[ffi] client ui action: invalid value_json ({})", e.what());
            return AGENTXX_FFI_ERROR_JSON;
        }
    }

    const std::string ownerId  = strOf(action.owner_id);
    const std::string targetId = strOf(action.target_id);
    const std::string actionId = strOf(action.name);
    if (actionId.empty()) {
        XX_LOGD("[ffi] client ui action: empty name");
        return AGENTXX_FFI_ERROR_INVALID;
    }

    // 插件名: 显式给的优先; 否则从内容全名 plugin.<插件 id>.<短名> 推导
    std::string plugin = strOf(action.plugin);
    if (plugin.empty()) {
        const std::string&         source   = !ownerId.empty() ? ownerId : targetId;
        constexpr std::string_view kPrefix  = "plugin.";
        if (source.size() > kPrefix.size() && source.compare(0, kPrefix.size(), kPrefix) == 0) {
            const auto dot = source.find('.', kPrefix.size());
            if (dot != std::string::npos) {
                plugin = source.substr(kPrefix.size(), dot - kPrefix.size());
            }
        }
    }
    if (plugin.empty()) {
        // 推导不出插件: 过期的点击自然落空, 原因告诉调用方
        XX_LOGD("[ffi] client ui action: cannot resolve plugin (owner `{}`)", ownerId);
        result.reason = "no_plugin";
        return AGENTXX_FFI_OK;
    }

    // 归属键: 面板 / 段落 / 工具行的 id; 空串 = 实例级默认绑定
    const std::string owner = !targetId.empty() ? targetId : ownerId;

    // 实例代次: 插件重载后旧点击被丢弃 (管理器按代次复查)
    uint64_t generation = 0;
    if (auto registry = mgr->uiRegistrySnapshot()) {
        generation = registry->generationOf(plugin);
    }
    mgr->dispatchAction(plugin, owner, actionId, args.dump(), generation);
    result.accepted = true;
    result.plugin   = std::move(plugin);
    result.pending  = true;
    return AGENTXX_FFI_OK;
}

int32_t FfiClientPluginService::invokeCommand(
    std::string_view name,
    std::string_view argsJson,
    DispatchResult&  result
) {
    result = {};
    auto mgr = manager();
    if (!mgr) {
        result.reason = "disabled";
        return AGENTXX_FFI_OK;
    }
    if (name.empty() || !mgr->hasCommand(name)) {
        result.reason = "unknown_command";
        return AGENTXX_FFI_OK;
    }
    std::string args = "{}";
    if (!argsJson.empty()) {
        try {
            auto parsed = Json::parse(argsJson);
            if (!parsed.is_object()) {
                XX_LOGD("[ffi] client ui command `{}`: args_json must be a JSON object", name);
                return AGENTXX_FFI_ERROR_INVALID;
            }
            args = parsed.dump();
        } catch (const std::exception& e) {
            XX_LOGD("[ffi] client ui command `{}`: invalid args_json ({})", name, e.what());
            return AGENTXX_FFI_ERROR_JSON;
        }
    }
    // 命中的命令归谁: 从注册表快照查 (与 hasCommand 同一份命令名)
    if (auto registry = mgr->uiRegistrySnapshot()) {
        for (const auto& command : registry->commands) {
            if (command.name == name) {
                result.plugin = command.plugin;
                break;
            }
        }
    }
    mgr->postCommandInvocation(std::string{name}, std::move(args));
    result.accepted = true;
    result.pending  = true;
    return AGENTXX_FFI_OK;
}

void FfiClientPluginService::dispatchKeybind(std::string_view keys, DispatchResult& result) {
    result = {};
    auto mgr = manager();
    if (!mgr) {
        result.reason = "disabled";
        return;
    }
    if (keys.empty() || !mgr->hasKeybind(keys)) {
        result.reason = "unknown_keybind";
        return;
    }
    if (auto registry = mgr->uiRegistrySnapshot()) {
        for (const auto& keybind : registry->keybinds) {
            if (keybind.keys == keys) {
                result.plugin = keybind.plugin;
                break;
            }
        }
    }
    mgr->postKeybindInvocation(std::string{keys});
    result.accepted = true;
    result.pending  = true;
}

std::string FfiClientPluginService::toolRowJson(const AgentxxClientUiToolRowRequest& request) {
    const bool body = request.part == AGENTXX_CLIENT_UI_TOOL_BODY;

    Json out       = Json::object();
    out["part"]    = body ? "body" : "summary";
    out["matched"] = false;
    out["pending"] = false;
    out["isDecor"] = false;

    auto mgr = manager();
    if (!mgr) {
        return out.dump();
    }

    const std::string toolCallId = strOf(request.tool_call_id);
    const std::string toolName   = strOf(request.tool_name);
    const std::string argsJson   = strOf(request.args_json);
    const std::string resultText = strOf(request.result_text);
    const bool        finished   = request.finished != 0;
    const bool        isError    = request.error != 0;
    const int         maxWidth   = request.max_width;

    auto registry = mgr->uiRegistrySnapshot();
    auto cache    = mgr->toolRenderCache();

    plugin::ClientToolRenderRequest renderRequest;
    renderRequest.toolCallId = toolCallId;
    renderRequest.toolName   = toolName;
    renderRequest.argsJson   = argsJson;
    renderRequest.resultText = resultText;
    renderRequest.part
        = body ? plugin::ClientToolRenderPart::Expanded : plugin::ClientToolRenderPart::Collapsed;
    renderRequest.isFinished = finished;
    renderRequest.isError    = isError;
    renderRequest.maxWidth   = maxWidth;

    // 缓存未命中时投递一次渲染请求; 同键同输入已在执行就不重复投递
    auto submit = [&]() -> std::shared_ptr<const plugin::ClientToolRenderEntry> {
        const std::string key
            = plugin::ClientToolRenderRequest::keyFor(toolCallId, toolName, renderRequest.part);
        const uint64_t inputHash = renderRequest.inputHash();
        if (mgr->toolRenderInFlight(key, inputHash)) {
            return nullptr;
        }
        return mgr->requestToolRender(renderRequest);
    };

    if (!body) {
        auto result = plugin::renderClientToolCollapsed(
            registry.get(),
            cache.get(),
            toolCallId,
            toolName,
            argsJson,
            resultText,
            finished,
            isError,
            maxWidth
        );
        if (result.pending) {
            if (auto entry = submit(); entry != nullptr) {
                result.text    = entry->text;
                result.pending = false;
            }
        }
        out["matched"] = !result.text.empty();
        out["pending"] = result.pending;
        out["isDecor"] = result.isDecor;
        out["text"]    = result.text;
        return out.dump();
    }

    auto result = plugin::renderClientToolExpanded(
        registry.get(),
        cache.get(),
        toolCallId,
        toolName,
        argsJson,
        resultText,
        finished,
        isError,
        maxWidth
    );
    if (result.pending) {
        if (auto entry = submit(); entry != nullptr) {
            result.items   = entry->items;
            result.pending = false;
        }
    }
    out["matched"] = result.items.is_array() && !result.items.empty();
    out["pending"] = result.pending;
    out["isDecor"] = result.isDecor;
    out["items"]   = result.items.is_array() ? result.items : Json::array();
    return out.dump();
}

void FfiClientPluginService::reportRegion(
    std::string_view id,
    int              width,
    int              height,
    bool             visible
) {
    auto mgr = manager();
    if (!mgr || id.empty()) {
        return;
    }
    const std::string key{id};
    mgr->reportRegionSize(key, width, height);
    mgr->reportRegionVisible(key, visible);
}

void FfiClientPluginService::reportClientState(
    std::string_view connState,
    std::string_view progress
) {
    auto mgr = manager();
    if (!mgr) {
        return;
    }
    std::string state{connState.empty() ? std::string_view{"connecting"} : connState};
    std::string text{progress};
    asio::post(
        ex_,
        [mgr, state = std::move(state), text = std::move(text)]() {
            mgr->onConnStateChanged(state, text);
        }
    );
}

// ---------------------------------------------------------------------------
// 插槽激活组 (任意线程; 结果经 done 回调, 回调在 client io 线程)
// ---------------------------------------------------------------------------

void FfiClientPluginService::activateUiSlot(
    std::string                            slot,
    std::vector<std::string>               ids,
    utilxx_base::Json                      args,
    utilxx_base::Json                      values,
    int64_t                                parent,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(
                Json{{"handle", 0},
                     {"slot", slot},
                     {"valid", false},
                     {"slotVersion", 0},
                     {"items", Json::array()}}
            );
        }
        return;
    }
    mgr->activateUiSlot(
        std::move(slot),
        std::move(ids),
        std::move(args),
        std::move(values),
        static_cast<std::uint64_t>(parent),
        std::move(done)
    );
}

void FfiClientPluginService::deactivateUiSlot(
    int64_t                                handle,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(Json{{"slot", ""}});
        }
        return;
    }
    mgr->deactivateUiSlot(static_cast<std::uint64_t>(handle), std::move(done));
}

void FfiClientPluginService::updateUiSlotScope(
    int64_t                                handle,
    bool                                   hasArgs,
    utilxx_base::Json                      args,
    bool                                   hasValues,
    utilxx_base::Json                      values,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(Json{{"valid", false}});
        }
        return;
    }
    mgr->updateUiSlotScope(
        static_cast<std::uint64_t>(handle),
        hasArgs,
        std::move(args),
        hasValues,
        std::move(values),
        std::move(done)
    );
}

void FfiClientPluginService::setUiSlotSelected(
    std::string                            slot,
    std::string                            itemId,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(Json{{"slot", slot}, {"selected", itemId}});
        }
        return;
    }
    mgr->setUiSlotSelected(std::move(slot), std::move(itemId), std::move(done));
}

void FfiClientPluginService::setUiSlotRoute(
    std::string                            slot,
    std::string                            route,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(Json{{"slot", slot}, {"route", route}});
        }
        return;
    }
    mgr->setUiSlotRoute(std::move(slot), std::move(route), std::move(done));
}

void FfiClientPluginService::listUiSlotRegistrations(
    std::string                            slot,
    std::function<void(utilxx_base::Json)> done
) {
    auto mgr = manager();
    if (!mgr) {
        if (done) {
            done(Json{{"slot", slot}, {"items", Json::array()}});
        }
        return;
    }
    mgr->listUiSlotRegistrations(std::move(slot), std::move(done));
}

} // namespace ffi
} // namespace agentxx
