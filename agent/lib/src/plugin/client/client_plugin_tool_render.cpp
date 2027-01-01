///
/// 客户端工具语义渲染服务
///
/// - `ClientToolRenderCache`: 按 (调用, 折叠/展开) 分键存主程序拥有的语义结果;
/// - 工具行渲染 (`request` / `perform`): 从界面注册表找自定义渲染器 (插件内容优先,
///   未命中再取主程序内置工具行), 插件内容投递到插件执行线程, 内置工具行当场算;
///   结果到达后写缓存、重算广播需求并通知适配器;
/// - 工具消息装饰 (`updateToolDecor` / `refreshToolDecor`): 插件写入的展示声明,
///   广播变化时按原文重算, 结果真的变了才换版本号并通知界面。
#include "client_plugin_services.h"

#include "client_plugin_ui_binding.h"
#include "client_ui_surface.h"
#include "client_reply_slot.h"

#include "agentxx/plugin/api/client_plugin_api.h"
#include "pluginxx/runtime/op_driver.h"
#include "pluginxx/ui/parse.h"
#include "pluginxx/ui/value.h"
#include "utilxx_base/json.h"
#include "utilxx_base/log.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>

namespace agentxx {
namespace plugin {

namespace {

/// 工具行结果的两种形态
///
/// - 插件生成结果按内容约定交回 `{"json": <界面文档>, "data": <任意>}`（裸文档也接受）；
/// - 主程序内置工具行给的是纯文本（折叠头）或块数组文本（展开体）。
///
/// 收尾时统一按界面文档求值一次：静态生成器也能写 `broadcasts` 与 `$bind`，
/// 求值结果与这份文档读到的广播一起进缓存。
struct ToolRowPayload {
    utilxx_base::Json doc;   ///< 界面文档（null = 不是文档，按 `plain` 处理）
    utilxx_base::Json data;  ///< 生成结果里的 `data`（进 `local.data`）
    std::string       plain; ///< 纯文本（折叠头）
};

ToolRowPayload parseToolRowPayload(std::string_view text) {
    ToolRowPayload out;
    if (text.empty()) {
        return out;
    }
    utilxx_base::Json parsed;
    try {
        parsed = utilxx_base::Json::parse(std::string{text});
    } catch (...) {
        out.plain = std::string{text};
        return out;
    }
    if (parsed.is_object() && parsed.contains("json")) {
        out.doc = parsed["json"];
        if (const auto it = parsed.find("data"); it != parsed.end()) {
            out.data = *it;
        }
        return out;
    }
    if (parsed.is_array() || (parsed.is_object() && parsed.contains("blocks"))) {
        out.doc = std::move(parsed);
        return out;
    }
    out.plain = std::string{text};
    return out;
}

/// 库给出的引用集 → 依赖集（后者多一个生成输入集合）
UiBindTopics toUiTopics(pluginxx::ui::ValueRefs collected) {
    UiBindTopics out;
    out.all  = std::move(collected.all);
    out.live = std::move(collected.live);
    return out;
}

} // namespace

bool ClientToolRenderService::toolRenderInFlight(
    std::string_view key,
    uint64_t         inputHash
) const {
    return cache_ && cache_->inFlight(std::string{key}, inputHash);
}

std::shared_ptr<const ClientToolRenderEntry>
    ClientToolRenderService::request(const ClientToolRenderRequest& req) {
    if (req.toolName.empty()) {
        return nullptr;
    }
    const std::string key
        = ClientToolRenderRequest::keyFor(req.toolCallId, req.toolName, req.part);
    const uint64_t    input = req.inputHash();
    if (auto cached = cache_->lookup(key, input)) {
        return cached;
    }
    if (!cache_->beginRequest(key, input)) {
        // 已有同键同输入特征的请求在执行, 本次只回退通用渲染
        return nullptr;
    }
    // 未命中: 拷贝输入后投递到 client io 线程执行 renderer (UI 线程不进入插件代码)。
    // UI 线程与 io 线程是同一线程时 postToIo 会内联执行, 此时结果已在缓存里,
    // 直接再查一次即可返回, 不必等下一帧。
    auto self = mgr_->shared_from_this();
    try {
        mgr_->postToIo([self, req, key, input]() mutable {
            self->toolRender_->perform(std::move(req), std::move(key), input);
        });
    } catch (const std::exception& e) {
        XX_LOGW("[client_plugin] tool render request dropped: {}", e.what());
        cache_->endRequest(key, input);
        return nullptr;
    }
    return cache_->lookup(key, input);
}

void ClientToolRenderService::perform(
    ClientToolRenderRequest req,
    std::string             key,
    uint64_t                inputHash
) {
    // 请求对象供收尾求值使用（工具行文档里的绑定要读 `args.tool`）：用共享指针传递，
    // 避免在两处各拷一份大段参数与结果文本
    auto reqPtr = std::make_shared<const ClientToolRenderRequest>(std::move(req));

    ClientToolRenderEntry entry;
    entry.key        = key;
    entry.inputHash  = inputHash;
    entry.toolCallId = reqPtr->toolCallId;
    entry.toolName   = reqPtr->toolName;

    /// 本次没有自定义内容: 写一条未命中条目并清掉“进行中”标记
    /// (不清标记的话该键再也不会重新渲染)
    const auto storeUnmatched = [this, &entry, &key, inputHash]() {
        cache_->store(std::move(entry));
        cache_->endRequest(key, inputHash);
    };

    std::shared_ptr<const ClientUiRegistry> snapshot;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        snapshot = mgr_->uiRegistry_;
    }
    // 快照强引用保活: hit 指向快照内的注册记录, 后续插件回调期间不得失效
    // 查找顺序与 [renderClientToolCollapsed/Expanded] 一致: 插件内容优先,
    // 未命中再取主程序内置工具行
    const bool                       wantCollapsedFlag = (reqPtr->part == ClientToolRenderPart::Collapsed);
    const ClientToolRenderReg*       hit              = nullptr;
    const auto                       usable           = [wantCollapsedFlag](const ClientToolRenderReg& r) {
        return r.binding != nullptr
               && (wantCollapsedFlag ? r.binding->hasSummary() : r.binding->hasBody());
    };
    for (const auto& r : snapshot->toolRenderers) {
        if (r.toolName == reqPtr->toolName && usable(r) && r.binding->generate != nullptr) {
            hit = &r;
            break;
        }
    }
    if (!hit) {
        for (const auto& r : snapshot->toolRenderers) {
            if (r.toolName == reqPtr->toolName && usable(r)) {
                hit = &r;
                break;
            }
        }
    }
    if (!hit) {
        storeUnmatched();
        return;
    }
    entry.plugin = hit->plugin;

