# 计划：下一轮重构与结构优化

## 1. 背景

本次对仓库当前代码做了全量通读与分析（`analysis.md`）：25 个分组里 24 组逐文件通读、`T24_test_infra` 结构级抽看，共整理出 360 条问题或风险（A-1…A-50、B-1…B-18、C-1…C-13、D-1…D-15、E-1…E-11、F-1…F-13、G-1…G-14、H-1…H-14、I-1…I-13、J-1…J-13、K-1…K-14、L-1…L-14、M-1…M-12、N-1…N-12、O-1…O-12、P-1…P-14、Q-1…Q-15、R-1…R-15、S-1…S-15、T-1…T-12、U-1…U-13、V-1…V-13、W-1…W-14、X-1…X-11）。上一轮 `architecture-review` 的 S1–S13（会话成员拆分、中间件图状态键类型化、控制面去除直接调用、客户端 overlays / ui_components / config_loader 拆分）已经完成，本计划只处理该轮之后仍存在或新暴露的问题。

不做这些改动的代价：

- 若干跨线程、生命周期问题（V-2、V-3、F-1、F-2、P-1、P-2、R-2、U-2、G-3、I-2 等）会产生偶发崩溃、死锁或数据损坏，且很难复现。
- 运行核心、客户端主类、插件管理器、JS 引擎等处的巨型函数与重复实现继续增加的话，改动风险与编译时间都会上升。
- 测试用例源码（约 15.4 万行）不在任何通读分组内（X-1）；测试基础设施的全局状态、跳过无汇总、`boundaries` 静默跳过（X-2…X-11）让“全绿”的含金量不足。
- 构建脚本与依赖版本分散在 11 个脚本、多份下载逻辑里（W-1…W-14），平台行为已经开始分叉。

本计划允许破坏性重构：不要求兼容旧插件与旧数据（仓库当前未发布稳定版；接口表、wire 协议、配置键都有生成物与校验，可按规则整体升级）。

## 2. 现状调查

按主题列出本次查到的关键现状（只列后面方案会用到的部分，完整内容见 `analysis.md` 对应章节）：

### 2.1 agent 运行核心（§2 A-1…A-50）

- `SessionStore`（`lib/src/agent/session_store.cpp`）一个类兼七类职责，写失败标记是整个库一份（A-1、A-21），每个方法重复 `lock_guard + catchError`（A-22）；`AgentContext`（`lib/include/agentxx/agent/context.h`）是 30+ 公开字段的集中对象（A-2）。
- `BaseAgent::init`（621 行）、`runTurnAsync`（573 行）、`AgentHost::spawnOneTask`（627 行）三个超长函数承担启动、轮次、子代理派生（A-14、A-34）；取消判定靠错误文案子串匹配（A-35）；`finishEntry`（约 270 行）兼做调度收尾与结果投递（A-36）。
- `AsyncWorkManager` 兼五种职责（A-49）；后台任务存储根按创建者会话固定，同一会话并发两个子代理时第二个被拒（A-17）；队列并发额度取的是候选条目自己的上限（A-37）；子代理配置派生另写一套字符串解析（A-39）。
- `SessionStoreHooks` 与 `ViewHistory::ViewHooks` 两套持久化回调（A-5）；`LlmContext` 与 `ViewHistory` 各自实现节流写盘（A-6）；`deps/injector.h` 是无引用死代码（A-9）；`SessionMeta` 混装六件事（A-10）。

### 2.2 会话端点与 IO 层（§3 B、§4 C）

- 端点与运行时：`SessionRuntime::Config` 与 `EndpointConfig` 六个字段重复（B-1）；`AgentEndpoint`（`host_endpoint.h:544-740`）兼五职（B-3）；`HostEndpoint` 把连接表、关注集合、广播订阅、观察者与出站分发混在一起（B-4）。
- host tool 调用号在每个 agent 各自分配，回话却转给所有 agent（B-8）；`handleListDir` 无根目录限制（B-9）；停止的会话运行时仍留在 `sessions_` 表（B-10）；消息分发靠三处按类型分支（B-14）。
- 流事件桥与中间件：自动与手动压缩是两套流程且规则已分叉（C-1）；`SessionInbox` 合并输入写数据库时丢字段（C-3）；传输发送满时静默丢消息（C-4）；`EventBridge`（`lib/src/agent/stream/event_bridge.cpp:435-785`）兼写入与发布（C-6）；图数据值分派手写三处（C-7）；`SummarizationMiddlewareHandle::onModelcallRunFunc` 377 行（C-2）。

