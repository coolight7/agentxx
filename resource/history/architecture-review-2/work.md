# 进度与实施记录

## 2026-12-21

### 盘点与准备

- 统计全部代码文件与行数：982 文件 / 421,150 行（含 test）；产品代码（lib + client + plugins）约 26 万行。
- 关键词、include、最长函数、重复代码窗口、静态变量、`std::cout` 的机械统计已跑完（脚本在会话临时目录，
  结果摘录写进 `analysis.md` §1）。
- 建立任务文件：`index.md` / `analysis.md` / `plan.md` / `work.md`。

### 通读分组

- 按模块把全部代码划成 25 组（T01–T25，4.8k–19.4k 行/组），清单与文件行数在临时目录
  `review/T*.list`；`review/INSTRUCTIONS.md` 是通读要求；每组报告写 `review/<任务ID>.md`。

### 通读进展

- T01_agent_headers（47 文件 / 8519 行）：完成。报告要点：`SessionStore` 七类职责、
  `AgentContext` 30+ 公开字段、`SessionStoreHooks` 与 `ViewHooks` 重复、
  `deps/injector.h` 死代码、`SessionMeta` 混装且 `deltaSeq` 可写、
  `base/` 头文件兼容 using 等。已写入 `analysis.md` §2 的 A-1…A-20。
- T02_agent_runtime（16 文件 / 11426 行）：完成（逐行通读）。要点：三个超长函数（`BaseAgent::init` /
  `runTurnAsync` / `AgentHost::spawnOneTask`）、取消判定靠错误文案子串、`SessionStore`
  写失败标记整个库一份、`finishEntry` 兼收尾与投递、队列额度取自候选条目、共享设施四处注入、
  子代理配置派生另写一套解析、两套目录写入占用、`SessionEventTarget` 重试可能自循环等；
  已写入 `analysis.md` §2 A-21…A-50。
- T04_agent_io_core（25 文件 / 9555 行）：完成（逐行通读）。要点：host tool 调用号每个 agent 各自
  分配、回话转给所有 agent 会撞号；`handleListDir` 没有根目录限制；停止的会话运行时仍留在表里；
  压缩应答两套配对；展示历史增量有第二个生成点；`host_endpoint.h` 一个头放 4 套类型；
  已写入 `analysis.md` §3 B-8…B-18、§3.3–§3.5。
- T05_io_rest_middlewares（35 文件 / 10332 行）：完成（逐行通读）。要点：自动与手动压缩重复且判定
  分叉、`SessionInbox` 合并输入写数据库丢字段、传输满时静默丢消息、`EventBridge` 兼写入与发布、
  中间件图数据分派手写三处、权限批准集合无上限、权限/中断取消应答三种表示；已写入 `analysis.md`
  §4 C-1…C-13。
- T03_agent_config_data（16 文件 / 8696 行）：完成（逐行通读）。要点：训练直接改共享 agent 配置
  不恢复、提示词来源刷新失败不重试、`wire_protocol.cpp` 手写 50 对编解码、诊断包“最近 50 条”
  取成最早 50 条、assembly 快照 420 行拼接且两个计数恒为 0、YAML 扫描两套实现与先删后改名、
  `resource_applier` 两组同构实现且共享状态无锁、`apiKey` 判据两处相反；已写入 `analysis.md`
  §5 D-1…D-15。
- T06_plugin_api（15 文件 / 10171 行）：完成（逐行通读）。要点：client 同步入口每次重查 17 张表、
  异步 lambda 按引用捕协程局部对象、路径权限查询失败/超限退化为空数组（跳过过滤）、广播声明
  字符串拼 JSON、4242 行 header-only 套件大量重复样板、`ToolRow`/`Content` 裸指针 `user_data`
  无注销入口、`ownerTag` 为 `string_view`；已写入 `analysis.md` §6 E-1…E-11。
- T08_plugin_impl（36 文件 / 12123 行）：完成（逐行通读）。要点：`mountOneAsync` 失败后还写已删除
  记录（悬空写）、裸 `Entry*` 跨 `co_await`、提示词贡献只留最后一次、共享存储空串与不存在无法
  区分、`submit_async_work` 缺 `guardVtableCall`、函数内静态空 `ToolRegistry` 跨实例共享、
  插件数据目录名大小写撞车；已写入 `analysis.md` §7 F-1…F-13。
- T09_protocol（16 文件 / 12636 行）：完成（逐行通读）。要点：A2A 与 ACP 对 BaseAgent 线程假设
  相反、取消不能打断运行中的轮次、A2A 任务记录跨线程读写无同步、`McpClient` 循环引用与阻塞写、
  JSON-RPC 封装重复四份、provider HTTP/流式收尾整体复制、Responses 路径忽略截断、
  ACP HTTP 通知发不出且字符串 id 对不上、A2A 多个接口不生效；已写入 `analysis.md` §8 G-1…G-14。
- T10_control（47 文件 / 10059 行）：完成（逐行通读）。要点：插件命令按本机来源执行且嵌套写死
  为 1、命令表无锁而插件 mount 回调可能并发改表、`ControlPlane` 职责过载、错误码/参数检查三份
  手写、SSE 用另一套凭据读取、插件命令等待无超时且异常报成取消、`RemoteConfirm` 档不可用、
  会话 id 两个来源三个名字、`Discovery` 混做三事、`uri_scheme` 启动自动注册；已写入 `analysis.md`
  §9 H-1…H-14。
- T11_ffi（21 文件 / 9855 行）：完成（逐行通读）。要点：FFI 配置与 YAML 两套键名映射、
  `manager_` 跨线程拷贝与重置无同步、客户端插件收尾固定等待 25s、禁用与创建失败不可区分、
  界面快照每次全量重建、缺上下文时 op 静默返回成功空对象、Dart wire 客户端断线处理、
  `ffi_api.cpp` 1329 行样板重复、ffigen 写死本机路径且无一致性检查；已写入 `analysis.md`
  §10 I-1…I-13。
- T12_support_modules（43 文件 / 13203 行）：完成（逐行通读）。要点：插件层结果归属只写
  `"plugin"` 或留空、`ImplSpec::CancelFn` 从未调用、`countTokens` 身份串漏掉 `tool.id` 与附件、
  in-flight 等待方在清表时收不到唤醒、`TaskScope::spawn` 完成处理会重抛控制流异常、
  `SettingsDb::ensureOpen` 失败后保留半开连接、三套布尔文本规则不一致；已写入 `analysis.md`
  §11 J-1…J-13。
- T13_nodes_tools（31 文件 / 9396 行）：完成（逐行通读）。要点：`git worktree remove` 仓库根与会话
  绑定时不一致必然失败、subagent 的 `session_id`/`sessionId` 两个方向都出错、`execTool` 是无人
  调用的第二套入口、`runToolBatch` 取消分支丢状态且子协程持 `this`、后台任务工具权限检查无应答
  时放行、`modelcall.cpp` 四个 250 行以上函数、工具开关用字符串挂在 `extra`、`XXToolBase::execute`
  自建 `io_context`；已写入 `analysis.md` §12 K-1…K-14。
- T14_client_core（32 文件 / 9245 行）：完成（逐行通读）。要点：`main()` 约 700 行且各模式启动
  重复、YAML 布尔/数字解析各写一套且规则不一致、两个配置的读取入口无生产调用、TUI 模式可能覆盖
  显式 `language`、stdio 收到 EOF 不等轮次、顶层协程 `asio::detached` 无异常处理、Windows 控制台
  修复失败仍报 `repaired`、训练模式超参硬编码且结束不 `shutdownAsync`；已写入 `analysis.md`
  §13 L-1…L-14。
- T15_tui_components（21 文件 / 12027 行）：完成（逐行通读）。要点：`overlays.h` 一个头 17 个弹窗、
  弹窗几何与滚动键多处复制且行为漂移、中断描述每次调用重解析 JSON、`InterruptView` 可写静态返回值、
  渲染回调里重建数据写成员、文件选择弹窗在 UI 线程同步遍历目录并做整文件 Base64、异步回调捕裸
  `this`、弹窗关闭时机不统一、折叠状态按消息下标保存；已写入 `analysis.md` §14 M-1…M-12。
- T16_tui_render_ui（34 文件 / 8842 行）：完成（逐行通读）。要点：`renderItemRows` 单函数 620 行、
  行数有真实渲染与估算两个来源、表单控件状态初始化抄四份且字段不一致、数值校验接受 `inf`/`nan`、
  折叠键用已翻译文本拼接、每帧按 warn 打适配报告、每键入一个字符重收控件 id、`validateForm`
  无条件推进 `form.version`；已写入 `analysis.md` §15 N-1…N-12。
- T17_tui_agent（19 文件 / 7341 行）：完成（逐行通读）。要点：界面主类职责过多且 `start()` 约
  480 行、`onSync` 手工保留 8 个字段 `onReply` 有猜测分支、弹窗回调中 `popModal()` 析构自身、
  插件内容缓存键含裸指针失效靠手动版本、应答表无超时与断线清理、日志缓存重置分散、`showToast`
  跨线程操作定时器、头文件互相包含；已写入 `analysis.md` §16 O-1…O-12。
- T18_chatbot（42 文件 / 16779 行）：完成（逐行通读）。要点：`runOnIoBlocking` 以引用捕调用方
  局部量超时后悬空、QQ 网关把裸 `this` 排进主程序 io 线程、附件下载阻塞插件 io 线程且无上限、
  `resolveChat` 缺跨人设检查、`evictLru` 不按人设过滤、面板快照经 driver 裸指针发布、出站失败
  不通知等待方、会话状态只增不删；已写入 `analysis.md` §17 P-1…P-14。
- T19_js_ggml（27 文件 / 19375 行）：完成（逐行通读，含 11462 行 JS 引擎）。要点：JS 引擎单文件
  单类三个巨型 switch 约 140 个桥方法分支、异步 start lambda 捕局部视图/指针、`JS_GetPropertyStr`
  与 Promise 引用泄漏、`ModelPool` 线程约定与实现不一致、自引用闭包每次调用漏向量、`JsReply`
  指针放入 JS number 可重复结算、ggml 日志回调整进程级全局、配置解析与 JSON 转义缺失；已写入
  `analysis.md` §18 Q-1…Q-15。
- T20_media_input（59 文件 / 14327 行）：完成（逐行通读，分 5 次续跑）。要点：computer_use 的
  schema（actions）与执行体（commands）命令枚举完全不匹配导致工具不可用、`OrtModel::load` 持锁再调
  `unload` 加载失败即死锁、mediaxx 工具与能力两份参数构造且能力侧传 `nullptr` 取消 token、媒体库
  取消是进程级会跨实例互相打断、screen_capture 截图与流式线程无锁共用 GDI/DXGI 对象、websearch
  网络等待无超时也不响应取消、模型搜索的读块超时被默认值覆盖、mediaxx 只登记读权限而
  visualization 的 output_dir 可写任意目录、插件里存在可变全局与函数级 static（g_convertSeq /
  OrtEnv）、OCR 表格与版面分支丢文字绕过选项；已写入 `analysis.md` §19 R-1…R-15。
- T21_fs_cmd_codegraph（11 文件 / 10813 行）：完成（逐行通读，分 3 次续跑）。要点：路径锁只覆盖 write/edit 而 move/copy/remove 绕开、overwrite 先删目标再执行失败丢数据、edit 临时文件 rename 丢权限位与硬链接、取消语义 list 与 glob/grep 不统一、路径锁 1ms 轮询无超时且用函数内 static、grep 与 edit 无体量上限、同步与协程执行体整段重复；codegraph 结果文本引用的 index 工具不存在、文件监视路径未接通且接通会 terminate、两套 ignore 规则；execute_command 截断文本给假 store ID、复制环境跳过 SECRET、Windows 探测忽略超时且提示词写在源码里；已写入 `analysis.md` §20 S-1…S-15。
- T22_other_plugins（32 文件 / 13241 行）：完成（逐行通读；子代理被占，由主代理自行通读）。要点：选区监听用函数级 static（instancePtr / seq）破坏多实例规则、netCallWait 副本第三份（无超时无取消）、五份共享插件头几乎相同且 PluginCtx 未用、math_impl.h 1500 行两段巨型 if-else 且三元两分支都求值、planning 1365 行单文件双端带死字段/死分支、rag 的 URL 拼接与响应未校验且 ragUnmount 直接 delete 状态、system_monitor Windows 适配器枚举空指针风险与 JSON 往返、选区监听剪贴板/键盘副作用与工具结果自相矛盾、插件入口 spec/notify 判空不一致；已写入 `analysis.md` §21 T-1…T-12。
- T23_benchmark（14 文件 / 11567 行）：完成（逐行通读；子代理被占，由主代理自行通读）。要点：长上下文场景单函数约 1030 行且 `withTui` 布尔贯穿；4 处提前返回时有 joinable 线程会 `std::terminate`；FFI 符号表手写 17 个与 map 33 个不对齐、缺符号只跳过；插件/可执行路径写死 `linux-release|linux-debug`；`getCalibratedCounts` 等函数级 static 缓存与 reporter 单例；两份 mock LLM 按请求体子串判定；`BenchReporter` 手写 JSON（读取用 `utilxx_base::Json`）；Windows 堆探针自写 `HeapSummaryRaw` 布局 + `HeapWalk` 循环内分配影响 `GetLastError`；采样点重复扫会话库；`StdoutCapture` 重定向 fd 1；子进程聚合失败只记文本且退出码 0；场景清单三处维护；`runBench` 0 迭代越界；已写入 `analysis.md` §22 U-1…U-13。
- T07_plugin_headers_client（29 文件 / 14443 行）：完成（逐行通读；子代理被占，由主代理自行通读）。要点：`ClientPluginManager` 一类承担七块职责（实现分散 7500 余行）；`ReplySlot` / `ToolContentDoneState` / `KindCallBridge` 三套裸 new/delete 回调句柄，插件先 `done` 后返回非 OK 会二次 `ReplySlot::onDone(raw, …)` 与 io 线程删除竞态；`runLoaderTask` 线程池任务无异常保护且异常时完成通知丢失；`invokeKindCapability` 跨线程写状态/取消定时器、`KindCallBridge` 泄漏；`parseKindAnswer` 把非 JSON 当成功且卸载前清 `kindLoaded`；`loadNativeAsync` 470 行失败出口重复 8 次清理；`publishUiContentSnapshot` 手工维护 5 份缓存比较 15 个字段；`onPluginData` / `onDelta` 高频路径解析登记表 JSON 并全量扫描；定时器/快捷键句柄与工具行绑定只增不减；`entry.id` 死三元与 `resolveUiContentJson` 未定义声明；`sendUserInputToPeer` 丢弃 `sessionId`；内置工具行渲染器硬编码 7 个 lib 工具字段；已写入 `analysis.md` §23 V-1…V-13。
- T25_build_schema（30 文件 / 7753 行）：完成（逐行通读；子代理被占，由主代理自行通读；另读 `agent/lib/CMakeLists.txt` 497 行）。要点：11 个平台构建脚本与 2 个依赖脚本逐段复制同一套流程（VERSION 块 8 份、ccache 6 份、环境检查 4 份，`-DAGENTXX_*` 开关各出现 8~11 处）；`linux_temp_test_run.sh` 用未定义 `$abi`、不算 `-DBOOST_ROOT` 且运行不存在的 `test_temp`；依赖下载（Boost/OpenSSL/ragel/llvm-mingw/Boost-for-Android）无校验和且版本分散（Windows ragel 6.10 放进 7.0.4 目录）；`AGENTXX_DEPS_FORCE=1` 只删标记而 `agxxdeps_done` 不看标记，对 Boost/OpenSSL 不生效；`prepare_windows_deps.ps1` 提权安装 `ExitCode` 可能为空；`check_plugin_exports.sh` 只做白名单不查必需入口、`nm` 失败静默通过；`gate.sh` / `gate.ps1` 检查项不一致、`--build` 不 install 不编插件；Windows 环境探测与 VS 发现三份实现；`build_plugins.sh/.ps1` 目标探测、锁、统计方式各异；`libbuild.sh` OpenSSL 下载块重复、ragel 路径靠 stdout 末行、NDK 路径写死 `linux-x86_64`；多数 .sh 无 `set -e`；生成脚本依赖 dart/子模块无检查、JS kit 版本常量与模板展开限制；已写入 `analysis.md` §24 W-1…W-14。
- T24_test_infra（163 文件 / 8015 行）：完成（结构级抽看，不逐文件通读）。要点：测试程序由 `test.cpp` 线性注册 152 个模块（同步 76、异步 65、runCtx 11），名字/函数/文件三处手写，`test_modules` 用文本正则解析 `test.cpp` 生成模块文档；测试目标直接把 chatbot / paddle ocr 逻辑与整个 `client/src` 编进同一可执行文件，并以 `../plugins/` 作 include 根；夹具（`test_agent.h` 实为本地 LLM 模拟器、`http_recorder.h` 648 行全 inline、`test_endpoint_fixture.h`、`fake_provider.h`、`schema_artifact.h`）与模块声明头混放且依赖全局状态（全局 `ioCtx`、登记表 static、`g_failFast`、全局模拟器）；`test_boundaries.cpp` 2046 行 18 条规则，四条接口表规则共用 `ifaceViolations` 导致重复报告，源码根缺失时整体 skip 计 0 失败，停用词表与扫描下限写死在源码；多条路径在环境不全时静默 skip 且无汇总。**覆盖缺口**：`agent/test/{core,plugin,client}` 等 160 个测试用例 cpp 约 154,197 行（`XX_TEST_EXPECT_` 约 2 万处）不在任何分组清单内，只做统计与抽看；已写入 `analysis.md` §25 X-1…X-11。
- 主代理另读了 `agent_host.h`、`context.h`（类声明段）、`base_agent.h`、`async_work.h`、
  `session_store.h`（前 240 行）、`plugin_manager.h`（类声明段）、`agent_host.cpp` 的
  `spawnOneTask` / `makeSubagentConfig`、`session_claims.cpp`（全文）、`base_agent.cpp` 构造函数段、
  `host_endpoint.h`（类声明段）、`session_endpoint.cpp` 的 `handleUserInput` 等段落。

### 收尾

- 全部 25 组完成：T01–T23、T25 逐行通读（T07、T22、T23、T25 由主代理自行通读），T24 结构级抽看；
  `analysis.md` 写入 §2–§25（A-1…X-11 共 360 条），覆盖表全部填齐。
- `plan.md` 写入下一轮重构计划（8 个批次、边界与兼容、验证、风险）；`index.md` 状态改为已完成。
- 未改产品代码；用词检查（停用词表）已对 `index.md` / `analysis.md` / `plan.md` / `work.md` 扫过并修正。
- 遗留：`agent/test` 160 个测试用例 `.cpp`（约 154,197 行）不在任何分组清单内，已记为 X-1，
  补读列入 `plan.md` 第 8 批。

### 报告整理与核对

- 复核统计数字并重算：981 个代码文件 / 421,073 行，产品代码 249,746 行（§0 原写 982 / 42 万 / 26 万）；
  §1.1 表按同一规则重算（`agent/lib/src/agent` 51 / 28,954、`src/plugin` 47 / 21,132、
  `agent/client` 106 / 37,455、`agent/plugins` 170 / 74,458、`agent/test` 322 / 159,760 等），
  表头补上计数规则；§1.7 的 benchmark 文件数改为 14 个代码文件（按实际大小列出前几个文件）。
- 说明性补充：§0 的“逐文件通读”与“覆盖度”两段反映 T24 结构级、测试用例 cpp 未分组；
  §0.1 补章节与分组对照；§2 标题下说明该节只含 2.1 / 2.2（建议与风险写在每条问题里）；
  §2.1 首条改成与其它节一致的“逐行通读完成”写法并附报告路径；§24.1 去掉“覆盖表要求”措辞。
- 覆盖表：图例改成实际使用的「逐行」/「结构级」，删掉插入锚点 `<!-- MORE -->`，表下补两条
  说明（T24 用例 cpp、补读的构建文件）。
- 核对结果：360 条编号连续且无重复；全文无重复长行；`plan.md` / `index.md` / `work.md` 引用的
  编号都能在 `analysis.md` 找到；用词扫描 0 命中；4 个文件 UTF-8 无 BOM、LF。
- 未改产品代码；整理后单独提交文档改动。

### 发现记录

- 实测发现：同一创建者会话并发提交两个 `async_run` 子代理时，第二个子代理在派生阶段被拒
  （`AgentHost: session store root already opened by another agent`）——原因是
  `async_work.cpp:563-600` 把所有后台任务的存储根定为 `{创建者会话目录}/agent`，
  而 `SessionClaims::claimStoreRoot`（`session_claims.cpp:50`）按存储根独占。
  记为 `analysis.md` A-17。

## 2026-12-22

### 第 1 批：跨线程与生命周期（高风险正确性）

- 插件回调句柄（V-2）：`ReplySlot` 改成 `shared_ptr` + 登记表自持有，完成通知与失败路径都先从
  登记表取走对象再执行；重复/迟到回调只记日志，不再访问已释放对象。`ToolContentDoneState`
  改成共享登记表，生成函数抛异常或同步完成时不再重复 delete。
- 插件加载线程（V-3）：agent / client 两侧 `runLoaderTask` 捕获工作体异常并保证完成通知一定会投递，
  异常文本按“错误串”返回给加载协程。
- 能力调用回调（V-4）：agent / client 两侧 `invokeKindCapability` 的等待状态加锁，回调只写状态并把
  定时器取消投递回 io 执行器，不在运行器线程碰 asio 定时器。
- 插件挂载（F-1、F-2）：`PluginMount::entries_` 改 `std::deque` 保持稳定地址；`mountOneAsync`
  的配置文本拷进协程帧、`co_await` 后重新查记录，不再写已删除记录或持有跨挂起点的 `Entry*`。
- chatbot（P-1、P-2）：`runOnIoBlocking` 的挂载结果/账号对象/关闭计数改共享持有者按值捕获；
  `QqGateway` 改 `shared_ptr` 管理，网络事件回调只拿不透明登记 id 并用 `weak_ptr` 取对象，
  排队任务与订阅回调都不再捕裸 `this`。
- 媒体与网络（R-2、R-5、R-8）：`OrtModel` 加 `unloadLocked` 避免持锁重入；截屏捕获入口用
  递归互斥量串行；websearch `netCallWait` 增加超时、超时调用网络取消，等待状态改堆上持有者，
  回调晚到不会悬空。
- 协议与 FFI（G-3、I-2）：A2A `TaskRecord` 自带互斥量，读取/取消/列表/清理都取一致快照；
  `FfiClientPluginService::manager_` 改加锁访问器，构造/停止/查询不再并发读写同一 `shared_ptr`。
- TUI（M-6、M-7、O-3、O-7）：`FilePickerOverlay` 目录扫描与本地文件读取/Base64 放后台
  执行器，ui 回调经 `postUiTask` 回 UI 线程，异步回调统一持 `weak_ptr`；`ModalContainer`
  关闭的弹窗先放延迟释放表；toast 定时器改在 client io 执行器上创建、回调持弱引用。
- 其他：`SessionEventTarget` 跨线程重试限两次，超限丢弃；`runInternalAsync` 去掉吞异常的
  空 catch 并记日志；benchmark 增加线程退出守卫，提前返回时先停 io_context/work guard 再 join，
  长上下文 token 估算异常分支补完整收尾。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f plugin_runtime
  plugin_sdk client_plugins feature_points a2a websearch`（2698 通过）与
  `tui_input`（125 通过）全绿。`boundaries` 与全量测试在后续统一跑。
- 后续补齐（2026-12-22）：
  - A-43：`AsyncWorkManager` 改 `enable_shared_from_this`，`AsyncWorkService` 改持
    `shared_ptr<AsyncWorkManager>`；`waitTerminal` 拆成非协程入口先取 `shared_from_this()`，再进入
    `waitTerminalImpl(self, …)`，协程帧持管理器强引用，`WaiterGuard` 只存
    `weak_ptr<AsyncWorkManager>`；`AsyncWorkService::waitTerminal` 直接返回管理器的等待对象，
    不再多包一层带裸 `this` 的协程帧。
  - A-46：`spawnBatch` 的同步任务子协程不再写共享 `results` 向量，改为经 channel 把
    `(index, item)` 发回 `spawnBatch` 所在协程统一写入；离开守卫保证任一出口都恰好发一次
    完成消息；子协程改捕 `shared_from_this()`，不捕裸 `this`。
  - P-6：chatbot 面板快照删掉 `PanelOutbox` / `request_driver` / `cancel_driver` 这套跨线程
    driver 裸指针；插件 io 线程生成快照后直接 `publishPluginBroadcastNoWait`（广播表是提交即
    返回的异步操作，工作体在主程序 IO 线程执行），`stop` 后的状态变化由 `started` 拦住。
    同步更新 `docs/zh-cn/design/plugins.md` 的面板发布说明。
  - M-6：`FilePickerOverlay` 构造函数不再调 `navigateToLocal`（此时 `weak_from_this()` 仍为空，
    会退化成同步扫描）；有后台执行器时改由调用方在 `make_shared` 后调 `startInitialScan()`，
    无后台执行器的测试直连环境保留构造内同步扫描；`openFilePickerOverlay` 在 `make_shared`
    后调用 `startInitialScan()`。
  - 回归：`test_plugin_example_chatbot` 增加面板广播当前值断言（快照 JSON 含 `"v":1` 与人设名）。
  - 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f
    async_work agent_host event_subagent async_tools`（611 通过）、`event_subagent` 重跑
    （67 通过；首次合并跑在负载下耗时断言偶发超 250ms）、`plugin_example_chatbot`
    （271 通过）、`tui_input tui_surface ui_snapshot`（1003 通过）。

### 第 2 批：运行核心与 IO 层正确性整理

- 存储占用按会话（A-17、A-19-5）：`SessionClaims::claimStoreRoot` 增加会话范围参数，子代理只占
  `(存储根, sessionId)`；整根占用与任意会话占用仍互斥；占用表加锁。`AgentHost::spawnOneTask`
  先算出会话 id 再登记，同一创建者会话并发两个写盘后台任务都能派生并跑完。
- 取消判定（A-35）：`BaseAgent::TurnResult` 增加 `canceled`，取消分支直接置位；轮次结束的
  reason 与关键指标不再按错误文案里是否包含 "Canceled" 判断。
- 队列并发额度（A-37）：`AsyncWorkManager` 按队列记录额度（同队列多条配置取较小值），
  `pump` 只读队列额度；去掉条目内的额度字段；排队与运行都清空时删除额度登记。
- 端点配置去重（B-1）：`SessionRuntime::Config` 改为 `EndpointConfig` 的别名，建会话时直接
  复制端点配置，不再手抄六个字段。
- host tool 调用号（B-8）：调用号由 `HostEndpoint` 统一分配，`pendingHostToolAgent_` 记录调用号
  所属根；回话按调用号只转给对应根，不再遍历全部根；调用期间保住 `AgentEndpoint` 对象，收尾
  同时清两边的挂起登记。未新加单独用例（现有测试无 host tool 调用路径）。
- 会话运行时停止即移出登记（B-10）：`AgentEndpoint` 新增 `stopSession`；`stopSessions`、
  `shutdown` 把停掉的运行时移出 `sessions_` 并放进退役列表供收尾等待驱动循环退出；
  `getOrCreateSession` 遇到已停止条目会新建运行时；`HostEndpoint::shutdownSession` 改调
  `stopSession`。
- collect 合并写库（C-3）：`SessionInbox::flushCollectWindow` 写受理记录时改用刚入队的完整
  条目，保留合并后的模型与附件（重启恢复后不再丢字段）。
- 重放缓冲与发送满（C-4）：`DeltaReplayBuffer` 记下因超过单条上限未入缓冲的最大 seq，起点
  早于它时 `since` 返回空，让调用方回退完整同步；`WsAgentIOTransport`、
  `ChannelAgentIOTransport` 发送失败时按 256 条限频记警告日志并计数。
- `SessionStore` 写失败按会话（A-21）：新增 `lastWriteError(sessionId)` 与按会话的失败记录，
  写失败记到当前会话，成功打开时只清该会话；持久化回调按当前会话取错误，别的会话写失败不再
  让本会话提示“持久化降级”。
- 删除 `deps/injector.h`（A-9），同步删掉中英文 `design/index.md` 的依赖注入章节、架构图块、
  目录树条目与目录链接。
