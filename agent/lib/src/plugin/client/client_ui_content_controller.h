/// 客户端声明式界面内容控制器 (实现细节; 不安装为公共头)
///
/// `ClientPluginManager` 把声明式界面的状态与实现放在这里:
/// - 声明项 / 内容 / 插件自建插槽的登记表 (`uiContent_`) 与固定插槽目录 (`uiSlotCatalog_`);
/// - 内容运行时衔接层 (`uiHost_`: 注册 / 求值 / 激活句柄 / 定时生成请求) 与取值订阅
///   (`uiContentVariables_`);
/// - 挂载计数、激活位置、经 FFI 激活的句柄条目推送、快照构建与版本戳缓存;
/// - 工具行内容绑定 (`toolContentBindings_`) 与主程序内置工具行 (`builtinToolRows_`)。
///
/// 外部入口仍是 `ClientPluginManager` 的同名方法 (转发到本控制器); 管理器自己保留
/// 界面注册表快照 (`uiRegistry_`)、广播需求集合 (`watchDesired_` 等) 与各业务服务。
#pragma once

#include "agentxx/plugin/client/client_plugin_manager.h"

#include "asio/steady_timer.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace agentxx {
namespace plugin {

class ClientUiContentController {
public:

    explicit ClientUiContentController(ClientPluginManager& mgr);

    // ==================== 声明式界面入口 (管理器同名方法转发到这里) ====================

    int32_t registerUiEntry(ClientPluginInstance* inst, const PluginxxUiEntrySpec* spec);
    int32_t unregisterUiEntry(ClientPluginInstance* inst, std::string_view itemId);
    std::string listUiEntries(ClientPluginInstance* inst) const;
    int32_t registerUiContent(ClientPluginInstance* inst, const PluginxxUiContentSpec* spec);
    int32_t unregisterUiContent(ClientPluginInstance* inst, std::string_view id);
    int32_t
        pushUiContent(ClientPluginInstance* inst, std::string_view id, std::string_view contentJson);
    std::string listUiContents(ClientPluginInstance* inst) const;
    int32_t
        updateUiSlot(ClientPluginInstance* inst, std::string_view slotRaw, std::string_view idsJson);
    int32_t defineUiSlot(ClientPluginInstance* inst, const PluginxxUiSlotSpec* spec);
    int32_t undefineUiSlot(ClientPluginInstance* inst, std::string_view slot);
    std::string listUiSlots(ClientPluginInstance* inst) const;
    bool        requestUiContentRefresh(std::string_view fullId);
    void        attachUiSlot(std::string_view slot);
    void        detachUiSlot(std::string_view slot);
    void        activateUiSlot(
        std::string                            slot,
        std::vector<std::string>               ids,
        utilxx_base::Json                      args,
        utilxx_base::Json                      values,
        std::uint64_t                          parent,
        std::function<void(utilxx_base::Json)> done
    );
    void deactivateUiSlot(
        std::uint64_t                          handle,
        std::function<void(utilxx_base::Json)> done
    );
    void updateUiSlotScope(
        std::uint64_t                          handle,
        bool                                   hasArgs,
        utilxx_base::Json                      args,
        bool                                   hasValues,
        utilxx_base::Json                      values,
        std::function<void(utilxx_base::Json)> done
    );
    void setUiSlotSelected(
        std::string                            slot,
        std::string                            itemId,
        std::function<void(utilxx_base::Json)> done
    );
    void setUiSlotRoute(
        std::string                            slot,
        std::string                            route,
        std::function<void(utilxx_base::Json)> done
    );
    void listUiSlotRegistrations(
        std::string                            slot,
        std::function<void(utilxx_base::Json)> done
    );
    int registerBuiltinToolContent(
        std::string_view     toolName,
        std::string_view     displayName,
        ClientToolRowContent content
    );

    // ==================== 管理器 / 服务用到的入口 ====================

    /// 声明式界面快照 (任意线程; 短锁拷贝 shared_ptr)
    std::shared_ptr<const ClientUiSnapshot> uiContentSnapshot() const;

    /// 重建声明式界面快照 (io 线程; 注册表改动后调一次)
    void publishUiContentSnapshot();

    /// 停用 / 卸载: 声明项、内容、自建插槽一起撤销 (io 线程)
    void detachUiContent(std::string_view instanceName);

    /// 一条广播有新值: 交给内容运行时通知值变化 (io 线程)
    ///
    /// 运行时记着自己哪些内容引用到这个值; 被通知到的挂载点标脏并按需重算快照。
    void notifyBroadcastChanged(std::string_view id);

    /// 把内容侧读到的广播名字并进远端需求 (内容声明 / 结果引用 / 运行时订阅)
    void appendWatchTopics(std::vector<std::string>& topics) const;

private:

    friend class ClientPluginManager;

    /// 重建快照的三部分：声明项 / 内容 / 插件声明的插槽（由 [publishUiContentSnapshot] 依次调）
    ///
    /// 每部分只重建版本戳变了的条目，没变的复用上次发布的对象。
    void buildUiSnapshotEntries(ClientUiSnapshot& snapshot);
    void buildUiSnapshotContents(ClientUiSnapshot& snapshot);
    void buildUiSnapshotSlots(ClientUiSnapshot& snapshot);

    /// 重新算一份内容的依赖集（结果或声明变了时调；io 线程）
    void refreshContentTopics(pluginxx::host::UiContent& content);

    /// 丢掉一份内容的依赖集（内容撤销时调; 同时退回远端需求）
    void forgetContentTopics(std::string_view fullId);

    /// 生成上下文：声明的广播当前值 + `local`（名字键由 kit 换回来）
    std::string clientUiContextJson(const pluginxx::host::UiContent& content);

    /// 让某个内容按当前值生成一次 (io 线程; 投递到插件执行线程, 界面不等)
    ///
    /// 走内容运行时的显式刷新（`requestUpdate`）: 串行、只保留最新一份待发、
    /// `min_interval_ms` 都在运行时里生效；没有生成函数的内容（只推不算）不重生成。
    /// - `explicitRequest` 为假 = 自动路径（注册 / 输入变化）: 还没挂上的面板不请求
    ///   （挂上时激活会按当前值请求一遍）
    void requestUiContent(std::string_view fullId, bool explicitRequest = false);

    /// 一次生成结束 (io 线程): 写注册表 + 推快照 + 通知适配器
    ///
    /// `complete` 是共享库 `ContentHost` 给的收尾回调（写结果、交给运行时、定定时器）。
    void finishUiGeneration(
        std::string                           fullId,
        std::string                           json,
        std::string                           error,
        pluginxx::ui::ContentHost::CompleteFn complete
    );

    /// 把一次生成投递给插件执行线程（结果经 [finishUiGeneration] 回到 io 线程）
    ///
    /// 返回 false = 没投递（内容没了 / 插件已停用），调用方要自己结束这次请求。
    bool dispatchUiGeneration(
        std::string_view                      fullId,
        pluginxx::ui::ContentHost::CompleteFn complete
    );

    /// 内容主程序衔接层（懒创建；io 线程）
    ///
    /// 共享库的 `ContentHost`：注册表写入 → 内容运行时、求值结果缓存与版本、
    /// 激活句柄与作用域、按需定时。
    pluginxx::ui::ContentHost& uiHost();

    /// 一份内容渲染时用的作用域（io 线程）
    ///
    /// `handle` 为 0 表示不带句柄的读取（快照 / 内容查询）：用这个位置最后激活的那份
    /// 作用域，没有激活时只用内容自己的那一段。
    std::optional<pluginxx::ui::UiScope> renderScopeOfContent(
        const pluginxx::host::UiContent&  content,
        pluginxx::ui::ContentHost::Handle handle
    );

    /// 内容自带信息与常量数据的基础作用域（按内容缓存；这些没变就复用同一份）
    const pluginxx::ui::UiScope& contentBaseScope(const pluginxx::host::UiContent& content);

    /// 让运行时激活一个位置（第一次注册内容时激活一次；面板要挂上之后才激活）
    void ensureUiRuntimeSlot(std::string_view slot);

    /// 挂上 / 撤下一个位置（io 线程；引用计数, 第一次挂上 / 最后一次撤下时真正
    /// 激活 / 取消激活）
    void attachUiSlotOnIo(std::string_view slot);
    void detachUiSlotOnIo(std::string_view slot);

    /// 插槽激活面在 io 线程的执行体 (入口见上面同名公开方法)
    void activateUiSlotOnIo(
        std::string                            slot,
        std::vector<std::string>               ids,
        utilxx_base::Json                      args,
        utilxx_base::Json                      values,
        std::uint64_t                          parent,
        std::function<void(utilxx_base::Json)> done
    );
    void deactivateUiSlotOnIo(
        std::uint64_t                          handle,
        std::function<void(utilxx_base::Json)> done
    );
    void updateUiSlotScopeOnIo(
        std::uint64_t                          handle,
        bool                                   hasArgs,
        utilxx_base::Json                      args,
        bool                                   hasValues,
        utilxx_base::Json                      values,
        std::function<void(utilxx_base::Json)> done
    );
    void setUiSlotSelectedOnIo(
        std::string                            slot,
        std::string                            itemId,
        std::function<void(utilxx_base::Json)> done
    );
    void setUiSlotRouteOnIo(
        std::string                            slot,
        std::string                            route,
        std::function<void(utilxx_base::Json)> done
    );
    void listUiSlotRegistrationsOnIo(
        std::string                            slot,
        std::function<void(utilxx_base::Json)> done
    );

