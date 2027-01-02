# Agentxx

C++23 实现的 AI Agent，编译器启用 C++26/C17。可编译为独立可执行程序、动态库或静态库，
只依赖基本系统库。支持 Linux x86_64、Windows 10+ x86_64、Android 5.0+、macOS，Linux 侧同时提供 WSL 扩展功能。

文档入口：

- [docs/README.md](docs/README.md)：文档目录、语言同步规则、任务记录格式
- [docs/zh-cn/design/index.md](docs/zh-cn/design/index.md)：主程序架构设计
- [docs/zh-cn/design/plugins.md](docs/zh-cn/design/plugins.md)：插件设计与接口表
- [docs/zh-cn/design/events.md](docs/zh-cn/design/events.md)：事件中心与后台任务
- [docs/zh-cn/design/control-plane.md](docs/zh-cn/design/control-plane.md)：控制面，含 `agentxx cli`、HTTP `/cli`、MCP 与进程身份
- [docs/zh-cn/design/tui.md](docs/zh-cn/design/tui.md)：TUI 实现
- [docs/zh-cn/design/ui-layer.md](docs/zh-cn/design/ui-layer.md)：界面描述层、适配与 kit
- [docs/zh-cn/design/ffi.md](docs/zh-cn/design/ffi.md)：FFI 接口
- [docs/zh-cn/design/configuration.md](docs/zh-cn/design/configuration.md)：配置与设置边界
- [docs/zh-cn/design/implementation-notes.md](docs/zh-cn/design/implementation-notes.md)：实现注意事项
- [docs/zh-cn/design/verification.md](docs/zh-cn/design/verification.md)：受检模块与形式化验证，含状态机、不变量与怎样跑 Lean 和 ESBMC
- [docs/zh-cn/develop.md](docs/zh-cn/develop.md)：开发指南，含测试、工具、中间件与编译排障

大幅修改代码时，更新对应设计文档；规则与文档冲突时以本文件为准，并修正文档。

## 1. 工作方式

### 1.1 先规划

改动跨多个模块、要改对外接口、或预计耗时较长时，先在 `resource/history/<任务短名>/` 下建
`index.md` / `plan.md` / `work.md`，格式见 [docs/README.md](docs/README.md) §3。

- 先写计划再动手；`plan.md` 的现状调查要写到文件与函数一级，写完通读一遍再开工。
- 每完成一步更新 `work.md`，写清改了哪些文件、怎么验证，不要攒到最后补。
- 收尾时补全验证清单与剩余事项；值得长期保留的结论搬进 `docs/zh-cn/design/`。
- 改一个函数、修一个明确的 bug 不需要建记录。

### 1.2 改代码的顺序

先读相关代码与文档，再改；改完构建或跑测试验证；最后复查改动并说明实际做了什么，
包括与要求不一致的地方、额外创建或修改的文件。

代码要能稳定运行在生产环境：常规用法与边界情况都要有测试；实现功能、插件接口、对外接口时，
非必要的限制条件先与用户确认，或在实现后列出可选项再询问。

编译尽量使用 `agent\script\` 内的编译脚本。

### 1.3 注释与用词

- 多行注释用 `///`，写法与用词见 [writing-style.md](docs/zh-cn/design/writing-style.md)；
  该文件同时是停用词对照表。
- 注释说明"为什么"和"注意什么"，不重复代码；不写任务编号、优先级标记。
- 继续使用 `XX_LOG` 输出日志，定义在 `agent/third_party/cxx_utilxx_base/include/utilxx_base/log.h`；
  不要用 `std::cout` / `std::cerr`，否则会打乱 TUI 显示。
- 需要时优先用 `std::string_view` 替代 `const std::string&`。
- 异常优先用 `agentxx::util::catchError` / `catchErrorAsync`，见 `agentxx/util/exception.h`；
  协程里不要用 `catch (...)` 忽略取消与中断。
- 修改代码后不自动执行 `clang-format`。

### 1.4 文件编码与换行

