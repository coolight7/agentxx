/// agentxx_ggml 的 client 侧入口：侧边栏「本地推理」栏
///
/// 这一端只做展示，数据只有一条来源：
/// - **agent 侧**插件把模型池与队列的当前状态整理成快照，发布到频道
///   `plugin.agentxx_ggml.panel`；主程序把它原样转发成 `WirePluginData` 下发；
/// - **本端**订阅同名频道（主程序把对端发的数据原样发布上去），解析成
///   `PanelSnapshot` 后重画面板。
///
/// 面板内容（见 `tav_panel.cpp` 的 `panelItemsOf`）：
/// - 顶部一行标题：`本地推理: 空闲` / `本地推理: 排队 2`；
/// - 每个模型一个折叠分组，标题是 `名字 · 状态 · 占用`，默认折叠；展开后每行
///   `|- 标签: 值`，最后一行是 `|- 运行设备: Vulkan 1 NVIDIA …` 加一个“更换”按钮。
///
/// 本端还负责两个按钮动作：
/// - [agentxx_ggml::kDevicePickerAction]：参数带模型名，打开这个模型的“运行设备”
///   弹窗（可选后端与设备）；
/// - [agentxx_ggml::kSetDeviceAction]：把 `{model, backend, device}` 发给 agent 侧
///   （频道 [agentxx_ggml::kDeviceControlTopic]），再要一份新快照。
///
/// 刷新时机：agent 侧在任务提交 / 模型加载 / 任务结束 / 空闲换出时各推一份；本端在
/// 启动、连接就绪与重连时各发一次 refresh 请求，晚接入的客户端不会停在等待提示上。
#include "agentxx/plugin/api/agentxx_broadcast_ids.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/client_plugin_kit.h"

#include "pluginxx/ui/build.h"

#include "engines/paddle_ocr/ocr_pipeline.h"
#include "runtime/ggml_env.h"
#include "runtime/model_pool.h"
#include "runtime/task_queue.h"
#include "tav_capability.h"
#include "tav_capability_register.h"
#include "tav_config.h"
#include "tav_panel.h"

#include "utilxx_base/json.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using agentxx::plugin::PluginStringView;

constexpr const char* kLogTag = "ggml-client";

/// client 侧实例上下文
struct TavClientCtx : public agentxx::plugin::ClientPluginBase {
    /// 面板内容（声明项 + 内容；卸载时由主程序撤销）
    std::shared_ptr<agentxx::plugin::Content> panel;
    /// 最近一次收到的快照（只在 client io 线程读写）
    agentxx_ggml::PanelSnapshot snapshot;
    /// 是否收到过快照（false = 面板显示等待提示）
    bool hasSnapshot = false;
    /// 上一次交给主程序的面板内容（内容没变就不重复提交）
    std::string renderedJson;

    /// 客户端侧的 OCR 推理：插件参数里配了 ocr 模型才建（薄前端 agentxx_paddle_ocr
    /// 的 client 入口会调 `plugin.agentxx_ggml.paddle_ocr`，它落在这里）
    std::unique_ptr<agentxx_ggml::GgmlEnv>           ocrEnv;
    std::unique_ptr<agentxx_ggml::ModelPool>         ocrPool;
    std::unique_ptr<agentxx_ggml::TaskQueue>         ocrQueue;
    std::shared_ptr<agentxx_ggml::TavConfig>         ocrConfig;
    std::shared_ptr<agentxx_ggml::TavCapabilities>   capabilities;

    /// 重画面板（内容没变时跳过）
    ///
    /// 文档算在 client io 线程上（快照也在这里更新），算好交给 [Content::publish]：
    /// 它记住这一份，主程序之后来问生成函数时回的是这份拷贝（跨线程不读别人的状态）。
    void render(bool force = false) {
        if (!panel) {
            return;
        }
        const std::string json = blocksJson(
            agentxx_ggml::panelItemsOf(snapshot, hasSnapshot)
        );
        if (!force && json == renderedJson) {
            return;
        }
        renderedJson = json;
        panel->publish(json);
    }