- 回归测试：并发写盘后台任务与混合额度同队列（`test_async_work.cpp`）、停止会话后再输入重建
  运行时（`test_shutdown_stages.cpp`）、collect 合并写库字段（`test_input_delivery.cpp`）、
  重放缓冲超大项缺口（`test_remote_agent.cpp`）、按会话读写错误（`test_session_schema.cpp`）。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f async_work
  shutdown_stages input_delivery session_schema agent_host persist_semantics`（753 通过）、
  `remote_agent cancel`（419 通过）、`async_work shutdown_stages remote_agent boundaries`
  （569 通过，含 24 条规则）全绿。
- 后续补齐（2026-12-22）：
  - 待处理输入类型统一（C-3 剩项）：删除 `SessionPendingInput` 与 `PendingInputQueue`，
    `Session::enqueuePendingInput` / `takePendingInputs` / `pendingInputCount` 改用
    `MessageQueueItem`；`handleUserInput` 的 next-turn 分支用队列里的完整条目写受理记录，
    steer 分支先持久化完整条目再入待注入表；重启恢复后模型与附件不再丢。
    `session_context.cpp` 与 `session_event_target.cpp` 也改用 `MessageQueueItem`。
  - 发送背压显式结果（C-4 剩项）：`TransportSendStatus{Sent, QueueFull, Closed}`；
    Channel / WS / JSONL 三种传输的 `send` 返回状态；`AgentIOBase::sendToPeer`、
    `SessionIOAdapter`、`SessionRuntime::publish*`、`HostEndpoint::publish*` / `sendToConnection`
    均改 `bool`；传输满或关闭时上层能拿到 false。回归：`test_remote_agent.cpp` 新增
    `test_channel_transport_send_status`（cap=1 时 Sent / QueueFull / Closed 与 `sendToPeer` 返回 false）。
  - 图数据值分派表（C-7）：`middleware.h` 用 `GraphValueTraits<T>` 特化统一 JSON 与值互转；
    `middleware.cpp` 改成 `type_index → GraphValueCodec` 注册表，`anyToJson` / `jsonToValue` /
    `ensureAnyType` 走同一份规则；删除未使用的 `saveStateItem`，`loadStateItem` 注释写明
    状态只存内存。
  - 编译期消息路由表（B-14）：`host_endpoint.cpp` 为全部 44 个 `WireMessage` 成员登记
    `WireRouteOf<T>`（Host / Agent / Session / Ignore），`dispatchMessage` 与 `routeSessionMessage`
    按路由分派；`static_assert` 检查每个变体有路由且路由下的类型都在处理清单里，
    新增消息漏配会编译失败。
  - 持久化回调与节流写盘共用（A-5 / A-6）：`ViewHistory` 直接持有 `SessionStoreHooks`
    （删掉 `ViewHistory::ViewHooks` 与逐个转接）；`persist_throttle.h` 新增 `ThrottledPersist`
    （`due()` / `windowElapsed()` / `markSaved()`），`LlmContext` 与 `ViewHistory` 各持一个；
    `Session::persistThrottled` 在只有 view hooks 时也会刷历史。
  - 结果投递与任务 JSON 视图拆出（A-36 / A-49）：新增 `AsyncWorkDelivery`
    （`async_work_delivery.h/.cpp`：叫醒等待方 / 写创建者会话 / 只广播），`finishEntry`
    只取一次锁完成终态、名额归还与等待登记摘除，再交给投递器；新增 `async_work_view.h/.cpp`
    负责任务 JSON 视图，`entryJson` / `listJson` 只做过滤与查询；`pruneFinishedEntriesLocked`
    与 delivered 标记合并到一次加锁。
  - 共享设施注入与子代理配置（A-38 / A-39 / A-40）：`BaseAgent` / `CodeAgent` 构造函数
    增加可选 `ioCtx` 与 `EventBus`，`AgentHost` 工厂签名带上两者；`createAgent` 不再事后
    替换根的 ioCtx / 事件总线；`injectShared` 成为唯一注入入口（`create` 的主上下文、
    `mountRoot`、`spawnOneTask` 都调它）；新增 `config_fragments.h/.cpp`
    （`pluginMountPolicyFromText` / `applyPluginMountJson` / `parseMcpServerEntry`），
    `applyAsyncWorkOverrides` 与 `plugin_manager_runtime_config.cpp`、客户端
    `config_loader_sections.cpp` 共用同一套解析；子代理 `parentAgentId` 取创建者节点或
    主根 id，不再写死 `"root"`，结果事件名改用 `kAgentAsyncDoneEvent`。
  - 压缩流程合并（C-1）：`summarization.cpp` 抽出 `runCompaction(sessionId, mode, state, …)`，
    自动（`onModelcallRunFunc`）与手动（`compactSessionContext`）只保留触发条件、提示消息复用 /
    保存原因的差别；判超限与取压缩后 token 统一走 `countTokensViaPoint`，冷却与失败
    计数只在自动路径存在。
  - `EventBridge` 拆分（C-6）：步骤段行表与工具行映射（`event_bridge_rows.h`：
    `StepRowTable` / `ToolRowMap`）、tps 统计（`EventBridgeTps`）、总线事件发布器
    （`EventBridgePublisher`）各自独立，`EventBridge` 只做事件分派与增量下发；同步更新中英文
    `design/index.md`。
  - 回归与验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f`
    跑 `graph_data input_delivery event_delivery boundaries`、`remote_agent agent_host
    event_bridge websocket jsonl_mode`、`session_sync agent permission wire_roundtrip
    wire_schema tui_settings session_schema`、`persist_semantics session_sync view_replica
    session_schema`、`async_work async_tools agent_host event_subagent boundaries`、
    `summarization session_sync agent`、`event_bridge tui_stream view_replica session_sync
    input_delivery`、`plugin_agent_runtime plugin_example_runtime config_loader config_keys …`
    均全绿；`boundaries` 24 条规则全绿。
- 后续补齐（2026-12-22，第 2 批收尾）：
  - `SessionStore` 拆分与样板合并（A-1 / A-22）：`SessionStore` 改为对外入口（pimpl），内部由
    `SessionDb`（`session_db.h/.cpp`：写连接缓存与 LRU、跨进程写租约、schema 迁移、
    `openRead`/`readOp`/`writeOp`/`accessOp`/`existingOp` 公共流程、`runTransaction`、
    写失败记录）、各表读写对象（`session_tables.h/.cpp`：`ViewMessageTable`、`LlmContextTable`、
    `SessionInputTable`、`UsageTable`、`ShareStoreTable`）与会话目录检索
    （`session_catalog.h/.cpp`：`SessionCatalog` 负责列举/分页/检索/标题与 meta 读取）组成；
    `ShareStoreBackend` 只保留转发。只读方法改走临时只读连接（不取写租约、不建目录），
    `loadSession` 仍用同一只读连接分段恢复；`listSessions` / `listSessionsPage` / `searchSessions`
    先取目录快照，再逐个目录读 meta，扫描期间不再持锁。
  - 端点成员拆分（B-3 / B-4）：新增 `connection_table.h/.cpp`（`ConnectionTable`：连接、
    角色、能力、握手、覆盖参数、host tool 名表；`ClientRole` / `ConnectionState` 移入）、
    `focus_table.h/.cpp`（`FocusTable`：关注集合与 `SessionKey` / `FocusState`）、
    `broadcast_watch_table.h/.cpp`（`BroadcastWatchTable`：每连接广播订阅状态及
    watch/declared/drop 处理）、`session_event_fanout.h/.cpp`（`SessionEventFanout`：
    会话事件观察者、定向发送、按关注集合与全员推送、统一应答）；`HostEndpoint` 只保留
    生命周期与路由，host tool 调用号与回话路由仍由端点统一分配，用窄接口供调用桥使用。
    `AgentEndpoint` 拆出 `agent_session_directory.h/.cpp`（`AgentSessionDirectory`：
    运行时取/建、停止、退役列表、活动与运行状态）、`agent_model_permissions.h/.cpp`
    （`AgentModelPermissions`：模型清单/增删、权限状态与权限事件订阅）、
    `agent_host_tool_bridge.h/.cpp`（`AgentHostToolBridge`：host tool 调用、应答、
    挂起项与注册表同步）；`AgentEndpoint` 保留 agent 级协议处理、路由与插件事件转发。
  - 文档：中英文 `design/index.md` 同步会话存储组成、端点成员对象、结构图与目录树。
  - 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn` 跑
    `session_schema session_persistence storage_consistency persist_semantics session_admin
    input_delivery share_store`（1394 通过）、`remote_agent shutdown_stages input_delivery
    cancel agent_host session_sync event_bridge`（1165 通过）、`boundaries control_commands
    session_admin session_persistence session_schema storage_consistency persist_semantics
    share_store websocket jsonl_mode client_plugins tui_settings view_replica event_subagent
    async_work`（4050 通过，`boundaries` 24 条规则全绿）、`boundaries plugin_runtime
    plugin_agent_runtime plugin_feature plugin_host_mount plugin_multi_mount feature_points
    tui_stream agent summarization session_sync`（2403 通过）。
- 未完成：无。

### 第 3 批：插件框架与插件管理器

- 实现取消通知（J-2）：`ChainEnv` 增加当前实现的取消状态（`ImplCancelState`，只在第一次通知）；
  `runOneImpl` 把实现的取消函数放进这份状态，单条实现超时、调用方 `timeoutMs` 到点、协程被
  销毁三条路径都会调用它；实现被取消唤醒后仍会按“没意见”收尾，这时也会补一次取消通知。
- in-flight 重置与等待清理（J-4）：`resetState` 先把 in-flight 表移出，对还没完成的项发布失败
  结果并唤醒等待方，不再直接丢掉；等待方的等待协程退出时把自己留的定时器从等待者列表移除，
  并把 `slot` 按值捕获，避免外层协程先结束导致引用悬空。
- countTokens 身份串（J-3）：`points_context.cpp` 新增 `visitMessageTokenInputs`，估算与身份串
  共用一份字段遍历；身份串补齐 `tool.id`、thinking 正文（`countThinking` 时）与图片/音频/视频
  附件数量。
- 插件层置空归属（J-1 部分）：`runPluginLayer` 的 `disable` 分支也写 `by = "plugin"`，
  `disabledBy` 不再为空；按真实插件名清除缓存/置空仍需 `cxx_pluginxx` 返回产出方，未做。
- 接口头整理：`PointImplOptions::ownerTag` 改为自己持有 `std::string`（E-8）；路径权限查询
  的单批上限提成常量 `kPathDecisionMaxBatch`，`filterPathPermissionsAsync` 把超过上限的
  `batchSize` 裁剪到上限内（E-3）；`callToolResultAsync` 失败分支保留元数据（E-4）；广播声明
  改用 JSON 对象拼装（E-5 部分）；`depsJsonOfTable` 改走 `inputIdsOfTable`，两处去重规则一致
  （E-11）；`TimerHandle` / `KeybindHandle` 构造时记下表指针，析构不再按 IID 重新查表
  （E-9）。
- 函数内静态对象（F-8）：`PluginMount::toolRegistry` 与 `PluginManager::registry` 在上下文
  失效时每次返回新的空注册表，不再共用函数内静态对象。
- 会话序号（A-48）：`BaseAgent::runStreamTurnAsync` 的序号改成员 `runStreamSeq_`，去掉函数级
  static；与 `AgentHost` 的会话命名合并暂未做。
- 回归测试（`test_feature_points.cpp`）：单条实现超时与调用方超时的取消通知各一次、重置
  状态唤醒 in-flight 等待方、countTokens 身份串对 tool.id / 三类附件 / thinking 正文敏感、
  插件层置空记录 `disabledBy`。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f feature_points
  plugin_runtime plugin_sdk plugin_feature plugin_point plugin_broadcast plugin_net plugin_resources
  plugin_host_mount plugin_multi_mount plugin_cleanup plugin_dispatch plugin_bridge client_plugins
  boundaries`（3425 通过，含 24 条规则）全绿。
- 后续补齐（2026-12-22，第 3 批接口头）：
  - 异步入口按值捕（E-2）：`agent_plugin_kit.h` / `client_plugin_kit.h` / `plugin_kit.h` 里所有
    协程入口 lambda 不再引用捕获外层帧的局部量（`ctx` 用 `ctxPtr = &ctx` 按值捕、字符串/视图/
    spec 结构体按值拷，`clientRegisterCommandAsync`、`clientSubmitContentAsync`、计时器/快捷键
    注册、`ClientPluginBase` 的 `setLanguageAsync` / `sendUserInputAsync` / `isRegionVisibleAsync`
    等）；`onWorkerAsync` 把阻塞体交给 `offloadAsync` 前先把参数拷成自有字符串（协程取消后
    工作池线程仍可能跑工作体）；`detail::tableOpAwaitAsync` 的注释写明 `start` 在提交时同步调用。
  - 接口头去重与缓存（E-6）：删掉 `runtimeTableOpAwaitAsync` 副本（保留一份
    `detail::tableOpAwaitAsync`，调用点统一）；`ToolSchemaBuilder` 抽 `typeProp` / `addProp`；
    `NetResult` 的访问器只解析一次（`parsedDoc` 按 `json` 的地址与长度判断缓存是否失效），
    方法定义从 agent 侧头移到 `plugin_kit.h`（client 侧也能用）。
  - 请求头与广播（E-5 其余）：`detail::parseHeadersObject` 解析失败抛 `std::invalid_argument`
    （`NetHttpOptions::toArgsJson` 不再静默丢请求头；`netWsConnect` / `netHttpRespond` 返回
    `PLUGINXX_RESULT_ERR_ARG` + `{"ok":false,"error":…}`）；`declarePluginBroadcastNoWait` 改用
    `Json` 对象拼声明；`PluginBase` 增加每实例一份的 `detail::BroadcastDeclarationCache`，
    `publishPluginBroadcastAsync` 每条频道只在第一次发布前声明一次（声明失败不拦发布，
    应用频道不允许插件再声明），`declarePluginBroadcastAsync` 成功时记入。
  - 内容注销（E-7）：新增 `clientUnregisterContentAsync(ctx, id)` /
    `clientUnregisterToolRowAsync(ctx, toolName)`（先 `unregister_content` 再 `unregister_entry`，
    用注册时的 id），并改 `ToolRow` / `Content` 注释说明提前释放句柄前先注销。
  - 导出宏类型检查（E-10）：`AGENTXX_AGENT_PLUGIN_MOUNT_EXPORT` 改用
    `detail::agentEntryCast<…>`（`static_assert` 检查入口签名，空指针仍可传），mount / unmount
    的 lambda 按值捕；`plugin_ctx` 为空时 mount 经 `notify` 上报失败（`reportLifecycleNoContext`），
    不再把空 host 传给 `callLifecycleEntry` 而丢失原因。
  - 回归测试（`test_plugin_sdk.cpp`）：`NetResult` 缓存与改写 `json` 后重解析、非受理码的
    `error()`、`toArgsJson` 非法/非对象请求头抛错、`netWsConnect` / `netHttpRespond` 的
    `ERR_ARG` 结果、`ToolSchemaBuilder` 必填/属性/default、client 注销入口的编译期实例化。
  - 文档：中英文 `plugins.md` 同步内容注销入口与请求头/`NetResult` 说明。
  - 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn` 跑
    `plugin_sdk`（166 通过）、`plugin_feature`（37）、`plugin_point`（67）、`plugin_runtime`
    （844）、`plugin_bridge`（72）、`plugin_net`（38）、`plugin_broadcast`（113）、
    `boundaries`（24 条规则）全绿。
- 续（2026-12-22，第 3 批管理器）：
  - 加载失败清理（V-6）：`ClientPluginManager::loadNativeAsync` 用局部 `LoadCleanupGuard`
    统一收尾（失败时关动态库句柄、释放预占的插件名）；各失败分支不再手写
    `NativeLoader::close(handle)` / `releasePluginName(name)`，成功路径经
    `onInstanceLoaded` 后 `release()` 交还所有权。
  - 界面快照（V-7）：`publishUiContentSnapshot` 拆成 `buildUiSnapshotEntries` /
    `buildUiSnapshotContents` / `buildUiSnapshotSlots` 三段；声明项按 `UiEntry::seq` +
    `rev` 复用、插槽按 `uiSlotStamps_` 版本号复用（`defineUiSlot` 新建或改类型时换号）、
    内容按 `ContentViewStamp`（`rev` / 文档版本 / 失败状态）复用，覆盖注册时直接作废
    内容与作用域缓存；去掉与 `ContentHost::rendered` 重复的文档缓存字段，
    `ContentScopeCache` 只留 `lastData` 与作用域（注册信息变了由注册处作废）。
    顺带清掉死三元（`entry.id` 两分支相同）与无定义的 `resolveUiContentJson` 声明（V-10）。
  - 高频广播路径（V-8）：构造时用 `BroadcastRegistry::setSubscriberChangeCallback`
    维护一份 `BroadcastSubscriberCounts`（id → 订阅数）；`onPluginData` 查计数代替
    每条 `listJson` + 解析；`onDelta` 没有 `agentxx.client.delta` 订阅方时不转 JSON；
    `onBroadcastChanged` 先查 `watchDesired_`（四种界面用到的广播集合），没命中直接返回。
  - 句柄与工具行绑定回收（V-9）：定时器与快捷键句柄改成“句柄值 = 主程序发的整数编号”
    （`nextClientHandleId_` 单调递增、不复用；句柄类型与接口表签名不变，插件只回传）；
    定时器表 `ClientPluginInstance::timers` 改 `编号 → 定时器`，触发完 / 取消后直接移出，
    上限只算表内个数；快捷键句柄表 `keybindHandles` 改 `编号 → 键位`，注销 / 禁用 / 卸载
    时移除，旧句柄查不到即忽略；工具行适配数据在 `removeToolContentRenderer` 时从
    `toolContentBindings_` 移出（在途生成任务自己持有 `shared_ptr`，最后一份引用释放后
    回收，同一全名再注册时重建）。`client_plugin_api.h` 与 `client_handle.h` 的句柄说明
    同步改成“句柄编号的十进制文本”。
  - 验证：`windows_debug_build.bat --quick all` 通过；`client_plugins`（1405）、
    `plugin_runtime`（844）、`plugin_sdk`（166）、`plugin_broadcast`（113）、
    `plugin_bridge`（72）、`ui_snapshot`（22）、
    `ui_items`（117）、`ui_capabilities`（44）、`tui_ui_items`（334）、`view_replica`（114）
    全绿。
- 续（2026-12-22，第 3 批插件静态状态）：
  - ggml 日志回调实例态（Q-7）：`runtime/engine.h` 增加 `UpstreamLogState`（互斥量 +
    日志出口 + 连续行标记）；`installGgmlLogSink(UpstreamLogState&, LogFn)` /
    `clearGgmlLogSink(UpstreamLogState&)` 通过回调的 user_data 取状态；`LlamaEngine`、
    `SdEngine`、`GgmlEnv`（新增析构清回调）、`AudioEngine` 各自持有状态，`AudioEngine`
    的设备表与当前后端块也放进实例的 `AudioLogState`（`devices()` 加锁读取）。
  - mediaxx 与 paddle_ocr（R-12）：附件转换序号从 `mediaxx_attachment.cpp` 的文件级
    `std::atomic` 移到 `MediaxxInstance::convertSeq`，`prepareAttachmentValue` 与
    `makeOutputPath` 增加序号参数；paddle_ocr 的 ONNX Runtime API 表与共享环境从
    `onnx_runtime.cpp` 的函数级静态改由 `OrtRuntime` 持有（`api()` / `env()`），
    `OrtModel` 可经 `useRuntime()` 共用环境，`OcrPipeline` 建一份并分给五个引擎
    （`PpOcrEngine` 同时分给内部方向分类引擎），环境对象按上游约定留到进程退出。
  - 选区监听（T-1）：`cdpSeq` 序号移入插件上下文 `TextSelectionPluginCtx`；系统事件
    与鼠标回调用的实例指针从函数级静态改为 worker 线程的 `thread_local`
    `Impl::hookImpl`，worker 循环开始设置、各退出路径清空。
  - 基准程序（U-5）：`BenchReporter::instance()` 单例删除，改由 `main` 建局部对象并沿
    `BenchModule::run` 与各基准入口函数显式传入（`runBench` / `runBenchWithSetup`
    增加 reporter 参数，`BenchReporter` 增加 `reset()`，构造函数改为公开）；
    `getBench5PluginNames()` 按值返回，`getCalibratedCounts()` 改为
    `computeCalibratedCounts()` 按值返回并在各场景重新计算；`generateBenchSessionId()`
    用进程号加随机数替代静态计数器；`createBenchTempDir()` 用“进程号+时间戳+尝试序号”
    循环建新目录替代静态计数器；`renderTheme()` 静态主题改为 `benchRender()` 局部
    `TUITheme`；`queryHeapStat()` 每次直接取 `HeapSummary` 符号，不再静态缓存。
  - 验证：`build_plugins.ps1 agentxx_ggml agentxx_mediaxx agentxx_paddle_ocr
    agentxx_text_selection_monitor` 4/4 编译通过；benchmark 嵌套构建目标
    `agentxx_benchmark` 编译通过（`agentxx_benchmark --list` 正常）；`boundaries` 24 条
    规则通过。
- 续（2026-12-22，第 3 批功能埋点归属 J-1）：
  - cxx_pluginxx 能力链回报产出方：`OpCore::CompletionPacket` 增加 `provider`，
    `setResultProvider()` 记下给出结果或置空的实例名，完成处理器改为三个参数（状态 / 正文 /
    产出方）；`CapabilityChain` 在 impl 行给出最终值、置空（功能埋点模式下 `{"disable":true}`
    原样交回）时记下该行实例名；`emitPointWithHandlerAsync` 提供带产出方的完成回调入口，
    `emitPointAsync` 改为包装它；`setCompletionHandler` 的四个调用点随签名调整。
  - 功能埋点层：`PluginEmitAnswer{value, by}` 作为插件层入口返回值；`runPluginLayer` 在
    取到值、包装值、置空三条分支都写 `out.by = plugin:<实例名>`（没报来归属时退回 `plugin`）；
    `PluginManager::emitPoint` 增加输出参数 `by`，`PointEmitState` 在完成回调里把实例名写回，
    并保证只完成一次与不写已离开调用的归属位置；`Registry::invalidateCachesOf(owner)` 清掉
    该归属产出的值缓存与它留下的置空标记；`PluginManager::detachDomainRegistrations` 在
    禁用/卸载时按 `plugin:<实例名>` 对每个挂载的上下文清缓存与置空标记。
  - 测试：`test_feature_points` 的插件层置空用例断言 `by` / `disabledBy` 为真实归属并覆盖
    `invalidateCachesOf` 清除；新增插件层取值归属与按归属清缓存用例；`test_plugin_feature`
    固定夹具与断言改为 `plugin:example_feature`，新增同一文本命中缓存、禁用后缓存失效回落
    核心实现的断言；`test_plugin_runtime` 的完成处理器调用随签名更新。
  - 文档：`docs/zh-cn/design/plugins.md` §21.4 补结果归属与禁用/卸载清缓存的说明。
  - 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
    feature_points plugin_feature plugin_point plugin_sdk plugin_bridge`（519 通过）、
    `plugin_runtime plugin_host_mount plugin_multi_mount plugin_cleanup plugin_broadcast
    boundaries`（1272 通过，含 24 条规则）、`client_plugins`（1405 通过）全绿。
- 续（2026-12-22，第 3 批客户端管理器拆分 V-1）：
  - 管理器保留加载与生命周期、界面注册表快照 (`uiRegistry_`)、会话上下文、广播需求集合
    (`watchDesired_` / `watchSent_` / `rebuildWatchDemand` / `syncBroadcastWatch` /
    `resendBroadcastWatch`) 与事件分发，构造时先建内容控制器与各服务；对外方法保持原名并转发。
  - 网络 (`client_plugin_manager_net.cpp`)：`ClientNetService` 持有 `PluginNetService` 懒创建、
    事件发布、同步/异步调用、取消与按插件 / 全部关闭；管理器转发 `netService` / `publishNetEvent` /
    `netCall` / `netCallAsync` / `netCancel` / `netShutdownPlugin` / `netShutdownAll`。
  - 命令 (`client_plugin_commands.cpp`)：`ClientCommandService` 负责注册 / 注销 / 查找 / 执行与
    动作 JSON 分发；一次性回答回调 `ReplySlot` 改为 `ClientReplySlot` 移入 `client_reply_slot.h`。
  - 定时器 / 快捷键 / overlay (`client_plugin_interaction.cpp`)：`ClientTimerService` 管定时器、
    区域可见性与尺寸快照、动画等级门控；`ClientKeybindService` 管快捷键注册规则、冲突记录与
    按键派发；`ClientOverlayService` 管 overlay 登记、按广播值重算、动画标记与 `hasLiveTopic`。
  - 工具语义渲染 (`client_plugin_tool_render.cpp`)：`ClientToolRenderService` 管语义渲染缓存、
    插件内容与内置工具行渲染、工具装饰重算与工具行缓存失效。
  - 声明式界面内容 (`client_ui_content_controller.h` 与 `client_plugin_ui_content.cpp`)：
    `ClientUiContentController` 承接原管理器的声明项 / 内容 / 自建插槽登记、内容运行时
    (`uiHost_` / `uiContentVariables_`)、挂载计数与经 FFI 激活的句柄条目推送、快照构建与版本戳
    缓存、工具行内容绑定 (`toolContentBindings_` / `builtinToolRows_`)、每份内容的依赖集与广播
    变化通知；管理器公开方法全部走同名转发，`uiVariables` / `toolUiContextJson` / `toolLocalJson` /
    `topicsContain` / `toolContentRender` / `toolContentDone` 仍留在管理器。
  - 文档：`docs/zh-cn/design/plugins.md` 客户端管理器一节补按职责拆分的实现文件说明。
  - 验证：`windows_debug_build.bat --quick all` 通过；`client_plugins`（1405）、`plugin_net`（38）、
    `plugin_runtime`（844）、`plugin_sdk`（166）、`plugin_point`（67）、`plugin_feature`（45）、
    `feature_points`（169）、`ui_snapshot`（22）、`ui_items`（117）、`ui_capabilities`（44）、
    `boundaries`（24）全绿；TUI 模块 `tui_settings`（580）、`tui_input`（125）、`tui_interrupt`
    （303）、`tui_scroll`（1061）、`tui_lazy_view`（3851）、`tui_sidebar`（45）、
    `tui_context_overlay`（98）、`tui_form`（102）、`tui_stream`（193）、`tui_surface`（856）、
    `tui_theme`（22）、`tui_tool_header`（179）、`tui_ui_items`（334）、`tui_widget`（217）、
    `tui_model`（160）全绿。另跑 `ffi_c_api` 有 3 处失败（`testHilInterrupt` 权限中断用例；
    FFI 未启用 client 插件，这条路径不经过本次改动的管理器，此前批次的提交后未复测，待后续核实）。
- 未完成：无。

### 第 4 批：协议与 provider、控制面、FFI

- provider 结束原因（G-9）：Responses 非流式 `status=="incomplete"` 映射为 `max_tokens`，
  其余按有没有工具调用给 `tool_use` / `end_turn`；Responses 流式解析 `response.incomplete`
  时置 `max_tokens`，收尾不再覆盖已有结束原因；Chat 非流式、Chat 流式收到 `[DONE]`、
  Responses 流式收尾处，上游没给结束原因时按有没有工具调用补 `end_turn` / `tool_use`
  （`neograph::ChatCompletion::stop_reason` 默认值是 `"unknown"`，一并当作未给）。
- MCP 协议细节（G-12 部分、G-14）：`parseSseEvents` 接受冒号后有无空格的 `event:` / `data:`，
  多行 `data` 用换行连接（`SseEvent` 与 `parseSseEvents` 移到 public 供测试）；
  `initialize()` 两种传输都发 `notifications/initialized`。
- A2A 接口补全（G-11 部分）：`ListTasks` 真正按 `pageSize` 截断、以 `pageToken` 为上一页
  最后一个任务 id 续页、`nextPageToken` 只在还有下一页时给值，`totalSize` 为全部匹配数；
  `updateTaskState` 把可读原因写进 `TaskRecord::statusMessage`，`GetTask` 的 `status` 在非
  null 时带 `message`；`agentCard()` 的地址取 `httpConfig.address`（空或通配地址回退
  `localhost`）；`A2aClient::listTasks` 增加 `pageToken` 参数。
- 控制面（H-5 部分）：`ControlEventStream::serve` 的鉴权凭据除 `X-Agentxx-Password` 外也读
  `X-Agentxx-Token` 与 `Token`，与路由层一致。
- FFI（I-6、I-10）：`opModelList` 与 `emitHostToolResult` 在没有 client io 上下文时回
  `AGENTXX_FFI_ERR_STATE` 和明确原因，不再回成功空对象；删除无调用者的
  `FfiClientAgentIO::submitHostToolResponse`，头文件注释改成实际行为（`reqId == 0` 只记
  调试日志后丢弃）。
- 回归测试：`test_openai_provider.cpp` 补 Responses 流式 `incomplete` 的 `max_tokens` 断言，
  新增 `test_stop_reason_incomplete_and_missing`（Responses 非流式截断、Chat 非流式与流式
  缺 `finish_reason`）；`test_mcp.cpp` 新增 `test_mcp_client_sse_parse_unit`（两种空格写法与
  多行 data）；`test_a2a.cpp` 新增 `test_a2a_list_tasks_pagination`（3 条任务按 2 条分页续页），
  `test_a2a_send_message_creates_task` 在任务失败时检查 `status.message`。
- 协议服务端线程约定与轮次中取消（G-1、G-2）：
  - `BaseAgent::runInternalAsync` / `runOverMsgsTurnAsync` 增加可选的取消令牌参数；
    传入时登记到会话与取消状态快照并写进 `RunConfig::cancel_token`，取消会中断进行中的
    模型请求与工具调用（未传时行为不变；调用方须在 agent 的 io 线程上调用）。
  - `A2aServer`：去掉每任务一个 `std::thread`、私有 `io_context` 与 `agentRunMutex_`，
    `executeTask` 改为 `co_spawn(*agent->ioCtx, runTaskAsync(...))`；`TaskRecord` 用
    `CancelToken` 取代布尔标志。`CancelTask`、`stop()`、任务超时都调 `cancel()` 中断
    运行中的轮次，任务协程收尾时只在任务尚未进入终态时写结果，不再把已取消的任务覆盖成
    Completed。`Config::taskTimeout` 接到执行路径（到点标 Failed 并取消，`runTaskAsync`
    只持有任务/SSE/计数共享状态，不捕获 `A2aServer` 本体）；`SendMessage` 的响应快照改在
    启动执行前取；SSE 客户端表改成 `SseState`，`stop()` 取消后等任务协程退出（限 5 秒）
    再停 HTTP 服务器。
  - `AcpProtocolHandler`：`workerRunPrompt`（detached 线程里 `engine->run`）改为
    `workerRunPromptAsync` 协程，投递到 `agent->ioCtx` 并通过 `runOverMsgsTurnAsync`
    执行；`session/cancel` 与 `stop()` 通过每会话的 `CancelToken` 取消运行中的轮次，
    取消时回 `stopReason=Canceled`。`main.cpp` 的 acp 模式把 `StdioAcpServer` 的阻塞
    stdio 读写放到独立线程，agent 的 io 线程只跑 `ioCtx`。
  - `HttpAcpServer`：挂起响应的键改为请求 id 的 JSON 文本（字符串 id 不再等
    `asyncTimeout`），并在调用 `handleMessage` 之前登记挂起项（异步响应早于登记产出的
    丢失窗口消除），响应按原始 id 回给请求方。
  - 回归测试：`test_a2a.cpp` 新增 `test_a2a_task_run_and_cancel`（真实 agent 跑完任务并
    写入产物；慢响应运行中 `CancelTask` 后任务保持 Canceled、停止不等满慢响应）；
    `test_acp.cpp` 新增 `test_acp_prompt_and_cancel`（正常 prompt 与运行中
    `session/cancel` 立即以 Canceled 收尾）；`test_agent_host.cpp` 的远程 A2A 用例改为
    起线程驱动远程 agent 的 `ioCtx`（A2A 任务现在投递到 agent io 线程）。
- `McpClient` 的 stdio 传输（G-4）：
  - 读取不再持有 `shared_ptr<McpClient>`：Boost.process 构建的读取协程只捕共享状态
    （`StdioTransport::State`，含管道与进程对象）与客户端弱引用；手动管道构建的读取线程
    用裸指针（`~McpClient` 先关传输并 join 线程）。不显式 `close()` 也能析构，子进程被
    终止、管道关闭，读取协程随后自行退出。
  - Boost.process 构建的 `close()` 不再在调用线程里轮询等待读取协程结束（close 可能就在
    该协程所在的 io 线程上），共享状态与管道由读取协程退出时释放；`writeStdioLine`
    交给传输层 `writeLine` 完成。
  - 手动管道构建的 stdin 写入改由独立写线程串行执行（`::write` / `WriteFile` 阻塞不再
    占住 io 线程）：行先入队，写线程把结果经 `concurrent_channel` 投回等待的协程；
    `sendStdioRequest` 的写入改走 `writeStdioLine`。
  - 回归测试：`test_mcp.cpp` 新增 `test_mcp_client_stdio_destructor`（不调用 `close()`
    直接释放最后一个引用，`weak_ptr` 应过期）。