自己编写的所有文件统一 **UTF-8 无 BOM + LF**：代码、脚本、文档、`*.yaml` / `*.json` / `.env`、
schema 与生成物都一样。原因与写法见 [writing-style.md](docs/zh-cn/design/writing-style.md) §5。

- `agent/third_party/` 保留上游行尾与编码，只保证自己新增/修改的文件是 LF。
- 自检：`git ls-files --eol`，自己改过的文件应为 `w/lf`。
- Windows 侧 `Out-File` / `Set-Content` / 记事本默认写 CRLF，需要显式选 LF、不加 BOM。

### 1.5 不要改动的内容

- 非必要不修改 `agent/third_party/` 内的代码；改了就要删除 build 里对应目录让 CMake 重新编译。
- `resource/history/` 是历史记录，整理文档、批量改命名时不修改里面的文件。
- 不手工修改 build 目录里的文件，编译时可能被覆盖。

### 1.6 提交

一次提交只做一件事，信息用中文写成 `范围: 做了什么`，例：`插件: 工具结果改为两段上报`。
文档替换与代码修改分开提交；生成物与生成脚本一起提交。格式见
[writing-style.md](docs/zh-cn/design/writing-style.md) §4。

## 2. 代码结构

| 路径 | 内容 |
|---|---|
| `agent/lib` | libagentxx：`BaseAgent` / `CodeAgent`、会话、节点、中间件、工具、插件管理、事件中心 |
| `agent/client` | `agentxx` 可执行程序：CLI / TUI / JSONL / server 运行形态，TUI 渲染 |
| `agent/test` | `agentxx_test`：所有测试模块 |
| `agent/benchmark` | `agentxx_benchmark`：资源与性能基准 |
| `agent/plugins` | 内置插件与示例插件，内置插件含文件系统、命令、聊天机器人等 |
| `agent/third_party` | 第三方依赖 + 自研的 `cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx*` |
| `agent/schema` | 生成物的源定义，如 UI kit |
| `docs` | 中文/英文文档 |
| `resource/history` | 任务记录，不参与批量整理 |

关键类型：

- `BaseAgent`，见 `agent/lib/include/agentxx/agent/base_agent.h`：ReAct 循环与会话执行；
  `CodeAgent` 在它基础上加编程工具与中间件。
- `AgentContext`，见 `agentxx/agent/context.h`：每个 agent 的上下文，挂会话、工具、插件管理器、
  事件中心、功能埋点、统计数据。
- `PermissionGroupState`，见 `agentxx/middlewares/permission_group.h`：一个根一份的权限状态
  （规则表、权限模式、根默认授权策略、会话覆盖与创建者关系），派生 agent 共用；授权策略
  `AccessPolicy`（`ask` / `allow` / `deny`）按会话解析，运行期设置入口是控制命令与 FFI 的
  `permission.set_access_policy`；需要询问时先走功能埋点 `agentxx.agent.interrupt`，再经会话
  总线问界面。
- `AgentHost`，见 `agentxx/agent/agent_host.h`：进程级管理对象，持有插件管理器、模型注册表、
  后台任务管理器，并管理多个根 agent。
- `HostEndpoint` / `AgentEndpoint` / `SessionRuntime`，见 `agentxx/agent/io/host_endpoint.h`：
  服务端端点，挂在 `AgentHost` 上；一条连接按 `(agentId, sessionId)` 寻址，每个会话都属于某个根
  （`agentId` 是所属根 id）；连接表（角色、能力、关注集合、广播订阅、host tool 名表）在
  `HostEndpoint` 里，`SessionRuntime` 按会话负责 delta 缓冲、关注状态与重连重放，并实现
  `SessionIO`。`SessionRuntimeOptions` 可给会话指定自己的 agent、会话种类（`agent` 根会话 /
  `subagent` 派生会话，见 `agentxx/base/session_kind.h`）与 `agentType`；派生会话与根会话同一套
  驱动，`AgentSessionRecord` 只做登记，回收见 `AgentHost::sweepAgentSessions`。
