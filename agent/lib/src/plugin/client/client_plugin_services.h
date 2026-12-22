/// 客户端插件管理器按职责拆出的服务 (实现细节; 不安装为公共头)
///
/// `ClientPluginManager` 自己保留加载/生命周期、界面注册表快照、会话上下文与事件
/// 分发; 下列业务各由一份服务持有状态与实现, 管理器只做对外方法转发:
/// - [ClientNetService]: 插件网络能力 (`agentxx.net`), 属主 = 插件实例名;
/// - [ClientCommandService]: 命令注册、执行与动作分发;
/// - [ClientTimerService]: 定时器、展示区域可见性与尺寸、动画等级门控;
/// - [ClientKeybindService]: 全局快捷键注册、注销与按键派发;
/// - [ClientOverlayService]: 通用 overlay 的登记与按广播值重算;
/// - [ClientToolRenderService]: 工具语义渲染缓存、工具装饰与工具行内容生成;
/// - [ClientUiContentController]: 声明式界面的声明项、内容、插槽、快照与运行时
///   (声明见 `client_ui_content_controller.h`, 实现见 `client_plugin_ui_content.cpp`).
#pragma once

#include "agentxx/plugin/client/client_plugin_manager.h"

#include "asio/any_io_executor.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace plugin {

class PluginNetService;

/// 客户端插件网络服务
///
/// - 与 agent 侧同一个 `PluginNetService` (`utilxx::NetHub`), 属主 = client 插件实例名;
/// - 网络事件发到 `plugin.<插件 id>.net` 频道 (主程序以插件身份代发);
/// - 插件禁用/卸载时 [shutdownPlugin] 收掉它的服务、连接与未完成请求。
class ClientNetService {
public:

    explicit ClientNetService(ClientPluginManager& mgr) :
        mgr_(&mgr) {}

    /// 网络服务 (懒创建; 首个网络调用时起网络线程)
    std::shared_ptr<PluginNetService> service();

    /// 发一条网络事件到插件频道 (`plugin.<属主>.net`)
    void publishEvent(std::string_view owner, std::string_view payloadJson);

    /// 同步网络操作 (返回插件面结果码通用段)
    int32_t call(
        std::string_view owner,
        std::string_view op,
        std::string_view argsJson,
        std::string*     outJson
    );

    /// 异步网络操作 (受理成功写 requestId)
    int32_t callAsync(
        std::string_view                    owner,
        std::string_view                    op,
        std::string_view                    argsJson,
        PluginxxOperatorCallback            cb,
        void*                               ud,
        std::string*                        outJson,
        int64_t*                            outRequestId,
        std::weak_ptr<ClientPluginInstance> guard = {}
    );

    /// 取消一条进行中的网络请求
    int32_t cancel(std::string_view owner, int64_t requestId, std::string* outJson);

    /// 收掉某个插件的全部网络资源 (禁用/卸载时调)
    void shutdownPlugin(std::string_view owner);

    /// 停掉网络服务 (管理器关闭时)
    void shutdownAll();

private:

    ClientPluginManager*              mgr_;
    std::mutex                        mutex_;
    std::shared_ptr<PluginNetService> service_;
};

/// 客户端命令服务: 注册、注销、查找与执行
///
/// 命令表存在管理器的界面注册表快照 (`ClientUiRegistry::commands`) 里, 供界面线程
/// 读 "命令是否存在"; 实例的注册记录存在 `ClientPluginInstance::commandRegs`.
class ClientCommandService {
public:

    explicit ClientCommandService(ClientPluginManager& mgr) :
        mgr_(&mgr) {}

    int32_t registerCommand(
        ClientPluginInstance*        inst,
        std::string_view             name,
        std::string_view             description,
        AgentxxClientCommandExecuteFn exec,
        void*                        ud
    );

    int32_t unregisterCommand(ClientPluginInstance* inst, std::string_view name);

    bool hasCommand(std::string_view name) const;

    /// 投递命令调用到 client io 线程执行 (任意线程)
    void postCommandInvocation(std::string name, std::string argsJson);