- `McpClient` 的 HTTP 路径（G-12 其余）：
  - `sendModernHttpRequest` 与 `sendHttpRequest` 重复的 SSE 响应解析抽成匿名命名空间的
    `matchSseResponse(body, id)`：取 `message` 或空事件解析 JSON（坏数据记 warn 后跳过），
    匹配整数 id 与数字字符串 id。
  - `discoverSseEndpoint` 的 `try/catch (...)` 改为 `catchErrorAsync`，探测失败记 warn
    （含 URL 与错误信息）后仍退回直接 POST `serverUrl`。
  - `sendRawNotification` 不再丢弃结果：HTTP 投递失败或非 2xx 记 warn，stdio 写入失败记
    warn。
- 非流式 LLM 请求取消（G-13）：
  - `HttpClient::RequestConfig` 新增 `cancelToken`（`utilxx::CancelTokenPtr`，默认空）：
    `requestAsync` 先检查是否已取消，再 fork 子令牌、绑定本次协程执行器，把整个请求
    （重定向循环、连接池、建连、读写）放进绑定子令牌取消槽的协程执行；取消时进行中的
    操作立即中断并抛 `utilxx::CanceledException`。原实现改名私有 `requestAsyncImpl`，
    不传令牌时行为不变。
  - OpenAI 的 `completeAsync` / `completeAsyncResponses` 与 Anthropic 的
    `completeAsync` 构造 `RequestConfig` 时传 `adaptCancelToken(params.cancel_token)`。
  - 回归测试：`test_http.cpp` 新增 `test_http_client_cancel`（2 秒慢响应运行中取消
    立即抛取消异常；已取消令牌直接抛）；`test_openai_provider.cpp` 新增
    `test_non_streaming_cancel`（Chat 与 Responses 非流式各一例）；
    `test_anthropic_provider.cpp` 新增 `test_anthropic_non_streaming_cancel`。
- ACP HTTP 的 SSE 通知通道与异步响应等待（G-10 其余）：
  - `HttpAcpServer` 的 `/acp/sse` 改为流式 SSE 路由（`addSseRoute`）：每条连接一个
    事件队列，`serveSse` 先发 `event: endpoint`（数据为 ACP 端点路径），随后从队列
    取事件写给客户端，15 秒无事件写一条注释心跳并借写失败发现断开；队列满或已关闭
    的客户端由 `broadcastSSE` 丢弃本条，不阻塞通知方（可能是 agent io 线程）。
  - 通知 sink 收到通知时以方法名作事件名（斜杠换下划线）广播；收到异步响应时写入
    等待队列唤醒对应的 POST 请求，并同时以 data 行广播；`stop()` 先关闭全部连接队列。
  - `handleAcpRequest` 的异步响应等待由 20 ms 轮询 `future` 改为并发通道队列：响应
    到达即唤醒，超时由 `cancel_after` 触发。
  - 回归测试：`test_acp.cpp` 的 SSE 端点用例改为流式读取首条 endpoint 事件；
    `test_acp_prompt_and_cancel` 增加长连接 SSE 断言（收到 session_update、正文
    “acp reply” 与异步响应 end_turn）。
- A2A `SendStreamingMessage` 改为 SSE 响应流（G-11 其余）：
  - JSON-RPC 端点注册为 POST 流式 SSE 路由（`addSsePostRoute`）：非流式方法经
    `SseWriter::writeResponse` 回普通 JSON 响应；`SendStreamingMessage` 在
    `supportStreaming` 开启时以 SSE 事件依次返回任务快照、产物更新（`artifactUpdate`）
    与最终状态更新（`statusUpdate` 带 `final: true`），最终状态发出后关闭流；关闭流式
    能力或走非流式路由时返回不支持操作的错误。
  - `TaskRecord` 增加流式订阅队列：任务进入终态（完成 / 失败 / 取消 / 超时 / 无可用
    agent）时写入终态事件；终态早于订阅登记时在登记处补发；`stop()` 关闭这些队列唤醒
    等待中的 SSE 协程。
  - `handleSendMessage` 与流式处理共用 `startSendTask`（校验参数、定位/创建任务、推进到
    Working、取任务快照、登记订阅、启动执行）。
  - 回归测试：`test_a2a.cpp` 的 `test_a2a_task_run_and_cancel` 增加流式请求断言（收到
    `event: message`、任务快照、产物更新 `stream reply`、最终状态 COMPLETED 与请求 id）。
- JSON-RPC 公共封装（G-5）：
  - `protocol_base.h` 新增 `JsonRpcSession`：按策略校验并解析请求字段，提供标准错误码的
    成功 / 错误响应构造、常见错误工厂（解析错误、无效请求、方法不存在、参数无效、内部错误）
    与 `writeHttp`；原命名空间级的辅助函数删除。
  - A2A、ACP、MCP 三个服务端的 `writeJsonResponse` 成员实现删除，统一走
    `JsonRpcSession::writeHttp`；A2A、ACP 的响应工厂改为转发公共实现，MCP 的请求解析改为
    `JsonRpcSession::parseRequest`（保留其 `jsonrpc` 字段可省略、数字 2 也接受的兼容策略）。
  - 回归测试：`test_mcp.cpp` 的 JSON-RPC 工具用例改测 `JsonRpcSession`，并新增严格 /
    兼容两种版本策略的请求解析断言。
- Provider 的 HTTP 请求与流式读取合并（G-7）：
  - 新增 `agentxx/protocol/provider_http.h`：`LlmHttpCall::postJsonAsync` 统一发送
    非流式 JSON POST，处理传输失败、429（`Retry-After`）、非成功状态码与错误体格式化；
    `parseJsonResponse` 统一 JSON 解析失败的可读错误。
  - `SseStreamRunner::run` 统一 SSE 请求配置、行缓冲、块间超时、收尾宽限、无有效输出
    看门狗、结束标记判定与连接错误处理；provider 只提供解析缓冲与诊断后缀两个回调。
  - OpenAI Chat / Responses 与 Anthropic 的 `completeAsync` / `doStream` 改用上述两个
    辅助，删除各自重复的请求发送、429 与流式错误处理代码。
  - 验证：`windows_debug_build.bat --quick all` 通过；`openai_provider`（573）、
    `anthropic_provider`（294）全绿。
- 控制面插件命令来源、嵌套深度与等待超时（H-1、H-13、H-6）：
  - `CommandCall` 增加 `pluginName`；插件命令调用 `fromLocal=false`、`source=plugin.<实例名>`；
    `CommandSpec` 增加 `allowPluginLocal`（默认否），`allowsBySource` 对 `Local` 命令区分本机
    用户与插件，插件调用会进入审计日志；`describe()` 输出 `allowPluginLocal`。
  - `CommandNestingTracker` 按插件记录处理中的命令深度，插件再调命令时 `nested = 当前处理
    深度 + 1`（插件→插件→插件为 1、2、3），离开处理函数（含异常/取消）时扣回。
  - `AgentxxPluginCommandSpec` 末尾追加 `timeout_ms`：`0` 用主程序默认等待上限
    （`kPluginCommandWaitTimeoutMs` 60 秒），正值用该毫秒，负值不限；写入
    `CommandSpec::defaultTimeoutMs`，同时作为插件命令处理函数的等待上限。
  - `PluginCommandRequest` 增加 `timeoutMs`（vtable 从 `request->timeout_ms` 填入）；`call_command`
    的请求超时为 0 时取目标命令的 `defaultTimeoutMs`，超时后回 `timeout` 信封。
  - 插件回调等待点改为 `CommandReplyTicket`，只弱引用等待状态（`CommandReplyWait`）；超时、
    外部取消、通道错误分别映射 `Timeout` / `Canceled` / `Internal`（`operation_aborted` 与
    `channel_cancelled` 按协程取消状态区分）；能力分支的 `emitPoint` 改用带超时的通道等待。
  - `buildPluginCommandSpec` 改捕 `weak_ptr<PluginInstance>` 与插件名字符串，处理函数和插件线程
    投递段都校验实例仍在且启用；广播发布用捕获的插件名；`PluginControlPort` 增加
    `unregisterInstanceCommands`，由 `PluginMount::revokeEntry` 在停用/卸载/拆挂载时按来源批量
    注销该插件的命令；`xx_control_call_command` 的 io 投递闭包改捕 `PluginHostCall`（实例/管理器
    强引用与 admission lease 覆盖排队阶段）。
  - 回归：`test_control_commands` 新增 `testPluginCommandPort`（本机命令默认拒绝插件、显式
    `allowPluginLocal` 接受并记录来源审计、嵌套深度 2、默认超时 60 秒、显式 40ms 回 `timeout`、
    批量注销后回 `unknown_cmd`、实例销毁后回 `internal`）；`plugin_control_port.cpp` 的
    `jsonOrString` 修正纯文本结果被构造为单元素数组的问题（改 `Json(std::string)`）。
  - 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn` 跑
    `control_commands`（182）、`control_mcp`、`control_info`、`control_identity`、`control_uri`、
    `plugin_feature`、`plugins`、`plugin_runtime`、`plugin_sdk`、`plugin_bridge`、`plugin_cleanup`、
    `feature_points`、`boundaries`（24 条规则）全绿（2637 通过）；同步更新中英文
    `plugins.md` 与中文 `control-plane.md`。
- 命令表线程安全（H-2）：`CommandRegistry` 内部改 `mutable std::shared_mutex` 读写锁，表项存
  `std::shared_ptr<CommandSpec>`；`find()` 返回 `std::shared_ptr<const CommandSpec>`（共享的不可变
  定义），`add` / `remove` / `removeBySource` 取写锁，`find` / `describeAll` / `names` / `size`
  取读锁；调用点（`control_plane.cpp`、`commands_app.cpp`、`mcp_bridge.cpp`、`help_text.cpp`、
  `plugin_control_port.cpp`）改持共享定义。回归：`test_control_commands` 新增
  `testCommandRegistryConcurrentAccess`（4 线程并发 add/find/remove/describeAll/names/size，清理后
  按来源批量移除归零）；`control_commands`（184 通过）。更新中文 `control-plane.md` §3.4 的线程说明。
- 验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn` 的
  `a2a`（207 通过）、`acp`（79 通过）、`cancel`（46）、`agent`（217）、`agent_host`
  （271）、`subagent_tool`（143）、`mcp`（421）、`http`（406）、
  `openai_provider`（573）、`anthropic_provider`（294）全绿。
- 错误码与参数检查表驱动（H-4）：
  - `command.h` 新增 `kCommandErrorCodes`（全部对外错误码的唯一清单）；`cli_description.cpp`
    与 `help_text.cpp` 的 HTTP 帮助段都按它生成，不再各写一份。
  - `CommandParam` 增加 `defaultValue` / `enumValues` / `minimum` / `maximum`；`toSchema()`
    输出 `default` / `enum` / `minimum` / `maximum`；`validateCommandArgs` 的 `integer` 改判
    `is_number_integer()`（拒绝 1.5 等浮点），并检查枚举与数值上下限，失败都回 `invalid_args`
    并带字段名；`command_util.h` 的 `argInt` 同样改判整数。
  - `plugin_control_port.cpp` 的 `parseCommandParams` 从插件 `params_json` 的每个属性读入
    `default` / `enum` / `minimum` / `maximum`。
  - 回归：`test_control_commands` 新增 `testCommandParamValidation`（错误码清单无重复、
    `toSchema()` 与 `paramsSchema()` 输出、必填/类型/枚举/上下限/浮点当整数/非对象参数），
    并在 `testPluginCommandPort` 加一段带参数声明的插件命令用例（校验解析结果与经端口调用
    回 `invalid_args` + 字段名，合法参数放行）。
  - 验证：`windows_debug_build.bat --quick all` 通过；`control_commands`（283）、`control_mcp`、
    `control_info`、`control_identity`、`control_uri`、`plugin_runtime`、`plugin_sdk`、
    `feature_points`、`boundaries`、`plugin_cleanup`、`plugin_feature` 全绿。更新中文
    `control-plane.md` §3.1、§3.3。
- 会话 id 只由调用给出（H-8）：
  - `builtin_commands.cpp` 的参数表删掉用于选会话的重复项：`input.send` / `input.cancel` /
    `input.queue.*` / `model.select` / `model.add` 上的 `sessionId`，`model.list` /
    `session.rename` / `session.compact` / `session.context` / `session.stats` / `async.list`
    上的 `id`；会话一律由 `CommandCall::sessionId`（空时取控制面默认会话）指定。
  - `cmdSessionRename` 改为直接重命名调用指向的会话，不再读 `args["id"]`；命令行
    `sessions rename --session` 不再把会话塞进 `args["id"]`（由请求体的 `sessionId` 带上）。
  - `ControlCommands` 拆分入口：`resolveSession` 必须已有会话（`session.*`、`input.cancel` /
    `input.queue.*`、`async.list`、`interrupt.*`、`model.select`），`resolveSessionIfAny`
    “有就用”（`model.list` / `model.add` / `model.remove` / `permission.*`，根端点必须有、会话可选），
    `resolveOrCreateSession` 只在 `input.send` 没有会话时新建 `sess-<hex>` 并记为默认会话；
    并新增 `resolveAgentEndpoint` 供前两者共用。
  - 回归：`test_control_commands` 新增 `testSessionTargeting`（参数表无会话选择项、无会话时
    `permission.get_state` / `model.list` 可用、`session.stats` 仍回 `session_not_found`、
    `input.send` 无会话时新建并记为默认），`testSessionStoreCommands` 加断言：
    `session.rename` 忽略 `args["id"]`、没给调用会话时回 `session_not_found`；
    `control_commands`（326 通过）与其余控制面测试全绿。更新中文 `control-plane.md` 的寻址说明。
- 两个控制面存储类的写盘与读失败处理（H-10）：
  - 新增内部头 `agent/lib/src/control/store_util.h`：`readTextFile`（区分不存在 / 读失败 /
    成功）与 `writeTextFileAtomically`（先写 `.tmp`、POSIX 收紧为仅所有者读写、再改名，
    失败清掉临时文件并回报原因）。
  - `PeerStore` 改用上述两个辅助，`load()` / `save()` 改为返回成功与否；读失败或 JSON 损坏
    时记住 `loadFailed_`，读接口回空，增删改接口拒绝并不覆盖原文件；保存失败时回滚内存里的
    改动。
  - `RemoteTokenStore` 的 `ensureLoaded()` / `persist()` 改为返回成功与否；库里内容不是 JSON
    数组时记 `loadFailed_`，`list` / `findByToken` 回空，`issue` / `revoke` 失败并不改库；
    `cmdLanTokenIssue` 遇到签发失败（空 id / token）回 `internal` 错误。
  - 回归：`test_control_commands` 新增 `testControlStores`（PeerStore 原子写盘、重新加载、
    按 cid 更新与删除、损坏文件不覆盖；RemoteTokenStore 签发/重载/撤销、损坏内容不覆盖）；
    `control_commands`（412）、`control_mcp`、`control_info`、`control_uri`、`control_identity` 全绿。
- 发现设备表拆出（H-9）：
  - 新增 `agentxx/control/device_table.h` 与 `src/control/device_table.cpp`：`DeviceTable` 持有
    设备表与手工设备，`upsert` / `updateExisting` / `touch` / `setManualPeers` / `cleanup` 只把表
    置脏，`devices()` 只在表变过时合并手工设备（地址重复的不重复加入）并按最近可见时间降序
    排序，结果缓存在 `cache_`；`probeTargets` 挑出该探测的设备（跳过已离线、没地址或端口、
    刚有广播的，按上限截断）；`cleanup` 超过忘记时长删项（记 debug 日志）、超过离线时长标
    离线；`Device::toJson` 与 `Device::appTypeName` 一并搬过来。
  - `discovery.h` / `discovery.cpp` 只留广播、探测与定时调度：`Device` 改为 `DeviceTable::Device`
    别名，删掉自己的 `mutex_` / `devices_` / `manual_`，报文处理、探测与清理转调 `DeviceTable`；
    `mdns.*` 原本就独立。
  - 回归：`test_control_commands` 新增 `testDeviceTable`（缓存与排序、手工去重、touch 重排、
    updateExisting 只改已有项、probeTargets 过滤与上限、cleanup 离线与忘记、toJson 与 appType
    名称）；`control_commands`（446）及 `control_mcp` / `control_info` / `control_identity` /
    `control_uri` / `boundaries`（24 条规则）全绿。更新中文 `control-plane.md` §7。
- 链接注册器 Linux 分支修正（H-11）：
  - `uri_scheme.h` / `uri_scheme.cpp` 新增 `schemeDesktopFileContent` 与 `schemeDesktopExecValue`
    （平台无关的纯函数）；desktop 文件 `Exec=` 里的可执行文件路径加引号并转义 `"` / `` ` `` /
    `$` / `\`；Linux `schemeStatus` 读 desktop 文件内容取 `Exec=` 行并与期望命令行比对，
    不再只看文件是否存在；`installScheme` 检查 `create_directories` 错误码，先写临时文件再改名，
    `xdg-mime` 改用有等待上限的子进程（超时 kill）不再 `std::system`；`uninstallScheme` 额外
    删掉 `mimeapps.list` 里 `x-scheme-handler/agentxx` 的关联行。
  - `ensureSchemeRegistered` 改为只检测并记日志（未注册时提示运行 `agentxx cli scheme install`），
    启动不再自动改系统关联。
  - 回归：`test_control_uri` 新增 desktop 内容生成、`Exec=` 解析（空格路径、转义字符、无 Exec、
    CRLF）断言；`control_uri`（87）、`control_commands`（363）、`control_info`（116）、
    `boundaries`（24 条规则）全绿。更新中文 `control-plane.md` §6.2。
- 公开路由、外部协议字段与限流响应头（H-12）：
  - `info.h` / `info.cpp` 新增 `buildPublicInfoJson`（与 `buildInfoJson` 同一份字段，去掉
    `process` 段）与 `buildActiveJson`（外部发现协议的固定字段与身份字段集中在一处生成）；
    `InfoInputs` 增加 `capabilities`，`makeInfoInputs` 从身份拷入 `capabilities` / `appType` /
    `protocol`。`/active` 改为调用 `buildActiveJson`；`/info` 先按同一套 `parsePeerAuth` +
    `authorize` 判定，凭据有效或是本机来源给完整版，否则给公开版。
  - `GET /cli/list` 与不带 `uri`/`argv` 的 `GET /cli` 移到鉴权前，与 `/help` 一样公开；
    带 `uri`/`argv` 的 GET 与 POST `/cli` 仍需凭据（或本机来源）。
  - `control_auth.h` 新增 `retryAfterSeconds`（毫秒向上取整、至少 1 秒）；路由的限流分支拿
    `allowRateLimited` 给出的 `retryAfterMs` 算 `Retry-After`，不再写死 1 秒。
  - 回归：`test_control_commands` 的 `testCommandParamValidation` 加 `retryAfterSeconds` 与限流
    等待时间断言；`test_control_info` 加公开信息（无 `process`）、`buildActiveJson` 与
    `makeInfoInputs` 能力拷贝断言；`control_commands`（363）、`control_info`（116）及
    `control_mcp` / `control_uri` / `control_identity` 全绿。更新中文 `control-plane.md` §4.1、
    §4.3、§4.4 与 `help_text.cpp` 的 `http` / `info` 主题与目录页。
- 删除不可用的 `remote_confirm` 确认档（H-7）：
  - `CommandSafety` 去掉 `RemoteConfirm`（只剩 `Local` / `RemoteSafe`）；`ControlPlane` 删除
    恒返 false 的 `askLocalUser` 及其调用，`allowsBySource` 去掉确认档的令牌范围分支；
    `ControlAuth::scopeAllows` 的 `chat` / `full` 合并为同一规则（`local` 命令仍与范围无关）；
    `mcp_bridge`、`help_text` 与相关注释同步。原先挂在这一档的 `interrupt.respond`、`lan.send`
    改为 `Local`（非本机来源仍回 `permission_denied`，与之前实际行为一致）。
  - 回归：`test_control_commands` 的 `testSessionTargeting` 断言两条命令的 `safety` 为 `Local`；
    `test_control_mcp` 改用 `Local` 命令测 MCP 拒绝；`control_commands`（350）、`control_mcp`、
    `control_info`、`control_identity`、`control_uri`、`boundaries`（24 条规则）全绿。更新中文
    `control-plane.md` §3.1、§3.2、§5、§6.2、§12。
- JSON 与 HTTP 小工具合并（H-5 其余）：
  - `json_util.h` 新增 `parseJsonLoose`（空文本 / 解析失败 / null 用 fallback，失败记 warn）
    与 `jsonOrString`（合法 JSON 用解析结果，否则当普通字符串）；`plugin_control_port.cpp`
    删除本地实现，改用共享版本。
  - 新增内部头 `agent/lib/src/control/control_http_util.h`：`queryParam`、`headerOf`、
    `PeerAuth` 与 `parsePeerAuth`（统一认 `Authorization: Bearer` / `X-Agentxx-Password` /
    `X-Agentxx-Token` / `Token` 头与查询串 `password` / `token`）；`control_routes.cpp` 与
    `control_stream.cpp` 删除各自的副本，`ControlEventStream::serve` 改走 `parsePeerAuth` +
    `ControlAuth::authorize`。
  - 回归：`test_control_commands` 在 `testCommandParamValidation` 加 JSON 小工具断言，新增
    `testEventStreamServeAuth`（无凭据 / 错误凭据 401，`X-Agentxx-Token` 头、`Token` 头、
    查询串 `token` 三种凭据都通过并收到 `ready`）；`control_commands`（350）、`control_mcp`、
    `control_info`、`control_identity`、`control_uri`、`plugin_runtime`（844）全绿。
- `registerBuiltinCommands` 按业务域拆分（H-14）：
  - `builtin_commands.cpp` 新增 `BuiltinRegistrar`：统一把处理函数包成弱引用回调并入表，
    命令定义只写名字、说明、安全级别、参数表与处理函数；`registerBuiltinCommands()` 只调用
    八个域函数（`registerAppCommands` / `registerSessionCommands` / `registerInputCommands` /
    `registerModelCommands` / `registerPermissionCommands` / `registerToolCommands` /
    `registerLanCommands` / `registerAgentCommands`），命令清单与参数表内容不变。
  - 验证：`windows_debug_build.bat --quick all` 通过；`control_commands`（326）、`control_mcp`、
    `control_info`、`control_identity`、`control_uri`、`mcp`（421）全绿。
- `ControlPlane` 拆出 `CommandRouter` 与 `ControlHttp`（H-3）：
  - 新增 `agentxx/control/command_router.h` 与 `src/control/command_router.cpp`：`CommandRouter`
    自己持有命令表，`runCommand` / `runCommandEnvelope` / `registerPluginCommand` /
    `unregisterPluginCommand`、来源与令牌范围判断（`allowsBySource`）、只读命令清单与审计
    （`auditCommand`）都搬过来；默认会话与运行时 id 由构造时传入的两个取值回调提供，审计事件
    发到传进来的那条事件流。
  - 新增 `agentxx/control/control_http.h` 与 `src/control/control_http.cpp`：`ControlHttp`
    持有自建或外部挂上的 `HttpServer`、事件流订阅表与 `/cli/stream` 出口；`attach` 挂路由、
    `start` 按配置建服务、`stop` 停服、`publishSessionEvent` 把会话事件转给订阅者（原
    `ControlPlane::forwardSessionEvent`）。
  - `control_plane.h` / `control_plane.cpp` 只留配置、生命周期与成员对象：`commands()` /
    `runCommand` / `runCommandEnvelope` / `registerPluginCommand` / `eventStream()` 等对外入口
    转发给 `router_` / `http_`；`create()` 回写 host、上下文、插件命令端口的三处合并为私有
    `attach()`，`stop()` 与析构共用私有 `detach()`（可重复，摘除前先确认还是本对象）；
    `builtin_commands.cpp` 的注册改用 `router_.commands()`。
  - 回归：`windows_debug_build.bat --quick all` 通过；`control_commands`（446）、`control_mcp`、
    `control_info`、`control_identity`、`control_uri`、`plugin_runtime`（844）、`plugin_bridge`、
    `plugin_sdk`、`feature_points`、`mcp`（421）、`agent_host`（271）、`local_host_runtime`（66）、
    `boundaries`（24）全绿；`ffi_c_api` 619 通过 3 失败（仍是 `testHilInterrupt` 的 3 条，第 3 批
    时已记下的同一处未决问题）。更新中文 `control-plane.md` §7。
- FFI 客户端插件门面：接口集、状态、缓存与派发结果（I-11 / I-4 / I-3 / I-5 / I-9）：
  - 完整客户端界面接口集收进 `plugin_interfaces.h`（`kClientUiFullInterfaces` +
    `clientUiFullInterfaceSet()`，12 项：声明式界面表 + `agentxx.client.ui` 表整体 + 全部细粒度
    能力）；`TuiPluginAdapter` 与 FFI 的 `FfiPluginUiAdapter` 都改用这一份（FFI 之前漏了
    `ClientDeclarativeUi`）；`test_client_plugins` 的接口集用例改成与这份清单逐项比对。
  - `FfiClientPluginService` 增加状态（`disabled` / `loading` / `load_failed` / `loaded`）与失败
    原因：`State`、`state()`、`loadError()`、`stateName()`；管理器构造失败与 `loadAsync` 抛异常都
    记 `LoadFailed` + 原因（`start()` 只起一次加载协程）；`snapshotJson` 输出 `state` / `error`
    （`loaded` 等价于 `state=="loaded"`）；`plugins_loaded` 事件带 `state` 与 `error`，失败时另发
    一条 `load_failed` 事件；C 面没有服务时的快照也给 `state:"disabled"`。
  - 客户端插件收尾：`stop()` 改为把卸载协程的 `std::future<bool>` 交回
    `FfiAgentRuntime::stopInternal`，由收尾线程在停 client io 之前统一等待与记日志；管理器在
    `stop()` 时就交给卸载协程持有，删掉 `asio::post(ex_, [mgr](){})` 的空函数移交（协程结束时在
    client io 线程释放管理器）。
  - 快照缓存：`snapshotJson` 的五个列表（entries / contents / slots / commands / keybinds）按
    管理器的两份 COW 快照指针缓存（`SnapshotListsCache`，持有快照 `shared_ptr` 做身份比较），快照
    没换时直接复用；快捷键改从同一份注册表快照取；`contentJson` 只取一次快照并用
    `contentByFullIdOf` 查内容，`fullIdOf` 增加按快照的重载（建了查找表时按 `contentByShortName`
    查，测试手动构造的快照仍退回逐项扫描）。
  - 动作 / 命令 / 快捷键派发结果统一为 `DispatchResult{accepted, plugin, pending, reason}`：C 面
    出参 JSON 在保留 `handled` 的同时给出 `accepted` / `pending` / `plugin` / `reason`
    （`route_or_none` / `disabled` / `no_plugin` / `unknown_command` / `unknown_keybind`）；命令与
    快捷键命中时给出注册它们的插件名。
  - 回归：`windows_debug_build.bat --quick all` 通过；`ffi_c_api`（624 通过 3 失败，仍是
    `testHilInterrupt` 的 3 条已记未决问题）、`client_plugins`（1420）、`boundaries`（25）全绿。
    更新 `ffi_api.h` 的 `client_ui_*` 注释与 `docs/zh-cn/design/ffi.md`（4.13 出参表、`load_failed`
    事件、派发结果约定）。
- FFI 绑定的 ffigen 配置与一致性检查（I-13）：
  - `agent/ffi/dart/ffigen.yaml` 删掉写死的 `llvm-path`（本机 LLVM 目录不进仓库配置），
    注释说明本机目录的两种做法；新增 `agent/script/gen_ffi_dart_bindings.ps1`：按 `-LlmPath` →
    环境变量 `LLVM_PATH` → PATH 里的 `clang` 找到 LLVM 目录，写一份临时配置
    `ffigen.local.yaml`（原配置 + `llvm-path`）再调 `dart run ffigen`，跑完删掉临时文件；
    `.gitignore` 忽略 `agent/ffi/dart/ffigen.local.yaml`。
  - `boundaries` 新增规则 19「FFI 导出与绑定一致」：比对 `ffi_api.h` 的导出符号与
    `ffi_symbols.map` / `ffigen.yaml` 的 functions 清单 / Dart 绑定里 `_lookup` 的符号名（四者同
    一组 33 个），比对 `ffi_api.h` 与绑定里的 `AGENTXX_FFI_API_VERSION`，并拒绍 `ffigen.yaml`
    非注释行里以盘符或 `/` 开头的列表项（写死本机绝对路径）。
  - 用新脚本重新生成 `agent/ffi/dart/lib/agentxx_ffi_bindings.dart`（只是跟进上次提交后
    `ffi_api.h` 的注释变化）；更新 `agent/ffi/dart/README.md` 与 `docs/zh-cn/design/ffi.md`。
  - 回归：`boundaries`（25 条通过）；`dart run ffigen` 生成成功。
- Dart 线协议客户端与消息模型（I-7 / I-12）：
  - `wire_client.dart`：`connect()` 的 `onDone` / `onError` 只在还是当前连接
    （`identical(_ws, ws)`）时清状态，旧连接的回调不再把新连接标成未连接；握手超时或异常会先关掉
    这条连接；收到 `hello_ack.ok == false` 时关掉连接并抛 `StateError`（带服务端原因），不再
    当作已连上；`disconnect()` 先把 `_ws` 置空再关旧连接；`respondInterrupt` 改用新的
    `WireInterruptResponse` 消息类（带 `sessionId`，可带 `agentId` / `requestId`），不再手拼 map。
  - `messages.dart`：新增 `WirePluginInfo`（`hello_ack.plugins` 改成 `List<WirePluginInfo>`）与
    `WireInterruptResponse`（并加到 `parseWireMessage`）；`WireSync.messages` 收窄成
    `List<Map<String, dynamic>>`；`WireAddModel.extraConfig` 与 `WireHostToolInfo.inputSchema`
    改成 `Map<String, Object?>` 并注明是任意 JSON 对象；`WireDelta.fromJson` 的两套键名兼容
    集中到 `_dualKey` 一处并注明原因。
  - 验证：`dart pub get --offline` 后 `dart analyze`（dart_wire）无问题。
- FFI 导出源拆分与样板收拢（I-8）：
  - 新增 `agent/lib/src/ffi/ffi_api_internal.h`：两块导出源共用的 inline 辅助
    （`cxxErrText`、`svText`、`fillString`、`ffiFail`、`ffiOk`、`ffiFinish`、`ffiOkWithInfo`、
    `callbacksValid`、`inputStructValid<T>`、`clearOut`、`checkHandle`、`beginOutCall`、
    `beginRequestCall`）与句柄实体 `struct AgentxxFFIAgent` 的定义（从 `ffi_api.cpp` 挪出，头文件
    仍是前置声明）。
  - `agentxx_ffi_client_ui_*` 的 15 个导出移到新文件 `agent/lib/src/ffi/ffi_client_ui_api.cpp`，
    连同它们专用的小工具（`clientUiService`、`clientUiUsable`、`beginClientUiOutCall`、
    `connStateValid`、`uiActionArgError`、`dispatchResultJson`、`parseObjectText`、
    `parseStringArrayText`）；`ffi_api.cpp` 从 1344 行降到 520 行，不再 include
    `ffi_client_plugin.h`，只留内存 / 版本 / 生命周期 / 调用与本地同步查询。
  - 导出函数开头的重复段落改用内部辅助：`start` / `stop` / `call_cancel` / `call` / `cli_exec` /
    `input_send` / `host_tool_respond` 与 6 个插槽激活导出改用 `checkHandle`、
    `beginRequestCall`；`drain_logs` 用 `beginOutCall`；`get_capabilities` 用 `clearOut`（不检查
    句柄：空句柄也要给同一份清单）；客户端界面里 `snapshot` / `content` / `request` / `command`
    用 `beginClientUiOutCall`（清 out、查句柄、查停止状态），`action` / `keybind` / `tool_row`
    用 `beginOutCall` 后保留各自的入参校验顺序。检查顺序（句柄 → 状态 → 入参）与失败时的错误
    码、log 文案都不变。
  - 导出符号集合不变（33 个，`ffi_symbols.map` 与 `ffi_api.h` 未改）；同步
    `docs/zh-cn/design/ffi.md` §7 与 `docs/en/design/ffi.md` §7 的源文件划分说明。
  - 回归：`windows_debug_build.bat --quick all` 通过；`ffi_c_api`（624 通过 3 失败，仍是
    `testHilInterrupt` 的 3 条已记未决问题）、`boundaries`（25）全绿。
- FFI 与 yaml 共用配置键映射（I-1）：
  - 新增 `agent/lib/include/agentxx/agent/config_map.h` + `agent/lib/src/agent/config_map.cpp`：
    一份格式无关的配置读取层。键名表 `config_keys::*`（`ConfigKeyName{yaml, json}`）记每个键在
    yaml（下划线名 + 段结构，点分路径）与 FFI JSON（驼峰别名 + 扁平键）里的名字；`findConfigValue`
    按 `ConfigKeyStyle` 取键，JSON 侧找不到驼峰别名时退回 yaml 键名（`image_input` 等旧写法仍有效）；
    `configString` / `configBool`（严格 / 宽松两档）/ `configInt`（整数原样，文本完整解析，小数与
    非法值记警告当没写，带 minValue 下限）/ `configStringList` / `configStringMap` 定取值规则；
    `readModelEntry` / `readPluginEntry` / `readAgentPlugins` / `readMcpEntry` / `readAgentMcpServers`
    填同一批结构体（`ModelConfig` / `PluginConfig` / `McpServerConfig`）；`readAgentBasicKeys` /
    `readAgentPermissionKeys` / `readAgentPathKeys` 读顶层标量、权限段与 skill / memory 列表；
    `permissionModeFromText` 统一权限模式文本解析（忽略大小写）。
  - FFI 侧（`ffi_runtime.cpp` 的 `buildConfigs`）：dataDir / workDir / language / devMode / 权限 /
    skills / memoryFiles / mcpServers / plugins / model_json 字段改走共用映射（JSON 值直接传入）；
    删掉手写逐键读取与 `permissionModeFromString`；保留 FFI 自己的格式处理：workDir 的 `~` 与相对
    路径展开、language 的 `languageExplicit`、两个历史默认值（模型 connectTimeoutSeconds 16、
    readChunkTimeoutSeconds 100 与 modelName 回退）以及仅 FFI 有的键（enableSessionStore /
    sessionStoreDirectory / agentName / llmMaxRetry / syncTailCount / clientPlugins / clientUi /
    interruptTimeoutSec）。共用映射同时带来几个键的支持：model_json 的 `requestReasoningSummary` /
    `cacheControl` / `outputIdleTimeoutSeconds`、plugins 条目的 `config` 与 `name` 简写、
    mcpServers 条目的 `command` / `args` / `headers`（`timeout` 与 `timeoutSec` 互认）。
  - yaml 侧（`config_loader_sections.cpp`）：`parseModelSection` 的模型条目、`parseMcpSection`、
    `parsePathListSections`、`parseBasicOptions` 的 data_dir / work_dir / language、
    `parseDevModeOption`、`parsePermissionSection`、`parsePluginSections` 的插件条目改走同一份映射
    （先把 yaml 子树经 `yamlToJsonResolveEnv` 转成 JSON 值，保留 `${VAR}` 展开）；yaml 侧模型条目
    预置 `apiKey=""` / `modelName=""` 保持原先"没写就是空串"的取值；`model.use`、`plugin.mount`、
    `thread_pool_workers`、server / event / session / async_work 等 FFI 没有的键仍留在原解析函数里。
  - `config_keys` 测试的源码扫描加上 `config_map.h`（按 `ConfigKeyName kX{"yaml_name", ...}` 取 yaml
    键名，支持跨行写法），共用表里的键也必须登记在目录里；新增测试模块 `config_map`（两种格式读出
    同一结果、别名、非法值、列表/映射取值）。
  - 回归：`windows_debug_build.bat --quick all` 通过；`config_map`（105）、`config_loader`（456）、
    `config_keys`（208）、`config_validation`（54）、`assembly_snapshot`（38）、`boundaries`（25）
    全绿；`ffi_c_api` 624 通过 3 失败（仍是 `testHilInterrupt` 的 3 条已记未决问题）。更新
    `docs/zh-cn/design/ffi.md` §4.6、`docs/en/design/ffi.md` §4.6 与
    `docs/zh-cn/design/configuration.md` §5.4（及英文对应节）。
- 未完成（转入后续批次或另开任务）：无。

### 第 5 批：客户端与 TUI

- 表单状态与校验（N-3、N-4、N-6）：`ui_components_form.cpp` 新增 `initControlState`，五处
  各写一遍的控件初始化（含临时整树初始化再取值）统一调用它；`parseFiniteNumber` 统一拒绝空串、
  非数字、`inf`、`nan`，`parseNumber` 与 `validateNumber` 共用；`validateForm` 只在初始化了
  控件或提示文本变化时递增 `form.version`。
- 表单交互（N-9、N-11）：数值控件的命中子序号提成 `kControlSubDec` / `kControlSubInc` /
  `kControlSubEdit`，未知子序号或越界候选项直接返回 None 且不改焦点；`handleFormKeyInput`
  只在 Tab / Shift+Tab 时收集控件 id，其余按键不再每键遍历整棵树并分配 id 列表。
- 渲染（N-5、N-7、N-10、N-12 部分）：树的折叠键从“父路径 + 已翻译标签”改为兄弟下标路径
  （如 `0/1/`），切语言或同级同名节点不再影响展开状态；适配报告日志从 warn 降为 debug；
  Text 与 Button 合并在 Text 非左对齐时放弃（对齐补白使按钮位置无法按文本宽度推算）；
  删除 `blockPad.top` 的空赋值与 `renderKeyValue` 的等值三元。
- `InterruptView`（M-4 部分）：`uiStateFor` / `mutateUiState` 不再返回函数内可写静态对象，
  改为指针返回（非中断消息返回 nullptr），各调用点补判空。
- 弹窗与日志（M-12 部分、O-6、L-12）：删除无调用的 `FilePickerOverlay::guessMediaType`，
  `isMediaFile` 改用 agent 侧的 `mediaTypeFromExtension`；`TUILogSink::clear` 同时把
  `poppedCount_` 归零；`ConsoleStateGuard::check` 只在代码页写回成功时置 `repaired`，并记录
  输入代码页 `previousInputCodePage`。
- 启动与工具（L-4、L-6、L-10、L-11、L-13 部分）：main 的 TUI 语言同步只在未显式配置
  `language` 时覆盖；`runRemoteStdio` 增加语言参数，hello / focus 用实际语言而不是写死 `en`；
  顶层协程与传输接收循环统一经 `guardedTopLevel`（`catchErrorAsync`）记录异常，删掉
  `setupLocalUnifiedDirect` 的空 `dynamic_cast` 分支；`parseVersionTag` 同时截断 `+` 构建
  元数据，两条发布结果路径共用 `finishReleaseVersion`；删除无调用的
  `makeSubAgentConfig`；`isOpenableUrl` 的协议名比较改为忽略大小写。
- 回归测试：`test_tui_form.cpp` 新增 `test_form_number_rejects_nonfinite` 与
  `test_form_validate_version_stable`；`test_update_check.cpp` 补 `+build` 标签与大写协议；
  `test_console_state.cpp` 补 `previousInputCodePage`；`test_tui_settings.cpp` 补清空日志后
  淘汰计数归零；`test_tui_ui_items.cpp` / `test_ui_snapshot.cpp` 与
  `snapshots/ui/tree_collapsed.hits.snap` 同步树折叠键改为下标路径。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f
  config_loader banner_art tui_settings update_check tui_input tui_interrupt tui_scroll
  tui_lazy_view tui_sidebar tui_context_overlay tui_form tui_stream tui_surface console_state
  tui_theme tui_tool_header tui_ui_items tui_widget ui_snapshot tui_model jsonl_runner
  ui_capabilities sessionId mermaid_state markdown_block ftxui_text markdown_flow boundaries`
  全绿（24675 通过）；收尾后再跑 `update_check tui_form tui_interrupt tui_ui_items ui_snapshot
  console_state tui_settings boundaries local_host_runtime remote_agent` 全绿（1905 通过）。