- `EventHub`，见 `agentxx/event/hub.h`：事件中心；`AsyncWorkManager`，见
  `agentxx/agent/async_work.h`：后台任务，`AsyncWorkSpec` 只有工具任务一种（`toolName` /
  `toolArgs` 加队列、时限、回调）。
- 工具启动方式：`XXToolBase` 的 `LaunchMode`（`Both` / `SynchronousOnly` / `AsynchronousOnly`，
  `extra["launchMode"]`，见 `agentxx/tools/tool.h`）与插件 `AgentxxPluginToolSpec::flags` 的两个
  位；`agentxx_agent_run` 只能经 `agentxx_async_run` 启动，直接调用被拒。
- `AgentIOBase` / `ClientAgentIOBase`，见 `agentxx/agent/io/agent_io.h`：端点基类只管连接处理
  （收包循环与按连接发送）；client 端点（TUI / CLI / 嵌入式）继承 `ClientAgentIOBase`。两端点经
  transport 双向通信，可以是进程内 channel 或远程 WebSocket。
- `SessionIO`，见 `agentxx/agent/io/session_io.h`：交给 `BaseAgent` 的会话输出口（发布消息、
  中断询问、会话总线绑定），由 `SessionRuntime` 实现。

细节见 [design/index.md](docs/zh-cn/design/index.md) 的代码结构一节。

## 3. 硬性规则

### 3.1 分层与数据归属

- client 端（TUI/CLI）只做界面渲染与用户交互；数据来源、消息插入尽量由 agent 提供。
- 支持 client + agent 同进程，两者在线程间交互；也支持 client 连远程 agent server，走 WebSocket。
- `会话 IO`、`CancelToken`、上下文统计、模型选择各自独立记录，按 `thread_id` 取值。
- 会话是 LLM 上下文的唯一权威：图状态里没有 `messages` 通道；写上下文只经
  `Session::appendMessages` / `replaceMessages` / `truncateMessages` 一族入口。
- 展示历史 viewMessages 由 agent 唯一写入；客户端只按 op 维护副本，op 有追加文本、整条
  upsert、丢弃流式项，不写归组、合并一类规则。详见 [index.md](docs/zh-cn/design/index.md) 的
  "展示历史与客户端副本"。
- 工具结果成败只看 `ToolResult::status`；`text` 只给模型读，不要在里面写 `[Error: ...]`，
  这种排版由执行层统一负责，也不要返回 `{"error": ...}`。

### 3.2 线程模型

- 每个 agent 在自己的 io 线程上以协程交错执行多个会话，不靠线程锁保护会话状态。
- 插件代码跑在插件执行线程，不跑在主程序 io 线程；两边都不允许同步等对方，要用协程或回调。
- asio 对象必须在所属 io_context 之前析构，不然收尾可能卡死或访问已释放内存，
  见 [implementation-notes.md](docs/zh-cn/design/implementation-notes.md) §5。

### 3.3 插件

- 主程序与插件之间只能是纯 C ABI；不传递标准库或复用代码里的结构体。
- 插件必须导出生命周期入口：agent 侧为 `agentxx_agent_plugin_{get_info,create,stop,destroy}`，
  另有可选的 `_mount` / `_unmount`；client 侧为 `agentxx_client_plugin_*`。`create` 合并了
  构造与注册，`stop` 撤销自管资源，`destroy` 只释放本地对象。缺 create/stop/destroy 任一
  入口的插件拒绝加载。
- 同一动态库可被多个 agent 各建一个实例：禁止可变全局/函数级 static；实例状态只放实例
  堆块，回调经 `spec.user_data` 恢复；接口表查询结果存实例上下文。这三条是多实例的硬性规则。
- agent 级注册只能在插件 `mount` 回调里做，包括工具、权限、功能埋点实现行、提示词、图、资源、
  广播订阅；在 `create` 里做会返回 `AGENTXX_RESULT_ERROR_NO_AGENT`。
