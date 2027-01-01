#pragma once

/// 客户端插件与声明式界面的 FFI 侧门面
///
/// 职责划分:
/// - ClientPluginManager (agent/lib/src/plugin) 是"界面无关语义层": 加载客户端插件、
///   维护声明项/内容/命令/快捷键/动作绑定、按变量调生成函数;
/// - 本文件把它的能力翻成 FFI 面要的两样内容 —— 事件 (AGENTXX_FFI_EVENT_CLIENT_PLUGIN)
///   与 JSON 出参 (ffi_api.h 末尾那组 agentxx_ffi_client_ui_*);
/// - 界面实现 (Flutter 侧) 只读快照 + 收事件, 永远不进入插件代码, 也不等待生成。
///
/// 线程:
/// - 管理器与适配器绑定在 client io 线程 (与 TUI/CLI 同一模型), 插件回调都在那条线上;
/// - 适配器的信号直接在该线程上发 FFI 事件 (emitOwnedEvent 不跨线程);
/// - 门面的查询 / 动作入口可在任意线程调 (管理器内部自己投递), 因此 Dart 侧
///   (FFI 调用线程) 不需要额外的线程切换。
#include "agentxx/agent/config.h"
#include "agentxx/ffi_api.h"
#include "agentxx/plugin/client/client_plugin_manager.h"

#include "asio/any_io_executor.hpp"
#include "asio/awaitable.hpp"
#include "utilxx_base/json.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx {
namespace plugin {
class ClientPluginManager;
} // namespace plugin

namespace ffi {

class FfiClientAgentIO;

/// 客户端插件界面的启动参数 (全部来自 config_json; 加载后不可变)
struct FfiClientPluginOptions {
    /// 是否启用客户端插件加载 (config_json 的 `clientPlugins`; 缺省 false)
    bool enabled = false;
    /// 客户端界面能力段原文 (config_json 的 `clientUi.capabilities`; 空 = 不发布)
    std::string capabilitiesJson;
    /// 界面形态 (config_json 的 `clientUi.kind`; 只用于诊断回显)
    std::string kind = "gui";
    /// 动画等级 (config_json 的 `clientUi.animationLevel`): normal / low / disabled
    std::string animationLevel = "normal";
    /// 插件数据目录的根 (`{dataDir}/plugins/data/{插件 id}/`)
    std::string dataDir;
    /// 初始会话 id
    std::string sessionId;
    /// 语言代码 (插件提示词与侧边栏文案)
    std::string language = "en";
    /// 全部插件配置 (管理器按 sides 过滤出客户端侧要加载的那些)
    std::vector<agentxx::agent::PluginConfig> plugins;
    /// 管理器工作池线程数 (0 = 管理器默认)
    size_t workerThreads = 0;
};

/// 客户端插件界面门面 (生命周期跟着 FfiAgentRuntime)
///
/// 创建时只构造管理器; 真正的插件加载在 start() 里投到 client io 线程 (协程),
/// 因此 start() 可以在启动阶段与其它初始化并行, 不必等插件加载完才能发 EVENT_READY。
class FfiClientPluginService : public std::enable_shared_from_this<FfiClientPluginService> {
public:

    /// 创建门面 (只在 client io 线程之外调用一次; 运行体的 start 里)
    /// - [ex] client io 执行器 (管理器与插件回调都挂在这条线上)
    /// - [io] client 端点 (事件经它发出; 弱引用, 端点先于本对象释放时事件被丢弃)
    static std::shared_ptr<FfiClientPluginService> create(
        asio::any_io_executor     ex,
        std::weak_ptr<FfiClientAgentIO> io,
        FfiClientPluginOptions    options
    );

    ~FfiClientPluginService();

    FfiClientPluginService(const FfiClientPluginService&)            = delete;
    FfiClientPluginService& operator=(const FfiClientPluginService&) = delete;

    /// 客户端插件服务的状态 ("没启用"与"启用了但没起来"分得开)
    enum class State {
        Disabled,   ///< 配置里没启用 (`clientPlugins` 为 false)
        Loading,    ///< 已建好管理器, 加载还没结束
        LoadFailed, ///< 管理器创建失败或加载过程抛异常
        Loaded,     ///< 加载完成
    };