### 2.3 配置、提示词与协议编解码（§5 D、§13 L-1…L-4）

- 训练直接改共享 agent 配置且评估后不恢复（D-1）；`PromptSourceRegistry` 刷新失败不重试（D-2）；`wire_protocol.cpp` 1175 行手写序列化（D-3），反序列化无范围检查（D-5）；诊断包“最近 50 条”取成最早 50 条（D-6）；assembly 快照单个拼接函数约 420 行且两计数恒为 0（D-7）。
- 配置加载拆分后仍有：YAML 布尔 / 数字解析多套规则（L-2）、配置合并与默认值分散（L-3）、语言取值覆盖（L-4）、`main()` 约 700 行且各模式启动代码重复（L-1）；`agent/client/src/config_loader.cpp` 是配置键目录的权威实现（`config-keys.json` 67 键，其中 3 个废弃旧键）。

### 2.4 插件框架、接口头与管理器（§6 E、§7 F、§23 V、§11 J-1/J-2）

- `ClientPluginManager`（`client_plugin_manager.cpp` 5058 行 + `client_plugin_ui_content.cpp` 2162 行）承担七块职责（V-1）；`ReplySlot`、`ToolContentDoneState`、`KindCallBridge` 三套裸 new/delete 回调句柄（V-2）；`runLoaderTask` 线线程池任务无异常保护（V-3）；`invokeKindCapability` 跨线程写状态（V-4）；`loadNativeAsync` 约 470 行且有 8 处重复清理（V-6）。
- `PluginManager` 侧挂载失败路径写已删除记录（F-1）、`mountOneAsync` 把裸 `Entry*` 带过 `co_await`（F-2）、多个函数用函数级 static 空对象作默认返回值（F-8）；插件结果归属只写 `"plugin"` 或留空（J-1）；`ImplSpec::CancelFn` 从未调用（J-2）。
- 插件 SDK 头（`lib/include/agentxx/plugin/api/`）：client 同步入口每次重查 17 张表（E-1）、异步入口 lambda 按引用捕协程帧局部对象（E-2）；`ToolRow` / `Content` 的 `user_data` 裸指针且无注销入口（E-7）；头部 4242 行 header-only 套件重复样板（E-6）。

### 2.5 协议与 provider、控制面、FFI（§8 G、§9 H、§10 I）

- A2A 与 ACP 对 `BaseAgent` 线程假设相反（G-1）；取消指令不能打断运行中的轮次（G-2）；A2A 任务记录跨线程无同步（G-3）；`McpClient` 有循环引用且 stdio 写路径阻塞 io 线程（G-4）；两个 provider 的 HTTP 与流式收尾整段复制（G-7）。
- 控制面：`ControlPlane::registerBuiltinCommands` 422 行（H-14）；插件发起命令按本机来源执行、嵌套深度写死为 1（H-1）；命令表无锁（H-2，待核实）；`Discovery` 混做三事（H-9）；`RemoteConfirm` 档不可用（H-7）。
- FFI：`manager_` 跨线程拷贝与重置无同步（I-2）；缺少客户端上下文时 op 静默返回成功空对象（I-6）；`ffi_api.cpp` 1329 行样板重复（I-8）；ffigen 配置写死本机路径（I-13）；FFI 符号 33 个，`ffi_symbols.map` 与头文件必须同步。

### 2.6 支撑模块与节点 / 工具层（§11 J、§12 K）

- `key_metrics` 等统计里取消计数键大小写不一致（J-8）；`SettingsDb::ensureOpen` 失败后保留半开连接（J-6）；中断块 JSON 读写不对称（J-9）。
- 节点：`git worktree remove` 用的仓库根与会话绑定时不一致（K-1）；subagent 的 `session_id` / `sessionId` 两个方向都错（K-2）；`ToolcallWrapNode::execTool` 是无人调用的第二套入口（K-3）；`runToolBatch` 取消分支丢状态（K-4）；后台任务工具权限检查在无应答方时放行（K-5）；`modelcall.cpp` 四个 250 行以上函数（A-14、K-6）。

### 2.7 客户端与 TUI（§13 L、§14 M、§15 N、§16 O）