    /// 一条内容的条目对象 (激活结果与增量事件共用的形状; 按这个挂载点句柄求值; io 线程)
    utilxx_base::Json uiSlotItemJson(
        const pluginxx::ui::ContentEntry& entry,
        pluginxx::ui::ContentHost::Handle handle
    );

    /// 一个插槽有条目变化: 合并到下一次事件循环再算增量 (io 线程)
    void markUiSlotStreamDirty(std::string_view slot);

    /// 把攒下的插槽变化算成增量交给适配器 (io 线程)
    void flushUiSlotStreams();

    /// 按运行时给出的“还差多久”排一次 pump 定时器
    void scheduleUiPump();

    /// 按共享库 `ContentHost` 给的毫秒数排一次 pump 定时器
    void armUiPumpTimer(std::int64_t dueMs);

    /// 内容注册 / 变更后同步工具行渲染器 (io 线程; 非 `agentxx.client.tool` 插槽直接返回)
    void syncToolContentRenderer(ClientPluginInstance* inst, std::string_view fullId);

    /// 内容撤销时摘下工具行渲染器 (保留适配数据; io 线程)
    void removeToolContentRenderer(std::string_view fullId);

    ClientPluginManager* mgr_;

    /// 声明式界面注册表 (client io 线程写; 共享库提供存储 / 快照 / 版本号 / 移除)
    pluginxx::host::UiRegistry    uiContent_;
    pluginxx::host::UiSlotCatalog uiSlotCatalog_;

    /// 内容运行时的取值与订阅（共享库实现：广播表当前值 + 作用域，记下订阅的 id）
    ///
    /// 全局值走广播登记表 (`plugin.*` / `agentxx.client.*`), `scope:` 走运行时给的作用域。
    /// 订阅只用来把需求并进远端广播名单: 本端值变化由 `onBroadcastChanged` 直接叫醒。
    std::unique_ptr<pluginxx::ui::BroadcastContentVariables> uiContentVariables_;

    /// 内容主程序衔接层 (共享库): 注册 / 注销 / 推送 / 生成结束 → 运行时,
    /// 求值结果（文档、文本、文档版本、动画标记）与激活句柄。
    ///
    /// 常驻位置（状态栏 / Info 段落 / 插件自建）在第一次注册可生成内容时激活,
    /// 之后一直保持激活；面板按挂载驱动（`attachUiSlot` / `detachUiSlot`）；
    /// 工具行内容不走这里。
    std::unique_ptr<pluginxx::ui::ContentHost> uiHost_;

    /// 已激活的位置 (全名 → 句柄)
    std::map<std::string, pluginxx::ui::ContentHost::Handle, std::less<>> uiRuntimeSlots_;

    /// 已激活位置挂的运行时监听 (全名 → 监听 id; 取消激活时摘掉)
    std::map<std::string, std::uint64_t, std::less<>> uiSlotListeners_;

    /// 正在把值变化交给运行时的那段时间里，收到运行时通知的位置 (全名)
    ///
    /// 只在 `uiValueNotifying_` 为真时记下: 其他路径（注册 / 结果 / 卸载…）的
    /// 位置通知由各自的显式发布与适配器通知处理。
    std::set<std::string, std::less<>> uiPendingSlots_;

    /// 正在调 `notifyVariableChanged`（插槽监听的通知算不算“要重画”）
    bool uiValueNotifying_ = false;

    /// 已挂载的位置 (全名 → 挂载点数; io 线程)
    ///
    /// 只有面板用得上（打开才生成）: 注册 / 值变化这些自动路径看它在不在里面；
    /// 常驻位置不进这张表也不受影响。
    std::map<std::string, int, std::less<>> uiSlotAttachCounts_;

    /// 一个经 FFI 激活的挂载点的条目推送状态 (io 线程; 一次激活一条, 句柄号作键)
    ///
    /// 同一插槽可以有多个挂载点、作用域各不相同：每份挂载点的条目文档按它自己的句柄
    /// 求值，版本号也是这个句柄自己的（激活快照为 1，之后每推一次增量 +1）。
    /// 句柄取消激活就把这一条删掉（句柄号不复用）。
    struct UiHandleStream {
        std::string   slot;        ///< 插槽全名
        std::uint64_t version = 0; ///< 这个句柄的条目版本 (激活快照与每次增量 +1)
        /// 内容全名 → 上次推出的条目 JSON 文本 (比对哪些变了 / 哪些删了)
        std::map<std::string, std::string, std::less<>> items;
    };
    std::map<std::uint64_t, UiHandleStream> uiHandleStreams_;
    /// 插槽全名 → 经 FFI 激活、还在推增量的句柄
    std::map<std::string, std::vector<std::uint64_t>, std::less<>> uiSlotHandles_;
    /// 插槽全名 → 运行时监听 id (第一份经 FFI 的激活挂上, 最后一份撤下时摘掉)
    std::map<std::string, std::uint64_t, std::less<>> uiHandleStreamListeners_;
    /// FFI 句柄 → 插槽全名 (取消激活时找得到这个插槽; 无效句柄也记)
    std::map<std::uint64_t, std::string> uiSlotHandleSlots_;
    /// 有条目变化、还没算增量的插槽
    std::set<std::string, std::less<>> uiDirtySlotStreams_;
    /// 已经投了一次 flush 到 io 线程
    bool uiSlotFlushPosted_ = false;