    // 插件内容才有实例与租约; 内置工具行归主程序自己, 不随插件禁用/卸载失效
    const bool                            isPluginContent = (hit->binding->generate != nullptr);
    std::shared_ptr<ClientPluginInstance> owner;
    if (isPluginContent) {
        if (!hit->binding->lease
            || !hit->binding->lease->alive.load(std::memory_order_acquire)) {
            storeUnmatched();
            return;
        }
        owner = hit->binding->lease->instance.lock();
        if (!owner || !owner->enabled || !owner->lifetime || !owner->lifetime->acceptsOperations()) {
            storeUnmatched();
            return;
        }
    }

    ClientToolRenderInput input{};
    input.toolCallId = reqPtr->toolCallId;
    input.toolName   = reqPtr->toolName;
    input.argsJson   = reqPtr->argsJson;
    input.resultText = reqPtr->resultText;
    input.finished   = reqPtr->isFinished;
    input.error      = reqPtr->isError;
    input.maxWidth   = reqPtr->maxWidth;
    input.summary    = wantCollapsedFlag;

    const std::string& toolCallId    = reqPtr->toolCallId;
    const std::string& toolName      = reqPtr->toolName;
    const bool         wantCollapsed = wantCollapsedFlag;
    const std::string  pluginName    = hit->plugin;

    /// 实例仍可执行 (租约有效 + 启用中 + 生命周期允许)
    const auto ownerReady = [&hit, &owner]() {
        return hit->binding && hit->binding->lease
               && hit->binding->lease->alive.load(std::memory_order_acquire) && owner
               && owner->enabled && owner->lifetime && owner->lifetime->acceptsOperations();
    };
    if (isPluginContent && !ownerReady()) {
        storeUnmatched();
        return;
    }

