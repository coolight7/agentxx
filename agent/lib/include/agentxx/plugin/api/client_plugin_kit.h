/// 插件开发 SDK (C++ header-only) —— client 侧业务部分
///
/// 包含本头即可写 client 侧插件: `ClientPluginBase` (实例上下文基类, 接口表聚合为
/// `ClientInterfaces`)、client 六张表的调用形态、界面组件构建、工具栏装饰 / 面板 / Info
/// 段落 / overlay / 定时器 / 快捷键便捷方法, 以及 `AGENTXX_CLIENT_PLUGIN_*_EXPORT` 导出宏。
///
/// 通用设施 (`pluginxx::kit` 名字、广播 / 网络便捷入口) 在 `plugin_kit.h`, 本头已包含它。
#pragma once
#include "agentxx/plugin/api/plugin_kit.h"
#include "agentxx/plugin/api/client_plugin_api.h"
#include "agentxx/plugin/api/agentxx_ui_kit.g.h"

#include <algorithm>
#include <vector>

namespace agentxx {
namespace plugin {


/// client 侧接口表聚合 (一次查询; 成员为 NULL 表示主程序未实现该接口)
///
/// 与 agent 侧同一套通用表 (log/json/config/plugins/broadcasts/scheduler/
/// coroutine/tasks/cancel/capabilities), 另加 client 自有表
/// (`agentxx.client.*`: ui/session/wire/self/timer/keybind) 与网络表 (`agentxx.net`)。
struct ClientInterfaces {
    /// 通用表与形态表的 IID 集合 (插件框架通用表分发与 kit 兜底日志按它取)
    using TableIds = agentxx::plugin::TableIds;

    /// 声明式界面 (`agentxx.client.ui_content`, 共享库的 `PluginxxUiInterface`): 声明项 / 内容 / 插件自建插槽 / 通知
    const PluginxxUiInterface*            ui       = nullptr;
    /// 客户端自有界面能力 (`agentxx.client.ui`): 命令 / toast / 工具装饰 / 动作回调 / overlay
    const AgentxxClientUiInterface*       clientUi = nullptr;
    const AgentxxClientSessionInterface* session = nullptr; ///< "agentxx.client.session"
    const AgentxxClientWireInterface*    wire    = nullptr; ///< "agentxx.client.wire"
    const AgentxxClientSelfInterface*    self    = nullptr; ///< "agentxx.client.self"
    const PluginxxJsonInterface*         json    = nullptr; ///< "agentxx.json"
    const PluginxxLogInterface*          log     = nullptr; ///< "agentxx.log"
    const AgentxxClientTimerInterface*   timer   = nullptr; ///< "agentxx.client.timer"
    const AgentxxClientKeybindInterface* keybind = nullptr; ///< "agentxx.client.keybind"
    /// 广播 (声明 / 发布 / 订阅 / 读当前值 / 结束): client 侧事件的唯一通道
    /// - 客户端频道 (`agentxx.client.ready` / `connection_state` / `user_input` /
    ///   `delta` / `turn_end` / `session_switch` / `ui_layout`) 由主程序启动时声明,
    ///   插件订阅即可, 不需要先声明; 跨端数据走
    ///   `agentxx.client.plugin.<插件名>.<事件>`
    const PluginxxBroadcastsInterface* broadcasts = nullptr;
    /// 网络 (`<应用名>.net`): HTTP / TCP / WS / UDP; 与 agent 侧同一个网络服务
    /// - 网络服务自有线程, 同步 `call` 不投递到 client io 线程 (不阻塞界面)
    /// - 资源按插件实例记账: 禁用/卸载时整批收掉 (服务、连接、未完成请求)
    const PluginxxNetInterface* net = nullptr;
    /// 配置查询 (本插件条目参数 / 配置文件路径 / 语言)
    const PluginxxConfigInterface* config = nullptr; ///< "agentxx.config"
    /// 本主程序已加载的插件清单 (自描述查询)
    const PluginxxPluginsInterface* plugins = nullptr; ///< "agentxx.plugins"
    /// 取消 (通用表): 每个异步操作句柄都能在这里取消
    const PluginxxCancelInterface* cancel = nullptr; ///< "agentxx.cancel"
    /// 调度 (通用表): 睡眠 / 卸载 / io 线程判定
    const PluginxxSchedulerInterface* scheduler = nullptr; ///< "agentxx.scheduler"
    /// 后台任务 (通用表): kit 的协程 `spawn` 用它登记取消
    const PluginxxTasksInterface* tasks = nullptr; ///< "agentxx.tasks"
    /// 能力 (通用表): 与 agent 侧同一张表, 客户端插件也能声明 / 登记 / 调用能力
    /// (`pluginxx::capabilityAsync` 等 kit 入口用 `CapabilitiesInterfaces` 聚合, 这里给查询入口)
    const PluginxxCapabilitiesInterface* capabilities = nullptr; ///< "agentxx.capabilities"