- 接口表只允许在表尾追加成员：基线不动、`VERSION` +1、读取用 `interfaceHas`；重排、改签名、
  删成员要换 IID。每张表有四件套：IID / `struct_size` / `VERSION`+`MIN_VERSION` /
  `BASELINE_SIZE`，这四项与成员顺序由 `boundaries` 校验。
- 表 IID 一律点分且由主程序定义：通用表在 `agentxx/plugin/api/agentxx_table_ids.h`
  (`agentxx.log` 等 9 条)，共享表 (`agentxx.net` / `agentxx.kind` / `agentxx.client.ui_content`)
  在 `agentxx_shared_table_ids.h`，业务表与表结构体同头 (`agentxx.agent.*` / `agentxx.client.*`)。
  插件框架只给表结构体、版本号与基线；表 IID 经 `TableIds` 模板参数 (`agentxx/plugin/plugin_table_ids.h`)
  交给框架的通用表分发。`PLUGINXX_APP_NAME` 只决定 `PLUGINXX_APP_ID` 与框架默认官方前缀
  `appIdPrefix()`；agent 与 client 管理器构造时分别 `setOfficialPrefix` 成 `agentxx.agent.` /
  `agentxx.client.`，官方能力 id 也按端分前缀（如 `agentxx.agent.system_usage` /
  `agentxx.client.system_usage`）。
- 工具在访问路径前自己查权限，接口表与域内名都是 `agentxx.agent.permission`，
  主程序不硬编码工具名也不在调用前预检；带模式或前缀参数的工具还要用 `check_paths` 逐路径复核。
- 插件数据目录统一经 `ctx.dataDirAsync()`，不要自己拼 `data_dir`。

完整规则见 [plugins.md](docs/zh-cn/design/plugins.md)。

接口表数量：agent 侧 **20 张**，其中 9 张通用表、11 张业务表；client 侧 **17 张**，其中
9 张通用表、`agentxx.net` 与 7 张业务表，业务表包括共享的声明式界面 `agentxx.client.ui_content` 与
agentxx.client.* 的 ui / session / wire / self / timer / keybind。增删接口表要同时改
`kInterfaceTableCount` 与文档，`boundaries` 会校验。

### 3.4 界面层

- 插件只提交 JSON 组件声明，不写界面代码；客户端依次 `parse` → `resolve` → `adapt(caps)` → 渲染，
  其中 `resolve` 按广播值求值属性绑定。
- 内容、弹窗、工具装饰、工具行四种界面共用一套声明式绑定：`broadcasts`，即名字到广播 id 的映射，
  以及 `$bind`、`local`、`data`、`options_json`。广播变化时就地重算，不重发整份 JSON、
  不重开弹窗；`$bind` 的 `follow: false` 只关掉“因它触发”，不冻结取值。
- 渲染层不判断"支持谁"：能力差异由 `adapt(caps)` 统一降级；能力表如实上报，多声明会画不出来。
- 尺寸单位只有 `u`，GUI 下 1u 等于 1 逻辑像素，终端按 `cell` 换算；另有 `{"percent": n}` 与 `"auto"`。
- 控件值变化即派发；"一组值一起提交"是本项目的约定，动作名为 `__submit` / `__cancel`。
- 改界面先看三处：库的 `schema/ui.def.json`、本端 `ui_components.cpp` 与能力表、
  插件侧 kit 生成物。详见 [ui-layer.md](docs/zh-cn/design/ui-layer.md)。

### 3.5 事件中心与后台任务

- 事件名有固定命名空间：内置 agent 端 `agentxx.agent.*`、内置 client 端 `agentxx.client.*`、
  插件 `plugin.<插件名>.*`；框架只校验、不补前缀。
- 事件中心负责记录、等待与投递；总线只做通知。插件面没有事件中心表，发值/收值走广播。
- 后台任务结果默认自动投递给创建者会话，`notify` 默认开；有人 `agentxx_async_await`
  等着时只交给等待方，不重复投递。后台任务只有工具任务一种；运行超时到点按取消收尾。