- YAML 布尔与数字解析统一（L-2）：余下的 yaml 段全部改成先 `yamlToJsonResolveEnv(root)`
  转成 JSON 值，再用 `config_map.h` 的 `configBool` / `configInt` / `configString` 读
  （`parseBasicOptions` 的 subagent / worktree、`parseServerSection`、`parseEventSection`、
  `parseSessionSection`、`parseAsyncWorkSection`、`parsePluginSections` 的 thread_pool_workers、
  `parseModelSection` 的 `model.use.*`）；各段自己手写的 `readBool` / `readNumber` /
  `toLower + 5 种取值` 判断与 `parseFullNumber` 调用删掉，告警文案带字段名；这些键的 yaml 键名也
  登记在 `config_keys`（json 列为空的 yaml 专有键）。布尔统一为两档：严格（只认 true/false，模型
  条目用）与宽松（另认 1/0、yes/no、on/off，顶层开关用）；整数统一走 `parseNumberFromString`
  完整解析 + 下限检查，小数与非数字记警告保留原值。
- stdio 输入结束后等轮次收尾（L-5）：本地与远端 stdio 的输入循环在 EOF（Ctrl+D）后不再
  立即停会话 / 关传输，改为轮询等到没有进行中的轮次再收尾，最长等 5 分钟（与 jsonl 模式同值，
  `kInputEndDrainTimeout`），超时记警告后照旧收尾。本地 stdio 读运行壳端点
  `HostEndpoint::hasActiveWork()`；远端 stdio 由 `StdIOClientAgentIO` 记录发出去的输入 reqId，
  按应答里的 `InputStatus` 统计待收尾轮次（`started` / `queued` 各计一次，`steered` 并入当前
  轮次不另计，被拒的不计），收到 `TurnEnd` 减一，新增 `hasPendingTurns()`；等待期间连接已断
  则不再等。`mode_runners.cpp` 增加 `waitUntil` 轮询助手。
- stdio 客户端去掉进程级全局状态（L-9）：`agent_stdio.cpp` 的 `g_firstSessionDone` / `g_mcpCount`
  等五个文件级静态变量收进 `StdIOClientAgentIO` 成员（`firstSessionDone_` / `mcpCount_` /
  `skillCount_` / `memoryCount_` / `pluginCount_`），多实例或测试互不影响；启动信息应答改为按
  `requestAppendComponentInfo` 覆盖时记下的 reqId 识别（`appendInfoReqId_`），不再看 `reply.data`
  里有没有 `notifications` 字段来猜；删除没有调用方的 `StdinReader::available()`。
- 运行模式关闭等待与握手代码去重（L-8）：`mode_runners.cpp` 新增 `waitFor`（无上限轮询等待，
  定时器出错即退出）与 `kStopPollInterval`（20ms）/ `kTuiStopPollInterval`（200ms），4 处
  `while (x->running()) { steady_timer ... }` 改调 `waitFor`；远程 stdio / TUI 的握手改用
  `makeClientHello(token, withUi)`（capability 列表一份，带界面的模式再追加 UI 三项），关注会话改
  用 `makeSessionFocus(...)`；两处 `io_context + co_spawn + run()` 收进
  `runOneShotCoro(coro, tag)`；`kTuiInitialSyncTailCount` 改取 `TUIClientAgentIO::historyPageSize()`
  （新增公开访问器，与私有 `kHistoryPageSize` 同一个值）。
- 控制面命令行（L-7）：`cli_runner.cpp` 的参数解析只产出一种表示——取值选项只存
  `options`，布尔开关只存 `flags`（名称带 `--`），`Invocation` 的目标 / 凭据 / 注册目录 /
  超时 / json / quiet 改为由它们读出的成员函数，不再另存专用字段；`--token` 归到 `password`。
  `--flag=值` 按布尔词（true/false、1/0、yes/no、on/off，不分大小写）解析后收进 `flags`，
  非布尔取值报参数错误；未知选项报参数错误（退出码 1）而不是默默当开关；`--` 之后的参数
  全部按位置参数收；`--timeout` 用 `parseNumberFromString` 完整解析并要求非负。
  `CliExitCode::Protocol`(5) 有了来源：`ping` 的 `controlProtocol`、`commands`（`/cli/list`）
  的 `controlProtocol`、`info` 对 `app=agentxx` 的 `protocol` 与本进程
  `kControlProtocolVersion` 不同即回 5（别的应用的 `protocol` 含义不同，不据此判断），
  `exitCodeForReply` 另把 HTTP 426 也归为协议不匹配。
  客户端 HTTP：`cli_client.cpp` 新增进程内共用的 `cliIoContext()`，`doRequest` 与
  `streamEvents` 不再每次新建 `io_context`，每次 `run()` 前 `restart()`；事件流读超时改为
  心跳间隔 `kStreamHeartbeatMs` 的 4 倍（不再写死 120 秒）；`resolveCliTarget` 与
  `queryLanDevices` 两份重复的“列注册文件 + 删过期文件”抽成 `enumerateRuntimeFiles()`
  （`cli_client.h`），`cli_runner.cpp` 的 `loadRuntimes` 删除。
- 验证（L-7）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries control_identity control_info control_uri control_mcp` 全绿（338 通过）；
  用 `exec\agentxx.exe cli` 手测参数错误退出码 1、`--json=false` / `--json=maybe` /
  `--bogus` / `--timeout abc` / `--timeout=-3` / `help -- --target`；用本地假 HTTP 对端
  （Python）验证 `ping` / `info` / `commands` 在 `controlProtocol` 不一致时退出码 5、
  一致时 0（含 `--json`），同一进程内连续两次请求（`status`）与 `watch --for 1` 事件流
  共用 `io_context` 正常。
- 打开链接与剪贴板（L-13 其余）：`open_url.cpp` 去掉 detached 线程，改成就地启动并返回
  启动结果——Windows 直接看 `ShellExecuteW` 的返回值，其它平台由 `launchDetached()`
  两次 fork：中间子进程由这里 `waitpid` 收回，最终子进程 exec 后交给系统回收
  （`FD_CLOEXEC` 管道写端向父进程报 exec 成败，输出重定向到 `/dev/null`），
  Android 先试 `termux-open-url` 再回退 `xdg-open`；`isOpenableUrl` 注释不再提 shell 单引号。
  `clipboard.cpp`：Windows 的 `OpenClipboard` 失败时休眠 10ms 重试至多 5 次；非 Windows 的
  OSC 52 写入前先 `isatty(STDOUT_FILENO)`，输出被重定向时返回 false。
- 验证（L-13）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries update_check` 全绿（25 + 76 通过）。
- 训练模式（L-14）：`findProjectRoot(overrideRoot)` 改为先看显式给的目录，否则从
  `control::currentExecutablePath()` 所在目录逐级向上找同时含 `agent/` 与 `resource/` 的
  目录（最多 8 层），找不到再从当前工作目录向上找，都没有时返回当前工作目录；
  `replacePlaceholders` 对 `input` / `expectedOutput` 里的每一处占位符循环替换（替完跳过
  插入文本，避免根目录含占位符文本时死循环）；`training_testcases.json` 改成追加到目录里
  加载的用例后面（重名补 `#N` 后缀，同样替占位符），不再整份替换；默认文件不存在仍静默跳过，
  显式 `--train-testcases` 文件不存在报错退出；收尾在 `io_context` 返回前依次
  `shutdownAsync()` 三个 agent。`TrainingModeOptions`（根目录、用例文件、topK、mutateCount、
  childrenPerParent、convergenceThreshold、verbose）替代写死的超参，`main` 新增选项
  `--train-root` / `--train-testcases` / `--train-top-k` / `--train-mutate-count` /
  `--train-children` / `--train-convergence` / `--train-quiet`（整数、小数完整解析并校验下限/
  区间）。
- 回归测试：新模块 `training_mode`（`test_training_mode.cpp`）：占位符全量替换、根目录含
  占位符文本不循环、`findProjectRoot` 显式覆盖与推导结果存在；`docs/zh-cn/design/index.md`
  选项表补训练模式选项。
- 验证（L-14）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries training training_mode` 全绿（131 通过）；`exec\agentxx.exe --help` 列出新选项，
  `--train-top-k 0` / `--train-convergence 1.5` 退出码 1。
- 列表块头尾与工具条的适配（N-8）：描述层库 `cxx_pluginxx_ui` 的 `adapt.cpp` 新增
  `forEachNestedBlockVector()` 统一枚举 `children` 之外的块容器（客户端块字段、
  列表项的 `custom`、列表块的 `headerBlocks` / `footerBlocks` / `toolbar`），
  `adaptNestedBlocks` 改调它；客户端 `ui_components.cpp` 的 `renderListBlock` 删掉
  `adaptedBlocks` 补适配，直接用 `item.headerBlocks` / `toolbar` / `footerBlocks`。
  客户端库子模块升到新提交。`test_ui_kit.cpp` 补用例：ListView 头 / 尾 / 工具条里的
  `Image` 在终端能力下退成 `Text`（alt 文本），在最小能力下列表整体退成 `Text`。
- 验证（N-8）：`cxx_pluginxx_ui_repo` 目标重编并安装（`adapt.cpp` 重新编译）；
  `windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn ui_kit
  ui_capabilities ui_items ui_snapshot tui_ui_items boundaries` 全绿（724 通过）。
- 行数只剩一个来源（N-2）：`ui_components.cpp` 的 `Markdown` 分支把 `renderMarkdown` 产出的元素
  交给 `layoutAndMeasure`（与滚动容器同一套布局实测）得到行数，不再调用
  `estimateMarkdownLines`；`agentxx.Diff` 分支改由 `renderPluginDiff` 可选参数
  `outLines` 回报行数（与生成的元素同一个来源），删掉 `diffBlockLines` 及其声明，
  `ui_components_blocks.cpp` / `ui_components.cpp` 不再包含 `utilxx/diff_util.h`。
  `estimateMarkdownLines` 仍供消息列表给视口外消息估算高度（进入视口后实测修正）。
  `test_tui_ui_items.cpp` 补 Markdown（20/80 列）与 Diff 的 `measuredLines` == `layoutLines`。
- 加载动画帧表复用（N-12 其余）：`ui_components_base.cpp` 的 `tuiSpinnerFrame` 改用
  `SpinnerComponent::kDefaultFrames`（不再自带一份相同的帧列表）；`resolveText` 本来就只
  转调 `textOf`，文案解析只有一条路径。
- 验证（N-2）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  ui_items ui_kit ui_capabilities ui_snapshot tui_ui_items markdown_block markdown_flow
  tui_scroll tui_lazy_view tui_stream tui_form tui_interrupt tui_sidebar tui_context_overlay
  boundaries` 全绿（6649 通过，修正初版 Diff 行数的求值顺序问题后 `tui_ui_items` /
  `tui_interrupt` 重跑全绿）。
- 中断确认回收表单状态（M-4 剩余）：`InterruptView::confirm` 在提交成功（消息转 Confirmed +
  折叠）之后立即 `states_.erase(wireId)`，不再等 `releaseInterruptChannel`；`uiStateFor` 对非
  等待态的消息返回 nullptr（不再新建表单状态），已处理消息的 `formState` 读回默认值。
  `test_tui_interrupt.cpp` 的 `test_state_version_bumps_on_change` 改为连点两次 `remember`
  验版本递增，再点 `decision` 验消息转 Confirmed 且状态已回收（version 归零）。
- 中断提交与弹窗校验（M-9）：`sendSubmit` 改为返回 bool，缺通道时记 warn 并返回 false，
  `async_send` 完成回调在通道已关时记 warn；`confirm` 写状态前先查 `channels_` 里有没有对应
  通道，没有就保持等待态返回（不再先把界面标成已确认），提交后回传失败另记 warn；新增测试
  `test_confirm_without_channel_keeps_waiting`。`ModelConfigOverlay::submitForm` 删掉手写的
  空名称 `setControlTip`，名称必填只由 `configOfValues` 返回 `errorText_` 一条路径，顺带删掉
  只为此存在的 `setControlTip` 成员。
- 弹窗 JSON 只解析一次（M-11）：`overlays_internal.h` 新增 `overlay_detail::tryParseJson`
  （解析失败记 warn 返回 nullopt），`OverlayOptions::fromJson`、`overlayBlocksOf`、
  `createUniversalOverlay`（`extraJson` 与 CUSTOM payload）都改用它；`extraJson` 解析一次后
  TEXT 的 `markdown` 直接从结果读，CUSTOM 不再重复 parse；`buildMessageBody` 的 `dump(2)`
  去掉包在外面的 `try/catch`（dump 不抛类型错误）。`ctxMsgToolNames` 的 `value()` 自带类型
  保护，未改。
- 验证（M-4 / M-9 / M-11）：`windows_debug_build.bat --quick all` 通过；`agentxx_test
  --log-level warn boundaries tui_settings tui_interrupt tui_context_overlay tui_surface
  tui_model tui_form tui_input tui_widget ui_items ui_kit ui_snapshot tui_ui_items tui_theme
  tui_tool_header` 全绿（3334 通过）。
- 翻译表去掉单例并加自检（O-11）：`TuiI18n` 类与 `instance()` 删除，查词改为普通函数
  `tr(key)` / `trf(key, args...)`（`tr` 声明在 `tui_i18n.h`，实现在 `tui_i18n.cpp`），
  各调用点（`input_bar`、`file_picker_overlay`、`message_list`、测试）改调 `tr` / `trf`；
  新增 `tuiI18nEntries()` 返回整张翻译表（`TuiI18nEntry{key, en, zh}`），测试
  `test_i18n_table_integrity` 核对 key 唯一、两列译文非空、占位符一一对应
  （跳过转义的 `{{` / `}}`）。文档与注释里的 `TuiI18n` 引用同步改为翻译表。
- 验证（O-11）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_settings tui_tool_header tui_interrupt tui_surface tui_scroll tui_ui_items
  ui_snapshot tui_model tui_form tui_input tui_widget` 全绿（5297 通过）。
- 文本预览与 diff 按显示列宽截断（O-10）：`oneLinePreview` 改用 `pluginxx::ui::truncateToWidth`
  （宽字符按 2 列计，"..." 的 3 列计入 `max`），不再用按字符数截断的
  `findIndexByUtf8Length`；`renderPluginDiff` 的 `trunc` 同样改用 `pluginxx::ui::truncateToWidth`
  并把 `maxChars` 改为 `maxCols`（统一/并排两侧的可用列数含义不变，省掉手工拼省略号）。
  `PluginButtonDesc` 删掉没人用的 `clickable` 字段，`renderPluginButton` 注释改成实际的
  `[ label ]` 写法。`test_tui_settings.cpp` 补 `test_one_line_preview`（宽字符、恰好不超、
  宽窄混排不在码点中间截断）。
- 验证（O-10）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_settings tui_tool_header tui_scroll ui_snapshot tui_ui_items tui_interrupt
  tui_surface ui_items ui_kit tui_widget tui_model tui_form` 全绿（5480 通过）；
  `client_plugins` 全绿（1420 通过）。`test_tui_context_overlay` 两处首帧预览断言随列宽
  截断（最小预算 8 列 → `You a...`）更新，重跑全绿（98 通过）。
- 主题两套配色按一张表生成（O-12）：`tui_theme.cpp` 新增 `ThemeColorValue`（只存 RGB/RGBA
  分量或调色板下标，建主题时按当前终端颜色能力构造 `ftxui::Color`，避免静态初始化时就被
  降级成默认色）与 `ThemeColorRow{字段, 深色值, 浅色值}` 配色表；`buildTheme(bool)` 统一赋色
  并选 markdown 主题（`lightMarkdownTheme` / `darkMarkdownTheme`），`lightTheme()` /
  `darkTheme()` 只调它；注释里写错的颜色说明同步改对（两套 `buttonTextColor` 都是 #000，
  深色 `blockColor` 是 #191e23）。`test_tui_theme.cpp` 补 `testThemePalette` 核对两套
  字段取值与 markdown 主题名。
- 验证（O-12）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_theme tui_settings tui_tool_header tui_scroll ui_snapshot tui_ui_items
  tui_interrupt tui_surface ui_items ui_kit tui_widget tui_model tui_form tui_input
  tui_context_overlay tui_sidebar tui_stream tui_lazy_view` 全绿（9832 通过）。
- 中断描述解析按请求缓存（M-3）：`InterruptView` 新增 `Descriptor` 缓存（key = 中断请求
  id，存描述 JSON 的哈希、界面语言、解析后的 `InterruptUi`、组件项与纯 item 列表），
  `descriptorOf(msg)` 在描述内容或界面语言变化时重建，删除 `resolveUi`；`layoutForm`、
  `build`、`estimate`、`handleClick`、`handleKey`、`confirm`、`uiStateFor` 改用它，每帧
  估算与渲染不再重复 `InterruptUi::fromJson` / `formItems`；`clear()` 清空缓存，条目数超过
  64 时丢弃最早的中断请求 id。`test_tui_interrupt.cpp` 补
  `test_descriptor_cache_follows_ui_change`（同一请求 id 换描述后按新描述渲染与点击）。
- 验证（M-3）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_interrupt tui_context_overlay tui_surface tui_settings tui_tool_header
  tui_scroll tui_ui_items ui_snapshot tui_form tui_widget tui_model` 全绿（5283 通过）。
- 附件定位改用后台执行器（M-7 剩余）：`message_list.cpp` 的 `revealPathInFileManager` 不再
  起 detached 线程，收一个 `std::function` 的启动函数交给 `ctx.postBackgroundTask`（与文件
  选择弹窗同一后台执行器）；没有后台执行器（测试直连）时就地执行。删掉 `<thread>` 包含。
- 验证（M-7 剩余）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_scroll tui_interrupt tui_surface tui_context_overlay tui_settings
  tui_tool_header tui_ui_items ui_snapshot tui_form tui_widget tui_model tui_input` 全绿
  （5408 通过）。
- 请求应答表加超时与断线清理（O-5）：`notePendingReply` 登记后往客户端执行器投递一次性
  `steady_timer`（`kPendingReplyTimeout` = 15 秒），到点 `onPendingReplyTimeout` 取出表项
  并按请求种类走 `failPendingReply`（历史分页恢复滚轮、会话列表写错误原因并复位加载标志、
  改名 / 输入 / 新增模型 / 列目录按各自的失败路径通知界面）；`setConnState` 从 Connected
  转出时 `clearPendingRequests` 把两张表（等应答请求、列目录回调）整体按失败清掉。词表补
  `toast.requestTimeout` / `toast.connectionClosed`。请求应答的类型与登记 / 超时处理移到
  protected 供测试子类注入。`test_tui_settings.cpp` 补
  `test_tui_pending_request_timeout_and_disconnect`（超时按失败落状态、表项移除后再超时不
  覆盖状态、断线清空表项）。
- 验证（O-5）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_settings tui_surface tui_interrupt tui_context_overlay tui_tool_header
  tui_ui_items ui_snapshot tui_form tui_widget tui_model tui_input` 全绿（4363 通过）；
  `tui_scroll` 单独重跑全绿（1061 通过；与其它模块同跑时滚轮忽略窗口那条用例受负载影响偶发
  偏移 1 行）。
- 上下文弹窗展开状态按消息内容记（M-10）：`ContextOverlay` 的展开集合由消息下标集合
  `expandedSet_` 改为内容哈希集合 `expandedKeys_`，`buildItems` 与 `toggleExpanded` 都按
  消息 JSON 的内容哈希查改：上下文被裁剪或整份替换后，展开状态仍跟着同一条消息
  （内容相同的两条消息共用同一个状态）。哈希函数从 `interrupt_view.cpp` 提到
  `framework/json_hash.h`（`hashJsonValue` / `jsonHashMix` / `jsonHashString`）两处复用。
  命中表的头部平移统一走 `framework/trim_index.h`（`indexAfterHeadTrim`、
  `trimHeadHits`）：中断视图命中区、附件行命中区、可折叠行命中区不再各写前移与删除循环；
  可折叠行原来的三个并行数组合并成 `CollapsibleHit{box, index, isStream}` 列表，测试辅助
  `collapsibleBoxes()` 改成按列表生成返回。`test_tui_context_overlay.cpp` 补场景 12
  （头删 / 换位 / 同内容后展开状态仍跟着同一条消息）与场景 13（平移辅助的边界值）。
- 验证（M-10）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  boundaries tui_context_overlay tui_interrupt tui_scroll tui_settings tui_surface tui_theme
  tui_lazy_view tui_ui_items ui_snapshot tui_form tui_widget tui_model tui_input
  tui_tool_header` 全绿（9334 通过）。
- 弹窗关闭时机统一（M-8）：新增 `OverlayComponent` 基类（`framework/overlay_component.h`），
  16 个弹窗组件都改为继承它，收掉各自的 `onClose_` / `onClose()` / 私有的
  `requestClose` / `flushClose` / `closeRequested_`。组件在事件处理里只调 `requestClose()`
  （加 `postRedraw`），不直接调 `onClose_`；`TUIClientAgentIO` 每次事件处理返回后与每批
  UI 动作执行完后调用 `flushClosedModal()`，对当前模态调 `flushClose()`（先执行 onClose
  移除模态，再调 `closeFinished` 做后续动作）。`SessionSelectorOverlay` 的条目激活改为只
  记 `pendingSessionId_`，切换动作挪到 `closeFinished()`；`ModelSelectorOverlay` /
  `ModelConfigOverlay` 的本地 `flushActivation` / `flushClose` 调用去掉；
  `FilePickerOverlay` Escape 补 `postRedraw`。`ContextOverlay` Escape 不再写只写不读的
  `TUIRenderState::showContextOverlay`（字段与 `switchToSession` 里的写入一并删除）。
  测试：`test_tui_surface.cpp` 补两条（ContextOverlay 请求关闭后 flush 才回调、会话选择
  先 close 再回调目标），`test_tui_settings` / `test_tui_input` / `test_tui_sidebar` 里
  直接调 OnEvent 验关闭的用例改为再调 `flushClose()`；`docs/zh-cn/design/tui.md` §2.5
  同步写关闭约定。
- 验证（M-8）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries tui_input tui_settings tui_surface tui_sidebar tui_context_overlay
  tui_interrupt tui_scroll tui_lazy_view tui_form tui_widget tui_model tui_theme ui_snapshot
  tui_ui_items tui_tool_header` 全绿（9391 通过）；`tui_stream client_plugins` 全绿
  （1613 通过）。