    /// 同步执行命令 (仅 io 线程)
    void invokeCommand(const std::string& name, const std::string& argsJson);

private:

    /// 命令 execute 交回的动作 JSON → UI 适配器 (io 线程)
    void dispatchCommandAction(const std::string& actionJson);

    ClientPluginManager* mgr_;
};

/// 客户端定时器与区域状态服务
///
/// - 定时器挂在 client io 执行器上, 到点后回调派发到插件执行线程;
/// - 关联区域的可见性 (`pause_when_hidden` 门控) 与展示尺寸快照也在这里维护
///   (界面线程上报, 任意线程查询);
/// - 动画等级门控 (关闭时拒绝新定时器)。句柄编号仍由管理器统一分配
///   (与快捷键共用同一份单调递增序号)。
class ClientTimerService {
public:

    explicit ClientTimerService(ClientPluginManager& mgr) :
        mgr_(&mgr) {}

    AgentxxTimer* setTimer(ClientPluginInstance* inst, const AgentxxTimerSpec* spec);
    void          cancelTimer(ClientPluginInstance* inst, AgentxxTimer* timer);

    /// 禁用 / 卸载: 取消该实例的全部定时器 (实例表清空)
    void detachInstance(ClientPluginInstance& inst);

    /// 关联区域当前是否可见 (io 线程; 未知区域返回 false)
    bool isRegionVisible(std::string_view ownerId) const;

    /// 上报展示区域可见性 (UI 线程; 值未变化时不做任何事)
    void reportRegionVisible(const std::string& id, bool visible);

    /// 区域可见性快照 (任意线程; 按 id 升序)
    std::map<std::string, bool, std::less<>> regionVisibility() const;

    /// 动画等级门控 (默认允许定时器)
    void setAnimationEnabled(bool enabled) {
        animationEnabled_.store(enabled, std::memory_order_relaxed);
    }

    bool animationEnabled() const {
        return animationEnabled_.load(std::memory_order_relaxed);
    }

    /// 上报某归属的可用尺寸 (UI 线程; 值未变化时不做任何事)
    void reportRegionSize(const std::string& id, int width, int height);

    /// 区域尺寸快照 (任意线程; 按 id 升序)
    std::vector<ClientRegionSize> regionSizes() const;

    /// 区域广播载荷文本 (`{regions:[{id,w,h,visible}]}`)
    std::string regionBroadcastJson() const;

    /// 把区域尺寸与可见性当前状态发布成 `agentxx.client.regions` (投回 io 线程)
    void publishRegionBroadcast();

private:

    /// 等待一次到期 → 触发 → 周期定时器续期
    void armTimer(const std::shared_ptr<ClientTimerImpl>& timer);

    /// 触发一次定时器 (仅 io 线程)
    void fireTimerTick(const std::shared_ptr<ClientTimerImpl>& timer);

    ClientPluginManager*   mgr_;
    std::atomic<bool>      animationEnabled_{true};
    mutable std::mutex     regionMutex_;
    std::map<std::string, ClientRegionSize, std::less<>> regionSizes_;
    std::map<std::string, bool, std::less<>>              regionVisibility_;
};

/// 客户端全局快捷键服务
///
/// 快捷键表存在界面注册表快照 (`ClientUiRegistry::keybinds` / `keybindConflicts`)
/// 与实例的 `keybindRegs` / `keybindHandles` 里; 本服务负责注册规则、冲突记录与
/// 按键事件的查表派发。句柄编号由管理器统一分配 (与定时器共用同一份序号)。
class ClientKeybindService {
public:

    explicit ClientKeybindService(ClientPluginManager& mgr) :
        mgr_(&mgr) {}

    AgentxxKeybind* registerKeybind(ClientPluginInstance* inst, const AgentxxKeybindSpec* spec);
    void            unregisterKeybind(ClientPluginInstance* inst, AgentxxKeybind* bind);
    bool            hasKeybind(std::string_view keys) const;

    /// 当前快捷键列表 (任意线程; 按键位升序)
    std::vector<ClientKeybind> keybinds() const;

    /// 投递快捷键触发到 client io 线程执行 (任意线程; 未注册/插件禁用时忽略)
    void postKeybindInvocation(std::string keys);

private:

    ClientPluginManager* mgr_;
};

/// 客户端通用 overlay 服务
///
/// 登记表只留重算需要的输入 (`UiOverlaySurface`); 界面由 UI 适配器持有。
/// CUSTOM 类型的 payload 是界面文档: 打开时按当前广播值求值一次, 之后广播变化
/// 就地重算, 结果真的变了才递增版本并通知适配器, 不重开弹窗。
class ClientOverlayService {
public:

    explicit ClientOverlayService(ClientPluginManager& mgr) :
        mgr_(&mgr) {}

    int32_t openOverlay(ClientPluginInstance* inst, const AgentxxOverlaySpec* spec);
    void    closeOverlay(ClientPluginInstance* inst);

    /// 界面回报弹窗已关闭 (Esc / 被替换); 按插件名比对后清掉登记
    void notifyOverlayDismissed(std::string_view plugin);

    /// 重算当前 overlay, 结果与上次不同才通知界面 (io 线程)
    void refreshOverlay();

    /// 禁用 / 卸载: 清掉该实例的 overlay 登记; 返回是否清掉了一份 (调用方重算广播需求)
    bool detachInstance(std::string_view name);

    /// 当前 overlay 里有没有正在跑的加载动画 (任意线程)
    bool hasAnimation() const {
        return animation_.load(std::memory_order_relaxed);
    }

    /// 当前 overlay 是否引用了这个广播 (看 `live` 名字)
    bool hasLiveTopic(std::string_view id) const;

    /// 把当前 overlay 读到的广播名字并进 [topics] (重算远端需求用)
    void appendTopics(std::vector<std::string>& topics) const;

private:

    ClientPluginManager*            mgr_;
    std::optional<UiOverlaySurface> overlay_;
    std::atomic<bool>               animation_{false};
};

/// 客户端工具语义渲染服务
///
/// - 缓存 `ClientToolRenderCache`: 按 (调用, 折叠/展开) 分键存插件生成的主程序结果;
/// - 工具装饰 (`update_tool_decor`): 登记在界面注册表快照与实例注册记录里, 广播变化
///   时就地按原文重算;
/// - 工具行内容生成 (`perform`): 按注册的 `agentxx.client.tool` 内容投递到插件执行
///   线程 (或当场算主程序内置工具行), 结果写回缓存并通知适配器。
class ClientToolRenderService {
public:

    explicit ClientToolRenderService(ClientPluginManager& mgr) :
        mgr_(&mgr),
        cache_(std::make_shared<ClientToolRenderCache>()) {}

    std::shared_ptr<ClientToolRenderCache> cache() const {
        return cache_;
    }

    bool toolRenderInFlight(std::string_view key, uint64_t inputHash) const;

    /// UI 线程请求一次工具语义渲染 (命中缓存直接返回; 未命中投递到 io 线程)
    std::shared_ptr<const ClientToolRenderEntry> request(const ClientToolRenderRequest& req);

    /// 更新 / 删除工具消息装饰 (io 线程; 返回结果码)
    int32_t updateToolDecor(
        ClientPluginInstance* inst,
        std::string_view      toolCallId,
        std::string_view      decorJson
    );

    /// 禁用 / 卸载: 丢掉该插件产出的渲染缓存条目
    void detachInstance(std::string_view plugin);

    /// 工具行: 命中 `live` 的缓存条目失效 (io 线程)
    void refreshToolRows(std::string_view id);

    /// 工具装饰: 命中 `live` 的就地重算, 结果变了才换版本号并通知界面 (io 线程)
    void refreshToolDecor(std::string_view id);

private:

    /// 在 client io 线程执行一次工具语义渲染 (见 [request])
    void perform(ClientToolRenderRequest req, std::string key, uint64_t inputHash);

    ClientPluginManager*                   mgr_;
    std::shared_ptr<ClientToolRenderCache> cache_;
    /// 工具装饰版本号序列 (io 线程递增; 每次内容真的变化才加一)
    uint64_t decorVersionSeq_ = 1;
};

} // namespace plugin
} // namespace agentxx