- 会话（根会话、派生会话与一次性子代理）都走同一份创建实现 `RequestAgentRun`；一次性子代理
  不写会话库、不登记、不进列表，也不能关注或注入外部输入。
- 投递的展示消息是 `ViewMessage::Role::Event`，LLM 上下文里仍是 `user` 消息。

详见 [events.md](docs/zh-cn/design/events.md)。

### 3.6 配置

- 每条配置只由真正使用它的一侧读取：界面进程不参与模型等 agent 决策。
- 新增配置键要同时更新 `config-keys.md` 的归属分类，`config_keys` 模块会校验。
- 配置键的归属与判定规则见 [configuration.md](docs/zh-cn/design/configuration.md)。

### 3.7 FFI

对外导出 33 个符号。每个能力 = 具名导出函数 + 同名 op，具名导出函数取结构体入参，两者走同一份
实现：具名函数便于生成带参数校验的 SDK，`agentxx_ffi_call({op,args,timeoutMs})` 给
脚本与动态调用用。每个受理的 `requestId` 恰好一条应答，事件 payload 归回调所有，
由 `agentxx_ffi_free` 释放。新增能力时头文件声明、`ffi_symbols.map` 与同名 op 一起做；
改 FFI 接口时同步改 [ffi.md](docs/zh-cn/design/ffi.md)、`agent/ffi/dart/ffigen.yaml` 与示例。

### 3.8 受检模块 verify

控制类的状态机集中在 `agent/lib/include/agentxx/verify/` 与 `agent/lib/src/verify/`，
与 `agent/test/lean/AgentxxVerify/` 的 Lean 模型同名同义；说明见
[verification.md](docs/zh-cn/design/verification.md)。

- 改受检模块的状态或转移时，同时改 Lean 模型与证明，跑 `agent/script/lean_check.ps1`
  重新生成测试向量到 `agent/test/fixtures/state_machine/`，并让 `agentxx_test state_machine`
  通过，其中包含定向用例与向量回放；
- Lean 侧文件分工：`Table.lean` 与 `TableOps.lean` 是记录表、表级操作与表级可达不变量；
  `Spec.lean` 是每个操作的规范，判定码定理为 `<操作>_code`，取值定理为 `<操作>_spec`；
  `Reach.lean` 是可达状态不变量、单调性、不可达结论与反例。新增或改名模型操作、判定码、
  枚举、结构字段时同步改 `Schema.lean` 的导出清单，其中含规范定理与字段默认值；
  `gen_vectors` 会重写 `agent/test/fixtures/state_machine/schema.txt`，
  由 `agentxx_test state_machine` 的 `testVerifySchema` 与 C++ 声明表双向对照：
  字段顺序要一致，字段默认值要等于 C++ 默认构造的记录，两侧表示不同的字段登记在
  `kFieldDefaultSkips`；每个模型操作要有规范定理，一组定理给规范的操作登记
  `specExemptions` 与 `kSpecExempt`，目前只有 `Tool.cancel`；模型操作在产品里找不到
  调用点时要列进 `test_state_machine.cpp` 的 `kNotWired`，`testVerifyCoverage` 会检查，
  现在有 3 项（`Tool.resolveAsk`、`Policy.decide`、`Policy.checkDecisionGen`，工具改为运行时
  自查权限后不再有调用前判定）；
- 运行时核对：中等级在转移后核对涉及的那条记录，高等级遍历记录表，包括事件表、任务表、
  工具位置表、宽限到点的订阅表与插件挂载表。累计计数在诊断包的 `## verify checks` 段，
  来自 `verify::runtimeStats()`，含按模块分列。测试可用环境变量
  `AGENTXX_VERIFY_CHECK_LEVEL` 与 `AGENTXX_VERIFY_ON_FAIL` 覆盖等级与处理方式，用于断言
  模式回归。开销看 `agentxx_benchmark verify_runtime`。向量以外，
  `gen_vectors --expects <文件>` 与 `agentxx_test --verify-eval <文件>` 按给定操作序列
  分别跑模型与 C++；`verify_shrink.ps1` 与 `.sh` 把不一致缩到最短序列；
  `verify_scan.ps1` 与 `.sh` 多种子扫描比对两边结果，并自动缩短失败的序列；