    /// 到点把运行时的待发请求发出去的定时器
    std::shared_ptr<asio::steady_timer> uiPumpTimer_;

    /// 界面线程读的快照 (io 线程重建, 短锁拷贝 shared_ptr)
    mutable std::mutex                      uiContentMutex_;
    std::shared_ptr<const ClientUiSnapshot> uiContentSnapshot_;

    /// 内容视图的版本戳：结果版本、文档版本与失败状态
    ///
    /// 覆盖注册会改内容的信息但不改 `rev` / `seq`，`registerUiContent` 在那里直接把
    /// 缓存作废；其余变化（生成结果、推送结果、文档求值、失败记录）都落在这几个版本号上。
    struct ContentViewStamp {
        std::int32_t  rev             = 0; ///< UiContent::rev
        std::uint64_t documentVersion = 0; ///< RenderedContent::documentVersion
        bool          hasError        = false;
        std::string   error;

        bool operator==(const ContentViewStamp&) const = default;
    };

    /// 快照里一份内容上次发布的条目（版本戳没变就复用同一个对象，不重建也不拷字符串）
    ///
    /// 文档对象与文档版本由 `ContentHost::rendered` 记忆化，这里不再另存一份。
    struct CachedContentView {
        ContentViewStamp                            stamp;
        std::shared_ptr<const ClientUiContentView> view;
    };
    std::map<std::string, CachedContentView, std::less<>> uiContentViewCache_;

    /// 一份内容基础作用域的缓存（注册信息与常量数据没变就复用，不重解析 data）
    ///
    /// 注册信息变了由 `registerUiContent` / `registerBuiltinToolContent` 作废这一项；
    /// 这里只再看 `lastData`。
    struct ContentScopeCache {
        std::string           lastData;
        pluginxx::ui::UiScope scope;
    };
    std::map<std::string, ContentScopeCache, std::less<>> uiContentScopes_;

    /// 上一次发布的声明项 / 插槽条目（没变的复用同一个对象）
    ///
    /// 声明项按注册序号与重绘计数（`UiEntry::seq` / `UiEntry::rev`）判断变没变；
    /// 插槽按 `uiSlotStamps_` 里的版本号判断（`defineUiSlot` 新建或改类型时加一）。
    struct CachedEntryView {
        std::uint64_t                            seq = 0;
        std::int32_t                             rev = 0;
        std::shared_ptr<const ClientUiEntryView> view;
    };
    struct CachedSlotView {
        std::uint64_t                           stamp = 0;
        std::shared_ptr<const ClientUiSlotView> view;
    };
    std::map<std::string, CachedEntryView, std::less<>> uiContentEntryCache_;
    std::map<std::string, CachedSlotView, std::less<>>  uiContentSlotCache_;
    /// 插槽的版本号（全名 → 版本；`defineUiSlot` 新建或改类型时取新号）
    std::map<std::string, std::uint64_t, std::less<>> uiSlotStamps_;
    std::uint64_t uiSlotStampSeq_ = 0;

    /// 一份内容的依赖集（只填远端需求：`all`；`live` / `input` 由内容运行时自己管）
    using ContentTopics = UiBindTopics;

    /// 每份内容要向内端要的广播（全名 → 集合；与 `uiContent_.contents()` 同步增删）
    std::map<std::string, ContentTopics, std::less<>> contentTopics_;

    /// 工具行内容的适配数据 (全 id → 绑定)
    ///
    /// 内容撤销 / 插件卸载时移除并置 `active=false`；已经投递的生成任务自己持有
    /// `shared_ptr`（并以此判活），最后一份引用释放后对象回收；同一全名再注册时重建。
    std::map<std::string, std::shared_ptr<ClientToolContentBinding>, std::less<>>
        toolContentBindings_;

    /// 主程序内置工具行的同步内容 (全 id → 内容; 进程生命周期, 不随插件卸载变化)
    std::map<std::string, ClientToolRowContent, std::less<>> builtinToolRows_;
};

} // namespace plugin
} // namespace agentxx