- 界面主类职责过多、`start()` 约 480 行（O-1）；`onSync` 手工保留字段清单（O-2）；弹窗回调执行中 `popModal()` 析构自身（O-3）；`InterruptView` 可写静态返回值（M-4）；`renderItemRows` 是 808 行单函数 / `ui_components.cpp` 1630 行（N-1、§1.3）；行数有真实渲染与估算两个来源（N-2）；表单控件状态初始化抄四份（N-3）；每键入一个字符重收控件 id（N-11）。
- UI 线程同步遍历目录并做整文件 Base64（M-6）；异步回调捕获裸 `this`（M-7）；`showToast` 在 UI 线程操作 `ex_` 上的定时器（O-7）。

### 2.8 插件群（§17 P、§18 Q、§19 R、§20 S、§21 T、§22 U）

- chatbot（42 文件 / 16,779 行）：`runOnIoBlocking` 超时后访问已失效的调用方局部量（P-1）；QQ 网关把裸 `this` 排进主程序 io 线程（P-2）；附件下载阻塞插件 io 线程且无上限（P-3）；跨人设保护未实现（P-4）。
- JS 引擎与 ggml（27 文件 / 19,375 行）：JS 引擎单文件 11,462 行、单类三个巨型 switch（Q-1）；异步 start lambda 捕获 case 块局部变量（Q-2）；JS 值引用泄漏（Q-3）；`ModelPool` 线程约定不一致（Q-4）；ggml 日志回调用进程级全局（Q-7）。
- 媒体与输入（59 文件 / 14,327 行）：computer_use 的 schema 与执行体命令枚举不匹配（R-1）；`OrtModel::load` 持锁再调 `unload` 活锁（R-2）；截屏工具与流式线程共用 GDI/DXGI 对象无锁（R-5）；websearch 网络等待无超时（R-8）。
- 文件系统 / 命令 / codegraph（11 文件 / 10,813 行）：路径锁只覆盖 write/edit（S-1）；overwrite 先删目标再执行（S-2）；edit 用临时文件 rename 丢权限位（S-3）；codegraph 监视路径未接通（S-12）；execute_command 截断文本给假 store ID（S-13）。
- 其他插件（32 文件 / 13,241 行）：选区监听用函数级 static（T-1）；`netCallWait` 副本第三份（T-2）；`math_impl.h` 1500 行（T-4）；`rag` 卸载直接 delete 状态（T-6）。
- benchmark（14 文件 / 11,567 行）：`runLongCtxScenario` 约 1030 行（U-1）；4 处提前返回时存在可 join 线程会 `std::terminate`（U-2）；FFI 符号表手写 17 个（U-3）；路径写死 `linux-release|linux-debug`（U-4）；mock LLM 用请求体子串判定（U-6）；`BenchReporter` 手写 JSON（U-7）；子进程聚合失败仍返回 0（U-11）。

### 2.9 构建 / schema / 脚本（§24 W）

- 11 个平台构建脚本各自准备依赖、拼 `cmake -D...`：`-DAGENTXX_BUILD_TEST` 等开关各出现 11 处，`VERSION` 读取块 8 份，ccache 6 份，环境检查 4 份（W-1）；多数 `.sh` 没有 `set -e`（W-11）；`linux_temp_test_run.sh` 引用未定义 `$abi` 与不存在的 `test_temp`（W-2）。
- 依赖下载没有校验和（W-3）；`AGENTXX_DEPS_FORCE=1` 对 Boost/OpenSSL 不生效（W-4）；Windows 下载 ragel 6.10 放进 `tools/ragel-7.0.4`（W-3、W-4）；`deps/libbuild.sh` 内 OpenSSL 下载块重复、ragel 结果靠 stdout 末行、Android NDK 路径写死 `linux-x86_64`（W-10）。
- `gate.sh` 与 `gate.ps1` 检查项不一致，`--build` 不 install 不编插件（W-7）；`check_plugin_exports.sh` 不查必需入口（W-6）；Windows 环境判断与 VS 发现写了三份（W-8）；`build_plugins.sh/.ps1` 两套实现（W-9）。
- schema：`config-keys.json`（67 键）、`wire-schema.json`（protocolVersion 6，44 条消息）、`ids.def.json`（能力 1、通知点 7、取值点 5、广播 13、前缀 1）、两个界面定义与生成的 JS kit；生成入口 `gen_ids.ps1` / `gen_ui_kit.ps1` 前置条件分散（W-12）；JS kit 版本常量与模板展开限制（W-13）。

### 2.10 测试基础设施（§25 X）