    /// 收尾: 把结果拷成主程序文本/JSON 写入缓存并通知 UI 重绘
    ///
    /// 文档形态的结果先按 `args.tool` 与文档 `broadcasts` 求值一次（没有绑定时
    /// 与原文一致），同时记下它读到的广播：某条广播变化时这条缓存失效，
    /// 界面下一帧重新请插件生成。
    auto finish = [this,
                   entry = std::move(entry),
                   key,
                   inputHash,
                   toolCallId,
                   toolName,
                   wantCollapsed,
                   pluginName,
                   reqPtr](int32_t status, std::string_view text) mutable {
        if (status == PLUGINXX_OPERATOR_OK && !text.empty()) {
            ToolRowPayload payload = parseToolRowPayload(text);
            if (!payload.doc.is_null()) {
                const std::string docText = payload.doc.dump();
                entry.topics              = toUiTopics(ui::refsOfDocument(docText));
                const utilxx_base::Json resolved = ui::resolveUiDocument(
                    mgr_->uiVariables(),
                    docText,
                    UiScope::tool(
                        pluginName,
                        toolCallId,
                        wantCollapsed ? "summary" : "body",
                        ClientPluginManager::toolLocalJson(
                            reqPtr->toolName,
                            reqPtr->argsJson,
                            reqPtr->resultText,
                            reqPtr->isFinished,
                            reqPtr->isError,
                            reqPtr->maxWidth
                        ),
                        payload.data
                    ),
                    {},
                    "tool row"
                );
                if (wantCollapsed) {
                    // 折叠头只要一行
                    std::string plain = pluginxx::ui::plainTextJson(resolved);
                    if (const auto nl = plain.find('\n'); nl != std::string::npos) {
                        plain.resize(nl);
                    }
                    entry.text    = std::move(plain);
                    entry.matched = !entry.text.empty();
                } else {
                    entry.items   = pluginxx::ui::blocksOf(resolved);
                    entry.matched = entry.items.is_array() && !entry.items.empty();
                }
            } else if (wantCollapsed) {
                entry.text    = payload.plain;
                entry.matched = !entry.text.empty();
            }
        }
        cache_->store(std::move(entry));
        cache_->endRequest(key, inputHash);
        // 新条目可能读了一批新广播，失效的条目则少了一批
        mgr_->rebuildWatchDemand();
        if (mgr_->uiAdapter_) {
            mgr_->uiAdapter_->onToolRenderUpdated(toolCallId, toolName);
        }
    };

    ClientReplySlot* raw = ClientReplySlot::create(
        mgr_->weak_from_this(),
        std::string{"client.ui.tool_render:"} + toolName,
        std::move(finish)
    );
    auto notify = raw->notify();

    // 主程序内置工具行: 内容当场在 io 线程算完 (不跑插件代码、不投递)
    if (!isPluginContent) {
        const ClientToolContentBinding* binding = hit->binding.get();
        std::string                     text;
        try {
            const auto& fn = wantCollapsed ? binding->row.summary : binding->row.body;
            if (fn) {
                text = fn(input);
            }
        } catch (const std::exception& e) {
            XX_LOGW("[client_plugin] tool row `{}` threw: {}", toolName, e.what());
        } catch (...) {
            XX_LOGW("[client_plugin] tool row `{}` threw", toolName);
        }
        const PluginxxStringView view{text.data(), static_cast<uint64_t>(text.size())};
        ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_OK, &view);
        return;
    }

    // 插件内容: 生成函数投到插件执行器 (异步约定, 结果经 notify 交回)
    //
    // `hit` 指向当前注册表快照, 不能跨投递持有 (快照可能被替换释放):
    // 只捕内容绑定 (shared_ptr 保证存活) 与回调入参。
    auto       binding   = hit->binding;
    const bool queued    = pluginxx::dispatchToPlugin(
        owner,
        "client tool render " + toolName,
        [binding, reqPtr, notify, owner, raw, toolCallId, toolName, wantCollapsed]() mutable {
            ClientToolRenderInput view;
            view.toolCallId = toolCallId;
            view.toolName   = toolName;
            view.argsJson   = reqPtr->argsJson;
            view.resultText = reqPtr->resultText;
            view.finished   = reqPtr->isFinished;
            view.error      = reqPtr->isError;
            view.maxWidth   = reqPtr->maxWidth;
            view.summary    = wantCollapsed;
            PluginxxString err{nullptr, 0};
            int32_t        rc = AGENTXX_RESULT_ERROR_INTERNAL;
            try {
                rc = ClientPluginManager::toolContentRender(
                    binding.get(),
                    &view,
                    &notify,
                    &err,
                    wantCollapsed
                );
            } catch (const std::exception& e) {
                XX_LOGW("[client_plugin] tool content `{}` threw: {}", toolName, e.what());
            } catch (...) {
                XX_LOGW("[client_plugin] tool content `{}` threw", toolName);
            }
            if (err.data) {
                XX_LOGW(
                    "[client_plugin] tool content `{}` not accepted: {}",
                    toolName,
                    std::string{err.data, static_cast<size_t>(err.size)}
                );
                if (auto hostView = owner->hostView(); hostView != nullptr) {
                    agentxx::plugin::PluginString::free(hostView, &err);
                }
            }
            if (rc != PLUGINXX_RESULT_OK) {
                // 未受理: 按“没有自定义内容”收尾
                ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_FAILED, nullptr);
            }
        },
        pluginxx::PluginDispatchOptions{.allowClosing = true, .measure = false}
    );
    if (!queued) {
        ClientReplySlot::onDone(raw, PLUGINXX_OPERATOR_FAILED, nullptr);
    }
}