    /// 从主程序查询全部已知 client 侧接口表 (host 为空时返回全 NULL 聚合)
    static ClientInterfaces query(const PluginxxHost* host) {
        ClientInterfaces f;
        if (!host || !host->vtable || !host->vtable->query_interface) {
            return f;
        }
        f.ui       = queryInterface<PluginxxUiInterface>(host, AGENTXX_INTERFACE_UI);
        f.clientUi = queryInterface<AgentxxClientUiInterface>(host, AGENTXX_INTERFACE_CLIENT_UI);
        f.session = queryInterface<AgentxxClientSessionInterface>(host, AGENTXX_INTERFACE_CLIENT_SESSION);
        f.wire    = queryInterface<AgentxxClientWireInterface>(host, AGENTXX_INTERFACE_CLIENT_WIRE);
        f.self    = queryInterface<AgentxxClientSelfInterface>(host, AGENTXX_INTERFACE_CLIENT_SELF);
        f.json    = queryInterface<PluginxxJsonInterface>(host, AGENTXX_INTERFACE_JSON);
        f.log     = queryInterface<PluginxxLogInterface>(host, AGENTXX_INTERFACE_LOG);
        f.timer   = queryInterface<AgentxxClientTimerInterface>(host, AGENTXX_INTERFACE_CLIENT_TIMER);
        f.keybind = queryInterface<AgentxxClientKeybindInterface>(host, AGENTXX_INTERFACE_CLIENT_KEYBIND);
        f.broadcasts
            = queryInterface<PluginxxBroadcastsInterface>(host, AGENTXX_INTERFACE_BROADCASTS);
        f.net      = queryInterface<PluginxxNetInterface>(host, AGENTXX_INTERFACE_NET);
        f.config   = queryInterface<PluginxxConfigInterface>(host, AGENTXX_INTERFACE_CONFIG);
        f.plugins  = queryInterface<PluginxxPluginsInterface>(host, AGENTXX_INTERFACE_PLUGINS);
        f.cancel    = queryInterface<PluginxxCancelInterface>(host, AGENTXX_INTERFACE_CANCEL);
        f.scheduler = queryInterface<PluginxxSchedulerInterface>(host, AGENTXX_INTERFACE_SCHEDULER);
        f.tasks     = queryInterface<PluginxxTasksInterface>(host, AGENTXX_INTERFACE_TASKS);
        f.capabilities
            = queryInterface<PluginxxCapabilitiesInterface>(host, AGENTXX_INTERFACE_CAPABILITIES);
        return f;
    }
};

/* ==================== client 表便捷调用 (插件侧) ====================
 *
 * client 侧六张表也是异步约定。插件侧按“要不要结果”选两种写法:
 * - **不要结果** (toast / 更新面板 / 打开 overlay …): 传 `cb = nullptr` 提交,
 *   调用即返回, 任何线程都不等 (`*NoWait` 系列与 [clientTableCall]);
 * - **要结果**: `co_await clientTableOpAsync(ctx, ...)` 或下面的 `*Async` 便捷入口;
 *   没有同步形态 —— 等结果必须先写成协程 (插件执行线程与 client io 线程是两条线程,
 *   在那里同步等会把它卡住)。
 */

/// client 表调用 (**提交即返回**): 只要发起, 不要结果, 任何线程都不等
///
/// 失败原因由主程序自己记日志 (插件拿不到, 也不需要)。
template<typename StartFn>
inline bool clientTableCall(const PluginxxHost* host, const ClientInterfaces&, StartFn&& start) {
    PluginxxString err{nullptr, 0};
    auto*          handle = start(nullptr, nullptr, &err);
    if (err.data != nullptr && host != nullptr) {
        PluginString::free(host, &err);
    }
    return handle != nullptr;
}

namespace detail {

/// 取当前协程执行器后提交一次 client 表调用 (asio 形态的公共部分)
///
/// client 表全部是异步操作约定: 提交即开始, 结果经 `asio::post` 回到本协程的执行器。
template<typename Ctx, typename StartFn>
inline asio::awaitable<pluginxx::TableOpResult>
    clientTableAwaitAsync(const Ctx& ctx, StartFn start) {
    co_return co_await pluginxx::detail::tableOpAwaitAsyncSlot(ctx, std::move(start));
}

/// `std::vector<std::string>` → `["a","b"]` (空列表就是 `[]`)
inline std::string depsJsonOf(const std::vector<std::string>& deps) {
    utilxx_base::Json arr = utilxx_base::Json::array();
    for (const auto& dep : deps) {
        arr.push_back(dep);
    }
    return arr.dump();
}

/// `{"名字": "广播 id"}` → id 数组 (框架的 `deps_json` 只放 id)
/// - 去重规则与 [inputIdsOfTable] 同步 (两处都由 `inputIdsOfTable` 转换)
inline std::string depsJsonOfTable(const utilxx_base::Json& table);

/// `{"名字": "广播 id"}` → 名字 → id 的映射拆两半
///
/// 插件写界面时手上有的是“短名 → 广播 id”表：
/// - 文档里的 `broadcasts` 用整张表，写成 `blocksJson(items, broadcastsJson)` 时原样写入；
/// - 内容注册的 `inputs` 只要 id 数组，生成函数按 id 读值。
///
/// 两处必须一致，所以从同一张表拆：`inputs` 按表里的顺序去重。
inline std::vector<std::string> inputIdsOfTable(const utilxx_base::Json& table) {
    std::vector<std::string> ids;
    if (!table.is_object()) {
        return ids;
    }
    for (const auto& [name, id] : table.items()) {
        (void)name;
        if (!id.is_string()) {
            continue;
        }
        std::string text = id.get<std::string>();
        if (text.empty()) {
            continue;
        }
        if (std::find(ids.begin(), ids.end(), text) == ids.end()) {
            ids.push_back(std::move(text));
        }
    }
    return ids;
}

/// `{"名字": "广播 id"}` → id 数组 (框架的 `deps_json` 只放 id)
inline std::string depsJsonOfTable(const utilxx_base::Json& table) {
    return depsJsonOf(inputIdsOfTable(table));
}

/// JSON 对象文本 → Json，空串或非法文本给空对象
///
/// 用于插件给的 `broadcasts` / `data` 这类可选对象：写错了不影响其余内容。
inline utilxx_base::Json objectJsonOf(std::string_view text) {
    if (text.empty()) {
        return utilxx_base::Json::object();
    }
    try {
        utilxx_base::Json parsed = utilxx_base::Json::parse(text);
        if (parsed.is_object()) {
            return parsed;
        }
    } catch (...) {
        // 非法文本: 当没给，主程序侧还会再校验一次
    }
    return utilxx_base::Json::object();
}

/// 提交一份内容: 先声明项、再内容; 内容没注册上就把声明项撤掉
///
/// 工具行与其它内容都走这一条, 以免每处各写一遍提交与回滚。
template<typename Ctx>
inline asio::awaitable<bool> clientSubmitContentAsync(
    Ctx&                ctx,
    std::string_view    slot,
    std::string_view    id,
    std::string_view    title,
    std::string_view    dataJson,
    std::string_view    depsJson,
    int32_t             order,
    void(PLUGINXX_CALL* generate)(
        const PluginxxHost*,
        const PluginxxStringView*,
        void*,
        const PluginxxOperatorNotify*,
        PluginxxString*
    ),
    void*               userData
) {
    const auto* ui = ctx.iface.ui;
    if (!ctx.host || !ui || !ui->register_entry || !ui->register_content) {
        co_return false;
    }
    if (slot.empty() || id.empty() || generate == nullptr) {
        co_return false;
    }
    auto idSv   = PluginStringView::from(id);
    auto slotSv = PluginStringView::from(slot);
    auto dataSv = PluginStringView::from(dataJson);

    PluginxxUiEntrySpec entry{};
    entry.version     = 1;
    entry.struct_size = sizeof(PluginxxUiEntrySpec);
    entry.item_id     = idSv;
    entry.type        = slotSv;
    entry.data_json   = dataSv;
    entry.order       = order;
    auto entryResult  = co_await clientTableAwaitAsync(
        ctx,
        [ctxPtr = &ctx, ui, entry](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return ui->register_entry(ctxPtr->host, &entry, cb, ud, err);
        }
    );
    if (!entryResult.ok()) {
        co_return false;
    }

    auto                  titleSv = PluginStringView::from(title);
    auto                  depsSv  = PluginStringView::from(depsJson);
    PluginxxUiContentSpec content{};
    content.version     = 1;
    content.struct_size = sizeof(PluginxxUiContentSpec);
    content.id          = idSv;
    content.slot        = slotSv;
    content.title       = titleSv;
    content.deps_json   = depsSv;
    content.order       = order;
    content.generate    = generate;
    content.user_data   = userData;
    auto contentResult  = co_await clientTableAwaitAsync(
        ctx,
        [ctxPtr = &ctx, ui, content](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return ui->register_content(ctxPtr->host, &content, cb, ud, err);
        }
    );
    if (!contentResult.ok()) {
        // 内容没注册上就撤销声明项, 不留一个画不出来的位置
        PluginxxString err{nullptr, 0};
        ui->unregister_entry(ctx.host, &idSv, nullptr, nullptr, &err);
        if (err.data != nullptr) {
            PluginString::free(ctx.host, &err);
        }
        co_return false;
    }
    co_return true;
}

/// 注销一份内容: 先撤内容、再撤声明项 (两者用同一个 id)
/// - 失败 (例如主程序不支持 / 已经注销) 返回 false, 不抛异常
template<typename Ctx>
inline asio::awaitable<bool> clientUnregisterContentByIdAsync(Ctx& ctx, std::string_view id) {
    const auto* ui = ctx.iface.ui;
    if (!ctx.host || !ui || id.empty()) {
        co_return false;
    }
    auto idSv = PluginStringView::from(id);
    bool ok   = true;
    if (ui->unregister_content) {
        auto r = co_await clientTableAwaitAsync(
            ctx,
            [ctxPtr = &ctx, ui, idSv](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return ui->unregister_content(ctxPtr->host, &idSv, cb, ud, err);
            }
        );
        ok = ok && r.ok();
    } else {
        ok = false;
    }
    if (ui->unregister_entry) {
        auto r = co_await clientTableAwaitAsync(
            ctx,
            [ctxPtr = &ctx, ui, idSv](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return ui->unregister_entry(ctxPtr->host, &idSv, cb, ud, err);
            }
        );
        ok = ok && r.ok();
    } else {
        ok = false;
    }
    co_return ok;
}

} // namespace detail

/// client 表调用 (**asio 协程形态**): `co_await` 拿结果
///
/// 插件把注册事务写成 `asio::awaitable` 协程时用它 (`start` 入口先 `finishLater(notify)`
/// 再 `ctx.spawn(...)`):
///
/// ```cpp
/// auto r = co_await clientTableOpAsync(ctx, [&](auto cb, auto ud, auto err) {
///     return ui->show_toast(host, &textSv, 0, cb, ud, err);
/// });
/// if (!r.ok()) { /* 记日志 */ }
/// ```
///
/// - 结果是 `pluginxx::TableOpResult`: 业务失败不抛异常, 看 `ok()` / `text()`;
/// - 提交发生在开始 `co_await` 时; 想并行提交用 `asio::co_spawn` 显式开协程。
template<typename Ctx, typename StartFn>
inline asio::awaitable<pluginxx::TableOpResult> clientTableOpAsync(const Ctx& ctx, StartFn&& start) {
    co_return co_await detail::clientTableAwaitAsync(ctx, std::forward<StartFn>(start));
}

/// 从句柄类表结果里取句柄 (失败 / 未受理 → nullptr)
///
/// client 表把句柄以十进制文本放在 `payload` 里 (见 `clientHandleFromText`)。
template<typename Handle>
inline Handle* clientHandleOf(const pluginxx::detail::TableOpResult& result) {
    return result.ok() ? agentxx::plugin::clientHandleFromText<Handle>(result.text()) : nullptr;
}

/* ==================== client 展示面便捷入口 (插件侧) ====================
 *
 * 这些函数给 client 侧的 start/mount/回调里的**同步写法**用: 调用方本来就在
 * client IO 线程时主程序内联完成 (注册完立刻可用, 不产生等待); 在插件自己的线程上会
 * 等到完成。事件回调这类不能写成协程的地方都能直接调。
 */

/// 更新/删除工具消息装饰 (空 decorJson = 删除); 返回 0 成功
inline int32_t clientUpdateToolDecor(
    const PluginxxHost*        host,
    const AgentxxClientUiInterface* ui,
    std::string_view           toolCallId,
    std::string_view           decorJson
) {
    if (!host || !ui || !ui->update_tool_decor) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    const auto iface = ClientInterfaces::query(host);
    auto       tcid  = PluginStringView::from(toolCallId.data(), toolCallId.size());
    auto       decor = PluginStringView::from(decorJson.data(), decorJson.size());
    clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return ui->update_tool_decor(host, &tcid, &decor, cb, ud, err);
    });
    return AGENTXX_RESULT_OK;
}

/// 打开通用 overlay (**提交即返回**); 返回 `AGENTXX_RESULT_OK` 表示已提交
inline int32_t clientOpenOverlay(
    const PluginxxHost*        host,
    const AgentxxClientUiInterface* ui,
    const AgentxxOverlaySpec*  spec
) {
    if (!host || !ui || !ui->open_overlay || !spec) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    const auto iface = ClientInterfaces::query(host);
    clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return ui->open_overlay(host, spec, cb, ud, err);
    });
    return AGENTXX_RESULT_OK;
}

/// 绑定动作处理器 (**提交即返回**); 返回是否已提交
inline bool clientBindAction(
    const PluginxxHost*        host,
    const AgentxxClientUiInterface* ui,
    std::string_view           targetId,
    AgentxxUiActionFn          onAction,
    void*                      userData
) {
    if (!host || !ui || !ui->bind_action_handler || !onAction) {
        return false;
    }
    const auto iface  = ClientInterfaces::query(host);
    auto       target = PluginStringView::from(targetId.data(), targetId.size());
    return clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return ui->bind_action_handler(host, &target, onAction, userData, cb, ud, err);
    });
}

