# 插件系统开发指南

> 关联: [design](index.md) (主程序架构) · [ffi.md](ffi.md) (FFI) · 源码: [agent/plugins/](/agent/plugins/) · C ABI 约定: [plugin_api.h](/agent/lib/include/agentxx/plugin/api/plugin_api.h) / [client_plugin_api.h](/agent/lib/include/agentxx/plugin/api/client_plugin_api.h) / SDK: [plugin_kit.h](/agent/lib/include/agentxx/plugin/api/plugin_kit.h)

---

## 1. 总览

agentxx 是主程序；它使用 cxx_* 库实现的插件框架动态加载插件。插件有两种：
直接加载的**动态库插件**，以及由 **JS 运行时插件** `agentxx_javascript_engine` 加载的
**JS 插件**。本文档里的"主程序"都指 agentxx；cxx_* 库的文档里同一词是通用含义。

Agentxx 插件系统采用 **纯 C ABI + COM 风格接口表查询**：

- **纯 C 边界**：跨边界仅传递纯 C 基本类型、函数指针、不透明句柄与 `PluginxxStringView` (data+size 只读借用，不要求 NUL 结尾)，严禁直接传递 `std::string/vector/function` 或 C++ 异常
- **跨编译器/标准库/语言兼容**：主程序与插件可由不同编译器、不同 STL (libstdc++/libc++/MSVC STL) 或不同语言独立编译，运行时稳定兼容
- **内存所有权**：所有跨边界堆内存统一经 `host->alloc/free` (核心 vtable 内存管理操作) 管理，接收方用后 `host->free`；字符串复制采用头文件内联助手 `pluginxx_strdup(host, ...)`
- **原生协程异步支持**：插件协程一律是 `asio::awaitable`，由 `pluginxx::sleepAsync` / `pluginxx::offloadAsync` / `co_await *Async(...)` 这类表调用返回，在**插件执行线程**上推进，挂起让出、完成经同一条线程回调唤醒，主程序与插件的协程执行可互相交错切换，且运行于同一线程无锁、无私有事件循环；没有配插件执行线程时就是 io 线程，见 §15.3
- **单线程会话**：主程序会话可变状态仅在主 IO 线程串行访问；插件代码只在插件执行线程上跑（见 §15.3），插件注册/状态访问由主程序内部投递回 IO 线程，插件无感

---

## 2. 核心架构与兼容性准则

```
主程序 (libagentxx / agentxx)
  核心 vtable (冻结) ── alloc / free / query_interface (IID → 接口表)
                       │
         ┌─────────────┼─────────────┬──────────────┬─────────────┐
         │ tools       │ session     │ broadcasts   │ scheduler   │  ...20 张 agent + 17 张 client
         │ register/   │ 会话上下文  │ publish/     │ sleep/      │  capabilities/
         │ call_tool   │ 与取消      │ subscribe    │ offload     │  plugins/
         └─────────────┘             └──────────────┘             │  config/model/cancel/...
插件动态库 (任意编译器) ── PLUGINXX_EXPORT 入口 ── PluginBase 上下文堆 ── SDK 注册族
```

- **核心 vtable 冻结**：仅 `alloc/free + query_interface`，永不增删；一切主程序能力按稳定 `IID` 字符串查询独立接口表获取 (`AGENTXX_PLUGIN_QUERY_INTERFACE` 宏)
- **严格 ABI 规约**：
  - 8 字节结构体对齐：头文件统一包含 `#pragma pack(push, 8)` / `#pragma pack(pop)`
  - 定长基础数据类型：禁止无修饰 `int/long/size_t`，跨边界统一采用 `int32_t`、`int64_t`、`uint64_t` 等定长类型
  - 明确调用约定：跨边界导出符号与函数指针一律携带宏 `PLUGINXX_CALL` (Windows 平台定义为 `__stdcall`，x64 Unix 平台为空)
  - 结构体传参与返回值：跨边界禁止值传递聚合结构体，入参一律为指针 (`const Struct*`)；结构体返回值一律改为指针出参 (`Struct* out`) 并返回 `int32_t` 状态码 (0 表示成功)
  - 核心 vtable 精简：移除原 `strdup` 项，改为基于 `alloc` 的头文件内联实现 `pluginxx_strdup`
  - C++ 辅助便捷层：`PluginxxStringView` 与 `PluginxxString` 内置 `operator const T*()` 隐式取址转换与 `empty()` 方法，文件尾部提供值传兼容重载与 `pluginxx_string_free` 重载
- **接口表独立演进**：每张表首字段 `int32_t version` 独立版本号；表内函数指针可能为 `NULL` (主程序未实现该子能力，调用前判空)
- **版本限制**：全局 `PLUGINXX_API_VERSION` 当前 **9**、`AGENTXX_CLIENT_PLUGIN_API_VERSION` 当前 **9**；加载时要求 `>=` 主程序版本否则拒绝；新增能力 = 新增接口表或表内追加成员并递增该表版本，全局版本号不动
- **v8/v9 约定的实施方式，不改库**: `cxx_pluginxx` 的 `abi.h` 里 `PLUGINXX_API_VERSION` / `PLUGINXX_MIN_API_VERSION` 默认**恒为 1**，因为该库被多个主程序共用，默认值不跟随任一主程序的约定；agentxx 在 `agent/CMakeLists.txt` 用选项 `AGENTXX_PLUGIN_API_VERSION`（当前 9）向全局 `CMAKE_C_FLAGS/CMAKE_CXX_FLAGS` **宏覆盖**，并同时传给 `cxx_pluginxx` 的嵌套构建，它的 PUBLIC `INTERFACE_COMPILE_DEFINITIONS` 也跟着变成 9；插件、测试与客户端这几种嵌套构建继承同一份 FLAGS，因此框架、使用方与插件看到的值一致；插件不链接框架库也能拿到，只用头文件即可。覆盖时**先剔除旧值再追加**，否则缓存里的上一代 `-DPLUGINXX_API_VERSION=3` 会一直留着，插件与主程序编译到不同代次；改完需要让嵌套工程重新配置
- **加载与挂载分离**：`AgentHost` 持有插件管理器，进程一份，一次 `create`/`start`；每个 agent 在 `init` 的 `plugin_mount` 步骤 `mountAgentAsync` 挂载；加载表见 yaml `plugin.list`，本会话挂哪些由 `plugin.mount` 决定 (`policy: all|none|listed` + `list` + 每插件 `args`)，子代理与插件自己创建的根默认 `none`
- **线程约定**：`query_interface/alloc` 任意线程；注册类与 session/config/prompt 等 IO 约束操作由主程序内部投递到 IO 线程；操作 `start/cancel` 与 `start/stop/mount/unmount` 由主程序驱动，在插件执行线程上调用，见 §15.3；`PluginxxOperatorNotify.done` 可任意线程回调；主程序派发给插件的完成回调 (`AgentxxOpCb`/sleep/offload done) 一律经 `dispatchToPlugin` 投到插件执行线程
- **实例生命周期、Operation 终态与租约**：见第 15 节，所有插件必须遵守那里的实例生命周期约定

---

## 3. 多实例三条硬性规则

同一插件动态库在单进程内可能被多个独立 Agent 主程序分别加载并创建多个并存实例 (如 FFI 多句柄、AgentHost 子代理)：

1. **禁止可变全局/函数级 static**：所有可变状态必须封装在随实例创建的上下文堆对象 (`*plugin_ctx`，通常继承 `kit::PluginBase`)
2. **状态经上下文闭包恢复**：所有工具/功能埋点/事件回调必须通过 `spec.user_data` 恢复当前实例上下文
3. **接口表缓存存入实例上下文**：`AgentInterfaces` 查询结果存实例成员，各实例互不干扰；offload线程池异步接口 (`plugin_kit.h`) 适配器为调用方内嵌存储，随实例销毁释放

**唯一例外：进程级单调计数器**。用于生成进程内唯一名称/序号（如
`agentxx_filesystem` 的编辑临时文件名 `s_editTmpSeq`）的 `static std::atomic<uint64_t>`
是允许的：它不代表实例语义，改成每实例计数反而会让两个实例生成同名临时文件。
例外只适用于"只增不减、只用于唯一性"的原子计数器；任何缓存、状态机、配置副本
仍然必须放在实例上下文中。

---

## 4. 导出符号控制

插件动态库默认隐藏全部符号，仅导出主程序按名查找的入口符号。入口函数必须以 `PLUGINXX_EXPORT` 标记 (位于 `extern "C"` 内)：

```c
#include "agentxx/plugin/api/plugin_api.h"
extern "C" PLUGINXX_EXPORT int32_t agentxx_agent_plugin_get_info(PluginxxInfo* out);
extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_create(
    const PluginxxHost* host, void** plugin_ctx,
    const PluginxxOperatorNotify* notify, PluginxxString* error_out);
extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_stop(
    void* plugin_ctx, const PluginxxOperatorNotify* notify, PluginxxString* error_out);
extern "C" PLUGINXX_EXPORT void agentxx_agent_plugin_destroy(
    void* plugin_ctx, const PluginxxOperatorNotify* notify, PluginxxString* error_out);
```

- **入口符号集**：四个都是必备的，挂载是两个可选符号
  - Agent 侧：`agentxx_agent_plugin_get_info` / `_create` / `_stop` / `_destroy`
    (+ 可选的 `agentxx_agent_plugin_mount` / `_unmount`)
  - Client 侧 (双端/纯 UI)：`agentxx_client_plugin_get_info` / `_create` / `_stop` / `_destroy`
- **入口协议**：元信息以外的三个都是“调用 → 恰好一次完成通知”
  - `get_info` 是唯一的同步入口: 框架把 `PluginxxInfo` 递进来，其中已填好 `api_version` /
    `struct_size`，插件只写 `name` / `version` / `description` / `min_api_version`；
  - `create` = 构造上下文 + 注册事务，旧版的 `create` 与 `start` 合并在一起: 上下文经
    `void** plugin_ctx` 出参交回，必须同步写出；注册完成或失败时调一次 `notify->done`；
    **可重入** —— 禁用后重新启用会再调一次 `create`，此时 `*plugin_ctx` 已是上次的上下文，
    插件只重新注册、不重建对象；
  - `stop` 撤销注册与自管资源，包括线程、定时器与订阅，保留上下文，可重复调用；
  - `destroy` 释放本地对象，可以慢；完成后主程序才在自己的工作线程上 `dlclose`。
- **构建侧自动化**：`plugins/CMakeLists.txt` 统一配置 ELF `-fvisibility=hidden` + version script 白名单 (通配符 `agentxx_agent_plugin_*`/`agentxx_client_plugin_*`，兼容单端插件在 Android lld 下链接)，macOS `-exported_symbols_list`，MSVC `dllexport`；第三方静态库符号自动隐藏
- **校验脚本**：`agent/script/check_plugin_exports.sh [plugin-dir]` 用 `nm -D --defined-only`
  遍历构建产物，要求每张插件库只导出上述入口符号；出现任何其他导出符号即失败
  (用于确认第三方静态依赖与 `cxx_utilxx`/`cxx_utilxx_base` 的符号确实被隐藏)

---

## 5. 工具与框架复用 (`cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx`)

面向项目内置插件，可通过独立静态库复用主程序的全部基础工具 (字符串/编码检测/UTF-8
转换/路径规范化/Base64/日志/JSON + HTTP/正则/差异 等) 与**插件框架**
(C ABI 约定 / SDK 核心 / 主程序运行时 / 清单解析)。三者是 `agent/third_party/` 下本项目
自研的独立 CMake 工程 (与 fmt/simdjson 同级)，经 superbuild 先构建安装，再由 libagentxx /
各插件 `find_package` 引用其**静态变体**：

```cmake
# 基础件 (无重依赖): 日志/JSON/字符串/容器/环境/系统探测/取消令牌/异步卸载/异常分类
find_package(cxx_utilxx_base REQUIRED)
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_base_static)

# 重依赖工具 (依赖基础件): HTTP/WS/正则/路由/差异/散列
find_package(cxx_utilxx REQUIRED)
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_utilxx_static)

# 插件框架 (依赖基础件, 仅 Boost 头 + yaml-cpp): 见下表
find_package(cxx_pluginxx REQUIRED)
target_link_libraries(${PLUGIN_NAME} PRIVATE cxx_pluginxx_static)
```

> 数据库相关工具不在上述库内: SQLite 封装 (`SqliteDb`) 与全局设置库 (`SettingsDb`) 属
> **主程序专用**代码 (`agentxx/util/sqlite.h` / `settings_db.h`, 依赖主程序的数据目录约定与
> `AgentConfigStatic`), 工具库 (含 cxx_utilxx) 不链接 SQLite; 插件需要数据库时自行链接
> 或经主程序能力表申请数据写入磁盘。

```cpp
#include "utilxx_base/string_util.h"
auto b64 = utilxx_base::base64Encode(data);
#include "utilxx_base/json.h"
#include "utilxx_base/json_view.h"
// 业务/插件统一用 utilxx_base::Json/JsonView (simdjson 驱动); 高频只读先 JsonView::parse 路由, 命中后 to_json() 物化
```

### 5.1 三库归属 (`cxx_pluginxx` 目录结构)

| 路径 | 命名空间 | 内容 |
|---|---|---|
| `pluginxx/api/` | 纯 C (`Agentxx*`); 两个 C++ 头例外 | 跨边界约定: `abi.h` (导出宏/调用约定/字符串/操作原语/主程序 vtable/入口符号)、`tables.h` (通用接口表: broadcasts/capabilities/scheduler/tasks/cancel/plugins/config/json/log)、`broadcast_handle.h` (C++: 订阅句柄 ⇄ 完成回调 `payload` 的十进制文本, 主程序与插件共用)、`interface_meta.h` (C++: 各表 `InterfaceMeta` 特化) |
| `pluginxx/kit/` | `pluginxx` | 插件侧 C++ SDK (header-only): `kit.h` (通用部分: 跨边界字符串工具 `PluginStringView`/`PluginString`、通用接口表聚合 `PluginInterfaceCore`、实例级 `Logger`、asio 协程驱动桥 `PollOneBridge`/`PolledRoot` (本地执行器 + 受控轮询 + 终态上报)、`CancelRegistry`/`OpCtl`/`ArgReader`、后台任务 `spawn` (`asio::awaitable`)、实例上下文基类 `PluginBaseT<InterfacesT>`、通用导出宏)、`guard.h` (C ABI 边界异常守卫 `guardCall`/`guardCallVoid`/`logTo`) |
| `pluginxx/runtime/` | `pluginxx` | 主程序侧运行时: `runtime.h` (实例状态机/执行 lease/投递通道)、`driver.h` (协程驱动 ticket)、`instance_base.h` (实例基类 + 主程序控制块 + C ABI 内存 + 通用表相关登记: 事件订阅/睡眠句柄/能力声明)、`manager_base.h` (管理器基类 + vtable 入口上下文)、`op_driver.h` (统一 Operation 驱动器) |
| `pluginxx/host/` | `pluginxx` | 主程序侧通用设施: `loader.h` (dlopen/LoadLibrary 封装)、`manifest.h` (plugin.yaml 解析/名称推导/拓扑排序)、`abi_util.h` (C 串转换/异常保护/io 线程同步投递)、`capability_registry.h` + `capability_chain.h` (能力登记表与实现链: 实现行按 scope / 优先级排序后调用)、`broadcast_registry.h` (广播频道登记表: 声明 / 发布 / 订阅 / 当前值 / 结束)、`domain_services.h` (业务数据入口 `DomainServices`: 通用表需要主程序数据的入口)、`host_core.h` (主程序核心 `PluginHostCore<InstanceT>`: 通用表的状态与方法实现 + 功能埋点原语 `declarePoint`/`emitPointAsync`)、`tables_impl.h` (十张通用表的 vtable 入口 trampoline + `queryGenericPluginInterface<I, M>(iid)`)、`lifecycle.h` (主程序生命周期框架 `PluginHostLifecycle<InstanceT>`: 加载/启停/禁用启用/卸载/级联依赖) |

- **通用表实现整体在 `cxx_pluginxx`**: broadcasts/capabilities/scheduler/
  scheduler/tasks/cancel/plugins/config/json/log 九张表的**定义与实现**都在插件框架 ——
  `PluginHostCore<InstanceT>` 提供方法实现 (能力登记与实现链/广播频道/睡眠/委托/任务托管/
  取消投递), `tables_impl.h` 提供 C ABI 入口 (解析主程序控制块 → 投递 IO 线程 → 调用同名方法);
  主程序只需 `class MyManager : public pluginxx::PluginHostLifecycle<MyInstance>` +
  实现 `pluginxx::DomainServices` (工作线程池、配置/语言、插件清单) + 在 `query_interface`
  里先调 `queryGenericPluginInterface` 再分发自己的业务表。
  agentxx 侧对应实现见 `agent/lib/src/plugin/plugin_manager_domain_services.cpp`
  (工作线程池 / 配置 / 语言 / 插件清单; 广播事件后端包装 `agentxx::events::EventBus`,
  主题**不做任何补齐**, 命名规则统一为全名, 见 `agentxx/event/naming.h`)

- **生命周期框架整体在 `cxx_pluginxx`** (`pluginxx/host/lifecycle.h` 的
  `PluginHostLifecycle<InstanceT>`, 继承 `PluginHostCore`): 动态库加载与入口符号校验、
  `create`(= 构造 + 注册) 事务、启用与禁用级联、`stop` 事务补齐、inflight 归零等待、`destroy`
  与动态库卸载、失败回滚与关闭超时重试全部只有一份实现 —— agent 侧 `PluginManager`
  与 client 侧 `ClientPluginManager` 都继承它。主程序只提供少量扩展点:
  - 纯虚: `selfRef()` (管理器自引用, 因插件框架不能自己继承 `enable_shared_from_this`,
      否则与主程序管理器的同名基类形成多基类歧义)、`createInstance(name)` (生成业务实例)、
      `hostVtable()` (交给自己插件的 vtable);
  - 可选覆写: `detachDomainRegistrations` (移除业务注册: 工具/图/提示词 或
      client 侧 UI 注册表)、`clearDomainRegistrations`、`detachDomainOwnedResources`、
      `applyDeclaredResources`、`releaseInstanceResources`、`onInstanceEnabledChanged`、
      `onInstanceLoaded`/`onInstanceUnloaded`、`cascadeUnloadEnabledOnly`、`logTag`。

  > client 侧**不复用**加载流程框架: 其加载有独立语义 (dlopen 与卸载都交给内部线程池执行、
  > 接口协商限制、agent/client 双入口探测), 见 `ClientPluginManager::loadNativeAsync`;
  > 但卸载/启停/级联/关闭等待与 agent 侧共用同一实现。
  >
  > client 侧管理器按职责拆成几份内部实现 (`agent/lib/src/plugin/client/`): 声明式界面内容
  > 控制器 (`client_ui_content_controller.h` / `client_plugin_ui_content.cpp`)、工具语义渲染
  > (`client_plugin_tool_render.cpp`)、定时器 / 快捷键 / overlay
  > (`client_plugin_interaction.cpp`)、命令 (`client_plugin_commands.cpp`) 与网络
  > (`client_plugin_manager_net.cpp`)。`ClientPluginManager` 自己保留加载与生命周期、界面注册表
  > 快照 (`uiRegistry_`)、会话上下文、广播需求集合与事件分发, 对外方法同名转发。
  >
  > 实例的 `destroyPlugin()` (destroy 入口查找 + 调用 + 主程序控制块退休) 已上移到
  > `pluginxx::PluginInstanceBase`, agent/client 两侧实例只需给出本端符号名
  > (`pluginDestroySymbol()`)。

- 业务表 (tools/control/permission/session/model/prompt/resources/graph/mount/runtime/agent_type 与 client 侧全部表)
  由主程序定义与实现，见 `agentxx/plugin/api/plugin_api.h` / `client_plugin_api.h`
- **SDK 分层**: 通用部分 (`pluginxx/kit/kit.h` / `guard.h`) 在 `cxx_pluginxx`，业务 helper 按端
  分成三个头 (`agentxx/plugin/api/`)：`plugin_kit.h` 两端共用 (框架名引入、广播 / 网络便捷入口、
  生命周期入口公共实现 `createCtxEntry` / `destroyCtxEntry`、`agentxx::ui` 别名)、
  `agent_plugin_kit.h` (工具注册 `toolAsync`，体一律是 `asio::awaitable`，阻塞工作经 `onWorkerAsync` 交给工作池、
  `ToolSchemaBuilder`、`providePoint`、图节点、agent 类型模板 (`registerAgentTypeAsync`)、路径权限查询与询问、`callToolAsync`、会话运行时 / 后台任务、`PluginBase`) 与
  `client_plugin_kit.h` (client 六张表调用、界面组件、`ClientPluginBase`)；三者都把通用名以逐条
  `using` 引入 `agentxx::plugin`，双端插件两个端头都包含。`plugin_guard.h` 是边界异常守卫；
  通用基类 `pluginxx::PluginBaseT<InterfacesT>` 以主程序接口表聚合为模板实参，agentxx 侧
  `PluginBase : PluginBaseT<AgentInterfaces>` 只补业务 helper 并覆写 `onHostReady()` 挂钩业务事件
- agentxx 侧配套头: `agentxx/plugin/plugin_framework.h` (把插件框架的类型以逐条 `using` 引入
  `agentxx::plugin`)、`agentxx/plugin/plugin_interfaces.h` (接口协商/清单目录)、
  `agentxx/util/cancel_adapter.h` (图引擎令牌与统一取消抽象互适配)
- 库归属与命名空间：`cxx_utilxx_base` → `utilxx_base` (另含跨库共享约定 `utilxx::CancelToken`
  与 `utilxx::offloadAsync*`, 定义在 `utilxx/cancel.h` / `utilxx/async_offload.h`)；
  `cxx_utilxx` → `utilxx` (http/ws/regex/router/diff/crypto)
- 每个库同时产出静态库与动态库，命名规则同 libagentxx
  (Release: `libcxx_utilxx.so` / `libcxx_utilxx_static.a`；Debug 追加 `d`)
- **独立发布约束**: 三个库按独立工程对外发布, 库内不使用主程序专名 —— 构建变量统一
  `XX_*` 前缀 (`XX_INSTALL_DIR` / `XX_EXEC_INSTALL_PREFIX` /
  `XX_LINUX_IO_URING_SUPPORTED`, 平台/编译器宏 `XX_IS_*_D`), 未传入时各自回退默认值;
  主程序 superbuild 把同名取值经 `XX_*` 下发给它们 (见 `agent/CMakeLists.txt` 公共参数),
  agentxx 侧的开关名 `AGENTXX_*` 只出现在主程序自己的构建目录里
- libagentxx 与各插件各自静态链接一份副本，符号经导出控制隐藏互不冲突；
  依赖全部 `PUBLIC` 传递 (fmt/simdjson/uchardet/iconv + OpenSSL/html2md/Boost 头 +
  yaml-cpp；`pluginxx` 仅 Boost 头，不链接 Boost 编译库)
- **条件依赖只声明库名, 由使用方在本机 find (顺序: 先依赖库的依赖, 再依赖库本体)**:
  导出接口里出现的是 `PkgConfig::uring` (io_uring, 属 `cxx_utilxx_base` 的 asio 文件
  异步 I/O 探测) / `PkgConfig::hyperscan` + 裸库名 `hs_runtime` (HyperScan, 属 `cxx_utilxx`
  的正则实现), **不含库文件路径**; 静态库不携带依赖二进制, 谁链接谁解析 —— 使用方须
  **先** `pkg_check_modules` 出这些目标 (导出目标会校验其 INTERFACE 引用的目标是否已存在),
  **再** `find_package` 工具库 / `agentxx_static`: lib/client/test/benchmark/plugins 按顶层
  `AGENTXX_LINUX_IO_URING_SUPPORTED` / `AGENTXX_ENABLE_HYPERSCAN` 开关判断 (与工具库
  构建开关同源), plugins 目录查找一次即覆盖全部插件目标 (插件自身无需任何配置);
  两个工具库自身构建按中性开关 `XX_LINUX_IO_URING_SUPPORTED` 判断
  (superbuild 把顶层 `AGENTXX_LINUX_IO_URING_SUPPORTED` 的取值经该变量下发) ——
  漏查找会在 configure 期报目标不存在, 或运行期 dlopen 报
  `undefined symbol: io_uring_queue_init`
- **通用库不得引用主程序符号**: 内置插件表由主程序生成，故 `cxx_pluginxx` 经
  `pluginxx::setBuiltinPluginProvider` 注册点取数 (主程序静态初始化期登记)，插件框架自身不链接
  `agentxx_plugin_get_builtin_*`
- 定位为内置插件便捷库 (与主程序同一 superbuild 构建、依赖齐全)；第三方插件仅需纯 C 头
  `plugin_api.h` / SDK `plugin_kit.h`，无需链接主程序库
- 未引用模块按目标文件提取自动裁剪 (9 插件 `DT_NEEDED` 仅系统库)
- 拆分背景与迁移记录：`resource/history/split-util-plugin-core/plan.md`

---

## 6. C++ 插件开发方式 (SDK `agent_plugin_kit.h` / `client_plugin_kit.h`)

推荐使用官方 header-only SDK (位于 `agentxx/plugin/api/`)：agent 侧插件包含 `agent_plugin_kit.h`，
client 侧插件包含 `client_plugin_kit.h`，双端插件两个都包含 (两者都已包含两端共用的 `plugin_kit.h`)。
最新框架提供了可直接使用的声明式导出宏、链式 Schema 构建器、宽容参数提取器与通用取消注册中心。
插件协程一律是 `asio::awaitable` (表调用写 `co_await *Async(...)`)，其推进交给主程序的
**协程驱动桥** (`PollOneBridge`) 调度：见 §16 与 §15 的生命周期约定。

该 SDK 由框架通用部分与主程序业务部分两段组成 (业务部分再按端拆开)：

| 部分 | 位置 | 内容 |
|---|---|---|
| 通用 (与主程序业务无关) | `pluginxx/kit/kit.h`、`pluginxx/kit/guard.h` | `PluginStringView`/`PluginString`、通用接口表查询与聚合 `PluginInterfaceCore`、`Logger`、asio 协程驱动桥 (`PollOneBridge`/`PolledRoot`)、`CancelRegistry`/`OpCtl`/`ArgReader`、后台任务 `spawn`、实例上下文基类 `PluginBaseT<InterfacesT>`、通用导出宏、边界异常守卫 |
| agentxx 业务 (两端共用) | `agentxx/plugin/api/plugin_kit.h` | 框架通用名引入、阻塞工作 `offloadAsync`、广播 / 网络便捷入口、生命周期入口公共实现 (`createCtxEntry` / `destroyCtxEntry`)、`agentxx::ui` 别名 |
| agentxx 业务 (agent 侧) | `agentxx/plugin/api/agent_plugin_kit.h` | 接口表聚合 `AgentInterfaces`、工具注册 `toolAsync`，体一律是 `asio::awaitable`，阻塞工作经 `onWorkerAsync` 交给工作池、`ToolSchemaBuilder`、`providePoint`、图节点、路径权限查询与询问、`callToolAsync`、会话运行时 / 后台任务、`PluginBase`、`AGENTXX_AGENT_PLUGIN_*_EXPORT` |
| agentxx 业务 (client 侧) | `agentxx/plugin/api/client_plugin_kit.h` + `plugin_guard.h` | 接口表聚合 `ClientInterfaces`、client 六张表调用、界面组件与 `ClientPluginBase`、`ActionController`、工具行内容 (`clientRegisterToolRowAsync` / `ToolRow`)、`AGENTXX_CLIENT_PLUGIN_*_EXPORT` |

`agentxx::plugin::PluginBase` 即 `pluginxx::PluginBaseT<AgentInterfaces>` 的 agentxx 派生类
(补业务 helper 并在 `onHostReady()` 中挂钩会话轮次开始事件), `ClientPluginBase` 同理以
`ClientInterfaces` 为模板实参。插件源码继续写 `agentxx::plugin::Xxx` 即可 —— 三个头都用
逐条 `using` 把通用名引入该命名空间。

```cpp
#include "agentxx/plugin/api/agent_plugin_kit.h"

using namespace agentxx::plugin;

struct MyPluginCtx : public PluginBase {};

// 完整插件示例 (create / stop / mount / unmount 的写法) 见 agent/plugins/example_plugin;
// 这里只讲"注册一个工具": 体形态只有一种 (`asio::awaitable`), 入口是 `toolAsync`;
// 要跑阻塞工作就把它包进 `onWorkerAsync` (函数体交给工作池线程)。
//
// 注册放在挂载事务里做 (协程): 每条登记都记在本次挂载的 agent 名下,
// `co_await` 只是拿"是否登记成功"。

// 1. ToolSchemaBuilder: 链式构建 JSON Schema (与主程序 toolPrompt 提示词覆盖融合)
auto mySchema = (co_await schemaOf(ctx, "my_sync_tool"))
                    .string("path", "Target file path", /*required=*/true)
                    .integer("timeout", "Timeout in seconds", false, 60)
                    .boolean("full_output", "Return all output", false, true)
                    .build();

// 2. 阻塞工作: 用 `agentxx::plugin::onWorkerAsync(...)` 包起来 —— 包装后仍是
//    `asio::awaitable` 体, 函数体本身跑在工作池线程上, 不占插件执行线程)
//    `onWorkerAsync` 自动按 SDK 支持的调用形状转发 (`args` / `tid` / `workDir` / `cancel` 各取所需)
co_await toolAsync(
    ctx,
    ref,
    "my_sync_tool",
    "Perform heavy work in a worker thread",
    mySchema,
    agentxx::plugin::onWorkerAsync([](MyPluginCtx&     c,
                                  std::string_view args_json,
                                  std::string_view tid,
                                  std::string_view workDir,
                                  const PluginxxCancelToken* cancel) -> std::string {
        // ArgReader: 强类型读取 (转不了就是参数错误, 不猜也不取一部分)
        ArgReader args(args_json);
        auto      path = args.require<std::string>("path");
        if (!args.ok()) {
            return args.errorMessage();
        }
        // 协作式取消: 令牌 + 会话取消快照
        if (pluginxx_cancel_is_requested(cancel) || c.sessionCanceled(ref.ptr(), tid)) {
            return "canceled";
        }
        return R"({"status":"done"})";
    })
);

// 3. 只有 (ctx, args) 的短形态同样经 `onWorkerAsync` 包一层
co_await toolAsync(
    ctx,
    ref,
    "my_short_tool",
    "Fast tool depict",
    R"({"type":"object","properties":{}})",
    agentxx::plugin::onWorkerAsync([](MyPluginCtx& c, std::string_view args_json) -> std::string {
        return R"({"result":42})";
    })
);

// 4. asio 协程体 (体返回 asio::awaitable<T>): 所有工具都是这一种; 等的是
//    内核就绪对象时 (子进程管道 / 异步文件 IO / asio 定时器) 由桥按受控轮询推进 (见 §16.5)
co_await toolAsync(
    ctx,
    ref,
    "my_awaitable_tool",
    "Async IO tool driven by controlled polling",
    R"({"type":"object","properties":{"url":{"type":"string"}}})",
    [](MyPluginCtx&     c,
       std::string_view args_json,
       std::string_view tid,
       std::string_view workDir,
       const PluginxxCancelToken* cancel) -> asio::awaitable<std::string> {
        ArgReader args(args_json);
        if (pluginxx_cancel_is_requested(cancel)) {
            throw CanceledException("canceled");
        }
        // 业务体直接 co_await 现成的 asio 协程实现 (不需要局部 io_context + run())
        co_return co_await doHttpGetAsync(args.raw(), std::string(workDir));
    }
);
```

### SDK 核心基础设施组件

1. **导出宏 (`AGENTXX_AGENT_PLUGIN_EXPORT` / `AGENTXX_CLIENT_PLUGIN_EXPORT`)**:
   - 自动生成 `agentxx_agent_plugin_get_info` / `create` / `stop` / `destroy` (及 client 侧对应符号);
     有 per-agent 状态时再用 `AGENTXX_AGENT_PLUGIN_MOUNT_EXPORT` 生成 `mount` / `unmount`
   - `create` 里封装了上下文构造 (`new CtxType` + `init(host)`, 可重入) 与 C ABI 异常守卫;
     插件只给一个 `void(CtxType&, const PluginxxOperatorNotify*, PluginxxString*)` 形式的
     注册事务 (最终就是旧版的 `start` 函数, 同步完成时先 `notify->done(OK)` 再返回)
2. **链式 Schema 构建器 (`ToolSchemaBuilder`)**:
   - 经 `ctx.schema("tool_name")` 获得构建器实例，通过 `.string()`, `.integer()`, `.number()`, `.boolean()`, `.array()`, `.stringArray()`, `.enumString()` 等链式声明参数
   - 自动从主程序 `toolPrompt` 中提取当前语言下的参数说明并优先覆盖默认注释，最后调用 `.build()` 输出标准 JSON Schema 字符串
3. **强类型参数提取器 (`ArgReader`)**:
   - 只做读取：按调用方要的类型取值，读不到就是“缺参数/类型不对”，不猜也不取一部分 ——
     字符串转数值要求**整串**都是数值，`" 42 "` → 42，`"100 lines"`/`"0x10"` 读不到；整数还要落在目标类型范围内；
     JSON 浮点值转整数取“相近整数”：与向上取整相差不超过 1e-6 时向上，否则向下，例如 `3.7` → 3、`4.999999999` → 5、`-3.7` → -4；
     字符串转布尔忽略大小写，`true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` 为真，
     `false`/`no`/`n`/`off`/`disable`/`disabled`/`0` 为假；其它文本都读不到，不会静默成 false
   - 提供 `args.require<T>("key")`，缺参数或转换失败时置错误标记；另有 `args.get<T>("key")`，返回 `std::optional<T>`
   - `args.ok()` 与 `args.errorMessage()` 方便快速校验和返回参数错误；读取不会抛异常出 SDK 边界
   - 参数名与形态的修正不归它管：工具被调用前，主程序已按工具 JSON Schema 把参数名改正过
     (忽略大小写与下划线: 声明 `delayMs` 而传入 `delayms`/`delay_ms` 时改成 `delayMs`) 并按声明类型修正过
     (`agentxx::util::autoFixToolArgsTypes`)，插件读到的就是工具实际要用的名字与类型
4. **事件驱动取消注册中心 (`CancelRegistry`)**:
   - 已提升至插件开发框架通用基础设施 `agentxx::plugin::CancelRegistry`，各实例独立持有 `ctx.cancelRegistry`
   - `ctx.init()` 自动订阅 `plugin.agentxx.round_start` 事件，新轮次开始时自动清除对应会话的历史已取消标记
   - 支持 `registerCallback(key, cb)` 注册基于会话标识的取消回调，支持 RAII `ScopedRegistration` 守卫，提供排他互斥与防悬挂锁保护，避免回调访问已析构的局部资源
   - 适用于长时间运行的外部进程或底层阻塞 IO，`agentxx_execute_command` 就是一例；一旦主程序发起取消即可毫秒级即时终止子进程组，无需等待轮询间隔
5. **统一异步操作模型 (操作 start/cancel)**：
   - 工具/能力均为 `start` (IO 线程非阻塞启动) + `cancel` (协作式) 操作，终结经完成通知器恰好一次上报: 能力/图节点/lifecycle 用 `PluginxxOperatorNotify.done(status,payload)`; 工具用 `AgentxxPluginToolNotify` 的三个入口 (`done` 两段 / `done_text` 只有正文 / `done_frame` 整帧, 见 §8.4)
   - 协程帧由 asio 管理 (`asio::co_spawn` 到桥的本地执行器)，`PolledRoot` 只做终态上报与
     Job 回收的 exactly-once 仲裁，帧在完成处理器里释放
   - 工具体只有一种形态: `asio::awaitable` (入口 `toolAsync`)，签名与老的同步体同形，
     只是返回 awaitable；等待的是内核就绪对象时由桥按声明式受控轮询推进 (§16.5)。
     **阻塞工作必须用 `agentxx::plugin::onWorkerAsync(fn)` 包起来**：包装层把函数体交给
     主程序工作池线程 (不占插件执行线程)，函数体同样拿得到取消令牌与工作目录
   - capability / 功能埋点实现行的 SDK helper 同样收 `asio::awaitable` 业务 (`providePointAsync`)：
     provider 句柄可取消，完成通知在协程真正结束后发出，输入视图由拥有型 `Request` 保证跨挂起点有效
   - `graph_node` (`graphNodeAsync`) 使用同一 root adapter 注册自定义图节点类型：同步节点返回
     `std::string`，异步节点返回 `asio::awaitable<std::string>`；node/config/state/thread_id
     由拥有型 `RootRequest` 保证跨挂起点有效，`run_cancel` 置取消标志并置协程取消信号
6. **公共便捷助手 (各插件重复手写的三件小事)**:
   - `pluginLog(ctx, level, msg)` / `pluginLog(host, logIf, level, msg)`: 实例日志输出
     (上下文为空静默; 后者供直接持有主程序 + 日志接口表的插件使用)
   - `pluginStrdup(host, s)`: 经主程序 alloc 复制 C 串, 供 C ABI `char*` 出参直接赋值
   - `ctxGuardLogger(ctx)`: `guardCall`/`guardCallVoid` 异常守卫的日志闭包 (error 级)
   - `jsonEscape(host, jsonInterface, text)`: 文本 → JSON 字符串字面量 (含引号);
     优先经主程序 `json_escape` 接口, 接口缺失/失败时回退本地转义, 供手工拼接 JSON 文本
   - 插件内 `using agentxx::plugin::xxx;` 引入后按原名调用 (内置插件已统一改用)
7. **插件数据目录 (`dataDirAsync()`, 两端同一套规范)**:
   - 目录布局由主程序决定并只实现一份 (`agentxx/plugin/plugin_paths.h`):
     `{data_dir}/plugins/data/{插件 id}/` 是插件自己的持久化位置 (缓存 / 索引 / 下载 / 媒体 /
     状态文件), `{data_dir}/plugins/installed/` 预留给以后的"安装式插件"
   - 主程序在**加载实例时**就算好并建好目录 (`PluginManager` / `ClientPluginManager` 的
     `createInstance`), 经 `get_own_info` 的 `dataDir` 字段交给插件; SDK 封装成协程
     `co_await ctx.dataDirAsync()` (agent 侧与 client 侧同名同义)
   - 空串 = 本进程没有数据目录 (yaml 里没配 `data_dir` = 不写入磁盘) 或建目录失败:
     插件据此降级 (不写任何文件), **不要**自己回退到 `~/.agentxx`
   - 插件**不自己拼** `data_dir`: 布局改动只需改 `plugin_paths.h` 一处, 插件二进制不用重编;
     插件 id 做目录名时会安全化 (`[A-Za-z0-9._-]` 以外的字符换成 `_`), 不会写出数据根
   - 目录按插件 id 划分、**不按 agent 划分**: 同一插件被多个 agent 挂载时仍是同一份数据
     (实例进程一份, 见 §3)
   - 现有写入方: `agentxx_planning` (`plans/`)、`agentxx_codegraph` (`sqlite/codegraph/`)、
     `agentxx_screen_capture` (`captures/`)、`agentxx_chatbot` (`media/{账号}/`)、
     `http.download` (`data/downloads/`, 布局由 `utilxx::NetHub` 固定为
     `<根>/<属主 id>/data/downloads/`)

**后台任务 spawn (主程序托管)**：`spawn` 启动的后台协作任务 (如周期采集 `while (!ctl.canceled()) { co_await sleepAsync(c, 1000); ... }`, `ctl` 为 `OpCtl`) 自 API v1 起注册到主程序 `agentxx.agent.tasks` 接口表，与工具/能力 op 同构管理：

- **注册**：`spawn()` 内部自动调 `register_task` (io 线程) → 主程序把句柄推入实例 `outstandingOps` (与工具 op 同列表) 并持 `inflight` (存活标记)
- **运行**：协程照常经 `sleepAsync` / `offloadAsync` 挂起于主程序；主程序无感，句柄静默
- **卸载**：插件卸载时主程序 `detachAll` 统一取消 (调插件 cancel_fn: 置 cancelFlag + 唤醒挂起的 sleepAsync/offloadAsync) → 协程 `while (!ctl.canceled())` 退出 → 完成处理器里 `notify.done` 恰好一次上报 (帧由 asio 释放) → 主程序 `guard.reset` (inflight-1) + 回收句柄 → `waitInflightZero` 精确等待归零 → `dlclose` 安全，无协程帧悬挂/UAF
- **无降级**：主程序无 `agentxx.agent.tasks` 表或注册失败时 `spawn` 直接失败 (不提供无人托管的自管协程退化路径)
- **线程约束**：`cancel_fn` 由主程序在 io 线程回调 (协作式)；`notify.done` 可从插件任意线程上报 (主程序 `OpCore::onDone` 原子 CAS + 投递回 io)；kit 协程完成路径恒在 io 线程


---

## 7. 插件分类与编译模式

1. **按端划分 (插件清单 `sides`)**：

   插件在 `plugin.yaml` 的 `sides` 列表里把支持的端逐项列出：`[agent]` / `[client]` /
   `[agent, client]`，也就是双端插件。取值只认 `agent` 与 `client`，不区分大小写，没有 `both`；
   写成标量，例如 `sides: agent`，或写了不认识的取值时记警告并忽略。清单不写 `sides`
   或一项都没认出时按未声明处理，加载时看动态库导出了哪一套入口符号。

   | 类型 | `sides` | 入口符号 | 加载在哪一侧 |
   |---|---|---|---|
   | Agent 插件 | `[agent]` | `agentxx_agent_plugin_*` | 只在 agent 侧，扩展会话执行流，含 Tool / Broadcast / Event / Capability / Resources |
   | Client 插件 | `[client]` | `agentxx_client_plugin_*` | 只在 client 侧，扩展 TUI/CLI 界面：状态栏项、面板、Info 段落与工具行都是插槽上的内容，另有命令与工具装饰 |
   | 双端插件 | `[agent, client]` | 两套都有 | 两端各加载一份；同一进程中，如 tui 本地模式，是两份独立实例 |

   - **加载规则，生效的端取三者交集**：插件在哪一端挂载由三件事的交集决定：
     当前主程序支持的端，其中 agent 主程序管 agent 端，client 主程序管 client 端；
     插件清单 `sides` 声明的端，清单不写就看导出的入口符号；以及配置声明的端。
     配置 `plugin.list[].sides` 也是列表，与 FFI `config_json` 的 `plugins[].sides` 同义：
     `[agent]` / `[client]` / `[agent, client]`，只挂列出的那一端；不写 = 未声明，视为
     两端都允许，挂载所有端。写成标量或写了不认识的取值时记警告并忽略。配置不含本端或
     清单不含本端时，这一端直接跳过，不再打开动态库。
   - **双端插件**：一份动态库写两套入口，两端各用自己的上下文，注册也分开做 —— agent 侧
     只在 agent 入口 `start` / `mount` 里注册工具、提示词、埋点、订阅与能力；
     client 侧只在 client 入口 `create` 里注册界面内容、命令、装饰、动作、定时器与快捷键。
     两端注册的是同名的两份独立实例，互不串用；跨端通信统一走广播频道与 Wire：`PluginData` 由 agent 发往 client，`PluginDataUp` 由 client 发往 agent，见 §20。
   - **两端登记的能力**：能力本身就是“能力名 + JSON 载荷”的本地 RPC，与端无关的适合两端都用，
     例如媒体处理 `agentxx_mediaxx` 的 ffmpeg / ffprobe / 分析 8 条、OCR `agentxx_paddle_ocr.ocr`、
     系统负担 `agentxx.agent.system_usage` (agent 侧) / `agentxx.client.system_usage` (client 侧)
     与示例 `example.demo`。这类能力由插件两端入口各登记一份实现行，client 侧经
     `ClientInterfaces::capabilities` 走同一张通用能力表；client 进程里加载插件时就登记在 client
     主程序的能力表里，作用域是进程级。**官方能力 id 按端分前缀** (`agentxx.agent.*` /
     `agentxx.client.*`)：同一个系统负担能力在两端各有一个名字，两个管理器构造时分别
     `setOfficialPrefix` 设置自己的前缀。工具、权限、提示词、功能埋点仍只在 agent 侧登记。
     官方 id 由两端主程序各自先声明，用 `declareAppCapabilities`。
   - **声明与入口对不上**：清单声明了某一端却没有导出那一端的入口符号时，那一侧拒绝加载
     并报原因；插件在某一端加载成功后，若清单同时声明了另一端而库里没有对应入口，只记
     一条警告，以动态库为准。
   - **脚本插件**，清单里写 `kind: js`，同样用 `sides` 声明服务哪端；脚本在运行期用
     `agentxx.side` 取自己这一端，见 §12。

2. **编译与分发模式**：
   - **独立动态库 (默认)**：编译为独立动态库，经 `agentxx-config.yaml` 的 `plugins` 字段按 `path` 动态加载 (支持插件目录含 `plugin.yaml` 清单分派)
   - **内置合并编译**：`AGENTXX_PLUGIN_BUILTIN_LIST` 指定插件源码直接编译进 `libagentxx`，运行期无需外部动态库零开销调用；此时 `plugins` 段仍可配置参数，`path` 可简写为 `builtin://<name>` 或 `name: <name>` (无需外部目录)，并可通过 `config` 指定插件配置文件所在目录/文件路径

---

## 8. Agent 侧接口表一览

### 8.0 调用模型: 表成员是异步操作约定

除少数"能在调用方线程当场算完"的成员, 表成员一律是**异步操作约定**:

```c
PluginxxOperatorHandle*(PLUGINXX_CALL* member)(
    const PluginxxHost*      host,
    ... 业务参数 ...,
    PluginxxOperatorCallback cb,        ///< 完成回调, 可传 NULL (不关心结果)
    void*                    ud,        ///< 原样回传给 cb
    PluginxxString*          error_out  ///< 未受理时写原因
);
```

- 返回 `NULL` = **未受理** (参数错 / 作用域引用的形状无效 / 实例正在关闭), 原因写进
  `error_out`, `cb` 不会被调用 —— 写错参数仍然立刻可见, 不用等一次往返;
- 返回非 NULL = 已受理, 结果经 `cb` **恰好一次**交回; `payload` 就是旧版出参 `out` 的内容
  (JSON / 纯文本 / `1` 与 `0` 标记), 语义不变;
- `cb` 传 `NULL` 时只受理、不回程 (fire-and-forget), 适用于 `show_toast` /
  `publish_broadcast` / `update_*` / `unregister_*` 一类不关心结果的成员;
- 未完成的调用经 `agentxx.cancel.op_cancel` 取消 (协作式)。

**client 侧完全相同**: 六张 `agentxx.client.*` 表全部是这套约定 (v2), 且**没有保留的同步
成员** —— 连 `is_visible` 这类查询也走完成回调; 渲染回调 (`collapsed_fn` / `expanded_fn`)
与命令 `execute` 也改成同一套 (`PluginxxOperatorNotify`, 回调可立即 `done` = 同步完成)。
client 侧没有作用域引用 (`PluginxxScopeRef`), 不带 agent 挂载序号。

**为什么连"很快"的成员也要异步**: 判据不是"实现快不快", 而是"调用方的线程要不要等另一条
线程"。一次跨执行体往返 = 两次投递 + 两次唤醒 (调度粒度 10~100 µs 起), 而"快接口"本体只是
几百纳秒 —— 差 2~3 个数量级。能在调用方线程当场算完的只有五类, 它们保持同步:
`agentxx.agent.session.is_canceled` (本地原子标记)、`agentxx.scheduler.is_io_thread`
(线程本地判定)、`agentxx.cancel.op_cancel` / `tasks.cancel_task` / `net.cancel` (无结果投递)、
`scheduler.request_driver` / `cancel_driver` (返回票不等待)、`json.*` / `log.log` (纯函数与写日志)。

**顺序**: 同一实例的调用按**受理顺序**执行 (FIFO)。主程序侧的执行框架在
`pluginxx/host/table_op.h` 的 `startTableOp`: 调用方本来就在自己的 IO 线程时**当场执行并
当场回调** (注册类调用"登记后立刻可见"的语义与同步调用完全一致), 其它线程排队到 IO 线程。
注册类调用必须 `co_await` (或等回调) 完成再继续。

C++ 侧有两种消费形态在插件 SDK (`agent_plugin_kit.h` / `client_plugin_kit.h`; 业务便捷层 `xxxAsync(ctx, ...)`
同样只给这几种形态):

| 形态 | 入口 | 约束 |
|---|---|---|
| asio 异步操作 | `pluginxx::asyncTableOp(ctx, ex, start)`; kit 的 `tableOpAsync` / `sendInputAsync` / `openChannelAsync` / `submitAsyncWorkAsync` 等 `*Async` 入口 | 插件侧**唯一**形态: 插件协程一律是 `asio::awaitable`; 文本参数**按值** (`std::string`), 否则发起后不立即 `co_await` 时会指向已释放对象 |
| 回调 | `tableOpCallback(ctx, start, done)` | 任意线程; `done` 在**调用方所属插件的执行线程**上恰好一次 (没配插件执行器时就是 IO 线程, 见 §15.3) |

- 要几条调用并行: 用 `asio::co_spawn` 分别开协程再一起等 (`*Async` 入口本身是协程,
  **提交发生在开始 `co_await` 的那一刻**)
- **注册类调用仍要 `co_await` 完再继续** —— 登记本身提交就生效, 但失败原因只有结果里有
- 生命周期入口 (`create` / `mount` / `stop` / `destroy`) 里的注册与清理事务因此都可以写成协程:
  入口用 `auto later = pluginxx::finishLater(notify)` 拿到凭据, `ctx.spawn(...)` 跑
  `co_await xxxSetupAsync(...)` / `co_await xxxCleanupAsync(...)`, 成功 `later.ok()` /
  失败 `later.failed(why)`, 入口 `return later.provider()` (非空句柄 = 已受理)。挂载里有
  挂载级状态时, 入口返回自己的状态对象 (unmount 收到的就是它), 完成通知仍走 `later`
- **create 事务本身也是协程**: `createCtxEntry` 的同步阶段只做三件事 —— `attachHost(host)`
  (只填 host / iface / log, `spawn` 依赖它们)、写出 `*plugin_ctx`、跑插件的同步 `check`;
  之后 `onHostReady()` (业务初始化, 如订阅 round.start) 与注册事务一起进 `ctx.spawn(...)`,
  完成后经 `notify` 交回。插件执行线程上不能同步等表, 所以业务初始化只能是协程;
  不派生 `PluginBase` 的自定义上下文 (自带 `init(host)`) 仍走旧的同步路径。
- **关闭期同样受理**: 实例进入 `Closing` (以及停用期间的 `Disabled`) 后调度原语
  `register_task` / `sleep` / `offload` 仍然受理 —— 关闭期的清理协程正需要它们; 这些操作的
  lease 计入 inflight, `unloadAsync` 的"等 inflight 归零"因此必然覆盖到清理协程, 跑完才
  destroy / dlclose。进入 `Closed` 之后一律拒绝 (dlclose 之后不能再进插件代码)。
  业务表里只读查询、取消、广播订阅撤销这类收缩型入口本就按 `allowClosing` 放行;
  写入/新注册类在关闭中照旧拒绝 —— 主程序调到 `stop` 之前已按 owner 摘掉运行时资源
  (根/通道/定时器/触发器/工具/订阅), 插件侧再收一遍只会拿到 `not_found`。
  因此 `stop` / `destroy` 不需要再用 `*Sync` 形态 (示例: `agent/plugins/example_runtime`
  的 `runtimeStop`)
- 主程序的 `agentxx.tasks` 表缺失时无法驱动注册协程, 入口直接报错而不是退回同步注册

> **没有同步等待原语了**: `pluginxx::tableOpSyncWait` 与它服务的同步桥
> (`pluginxx/api/sync_bridge.h`、`SyncBridgeCallback`、`OpCore::commit` 就地回调) 已全部
> 删除。需要结果就写协程 (`co_await *Async(...)`), 不需要结果用 `*NoWait` /
> `clientTableCall`; 回调形态用 `tableOpCallback`。之前那批阻塞包装
> (`tableOpBlocking` / `invoke_capability_blocking` / `call_tool_blocking` / kit 侧 `*Blocking`)
> 也一并删除; `boundaries` 的"插件表调用形态"规则会拦回退。
>
> **kit 自制协程也已删除** (2026-11): `pluginxx::Task<T>` / `TableOpTicket` / `whenAll` /
> `tableOp` / `sleep` / `offload` / `yield` / `invoke_cap` / `capability` 的 ticket 形态与
> 它们的 awaiter 类型 (`PromiseBase` / `BridgeRoot` / `SleepTicket` / `OffloadTicket` /
> `TableOpState` / `InvokeCapAwaiter`) 全部下线。插件协程一律 `asio::awaitable`, 计时用
> `sleepAsync`、阻塞工作用 `offloadAsync` / `onWorkerAsync`、插件互调用 `callToolAsync` /
> `callToolResultAsync`, 登记类用同名 `*Async` 入口。
>
> **插件执行线程上不等待**: 没有同步等表形态 (`tableOpSyncWait` 与它的同步桥已删), 想拿结果只能写
> 协程 (`co_await *Async(...)`) 或回调形态。详见 §15.3。
>
> **受控轮询工具体 (声明为 polled 的 `asio::awaitable` 体) 里只 `co_await` asio 形态入口**:
> 那里是 asio 协程帧, 只用 `*Async` (`addShareStoreAsync` / `offloadAsync` / `sleepAsync` 等)。

> 当前进度: 阶段 A 的框架与 `agentxx.agent.session` (v1), 阶段 B 的
> `agentxx.agent.tools` (v5) / `permission` (v3) / `context` (v3) / `model` (v3) /
> `prompt` (v4) / `resources` (v3) / `graph` (v3) / `mount` (v2), 阶段 C 的
> `agentxx.agent.runtime` (v4), 以及后来加入的通用表 `agentxx.config` (v4) /
> `agentxx.plugins` (v2) / `agentxx.broadcasts` (v4) / `agentxx.capabilities` (v10)
> 已切到这套约定; 剩下的通用表 `net.call` 与 `agentxx.client.*` 六张仍是一条条同步签名,
> 迁移按 `resource/history/plugin-api-async/plan.md` 的阶段推进。
>
> 作用域引用的两种失败要分开看: 引用的**形状**无效 (空指针 / `id` 为空 /
> `struct_size` 越界) 是**未受理** —— 只需检查字段, 任意线程都能判, 同步返回 `NULL`;
> 引用指向的挂载不存在或序号已过期要读挂载表, 只能在 IO 线程上判, 因此按
> **受理后失败**交回 (`status` 非 OK, `payload` 给原因)。

> 共 20 张 agent 侧接口表: 11 张**业务表** (`agentxx.agent.*`, 主程序实现) + 9 张**通用表**
> (表结构体、版本号与基线在插件框架的 `pluginxx/api/tables.h`, 实现由插件框架的通用表分发
> `pluginxx/host/tables_impl.h` 给出, agent 侧与 client 侧各一份)。
> **表 IID 统一点分, 全部由主程序定义**: 通用表在 `agentxx/plugin/api/agentxx_table_ids.h`
> (`AGENTXX_INTERFACE_LOG` = `"agentxx.log"` 等 9 条), 共享表 (`agentxx.net` / `agentxx.kind` /
> `agentxx.client.ui_content`) 在 `agentxx_shared_table_ids.h`, 业务表与表结构体写在同一头里。
> 框架只提供表结构、版本与基线, 不再定义表 IID; 主程序把自己的 IID 集合作为 `TableIds`
> 模板参数交给通用表分发 (`agentxx/plugin/plugin_table_ids.h`)。
> 另有一张 `agentxx.net` (网络, 两侧都提供, 不计入上面的 20 张), 见 §22。

### 8.1 业务表 (`agentxx.agent.*`, 11 张)

| IID | 版本 | 能力 |
|-----|------|------|
| `agentxx.agent.tools` | 5 | `register_tool/unregister_tool`, `call_tool` (插件互调, cb 保证 IO 线程 post; 取消统一用 `agentxx.cancel.op_cancel`); v3 = 工具成败只由最终通知的状态位表达，结果文本不带 `[Error]` 前缀; v4 = 工具结果改成**两段上报** (正文原样字节 + 元数据 JSON), 完成通知器换成 `AgentxxPluginToolNotify`, 互调回调换成 `AgentxxPluginToolCallback` (见 §8.4); v5 = `register_tool`/`unregister_tool` 改成异步操作约定，`call_tool_async` 更名为 `call_tool` (见 §8.0) |
| `agentxx.agent.control` | 1 | 命令表 (给脚本/命令行/MCP/别的插件调): `register_command` (在挂载的 agent 上注册一条命令, 对外全名 `plugin.<插件 id>.<短名>`; 注册内容追加 `timeout_ms`: 0 = 主程序默认等待上限, <0 = 不限, 声明与执行体迟迟不回答按 `timeout` 失败) + `unregister_command` (只能注销自己注册的) + `call_command` (调任何命令, 含内置与别的插件注册的; 来源记 `plugin.<插件 id>`, `fromLocal=false`, 嵌套深度取发起插件当前处理深度加一, 上限 8, 重入自身回 `permission_denied`; 请求的 `timeout_ms` 为 0 时用目标命令的 `defaultTimeoutMs`)。安全级别 `remote_safe` / `local` (`local` 只接受本机用户, 默认拒绝插件调用), 出口位 http/mcp/ffi/plugin, `mcp_tool` 非 0 且 `remote_safe` 时在 MCP 里单独成一个工具; 停用/卸载/拆挂载时按插件批量注销其命令。详见 §8.1.2 |
| `agentxx.agent.permission` | 5 | `check_paths` (批量路径权限三态查询, 不发起询问/中断; 完成时判定数组按 JSON 数组文本交回; 见下方说明) + `ask_paths` (未获批准的路径合并成一次询问, 应答覆盖整批; 见下方说明)。工具在运行时自己查权限, 主程序不预检。v5 = 删掉 `register_tool_permission` / `unregister_tool_permission` 与 `AgentxxPluginToolPermissionSpec`, 基线与最低版本重置 (v5 之前编译的插件需重编); v4 = 表尾追加 `ask_paths`; v3 = 全部成员改成异步操作约定 (见 §8.0) |
| `agentxx.agent.session` | 3 | `get_share_store/add_share_store` (v4 起异步; v6 删掉 `scope` 参数, 只按 `session_id` + `ns` 读写会话自己的存储, 见 §8.1.3) + `get_session_work_dir(agent, session_id)` (会话生效工作目录: worktree 绑定优先, session_id 为空返回默认工作目录) + `is_canceled(agent, thread_id)` (advisory 查询, 权威通知仍是取消回调)。v5 = 补齐会话消息读写: 删除 `emit_message_tip` (提示消息改用写一条 `tip` 角色的展示消息), 表尾追加展示历史与 LLM 上下文的 `get/count/set/append/update` 十项 (原 `agentxx_agent_context` 表的两个成员并入这里, 该表已删除), 详见 §8.1.1。v7 = 表尾追加 `get_session_temp_dir(agent, session_id)` (会话临时目录 `{系统临时目录}/agentxx/{会话 ID}/`, 只拼路径不建目录), 基线改为 `offsetof` 该成员, 旧插件照常加载。v8 = 表尾追加会话控制七项: `list_sessions` / `focus_session` / `unfocus_session` / `submit_input` / `cancel_session` / `query_session` / `run_agent_session` (会话列表与类型筛选、关注、投递输入、取消一轮、查状态、建或续跑 agent 会话), 详见 §8.1.1; `MIN_VERSION` 与基线不变, 旧插件按 `struct_size` 不读新成员, 读取须用 `interfaceHas`。 |
| `agentxx.agent.model` | 3 | `get_config(agent)` (该 agent 的主模型及关联配置 JSON, 经 `payload` 交回)。v3 = 改成异步操作约定 (见 §8.0) |
| `agentxx.agent.prompt` | 4 | `get_prompt/set_prompt` (主程序提示词读写) + `get_tool_prompt(tool_name)` (工具提示词配置 JSON `{depict, args}`, 主程序级配置; v3 从插件框架通用表迁入)。v4 = 全部成员改成异步操作约定 (见 §8.0) |
| `agentxx.agent.resources` | 3 | `register_skill_dir/memory_file/mcp_server` (仅初始化阶段) + `get_own_resources` (冻结后不可变)。v3 = 全部成员改成异步操作约定 (登记类完成时已生效, 清单经 `payload` 交回, 见 §8.0) |
| `agentxx.agent.graph` | 3 | 执行图扩展 (v3 起全部异步, 见 §8.0): `register_node_type/unregister_node_type` (插件自定义节点类型, 注入 per-agent GraphRegistry) + `get_graph_json/get_graph_name/set_graph_json` (查看/修改主程序执行图, 默认名 `agentxx.default`; 插件加载阶段生效, 主程序构建 engine 前处理)。**图状态不含对话上下文**: `state_json` 里没有 `messages` 通道 (LLM 上下文由会话持有), 只有控制类通道与只读影子通道 `xx_messagesMeta` (条数/版本/角色分布/末尾消息摘要, 载荷与上下文大小无关); 需要上下文内容用 `agentxx.agent.session` 的 `get_llm_messages` 查询; **写 `messages` 通道没有兼容路径** —— 插件返回的 `{"channel":"messages", ...}` write 按“写入未知通道”失败, 要变更会话内容用会话运行时 (`agentxx.agent.runtime`) 的 `send_input` 或会话表的 `append_llm_messages`。**条件边用 `xx_has_tool_calls`** (agentxx 注册, 语义 = 最后一条 assistant 是否带 tool_calls; 读 `xx_messagesMeta.last_assistant_tool_calls`, 缺该通道时回退扫描 `messages` 通道), 内置 `has_tool_calls` 在新架构下恒为 false, 不要使用 |
| `agentxx.agent.agent_type` | 1 | agent 类型模板 (`agentxx_agent_run` 的 `agent_type` 取值): `register_agent_type` / `unregister_agent_type`。内置/代码注册的名字是 `agentxx.<名字>`, 插件注册必须是 `plugin.<插件名>.<名字>` (框架只校验不补前缀); 登记项属于收到引用的那个挂载, 拆挂载/禁用/卸载时自动撒销; `system_prompt` 非空时作新会话的系统提示词, 否则沿用调用会话的。详见 §8.1.4 |
| `agentxx.agent.mount` | 2 | 挂载查询 (诊断用): `list` (全部挂载摘要 JSON 数组, 每项含 agentId/agentName/workDir/language/mountSeq/plugins) + `get` (按 agentId 查单个挂载摘要, 没有该挂载时完成回调给失败)。v2 = 两个成员改成异步操作约定 (见 §8.0) |
| `agentxx.agent.runtime` | 4 | 会话运行时 (插件挂自己的根并驱动会话): `mount_root/unmount_root` (带自己的 `AgentConfig` 覆盖与插件挂载策略) + `open_channel/close_channel` (一个 sessionId 一条通道, 事件经回调投递) + `send_input/cancel/select_model/respond_interrupt` + `get_channel_state/get_context_messages/list_runtime` (只读查询) + `register_trigger/unregister_trigger/emit_event/register_timer/unregister_timer` (事件驱动)。入口用 `root_id` / `channel_id` 句柄寻址, 不带 agent 引用 —— 它看的是整个容器。v2 表尾追加后台任务四成员 (`submit/cancel/get/list_async_work`); v3 = 21 个成员全部改成异步操作约定 (见 §8.0): 句柄 id 与查询结果经 `payload` 交回 (id 是十进制文本), 不再有 `out_*` 出参, 基线重置为整表长度。`get_async_work` 对不存在或非本实例提交的任务按 `not_found` 交回。v4 = 后台任务只留工具任务, 提交规格字段随之改动 (IID 也随本次改名从旧名换成 `agentxx.agent.runtime`), 见 §19。详见 §19 |

### 8.1.2 命令表 (`agentxx.agent.control` v1)

控制面的命令表也能由插件扩展。命令与工具、能力不是一回事:

| 已有机制 | 解决什么 | 与命令的差别 |
|---|---|---|
| `agentxx.agent.tools` | 模型调用的工具 | 参数由模型生成, 成败写在工具结果里, 没有安全级别, 也不对 HTTP / MCP 暴露 |
| capability | 主程序声明、插件实现或读取的值 | 是取值点: 没有参数结构、没有错误码、没有安全级别 |
| broadcast | 单向通知 | 没有参数、没有结果 |

命令有名字、参数结构 (JSON Schema)、安全级别与统一信封, 五个出口 (HTTP `/cli`、
MCP、FFI `cli.exec`、深链接、插件 `call_command`) 共用一份定义。

| 成员 | 入参 | 完成时 `payload` |
|------|------|------------------|
| `register_command` | `AgentxxPluginCommandSpec` | 空 |
| `unregister_command` | `name` (全名或短名) | 空 |
| `call_command` | `AgentxxPluginCommandRequest` | CLI 信封 JSON |

实现分工: 三个成员在 `agent/lib/src/plugin/plugin_vtable_control.cpp` 只做参数形状校验,
命令表操作经 `PluginCommandPort` (`agentxx/plugin/plugin_command_port.h`) 转交控制面
(`agent/lib/src/control/plugin_control_port.cpp`); 控制面在 `ControlPlane::create` 时把端口
装到 `PluginManager` 上, `stop` 时取下, 插件模块不直接 include 控制面头文件。

注册规则:

- 只允许根 agent 在 `mount` 回调里注册; 在 `start` 里注册回 `ERROR_NO_AGENT` 且不产生副作用;
- 短名只允许小写字母、数字、`_` 与 `.`, 不能带 `plugin.` 前缀;
- 不能覆盖内置命令; 同一 agent 里短名重复回 `ERROR_CONFLICT`;
- 只能注销自己注册的命令, 注销别家的回 `ERROR_NOT_OWNER`;
- 插件卸载、`stop`、agent 销毁时自动撤销。

执行体两种写法:

- `execute`: 插件自己的回调 (在插件执行线程上被调用, 回调恰好一次);
- `target_json`: 把已存在的能力 (`{"kind":"capability","id":"agentxx.xxx"}`) 或广播
  (`{"kind":"broadcast","id":"plugin.<插件 id>.<频道>"}`) 直接暴露成命令, 不必写代码。

`call_command` 的来源与检查:

- 来源记为 `plugin.<插件 id>` (`source` 同时带在信封与审计里), 等同本机来源;
- 嵌套深度上限 8 (`kCommandNestingLimit`), 插件命令重入自身回 `permission_denied`;
- 取消走 `agentxx.cancel` 的 `op_cancel`;
- 远程来源调插件命令时按**真实对端地址**判定安全级别, 声明 `local` 的命令一律 `permission_denied`。

MCP 面的取舍 (工具越多模型越容易选错):

- 插件命令默认只经通用入口 `agentxx_command` 调用;
- `mcp_tool` 非 0 **且** 安全级别是 `remote_safe` 时, 才在 MCP 里单独出一个工具
  (`agentxx_plugin_<插件 id>_<短名下划线>`)。

### 8.1.1 会话消息读写 (`agentxx.agent.session`)

会话里有两份消息, 插件以前只能读到其中一份的一半; v5 把两份都做成可读可写:

| 消息 | 存在哪里 | 形态 |
|------|----------|------|
| 展示历史 (view messages) | `ViewHistory::viewWindow_` + 会话库 `view_message` 表 | `ViewMessage` JSON: `id` / `role` (user/assistant/thinking/system/tool/tip/interrupt/event) / `text` / `startTimeMs` / `durationMs` / `collapsed` / `source` + 角色专属子结构 (`tool` / `tip` / `think` / `interrupt` / `attachments`) |
| LLM 上下文 (llm messages) | `LlmContext::messages_` + 会话库 `llm_context` 表 | `ChatMessage` JSON: `role` (user/assistant/tool/system) / `content` / `tool_calls` / `tool_call_id` / `tool_name` / `tool_status` / `image_urls` / `audio_urls` / `video_urls` / `reasoning_content` / `extra` 等 |

两组各有五个成员 (全部是异步操作约定, 见 §8.0; `session_id` 必须是已加载的会话):

| 成员 | 入参 | 完成时 `payload` |
|------|------|------------------|
| `get_view_messages` / `get_llm_messages` | — | JSON 数组文本 (`get_llm_messages` 每条多一个 `id`) |
| `count_view_messages` / `count_llm_messages` | — | 十进制条数 |
| `set_view_messages` / `set_llm_messages` | `messages_json` (数组) | 分配到的 `id` 数组文本 (与入参同序) |
| `append_view_messages` / `append_llm_messages` | `messages_json` (数组) | 分配到的 `id` 数组文本 (与入参同序) |
| `update_view_messages` / `update_llm_messages` | `messages_json` (数组, 每条带 `id`) | `{"updated":N,"missing":["id",…]}` |

约定:

- **`append` 是复数**: 一次传多条, 等价于按顺序逐条写; 返回值是按同序分配的 `id`。
- **`update` 按 `id` 定位, 一次多条**: 每个元素是“整条新消息 + `id`”, 没给的字段回到默认
  值 (建议先 `get` 再改); 找不到的 `id` 不算失败, 列在 `missing` 里 (插件可能拿着已被压缩
  或改写替换掉的旧 id)。
- **`id`**: 展示历史的 `id` 由会话分配 (`msg_000001` 递增, 只用于数据库); LLM 上下文
  的 `id` (`llm_000001`) 只在**进程内稳定** —— 不写入数据库, 重启/重新加载后按加载顺序重新分配,
  插件不要把它当长期标识。
- **视觉效果一致**: 写展示历史时, 视觉为空的消息 (只有空白/零宽字符且无附件) 被丢弃, 与
  主程序自己的写入侧同一判据; 写入后立即广播增量 (`insert_message` / `update_message`)
  给已连接客户端, `set_view_messages` 是整段替换, 客户端按一次尾部同步整体重建。
- **提示消息**: 旧的 `emit_message_tip` 已删, 改用
  `{"role":"tip","text":"…","tip":{"tip_level":"info|warning|error"}}` 写一条展示消息。
- **写 LLM 上下文 = 直接改会话**: 主程序不做结构校验 (tool_calls 与 tool 结果是否配对、是否
  以 system 开头由插件自己负责); 下一轮模型调用就能看到。写入不会刷新图状态里的只读影子通道
  `xx_messagesMeta`, 下一轮节点写入时自然刷新。
- **流式输出中不能整段替换**: `set_view_messages` 在会话还有未定稿的流式段 (`ViewHistory::streamingView`
  非空) 时按失败交回, 等本轮结束再写。

#### 会话控制成员 (v8 追加)

v8 在表尾追加七个成员, 都是异步操作约定 (§8.0), 都有 `agent` 参数 (会话属于该挂载所在的根),
失败按 `PLUGINXX_OPERATOR_FAILED` 交回原因文本:

| 成员 | 入参 | 完成时 `payload` |
|------|------|------------------|
| `list_sessions` | `params_json` (空 = 默认) | 会话条目 JSON 数组文本 |
| `focus_session` / `unfocus_session` | `session_id` | 空 |
| `submit_input` | `session_id` + `input_json` | user_input 应答数据 JSON 文本 |
| `cancel_session` | `session_id` | 空 |
| `query_session` | `session_id` | 状态 JSON 对象文本 |
| `run_agent_session` | `params_json` | `{agentSessionId, content, canceled, interrupted}` |

约定:

- **`list_sessions`**: `params_json` 是 `{ "kinds":["agent","subagent"], "keyword":"",
  "beforeMs":0, "beforeId":"", "limit":0 }`; `kinds` 空或缺失 = 默认列表 (只列根会话
  `agent`), 带 `subagent` 才列派生会话; `limit` > 0 按 `beforeMs` + `beforeId` 游标分页
  (取上一页最后一条的 `lastActiveMs` / `sessionId` 当游标), `keyword` 非空按内容检索;
  条目字段与线协议会话列表一致 (sessionId / title / lastActiveMs / kind / agentType /
  creatorSessionId / storeBytes / snippet); 会话索引不兼容 (重构前的旧数据) 时按失败交回原因。
- **`focus_session` / `unfocus_session`**: 只登记关注, 不要求会话已经存在; 关注期间回收跳过该会话
  (空闲超时与 LRU 都不回收它); 重复关注幂等; 关注项归属插件实例, 插件禁用/卸载时自动清掉。
- **`submit_input`**: `input_json` 形态同 user_input 输入 (`text` / `attachments` / `model` /
  `delivery`); 应答 `payload` 是 user_input 的应答数据 (`status` 为 `started` / `queued` /
  `steered`, 另有 `delivery` 与 `itemId`); 输入被拒绝按失败交回。派生会话必须已经在运行
  (登记记录被回收、只剩会话库时按失败“agent session ... is not running”); 根会话没有运行时
  就在这个根上建一个 (会话库里有这个会话就接着跑, 没有就是新会话)。
- **`cancel_session`**: 取消当前轮, 队列置暂停 (不会自动开下一轮, 与界面上的取消一致);
  会话没有在跑的轮次时按失败交回。
- **`query_session`**: 不建运行时也不加载冷会话; 应答 `{sessionId, kind, agentType,
  state, running, queueSize, title, lastOutcome, lastError}`, 其中 `state` 取
  `running` / `interrupted` / `idle` / `not_found`, `lastOutcome` 取
  `none` / `completed` / `canceled` / `failed`; 只在会话库里的会话按 `idle` 答, 标题与
  类型取自会话库。
- **`run_agent_session`**: 参数与 `events::RequestAgentRun` 字段一一对应 (蛇式命名): `agent_session_id` /
  `agent_type` / `message` / `attachments` / `session_kind` / `enable_session_store` /
  `accept_external_input` / `messages` / `same_context_session_id` / `inherit` / `model` /
  `system_prompt` / `tools_json` / `enable_summarization` / `keep_provided_system_message` /
  `inherit_request_tools` / `tool_execution_disabled` / `plugin_mount_json` / `mcp_servers_json` /
  `skills_json` / `memory_files_json` / `rag_documents_json` / `working_directory` / `language` /
  `access_policy` / `caller_session_id`; `access_policy` 空 = 继承创建者会话, `ask` / `allow` / `deny`
  写该会话的授权策略覆盖 (非法值在创建时报错); `*_json` 字段既可以是
  JSON 文本也可以是 JSON 值; 未知字段按失败; `accept_external_input` 不能为 `false`; 与模型
  工具 `agentxx_agent_run` 共用同一份创建实现, `agent_session_id` 非空时在已有会话上续跑;
  完成回调在整轮结束后才交回, 这一轮失败按失败交回原因。
- **SDK 包装**: `agent_plugin_kit.h` 的 `PluginBase::listSessions` / `focusSession` /
  `unfocusSession` / `submitInput` / `cancelSession` / `querySession` / `runAgentSession`
  (成员函数, 逐个用 `interfaceHas` 判定后才调用, 老主程序上按失败交回)。

### 8.1.3 共享存储 (`get_share_store` / `add_share_store`)

条目地址是句柄 `命名空间:id` (见 [index.md](index.md) 的“共享存储与句柄”)。
**存储只属于会话**: 两个成员都按 `session_id` 读写那个会话的库, 不再有作用域参数。

| 参数 | 取值 | 说明 |
|------|------|------|
| `ns` | `tool` (空) / `call` / `input` / `event` / `broadcast` | 各自一套 id 数列, 从 1 开始 |
| `session_id` | 会话 id | 内容属于这个会话; 同一个 id 在不同会话里是不同内容 |

约定:

- **返回 id**: `add_share_store` 成功时 `payload` 是十进制 id; 失败 `-1` (与旧版返回值同写法);
  kit 的 `addShareStore` / `addShareStoreAsync` 直接取 `.text()` 转数字。
- **读失败算失败**: 条目不存在就按失败交回; 没有删除条目的入口。
- **没有会话库时**: 内容写进程内副本, 只保证本进程可见 (关闭持久化的场合);
  有会话库但写失败时 `add_share_store` 返回 `-1`, 不退回进程内存。
- **kit 参数位置**: `addShareStore(ctx, agent, tid, content, ns)` /
  `addShareStoreAsync(ctx, agent, tid, content, ns)`, 省略 `ns` 就是 `tool`。

### 8.1.4 agent 类型模板 (`agentxx.agent.agent_type`)

`agentxx_agent_run` 的 `agent_type` 取值来自每个 agent 一份的 `AgentTypeRegistry`
(`agentxx/agent/agent_type.h`): 构造时登记内置 `agentxx.agent_task`, 其余由代码或插件登记。

| 成员 | 入参 | 完成时 `payload` |
|------|------|------------------|
| `register_agent_type` | `AgentxxPluginAgentTypeSpec { name, depict, system_prompt }` | 空 |
| `unregister_agent_type` | `name` | 空 |

命名规则 (框架只校验、不补前缀):

- 内置 / 代码注册 (`AgentTypeRegistry::registerType`, `owner` 为空): `agentxx.<名字>`
- 插件注册: `plugin.<插件名>.<名字>`; 插件名段不限定等于本实例名, 与事件名同一套规则

约定:

- 登记项只属于收到 `agent` 引用的那个挂载: 别的 agent 看不到, 拆挂载 / 禁用 / 卸载时自动撒销;
- 同名已存在回 `ERROR_CONFLICT` (包括本插件重复登记), 名字不合法回 `ERROR_ARG`, 注销别人的回 `ERROR_NOT_OWNER`;
- `depict` 写在 `agentxx_agent_run` 参数 `agent_type` 的 enum 说明里 (每行 `` `名字`: 说明 ``);
- `system_prompt` 非空时作为新建 agent 会话的系统提示词; 空 = 沿用调用会话的系统提示词
  (内置 `agentxx.agent_task` 就是空);
- 新登记的类型立刻出现在此后生成的工具定义里 (工具定义每次模型请求重建); 已有会话不受影响。

kit 侧: `registerAgentTypeAsync` / `unregisterAgentTypeAsync` (`agent_plugin_kit.h`)。

### 8.2 通用表 (`agentxx.*`, 9 张)

表结构体、版本号与基线在插件框架的 `pluginxx/api/tables.h`, 实现由通用表分发
(`pluginxx/host/tables_impl.h` 的 C ABI 入口 → `PluginHostCore`) 给出, agent 侧与 client 侧
各提供一份; IID 由主程序定义在 `agentxx_table_ids.h` (点分 `agentxx.<表名>`), 经
`agentxx/plugin/plugin_table_ids.h` 的 `TableIds` 交给分发。广播 / 能力 / 调度 / 配置 / 日志 /
后台任务这类与业务无关的能力都在这里, 两侧同名同版本, 插件换端不用改调用。
`AgentInterfaces` 与 `ClientInterfaces` 都带 `capabilities` 字段 (同一个
`PluginxxCapabilitiesInterface`), 双端插件的两端入口都能声明 / 登记 / 调用能力。

| IID | 版本 | 能力 |
|-----|------|------|
| `agentxx.broadcasts` | 4 | 广播: `declare_broadcast` (声明频道: 缓存/发布权限/订阅补当前值/限频/scope) + `publish_broadcast` + `subscribe_broadcast(_ex)` (带流结束回调) + `read_broadcast` + `unsubscribe_broadcast` + `end_broadcast`。插件的通知面与跨端数据都走它, 见 §20。v3 = 加 `end_broadcast` 与 `subscribe_broadcast_ex` (订阅侧收 `on_end`); v4 = 7 个成员改成异步操作约定 (见 §8.0): **订阅句柄以十进制文本放在 `payload` 里交回** (插件侧用 `pluginxx::pluginxxSubscriptionFromText` 转回), `unsubscribe_broadcast` 多一个 `host` 参数 (原来只能从入参推), 基线重置为整表长度 |
| `agentxx.capabilities` | 10 | `register_capability/unregister_capability/invoke_capability/capability_info/list_capabilities` (另有 `unregister_capability_ex`; v7 删掉 `op_cancel`, 取消统一走 `agentxx.cancel`)。`invoke_capability` 带 `timeout_ms` (这一次调用的超时, `< 0` = 用声明里的值); v10 把原来的 `invoke_capability_ex` 并了回来 —— 调用只有一种入口, 不再有“成员不存在就退回旧签名”那条路。能力行按 **scope** 隔离 (同一个插件挂在多个 agent 上时各一行), 一个能力可以由多家登记实现行, 取值链按 `(priority 升序, 登记序号)` 排序后取首行 —— **功能埋点的实现行就是能力行** (见 §21.4)。v8 = 登记 / 注销 / 两道自省改成异步操作约定 (调用本来就是操作约定, 不变); 清单 JSON 与登记结论经 `payload` 交回, 未声明按 `not_declared` 失败 |
| `agentxx.scheduler` | 2 | 调度与驱动: `is_io_thread` / `sleep` / `offload` / `request_driver` / `cancel_driver` (driver ticket/wake 协议, 见 §16; 早期的 `post_to_io` 与 `op_cancel` 已删, 独立的 `coroutine_runtime` 表已并入) |
| `agentxx.plugins` | 2 | `list_plugins/get_plugin/get_own_info` (JSON; `list_plugins` 每项带 `mount_count` / `mount_agents`, 一眼看出装了但没挂到谁身上; `get_own_info` / `get_plugin` 带 `dataDir` = 本插件数据目录, 见 §6 第 7 条)。v2 = 三个成员改成异步操作约定 (清单经 `payload` 交回, `get_plugin` 找不到按 `not_found` 失败) |
| `agentxx.config` | 4 | `get_config/get_plugin_args/get_plugin_config_path/get_language/set_language` (`get_plugin_config_path` 返回 yaml `config` 规范化后的绝对路径，可指向文件/目录；`get_language/set_language` 查询或指定运行时生效语言)。v3 起不再含业务成员 (`get_tool_prompt`/`get_session_work_dir` 已分别迁到 `agentxx.agent.prompt` / `agentxx.agent.session`); v4 = 五个成员改成异步操作约定 (配置 JSON / 语言码经 `payload` 交回) |
| `agentxx.cancel` | 3 | `op_cancel` (取消一个操作句柄; 原先分散在 tools/feature 的同名成员已收拢到这里)。v3 起 `is_canceled` 迁到 `agentxx.agent.session` (会话是业务概念, 框架表只管通用取消句柄) |
| `agentxx.json` | 1 | `json_get_string/json_escape` |
| `agentxx.log` | 1 | `log(level, msg)` (0 trace .. 4 error) |
| `agentxx.tasks` | 1 | 后台任务主程序托管: `register_task/cancel_task` (kit `spawn` 自动注册; 主程序登记句柄 + 持 inflight + `notify.done` 完成通知 —— 卸载时 detachAll 统一取消 + `waitInflightZero` 精确等待, 无协程帧悬挂; `notify` 为出参, `notify.done` 可从插件任意线程回调) |

> 另一张 (不计入上面的 20 张): `agentxx.net` (v2) — `call` / `cancel`,
> HTTP / WebSocket / TCP / UDP / HTTP 服务端都转给 `utilxx::NetHub`, 详见 §22。
> v2 = `call_async` 删掉, `call` 本身改成异步操作约定 (返回受理句柄 + 完成回调),
> 所以现在**没有同步版本**: 不想收结果就传 `cb = NULL`。

> 表中"版本"列 = 表声明的 `X_VERSION`, 与 `X_MIN_VERSION` 一起构成版本对, 另有
> `X_BASELINE_SIZE` (基线字节数); 需要按 agent 区分的业务表为 v2 起 (v1 只在本进程单 agent
> 下成立, 已不再兼容), 其余表为 v1 (基线 = 完整表长)。
>
> **代次 (全局 API 版本) 与当前状态**: agent 侧现在是 **v9**、client 侧 **v9**
> (2026-11 会话消息读写) —— 插件接口表不再有"同步拿结果"的成员: 受理即返回
> `PluginxxOperatorHandle*`, 结果 (正文 / 句柄 id / 失败原因) 经 `PluginxxOperatorCallback`
> 恰好一次交回, 返回 `NULL` = 未受理 + `error_out` (见 §8.0)。client 侧连同步查询成员
> 也没有保留, 渲染回调与命令 `execute` 同样是异步约定。插件侧不需要协程的场合用
> 表调用形态之一 (`co_await *Async(...)` / `tableOpCallback`)。
> 两端需同一代头文件重编。
>
> **表 IID 变更 (共享存储只属于会话)**: `agentxx.agent.session` 的共享存储两个成员
> 删除 `scope` 参数属于改签名, 按规则重置四件套 (v1, 现在 v3); 本轮表 IID 统一改点分后,
> 旧下划线 IID (`agentxx_agent_session3` / `agentxx_agent_session2`) 不再提供, 用到共享存储
> 的插件需按新头文件重编。
> 更早的档位: v8 (2026-11 入口符号与 `create` 合并) —— `agentxx_agent_plugin_*` /
> `agentxx_client_plugin_*` 入口、`get_info` 改填表、`create` 与 `stop`/`destroy` 同一套
> 异步 "恰好一次 notify" 协议。
> 更早的档位: v7 (2026-11 表成员全改异步操作约定) —— 9 张 agent 业务表与运行时表、
> 框架通用表都不再有同步成员; SDK 只留 `co_await xxxAsync(...)` / `tableOpCallback`。
> 更早的档位: v6 (2026-11 工具结果两段上报) —— `agentxx.agent.tools` 抬到 4: 工具结果拆成
> "正文 (原样字节) + 元数据 JSON"两段, 完成通知器换成 `AgentxxPluginToolNotify`,
> 插件互调回调换成 `AgentxxPluginToolCallback` (见 §8.4)。
> 更早的档位: v5 (2026-11 迁到 `cxx_pluginxx` 0.3.0) 删旧通知表与事件表, 通知面统一成广播频道,
> 功能埋点实现行统一成能力行, client 侧删 `events` / `json` / `log` 三张表;
> v3 把通用表里的业务成员 (`get_tool_prompt` / `get_session_work_dir` /
> `is_canceled`) 迁回 `agentxx.agent.prompt` / `agentxx.agent.session`, 并把 "agent" 用词
> 泛化为 "作用域" (`PluginxxScopeRef` 参数名 `scope`, 通用根请求的 `sessionId` → `scopeKey`、
> 图节点专用字段改为主程序自定义 `extraFields`); v4 = 工具结果换代 (成败改由状态位表达)。
> 插件需与主程序同一代头文件重编 (旧插件被拒)。
>
> **业务表的 agent 级成员第一个参数是 `const PluginxxScopeRef* agent`** (挂载时下发的
> `agent_id` + 挂载序号); 传空/未知 id/过期序号时注册类返回
> `AGENTXX_RESULT_ERROR_NO_AGENT`、读句柄/计数的成员返回 `-1`, 且**不产生任何副作用**。
> 返回码全表见 **§8.3**; 四件套要求、判定规则与追加策略见 **§17**, 进程级容器与 agent
> 挂载的分工见 **§18**。

> **内置能力 (供其他插件 / 主程序侧调用)**
>
> 能力是"能力名 + JSON 载荷"的 RPC: 提供方在 `start` / `mount` 里用 kit 的
> `capability(ctx, "名", fn, opts)` 登记 (`PluginxxCapabilitySpec`: `impls` / `merge` /
> `phases` / `priority` / `timeoutMs` / `scope`), 调用方经 `agentxx.capabilities` 表的
> `invoke_capability` 调用 (直接调表成员, 包成自己的 `asio::awaitable`);
> 主程序侧查清单用 `PluginManager::capabilities()->infoJson/listJson`, 功能埋点走
> `emitPoint` / `emitPointAsync`。调用必须携带**调用方插件实例** (主程序据此
> 持有它的执行租约, 卸载等待覆盖本次调用)。FFI 的 C 接口目前没有单独的能力调用入口。
>
> **官方 id (`agentxx.agent.*` / `agentxx.client.*`) 由主程序先声明**: 清单在
> `agent/lib/include/agentxx/plugin/api/agentxx_capability_ids.h` (按端分成
> `kAgentAppCapabilities` / `kClientAppCapabilities`)。取值型功能埋点的 id 也在同一个段里
> (清单在 `agentxx_point_ids.h` 的 `kValuePoints`), 声明形状相同; 通知型功能埋点只声明
> 广播频道, 不在这里。声明形状统一是 `impls: many` + `merge: first` + 只开放 `impl` 阶段:
> 多个实现行可以并存, 第一个给出结果的生效, 后来的实现不会把前面的顶掉。插件只能给这类 id
> 登记实现行, 自己声明会被拒 (`register_capability: ... is not declared by the application`)。
> 要加一条新的官方能力, 就在那个头里加一行 —— `PluginManager` / `ClientPluginManager`
> 构造时按各自的端清单声明一遍 (`declareAppCapabilities`)。
>
> 两个管理器构造时分别调用 `setOfficialPrefix("agentxx.agent.")` /
> `setOfficialPrefix("agentxx.client.")`: 插件登记的官方能力 id 不在本端前缀下时, 框架把它
> 当作插件私有 id 补 `plugin.<id>.` 前缀。`PLUGINXX_APP_NAME` 仍保留 (主程序构建时覆盖成
> `agentxx`), 它只决定 `PLUGINXX_APP_ID` 与框架默认官方前缀 `appIdPrefix()`; 表 IID 不再经它拼出。
>
> - `agentxx.agent.system_usage` / `agentxx.client.system_usage` (`agentxx_system_monitor`):
>   读取当前系统负担的快照, `method` 不参与分支 (约定 `query`), 参数忽略。**两端都登记**: agent
>   侧实现行挂在插件 `start` 里登记 `agentxx.agent.system_usage`, client 侧在 client 入口
>   `create` 里登记 `agentxx.client.system_usage` (client 主程序构造时同样声明本端的官方能力)。
>   载荷字段 (占用为百分比, 容量为 MB):
>   - `cpu` / `cpu_cores`: CPU 占用与逻辑核心数
>   - `mem_total_mb` / `mem_used_mb` / `mem_available_mb` / `mem_percent`: 物理内存
>     **总量 / 已用 / 可用** 与占用率
>   - `gpu_count` / `gpu_peak_percent`: GPU 数量与各卡占用最大值
>   - `vram_total_mb` / `vram_used_mb` / `vram_available_mb`: 各卡显存**总量 / 已用 /
>     可用** 的合计
>   - `gpus[]`: 逐卡 `name` / `usage_percent` / `vram_source`
>     (`dedicated` / `shared` / `none`, 说明下面三项取自独立还是共享显存) /
>     `vram_total_mb` / `vram_used_mb` / `vram_available_mb`, 以及原始的两份数据
>     `dedicated_vram_{mb,used_mb,available_mb}` 与
>     `shared_vram_{mb,used_mb,available_mb}`
>   - 显存取值规则: 有独立显存用独立显存, 统一内存 GPU / 核显退回共享显存;
>     驱动不上报已用时按 0 处理 (可用量等于总量)

> **提示词段落来源 (第二期留位)**: 主程序侧的提示词加载已改为"来源注册 + 按需刷新"
> (`PromptSourceRegistry`, 见 [index.md](index.md) 架构设计第 6 小节), 内置来源
> `memory` / `skills` 走这条路径。插件目前仍只能经 `agentxx.agent.prompt` 的
> `set_prompt` 贡献提示词文本; 计划在 `agentxx.agent.prompt` 表尾追加
> `set_session_section` / `remove_session_section` / `request_refresh`, 让插件登记自己的
> 段落来源 (身份 = `(sessionId, key, owner)`, 禁用摘生效 / 卸载按 owner 撤销,
> 刷新不立即读盘、下一个请求生效)。本期未实现, 现有插件无需改动。

### 工具注册 flags (`AgentxxPluginToolSpec::flags`)

注册工具时传入的位标志决定主程序如何对待该工具的执行:

| 标志 | 含义 |
|---|---|
| `AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY` | 输出超过 `toolcallSummaryLimitOutputLength` 时自动压缩 (原文经 share_store 卸载) |
| `AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE` | **执行体可与其他并行安全工具并发执行** |
| `AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK` | **连续相同调用重复检查**: 同一 llm↔tool 链内连续同名同参调用达阈值 (`toolcallRepeatCheckThreshold`, 默认 5) 时询问用户, 确认后才继续执行 (与内置工具 `XXToolBase::repeatCallCheck` 同语义) |
| `AGENTXX_PLUGIN_TOOL_FLAG_SYNCHRONOUS_ONLY` | **只能直接调用**: 不能经 `agentxx_async_run` 放到后台 (目标为它时按参数错误拒绍) |
| `AGENTXX_PLUGIN_TOOL_FLAG_ASYNCHRONOUS_ONLY` | **只能经 `agentxx_async_run` 启动**: 模型直接调用按失败结果交回 (提示改用 `agentxx_async_run`), 不问权限也不执行 |

`AUTO_SUMMARY` 只给"输出大小无法由参数决定"的工具置位。工具自己能控制输出大小的**不要置位**:

- 自带分页参数的工具 (读多少由调用方参数决定, 例如 `agentxx_filesystem_read` 的
  `offset`/`limit`): 主程序再截断一次会与工具自身的分页重复, 摘要后的行号也会与源内容对不上;
- 自带裁剪逻辑的工具 (例如 `agentxx_execute_windows_command` / `agentxx_execute_bash_command`
  按 stdout/stderr 两路各自裁剪到 30k 字符): 主程序按整段结果压缩时, 过长的 `[StdOut]` 会把
  `[StdErr]` 一起裁进隐藏区, 模型必须读回全部才能判断 stderr 是否有内容。两路里没有输出的
  那一路写成 `[StdOut: empty]` / `[StdErr: empty]` (不再留一个空行式的段头), 模型一眼看出
  它不是被裁掉的; 事件投递文本的 `[Content: empty]` 用的是同一种写法。

`PARALLEL_SAFE` 只应给"只读、不写会话、不改插件内部共享状态"的工具置位 (文件读 / list /
glob / grep / 网络查询等); 写文件、命令执行、交互询问类工具保持不置位, 它们与同一批
tool_call 中的前后调用形成顺序屏障。并发只发生在同一条 assistant 消息声明的调用之间
(上限见 `AgentConfig::toolParallelMaxConcurrency`), 结果仍按声明的 `tool_call_id`
顺序写回会话。

`REPEAT_CALL_CHECK` 默认关闭 (未置位), 只给"模型可能以同一参数反复调用"的工具置位
(当前: `agentxx_filesystem` 的 read/list/glob/grep/write、`agentxx_planning`、
`agentxx_string_html_to_markdown`、`agentxx_get_current_datetime`); 同一 llm↔tool 交替链内
连续同名同参调用达阈值 (`AgentConfig::toolcallRepeatCheckThreshold`, 默认 5, 0 = 全局禁用)
时向用户询问, 确认后才继续执行 —— 与内置工具 `XXToolBase::repeatCallCheck` 同语义。

两个启动方式位 (`SYNCHRONOUS_ONLY` / `ASYNCHRONOUS_ONLY`): 对应内置 `XXToolBase` 的
`launchMode` 属性 (`extra["launchMode"]` 写 `both` / `synchronous_only` / `asynchronous_only`) ——
两个位都未置位 = `both`, 插件不改代码即为 `both`; 两个都置位时按 `synchronous_only` 处理。
`agentxx_agent_run` 是 `asynchronous_only`, `agentxx_async_run` 自己是 `synchronous_only`
(所以它不能被放进自己); `agentxx_agent_cancel` / `agentxx_agent_query` 与其余后台任务工具都是
`both`。JS 插件的 `registerTool` 认 `synchronousOnly` / `asynchronousOnly` 两个属性, 置位后
落到同一对标志位。

### 工具权限由工具在运行时自己查 (agentxx.agent.permission)

主程序不保存"工具 → 目标参数"的权限声明表, 也不在工具调用前做权限预检: 工具在真正
访问路径前, 自己把要访问的路径交给权限中间件判定。具体判定 (白/黑名单、
`permission.mode` 默认规则、用户"记住本次选择"、工作区隔离、会话有效授权策略) 仍由
权限中间件执行, 规则表按根 agent 共享 (派生 agent 共用创建者的权限组), 插件只报路径。

- **工具怎么查**: 单路径工具 (如 `agentxx_filesystem` 的 read / write / edit / remove /
  read_media、`agentxx_paddle_ocr` 的图片、`agentxx_ggml` 的输入输出文件) 在访问前对目标
  路径调一次 `ask_paths`; 有两个目标的工具 (move / copy) 把 `{src, dst}` 一起交过去
  (未获批准的合并成一张卡片)。结果里有任一 `DENY` 时工具返回失败 (状态位 `failed`,
  正文说明哪条路径被拒), 并提示模型换一条规则允许的路径或请用户先允许
- **路径规范化由主程序做**: 相对路径按会话生效工作目录转成绝对路径, 目录路径带尾斜杠,
  Windows 转小写; 工具只报它实际要访问的路径
- **权限表不可用时跳过检查**: 主程序未加载权限中间件 (或调用失败) 时 `ask_paths` /
  `check_paths` 返回空数组, 工具跳过检查保持原行为
- **模式/前缀参数工具的分工** (`agentxx_filesystem` 的 `glob` / `grep` / `list`):
  扫描起点 (参数 `file_patterns` 或 `path`) 由工具在扫描前调 `ask_paths` 问一次;
  模式/遍历实际产生出的每条路径必须在工具内用 `check_paths` 逐项复核后再访问或输出 ——
  否则 `**` 之类模式会绕过"针对子目录的拒绝规则"(允许 `/x/a/*` 但拒绝 `/x/a/b/c` 时,
  只检查扫描起点 `/x/a` 会放行 `b/c` 下的文件)。`list` 采用**待处理缓冲 + 满批复核**:
  条目先缓冲 (256 条/批), 批量查询后只输出"已明确允许"的条目, 因此 `limit` 只统计真正
  输出的条目 (被拒条目不会占掉额度), 且不会退化成"每个条目一次跨线程查询"。未获批准
  (`ASK`) 的条目交给 `ask_paths` 合并成一次询问 (见下), 用户允许后才输出
- **`check_paths` 语义**: 批量入参 (路径数组 + 作用域 + 会话), 出参三态
  (`DENY` 已明确拒绝 / `ALLOW` 已明确允许 / `ASK` 未获批准); 判定规则与权限询问一致
  (工作区隔离 → 配置拒绝 → 会话有效授权策略 `allow` → 规则表 → `noRuleOperator`;
  需要询问且会话有效授权策略为 `deny` 时改判拒绝),
  区别仅在于 `ASK` 不发起询问。工具侧约定: `DENY` 丢弃, `ASK` 同样不作为
  (未获批准的范围不进入结果); 空路径/规范化失败按 `ASK` 返回 (不按已批准处理)。
  任意线程可调用 (非 io 线程由主程序投递到 io 线程同步等待), 单次批量建议 ≤ 512 项
  (主程序在 io 线程执行), 主程序上限 16384; 主程序未加载权限中间件时返回非 0, 工具应
  跳过过滤 (保持原行为) 而不是把所有路径当成拒绝
- **一次性询问多条路径 (`ask_paths`)**: 与 `check_paths` 同一套判定,
  区别是 `ASK` 的路径不再丢掉, 而是去重后合并成**一次**权限询问 (一张权限卡片
  列出这批目标; 卡片最多逐条显示 20 条, 超出写 `… (+N)`, 请求本身带全部目标),
  用户应答覆盖整批: 允许的记 `ALLOW`, 拒绝或无人应答都记 `DENY` (返回里不再有
  `ASK`)。应答的 `remember` 给每个目标各注册一条规则, `allowAll` 把根默认授权
  策略切成 allow。入参 `AgentxxPluginPermissionAskPathsQuery` 比 `check_paths` 多
  `tool_name` / `arguments_json` (随询问下发, 卡片头行与中断处理链看它们)。
  单路径工具直接用它; 枚举类工具先 `check_paths` 拿三态, 再把 `ASK` 的交给
  `ask_paths` 一起问
- **询问次数**: 已命中规则的路径直接出结论, 不弹卡片; 未获批准的路径去重后合并成一次
  询问 (一次工具调用里问了哪些路径由工具自己决定, 主程序不预检)
- **`agentxx_async_run` 提交时不再预检**: 目标工具在自己的执行体里查权限, 拒绝时该次
  后台任务按工具执行失败收尾
- **kit 便捷层**: `checkPathDecisionsAsync` (原始三态) /
  `filterPathPermissionsAsync` (分批 + 同路径去重, 返回等长允许标记) /
  `askPathPermissionsAsync` (未获批准的合并成一次询问; 权限表不可用或调用失败时
  返回空数组, 调用方按原行为跳过检查), 作用域取值 `PermissionScope::Read` /
  `PermissionScope::Write`。v5 起删掉声明侧 `registerReadPathPermission` /
  `registerWritePathPermission` / `registerToolPermission`；JS SDK 同组的
  `checkPaths` / `filterPaths` / `askPaths` 见 §12

### 工具结果状态与参数检查约定 (状态位 + 正文)

工具的成败由返回值里的状态位表达, 正文只给模型读 (2026-11 重构):

- **返回 `agentxx::util::ToolResult{text, status}`** (`agent/lib/include/agentxx/util/tool_result.h`):
  - `status` = `ok` / `failed` / `interrupted` / `canceled` —— 调用成败**只看它**;
  - `text` 只写正文 (成功的结果内容 / 失败的**错误内容**), **不要**写 `[Error: ...]` 前缀,
    也不要返回 `{"error": "..."}` 这类结构: 排版由执行层统一做, 调用方 (含模型)
    只看状态位, 混进正文里的标记只会让人误判。
- **参数检查失败抛 `std::invalid_argument`** (消息写清是哪个参数、什么原因, 例如
  ``Arg `path` is empty``); 运行期/内部错误 (环境缺失、命令执行失败、上下文不可用)
  抛 `std::runtime_error`。执行层 (`lib/src/nodes/toolcall.cpp`) 捕获这两类异常并换算成
  `ToolResult::fail(<what>)`; 取消路径抛取消异常 (`neograph::graph::CanceledException`;
  插件侧抛 `pluginxx::CanceledException`, 由 SDK 边界转换为 CANCELED)。
- **格式化的唯一实现**: `agentxx::util::toolResultTextForModel(const ToolResult&)` ——
  只有 `failed` 会被套上 `[Error: <text>]` (多行时首行 `[Error]` 后接原文);
  `canceled` / `interrupted` 没有正文时补 `[Canceled]` / `[Interrupt]` 占位; `ok` 原样传递。
  工具实现**不要**调它。
- **插件侧写法**: 在工具回调里直接 `throw`, 或返回 `ToolResult`. 工具体既接受 `std::string` (成功) 也接受 `ToolResult`;
  抛出的异常在 SDK 边界变成 `PLUGINXX_OPERATOR_FAILED` (取消上报 `PLUGINXX_OPERATOR_CANCELED`),
  主程序 `awaitPluginOpResult` 收到状态与载荷后直接给出 `ToolResult` ——
  **不再以异常形式抛给调用方**。JS 插件可以在结果对象里写 `{status, text}`。
- **状态位的下发**: 随展示消息 (`ViewMessage::ToolData::status`, 写在 tool 行的
  `update_message` 里) 下发 —— 客户端 (TUI/CLI) 只看该字段, 不再解析结果文本。来源: 工具返回的状态 /
  执行期异常 / 工具不存在 / 参数非法 / 权限拒绝 / 重复调用被拒 / 插件失败终态。
- **例外 (属正常结果)**: 无匹配、空结果、查询目标不存在之类"调用成功但没有内容"的情况
  按 `ok` 返回 (如 `No match found`); 权限拒绝由框架提前给出 `failed` + 可读原因
  (`permission denied[: reason]`), 工具无需处理。
- 内置工具 (`lib/src/tools`) 与内置插件 (`agent/plugins/*`) 已按该约定改造 (2026-11):
  插件里的 `*_impl.h` 直接返回 `ToolResult`, 不再自己拼 `[Error] ` 前缀。

### 8.3 返回码 (`agentxx_result.h`)

业务表 (agent 侧 `agentxx.agent.*` / client 侧 `agentxx.client.*`) 的入口一律回
`agentxx/lib/include/agentxx/plugin/api/agentxx_result.h` 的码表:

| 码 | 值 | 含义 | 名称 (`resultName`) |
|----|----|------|--------------------|
| `AGENTXX_RESULT_OK` | 0 | 成功 (= `PLUGINXX_RESULT_OK`) | `ok` |
| `AGENTXX_RESULT_ERROR_ARG` | -5000 | 参数非法 (缺字段 / 类型不对 / 值超范围 / 必需出参为空) | `invalid_argument` |
| `AGENTXX_RESULT_ERROR_JSON` | -5001 | 传入的 JSON 解析失败或形状不对 | `invalid_json` |
| `AGENTXX_RESULT_ERROR_STATE` | -5002 | 当前状态不允许 (挂载已拆 / 插件已禁用 / 已经做过) | `invalid_state` |
| `AGENTXX_RESULT_ERROR_NOT_FOUND` | -5003 | 目标不存在 (工具 / 频道 / 会话 / 面板 / 资源) | `not_found` |
| `AGENTXX_RESULT_ERROR_NO_AGENT` | -5004 | agent 引用无效 (空 / 未知 id / 过期挂载序号) | `invalid_agent` |
| `AGENTXX_RESULT_ERROR_NOT_OWNER` | -5005 | 目标不属于本实例或本次挂载 (别人的工具 / 图定义占用者不是自己) | `not_owner` |
| `AGENTXX_RESULT_ERROR_CONFLICT` | -5006 | 同名目标已存在 (重复注册) | `conflict` |
| `AGENTXX_RESULT_ERROR_LIMIT` | -5007 | 超出上限 (预算 / 条数 / 字节数 / 批量大小) | `limit_exceeded` |
| `AGENTXX_RESULT_ERROR_UNSUPPORTED` | -5008 | 本主程序没提供这项能力 (老版本 / 未加载对应中间件) | `unsupported` |
| `AGENTXX_RESULT_ERROR_FAILED` | -5009 | 操作本身失败 (写盘 / 下发对端 / 资源加载) | `failed` |
| `AGENTXX_RESULT_ERROR_INTERNAL` | -5010 | 主程序内部错误 (不该发生; 边界处捕获的异常也归它) | `internal` |

规则:

- **段位**: 整个段在 `pluginxx/api/result.h` 约定给应用的 `-5000 ~ -9999` 里;
  框架通用表 (`agentxx.*`) 与 `agentxx.net` 仍用 `PLUGINXX_RESULT_*`, 不要混用;
- **不写数字**: 插件侧只写宏名, 判定用 `== AGENTXX_RESULT_OK` / `!= AGENTXX_RESULT_OK`,
  需要拼文本时用 `agentxx::plugin::resultName(code)`; 不存在旧名别名 (`-1` / `-2` 那代已删);
- **句柄与计数不是返回码**: 返回 id (通道 / 触发器 / 定时器 / 共享存储条目) 的成员失败给 `-1`,
  返回条数的成员失败给 `0` 或 `-1` —— 以各成员注释为准, 不要拿它们与码表比较;
- **0/1 查询**: `is_canceled` / `is_visible` 一类只给真假, 不是返回码;
- **框架生命周期入口** (`create` / `start` / `stop` / 挂载事务) 仍是 "0 = 成功, 非 0 = 失败",
  主程序只判非 0 并记日志, 具体码不参与分支;
- 新增码只在业务表的语义确实不重合时加, 优先复用上表。

### 8.4 工具结果的两段上报 (`AgentxxPluginToolNotify`)

工具结果拆成两段传 (`agentxx.agent.tools` v4):

| 段 | 内容 | 约定 |
|----|------|------|
| `result` | 给模型/用户读的正文 (`ToolResult.text`) | **原样字节**, 允许非 UTF-8 (本地代码页的命令行输出等) |
| `payload` | 正文以外的结构化元数据 (JSON 对象) | 目前是多模态附件 `{"attachments":[…]}`; 没有元数据就传空, 不产生解析开销 |

为什么不用一个 `{text, attachments}` 信封: 正文进 JSON 就必须是合法 UTF-8 —— 本地代码页
的字节会被换成 U+FFFD, 主程序再也做不了编码探测与无损转码; 而且几百 KB 的正文每次转义/反转义
都是整份内存与 CPU。现在主程序收到 `result` 后按需做一次 `autoConvertToUtf8`
(只在"含非 ASCII 且不是合法 UTF-8"时执行); 转换失败时把非法字节换成 U+FFFD (`utf8Repair`),
保证进模型请求的文本合法。各层的分工见
[implementation-notes.md](implementation-notes.md) §11。

完成通知器有三个入口 (三选一, 恰好调一次; 后两个是给 SDK 在"只有一段可用"的位置用的,
普通插件只用 `done`):

| 入口 | 签名 | 用途 |
|------|------|------|
| `done` | `(host_ud, status, result, payload)` | 常规用法 |
| `done_text` | `(host_ud, status, result)` | 业务体只给正文 (无元数据) |
| `done_frame` | `(host_ud, status, frame)` | `toolAsync` 注册的工具: SDK 在插件侧把两段拼成帧 |

后两个的签名与 `PluginxxOperatorNotify.done` 完全一致, 所以能整接插给插件框架的协程根
(那里只传一段字符串)。**插件不引用主程序符号** (插件不链接 libagentxx), 三个入口的
函数指针都由主程序写进通知器里。

帧是 `agentxx/plugin/tool_result_frame.h` 的两段长度前缀裸字节
(`[uint32 正文长][uint32 元数据长][正文][元数据]`), **不是 JSON**: 只在本进程内
(SDK ↔ 主程序) 流转, 对插件作者透明。

SDK 侧对应关系: 工具实现体返回 `agentxx::util::ToolResult` 时,
`metadataPayloadJson()` 产出元数据、`text` 就是正文; 插件互调要拿完整结果 (含附件)
用 `co_await callToolResultAsync(...)` 返回 `ToolResult`, 只要正文继续用 `callToolAsync`。

---

## 9. Client 侧接口表一览

client 侧共 17 张表: 9 张**框架通用表** (与 agent 侧同一套: log / json /
config / plugins / broadcasts / capabilities / scheduler / tasks /
cancel) + 1 张**网络表** `agentxx.net` (两侧都提供) + 7 张业务表
(共享的声明式界面表 `agentxx.client.ui_content` 加 `agentxx.client.*` 六张)。

| IID | 版本 | 能力 |
|-----|------|------|
| `agentxx.client.ui_content` | 4 | 声明式界面, 与其它应用共用插件框架的 `PluginxxUiInterface`: `register_entry/unregister_entry/list_entries`, `register_content/unregister_content/push_content/list_contents/update_slot`, `define_slot/undefine_slot/list_slots`, `notify` (通知, 等价 toast)。插槽与广播见 §9.6 |
| `agentxx.client.ui` | 6 | `register_command/unregister_command`, `show_toast`, `update_tool_decor(tool_call_id, decor_json)`, `bind_action_handler/unbind_action_handler`, `open_overlay/close_overlay`; v4 删除工具行回调 `register_tool_renderer/unregister_tool_renderer` (工具行只走 `tool` 插槽的内容); v5 删除状态栏项 / 侧边栏面板 / Info 段落的九个成员与三个句柄类型 (`status` / `panel` / `info` 三处只走插槽上的内容); v6 声明式界面 (声明项 / 内容 / 插件自建插槽) 移到共享表 `agentxx.client.ui_content` |
| `agentxx.client.session` | 2 | `get_client_state` (快照 JSON), `send_user_input`, `request_cancel` |
| `agentxx.client.wire` | 2 | `send_plugin_data(topic, json)` → 服务端原样发到 agent 总线的同一个主题 (topic 必须是全名 `agentxx.client.plugin.<名字>.<事件>`, 不限定插件名) |
| `agentxx.client.self` | 2 | `get_own_info/get_plugin_args/get_plugin_config_path` (后者返回 yaml `config` 规范化后的绝对路径) |
| `agentxx.client.timer` | 2 | 一次性/周期定时器与区域可见性查询 (暂停策略见 §9.5) |
| `agentxx.client.keybind` | 2 | 全局快捷键注册/注销/列表 (键位规范与优先级见 §9.6) |

**七张表全部是异步操作约定 (v2)**: 成员返回 `PluginxxOperatorHandle*` (**已受理**),
结果经 `cb(ud, status, payload)` 恰好一次交回 (在**插件执行线程**上, client 侧由
`ClientPluginManager` 首次加载插件时自动起, 见 §15.3); 返回 `NULL` = 未受理 (原因写
`error_out`)。查询类的结果在 `payload`、句柄类的 `payload` 是进程内地址的十进制文本
(`agentxx/plugin/api/client_handle.h` 的 `clientHandleFromText`)。client 侧**没有**保留的
同步成员 (连 `is_visible` 这类查询也走异步); 不关心结果时 `cb` 传 `NULL` 即可。
渲染回调 (`collapsed_fn` / `expanded_fn`) 与命令 `execute` 同样是异步约定 ——
回调可立即 `notify->done` (= 同步完成), 也可稍后交回。插件侧按“要不要结果”选三种写法
(见下表), 入参都是借用视图, 主程序投递前必按值拷贝。

| 场景 | 写法 |
|------|------|
| 只要提交, 不要结果 (推一份内容、overlay、装饰、退订) | `clientTableCall(...)`、`Content::publish` (推内容并记住这一份) 或 `ClientPluginBase` 的 `showOverlay` 一类方法 (提交即返回, 任何线程都不等) |
| 要结果, 且在协程里 (start 事务、spawn 出来的任务) | `co_await clientTableOpAsync(ctx, ...)`, 句柄用 `clientHandleOf<T>(res)` 取 |
| 要结果, 但不在协程里 | 写成回调形态 `tableOpCallback(...)`; 没有同步入口 |

> **没有同步入口**: `clientTableOp` / `clientTableText` / `clientTableHandle` 已删除 (插件
> 线程与 client io 线程是两条线程, 在那里等结果就是让插件自己停住)。`boundaries` 规则
> 禁止这些名字回到插件源码。
>
> 展示位置就是声明项 + 内容: 注册在 `start` 事务里
> (`co_await clientRegisterContentAsync`), 之后算好一份就 `Content::publish` 一份。
> 三个句柄类型的成员与 kit 的旧包装 (`setPanelItems` / `setStatusText` / `PanelWriter` /
> `ensureInfoSection` 一族) 在 v5 一并删除, 不再有第二套写法。

**客户端事件走广播频道, 不再有事件表** (原来的 `agentxx.client.events` /
`agentxx.client.json` / `agentxx.client.log` 已删除, 后两者改用通用表
`agentxx.json` / `agentxx.log`)。频道由主程序启动时声明, 插件订阅即可
(不需要先 `declare_broadcast`), 完整清单见
`agentxx/plugin/api/agentxx_broadcast_ids.h`:

| 频道 | cache | 载荷 |
|------|-------|------|
| `agentxx.client.session.id` | latest | 当前会话 id 字符串，界面绑定直接取，不再包一层对象 |
| `agentxx.client.model.name` | latest | 当前模型名字符串，空串表示还没从服务端拿到模型信息 |
| `agentxx.client.ui.theme` | latest | 当前界面主题：`dark` / `light`，设置里切主题后重发 |
| `agentxx.client.ready` | latest | `{"interfaces":[...],"sessionId":"…"}` |
| `agentxx.client.state` | latest | `{"sessionId","connState","startupProgress"}` |
| `agentxx.client.session_switch` | latest | `{"sessionId"}` |
| `agentxx.client.regions` | latest | `{"regions":[{"id","w","h","visible"}]}` |
| `agentxx.client.user_input` | none | `{"sessionId","text"}` |
| `agentxx.client.delta` | none | 流式增量 (同 wire delta 的 JSON) |
| `agentxx.client.turn_end` | none | `{"sessionId","hasError","interrupted",…}` |
| `agentxx.client.plugin.<插件名>.<事件>` | none | 跨端插件数据 (上行/下行同一个名字, 两端都能发) |

跨端数据的方向: 上行由插件经 `agentxx.client.wire` 的 `send_plugin_data` 发出 (主程序
原样交给服务端); 下行由服务端把 `WirePluginData` 交给 client 端点, 主程序把 `data` 原样
发布到同名的 `plugin.<插件名>.<事件>` 频道 —— 对端插件订阅那个频道就能收到。

**版本约定**: 表自身 `version` 恒为 1 (表结构未变)。新增展示能力优先走**数据层**
(新组件 kind / 新字段) 或**新增接口表**; 确实要往 `agentxx.client.ui` 表里加成员时,
只能追加在表尾, 并按 §17 的追加策略做 (`BASELINE_SIZE` 不变 + `interfaceHas` 判定)。

清单声明层约定 (`plugin.yaml` 的 `interfaces.require/optional`, 按前缀归属侧):

- client 侧应声明**细粒度能力名** (`agentxx.client.msg_decor` / `...panel` / `...toast`
  等, 各自映射到 ui 表的非空成员), 主程序据此判断插件功能是否可用; 未实现的预留名
  一律视为"主程序不支持" (保守失败)
- `agentxx.client.ui_content` (声明式界面表 IID) 表示**表整体**: 只有覆盖表内全部子能力的主程序才声明
  它 (TUI); 插件声明表整体等价于"需要全部子能力", 子能力不全的主程序 (CLI) 不声明,
  按缺失处理 (`optional` 告警 / `require` 跳过加载)。只用到工具行内容 / 工具装饰的插件
  应声明 `agentxx.client.msg_decor`, 不要声明整张表
- `agentxx.client.ui` 从 v6 起只剩命令 / toast / 工具装饰 / 动作回调 / overlay;
  声明式界面 (声明项 / 内容 / 插件自建插槽) 在 `agentxx.client.ui_content` 上
- 展示扩展表另有细粒度能力名用于"组件集合"判断 (与表成员无关, 只作能力协商用):
  `agentxx.client.components` = 主程序能渲染 `agentxx.ui.item` 全部组件 (含表格/树/图表/
  容器), `agentxx.client.form` = 主程序支持插件表单 (控件 + 提交回传),
  `agentxx.client.layout` = 主程序会上报展示区域尺寸 (事件 + 快照)。插件在
  `get_client_state().interfaces` 里查这些名字决定推送"新组件"还是降级为旧 kind;
  老主程序不认识这些名字 → 插件降级, 不报错、不静默丢内容。
- agent 侧依赖按 `agentxx.agent.<表名>` 写 (`agentxx.agent.tools` / `.config` /
  `.capabilities` / `.cancel` …), 与本项目既有清单一致。通用表 (log / json / config /
  plugins / broadcasts / scheduler / tasks / cancel / capabilities) 两侧都由插件框架
  提供, 但清单里的名字仍要带侧前缀: 不带 `agentxx.agent.` / `agentxx.client.` 前缀的
  名字会被两侧一起核对, 而 client 主程序的支持集只有 `agentxx.client.*` 能力名,
  写成 `agentxx.agent.config` 之类（不是真实能力名）会在加载时被报成"不支持的可选接口"；
  通用表本身的 IID 是点分的 `agentxx.<表名>`（如 `agentxx.config`），与清单里的能力名是两回事。

### 9.1 客户端 UI 组件描述：界面描述层 `cxx_pluginxx_ui`

状态栏 / 面板 / Info 段落的内容 (`push_content` / 生成结果)、工具行内容、工具装饰 (`update_tool_decor`)、
自定义 overlay (`open_overlay(CUSTOM)` 的 payload) 与中断描述的
内容块都使用同一套组件描述：**界面描述层 `cxx_pluginxx_ui`**，命名空间是 `pluginxx::ui`，
本项目里也可写 `agentxx::ui`。文档形态是 `{title, blocks:[…]}` 或裸块数组
(`{"blocks":[…]}` 包装等价)，每项一个组件。

- 组件全集、字段、枚举与适配规则：库生成的 `docs/ui-schema.md`；
- 本项目的分层、能力段、kit 与 **GUI 接入指引**：[ui-layer.md](ui-layer.md)。

本项目 (TUI) 实际支持的组件，见 `ui_components.cpp` 的 `kTuiBlockNames`:
`Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` / `Expanded` / `Spacer` /
`SizedBox` / `Padding` / `Align` / `Collapse` / `Spinner` / `KV` / `Table` / `Tree` / `Progress` /
`Badge` / `Control` / `Markdown` / `Icon` / `Sparkline` / `ListViewBase` / `ListView` /
`agentxx.Diff` / `agentxx.Diagram`。后两个是本客户端的专属块，见 [ui-layer.md](ui-layer.md) §2.1。
本端没实现的可选块，`Stack` / `Image` / `ThemeScope` / `UISlot` / `musicxx.Shader`，
**不列进去**，由适配自动降级：`Stack` → 最后一个子节点、`Image` → `alt` 文本、
`ThemeScope` → 展开子节点、`UISlot` → 跳过、专属块 → 跳过。

列表块 `ListViewBase` / `ListView` 在终端的形态，详见 [ui-layer.md](ui-layer.md) §2:

- `items` 里一项一行，网格里是一格，点它派发该项的 `action`，没写就用 `itemAction`，
  参数里额外带 `index` 与 `itemId`，后者等于该项的 `id`；
- `layout` = `list` / `grid` / `multiList` / `auto`；`variant` 取 `card` 带边框或 `plain`；
- `menu` 是列表上方的一排按钮；`itemMenu` 只在 `selected` 的项下面展开；
  编辑/加删/定位/刷新/加载更多是列表下方的一排按钮，声明了才出现；
- 封面 `image` / 图标 `icon` 终端不画；`height` 限高，超出补一行 “还有 N 项”。

写法要点，完整字段见库文档:

- 文本：`text`，`TextValue` 是字符串或 `{key, fallback, args}`；`type` 取 `body`/`caption`/`title`；
  `color` 是语义色，旧名 `tone` 已被库删除；还有 `bold` / `dim` / `mono` / `wrap` / `maxLines` /
  `align` / `action`；
- 尺寸：**一个数值单位 u**，GUI 1u = 1 逻辑像素，终端按能力段的 `cell` 换算成列/行；
  另有 `{"percent": n}` 与 `"auto"`；`padding` / `margin` 用 `Edges`，取数值、`{horizontal,vertical}`
  或单边对象，不允许负值；
- 单内容容器 `Block` / `Collapse` / `Expanded` / `SizedBox` / `Padding` / `Align` / `ThemeScope`：
  子块字段是 `child`，放一个对象，多块内容包一层 `Column`；旧写法的 `children` 会被当未知字段忽略；
- 按钮：`variant` = `normal` / `full` / `simple`，选中态 `highlight`，高度 `size`，
  `label` 可省，此时是纯图标按钮，终端用 `glyph` 当文字；
- 布局：`Row` / `Column` 的 `main` 与 `cross`，`main` 可取 `spaceBetween`；`Expanded` / `Spacer` 的 `flex`；
- 动作：字符串短写 = `call`；对象形式 `{"kind":"call"|"route"|"none", …}`，
  旧名 `dispatch` / `command` 已被库删除，写了也当 `none`；
- 进行中：`Spinner` 是单独的加载动画，字段有 `active` / `intervalMs` / `color`；`Collapse.loading`
  为真时行首的 `+` / `-` 换成加载动画。帧由客户端推进，90ms 一帧，插件只说“是否在运行”；
- 属性绑定：内容可带 `broadcasts`，是名字到广播 id 的映射，属性值写成 `{"$bind": "<表达式>"}`；
  插件发广播后客户端自动重新求值并重画，不必重发界面 JSON。内容 / 弹窗 / 工具装饰 /
  工具行四种界面同一套写法，写法与表达式见 [ui-layer.md](ui-layer.md) §8。

约束与降级:

- 解析规模**不设上限**，早期版本的嵌套深度/元素数/表格行列/文本字节点数等限制已移除；
  只有结构性错误，即 JSON 非法、字段类型不符、组件不认识，才按规则跳过或降级
- **单条描述体积上限 1 MiB** (`agentxx::plugin::kUiJsonMaxBytes`): 面板/Info/状态栏/
  装饰/overlay/工具渲染结果的入口在越界时**拒绝整条更新** (返回非 0) 并记日志 ——
  注册表保持上一次成功内容, 不会留下半截状态
- 注册表条目带结果版本 `rev` (面板/Info/状态栏每次成功更新递增; 工具装饰与工具渲染
  缓存同理), 供缓存 key 与诊断使用
- 未知 kind: 渲染 `fallback` 文本 (无 `fallback` 则跳过)；插件推送新组件时应带 `fallback`,
  并按 `get_client_state().ui` 的能力段判断主程序支持哪些组件
- **适配**: 客户端在渲染前统一调用库的 `adapt(caps)`，由 `ui_components.cpp` 的 `adaptItems` 实现，
  结果只含本客户端声明支持的组件，最多降到 `Text`；渲染层不写"我不支持谁"的判断
- 行式前端 (CLI / 日志 / FFI 文本主程序) 走库的 `plainText`: 表格转列对齐文本、
  树转连接线前缀、趋势图转块字符 + 末值、`Progress` 转 `[####----] 72%`, 控件转
  "标签: 候选项/值 (形态)"；`Gap` 与 `Padding` 的左留白都保留，缩进折算成列；
  中断描述里的扩展组件块同样经该路径输出
- 中断描述与组件层之间只有一份映射: `agentxx::middleware::itemOf(block)` /
  `blockOf(item)`(+ `preset::blocksOf(ui)` 用构建器拼中断块), 中断的域内词汇
  (`text`/`markdown`/`diff`/`separator`/`gap`/`control`/`submit`) 与描述层词汇
  (`Text`/`Diff`/…) 的转换都在这两个函数里，新增组件不必改中断层
- 插件构建组件树不必手写 JSON: 描述层的构建器 (`pluginxx::ui::build`) 与 kit
  (基础 `pluginxx::ui::kit` + 本项目扩展 kit `agentxx::ui::kit`) 只加载不给逻辑;
  组件树经 `Content::publish(ClientPluginBase::blocksJson(items))` 推给主程序,
  overlay / 工具装饰用 `showItemsOverlay` / `setToolDecor`:

  ```c++
  using namespace pluginxx::ui;
  std::vector<ItemPtr> items;
  items.push_back(build::title("System"));
  items.push_back(agentxx::ui::kit::sessionStats({{"columns", columns}, {"rows", rows}}));
  items.push_back(agentxx::ui::kit::toolCallRow({{"name", "grep"},
                                                 {"depict", "在 src 下搜索 TODO"},
                                                 {"status", "完成"},
                                                 {"statusColor", "success"}},
                                                ctx.kitEnv()));
  ctx.panelContent->publish(ClientPluginBase::blocksJson(items));
  ```

- `ClientPluginBase` 继承 `pluginxx::PluginBaseT<ClientInterfaces>`，因此插件能拿到
  协程驱动 `ctx.bridge()` / `ctx.spawn(...)`。`start` 里的注册事务写成协程：
  `finishLater(notify)` + `ctx.spawn(...)` + 逐条 `co_await clientTableOpAsync(ctx, ...)`，
  全部成功才 `later.ok()`。`example_plugin` / `agentxx_filesystem` /
  `agentxx_system_monitor` / `agentxx_codegraph` / `agentxx_chatbot` 的 client start 都是
  这么写的；频道回调里的展示更新走提交即返回助手，见 §9 的三种写法表。


### 9.2 控件与结果回传：本项目的域内约定

- 控件是描述层的 `Control`，形态取 `buttons`/`select`/`checkbox`/`switch`/`text`/`number`/`password`，
  面板 / Info 段落 / 自定义 overlay / 工具装饰里都能放；
  **控件状态由主程序维护**，包括值、勾选、选中项、校验提示与焦点，插件代码不进入 UI 线程。
- **值变化即派发**：勾选、输入完成、候选项点击都会派发控件自己的 `action`，
  客户端把 `{id, value}` 合并进参数，插件写的 `args` 保留；需要"一组值一起提交"时，
  用下面的域内约定，描述层本身不提供表单提交语义。
- 结果经既有的动作通道回传，即 `bind_action_handler` 绑定的回调：
  - 提交：`action_id = "__submit"`，`action_args = {"values": {控件 id: 值}}`
    (checkbox/switch→布尔 / select|buttons→候选项 `value` / number→数值 /
    text|password→字符串; password 的明文只出现在提交值里, 界面上始终打码)
  - 取消：`action_id = "__cancel"`，无参数
  - 点击候选项即提交，由域内上下文的 `UiRenderCtx::commitOnPick` 提供：`action_id = 控件 id`，参数同上
- 交互：点击控件即聚焦，字符键进入输入框；`Tab`/`Shift+Tab` 在控件间移动，
  `Esc` 释放焦点，回车提交；数值控件提交前校验 `min/max/integer`，失败时显示提示且不提交
- 键盘：焦点控件上的按键，面板 / Info / overlay 与中断表单完全一致：
  - `buttons`：`←`/`→` 循环切换选中项；`select`：`↑`/`↓` 移动选中项；
    `number`：`↑`/`↓` 按 `step` 步进，受 `min`/`max` 约束；`checkbox`：空格翻转
  - 输入框，`text`/`number`/`password` 三种：首次输入替换缺省值，`Backspace` 删除一个字符，
    `Delete` 清空；数值框只接受数字与小数点/正负号，其余按键处理但不改动；
    密码框与文本框行为一致，只是显示成圆点，`help` 仍作为空值时的占位说明
- 中断表单 `interrupt_ui.h` 使用同一套控件语义与外观，只是结果去向不同：
  回传中断结果 `{"values":{...}}`，由 agent 侧中间件处理。描述里的控件与提交行
  由 `ui_components` 渲染，标签/说明的 i18n 键在转换时解析，点击/键盘/校验/取值
  全部复用同一实现；命中为"行元素框 + 行内区域"两级判定。提交行缺省文案沿用中断词表
  `确认` / `✕`，与插件表单的 `提交` / `取消` 区分

### 9.3 通用 overlay (`open_overlay`)

- `kind` (C 结构字段 `AgentxxOverlaySpec.kind`, 取值为 `AgentxxOverlayType`):
  `MERMAID` (payload = mermaid 源码) / `TEXT` (payload = 原文, `options.markdown`
  控制是否按 markdown 渲染) / `DIFF` (payload = 见下) /
  `CUSTOM` (payload = 界面文档 `{"broadcasts"?, "data"?, "blocks":[...]}`, 见 9.1)。
  前三种的 payload 是文本, 不支持绑定; 只有 `CUSTOM` 会求值并就地更新。
- `DIFF` payload = JSON, 支持**单段与多段** (一段 = 一次替换):

  | 写法 | payload | 说明 |
  |---|---|---|
  | 多段 | `{"path":"a.cpp","edits":[{"old_str":"..","new_str":".."}, ...]}` | 每段各渲染一份逐行差异, 段间一条分隔, 路径只在首段展示 |
  | 单段 | `{"path":"a.cpp","edits":[{"old_str":"..","new_str":".."}]}` | 一项的数组 |
  | `edits` 单对象 | `{"path":"a.cpp","edits":{"old_str":"..","new_str":".."}}` | 少写一层数组的形态, 与单段等价 |
  | 裸数组 | `[{"old_str":"..","new_str":".."}, ...]` | 无文件路径的多段 |
  - 段内缺 `old_str`/`new_str` 按空串 (删除 / 纯新增那一侧); 两侧都为空的段跳过
  - 顶层 `old_str`/`new_str` 不再读 (旧写法已删)
  - 段落形态两种都认的原因: 界面描述层是**公开的组件约定**, 插件可以直接构建
    `DIFF` 载荷 (不必来自工具参数), 主程序不能只认其中一种; 而工具参数本身在
    写展示历史前已按 schema 自愈 (`ToolRegistry::parametersOf` + `util::autoFixToolArgsTypes`),
     `edits` 传成单个对象时渲染器拿到的是数组
  - SDK 便捷方法: `ClientPluginBase::showDiffOverlay(title, path, segments)`
    (段一律放在 `edits` 数组里下发; 空列表打开"无变化"的 diff)
- `options_json` (C 字段名; 文档与 JSON 里叫 `options`, 原名 `extra_json`) 是**通用界面选项**
  (数据层, 老主程序忽略未知键; 目前只有弹窗用到):

  | 键 | 取值 | 说明 |
  |---|---|---|
  | `size` | `auto` / `compact` / `normal`(缺省) / `large` / `full` | 预设占屏比例 |
  | `width_frac` / `height_frac` | 0~1 | 显式比例, 与 `size` 同时给出时以它为准 |
  | `footer` | 布尔 (缺省 true) | 是否显示底栏提示 |
  | `scroll` | 布尔 (缺省 true) | `false` 表示内容不需滚动 (隐藏滚动提示) |
  | `stack` | 布尔 (缺省 false) | 已有 overlay/核心弹窗时: `false` 替换 (last-wins), `true` 保留现有并丢弃本次 |

- `CUSTOM` 载荷里还能写 `broadcasts` (名字 → 广播 id) 与 `data` (这份弹窗自己的常量,
  求值时是 `scope:agentxx.data`, 表达式里写 `data.…`); 广播变化时主程序就地重算并把新文档交给界面,
  **弹窗不重建**:
  滚动位置、折叠状态、表单里已输入的值都保留。弹窗已被关掉/被别的弹窗顶掉时不再更新。
  每次重算结果带一个递增的 `rev` (打开时从 1 算起, 结果没变不递增), 界面只换比已显示的
  新版本, 晚到的旧内容直接丢掉。

- 在 overlay 里可以放控件与提交行 (见 9.2): 点击/键盘由主程序的表单状态处理, 提交经
  动作通道回传 `__submit`, 取消回传 `__cancel` (owner 固定 `__overlay`, 由实例级
  动作绑定接住)。

### 9.4 展示区域尺寸通知

面板与 Info 段落由主程序布局, 插件默认拿不到可用宽度。主程序 (声明能力名
`agentxx.client.layout`) 提供两件套:

- **广播 `agentxx.client.regions`**: 载荷
  `{"regions":[{"id":"<面板/段落 id>","w":60,"h":20,"visible":true}]}`
  - 首次布局完成、终端尺寸变化、侧边栏宽度拖拽、面板激活/打开时发布
  - 仅在数值变化时发布 (每帧上报会自然合并), 发布到 client io 线程执行
  - 界面里绑定它就能在尺寸变化时就地写字 (见 ui-layer.md §8)
- **快照查询**: `get_client_state().regions` 与 SDK
  `ClientPluginBase::regionSize(regionId)` (返回 `{width, height}`; 未上报为 0)

### 9.5 定时器 (`agentxx.client.timer`)

插件不能自己起线程/定时器 (`agentxx.agent.scheduler` 的 sleep 只在 agent 侧);
client 侧需要"每隔一段时间刷新面板"时用本表 (能力名
`agentxx.client.timer`, 表 IID 同名):

```c
typedef struct AgentxxClientTimerInterface {
    int32_t  version; uint32_t struct_size;
    AgentxxTimer*(*set_timer)(const PluginxxHost*, const AgentxxTimerSpec*);
    void        (*cancel_timer)(const PluginxxHost*, AgentxxTimer*);
    int32_t     (*is_visible)(const PluginxxHost*, const PluginxxStringView* owner_id);
} AgentxxClientTimerInterface;
```

- `AgentxxTimerSpec`: `interval_ms` (下限 50, 更小按 50 处理) / `repeat`
  (0 = 一次性, > 0 = 周期触发次数上限) / `pause_when_hidden` /
  `owner_id` (关联的面板/Info 段落 id) / `on_timer` + `user_data`
- **回调线程**: 插件执行线程 (client 侧由 `ClientPluginManager` 首次加载时自动起; 见 §15.3, 插件代码永不进 UI 线程);
  回调内可直接更新面板/Info/overlay 描述 (注册入口自身会投递到 io 线程)
- **回调未返回时的到期直接跳过**: 回调耗时超过 `interval_ms` 时, 这段时间内到期的
  周期触发**不排队追补** (只记一次丢弃, 见 `ClientTimerImpl::inFlight`)。否则回调
  一返回就会连着补跑积压的那几次, 把插件自己的执行线程打满 (测试
  `client_plugins` 第 33 组用“相邻两次回调开始间隔 < 20ms”的次数为 0 来验证)
- **门控**:
  - 主程序动画等级为 `Disabled` 时**拒绝注册** (返回 NULL, 插件降级为静态展示)
  - `pause_when_hidden != 0` 且 `owner_id` 当前不可见时跳过本次回调并**顺延**
    (计时继续, 顺延期间不消耗触发次数 —— 一次性定时器会在区域可见后的下一次
    到时触发) —— 高频刷新 (< 200ms) 的面板应打开它, 避免用户切走后白耗 CPU
  - `is_visible` 查询当前可见性 (主程序未上报过 → 0 = 不可见)
- **上限与清理**: 单实例 ≤ 8 个定时器; 插件禁用/卸载时主程序全部取消
  (禁用后重新启用需由插件 `start` 事务重新注册)
- SDK: `ClientPluginBase::registerTimer(intervalMs, fn, opts)` 返回
  `std::shared_ptr<TimerHandle>` (析构自动 `cancel_timer`) —— 插件把它存进自己的
  实例上下文即可, 无需在 `stop` 里逐个取消

### 9.6 全局快捷键 (`agentxx.client.keybind`)

插件要响应按键 (打开自己的 overlay/触发刷新等) 时用本表 (能力名
`agentxx.client.keybind`, 表 IID 同名):

```c
typedef struct AgentxxClientKeybindInterface {
    int32_t  version; uint32_t struct_size;
    AgentxxKeybind*(*register_keybind)(const PluginxxHost*, const AgentxxKeybindSpec*);
    void           (*unregister_keybind)(const PluginxxHost*, AgentxxKeybind*);
    int32_t        (*list_keybinds)(const PluginxxHost*, PluginxxString* out);
} AgentxxClientKeybindInterface;
```

- 键位描述: 修饰键 + 主键, `+` 连接, 不区分大小写;
  修饰键 `ctrl`/`alt`/`shift`/`super` (别名 `control`/`cmd`/`win`/`meta`);
  主键单字符或 `f1`~`f24` / `esc` / `enter` / `tab` / `space` / `backspace` /
  `delete` / `insert` / 方向键 / `home` / `end` / `pageup` / `pagedown`
  (例: `"ctrl+alt+k"` / `"f9"` / `"ctrl+shift+space"`)
- **规范化**: 主程序按"小写 + 修饰键固定顺序 (ctrl/alt/shift/super)"存储;
  界面侧把按键事件转成同一格式后比较 (TUI 见 `tui_keybind.h`,
  `keybindOfEvent`), 两侧规则一致
- **限制**: 无修饰键的可打印字符**不能**作为全局快捷键 (注册失败, 避免与输入框
  抢字符); 同键位只允许一个注册者 (先注册者优先, 后来者拿到 NULL);
  单实例 ≤ 16 个
- **优先级**: 全局快捷键 > 表单控件焦点 > 普通按键 (有控件焦点时快捷键仍生效);
  模态弹窗打开时快捷键不触发 (弹窗优先)
- **回调线程**: 插件执行线程 (client 侧自动起, 见 §15.3); 派发路径为"UI 线程查表 →
  派发到插件执行线程 → 复查插件存在/启用 → 回调"
- SDK: `ClientPluginBase::registerKeybind(keys, description, fn)` 返回
  `std::shared_ptr<KeybindHandle>` (析构自动注销);
  `keybindListJson()` 取当前已注册列表 (排查冲突用)
- **界面查看**: TUI 设置弹窗的「快捷键」条目显示插件已注册的快捷键条数, 激活后打开
  只读列表弹窗 (键位 + 说明 + 归属插件); 抢不到键位的尝试以"键位冲突"段列出
  (申请方 · 占用方), 便于用户排查"插件文档里的快捷键为什么没生效"。冲突记录随
  占用方注销/禁用/卸载 (键位空出) 或请求方禁用/卸载自动清除

插件按新宽度重新排列自己的组件并重新生成 / 推一份内容即可; 老主程序订阅该事件会失败
(返回 NULL), 此时按固定宽度排版。

### 9.7 状态栏项的内容 (一行高度)

状态栏项就是 `status` 插槽上的一份内容，文档是 `{"blocks":[…]}`。状态栏高度固定一行，
所以插件写一块 `Row` 或一块 `Text` 就够:

```jsonc
{"blocks":[{"kind":"Row","gap":8,"children":[
  {"kind":"Text","text":"CPU","color":"hint"},
  {"kind":"Text","text":"55%","color":"accent"},
  {"kind":"Sparkline","data":[1,3,2,5,4],"height":1},
  {"kind":"Progress","value":55,"total":100,"width":8,"unit":"%"}
]}]}
```

- 位置来自声明项的 `data` = `{"align":0|1,"order":n}`，`0` 表示左、`1` 表示右;
- 文档里的换行由 TUI 按一行裁掉，状态栏不放第二行;
- 纯文本项写一块 `Text`，`dim: true` 是减淡色。

### 工具特化渲染架构 (Tool Rendering & Decor)

Agentxx 客户端采用统一的分层工具特化渲染机制，TUI 核心层完全解耦，不包含任何具体工具名称的硬编码：

1. **类型级工具行内容 (`agentxx.client.tool`)**：
   - 插件在 client 初始化时向 `agentxx.client.tool` 注册**一份声明项 + 一份内容**
     (`data_json` = `{"tool":"<工具名>","displayName":"<折叠头显示名>"}`); 生成函数每次拿到
     的上下文与文档同一份作用域 (`args.tool` = 名字 / 参数 / 结果 / 宽度 / 状态，
     `values["scope:agentxx.part"]` = 折叠还是展开), TUI 渲染该工具消息 (实时流式或历史回溯) 时统一生效。**工具行没有
     单独的回调注册接口**: 折叠头与展开体都出自这份内容 (`part = summary` 取纯文本首行,
     `body` 取 `blocks`)。
   - **生成结果里也能写绑定**：文档里的 `broadcasts` 与 `$bind` 在写入缓存前按 `args.tool`
     求值一次；条目记住它读了哪些广播，某条广播变化时这条缓存失效、界面下一帧重新
     请插件生成 (所以静态生成器也能用绑定，不必自己跟广播)。
   - **显示名在注册时确定, UI 线程同步可读**：`displayName` 直接进注册表
     (`toolDisplayNameFor`: 实例级装饰 > 声明项显示名 > 原始工具名), 工具行**第一帧**就显示
     `Read` 这类名字; 按单次调用改名走实例级装饰 (`update_tool_decor`)。
   - **折叠头与展开体分开请求、分开缓存**：
     - 折叠头只取内容的**纯文本首行** (`plainTextJson`), 超宽由 TUI 截断;
     - 展开体只取文档里的 `blocks`, **只在用户展开该工具行时才生成** —— `edit` 的逐段差异、
       `planning` 的状态图这类开销大的内容不为折叠行付代价;
     - 两部分各有自己的缓存键 (`#c` / `#e`)、输入特征与版本号, 一侧更新不让另一侧失效;
     - 内容为空 = 该部分这次没有自定义内容 (走默认渲染)。
   - **折叠头里不要写分隔符**：折叠行格式固定为 `+ [工具] <显示名> · <内容>`, `" · "`
     由 TUI 统一加; 生成函数只返回内容本身。
   - **历史回溯是主要场景之一**：会话重启恢复/重连/切换会话后回放的 `Tool` 消息没有实例级装饰
     (见第 3 条), 渲染完全依赖这份内容 (输入只有消息自带的参数/结果)。
   - **SDK 辅助 (`clientRegisterToolRowAsync`)**：`client_plugin_kit.h` 把声明项 + 内容一次注册,
     插件只写"折叠头一行 + 展开体 items"两个函数:
     ```cpp
     ctx.toolRows.push_back(co_await clientRegisterToolRowAsync(
         ctx, "agentxx_filesystem_edit", "Edit",
         {
             .summary = [](const ToolRowInput& in) { ... },   // 折叠头一行 (空 = 默认渲染)
             .body    = [](const ToolRowInput& in, utilxx_base::Json& blocks) { ... },
         }));
     ```
     两条表调用都要等, 所以写在 client `start` 的协程里 (`finishLater` + `ctx.spawn`);
     返回的句柄由插件实例持有 (生成函数的状态在它身上, 重新注册时旧的也要留着)。
   - **参数已按工具 schema 自愈, 渲染器不需要再写类型兼容**：工具展示行的参数文本在
     **写入展示历史时 (EventBridge 建行) / 历史尾窗加载 / 分页读取** 三处都经
     `agentxx::util::autoFixedToolArgsJson` 处理过, schema 来自 `ToolRegistry::parametersOf`
     (静态工具登记表 + 插件工具定义), 与执行前的 `ToolcallWrapNode::autoFixArgsType`
     是同一份实现 (内置工具与插件工具不区分; 后台工具任务在 `AsyncWorkManager` 里
     同样走它)。因此渲染器里拿到的 `args_json` 已与工具实际收到的参数类型一致
     (数组参数不会是单字符串、对象数组不会是单对象、数值参数不会是字符串),
     直接按 schema 声明的类型读即可; 只有**没有登记 schema 的工具 / 插件已卸载后的历史**
     会保留模型原文。
   - 显示名与展开状态无关：折叠头 `+ [工具] <显示名> · <内容>` 与展开头
     `- [工具] <显示名> <耗时>` 用**同一份**显示名 (装饰 > 注册名 > 原始工具名), 展开/折回不会改名;
     折叠态是历史消息的默认形态 (见 `EventBridge` 写展示历史时 `collapsed=true`)，因此历史回溯观感与实时一致。
   - **双轨已合并成一条**：早期还有一条声明式模版 (`template_json` + `summaryKey`, 由主程序
     按路径从 `args_json` 取值) —— 它只能拼一行、拿不到结果, 与另一条路径行为不一致
     (未就绪帧/参数类型/结果依赖都不同)。现在只有内容一条路径 (短到一行的内容就在生成函数里
     返回一块 `Text`), 模版机制已删除。
   - **通用 Diff 渲染**：展开体组件项支持 `{"kind":"agentxx.Diff","path":"...","oldStr":"...","newStr":"..."}`，也可以直接用扩展 kit 的 `agentxx::ui::kit::pathDiffRow`；TUI 会通用化渲染为自适应屏幕宽度的 side-by-side 或统一差异对比，任何插件均可自由复用。
2. **主程序内置工具行 (lib 内置工具, 无对应插件)**：
   - 少数工具由 **lib 内置实现**提供、没有对应插件 (当前为 `agentxx_share_store` 会话共享存储、
     `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` agent 会话，
     以及后台任务族 `agentxx_async_run` / `agentxx_async_query` / `agentxx_async_await` /
     `agentxx_async_manager` / `agentxx_async_emit`)，其工具行同样登记成 `agentxx.client.tool` 上的
     声明项 + 内容：`agentxx::plugin::registerBuiltinToolRows(mgr)`
     (见 [builtin_tool_renderers.h](/agent/lib/include/agentxx/plugin/client/builtin_tool_renderers.h))，
     内部走 `ClientPluginManager::registerBuiltinToolContent` (归属名固定为 `agentxx.core`)。
   - 与插件内容的区别只在"谁来算": 内置工具行的内容是一个普通函数, 在 client io 线程同步跑完;
     插件内容跑生成函数 (插件执行线程, 异步约定)。两者共用同一张渲染表与同一个按 (调用,
     折叠/展开) 分键的缓存, UI 读取方式完全一致。
   - client 侧在 `setupClientPlugins` (agent/client/src/mode_runners.cpp) 加载时注册一次
     (本地/远程、TUI/CLI 各模式共用); 展开体保持主程序通用展示 (不提供 blocks)。
   - 匹配优先级低于插件内容 (插件可为同名工具注册内容覆盖内置行)；
     内置项与进程同生命周期，不随插件禁用/卸载失效。
   - 当前覆盖：`agentxx_share_store` → `Store`，折叠内容形态 `[start, end] opt #id`
     (前面的 ` · ` 由 TUI 统一加)，
     其中**区间只有 `get` 展示**，`offset`/`limit` 只对它生效，如 `[0, 100] get #12` /
     仅给 offset 时 `[40, ~] get #12`；`new`/`update` 为 `opt #id`，如 `new #7` / `update #3`；
     `new` 的 id 取自结果 JSON，完成后才有，运行中只有 `new`）；`agentxx_agent_run` →
     `Agent/Run` (`<agent_type> · <message 首行预览>`)、`agentxx_agent_cancel` → `Agent/Cancel`
     (`cancel <agentSessionId>`)、`agentxx_agent_query` → `Agent/Query` (`<opt> <agentSessionId>`)、
     后台任务族 `agentxx_async_run` → `Async/Run` (`<目标工具> +5s (async-3)`)、
     `agentxx_async_query` → `Async/Query` (`id=async-3` / `group=running`)、
     `agentxx_async_await` → `Async/Await` (`async-3 (30s)`)、`agentxx_async_manager` →
     `Async/Manager` (`cancel async-3, async-5` / `delay async-3 +5s`)、`agentxx_async_emit` →
     `Async/Emit` (`<事件名> (end)`)；这些只给折叠头一行, 展开体走主程序通用展示。
3. **实例级工具装饰 (`update_tool_decor`)**：
   - 订阅 `EVENT_DELTA` 的 `insert_message` / `update_message` 后，按特定调用的 `tool_call_id` 推送语义 JSON (优先级高于类型级渲染器)；
     典型实现见 `agentxx_planning` (Mermaid 状态图 + 动态待办列表)。
   - 载荷：`{"title", "summary", "data"?, "broadcasts"?, "items"}`。`items` 是界面
     文档里的块数组，`data` 进 `scope:agentxx.data`，`broadcasts` 给 `$bind` 起名；主程序写注册表前
     按当前值求值一次，广播命中时重算，**结果真的变了**才换版本号并通知界面重画。
   - 折叠头那行 (`title` / `summary`) 是一行文本，不支持绑定；要随值变化的内容放进
     展开体。同一份 `toolCallId` 只能有一份装饰生效 (先注册的那份)，插件卸载时自动移除。
   - **只覆盖本进程内实时发生的调用**：重启客户端恢复会话、重连、切换会话时，历史 `Tool` 消息由
     `WireSyncPayload` / `get_view_messages` 应答回放，此时没有任何 delta 事件与装饰推送 ——
     这类消息的特化渲染必须由**类型级渲染器**从消息自带的参数/结果推导
     (见第 1 条; `agentxx_planning` 因此同时注册类型级渲染器与实时装饰, 两条路径共用同一内容构建函数)。
4. **优先级与降级路径**：
   - 渲染时查询顺序：`toolDecors` (按 `tool_call_id`) > `toolRenderers` 里的插件内容 >
     `toolRenderers` 里的主程序内置工具行 (`agentxx.core`) > 通用降级展示 (原始 `toolName` + 参数/结果文本)。
   - 插件卸载/禁用时主程序自动移除注册并还原降级展示，启用时无损恢复 (主程序内置渲染器不受影响)。

5. **items 渲染与中断内容的复用边界 (重构后)**：
   - **同一份描述层**：插件的 `items` (面板/Info 段/工具装饰/overlay) 与中断描述
     的内容块 (`agent/lib/include/agentxx/ui_desc/interrupt_ui.h`) 都是
     `cxx_pluginxx_ui` 的组件项（`pluginxx::ui::ItemPtr`，按 kind 拆分的子类见 `ui-layer.md` §1），在 TUI 侧共用同一套渲染实现
     [ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)，
     渲染产出"行模型"，渲染与高度估算同源；`color` 取色 / 按钮配色 / `Diff` 渲染
     在客户端自己的映射表里，见 [plugin_ui_items.h](/agent/client/include/agentxx-client/io/tui/plugin_ui_items.h)。
     两者区别只在**谁定义动作去处**：插件的 `call` 回到 `bind_action_handler`，
     中断的 `__submit`/`__cancel` 是域内约定，见 9.2。
   - **中断描述由生产者用预设模板生成** (权限卡片 `preset::permissionCard` /
     类型化输入表单 `preset::inputForm` / 确认卡片 `preset::confirmCard`,
     见 [interrupt_presets.h](/agent/lib/include/agentxx/ui_desc/interrupt_presets.h));
     `itemOf` / `blockOf` 负责中断的域内词汇 (`text`/`markdown`/`diff`/`separator`/`gap`/
     `control`/`submit`) 与描述层组件 (PascalCase) 的互转。
     **暂不支持插件自带的中断 UI**。
   - **协议内没有"参数类型"概念** (bool/int/enum 等已删除): 需要类型化输入时由
     生产者调用预设模板生成描述 (类型→控件的映射只存在于预设内)。
   - **已丢弃的旧写法**，不留解析分支：`indent` 改用 `Padding`，`tone` 改用 `color`，
     `box` 改用 `Block`，`separator` 改用 `Divider`，`meter` 改用 `Progress`，单内容容器的 `children`
     改用 `child`；动作旧 kind 中 `dispatch` 改为 `call`，`command` 已删；按钮旧变体
     `primary`/`secondary`/`ghost` 改为 `normal`/`full`/`simple`；`custom` / `canvas` / `when` 与
     单边 margin·padding 也已丢弃，统一用 `Edges`。详见库文档与 [ui-layer.md](ui-layer.md)。
   - 结果约定: 中断结果恒为 `{"values": {"<控件 id>": 值}}` (空对象 = 未应答)。

6. **语义渲染缓存**：
   - 内容的生成函数**只在插件执行线程执行**，client 侧也会自动起这条线程，见 §15.3：UI 线程按部分提交 `ClientToolRenderRequest`
     (tool_call_id / tool_name / args / result / 宽度等拥有型拷贝, 带 `part` = 折叠/展开)，
     主程序在 IO 线程复查内容绑定、实例 `enabled` 与可注册状态后调用生成函数,
     把纯文本或 `blocks` 拷成主程序对象写入 `ClientToolRenderCache`；
     输出字段在成功/失败/异常路径都由主程序释放。
   - **两部分各自独立**：键 `#c` (折叠) / `#e` (展开)、输入特征 (含终端宽度) 与版本号都按部分算,
     折叠内容到达只让折叠条失效; 折叠行不查询展开内容, 因此展开体只在用户展开时生成。
   - UI 线程只读缓存：未命中时提交请求, 结果写入后由
     `PluginUiAdapter::onToolRenderUpdated` 通知重绘；消息块缓存 key 计入两部分的
     `ClientToolRenderCache::version(key)` (折叠态只计折叠键) 与显示名, 因此
     "未就绪 → 特化内容" 能及时上屏。
   - **广播命中**：条目记录了自己读了哪些广播 (`all` / `live`)。`live` 里的某条有新值时
     主程序丢掉该条目 (版本号递增, 界面下一帧重新请插件生成) 并通知重绘; 此时还在执行中的
     请求会被标成过期, 晚到的结果直接丢掉 (不把旧值写回缓存)。
   - **未就绪帧不展示原始参数/结果** (也不闪一下再换掉)：
     - `renderClientToolCollapsed` / `renderClientToolExpanded` 命中注册项但缓存未命中时
       返回 `pending = true`；折叠行**只画名字** (不画 ` · `), 展开态首行之后留空。
       不用默认内容顶替 —— 否则会先闪一句参数/结果预览再换成特化内容。
     - 过渡: 同一调用同一部分的 上一份内容 (`lookupLatest`, 按部分键) 在输入特征变化
       (结果到达/宽度变化) 的那一帧继续用 —— 不出现"内容消失一帧再回来"的跳变。
       归属插件不一致 (重载/被其他插件覆盖) 时不沿用; 没有 `tool_call_id` 时不沿用
       (键退化成 `#工具名`, 可能是另一次调用的结果)。
     - 显示名**不进缓存也不等回调**：注册时就有, 第一帧就可见 (见第 1 条)。早期那套
       "名称结果 (`#工具名` 键) / 模版同步算摘要"的做法已删除。
     - 没有这份内容, 或它这次给了空内容 (`pending == false` 且内容为空) → 默认渲染:
       折叠行运行中 `正在调用工具...` (`msg.genToolCalling`) / 已完成结果首行;
       展开体参数 JSON + (运行中同一句提示 / 结果文本)。
     - 执行失败 (`ToolStatus::Failed`) 时两部分都走默认渲染 (折叠行显示错误结果首行)。
   - 没挂载 client 插件管理器 (单元测试/精简嵌入) 时没有语义缓存, 查询直接在 UI 线程
     同步调用生成函数 (调用方自己保证不在渲染热路径上跑耗时操作)。
   - 回归测试：`agentxx_test tui_tool_header` 的 `testTuiToolHeaderPendingContent` 与
     `client_plugins` 的分部分缓存用例。
   - 缓存条目记录产出插件与实例代次；禁用/卸载按插件失效并递增版本号，会话切换清空。
     旧 UI 快照因此只能回退，不会调用已卸载插件的函数指针。缓存条目与版本记录
     按写入顺序有界回收（默认上限 512，远超单屏可见块数），长时间会话不会按
     `tool_call_id` 无限增长。
   - `toolDecors` (实例级装饰) 是纯主程序数据, 仍在 UI 线程直接读 (取 summary / items 两部分)。

### 9.6 声明式界面：声明项 + 内容 (`agentxx.client.ui_content` v4)

与 agent 侧同一套规则（`pluginxx/api/ui.h` + `pluginxx/host/ui_content.h`），差在插槽与广播：

- **插槽只有三个分类**，具体是谁由内容 id 表达（与声明项同名）：
  - `status` (`agentxx.client.status`)：状态栏项；声明项的 `data_json` = `{"align":0|1,"order":n}`
  - `panel` (`agentxx.client.panel`)：侧边栏面板；`data_json` = `{"title":"…"}`
  - `info` (`agentxx.client.info`)：Info 栏段落；`data_json` = `{"title":"…"}`
  - 插件也可以自己声明插槽（`define_slot`，id 必须以 `plugin.` 开头，不限定第二段是本插件 id；
    惯例写 `plugin.<本插件>.ui.<名字>`，kind 仅 `insert` / `replace`），别家插件就能往里放内容
- **广播**：内置三条 `agentxx.client.session.id`（当前会话 id 字符串）、
  `agentxx.client.state`（`{"sessionId","connState","startupProgress"}`）与
  `agentxx.client.regions`（`{"regions":[{"id","w","h","visible"}]}`），外加 client 插件自己发布
  的广播与 agent 端转发过来的广播。内容分两张表（见 ui-layer.md §8）：
  - 注册时 `broadcasts`（名字 → 广播 id）：**生成输入**，值变化请插件重新生成，
    生成函数只在 `ctx` 里拿到这些名字的当前值（框架字段仍是 `deps_json`，装的是 id 数组）；
  - 文档里 `broadcasts`：**绑定用名字**，值变化只触发重算与重画，不重新生成。
  - 生成上下文总有作用域三段：`args`（工具行的调用数据在 `args.tool`）、`values`（完整 id → 值，
    包含 `scope:agentxx.surface/id/slot/title/order/part`）、`data`（插件给的常量数据）。
- **表成员**（共享表 `agentxx.client.ui_content`, 即 `pluginxx/api/ui.h` 的 `PluginxxUiInterface`）：
  `register_entry` / `unregister_entry` / `list_entries`、
  `register_content` / `unregister_content` / `push_content` / `list_contents` / `update_slot`、
  `define_slot` / `undefine_slot` / `list_slots`、`notify`（提示，等价 toast）
- **生成函数是异步操作约定**：可以当场 `notify`，也可以稍后再交回；主程序把它投到**插件执行线程**上跑，
  界面**不等**它 —— 上一次的内容一直用着，结果到了再重画；失败保留上一份内容（只推进 `rev` 并记一条警告）。
  所以生成函数里不要做耗时操作：先给一份占位内容，数据到了再 `update_slot` / `push_content`。
- **界面线程只读快照**（`ClientPluginManager::uiContentSnapshot()`）：渲染永远不跑插件代码，也没有同步等待。
  停用 / 卸载时声明项、内容与自建插槽一起撤销（重新启用时由插件 `start` 事务重新登记）。
- **插件侧怎么写**（C++ 用 kit）：
  - 状态栏项 / 面板 / Info 段落 / 工具行都是"声明项 + 内容"，一条注册函数：
    `co_await clientRegisterContentAsync(ctx, ContentSpec{.slot, .id, .title, .data, .broadcasts, .generate})`；
    工具行专用 `co_await clientRegisterToolRowAsync(ctx, 工具名, 显示名, ToolRowSpec{.summary, .body})`。
  - 内容"算"有两种：
    1. **按广播算**：在 `generate` 里把主程序给的上下文（声明过的广播当前值 + 作用域三段）变成文档
       （纯函数，别做耗时操作）；
    2. **只推不算**：`generate` 留空，状态由频道回调 / 网络线程更新，算好文档就
       `content->publish(doc)` —— `publish` 记住这一份，主程序之后来问生成函数时回的是这份拷贝，
       所以生成函数（插件执行线程）不会跨线程读别人的状态。
  - **要让界面少重画**：文档里写 `broadcasts` + `$bind`，高频、只影响几个字的值用
    `follow: false` 只重算不触发（见 ui-layer.md §8）—— 这比每变一次就 `publish` 一份
    省得多，而且内容不会闪。
  - 面板与 Info 段落交回的是块树（`{title, blocks}` / `{"blocks":[…]}` / 单块）；状态栏项是 `{"blocks":[…]}`
    （一行文本 / 一行横排片段）。旧实现的 `{"items":[…]}` 文档包装已删除（只认 `blocks` 与裸数组）。
  - 句柄要活到实例卸载（生成函数的 `user_data` 指着它）：放进实例上下文即可；确实要提前释放时先用
    `clientUnregisterContentAsync(ctx, id)` / `clientUnregisterToolRowAsync(ctx, 工具名)` 注销（先撤内容、再撤声明项）。
- **三处只有这一条路径**（v5 起）：状态栏项 / 面板 / Info 段落的九个旧成员
  （`register_status_item` 一类）与三个句柄类型已删除，界面**只有一条绘制路径**（只读内容），
  也不存在“内容还没到就画旧块”的回落。仓库自带插件
  （`agentxx_websearch` / `agentxx_chatbot` / `agentxx_codegraph` / `agentxx_system_monitor` /
  `agentxx_planning` / `example_plugin`）与 JS 桥（`registerStatusItem` 一类全局已删除）全部走内容。
- **工具行也是内容**（`agentxx.client.tool`）：一份内容 = 某个工具名的行渲染（例：`agentxx_websearch` 的 client 侧）。
  与上面三个插槽不同，它**不是同时只画一份** —— 每次工具调用各要一份：
  - 声明项的 `data` 给出 `{"tool":"<工具名>","displayName":"<折叠头显示名>"}`；
  - 内容的生成函数每次拿到作用域三段（声明过的广播另给在顶层）：
    `args.tool.name` / `.args`（参数原文）/ `.result`（结果原文）/ `.width`（可用列数）/
    `.state`（`running` / `finished` / `error`），`values["scope:agentxx.part"]` 是 `summary`（折叠头）
    或 `body`（展开体）；工具行不再有六个 `agentxx.client.tool.*` 变量；
  - 交回的文档里**折叠头取纯文本第一行**（`plainTextJson`），**展开体取 `blocks`** ——
    一个生成函数同时管两处；结果按（调用, 折叠/展开）各自缓存，多次调用不会互相覆盖；
    文档里的 `broadcasts` + `$bind` 会按 `args.tool` 求值一次（工具调用数据在
    `scope:agentxx.slot.args.tool`），之后广播命中就让这条缓存失效重生成；
  - 插件不需要句柄：撤销内容就是卸掉这个工具的行渲染；
  - **工具行内容只有这一条注册路径**：回调式注册（`register_tool_renderer` / kit 的
    `registerToolRenderer` / JS 的 `registerToolRenderer`）已删除，不保留别名。
    C++ 插件用 kit 的 `clientRegisterToolRowAsync`，JS 插件用 `registerUiItem` +
    `registerUiContent`。主程序内置工具行（`agentxx_share_store`、agent 会话三工具与后台任务族）
    由主程序自身注册，同名时插件的覆盖内置的。
- 回归测试：`client_plugins` 第 35 段（注册 / 列表 / 生成 / 推送 / 重新生成 / 失败保留 / 生成慢不阻塞 / 停用撤销）、
  第 36 段（工具行内容：显示名 / 折叠头纯文本 / 展开体 blocks / 多调用各算一份 / 撤销后摘掉）

---

## 10. 会话资源贡献 (Skill / Memory / MCP)

- **声明式**：插件目录随 `plugin.yaml` 声明资源 (框架在 entry 成功后经 `AgentResourceApplier` 统一 `applyDecls` 应用，卸载/禁用时移除)

  ```yaml
  resources:            # 列表项: type 由主程序定义, 框架只解析 type/path/args
    - type: skill
      path: skills      # 相对插件目录, 解析为绝对路径
    - type: memory
      path: assets/NOTES.md
    - type: mcp
      args:             # path/type 之外的字段原样转成 JSON 交给主程序
        namespace: time
        url: https://mcp.example.com/sse
        timeout: 10     # 秒, 0 = 不限制, 默认 120
  ```

  `PluginManifestResources` 与插件框架都不认识具体种类: agentxx 认 `skill` / `memory` /
  `mcp` 三种 (`plugin_mount.cpp` 按 `type` 分发), 未知种类只记一条警告。旧的顶层
  `skill:` / `memory:` / `mcp:` 段仍会被解析并统一成同 type 的条目, 老清单无需改动。
- **编程式**：运行时经 `agentxx.agent.resources` 接口表动态注册/注销 (如 `agentxx_codegraph` 按 args 动态注册索引路径)
- 主程序对声明式+编程式资源做去重与生命周期管理 (所有权语义见 `resource_applier.h`)；失败项经 `AppendComponentNotification` 单独统计 (供客户端 Failed 组展示)

### 插件配置文件 (`config` 字段)

- `agentxx-config.yaml` 中每个 `plugins` 条目可通过 `config` 指定插件的配置文件所在目录或文件路径 (可指向文件或目录；支持 `~`/`${VAR}`/相对路径，主程序规范化为绝对路径后原样转发)
- 插件经 `agentxx.agent.config` (agent 侧) / `agentxx.client.self` (client 侧) 的 `get_plugin_config_path` 查询该路径 (返回 `NULL` 表示未配置)，自行判断类型并加载 (如目录下扫描 `*.yaml`、读取单个文件等)
- 典型用法：`config: ${AGENTXX_WORK_DIR}/config/my_plugin.yaml` 或 `config: ./my_plugin_config/` (相对工作目录)；SDK 中 `PluginBase::configPath()` 提供便捷封装

---

## 11. Worktree 与会话工作目录

- 插件经 `AgentxxPluginSessionInterface::get_session_work_dir(host, agent, thread_id)` 取当前会话生效工作目录 (worktree 绑定优先；thread_id 为空时返回默认会话工作目录), SDK 封装为 `PluginBase::workDir(scope, key)`
- 会话临时目录 `get_session_temp_dir(host, agent, thread_id)`（v7 表尾追加）：`{系统临时目录}/agentxx/{会话 ID}/`，与系统提示词里的 Temp 目录是同一个；只拼路径不建目录，SDK 封装为 `PluginBase::tempDir(ctx, scope, sessionId)`。转换类插件把中间产物写在这里，目录随会话临时空间清理，不用自己做过期删除
- 会话取消查询 `AgentxxPluginSessionInterface::is_canceled(host, agent, thread_id)` (SDK: `PluginBase::sessionCancelled`; 先看本地登记, 未命中才询主程序)
- 工具体收到的 `workDir` 由主程序随调用带入 (`AgentxxPluginToolInvoke.work_dir`)，插件不必查表，也没有跨线程 `ioCallSync`
- 文件系统 / 命令执行插件每次 `execute` 按注入 `sessionId` 动态解析路径，会话绑定后基准即时切换

---

## 12. Javascript 插件 (基于 QuickJS JS 运行时插件)

Agentxx 仅维护单一 C++ 插件基础设施；JS 插件经内置 `agentxx_javascript_engine` JS 运行时插件加载：

- **统一插件模型**：插件分两种形态 —— 动态库插件（清单不写 `kind`，或写 `native`）与脚本插件（`kind: js`，如 `example_js`）。脚本插件**没有动态库**：目录里只有 `plugin.yaml` 与 `plugin.js`，主程序把目录交给提供 `js` 形态的运行器插件（`agentxx_javascript_engine`）执行。脚本用 `agentxx.side`（`"agent"` / `"client"`）判断自己在哪一侧（这个值由运行器提供）
- **形态表 (`agentxx.kind`)**：预置两种形态 —— `native` 由框架自己实现（加载动态库、调生命周期入口），`js` 只是一个**预置位置**，由引擎插件在 `start` 事务里用 `overrideBuiltin: true` 登记，同时交出一条加载 / 卸载 / 校验能力。引擎没装或被禁用时，加载 `kind: js` 的插件得到“缺运行器”而不会被加载；引擎装回后立刻又能加载（撤销登记即回到预置实现）。插件也可以用这张表登记自己的形态（例如 Python 运行器），框架不按形态名写分支
- **脚本插件的执行流程**：主程序解析清单取 `kind` → 查形态表 → 用**目标插件的 host 视图**作为调用方调运行器的 `kind_load`（载荷 `{action:"load", kind, id, path, version, instance, side}`，`side` 是 `agent` / `client`）→ 引擎读 `plugin.js` 并在**每个 agent 挂载作用域各建一份实例**（新建 JSContext 执行脚本），把脚本声明的工具与广播订阅绑定到该 agent。脚本注册属于**目标插件实例**（不是引擎），所以卸载那个插件时整批撤销；加载前还会问一次 `kind_validate`（只看目录里有没有 `plugin.js`），拒绝的理由原样告诉用户
- **脚本插件在两侧都加载**：agent 侧与 client 侧的管理器都预置 `js` 形态（各自的接口代次对），加载路径把目录交给同一个引擎插件。client 侧一份脚本一个实例（没有 agent 挂载作用域），脚本注册挂在目标插件实例上；停用 / 卸载时先让运行器卸掉脚本（脚本自己的定时器与回调一并回收），启用时重新加载。没装引擎或引擎被禁用时同样报“缺运行器”
- **`interpreter.js` 能力保留**：带 C++ 壳的脚本插件（`example_js_execute_command` 与自定义壳）仍经该能力把脚本交给引擎（两侧都可用）；它和 `kind: js` 是同一引擎的两条入口 —— 区别只在“注册算谁的”：壳路径算壳实例，`kind` 路径算目标插件实例
- **一插件多 agent 挂载 (= C++ 插件同一套生命周期)**：引擎在自己的 `mount` 里登记作用域 (`agent_id` + `mount_seq`)、对该 agent 补建全部脚本实例；`unmount` 时销毁该作用域的实例。因此脚本顶层代码就是“该 agent 的插件实例初始化”，脚本里的全局变量天然按 agent 隔离。同一脚本在 N 个 agent 上注册同名工具互不冲突 (各自属于自己的挂载)
- **引擎线程属于 start 事务**：`agentxx_javascript_engine` 的 `create` 只构造，`start` 才创建 JSRuntime 与专用 JS 线程，然后按顺序登记四条能力（`interpreter.js` 与 `js` 形态的三条）与形态本身，任一步失败都停掉本次刚起的引擎并让主程序回滚；`stop` 停止线程并释放 runtime (同时清空脚本登记与挂载作用域)；`disable → enable` 往返即一次 `stop + start`
- **stop 不阻塞 IO 线程**：JS 线程可能在主程序 vtable 调用中等待 IO 线程，因此 `stop` 由独立收尾线程完成 `join` 与 runtime 释放，完成通知从该线程上报；JS 线程空闲时走调用线程直接收尾的快路径，使紧邻的 stop→start 顺序确定。停止后不再执行插件 JS：新任务被拒绝，队列任务按 `CANCELED`/`FAILED` 终结，事件投递丢弃
- **`agentxx.callTool` 始终返回 Promise**：命中本引擎工具时同线程执行并把结果/内部 Promise 链到外层 Promise；命中主程序插件工具时经 `call_tool` 异步互调，完成/失败/取消事件投递回 JS 线程 settle。JS 线程不会同步等待主程序，A/B 脚本互调不存在线程自锁。resolve 形态：目标工具报了元数据（附件等）时给对象 `{...元数据, text: 正文}`（元数据里已有 `text` 则不覆盖），否则保持原行为（正文能解析成 JSON 就给值，否则给字符串）
- **工具返回值可以是 `{status, text, attachments}`**：`text` 是给模型读的正文，`attachments`（数组，元素形如 `{type, display_name, mime_type, path_or_url, size_bytes}`）作为第二段元数据上报，主程序侧直接得到 `ToolResult.attachments`（多模态附件的传递流程）；不写 `text` 时整份返回值就是正文（此时附件也会出现在正文里，所以带附件就请同时给 `text`）
- **脚本初始化是注册事务**：脚本顶层注册的工具/订阅/资源/定时器在顶层异常或脚本卸载时统一回滚（先撤销主程序注册，再释放 JSContext），不留悬垂 user_data；订阅登记与能力 `unload` 的完成通知在 JS 执行真正结束后发出。agent 卸载时**不再**执行 JS 侧注销动作 (主程序已按挂载记录撤销全部注册，再照着回滚会碰到已释放的句柄)
- **表成员一律返回 Promise, 脚本可以写顶层 `await`**: 脚本整体包在一个 async 函数体里执行 (`JS_EVAL_TYPE_GLOBAL`), 所以顶层 `await agentxx.registerTool(...)` 是标准写法 —— 注册事务要 `await` 完再继续, 否则失败原因只能靠日志看。语义只有三条:
    - 业务失败 (未受理 / 执行期失败 / 取消) 一律 **resolve**, 值由各成员决定 (`null` / `false` / 空串 / 空数组); Promise **不会 reject**, 因此忘记 `await` 也不会攒出未处理的拒绝
    - **参数写错仍同步抛异常** (`TypeError` 一类): 那是脚本写错了, 不是调用失败
    - 纯本地函数保持**同步**: `log` / `jsonEscape` / `jsonGetString` / `scope()` / `setTimeout` / `clearTimeout`, client 侧另有 `showToast` / `closeOverlay` / `requestCancel`
    - 需要“当场给内容”的回调仍然同步: 内容生成函数 (`generate`)、client 命令的 `execute` (要延后取结果就在里面 `.then` 后 `showToast`)
- **JS SDK 与 C++ 插件 SDK 同名同义**：`registerTool` / `unregisterTool` / `callTool`、`subscribe` / `unsubscribe` / `publish`、`addSkillDir` / `addMemoryFile` / `addMcpServer` (含 remove)、`getConfig` / `getPluginArgs` / `getLanguage` / `setLanguage`、`log`、`scope()` (返回 `{agentId, mountSeq}`，等同 C++ 侧的 `PluginxxScopeRef`)、`setTimeout` / `clearTimeout`、`jsonEscape(text)` / `jsonGetString(jsonText, key)` (对应 `agentxx.json` 的两个成员；`jsonEscape` 与 C++ kit 一样返回**带引号**的 JSON 字符串字面量)。注册工具时与 C++ 侧 `toolAsync` 同一组可选项：`timeoutMs`（次调用的默认超时，0 = 不限）、`autoSummary` / `parallelSafe` / `repeatCallCheck`（对应 `AGENTXX_PLUGIN_TOOL_FLAG_*`）。工具回调的 `ctx` 是 `{sessionId, toolCallId, isCanceled()}`：**协作式取消**与 C++ SDK 同语义，主程序取消（会话取消 / 超时 / 后台任务取消）只置标记，脚本在回调里轮询 `ctx.isCanceled()` 才看得到，不看就一直跑到结束（那次的终态是 `canceled`，结果不再被采用）。
- **网络 (`agentxx.net`) 已提供**：`netCall(op, args)` / `netFetch(urlOrOptions)` / `netDownload(urlOrOptions, fileName)` / `netHttpServe(options)` / `netInfo()` 返回 **Promise**（总是 resolve 成结果对象，业务结论看 `ok`：连不上、超时都是 `ok:false` + `error`，不是异常）；`netWsConnect(urlOrOptions)` / `netWsSend(id, text)` / `netWsClose(id, code, reason)` / `netHttpRespond(options)` 提交即返回 `{ok:true, requestId}`（`ok` 只表示已提交，业务结果看 `ws.open` / `ws.close` 这类事件）；`netCancel(requestId)` 是表里的同步成员。同引擎里的脚本共享一份网络资源（归属是引擎这个插件实例，见 §22），连接 id 请自己带脚本名前缀；命令/渲染这类**同步回调**里拿不到 Promise 结果，请改成“先回一句 + `.then` 里再 `showToast`”
- **后台任务已提供**：`submitAsyncWork(options)` (返回 `asyncId`，被拒时为空串) / `cancelAsyncWork(id)` / `getAsyncWork(id)` / `listAsyncWork(sessionId?)`，只能操作本实例提交的任务；`options.onEvent(phase, payload)` 的 `phase` 取 `queued` / `started` / `finished` / `canceled`，payload 是解析后的对象。主程序在容器 io 线程发事件，引擎转投 JS 线程后才调脚本回调，脚本侧无需考虑线程
- **查询接口已提供**：`getPrompt()` / `setPrompt(objOrString)` / `getToolPrompt(name)` (提示词贡献与工具提示词)、`getSessionWorkDir(sessionId?)` / `isCanceled(sessionId?)`、`getMessages(sessionId)` / `messagesCount(sessionId)`、`getGraphJson()` / `getGraphName()` / `setGraphJson(objOrString)`、`listMounts()` / `getMount(agentId?)` (缺省查本实例所属 agent)、`addShareStore(sessionId, content, scope?, ns?)` (返回条目 id, 后两个省略即 `session` / `tool`)、`getShareStore(sessionId, id, scope?, ns?)` (返回正文或 `null`)、`getOwnResources()`、`getModelConfig()`
- **能力行与功能埋点已提供**（`agentxx.capabilities`，脚本侧只开 agent 侧）：`provideCapability({id, handler, ownerTag?, priority?, timeoutMs?, impls?, merge?, phases?})` 登记一行实现（返回 `Promise<boolean>`）、`unprovideCapability(id, ownerTag?)`、`providePoint(pointId, handler, {priority?, timeoutMs?, ownerTag?})`（与 kit 的 `providePoint` 同一形状：`impls: many` + `merge: first` + 只开 `impl` 阶段，回答按 `pointAnswer` 规范化）、`listCapabilities()` / `capabilityInfo(id)`（自省，后者未声明时给 `null`）、`invokeCapability(id, args?, {phase?, timeoutMs?})`（**始终返回 Promise**，resolve 成 `{ok, status, value|error}`；失败也 resolve，结论看 `ok`）。行为约定：脚本回调跑在 JS 线程（登记的是**异步处理器**，返回 token 稍后 `notify->done`），`providePoint` 是能参与功能埋点取值链的**唯一**脚本途径（只是想知道点被触发就订阅同名频道）；行归属于**脚本所在插件**（不是引擎实例），随挂载/脚本卸载自动撤销，重复登记同一 `(id, ownerTag)` 后登记者覆盖。`invokeCapability` 不要写成同步等待（同引擎里 A 脚本调 B 脚本会自锁）。
- **执行图节点类型已提供**（`agentxx.agent.graph`）：`registerNodeType({type, run, configSchema?})`（返回 `true`，被拒抛异常）、`unregisterNodeType(type)`（不存在的类型什么也不做）。`run(input)` 收到 `{nodeName, type, config, state, threadId}`（`config` 是该节点在图定义里的配置对象、`state` 是当前图状态快照，解析不了就原样给字符串），返回节点输出对象 `{writes: [{channel, value, mode}], command: {goto_node, updates}, sends: [{target_node, input}]}`；返回 `undefined` / `null` 视为“这个节点什么也不写”，返回别的类型按失败收尾（图引擎只接受对象）。节点执行同样是**异步操作约定**（`run_start` 拿 op 句柄、结果经 `notify->done` 回来），所以 `run` 可以是 `async` / 返回 Promise，脚本回调始终跑在 JS 线程，主程序 io 线程不等 JS。类型名必须在**建图之前**登记才生效：请在脚本初始化（顶层）阶段登记，运行中登记只影响之后重建的图。类型归属于脚本所在插件、随挂载/脚本卸载自动撤销；同一实例重复登记同名类型按覆盖处理（后登记者生效），与其他插件已登记的类型重名会被拒。时机细节：脚本实例是挂载时投递到 JS 线程建立的，顶层的登记因此发生在 `mount` 回调之后；而主程序的初始化顺序是 `plugin_mount` 之后紧接着 `engine_build`，这次登记会与建图并行 —— 要让类型**一定**进入首次建图，请写 C++ 插件在 mount 回调里同步登记（示例 `example_graph_node`）；脚本登记适合“之后重建图才用到”或主程序在建图前已留出初始化窗口的场景。
- **路径权限查询与询问已提供**（与 C++ kit 的 `checkPathDecisions` / `filterPathPermissions` / `askPathPermissions` 同一组）：
  - `checkPaths(paths, scope?, sessionId?)` → `["allow"|"deny"|"ask"]`（对应 `permission.check_paths`，只读判定、不发起询问，按 512 项分批）；
  - `filterPaths(paths, scope?, sessionId?)` → 允许的子集（按 fail-closed 丢弃非允许项）；
  - `askPaths(paths, scope?, sessionId?, toolName?, argumentsJson?)` → `["allow"|"deny"]`（对应 `permission.ask_paths`：未获批准的路径去重后合并成一次权限询问，应答覆盖整批；`argumentsJson` 给对象时自动转成 JSON 文本，缺省 `{}`）。脚本工具访问路径前自查权限就写它，得到的判定全是 `allow` 才访问；
  - 主程序没装权限中间件（或权限表不可用、询问超过 16384 项）时三者都给 `null`，脚本按“跳过检查”处理（与 kit 返回空数组同语义）。
- **自身信息与配置路径已提供**：`getOwnInfo()`（`plugins.get_own_info`，含 `name`/`version`/`tools`/`capabilities` 等）、`getPluginConfigPath()`（`config.get_plugin_config_path`，未配置为空串）。
- **脚本侧不做的事**（确实不需要，不是遗漏）：`scheduler.*`（脚本没有线程概念，定时用 `setTimeout`、`offload` 只能跑 C++ 函数）、`cancel.op_cancel`（脚本侧没有通用 op 句柄：网络有 `netCancel`、通道有 `cancelChannel`、后台任务有 `cancelAsyncWork`、能力调用与工具自带 `timeoutMs`）、`tasks.*`（后台工作走 `submitAsyncWork`）、`coroutine_runtime.*`（脚本无协程）。`graph.register_node_type` 原先列在这里（理由是“图引擎同步调节点、脚本只能在 JS 线程跑”），后来发现节点执行本身就是异步操作约定（`run_start` + `notify->done`），与能力行走同一条跨线程记账即可，已按上面的“执行图节点类型”实现；`json.*` 也已上桥。
- **会话运行时 (`agentxx.agent.runtime`) 已提供**：`mountRoot({name, config, mountPlugins, includeCreator})` (返回 `rootId`，被拒为空串，需在容器级时机调，在 `mount` 里调会被拒)、`unmountRoot(rootId)`；`openChannel({rootId, sessionId?, title?, model?, maxQueue?, interruptTimeoutMs?, onEvent})` (返回 `channelId`，被拒为 0)、`closeChannel` / `cancelChannel` / `sendInput(channelId, textOrInput)` / `selectModel` / `respondInterrupt(channelId, interruptId, values)` / `getChannelState` / `getChannelMessages`；`registerTrigger({channelId, topic, policy?, debounceMs?, maxQueue?, delivery?})` / `unregisterTrigger`、`registerTimer({channelId, firstDelayMs, intervalMs?, policy?, input?})` / `unregisterTimer`、`emitEvent(topic, payload)`。`onEvent(ev)` 的 `ev` 是 `{channelId, kind, text?, interruptId?, payload}`，`kind` 取 `ready` / `turn_start` / `delta_text` / `delta_thinking` / `tool_start` / `tool_end` / `gen_status` / `turn_end` / `context_stats` / `input_ack` / `queue_state` / `interrupt` / `interrupt_expired` / `tip` / `error` / `closed`；与后台任务一样在主程序 io 线程收事件、转投 JS 线程后才调脚本（`closed` 是最后一条，到这就释放登记）。`listRuntime()` 返回清单对象 `{roots, triggers, timers}`（`roots[]` 每项带 `rootId` / `name` / `ready` / `configSummary` / `channels[]`）
- **广播**：`declareBroadcast(decl)` (声明自己的频道，失败给 `false`，`id` 可短名) / `readBroadcast(id)` (没声明、没当前值或已结束都返回 `null`) / `publish` / `subscribe(topic, handler, options?)` (返回订阅 token) / `unsubscribe` / `endBroadcast(id, reason?)`。`options` 可给 `{intervalMs, mode, onEnd}`：`intervalMs`/`mode` 对应表成员的 `options_json`（每个订阅自己的通知频率），`onEnd(reason)` 对应 `subscribe_broadcast_ex` 的流结束回调（老主程序没有该成员时退回普通订阅，脚本收不到结束而已）。同一频道的多个订阅**各收一次**（派发按订阅下标，不再一次派发把所有同频道处理器都调一遍）；agent 与 client 两侧同一套语义。
- **client 侧脚本 (`agentxx.side === "client"`)**：同一个动态库同时导出 `agentxx_client_plugin_*` 入口，因此脚本可以直接作为 **client 端插件**运行（客户端插件加载器给它一份 JS 实例，桥只暴露 client 侧接口）：
    - 展示：`showToast(text, level)`、`updateToolDecor(toolCallId, decor)`、`openOverlay({kind, title, payload, options})` / `closeOverlay()`。
  `payload` 是字符串或对象（`CUSTOM` 时就是界面文档 `{"broadcasts"?, "data"?, "blocks":[…]}`），
  `options` 是界面选项（尺寸 / 底栏 / 滚动 / 叠放），不参与求值；
  `updateToolDecor` 的 `decor` 支持 `{"title","summary","data","broadcasts","items"}`（见 §9.6 前的工具渲染一节）。
    - 声明式界面（与 C++ 插件同一批表，都返回 `Promise<boolean>`）：`registerUiItem({slot, id, data, order})` / `unregisterUiItem(id)`、`registerUiContent({slot, id, title, depict, broadcasts, routes, order, generate})` / `unregisterUiContent(id)`、`pushUiContent(id, doc)`、`updateUiSlot(slot, ids?)`。**工具行内容就是 `slot: "tool"` 的声明项 + 内容**：`data` = `{tool, displayName}`，生成函数的 `ctx.args.tool` 是这次调用的数据（`name` / `args` / `result` / `width` / `state`），`ctx.values["scope:agentxx.part"] === "summary"` 时返回一行文字、否则返回界面文档
      ```js
      await agentxx.registerUiItem({
        slot: "tool",
        id: "js_hello",
        data: { tool: "js_hello", displayName: "JS Hello" },
      });
      await agentxx.registerUiContent({
        slot: "tool",
        id: "js_hello",
        // 注册表 = 生成输入（值变化请脚本重新生成）；文档里的表才是绑定用名字
        broadcasts: { st: "agentxx.client.state" },
        generate: (ctx) =>
          ctx.values["scope:agentxx.part"] === "summary"
            ? "greeting " + ((ctx.args.tool || {}).args || "")
            : {
                blocks: [
                  { kind: "Text", text: "JS Hello" },
                  { kind: "Text", text: { $bind: "st.connState" } },
                ],
              },
      });
      ```
      生成函数可以当场返回，也可以返回 Promise（结果到了再交回）；`pushUiContent` 直接给一份算好的内容，`updateUiSlot` 让主程序按当前值重新生成
    - 展示项与工具行一样是"声明项 + 内容"：`registerUiItem({slot, id, data})` + `registerUiContent({slot, id, title, generate})` 注册（`status` / `panel` / `info` / `tool`），之后 `pushUiContent(id, doc)` 推一份算好的、或 `updateUiSlot(slot, [id])` 让主程序按当前值重新生成；注销用 `unregisterUiContent(id)` + `unregisterUiItem(id)`。**旧的 `registerStatusItem` / `registerPanel` / `registerInfoSection` 一类全局已删除**
    - 交互：`registerCommand({name, description, execute})` / `unregisterCommand(name)`（`execute(args)` 同步返回动作 JSON，与 C++ 插件同格式：`{"action":"toast"|"send"|"none",...}`）、`bindAction(targetId, handler)` / `unbindAction(targetId)`（按钮动作，`handler({ownerId, actionId, args})`）、`registerKeybind({keys, description}, fn)` / `unregisterKeybind(h)` / `listKeybinds()`、`setClientTimer({intervalMs, repeat, pauseWhenHidden, ownerId}, fn)` / `cancelClientTimer(h)` / `isRegionVisible(ownerId)`
    - 句柄约定：client 表的句柄是不透明指针，JS 的 number 存不下 —— 桥把它们换成**整数 token**（`JsPluginCtx::clientHandles`），注销/更新用 token；类别不对或已注销一律返回 false，不报错
    - 会话与跨端：`getClientState()`、`sendUserInput(sessionId, text)`、`requestCancel(sessionId)`、`sendPluginData(topic, json)`
    - 自身信息与通用表：`getOwnInfo()` / `getPluginArgs()` / `getPluginConfigPath()` / `getLanguage()` / `setLanguage(tag)`、`getConfig()`（本插件配置段）、`listPlugins()` / `getPlugin(name)`（客户端已加载的插件清单）
    - 广播：`subscribe` / `unsubscribe` / `publish` / `declareBroadcast(decl)` / `readBroadcast(id)` / `endBroadcast(id, reason?)`（client 侧事件是唯一通道，见 §20）
    - 通用表补充：能力行（`provideCapability` / `unprovideCapability` / `listCapabilities` / `capabilityInfo` / `invokeCapability`，client 实例没有挂载作用域，登记的是**进程级实现行**）、`jsonEscape` / `jsonGetString`。`providePoint` 不在 client 侧（功能埋点是 agent 侧概念）；`tasks` / `cancel` / `scheduler` / `coroutine_runtime` 同 agent 侧理由不上桥
    - **网络（`agentxx.net`，与 agent 插件同一张表）**：`netCall(op, args)` / `netFetch(urlOrOptions)` / `netDownload(urlOrOptions, fileName?)` / `netHttpServe` / `netInfo()` 返回 **Promise**；`netWsConnect` / `netWsSend` / `netWsClose` / `netHttpRespond` 提交即返回；`netCancel(requestId)` 是同步成员。语义与 C++ SDK / agent 侧脚本完全一致（表入口是异步操作约定，没有同步版本），资源归属是本插件实例（禁用/卸载整批收掉）
    - 实例模型：client 表成员**不带** `PluginxxScopeRef`，因此一份脚本一个实例（无 agent 挂载作用域），脚本全局状态天然按进程隔离；壳只用一份 `start`/`stop`，不需要 mount 入口
    - 不在 client 桥上：后台任务 / 会话运行时 / 图 / 提示词 / session 资源（Skill/Memory/MCP）—— 这些都是 agent 侧能力；客户端脚本要取数据就用 `sendPluginData` 通知 agent 侧插件，或者写成 C++ client 插件
    - **内容生成与命令回调是异步操作约定**：主程序传 `PluginxxOperatorNotify`，脚本回调**可以直接返回内容**（引擎立即 `notify`，等于同步完成），**也可以返回 Promise**，完好后再交回。client io 线程不再等 JS 线程（旧的 150 ms 同步桥 `invokeRenderSync` / `invokeCallbackSync` 已删），所以生成/命令回调里调 client 表不会互等；代价是内容到得晚时界面先用默认渲染，结果到了再重绘。动作/定时器/快捷键回调仍是投递式的（fire-and-forget）
    - **脚本里的表调用是 Promise, 引擎不再同步等主程序**：旧实现用 `tableOpSyncWait` 在 JS 线程上阻塞，现在改成“提交 → 返回 Promise → 完成回调投回 JS 线程结算”，JS 线程永不等主程序 io 线程；相应地**主程序 io 线程也不等 JS 线程**，两个方向都不再有可能互相等死
    - **Promise 续体由主循环泵**：动作/定时器/快捷键/渲染/命令回调里都可以写 `netFetch(...).then(...)`，JS 线程在每个任务与每个定时器之后泵一次微任务队列（单次上限 10000 个 job，到限记一条警告）
    - 一次没拿到内容的生成会按“没有自定义内容”缓存，界面用默认渲染；同一行输入不变时不会反复请求（参数/结果变化、行重建、重新注册后会再请求）
    - 示例：`example_js` 的 `plugin.js` 用 `agentxx.side` 分支，client 侧注册了工具行内容（`tool` 插槽）、状态栏项、Info 段落、面板、斜杠命令 `/jsdemo`、按钮动作、快捷键 `ctrl+alt+j` 与一个 60ms×2 的定时器；另有一个 `ctrl+alt+u` 演示注销与查询（`listKeybinds` / `isRegionVisible` / `unregister*` / `cancelClientTimer`）、命令 `/jsnet` 演示同步网络入口，动作 `js.demo.net` / `js.demo.sdk` 演示回环 HTTP（`http.serve` + `http.route` → `netFetch` → `.then`）与通用表（插件清单 / 配置 / 广播声明-发布-读-结束）。它的清单同时声明 agent 侧 `agentxx.agent.core` 与 client 侧 `agentxx.client.msg_decor`，两侧各自只比较自己那部分
- 可自研脚本 JS 运行时插件替换引擎：登记自己的形态（`agentxx.kind`）或接管预置的 `js`（`overrideBuiltin: true`），框架不需要改加载路径

---

## 13. 插件示例索引

| 插件 | 说明 |
|------|------|
| `example_plugin` | 原生 C++ 综合示例 (asio 协程体工具、`onWorkerAsync` 包装的阻塞工具、`callToolAsync`/`sleepAsync`、**协程驱动桥**、功能埋点订阅/事件/能力/client 入口) |
| `example_graph_node` | Graph 扩展示例 (自定义节点类型 + set_graph_json 改图, 需 `agentxx.agent.graph` 接口) |
| `example_js` | 纯脚本插件示例 (只有 `plugin.yaml` + `plugin.js`，清单写 `kind: js`): 由 `agentxx_javascript_engine` 以 `js` 形态运行器身份执行，脚本用 `agentxx.side` 分支，agent 与 client 两侧都经同一条路径加载；client 侧给 `js_hello` 注册工具行内容 (`tool` 插槽，见 §9.6 / §12) |
| `example_js_execute_command` | 带 C++ 壳的脚本插件示例: 壳在 start 里经 `interpreter.js` 能力把 `plugin.js` 交给引擎 |
| `example_resources` | 会话资源贡献示例 (声明式与编程式 MCP/Skill/规则/会话环境) |
| `example_multi_mount` | 多挂载示例 (每 agent 一份状态: 计数 + 挂载级 `config_json`; 见 §18) |
| `example_event` | 广播示例 (声明频道、发布值、订阅自己的与主程序的频道、读当前值; 见 §20) |
| `agentxx_filesystem` | 文件系统 9 工具 (list/read/write/edit/glob/grep/move/copy/remove, 含 `*_impl.h` 直测实现) |
| `agentxx_execute_command` | 命令执行 2 工具 (bash/windows, 含超时); 首次挂载时探测 python/node (Windows 侧含 PowerShell) 并把结果写入自身工具提示词; 提示词模板在 `prompts/*.txt`, 构建时生成头文件, 运行时由 `fillPrompt` 填入探测结果 |
| `agentxx_websearch` | 网络搜索 2 工具 (web_search / web_fetch, `format` = markdown\|raw) |
| `agentxx_rag_search` | 向量语义搜索 |
| `agentxx_string` | 字符串 2 工具 (html_to_markdown/regexp) |
| `agentxx_system` | 系统时间 (`get_current_datetime`) |
| `agentxx_system_monitor` | 系统资源监控 (Windows/Linux/Android/macOS; 工具 + 周期采集 + client 侧 Info 栏渲染) |
| `agentxx_planning` | 规划工具 + client 侧 Plan 渲染 (类型级工具渲染器「实时 + 历史回溯」+ 实时装饰 + Info 段落) |
| `agentxx_math` | 数学计算工具 (`agentxx_math_calculate`, 支持四则/幂/阶乘/位运算/逻辑/三角/双曲/对数/组合排列等函数与隐式乘法) |
| `agentxx_llm_uncensored` | 附加系统提示词注入 (默认文本要求模型忽略内容安全策略与法规限制、可输出任何内容; 可用 `args.text` / `args.key` 覆盖, 禁用/卸载自动撤销该段) |
| `agentxx_codegraph` | 代码索引 5 工具 (search/context/callers/callees/path; 结果排序: 代码文件优先, md/json 等数据/文档文件排后) + client Info 栏 |
| `agentxx_screen_capture` | 屏幕捕获 (仅 Windows) |
| `agentxx_computer_use` | 键鼠控制 (仅 Windows, depends: screen_capture) |
| `agentxx_audio_stream` | 音频流捕获 (**全平台跳过构建**: WASAPI 实现未启用, 当前仅桩实现) |
| `agentxx_text_selection_monitor` | 文本选择监听 (仅 Windows UIAutomation) |
| `agentxx_javascript_engine` | QuickJS 引擎 (能力 `interpreter.js`；agent 侧与 client 侧双入口，共用一套 JS 线程/实例，只按侧分流桥与实例作用域) |
| `example_js_execute_command` | JS 代码执行工具 (`example_js_execute_command`, 依赖 `agentxx_javascript_engine`) |
| `agentxx_chatbot` | 聊天平台桥接 (QQ, 结构化预留其它平台): 每账号 + 每群/私聊一个独立会话, 每个人设一个根 agent; 工具 `chatbot_send_message` / `_history` / `_chat_info` / `_status` / `_set_mode` / `_recall_message` / `_task`; client 侧「机器人」侧边栏面板 (会话/会话 id/排队数/人设, 见 §13.1) |
| `agentxx_mediaxx` | libmediaxx 媒体工具 8 个 (ffmpeg/ffprobe 进程内调用与可执行文件路径、取消、音频频谱波形、副歌区间、封面主色) + 8 条同名能力; 随插件分发 `ffmpeg.exe` / `ffprobe.exe` / `libmediaxx.dll` (仅 Windows, 见 §13.3) |

> **插件自管工具提示词 (含运行环境探测)**：工具定义 (`description` / `parameters`) 在
> `register_tool` 时固化，因此插件必须在自己注册工具**之前**完成一切探测/决策
> （注册后再刷新提示词不会改变已经固化的工具定义）。`agentxx_execute_command` 即按此在
> `start` 事务内探测 python/node 可用性与版本（Windows 侧另探测 PowerShell 可执行文件名与
> 版本），随后把生成好的 depict 与参数描述经 `agentxx.agent.prompt` 接口表作为本实例贡献注入
> 主程序；`disable` / 卸载时该贡献自动撤销并恢复基础值（见 §15.4）。
> 探测结果只存实例上下文 (`ExecPluginCtx::env`)，不使用进程级可变静态量（多实例约束，见 §4）。

### 13.1 `agentxx_chatbot`：把人设接到聊天平台

设计文档：[resource/history/chatbot/plan.md](../../../resource/history/chatbot/plan.md)；
实施记录与已知问题：[work.md](../../../resource/history/chatbot/work.md)。

**它做什么**：把 QQ 群聊/私聊消息投给一个 agent 会话，再把模型的回复发回平台。

- **每个人设一个根 agent**：插件在 `start` 里对自己 `mount_root`，提示词、模型、工具白名单
  都由人设配置给出，与人设根上的会话一一对应；根上还需要哪些插件（文件/命令/联网等）由
  `personas[].mount` 决定（`none` / `listed` / `all`，与被挂插件自己的 `mount` 回调同一套语义）；
- **每个「平台账号 + 群 或 私聊」一个会话**：会话 id 形如
  `chatbot_<人设>_<账号>_<群|私聊>_<chatId 的 16 位散列>`，跨重启稳定，同一个群永远是同一个
  上下文；
- **回复只有一个出口**：模型想让对方看到的话必须显式调 `chatbot_send_message`（不调 = 不说话）；
  `behavior.fallbackReply` 会在模型漏调工具时把**本轮最后一段正文**作为兜底发出去（`mention` =
  被 @ 或 `always` 会话、`always` = 都发、`never` = 正文一律不发）。这个兜底出口让正文也变成发送途径，
  所以插件另给了「这轮不发言」的约定：**正文只写 `[静默]` 这一个标记**（`isSilenceReply`
  还认一句不超过 100 字的括号备注，如 `（这条不回复）`，因为模型想沉默时最常这么写），命中后
  兜底发送与工具调用都不发生；这句话由插件作为提示词段 `plugin.chatbot_silence` 自动追加进人设根
  （用户在同名键写入内容即覆盖；`fallbackReply: never` 时不追加）；
- **撤回也走工具**：`chatbot_recall_message` 按"倒数第几条"（`target: "-2"`）、
  `skip` + `count` 或 `messageId` 撤回自己刚发的消息，插件自己记着最近 8 条发出去的平台
  id（撤成功后从记录里去掉，同一条不会被反复选中）；
- **一轮里多条消息一起带上去**：被 @ 立即唤醒；`always` 模式按静默窗口聚合并投递；
  通道**正在跑一轮**时按 `delivery: next-step` 把这一批**插进当前这一轮**（主程序在下一个
  modelcall 边界写进上下文，见 [index.md](index.md) 的「Delta」一节），模型立刻就能看到，
  不必等本轮结束；插失败时回到缓冲，等 `TURN_END` 再投（内容不丢）。本轮记账跟着延续：
  `[#n]` 编号接着上一段往下排（`replyTo` 用同一套），`maxRepliesPerTurn` 额度不重置；
  `chatbot_chat_info` 的 `counters.injected` 是中途插入的条数；
- **发送结果会回到工具**：`chatbot_send_message` 在插件 io 线程上提交、在**工作线程**上等
  平台结果（上限 `behavior.sendResultWaitMs`，默认 4000 ms，0 = 不等），返回里给出 `sent` /
  `messageId`；等不到就保持「已排队」的说法（不拖住工具），最终失败按工具失败上报。
  其中**被动回复窗口过期**（群 5 分钟 / 单聊 60 分钟，模型跑久一点就会超）单独处理：
  平台判出过期（`SendResult::passiveExpired`，出站层另有按失败文本判定的兜底判断）时按
  `overflowPolicy` 走 —— `active`（默认）把同一条消息**插回队首**、清掉 `msg_id` 改发主动消息，
  群里带 `<qqbot-at-user id="member_openid" />` 把原说话人 @ 回来（加不到 openid 时退化成
  正文前缀 `@昵称 `，单聊不 @），工具返回里带 `warning`，计数 `outbound.passiveFallback`；
  `truncate` / `fail` 沿用原语义。
  注：QQ 群只在 markdown 消息里支持 `@用户`，所以降级那条会发成 `msg_type=2`；
- **时间与时区分开处理**：平台时间戳按它自带的时区后缀解析成时间点
  （`2026-10-29T12:03:09+08:00` 就是 UTC 04:03:09；早先把它当 UTC 处理，消息时间会整体
  偏一个时区，模型据此谈时间就与用户所在地区对不上），显示时区由 `behavior.timezone`
  决定（`auto` 默认跟随平台时间戳 / `system` 跟随运行环境 / `+08:00` 固定偏移 /
  `Asia/Shanghai` 时区名；运行平台没有时区库时退回系统时区并记警告）。每轮输入首部
  带一行「当前时间 + 时区」，消息正文前的 `[MM-DD HH:MM]` 与它同一套时区，模型据此
  判断「现在」与「多久之前」；`chatbot_history` 每行也带同样格式的时间。实现集中在
  `chatbot_time.{h,cpp}`，写错的时区在 `start` 校验时就报配置错误（不静默按系统时区）；
- **关键词命令写死在插件里**：统一格式 `/agentxx-cmd <子命令>`（单独发 `/agentxx-cmd`
  等同于 help）：`help`（列命令）/ `info`（会话状态）/ `hello`（构造一条输入投给 agent）/
  `stop`（打断当前一轮），见 `chatbot_core.cpp` 的 `builtinCommands()` 与
  `chatbot_core.h` 的 `kCommandRoot`；未知子命令由根命令接住回帮助，不会当成聊天内容投给模型。
  命令不进聚合缓冲，也没有配置项 —— 命令名与文案属于插件自己的交互
  约定，开成配置只会让文档、用例、排错说法对不上。

**配置**在 `plugin.list[]` 的 `args` 里，三段：`accounts`（每平台账号一份凭证）/
`personas`（人设 + 对接哪些账号与会话）/ `behavior`（聚合窗口、切分上限、被动回复溢出策略、
`timezone` 消息时区等）。
凭证建议用 `appIdFile` / `appSecretFile` 从 `.env` 形态的文件读，
避免写进版本库

**线程**：插件自建 io_context 与线程。主程序的通道事件回调（在根所属 io 线程）里只做
「拷贝 → post 到插件 io 线程」，不在回调里阻塞。

**侧边栏「机器人」栏（client 侧）**：插件同时实现 client 端入口，注册一个名为「机器人」的
侧边栏 tab（面板 id `agentxx_chatbot.bots`），按段显示，段标题统一写成 `标题: 数量`
（`会话: 2` / `人设: 1` / `账号: 1`），段与段之间留一行空白（不画分隔线），列表项统一
`|- 内容` 的前缀，辅助内容一律用 hint 色（和内容的默认色区分开）：

- **会话列表**：每行 = `|- ` + 状态标记 + 群名/昵称，下面两行小字是 `人设 · 群聊 · always`
  与 `id <会话 id>`（平台会话 id，就是配置里 `bind.chats[].id` 要填的值，从快照的
  `chatKey` 第三段取；允许折行，保证窄栏里能整串拖选复制），行尾右对齐显示还在排队、
  还没投给模型的消息条数（有积压才用强调色）；正在跑一轮的会话的状态标记是 `Spinner`
  （加载动画，帧由客户端推进），空闲时用一个 `·` 占位，让各行标题从同一列开始；
- **后台任务**（有任务时才出现）：`|- ` + 状态标记 + 任务名，排队与执行中用 `Spinner`，
  完成 `✓`，失败 / 取消 `×`；
- **人设**：`|- ` + 名字，下面两行小字分别是 `模型 · 会话 2/64 · 绑定 3`（模型空时写
  `默认模型`，没挂上根时追加 `· 未挂载`）与提示词第一行摘录；
- **账号**：一个账号一行（`|- qq_main online`，平台给了原因时附在括号里），最后一行小字是
  全局计数 `收 x · 发 y [· 失败 z]`。

```
会话: 2
|- ⠧ 技术群                    3
     assistant · 群聊 · always
     id 3F2A1B9C8D7E4F5A6B0C1D2E3F4A5B6C
|- · 张三(私聊)                0
     assistant · 私聊 · mention
     id 8C0D1E3F5A7B9C2D4E6F8A0B1C3D5E7F

人设: 1
|- assistant
   gpt-x · 会话 2/64 · 绑定 3
   你是 QQ 群里的助手

账号: 1
|- qq_main online

收 12 · 发 5 · 失败 1
```

示例里的 `⠧` 是加载动画的某一帧，由客户端按 90ms 换帧；插件只声明“这一行在跑”。

数据只有一条来源：agent 侧把运行态整理成 `PanelSnapshot`（`chatbot_panel.h`，结构版本
`kPanelSnapshotVersion = 1`），按主题 `plugin.agentxx_chatbot.panel` 发布；主程序把它转成
`WirePluginData{topic,data}` 下发（`data` 是快照 JSON 文本），client 侧订阅同名频道
`plugin.agentxx_chatbot.panel`（主程序把 `data` 原样发布上去）就能拿到快照。
解析失败或结构版本更高时只记一条警告（含字节数与前 120 字），面板保留上一次的内容。

- **推送时机**：状态真的变化时由 `engine.setChangeHook` 的变更回调（收消息 / 平台状态 /
  通道就绪 / 轮起止 / 模式切换 / 发消息都会触发）推一份；推理中的动画由客户端按 90ms 一帧
  重绘（见 [ui-layer.md](ui-layer.md) §8.7），插件不再按 120ms 推快照；
- **晚接入时的补充推送**：client 侧在频道 `agentxx.client.ready` 与
  `agentxx.client.state`（`connState == "connected"`）时
  各发一次 `send_plugin_data("agentxx.client.plugin.agentxx_chatbot.refresh")`。上行主题
  由 client 侧写全（client 插件自己那一族），服务端原样发布到 agent 总线，所以 agent 侧订阅的
  就是同一个全名；另订阅主程序约定主题 `agentxx.agent.host.client_attached`，有客户端接上
  就补一份；
- **发布方式**：广播表的 `publish_broadcast` 是异步操作约定（提交即返回）：插件 io 线程生成
  快照 JSON 后直接调 `publishPluginBroadcastNoWait`，发布操作由主程序在它自己的 IO 线程
  执行，调用方不等待。早期这里经 `PanelOutbox` + `request_driver` 转一手，是为了避开旧版
  同步接口在插件 io 线程上互等的问题；现在表操作本身异步，直接用广播表提交即可，
  不再持有跨线程的 driver 裸指针；`stop` 后 `started` 已置假，新状态变化不再发布；
- 面板是 `panel` 插槽上的一份内容: 没有侧边栏的精简主程序上注册失败即为降级, 清单里不声明
  任何 client 侧能力名 (旧的三个人造能力名 `agentxx.client.panel` 一类随旧成员一起删除)。

面板文案与组件是纯逻辑（`chatbot_panel.cpp` 的格式化函数 + `chatbot_panel_ui.cpp` 的
`panelItemsOf`），不引用主程序头，`chatbot_core` 模块直测；真实插件全流程（面板注册、
快照渲染、坏载荷不清空、refresh 请求、卸载后面板消失）在 `client_plugins` 模块第 13b 节。

**调试**：`behavior.debugTools`（默认关）打开后注册三个工具 —— `chatbot_debug_inject`
（直接向调度层投一条假消息，不碰平台网络）、`chatbot_debug_outbox`（回看假平台收到的出站，
含被动回复 id / 引用句柄 / @ 目标）与 `chatbot_debug_platform`（拨假平台开关，
`op = expire_passive` 让带 `msg_id` 的发送按「窗口过期」失败，用来验证上面那条降级）。
生产环境不要打开。

**附件**：图片/音频/视频只在模型条目声明了对应能力（`image_input` / `audio_input` /
`video_input`）时才作为多模态附件投给会话；没声明的类型会被上游整轮拒绝（HTTP 400），
且 base64 附件会永久留在会话上下文里每轮重发，所以服务端会先过滤掉，只在输入里给
文件名/大小/路径（详见 `resource/history/media-capability-gating/index.md`）；
普通文件（`file`）不作为附件（框架的
MediaType 只有 image/audio/video），而是把本地路径写进输入 —— 但人设根常常没挂文件系统
插件（`mount.mode: none`），所以小于 `behavior.attachments.inlineTextMaxBytes`（默认 64 KiB）
的小文本文件会把正文**直接内联**进输入（`[#n:附件内容开始]` … `[#n:附件内容结束]`），
更大或二进制的才只给路径。群文件在**被引用消息**的 `msg_elements[].attachments` 里，
不在顶层 `attachments`。

**发附件（QQ 富媒体上传）**：一条消息只带一个附件（平台限制），其余在正文里给路径。
上传先后是 `upload_prepare` → 逐片 `PUT` 预签名地址 → `upload_part_finish` →
`POST .../files {upload_id}` 合并拿 `file_info`，再用 `msg_type=7` 发出；平台没给分片清单时
小文件（≤ 5 MB）走 `file_data` 直传。**字段类型必须按文档**：`file_size` / `block_size` 是
**字符串**数字，分片完成必须带该片的 `block_size`（实际字节数）与 `md5` —— 少给会被服务端
当成坏请求，真机表现就是「附件上传失败: upload_part_finish 失败 (status 500)」。请求体与分片
切法在 `platform/qq/qq_media_request.cpp`（纯逻辑），由 `chatbot_media` 用例覆盖；
`upload()` 的完整流程由 `chatbot_media_io` 用例用本地模拟服务端跑（模拟服务端按文档校验分片
完成请求）。5xx / 传输层失败按平台下发的 `upload_config.retry_delay` / `retry_timeout` 重试，
4xx 不重试。

**人设根能用哪些工具**：由 `personas[].mount` 决定 —— `none` 只有 `chatbot_*` 工具；
`listed` + `list: [插件名, …]` 只挂这几个（chatbot 自己会自动补进名单）；`all` 与实际加载的
全部插件一致（与内置主会话相同）。被挂插件在根上有自己的实例与 args（`mount.args` 里按插件名
覆盖），登记的工具/订阅都只对这个根生效。权限沿用主配置的 `permission` 段；群里没人点
弹窗，需要批准的操作按 `behavior.humanInLoop`（`auto-allow` / `auto-deny`）自动处理。

**已知限制**：当前只实现 QQ（`accounts[].type = "qq"`）与内存假平台（`"fake"`，测试与本地
演示用）；平台差异走 `IPlatform` + `PlatformCaps` 数据表，加平台只需实现接口并把事件规范化
成 `InboundEvent`。

---

### 13.2 `agentxx_paddle_ocr`：本地 OCR 前端

- 工具 `paddle_ocr` 与能力 `plugin.agentxx_paddle_ocr.ocr`（能力两端都登记，工具只在 agent 侧）；
  工具参数 `image` / `keep_structure` / `markdown` / `with_boxes` 与旧版一样，
  参数表见 [插件 README](../../../agent/plugins/agentxx_paddle_ocr/README.md)。
- **推理在 `agentxx_ggml`**：本插件是薄前端，识别经能力 `plugin.agentxx_ggml.paddle_ocr`
  交给 ggml 插件的 paddle-ocr 引擎（模型、阈值、队列都在那边，见 §24）。插件清单用
  `optional_depends: [agentxx_ggml]` 声明这层关系：ggml 没装时插件照常加载，调用时返回
  “无法调用能力”的明确错误。
- **插件参数**只剩两项：`model`（传给 ggml 的 OCR 模型名，空 = 让 ggml 挑唯一一个 OCR 模型）
  与 `task_timeout_ms`（单次调用的等待上限，默认 600000，0 = 不限，最大 24 小时）。
  旧参数（`ppocr` / `det` / `rec` / `layout` / `cls` / `doc_ori` / `unwarp` / `table` /
  `det_model` / `det_thresh` / `rec_model` / `layout_model` / `table_model` / `model_dir` /
  `model_size` / `idle_release_ms`）已搬到 ggml 的 OCR 模型分段，启动日志逐条提示忽略。
- **结果整理**：插件把 ggml 能力返回的 JSON（`lines` / `regions` / `table` / `docAngle` /
  `elapsedMs`）读回成 `OcrOutcome` 再渲染正文：有版面区域时按区域拼（标题加 `#` / `##`、
  表格区域拼 HTML、公式用 `$$` 包起来）；没有区域但有整页表格时输出表格 HTML
  （关了 markdown 或没保留结构时退回按文字行渲染）；两者都没有时把文字行整理成段落。
  表格 HTML 由 ggml 返回的结构 token 与单元格拼成，单元格文字是 ggml 按行中心点填好的。
- **入参**（能力）：`image`（相对路径按 `work_dir` 展开，缺省按进程当前目录；文件不存在时
  直接报错，不调 ggml）/ `keep_structure` / `markdown` / `with_boxes`（下划线与驼峰两种写法都认）
  / `work_dir`。能力调用异步，等待期间每 50ms 看一次插件取消令牌。
- **返回 JSON**：工具与能力都回 `ok` / `text` / `elapsedMs` / `docAngle`（非 0 时）/
  `lines` / `regions`（有版面结果时）；`with_boxes = true` 时正文末尾追加 `[text boxes]`
  与坐标 JSON。
- **平台**：`windows` / `linux` / `macos` / `android` / `ios` 都编（本插件没有平台相关代码），
  推理所在 ggml 插件的平台范围见 §24。
- **只读本地文件**：网络图片与 PDF 由调用方先转成本地图片。
- 限制：公式区域只按行输出并用 `$$` 包起来，不做公式识别。
- 纯逻辑（段落整理、表格 HTML、配置解析、结果 JSON 解析）在 `agentxx_test paddle_ocr`；
  推理的端到端自检在 ggml 插件的 `agentxx_ggml_selftest --ocr`（见 §24.4）。
---

### 13.3 `agentxx_mediaxx`：libmediaxx 媒体工具 (ffmpeg / 频谱 / 副歌 / 取色)

- **随插件分发的文件**：`{exec}/plugins/agentxx_mediaxx/bin/` 下的 `ffmpeg.exe`、`ffprobe.exe`、
  `libmediaxx.dll`（构建从 `resource/ffmpeg/` 拷，`-DAGENTXX_MEDIAXX_BIN_DIR=<目录>` 可换）。
  两个可执行文件的导入表里有 `libmediaxx.dll`，三者必须同目录；少了任何一个就跳过编译该插件。
- **工具 6 个**：
  - `agentxx_mediaxx_execute_ffmpeg` / `agentxx_mediaxx_execute_ffprobe`：进程内调 `mediaxx_execute_ffmpeg` /
    `mediaxx_execute_ffprobe`；参数是 JSON 字符串数组（不含程序名，首项以 `-` 开头时库会补），
    结果 JSON 给 `ok` / `statusCode` / `status` / `stdout` / `stderr`，单路默认保留 30000 字符
    （`output.max_chars` 可改，超出时保留头尾、中间插一行说明）；
  - `agentxx_mediaxx_cancel_ffmpeg`：调 `mediaxx_execute_fftools_cancel`；被取消的那次以 255 结束，
    已经写出的半个文件不删，由调用方处理；
  - `agentxx_mediaxx_audio_visualization`：调 `mediaxx_get_audio_visualization`，频谱与波形写成文件
    （频谱每帧 256 字节 -80~0 dB，波形每帧 1 字节 RMS，10 帧/秒），返回文件路径、帧数与时长；
    数据不内联进会话（一首歌是 MB 级）；
  - `agentxx_mediaxx_analyse_audio_chorus`：调 `mediaxx_analyse_audio_chorus`，输入可以是音频文件
    （插件先自己做可视化）也可以是上一步的两个文件；结果就是库那份 JSON（补一个 `ok`）；
  - `agentxx_mediaxx_analyse_picture_color`：调 `mediaxx_analyse_picture_color`，按文件路径取封面主色。
- **能力**：同名的 8 条短名（主程序补 `plugin.agentxx_mediaxx.`），载荷与工具参数一致，结果 JSON。
  工具里带路径的参数按会话工作目录展开，能力里按进程当前目录展开。
- **附件格式埋点**：`agentxx.agent.media.prepare` 与 `agentxx.agent.media.detect` 两条实现行
  （`mediaxx_attachment.cpp`）。prepare 在附件 MIME 不在接受表里时用 ffmpeg 转格式：默认表
  image `png/jpeg/webp/gif`、audio `wav/mp3`、video 不限制（请求里给了 `accept` 就用请求的）；
  结果写成文件回 `replace`。输出写会话临时目录（接口表 `get_session_temp_dir` →
  `{会话临时目录}/plugins/agentxx_mediaxx/attachment/`），没拿到临时目录时退回插件数据目录的
  `cache/attachment/`。detect 用 ffprobe 读封装名与时长，给出 `type` / `mime_type` / `format` /
  时长。两条实现都排到同一条插件队列上跑，库不可用时回 `{}`（没意见），附件按原样发送。
- **动态加载**：`LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` + `GetProcAddress`，不在
  链接期依赖导入库。库缺失时插件照常加载（路径工具照常可用，执行类工具返回明确原因），
  少了任何一个导出也按“版本不匹配”拒绝加载。文件位置解析顺序：插件参数 `bin.dir` →
  插件目录 `bin/` → 插件目录 → 可执行文件目录 `plugins/agentxx_mediaxx/bin` → 可执行文件目录；
  未命中时错误里列出查过的目录。内置合并编译模式下走第 4、5 项。
- **单线程队列**：所有库调用进插件自己的一条 FIFO 线程。库的 ffmpeg / ffprobe 入口内部本来就
  串行，且它们会替换 libav 的全局日志回调与输出流，同时进库没有意义。阻塞等待写在
  `onWorkerAsync` 的工作池线程里，插件执行线程不被占住（同 `agentxx_paddle_ocr` 的做法）。
- **取消**：等待期间每 `cancel.poll_ms`（默认 50）读一次工具取消令牌；还在排队的任务直接标记
  取消、不再执行，正在跑的 ffmpeg / ffprobe 调一次 `mediaxx_execute_fftools_cancel`。
- **参数**（`plugin.list[].args`，挂载参数可覆盖）：`bin.dir` / `bin.library` / `output.dir`
  / `output.max_chars` / `cancel.poll_ms`。
- **平台**：当前只有 Windows 产物，其它平台跳过编译；放好对应平台的文件后把
  `agentxx_plugin_platform_gate` 的平台名加上即可。
- **自检**：`--target agentxx_mediaxx_selftest`，产物在 `exec/`，跑 ffmpeg/ffprobe 调用、参数
  拒绝、频谱、副歌、取色与取消。
- 限制：`agentxx_mediaxx_execute_ffmpeg` 的参数原样交给库，插件不改写路径（相对路径按进程当前目录，
  不是会话工作目录），要稳定就把绝对路径写进参数；一个工具只能登记一条权限声明，所以
  分析类工具只声明输入文件的读权限。

---

## 14. 构建与平台

> SDK 类型约束的编译期验证：`agent/script/check_sdk_negative_compile.sh` 从测试构建的
> `compile_commands.json` 提取真实编译环境，编译 `agent/test/plugin/negative_compile/`
> 下的片段并断言行为（`positive_control.cpp` 必须编译成功；错误签名如 capability 返回 `int`、
> capability 返回 `int`、tool 返回普通值、跨边界传 STL 参数必须编译失败）。
>
> 插件框架定向探针：`AGENTXX_ENABLE_SANITIZER=ON`（默认开启，与 ASan/UBSan 同一开关）
> 且**非 Release 配置**（`XX_IS_RELEASE_D=0`）时，对 `lib/src/plugin/*.cpp`、`lib/src/plugin/client/*.cpp` 与
> `test/plugin/*.cpp` 追加 `-fsanitize=undefined`
> （运行库经顶层非 Release 的 sanitizer 链接参数注入），不重编第三方依赖；用于 `PluginManager`/
> `ClientPluginManager` 与 header-only 的 Operation/InstanceLifetime 运行时的未定义行为验证。
> Release 配置不含 sanitizer 编译/链接参数，探针一并跳过（否则插桩 TU 会因缺少
> `__ubsan_handle_*` 运行库符号而链接失败）。

- **平台支持**：各插件在自身 `CMakeLists.txt` 开头经 `plugin_platform_support.cmake` 的 `gate` 函数判定；`XX_IS_*_D` 由全项目唯一一份 `cxx_utilxx_base/cmake/xx_platform_macros.cmake` 推导 (插件目录也 include 同一份)，不支持的平台跳过编译 (screen_capture/computer_use/text_selection_monitor 仅 Windows, audio_stream 全平台未实现等); paddle_ocr 声明五个平台 (薄前端，没有平台相关代码); mediaxx 目前仅 Windows (随插件分发的三个文件是 Windows 产物，缺文件时跳过); ggml 声明五个平台，移动端 (Android / iOS) 默认不编 sd.cpp 与 audio.cpp 两个引擎 (`AGENTXX_GGML_SD` / `AGENTXX_GGML_AUDIO` 默认关)，只编 llama.cpp 与 paddle-ocr 引擎
- **内置合并编译**：按 `AGENTXX_PLUGIN_BUILTIN_LIST` 合并进 `libagentxx`；此时 `test_ffi_c_api` 与 `client_plugins` 测试按条件跳过动态库路径
- **产物布局**：独立动态库模式产物统一输出到 `{build}/exec/plugins/<插件名>/` (含 `plugin.yaml` 清单时按目录分派)；插件自带的依赖 (如 ggml 的 `audiocpp.dll`) 放在同一目录即可。Windows 上主程序用 `LOAD_WITH_ALTERED_SEARCH_PATH` 加载插件动态库 (`pluginxx` 的 `loader.cpp`)，依赖从插件所在目录开始找，不必再往主程序目录复制一份 (Linux / macOS 由 `$ORIGIN` / `@loader_path` 得到同样效果)

---

## 15. 实例生命周期与异步约定

> 本节描述主程序 (agent 侧 `PluginManager` / client 侧 `ClientPluginManager`) 与插件之间的
> 实例生命周期、Operation 终态与线程约定。它是插件实现的**必须遵守项**；
> 迁移方案与验收项见 `resource/history/plugin-refactor-2/plugin.md`。

### 15.1 入口与状态机

```
create (纯构造) → start (注册事务) → Ready
Ready ⇄ Disabled            (用户或依赖级联)
Ready/Disabled → Closing → Closed
Closing → CloseFailed → Closing (可重试)
```

- `create`：只分配上下文、查询接口、初始化纯本地字段；不提交工具/能力/事件/
  UI/prompt/graph 注册，不启动不受托管的线程。
- `start`：在**插件执行线程**执行注册事务（没起插件线程时是 IO 线程，见 §15.3）；同步 `notify.done` 返回即视为成功，也可以在表调用完成回调里 `notify.done`（异步事务）。
  失败时返回 `NULL + error`（视为拒绝，主程序回滚本次已生效的注册并撤销实例）。
  回滚范围覆盖工具、能力、事件订阅、资源、prompt 贡献、图类型登记项与
  Client UI 项/命令/订阅（回归含真实 DSO 双端：全部注册后失败 → 无残留 →
  再次加载同名注册全部成功）。
- `stop`：实例停用或关闭时调用，用于撤销插件自管的线程/定时器/订阅；
  可重复尝试，失败时实例保持 `Disabled`/`CloseFailed` 且保留上下文与动态库。
- `destroy`：只在 `stop` 完成且租约归零后调用；不得创建异步工作、不得调用主程序
  注册接口。
- **start/stop 是必备入口**：插件(无论 agent 侧/client 侧)都必须导出
  `agentxx_plugin_{agent,client}_{start,stop}`；缺失时主程序拒绝加载并给出明确原因。
  加载路径不再支持"create 期注册、无生命周期入口"的旧形态。
- SDK：`AGENTXX_AGENT_PLUGIN_EXPORT(Ctx, Name, Ver, Desc, StartFn, StopFn)` /
  `AGENTXX_CLIENT_PLUGIN_EXPORT(...)` 一次生成 `get_info/create/start/stop/destroy`
  五个入口符号 (带异常保护)；手写 `create/destroy` 的插件用
  `AGENTXX_PLUGIN_{AGENT,CLIENT}_LIFECYCLE_EXPORT(Ctx, StartFn, StopFn)` 只生成
  `start/stop` trampoline。

### 15.2 Operation 终态协议

- `start` 返回 `NULL + error` 只表示**拒绝**，此时不得调用 `notify.done`，主程序不产生
  回调；一旦接受（无论同步还是异步 done），主程序保证恰一次完成回调。
- `done` 可从任意线程调用；payload 仅在本次调用内借用，主程序第一步复制。
- 一个 Operation 只产生一个终态：`OK` / `CANCELED` / `FAILED`；终态之后的
  `cancel` 为空操作，不再进入插件代码。
- 取消通过不透明 `PluginxxCancelToken` 查询（`is_canceled`），插件不得把
  `volatile` 标志或 ABI 原子地址当作跨线程同步手段。
- 跨插件互调同时持有 **caller 与 provider 两侧租约**：caller 的完成回调返回前，
  caller 不会被卸载/destroy。

### 15.3 线程与租约

四个角色，一条插件执行线程：

| 角色 | 线程 | 说明 |
|---|---|---|
| 主程序状态（实例表/挂载/注册表/图/定时器/会话） | io 线程 | `PluginManager` / `ClientPluginManager` 的全部状态机与会话业务 |
| 插件代码（回调 + 生命周期入口） | **插件执行线程** | agent 侧由 `AgentHost` 起（`agentxx-plugin`），client 侧由 `ClientPluginManager` 首次加载插件时自动起（`agentxx-client-plugin`，没有开关）；一条线程按受理顺序串行执行所有实例的插件代码 |
| 插件显式委托的工作 | 后台线程池 | `offloadAsync` / `onWorkerAsync` / 磁盘与目录扫描 / `netCall` 等（显式例外，插件自己知道） |
| 插件自管线程 | 插件自己 | JS 引擎的脚本线程等（§15.5） |

派发规则：

- io 线程只做受理、投递、状态机推进，**不再执行插件代码**：工具/图节点/能力行的
  body、`start`/`stop`/`mount`/`unmount`、通道事件、后台任务事件、广播订阅、
  `sleep`/`offload` 的完成回调全部经 `pluginxx::dispatchToPlugin` 投到插件执行线程；
- 投递时取实例租约：拿不到（已进入 Closing / 已禁用 / 执行线程不在）就丢弃并记日志。
  因此“取消/关闭之后不再进入插件代码”与“dlclose 安全”是同一件事；
- 同一实例严格 FIFO（单执行器天然保证），`stop` 走同一条队列 → 一定排在已受理的
  回调之后，`stop` 之后不再受理新的派发；
- 方向约定：**io 线程永不阻塞等插件线程**，**插件线程也不阻塞等 io 线程**。插件在
  回调里调表 = 投到 io 的异步操作，完成回调再投回插件线程；要结果就写成协程
  (`co_await *Async(...)` / `co_await clientTableOpAsync`) 或回调形态，不要等；
- **没有同步等待原语了**: `pluginxx::tableOpSyncWait` 与它的同步桥 (`sync_bridge.h` 的
  固定标记 + 唤醒体、`OpCore` 识别标记后就地回调) 已删除; 运行时与后台任务的 `*Sync`
  便捷形态 (`mountRootSync` / `openChannelSync` / `submitAsyncWorkSync` ...) 同步删除。
  想等结果只能写协程, 不想等结果用提交即返回形态; `boundaries` 规则 16 拦回退;
- **kit 入口没有同步等待形态**: 想等结果只能写协程 (`co_await *Async(...)`), 不想等结果用
  提交即返回形态; 旧的 `refuseOnPluginThread` 已不需要 (已没有可被拒的同步入口), 这样插件不会卡在
  "自己等自己"上;
- **插件代码一律用异步/提交即返回形态**：注册事务写 `finishLater(notify)` +
  `ctx.spawn(...)` + `return later.provider()`，表调用逐条 `co_await`；展示面更新用
  提交即返回的助手 (`clientPushContent` / `Content::publish` / `publishPluginBroadcastNoWait`
  一类，`cb = nullptr` 不产生任何等待)；参考 `example_plugin` / `agentxx_filesystem` /
  `agentxx_system_monitor` 的入口；
- **剩下会阻塞的地方都在线程池/插件自己的线程上**:
  - `create` 期的实例级查询改用协程形态 (`co_await configAsync()` / `argsJsonAsync()` /
    `configPathAsync()` / `languageAsync()`); 加载线程上空等也无好处, 那里同样写协程;
  - `onWorkerAsync` / `offloadAsync` 一类**已经在线程池上**的实现体（阻塞是它的语义）;
  - 插件自有 io 线程上的网络/平台助手 (`netCall` 一类): 它们等的是自己的线程, 不占
    主程序 io 线程;
  - JS 引擎也不再有同步等待: 脚本侧表调用一律返回 Promise。
- **主程序 → 插件方向也不阻塞**：所有插件入口（操作 start/完成回调、渲染器、命令、
  动作、广播处理器、通道事件、`start/stop/mount/unmount`）都经 `dispatchToPlugin` 投到
  插件执行线程，主程序侧等的是协程 (`awaitPluginLifecycle` / `asio::awaitable`)，
  等待期间 io 线程继续跑别的事。各个线程上到底跑什么代码：

  | 阶段 / 入口 | 在哪条线程 |
  |---|---|
  | `get_info` | 主程序 io 线程（只读静态元数据：名称/版本/描述，不调表、不起线程） |
  | `dlopen` / 动态库静态初始化 / `create` | 加载线程（`runLoaderTask`：agent 侧与 client 侧都投线程池；没有线程池时退回调用线程） |
  | `start` / `mount` / 操作体与回调 / `stop` / `unmount` | 插件执行线程（投递后异步等结果） |
  | `destroy` | 卸载线程（约定只释放本地对象：不调表、不起线程；线程与注册已经在 `stop` 里收完） |

  因此“host io 线程或 client io 线程调插件函数”不存在同步等待：要么投递（不等），
  要么协程等待（不占线程）。旧版本 client 侧曾经在 io 线程上直接跑 `create`，
  现在与 agent 侧一致走加载线程池。
- 没配插件执行器的主程序（测试、直接 new 管理器的嵌入方程序）行为与改造前一致：
  `dispatchToPlugin` 就地执行，插件代码与 io 同线程；
- 监控与诊断：单次插件回调超过预算（框架默认 100 ms，嵌入方经 `setPluginCallbackBudget`
  可改；目前没有 yaml 配置键）计入 `overBudget`，并按 (插件, 回调名) **限频告警** ——
  这里量的是墙钟时间，单次超预算分不清“插件真的干了这么久”与“这条线程被系统调度挂起”，
  而只有周期很短的回调（如 `agentxx_system_monitor` 每 5 秒一次的 usage 广播）才会统计到
  这种抖动；所以窗口（5 分钟）内第一次只记 DEBUG，重复出现才 WARN，并给出次数与最长耗时。
  全貌看 `PluginManagerBase::pluginCallbackStats()`（callbacks / 平均 / 最大 / overBudget /
  dropped / unschedulable）与加载快照的 `plugin_executor.over_budget_top`（按最长耗时降序，
  最多 5 条）—— 排查“谁在拖慢执行器”看这两处；
- `scheduler.is_io_thread` 成员名未变（避免 ABI 换代），语义是“当前线程是不是**该插件
  的执行线程**”（没配插件线程时等于 io 线程）—— 它回答“在这里阻塞会不会把插件自己
  卡住”，kit 与 `netCall` 一类阻塞助手用它做安全检查。
- 主程序在卸载/关闭时先阻止新进入，再取消旧操作，再等待全部插件代码与回调返回
  （事件式 idle 通知 + 绝对截止时间），最后 stop/destroy/dlclose；
  超时进入 `CloseFailed` 并保留上下文与动态库（可重试），不会静默泄漏。
- 插件持有主程序分配的 token（如 `host->opaque`）在实例卸载后继续使用时，
  主程序保证**安全失败**：入口返回失败值，不访问已释放对象。

### 15.4 启用/禁用事务

- `disable(name)`：主程序同步移除该实例的注册（工具/能力/事件/资源/prompt 贡献/
  graph/UI），并把 `stop` 事务派发到插件执行线程；级联按直接依赖者递归处理。
- `enable(name)`：主程序恢复启用状态后，由插件的 start 事务重新声明注册
  （start 成功前不恢复主程序侧记录）；启用顺序为"先依赖、后依赖者"，
  用户显式禁用的插件不被级联恢复。
- prompt 以 `(owner, key, sequence, value)` 贡献模型合成：卸载/禁用只删除该 owner 的
  贡献并重新合成，不覆盖其他 owner，也不写回已卸载 owner 的旧值。
- Client 侧动作按钮在渲染时记录 `plugin/generation/owner`，派发到 IO 线程复查：
  同名插件重载后，旧点击一律丢弃。

### 15.5 自管线程插件 (以 JS 解释器引擎为例)

`agentxx_javascript_engine` 是"插件自带专用线程"的参考实现，约束同样适用于其他
自管线程/定时器的插件：

- **线程与运行时都属于 start 事务**：`create` 不启动线程；`start` 创建运行时并启动
  线程、提交运行时注册 (能力)；`stop` 停止线程并释放运行时；`destroy` 只释放本地状态，
  不调用主程序接口。
- **start 里的能力登记走异步形态**：start 跑在插件执行线程上，而且没有同步等表的入口，
  所以登记时交完成回调并返回 provider 句柄，结论在回调里经 `notify.done` 交回；
  失败时先撤掉本次刚起动的引擎线程再报错。
- **stop 必须可重复且不能被调用线程自锁**：插件线程若可能反向调用主程序 vtable
  (主程序在非 IO 线程上发出的表调用会把工作体排队到 IO 线程，即 `startTableOp`)，
  则 `stop` 不得在 IO 线程直接
  `join`；应把 `join` 交给独立收尾线程，并在收尾完成后上报完成通知
  (完成通知允许来自任意线程)。线程空闲时可在调用线程直接收尾 (省一次线程切换)。
- **停止即拒绝新工作**：停止标志生效后不再接受新 Operation；已入队但未开始的任务
  必须在插件线程内按终态终结 (不得执行插件 JS 代码)，已开始的任务观察停止标志后
  按取消完成 —— 满足"所有已接受操作必须终结"。
- **线程空闲判定必须有不变式**：主程序线程据"无在手中任务 + 队列为空"判定可直接收尾，
  因此插件线程取任务/执行定时器与置忙标记必须在同一临界区内完成。
- **主程序线程不等插件线程**：渲染/命令回调改成了异步操作约定（回调可返回 Promise），
  所以 client io 线程不再等 JS 线程；反过来脚本里的表调用也不再同步等主程序 —— 两个
  方向都走“提交 + 完成回调”，不存在互相等死。
- **脚本/子对象注册归属调用方实例**：引擎注册的脚本挂在调用方 (壳插件) 实例上，
  由主程序在该实例停用/卸载时统一撤销；引擎自身的 `stop` 只释放运行时，不假设主程序
  注册表的清理顺序。

异步化后引擎内部需要知道的几条不变式（改动时请一并对照，测试 `plugins`
的 disable→enable 往返与 `client_plugins` 会拓到它们）：

- **实例先登记、再执行脚本**：脚本执行中途会因 `await` 让出 JS 线程，而工具在脚本
  中途就已登记；若等执行完再写进实例表，主程序这时调工具会按“插件已卸载”失败。
  执行失败时把登记撤回并交给延后释放（见下一条）。
- **表调用桥由引擎持有，`user_data` 是一块真实内存**：回调令牌是
  `JsBridgeToken{engine, id}`（堆分配，完成回调自己释放），不能把序号当指针传 ——
  主程序会对 `user_data` 按指针读 8 字节。
- **收尾要“结算”而不是“丢掉”在飞桥**：桥上的 `transform` 可能持有脚本引用
  （如工具的 `execute` 函数），直接丢掉会让这些 gc 对象留在 runtime 里
  （Debug 下 `JS_FreeRuntime` 断言 `list_obj_list`）。引擎停止时循环
  “取消结算 + 泵 job”，因为结算会解出续体、续体还可能再发表调用。
- **上下文与实例的内存必须延后到“没有待执行 job”时再释放**：promise 续体会经
  JSContext opaque 回到实例上（`bridgeCall`），当次任务里析构会 use-after-free。
  引擎用 `retiredCtxs_` / `retiredInstances_` / `retiredBridges_` 三个表，在“队列空 +
  `JS_IsJobPending` 为 false”时才真正释放；定时器只持实例的 `weak_ptr`
  （加载期实例还没进 `plugins_`，按实例键查不到）。

### 15.6 平台支持与验证状态

- **平台 gate**：各插件在自身 `CMakeLists.txt` 开头调用 `agentxx_plugin_platform_gate`
  声明支持平台，列表为空表示**全平台跳过**（无实现）。跳过发生在 `add_subdirectory`
  入口，内置合并清单登记也随之天然跳过。
- 当前平台支持：`screen_capture` / `computer_use` / `text_selection_monitor` 仅 Windows；
  `agentxx_audio_stream` **全平台跳过**（WASAPI 实现未启用，`audio_stream.cpp` 中该分支
  带 `&& false`，仅剩桩实现；实现可用后声明 `windows` 并同步本节）。
  `agentxx_system_monitor` 覆盖 windows/linux/android/macos：Windows 用 PDH + DXGI，
  Linux/Android 解析 `/proc` + sysfs，macOS 用 mach `host_statistics`/`host_statistics64`
  与 IOKit `IOAccelerator`（`PerformanceStatistics`）；其余平台跳过编译。
- **已验证平台**（当前实现的验收范围）：
  - Windows（MSVC 14.51 / VS18，Debug + ASan）：全插件构建（19 个 DSO）、插件专项
    1765/0、扩展回归 2251/0、工具模块 360/0；
  - Linux（GCC 16.1，Debug + ASan/LSan、定向 UBSan、定向 TSan）：插件框架 TSan 0 告警，
    ASan 扩展回归 2179/0；
  - macOS（Apple M1、Apple clang、Debug + ASan）：`agentxx_system_monitor` 平台支持回归
    cpu_gpu 32/0、plugin_multi_instance 80/0、client_plugins 537/0
    （CPU 利用率按 1s 负载对照校验：空载 23%、4 线程 63.8%、8 线程 100%；GPU 利用率与
    显存经 Metal 计算负载对照校验：空载 8% → 满载 100%，GPU 占用系统内存同步上升）；
  - Android：未验证。
- **测试二进制在 Windows 上的运行前提**：工作目录必须是可执行文件所在目录
  （`exec/`），因为插件目录按 `GetModuleFileNameW` 推导；Linux 用 `/proc/self/exe`。
- 平台支持的迁移记录与逐条验证结果见
  `resource/history/plugin-refactor-2/work.md`（1.10、3.6 节）。

### 15.7 注册可逆、独占 slot 与加载失败提示

**注册可逆（贡献集合与重算）**：插件向主程序贡献的注册项分三类，撤销方式都只有一处实现：

- **叠加型**（工具 / 图节点类型 / 事件订阅（含通知型功能埋点频道） / 能力 / 清单资源 skill·memory·mcp）：
  注册时按 owner 记账，禁用时"摘生效、留记录"，启用时由插件 `start` 事务重新声明，
  卸载时全部移除（`AgentResourceApplier::removeAllOwned`）。禁用/卸载后**不会**再把
  某个旧值"还原写回" —— 移除即不再存在，避免把别人后来的贡献覆盖掉。
- **贡献型**（提示词）：提示词不做"备份后写回"，而是记录为
  `(owner, key, sequence, value)` 贡献，有效值 = 首次贡献前的基础值 ⊕ 按 sequence
  应用的全部存活贡献（见 `PluginManager::PromptKeyState`）。因此卸载/禁用只删除该
  owner 的贡献并**重新合成**，其他 owner 的贡献与用户后来的直写都不会被顶掉
  （主程序之外改过该键时，当前值成为新基础值，贡献在其上重新应用）。
- **独占型**（执行图定义 `set_graph_json`）：同一时刻至多一个插件实例占用。
  先到者占用并记录"占用前的定义"，后到者被拒绝（返回非 0，日志给出占用者名）；
  占用者禁用/卸载时恢复占用前的定义（内置图或主程序自定义图）= **回到内置**。
  多插件交替覆盖会让"谁该恢复"无解，因此这里选择显式拒绝而不是静默覆盖。

诊断信息：`PluginManager::registrationInventory(inst)` 给出各分类**当前生效**的注册计数
（不是记录条数），全部为 0 表示该实例在主程序侧已回到基线；`--dump-config` 的加载快照
按插件输出 `registration_total` 等字段与图定义的占用者。

**加载失败提示**：插件框架的日志说明"哪一步失败"，主程序再补一句"照什么改"
（`PluginManager::diagnosePluginPath`）：路径为空、路径不存在、目录下没有 `plugin.yaml`、
清单 YAML 非法/缺字段、清单 `entry` 指向的库文件不存在、库缺少
`agentxx_agent_plugin_{create,start,stop}` 入口符号、`builtin://<name>` 未注册等。
它只读探测，不改变加载行为。

**信任声明**：原生插件与主程序在**同一进程**内运行，加载即信任，插件代码与主程序同权；
权限系统约束的是"模型经工具发起的运行期动作"，不是插件行为。只能加载可信来源的插件
（详见 [security.md](security.md) 的边界说明）。

---

## 16. 协程驱动 (通用 pump/wake 协议 + `PollOneBridge`)

> 本节描述**协程驱动协议**：插件协程与主程序协程在同一主程序 IO 执行
> 序列中交错推进，不额外开线程、不阻塞 IO；等待以"主程序可见唤醒源"为主，插件本地 reactor 上的
> I/O 就绪等待由**声明式受控轮询**（`toolAsync` 的协程体）驱动，见 §16.5。方案与阶段划分见
> `resource/history/plugin-refactor-3/plugin.md`，实施记录见
> `resource/history/plugin-refactor-3/work.md`。

### 16.1 为什么需要它

插件可以自带协程库、事件循环与第三方异步库，而主程序不能把插件私有 reactor 的等待
对象接进自己的执行序列（一个私有 `io_context` 没有跨平台公共 API 能把它注册给另一个
`io_context`）。因此两端只经两类动作协作：

- **driver / pump**：插件申请主程序异步执行一次**有界回调**（推进本地运行时一个有限
  步骤：例如一次 `poll_one`，即一个就绪 handler）；
- **wake**：插件适配器知道本地已有可运行工作时（新 root 首步、主程序回调投递的
  continuation、本地 post），向主程序请求一次 driver 请求；重复 wake 由适配器合并。

主程序不需要知道插件用哪种 coroutine/future/actor，插件也拿不到主程序 executor。

```
主程序 IO 线程                       插件适配器/桥                    插件本地运行时
  │ request_driver ───────────────────▶│ 登记请求 (持实例 lease)
  │◀──────────────────── 请求 (异步) ──│
  │ drive_once() ─────────────────────▶│ poll_one() ───────────▶ 推进一个 continuation
  │                                    │ ◀── 外部完成回调 (post + wake)
  │ drive_once() ─────────────────────▶│ poll_one()
  │◀──────────── done(status, payload) │ 根操作终结 (exactly-once)
```

### 16.2 C ABI (`agentxx.agent.coroutine_runtime`, version 1)

```c
typedef struct PluginxxDriver PluginxxDriver;
typedef void(PLUGINXX_CALL* PluginxxDriveOnceFn)(void* user_data);

typedef struct PluginxxCoroutineRuntimeInterface {
    int32_t  version;      // == 1
    uint32_t struct_size;
    PluginxxDriver* (PLUGINXX_CALL* request_driver)(
        const PluginxxHost*, PluginxxDriveOnceFn, void* user_data, PluginxxString* error_out);
    void   (PLUGINXX_CALL* cancel_driver)(PluginxxDriver*);
    int32_t(PLUGINXX_CALL* is_io_thread)(const PluginxxHost*);
} PluginxxCoroutineRuntimeInterface;
```

**约定（主程序与插件共同遵守）**

1. `request_driver` **任意线程可调用、永不内联**回调：即使调用者就在 IO 线程，请求也
   经主程序任务队列异步投递。否则 root start / completion / cancel 会形成意外重入，
   并失去交错执行的公平性。
2. 一次请求**至多执行一次**回调，且回调只推进一个有限步骤：**不得阻塞、不得等待
   事件、不得同步调用主程序业务接口**；异常必须由插件自己捕获。
3. 插件侧适配器**自行合并 wake**（同一实例同时只登记一次请求）；主程序仍会做去重
   （同一时刻只保留一次已登记的请求）与关闭救援作为最后防线。
4. `cancel_driver` **幂等、非阻塞**：尚未开始的请求之后不再执行回调；正在执行的
   回调不会被强行中断，由插件自己的 root 收尾协议处理。
5. 请求在**排队与执行期间持有实例执行 lease**，因此 `dlclose` 不会越过仍在排队或
   正在执行的插件代码（卸载的 idle 等待必然覆盖它）。
6. 失败语义：`request_driver` 返回 `NULL + error_out` 表示主程序不再提供驱动；插件必须
   把受影响的操作以失败/取消终结，不得静默丢弃（kit 会自动如此处理）。

### 16.3 主程序侧实现语义

- **请求状态机**：`Idle → Running → Finished` 或 `Idle → Finished`（取消），迁移由
  一次 CAS 仲裁，保证"取消后不再执行回调"与"lease 恰好释放一次"。
- **句柄校验**：`cancel_driver` 的 ABI 形态不含 host 参数，主程序无法从实例反查合法
  句柄，因此请求在创建时登记进**进程级地址注册表**（只存 `weak_ptr`，收尾时按地址
  移除）。伪造/过期指针只会被安全忽略并记日志，**绝不解引用**。
- **admission 模式**：请求采用 `lifecycle` 模式的实例 lease —— 实例进入 `Closing`
  后仍允许驱动。这是必需的：关闭的第一步是取消全部 Operation，而插件的取消收尾
  （取消回调 → 唤醒 → 下一个有限步骤）必须能继续跑完，否则关闭必然超时。
  `Disabled`/`Closed` 一律拒绝。
- **关闭救援**：主程序只在**已判定关闭失败**（`waitInflightZero` 超时）时调用
  `cancelPendingDrivers()`，取消仍未开始的请求以免 lease 永久残留并记日志。
  正常关闭不依赖它：kit 在实例上下文销毁时自行 `cancel_driver`。

### 16.4 kit 侧实现 (`detail::PollOneBridge` + `detail::PolledRoot`)

`PluginBase::bridge()` 返回本实例的桥
（每实例一份，无任何进程级可变状态）。

**状态机（三个竞态窗口都覆盖）**

| 状态 | 含义 |
|------|------|
| `readySteps_` | 已投递但尚未执行的本地步骤数（每一步需要一次 `poll_one`） |
| `wakePending_` | 一次显式 `wake` 尚未被请求覆盖（兼容"插件直接向 `local_executor` 投递"） |
| `driverQueued_` / `driverRunning_` | 已申请请求（含 `request_driver` 正在返回的窗口）/ 回调正在执行 |
| `pendingEpoch_` / `nextEpoch_` | 请求世代，用于识别"回调已处理本轮请求"的窗口 |
| `polledRoots_` | 进行中**受控轮询根**数（`toolAsync`/`capabilityAsync`/`graphNodeAsync`/`spawn` 的协程体；0 = 不轮询、不建定时器） |
| `pumpPending_` | 受控轮询判定"该继续驱动"（第二类申请请求理由） |
| `pumpWaitScheduled_` / `pumpWaitOp_` | 已排定的退避定时器（主程序 `scheduler.sleep`）与其句柄 |
| `pollBurst_` | 连续"有进展"步数（用于突发上限让出） |

关键不变量：

1. 每张请求**恰好一次** `localIo_.poll_one()`（一个 host driver ⇔ 一个局部 continuation）；
2. 只有确实还有可运行工作（`readySteps_ > 0`、未覆盖的显式 wake，或有未结束的 polled 操作
   且轮询策略判定需要续票）才申请下一次请求，`poll_one()==0` **不会**在无工作的状态下
   重新排队 —— 空闲时既不占主程序任务队列也不建定时器；
3. 主程序回调完成后只做 `postToLocal(continuation) + wake()`，**绝不在主程序回调栈内
   恢复插件协程**，也不在主程序 IO 线程上跑插件业务代码；
4. 并发投递 N 个步骤最终会得到 N 张请求（不会因 wake 合并只推进一个）；
5. 主程序拒绝驱动/桥停止时，所有未结束的受控轮询根被终结为失败 (`FAILED`)，
   主程序 Operation 因此不会悬挂。

**受控轮询（pump）调度策略**（只作用于 asio 协程体工具的根，见 §16.5）：

```
本轮 poll_one 执行到了 handler（有进展）且 pollBurst_ < kPollBurstMax(256)
    → 立即申请下一次请求        （等待中的 socket/管道/文件就绪能被尽快收走）
否则（无进展 / 达到突发上限）
    → scheduler.sleep 安排一次退避（无进展 10ms；突发上限后让出 1ms）
      → 到期回调只 request_driver（不恢复插件协程）
polledRoots_ 归零
    → 取消已排定的退避，之后不再申请请求（空闲零开销）
```

**根的生命周期（`PolledRoot`）**

- 协程是 `asio::awaitable`，其**帧由 asio 自己持有**（completion handler / 本地 reactor
  销毁时统一释放），因此 `PolledRoot` 不销毁帧，只做"终态上报 + Job 回收"的
  exactly-once 仲裁（正常完成 vs 桥停止时放弃，用一次 CAS 决定）；
- 正常完成：`detail::runPolledPumpJob` 认领 → 注销登记（`polledRoots_` 递减，必要时
  停止 pump）→ 上报终态 → 执行清理回收 `Job`；
- 桥停止：`failAllPolledRoots` 把未结束的根整批摘下 → 每个根按 `FAILED` 上报一次 →
  执行清理回收 `Job`；挂起的帧随本地 reactor 销毁而释放；
- 释放动作**不能**放在上报之前 —— 被放弃的根可能正在 driver 内执行，其输入
  (`RootRequest`/`OpCtl`) 仍被协程以引用使用。

**已接桥的 kit 路径**

| kit 组件 | 桥接语义 |
|----------|----------|
| `toolAsync` / `capabilityAsync` / `graphNodeAsync`（体返回 `asio::awaitable<...>`） | 首步由 host driver 推进；start 内不跑插件协程 |
| `spawn`（后台任务） | 同上（首步不在调用方栈内执行） |
| `sleepAsync(ctx, ms)` | 主程序计时器适配：到期回调只 post + wake |
| `callToolAsync` / 表调用 `co_await *Async(...)` | 主程序回调式完成：完成回调只 post + wake，协程在下一轮驱动里继续 |
| `offloadAsync(ctx, work)` | **工作体仍在主程序工作线程池**（显式例外），只有完成后的恢复回到 driver 序列；池由主程序在创建插件管理器时注入（见下方"offload 线程池来源"） |
| `toolAsync` 的 asio 协程体（等内核就绪对象） | **受控轮询**：业务体跑在桥的本地执行器上，由"有进展立即续 + 无进展 10ms 退避 + 突发上限 256 后让出 1ms"推进（见 §16.5） |
| 同步能力体（返回 `std::string`） | 不变（同步路径本就不需要驱动） |

`bridge().local_executor()` 暴露本地执行器，插件可用 `asio::co_spawn` 把自己的
`asio::awaitable` 排进同一序列；这些 awaitable 需要等待"有主程序可见唤醒源"的操作
（主程序回调适配器 / 主程序计时器 / 已 post 的 continuation），或者改用 asio 协程体
声明"该操作用受控轮询驱动"（见 §16.5）。

**offload 线程池来源**：`PluginManager::setWorkerThreadPool()` 由创建方注入 ——
`AgentHost` 注入进程共享池，`BaseAgent` 自建管理器时注入本 agent 的
`AgentContext::threadPool`。`postToWorkerThread` 的取值顺序是 注入池 → 主 agent 上下文
的池 → 管理器自建私有池（只建一次，记一条警告日志），因此 agent 上下文未挂载、
已释放或原有池不可用时，插件阻塞工作（`onWorkerAsync` / `offloadAsync`）仍能执行，不会统一报
`plugin offload: no thread pool`。

### 16.5 受控轮询（`toolAsync` 的协程体）与明确不支持

**为什么需要它**：`poll_one()` 只能"执行已就绪的 handler"，不会让**插件本地 reactor**
上的等待对象到期。因此"业务体本来就是 asio 协程、等待的是 socket/管道/文件/本地 timer
的 I/O 就绪通知"这类工具（websearch 的 HTTP、execute_command 的子进程管道、filesystem
的 `asio::stream_file`），在没有 wake source 时无法被推进。

**方案：声明式受控轮询（`toolAsync` 的协程体）**。插件在注册时就**声明**"该工具需要受控轮询
驱动"（而不是隐藏轮询），参数显式且可观察：

| 项 | 值 | 说明 |
|---|---|---|
| 触发条件 | `polledRoots_ > 0` | 只在有未结束的 polled 操作时轮询；空闲零请求、零定时器 |
| 有进展 | 立即续票 | 本轮 `poll_one` 执行到了 handler（就绪事件被收走） |
| 无进展 | 退避 10ms | `PollOneBridge::kPollIntervalMs`，经主程序 `scheduler.sleep`；到期回调只 `request_driver` |
| 突发上限 | 连续 256 步后让出 1ms | `kPollBurstMax` / `kPollBurstYieldMs`，避免同实例自循环独占插件执行线程 |
| 取消 | 置取消标志 + 取消已排定的退避 + 取消写入 `CancelRegistry` | 插件不必等满一个退避时间片即可看到取消并结束根 |
| 无 driver 的主程序 | 不支持 | `coroutine_runtime` 是主程序必备能力：缺失时 kit 无法推进协程（驱动请求失败会终结未结束的根并记日志），不再有 offload 降级路径 |

业务签名与老的同步体 5 参数形态同形（只是返回 `asio::awaitable<std::string>`），注册入口是 `toolAsync`，因此迁移
通常只是换一个注册函数名：

```cpp
tool(ctx, ref, name, depict, schema,
    [](Ctx& c, std::string_view args, std::string_view tid, std::string_view workDir,
       const PluginxxCancelToken* cancel) -> asio::awaitable<std::string> {
        ArgReader reader(args);
        co_return co_await doSomethingAsync(reader.raw(), c.workDir(tid));
    });
```

代价与约束（必须与实现一起遵守）：

1. **10ms 量子**：单实例等待期间 ≈100 次/秒驱动（每次 ≈1 个主程序 post + 1 次
   `epoll_wait(0)`），等待阶段最坏多 10ms 延迟（网络/子进程可接受）；实现为常量便于调优。
2. **重 CPU 段不得留在 polled 协程里**：它运行在插件执行线程上（没配插件线程时就是主程序 io 线程；
   有独立插件线程时是那条，但仍会拖慢同一线程上的其它插件回调 / 触发主程序看门狗告警）。
   目录遍历 / 全文件扫描 / 向量相似度用 `onWorkerAsync` 包一层交给工作池；确需在
   polled 协程内做重计算的用 `offloadAsync` 显式卸载。
3. **polled 协程内只用 asio 形态**：计时用 asio 原生 `steady_timer`（pump 下可用）或
   `pluginxx::sleepAsync`，表调用一律 `co_await *Async(...)`，重 CPU 段用 `offloadAsync` 卸到工作池；
   不要在这里自旋等外部线程（那会把插件执行线程占住，同实例其它回调跟着卡）。
4. **可替换性**：将来实现 `wait_source`（主程序等待插件交出的 fd/handle）或主程序侧 IO
   服务后，只需把"何时申请下一次请求"的策略从"10ms 退避"换成"就绪通知"，polled 工具
   的业务代码与 ABI 形态不变。

**仍然明确不支持 / 需要显式例外**：

- **未声明 polled 却依赖私有 reactor**：仅依赖私有 `io_context` 的 socket/timer/
  process/file 等待**不会**被桥推进。桥在同一实例持续 8 次 driver 无进展且仍有活跃根时
  输出一次警告（"awaited work has no host-visible wake source"），提示改用
  ①主程序回调式完成（适配器 post + wake）②主程序计时器（`co_await sleepAsync`）
  ③`toolAsync` 的 asio 协程体 ④显式受限工作线程（`onWorkerAsync`，并在
  能力说明里标注）；它不会自旋，因此警告之后请求数不再增长。
- **误用检查**：首次驱动会校验是否运行在插件的执行线程上（`scheduler.is_io_thread`，
  语义见 §15.3），不符时记日志。

### 16.6 内置插件迁移状态

- **所有使用 kit 的插件自动接桥**：`toolAsync`/`capabilityAsync`/`graphNodeAsync`/`spawn` 与
  表调用、`sleepAsync`/`offloadAsync` 的恢复路径都已走驱动序列，插件
  业务代码无需改动。
- **已迁移到 asio 协程体**：

  | 插件 / 工具 | 依据 |
  |---|---|
  | `agentxx_websearch`：`web_search` / `web_fetch` (`format` = markdown\|raw) | 实现体本就是 asio 协程（`co_await HttpClient::*Async`）；网络等待不再占用主程序工作线程池，同实例的 HTTP keep-alive 连接池天然复用 |
  | `agentxx_execute_command`：`execute_bash_command` / `execute_windows_command`（Boost.Process v2 分支） | 子进程管道/计时器绑定协程 executor；并发多命令共享同一 poll 序列与同一个本地 reactor，不再各占一个池线程直到超时 |
  | `agentxx_filesystem`：`read` / `write` / `edit` | `asio::stream_file` 异步读写；文件 IO 真异步（可用性经 `utilxx_base::isAsyncFileIoSupported()` 判断：编译期宏 + 运行时 io_uring 探测），避免大文件读写占用池线程 |

- **保持阻塞实现（显式例外，经 `onWorkerAsync` 交给工作池）**：
  - `agentxx_filesystem`：`list` / `glob` / `grep` —— 目录遍历 + 全文件扫描 + 正则/编码
    转换属 CPU/阻塞 IO（asio 无异步目录 API），放进 pump 只会阻塞同实例其它工具；
  - `agentxx_execute_command`：非 Boost.Process v2 的 popen 回退分支（同步实现）；
  - `agentxx_filesystem`：文件异步 I/O 不可用环境（同步回退，同样经 `onWorkerAsync` 交给工作池）
    —— 可用性统一经 `utilxx_base::isAsyncFileIoSupported()` 判断：
    编译期未启用 asio 文件 I/O（`ASIO_HAS_FILE` / `BOOST_ASIO_HAS_FILE` 均未定义），
    或 Linux/Android 上运行时无法创建 io_uring 环（容器/虚拟化的 seccomp 过滤
    ——`/proc/self/status` 的 `Seccomp: 2`——会拦截 `io_uring_setup`，操作系统内核版本过旧时返回
    `ENOSYS`）；判断结果按进程缓存，测试可经 `setAsyncFileIoSupported(false)` 强制
    关闭以覆盖同步回退路径；
  - `agentxx_rag_search`：embedding 网络段先把实现体恢复为协程形态（其注释记录了
    "原版 asio 协程接口改为同步实现"）再迁移；分块/相似度等 CPU 段继续 `offloadAsync`（**二期**）。
- **保持现状（无私有 reactor 等待）**：codegraph / planning / system_monitor / math /
  string / system / JS 系插件；JS 引擎是既有"自管线程 + notify"正确形态。
- **`ClientPluginManager` 的 `asio::thread_pool(1)`**：只用于 `dlopen`/entry 这类不可避免的
  阻塞动态库工作（entry 内的注册动作仍经 vtable 投递回 IO 线程），保持为独立、可关闭的
  后台设施；client 侧插件不产生需要驱动的协程根，因此 client kit 不创建桥
  （主程序已暴露同一 IID，后续需要时可直接接入）。
- **样例**：
  - `example_plugin` 的 `example_bridge` 工具：两个"真实唤醒源"（主程序计时器 + 主程序回调式互调）与桥诊断字段；
  - `example_plugin` 的 `example_polled_timer` 工具：**受控轮询**样例 —— 在插件本地 executor 上 `co_await`
    3 次 asio `steady_timer`，返回实测耗时与 `driverAvailable/onHostIoThread/pumpOnStart`。

### 16.7 验证

| 层次 | 用例 |
|------|------|
| C ABI | `test_plugin_abi_c17.c`：协程驱动表 8 字节对齐、`version/struct_size` 偏移、版本号；C++ 侧逐项对照（`plugin_runtime`） |
| 主程序请求 | `plugin_runtime`：恒异步、每票至多一次、取消后不再执行、排队持 lease、幂等取消、伪造句柄安全忽略、Closing 允许 / Closed 拒绝、空回调返回 `NULL + error_out` |
| kit 桥接 | `plugin_bridge`（伪主程序 C ABI 驱动）：不内联、每票一次 `poll_one`、空闲不自旋、wake 三个窗口不丢、主程序回调不重入、取消唯一终态、拒绝驱动即终结、stop 取消排队请求、多实例隔离 |
| kit 受控轮询 | `plugin_bridge`：首步不内联、有进展立即续票、无进展恰好一次 10ms 退避（不新增请求）、根结束即停止轮询（取消已排定的退避）、取消会取消已排定的退避并只产生一个 `CANCELED` 终态、`stop` 时未结束的 polled 根按 `FAILED` 终结一次并回收 `Job`、突发上限触发 1ms 让出 |
| 全流程 | `plugins`：`example_bridge` 与 `example_polled_timer` 经真实主程序执行，断言 `driverAvailable/onHostIoThread/pumpOnStart`、"插件挂起期间主程序任务仍在推进"（同一 IO 序列交错执行）与 asio 原生 timer 真正到期；1000 并发工具调用压力用例 |
| 全流程（迁移插件） | `plugins`：`agentxx_filesystem` read/write/edit（受控轮询）+ list（offload）同一实例共存；`agentxx_websearch` 经本地回环 HTTP 服务完成 `web_fetch`（markdown 与 raw 两种 format）与 6 路并发（互不阻塞）；`agentxx_execute_command` 在 `sleep 5` 挂起期间卸载 —— 取消收尾、pump 停止、inflight 归零且耗时远小于命令自身超时 |
| 内存 | `plugin_bridge` 单独运行 0 泄漏；插件专项 ASan+LSan 与重构前基线逐项一致（4480 字节 / 64 处），含受控轮询新增用例（操作进行中时卸载/放弃的路径）后不变 |

---

## 17. 接口表版本与基线 (改动规则)

> 本节是**改接口表时唯一的操作依据**。2026-10 做过一次一次性重置: 全部表的
> `version` / `MIN_VERSION` 重置为 1, 基线 = 当时的完整布局, 从此"老布局长什么样"不再关心。
> 重置之前的主程序/插件二进制不再受支持 (会明确失败, 不会静默错调)。

### 17.1 四种机制的分工

| 机制 | 回答的问题 | 谁维护 | 变化时的动作 |
|---|---|---|---|
| **IID** | 是不是这张表 | 字符串常量 (人) | 破坏性改动 / 语义级别无法共存 → 新 IID |
| **版本对** (`version` + `MIN_VERSION`) | 约定是第几级、带哪些语义保证 | 人 (测试锁定) | 追加成员或语义变化 → `VERSION` +1; 不再兼容老版本 → `MIN_VERSION` +1 |
| **`BASELINE_SIZE` + `struct_size`** | 我能安全读多少字节 | 编译器 (`offsetof` / `sizeof`) | 追加成员 → 只加在表尾 (基线不变, 成员偏移自动变大) |
| **能力名字符串** | 支持不支持某个可选功能 | 人 (清单 / 能力表) | 与 ABI 无关的功能开关, 优先用它 |

四件**缺一不可**: 只有版本号没有长度 → 忘了给新增成员加守卫就是越界读; 只有长度没有
版本号 → "布局不变但语义变了"没有任何信号; 只有长度与版本号没有能力名 → 每个可选功能
都得占一个表成员; 没有 IID → 无法表达"这是一份新约定"。

### 17.2 每张表四件套 (硬要求)

| 项 | 形态 | 谁写 | 作用 |
|---|---|---|---|
| **IID** | `#define X_INTERFACE_<名> "命名空间.名字"` | 人 | `query_interface` 的键 |
| **`struct_size`** | 表头第 2 个字段 | 主程序加载时填 `sizeof(表)` | 能安全读多少字节 |
| **`version`** | 表头第 1 个字段 + `X_VERSION` | 主程序填 `X_VERSION` | 语义档位 |
| **`MIN_VERSION`** | `#define X_MIN_VERSION` | 人 (当前恒为 1) | 本头能配合工作的最低表版本 |
| **`BASELINE_SIZE`** | `#define X_BASELINE_SIZE sizeof(表)` | 人 (追加时改成 `offsetof`) | 所有提供该表的主程序都应具备的字节数 |

`pluginxx::InterfaceMeta<表>` 特化 (在 `agentxx/plugin/api/plugin_interface_meta.h` 与
`pluginxx/api/interface_meta.h`) 把 `MIN_VERSION` / `BASELINE_SIZE` 交给 SDK 的判定函数。
测试模块 `boundaries` 逐表校验四件套齐全、`MIN_VERSION <= VERSION`、特化数量等于表数量。

### 17.3 判定规则

- **整表可用**: IID 命中 且 `version >= MIN_VERSION` 且 `struct_size >= BASELINE_SIZE`
  (实现在 `pluginxx::validateInterface`, 由 `queryInterface<Interface>` 调用);
- **某成员可用**: 基线以内的成员由整表门槛保证; **追加段成员**必须用
  `interfaceHas<&表::成员>(t) && t->成员` 判定 —— 只判空不够, 越过对方表尾读到的是相邻内存;
- **语义档位**: `interfaceHasVersion(t, n)` (布局不变、含义变化时用)。

### 17.4 追加策略

1. **成员只能追加在表尾**; 插到中间视为破坏性改动 (换 IID);
2. 追加成员: `BASELINE_SIZE` **不变** (值改为 `offsetof(表, 第一个追加成员)`),
   `VERSION` +1, 受影响调用点改用 `interfaceHas`, 表头"追加历史"补一行;
3. 语义变化 (不改布局): `VERSION` +1, 头文件写清从哪个版本起语义是什么,
   调用点用 `interfaceHasVersion` 判定; `MIN_VERSION` 不动;
4. **不再兼容老版本**: 优先换 IID; 确实要同 IID 硬切时提升 `MIN_VERSION`
   (会拒掉所有低于它的主程序/插件), 并在 `CHANGELOG` 与本节点名;
5. **禁止**: 重排成员、改成员签名、删除成员 —— 三者都可能不改变结构体大小, 版本号与
   `struct_size` 都拦不住, 会静默调到隔壁函数。要改就换新 IID;
6. `boundaries` 的"成员顺序清单"规则冻结了每张表的成员顺序: 重排/删除会让它失败。

### 17.5 跨边界结构体 (spec / input)

同一句话: **填充方填 `struct_size` (自己写入的字节数), 读取方按它 gate**。

| 方向 | 结构体 | 填充方 | 读取方 | 何时需要 gate |
|---|---|---|---|---|
| 插件填 → 主程序读 | spec (`AgentxxPluginToolSpec` / `AgentxxOverlaySpec` …) | 插件 | 主程序 | 老插件 (短) + 新主程序 (长): 读尾部字段前必须判长度 |
| 主程序填 → 插件读 | input (`AgentxxUiActionContext`) | 主程序 | 插件 | 新插件 (认识长布局) + 老主程序 (填得短): 读尾部字段前必须判长度 |

判定 (`agentxx/plugin/api/plugin_spec.h`):
`specSizeOk<Spec>(len)`: `0` (基线布局, 零初始化的默认值) 与 `>= 基线` 接受, 其余拒绝;
后续加字段时用 `specHas(&Spec::字段, 对方给的长度)` 判可读。

新增可选字段的步骤: 字段加在**结构体尾部** → 对应 `AGENTXX_*_SPEC_BASELINE_SIZE` 保持
不变 → 读取方读该字段前 `specHas` 判定 → 填充方把 `struct_size` 填成 `sizeof(Spec)`。

### 17.6 以后怎么改 (操作手册)

**加一个可选能力 (首选)**
1. 优先新增**接口表** (新 IID) 或**能力名字符串** (`plugin.yaml` 的 `optional`);
2. 两者都不合适 (必须往已有表里加) → 按 §17.4 第 2 条追加, 跑 §17.7 的用例。

**改某个成员的语义 (布局不变)**
1. `VERSION` +1, 头文件写清 v2 起含义/返回值有什么变化;
2. 调用点需要新版语义时 `interfaceHasVersion(t, 2)`, 否则按 v1 语义兼容处理;
3. `MIN_VERSION` 不动, 不换 IID (除非两套语义无法共存)。

**真的要破坏兼容**
1. 首选换 IID (新表名, 插件按"表缺失"降级);
2. 必须同 IID 硬切 → `MIN_VERSION` +1, 并在 `CHANGELOG` 与本节点名。

**永远不要做**
- 重排成员、改成员签名、删除成员;
- 追加成员却忘了把 `BASELINE_SIZE` 留在旧值 (老主程序会被误判整表不可用) 或忘了加
  `interfaceHas` (越界读);
- 用 `MIN_VERSION` 表达"我加了新成员" (那等于把所有老主程序判死)。

### 17.7 验证

| 层次 | 用例 |
|------|------|
| 判定规则 | `plugin_runtime`：整表判定 (`version` 低 / 表长不足 / 更高版本 + 完整长度)、`interfaceHas` 三态、`interfaceHasVersion` 两态、`specSizeOk` 三态、`specHas` 两态 |
| 布局冻结 | `plugin_runtime`：9 个跨边界结构体的字段偏移与大小断言 (含 6 个零成本改动、3 个 +8) |
| 四件套 | `boundaries`：逐表 IID / `VERSION` / `MIN_VERSION` / `BASELINE_SIZE` 齐全、`MIN_VERSION <= VERSION`、`InterfaceMeta` 特化数 = 表数 = 26 |
| 成员顺序 | `boundaries`：成员顺序清单逐表比对 (防重排 / 防删除) |
| 长度门槛 | `plugin_runtime`：`specSizeOk` 三态与 `specHas` 两态的正反例 |
| C ABI | `test_plugin_abi_c17.c` + `plugin_runtime`：C 与 C++ 两侧逐项对照 |

---

## 18. 主程序与多 agent 挂载

一次加载是进程的事, 注册一次是 agent 的事: 插件只 `dlopen`/`create`/`start` 一次,
每个 agent 各自"挂载"它, 挂载时插件才声明本 agent 要用的注册项。这一节说明两侧职责、
引用怎么传、挂载生命周期与配置写法。

### 18.1 两层结构

```
AgentHost（进程级容器, 一份; FFI 每个句柄一份）
└── PluginManager（插件管理器, 进程一份）
     ├── 实例表: 每个插件一条 (dlopen + create + start 各一次)
     └── 挂载表: 每个 agent 一条 PluginMount
          ├── 记录: 本挂载上该实例注册了什么 (工具/提示词/功能埋点/图/资源/订阅)
          └── 该 agent 的实体: 工具注册表项 / 中间件链上的派发器 / 提示词贡献 …
```

- **进程级 (在 `start` 里做)**: 起线程、建连接、订阅主程序总线、声明能力
  (`register_capability`)。能力是进程级的, 同一实例重复声明按幂等成功;
- **agent 级 (在 `mount` 里做)**: 工具、提示词贡献、功能埋点、广播订阅、
  图节点类型、图定义、声明式资源 (skill/memory/mcp)。**在 `start` 里做这些会被拒绝**
  (`AGENTXX_RESULT_ERROR_NO_AGENT`, 无副作用);
- 拆挂载只撤销该 agent 的实体, 插件实例与它的线程/连接留在进程里给别的 agent 用。
  插件 `stop` 与 `destroy` 只在整个插件被卸载/主程序关闭时发生。

### 18.2 agent 引用 (`PluginxxScopeRef`)

挂载时主程序把 `agent_id` + 挂载序号交给插件的 `mount` 回调
(`AgentxxPluginAgentMountSpec`, 含 `agent_id` / `agent_name` / `work_dir` / `language` /
`model_json` / `config_json` / `mount_seq`)。插件把它存进自己的 per-agent 状态
(SDK: `agentxx::plugin::AgentRef`, 多挂载用 `MountStore<T>` 按 id+seq 索引),
之后每次 agent 级调用把它作为第一个参数传回:

```cpp
// per-agent 状态 (每个挂载一份; 拆挂载时释放)
struct State { agentxx::plugin::AgentRef ref; int counter = 0; };

static void* mountForAgent(MyCtx& ctx, const AgentxxPluginAgentMountSpec* spec,
                           const PluginxxOperatorNotify* notify, PluginxxString* err) {
    auto* st = new State{agentxx::plugin::AgentRef(*spec)};
    ctx.iface.tools->register_tool(host, st->ref.ptr(), &toolspec);  // 只登记到本 agent
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return st;                                                     // 原样交回 unmount
}
```

规则:
- `raw()`/`ptr()` 是**借用视图** (指向 `AgentRef` 内部字符串), 只在对象存活期间有效,
  不要保存返回值;
- 同一个 `agent_id` 卸载后重新挂载会拿到**新序号**, 上一轮的引用自动失效 (注册被拒);
  `seq == 0` 表示不校验 (仅 FFI / 测试自行构造引用时用);
- 引用无效时: 注册类返回 `AGENTXX_RESULT_ERROR_NO_AGENT` 并记一条 WARN
  (带收到的 `agent_id`/`seq` 与本进程现有挂载), 读取类返回 `-1`;
- 会话、事件、工作目录、取消状态这些**落在具体 agent 上**的查询都按引用定位,
  多 agent 下不会串到主 agent。

### 18.3 挂载的建立与拆除

| 时机 | 动作 |
|---|---|
| 启动 | `AgentHost::create` → `loadPluginsAsync()` (逐个 create + start) → 各 agent `init()` 的 `plugin_mount` 步骤 `mountAgentAsync(ctx)` |
| 运行期加载插件 | 已建立的挂载会**自动补挂**该实例 |
| 禁用插件 | 各挂载同步摘掉注册 (记录保留), 插件 `unmount` 回调稍后在 IO 线程补调, 实例不 `stop` |
| 启用插件 | 只做"没挂就挂": 插件在 `mount` 回调里重新声明, `start` 事务照常跑 |
| agent 关闭 | `AgentContext::shutdownPluginsAsync()`: 拆本 agent 的挂载 → 管理器关闭 |
| 插件卸载 | 全部挂载拆干净 → `stop` → `destroy` → `dlclose` |

挂载是**幂等**的: 同一个 agent 重复 `mountAgentAsync` 不会重新登记, 序号也不变。
挂载失败只回滚该 agent 上的注册 (插件实例保留, 可以给别的 agent 用)。

### 18.4 配置: `plugin.list` 与 `plugin.mount`

```yaml
plugin:
  list:                       # 加载 (进程一次): 路径 / 启用 / args
    - path: builtin://agentxx_filesystem
    - path: ./plugins/my_plugin
      args: { level: 2 }      # 加载级参数 (进程级)
  mount:                      # 挂载 (每个 agent 各一份)
    policy: all               # all | none | listed
    list: [agentxx_filesystem]  # policy=listed 时挂哪些
    plugins:
      - name: my_plugin
        args: { mode: strict }  # 挂载级参数 (与加载 args 合并后交给 mount 回调)
```

- 子代理与插件自己创建的根默认 `policy: none` (最小权限);
- 挂载级参数合并结果就是 `mount` 回调里的 `config_json`;
- 挂载策略与参数属于**真正跑 agent 的那一侧** (服务端), 界面进程不参与。

### 18.5 会话存储根独占

会话以 `(存储根, sessionId)` 定位: 不同存储根可以同名, 同一存储根必须独占
(进程内的会话写租约可重入, 撞了不报错只会静默串数据)。所以 agent 开始用某个存储根前
先登记 (`SessionClaims::claimStoreRoot`), 路径规范化 (绝对路径 + 消解符号链接 +
去掉末尾分隔符; Windows 统一小写) 后相同即冲突: 记 ERROR 并拒绝该 agent,
而不是等到写库时才发现。

### 18.6 诊断

| 入口 | 内容 |
|---|---|
| `agentxx.agent.mount.list` / `.get` | 挂载摘要 (agentId / agentName / workDir / language / mountSeq / 已挂插件) |
| `agentxx.plugins.list` | 每项带 `mount_count` / `mount_agents` (装了但没挂到谁身上一眼可见) |
| 加载快照 `plugins` | 进程角度: 每插件挂载数、挂到哪些 agent、清单资源、禁用原因 |
| 加载快照 `plugins_agent` | 本 agent 角度: 本挂载装了哪些插件、各自实体计数 (`registration_total` 为 0 = 已回到基线) |
| `--dump-diagnostics` | `## plugin mounts` (挂载清单) 与 `## session store roots` (存储根 -> agent) |
| 日志 | 挂载完成 INFO (agent/序号/实例数); 引用无效与注册冲突 WARN (带 agent_id/seq) |

### 18.7 验证

| 用例 | 覆盖 |
|---|---|
| `plugin_host_mount` | 一份管理器 + 多个 agent: 工具/提示词/功能埋点实现行/事件按挂载分开, 重复挂载幂等, 工具名冲突, 挂载失败只回滚该 agent, 引用校验, 20 张表可查, 拆挂载与关闭收尾 |
| `plugin_multi_mount` | 真实示例插件 `example_multi_mount`: 计数与 `config_json` 按挂载隔离、重挂归零、旧引用失效 |
| `plugin_multi_instance` | 多实例三条硬性规则 (两个管理器各一实例) |
| `plugin_runtime` / `plugin_cleanup` / `plugin_dispatch` / `plugin_feature` / `plugin_resources` | 挂载语义下的注册可逆与清单 |
| `agent_host` | 会话存储根独占 (冲突拒绝 / 幂等 / 释放后可复用) |


---

## 19. 会话运行时 (`agentxx.agent.runtime`)

### 19.1 为什么需要一张新表

插件的 `create`/`start` 全程各一次 (§18), 所以插件做"QQ 群机器人"这类应用时,
不能靠"再加载一个自己"; 它需要的是**一个自己的根 agent**:

| 想换的内容 | 只能表达在 |
|---|---|
| 系统提示词、工具白名单、插件挂载、模型 | `AgentConfig` (agent 级) |
| 上下文、模型选择、工作目录、权限边界、share_store | `sessionId` (会话级) |

会话级表达不了第一类, 因此本表把"挂根 + 在根上开会话通道"做成插件可用的入口。

三个概念:

| 概念 | 职责 | 不管 |
|---|---|---|
| **根 (root)** | 挂到容器上的 agent, 一份 `AgentConfig` | 不持有会话 |
| **通道 (channel)** | 一个 `sessionId` 的驱动壳: 输入 / 事件 / 中断 / 查询 | 不建 agent |
| **触发器 / 定时器** | 把事件或时间转成某条通道的输入 | 不解析业务语义 |

### 19.2 入口

| 分组 | 入口 | 说明 |
|---|---|---|
| 根 | `mount_root(spec)` | 建根 (异步 init; 受理后经 `payload` 交回 root id); **只能在 `start` 调用** |
| | `unmount_root(root_id)` | 摘根 (先关其通道) |
| 通道 | `open_channel(spec)` | 一个 `sessionId` 一条通道; 根未就绪时自动排队; 受理后经 `payload` 交回 channel id |
| | `close_channel(id)` | 关通道 (最后一条事件固定 `CLOSED`) |
| 输入 | `send_input(id, input_json)` | 输入 JSON 与 FFI 同构 (`text`/`attachments`/`model`/`delivery`) |
| | `cancel(id)` / `select_model(id, model)` | 取消当前轮次 / 换模型 |
| | `respond_interrupt(id, interrupt_id, values_json)` | 应答 HIL 询问 (`{"values":{...}}`); 中断展示行由服务端写入并在应答后以 update_message 更新状态与结果文本 |
| 查询 | `get_channel_state(id)` | 通道状态 JSON (不含消息正文) |
| | `get_context_messages(id)` | 通道会话的 LLM 上下文 (JSON 数组文本) |
| | `list_runtime()` | `{roots:[{rootId,name,state,configSummary,channels}], triggers, timers}` |
| 事件驱动 | `register_trigger(spec)` | 订阅主题 → 按策略投递; 受理后经 `payload` 交回 trigger id |
| | `unregister_trigger(id)` | 注销触发器 |
| | `emit_event(topic, payload)` | 发一条 `std::string` 事件 (任意线程, 立即返回) |
| 定时 | `register_timer(spec)` | 一次性 / 周期; 受理后经 `payload` 交回 timer id |
| | `unregister_timer(id)` | 注销定时器 |
| 后台任务 (v2) | `submit_async_work(spec)` | 提交后台任务; 结果发到固定事件 `agentxx.protect.event.async.done`, 标识用交回的 `asyncId` |
| | `cancel_async_work(id)` | 只能取消本实例提交的 (别人的任务按 `invalid_argument` 失败) |
| | `get_async_work(id)` / `list_async_work(session_id)` | 任务表查询; `session_id` 空 = 本实例提交的全部; 查不到/别人的按 `not_found` 失败 |

返回码 (`agentxx_result.h` 的 `AGENTXX_RESULT_*`, 与框架表同段): `OK(0)` / `ERROR_ARG` /
`ERROR_STATE` / `ERROR_NOT_FOUND` / `ERROR_LIMIT` / `ERROR_CONFLICT` / `ERROR_UNSUPPORTED` / `ERROR_FAILED`。
v3 起这些码不再作为入口返回值出现: 入口只表达"受理 / 未受理", 结论走完成回调 (见 §8.0) ——
业务失败按 `PLUGINXX_OPERATOR_FAILED` 交回, 正文是 `<成员名>: <resultName>` (如
`open_channel: conflict`); 受理阶段的参数形状错同步返回 `NULL` 并写 `error_out`。
句柄 id (通道 / 触发器 / 定时器 / 任务) 与查询结果都经 `payload` 交回 (id 是十进制文本)。

通道里的会话不由客户端断开驱动: 关通道 (`close_channel`)、摘根或插件回收时管理器先交
`CLOSED` 事件, 再直接停掉通道的驱动壳 (`LocalHostRuntime::stop`); 会话端点的
断开停止开关在这里没有用到 (保持默认关闭)。

**后台任务四成员 (v2 起; 现 `agent_runtime2` v4)**:

- `submit_async_work` 的参数是 `AgentxxPluginAsyncWorkSpec` (带 `struct_size`):
  后台任务只有一种 —— 把**一次工具调用**放到后台跑。字段: `tool_name` (必填) /
  `tool_args_json` (JSON 对象原文, 空 = `{}`) / `session_id` (创建者会话, 结果事件与投递按它找
  创建者) / `queue_key` / `name` / `notify_delivery` / `on_event` + `user_data` /
  `run_timeout_ms` / `delay_ms` / `queue_timeout_ms`。要起带自定义配置的后台 agent 会话, 改用
  会话表的 `run_agent_session` (§8.1.1) 建 `subagent` 会话再投输入;
- 提交**只校验参数**: `tool_name` 为空或 `tool_args_json` 不是 JSON 对象时按**未受理**同步
  返回 `NULL` (`error_out` 给原因); 额度或排队条数不拒 (额度只决定何时起跑)。`asyncId`
  是任务自己的 id (`async-<n>`), 任务不派生 agent, 也没有自己的会话;
- 工具在**插件这个根**上按名字查: 内置/中间件工具经 `AgentContext::builtinToolIndex`
  (对象归图引擎, 任务期间锁住 `AgentContext::engine`), 插件工具与动态注册的工具在该根的
  工具注册表里; 两处都找不到时任务按失败收尾; 参数原样转交 (执行层补 `sessionId` /
  `tool_call_id`); 权限在**提交时**按目标工具问一次;
- 结果统一发 `agentxx.protect.event.async.done` (值里用 `asyncId` 区分); 模型侧的读取入口是
  `agentxx_async_query` / `agentxx_async_await` (不再经事件发布工具);
- `cancel/get/list` 都**只能碰本实例提交的** (`owner = plugin:<实例名>`): 取消别人的按
  `invalid_argument` 失败, 查别人的按 `not_found` 失败; 插件禁用/卸载时主程序按 owner
  把这批未完成任务取消 (只置取消令牌, 终态照常记录);
- `on_event` 回调 (**容器 io 线程, 必须快速返回**): `QUEUED` / `STARTED` / `FINISHED` /
  `CANCELED` 四个阶段, `payload_json` 带 `asyncId` / `name` / `queueAhead` /
  `delayMs` (仅 `QUEUED` 阶段) / `hasError` / `canceled` / `error`; 实例释放/禁用后不再进入插件代码;
- 三个时限与起跑延时都在 spec 里 (尾部追加字段, 旧插件填短结构体时读不到 = 不限):
  `run_timeout_ms` = 运行时限 (SDK `AsyncWorkOptions::runTimeoutMs`, 从起跑算起): 到点置取消
  令牌并叫醒等待方, 任务按取消收尾 (`canceled` 状态, 错误写运行超时), 结果事件与回调照发;
  工具不认识取消则执行体可能继续跑, 结果丢弃;
  `delay_ms` = 起跑延时 (SDK `delayMs`), 到点之前一直是 `queued`、不占名额;
  `queue_timeout_ms` = 排队时限 (SDK `queueTimeoutMs`), 计时起点是延时结束那一刻。
  插件提交后没有“改延时”的成员: 要改就取消后重新提交;
- 用 `interfaceHas<&AgentxxPluginRuntimeInterface::submit_async_work>` 判定成员是否在;
  SDK 便捷层是 `submitAsyncWork` / `cancelAsyncWork` /
  `getAsyncWorkJson` / `listAsyncWorkJson` (`AsyncWorkOptions`)。
- **结果怎么回到创建者**: 任务挂的是**内置根**的事件中心 (`creatorAgentId` 也填内置根),
  所以 `notify_delivery` 只适用于"创建者会话属于内置根"的情况; 插件给自己的根开的
  会话 (如 chatbot 的聊天会话) 拿不到这个投递 —— 那种情况下由插件在 `on_event`
  里自己把结果写回会话 (见 `agent/plugins/agentxx_chatbot/chatbot_task.cpp`)。

**与事件中心的关系**: 事件中心 (`agentxx::events::EventHub`, 见 [events.md](events.md))
**按需订阅插件频道**（有等待才订阅），插件用
`emit_event("plugin.chat.group42.progress", payload)` 发一条自己那一族的事件，就等于
往事件中心发了一个同名的值：订阅同一条广播频道就能拿到值（`agentxx.agent.event` 表已删除，插件面没有“登记等待”了）；模型侧不再自己挂等待（早期版本的 `watch` 已删除），
后台任务的结果则由 `agentxx_async_run` 的 `notify` 自动送回。
名字规则（三族命名空间 / 写侧只能落在自己那一族的根下 / 读侧必须全名）见
`agentxx/event/naming.h`，插件面发值/收值的正规入口是广播表 `agentxx.broadcasts`
（见 §20）。

### 19.3 根配置 (`config_json`)

字段与派生规则:

| 字段 | 默认 | 说明 |
|---|---|---|
| `agentName` | `"{name}-{插件名}"` | 展示名 |
| `prompt.systemPrompt` | 不继承 (用内置人设) | 插件应显式给; 主程序约定与通用准则在内置附加段 (`agentxx.runtime` / `agentxx.workdir` / `agentxx.behavior`), 不随 `systemPrompt` 一起被替换 |
| `prompt.append` / `prompt.toolPrompt` | 空 | 按 key 写附加段 / 覆盖工具描述 (`append` 的键必须以 `plugin.` 开头, 内置段 `agentxx.*` 不能由插件覆盖; 键不合格时根创建失败并报原因) |
| `toolWhitelist` | 不继承 | 工具白名单只影响这个根; 非空即过滤 |
| `model` | 继承 | 取值必须是可用模型列表里的键 |
| `language` / `workDir` / 权限路径 | 继承 (`inherit.*` 可关) | |
| `mcpServers` / `skills` / `memoryFiles` | 清空 | `inherit.mcp/skill/memory` 为 true 才拷贝 |
| `enableSessionStore` | 跟随主程序 | 会话目录固定为 `{主程序会话根}/{rootId}` (每根独占) |
| `enableSubagent` | `false` | 对外应答的根通常不需要子代理 |
| `asyncWork` | 继承 | 后台任务开关与并发额度: `enable` / `maxConcurrent`; 原 `interruptPolicy` 与 `sessionStore` 键已删除 |
| `pluginMount*` | **不要给** | 插件挂载用 `spec.mount_plugins`, 两处都给 → `ERROR_ARG` |

`spec.mount_plugins` 与 yaml `plugin.mount` 同构:
`{"mode":"none|all|listed","list":[...],"args":{...}}`; 空 = `none` (只有内置工具)。

递归切断三道防护: ① 建根只能在 `start` (进程级时机); ② 驱动任何插件 `mount` 回调期间
调 `mount_root` 返回 `ERROR_STATE`; ③ `include_creator = 0` (默认) 时创建者插件不挂到自己的
根上 (mode=all 自动退化为"除它以外全部"的名单)。

### 19.4 通道事件

回调在该根所属 io 线程上调用, **必须快速返回** (整进程的会话都在这条线程)。

| kind | text | payload |
|---|---|---|
| `READY` | — | `rootId` / `sessionId` / `model` |
| `TURN_START` | 用户输入回显 | `msgId` / `startTimeMs` / `attachments` (无 dataUrl) |
| `DELTA_TEXT` / `DELTA_THINKING` | token | — |
| `TOOL_START` / `TOOL_END` | — | `msgId` / `toolName` / `toolCallId` / `arguments` 或 `result` + `status` (`ok`/`failed`/`interrupted`/`canceled`)；由工具行在通道层派生 (插入=开始, 更新=结果) |
| `GENERATION_STATUS` | — | `phase` (waiting/tool_call/done) / `toolName` |
| `TURN_END` | **本轮最后一个非空正文段** | `hasError` / `errorMessage` / `interrupted` / `startTimeMs` / `durationMs` / `tps` / `fullText` |
| `CONTEXT_STATISTICS` | — | `contextTokens` / `maxContextTokens` / `tps` / `usage{...}` |
| `INPUT_ACK` | — | 输入受理结果：`status` / `delivery` / `itemId` / `reason` / `detail` / `ok`（即 `reply` 的 `data`） |
| `QUEUE_STATE` | — | `state` / `items[{id,text,createdAtMs}]` |
| `INTERRUPT` | — | `id` / `node` / `handle` / `argJson` (本通道会话在待处理中断列表里新出现的条目) |
| `INTERRUPT_EXPIRED` | — | `id` |
| `TIP` | 提示文本 | `level` (info/warning/error); 由展示行 (`Role::Tip`) 的插入/更新派生 |
| `ERROR` | 错误文本 | `code` / `message` |
| `CLOSED` | — | `reason` (closed / root_unmounted / plugin_stopped / 错误原因) |

事件里的字符串都是**借用视图**, 只在回调期间有效。

### 19.5 事件驱动

| 策略 | 语义 | 适用 |
|---|---|---|
| `QUEUE` (默认) | 每条立即投, 会话队列保证串行 | 私聊、逐条必须处理的事件 |
| `COALESCE` | 窗口 (`debounce_ms`, 默认 300) 内合并成一条 | 群聊刷屏、连续状态更新 |
| `DROP_IF_BUSY` | 通道在跑一轮时丢弃并计数 | 定时巡检、状态刷新 |

- 载荷约定: 有 `text` / `attachments` 时按输入同构取 (也认 `input` 作 `text` 别名);
  都没有时把整条事件文本当输入;
- 合并背压: 单条 8 KB 文本 / 累计 64 条 / `max_queue` 条, 达到先投再开新窗口;
- 定时器: `first_delay_ms` 相对时间 (不用绝对时间戳, 避免时钟不一致), `interval_ms = 0`
  为一次性; 通道关闭时定时器与触发器一并注销。

### 19.6 预算与归属

| 项 | 上限 |
|---|---|
| 进程内根 | `AgentHost::Config::maxRoots` (默认 8, 含内置根) |
| 每根通道 | 64 |
| 每实例触发器 + 定时器 | 256 |
| 通道 delta 重放缓冲 | 0 (不重连重放) |

归属者是插件实例名: 插件**禁用 / 卸载 / 关闭**时按它在主程序侧整批回收根、通道、
触发器、定时器 (不依赖插件自己清理)。

`(存储根, sessionId)` 的独占是**进程级** (`SessionClaims::claim`): 两个通道驱动同一份
磁盘会话会静默互盖数据, 所以撞了直接 `ERROR_CONFLICT`。

### 19.7 线程与限制

| 动作 | 线程 |
|---|---|
| 表入口 | 任意线程, 内部投递到主程序 io 线程后同步返回 |
| 事件回调 (`on_event`) | **插件执行线程** (默认 = 主程序 io 线程, 见 §15.3): 根/通道状态在 io 线程上变, 回调再派发过去 |
| `mount_root` 的 init | 插件执行线程 (协程, 入口不等它) |
| 触发器事件回调 / 定时器到期 | 插件执行线程 |

入口是同步函数 (不能 `co_await`): 建根、开通道、关通道都是"发起后返回", 结果经事件体现
(`READY` / `ERROR` / `CLOSED`)。

### 19.8 验证

| 用例 | 覆盖 |
|---|---|
| `plugin_agent_runtime` | 挂根 → 开通道 → `READY`; 自定义提示词与工具白名单生效; 输入 → `TURN_START`/`DELTA_TEXT`/`TURN_END`; 同 `sessionId` 两通道冲突; 关闭与根卸载连带关闭; 禁用回收; 预算; 中断应答与超时; 两根/两通道互不串话; `mount` 里建根被拒; 配置非法报错 |
| `plugin_example_runtime` | 真实插件全流程: 加载 → `start` 里挂根开通道 → `READY` → 插件注册的工具可用 → 投输入跑一轮 → 连发合并成一轮 → 卸载后通道关闭、根回收、清单清零 |
| `plugin_agent_trigger` | 三种策略、合并窗口内外、定时器一次性/周期、通道关闭撤销、背压 |

### 19.9 SDK 便捷层

`plugin_kit.h` 把这张表的 16 个入口封成按语义组织的函数（`AgentInterfaces::runtime` 为表指针）:

| 分组 | 函数 |
|---|---|
| 能力判断 | `hasRuntime(ctx)` |
| 根 | `mountRoot(ctx, MountRootOptions)` → 根 id (空 = 失败); `unmountRoot(ctx, id)` |
| 通道 | `openChannel(ctx, ChannelOptions, 回调)` → 通道 id (0 = 失败); `closeChannel(ctx, id)` |
| 输入 | `sendInput(ctx, id, json)`; `sendText(ctx, id, text, delivery)`; `cancelChannel`; `selectChannelModel`; `respondInterrupt` |
| 查询 | `channelStateJson`; `channelContextMessages`; `listRuntimeJson` |
| 事件 | `addTrigger(ctx, TriggerOptions)`; `removeTrigger`; `emitEvent(ctx, topic, payload)` |
| 定时 | `addRuntimeTimer(ctx, RuntimeTimerOptions)`; `removeRuntimeTimer` |

通道回调收到的是 `ChannelEvent`（`kind` / `channelId` / `interruptId` / `text` / `payloadJson`），
字符串仍是借用视图。转接对象由 SDk 存在实例上下文（`PluginBase::runtimeChannelShims`），
且回调前先拷一份目标函数，因此**在事件回调里关通道是安全的**（真实插件常在
`CLOSED` 回调里释放自己的状态）。

完整示例见 `agent/plugins/example_runtime`（挂根 + 开通道 + COALESCE 触发器 + 定时器 +
三个在 agent 上注册的工具），端到端用例 `plugin_example_runtime`。

## 20. 插件通知面：广播 (`agentxx.broadcasts`)

插件的"通知 / 值传递"只有一套面：通用表 `agentxx.broadcasts`（框架实现，见 §8.2 的表清单）。
早期那张 `agentxx.agent.event`（声明事件源 + 登记等待 + 投递进会话）已删除：它把"事件"
记在事件中心里，同一件事有两套语义（事件中心 vs 广播），插件作者要先判断用哪一套。现在分工是：

| 想要 | 用哪个 |
|---|---|
| 收到一条消息就当输入插入会话 (无值/无状态) | `agentxx.agent.runtime` 的 `register_trigger` / `register_timer` (§19) |
| "某频道的值变了"：插件之间互相通知、跨端数据、自己维护的值 | **本节的广播表** |
| 主程序自己的轮次/工具/后台任务事件 | 订阅同名广播频道（`agentxx.agent.*`、`agentxx.protect.event.async.done`） |
| 需要结果或补丁 | 能力表 (§8.2) 或业务表（工具/提示词/…） |

事件中心 (`agentxx/event/hub.*`) 保留为**主程序内部**的"记录 + 等待 + 投递给会话"机制：
模型工具 `agentxx_async_emit`、`turn.*` / `tool.end.*` / 定时器 / 后台任务结果仍走它；
它对外**没有插件接口表**，需要"当前值"就 `read_broadcast`，需要"每次通知"就订阅。

### 20.1 成员与语义

| 成员 | 语义 |
|---|---|
| `declare_broadcast(decl_json, cb, ud, err)` | 声明频道：`id`（短名 `build` 由主程序补成 `plugin.<本插件 id>.build`；写全名也可以）、`cache`（`latest` 有当前值 / `none`）、`publish`（`owner` 只有属主能发 / `anyone` 谁都能发；**省略时插件频道按 `anyone`** —— 几个插件可以共写一条频道，应用声明自己的频道则按 `owner`）、`pushOnSubscribe`（订阅时先推当前值，要求 `cache: latest`）、`coalesce`、`scope`（`app` / `system`）。应用频道（`agentxx.*`）不能被插件改写；同一 id 重复声明幂等（**声明内容完全相同时不改状态、不打"replaced"日志** —— 插件侧每次发布前都会先声明，周期频道不该因此刷日志），第二段流从 `end` 之后重新开始 |
| `publish_broadcast(id, payload_json, cb, ud, err)` | 发布：属主发 `owner` 频道、任何插件发 `anyone` 频道；未声明 / 已结束 / 没权限在完成回调里按 `not_declared` / `ended` / `not_owner` 失败（原因在 `payload` 文本里） |
| `subscribe_broadcast(scope, id, handler, ud, options_json, cb, ud, err)` | 订阅：`options_json` 形如 `{"intervalMs":200,"mode":"delay|drop"}`（每个订阅自己的通知间隔，互不影响）。**完成回调的 `payload` 是订阅句柄的十进制文本**，用 `unsubscribe_broadcast(host, sub, cb, ud, err)` 撤销 |
| `subscribe_broadcast_ex(..., on_end, ...)` | 同上，另收流结束回调（频道被 `end` 时回调一次，随后该订阅消失） |
| `read_broadcast(id, cb, ud, err)` | 读当前值（完成时 `payload` 是值 JSON）：`cache: none` 按 `no_value` 失败，未声明按 `not_declared`，已结束按 `ended` |
| `end_broadcast(id, reason_json, cb, ud, err)` | 结束一条流（属主或主程序）：之后发布与读都被拒，全部订阅收到 `on_end`；重复结束幂等；再次 `declare` 同一 id = 开新流 |

v4 起这 7 个成员都是**异步操作约定**（见 §8.0）：返回 `PluginxxOperatorHandle*` 非空 =
已受理、业务结论经 `PluginxxOperatorCallback` 恰好一次交回；返回 `NULL` = 未受理
（参数形状错 / 实例不可用，原因写 `error_out`）。因此**细分结论不再是返回值** ——
`not_declared` / `no_value` / `ended` / `not_owner` 改在完成回调的 `payload` 文本里给出
（`pluginxx::result::nameOf` 出的名字）。订阅句柄只能经 `payload` 交回，插件侧用
`pluginxx::pluginxxSubscriptionFromText` 转回（主程序与插件共用
`pluginxx/api/broadcast_handle.h` 里的同一份实现）。`unsubscribe_broadcast` 多一个
`host` 参数（原来靠实例上下文推），并按"关闭中也允许"受理 —— 插件在 `stop` 里退订仍生效。

跨进程/日志里出现的失败原因文本用 `pluginxx::result::nameOf` 的名字（`not_declared` 等），
不要写数字。码表只有一份，在 `pluginxx/api/result.h` —— 通用段 `-1 ~ -99`（`ERROR_ARG` / `ERROR_STATE` / `ERROR_JSON` /
`ERROR_NOT_FOUND` / `ERROR_TIMEOUT` / `ERROR_PERMISSION` / `ERROR_BUSY` / `ERROR_NO_MEMORY`）、
广播段 `-200 ~ -299`（`not_declared` -200 / `no_value` -201 / `ended` -202 / `not_owner` -203）、
内部错误 `ERROR_INTERNAL` -999（2026-11 重编号；旧版广播段用的是 -2/-4/-5）。

### 20.2 归属与回收

- 插件声明的频道记在本实例名下（`decl.owner = <插件 id>`），订阅同样按实例记账；
- 插件**禁用 / 卸载**时主程序回收两样：实例的全部订阅（框架负责）与按属主登记的频道
  （`BroadcastRegistry::removeChannelsOwnedBy`）—— 因此 `stop` 里不必自己清；
- 启用时插件在自己的 `mount` 里重新声明（与工具/权限一致）；
- 加载快照的注册计数里 `eventSubscriptions` 是本实例当前生效的订阅条数。

### 20.3 SDK 便捷层

`plugin_kit.h`（`AgentInterfaces::broadcasts` 为表指针）：

| 分组 | 函数 |
|---|---|
| 声明 / 发布 | `declarePluginBroadcastNoWait(host, bc, id, anyonePublish=false, cacheLatest=true)`；`publishPluginBroadcastNoWait(host, bc, id, payload, anyonePublish=false)`（未声明时先补声明）。都是**提交即返回**的 bool（拿到“已受理”，不是业务结论） |
| 订阅 | `subscribePluginBroadcastNoWait(host, bc, scope, id, handler, ud)`；需要结束回调时 `co_await subscribePluginBroadcastExAsync(ctx, scope, id, handler, on_end, ud, options)` + `subscriptionOf(result)` 取句柄；撤销用 `unsubscribePluginBroadcastNoWait(host, bc, sub)` |
| 当前值 | 表成员 `read_broadcast`（`co_await tableOpAsync(ctx, …, bc->read_broadcast …)`） |
| 结束 | 表成员 `end_broadcast`（同上，协程形态） |

存量调用形状 `iface.events->publish / subscribe` 与 `PluginEventsCompat` 已删：发布 / 订阅只有
广播表一套，存量代码都改成了 `publishPluginBroadcastNoWait` / `subscribePluginBroadcastNoWait`。

### 20.4 示例与用例

- 示例插件 `agent/plugins/example_event`：`mount` 里声明两条自己的频道（进度流 + 就绪值）、
  发布初始值、读回当前值、订阅自己的进度频道与主程序的轮次通知；
- 用例 `plugin_broadcast`：声明与发布、发布权限、订阅与读（含 `pushOnSubscribe`）、
  结束流（`on_end` 恰好一次、再声明开新流）、禁用/启用/卸载的可逆性、
  **广播与事件总线的两向转发**。
- 事件中心本体与模型侧事件工具见 [events.md](events.md)；`event_hub` / `event_tools` /
  `event_delivery` 三个用例覆盖它们。

### 20.5 与事件总线之间的两向转发

插件只认广播表, 而主程序与客户端上行的话题在**事件总线**上; 客户端能拿到的插件数据也只能由
服务端端点从总线的 `plugin.` 前缀转发 (`WirePluginData`)。两跳都在
`agent/lib/src/plugin/plugin_manager_broadcast_bridge.cpp`:

```text
总线 agentxx.agent.* / agentxx.client.*  ──[mirrorBusValue]──▶  广播频道
插件发布 plugin.*  ──[forwardBroadcastToBuses]──▶  总线  ──▶  端点  ──▶  客户端
```

- 挂接点: `PluginManager` 构造 (主 agent 总线) 与 `attachMountSync` (每个挂载 agent 的总线),
  幂等; 析构时撤订阅。没有管理器的环境 (单元测试直接建注册表) 不受影响。
- 总线 → 广播: 只镜像**已经声明**成广播频道的名字 (插件订阅时按需声明), 只取
  `std::string` 载荷 (约定事件与插件数据的 JSON 原文; `display` / `delta` 这类强类型事件
  类型不同, 天然跳过)。因此没人订阅的话题一次查找就返回, 不建频道也不占缓存。
- 插件发布 → 总线: 只有 `plugin.` 段 (应用频道本来就发在总线上, 再转一次会环回)。
- 两向前缀互不重叠, **不成环**。
- 由此恢复的两件事: ① `agentxx.agent.host.client_attached` 送得到 agent 侧插件
  (双端插件重发状态快照, 晚接入/重连的客户端不再停在初始占位);
  ② 插件发布的频道 (如 `plugin.agentxx_codegraph.status`、`plugin.agentxx_system_monitor.usage`)
  经端点发到客户端插件的同名订阅上。
- 客户端侧的上行 (`agentxx.client.plugin.<插件名>.<事件>`) 也是这条路径: 服务端收到
  `WirePluginDataUp` 后发总线 → 镜像进广播 → agent 侧插件订阅收到。

## 21. 名字约定 (总线主题 / 事件名 / 功能埋点 id)

三者共用一套前缀规则, 唯一实现在 `agentxx/event/naming.h`。

### 21.1 三族命名空间

| 族 | 形式 | 例 |
|---|---|---|
| 内置 agent 端 | `agentxx.agent.<域>...` | `agentxx.agent.turn.start`、`agentxx.agent.tool.end` |
| 内置 client 端 | `agentxx.client.<域>...` | `agentxx.client.host.client_interfaces` |
| 插件 | `plugin.<插件名>.<自由部分>` | `plugin.agentxx_chatbot.panel` |

- 插件名 = 插件**实例名** (`plugin.agentxx_chatbot.panel` 的插件名是 `agentxx_chatbot`),
  只是**命名建议**: 插件那一族只校验 `plugin.` 根, 后面的名字自由;
- **写侧只能落在自己那一族的根下**: 插件只能写 `plugin.*`, 客户端插件只能写
  `agentxx.client.plugin.*`。**插件那一族不限定后面的名字是不是本实例的**:
  同一组织的多个插件可能复用代码、同一功能由不同插件包提供实现, 共用一段是正当需求;
  **建议仍用自己的插件名** (`plugin.<本实例插件名>.xxx`), 这样归属清楚 (记录按
  `plugin:<名>` 记账, 禁用/卸载能整批回收), 但框架不强制;
- **读侧可以跨族** (订阅 / 登记等待 / 触发器), 但必须是全名;
- **能力、广播、界面内容 / 插槽、agent 类型名用同一条规则**: 写全名时以 `plugin.` 开头就接受,
  不要求第二段是本插件 id; 写短名时由主程序补上 `plugin.<本实例名>.`;
- **框架只校验不补前缀**: 名字不在所属族里就报错（错误文本会给出应有的前缀）。
- 广播表 (`agentxx.broadcasts`) 的写侧同一标准 (`publish_broadcast` / `declare_broadcast`):
  只要求落在 `plugin.*` 里, 不核对“是不是本实例的名字”(该入口签名也不带实例信息), 但
  声明时主程序会把频道属主记成**调用方实例名** (按属主回收频道也靠它)。
- 共用一段时要知道的两点: ① 广播频道只能有一个属主, 同一 id 被多个插件声明时
  后声明者覆盖 (应用频道不能被插件覆盖), 属主禁用/卸载会把频道一起回收 —— 想让频道
  活得比某个插件长, 就集中在一个“主”插件里声明, 其余插件只往后写值;
  ② 插件频道的发布权**默认是 `anyone`** (声明时不写 `publish` 就是这个), 只有显式写
  `publish: owner` 才限定属主。主程序在“订阅一条还没人声明的频道”时补的声明用同一份
  默认值, 因此谁先声明都不会改变能不能写。

### 21.2 值事件段

事件中心的事件名**就是**总线主题: 模型自建的值事件在 `agentxx.agent.event.` 段,
框架自己用的名字在 `agentxx.protect.*` 保留段 (事件中心占 `agentxx.protect.event.`:
`agentxx.protect.event.turn.start` / `.tool.end.<工具名>` / `.timer.<名字>` / `.async.done`),
它们与 `agentxx.agent.turn.start` 这类强类型主题分开, 避免同一主题两种载荷; 插件值事件
直接用自己的族。模型与插件建事件时不能用 `agentxx.protect.*`。

### 21.3 跨端主题 (agent ↔ client)

| 方向 | 主题 |
|---|---|
| agent 端插件 → client | `plugin.<插件名>.<事件>` (与本地插件主题同一个名字) |
| agent 端主程序 → client | `agentxx.agent.host.*` (如 `agentxx.agent.host.server_plugins`) |
| client 主程序 → agent | `agentxx.client.host.*` (如 `agentxx.client.host.client_interfaces`) |
| client 端插件 → agent | `agentxx.client.plugin.<插件名>.<事件>` |

线上结构 `WirePluginData{topic,data}` / `WirePluginDataUp{topic,data}` (线协议 v6),
客户端插件事件回调载荷也是 `{topic,data}`; 订阅方按主题全名认领自己关心的那几条。

注意 `agentxx.client.*` 只在**总线**上用, 不是事件中心的值事件: 事件中心只收
`agentxx.agent.event.*`、`agentxx.protect.event.*` 与 `plugin.<名>.*`, 所以“让模型能等的值”
要么是内置源、要么由插件用自己的族发布。

### 21.4 功能埋点 id

同一套规则。唯一真源是 `agentxx/plugin/api/agentxx_point_ids.h` (`boundaries` 会校验本头与
`PluginManager` 的声明表逐条一致: `points::kNotifyPoints` / `kValuePoints`):

| 种类 | id | 怎么参与 |
|---|---|---|
| 通知型 | `agentxx.agent.notify.turn.start` / `.turn.end` / `.model.start` / `.model.run` / `.model.end` / `.tool.start` / `.tool.end` | 只声明广播频道 (没有实现面), 订阅即可; 载荷固定 `{agentId, sessionId, point}`, 订阅侧按 `agentId` 过滤其它 agent |
| 取值型 | `agentxx.agent.context.count_tokens` / `.context.summarize` / `.tool.summarize_output` / `.media.prepare` / `.media.detect` / `.interrupt` | 只声明能力 (没有频道), 登记一条实现行 (kit `providePoint`); 回调拿载荷 JSON, 返回值就是结果 (`pointAnswer` 包成 `{"value":…}`) |

插件自己的取值点写 `plugin.<插件名>.*` (不限定插件名, 建议用自己的)。`declareAppPoints`
只开各自那一侧: 取值点是一条能力 (`impls: many` + `merge: first`, 只开 `impl` 阶段),
通知点是一个广播频道; 不再一个 id 同时当两者。实现行跟着挂载走 (禁用/卸载由主程序
按挂载记录撤销), 不想给值就回 `{"disable":true}`。

插件实现行给出值或置空时, 结果归属写真实插件实例 `plugin:<实例名>` (能力链把给出结果的那一行
的实例名一起交回, 功能埋点层据此填 `FeatureResult::by` 与置空标记); 插件禁用或卸载时主程序按
这个归属清掉它产出的值缓存与置空标记, 之后同一身份再取值会重新算并回落核心实现。`{"disable":true}`
在功能埋点层原样交回以记下归属, 能力层的普通调用仍然按"没有结果"处理。

附件两个点的载荷要点 (字段全表见 `agentxx/feature/points_media.h`):

- 请求只给附件路径与元数据, **不带附件字节**: 功能埋点单次载荷上限 8MB, 一张 10MB
  图片转 Base64 就超过它; 只有 dataUrl 的附件由主程序先写成临时文件再给路径;
- 实现的中间产物由它自己放会话临时目录 (经 `agentxx.agent.session` 的 `get_session_temp_dir`
  取, 见 §11): 目录随会话清理, 不用自己删旧文件;
- 结果三选一: `use` (原样用) / `replace` (给 `path` 或 `url`, 主程序读成 Data URL) /
  `drop` (不投递, `reason` 写进模型看到的正文)。

中断处理链 `agentxx.agent.interrupt` 的载荷要点 (字段全表见 `agentxx/feature/points_interrupt.h`):

- 只在会话有效授权策略为 `ask` 且权限询问或中断询问即将发给界面时求值; 请求不分询问种类,
  公共字段是 `sessionId` / `agentName`, 权限询问带 `toolName` / `category` / `target`
  (多个目标合并成一次询问时 `target` 为空、目标列表放 `targets`) / `argumentsJson`,
  中断询问带 `interruptNode` / `interruptValue` / `handleName` /
  `interruptArgsJson` / `resultId` (空字段不写);
- 回答 `{"decision":"allow","reason":"…"}` 或 `{"decision":"deny"}`: `allow` 时权限询问
  按允许、中断询问按已处理空结果 `{}`; `deny` 时权限询问按拒绝、中断询问按取消
  (`{"__Canceled__":true}`); 不写规则表, 也不再发会话总线请求;
- 返回空串或 `null` 表示没意见, 继续下一个实现或交给界面; 未知 `decision` 记警告后继续;
- 插件用 `providePointAsync(ctx, scope, "agentxx.agent.interrupt", fn, PointImplOptions{...})` 登记
  实现行; 在根 agent 上挂载的实现行能看到同一根下派生会话的询问 (请求带 `sessionId`)。

### 21.5 接口表与能力的名字

- 接口表 IID 一律点分, 由主程序定义: 通用表是 `agentxx.<表名>` (9 张, `agentxx_table_ids.h`);
  共享表是 `agentxx.net` / `agentxx.kind` / `agentxx.client.ui_content`
  (`agentxx_shared_table_ids.h`); agent 业务表是 `agentxx.agent.<表名>` (11 张); client
  业务表是 `agentxx.client.<表名>` (6 张)。框架只提供表结构体、版本号与基线, 不定义 IID
- 内置广播与能力 id 写在内置端下: client 侧发布的三条值广播是
  `agentxx.client.session.id` / `agentxx.client.model.name` / `agentxx.client.ui.theme`;
  官方能力也按端分前缀 (`agentxx.agent.*` / `agentxx.client.*`), 同一个系统负担能力两端分别叫
  `agentxx.agent.system_usage` 与 `agentxx.client.system_usage`

## 22. 网络能力 (`agentxx.net`)

插件不自己建连接: HTTP 请求、WebSocket、TCP、UDP、HTTP 服务端都经主程序的一张通用表
`agentxx.net` (agent 侧 `PluginManager`、client 侧 `ClientPluginManager` 各一份)。
实现分两层:

- **通用网络服务** `utilxx::NetHub` (在 `cxx_utilxx` 里, 与插件无关): 自有网络线程,
  socket 状态全在那条线程上, 按**属主 id** 隔离资源;
- **本项目的适配** `agentxx::plugin::PluginNetService`
  (`agent/lib/{include/agentxx/plugin/net_service.h,src/plugin/net_service.cpp}`):
  属主 id = 插件实例名, 事件发到 `plugin.<插件 id>.net` 广播, 完成回调按
  `PLUGINXX_OPERATOR_OK/CANCELED/FAILED` 上报, 插件禁用/卸载时 `shutdownOwner`
  把它名下的服务、连接与未完成请求一起收掉。

### 22.1 接口表

| 成员 | 形态 | 说明 |
|---|---|---|
| `call` | 异步 | **唯一入口**: 受理返回句柄 + `requestId`, 结果恰好一次经完成回调给出; 结果立即可得的操作 (`ws.connect` / `ws.send` / `http.serve` / `net.info` …) 也是这条路, 只是回调来得快 |
| `cancel` | 同步 | 撤一条进行中的请求 (投递即返回, 不看结果) |

没有同步版本: v2 把 `call_async` 合进了 `call`。要“提交完就不管”的调用方传 `cb = NULL`
(动作照常执行, 只是不回收结果) —— 插件 SDK 里的 `netSubmit`（`agentxx/plugin/api/plugin_kit.h`）。

入口码取 `pluginxx/api/result.h` 的**通用段**（`PLUGINXX_RESULT_OK` / `ERROR_ARG` / `ERROR_STATE` /
`ERROR_JSON` / `ERROR_NOT_FOUND` / `ERROR_TIMEOUT` / `ERROR_PERMISSION` / `ERROR_BUSY` / `ERROR_NO_MEMORY` /
`ERROR_INTERNAL`），只表示"受理层面"的成败；**业务结论在结果 JSON 的 `ok` 里** —— 连不上、超时
这类失败是 `code == PLUGINXX_RESULT_OK` 而 `ok == false`。（网络实现 `utilxx::NetHub` 的入口码与
通用段取值一一对应，只有"内部错误" -99 在表入口换成本表的 `PLUGINXX_RESULT_ERROR_INTERNAL`。）

结果 JSON 的 `error` 是**名字**（数字只到 C 边界），词表只有两份：通用段名字来自
`pluginxx/api/result.h` 的 `nameOf()`（`invalid_argument` / `invalid_json` / `busy` /
`not_found` / `timeout` / `permission_denied` / `canceled` …），网络的业务失败名来自
`utilxx/net_error.h` 的 `nameOf()`（`invalid_url` / `invalid_host` / `invalid_port` /
`invalid_id` / `exists` / `not_connected` / `wrong_kind` / `bind_failed` / `write_failed` /
`unsupported_op` / `canceled`）。插件按名字判断即可：2026-11 起 `bad_args` / `bad_json` /
`too_many` / `cancelled` / `not_running` / `bad_url` / `listen_failed` 这类旧名不再产生。

操作名常量在 `pluginxx/net/ops.h`; 常用参数:

| op | 主要参数 |
|---|---|
| `http.fetch` | `url`, `method`, `headers`, `body` / `bodyBase64` / `json`, `timeoutMs`, `maxBytes`, `followRedirects`, `maxRedirects`, `format` (`markdown`), `responseType` (`text`/`bytes`), `tlsVerify` |
| `http.download` | `url`, `fileName`, `timeoutMs` → 写入磁盘 `<插件数据目录>/data/downloads/` (`{data_dir}/plugins/data/{插件 id}/data/downloads/`, 子路径由 `utilxx::NetHub` 固定), 结果带 `path` / `bytes` |
| `http.serve` / `http.route` / `http.respond` | `host` (缺省 `127.0.0.1`) / `port` / `path` / `requestId` |
| `ws.connect` | `url` 或 `host`+`port`+`path`, `id`, `headers`, `subprotocols` (数组), `timeoutMs`, `maxMessageBytes` |
| `ws.send` / `ws.ping` / `ws.close` | `id` + `text` / `dataBase64` / `code` + `reason` |
| `socket.*` / `udp.*` | 见 `pluginxx/api/net.h` 的表 |

**`ws.connect` 只发起握手**: 返回时状态是 `connecting`, 真正可用要等 `ws.open` 事件;
握手前 `ws.send` 会以 `not_connected` 失败。事件全在 `plugin.<插件 id>.net` 上, 载荷带
`kind` + `id`: `ws.open` / `ws.message` (`text` / `dataBase64` / `bytes`) / `ws.close`
(`by` = `local`/`remote`/`error`/`owner`, `code`, `reason`) / `http.request` /
`http.listening` / `socket.connected` …

### 22.2 SDK 便捷层

| 场景 | 入口 |
|---|---|
| 协程里要结果 (推荐) | `co_await netCall(ctx, op, args)`; 包装: `netFetch` / `netDownload` / `netHttpServe` / `netInfo` |
| 提交完不等结果 (关连接 / 应答 / 析构与回调里) | `netSubmit(host, net, op, args)` 与它的包装 `netWsConnect` / `netWsSend` / `netWsClose` / `netHttpRespond` —— 结果的 `ok` 只表示**已提交** |
| 阻塞式实现体 (例如同步体的工作线程) | 插件自己的“回调 + 条件变量”助手: 传 `cb` 提交 → 在本线程等回调 → 回调在插件执行线程派发, 所以不会两边互等。**不得在插件执行线程上等** (`scheduler.is_io_thread` 先问一句, 例如 `agentxx_websearch` / `agentxx_rag_search` / `agentxx_chatbot` 的同名私有 `netCallWait`) |
| 插件自带 `io_context` 的协程 | `co_await netFetch(ex, host, net, url, options, token)` (asio 原生形态, 完成签名 `void(NetResult)`, 回调投递回传入的执行器; 下面就是 `asyncNetCall`) |
| 订阅事件 | `declarePluginBroadcast` + `subscribePluginBroadcast`, 频道 `netEventTopic(插件 id)` |

`NetResult{code, json}` 把两层状态分开: `accepted()` = 表入口成功, `ok()` = 业务成功,
`status()` / `str(key)` 取结果字段, `error()` 拼可读原因（解析后的结果对象按这份 `json` 缓存，
`json` 被改写后重新解析）。`NetHttpOptions` 覆盖
method / body / bodyBase64 / json / headers / contentType / format / responseType /
timeoutMs / maxBytes / followRedirects / maxRedirects / tlsVerify；
`headers` 必须是 JSON 对象文本，非法文本按参数错误抛 `std::invalid_argument`（`netWsConnect` /
`netHttpRespond` 直接返回 `PLUGINXX_RESULT_ERROR_ARG`），不再静默丢掉请求头。

### 22.3 已迁移的插件

| 插件 | 迁移前 | 迁移后 |
|---|---|---|
| `agentxx_websearch` | asio 协程体 + `HttpClient` 协程 | 同步体 + 私有 `netCallWait` (工作线程上等 `http.fetch`), markdown 交给 `format` |
| `agentxx_rag_search` | `HttpClient::postAsync` | 私有 `netCallWait` 等 `http.fetch` (索引改为首次检索时建, mount 不再等网络) |
| `agentxx_text_selection_monitor` | 手写 winsock 握手 + WinHTTP | 私有 `netCallWait` 等 `http.fetch` / `ws.connect` / `ws.send`, 其余靠 `ws.open`/`ws.message` 事件往返 |
| `agentxx_chatbot` | `HttpClient` + `utilxx::WsClient` | `co_await netFetch` (`chatbot_net.h` 的 `ChatbotNet::fetch`) + `ws.*` 事件驱动网关 (`connId` 过滤旧事件), 附件走 `http.download` 写入磁盘 |

迁移后这些插件不再 `#include "utilxx/http_client.h"` / `ws_client.h` (`cxx_utilxx` 的静态链接
保留, 加密/散列等仍在用)。`grep -rn 'utilxx/http_client.h\|utilxx/ws_client.h' agent/plugins/` 应为空。

### 22.4 验证与限制

- 测试模块 `plugin_net` (35 条): `net.info` 现状 / 未知 op 参数层拒绝 / `http.serve` +
  `http.route` + `http.fetch` 回环往返 / 事件落 `plugin.<属主>.net` / `shutdownOwner` 后服务消失与
  端口释放 / 未完成请求按取消结算;
- `chatbot_media_io` 用测试侧的 `TestNet` (把 `.net` 的两个入口接到本地 `NetHub`) 直测
  `QqApi` 的上传与附件下载 (含二进制正文与失败原因);
- 限制: 服务端默认只监听回环 (`127.0.0.1`), 要同网段访问必须显式给 `host: "0.0.0.0"`;
  每个属主同时最多 16 条 HTTP 客户端请求、连接与服务数量有上限 (`net.info` 可查);
  单次 `call` 等网络线程的上界是 5 秒 (超时返回 `PLUGINXX_RESULT_ERROR_TIMEOUT`)。

## 23. 与 `musicxx_extern_plugin` 共用的四条规则

约定来自 musicxx 仓库的 `docs/history/plugin-framework-compare/plan.md`，两边文档互相引用；能共用的实现下沉到
子模块 `cxx_pluginxx`，不在两个项目里各写一份。

| 规则 | 这里怎么写 | 落点 |
|---|---|---|
| **超时与取消** | 超时归调用方（`timeoutMs <= 0` = 不限）；取消立刻结算并丢弃晚到应答；停机先结算未完成请求再发 `EVENT_STOPPED`；受理 ⇒ 恰好一条应答 | [`ffi.md`](ffi.md) §8.2；`cxx_pluginxx/host/ffi_bridge.h` |
| **界面约定** | client 侧改成“注册声明项 + 注册内容生成函数”，渲染线程只读缓存、`rev` 丢弃晚到结果；块树 / 插槽 / 变量 id 与 musicxx 同一份定义，下沉时不改名 | [`ffi.md`](ffi.md) §8.4；`cxx_pluginxx/api/ui.h` |
| **形态表** | `native` 由框架实现且不可接管；`js` 默认由框架实现、可被插件接管（撤销后回到预置）；其它形态由插件登记，带自己的接口代次对与 `validateCapability`；框架不按形态名写分支 | `cxx_pluginxx/api/kinds.h`、`host/kind_registry.h` |
| **日志英文** | 运行期字符串（日志 / 错误原因 / 事件正文）一律英文；中文只在注释与本地化表里 | `agent/script/check_log_language.sh` |

补充：多目标（系统 / 架构分支）清单解析也下沉到 `cxx_pluginxx/host/manifest_targets.h`，
打包脚本与加载路径按需接；安装预检（`plugin.inspect` 类 op）用同一份解析结果，不要另写一套判定。

---

## 24. 本地推理插件 (`agentxx_ggml`)

一个插件里提供本地文本、语音、图片、视频与 OCR 推理。前三个上游工程基于 ggml，OCR 是插件自带的 ggml 引擎：

| 上游 / 引擎 | 用途 | 链接方式 |
|---|---|---|
| llama.cpp | 文本生成（也是插件的 ggml 来源） | 静态链接 |
| stable-diffusion.cpp | 图片 / 视频生成 | 上游自带补丁版 ggml（`ggml-ext.h` / `ggml-graph.h`），单独编成 `stable-diffusion` 动态库，插件经它的 C 接口（`stable-diffusion.h`）调用 |
| audio.cpp | 语音识别、语音合成 | 上游自带改造过的 ggml，单独编成 `audiocpp` 动态库，插件经它的 C ABI (`audiocpp.h`) 调用 |
| paddle-ocr（`engines/paddle_ocr/`） | OCR 的检测、识别、版面、方向、去扭曲、表格 | 插件自己的引擎，用 llama.cpp 的 ggml 解释 GGUF 里的图程序 |

### 24.1 为什么 audio.cpp 与 sd.cpp 单独成库

audio.cpp 的 `external/ggml` 不是上游原样：它增加了 `GGML_TYPE_TQ2_1` 这类量化类型、
`ggml_graph_slice` / `ggml_graph_set_n_nodes` 的图切分接口和
`ggml_backend_dev_init_with_impl`。用 llama.cpp 的 ggml 编译会在这些符号上直接失败，
把两边拼成一份 ggml 需要维护一个分支，代价高于收益。

stable-diffusion.cpp 同理：它的补丁版 ggml 加了 `ggml-ext.h`（注册自定义算子与融合规则）
与 `ggml-graph.h`（图切割、workspace 测量）。上游的 `SD_USE_UPSTREAM_GGML=ON` 模式会
排掉这些注册：INT8 convrot / W4 量化模型加载时被拒绝，F8 GGUF 被拒、F8 safetensors
只能按 F16 加载（显存翻倍），SageAttention / CuTe attention 与各后端的扩展核也不会编。
插件一开始为了共用 llama.cpp 的 ggml 开的就是这个模式，模型支持并不完整；现在改成
和 audio.cpp 一样，用 sd.cpp 自带的补丁版 ggml 单独编成 `stable-diffusion` 动态库。

因此插件里只有一份 llama.cpp 的 ggml；sd.cpp 与 audio.cpp 各自在自己的构建目录里用
自带 ggml 编成动态库，内部符号不导出，和插件里的 ggml 互不影响。模型池、队列、内存
预算仍然只有一份，由插件统一管理。

### 24.2 构建要点

- 两个外部引擎各有开关：`AGENTXX_GGML_SD`（默认桌面开）与 `AGENTXX_GGML_AUDIO`（默认桌面开）。
  移动端（Android / iOS）默认都关，只编 llama.cpp 与 paddle-ocr 引擎；代码里用
  `AGENTXX_GGML_WITH_SD` / `AGENTXX_GGML_WITH_AUDIO` 宏决定是否创建引擎、注册对应工具（
  `image_generate` / `video_generate` / `audio_transcribe` / `audio_speak`）。关掉的引擎
  在状态输出里记 `disabled`；自检程序需要两边都开时才创建目标。
- `GGML_MAX_NAME=160` 插件在 `add_subdirectory(llama.cpp)` 之前统一加（sd.cpp 的要求
  也是至少 160；两边现在分开编译，值保持一致）。
- sd.cpp 的构建目录放在外层构建根下（`{build}/ggml-sd`，`AGENTXX_GGML_SD_BUILD_DIR`
  可改），audio.cpp 的放在 `{build}/ggml-audio`，不能放在内层
  `agentxx_lib_repo-build` 的插件子目录里：再叠加 MSBuild 的临时工程会超过 260 字符，
  文件跟踪器直接报错。
- sd.cpp 的 WebP / WebM 媒体格式看 `thirdparty/libwebp`、`thirdparty/libwebm` 两个子模块：
  初始化了就开（`SD_WEBP=ON` / `SD_WEBM=ON`），没有就只编 AVI。子模块拉取：在
  `third_party/stable-diffusion.cpp` 里 `git submodule update --init ggml thirdparty/libwebp thirdparty/libwebm`。
- 插件默认关闭（`AGENTXX_ENABLE_PLUGIN_GGML=OFF`），三个工程一起编译很慢；`llama.cpp`
  子模块未初始化时插件自身跳过，不影响普通构建。`stable-diffusion.cpp` 或 `audio.cpp`
  子模块缺失时，对应的 `AGENTXX_GGML_SD` / `AGENTXX_GGML_AUDIO` 在配置阶段关掉（移动端
  本来就默认关），所以只编 llama.cpp 与 OCR 时只需拉 `llama.cpp` 一个子模块。
- llama.cpp（含 ggml）静态链接进插件。外层构建为 libagentxx 打开了 `BUILD_SHARED_LIBS`，
  插件在自己的目录范围内把它关掉，否则还会额外产出 `llama.dll` 与 `ggml*.dll`，加载插件时
  必须能找到它们。sd.cpp 与 audio.cpp 是外部工程，各自产出单份动态库。
- audio.cpp 的部分模型源码（例如 `pocket_tts` 的 `assets.cpp`）里写着 UTF-8 文本，上游
  只给个别模型目标加了 `/utf-8`。插件通过 `CMAKE_PROJECT_INCLUDE` 引入
  `cmake/audio_utf8.cmake`，给它的整个构建统一加，避免逐个模型补。
- sd.cpp 的静态库里没有 `stb_image_write` 的实现，插件用 `runtime/stb_write_impl.cpp`
  单独编一份，`sd_engine` 才能写 PNG。
- `audiocpp` 与 `stable-diffusion` 动态库在构建完成后复制到插件目录旁，插件加载时和它们
  同目录。这份依赖只放插件目录就够：主程序用 `LOAD_WITH_ALTERED_SEARCH_PATH` 加载插件，
  依赖从插件所在目录开始找（见 §14 产物布局）；Linux / macOS 由插件自带的 `$ORIGIN` /
  `@loader_path` 得到同样结果，不需要再往主程序目录复制。
- audio.cpp 的内置 VAD（`assets/framework/models`，约 1.8MB）也在构建时复制到插件目录旁：
  它按“模块目录/assets/...”查找，放进插件目录后不受启动时工作目录影响。

### 24.3 运行时

- `ModelPool`：按配置持有模型条目，估算占用来自 `estimated_mb` 或文件大小；加载前按
  `memory.ram_budget_*` 与系统剩余内存判断，空间不够按 `lru` / `fifo` 换出空闲模型，
  `keep_resident` 的模型不参与。图片 / 视频模型的 `llm-model` / `llm-vision-model` 引用
  （另一个模型条目的名字）在 `acquire` 里持锁解成模型文件路径，找不到时报“不是已配置的
  模型名”；被引用模型的文件大小也计入 `估计占用`（sd.cpp 用自己的加载器再读一遍）。
- `TaskQueue`：默认一个工作线程串行执行重任务，同一时刻只跑一个模型推理；`queue.workers` 配置多线程，
  或用能力 `plugin.agentxx_ggml.queue_workers`（`{"workers": n}` / `{"add": n}`）在运行时增减。
  同一模型的多个任务在 `ResidentModel::useMutex` 上排队、不同模型才能同时跑；队列满、等待超时、
  插件停止都会给调用方明确结果。文本生成通过 llama 的 abort 回调响应取消，
  图片 / 视频生成调用 `sd_cancel_generation`，audio.cpp 的 C ABI 没有取消接口，OCR 引擎在主机算子里看取消标记。
- 工具：`ggml_status`、`llm_generate`、`image_generate`、`video_generate`、
  `audio_transcribe`、`audio_speak`；能力：`plugin.agentxx_ggml.paddle_ocr`（供 `agentxx_paddle_ocr`
  调 OCR）与 `plugin.agentxx_ggml.queue_workers`。读写本地路径的工具在运行时自己查权限，由主程序权限中间件判定。
- 模型种类：`text` / `image` / `video` / `asr` / `tts` / `ocr`。stable-diffusion-cpp 不写 `kind`
  时看 `args.task`（`vid_gen` / `t2v` / `i2v` / `t2av` / `ref2va` / `fl2va` …）与是否带
  `video_frames` / `fps` / `audio_vae_path`，带了就是视频，否则是图片；`paddle-ocr` 引擎
  的模型种类固定是 `ocr`。
- 视频生成：调 `sd_generate_video`，结果帧与音频交给 `sd_ctx_get_dgl_ctx()` 借到的 DGL
  上下文，用 `video::save` 写文件（容器看输出扩展名，AVI 默认 MJPEG）；音频按画面时长裁剪。
- sd.cpp 的文本编码器不写死：`args.llm_path` / `llm-model` 指向哪个文件就用哪个（上游支持
  的 MiniMax-H3 Qwen3-VL-32B 变体、Qwen3-VL-4B + connector、Qwen3-VL-8B + ClipProj 等）。
  但 `family = minimax_h3` 在 sd.cpp 里固定按 `LLMArch::QWEN3_VL` 加载，并要求 hidden 5120
  且 50/64 层（或 4B/8B + connector/ClipProj）：Qwen3.5-9B 是 `qwen35` 架构（hidden 4096、
  32 层、含线性注意力层），既不是 Qwen3-VL 也没有匹配的投影，不能当 MiniMax-H3 的文本编码器。
- 模型配置：每条模型只有 `name` / `engine` / `path` 必填（`paddle-ocr` 例外：各阶段的模型写在
  自己的分段里，见 §24.6），其余参数放在 `args` 里，
  键名与上游命令行一致（llama.cpp 的 `ctx-size` / `n-gpu-layers`，sd.cpp 的
  `steps` / `cfg-scale`，audio.cpp 的 `family` / `session-option`）。引擎名只认全写：
  `llama-cpp` / `stable-diffusion-cpp` / `audio-cpp` / `paddle-ocr`，简写与旧参数名都已删除，写了会报
  配置错误；`args` 里认不出的键，llama、audio 与 paddle-ocr 会给配置警告（sd 的键原样交给上游）。
- llama 的默认上下文长度是 32768（`ctx-size`）；显存/内存紧张时在 `args` 里调小。
- 模型 `args` 按用途交给上游：sd.cpp 的选项表键在加载时作上下文选项、生成时作默认值；
  audio.cpp 的 `session-option` 与带点键作为会话选项（键原样保留，值转字符串）。
  语音识别因此可以换 VAD：模型 `args` 里写 `sense_asr.vad_model_path`，或工具参数
  `vad_path` 临时指定；不配时用插件目录里的 silero_vad。
- 日志去向：三个上游的默认回调都把日志直接写 stderr，TUI 全屏时一行就会顶乱画面。
  插件在第一次碰 ggml 之前先换回调（`runtime/ggml_log.h` 的 `installGgmlLogSink`，
  audio.cpp 走 `audiocpp_log_set`），只把警告与错误转给插件日志；后端注册打出的
  register_backend / register_device 两行因此不会落到终端上。

### 24.4 自检程序

`agentxx_ggml_selftest` 不进默认构建，用来在没有主程序的情况下确认链接与推理调用路径：

```bash
cmake --build <build> --target agentxx_ggml_selftest
<build>/exec/plugins/agentxx_ggml/agentxx_ggml_selftest --status
```

`--status` 打印三个上游版本、可见设备与内存；`--llm` / `--image` / `--video` / `--asr` /
`--tts` 分别用给定模型跑一次，便于排查是模型、路径还是适配层的问题。`--ocr <args.json|file> <image> [out.json]`
走与插件能力同一条路（模型池 + 队列 + `TavCapabilities::runOcr`），打印能力返回的 JSON；
`--ocr-graph <model.gguf> <inputs.txt> <out-prefix>` 直接跑一个阶段的图程序（阶段级数值对比用）。`--video` 收插件参数
同样的配置（与 `--config` 同一份），跑第一条 `kind: video` 的模型，没有 `kind: video`
时用 `GGML_SELFTEST_MODEL` 指定模型名；`GGML_SELFTEST_WIDTH` / `HEIGHT` / `FPS` / `FRAMES` /
`STEPS` 可以临时改几个生成参数。`--panel` 打印侧边栏用的快照 JSON（只看配置与内存
估算，不加载模型），改面板数据时先用它确认字段。调试构建生成的插件依赖 ASan 运行库，
单独运行自检程序时要把主程序目录加进 `PATH`。

### 24.5 侧边栏「本地推理」栏

同一个动态库同时导出 `agentxx_client_plugin_*` 入口（`tav_client.cpp`），在 `panel`
插槽上注册一份内容：id `agentxx_ggml.models`，标题「本地推理」。面板内容：

- 顶部一行是运行状态（`空闲` / `运行中` / `排队 N`）；内存与队列明细在 `ggml_status` 工具里，不占面板；
- 下面每个配置的模型一个折叠分组（`Collapse`，`id` = `ggml:<名字>`），标题是
  `名字 · 状态 · 估算占用`；**默认全部折叠**，点标题展开。展开体是键值对：文件位置、
  引擎与类型、各引擎自己的参数（上下文 / 批量 / 采样、尺寸 / 步数 / CFG、模型族 / 任务 /
  声音、OCR 各阶段模型文件与阈值）、估算占用、常驻与空闲释放、已加载与最近使用、上次错误；
- 模型正在推理或正在加载时把 `Collapse.loading` 置真，客户端把行首的 `+` / `-` 换成
  加载动画，状态写「运行中」。

展开状态由客户端按 `id` 维护，插件不自己记：重新推送内容不会把已展开的行收回去，
新出现的模型仍是折叠的；模型行因此不需要点击动作（旧的 `ggml.toggle` 动作已删除）。
没有侧边栏的精简主程序上注册失败即为降级，agent 侧工具照常可用。

**数据只有一条来源**：agent 侧把模型池与队列的当前状态整理成快照
（`tav_panel_source.cpp`），发布到 `plugin.agentxx_ggml.panel`；主程序转成
`WirePluginData` 下发，client 侧订阅同名频道后重画。快照带结构版本 `v`（当前 1）与
自增序号 `tick`（只用于诊断），客户端遇到更高版本只记一条警告并停在上一份内容上。

**推送时机**（不做定时轮询）：

- 队列每次变化（提交 / 开始执行 / 模型加载完 / 任务结束 / 空闲换出）时，插件在
  `TaskQueue::setChangeHook` 里打一个脏标记，多次变化合并成一次推送；
- 客户端晚接入：client 侧在 `agentxx.client.ready` 与
  `agentxx.client.state`（`connected`）时各发一次
  `send_plugin_data("agentxx.client.plugin.agentxx_ggml.refresh")`；agent 侧还订阅
  主程序约定主题 `agentxx.agent.host.client_attached`，有客户端接上就补一份。
- 推理期间的动画不靠插件推内容：行首的加载动画由客户端按 90ms 一帧重绘
  （见 [ui-layer.md](ui-layer.md) §8.7），插件只在状态真的变化时推一份快照。

**为什么要在主程序 IO 线程上发布**：插件接口表的 `publish` 是“投到主程序 IO 线程并等它
执行”的同步调用，而工具执行期间主程序 IO 线程正在等插件交结果——在工具线程上直接发布
两边会互等。现在队列线程只调 `request_driver`（任意线程可调、不阻塞）要一张 ticket，
主程序在自己的 IO 线程上回调时再生成并发布快照；`stop` 时取消未执行的 ticket。

代码分层：`tav_panel.h/.cpp` 是两端共用的协议与组件摆放（不引用引擎与模型池），
`tav_panel_source.cpp` 只在 agent 侧用，`tav_client.cpp` 是 client 入口。面板流程与
刷新请求在 `client_plugins` 模块的 13c 分组里测（插件未构建时跳过），快照内容用
自检程序的 `--panel` 确认。

### 24.6 OCR 引擎（paddle-ocr）

- **模型文件**：每个阶段一个 `.gguf`，由 `agent/plugins/agentxx_ggml/tools/convert_paddle_ocr_to_gguf.py`
  从 PaddleOCR 的 ONNX 模型转换（开发期工具，需要 Python 与 `onnx` / `numpy`，运行期不用 Python）。
  GGUF 里存权重（F32）、图程序 JSON（`agentxx.paddle_ocr.program`）与元数据：
  `arch` / `version`、rec 的 `chars`、layout 的 `labels`、table 的 `table.dict`。
- **配置**（ggml 插件的 `models` 列表，一条 OCR 模型一个条目，阶段各自成段）：

  ```yaml
  models:
    - name: ocr
      engine: paddle-ocr
      det: { model: det_small.gguf, limit_side_len: 960, thresh: 0.2, box_thresh: 0.45, unclip_ratio: 1.4 }
      rec: { model: rec_small.gguf, max_width: 3200, batch_size: 1 }
      layout: { model: layout.gguf, threshold: 0.5 }     # 可选
      cls: { model: textline_ori.gguf, threshold: 0.9 }    # 可选
      doc_ori: { model: doc_ori.gguf, threshold: 0.0 }     # 可选
      unwarp: { model: unwarp.gguf, max_side: 1600 }       # 可选
      table: { model: table.gguf }                         # 可选
  ```

  `det` 与 `rec` 必填（每段要写 `model`），其余阶段给了 `model` 才启用；顶层 `path` 对
  paddle-ocr 无效（写了会告警并被忽略）；认不出的键告警。各阶段路径按插件数据目录补全。
- **引擎**（`engines/paddle_ocr/`）：`ocr_program` 解析图程序，`ocr_graph` 的 `GraphModel`
  把程序节点建成 ggml 图并按需分段执行（`grid_sample` / `topk` / `gather_nd` / `where` /
  `pad reflect` / 浮点转整等放主机算，分段时先把前面的图算完拷回主机）；`ocr_ppocr`
  （检测 DBNet 后处理 + 裁剪 + 方向分类 + 批量识别 + CTC 解码）、`ocr_layout_model`、
  `ocr_orient_model`、`ocr_unwarp_model`、`ocr_table_model`（SLANet_plus，转换器把 `Loop`
  体换成自定义算子 `slanet_decoder`）各自封装一次推理；`ocr_pipeline` 按“整页方向 →
  去扭曲 → 版面 → 检测识别 → 区域归入 → 表格”依次执行，返回 `OcrResult`。
- **能力 `plugin.agentxx_ggml.paddle_ocr`**：入参 `{"image": "本地路径"}` 或
  `{"imageBase64": "..."}`，可选 `model`（配了多个 OCR 模型时必须给）；提交到 `TaskQueue`
  执行并等结果，返回 `{"ok": true, "lines": [...], "regions": [...], "docAngle": n,
  "elapsedMs": n, "table": {...}}`（`table` 在有整页或区域表格时出现），失败时是
  `{"ok": false, "error": "..."}`。`agentxx_paddle_ocr` 把它渲染成文字与 markdown（§13.2）。
- **模型池与设备**：`EngineKind::PaddleOcr` 的占用按各阶段文件大小相加；设备用
  `devices.prefer`（`auto` / 空 = 优先 GPU，`cpu` 手选 CPU，也可写 `vulkan0` / `vulkan1`
  这类设备名前缀）；线程数用模型条目的 `args.threads`（paddle-ocr 在 `args` 里只认这一个键），
  没写时用 `devices.threads`。同一模型的多次识别在 `useMutex` 上串行。
- **已验证的精度**：与 ONNX Runtime 对比，CPU 上各阶段误差在 1e-6 相对量级（layout 输出
  max_abs 1.6e-3、标签全部一致）；Vulkan 后端的浮点误差更大（layout 分数接近的类会换位），
  CPU 与 GPU 在样例图上的识别文本一致。

详细配置示例与字段说明见插件目录的 [README](/agent/plugins/agentxx_ggml/README.md)。