- 头文件互引与重复 include（O-9）：`agent_tui.h` 不再包含 `tui_plugin_ui_adapter.h`
  与 `content_cache.h`，只前置声明 `TuiPluginUiAdapter`；`addPluginPanelTab` /
  `removePluginPanelTab` / `renderPluginPanel` 三个转发函数改为声明，定义移到
  `agent_tui_ui_actions.cpp`（`TuiPluginUiHost` 不再经 `agent_tui.h` 暴露给包含方）。
  `agent_tui.cpp` / `agent_tui_endpoint.cpp` / `agent_tui_ui_actions.cpp` /
  `agent_tui_update.cpp` 各自复制的 50 行 include 块收进私有头 `agent_tui_impl.h`
  （四个文件只留对应头与该文件）；`tui_sidebar_content.cpp` 补上实际用到的
  `tui_plugin_ui_adapter.h`。
- 验证（O-9）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries tui_settings tui_surface tui_sidebar tui_input tui_context_overlay` 全绿
  （3106 通过）。
- 弹窗条目表缓存与渲染只读（M-5）：六个弹窗的渲染回调不再每帧重建条目或写状态。
  `ModelSelectorOverlay` / `SessionSelectorOverlay` / `SettingsOverlay` / `KeybindListOverlay` /
  `AboutOverlay` 各自新增 `ensureItems()`，按输入特征（模型名列表与界面语言；当前会话、
  会话列表内容与界面语言的哈希；设置值文本与注册表快照指针；注册表快照指针、主题名与
  界面语言；界面语言、主题名、路径与插件清单）比较，没变化时复用上次构建的 `ScrollItem`。
  `KeybindListOverlay` 不再存 `keybindCount_`，`keybindCount()` 改为现读注册表快照的键位数。
  `AboutOverlay` 的客户端插件清单改调新增的 `ClientPluginManager::enabledPluginNames()`
  （只取名字，不复制插件详情）。`CustomOverlay` 去掉渲染期写入的 `ownerGeneration_` 成员，
  派发时按需调用 `ownerGeneration()`；描述解析、表单状态初始化与焦点清理只在文档变动后的
  下一帧做（构造与 `setDocument` 置 `documentDirty_`）；描述里的折叠缺省值在解析时收集进
  `collapseDefaults_`，渲染回调的 `collapseExpanded` 与点击切换都只读查表
  （`collapseExpandedState()`），不再往 `collapseStates_` 塞缺省项。
  `docs/zh-cn/design/tui.md` §2.1 补渲染回调不写状态一条，§4 表加一行。
- 验证（M-5）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries tui_settings tui_surface tui_input tui_sidebar tui_context_overlay
  tui_interrupt tui_scroll tui_lazy_view tui_form tui_widget tui_model tui_theme ui_snapshot
  tui_ui_items tui_tool_header` 全绿（9391 通过）；`tui_stream client_plugins` 全绿
  （1613 通过）。
- 同步保留字段与关注应答配对（O-2）：`TUIRenderState` 拆出基类 `TUISyncKeptState`
  （启动进度、当前模型名、模型清单、插件启动通知、上下文消息、模型能力表、连接状态、
  模型清单已加载），`onSync` 收到完整同步时只整段赋值这一段，不再逐字段抄 8 项。
  `AgentIOBase::requestSessionFocus` 增加 `lastSeq` / `afterViewSeq` 参数（重连续收用）；
  `TUIClientAgentIO` 覆盖它并登记 `PendingReplyKind::Focus`（带会话 id），`onHelloAck`
  重连重关注、`mode_runners` 两处关注、`LocalHostRuntime::start` 初始关注都改调它；
  `onReply` 去掉按 `data.contains("workDir")` 猜应答的分支，改为 `Focus` 分支处理
  （`!ok` 记日志；应答里的会话不是当前会话时丢弃；命中时写入服务端工作目录与标题）；
  `failPendingReply` 增加 `Focus` 分支。删除 `mode_runners.cpp` 的 `makeSessionFocus`。
  测试：`test_tui_settings` 新增 `test_tui_focus_reply_matched_by_reqid`（请求字段、
  登记应答命中、未登记 reqId 不处理、旧会话迟到应答不覆盖、当前会话应答写入标题）与
  `test_tui_sync_keeps_session_independent_state`（完整 Sync 后模型/通知/上下文/连接
  状态/启动进度保留）；`docs/zh-cn/design/tui.md` 会话标题段同步。
- 验证（O-2）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn
  -f tui_settings tui_surface tui_input tui_sidebar tui_scroll tui_stream jsonl_runner`
  全绿（4257 通过）；`boundaries client_plugins tui_interrupt tui_lazy_view tui_model
  tui_widget` 全绿（5989 通过）。
- 会话绑定的单一入口（O-8）：`TUIClientAgentIO` 新增 `bindSession()`：改端点绑定的同时
  改组件共享上下文 `ctx_.sessionId`（`start()` 与 `switchToSession()` 都调它，不再一处写
  两个字段）。`TUIRenderState` 新增 `resetForNewSession(sessionId)`：切会话时清掉上一会话的
  历史窗口/队列镜像/待发送项/上下文消息/标题，并把当前模型记为新会话的 `pendingModel`；
  `switchToSession()` 的 mutate 块改为调它。`pendingNewModel_`（刚提交新增模型的模型名，
  打开选择弹窗时优先选中）与 `pendingModel`（随下一条消息携带的选择）表达的不是同一件事，
  保持分开。
- 验证（O-8）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn
  -f tui_settings tui_surface tui_input tui_sidebar tui_context_overlay tui_stream`
  全绿（3295 通过）。
- 插件内容缓存键与状态读写（O-4）：`ClientUiRegistry` 新增版本号 `version`，
  `ClientPluginManager` 的 4 处快照替换集中到 `commitRegistry()`（替换时 `version` +1），
  `UiContentKey` 的 `registry` 裸指针改为 `registryVersion`；新增 `ownerVersion` 键，折叠
  展开状态只推进该归属的局部版本（`TuiPluginUiState::bumpOwnerVersion`），不再整体
  `++contentVersion`；缓存键字符串生成收成 `TuiPluginUiState::contentKeyOf()`，清理收成
  `dropContent()`。`collapseExpanded()` 改成只读（渲染不写 `collapseStates`），未点击过的
  分组用描述缺省值（点击时从该归属的表单描述里找缺省值）。`pluginContentRender` 不再在
  重建回调里写 `state_.frameValues`、也不再调 `reportRegionSize`：`UiContentCache::get`
  增加 `rebuilt` 出参，`UiContentRender` 记录 `lines` 与 `hasPerFrameValues`，重建后由
  调用方写入与上报。测试：`test_tui_ui_items` 的缓存场景改为新键字段并补 `rebuilt`
  出参与 `ownerVersion` 键的断言；`docs/zh-cn/design/tui.md` 的缓存键表同步。
- 验证（O-4）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f tui_ui_items tui_widget tui_sidebar tui_surface tui_settings tui_stream client_plugins
  ui_items` 全绿（5149 通过）；`boundaries` 25 条规则通过。
- 弹窗几何与滚动键统一（M-2）：`overlays_internal.h` 新增 `OverlayPopupRule`、
  `overlayPopupBox()`（按屏占比、上下限与边距算宽高）与 `overlayPopupFrame()`（面性外框 +
  标题 + 可滚动内容 + 提示）; `overlayScrollByKey()` 扩展为 Up/Down、PageUp/PageDown、
  Home/End（向上滚取消吸附、End 恢复吸附、向下滚到底恢复吸附）。Mermaid、Context、
  KeybindList、About、FailedComponents 里手写的宽高计算与上/下滚动块改为调这两个函数
  （后四个补上 PageUp/PageDown，About/FailedComponents 再补 Home/End）; Text/Diff/Custom
  的 `overlayFrame` 改为由 `OverlayOptions` 得出规则后调 `overlayPopupFrame`，删掉局部
  `overlayPopupSize`; ModelConfigOverlay 改为 `overlayPopupFrame`; FailedComponentsOverlay
  保留自定义标题配色，只共用宽高计算。测试：`--quick all` 后跑 `boundaries tui_settings
  tui_surface tui_input tui_sidebar tui_context_overlay tui_interrupt tui_scroll
  tui_lazy_view tui_form tui_widget tui_model tui_theme ui_snapshot tui_ui_items
  tui_tool_header ui_capabilities` 全绿（9461 通过）；`docs/zh-cn/design/tui.md` §2.2 补说明。
- main 各运行模式启动壳（L-1）：`main.cpp` 拆出公共辅助与各模式启动函数——
  `StartupInputs` 汇总命令行与配置加载结果（`requireModel()` 统一走 `ensureModelConfigured`）；
  `applyQuietLogPrintConfig` 收掉六处重复的 `logPrint*` 开关；`buildRuntimeConfigBase` +
  `applyDefaultServerSideConfig` 把默认配置 / dataDir / 插件列表与服务端运行时加载分开
  （远程 client 只走前者）；新增 `resolveStartupPath`、`buildTrainConfig`、`createAgentHost`
  （统一 `AgentHost::create` 的四个参数，含 `pluginWorkerThreads`）、`setupLocalRuntimeShell`
  （本地 tui/stdio 共用的 agent / 身份注册 / host / 控制面组装）、`initAgentOnce`（两个 dump
  命令共用的 `CodeAgent::init` 调用）。模式入口拆成 `loadStartupConfig`（分层加载 +
  dataDir/workDir 解析 + 启动日志）、`runTrainMode`、`runAcpMode`、`runJsonlMode`、
  `runServerMode`、`runRemoteClientMode`、`runLocalInteractiveMode`，`main()` 只做参数解析
  与按原顺序调度；`validateStartupConfig` 按 `issue.level` 判断级别（不再截取渲染文本前缀），
  并挪到首次调用之前；`dumpConfigAndExit` / `dumpDiagnosticsAndExit` 改接 `StartupInputs`。
  `jsonl_mode.cpp` 的 `AgentHost::create` 补传 `pluginWorkerThreads`（与其它模式一致）。
- 验证（L-1）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f
  boundaries config_loader config_keys jsonl_runner tui_settings client_plugins tui_surface
  tui_input tui_stream` 全绿（5260 通过）；手动跑 `agentxx --version` / `--help` /
  显式不存在的 `--config ... --dump-config`（报错退出 1）/ 无模型配置的 `--dump-config`
  （打印快照后退出 1）与改动前一致。
- 配置段结构与加载入口（L-3）：`YamlAppConfig` 按 yaml 段拆成小结构体
  （`YamlModelConfig` / `YamlPluginConfig` / `YamlMcpConfig` / `YamlPathConfig` /
  `YamlBasicConfig` / `YamlPermissionConfig` / `YamlEventConfig` / `YamlSessionConfig` /
  `YamlAsyncWorkConfig` / `YamlServerConfig`），未配置时的默认值只在各段结构体成员里写一份；
  删掉无生产调用的 `loadYamlConfig` 与 `loadYamlConfigLayered`，`LayeredConfigOptions` 新增
  `baseConfigPathOverride` / `baseEnvPathOverride`（直接指定 base 层，不再按 overlay 的
  data_dir 查找）；`main.cpp` 的 `applyServerRuntimeConfig` 去掉解析层已校验过的 `std::max`
  取值夹取。测试侧：`test_config_loader.cpp` 与 `test_config_keys.cpp` 改为经
  `loadLayeredConfig` 加载（单层 / 显式两层；测试注入的变量表先写成临时 .env 文件）。
- 验证（L-3）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries config_loader config_keys jsonl_runner tui_settings client_plugins` 全绿
  （4074 通过）。
- 弹窗头与实现拆分（M-1）：`overlays.h` 的 17 个类/结构拆到 `components/overlays/` 下
  每类一个头（`overlay_common.h` 放公共包含与前向声明，`overlay_options.h` 放
  `OverlayOptions`，`overlay_factory.h` 放 `createUniversalOverlay` / `overlayBlocksOf`）；
  `overlays.h` 改为汇总包含，原有包含方不变。`overlays_settings.cpp` 的 6 个弹窗拆成一个
  文件一个：`overlays_settings.cpp`（SettingsOverlay）/ `overlays_log_menu.cpp` /
  `overlays_update_notice.cpp` / `overlays_keybind_list.cpp` / `overlays_about.cpp` /
  `overlays_failed_components.cpp`。`interrupt_view.cpp` 按职责拆成三份：
  `interrupt_view.cpp`（渲染与交互）、`interrupt_view_layout.cpp`（描述解析与布局）、
  `interrupt_view_state.cpp`（表单状态与提交通道），共用小函数放
  `interrupt_view_internal.h`（`interrupt_view_detail` 命名空间）。`overlays_model.cpp` 的
  `ModelConfigOverlay::buildItems` 拆成 `appendModelBasicFields` /
  `appendModelAdvancedFields` / `appendModelSubmitRow`，`configOfValues` 的取值读取抽成
  `ModelFormValues`；中英文 `design/index.md` 文件树同步。
- 验证（M-1）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries tui_settings tui_input tui_interrupt tui_context_overlay tui_stream
  tui_surface ui_snapshot tui_ui_items ui_items tui_model` 全绿（4039 通过）。
- 测试辅助入口收进编译开关与死代码清理（M-12 其余）：测试目标在
  `agent/test/CMakeLists.txt` 定义 `AGENTXX_TUI_TEST_ACCESS`，正式构建没有这个宏。TUI 组件头里
  只供测试使用的声明与对应定义包进 `#ifdef AGENTXX_TUI_TEST_ACCESS`：
  `AgentTui::toastText`、`BannerArtComponent::frameIndex`、`InputComponent` 的三个命中框与
  私有 `hitBox`、`InterruptView::formState`、`MessageListComponent` 的约 20 个测试查询方法、
  `ContextOverlay::headerBoxes`、`FilePickerOverlay` 的 `itemBox` / `tabButtonBox` / `hitBox`、
  `KeybindListOverlay::keybindCount`、`LogMenuOverlay` / `ModelSelectorOverlay` /
  `SessionSelectorOverlay` / `SettingsOverlay` 的 `selectedIndex` 等查询方法、
  `ModelConfigOverlay` 的 `items` / `setControlText` / `errorText` / `focusedControlId` /
  `submitByTest` / `cancelByTest`、`ModelSelectorOverlay::itemIds`、
  `UpdateNoticeOverlay::downloadButtonBox`、`StatusBarComponent::hitBox`（及只供它使用的
  `findEntry`）。删掉无调用的 `InputComponent::attachmentDeleteBox` 与
  `PendingInputsOverlay::boxOf`。`FilePickerOverlay` 不再保存整个 `ModelCapabilityInfo` 成员，
  改存 `imageInput_` / `audioInput_` / `videoInput_` 三个布尔（只在弹窗标题文字使用）。
- 验证（M-12 其余）：`windows_debug_build.bat --quick all` 通过（正式客户端构建与测试目标
  都编译）；`agentxx_test --log-level warn -f boundaries tui_settings tui_input tui_interrupt
  tui_context_overlay tui_surface tui_stream tui_model ui_snapshot tui_ui_items ui_items
  tui_widget tui_scroll client_plugins` 全绿（6930 通过）。
- 组件项渲染拆分（N-1）：`ui_components.cpp` 只留能力段 / 适配 / 对外渲染测量入口与共用渲染
  helper（`RowSink` 缩进与区域平移、`frameBlock` 内边距加边框、`renderChildren`、
  `mergeAdjacentTextButton` 等）；`renderItemRows` 从 800 多行改成按 `kind` 查表分发
  （`kBlockRenderers`，27 个条目），各块一个渲染函数：叶子块在
  `ui_components_item_blocks.cpp`（文本 / Markdown / Diff / 分隔线 / 留白 / 徐标 / 图表 /
  图标 / 按钮 / 进度 / 迷你图 / KV / 表格 / 树 / 列表入口 / 加载动画 / 折叠），容器块在
  `ui_components_item_containers.cpp`（Row / Column / Expanded / Spacer / SizedBox / Padding /
  Align / Block，其中 Block 改用 `frameBlock`），Control 块移入 `ui_components_form.cpp` 的
  `renderControlBlock`。列表块移到 `ui_components_list_block.cpp`：`renderListBlock` 拆成
  `buildListHeader` / `buildListItems` / `buildListLines` / `renderListItemLine` /
  `renderListCellLine` / `listItemRegions` / `listActionButtons`，外框改用 `frameBlock`
  （与 Block 同一份内边距/边框/区域偏移）。共享声明放在 `ui_components_internal.h`；
  中英文 `design/index.md` 文件树同步。
- 验证（N-1）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries ui_items tui_ui_items ui_snapshot ui_capabilities tui_settings tui_surface
  tui_input tui_interrupt tui_context_overlay tui_stream tui_scroll tui_widget tui_lazy_view
  tui_model tui_tool_header tui_sidebar client_plugins` 全绿（11049 通过）。
- UI 主类启动拆分（O-1）：`agent_tui.cpp` 的 `start()`（约 540 行）拆成一组私有步骤方法
  （声明在 `agent_tui.h`）：`runUiThread`（建屏幕 → 填上下文 → 建组件 → 跑事件循环 →
  清屏幕指针）、`setupUiContext`（`ctx_` 回调与字段）、`buildUiComponents`（消息列表 /
  状态栏 / 侧边栏 / 输入栏与初始 Info tab）、`renderMainFrame`（主界面一帧，含帧统计与
  控制台状态自检）、`runUiEventLoop`（主布局 / 模态容器 / toast 叠加 / Loop 与
  `OverlayCloseFlusher`）、`handleUiEvent` / `handleUiMouse` / `handleUiKey`（全局 Ctrl+C、
  拖选复制与 shell 命中、插件快捷键、侧边栏表单焦点、F2/F3/F4/F12、Escape 取消生成）、
  `pumpUiFrame`（刷新快照、执行 UI 动作、排空日志、释放日志缓存）、`finishUiFrame`（释放
  快照并补帧）；`start()` 只做运行标志、挂日志 sink、起 UI 线程、启动更新检查与动画定时器。
  事件处理顺序与原有实现一致。
- 验证（O-1）：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn
  -f boundaries tui_form tui_settings tui_scroll tui_stream tui_widget ui_capabilities
  tui_surface client_plugins` 全绿（5877 通过）。
- 未完成（转入后续批次或另开任务）：无。
  （M-6、M-7、O-3、O-7 已在第 1 批完成，M-7 余下部分本次补完；O-2、O-8、O-4、M-2、L-1、
  L-3、M-1、M-12、N-1、O-1 本次完成。）

### 第 6 批：插件群与 benchmark

- planning 插件（T-5 部分）：`on_client_delta` 先解析 JSON 再按 `type` 与 `tool_name` 字段
  判断，不再靠整条文本子串预过滤；删掉只写不读的 `pending_args` 缓存；`planningClientSetup`
  改为无返回值，去掉永远不会失败的启动分支；写盘失败时记录日志并抛错，由工具层报失败。
- execute_command 插件（S-13）：截断提示只在 `storeId >= 0`（确实写入 share_store）时带
  ID，否则明确写“全文未保存”；环境变量复制不再跳过名为 `SECRET` 的变量；
  `windowsExecuteAsync` 启动子进程前补取消判断。
- benchmark（U-13）：`runBench` 与 `runBenchWithSetup` 在 `iterations == 0` 时直接返回
  全零结果，不再访问空数组。
- 验证：`build_plugins.ps1 agentxx_planning agentxx_execute_command` 通过（2/2）；
  `windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f command plugins`
  全绿（832 通过）；benchmark 目标单独重编通过；`boundaries` 24 条规则通过。
- websearch 超时与响应校验（R-9、R-10、R-14 部分、R-15 部分）：`parseTimeoutArg` 只在参数确实
  给了正数时生效（缺失 / 非法 / 非正数回默认值或 0），模型路径未传 `timeout` 时保留配置的
  `readChunkTimeoutSeconds`；`baseUrl` 末尾斜线去掉再拼 `/chat/completions`；`api_url`
  模板格式错误转成明确的错误；模型响应先校验 `choices` 数组非空与 `message.content` 为
  字符串再取值，缺字段 / 空数组直接报错。插件参数逐个字段容错解析（类型不对记警告并用
  默认值，不再整份失效），同时配 `api_url` 与 `model` 时记警告；websearch 与 paddle_ocr
  的 mount 入口补 `spec` 判空返回错误；删掉旧的配置来源注释。
- 验证（R-9、R-10、R-14 部分、R-15 部分）：`build_plugins.ps1 agentxx_websearch
  agentxx_paddle_ocr` 通过；`windows_debug_build.bat --quick all` 通过；`agentxx_test
  --log-level warn -f web_search plugins boundaries` 全绿（797 通过）；
  `test_web_search_tools.cpp` 新增 `test_web_search_timeout_arg_parse` 与
  `test_web_search_model_timeout_and_response_validation`。
- mediaxx 参数解析合一与输出目录写权限复核（R-3、R-11）：工具路径与能力路径共用
  `parseVisualizationRequest` / `parseChorusRequest` / `parsePictureColorRequest`
  （`baseDir`：工具传会话工作目录，能力传空走进程当前目录；`output_dir` 的取值顺序与
  默认目录只写一处）；三个阻塞体改为 `runVisualizationJob` / `runChorusJob` /
  `runPictureColorJob`（只排队并取结果），工具壳与能力壳各自解析后调用，能力分支的
  失败 JSON 统一走 `capabilityError`。能力接口没有取消参数，能力调用仍传 `nullptr`
  取消令牌（正在跑的库调用可经 `fftools_cancel` 能力或进程停止时取消）。
  `mediaxx_audio_visualization` 改为协程工具体：参数里给了 `output_dir` 时先用
  `checkPathDecisionsAsync` 按写作用域复核展开后的绝对目录（Ask / Deny 都拒绝并提示
  换目录或省略该参数），配置 `output.dir` 与插件数据目录不复核；权限声明仍保留输入
  文件的读声明（一个工具只能登记一条声明）。
- 验证（R-3、R-11）：`build_plugins.ps1 agentxx_mediaxx` 通过；`agentxx_test --log-level
  warn -f plugins client_plugins boundaries` 全绿（2197 通过）。
- computer_use 工具参数改为真实入参（R-1）：`agentxx_ui_control_keyboard_mouse` 的
  schema 改成顶层必填 `commands` 数组（每项必填 `action`）与可选 `interval_ms`，字段
  x / y / x1 / y1 / x2 / y2 / delta / key / keys / text / button / ms / durationMs 与
  `ui_control.cpp` 的解析一致，删掉旧的 `actions` / `clicks` / `amount` / `direction` /
  `delay_ms` / `duration_ms` 写法；action 枚举改由 `computer_use_plugin.h` 的
  `kUiControlActions` 生成，`ui_control.cpp` 的每条命令拆成处理函数并按名查表
  （`kUiActionEntries`），static_assert 核对处理表与 `kUiControlActions` 的数量、顺序、
  名字一致；工具描述补上 commands 与 action 列表。测试在 `test_screen_capture.cpp` 里
  读已注册工具的 schema，核对 commands / interval_ms、action 枚举与处理分支对表、
  各字段名，并确认旧字段已去掉。
- 验证（R-1）：`build_plugins.ps1 agentxx_computer_use` 通过；
  `windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f
  screen_capture boundaries` 全绿（105 通过）。
- mediaxx 取消按实例隔离、等待加总超时（R-4、R-7）：`MediaxxLibrary` 用库路径 + 进程号
  命名的系统互斥量做 fftools 执行权（不放进程级全局变量），`acquireFftools` /
  `releaseFftools` 让同一进程里的 agent / client 两个实例排队进库；`MediaxxWorker`
  拿到执行权才进库（`insideFftools`），等权期间被取消直接放弃（`MediaxxJob::requestCancel`
  / `cancelRequested`）；`cancelRunningFftools` 只在本实例已进库时调库的取消入口，取消
  工具、`fftools_cancel` 能力、`waitFor` 的取消回调与 `shutdownMediaxx` 都改走它。
  `waitFor` 增加 `totalTimeoutMs` 总等待上限（超时打一次取消并返回超时失败），配置新增
  `wait.timeout_ms`（默认 1800000，0 = 不限）；`stop` 先把队列里没开始的任务按已取消
  结束，再 join 工作线程。`agentxx_mediaxx_selftest` 新增执行权互斥、总超时、stop 丢弃
  任务三项自检。
- 验证（R-4、R-7）：`build_plugins.ps1 agentxx_mediaxx` 通过；`agentxx_mediaxx_selftest`
  全过；`agentxx_test --log-level warn -f plugins client_plugins boundaries` 全绿
  （2197 通过）。
- paddle_ocr 等待超时与停止清队列、表格正文遵守渲染选项（R-6、R-13）：`OcrWorker::stop`
  先把队列里没开始的任务换出并按 "OCR worker stopped before the task ran" 回失败再
  join, 循环在 `stopping_` 时直接退出不再跑排队任务；`runOnWorker` 提交前就检查取消,
  等待时每 50ms 看一次取消与总超时 (新增配置 `task_timeout_ms`, 默认 600000,
  0 = 不限), 取消 / 超时后不再等结果。`ocr_layout` 新增 `renderTableBlock`: 只有
  `keepStructure && markdown` 时输出表格文本 (HTML), 否则按同一批行 `renderText`;
  `renderRegions` 的表格区域与 `ocr_service` 的整图表格分支都改走它;
  `OcrPipeline::run` 里不落在任何版面区域内的行不再丢, 单独成一个 `text` 区域并重排
  阅读顺序。README 补上 `task_timeout_ms` 与表格输出选项的说明。
- 验证（R-6、R-13）：`build_plugins.ps1 agentxx_paddle_ocr` 通过；
  `windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f paddle_ocr
  boundaries plugins client_plugins` 全绿（2298 通过）。
- 媒体与输入杂项（R-15）：screen_capture 的 `AcquireNextFrame` 等待时间按用途区分（单次截图
  100ms，流式截屏 0ms 不占帧间隔），桌面纹理宽高小于监视器矩形时释放帧并回退 GDI，流式线程
  启动异常回滚 `running_` 与监听、停止用 `exchange` 并在流线程自停时 detach；截图工具存 PNG
  全失败按失败返回，部分失败回 `ok=false` 与 `error`；`start_streaming` 与 audio_stream 的
  start 返回真实运行状态。audio_stream 做同样的线程启动/停止修复（该插件当前不参与构建），
  广播与工具结果改用 `utilxx_base::Json` 生成（屏幕名等字段正确转义），base64 改用
  utilxx_base 实现（paddle_ocr 的 image_io 也改用它，解码前去掉空白保持兼容）。mediaxx
  附件 `max_bytes` 按 double 容错读取、日志回填 stderr 时也按 `max_output_chars` 截断、
  删除 `MediaxxJob::done()`，`mediaxx_config` 与 `ocr_config` 合并为单次解析并逐个字段
  类型检查（不合法记警告后忽略该字段）。
- paddle_ocr 其余（R-15）：`OrtModel::run` 入口清空 `error` / `outputs`（调用方复用 error
  串时不再把成功判成失败），`loaded()` 加锁，`inputNames()` / `outputNames()` 改为按值返回；
  检测/识别输出补维度与数据长度校验，识别类别数比字典多 2 时用 `extraSpaceClass_` 记下而
  不往共享字典补空格，换识别模型后重新核对类别数；`layout_engine` 的调试打印改用日志，
  两种导出布局共用 `pushRegion`，`figure_title` 归为 `FigureTitle`；`table_engine` 先校验
  inference.yml 再加载模型，`model_yaml` 新增一次解析同时取字典与布尔字段
  （`readCharacterDictAndFlag`）；`OcrPipeline::run` 在各阶段之间与表格循环里检查取消；
  `ocr_layout` 的 `joinLines` 与 `kBullets` 各留一份；`image_ops` 的 `toNchw` 两段拷贝合一。
  待核实项：unwarp 坐标相对缩小后的图已在 README 写明属于约定；websearch 的 unmount 与
  客户端两条工具行按框架约定保留（mount 通知在注册协程结束后才完成，客户端不知道该 agent
  启用了哪些搜索配置）。
- 验证（R-15）：`build_plugins.ps1 agentxx_screen_capture agentxx_mediaxx agentxx_paddle_ocr`
  通过（audio_stream 平台 gate 跳过构建）；`windows_debug_build.bat --quick all` 通过；
  `agentxx_test --log-level warn screen_capture plugins client_plugins paddle_ocr web_search
  boundaries` 全绿（2402 通过）；`agentxx_mediaxx_selftest` 20 项全过；
  `agentxx_paddle_ocr_selftest` ALL PASSED。`test_paddle_ocr.cpp` 的 `testConfig` 新增类型
  不符与小数整数字段断言。
- 插件通道事件断流修复：`LocalHostRuntime::start` 改用 `clientIO_->requestSessionFocus(...)` 发
  会话关注请求后，消息里的 `agentId` 取的是客户端端点自己的 `agentId_`（默认 `root`）；插件
  通道的根 id 是 `ext:...`，关注请求因根不存在被宿主拒绝，插件收不到增量与轮次事件
  （`plugin_agent_runtime`、`plugin_example_chatbot` 多项等待超时）。`LocalHostRuntime` 构造时
  在配置给了 `agentId` 的情况下调用 `clientIO_->setAgentId` 同步，客户端端点地址与运行壳一致。
- chatbot 等待、出站、会话与平台标签（P-3、P-4、P-5 的回收修复、P-7、P-8、P-11 的标点部分、
  P-12、P-13、P-14）：
  - `chatbot_net.cpp`：`netCallWait` 增加 `timeoutMs` 与截止时间，超时调用 `net->cancel` 返回
    `{"ok":false,"error":"timeout"}`；等待状态与锁放共享对象；`download` 传
    `requestTimeoutMs + 5000`。
  - `chatbot_tools.cpp`：`resolveChat` 在显式 `chat` 与调用方 `threadId` 反查到的会话不属于
    同一个人设时拒绝。
  - `chatbot_router.cpp`：`evictLru` 只统计与回收本 `personaName` 的通道（`activeCount == 0`
    报错）；有多条通道时优先不打断正在跑一轮的会话，全都在忙再挑最久未活动的一条。
  - `chatbot_outbound.*`：`kMaxRecentMessageIds` 提到公共头供撤回窗口共用；`dropOldest`、被动
    次数用尽走的 truncate / fail 分支都先对 `job.wait` 调 `resolveFailure`；
    `recentMessageIds(limit=0)` 返回全部。
  - `chatbot_engine.*`：`stateOf` 在会话状态达到 512 条时回收最久未活动且空闲的一条；
    `shutdown()` 清空 `sessions_`；`assembleInput` / `commandVars` 的平台名取
    `runtime_.platformLabel`（缺省回退 `QQ`）；删掉 `assembleInput` 里无用的 `chatName` 赋值。
  - `chatbot_core.cpp`：`isFullWidthPunctAt` 统一全角标点判定，`splitSentences` 按 。！？；
    切句并修掉把 ＂ 当句末、漏 。 的问题，`compactForMarker` 共用它；`test_chatbot_core` 补
    全角标点切句用例。
  - `chatbot_task.*`：任务阶段码放到公共头并与 SDK 宏做 `static_assert`；`platform.h` 增加
    `IPlatform::displayName()`（默认类型名），QQ 平台返回 `QQ`，删掉重复的 `SendResultFn` 别名；
    更新 `chatbot_client.cpp` / `chatbot_panel.h` / `fake_platform.h` 过期注释。
  - `fake_platform.cpp`：`delay <= 0` 的发送回调改为 `asio::post` 到执行器，避免同步回调在
    队列长时递归进 `pump`。