/// 发一条跨端事件到 agent 侧 (**提交即返回**); 返回是否已提交
inline bool clientSendPluginData(
    const PluginxxHost*          host,
    const AgentxxClientWireInterface* wire,
    std::string_view             topic,
    std::string_view             json
) {
    if (!host || !wire || !wire->send_plugin_data || topic.empty()) {
        return false;
    }
    const auto iface   = ClientInterfaces::query(host);
    auto       t       = PluginStringView::from(topic.data(), topic.size());
    auto       payload = PluginStringView::from(json.data(), json.size());
    return clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return wire->send_plugin_data(host, &t, &payload, cb, ud, err);
    });
}

/// 注册斜杠命令 (**协程形态**); 返回是否已受理
/// - `execute` 是异步操作约定: 动作 JSON 经它自己的 `notify` 交回 (见
///   [AgentxxClientCommandExecuteFn]), 回调内部立刻 `notifyText` 就是同步完成;
/// - `commandData` 只给 `execute` 用 (与本次调用的完成回调无关)
template<typename Ctx>
inline asio::awaitable<bool> clientRegisterCommandAsync(
    Ctx&                          ctx,
    std::string                   name,
    std::string                   description,
    AgentxxClientCommandExecuteFn execute,
    void*                         commandData
) {
    const auto* ui = ctx.iface.clientUi;
    if (!ctx.host || !ui || !ui->register_command || name.empty() || !execute) {
        co_return false;
    }
    auto nameSv = PluginStringView::from(name);
    auto descSv = PluginStringView::from(description);
    auto r      = co_await detail::clientTableAwaitAsync(
        ctx,
        [ctxPtr = &ctx, ui, nameSv, descSv, execute, commandData](
                                                    PluginxxOperatorCallback cb,
                                                    void*                    ud,
                                                    PluginxxString*          err
                                                ) {
            return ui->register_command(
                ctxPtr->host,
                &nameSv,
                &descSv,
                execute,
                commandData,
                cb,
                ud,
                err
            );
        }
    );
    co_return r.ok();
}

/// 注销斜杠命令 (只提交, 不等结果)
inline void clientUnregisterCommand(
    const PluginxxHost*         host,
    const AgentxxClientUiInterface* ui,
    std::string_view            name
) {
    if (!host || !ui || !ui->unregister_command || name.empty()) {
        return;
    }
    auto nameSv = PluginStringView::from(name.data(), name.size());
    ui->unregister_command(host, &nameSv, nullptr, nullptr, nullptr);
}

/// 以成功完成一次操作回调 (正文原样交给调用方; 空正文 = 没有内容)
///
/// 命令回调、渲染回调这类“回答型”回调都用它收尾; 每个 `notify` 只回调一次。
inline void notifyText(const PluginxxOperatorNotify* notify, std::string_view text) {
    if (!notify || !notify->done) {
        return;
    }
    auto sv = PluginStringView::from(text.data(), text.size());
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &sv);
}

/// 以失败完成一次操作回调 (原因文本交给调用方)
inline void notifyError(const PluginxxOperatorNotify* notify, std::string_view reason) {
    if (!notify || !notify->done) {
        return;
    }
    auto sv = PluginStringView::from(reason.data(), reason.size());
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_FAILED, &sv);
}



namespace detail {

/// 手写 get_info 入口的公共实现 (client 侧)
inline int32_t fillClientPluginInfo(
    PluginxxInfo*    out,
    std::string_view name,
    std::string_view version,
    std::string_view description
) noexcept {
    return pluginxx::detail::fillPluginInfo(
        out,
        name,
        version,
        description,
        AGENTXX_CLIENT_PLUGIN_MIN_API_VERSION
    );
}

} // namespace detail

/* ==================== 工具行: 声明项 + 内容 ==================== */

/// 一次工具行的输入 (折叠头与展开体各调用一次)
///
/// - 参数可能还没输出完 (运行中), 按"缺值就给默认展示"处理
/// - `summary` 为真时只要一行文字, 为假时给整块内容
struct ToolRowInput {
    std::string toolName;   ///< 工具名 (如 `agentxx_filesystem_read`)
    std::string argsJson;   ///< 这次调用的参数原文
    std::string resultText; ///< 结果文本 (运行中为空)
    int         width    = 0;     ///< 可用的显示宽度 (列; 0 = 未知)
    bool        summary  = true;  ///< true = 折叠头, false = 展开体
    bool        finished = false; ///< 这次调用已结束
    bool        error    = false; ///< 这次调用以失败结束
};

/// 工具行内容: 两个可选部分, 都不给内容时界面走默认渲染
struct ToolRowSpec {
    /// 折叠头一行 (空串 = 本次没有内容)
    std::function<std::string(const ToolRowInput&)> summary;
    /// 展开体 (界面描述层的块数组; 一项也不加 = 默认展开体)
    std::function<void(const ToolRowInput&, utilxx_base::Json&)> body;
};

/// 已注册的工具行 (生成函数的状态; 插件实例持它到卸载)
///
/// 注册走 `agentxx.client.tool` 上的**声明项 + 内容**, 不再是单独的回调注册:
/// 主程序按 (调用, 折叠 / 展开) 各请一份并缓存, 插件只管把这次调用变成内容。
class ToolRow {
public:

    /// `agentxx.client.tool` 插槽的短名
    static constexpr std::string_view kSlot = "tool";

    /// 生成函数不需要声明依赖: 这次调用的数据全在 `local.tool` 里
    static constexpr std::string_view kDepsJson = "[]";

    ToolRow(std::string toolName, std::string displayName, ToolRowSpec spec) :
        toolName_(std::move(toolName)),
        displayName_(displayName.empty() ? toolName_ : std::move(displayName)),
        spec_(std::move(spec)) {}

    const std::string& toolName() const noexcept {
        return toolName_;
    }

    const std::string& displayName() const noexcept {
        return displayName_;
    }

    /// 声明项的 `data` (`{"tool":…,"displayName":…}`: 主程序据此知道这份内容对应哪个工具)
    std::string declarationDataJson() const {
        utilxx_base::Json data = utilxx_base::Json::object();
        data["tool"]           = toolName_;
        data["displayName"]    = displayName_;
        return data.dump();
    }

    /// 内容生成函数 (主程序调; 内容约定 `{"json": <界面文档>}`)
    ///
    /// - 拿不到内容时交空文档: 界面走自己的默认渲染, 不算失败
    /// - 在插件执行线程上跑 (与工具 execute 同一个线程)
    static void PLUGINXX_CALL generate(
        const PluginxxHost*           host,
        const PluginxxStringView*     ctx_json,
        void*                         user_data,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    ) {
        if (notify == nullptr || notify->done == nullptr) {
            PluginString::set(host, error_out, "tool row needs a completion callback");
            return;
        }
        auto* self = static_cast<ToolRow*>(user_data);
        if (self == nullptr) {
            PluginString::set(host, error_out, "tool row is gone");
            return;
        }
        std::string payload = "{\"json\":{}}";
        try {
            utilxx_base::Json ctx = utilxx_base::Json::object();
            if (ctx_json != nullptr && ctx_json->data != nullptr && ctx_json->size > 0) {
                auto parsed = utilxx_base::Json::parse(
                    std::string_view{ctx_json->data, static_cast<size_t>(ctx_json->size)}
                );
                if (parsed.is_object()) {
                    ctx = std::move(parsed);
                }
            }
            auto stringOf = [ctxPtr = &ctx](const char* key) -> std::string {
                const auto it = ctxPtr->find(key);
                return (it != ctxPtr->end() && it->is_string()) ? it->get<std::string>()
                                                            : std::string{};
            };
            // 这次调用的数据在 `args.tool` 里; 折叠头还是展开体看
            // `values["scope:agentxx.part"]`
            static const utilxx_base::Json kEmpty = utilxx_base::Json::object();
            const auto& args = [ctxPtr = &ctx]() -> const utilxx_base::Json& {
                const auto it = ctxPtr->find("args");
                return it != ctxPtr->end() && it->is_object() ? *it : kEmpty;
            }();
            const auto& tool = [&args]() -> const utilxx_base::Json& {
                const auto it = args.find("tool");
                return it != args.end() && it->is_object() ? *it : kEmpty;
            }();
            const auto& values = [ctxPtr = &ctx]() -> const utilxx_base::Json& {
                const auto it = ctxPtr->find("values");
                return it != ctxPtr->end() && it->is_object() ? *it : kEmpty;
            }();
            auto toolStringOf = [&tool](const char* key) -> std::string {
                const auto it = tool.find(key);
                return (it != tool.end() && it->is_string()) ? it->get<std::string>()
                                                              : std::string{};
            };
            ToolRowInput in;
            in.toolName   = self->toolName_;
            in.argsJson   = toolStringOf("args");
            in.resultText = toolStringOf("result");
            if (const auto w = tool.find("width"); w != tool.end() && w->is_number()) {
                in.width = w->get<int>();
            }
            const std::string part
                = values.value(std::string{"scope:agentxx.part"}, std::string{});
            in.summary        = part != "body";
            const std::string state = toolStringOf("state");
            in.finished       = state != "running";
            in.error          = state == "error";
            if (in.summary) {
                const std::string line = self->spec_.summary ? self->spec_.summary(in)
                                                             : std::string{};
                if (!line.empty()) {
                    utilxx_base::Json block = utilxx_base::Json::object();
                    block["kind"]           = "Text";
                    block["text"]           = line;
                    utilxx_base::Json doc   = utilxx_base::Json::object();
                    doc["blocks"]           = utilxx_base::Json::array({block});
                    payload = std::string{"{\"json\":"} + doc.dump() + "}";
                }
            } else if (self->spec_.body) {
                utilxx_base::Json blocks = utilxx_base::Json::array();
                self->spec_.body(in, blocks);
                if (blocks.is_array() && !blocks.empty()) {
                    payload = std::string{"{\"json\":{\"blocks\":"} + blocks.dump() + "}}";
                }
            }
        } catch (...) {
            // 生成失败按“没有内容”处理 (界面走默认渲染), 不打扰用户
            payload = "{\"json\":{}}";
        }
        const PluginxxStringView view{payload.data(), static_cast<uint64_t>(payload.size())};
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
    }

private:

    std::string toolName_;
    std::string displayName_;
    ToolRowSpec spec_;
};

/// 注册一个工具行 (声明项 + 内容); 返回的句柄要由插件实例持有
///
/// - 主程序不支持声明式界面时返回 `nullptr` (界面保持默认渲染)
/// - 主程序保存的生成函数 `user_data` 指向这个对象: 释放句柄之前先用
///   [clientUnregisterToolRowAsync] 注销 (或让句柄活到插件卸载)
/// - 两条表调用都要等, 所以只能写在协程里:
///
/// ```cpp
/// ctx.toolRows.push_back(
///     co_await clientRegisterToolRowAsync(ctx, "agentxx_filesystem_read", "Read", spec));
/// ```
template<typename Ctx>
inline asio::awaitable<std::shared_ptr<ToolRow>> clientRegisterToolRowAsync(
    Ctx&           ctx,
    std::string_view toolName,
    std::string_view displayName,
    ToolRowSpec    spec
) {
    if (toolName.empty()) {
        co_return nullptr;
    }
    auto row = std::make_shared<ToolRow>(
        std::string{toolName},
        std::string{displayName},
        std::move(spec)
    );
    const bool ok = co_await detail::clientSubmitContentAsync(
        ctx,
        ToolRow::kSlot,
        row->toolName(),
        row->displayName(),
        row->declarationDataJson(),
        ToolRow::kDepsJson,
        0,
        &ToolRow::generate,
        row.get()
    );
    co_return ok ? row : nullptr;
}

/// 注销一个工具行 (声明项 + 内容; 主程序随后的生成调用不再落到这个对象)
///
/// - 释放 [ToolRow] 的 `shared_ptr` 之前调用
/// - 没有注册成功 / 已经注销时返回 false
template<typename Ctx>
inline asio::awaitable<bool> clientUnregisterToolRowAsync(Ctx& ctx, std::string_view toolName) {
    if (toolName.empty()) {
        co_return false;
    }
    co_return co_await detail::clientUnregisterContentByIdAsync(ctx, toolName);
}

/* ==================== 界面内容: 声明项 + 内容 ==================== */


/// 推送一份算好的内容 (内容要先注册上; 文档就是内容本身, 不用再包 `json`)
///
/// 提交即返回: 从任何线程都能调 (包括广播回调与网络线程)。
inline int32_t clientPushContent(
    const PluginxxHost*     host,
    const PluginxxUiInterface*  ui,
    std::string_view            id,
    std::string_view            documentJson
) {
    if (!host || !ui || !ui->push_content || id.empty() || documentJson.empty()) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    const auto iface = ClientInterfaces::query(host);
    auto       idSv  = PluginStringView::from(id.data(), id.size());
    auto       docSv = PluginStringView::from(documentJson.data(), documentJson.size());
    clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return ui->push_content(host, &idSv, &docSv, cb, ud, err);
    });
    return AGENTXX_RESULT_OK;
}

/// 让主程序按当前变量重新生成 ([ids] 为空 = 该插槽上本插件的全部内容)
inline int32_t clientRefreshContent(
    const PluginxxHost*             host,
    const PluginxxUiInterface*          ui,
    std::string_view                slot,
    const std::vector<std::string>& ids = {}
) {
    if (!host || !ui || !ui->update_slot || slot.empty()) {
        return AGENTXX_RESULT_ERROR_UNSUPPORTED;
    }
    const auto        iface   = ClientInterfaces::query(host);
    auto              slotSv  = PluginStringView::from(slot.data(), slot.size());
    const std::string idsJson = detail::depsJsonOf(ids);
    auto              idsSv   = PluginStringView::from(idsJson);
    clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
        return ui->update_slot(host, &slotSv, &idsSv, cb, ud, err);
    });
    return AGENTXX_RESULT_OK;
}

/// 一份界面内容的注册参数
///
/// 位置由 `slot` 短名给出 (`status` / `panel` / `info` / `tool` …), 具体是哪一处由
/// `id` 给出: 同一个插槽上可以有多份内容, 界面按 `order` 与注册顺序摆。
struct ContentSpec {
    std::string              slot;    ///< 插槽短名
    std::string              id;      ///< 短名 (同一插槽上唯一)
    std::string              title;   ///< 展示名 (可空)
    utilxx_base::Json        data = utilxx_base::Json::object(); ///< 声明项的 data
    /// 生成时要读的变量，是 id 数组：值变化会让主程序重新调一次生成函数
    ///
    /// 插件通常手上是“短名 → 广播 id”表：用 `detail::inputIdsOfTable()` 拆出这一边，
    /// 同一张表原样写进文档的 `broadcasts`，两处名字对得上。
    /// 生成函数的 `ctx` 以 **id 为键**，与文档里的 `{"var": id}` 一致。
    std::vector<std::string> inputs;
    int32_t                  order = 0; ///< 同一插槽上的排序
    /// 生成函数: 拿到的 `ctx` 是 `{id: 当前值}` + 作用域三段 `args` / `values` / `data`,
    /// 往 `out` 里写界面文档
    ///
    /// 不写就是"只推不算": 生成函数回最近一次 [Content::publish] 的文档
    /// (状态由别的线程更新时用这个, 以免在插件执行线程上跨线程读别人的状态)。
    std::function<void(const utilxx_base::Json& ctx, utilxx_base::Json& out)> generate;
};

/// 一份界面内容: 声明项 (位置) + 内容 (生成函数 / 推送)
///
/// 插件实例持它到卸载: 生成函数的状态在它身上, 提前释放会让主程序调到已销毁的对象;
/// 确实要提前释放时先用 [clientUnregisterContentAsync] 注销。
class Content {
public:
    Content(const PluginxxHost* host, const PluginxxUiInterface* ui, ContentSpec spec) :
        host_(host),
        ui_(ui),
        spec_(std::move(spec)) {}

    const std::string& id() const noexcept {
        return spec_.id;
    }

    const std::string& slot() const noexcept {
        return spec_.slot;
    }

    /// 有没有自带生成函数 (`false` = 只推不算)
    bool hasGenerate() const noexcept {
        return static_cast<bool>(spec_.generate);
    }

    /// 声明项的 `data` (对象文本)
    std::string declarationDataJson() const {
        return spec_.data.is_object() ? spec_.data.dump() : std::string{"{}"};
    }

    /// 推一份算好的文档: 记住它 (主程序之后来问也回这一份) 并交给主程序
    ///
    /// 跨线程安全: 状态通常由广播回调 / 网络线程更新, 算好的文档放这里,
    /// 生成函数 (插件执行线程) 只读它。
    int32_t publish(std::string documentJson) {
        if (documentJson.empty()) {
            return AGENTXX_RESULT_ERROR_ARG;
        }
        {
            std::lock_guard<std::mutex> lock{mtx_};
            snapshot_ = documentJson;
        }
        return clientPushContent(host_, ui_, spec_.id, documentJson);
    }

    /// 最近一次 [publish] 的文档 (没有就是空串)
    std::string snapshot() const {
        std::lock_guard<std::mutex> lock{mtx_};
        return snapshot_;
    }

    /// 生成函数 (主程序调): 交给 [ContentSpec::generate], 没有就回最近一次推的文档
    ///
    /// - 结果包成内容约定的 `{"json": <界面文档>}`
    /// - 跑在插件执行线程上; 拿不到内容时交空文档 (界面先用上一份)
    static void PLUGINXX_CALL generate(
        const PluginxxHost*           host,
        const PluginxxStringView*     ctx_json,
        void*                         user_data,
        const PluginxxOperatorNotify* notify,
        PluginxxString*               error_out
    ) {
        if (notify == nullptr || notify->done == nullptr) {
            PluginString::set(host, error_out, "content needs a completion callback");
            return;
        }
        auto* self = static_cast<Content*>(user_data);
        if (self == nullptr) {
            PluginString::set(host, error_out, "content is gone");
            return;
        }
        std::string doc;
        try {
            if (self->spec_.generate) {
                utilxx_base::Json raw = utilxx_base::Json::object();
                if (ctx_json != nullptr && ctx_json->data != nullptr && ctx_json->size > 0) {
                    auto parsed = utilxx_base::Json::parse(
                        std::string_view{ctx_json->data, static_cast<size_t>(ctx_json->size)}
                    );
                    if (parsed.is_object()) {
                        raw = std::move(parsed);
                    }
                }
                // 主程序给的上下文以广播 id 作键，与文档里的 `{"var": id}` 一致
                utilxx_base::Json ctx = utilxx_base::Json::object();
                if (raw.is_object()) {
                    ctx = std::move(raw);
                }
                utilxx_base::Json out = utilxx_base::Json::object();
                self->spec_.generate(ctx, out);
                if (out.is_object() && !out.empty()) {
                    doc = out.dump();
                }
            } else {
                doc = self->snapshot();
            }
        } catch (...) {
            // 生成失败按“没有内容”处理 (界面先用上一份), 不打扰用户
            doc.clear();
        }
        const std::string payload =
            doc.empty() ? std::string{"{\"json\":{}}"} : std::string{"{\"json\":"} + doc + "}";
        const PluginxxStringView view{payload.data(), static_cast<uint64_t>(payload.size())};
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, &view);
    }