- 测试程序 `agentxx_test` 注册 152 个模块（`test.cpp`）；160 个测试用例 cpp 共 154,197 行不在任何分组清单内（X-1）。
- 模块注册表是线性代码、名字与函数三处手写，`test_test_modules` 用文本解析生成文档（X-2）；测试目标把 chatbot / paddle ocr 逻辑与整个 `client/src` 编进同一可执行文件（X-3）；夹具与声明头混放、`test_agent.h` 实为本地 LLM 模拟器（X-4）；夹具依赖进程级全局状态（X-5）。
- `test_boundaries.cpp` 2046 行 18 条规则，四条接口表规则共用 `ifaceViolations`（X-6）；源码根缺失时整体跳过报通过（X-7）；停用词表与扫描下限写在源码里（X-8）；多个模块环境不全时静默跳过且无汇总（X-9）。

## 3. 方案

每批独立提交、独立验证；批内按“先加回归测试，再改实现”的顺序。前 3 批处理正确性问题，4–6 批处理结构与重复实现，7–8 批处理构建与测试设施。

### 第 1 批：修复跨线程与生命周期问题（高风险正确性）

改什么：

- 插件回调句柄统一成自持有的一次性对象（`shared_ptr` 或带状态的 id 表），修 V-2 的二次 `ReplySlot::onDone` 竞态；`runLoaderTask` 包 try/catch 并保证完成通知必发（V-3）；`invokeKindCapability` 回调只投递回 io 执行器（V-4）。
- `PluginManager` 挂载失败路径不再写已删除记录（F-1），`Entry*` 改弱引用 / shared_ptr（F-2）；`mountOneAsync` 与 `client_plugin_kind` 的跨线程字段改为只在 io 线程读写。
- chatbot：`runOnIoBlocking` 的结果状态改 `shared_ptr` 传到回调（P-1），QQ 网关只投递 `shared_ptr`/`weak_ptr` 而不传裸 `this`（P-2、P-6），附件下载设总超时与上限（P-3）。
- 媒体：`OrtModel::load` 不在持锁状态下调 `unload`（R-2）；截屏/流式共用对象加互斥或改单线程使用（R-5）；websearch 网络等待加超时并接取消（R-8）。
- 其他：A2A 任务记录统一在一条线程读写（G-3）；FFI `manager_` 读写加同步（I-2）；TUI 异步回调改弱引用（M-7）；`InterruptView` 去掉静态返回值（M-4）；benchmark 的线程全部 RAII join（U-2）。
- 为每条修好的缺陷补或改用例（已有测试覆盖的模块优先在对应 `agent/test/**/test_*.cpp` 里加）。

怎么验证：`agentxx_test -f --log-level warn`（Debug 构建含 ASan + UBSan）；对 flaky 的并发路径循环跑目标模块 50 次（例如 `agentxx_test plugin_runtime plugin_sdk client_plugins usage_ledger`）。对应问题编号：V-2、V-3、V-4、F-1、F-2、P-1、P-2、P-6、M-6、M-7、O-3、O-7、R-2、R-5、R-8、G-3、I-2、U-2、A-43、A-45、A-46。

### 第 2 批：运行核心拆分（BaseAgent / AgentHost / SessionStore / AsyncWork）

改什么：

- `BaseAgent::init`、`runTurnAsync`、`AgentHost::spawnOneTask` 拆为若干步骤函数（启动准备 / 轮次执行 / 子代理派生 / 结果投递）（A-14、A-34）；`finishEntry` 拆出调度收尾与结果投递（A-36）。
- 取消判定改成类型化结果或类型化异常，不再匹配错误文案子串（A-35）。
- 后台任务：存储根按任务分配、同一会话允许并发子代理（A-17）；队列并发额度改取自身配置（A-37）；`AsyncWorkManager` 拆出任务表、存储、投递三块（A-49）。
- `SessionStore` 按职责拆小类（会话元数据、消息读写、视图历史、租约）（A-1），写失败标记改为每会话一份（A-21），样板集中到一处（A-22）；`SessionMeta` 拆出多组字段（A-10）；删除 `deps/injector.h`（A-9）。
- `SessionStoreHooks` 与 `ViewHooks` 合并为一份持久化回调（A-5）；`LlmContext` 与 `ViewHistory` 的节流写盘共用一处（A-6）；`SessionRuntime::Config` 与 `EndpointConfig` 合并（B-1）。
- 端点：`AgentEndpoint`（B-3）与 `HostEndpoint`（B-4）按连接表 / 关注集合 / 广播订阅 / 出站分发拆成员对象；`AgentEndpoint` 的 host tool 调用号改为连接级（B-8）；会话运行时停止即移出表（B-10）；消息分发改编译期表（B-14）。
- 中间件：自动与手动压缩合并到一条流程（C-1）；`SessionInbox` 合并输入保留全部字段（C-3）；发送满时的处理改为显式错误或有界队列并上报（C-4）；`EventBridge` 拆写入与发布（C-6）；图数据分派改成表（C-7）。