int32_t ClientToolRenderService::updateToolDecor(
    ClientPluginInstance* inst,
    std::string_view      toolCallId,
    std::string_view      decorJson
) {
    if (!inst) {
        return AGENTXX_RESULT_ERROR_STATE;
    }
    const std::string tid{toolCallId};
    const std::string json{decorJson};
    if (!acceptUiJsonSize(json, "update_tool_decor", inst->name)) {
        return AGENTXX_RESULT_ERROR_LIMIT;
    }

    // 删除语义: decor_json 空串 (tid 空 = 本插件全部)
    if (json.empty()) {
        {
            std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
            auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
            auto&                       vec = cur->toolDecors;
            vec.erase(
                std::remove_if(
                    vec.begin(),
                    vec.end(),
                    [&](const auto& d) {
                        return d.plugin == inst->name && (tid.empty() || d.toolCallId == tid);
                    }
                ),
                vec.end()
            );
            mgr_->uiRegistry_ = std::move(cur);
        }
        auto& regs = inst->toolDecorRegs;
        regs.erase(
            std::remove_if(
                regs.begin(),
                regs.end(),
                [&](const auto& d) {
                    return tid.empty() || d.toolCallId == tid;
                }
            ),
            regs.end()
        );
        // 退掉的装饰不再需要它读的广播
        mgr_->rebuildWatchDemand();
        return AGENTXX_RESULT_OK;
    }

    // 更新/插入
    ClientToolDecor decor;
    try {
        auto j = utilxx_base::Json::parse(json);
        if (!j.is_object()) {
            return AGENTXX_RESULT_ERROR_JSON;
        }
        if (tid.empty()) {
            return AGENTXX_RESULT_ERROR_ARG; ///< 更新必须指明 tool_call_id (删除才允许空 = 全部)
        }
        decor.plugin      = inst->name;
        decor.toolCallId  = tid;
        decor.title       = j.value("title", j.value("displayName", std::string{}));
        decor.summary     = j.value("summary", std::string{});
        if (j.contains("items") && j["items"].is_array()) {
            decor.rawItems = j["items"];
        }
        // 绑定用的广播表与这份装饰自己的数据 (都可选)
        decor.broadcasts = ui::broadcastsOf(j, "tool decor");
        decor.data       = pluginxx::ui::dataOf(j);
    } catch (...) {
        return AGENTXX_RESULT_ERROR_JSON; ///< JSON 非法
    }

    // 记下这份装饰读哪些广播, 再按当前值求值一次（原文留着, 广播命中时重算）
    decor.topics = toUiTopics(ui::refsOfBlocks(decor.rawItems, decor.broadcasts));
    decor.items  = ui::evaluateUiSurfaceBlocks(
                      mgr_->uiVariables(),
                      decor.rawItems,
                      decor.broadcasts,
                      UiScope::decor(inst->name, tid, decor.data),
                      "tool decor"
    )
                      .resolved;

    bool replaced = false;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        decor.rev                       = decorVersionSeq_++;
        for (auto& d : cur->toolDecors) {
            if (d.plugin == inst->name && d.toolCallId == tid) {
                d.title      = decor.title;
                d.summary    = decor.summary;
                d.rawItems   = decor.rawItems;
                d.items      = decor.items;
                d.broadcasts = decor.broadcasts;
                d.data       = decor.data;
                d.topics     = decor.topics;
                d.rev        = decor.rev;
                replaced     = true;
                break;
            }
        }
        if (!replaced) {
            cur->toolDecors.push_back(decor);
        }
        mgr_->uiRegistry_ = std::move(cur);
    }
    // 实例注册信息同步 (disable/enable 恢复用); 无 adapter 信号 —— 装饰随
    // 按正常帧率渲染 (工具消息本身的变化已驱动重绘)
    bool  regReplaced = false;
    auto& regs        = inst->toolDecorRegs;
    for (auto& d : regs) {
        if (d.toolCallId == tid) {
            d            = decor;
            regReplaced  = true;
            break;
        }
    }
    if (!regReplaced) {
        regs.push_back(decor);
    }
    // 装饰也读广播: 新登记的名字要远端给当前值
    mgr_->rebuildWatchDemand();
    return AGENTXX_RESULT_OK;
}