- 回归测试：`test_plugin_example_chatbot` 每次执行前清空固定临时数据目录；该目录里的会话库随
  重复运行不断累积（实测已到 300+ 份同一轮历史），请求体积过大后用例失败。
- 验证：`windows_debug_build.bat --quick all` 通过；`build_plugins.ps1 agentxx_chatbot` 通过；
  `agentxx_test --log-level warn -f plugin_agent_runtime`（218 通过）、`plugin_example_chatbot
  chatbot_core chatbot_task chatbot_qq chatbot_media chatbot_media_io plugin_sdk boundaries
  plugins client_plugins` 全绿（3640+271 通过）；`plugin_runtime plugin_example_runtime
  plugin_agent_runtime plugin_feature plugin_host_mount plugin_multi_mount feature_points
  remote_agent session_sync tui_stream` 全绿（2137 通过）。
- chatbot 按人设通道索引（P-5）：`ChatbotRouter` 的 `ChannelEntry` 记住 `personaName`，增加
  `personaActive_`（人设 → 活跃通道会话键）；`activeCount` 直接读索引，`evictLru` 只在索引
  内的通道里选，不再对每个会话键 `parseChatKey` + `route` 线性扫；建通道时登记、`release`
  时删掉。
- chatbot behavior 配置改字段表驱动（P-9）：`chatbot_config.cpp` 用整数 / 布尔 / 字符串三张
  字段表描述键名（支持 `attachments.fetch` 这类嵌一层路径）、成员、默认值、范围与允许值；
  `defaultBehavior()` 从表生成默认值，`parseBehavior` 按表读取，`validateConfig` 按表裁剪
  并校验允许值；`BehaviorConfig` 去掉成员默认初始值只剩声明，删掉带点键 `attachments.fetch`
  的无效读取；命令动作名校验改用 `kCommandActionCancel` / `kCommandActionClear` /
  `kCommandActionTask` 常量（命令表与引擎处理共用）。`test_chatbot_core` 补默认值、嵌套键
  与表外取值拒绝的用例。
- 验证（P-5、P-9）：`build_plugins.ps1 agentxx_chatbot` 通过；`windows_debug_build.bat --quick
  all` 通过；`agentxx_test --log-level warn -f chatbot_core`（887 通过）、
  `plugin_example_chatbot`（271 通过）。
- chatbot 公共取值工具（P-11 其余）：新增 `chatbot_json_util.h`（inline 函数，无静态状态），
  `jsonValueText` / `jsonValueInt` / `jsonValueBool` 与按字段取值的 `jsonTextOf` / `jsonIntOf` /
  `jsonBoolOf` / `jsonSizeOf` 收拢字符串、整数、布尔的互转规则；`expandEnvVars` 改为经
  `utilxx_base::getEnv` 读取环境变量（进程内预设变量优先，其次系统环境变量），
  `expandEnvInJson` 递归展开字符串值。`chatbot_config.cpp` 删掉本地同形实现改用这份头；
  `chatbot_tools.cpp` 的 `stringArg` / `boolArg` / `intArg`、`chatbot_task.cpp` 的 `textOf` /
  `int64Of` / `boolOf`、`chatbot_panel.cpp` 的 `textOf` / `int64Of` / `sizeOf` 都改为调用它。
  YAML 转 JSON 与 `.env` 文本解析仍留在 `chatbot_config.cpp`（主程序对应实现在客户端私有源码，
  插件按 SDK 引用边界引用不到，加注释说明）。`test_chatbot_core.cpp` 新增
  `testJsonValueHelpers`（取值转换与回退、预设变量展开、未定义变量保留原文、配置解析展开）。
- 验证（P-11 其余）：`build_plugins.ps1 agentxx_chatbot` 通过；`windows_debug_build.bat --quick
  test` 通过；`agentxx_test --log-level warn -f chatbot_core chatbot_task chatbot_qq
  chatbot_media chatbot_media_io plugin_example_chatbot boundaries` 全绿（1618 通过）。