- `verify` 是 lib 的叶子子模块，不引用其它子模块；其它子模块引用它要在 `boundaries` 规则 18
  的清单里登记；
- 凭据只能由受检模块签发；测试回放用的凭据工厂 `agentxx::verify::TokenReplay` 不得进入
  产品代码，`boundaries` 会检查；
- 接入点调用受检模块时，判定码不是 `Ok` 用 `verify::check` 或 `verify::checkf` 上报，
  不改现有行为：处理方式为 `warn` 时只记警告，为 `assert` 时断言失败。与模型的差异写到
  `verification.md` 的 §2.3 各小节；
- 接入点整块包在 `if constexpr (verify::kRuntimeChecks)` 里，由 CMake 选项
  `AGENTXX_VERIFY_RUNTIME_CHECKS` 控制，Debug 默认开，Release 默认关。关掉时模块调用与
  上报都不参与编译。打开的构建里由配置 `verify.check_level` 与 `verify.on_fail` 决定查多少、
  出错怎么处理，取值见 `verification.md` §3。

## 4. 构建与测试

### 4.1 构建

```bash
# Linux
agent/script/linux_debug_build.sh          # 或 linux_release_build.sh
# Windows
agent/script/windows_debug_build.bat       # 或 windows_release_build.bat
# macOS
agent/script/macos_debug_build.sh          # 或 macos_release_build.sh
# Android，在 Linux 上交叉编译
agent/script/cross_android_release_build.sh
```

- build 目录：`agent/build/{linux,windows,macos}-{debug,release}`、`agent/build/android-release`。
- Windows 上改代码过程中只想确认"能编译"、"测试通过"时用
  `agent/script/windows_debug_build.bat --quick`，它直接编构建目录里的内层工程，跳过依赖工程的
  重复配置；无改动时库约 15 秒、库加测试约 20 秒。提交前仍然跑一次完整构建。
- 平时跑 debug 即可；Release 默认开 LTO，细节见各平台构建文档。
- Windows 并行度默认 `NUMBER_OF_PROCESSORS`，可用 `AGENTXX_BUILD_PARALLEL` 覆盖。

### 4.2 插件单独构建

插件动态库**不随顶层 ALL 构建产出**。改了插件源码或抬了插件 API 代次，必须单独编插件目标：

```bash
# Windows
pwsh -NoProfile -File agent/script/build_plugins.ps1                    # 全部
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_filesystem # 指定
pwsh -NoProfile -File agent/script/build_plugins.ps1 -List              # 可编列表
# Linux / macOS
agent/script/build_plugins.sh
agent/script/build_plugins.sh agentxx_filesystem
agent/script/build_plugins.sh --list
```

- 同一构建目录只允许一个插件构建在跑，脚本用 `.build_plugins.lock` 记录 pid，撞上时退出码 3。
- 全部从零编译约 4~8 分钟，单个通常 10~90 秒；自动化调用超时给到 15 分钟以上。

### 4.3 测试

```bash
./agent/build/linux-debug/exec/agentxx_test              # 全部
./agent/build/linux-debug/exec/agentxx_test -f           # 失败即停
./agent/build/linux-debug/exec/agentxx_test string_util regex   # 指定模块
./agent/build/linux-debug/exec/agentxx_test --log-level warn string_util
```

- 模块名见 `agent/test/include/agentxx-test/test_module_list.h` 的模块清单，`test.cpp` 按它注册；
  新增模块的头文件放 `agent/test/include/agentxx-test/{core,plugin,client}/`，源码写完整 include 路径。
- 自动跑时建议 `--log-level warn`：`[PASS]` / `[INFO]` / `[SKIP]` 属 info，`[FAIL]` 不受级别影响。
- 测试辅助注意，包括源码根宏、ASan 堆计数、断言不弹框，见
  [implementation-notes.md](docs/zh-cn/design/implementation-notes.md) §10。