private:
    const PluginxxHost*         host_ = nullptr;
    const PluginxxUiInterface*      ui_   = nullptr;
    ContentSpec                 spec_;
    mutable std::mutex          mtx_;
    std::string                 snapshot_;
};

/// 注册一份内容 (声明项 + 内容); 返回的句柄要由插件实例持有
///
/// - 主程序不支持声明式界面时返回 `nullptr` (界面保持自己的默认渲染)
/// - 两条表调用都要等, 所以只能写在协程里:
///
/// ```cpp
/// ctx.panel = co_await clientRegisterContentAsync(ctx, {
///     .slot  = "panel",
///     .id    = "agentxx_chatbot.bots",
///     .title = "Bots",
///     .data  = utilxx_base::Json{{"title", "Bots"}},
/// });
/// ctx.panel->publish(doc);  // 之后算好一份就推一份
/// ```
template<typename Ctx>
inline asio::awaitable<std::shared_ptr<Content>> clientRegisterContentAsync(
    Ctx&        ctx,
    ContentSpec spec
) {
    if (spec.slot.empty() || spec.id.empty()) {
        co_return nullptr;
    }
    const bool               pushOnly = !spec.generate;
    const std::string        title    = spec.title;
    const std::string        depsJson = detail::depsJsonOf(spec.inputs);
    const int32_t            order    = spec.order;
    auto content = std::make_shared<Content>(ctx.host, ctx.iface.ui, std::move(spec));
    const bool ok = co_await detail::clientSubmitContentAsync(
        ctx,
        content->slot(),
        content->id(),
        title,
        content->declarationDataJson(),
        depsJson,
        order,
        &Content::generate,
        content.get()
    );
    if (!ok) {
        co_return nullptr;
    }
    if (pushOnly) {
        // 只推不算: 注册完先让主程序来取一次 (开始之前推的那次还没注册上)
        clientRefreshContent(ctx.host, ctx.iface.ui, content->slot(), {content->id()});
    }
    co_return content;
}

/// 注销一份内容 (声明项 + 内容; 用注册时的 `id`)
///
/// - 释放 [Content] 的 `shared_ptr` 之前调用
/// - 没有注册成功 / 已经注销时返回 false
template<typename Ctx>
inline asio::awaitable<bool> clientUnregisterContentAsync(Ctx& ctx, std::string_view id) {
    if (id.empty()) {
        co_return false;
    }
    co_return co_await detail::clientUnregisterContentByIdAsync(ctx, id);
}


/* ==================== Client 侧通用交互: ActionController (header-only) ====================
 *
/// 插件侧 Lambda 风格的动作绑定设施 (实例内存 map<动作 id, handler>):
/// - 描述里只传动作名 (函数指针不可序列化, 见三条硬性规则), 映射留在插件侧内存
/// - 只在 IO 线程 on/dispatch (与事件 handler 同约定), 无需锁
/// - dispatch 为 C 回调 (填入 bind_action_handler), 空指针守卫 + 参数解析失败给 {}
///   + handler 异常也被忽略并记日志, 不外泄 C 边界
///
/// 按钮是**界面描述层**的组件项 (`pluginxx::ui::ItemPtr`, 见 [makeButton]): 动作以
/// dispatch 形式写进 `item->action`, 客户端按动作通道派发回本控制器的 handler。
/// 组件加载走 kit: 基础 kit 在 `pluginxx::ui::kit`, 本客户端的常用组合在
/// `agentxx::ui::kit`(生成的 `agentxx/plugin/api/agentxx_ui_kit.g.h`, 自包含)。
 */

namespace kit {

class ActionController {
public:

    using Handler = std::function<void(const utilxx_base::Json& args)>;

    /// 注册动作处理器 (IO 线程; 同 actionId 覆盖)
    void on(std::string actionId, Handler h) {
        handlers_[std::move(actionId)] = std::move(h);
    }

    /// 注销动作处理器 (不存在忽略)
    void off(const std::string& actionId) {
        handlers_.erase(actionId);
    }

    /// 生成按钮组件 (动作 id 自增 act_N; 处理函数留在插件侧 map, 见类头说明)
    /// - `onClick` 为空时仍生成可点按钮 (固定动作名由调用方另行 on() 绑定, 例如
    ///   planning 的常量动作名)
    /// - `color`: 语义色 (空 = 按钮默认色; "accent" / "error" / "hint" 等)
    /// - `variant`: 按钮样式 ("normal" / "full" / "simple"; 空 = normal)
    /// - `args`: 派发时回传给 handler 的参数 (客户端在动作参数里原样带上)
    pluginxx::ui::ItemPtr makeButton(
        std::string       label,
        Handler           onClick = nullptr,
        std::string       color    = {},
        utilxx_base::Json args    = utilxx_base::Json::object(),
        std::string       variant = {}
    ) {
        const std::string id = "act_" + std::to_string(++counter_);
        if (onClick) {
            handlers_[id] = std::move(onClick);
        }
        pluginxx::ui::Action action;
        action.kind = pluginxx::ui::Action::Kind::Call;
        action.name = id;
        if (args.is_object() && !args.empty()) {
            action.argsJson = args.dump();
        }
        // 经 agentxx 扩展 kit 生成 (kit 只加载, 语义与手写一致; 生成物见
        // agentxx/plugin/api/agentxx_ui_kit.g.h)
        pluginxx::ui::Json params;
        params["label"]        = std::move(label);
        params["variant"]      = variant.empty() ? std::string{"normal"} : std::move(variant);
        params["action"]       = pluginxx::ui::dumpAction(action);
        pluginxx::ui::ItemPtr btn = agentxx::ui::kit::button(params);
        if (!color.empty()) {
            if (auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*btn)) {
                button->color = std::move(color);
            }
        }
        return btn;
    }

    /// C 回调 (填入 bind_action_handler 的 on_action; ud = 本实例指针)
    static void PLUGINXX_CALL dispatch(const AgentxxUiActionContext* ctx, void* ud) {
        auto* self = static_cast<ActionController*>(ud);
        if (!self || !ctx) {
            return;
        }
        try {
            const std::string actionId(
                ctx->action_id.data ? ctx->action_id.data : "",
                static_cast<size_t>(ctx->action_id.size)
            );
            auto it = self->handlers_.find(actionId);
            if (it == self->handlers_.end() || !it->second) {
                return;
            }
            utilxx_base::Json args = utilxx_base::Json::object();
            if (ctx->action_args.data && ctx->action_args.size > 0) {
                try {
                    auto parsed = utilxx_base::Json::parse(std::string_view{
                        ctx->action_args.data,
                        static_cast<size_t>(ctx->action_args.size)
                    });
                    if (parsed.is_object()) {
                        args = std::move(parsed);
                    }
                } catch (...) {
                    // 解析失败给 {} (约定)
                }
            }
            it->second(args);
        } catch (...) {
            // handler 异常不外泄 C 边界 (主程序另有保护, 此处静默忽略)
        }
    }

    bool empty() const noexcept {
        return handlers_.empty();
    }

    size_t size() const noexcept {
        return handlers_.size();
    }

private:

    std::unordered_map<std::string, Handler> handlers_;
    uint64_t                                 counter_ = 0;
};

} // namespace kit

/* ==================== 客户端插件实例上下文基类 ==================== */

/// diff overlay 的一段替换 (见 [ClientPluginBase::showDiffOverlay])
struct DiffSegment {
    std::string oldStr; ///< 替换前文本
    std::string newStr; ///< 替换后文本
};

/// 客户端插件实例上下文基类
///
/// 继承 `pluginxx::PluginBaseT<ClientInterfaces>`: 拿 `host` / `iface` / `log` 与协程驱动
/// `bridge()` / `spawn(...)`。`start` 里的注册事务写成协程，用
/// `finishLater(notify)` + `spawn` + 逐条 `co_await clientTableOpAsync(...)`;
/// 展台类的查询 (客户端状态 / 区域尺寸 / 语言 …) 也都是协程形态 (`*Async`)。
class ClientPluginBase : public pluginxx::PluginBaseT<ClientInterfaces> {
public:

    using Base = pluginxx::PluginBaseT<ClientInterfaces>;

    kit::ActionController actions;

    ClientPluginBase() = default;

    virtual ~ClientPluginBase() {
        if (lifeToken_) {
            lifeToken_->store(false, std::memory_order_release);
        }
    }

    std::shared_ptr<std::atomic<bool>> lifeToken() const {
        return lifeToken_;
    }