    /// 处理一条频道值（payload 就是快照 JSON 文本）
    void onPanelSnapshot(std::string_view payloadJson) {
        agentxx_ggml::PanelSnapshot parsed;
        if (!agentxx_ggml::parsePanelSnapshot(payloadJson, parsed)) {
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
            agentxx_ggml::kPanelRefreshTopic,
            "{}"
        );
    }

    /// 打开“运行设备”弹窗（模型分组里的 [更换] 入口）
    ///
    /// 动作参数里带着模型名；可选项来自快照的 `hardware.options`（agent 侧把自己那份
    /// ggml 的设备表报上来）。每行一个 `|- 后端 序号 设备名` + `[使用]`，按钮把
    /// `{model, backend, device}` 发回 agent 侧。
    void showDevicePicker(const utilxx_base::Json& args) {
        namespace ui = pluginxx::ui;
        const std::string model = args.is_object() ? args.value("model", std::string{})
                                                   : std::string{};
        if (model.empty()) {
            log.warn("打开运行设备弹窗时没有模型名，忽略");
            return;
        }

        // 这个模型当前用的是哪块：从快照里的逐条设备信息取
        agentxx_ggml::PanelHardware current;
        bool                          found = false;
        for (const auto& entry : snapshot.models) {
            if (entry.name == model) {
                current = entry.hardware;
                found   = true;
                break;
            }
        }
        if (!found) {
            log.warn(std::string{"运行设备弹窗找不到模型 '"} + model + "'");
            return;
        }

        std::vector<ui::ItemPtr> items;
        {
            ui::ItemPtr hint = ui::build::text(
                "只改这个模型的运行设备：已经加载的实例会先卸载，下次用到时按新设备加载。"
            );
            ui::as<ui::TextItem>(*hint)->color = "hint";
            items.push_back(std::move(hint));
        }
        // 名单来自插件自己那份 ggml；它没编进的后端（例如只编了 CPU）不会出现，
        // 这时只能去插件参数里写 devices.backend
        {
            ui::ItemPtr backendHint = ui::build::text(
                "名单来自插件自己的 ggml 设备表；要用的后端不在里面，就在插件参数里写 devices.backend。"
            );
            ui::as<ui::TextItem>(*backendHint)->color = "hint";
            items.push_back(std::move(backendHint));
        }
        items.push_back(ui::build::gap());

        const auto& options = snapshot.hardware.options;
        if (options.empty()) {
            ui::ItemPtr empty = ui::build::text(
                "服务端没有报告可选设备（这份插件没编进 GPU 后端？）"
            );
            ui::as<ui::TextItem>(*empty)->color = "hint";
            items.push_back(std::move(empty));
        }
        for (const auto& option : options) {
            const bool isCurrent = !current.backend.empty()
                                   && option.backend == current.backend
                                   && option.device == current.device;
            std::string line
                = "|- "
                  + agentxx_ggml::panelDeviceText(option.backend, option.device, option.name);
            if (isCurrent) {
                line += "  （当前）";
            }
            ui::ItemPtr text = ui::build::text(std::move(line));
            ui::as<ui::TextItem>(*text)->color = isCurrent ? "accent" : "normal";

            utilxx_base::Json deviceArgs = utilxx_base::Json::object();
            deviceArgs["model"]          = model;
            deviceArgs["backend"]        = option.backend;
            deviceArgs["device"]         = option.device;
            ui::ItemPtr button           = ui::build::button(
                "使用",
                ui::build::call(agentxx_ggml::kSetDeviceAction, deviceArgs.dump())
            );
            ui::as<ui::ButtonItem>(*button)->disabled = isCurrent;
            items.push_back(ui::build::row(std::move(text), std::move(button)));
        }

        const int32_t result = showItemsOverlay(
            "运行设备 · " + model,
            items,
            "{\"width_frac\":0.6,\"height_frac\":0.5}"
        );
        if (result != 0) {
            log.warn(
                std::string{"打开运行设备弹窗失败（主程序没有弹窗能力），code="}
                + std::to_string(result)
            );
        }
    }