void ClientToolRenderService::refreshToolDecor(std::string_view id) {
    // 先看有没有命中，没命中就不复制注册表
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        const auto                  hit = std::find_if(
            mgr_->uiRegistry_->toolDecors.begin(),
            mgr_->uiRegistry_->toolDecors.end(),
            [id](const ClientToolDecor& d) {
                return ClientPluginManager::topicsContain(d.topics.live, id);
            }
        );
        if (hit == mgr_->uiRegistry_->toolDecors.end()) {
            return;
        }
    }

    std::vector<std::string> updated;
    {
        std::lock_guard<std::mutex> lock(mgr_->uiMutex_);
        auto                        cur = std::make_shared<ClientUiRegistry>(*mgr_->uiRegistry_);
        for (auto& decor : cur->toolDecors) {
            if (!ClientPluginManager::topicsContain(decor.topics.live, id)) {
                continue;
            }
            // 用插件给的原文重算，不拿上次结果当输入
            ui::ClientUiSurfaceValue next = ui::evaluateUiSurfaceBlocks(
                mgr_->uiVariables(),
                decor.rawItems,
                decor.broadcasts,
                UiScope::decor(decor.plugin, decor.toolCallId, decor.data),
                "tool decor"
            );
            if (!ui::commitUiSurfaceValue(next, decor.items)) {
                continue; // 值变了但这份装饰的显示结果没变
            }
            decor.rev = decorVersionSeq_++;
            updated.push_back(decor.toolCallId);
        }
        mgr_->uiRegistry_ = std::move(cur);
    }
    if (updated.empty() || !mgr_->uiAdapter_) {
        return;
    }
    for (const auto& toolCallId : updated) {
        mgr_->uiAdapter_->onToolDecorUpdated(toolCallId);
    }
}

void ClientToolRenderService::refreshToolRows(std::string_view id) {
    if (!cache_) {
        return;
    }
    auto dropped = cache_->invalidateTopic(id);
    if (dropped.empty()) {
        return;
    }
    // 条目没了，它读的广播也不再需要远端代理
    mgr_->rebuildWatchDemand();
    if (!mgr_->uiAdapter_) {
        return;
    }
    for (const auto& [toolCallId, toolName] : dropped) {
        mgr_->uiAdapter_->onToolRenderUpdated(toolCallId, toolName);
    }
}

void ClientToolRenderService::detachInstance(std::string_view plugin) {
    cache_->invalidatePlugin(plugin);
}

// ==================== 管理器对外入口 (转发给工具渲染服务) ====================

std::shared_ptr<ClientToolRenderCache> ClientPluginManager::toolRenderCache() const {
    return toolRender_ ? toolRender_->cache() : nullptr;
}

bool ClientPluginManager::toolRenderInFlight(std::string_view key, uint64_t inputHash) const {
    return toolRender_->toolRenderInFlight(key, inputHash);
}

std::shared_ptr<const ClientToolRenderEntry>
    ClientPluginManager::requestToolRender(const ClientToolRenderRequest& req) {
    return toolRender_->request(req);
}

int ClientPluginManager::updateToolDecor(
    ClientPluginInstance* inst,
    PluginxxStringView    tool_call_id,
    PluginxxStringView    decor_json
) {
    return toolRender_->updateToolDecor(inst, svToStr(tool_call_id), svToStr(decor_json));
}

} // namespace plugin
} // namespace agentxx