    /// 客户端会话状态 JSON (**协程形态**; 也用 [refreshClientStateAsync] 缓存快照)
    asio::awaitable<std::string> clientStateAsync() const {
        if (!host || !iface.session || !iface.session->get_client_state) {
            co_return std::string{"{}"};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.session->get_client_state(host, cb, ud, err);
            }
        );
        co_return r.ok() ? std::string{r.text()} : std::string{"{}"};
    }

    /// 客户端会话状态解析成对象 (**协程形态**; 解析失败给空对象)
    asio::awaitable<utilxx_base::Json> clientStateJsonAsync() const {
        auto text = co_await clientStateAsync();
        if (text.empty() || text == "{}") {
            co_return utilxx_base::Json::object();
        }
        try {
            co_return utilxx_base::Json::parse(text);
        } catch (...) {
            co_return utilxx_base::Json::object();
        }
    }

    /// 实例参数 JSON (**协程形态**)
    asio::awaitable<std::string> argsJsonAsync() const {
        if (!host || !iface.config || !iface.config->get_plugin_args) {
            co_return std::string{"{}"};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.config->get_plugin_args(host, cb, ud, err);
            }
        );
        co_return r.ok() ? std::string{r.text()} : std::string{"{}"};
    }

    /// 实例配置文件路径 (**协程形态**)
    asio::awaitable<std::string> configPathAsync() const {
        if (!host || !iface.config || !iface.config->get_plugin_config_path) {
            co_return std::string{};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.config->get_plugin_config_path(host, cb, ud, err);
            }
        );
        co_return r.ok() ? std::string{r.text()} : std::string{};
    }

    /// 本插件的数据目录 (**协程形态**): `{data_dir}/plugins/data/{插件 id}/`
    ///
    /// - 主程序加载时就建好了目录, 插件自己的持久化 (缓存 / 配置 / 下载 / 媒体)
    ///   一律放这里, **不要**自己拼 `data_dir`
    /// - 空串 = 本进程没有数据目录 (主程序没配 `data_dir`) 或建目录失败:
    ///   插件据此降级为不写入磁盘
    /// - 目录规范与命名安全化见
    ///   [plugin_paths.h](/agent/lib/include/agentxx/plugin/plugin_paths.h)
    /// - 高频值建议在 `start` 里取一次缓存 (查询要经表调用, 不是本地读写)
    asio::awaitable<std::string> dataDirAsync() const {
        if (!host || !iface.self || !iface.self->get_own_info) {
            co_return std::string{};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.self->get_own_info(host, cb, ud, err);
            }
        );
        co_return r.ok() ? dataDirOfOwnInfo(r.text()) : std::string{};
    }

    /// 当前语言代码 (**协程形态**)
    asio::awaitable<std::string> languageAsync() const {
        if (!host || !iface.config || !iface.config->get_language) {
            co_return std::string{"en"};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.config->get_language(host, cb, ud, err);
            }
        );
        co_return (r.ok() && !r.text().empty()) ? std::string{r.text()} : std::string{"en"};
    }

    /// 设置语言 (**协程形态**; 返回是否已受理)
    asio::awaitable<bool> setLanguageAsync(std::string lang) const {
        if (!host || !iface.self || !iface.self->set_language) {
            co_return false;
        }
        auto sv = PluginStringView::from(lang);
        auto r  = co_await detail::clientTableAwaitAsync(
            *this,
            [this, sv](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.self->set_language(host, &sv, cb, ud, err);
            }
        );
        co_return r.ok();
    }

    /// 显示 toast (只提交, 不等结果)
    void showToast(std::string_view text, int32_t level = 0) const {
        if (!host || !iface.clientUi || !iface.clientUi->show_toast) {
            return;
        }
        auto sv = PluginStringView::from(text.data(), text.size());
        iface.clientUi->show_toast(host, &sv, level, nullptr, nullptr, nullptr);
    }

    /// 代发用户消息 (**协程形态**); 返回是否已受理
    asio::awaitable<bool> sendUserInputAsync(std::string sessionId, std::string text) const {
        if (!host || !iface.session || !iface.session->send_user_input) {
            co_return false;
        }
        auto sidSv = PluginStringView::from(sessionId);
        auto txtSv = PluginStringView::from(text);
        auto r     = co_await detail::clientTableAwaitAsync(
            *this,
            [this, sidSv, txtSv](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.session->send_user_input(host, &sidSv, &txtSv, cb, ud, err);
            }
        );
        co_return r.ok();
    }

    /// 请求取消当前轮次 (只提交, 不等结果)
    void requestCancel(std::string_view sessionId) const {
        if (!host || !iface.session || !iface.session->request_cancel) {
            return;
        }
        auto sidSv = PluginStringView::from(sessionId.data(), sessionId.size());
        iface.session->request_cancel(host, &sidSv, nullptr, nullptr, nullptr);
    }

    // ==================== 展示扩展便捷方法 ====================
    //
    // 这些方法是展示接口的薄封装: 用界面描述层 (cxx_pluginxx_ui, `pluginxx::ui`)
    // 的构建器 (`pluginxx::ui::build` / kit) 或直接构造组件项后提交给 overlay,
    // 避免各处手写 JSON 拼接。
    //
    // 打开 overlay 的方法**提交即返回**, 因此可以从任何线程调用,
    // 包括插件执行线程与事件回调 —— 不会等 io 线程。
    //
    // 插件可用 `agentxx::ui` 指代描述层与扩展 kit (`agentxx::ui::kit`)。

    /// 组件树 → 界面文档 (`{"broadcasts"?, "blocks":[…]}`)
    ///
    /// - `broadcastsJson`：`{"名字": "广播 id"}`，绑定表达式里用这些名字，可空
    static std::string blocksJson(
        const std::vector<pluginxx::ui::ItemPtr>& items,
        const std::string_view                    broadcastsJson = {}
    ) {
        utilxx_base::Json j     = utilxx_base::Json::object();
        auto              table = detail::objectJsonOf(broadcastsJson);
        if (!table.empty()) {
            j["broadcasts"] = std::move(table);
        }
        j["blocks"] = pluginxx::ui::dumpBlocks(items);
        return j.dump();
    }

    /// 打开自定义 overlay (组件树作为内容)
    ///
    /// - `optionsJson`：界面选项，如 `{"size":"large"}`，可空；不参与求值
    /// - `broadcastsJson`：`{"名字": "广播 id"}`，绑定表达式里用这些名字，可空
    /// - `dataJson`：插件给这份界面的常量数据，表达式里是 `data`，作用域 `scope:agentxx.data`，可空
    int32_t showItemsOverlay(
        std::string_view                          title,
        const std::vector<pluginxx::ui::ItemPtr>& items,
        std::string_view                          optionsJson    = {},
        std::string_view                          broadcastsJson = {},
        std::string_view                          dataJson       = {}
    ) const {
        utilxx_base::Json payload = utilxx_base::Json::object();
        auto              table   = detail::objectJsonOf(broadcastsJson);
        if (!table.empty()) {
            payload["broadcasts"] = std::move(table);
        }
        auto data = detail::objectJsonOf(dataJson);
        if (!data.empty()) {
            payload["data"] = std::move(data);
        }
        payload["blocks"] = pluginxx::ui::dumpBlocks(items);
        return showOverlay(AGENTXX_OVERLAY_CUSTOM, title, payload.dump(), optionsJson);
    }

    /// 打开通用 overlay (`kind` 取 AgentxxOverlayType 的值; payload 语义随类型)
    int32_t showOverlay(
        int              kind,
        std::string_view title,
        std::string_view payload,
        std::string_view optionsJson = {}
    ) const {
        if (!host || !iface.clientUi || !iface.clientUi->open_overlay) {
            return AGENTXX_RESULT_ERROR_UNSUPPORTED;
        }
        AgentxxOverlaySpec spec{};
        spec.version      = 1;
        spec.struct_size  = sizeof(AgentxxOverlaySpec);
        spec.kind         = kind;
        spec.title        = PluginStringView::from(title.data(), title.size());
        spec.payload      = PluginStringView::from(payload.data(), payload.size());
        spec.options_json = PluginStringView::from(optionsJson.data(), optionsJson.size());
        clientTableCall(host, iface, [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
            return iface.clientUi->open_overlay(host, &spec, cb, ud, err);
        });
        return AGENTXX_RESULT_OK;
    }

    /// 打开 diff overlay (单段或多段, 每段一次替换; 主程序按逐行差异渲染)
    /// - `segments` 为空时打开一个"无变化"的 diff (不会失败)
    /// - 多段: 每段各渲染一份逐行差异, 段间以分隔行隔开, 文件路径只在首段展示
    /// - 统一用 `edits` 数组下发 (单段也是一段); 段内字段是 `old_str` / `new_str`
    int32_t showDiffOverlay(
        std::string_view                title,
        std::string_view                path,
        const std::vector<DiffSegment>& segments,
        std::string_view                optionsJson = {}
    ) const {
        utilxx_base::Json payload = utilxx_base::Json::object();
        if (!path.empty()) {
            payload["path"] = path;
        }
        utilxx_base::Json edits = utilxx_base::Json::array();
        for (const auto& seg : segments) {
            utilxx_base::Json one = utilxx_base::Json::object();
            one["old_str"]        = seg.oldStr;
            one["new_str"]        = seg.newStr;
            edits.push_back(std::move(one));
        }
        payload["edits"] = std::move(edits);
        return showOverlay(AGENTXX_OVERLAY_DIFF, title, payload.dump(), optionsJson);
    }

    // ==================== 组件树就地构建 ====================

    /// 工具消息装饰参数 (折叠头标题/摘要 + 展开体组件树)
    struct DecorSpec {
        std::string                          title;   ///< 折叠头标题 (空 = 原始工具名)
        std::string                          summary; ///< 折叠头一行摘要 (空 = 参数预览)
        std::vector<pluginxx::ui::ItemPtr>   items;   ///< 展开体组件树
        /// 展开体里 `$bind` 用的名字 (`{"名字": "广播 id"}`，可空)
        utilxx_base::Json               broadcasts = utilxx_base::Json::object();
        /// 这份装饰自己的常量数据 (表达式里是 `data`，作用域 `scope:agentxx.data`，可空)
        utilxx_base::Json               data       = utilxx_base::Json::object();
    };

    /// 更新某次工具调用的消息装饰 (见 [DecorSpec])
    /// - 空 `toolCallId` 或主程序不支持消息装饰时返回非 0 (插件应降级为不装饰)
    int32_t setToolDecor(std::string_view toolCallId, const DecorSpec& decor) const {
        if (!host || !iface.clientUi || !iface.clientUi->update_tool_decor) {
            return AGENTXX_RESULT_ERROR_UNSUPPORTED;
        }
        if (toolCallId.empty()) {
            return AGENTXX_RESULT_ERROR_ARG;
        }
        utilxx_base::Json j = utilxx_base::Json::object();
        if (!decor.title.empty()) {
            j["title"] = decor.title;
        }
        if (!decor.summary.empty()) {
            j["summary"] = decor.summary;
        }
        j["items"] = pluginxx::ui::dumpBlocks(decor.items);
        // 展开体里的绑定：广播表给表达式用，`data` 进作用域 `scope:agentxx.data`
        if (decor.broadcasts.is_object() && !decor.broadcasts.empty()) {
            j["broadcasts"] = decor.broadcasts;
        }
        if (decor.data.is_object() && !decor.data.empty()) {
            j["data"] = decor.data;
        }
        const std::string json = j.dump();
        auto              sv   = PluginStringView::from(json.data(), json.size());
        auto              tid  = PluginStringView::from(toolCallId.data(), toolCallId.size());
        // 只提交不等结果: 装饰不是调用方要判断成败的操作 (失败在主程序侧记日志)
        const bool submitted = clientTableCall(
            host,
            iface,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.clientUi->update_tool_decor(host, &tid, &sv, cb, ud, err);
            }
        );
        return submitted ? AGENTXX_RESULT_OK : AGENTXX_RESULT_ERROR_FAILED;
    }

    /// 清除某次工具调用的消息装饰 (空 `toolCallId` = 清除本插件全部装饰)
    int32_t clearToolDecor(std::string_view toolCallId = {}) const {
        if (!host || !iface.clientUi || !iface.clientUi->update_tool_decor) {
            return AGENTXX_RESULT_ERROR_UNSUPPORTED;
        }
        auto tid = PluginStringView::from(toolCallId.data(), toolCallId.size());
        auto sv  = PluginStringView::from("", 0);
        const bool submitted = clientTableCall(
            host,
            iface,
            [&](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.clientUi->update_tool_decor(host, &tid, &sv, cb, ud, err);
            }
        );
        return submitted ? AGENTXX_RESULT_OK : AGENTXX_RESULT_ERROR_FAILED;
    }

    // ==================== 能力协商查询 ====================

    /// 刷新客户端状态快照 (**协程形态**)
    ///
    /// `get_client_state()` 是一次表调用, 只能在协程里等; 下面的 [clientStateSnapshot] /
    /// [hostSupports] / [uiCapabilities] 读的是这次刷新的结果, 所以**注册事务里先调一次**
    /// (之后再按需要刷新, 例如换语言后)。没刷新过时快照是空对象:
    /// [hostSupports] 返回 false、[uiCapabilities] 按"描述层全支持"处理。
    asio::awaitable<void> refreshClientStateAsync() {
        auto text = co_await clientStateAsync();
        auto parsed = utilxx_base::Json::object();
        if (!text.empty() && text != "{}") {
            try {
                parsed = utilxx_base::Json::parse(text);
            } catch (...) {
                parsed = utilxx_base::Json::object();
            }
        }
        clientStateCache_ = std::move(parsed);
        uiCapsCached_     = false;
    }

    /// 最近一次 [refreshClientStateAsync] 拿到的客户端状态快照 (未刷新过时是空对象)
    const utilxx_base::Json& clientStateSnapshot() const {
        return clientStateCache_;
    }

    /// 主程序是否声明了某个能力名 (查快照的 `interfaces`)
    /// - 能力名常量见 `agentxx/plugin/plugin_interfaces.h` 的 plugin_interfaces 命名空间
    ///   (如 `agentxx.client.components` / `agentxx.client.form`)
    /// - 读的是 [refreshClientStateAsync] 的快照: 注册事务里没刷新过时为 false
    ///   (老主程序本来也没有这些能力, 降级路径一致)
    bool hostSupports(std::string_view capability) const {
        if (capability.empty()) {
            return false;
        }
        const auto it = clientStateCache_.find("interfaces");
        if (it == clientStateCache_.end() || !it->is_array()) {
            return false;
        }
        for (const auto& entry : *it) {
            if (entry.is_string() && entry.get_string_view() == capability) {
                return true;
            }
        }
        return false;
    }

    /// 客户端界面能力段 (状态快照的 `ui` 段)
    ///
    /// 客户端如实上报自己能画什么: 支持的组件/控件、每个字符格相当于多少 u、默认
    /// 行距。插件据此选择组件, 例如终端不推图片/着色器:
    /// ```c++
    /// if (kit.supportsBlock("Table")) { ... } else { ... }
    /// ```
    /// 没刷新过快照 (或老主程序没这一段) 时按"描述层全支持"处理 —— 内容仍由客户端
    /// 按自身能力降级 (见描述层的 `adapt`), 不会画错。
    ///
    /// 解析结果按实例缓存 (客户端能力在生命周期内不变), 因此在渲染/生成路径里反复
    /// 调用不会有 JSON 解析开销。
    const pluginxx::ui::Capabilities& uiCapabilities() const {
        if (!uiCapsCached_) {
            uiCapsCached_    = true;
            const auto it    = clientStateCache_.find("ui");
            uiCapsCache_     = (clientStateCache_.is_object() && it != clientStateCache_.end()
                            && it->is_object())
                                   ? pluginxx::ui::capabilitiesFromJson(*it)
                                   : pluginxx::ui::fullCapabilities();
        }
        return uiCapsCache_;
    }

    /// 客户端是否支持某个组件 (按能力段判断; 未上报时按支持处理)
    bool supportsBlock(std::string_view name) const {
        return uiCapabilities().supportsBlock(name);
    }

    /// kit 的环境参数 (客户端能力摘要)
    ///
    /// 传给 kit 组件时, kit 会按目标挑选更合适的变体 (例如目标不支持 `Image` 时
    /// 用文字行); 不传时产出中立描述, 由客户端渲染前的 `adapt` 统一处理。
    /// ```c++
    /// items.push_back(agentxx::ui::kit::listRow({{"title", "切歌次数"}}, kitEnv()));
    /// ```
    const pluginxx::ui::Capabilities* kitEnv() const {
        return &uiCapabilities();
    }

    /// 展示区域尺寸 (宽/高; 未上报时返回 0)
    /// - 区域 id 为界面内容的注册 id (`register_content` 的 id)
    /// - 主程序在每次布局后更新快照, 值变化时会另发 `agentxx.client.ui_layout` 频道;
    ///   老主程序 (未声明 `agentxx.client.layout`) 该接口返回 0, 插件应降级为固定宽度
    struct RegionSize {
        int width  = 0;
        int height = 0;
    };

    /// 查一个展示区域当前尺寸 (**协程形态**; 每次都要问主程序, 所以要 `co_await`)
    asio::awaitable<RegionSize> regionSizeAsync(std::string regionId) const {
        RegionSize out;
        if (regionId.empty() || !host) {
            co_return out;
        }
        auto json = co_await clientStateJsonAsync();
        const auto it = json.find("regions");
        if (it == json.end() || !it->is_array()) {
            co_return out;
        }
        for (const auto& entry : *it) {
            if (!entry.is_object()) {
                continue;
            }
            if (entry.value("id", std::string{}) != regionId) {
                continue;
            }
            out.width  = entry.value("w", 0);
            out.height = entry.value("h", 0);
            break;
        }
        co_return out;
    }

    // ==================== 定时器 (`agentxx.client.timer`) ====================

    /// 定时器参数
    struct TimerOptions {
        /// 0 = 一次性; > 0 = 周期触发次数上限 (<=0 视为一次性)
        int repeat = 0;
        /// 关联的展示区域 id (面板/Info 段落 id; 空 = 不关联)
        std::string ownerId = "";
        /// 关联区域不可见时跳过回调 (高频刷新面板时建议开启)
        bool pauseWhenHidden = true;
    };

    /// 定时器句柄: 持有主程序句柄与 std::function; 析构时自动取消
    /// - 插件只需把 shared_ptr 保存在自己的实例上下文里 (实例销毁即取消)
    class TimerHandle {
    public:

        TimerHandle() = default;

        TimerHandle(
            const PluginxxHost*                    h,
            const AgentxxClientTimerInterface*         table,
            AgentxxTimer*                          t,
            std::shared_ptr<std::function<void()>> fn
        ) :
            host_(h),
            table_(table),
            timer_(t),
            fn_(std::move(fn)) {}

        TimerHandle(const TimerHandle&)            = delete;
        TimerHandle& operator=(const TimerHandle&) = delete;

        ~TimerHandle() {
            reset();
        }

        void reset() {
            // 用构造时拿到的表指针, 不再按字符串 IID 重新查表
            if (host_ && timer_ && table_ && table_->cancel_timer) {
                // 只提交, 不等结果 (在 io 线程上也是内联的)
                table_->cancel_timer(host_, timer_, nullptr, nullptr, nullptr);
            }
            timer_ = nullptr;
            fn_.reset();
        }

        bool valid() const {
            return timer_ != nullptr;
        }

        AgentxxTimer* raw() const {
            return timer_;
        }

    private:

        const PluginxxHost*            host_  = nullptr;
        const AgentxxClientTimerInterface* table_ = nullptr;
        AgentxxTimer*                  timer_ = nullptr;
        std::shared_ptr<std::function<void()>> fn_;
    };

    /// 注册定时器 (**协程形态**; 返回句柄, 失败返回 nullptr)
    /// - 失败: spec 非法 / 主程序动画等级 Disabled / 单实例定时器超上限;
    ///   插件应据返回值降级 (不注册即静态展示)
    /// - 回调在 client io 线程执行; 回调内可更新面板/Info/overlay 描述
    asio::awaitable<std::shared_ptr<TimerHandle>> registerTimerAsync(
        int                   intervalMs,
        std::function<void()> fn,
        TimerOptions          opts
    ) {
        if (!host || !iface.timer || !iface.timer->set_timer || !fn) {
            co_return nullptr;
        }
        auto             holder = std::make_shared<std::function<void()>>(std::move(fn));
        AgentxxTimerSpec spec{};
        spec.struct_size       = sizeof(AgentxxTimerSpec);
        spec.version           = 1;
        spec.interval_ms       = intervalMs;
        spec.repeat            = (opts.repeat > 0) ? opts.repeat : 0;
        spec.pause_when_hidden = opts.pauseWhenHidden ? 1 : 0;
        spec.owner_id          = PluginStringView::from(opts.ownerId.data(), opts.ownerId.size());
        spec.on_timer          = [](void* ud) {
            auto* f = static_cast<std::function<void()>*>(ud);
            if (f && *f) {
                (*f)();
            }
        };
        spec.user_data = holder.get();
        auto* timer    = clientHandleOf<AgentxxTimer>(co_await detail::clientTableAwaitAsync(
            *this,
            [this, spec](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.timer->set_timer(host, &spec, cb, ud, err);
            }
        ));
        if (!timer) {
            co_return nullptr;
        }
        co_return std::make_shared<TimerHandle>(
            host,
            iface.timer,
            timer,
            std::move(holder)
        );
    }

    /// 关联展示区域当前是否可见 (**协程形态**; 老主程序无该表返回 false)
    asio::awaitable<bool> isRegionVisibleAsync(std::string regionId) const {
        if (!host || !iface.timer || !iface.timer->is_visible || regionId.empty()) {
            co_return false;
        }
        auto id = PluginStringView::from(regionId);
        auto r  = co_await detail::clientTableAwaitAsync(
            *this,
            [this, id](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.timer->is_visible(host, &id, cb, ud, err);
            }
        );
        co_return r.ok() && r.flag();
    }

    // ==================== 全局快捷键 (`agentxx.client.keybind`) ====================

    /// 快捷键句柄: 持有主程序句柄与 std::function; 析构时自动注销
    class KeybindHandle {
    public:

        KeybindHandle() = default;

        KeybindHandle(
            const PluginxxHost*                    h,
            const AgentxxClientKeybindInterface*       table,
            AgentxxKeybind*                        b,
            std::shared_ptr<std::function<void()>> fn
        ) :
            host_(h),
            table_(table),
            bind_(b),
            fn_(std::move(fn)) {}

        KeybindHandle(const KeybindHandle&)            = delete;
        KeybindHandle& operator=(const KeybindHandle&) = delete;

        ~KeybindHandle() {
            reset();
        }

        void reset() {
            // 用构造时拿到的表指针, 不再按字符串 IID 重新查表
            if (host_ && bind_ && table_ && table_->unregister_keybind) {
                table_->unregister_keybind(host_, bind_, nullptr, nullptr, nullptr);
            }
            bind_ = nullptr;
            fn_.reset();
        }

        bool valid() const {
            return bind_ != nullptr;
        }

    private:

        const PluginxxHost*              host_  = nullptr;
        const AgentxxClientKeybindInterface* table_ = nullptr;
        AgentxxKeybind*                  bind_  = nullptr;
        std::shared_ptr<std::function<void()>> fn_;
    };

    /// 注册全局快捷键 (**协程形态**; 返回句柄, 失败返回 nullptr)
    /// - keys 格式见 [AgentxxKeybindSpec]: `"ctrl+alt+k"` / `"f9"` 等;
    ///   无修饰键的可打印字符不参与匹配 (注册失败)
    /// - 冲突 (同键位已被占用) 时返回 nullptr, 插件应降级或改用其它键位
    asio::awaitable<std::shared_ptr<KeybindHandle>> registerKeybindAsync(
        std::string           keys,
        std::string           description,
        std::function<void()> fn
    ) {
        if (!host || !iface.keybind || !iface.keybind->register_keybind || !fn) {
            co_return nullptr;
        }
        auto               holder = std::make_shared<std::function<void()>>(std::move(fn));
        AgentxxKeybindSpec spec{};
        spec.struct_size = sizeof(AgentxxKeybindSpec);
        spec.version     = 1;
        spec.keys        = PluginStringView::from(keys.data(), keys.size());
        spec.description = PluginStringView::from(description.data(), description.size());
        spec.on_keybind  = [](void* ud) {
            auto* f = static_cast<std::function<void()>*>(ud);
            if (f && *f) {
                (*f)();
            }
        };
        spec.user_data = holder.get();
        auto* bind     = clientHandleOf<AgentxxKeybind>(co_await detail::clientTableAwaitAsync(
            *this,
            [this, spec](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.keybind->register_keybind(host, &spec, cb, ud, err);
            }
        ));
        if (!bind) {
            co_return nullptr;
        }
        co_return std::make_shared<KeybindHandle>(
            host,
            iface.keybind,
            bind,
            std::move(holder)
        );
    }

    /// 当前已注册的快捷键列表 JSON (**协程形态**; 老主程序返回 "[]")
    asio::awaitable<std::string> keybindListJsonAsync() const {
        if (!host || !iface.keybind || !iface.keybind->list_keybinds) {
            co_return std::string{"[]"};
        }
        auto r = co_await detail::clientTableAwaitAsync(
            *this,
            [this](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return iface.keybind->list_keybinds(host, cb, ud, err);
            }
        );
        co_return (r.ok() && !r.text().empty()) ? std::string{r.text()} : std::string{"[]"};
    }