怎么验证：`agentxx_test -f --log-level warn`，重点 `agent`、`event_*`、`summarization`、`session_*`、`async_work`、`feature_points`、`input_delivery`；`boundaries` 校验拆分后的文件分层（`kLibModuleRules`）；`architecture-review` 相关文档（`docs/zh-cn/design/index.md`、`events.md`）同步。对应编号：§2 全部高、中项，B-1、B-3、B-4、B-8、B-10、B-14，C-1、C-3、C-4、C-6、C-7。

### 第 3 批：插件框架与插件管理器

改什么：

- `ClientPluginManager` 按职责拆出内容控制器、工具渲染服务、快捷键 / 定时器 / 浮层服务、命令与网络服务（V-1）；`publishUiContentSnapshot` 换成版本戳重建，删 5 份手工缓存比较（V-7）；`onPluginData` / `onDelta` 不再每条解析登记表 JSON（V-8）；定时器、快捷键句柄、工具行绑定回收（V-9）。
- `PluginManager` 把 `mountOneAsync`、`loadNativeAsync` 的失败清理统一成 RAII guard（V-6、F-2）；函数级 static 空对象默认值去掉（F-8）。
- 插件参与功能埋点 / 结果产出：产出方标记从字符串换成实例 id（J-1）；`ImplSpec::CancelFn` 真正接到取消流程（J-2）；`countTokens` 身份串补上 `tool.id` 与附件（J-3）；in-flight 等待方在清表时收到唤醒（J-4）。
- 插件 SDK 头：路径权限查询失败与超限区分返回（E-3）；异步入口去掉按引用捕协程帧局部对象（E-2）；`ToolRow` / `Content` 的 `user_data` 换成登记表句柄并有注销入口（E-7）；`PointImplOptions::ownerTag` 改值类型（E-8）；广播声明不再字符串拼 JSON（E-5）。
- 插件多实例规则：去掉各插件里的函数级 static / 可变全局（Q-7、R-12、T-1、U-5、A-48）。

怎么验证：`agentxx_test plugin_runtime plugin_sdk plugin_bridge plugins plugin_resources plugin_multi_instance client_plugins feature_points`；单插件 JS / 多实例用例；`boundaries`（接口表四件套与数量）；需要时用 `agent/script/build_plugins.ps1` 重编插件后再跑。

### 第 4 批：协议与 provider、控制面、FFI

改什么：

- A2A / ACP 统一对 `BaseAgent` 的线程约定（G-1）；取消指令能在轮次运行中生效（G-2）；`McpClient` 断循环引用、stdio 写移出 io 线程（G-4）。
- 两个 provider 的 HTTP 请求与流式收尾共用一份实现，差异用参数 / 类别枚举表达（G-7）；JSON-RPC 封装统一（G-5）；Responses 路径补截断与 `stop_reason` 语义（G-9）；ACP 通知与字符串 id 响应修好（G-10）；A2A 各接口补全或删掉（G-11）；非流式请求接取消（G-13）。
- 控制面：`ControlPlane` 拆出命令执行器、路由、发现三块（H-3、H-9、H-14）；插件命令来源与嵌套深度按配置生效（H-1）；命令表加锁（H-2）；错误码与参数检查改表驱动（H-4、H-5）；`RemoteConfirm` 档要么实现要么删除（H-7）。
- FFI：缺上下文时返回明确错误（I-6）；`ffi_api.cpp` 导出函数样板用宏 / 模板收拢（I-8）；FFI 配置与 YAML 键名共用映射（I-1）；ffigen 路径与生成物一致性检查（I-13）。

边界提醒：接口表改成员需追加到表尾并抬 `VERSION`，重排、改签名或删成员要换 IID；`ffi_symbols.map`、`ffi_api.h`、`ffi.md`、`agent/ffi/dart/ffigen.yaml` 与示例同步。wire 结构变化要改 `wire-schema.json` 生成源并抬 `protocolVersion`，重新生成协议字段文档与 Dart 模型。