    /// 状态名字 (`disabled` / `loading` / `load_failed` / `loaded`)
    static const char* stateName(State state) noexcept;

    /// 当前状态 (任意线程)
    State state() const;

    /// 加载失败的原因 (空串 = 没有失败; 任意线程)
    std::string loadError() const;

    /// 在 client io 线程加载客户端插件 (投递协程, 受理即返回)
    void start();

    /// 收尾: 让卸载在 client io 线程上跑起来, 把结果 future 交回调用方
    /// - 须在停 client io 之前调用; 管理器在这里就交出去 (之后的入口不再接新活)
    /// - 返回的 future 未就绪 = 卸载超时; 无效 = 没有要卸的管理器
    /// - future 就绪且为 false = 有实例没能在时限内关掉 (保留为 CloseFailed)
    std::future<bool> stop();

    /// 会话切换 (投递到 client io 线程)
    void setSessionId(std::string sessionId);

    /// 语言变化 (投递到 client io 线程)
    void setLanguage(std::string language);

    // ---- 给 9 个导出函数用的入口 (任意线程) ----

    /// 全量注册表快照 JSON (见 ffi_api.h 的 agentxx_ffi_client_ui_snapshot)
    std::string snapshotJson() const;

    /// 一份内容的最新结果 JSON (见 agentxx_ffi_client_ui_content)
    std::string contentJson(std::string_view id) const;

    /// 催一次生成; 内容不存在返回 false
    bool requestContent(std::string_view id);

    /// 派发类操作 (动作 / 命令 / 快捷键) 的结果
    /// - 投递到插件执行线程后立即返回: 插件是否处理完、处理成败由插件侧的事件体现
    struct DispatchResult {
        /// 已交给插件执行线程 (false = 没命中任何插件)
        bool        accepted = false;
        /// 命中的插件名 (没命中时为空)
        std::string plugin;
        /// 已交给插件但还没执行完 (accepted 为 true 时恒为 true)
        bool        pending = false;
        /// 没受理的原因: `route_or_none` / `disabled` / `no_plugin` / `unknown_command`
        /// / `unknown_keybind`; 空串 = 已受理
        std::string reason;
    };

    /// 派发一次动作 (按钮 / 控件 / 提交行)
    /// - 返回 0 表示入参已受理 (是否命中插件看 [DispatchResult::accepted]);
    ///   `AGENTXX_FFI_ERROR_JSON`: args_json / value_json 不是合法 JSON;
    ///   `AGENTXX_FFI_ERROR_INVALID`: args_json 不是 JSON 对象
    int32_t dispatchAction(const AgentxxClientUiAction& action, DispatchResult& result);

    /// `/` 命令 (命中命令表才执行); 入参错误码含义同 [dispatchAction]
    int32_t
        invokeCommand(std::string_view name, std::string_view argsJson, DispatchResult& result);

    /// 快捷键 (命中注册表才派发)
    void dispatchKeybind(std::string_view keys, DispatchResult& result);

    /// 工具行内容 JSON (见 agentxx_ffi_client_ui_tool_row)
    std::string toolRowJson(const AgentxxClientUiToolRowRequest& request);

    /// 上报区域尺寸与可见性
    void reportRegion(std::string_view id, int width, int height, bool visible);

    /// 上报嵌入方程序连接状态
    void reportClientState(std::string_view connState, std::string_view progress);

    // ---- 插槽激活组 (任意线程; 结果经 [done] 回调, 回调在 client io 线程) ----

    /// 激活一个插槽 (入参已校验; 回调结果: `{handle,slot,valid,slotVersion,items[]}`)
    void activateUiSlot(
        std::string                            slot,
        std::vector<std::string>               ids,
        utilxx_base::Json                      args,
        utilxx_base::Json                      values,
        int64_t                                parent,
        std::function<void(utilxx_base::Json)> done
    );

    /// 取消一次激活 (回调结果: `{slot}`)
    void deactivateUiSlot(int64_t handle, std::function<void(utilxx_base::Json)> done);

