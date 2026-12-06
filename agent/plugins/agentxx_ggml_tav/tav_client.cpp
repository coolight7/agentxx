/// agentxx_ggml_tav 的 client 侧入口：侧边栏「本地推理」栏
///
/// 这一端只做展示，数据只有一条来源：
/// - **agent 侧**插件把模型池与队列的当前状态整理成快照，发布到频道
///   `plugin.agentxx_ggml_tav.panel`；主程序把它原样转发成 `WirePluginData` 下发；
/// - **本端**订阅同名频道（主程序把对端发的数据原样发布上去），解析成
///   `PanelSnapshot` 后重画面板。
///
/// 面板内容（见 `tav_panel.cpp` 的 `panelItemsOf`）：
/// - 顶部两行是内存与队列摘要；
/// - 下面每个配置的模型一个折叠分组，标题是「名字 · 状态 · 估算占用」，默认全部
///   折叠，点标题展开看参数、常驻策略与最近使用。
///
/// 刷新时机：agent 侧在任务提交 / 模型加载 / 任务结束 / 空闲换出时各推一份；本端在
/// 启动、连接就绪与重连时各发一次 refresh 请求，晚接入的客户端不会停在等待提示上。
#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/client_plugin_kit.h"

#include "tav_panel.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using agentxx::plugin::PluginStringView;

constexpr const char* kLogTag = "ggml-tav-client";

/// client 侧实例上下文
struct TavClientCtx : public agentxx::plugin::ClientPluginBase {
    /// 面板内容（声明项 + 内容；卸载时由主程序撤销）
    std::shared_ptr<agentxx::plugin::Content> panel;
    /// 最近一次收到的快照（只在 client io 线程读写）
    agentxx_ggml_tav::PanelSnapshot snapshot;
    /// 交互状态：哪些模型行被展开（点行切换）
    agentxx_ggml_tav::PanelViewState view;
    /// 是否收到过快照（false = 面板显示等待提示）
    bool hasSnapshot = false;
    /// 上一次交给主程序的面板内容（内容没变就不重复提交）
    std::string renderedJson;

    /// 重画面板（内容没变时跳过）
    ///
    /// 文档算在 client io 线程上（快照也在这里更新），算好交给 [Content::publish]：
    /// 它记住这一份，主程序之后来问生成函数时回的是这份拷贝（跨线程不读别人的状态）。
    void render(bool force = false) {
        if (!panel) {
            return;
        }
        const std::string json = blocksJson(
            agentxx_ggml_tav::panelItemsOf(snapshot, hasSnapshot, view)
        );
        if (!force && json == renderedJson) {
            return;
        }
        renderedJson = json;
        panel->publish(json);
    }

    /// 处理一条频道值（payload 就是快照 JSON 文本）
    void onPanelSnapshot(std::string_view payloadJson) {
        agentxx_ggml_tav::PanelSnapshot parsed;
        if (!agentxx_ggml_tav::parsePanelSnapshot(payloadJson, parsed)) {
            log.warn(
                std::string{"panel snapshot ignored (invalid json or newer schema version), size="}
                + std::to_string(payloadJson.size()) + ": "
                + std::string{payloadJson.substr(0, 120)}
            );
            return;
        }
        snapshot    = std::move(parsed);
        hasSnapshot = true;
        render();
    }

    /// 让 agent 侧重发一份快照（未连接时主程序直接丢弃并记日志）
    void requestRefresh() {
        agentxx::plugin::clientSendPluginData(
            host,
            iface.wire,
            agentxx_ggml_tav::kPanelRefreshTopic,
            "{}"
        );
    }
};

/// 面板快照频道回调（client io 线程）
void PLUGINXX_CALL onPanelSnapshot(const PluginxxStringView* payload, void* ud) {
    auto* ctx = static_cast<TavClientCtx*>(ud);
    if (ctx == nullptr || payload == nullptr || payload->data == nullptr || payload->size <= 0) {
        return;
    }
    try {
        ctx->onPanelSnapshot(
            std::string_view{payload->data, static_cast<size_t>(payload->size)}
        );
    } catch (const std::exception& e) {
        ctx->log.warn(std::string{"["} + kLogTag + "] panel update failed: " + e.what());
    } catch (...) {
        ctx->log.warn(std::string{"["} + kLogTag + "] panel update failed");
    }
}

/// 服务端就绪（client io 线程）：要一份当前快照
void PLUGINXX_CALL onServerReady(const PluginxxStringView*, void* ud) {
    if (auto* ctx = static_cast<TavClientCtx*>(ud); ctx != nullptr) {
        ctx->requestRefresh();
    }
}

/// 连接状态变化（client io 线程）：重连成功后同样补一份快照
void PLUGINXX_CALL onConnState(const PluginxxStringView* payload, void* ud) {
    auto* ctx = static_cast<TavClientCtx*>(ud);
    if (ctx == nullptr || payload == nullptr || payload->data == nullptr) {
        return;
    }
    try {
        const auto j = utilxx_base::Json::parse(
            std::string_view{payload->data, static_cast<size_t>(payload->size)}
        );
        if (j.is_object() && j.value("connState", std::string{}) == "connected") {
            ctx->requestRefresh();
        }
    } catch (const std::exception&) {
        // 载荷非法：面板只是少拿一份快照，不影响其它功能
    }
}