怎么验证：`agentxx_test -f --log-level warn`（重点 `mcp`、`acp`、`a2a`、`openai_provider`、`anthropic_provider`、`control_*`、`http`、`wire_roundtrip`、`wire_schema`、`ffi_c_api`）；`check_sdk_negative_compile.sh`；`gate.sh`。

### 第 5 批：客户端与 TUI

改什么：

- `main()` 拆出各运行模式（TUI / JSONL / stdio / 训练）的组装与启动代码（L-1）；顶层协程包 `catchErrorAsync`（L-6）；YAML 解析规则统一（L-2）；配置合并与默认值收进一处（L-3）；语言取值来源统一（L-4）；删除未使用的配置读取入口和 `makeSubAgentConfig`（L-3、L-11）。
- `ui_components.cpp` 的 `renderItemRows`（808 行）按行类型拆小函数并有测试（N-1）；行数只保留真实渲染一个来源，`measureItem` 与渲染一致（N-2）；表单控件状态初始化合并（N-3）；数值校验拒绝 `inf`/`nan`（N-4）；折叠键用稳定 id 而不是显示文本（N-5）。
- TUI 主类按职责拆出会话视图、输入区、弹窗管理、事件订阅（O-1、O-2）；弹窗关闭不再在回调里析构自身（O-3）；请求应答表加超时与断线清理（O-5）；`showToast` 的定时器操作改投递（O-7）；`onSync` 字段清单由数据结构生成（O-2、O-8）。
- 渲染路径的适配报告只在 debug 或出错时打印（N-7）；每键入一个字符不重收整棵树控件 id（N-11）；`validateForm` 不再无条件抬 `form.version`（N-6）。
- 删除客户端里未用的旧入口与重复实现（L-7、L-8、L-10、L-14、M-12、O-10…O-12）。

怎么验证：`agentxx_test -f --log-level warn` 中 `tui_*`、`ui_snapshot`、`ui_capabilities`、`ui_items`、`config_loader`、`jsonl_runner`、`markdown_*`；渲染改动跑 `ui_snapshot` 并人工查看 `.snap` diff（`AGENTXX_UPDATE_UI_SNAPSHOTS=1 agentxx_test ui_snapshot`）；`client/src` 仍受 `boundaries` 规则 1、规则 6、规则 13 约束。

### 第 6 批：插件群与 benchmark

改什么：

- chatbot（P-1…P-14）：出站名额与等待方通知（P-5、P-7）；会话状态回收（P-8）；配置读取收拢（P-9）；删除插件自带的重复基础工具或明确依赖主程序工具（P-11）。
- JS 引擎与 ggml（Q-1…Q-15）：`agentxx_javascript_engine.cpp` 按桥接面拆文件（引擎对象、JS 值与引用、桥方法、模型池）（Q-1）；JS 值引用计数与 Promise 释放成对（Q-3）；`ModelPool` 线程约定写明并实现一致（Q-4）；ggml 日志回调改实例态（Q-7）；配置解析严格度统一（Q-11）。
- 媒体与输入（R-1…R-15）：computer_use 的 schema 与执行体命令统一（R-1）；mediaxx 两份参数构造合一、可取消（R-3）；媒体库取消按实例隔离（R-4）；websearch 缺省超时修复（R-9、R-10）；权限声明补齐写路径（R-11）。
- 文件系统 / 命令 / codegraph（S-1…S-15）：路径锁覆盖 move / copy / remove，并按路径粒度持有（S-1、S-5）；overwrite 先写临时再替换（S-2）；edit 保留权限位与硬链接（S-3）；取消语义统一（S-4）；grep / edit 加输入与输出上限（S-6、S-7）；同步与协程执行体合并（S-8）；codegraph 监视路径修通（S-11、S-12）；execute_command 截断不带假 store ID（S-13）。
- 其他插件（T-1…T-12）：分区监听实例状态（T-1）；`netCallWait` 统一为一份带超时的实现（T-2）；共享的 5 份插件头合并（T-3）；math / planning / rag / system_monitor（T-4…T-8）；插件入口统一判空（T-9）。
- benchmark（U-1…U-13）：`runLongCtxScenario` 拆小（U-1）；FFI 符号表从 `ffi_symbols.map` 生成（U-3）；路径从构建目录推（U-4）；`BenchReporter` 用 `utilxx_base::Json`（U-7）；mock LLM 按结构化字段判定（U-6）；失败场景让进程返回非 0（U-11）；场景清单单一来源（U-12）；`runBench` 处理 0 迭代（U-13）。