    /// 改一次激活的作用域两段 (回调结果: `{valid}`)
    void updateUiSlotScope(
        int64_t                                handle,
        bool                                   hasArgs,
        utilxx_base::Json                      args,
        bool                                   hasValues,
        utilxx_base::Json                      values,
        std::function<void(utilxx_base::Json)> done
    );

    /// 设置可选样式插槽当前选中的内容 (回调结果: `{slot,selected}`)
    void setUiSlotSelected(
        std::string                            slot,
        std::string                            itemId,
        std::function<void(utilxx_base::Json)> done
    );

    /// 设置页面背景插槽当前所在的路由 (回调结果: `{slot,route}`)
    void setUiSlotRoute(
        std::string                            slot,
        std::string                            route,
        std::function<void(utilxx_base::Json)> done
    );

    /// 一个插槽上的注册候选 (回调结果: `{slot,items[]}`)
    void listUiSlotRegistrations(
        std::string                            slot,
        std::function<void(utilxx_base::Json)> done
    );

    /// 启动参数 (诊断用)
    const FfiClientPluginOptions& options() const {
        return options_;
    }

    /// 管理器 (未启用时为空; 任意线程读取, 内部加锁)
    std::shared_ptr<plugin::ClientPluginManager> manager() const;

private:

    FfiClientPluginService(
        asio::any_io_executor           ex,
        std::weak_ptr<FfiClientAgentIO> io,
        FfiClientPluginOptions          options
    );

    /// 加载协程 (client io 线程): 注入适配器 / 会话 / 数据目录 → 注册内置工具行 → 加载插件
    asio::awaitable<void> loadAsync();

    /// 替换管理器 (与 [manager] 使用同一把锁)
    void setManager(std::shared_ptr<plugin::ClientPluginManager> mgr);

    /// 改状态与失败原因 (与 [manager] 使用同一把锁)
    void setState(State state, std::string error = {});

    /// 内容全名: 先按全名精确匹配, 否则按短名唯一命中 (找不到 / 有歧义返回空)
    /// - 按调用方手里的那份内容快照查, 不另取一份
    static std::string fullIdOf(std::string_view id, const plugin::ClientUiSnapshot& snapshot);

    /// 自己取一次快照再解析全名 (给没有快照的入口用)
    std::string fullIdOf(std::string_view id) const;

    /// 快照里的五个列表 (声明项 / 内容 / 插槽 / 命令 / 快捷键) 拼成一个对象
    /// - 只依赖传入的两个快照, 与插件清单无关
    utilxx_base::Json buildSnapshotLists(
        const plugin::ClientUiSnapshot* content,
        const plugin::ClientUiRegistry* registry
    ) const;

    /// 发一条客户端插件事件 (仅 client io 线程)
    void emitEvent(std::string_view kind, std::string payloadJson);

    asio::any_io_executor           ex_;
    std::weak_ptr<FfiClientAgentIO> io_;
    FfiClientPluginOptions          options_;

    /// 管理器 (没启用或创建失败时为空)、状态与失败原因; 跨线程读写由 managerMutex_ 保护
    mutable std::mutex                           managerMutex_;
    std::shared_ptr<plugin::ClientPluginManager> manager_;
    State                                        state_ = State::Disabled;
    std::string                                  loadError_;
    /// 加载协程是否已经开始 (只起一次)
    std::atomic<bool>                            started_{false};

    /// 快照缓存: 两个 COW 快照都没换时复用上次拼出的五个列表
    /// - 持有快照的 shared_ptr, 缓存有效期间对象不会被释放, 比较指针就是比较内容版本
    struct SnapshotListsCache {
        std::shared_ptr<const plugin::ClientUiSnapshot> content;
        std::shared_ptr<const plugin::ClientUiRegistry> registry;
        utilxx_base::Json                               lists;
        bool                                            valid = false;
    };
    mutable std::mutex  snapshotCacheMutex_;
    mutable SnapshotListsCache snapshotCache_;
};

} // namespace ffi
} // namespace agentxx