private:

    std::shared_ptr<std::atomic<bool>> lifeToken_ = std::make_shared<std::atomic<bool>>(true);
    /// 界面能力段解析结果 (能力在客户端生命周期内不变; 见 [uiCapabilities])
    mutable bool                       uiCapsCached_ = false;
    mutable pluginxx::ui::Capabilities uiCapsCache_{};
    /// 客户端状态快照 ([refreshClientStateAsync] 填;[hostSupports] / [uiCapabilities] 读)
    utilxx_base::Json                  clientStateCache_ = utilxx_base::Json::object();
};

/// client 侧 create 阶段异常上报 (两侧统一用插件框架的 `agentxx.log` 表)
inline void logClientCreateFailure(
    const PluginxxHost* host,
    std::string_view    plugin,
    std::string_view    msg
) noexcept {
    if (!host || !host->vtable || !host->vtable->query_interface) {
        return;
    }
    auto  iid = PluginStringView::fromCstr(AGENTXX_INTERFACE_LOG);
    auto* iface
        = static_cast<const PluginxxLogInterface*>(host->vtable->query_interface(host, &iid));
    if (!iface || !iface->log) {
        return;
    }
    std::string text = fmt::format("[{}] create failed: {}", plugin, msg);
    auto        sv   = PluginStringView::from(text.data(), text.size());
    iface->log(host, 4, &sv);
}

/// Client 侧只导出 stop 入口 (与 [AGENTXX_AGENT_PLUGIN_LIFECYCLE_EXPORT] 对称)。
#define AGENTXX_CLIENT_PLUGIN_LIFECYCLE_EXPORT(CtxType, StopFn) \
    PLUGINXX_EXPORT_PLUGIN_LIFECYCLE(agentxx_client_plugin_, CtxType, StopFn)

/// Client 侧插件入口导出 (与 [AGENTXX_AGENT_PLUGIN_EXPORT] 对称)。
///
/// `CreateFn` / `StopFn` 形如 `void(CtxType&, const PluginxxOperatorNotify*, PluginxxString*)`;
/// create 里做 UI 项/命令/订阅注册, stop 里撤销插件自管资源 (线程/定时器/订阅)。
/// 纯 UI 插件 (无 agent 侧入口) 只导出这四个入口即可。
#define AGENTXX_CLIENT_PLUGIN_EXPORT(CtxType, Name, Ver, Desc, CreateFn, StopFn) \
    PLUGINXX_EXPORT_PLUGIN(agentxx_client_plugin_, CtxType, Name, Ver, Desc, CreateFn, StopFn)
} // namespace plugin
} // namespace agentxx