### 4.4 构建常见问题

完整说明与实测数据见 [build/FAQ.md](docs/zh-cn/build/FAQ.md)：

- **增量编译失效**：vcpkg 集成、`/FS` `/MP`、同工程不并行三件事；顶层已关闭 vcpkg 集成，
  项目统一不使用 `/FS` `/MP`，lib/test/client 源文件拆成多个 OBJECT 工程。
- **改了库头文件但测试/客户端行为没变**：内层构建用安装前缀的头，要编顶层目录或先 `cmake --install`。
- **插件动态库没更新**：插件不随顶层 ALL 构建产出，用 `build_plugins` 脚本单独编。
- **Windows 末尾 copy `agentxx_cli` 失败**：多半是 Agentxx 正在运行占用文件，不影响测试。

## 5. 常见问题速查

- **LLM 请求重试**：失败一律重试，停止条件只有取消与 `llm.max_retry`；错误分类只决定退避时长。
- **"卡在 llm 节点"**：先看语义空闲看门狗 `output_idle_timeout`，再看 SSE 连接收尾约束，
  见 [implementation-notes.md](docs/zh-cn/design/implementation-notes.md) §7、§8。
- **压缩后仍判定超限**：压缩写完会话要改写 `graphDataKey_LLMTokenUsage`，否则同一轮反复压缩，
  详见 implementation-notes.md §9。
- **TUI 乱码/画面下移**：Windows 控制台代码页被子进程改掉，见 implementation-notes.md §6。
- **消息列表出现空白**：模型输出零宽字符独占一条消息。判据在
  `agentxx/util/invisible_text.h` 的 `isVisuallyBlank`，写入与读取两侧都过滤。
- **命令输出里出现 `��`，或 modelcall 报 `Message.content is not utf8 available`**：
  PowerShell 的语法错误等早于包装脚本设置 UTF-8 输出编码，stderr 是控制台代码页的字节。
  工具侧 `ensureUtf8Output` 负责转成合法 UTF-8，见 implementation-notes.md §11。
- **启动日志 `Plugin ... subscribe rejected: no event source`**：事件总线建得比插件加载晚。
  `BaseAgent` 构造时就要调用 `initEventBus()`，它是幂等的；`init()` 只确认存在。
- **Android release 链接报 OpenSSL relocation**：OpenSSL 4.0.1 aarch64 汇编的上游缺陷，
  顶层已对 Android 共享库加 `-Wl,--exclude-libs=ALL`，见
  `resource/history/android-release-openssl-reloc/`。
- **多模态附件没传给模型**：只有模型条目声明了 `image_input` / `audio_input` / `video_input`
  才投递；正文末尾会补一行说明。默认全为 false，即纯文本模型。
- **`utf8IsAvail` 判空**：默认参数筛"有内容且合法且不含 U+FFFD"；只判合法性用
  `utf8GetLengthCheckAvail`，写入数据库等场景传 `allowBackstop = true`。
- **chatbot 消息时间偏一个时区**：时间戳要解析 `Z` / `±HH:MM` 等后缀，时区由
  `behavior.timezone` 决定，见 `agent/plugins/agentxx_chatbot/chatbot_time.{h,cpp}`。

## 6. 文档维护

- 文档分 `docs/zh-cn` 与 `docs/en`，中文是基准；改中文后同步检查英文对应章节，暂时没同步的
  在英文文首写翻译基准。
- 生成物不手改：`config-keys.md`、`wire-protocol-fields.md`、`agentxx_ui_kit.g.h`。
- 写文档、注释、提交信息前先读 [writing-style.md](docs/zh-cn/design/writing-style.md)。
- 任务记录格式见 [docs/README.md](docs/README.md) §3。
- 用词检查由 `agentxx_test boundaries` 的规则 15 执行，扫描范围是代码注释、`docs/`、`AGENTS.md`
  与自研的 `cxx_*` 库。新增停用词时先清理全仓库命中点，再加规则。