    /// 弹窗里选中了一项：发给 agent 侧，再要一份新快照
    void applyDevice(const utilxx_base::Json& args) {
        if (!args.is_object()) {
            return;
        }
        const std::string backend = args.value("backend", std::string{});
        if (backend.empty()) {
            log.warn("切换运行设备的请求里没有 backend，忽略");
            return;
        }
        utilxx_base::Json message = utilxx_base::Json::object();
        message["model"]          = args.value("model", std::string{});
        message["backend"]        = backend;
        message["device"]         = args.value("device", static_cast<int64_t>(0));
        agentxx::plugin::clientSendPluginData(
            host,
            iface.wire,
            agentxx_ggml::kDeviceControlTopic,
            message.dump()
        );
        // agent 侧换完设备会推一份新快照；这里再要一次，界面不用等下一次状态变化
        requestRefresh();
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

/// 客户端侧的 OCR 推理：按插件参数建模型池与队列，并登记 `paddle_ocr` / `queue_workers`
///
/// 只有参数里配了 `ocr` 模型时才建；没配时不登记能力（调用的结果是能力不存在）。
asio::awaitable<void> tavClientOcrSetupAsync(TavClientCtx& ctx) {
    std::string rawArgs = co_await ctx.argsJsonAsync();
    if (rawArgs.empty()) {
        co_return;
    }
    agentxx_ggml::TavConfigParse parsed = agentxx_ggml::parseTavConfig(rawArgs);
    for (const auto& warning : parsed.errors) {
        ctx.log.warn(std::string{"["} + kLogTag + "] " + warning);
    }
    bool hasOcr = false;
    for (const auto& model : parsed.config.models) {
        if (model.kind == agentxx_ggml::ModelKind::Ocr) {
            hasOcr = true;
            break;
        }
    }
    if (!hasOcr) {
        co_return;
    }

    const uint32_t hardwareThreads = std::thread::hardware_concurrency();
    int32_t        threads         = parsed.config.devices.threads;
    if (threads <= 0) {
        threads = static_cast<int32_t>(
            std::max<uint32_t>(1, std::min<uint32_t>(hardwareThreads, 32))
        );
    }
    const std::string prefer = parsed.config.devices.prefer;
    const std::string device = (prefer.empty() || prefer == "auto") ? std::string{} : prefer;

    ctx.ocrEnv = std::make_unique<agentxx_ggml::GgmlEnv>();
    agentxx_ggml::LogFn log = [&ctx](std::string_view text) {
        ctx.log.info(std::string{"["} + kLogTag + "] " + std::string{text});
    };
    ctx.ocrEnv->ensureInitialized(log);

    agentxx_ggml::EngineSet engines;
    engines.loadOcr = [threads, device](
                          const agentxx_ggml::ModelSpec& spec,
                          std::string&                   error
                      ) {
        const int modelThreads = spec.threads > 0 ? spec.threads : threads;
        return agentxx_ggml::ocr::loadPaddleOcrModel(spec, device, modelThreads, error);
    };
    const std::string dataDir = co_await ctx.dataDirAsync();
    ctx.ocrConfig              = std::make_shared<agentxx_ggml::TavConfig>(parsed.config);
    ctx.ocrPool = std::make_unique<agentxx_ggml::ModelPool>(parsed.config, std::move(engines), dataDir);
    ctx.ocrQueue = std::make_unique<agentxx_ggml::TaskQueue>(
        *ctx.ocrPool,
        parsed.config.queue,
        [&ctx](std::string_view text) {
            ctx.log.warn(std::string{"["} + kLogTag + "] " + std::string{text});
        }
    );
    ctx.ocrQueue->start();
    ctx.capabilities = std::make_shared<agentxx_ggml::TavCapabilities>(
        *ctx.ocrPool,
        *ctx.ocrQueue,
        [&ctx]() -> std::shared_ptr<agentxx_ggml::TavConfig> { return ctx.ocrConfig; }
    );
    co_await agentxx_ggml::registerTavCapabilitiesAsync(ctx, ctx.capabilities);
}

/// 注册面板并订阅快照频道（协程形态）
///
/// 没有界面能力（CLI / 精简主程序）时直接返回：面板注册失败不影响 agent 侧功能。
asio::awaitable<void> tavClientSetupAsync(TavClientCtx& ctx) {
    // OCR 能力与界面无关：先建模型池与能力，再管面板
    co_await tavClientOcrSetupAsync(ctx);

    const PluginxxHost* host = ctx.host;
    const auto          ui   = ctx.iface.clientUi;
    if (!ui) {
        co_return;
    }

    // 面板与弹窗里的按钮都靠动作分发：不绑 handler 时按钮画得出来但点了没反应。
    // 用空 target 绑一次：面板内容与自定义弹窗派发回本插件时都落在它上面。
    if (!agentxx::plugin::clientBindAction(
            host,
            ui,
            {},
            &agentxx::plugin::kit::ActionController::dispatch,
            &ctx.actions
        )) {
        ctx.log.warn("绑定面板按钮动作失败：界面上的按钮点不动");
    }
    // 动作名固定（不用 makeButton 的自增 id）：面板每次快照都会重画，
    // 自增 id 会攒下一堆再也用不到的处理器
    ctx.actions.on(
        std::string{agentxx_ggml::kDevicePickerAction},
        [&ctx](const utilxx_base::Json& args) { ctx.showDevicePicker(args); }
    );
    ctx.actions.on(
        std::string{agentxx_ggml::kSetDeviceAction},
        [&ctx](const utilxx_base::Json& args) { ctx.applyDevice(args); }
    );
    {
        utilxx_base::Json panelData = utilxx_base::Json::object();
        panelData["title"]          = std::string{agentxx_ggml::kPanelTitle};
        ctx.panel                   = co_await agentxx::plugin::clientRegisterContentAsync(
            ctx,
            agentxx::plugin::ContentSpec{
                .slot  = "panel",
                .id    = std::string{agentxx_ggml::kPanelId},
                .title = std::string{agentxx_ggml::kPanelTitle},
                .data  = panelData,
            }
        );
        if (!ctx.panel) {
            ctx.log.warn("register panel `agentxx_ggml.models` failed (id taken or no sidebar)");
        }
        // 先给一份占位内容：以免 tab 里一片空白，也让用户知道在等谁的数据
        ctx.render(true);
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
    const SubSpec required[] = {{agentxx_ggml::kPanelTopic, onPanelSnapshot}};
    const SubSpec optional[] = {
        {agentxx::plugin::broadcasts::ClientReady,           onServerReady},
        {agentxx::plugin::broadcasts::ClientState, onConnState  },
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

void tavClientStop(TavClientCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 先停客户端侧的 OCR 模型池与队列（队列可能正在跑一次推理），再释放模型
    if (ctx.ocrQueue) {
        ctx.ocrQueue->stop();
        ctx.ocrQueue.reset();
    }
    if (ctx.ocrPool) {
        ctx.ocrPool->unloadAll();
        ctx.ocrPool.reset();
    }
    ctx.ocrEnv.reset();
    ctx.capabilities.reset();
    // 面板注册与事件订阅由主程序在本事务之后统一撤销；本插件没有自管线程/定时器
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
}

} // namespace

AGENTXX_CLIENT_PLUGIN_EXPORT(
    TavClientCtx,
    "agentxx_ggml",
    "0.3.0",
    "Local inference panel: configured models, load state, memory use and queue",
    tavClientStart,
    tavClientStop
)