怎么验证：按插件分模块运行 `agentxx_test` 对应模块（`plugins`、`plugin_llm_uncensored`、`paddle_ocr`、`client_plugins`、`codegraph`、`filesystem`、`command`、`web_search`、`screen_capture`、`cpu_gpu`、`text_selection` 等）；改插件源码后 `build_plugins` 重编并跑 `check_plugin_exports.sh`；benchmark 改动在空载机器上对比 `bench_*.json`（与本次 T23 记录同机对比）。

### 第 7 批：构建 / schema / 脚本

改什么：

- 删除 `linux_temp_test_run.sh`（W-2）；新增统一的构建参数生成（`libbuild.sh` 里的公共函数或 CMakePresets），11 个构建脚本只保留平台步骤（W-1）；所有 `.sh` 加 `set -euo pipefail` 并检查 strip / 复制结果（W-11）。
- 依赖清单（版本、URL、sha256、提交号）一份，`libbuild.sh` 与 `prepare_windows_deps.ps1` 共读（W-3）；修 FORCE 语义（W-4）；修 ragel 版本与目录名（W-3）；修 Windows 提权安装退出码判断与 WebClient 释放（W-5）；NDK 主机目录按 `uname` 推导、Android API 级别统一（W-10）。
- `gate.sh` / `gate.ps1` 共用检查清单：`--build` 后 install 并构建插件目标；两侧都跑 `gen_ids --check`；基准失败按场景返回码判定（W-7）。
- `check_plugin_exports.sh` 校验必需入口符号且 `nm` 失败即错（W-6）；`build_plugins.*` 目标发现与锁只留一份实现，统计区分失败与未执行（W-9）；Windows 环境判断与 VS 发现收进一个 PowerShell 模块（W-8）。
- 生成入口合并（检查 dart / 子模块、固定仓库根），为界面 kit 生成物加一致性测试（W-12）；JS kit 的版本常量从同一声明源生成、模板分行输出（W-13）；`bump_version.sh` 提示改为仓库约定的提交信息（W-14）；`config-keys.json` 里三个废弃旧键删除并让 `config_loader` 直接拒绝（需同步 `config-keys.md`，会改变 `config_keys` 测试的期望）。

怎么验证：各平台 Debug 构建脚本 + `build_plugins`；`gate.sh`（Linux 容器或 WSL）与 `gate.ps1`（Windows）；`agentxx_test boundaries config_keys wire_schema`；`git ls-files --eol` 检查 LF；在无缓存的干净构建目录跑一次完整构建（至少一个平台）。

### 第 8 批：测试基础设施

改什么：

- 补做 T24 用例源码的通读（X-1），形成单独报告；通读中发现的问题并入本批或后续。
- 模块表写成单一数据清单（名称、调度方式、函数、是否仅 client），由它生成注册代码与 `docs/zh-cn/design/test-modules.md`（X-2）。
- 夹具移到 `include/agentxx-test/fixtures/`，长夹具拆 .cpp；`test_agent.h` 拆出本地 LLM 模拟器（X-4）；夹具改按作用域创建与销毁，去掉全局登记表与共享 `ioCtx`（X-5）。
- 测试目标减少直接编译的 `client/src` 与插件源码，改为链接库 / 插件产物（X-3）。
- `test_boundaries.cpp` 改表驱动规则，每条规则独立违规列表与报告（X-6）；源码根缺失、扫描量异常计入 skipped 并要求 gate 不跳过（X-7）；停用词表与豁免路径移到 schema 配置（X-8）。
- `TestResult` 增加 skipped 并输出跳过清单（X-9）；`tableOpWait` 在插件执行线程上调用时立即失败（X-11）；`HttpFixture` 固定装置格式加版本迁移（X-10）。

怎么验证：`agentxx_test -f --log-level warn`（等价于 `gate.sh` / `gate.ps1` 的测试部分）；检查跳过清单为 0 或全部为白名单；`boundaries` 的规则数、扫描量与文档保持一致（改词表 / 阈值时同步文档）。

## 4. 边界与兼容