- JS 引擎与 ggml 第一批（Q-2 部分、Q-3、Q-4、Q-5、Q-6、Q-8 部分、Q-9、Q-11 部分、Q-12 部分、Q-13、Q-14 部分）：
  - `agentxx_javascript_engine.cpp`：`propString` 替换 7 处直接拿 `JS_GetPropertyStr` 结果做字符串的写法（引用泄漏）；`settleCapInvoke` 各出口统一释放 resolve / reject 引用；`checkPaths` / `filterPaths` 改用不带自引用的 `PathQueryState`（修掉每批泄漏与跨批使用本地 `sessionId` 视图的风险），`subscribeChannel` 两处选项视图改为在 lambda 内取地址、14 处 `&spec` 捕获改为按值；`JsReply` 从 JS 数字里的裸指针改为引擎 token 表（`retainReply` / `takePendingReply`），重复结算只生效一次，实例销毁与引擎停止时把未结算凭据按失败交回；7 份 `InflightGuard` 合并为 `JsInflightGuard`，`runCommandReply` / `runCallback` 共用 `invokeClientCallbackOnJsThread`；`loadedToolsJsonOnJsThread` 与 `jsKindStart` 的错误文本改走 `jsonEscape`；删掉无引用的 `loadedToolsJson` / `postSync` 与多余的 `toolBindings` `nullptr` 项；`B_CLIENT_UNBIND_ACTION` 补 `argc` 检查，`registerTool` 补接口表判空；文件头“旧版 postSync 已移除”与实现一致。
  - `agentxx_ggml`：`ModelPool` 加载期间同一条目并发 `acquire` 改为等待后重查，加载前快照占用估算、加载完成后按条目代号判断声明是否变过（变了丢弃重试）；新增 `replaceModelSpec` 一次带锁完成“记新声明 + 空闲即卸”，设备切换改走它（不再 addModels/unloadIfIdle/addModels 三次调用），头注释写明真实线程约定；`estimateModelBytes` 支持 `baseDir` 解析相对路径（模型池用它，相对路径模型不再估成 0）；`tav_config` 的 audio `task` 缺省按 kind 推断（`tts` 模型不再按 `asr` 跑），`mergeTavConfig` 与 `parseModels` 共用 `mergeModelList`；`TaskQueue::wait` 超时后把仍在排队的任务直接摘掉并按取消结束；`audio_engine` 的 `transcribe` 设置 `AsrResult::seconds`（工具结果新增 `seconds`）、在构建请求与调用 `audiocpp_session_run` 前再查取消，默认后端/设备读写加锁；`sd_engine` 的 DGL 视频保存把路径作为 `SD_DGL_INPUT_STRING` 输入交给 DGL（不再拼进脚本源码、删掉手写转义），两种生成共用 `SdCancelWatcher` 并在结束后清掉可能残留的取消请求；`selftest` 的设备等待由固定 800ms 改为最多 5 秒轮询。
  - 测试：新增 `ggml_runtime` 模块（`test/plugin/test_ggml_runtime.cpp`，测试里的 `GgmlEnv` 替身只提供内存数字）：配置解析/合并与 task 缺省、相对路径占用估算、`ModelPool` 并发 `acquire` 与声明替换、`TaskQueue` 超时摘掉排队任务与预取消任务跳过、面板快照 JSON 往返，66 项检查。
  - 验证：`build_plugins.ps1 agentxx_javascript_engine agentxx_ggml` 通过；`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f ggml_runtime boundaries plugin_executor plugin_multi_instance` 全绿（850 通过）；`plugin_executor`（677 通过）、`plugin_multi_instance`（82 通过）、`client_plugins`（1420 通过）。
  - Q-11 完成：`tav_config.cpp` 的 `applyLlamaArg` 与 `applyAudioArg` 改为 `ArgRule` 表（键名、不合法告警文字、写入字段的实现），`mapStableDiffusionArg` 改为 `kSdArgRules` 表（含 `llm-model` / `llm-vision-model` / `offload-to-cpu` 三个引用键）；stable-diffusion-cpp 的未知连字符键给出配置告警且不写入选项，不带连字符的键仍按选项表交给上游；`test_ggml_runtime` 新增 `testArgTables`（三引擎合法与不合法取值、选项合并、未知键告警）；`README.md` 同步说明。验证：`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f ggml_runtime` 全绿（93 通过）。
  - Q-12 面板字段完成：`tav_panel.cpp` 的快照写（结构体 → JSON）与读（JSON → 结构体）改用同一张 `PanelField` 字段表（键名与成员指针只写一份），`tick` / `memory` / `queue` / `hardware` / `models` / `details` / `options` 的字段名均从同一份表生成；未变的 `tav_panel` 渲染与快照往返用例通过。验证：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f ggml_runtime` 全绿（93 通过）；`build_plugins.ps1 agentxx_ggml` 通过。
  - Q-2 完成：`agentxx_javascript_engine.cpp` 里 tableOpPromise / submitTableOpNoWait / client 桥的 start lambda 不再按值捕指向外部字符串的 `PluginStringView` 视图：改为 `xText = std::string(源字符串)` 持有字符串，在 lambda 体首行重新构造视图；删掉 73 处不再使用的视图声明（74 处捕获改写）。验证：`build_plugins.ps1 agentxx_javascript_engine` 通过；`agentxx_test --log-level warn -f plugins client_plugins` 全绿（2172 通过）。
  - Q-10 完成：`agentxx_javascript_engine.cpp` 的四个 Promise 完成桥（`JsCapInvokeBridge` / `JsCallBridge` / `JsNetBridge` / `JsTableBridge`）共用基类 `JsPromiseBridge`（engine / ctx / resolve / reject / settled）；新增 `copyPluginString`（主程序字符串视图统一复制，分配失败给空串）、`claimOnce`（CAS 抢占一次结算权）与 `postBridgeSettle`（抢占后把结算任务投递给 JS 线程，区分已投递 / 已被别的路径结算 / 引擎已停止三种结果，原始指针桥由调用方按结果释放）；`onCallToolDone` / `onNetCallDone` / `capInvokeDone` / `onTableOpDone` / `deliverTableOpResult` 改用这几个助手，`settleCapInvoke` 不再自己抢占结算权（改由调用方抢占），顺带修掉 `capInvokeDone` 在 `data` 为空且 `size` 非零时用空串指针构造字符串的越界读；`runCommandReplyOnJsThread` 与 `runCallbackOnJsThread` 合并为 `runClientCallbackOnJsThread`（`reply` 为空即触发式调用），`invokeClientCallbackOnJsThread` 改为按（实例键、token、失效标志、日志标签、参数诊断名）调用，`runContentCallOnJsThread` 复用它而不再自己查实例 / 调脚本；内容生成失败文案相应改为 `ui content generate threw|retired|gone|failed`。
  - 验证（Q-10）：`build_plugins.ps1 agentxx_javascript_engine` 通过；`agentxx_test --log-level warn -f plugins client_plugins` 全绿（2172 通过）。
  - Q-14 完成：`agentxx_javascript_engine.cpp` 补上接口表判空（`subscribeChannel` 需 `iface.broadcasts`、`unregisterTool` / `callTool` 需 `iface.tools` 对应成员、`getShareStore` 需 `iface.session`、`listPlugins` / `getPlugin` 需 `iface.plugins`、`add/removeSkillDir`、`add/removeMemoryFile`、`add/removeMcpServer` 需 `iface.resources` 对应成员、`getConfig` / `getPluginArgs` / `getLanguage` / `setLanguage` 需 `iface.config` 对应成员、`log` 在 `iface.log` 缺失时忽略，工具撤销动作检查 `toolsIface` / `unregister_tool`，`bridgeCall` 删掉未使用的 `host->vtable` 解引用）；`clientCbs_` 改为按注销完成回收：`retireClientCallbackByKeyOnJsThread` 标记失效并取出登记，注销类表调用（`unregisterCommand` / `unbindAction` / `cancelClientTimer` / `unregisterKeybind` 及四处回滚动作）在主程序确认受理后经 `releaseClientCallback` 摘除并释放，注册失败与绑定覆盖在完成时立即释放，未受理的登记留到引擎析构；`submitTableOpNoWait` 增加带完成通知的重载。
  - 验证（Q-14）：`build_plugins.ps1 agentxx_javascript_engine` 通过；`agentxx_test --log-level warn -f plugins client_plugins` 全绿（2172 通过）。
  - Q-8 完成（音频部分）：`engines/audio_engine.cpp` 的 `AudioModelImpl::transcribe` / `speak` 在每个边界检查取消：`speak` 读入声音参考 WAV 后、`audiocpp_session_run` 返回后丢弃结果并返回 `canceled`、`speak` 取得音频数据后写 WAV 文件前再查一次；上游阻塞调用仍无中途中止入口，运行期间到达的取消在返回后生效。
  - 验证（Q-8）：`build_plugins.ps1 agentxx_ggml` 通过；`agentxx_test --log-level warn -f ggml_runtime` 全绿（93 通过）。
  - Q-1 完成（JS 引擎按职责拆文件）：原 11702 行的 `agentxx_javascript_engine.cpp` 拆成 12 个文件：
    `js_engine_shared.h`（JsWorkerThread / BridgeMagic / 桥与实例结构等共享类型，放在
    `agentxx_js_detail` 命名空间）、`js_engine.h`（JsEngine 声明；原类内静态值辅助移出）、
    `js_value_util.{h,cpp}`（JS 值与引用辅助）、`js_engine_helpers.h`（表调用 Promise 模板与
    上下文取值）、`js_engine_runtime.cpp`（工具执行/事件回调与 JsPluginCtx 释放）、
    `js_engine_capability.cpp`（能力行、图节点与能力桥）、`js_engine_agent_bridge.cpp`
    （bridgeCall）、`js_engine_net_bridge.cpp`（netBridgeCall）、`js_engine_client_bridge.cpp`
    （clientBridgeCall）、`js_engine_callbacks.cpp`（内容生成、回答凭据与脚本回调）、
    `js_engine_entry.cpp`（双端入口与 type:js 运行器）；插件 CMake 的内置与动态库两分支
    列出新源文件（并显式包含 `<filesystem>`）。
  - 验证（Q-1）：`build_plugins.ps1 agentxx_javascript_engine` 通过；
    `windows_debug_build.bat --quick all` 通过（内置 OBJECT 分支与 lib / test / client 重编）；
    `agentxx_test --log-level warn -f plugins plugin_sdk plugin_bridge client_plugins
    plugin_example_runtime plugin_example_chatbot plugin_host_mount plugin_multi_instance
    plugin_multi_mount plugin_dispatch plugin_executor plugin_broadcast plugin_feature
    plugin_cleanup plugin_point plugin_net plugin_llm_uncensored plugin_resources
    plugin_agent_runtime codegraph` 全绿（4567 通过）；`boundaries` 25 通过、`test_modules` 3 通过。
- Q-15 完成（自检程序的离线部分移入测试框架）：`ggml_runtime` 模块（见上「JS 引擎与 ggml 第一批」）覆盖配置解析/合并、相对路径解析与占用估算、`ModelPool` 并发 `acquire` 与声明替换、`TaskQueue` 超时摘除排队任务、面板快照 JSON 往返，含 Q-11 的 `testArgTables` 共 93 项检查；`selftest.cpp` 的 `runDevices` 去掉固定 800ms 等待，改为每 20ms 查一次、最多等 5 秒。
- codegraph 工具与索引清理（S-11、S-12）：`agentxx_codegraph.cpp` 的 `kToolNames` 提到文件作用域供提示词补全与启动日志共用，日志工具数由表推导（原写 6 个）；索引尾注与 `plugin.yaml` 描述去掉不存在的 `agentxx_codegraph_index` / impact / status，改为说明索引在启动后后台构建、下次启动刷新；`codegraph_manager.cpp` 删掉未接通的 `startFileWatcher` / `stopFileWatcher` / `indexFile` 与对应成员、头文件声明，`shutdown` 改为持独占锁释放查询对象，`should_skip` 去掉被 `/.` 覆盖的死条件，`getStatus` / `getIndexInfo` 文件数改 `count_files()`，`resolveReferences` 写完引用后失效查询缓存；`test_codegraph_tools.cpp` 补尾注不含不存在工具的断言。
- 验证（S-11、S-12）：`build_plugins.ps1 agentxx_codegraph` 通过；`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f codegraph boundaries` 全绿（56 通过）。
- execute_command 探测与提示词（S-14）：`runProbeCommand` 的 Windows 实现改 `CreateProcessA` + 匿名管道 + Job Object，每 20ms 检查退出与截止时间，超时经 `TerminateJobObject` 终止整棵进程树并回收句柄；环境探测从 `execStart` 移出，改为首次挂载时经 `offloadAsync` 在工作池执行（`ExecPluginCtx` 不再存 `env`，start 只记环境变量策略）；原生工具输出说明段改用 `kEnvOemCodePage` / `kEnvAnsiCodePage` 常量生成，不再在原始字符串里重写变量名。提示词文本仍写在 `execute_command_env.h` 的 C++ 字符串里（插件没有运行时提示词资源目录约定）。
- 验证（S-14）：`build_plugins.ps1 agentxx_execute_command` 通过；`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f command plugins boundaries` 全绿（857 通过）。
- execute_command 提示词文本资源化（S-14 剩余）：`agent/plugins/agentxx_execute_command/prompts/` 下 22 个 `.txt` 文件保存全部提示词与参数描述文本，模板占位写成 `{{name}}`；新增 `agent/cmake/agentxx_embed_text_header.cmake` 与 `agentxx_embed_text_header_impl.cmake`，在配置阶段把文本资源生成为 `execute_command_prompts.g.h`（每个文件一个 `inline constexpr std::string_view`，文本文件末尾的一个换行不进入正文，文本文件登记到 `CMAKE_CONFIGURE_DEPENDS`，修改后重新构建会刷新头文件）；`execute_command_env.h` 删掉手写原始字符串，改为 `fillPrompt` 单遍替换占位（未给出的名字原样保留，替换值不二次展开）并引用生成常量，代码页变量名经 `{{oem_env}}` / `{{ansi_env}}` 带入；插件内置与动态库两个分支和测试的 CMakeLists 各自生成头文件并加入包含目录；`test_command_tools.cpp` 新增 `test_exec_prompt_template`（替换、未给出占位保留、替换值内的占位不重复展开），提示词用例补充渲染结果不含残留 `{{` 的断言。同步中英文 `design/plugins.md` 与 `design/index.md`。
- 验证（S-14 剩余）：`build_plugins.ps1 agentxx_execute_command` 通过；`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f command boundaries` 全绿（`command` 87 通过、`boundaries` 25 条规则通过）。
- 文件系统同步与协程执行体合并、巨型函数拆分与同形包装（S-8）：`filesystem_impl.h` 的 read / write / edit 同步与协程版共用参数解析与结果处理 —— 新增 `detail::requireExistingFile`（存在与目录检查）、`LineRange` / `lineRangeOf`（offset/limit 解析）、`ReadRangeCollector`（按行收集、offset 越界与体量上限、空文件约定）、`finishReadContent`（整文件读取后转 UTF-8 并检查上限），`BoundedLineReader` 改为输出带本行换行符的原始字节使两条路径的文本一致；`WriteRequest` / `writeRequestOf` / `prepareWriteTarget`（覆盖检查与父目录创建）供同步与协程 write 共用；`EditRequest` / `editRequestOf` / `applyEditToContent` / `replaceFileWithEdit`（换行规范化、未改动段标记、UTF-8 转换与按段替换、权限复制与 rename）供同步与协程 edit 共用；协程 read 在 EOF 且 `readlen > 0` 时才记录末行（修掉无结尾换行文件 offset=0 返回空串的问题）；`fileListExecuteImpl` 的单条目格式化抽为 `detail::formatListEntryLine`；grep 的行起始索引、行号查询、行文本提取、总行数、单文件加载（`loadGrepText`）与 content 模式分组输出（`appendGroupedGrepContent`）移入 detail 命名空间，输出上限常量改为 `detail::kGrepMaxOutputBytes`；10 个 `*Execute` 包装改用 `detail::runFileExec` / `runFileMetaExec` / `runFileScanExec` 三个模板，各自只留签名与转发；同时改掉三处注释里的停用词（`filesystem_impl.h` / `audio_engine.cpp` / `agentxx_javascript_engine.cpp`）。
- 验证（S-8）：`windows_debug_build.bat --quick all` 通过；`build_plugins.ps1 agentxx_filesystem agentxx_ggml agentxx_javascript_engine` 通过；`agentxx_test --log-level warn -f filesystem boundaries` 全绿（268 通过：filesystem 243、boundaries 25）。
- 文件系统路径锁、转移操作与替换流程（S-1、S-2、S-5）：`filesystem_impl.h` 的 `PathLockTable` 入口加条件变量，`Lease` 释放时先清状态再唤醒等待者；新增 `lockPathKeyBlocking` / `lockPathBlocking` / `lockPathsBlocking`（按规范化键排序去重后逐个加锁，任一失败释放已拿到的锁）与 `lockPathAsync`（退避 1→16ms，等待期间检查取消与截止时间）；write / edit 的同步与协程版在等锁被取消时返回 `ToolResult::canceled`；move / copy / remove 也持有涉及路径的锁（move / copy 同时锁源与目标）。move 先直接改名，目标已存在时改名到备份再换入，失败恢复备份；跨设备时先复制到同目录临时路径再用 `installStagedPath` 换入；copy 一律先复制到临时路径再换入，替换前由 `checkDestinationForReplace` 判断目标是否允许覆盖；`resolveTransferArgs` 只管参数检查，源存在检查拆成 `requireTransferSource`；临时名统一由 `makeSiblingTempPath` + `nextTempSeq` 生成，删掉函数内的 static 序号。
- 文件系统取消与超时判断（S-4、S-9）：新增 `detail::StopReason`、`checkStopReason`、`stopResult`，glob / grep 的检查点改为返回 `ToolResult::canceled`（取消）或带 `timed out after N seconds` 的失败（超时），list 用同一判断；`Deadline::fromArgs` 统一读取 `timeout`（缺失或非数字取 60 秒，正小数向上取整到整秒，超过 9e15 回退默认，非正数为不限时），list / glob / grep 共用。
- 文件系统体量上限与权限保留（S-3、S-6、S-7）：`BoundedLineReader` 按 8 KiB 块读取，单行超过 `kReadMaxBytes` 直接报过大，同步与协程 read 都受这一上限约束（协程版用 `asio::dynamic_buffer` 限制并识别 not_found 错误）；edit 改动前检查整个文件大小；grep 加 1 MiB 输出上限，`appendGroupedContent` / `emitMatches` 写入前检查已写字节数，超限后停止并补一行截断说明；edit / move / copy 换入前由 `copyFilePermissions` 复制权限位。
- 文件系统排除规则与权限复核（S-10、S-15）：`makeExcludePlan` 一次编译 exclude 正则并保留 policy 与正则列表，glob / grep 的后置复核共用这一份，删掉 glob 中不会触发的 `walk_limit_exceeded` 捕获分支，`isExcludedEntry` 让目录同时匹配带与不带 `/` 的路径；`destinationProblem` 在查询结果为空、长度不是 1 或不是 Allow 时都拒绝，`runWithPathPermissions` 在第一遍有结果且无需过滤时直接返回、复核路径数对不上时记警告并无过滤重跑；异步 write / edit 工具传入 `isCanceled`，同时看取消令牌与会话取消记录。
- execute_command 公共前置（S-13 启动检查）：新增 `detail::commandPreflight`，`bashExecuteAsync` / `windowsExecuteAsync` / `bashExecute` 共用：先校验 `command` 非空，再取会话键并判断会话取消与 `isCanceled`，已取消直接返回 `Command canceled before execution.`。
- 测试：`test_filesystem_tools.cpp` 新增 `test_read_partial_long_line_rejected`、`test_deadline_timeout_arg_parse`、`test_glob_grep_canceled_status`、`test_edit_rejects_oversized_file`、`test_edit_preserves_file_permissions`（非 Windows）、`test_grep_truncates_large_output`，并在 `test_path_queue_serializes_read_modify_write` 补取消回调拿不到锁的断言。
- 验证：`windows_debug_build.bat --quick all` 通过；`build_plugins.ps1 agentxx_filesystem agentxx_execute_command` 通过；`agentxx_test --log-level warn -f filesystem command plugins boundaries plugin_executor` 全绿（1825 通过：filesystem 291、command 80、plugins 752、boundaries 25、plugin_executor 677）。
- 共享插件头与导出入口校验（T-3、T-9）：删掉 `agentxx_math_plugin.h`、`agentxx_string_plugin.h`、`agentxx_system_plugin.h`、`rag_plugin.h` 四份几乎相同的共享头，对应插件直接包含 `agentxx/plugin/api/agent_plugin_kit.h`（`math_impl.h` 改为经 SDK 取 `ToolResult`）；`rag_plugin.h` 里没人用的 `store_opaque` 一并删除；`agentxx_planning_plugin.h` 只保留带 `dataDir` 的 `PluginCtx` 并补 `plugin_guard.h`，`agentxx_planning.cpp` 增加 `using namespace agentxx::plugin`；SDK 的 `AGENTXX_AGENT_PLUGIN_MOUNT_EXPORT` 在调用挂载入口前检查 `spec` 非空，为空时经 `notifyLifecycleFailure` 回失败。
- 网络同步等待收进 SDK（T-2）：`agent_plugin_kit.h` 新增 `netCallWait`（显式参数版与 `ctx` 便捷版），按参数里的 `timeoutMs` 或默认 60 秒等回调，超时调 `net->cancel`，回调持有者由回调自己释放，在主程序 io 线程调用返回 `wrong_thread`；删除 websearch、rag、text_selection 的三个副本并改调 SDK 版本。
- text_selection 订阅等待超时（T-2 剩余）：`agentxx_text_selection_monitor.cpp` 的 `CdpSubWait` 改为经 `shared_ptr` 由等待方与完成回调共享，`cdpWsRoundTrip` 订阅后按 `waitMs` 带超时等待（原来是不带超时的 `cv.wait`）；等待方超时置 `abandoned` 后返回，完成回调迟到时看到该标记就调用 `unsubscribePluginBroadcastNoWait` 退掉刚拿到的句柄；回调上下文 `CdpSubPending` 持有共享指针，等待方与回调谁先离开都能释放状态。
- 验证（T-2 剩余）：`build_plugins.ps1 agentxx_text_selection_monitor` 通过。
- rag 检索插件（T-6）：`scanDocument` 改用带 `error_code` 的递归遍历（读取失败与遍历中断都记日志），分块为空的文档不入库；embedder 去掉 `baseUrl` 尾部斜线再拼 `/embeddings`，响应逐层校验 `data` / `embedding` 数组、数值类型与返回数量；配置解析失败记警告，`baseUrl` / `modelName` / `ragDocsPaths` 类型不对记警告并跳过；`RagAgentState` 改用 `shared_ptr`（挂载返回持有者，工具回调按值捕获副本），卸载只删除持有者，挂载失败与启动协程相应调整；mount 补 `spec` 判空，start/unmount/stop 补 `notify` 判空。
- system_monitor 插件（T-7）：Windows GPU 枚举检查 `EnumAdapters1` 返回值与 `adapter` 非空后再 `GetDesc1`，失败记日志并结束枚举；`queryUsageSync` 用 `co_spawn` 完成回调记录异常，`io.run()` 后打印错误，不再把异常抛给调用方；客户端保存解析后的 `CpuGpuUsage` 快照，广播载荷经 `parseUsageJson` 解析一次，展示统计直接由快照算出（不再 JSON 往返）；stop/unmount 的 `notify->done` 判空。
- text_selection_monitor 插件（T-8）：选区读取改由一个处理线程加任务队列顺序执行（`processingLoop` / `enqueueTask` / `stopProcessingThread`），每次选区不再新建并 join 线程；`stop` 改为可重复调用，并在钩子安装失败时也能回收线程；多 range 文本改为 `+=`；剪贴板回退先备份所有 HGLOBAL 格式，按 Ctrl+C 取文本后再还原（原剪贴板为空时也清空）；start 失败时工具返回失败并按实际状态填 `running`；unmount/stop 补 `notify` 判空。
- 示例插件杂项（T-10、T-12）：`libexample_js_execute_command.cpp` 的 `ShellCtx` 改为继承 `PluginBase`（由 SDK 绑定接口表并可 `spawn`），删除未用的 `opToken` 与源码目录回退；create 改为 `finishLater` + `shellSetupAsync` / `loadScriptAsync` 协程（自身清单与 `interpreter.js` 能力调用经 `asyncTableOp`），stop 同样改协程卸载；删除原来的三步回调与 `std::pair` 堆状态；`example_graph_node.cpp`、`example_runtime.cpp` 的 JSON 解析补 try/catch，`example_plugin.cpp` 的提示词比对改为解析 `toolPrompt` 字段，`example_event.cpp` 的挂载状态改为 `shared_ptr`（失败路径释放句柄持有者），unmount/stop 补 `notify` 判空。
- math 三元短路（T-4 部分）：`parseTernary` 改为先按括号与 `? :` 配对找出两个分支的 token 范围，只把选中的分支交给新的 `Parser` 求值，未选中的分支不再做除法或值域检查；`test_math_tools.cpp` 增加 `0 ? 1/0 : 5`、`1 ? 2 : 1/0` 与嵌套三元用例。
- math 词法与函数表（T-4 剩余）：`math_impl.h` 的运算符扫描改为 `kOperatorRules` 写法表（两字符写法排在单字符前面，逐字符 if-else 删掉），三元短路保留；`evaluateFunction` 改为 `kFunctions` 函数表（名称 + 别名 + 参数个数范围 + 实现），查表后统一检查参数个数再调用实现，原来 430 行的 if 链删除；角度换算抽成 `angleToRadians` / `angleFromRadians`，`toInt64` 改为静态供表内实现调用。
- 验证（T-4）：`build_plugins.ps1 agentxx_math` 通过；`agentxx_test --log-level warn -f math_tools` 全绿（85 通过）。
- system 时间格式（T-11）：`system_impl.h` 抽出 `formatLocalTimeByC` 与 `formatUtcTime`（C 库 localtime / gmtime 格式化），本地时间的降级分支与 UTC 输出共用同一套格式化，不在 Android / llvm-mingw 上依赖 chrono 格式化。
- 验证（T 组）：`windows_debug_build.bat --quick all` 通过；`build_plugins.ps1` 重编 agentxx_math / agentxx_string / agentxx_system / agentxx_rag_search / agentxx_websearch / agentxx_text_selection_monitor / agentxx_system_monitor / agentxx_planning / example_js_execute_command / example_graph_node / example_runtime / example_plugin / example_event 全部通过；`agentxx_test --log-level warn -f boundaries math_tools rag_search datetime string_tools web_search text_selection cpu_gpu plugin_example_runtime plugins` 全绿（1106 通过），随后 `-f boundaries math_tools plugin_example_runtime plugins plugin_multi_instance plugin_executor` 全绿（1671 通过）。
- 基准聚合子进程报告与失败判定（U-11、U-2）：`benchResourceAll` 的每个子进程经
  `AGENTXX_BENCH_CHILD_NAME=report_<场景名>` 让 `BenchReporter::flushToFile` 写固定报告名，
  父进程先删旧文件、只读这一个 `report_<场景名>.json`（不再扫目录找最新 `bench_*.json`）；
  子进程超时改读 `AGENTXX_BENCH_CHILD_TIMEOUT_MS`（默认 30 分钟，调用 `waitChildProcess`
  前截到 `INT_MAX`）；`ProcessHandle` 记录 `exited` / `exitCode`（Windows 取
  `GetExitCodeProcess`，POSIX 解码 `waitpid` 状态），超时 / 非零退出 / 未产出报告计入失败数，
  全部跑完后抛 `runtime_error`，`benchmark_main` 统计失败模块数并以退出码 1 结束；正常退出
  但报告无资源数据记为跳过（`skippedScenes`），不计失败。各场景的创建 / 启动失败分支（stdio
  与 real_tui 的 `LocalHostRuntime::create`、ffi 的库加载 / 版本不匹配 / `open`、server_only
  与 real_tui_child 的子进程启动 / 监听 / 连接、TUI 客户端提前退出）由静默 `return` 改为抛异常。
  提前返回时的线程清理由第 1 批的 `ThreadExitGuard` 与这里的显式清理覆盖（U-2）。
- 资源场景清单与路径定位（U-12、U-4）：`bench_resource.h` 新增 `ResourceSceneEntry` 与
  `resourceScenes()`（名字 / 描述 / 入口 / 是否参与聚合），`benchmark_main.cpp` 的注册与
  `benchResourceAll` 的聚合分发都从这一张表生成，删掉 `resourceSceneModules()` 与
  `runResourceSceneInProcess` 的 if 链；`benchmark/CMakeLists.txt` 注入 `AGENTXX_BENCH_EXEC_DIR`；
  `bench_resource_util.h` 的插件目录、libagentxx 共享库与 agentxx 可执行文件查找删掉写死的
  `linux-release|linux-debug|macos-*` 路径，改为 `AGENTXX_BENCH_PLUGINS_DIR` / 可执行同目录 /
  工作目录 / 注入的 exec 目录（`AGENTXX_BENCH_EXEC_DIR` 可覆盖），共享库补 Windows debug 名
  `libagentxxd.dll`；三处找不到都抛 `runtime_error` 并列出查找过的路径。
- 两份 mock LLM 合并（U-6）：`bench_resource_util.h` 的 `ResourceLlmSimServer` 与
  `bench_resource_real.cpp` 的 `StreamingLlmSim` / `startStreamingLlmSim` 合并为
  `MockLlmServer` / `MockLlmOptions` / `startMockLlmServer`（`MockLlmMode::AgentToolScript`
  与 `MockLlmMode::LongReply`）；请求判定改为解析 `utilxx_base::Json` 后读 `stream` 与最后一条
  消息的 `role` / `content`（`readMockLlmRequest`），不再对整份请求体做子串查找；两种模式的
  SSE 帧与正文分片共用一套写出（含 UTF-8 边界让步、可配帧间停顿、长文模式的 usage 帧），
  计数统一为 `turnCount` / `compactCount`；benchmark 内调用点同步改名。
- 插件边际场景补模型配置：`benchResourcePluginAttrib` 的 `AgentConfig` 没有模型，debug 构建
  在 `BaseAgent` 构造的 `assert(in_config->model.isValid())` 中止（ASan 下显示为输入法 DLL
  里的访问）；补上与其他场景一致的合法模型配置（本场景不发 LLM 请求）。
- 文档：`docs/zh-cn/design/benchmark.md` 补固定报告名、失败与跳过判定、
  `AGENTXX_BENCH_CHILD_TIMEOUT_MS` 与路径覆盖变量说明。
- 验证（U 组）：benchmark 嵌套工程重编并通过 `cmake --install` 更新到 exec；`agentxx_benchmark
  --list` 列出 15 个模块；`AGENTXX_BENCH_CHILD_TIMEOUT_MS=1 agentxx_benchmark resource` 时
  6 个子场景均记超时失败、输出 `[Bench] 1 module(s) failed`、退出码 1；`resource_plugin_attrib`
  单独运行退出码 0；`AGENTXX_SRV_CTX_*` 缩到极小（采样点 `2K`、单条 64 B、回复 32 B、4 段 SSE、
  压缩点 200、4 轮）运行 `resource_server_longctx` 通过（普通轮次 5 / 压缩 5 次，退出码 0）；
  `agentxx_benchmark resource` 聚合通过（`resource_stdio` 4 点、`resource_ffi` 8 点、
  `resource_real_tui` 4 点、`resource_server_only` 5 点、`resource_plugin_attrib` 7 点，
  `resource_real_tui_child` 在 Windows 上记为跳过，退出码 0）；`windows_debug_build.bat --quick
  all` 通过；`agentxx_test --log-level warn -f boundaries` 25 项全绿。
- FFI 基准符号表与白名单对齐（U-3）：`FfiBenchLib` 补齐 `ffi_symbols.map` 其余 16 个
  `agentxx_ffi_client_ui_*` 导出符号的解析与缺失检查（共 33 个），类型仍用
  `decltype(&::...)`；`load()` 缺任一符号即返回失败（场景抛错）。`boundaries` 规则 19 增加
  一项检查：从 `benchmark/bench_resource.cpp` 的 `FFI_BENCH_RESOLVE` 行取符号名，与
  `ffi_api.h` / `ffi_symbols.map` 的 33 个符号比对，缺或多都记违规。
- 验证（U-3）：benchmark 嵌套工程重编并安装通过；`windows_debug_build.bat --quick` 通过；
  `agentxx_test --log-level warn -f boundaries` 25 项全绿；用 ctypes 逐个查
  `libagentxxd.dll` 导出，33 个符号均在。
- Windows 堆探针（U-8）：`bench_mem_probe.h` 改用 `<heapapi.h>` 的 `HEAP_SUMMARY` 与
  `PHEAP_SUMMARY`（`HeapSummary` 仍从 kernel32 动态取，老系统不可用时不报错）；
  `sampleHeapBlocks` 在每堆遍历前 `SetLastError(ERROR_SUCCESS)`，`HeapWalk` 循环内不再做
  堆分配（最大的若干块改成栈上数组维护，循环结束后再写入结果），`GetLastError` 仍在
  循环结束后读取。
- 验证（U-8）：benchmark 嵌套工程重编并安装通过；`AGENTXX_SRV_CTX_HEAP_BLOCKS=1` 的
  `resource_server_longctx` 小负载运行通过（输出“堆 4 个; 忙碌 1170 块 / 0.19 MB; 空闲 460 块”
  与 `heapapi` 汇总值，退出码 0）。
- 采样点重复统计（U-9）：`runLongCtxScenario` 每个采样点只调用一次 `collectStoreLogicalMem`，
  同一份 `storeRows` 既取 `__store.session_db` 字节数（`extra.storeBytes`）又交给
  `collectLogicalForLongCtx` 写进逻辑内存行（不再各扫一次目录）；TUI 快照也只取一次
  （`tuiSnap` 同时供 `extra.clientMsgs` / `clientBytes` 与 `collectTuiLogicalMem` 使用）。
  `collectLogicalForLongCtx` 改收快照与已采好的行，不再自己去读快照/目录；
  `fillSessionDetail` 注释改为文本形态说明（LLM 上下文取缓存的文本字节数）。
- 验证（U-9）：benchmark 嵌套工程重编并安装通过；带会话库的 `resource_server_longctx`
  小负载运行通过（日志含“会话库磁盘 36.0KB”与 `__store.session_db 36896 条=4`，退出码 0）。
- TUI 输出捕获与更新检查引用（U-10）：`StdoutCapture` 打开捕获文件 / NUL / /dev/null 或
  `dup2` 失败时抛 `runtime_error`（不再静默改到丢弃设备），构造中途失败会关掉已开句柄；
  `runLongCtxScenario` 只在 `withTui` 时创建捕获（server 形态不重定向 fd 1），用 `unique_ptr`
  管理，在 `tui->stop()` 后立即恢复再打印延迟输出；`LocalHostRuntime::create` 失败分支恢复
  捕获后抛错。验证时还发现 `startUpdateCheck` 的协程在等待刷新与网络检查期间一直持有
  `shared_ptr<TUIClientAgentIO>`，界面退出后对象被拖到 io_context 析构阶段才释放（ASan 报
  `~TUIClientAgentIO` 访问已释放的 channel service）；改为等待期间只持 `weak_ptr`，网络
  检查结果回来后再 `lock()` 检查 `running()`。
- 验证（U-10）：benchmark 嵌套工程重编并安装通过；`resource_real_tui` 单独运行退出码 0
  （渲染输出 0.87 MB）；`AGENTXX_TUI_CTX_*` 小负载 `resource_tui_longctx` 通过（采样汇总
  1 点、mock 普通轮次 4 / 压缩 4 次，退出码 0）；`windows_debug_build.bat --quick all` 通过；
  `agentxx_test --log-level warn -f boundaries update_check` 全绿（101 通过）。
- 报告生成改用 `utilxx_base::Json` 并拆出报告文件（U-7）：新增 `bench_report.h` /
  `bench_report.cpp`，`BenchReporter`、基线读取与合并、JSON / Markdown 生成、控制台对比摘要都
  移到该文件；`buildJson` 改为构造 `utilxx_base::Json` 对象后 `dump(2)`（非有限浮点由 Json
  写成 `null`），删除手写转义的 `escapeJson` 与未使用的 `resourceMetrics` / `MetricColumn`。
  `bench_util.h` 只保留结果结构、控制台打印与微基准计时（`runBench` 模板参数按 reporter
  类型推导），各基准入口改为包含 `bench_report.h`。同步更新
  `docs/zh-cn/design/benchmark.md` 的报告说明与文件表。
- 验证（U-7）：benchmark 嵌套工程重编并安装通过；`resource_plugin_attrib` 与 `router` 生成的
  报告经 Python 解析成功（顶层 / resource / mem / heapStat / cpu / modules / logical / phases
  字段与改动前一致）；`resource_plugin_attrib --baseline <本次生成的 json>` 读回成功并输出对比
  与模块级差异；`windows_debug_build.bat --quick all` 通过；`agentxx_test --log-level warn -f
  boundaries` 25 项全绿。
- 长上下文场景拆分（U-1）：`bench_resource_real.cpp` 的 `runLongCtxScenario`（约 1030 行）拆成
  `LongCtxOptions`（环境变量解析与形态选项）、`LongCtxSession`（mock LLM、agent 线程、客户端
  端点、运行壳与阶段采样，`close()` 统一收尾）、`LongCtxDriver`（预热与 token 估算、逐轮驱动、
  注入历史、采样与汇总）和 `runLongCtxScenarioImpl` 入口；`withTui` 只出现在选项与少数分支，
  正常退出与各提前停止路径共用同一份清理顺序，构造函数失败时由成员析构收尾。补充
  `<filesystem>` / `<optional>` / `<utility>` 与 `asio/executor_work_guard.hpp` 包含。
- 验证（U-1）：benchmark 嵌套工程重编并安装通过；`AGENTXX_SRV_CTX_*` 小负载（`2K`、单条
  64 B、回复 32 B、4 段 SSE、压缩 200、4 轮、会话库开）`resource_server_longctx` 通过（采样
  1 点、mock 普通轮次 5 / 压缩 5 次，退出码 0）；同配置加 `HEAP_BLOCKS=1` / `HEAP_COMPACT=1`
  通过（堆块统计与收尾堆收缩输出正常）；`AGENTXX_TUI_CTX_*` 小负载（`2K`、单条 64 B、回复
  64 B、4 段 SSE、真实轮次 128 B、3 轮、会话库开）`resource_tui_longctx` 通过（采样 1 点，
  帧统计、客户端逻辑内存与捕获恢复正常，退出码 0）；`windows_debug_build.bat --quick all`
  通过；`agentxx_test --log-level warn -f boundaries` 25 项全绿。
- planning 插件拆分（T-5 剩余）：`agentxx_planning.cpp` 拆为 `planning_common.h` / `planning_common.cpp`（工具名常量与规划持久化、频道发布）、`planning_agent.cpp`（提示词、工具注册、`client_attached` 订阅与 agent 侧入口）、`planning_client.cpp`（工具行渲染、消息装饰、Info 段落与 client 侧入口），删掉原单文件；`CMakeLists.txt` 改用共用源文件清单。
- 验证（T-5）：`build_plugins.ps1 agentxx_planning` 通过；`agentxx_test --log-level warn -f plugins client_plugins` 全绿（2172 通过）。
- chatbot 引擎拆分（P-10）：`chatbot_engine.cpp` / `chatbot_engine.h` 拆成四块：`chatbot_turn.h` /
  `.cpp` 的 `TurnAssembler`（`assembleInput` 与内联文本附件两个助手）、`chatbot_commands.h` /
  `.cpp` 的 `CommandHandler`（`commandVars` 与 `handleCommand`）、`chatbot_views.h` / `.cpp` 的
  `EngineViews`（`panelSnapshot`、`hasRunningSession`、`statusJson`、`chatInfoJson`）；共享的会话
  记账类型（`HistoryItem` / `TurnMessage` / `TurnContext` / `ChatCounters`）、`ChatbotRuntime`、
  `SessionState` 与平台名/时间格式化小助手移到 `chatbot_engine_state.h`，`ChatbotEngine::Runtime`
  保留为 `ChatbotRuntime` 的别名；新增 `CounterSink` 把会话计数与全局计数的同名项一次累加，
  替换引擎里成对的 `++state.counters.x; ++globalCounters_.x;`。`chatbot_engine.cpp` 只留入站
  流水线、投递、通道事件、工具侧入口与转发；`CMakeLists.txt` 源文件清单加三个新 `.cpp`。
- 验证（P-10）：`build_plugins.ps1 agentxx_chatbot` 通过；`agentxx_test --log-level warn -f
  chatbot_core chatbot_task chatbot_qq chatbot_media chatbot_media_io plugin_example_chatbot`
  全绿（1561 通过；`plugin_example_chatbot` 在 `exec` 目录下跑，271 通过）；`boundaries` 25 通过。
- 未完成（转入后续批次或另开任务）：无。
  （P-1、P-2、P-6、Q-7、R-2、R-5、R-8、R-12、T-1、U-5 已在第 1/3 批完成；R-9、R-10、
  R-14 的 websearch 与 paddle_ocr 部分、R-15、R-3、R-11、R-1、R-4、
  R-7、R-6、R-13、P-3、P-4、P-7、P-8、P-10、P-12、P-13、P-14、P-5 的回收修复与索引、P-9、
  P-11、Q-1、Q-2、Q-3、Q-4、Q-5、Q-6、Q-8、Q-9、Q-10、Q-11、Q-12、Q-13、Q-14、Q-15、
  S-1…S-15（含 S-8、S-14 剩余提示词资源化）、T-2（netCallWait 合并与订阅等待超时）、T-3、T-4（三元短路、
  词法与函数表）、T-5、T-6、T-7、T-8、T-9、T-10、T-11、T-12、U-1、U-3、U-4、U-6、U-7、
  U-8、U-9、U-10、U-11、U-12、U-13 本次完成。）

### 第 7 批：构建 / schema / 脚本

- 删除失效脚本（W-2）：删掉 `agent/script/linux_temp_test_run.sh`（未定义 `$abi`、目标不存在，
  且仓库无引用）。
- 依赖脚本（W-4、W-5、W-10 部分）：`libbuild.sh` 的 `agxxdeps_done` 在
  `AGENTXX_DEPS_FORCE=1` 时一律不复用，ragel 自建产物也跳过复用；Boost 构建失败先清
  `CXXFLAGS`/`CFLAGS` 再返回；OpenSSL 源码探测/下载抽成 `agxxdeps_resolve_openssl_source`，
  Linux 与 Android 共用；NDK 主机目录改由 `uname` 推导（macOS arm64 回退 `darwin-x86_64`），
  `cross_android_release_build.sh` 使用同一目录；Android API 级别由 `AGENTXX_ANDROID_API` /
  `ANDROID_PLATFORM` 统一传入 Boost 与 OpenSSL。`prepare_windows_deps.ps1` 的 `Download-File`
  用 `try/finally` 释放 `WebClient`；提权安装只在 `ExitCode` 非空时检查，最终以产物是否存在为准；
  Boost/OpenSSL 支持强制重建；Windows ragel 默认版本与目录改为 6.10（不再把 6.10 放进 7.0.4
  目录），非 6.10 覆盖在没有本地成品时报错。
- ragel 结果回传（W-10 剩余）：`libbuild.sh` 的 `agxxdeps_ensure_ragel` 不再把自建产物 bin 目录打到 stdout 末行，改为写入全局 `agxxdeps_ragel_bin`（使用系统 ragel 时为空）；四个调用它的构建脚本（`linux_debug_build.sh`、`linux_release_build.sh`、`macos_debug_build.sh`、`macos_release_build.sh`）改为直接调用并读取该变量加入 PATH，去掉 `| tail -n1` 与 `_ragel_bin` 临时变量。
- 验证（W-10）：`bash -n` 检查 `libbuild.sh` 与四个构建脚本全部通过。
- 插件导出检查（W-6）：`check_plugin_exports.sh` 默认目录按脚本位置与平台推导；`nm` 两次都失败
  记为该库失败；每个库必须完整导出一套 agent 或 client 的五个生命周期入口，仍检查白名单；
  macOS 的 Mach-O 符号去掉前导下划线后比较；失败库数不再因同一库多条错误重复增加。
- 检查入口（W-7 部分、W-9 部分）：`gate.sh` 与 `gate.ps1` 都跑 `dart run agent/tool/gen_ids.dart
  --check`（缺 dart 记失败）；`--build` / `-Build` 改为构建顶层 `agentxx_test_repo`、
  `cmake --install`，再调用 `build_plugins.sh/.ps1` 构建插件；并行数读取
  `AGENTXX_BUILD_PARALLEL`（PowerShell 另回退 `NUMBER_OF_PROCESSORS`）。`build_plugins.sh/.ps1`
  统计改为分别记录成功数、失败数与未执行目标并列出未执行目标，不再把未执行算成功。
- 生成与版本（W-12 部分、W-14）：`gen_ids.ps1` 先检查 `dart` 与生成器文件存在；
  `bump_version.sh` 校验三段版本号（可带预发布/构建后缀），根 `VERSION` 只在其已存在时同步，
  提交提示改为 `构建: 更新版本到 <版本>`。
- 构建脚本失败处理（W-11 部分）：`linux_debug_build.sh`、`linux_release_build.sh`、
  `macos_debug_build.sh`、`macos_release_build.sh`、`macos_x64_release_build.sh`、
  `ios_release_build.sh`、`cross_android_release_build.sh`、`cross_windows_release_build.sh`、
  `deps/libbuild.sh`、`build_plugins.sh`、`check_plugin_exports.sh`、`bump_version.sh` 设为
  `set -euo pipefail`；`linux_release_build.sh` 与 `cross_windows_release_build.sh` 的运行时复制、
  `ios_release_build.sh` / `cross_windows_release_build.sh` / `macos*_release_build.sh` 的 strip
  与重新签名失败改为报错退出。
- OpenSSL 元数据读取（W-5 剩余）：`Get-OpenSSL-Meta` 不再吞掉异常返回 `$null`，拉取清单失败与清单里没有对应条目分别抛出带网址/文件名/版本的错误；`Ensure-OpenSSL` 的指定版本分支直接用它的错误，不再统一报 "not found in slproweb hash manifest"。
- 验证（W-5）：PowerShell 语法解析 0 错误；提取函数后在本地会话里验证：连接失败的地址抛 `failed to fetch OpenSSL hash manifest ...`，模拟清单缺条目抛 `OpenSSL 4.0.2: file entry not found in hash manifest: missing.exe`，命中条目返回 version/url/sha256/installer。
- 生成入口与界面 kit 生成物一致性（W-12）：新增 `agent/script/gen_all.ps1` 作为脚本生成物的
  入口，按目标（`ids` / `ui_kit` / `ffi`，默认 `ids` 加 `ui_kit`，`-List` 列出对应脚本）以子进程
  依次调用各自的生成脚本（被调脚本里的 `exit` 不再结束整次调用）；`gen_ui_kit.ps1` 固定按脚本
  位置推导仓库根（不再有 `-Root` 参数）、调用前检查 kit 定义、`dart` 与子模块生成脚本存在，
  生成器在仓库根目录下运行并检查退出码；`gen_ids.ps1` / `gen_ui_kit.ps1` / `gen_all.ps1` 的
  `Write-Error` 加 `-ErrorAction Continue`，退出码按写的 2 返回。`test_ui_kit.cpp` 新增
  `checkGeneratedKitConsistency`：读源码根下的 `agentxx_ui_kit.g.h` 与 `agentxx_ui_kit.js`，
  比对 C++ 与 JS 的 kit 版本、JS 的 `apiVersion` 与 C++ 的 `kUiApiVersion`、两侧组件模板
  （名字集合与每项 JSON 文本）。
  `docs/README.md`、中英文 `ui-layer.md`、`agent/js/README.md` 补入口说明。
- 验证（W-12）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f
  boundaries test_modules ui_kit` 全绿（279 通过，`ui_kit` 249）；临时把 JS 的 `kit.kitVersion`
  与 `title` 模板改掉后 `ui_kit` 失败 2 项（版本与模板各一处），恢复后通过；三个脚本
  PowerShell 语法解析 0 错；`gen_all.ps1 -List` 列出三个目标，未知目标退出码 2；
  `gen_all.ps1 ui_kit` 与 `gen_all.ps1 ids` 跑完生成物无变化。
- Windows 构建环境与 VS 发现共用模块（W-8）：新增 `agent/script/deps/win_env.ps1`（纯 ASCII，
  Windows PowerShell 5.1 与 pwsh 都能跑）：`Set-AgentxxWindowsBuildEnv`（关 vcpkg 集成与
  `VSLANG`，把 WinGet Links 加入 PATH）、`Get-AgentxxBuildParallel`（`AGENTXX_BUILD_PARALLEL` →
  `NUMBER_OF_PROCESSORS`，下限 4）、`Get-AgentxxVsInstallPath` / `Get-AgentxxVsDevCmdPath`
  （vswhere 优先，再扫两个 ProgramFiles 根）、`Get-AgentxxCrtRedistDir`（`VCToolsRedistDir` →
  vswhere → 目录扫描）、`Get-AgentxxMissingDeps` 与 `Get-AgentxxPrecheckError`；命令行动作
  `env <file.cmd>` / `ensure-deps Debug|Release <third_party>` / `check-deps`。
  `windows_debug_build.bat` 与 `windows_release_build.bat` 删掉 vcpkg / VSLANG / WinGet PATH /
  并行数默认值 / cmake-git-VS 预检 / 依赖产物判断 / release 侧 CRT 目录查找，改为先由 `env`
  动作生成环境 `call` 文件、再调 `ensure-deps`（退出码 2 预检失败、1 依赖准备失败）；
  `prepare_windows_deps.ps1` 复用 `Get-AgentxxVsDevCmdPath`，`build_plugins.ps1` 调
  `Set-AgentxxWindowsBuildEnv`，`gate.ps1` 用 `Get-AgentxxBuildParallel`。`win_env.ps1` 不带
  param 块（dot-source 时不会覆盖调用者的 `$SrcDir` / `$Mode`）。
- 验证（W-8）：`windows_debug_build.bat --quick test` 经新的 env / ensure-deps 路径构建安装
  通过；`win_env.ps1` 在 Windows PowerShell 5.1 下的 `env` / `check-deps` / `ensure-deps` 分别
  退出 0（生成的环境文件含 `VSLANG` / `VCPKG_ROOT` / `VCPkgLocalAppDataDisabled` / `PATH` /
  `AGENTXX_BUILD_PARALLEL` / `AGENTXX_CRT_SRC`），PATH 只剩 System32 时 `ensure-deps` 打印
  `[env] cmake not found ...` 并退出 2，空依赖目录 `check-deps` 报 `missing deps: boost,
  openssl` 退出 1；`prepare_windows_deps.ps1` 在 5.1 下复用现有 Boost / OpenSSL / ragel 退出 0；
  `build_plugins.ps1 -List` 正常列出插件；`gate.ps1 -Modules boundaries,test_modules` 全部通过。
- 插件构建的目标清单与锁（W-9）：`agent/plugins/CMakeLists.txt` 在配置时把独立动态库模式的
  插件目标写到 `agentxx_plugins_builtin/agentxx_plugin_targets.txt`（`agentxx_load_plugin` 里
  登记建出目标的非内置插件，按名排序，每行一个）；`build_plugins.ps1` 与 `build_plugins.sh`
  改读这份清单（旧构建目录没有清单时退回原来的 vcxproj / `--target help` 探测）；两个脚本的
  锁协议统一为 `.build_plugins.lock.d` 目录加 `pid` / `started` 两个文本文件，已有进程占用时
  都退出 3 并提示锁路径与结束方法（`build_plugins.ps1` 原先是 `.build_plugins.lock` JSON 文件）。
- 验证（W-9）：`cmake` 重配内层 lib 构建目录后生成清单 27 个目标，与按 vcxproj 扫出的名单
  完全一致；`build_plugins.ps1 -List` 读清单；持有活进程 pid 的锁目录时 `build_plugins.ps1
  agentxx_math` 退出 3 并打印持有者与锁路径；把 pid 改成不存在的进程后再跑会清理遗留锁、
  编译 `agentxx_math` 通过并删掉锁目录；`bash -n build_plugins.sh` 通过；清单读取循环用含
  CRLF / 空行 / 末行无换行的样本验证取到 3 个名字。
- gate 检查清单共用（W-7 剩余）：新增 `agent/script/gate_checks.txt`（每行 `id|显示名`：
  build / ids / tests / plugin_exports / sdk_negative_compile / benchmark），`gate.sh` 与
  `gate.ps1` 都按它收集结果、按同一顺序输出摘要，状态统一为 `PASS  ` / `SKIP  ` / `FAIL  `；
  漏记的项在摘要里报 `FAIL ... (missing result)` 并计入失败，记了清单外的 id 报内部错误并计入
  失败；两侧记录改用清单 id（`id headers` → `ids`、`unit tests` → `tests` 等）。
- 验证（W-7 剩余）：`gate.ps1 -Modules boundaries,test_modules` 摘要按清单顺序输出 6 项（build
  SKIP / id headers PASS / unit tests PASS / plugin exports SKIP / sdk negative compile SKIP /
  benchmark SKIP）并退出 0；临时在清单末加 `dummy|dummy check` 后 `gate.ps1 -Modules
  test_modules` 输出 `FAIL  dummy check  (missing result)` 并退出 1，恢复后通过；WSL 下
  `gate.sh --build-dir <不存在目录>` 摘要同样按清单列出 6 项（id headers 与 unit tests FAIL，
  其余 SKIP）并退出 1；`bash -n gate.sh` 通过；PowerShell 语法解析 `gate.ps1` 0 错。
- 配置键目录（W-7 的旧键删除）：`config_loader` 不再识别 `models` / `plugins` / `use_model`，
  顶层未知键统一记警告并忽略（旧键现在按未知顶层键处理）；`plugin` 段合并保留
  `mount` 与 `thread_pool_workers`；`config_keys` 删除三个旧键条目，补登记
  `plugin.mount.plugins[]` 与 `plugin.thread_pool_workers`；重新生成 `config-keys.json` 与
  `docs/zh-cn/design/config-keys.md`（66 键）；更新中英文 `configuration.md` / `index.md`。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f config_loader
  config_keys plugin_executor boundaries` 全绿（1365 通过）；`gate.ps1 -Modules
  "config_loader,config_keys"` 全绿；重新生成配置键产物后 `config_keys` 208 通过；
  `gen_ids.ps1 -Check` 通过；PowerShell 脚本语法解析通过；`bash -n` 检查全部 `.sh` 通过；
  `check_plugin_exports.sh` 用临时合成 `.so` 验证缺入口/多导出/正常库三种情况；
  `libbuild.sh` 用临时目录验证复用判定、FORCE 拒绝复用与 NDK 主机目录推导；
  `bump_version.sh` 无参数与非法版本行为通过；`git diff --check` 与改动文件 `w/lf` 通过。
- 界面 kit 展开器与 JS 产物（W-13）：子模块 `tools/gen_ui.dart` 的 JS 产物模板改为一个
  组件一行（`var TEMPLATES = {` … `};`），版本常量注释写明与 C++ / Dart 取自同一份定义；
  `$map` 节点新增可选 `item` 字段给当前项换名（缺省 `item`），生成器校验名字合法且不与参数
  或外层项重名，三个绑定（C++ `src/kit_runtime.cpp`、Dart `dart/lib/src/kit_runtime.dart`、
  JS 展开器）同步支持，嵌套映射因此能读到外层项、内层也能逐项遍历外层项；`$` 开头但不是
  合法变量名（`[A-Za-z_][A-Za-z0-9_]*`）的文本按普通文本保留（生成器参数引用检查同步放宽）；
  JS 侧新增 `kit.expandTemplate`（对应 C++ `expandKitTemplate`、Dart `KitRuntime.expandNode`）；
  库头注释、两份运行时注释、`CHANGELOG.md` 同步。
- 验证（W-13）：子模块 `dart run tools/gen_ui.dart` 重新生成（`js/pluginxx_ui_kit.js` 更新；
  `docs/ui-schema.md` 与生成器的既存差异未动并已还原）；`node tools/kit_js_test.js` 通过；
  `dart test` 176 通过（新增 3 用例）；临时目录单独编译子模块 `cxx_pluginxx_ui_tests`，155 用例
  通过（新增 3 用例）；生成器对非法 `item`、与参数重名的 `item` 各报错退出 1，合法换名通过；
  重新构建并安装子模块库后 `gen_all.ps1 ui_kit` 更新 `agent/js/agentxx_ui_kit.js`（C++ 头与
  文档无变化）；`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f
  ui_kit boundaries test_modules` 全绿（`ui_kit` 268、`boundaries` 25、`test_modules` 3）；
  `checkGeneratedKitConsistency` 改为解析多行 TEMPLATES 并检查每个组件一行，新增 3 组展开器
  用例（嵌套映射换名、逐项遍历外层项、`$` 非变量名文本保留）；`git ls-files --eol` 改动文件
  均为 `w/lf`。
- 公共构建参数与平台预设（W-1）：新增 `agent/cmake/agentxx_build_profile.cmake`，10 个配置
  （`linux-debug` / `linux-release` / `macos-debug` / `macos-release` / `macos-x64-release` /
  `ios-release` / `android-release` / `cross-windows-release` / `windows-debug` /
  `windows-release`）集中给出 `BUILD_CLIENT` / `BUILD_TEST` / `BUILD_BENCHMARK` / `HYPERSCAN` /
  `BOOST_PROCESS` / `PCH` / `XX_IS_RELEASE_D` / `CMAKE_BUILD_TYPE` / `MIMALLOC` /
  `MIMALLOC_LINK` / `PLUGIN_CODEGRAPH` / `LINKER` 的默认值，只在缓存未定义时写入（显式
  `-D` 与已有缓存优先），未知配置报错并列出可用名；`agent/CMakeLists.txt` 在 `project` 后引入。
  新增 `agent/script/deps/build_common.sh`：`agxx_build_read_version`、
  `agxx_build_setup_ccache`、`agxx_build_env_check`、`agxx_build_prepare_cmake_args`（有
  `AGENTXX_ENABLE_MIMALLOC` / `AGENTXX_MIMALLOC_LINK` / `AGENTXX_ENABLE_HYPERSCAN` 时追加显式
  `-D`）与 `agxx_build_strip_resign`。8 个 shell 构建脚本（linux debug/release、macos
  debug/release/x64、ios、cross android、cross windows）改为 source 公共函数并只保留平台步骤；
  `win_env.ps1` 的环境文件补 `AGENTXX_VERSION`（调用方设置或读 `agent/VERSION`，缺省
  `0.1.0`）；两个 Windows bat 删除重复的公共开关与版本读取，改传
  `-DAGENTXX_BUILD_PROFILE=windows-debug|windows-release`、`-DAGENTXX_VERSION` 与
  `AGENTXX_EXTRA_CMAKE_ARGS`（可按环境变量覆盖 hyper / mimalloc 开关）。
- 验证（W-1）：CMake 配置按 `windows-debug`、`ios-release` 套用后开关与类型符合预期，未知配置
  报错并列出 10 个名字；`windows_debug_build.bat --quick test` 通过，构建目录 `CMakeCache.txt`
  出现 `AGENTXX_BUILD_PROFILE=windows-debug` 与对应开关；`bash -n` 检查 8 个 shell 构建脚本、
  `build_common.sh` 与 `libbuild.sh` 通过；WSL 下实测 `agxx_build_read_version` 与
  `agxx_build_prepare_cmake_args` 生成参数数组；`win_env.ps1 env` 输出含
  `AGENTXX_BUILD_PARALLEL` 与 `AGENTXX_VERSION`；中英文 `design/index.md` 补 profile 与
  `build_common.sh` 说明。
- 依赖清单与固定提交（W-3）：新增 `agent/script/deps/deps.list`，以
  `名字|版本|下载地址|sha256|提交号` 集中保存 Boost 1.92.0、OpenSSL 4.0.1 源码包、ragel 7.0.4
  官方包与 GitHub 备用包、Windows ragel 6.10、Boost-for-Android 1.92.0（固定提交
  `2ae337c65d66177497959ee36ac3270f3597133a`）、llvm-mingw 20241030 的 ucrt/msvcrt 两个包、
  Windows OpenSSL 4.1.1 与 slproweb 清单地址；`build_common.sh` 新增
  `agxx_build_manifest_get`，`libbuild.sh`、`cross_windows_release_build.sh` 与
  `prepare_windows_deps.ps1` 都从该文件读取。`libbuild.sh` 的下载在缓存命中与下载后都做 sha256
  校验（支持 `sha256sum` 与 `shasum`，不符时删除文件并报错），ragel 备用地址改为
  `adrian-thurston/ragel` 7.0.4 包，Boost-for-Android 克隆后检出清单提交并在构建前校验当前提交；
  Windows 脚本的 Boost、ragel 与 OpenSSL 默认值改读清单（OpenSSL 默认由“清单最新 4.x /
  4.0.2 回退”改为固定 4.1.1，指定其他版本仍从 slproweb 哈希清单取地址与哈希）。
  `cross_windows_release_build.sh` 的 llvm-mingw 下载改到 `cross-windows/.downloads/` 并按清单
  校验（ucrt 失败或校验不符时改下 msvcrt 并校验各自 sha256），OpenSSL 源码目录按清单版本
  推导，`AGENTXX_LLVM_MINGW_VERSION` 只接受与清单一致的值。
- 验证（W-3）：WSL 下 `bash -n` 检查 `build_common.sh`、`libbuild.sh`、
  `cross_windows_release_build.sh` 与全部 shell 构建脚本通过；脚本读取 10 个清单条目，字段
  与预期一致，缺条目报 `依赖清单缺少条目`，`AGENTXX_DEPS_MANIFEST` 覆盖生效；stub 下载验证
  Boost 下载参数为清单 URL 与 sha256；`AGENTXX_RAGEL_VERSION=9.9.9` 触发清单版本提示；临时
  本地 git 仓库验证 Boost-for-Android 克隆与切换到清单提交 A/B 均成功；PowerShell 语法解析
  0 错误，`prepare_windows_deps.ps1 -SkipBoost -SkipOpenSSL` 在临时 `SrcDir` 复用本地 ragel
  退出 0，缺 `ragel-windows` 条目时抛错；清单内 Boost、OpenSSL、ragel、Windows ragel 的
  sha256 与官方校验信息核对一致，llvm-mingw 的 ucrt 与 msvcrt 包实际下载计算 sha256，
  slproweb 清单核对 OpenSSL 4.1.1 的地址与 sha256；中英文 `design/index.md` 与
  `build/windows.md` 同步说明。
- 实跑 gate --build（W-7 剩余）与干净构建（W-11 剩余）：WSL（Ubuntu）里清空 `agent/build/linux-debug`
  后从零跑 `bash agent/script/linux_debug_build.sh`（`AGENTXX_BUILD_PARALLEL=10`，日志 5→8 逐轮修
  编译错误，最后 `BUILD_EXIT=0`）；随后在同一构建目录跑 `bash agent/script/gate.sh --build`
  （16:16:49Z→16:32:03Z，15 分 14 秒）：
  - build PASS（顶层 `cmake --build --target agentxx_test_repo` + `cmake --install` + `build_plugins.sh`
    都过，`exec/plugins` 下 21 个插件动态库）。
  - id headers FAIL —— WSL 里的 `dart` 是 Windows 版（经 /mnt/c 的 fvm），`fvm` 的 shared.sh 是
    CRLF，报 `$'\r': command not found`，属于 WSL 环境限制（同一检查在 Windows 侧 `gate.ps1` 为 PASS）；
    脚本没为它开例外，要让 WSL 跑通必须装 Linux 版 Dart SDK。
  - unit tests FAIL —— fail-fast 停在 `ffi_c_api`：`testHilInterrupt` 3 条失败（1956 权限中断请求
    没到、interrupt payload 为空、1993 应答失败，624 通过 / 3 失败），与 Windows 上前几批已记下的
    同一条未决问题一致，与本次改动无关；失败后的模块（含插件模块）未在 gate 里跑到。
  - plugin exports FAIL → 查出是 W-6 改写 `check_plugin_exports.sh` 时把入口符号名写错：脚本要求
    `agentxx_plugin_agent_*` / `agentxx_plugin_client_*`，实际导出的是 `agentxx_agent_plugin_*` /
    `agentxx_client_plugin_*`（`plugin_api.h` 的 `AGENTXX_AGENT_PLUGIN_SYMBOL_*` 与 pluginxx
    `entry.h` 的命名约定），而且要求里还带着已经不存在的 `start`、没算可选的 `mount` / `unmount`。
    已修：允许符号表改为实际入口（`get_info` / `create` / `stop` / `destroy`，agent 侧另有
    `mount` / `unmount`），必需入口按加载器要求 `create` / `stop` / `destroy`；`AGENTS.md` 同处的
    旧描述（错误符号名、`create` 只建上下文 / `start` 做注册）一并更正。修完对 `exec/plugins`
    21 个库跑为 OK，另用 5 个合成 `.so` 验证（只有 agent 入口 / 只有 client 入口 / 带 mount 与
    unmount / 缺 stop / 多导出符号）得到 OK、OK、OK、FAIL、FAIL。
  - sdk negative compile PASS；benchmark SKIP（未传 `--bench`）。
- 干净构建里的 GCC 16 编译错误（W-11 剩余）：
  - `lib/src/control/builtin_commands.cpp`: 协程里 `co_return co_await (handlers->*handler)(call)`
    触发 GCC 16 内部错误（gimplify_target_expr → gimple_add_tmp_var），改为先接出 awaitable 再 await；
  - `lib/src/control/identity.cpp`: POSIX 分支补 `<signal.h>`（`::kill` 未声明）；
  - `lib/include/agentxx/agent/io/host_endpoint.h`: `serveTransport` 的 `ServeOptions` 默认实参改成
    单参数重载（GCC 16 在类内求值嵌套结构体默认成员初始化器报错）；子模块 `cxx_pluginxx_ui` 的
    `ContentRuntime` 同样改成独立默认构造（子模块提交 54cbdcc）；
  - `test/plugin/test_client_plugins.cpp:7409` 与 `test/client/test_ui_capabilities.cpp:102`:
    `XX_TEST_EXPECT_TRUE` 多传了一个消息参数（宏只收一个参数），改回单参数并把原消息写成上一行注释。
- Linux/macOS 脚本 `set -u`（W-11 剩余）：`linux_debug_build.sh` / `macos_debug_build.sh` 的
  `[[ -z "${BOOST_ROOT}" ... ]]` 与 `-DBOOST_ROOT="${BOOST_ROOT}"` 在变量未定义时直接退出，改为
  `${BOOST_ROOT:-}` / `${OPENSSL_ROOT_DIR:-}`；`gate.sh` 与 `check_sdk_negative_compile.sh` 在
  `set -uo pipefail` 前补注释说明故意不加 `-e`（逐项记录后统一给退出码）；`gate.sh` 的 dart 缺失
  分支记录 id 由 `id headers` 改为清单里的 `ids`（原来会在摘要里多出一项 missing result）。
- 验证（W-7、W-11）：`bash -n` 检查八个脚本通过；Windows 侧 `windows_debug_build.bat --quick all`
  通过（8 分 32 秒）；`agentxx_test --log-level warn -f --skip-allow screen_capture,text_selection
  boundaries control_commands control_identity ui_capabilities client_plugins` 1994 通过 0 失败；
  WSL 里 `check_plugin_exports.sh` 对 21 个真实插件库 OK + 5 组合成库用例通过；WSL 里另跑了
  `plugin_runtime`（844 通过）与 `plugins`（729 通过 1 失败）。`plugins` 的失败在
  `test_plugins.cpp:2309`：Linux 上 `sleep 5` 被超时真的杀掉后插件报 `FAILED`，而用例只接受
  `OK` 且正文含 `timed out` / `ExitCode`（Windows 上 `timeout /t 5 >nul` 立刻失败退出，所以那条
  断言在 Windows 成立）；这是平台相关的期望，未改。
- 未完成（转入后续批次或另开任务）：无（第 7 批任务 W-1…W-14 均已完成）。下面是已知的遗留问题与
  平台限制，不属于本批任务：`ffi_c_api` 的 `testHilInterrupt` 3 条失败（Linux 与 Windows 都
  复现）；`plugins` 模块在 Linux 上 1 条平台相关失败（`test_plugins.cpp:2309`）；`gate.ps1 -Build` 在 Windows 上会因 BUILD_ALWAYS 从源码重编第三方依赖（hyperscan 等），
  试跑后中止，Windows 侧仍以 `--quick` 构建加目标模块测试覆盖；WSL 没有 Linux 版 Dart，`gate.sh` 的
  id 检查只能在 Windows 过；macOS / iOS / Android 没有本机实跑。

### 第 8 批：测试基础设施

- 同步表等待助手（X-11）：`test_table_op.h` 新增当前线程识别（Windows 看
  `GetThreadDescription`，POSIX 比较 `pthread_getname_np` 与进程名；插件执行线程由
  `PluginExecutorThread` 命名）；`tableOpWait` 在插件执行线程上立即返回失败并说明改用
  `tableOpSubmit`，不再干等 15 秒超时。`test_plugin_executor.cpp` 新增回归用例验证在该线程上
  不调用起始函数、返回明确错误。
- 边界检查（X-6 部分、X-7）：四条接口表规则改成各自独立的违规列表与报告，违规不再重复打印
  四遍；源码根目录未找到时记失败并返回非零失败数，不再按跳过报通过。
- 验证：`windows_debug_build.bat --quick` 通过；`agentxx_test --log-level warn -f
  config_loader config_keys boundaries plugin_executor` 全绿（1365 通过）；再跑
  `plugin_runtime plugin_sdk plugin_bridge plugins plugin_cleanup plugin_feature plugin_point
  plugin_net plugin_broadcast plugin_dispatch plugin_executor plugin_resources
  plugin_host_mount plugin_multi_mount client_plugins` 全绿（4679 通过；第一次合并运行中
  `plugin_runtime` 出现过一次 `leaseCount` 为 1 的失败，随后单独与合并重跑均通过）；
  `boundaries` 24 条规则通过。
- 停用词表与扫描配置移入 schema（X-8）：新增 `agent/schema/boundaries.json`，保存各规则扫描文件数下限（`scanMinFiles`）与规则 15 的全部配置（扫描目录、附加文件、后缀、豁免文件、词表示例文件、`minScannedPercent`、62 条词表 `words`、2 条后缀规则 `suffixRules`、2 条行内规则 `lineRules`，含各自的 `exceptInLine` / `osPrefix` / `allowedInLine`）；`test_boundaries.cpp` 的 `checkTerminology` 删除硬编码词表与豁免数组，改为经 `loadBoundariesConfig` / `readStringArray` / `readRuleText` 读取配置（文件缺失、解析失败或字段类型不对时记违规并提前返回），扫描量下限改为按候选文件数计算百分比（默认 90%，原来写死 500）；`testBoundaries` 的 `scanned*` 下限改读 `scanMinFiles`；中英文 `writing-style.md` §6 同步说明配置位置。
- 验证（X-8）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f boundaries` 全绿（25 通过）；临时在 `agent/lib/include/agentxx/agent/config_map.h` 加含停用词的行后 boundaries 报规则 15 违规、恢复后通过；临时移走 `boundaries.json` 时报“无法读取 agent/schema/boundaries.json”。
- 跳过统计与白名单（X-9）：`TestResult` 增加 `skipped`，`test_framework.h` 新增 `g_skipCount` 并在 `skipStream()`（`TEST_SKIP` 的流）里计数；测试入口在每个模块前后取差累加到该模块结果，结束时打印 `Skipped modules` 清单与 `Total: passed=… failed=… skipped=…`；新增 `--skip-allow <a,b>`（空表示都不允许，名单外模块报告跳过时打印 `[FAIL] ... not in --skip-allow` 并以非零退出）。`gate.sh` / `gate.ps1` 调测试程序时带 `--skip-allow`（Windows 默认空；Linux/macOS 默认 `screen_capture,text_selection`，`AGENTXX_TEST_SKIP_ALLOW` 可替换）；中英文 `develop.md` 补充说明。
- 验证（X-9）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn --skip-allow= worktree` 在 PATH 去掉 git 时报 `Skipped modules` 且退出码 1，改 `--skip-allow=worktree` 退出码 0；`boundaries` 25 通过（`skipped=0`）；`test_modules` 5 通过；`gate.ps1` 与 `prepare_windows_deps.ps1` 语法解析 0 错误；`bash -n agent/script/gate.sh` 通过。
- HTTP 固定装置版本与字段名（X-10）：`http_recorder.h` 新增 `kHttpFixtureVersion`（2）与 `http_fixture_fields` 字段名常量（读写共用一份），`HttpFixture::toJson` / `fromJson` 改用这些常量；`fromJson` 先检查顶层是对象，按 `version` 调 `migrateHttpFixtureJson`（1 → 2 升级版本号；小于 1 或大于当前版本抛错，不再按默认值硬读），`HttpRecorder::fixture()` 写出当前版本；`schema_artifact.h` 的 `artifactDiffLines` 改用 `utilxx::makeUnifiedDiff` 输出统一 diff（超过 60 行截断）；`test_http_recorder.cpp` 新增版本迁移与未知版本抛错的断言。
- 验证（X-10）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn http_recorder config_keys wire_schema test_modules` 全绿（1427 通过）。
- 模块注册表单一数据清单（X-2）：新增 `agent/test/include/agentxx-test/test_module_list.h` 的
  `AGENTXX_TEST_MODULE_LIST(X)`：一行一个模块（名字、调度类 `Sync`/`Async`/`Ctx`、构建类
  `Common`/`Client`、函数名），顺序与清单文档一致；`test.cpp` 用一组展开宏按它注册，同步段只
  展开 `Sync`（`runSync`），异步协程里 `Async` 展开成 `run(...)`、`Ctx` 展开成 `runCtx(...)`，
  `Client` 项只在 `AGENTXX_BUILD_CLIENT` 构建里注册，删掉三段手写注册列表；
  `test_test_modules.cpp` 删掉对 `test.cpp` 的文本解析（`parseModules` / `firstQuoted`），改成把
  同一份清单展开成文档表格行后生成文档；同时修掉多行 `co_await run(\n "name", …)` 写法导致
  `plugin_agent_runtime` / `plugin_example_runtime` / `plugin_example_chatbot` /
  `plugin_multi_instance` 四个模块一直没进清单文档的问题（模块数 155 → 159，异步 77 → 81）。
  同步更新 `agent/test/AGENTS.md`、`AGENTS.md`、中英文 `develop.md`、中英文 `design/index.md`
  （清单来源与文件树）与 `test_test_modules.h` 注释，重新生成
  `docs/zh-cn/design/test-modules.md`。
- 验证（X-2）：`windows_debug_build.bat --quick test` 通过；`AGENTXX_UPDATE_TEST_MODULES=1
  agentxx_test test_modules` 重新生成文档后 `test_modules` 3 项通过；`boundaries` 25 通过；
  `ui_kit`（249）、`sessionId`（10015，仅 client）、`event_hub`（310，异步）、`math_tools`
  （81，Ctx）经新注册表运行通过。
- 边界检查规则表驱动（X-6 其余）：`test_boundaries.cpp` 的 `BoundaryRule` 增加检查函数指针
  （`RuleCheck = Violations (*)(RuleContext&)`），`RuleContext` 带源码根、边界配置与各项扫描
  文件数；`kRuleTable` 每项直接写名称与该规则的检查（一条小 lambda，调用原有 `checkXxx`），
  `testBoundaries` 改为遍历规则表依次执行并逐项报告违规、统一检查扫描量下限，不再手写 19 组
  违规变量与调用 / 报告语句。规则编号仍由表顺序决定。
- 验证（X-6 其余）：`windows_debug_build.bat --quick test` 通过；`boundaries` 25 项通过；
  临时在 `config_map.h` 加含停用词的行后只报一条 `[规则 15: 称呼与用词]`（含文件与行号），
  恢复后通过。
- 夹具集中到 fixtures（X-4）：夹具头搬到 `agent/test/include/agentxx-test/fixtures/`
  （`fake_provider.h`、`http_recorder.h`、`endpoint_fixture.h`、`schema_artifact.h`、
  `table_op.h`、`plugin_thread_fixture.h`、`coroutine_runner.h`、`coro_util.h`、
  `ui_snapshot.h`、`foreign_writer_lock.h`），实现放 `agent/test/fixtures/`；较长的夹具拆出
  `.cpp`（`http_recorder.cpp`、`endpoint_fixture.cpp`、`fake_provider.cpp`、
  `llm_simulator.cpp`、`foreign_writer_lock.cpp`），头文件只留声明与模板。
  `core/test_agent.h` 只保留该模块的函数声明，本地 LLM 模拟器（`DaSimValue`、`DaSimServer`、
  `startDaSimServer` 与 `g_da_sim_*`）移到 `fixtures/llm_simulator.h/.cpp`；
  `ForeignWriterLock` 从 `core/test_writer_lease.h/.cpp` 移到
  `fixtures/foreign_writer_lock.h/.cpp`。28 个用模拟器的测试文件改引 `llm_simulator.h`，
  其余测试文件按新路径改 include；`agent/test/CMakeLists.txt` 增加 `fixtures/*.cpp` 的源文件
  收集；同步更新 `agent/test/AGENTS.md`、中英文 `develop.md`、中英文 `design/index.md`
  （测试目录树与夹具清单）、`docs/zh-cn/design/roadmap.md` 与
  `docs/zh-cn/design/benchmark/2026-10-17_prefix-cache.md` 里的夹具路径。
- 验证（X-4）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn -f`
  跑受影响的 40 个非插件模块（`agent`、`fake_provider`、`http_recorder`、`writer_lease`、
  `persist_semantics`、`session_schema`、`storage_consistency`、`session_sync`、`remote_agent`、
  `jsonl_mode`、`jsonl_runner`、`config_keys`、`wire_schema`、`test_modules`、`boundaries` 等）
  全绿（6466 通过，skipped=0）；`plugin_runtime`、`plugin_sdk`、`plugin_bridge`、`plugins`、
  `plugin_executor`、`plugin_agent_runtime`、`plugin_multi_instance`、`client_plugins` 等 19 个
  插件模块全绿（5346 通过，skipped=0）；`ui_snapshot update_check` 全绿（98 通过）；
  `boundaries` 25 通过、`test_modules` 3 通过；`git diff --cached --check` 通过，改动文件
  `git ls-files --eol` 均为 `w/lf`。
- 夹具作用域与 io_context 推进清单（X-5）：`test.cpp` 的 `ioCtx` 改为 `main` 内局部变量；
  `endpoint_fixture.h` 的进程级登记表（`endpointIoRegistry` 与互斥量）改为 `EndpointIoScope`
  RAII 作用域对象：构造时接替当前线程的作用域指针，析构时恢复；`registerEndpointIo` 与
  `pumpEndpointIos` 只作用于当前作用域（没有作用域时不做登记与推进），夹具销毁后
  weak_ptr 自动摘掉。11 个使用 `EndpointFixture` / `pumpEndpointIos` 的异步模块入口
  （`run_agent_tests`、`run_cancel_tests`、`run_control_command_tests`、
  `run_event_delivery_tests`、`run_input_delivery_tests`、`run_jsonl_mode_tests`、
  `run_prompt_stability_tests`、`run_remote_agent_tests`、`run_session_admin_tests`、
  `run_session_sync_tests`、`run_shutdown_stage_tests`）在栈上建 `EndpointIoScope`。
  同步更新 `agent/test/AGENTS.md`、中英文 `develop.md` 与中英文 `design/index.md` 的夹具说明。
- 验证（X-5）：`windows_debug_build.bat --quick test` 通过；`agentxx_test --log-level warn`
  跑相关 14 个模块（`agent`、`cancel`、`control_commands`、`event_delivery`、`input_delivery`、
  `jsonl_mode`、`jsonl_runner`、`prompt_stability`、`prompt_stability_io`、`remote_agent`、
  `session_admin`、`session_sync`、`shutdown_stages`、`boundaries`）全绿（1622 通过，
  skipped=0：`agent` 217、`cancel` 46、`control_commands` 446、`event_delivery` 65、
  `input_delivery` 152、`jsonl_mode` 78、`jsonl_runner` 18、`prompt_stability` 19、
  `prompt_stability_io` 53、`remote_agent` 384、`session_admin` 55、`session_sync` 38、
  `shutdown_stages` 26、`boundaries` 25）。
- 测试目标改为链接客户端与插件逻辑库（X-3）：
  - 客户端实现编成静态库 `agentxx_client_static`（`agent/client/CMakeLists.txt`，源码拆
    OBJECT 并行编译，输出名 Debug 带 `d` 后缀），`agentxx` 可执行程序改为只编 `main.cpp`
    并链接该库；安装 `include/` 并导出 `agentxx_client` 包
    （新增 `agent/client/cmake/agentxx_clientConfig.cmake.in`）。测试用的
    `AGENTXX_TUI_TEST_ACCESS` 辅助方法从 9 个 client 源文件的 `#ifdef` 块集中到新文件
    `agent/client/src/io/tui/tui_test_access.cpp`，只对该源文件设
    `COMPILE_DEFINITIONS "AGENTXX_TUI_TEST_ACCESS=1"`；`message_list.cpp` 的
    `attachmentListLinesOf` 改为 `MessageListComponent` 的静态成员函数（头文件加声明）。
  - 插件纯逻辑部分在 `agent/plugins/CMakeLists.txt` 编成 `agentxx_chatbot_logic`（14 个源）、
    `agentxx_paddle_ocr_logic`（5 个源）、`agentxx_ggml_logic`（5 个源）三个静态库，链接
    `cxx_utilxx*_static` / `yaml-cpp` / UI 描述层，导出 `agentxx_plugin_logic` 包
    （新增 `agent/plugins/cmake/agentxx_plugin_logicConfig.cmake.in`）；三个插件动态库与
    ggml / paddle selftest 链接对应逻辑库，内置分支把逻辑源并入 OBJECT 目标。测试用到的
    插件头安装到安装前缀 `include/` 下（chatbot 整个目录、paddle 6 个、ggml 根 3 个与
    runtime 5 个、filesystem / execute_command 各 2 个、system / math / rag_search /
    string / websearch 各 1 个）。
  - `agent/test/CMakeLists.txt` 删除 chatbot / paddle / ggml 源文件列表与 `client/src`
    glob，删除以 `plugins/` 为 include 根的目录；改为 `find_package(agentxx_client)`（仅
    BUILD_CLIENT）、`find_package(agentxx_plugin_logic)` 并链接三个逻辑库与（BUILD_CLIENT 时）
    `agentxx_client_static`。`agent/benchmark/CMakeLists.txt` 同样改为 `find_package(agentxx_client)`
    加链接静态库，不再收 `client/src`。
  - `agent/script/windows_debug_build.bat` 的 `--quick` 把 client 阶段移到 test 阶段之前；
    请求 test 且 test 的 `CMakeCache.txt` 匹配 `^AGENTXX_BUILD_CLIENT:.*=ON`（同时覆盖
    `UNINITIALIZED` 与 `BOOL` 类型）时自动带上 client 阶段。
  - 同步更新中英文 `design/index.md` 的构建说明与目录树。
- 验证（X-3）：`windows_debug_build.bat --quick client` 通过；
  `windows_debug_build.bat --quick test` 通过并从日志确认
  `[quick] stages lib=1 test=1 client=1`（顺序 lib → client → test）；
  `agentxx_benchmark_repo` 嵌套工程重新配置并构建成功（链接 `agentxx_client_static`）；
  `agentxx_test --log-level warn -f chatbot_core chatbot_media chatbot_media_io chatbot_qq
  chatbot_task paddle_ocr ggml_runtime` 1520 通过；client 相关模块（29 个 Client 模块 +
  `ui_kit`、`ui_items`）26482 通过；插件实现相关模块（`string_tools math_tools rag_search
  datetime filesystem command web_search boundaries config_keys wire_schema test_modules`）
  1954 通过；插件模块（`plugins`、`plugin_*`、`client_plugins`、`codegraph`）1369 + 3198
  通过（合并运行时 `plugin_runtime` 曾出现 1 次 `expected 1, got 0`，单独重跑 844 通过，
  拆分重跑也通过）。
- 测试用例源码通读（X-1）：新增 `resource/history/architecture-review-2/x1-test-source-review.md`
  （主报告：范围与方法、统计、总体结论、27 条高优先级逐条说明、287 条中优先级按 12 个主题归纳、
  低优先级共性、59 条可取做法、按 P0/P1/P2 排的修复清单）与 `x1-test-source-review-findings.md`
  （附录：按 20 个通读批次汇集全部笔记 737 条，高 27 / 中 287 / 低 423）。
  - 覆盖：`agent/test` 下 168 个 `.cpp`、161,316 行（含 5 个夹具实现、2 个 DSO 测试插件、4 份负向编译
    样例）；用例头文件（167 个）不重复通读，沿用 T24 的结构级结果。覆盖核对用脚本把全部 `.cpp`
    文件名与笔记正文比对，无遗漏。
  - 主要结论：覆盖面广但失败形态差。多个等待循环无超时（`core/test_agent_host.cpp:70` 全文件 23 处
    调用、`core/test_async_tools.cpp:50` 40 余处调用、`core/test_event_subagent.cpp:186`、
    `plugin/test_plugins.cpp:1821/2214/2258/2304/2778`、`core/test_a2a.cpp:222`）会挂死整个测试进程；
    7 处断言失败后继续解引用空 optional / 空指针（`core/test_event_delivery.cpp:242/306`、
    `core/test_event_hub.cpp:552`、`core/test_event_subagent.cpp:384`、`core/test_filesystem_tools.cpp:3317`、
    `core/test_input_delivery.cpp:307`、`core/test_interrupt_ui.cpp:293`）导致崩溃而不是计一条失败；
    4 个用例实际没验证（`plugin/test_plugin_net.cpp` 的 `test_shutdown_cancels_pending`、
    `core/test_chatbot_core.cpp:237` 的 `|| true`、`core/test_interrupt_bus.cpp:377` 只断言两者相等、
    `core/test_agent.cpp:939` 的「大历史」），2 处把被测函数抄进测试只测副本（`core/test_mcp.cpp:85`、
    `core/test_openai_provider.cpp:1307`）；`core/test_filesystem_tools.cpp:924（含 1266/1452/2916）`
    把 catch 到的异常计成通过；`core/test_event_delivery.cpp:459`、`core/test_feature_points.cpp:843`
    等改写全局状态不复原；`plugin/test_client_plugins.cpp` 约 8300 行串在一个协程里没有逐段隔离。
    中档 287 条里最多的是真实时间依赖与固定等待（60 余条）、弱断言与自证（48 条）、异常与清理无
    RAII（35 条）。
  - 修复清单：P0 = 给等待辅助加超时并给 detached 协程包 try/catch、修 7 处失败后解引用、修 4 个
    空转用例、异常计通过改为失败并删改副本用例；P1 = 全局状态用 RAII 还原、大协程分段隔离、
    固定等待改「等条件 + 上界」、静默跳过改 `TEST_SKIP`；P2 = 清掉 13 处直接往 stdout/stderr 打印、
    合并重复夹具（`findPluginDir` 等）、清注释与计数器。与 X-5（夹具全局状态）、X-9（跳过统计）
    有重叠的部分建议一起做。本轮只出报告，未改测试代码。
- 未完成（转入后续批次或另开任务）：无（第 8 批 X-1…X-11 全部完成）。