/// 注册面板并订阅快照频道（协程形态）
///
/// 没有界面能力（CLI / 精简主程序）时直接返回：面板注册失败不影响 agent 侧功能。
asio::awaitable<void> tavClientSetupAsync(TavClientCtx& ctx) {
    const PluginxxHost* host = ctx.host;
    const auto          ui   = ctx.iface.ui;
    if (!ui) {
        co_return;
    }
    {
        utilxx_base::Json panelData = utilxx_base::Json::object();
        panelData["title"]          = std::string{agentxx_ggml_tav::kPanelTitle};
        ctx.panel                   = co_await agentxx::plugin::clientRegisterContentAsync(
            ctx,
            agentxx::plugin::ContentSpec{
                .slot  = "panel",
                .id    = std::string{agentxx_ggml_tav::kPanelId},
                .title = std::string{agentxx_ggml_tav::kPanelTitle},
                .data  = panelData,
            }
        );
        if (!ctx.panel) {
            ctx.log.warn("register panel `agentxx_ggml_tav.models` failed (id taken or no sidebar)");
        }
        // 先给一份占位内容：免得 tab 里一片空白，也让用户知道在等谁的数据
        ctx.render(true);
    }

    // 模型行的点击：切换展开状态后重推一份（动作名短名回本插件，绑定一次永久生效）
    ctx.actions.on(
        std::string{agentxx_ggml_tav::kPanelToggleAction},
        [&ctx](const utilxx_base::Json& args) {
            const std::string id
                = (args.is_object()) ? args.value("id", std::string{}) : std::string{};
            if (id.empty()) {
                return;
            }
            auto&      expanded = ctx.view.expanded;
            const auto it       = std::find(expanded.begin(), expanded.end(), id);
            if (it == expanded.end()) {
                expanded.push_back(id);
            } else {
                expanded.erase(it);
            }
            ctx.render(true);
        }
    );
    if (!agentxx::plugin::clientBindAction(
            host,
            ui,
            {},
            &agentxx::plugin::kit::ActionController::dispatch,
            &ctx.actions
        )) {
        ctx.log.warn("bind `ggml_tav.toggle` failed (model rows will not expand)");
    }

    const auto broadcasts = ctx.iface.broadcasts;
    if (!broadcasts || !broadcasts->subscribe_broadcast) {
        co_return;
    }
    struct SubSpec {
        std::string_view                                  id;
        void(PLUGINXX_CALL* handler)(const PluginxxStringView*, void*);
    };
    // 第一条必需（面板数据全靠它），后两条失败只影响"主动补快照"
    const SubSpec required[] = {{agentxx_ggml_tav::kPanelTopic, onPanelSnapshot}};
    const SubSpec optional[] = {
        {agentxx::plugin::broadcasts::ClientReady,           onServerReady},
        {agentxx::plugin::broadcasts::ClientConnectionState, onConnState  },
    };
    for (const auto& sub : required) {
        const auto idSv = PluginStringView::from(sub.id.data(), sub.id.size());
        auto       res  = co_await agentxx::plugin::clientTableOpAsync(
            ctx,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* e) {
                return broadcasts->subscribe_broadcast(
                    host,
                    nullptr,
                    &idSv,
                    sub.handler,
                    &ctx,
                    nullptr,
                    cb,
                    ud,
                    e
                );
            }
        );
        if (!res.ok()) {
            throw std::runtime_error(
                std::string{"subscribe `"} + std::string{sub.id} + "` failed: "
                + std::string{res.text()}
            );
        }
    }
    for (const auto& sub : optional) {
        const auto idSv = PluginStringView::from(sub.id.data(), sub.id.size());
        auto       res  = co_await agentxx::plugin::clientTableOpAsync(
            ctx,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* e) {
                return broadcasts->subscribe_broadcast(
                    host,
                    nullptr,
                    &idSv,
                    sub.handler,
                    &ctx,
                    nullptr,
                    cb,
                    ud,
                    e
                );
            }
        );
        if (!res.ok()) {
            ctx.log.warn(
                std::string{"subscribe `"} + std::string{sub.id} + "` failed: "
                + std::string{res.text()}
            );
        }
    }
    co_return;
}

void tavClientStart(
    TavClientCtx&                 ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify || !notify->done) {
        agentxx::plugin::PluginString::set(ctx.host, error, "client start: notify required");
        return;
    }
    auto later = agentxx::plugin::finishLater(notify);
    ctx.spawn([later](TavClientCtx& c, pluginxx::OpCtl&) -> asio::awaitable<void> {
        try {
            co_await tavClientSetupAsync(c);
        } catch (const std::exception& e) {
            later.failed(
                std::string{"client start: registration failed (面板/事件订阅): "} + e.what()
            );
            co_return;
        }
        later.ok();
        co_return;
    });
}

void tavClientStop(TavClientCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 面板注册与事件订阅由主程序在本事务之后统一撤销；本插件没有自管线程/定时器
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

} // namespace

AGENTXX_CLIENT_PLUGIN_EXPORT(
    TavClientCtx,
    "agentxx_ggml_tav",
    "0.2.0",
    "Local inference panel: configured models, load state, memory use and queue",
    tavClientStart,
    tavClientStop
)