- 允许破坏性改动：不保留旧插件二进制，不保留废弃配置键的解释兼容；插件接口表可整体抬 `VERSION` / 换 `IID`，但必须同步 `kInterfaceTableCount`（agent 侧 19 张 = 9 通用 + 10 业务，client 侧 17 张 = 9 通用 + 1 `agentxx.net` + 7 业务）、`docs/zh-cn/design/plugins.md` 与 `boundaries` 规则 7–10。
- FFI 对外符号 33 个：新增能力要同时加 `ffi_api.h` 声明、`ffi_symbols.map`、同名 op、`ffi.md`、`agent/ffi/dart/ffigen.yaml` 与示例；删除或改签名按 FFI 文档的规则处理（当前允许破坏性）。
- wire 协议：`wire-schema.json` 的 44 条消息与 `protocolVersion 6` 是生成物；任何字段增删改要改生成源、重新生成 `wire-protocol-fields.md` 与 Dart wire 模型，并递增 `protocolVersion`。
- 配置键：`config-keys.json` / `config-keys.md` 是生成物（`AGENTXX_UPDATE_CONFIG_KEYS=1`）；新增或删除键要改 `config_loader` 并重新生成。废弃旧键（`models` / `plugins` / `use_model`）可在第 7 批直接删除。
- 界面描述层：改 kit 或块定义后跑 `gen_ui_kit.ps1`，提交 `agentxx_ui_kit.g.h`、`agentxx_ui_blocks.g.h`、`agent/js/agentxx_ui_kit.js` 与 `docs/zh-cn/design/agentxx-ui-*.md` 生成物；调整能力表要同步客户端能力快照。
- 文档：中文是基准；改 `docs/zh-cn/design/*` 后同步检查 `docs/en` 对应章节；改构建脚本要同步 `docs/zh-cn/build/*` 与 `docs/zh-cn/develop.md`。
- 历史任务目录 `resource/history/` 不修改（含本目录）；文档与注释用词遵守 `docs/zh-cn/design/writing-style.md`，`boundaries` 规则 15 会检查。

## 5. 验证

每个批次至少执行：

1. 构建：Windows `agent/script/windows_debug_build.bat --quick`（改插件后另跑 `build_plugins.ps1`）；Linux/macOS `agent/script/linux_debug_build.sh` / `macos_debug_build.sh`（或目标平台脚本）。改构建脚本时在干净构建目录跑一次完整构建。
2. 测试：`agent/script/gate.sh`（Linux/macOS）或 `pwsh -NoProfile -File agent/script/gate.ps1`（Windows）；或直接 `agentxx_test -f --log-level warn`；改动涉及的模块单独点名运行（模块名见 `docs/zh-cn/design/test-modules.md`）。
3. 规则校验：`agentxx_test boundaries config_keys wire_schema`；改插件后用 `agent/script/check_plugin_exports.sh`；改 SDK 后用 `agent/script/check_sdk_negative_compile.sh`。
4. 渲染改动：`AGENTXX_UPDATE_UI_SNAPSHOTS=1 agentxx_test ui_snapshot` 后逐文件查看 `agent/test/snapshots/ui/*.snap` 差异再提交。
5. 性能相关（运行核心、插件管理器、JS 引擎、benchmark 自身）：在空载机器上跑 `agentxx_benchmark`，与本次通读时同机记录对比。
6. 文件格式：`git ls-files --eol` 确认自己改过的文件为 `w/lf`；文档 / 注释 / 提交信息符合 `writing-style.md`，提交信息用 `范围: 做了什么`（中文）。

## 6. 风险

- 线程与生命周期改动（第 1–3 批）可能引入新的竞争或死锁；每个修复都配回归测试，并在 Debug（ASan + UBSan）下跑多轮；如果某处无法稳定复现，先加断言 / 日志再改。
- 运行核心与路由器拆分（第 2 批）涉及取消、后台任务投递、会话持久化，回归范围大：按 A/B/C 三章分小块提交，每块跑对应模块与全量 `agentxx_test -f`。
- 协议、接口表、wire schema、FFI 的改动会打破现有插件与 Dart 客户端：必须先改生成源与文档，再重编插件与客户端；不保留旧插件（重建插件库）。
- 构建脚本合并（第 7 批）影响所有平台，Windows 的 `cmd.exe` 解析限制（ASCII、CRLF、标签偏移）与 macOS 签名流程容易出错：每平台至少一次手工验证；保留原脚本直到新入口在该平台跑通。
- 测试基础设施调整（第 8 批）会改变测试目标依赖与编译内容：分步改（先模块表，再夹具，再目标依赖），每步后全量跑测试。
- 依赖版本升级 / 校验和固定（第 7 批）可能暴露原本静默使用不同版本的问题：先在 Linux 与 Windows 各跑一次干净构建，再删旧缓存说明。
- 回滚方式：每批单独提交；破坏性改动集中在单独提交里，可通过 `git revert` 回退；涉及生成物的提交同时包含生成脚本与产物，回退时一起回退。
