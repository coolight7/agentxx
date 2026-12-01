# Agentxx
- C++ 23 实现的 AI Agent；编译器启用标准 c++26/c17

## 兼容性
- 跨系统支持:
    - 可编译为独立可执行程序/动态库/静态库，摆脱额外的动态库依赖，仅依赖基本的系统库
    - Linux x86_64 + WSL扩展功能
    - Windows 10+ x86_64
    - Android 5.0+
    - Macos

## 整体设计 & 建议
- 详细主程序架构设计见[design](docs/zh-cn/design/index.md)，插件设计文档见[plugins.md](docs/zh-cn/design/plugins.md)，客户端界面层（描述层/适配/kit/GUI 接入）见[ui-layer.md](docs/zh-cn/design/ui-layer.md)，事件中枢与后台任务见[events.md](docs/zh-cn/design/events.md)，当大幅修改代码时，请参考并更新
- Agent 的设计支持:
    - 并发多会话，单线程/多协程交错执行会话，不需要线程锁
    - client (tui/cli) 主要负责UI渲染展示、用户交互；agent (BaseAgent/CodeAgent) 负责运行会话、调用 llm api、运行 toolcall 等
    - client 应当仅做UI渲染，各种数据来源、消息插入应当尽量由 agent 实现并提供
    - 支持 client+agent 在同一个进程内启动，此时两者使用线程间数据交互
    - 支持 client 通过网络连接 agent server，此时两者在不同进程，通过网络传输交互（已支持 websocket）
    - 应当尽量统一抽象接口，分层屏蔽细节，降低复杂度，让架构设计更清晰
    - `会话 Agent_IO`、`CancelToken`、`上下文统计`、`模型选择` 应当独立记录，按 `thread_id` 取值
- **编写代码注释**: 
    - 编写注释时，统一使用 markdown 风格，多行注释使用 `///` 开头, 示例(其中的 args 和 return 不必每一个都详细说明，尽量对需要注意、不容易从名称了解含义的进行说明):
```c++
/// 英文字母转小写
/// - 支持传入 **unicode**，自动判断在 [A, Z] 转换为 [a, z]，非字母返回原值
/// - 相关: 转大写见 [charToUpper]
///
/// - `args`:
///     - [c] 单字符 unicode 码点，应当 >= 0
///
/// - `return` 字母转为小写，非字母返回原值
int charToLower(int c) { ... }
```
- 合适时，尽量使用`std::string_view`替代`const std::string&`
- 应当使用 [XX_LOG](agent/third_party/cxx_utilxx_base/include/utilxx_base/log.h) 输出日志，而不是 std::cout/cerr，避免影响 TUI 显示
- 最终的代码实现目标要能稳定运行在生产环境，广泛服务于各种设备和用户，需要仔细思考实现方案、编写足量的常规使用方式测试+各种边界情况测试
- 非必要不应修改 `agent/third_party/` 内的代码，尽量修改本项目的代码实现功能。如果修改了的话应当删除 build 内对应的目录，让 cmake 重新编译，否则可能不生效
- 使用 grep、glob 等工具前参考以下代码结构缩小范围，非必要不应去搜索 `agent/**` 整个代码库，里面包含了 build、third_party 等文件夹太大
- 需要捕获异常时，建议优先考虑 [agentxx::util::catchError 系列](D:\0Acoolight\Program\cpp\agentxx\agent\lib\include\agentxx\util\exception.h)，尤其是协程异常，不应 try {} catch(...) 捕获全部异常，应当使用 `agentxx::util::catchErrorAsync` 放行 取消和中断
- 如果需要编译或运行测试，一般跑 debug 即可
- 修改代码后无需自动执行 `clang-format` 等格式化处理
- `resource/history/` 内是一些功能实现、修复历史记录，在修正文档、批量修改命名等操作时不要修改这个文件夹内的文件
- 实现功能、插件接口、对外接口时，非必要的限制条件不用实现，可以先跟用户确认是否添加限制/检查，或是在实现后列出可选的一些限制和检查，询问用户是否增加实现

## 大任务先规划

改动跨多个模块、要改对外接口、或预计超过耗时较长时，**先在 `resource/history/` 下建任务目录**，不要直接开始写：

```text
resource/history/<任务短名>/        # 英文小写 + 短横线，能看出主题，例：cache-and-data-dir
├── index.md    # 任务卡片：目标、范围、状态、关键决策、结论（事后来看这一页就够）
├── plan.md     # 设计方案：背景、现状调查、方案、边界、数据兼容、分步实施、验证、风险
└── work.md     # 实施记录：当前进度（已完成/进行中/待完成）、每步改了什么与怎么验证、遇到的问题
```

- **先规划再动手**：`plan.md` 允许边分析边写——先列骨架，再逐节补齐（现状调查要写到文件与函数一级）；
  全部写完后**通读一遍**，去掉重复、调整顺序、补齐漏项，再按它开工。
- **实施时持续更新 `work.md`**：每完成一步就写下"改了哪些文件 + 验证结果"，进度用任务列表维护；
  与计划不一致的地方、临时绕过的点、留给别人的注意事项都要写进去，不要攒到最后补。
- **收尾**：`work.md` 补全验证清单与剩余事项，`index.md` 补结论与偏差；值得长期保留的结论搬到
  `docs/zh-cn/design/` 对应分册，`AGENTS.md` 只留"必须遵守的规则"。
- 三个文件的常用格式、每节写什么，见 [docs/README.md](docs/README.md) §3。改一个函数、修一个明确的
  bug 不需要建记录。

## 文件编码与换行
- 本项目自己编写的**所有**文件统一 **UTF-8 (无 BOM) + LF** 保存: 代码 (`agent/lib`
  `agent/client` `agent/test` `agent/benchmark` `agent/plugins` `agent/tools`)、脚本
  (`agent/script`、`tool`)、文档 (`docs`、`resource`)、配置 (`*.yaml`/`*.json`/`.env`)、
  schema 与生成物 (`agent/schema`、`agent/client/schema`) 都一样
- 原因: 同一份文件要跨 Linux/Windows/macOS 使用 —— CRLF 会让 shell 脚本的 shebang
  失效、`git diff` 出现整文件噪声、字符串/哈希比对多出一个 `\r`
- 例外: `agent/third_party/` 是上游仓库 (含子模块), 保留上游行尾与编码, 不强制改写;
  我们只保证自己新增/修改的文件是 LF
- 自检: `git ls-files --eol` 看工作区与索引的行尾, 自己改过的文件应为 `w/lf`
- 注意 Windows 侧工具默认行尾: `Out-File`/`Set-Content`/`Add-Content` 与记事本都写 CRLF,
  部分 IDE 新建文件也默认 CRLF; 写文件时显式选 LF, 中文按 UTF-8 直接存, 不加 BOM
  (BOM 会进字符串字面量, 破坏 `starts_with` 一类判断)

## 功能设计

- **协程帧**: MSVC + 全程序 LTO 下, 外层协程帧会**把每个被 `co_await` 的内层协程
  帧尺寸再加一遍** (内层帧本身仍单独分配), 于是 MB 级帧沿调用链翻倍 —— 实测
  `AgentRunner::run` 的 2.5 MB 帧 ≈ 内层引擎两个协程帧 (825 KB + 1.66 MB) + 自身,
  而帧里只有前 64 KB 是密集使用的 (见 benchmark.md 第 13 节与其 13.4 的扫描脚本)。
  写"重"协程时按需打断内联: 自己有源码就用 `AGENTXX_NOINLINE` (`__declspec(noinline)`,
  定义在 agent_runner.h); 对方不能改 (第三方库) 就用**非协程的 noinline 转发函数**
  包住调用 (包装自身没有帧, 见 agent_runner.cpp 的 `engineRunStreamAsync` 等)
- **结构化绑定与协程帧**: GCC 16 在 `-O3` 下会把协程里的结构化绑定
  (`auto [a, b] = co_await ...`, 也包括 `auto [a, b] = makePair(...)` 这种非 await 的)
  误报为 `-Wmaybe-uninitialized` (告警行指向函数末尾, 是绑定用的匿名对象) ——
  `-O0` 不报, 只在优化构建里出现; 这类位置改成具名变量再逐项取值
  (`auto v = ...; std::get<0>(v)` / `v.first` / `v.second`) 即可消除
- **协程闭包生命周期**: `asio::co_spawn` / `TaskScope::spawn` 一律传**可调用对象**,
  不要写成内联调用 `[...]{...}()`, 也不要传具名 lambda 产生的 awaitable —— lambda
  协程帧只保存闭包指针 (不复制闭包), 临时闭包在语句结束即析构, 而协程可能到那之后
  才恢复 (detached 后台任务尤其明显: 发起方先返回、任务还在跑), 访问捕获变量就是
  use-after-free (实测 ASan 报 heap-use-after-free; 后台工具执行体这条路径由测试
  `async_tools` 的 `test_tool_closure_lifetime` 覆盖, 规则同 task_scope.h 的 spawn 说明)
- 系统提示词加载: 段落来源统一登记到 `PromptSourceRegistry`
  (`agent/lib/include/agentxx/agent/prompt_sources.h`, 挂 `AgentContext::promptSources`);
  静态附加段 (`Stable`) 与运行时文档段 (`Dynamic`) 分开存、只统一视图; 内置来源
  `memory` (perSession, 压缩后刷新) / `skills`; 刷新唯一入口 =
  `PromptSourceRefreshHandle::onModelcallStartFunc` (model call 的 start 回调), 脏标记来自
  资源变更 / 压缩写回 / 显式请求; **不做文件监听与轮询** (mtime+size 只用于被要求刷新时
  省去读盘); 压缩子代理按父会话前缀发请求 (`keepProvidedSystemMessage` +
  `requestToolsOverride` + `toolExecutionDisabled`), 命中率实测见
  [benchmark.md](docs/zh-cn/design/benchmark.md) 第 18 节; 详见
  [index.md](docs/zh-cn/design/index.md) 架构设计第 6 小节
- 主程序加载与子代理记账: 各运行形态 (`tui`/`cli`/`jsonl`/`server`/FFI) 都先
  `AgentHost::create({.ioCtx, .pluginList = agentConfig->plugins})` →
  `co_await host->loadPluginsAsync()` → 把 `host->pluginHost()` 放进
  `AgentContext::pluginManager` → `agent->init()`（内部只做挂载）→ `host->attachRoot(agent)`；
  `attachRootAgentHost` 已删除。**与
  `AgentConfig::enableSubagent` 无关** (该开关只控制是否把 `agentxx_subagent` 工具注入模型;
  缺主程序时上下文压缩会报 `service.subagent ... no server registered` 并退化为硬截断),
  返回值必须活到会话结束; 子代理 (含压缩) 的模型用量经
  `AgentContext::usageAccountSessions` + `usageAccountSessionId` 记到父会话用量记录, 自动压缩
  经总线到达 (`spawnBatch(req)` 不带父上下文) 时回退根会话, 详见 index.md 架构设计第 7 小节
- **子代理环境继承**: 子代理配置由 `AgentHost::makeSubagentConfig(parentConfig, SubagentInherit)`
  派生 (`agent/lib/include/agentxx/agent/subagent_inherit.h`)。缺省 `none()` = 轻量子代理
  (不挂插件/不连 MCP/不注入 Skill/Memory/RAG, 压缩与内部直调走这条);
  `agentxx_subagent` 工具与 `agentxx_async_run {tool:"agentxx_subagent"}` 写 `full()`,
  子代理因此与主会话同一套插件/工具/MCP/Skill/Memory (插件工具是 mount 时写进 per-agent
  `ToolRegistry` 的)。`tools: []` / `toolExecutionDisabled` 的纯文本运行即使要求继承也
  **跳过插件挂载**。工具集要真的对齐还需两处配合: `ToolRegistry::setNameFilter` (动态工具也受
  `tools` 白名单约束) 与 `agentContext->toolNames` 收动态工具名 (`tools:["*"]` 才是全集)
- **一插件加载多 agent 挂载**: 插件只 `create`/`start` 一次, 每个 agent 各一份
  `PluginMount`; agent 级注册 (工具/权限/功能埋点实现行/提示词/图/资源/广播订阅) 只能在插件 `mount`
  回调里做, 在 `start` 里做返回 `AGENTXX_RESULT_ERR_NO_AGENT` 且无副作用。会话、事件、
  工作目录、取消状态都按引用 (`PluginxxScopeRef` = agentId + 挂载序号) 落到对应 agent
  (事件源/会话查询都走 `PluginManager::agentContextOf`), 能力声明是进程级的 (同一实例
  重复声明按幂等成功)。会话存储根按 agent 独占 (`AgentHost::claimSessionStoreRoot`,
  规范化后相同即拒绝第二个 agent); 加载快照分 `plugins` (进程角度: 挂载数/挂载到哪些
  agent/清单资源) 与 `plugins_agent` (本 agent 角度: 每个插件的实体计数) 两段; 用例
  `plugin_host_mount` / `plugin_multi_mount` (示例插件 `example_multi_mount`), 详见
  [plugins.md](docs/zh-cn/design/plugins.md) §18

## 代码结构
- `agent`: 
    - C++ 实现 Agent
- `agent/lib`: libagentxx
    - 核心库，包含了内置实现的 BaseAgent/CodeAgent、toolcall、node、middleware 等，分离编译以便嵌入其他 app 开发使用
    - [util](agent/lib/include/agentxx/util/) 与图引擎/主程序耦合的少量头: [exception.h](agent/lib/include/agentxx/util/exception.h) (异常分类 + 统一捕获, 基于 utilxx_base::catchError*)、neograph_json_bridge.h、cancel_adapter.h; 以及主程序专用的数据库工具 [sqlite.h](agent/lib/include/agentxx/util/sqlite.h) (轻量 RAII sqlite3 封装)、[settings_db.h](agent/lib/include/agentxx/util/settings_db.h) (全局设置 KV 库, 实现于 `agent/lib/src/util/`), 其余通用工具已拆为独立工程 (见 `agent/third_party/cxx_utilxx*`)
    - [BaseAgent](agent/lib/include/agentxx/agent/base_agent.h) agent 运行核心基类 (ReAct 循环 + 会话执行)
    - [CodeAgent](agent/lib/include/agentxx/agent/code_agent.h) 继承 BaseAgent, 添加编程工具/中间件
- `agent/client`: 编译结果 {build}/exec/agentxx
    - 命令行可执行程序，用于启动 agent 服务、实现命令行 cli/TUI 交互
    - `agent/client/main.cpp` 通过 --agent 启动时
    - IO交互继承于 [AgentIOBase](agent/lib/include/agentxx/agent/io/agent_io.h) (端点基类)
        - `agent/client/include/agentxx-client/io/stdio` 采用 stdin、stdout、stderr 作为输入输出 `agentxx cli`
        - `agent/client/include/agentxx-client/io/tui` 采用 TUI 作为终端渲染界面交互
        - client/server 为两个 AgentIOBase 端点, 经 transport 双向通信 (进程内 Channel / 远程 WS);
          发送经 `sendToPeer()`, 接收经 `onPeerMessage()` 分发到 protected 被动回调 (onDelta 等)
        - 服务端点为 [SessionServerAgentIO](agent/lib/include/agentxx/agent/io/session_server_agent_io.h)
          (被 BaseAgent 驱动, delta 缓冲/重连重放)
- `agent/test`: 编译结果 {build}/exec/agentxx_test
    - 测试
    - 头文件统一位于 `agent/test/include/agentxx-test/{,core/,plugin/,client/}` (与源码目录
      `core/` `plugin/` `client/` 同名对应), 该目录是测试唯一的 include 根; 源码一律写
      `#include "agentxx-test/core/test_xxx.h"` 这类完整路径, 避免与其它库同名头文件歧义
    - 运行测试示例:
```bash
# 运行所有测试模块，遇到错误也不终止继续运行
path/to/agentxx_test 

# 当任意模块测试存在错误时立即终止测试，未指定时默认无论模块是否存在错误，都完成运行所有测试模块
path/to/agentxx_test --fail-fast
path/to/agentxx_test -f

# - 指定仅运行测试模块 `string_util` `regex`, 其他不运行，默认未指定时运行所有模块
# - 测试模块名称定义见 `agent/test/test.cpp`
path/to/agentxx_test string_util regex

# 日志级别过滤: debug|info|warn|error (默认 info)
# - [PASS] / [INFO] / [SKIP] 属于 info, [Warn] / [Error] 是警告与错误, [FAIL] 不受级别影响
# - 自动/shell 驱动跑测试时建议只看警告与错误, 输出量小很多且不影响定位失败
path/to/agentxx_test --log-level warn string_util regex
```
    - 少数模块要读源码本身做自检 (`config_keys` 扫 `client/src/config_loader.cpp` 的键名、
      `boundaries` 查分层规则): 源码根目录经构建期宏 `AGENTXX_TEST_SOURCE_ROOT` 传入
      (解析见 `test_framework.h` 的 `sourceRootDir`/`sourceFilePath`), **不能**用 `__FILE__`
      直接推导 —— 构建脚本打开的 ccache 归一化 (`CCACHE_BASEDIR`) 会把编译器收到的源文件
      路径改写成相对路径, `__FILE__` 跟着变相对, `boundaries` 会静默跳过、`config_keys` 扫到 0 个键
    - 堆用量类断言 (如 `ftxui_text` 的渲染树内存上界) 在 ASan 构建下必须用 ASan 自己的
      分配计数 (`__sanitizer_get_current_allocated_bytes`): ASan 接管分配器后
      `mallinfo2`/malloc zone/CRT 存活分配都读不到它的内存 (读数恒 0)
- `agent/benchmark`: 编译结果 {build}/exec/agentxx_benchmark
    - 性能测试（一般仅 release 启用编译该模块）
    - 资源基准 (resource_* 模块, 详见 docs/zh-cn/design/benchmark.md):
      同进程 CLI/TUI、真实两进程 (server/client 子进程)、真实运行的 TUI (FTXUI 界面线程,
      含帧耗时/渲染字节)、真实 server 单独运行 (空载漂移/WS 轮次/断连回收)、
      PTY 驱动的真实 TUI 子进程、真实 TUI 长上下文 (逐轮流式对话 + 展示历史注入,
      累计内容 20M/100M/200M/1G/2G 五档, 含超限后的自动压缩)、插件逐项边际内存
    - 指标: RSS/PSS/私有脏页/匿名/峰值/线程/fd + glibc 堆在用与碎片 + malloc_trim
      可回收 + 模块级分解 (可执行文件/项目库/各插件/系统库/堆/匿名; Linux 读 smaps,
      Windows 用 VirtualQueryEx + QueryWorkingSetEx 逐页驻留 + HeapSummary 堆明细) +
      逻辑内存 (会话消息/TUI 状态/工具 schema) + 分阶段增量 + CPU 用户/内核时间
    - 报告: {exec}/bench/bench_<时间戳>.json (机器对比) 与 .md (人工阅读);
      `--baseline <bench_*.json>` 输出与上次的 ΔRSS/ΔPSS/Δ堆 及模块级差异
    - 聚合模块 `resource` 每个场景用独立子进程执行 (避免前序场景内存污染基线);
      `AGENTXX_BENCH_NO_ISOLATE=1` 退回同进程顺序运行
    - 真实两进程场景负载缩放: `AGENTXX_BENCH_SCALE` (0.01~1.0, 默认 1.0)
    - 性能统计 (TUI 帧耗时等) 由 libagentxx 全局标记
      `agentxx::agent::AgentConfigStatic::enableBenchmark` 控制 (默认关闭):
      关闭时统计代码不执行 (热路径只多一次无等待原子读), 基准程序启动时打开
    - 注意: io_context 在 poll() 因"无工作"返回后会被标记 stopped, 导致后续 run()
      立即返回 (客户端收发全失效); 基准场景在任何 poll() 之前先持有 work_guard
- `agent/third_party`: 第三方库依赖 (含本项目自研、按独立工程维护的三个库)
    - [cxx_utilxx_base](agent/third_party/cxx_utilxx_base/) 无重依赖基础件 (日志/JSON/字符串/
      容器/环境/系统探测/取消令牌/异步卸载), 命名空间 `utilxx_base` + 跨库契约 `utilxx::CancelToken`;
      产物 `libcxx_utilxx_base(.so|_static.a)` (Debug 加 `d`)
    - [cxx_utilxx](agent/third_party/cxx_utilxx/) 重依赖工具 (HTTP/WS/正则/路由/差异/
      散列), 命名空间 `utilxx`, 依赖 cxx_utilxx_base; 产物 `libcxx_utilxx(.so|_static.a)`
      (不含数据库依赖: sqlite 封装与设置库属于主程序, 见 `agentxx/util/`; git worktree
      封装与项目专用标识 (数据目录/UA/Server 头/设备默认串) 也不再属于该库,
      git worktree 见 `agentxx/tools/worktree.h`; 对外标识的 `产品名/版本号` 是
      **编译期常量**, 构建 cxx_utilxx_base 时由使用方声明 `-DXX_PRODUCT_NAME` /
      `-DXX_VERSION_STRING`, 没有运行期 setter)
    - [cxx_pluginxx](agent/third_party/cxx_pluginxx/) 插件框架 (纯 C ABI 契约 pluginxx/api/、
      插件 SDK kit/{kit.h,guard.h}、运行时 runtime/、主程序实现 host/), 依赖 cxx_utilxx_base +
      fmt + yaml-cpp (仅 Boost 头); 产物 `libcxx_pluginxx(.so|_static.a)`
        - SDK 分层: 通用 (跨边界字符串工具/通用表聚合 PluginIfaceCore/Task 锚定协程/锚定原语/
          CancelRegistry/OpCtl/ArgReader/PluginBaseT<IfacesT>/导出宏) 在插件框架,
          主程序业务 helper 在主程序侧三个头里按端分工: `plugin_kit.h` (两端共用 —— 框架名引入 +
          广播 / 网络便捷入口 + 生命周期入口公共实现 + `agentxx::ui` 别名)、`agent_plugin_kit.h`
          (agent 侧) 与 `client_plugin_kit.h` (client 侧); 双端插件两个端头都包含
        - 通用表实现 (十张表的**定义与实现**) 也在插件框架: `host/host_core.h`
          (`PluginHostCore<InstanceT>`: 广播/能力实现链/调度/任务/取消投递的通用实现 +
          功能埋点原语 `declarePoint`/`emitPointAsync`) +
          `host/tables_impl.h` (C ABI 入口 + `queryGenericPluginIface<I,M>`) +
          `host/domain_services.h` (`DomainServices`: 通用表需要主程序数据的入口) +
          `host/broadcast_registry.h` + `host/capability_chain.h` (频道登记表 / 实现链);
          agentxx 侧主程序实现见 `agent/lib/src/plugin/plugin_manager_domain_services.cpp`
          (工作线程池 / 配置 / 语言 / 插件清单, 广播后端包装 `agentxx::events::EventBus`)
          与 `plugin_manager_vtable.cpp` (业务表 + `query_interface` 先查通用表)
        - 生命周期公共实现也在插件框架: `host/lifecycle.h` 的 `PluginHostLifecycle<InstanceT>`
          (继承 `PluginHostCore`) 提供加载/启停/禁用启用/卸载/级联依赖/关闭超时重试
          的唯一实现, 主程序只提供扩展点 (纯虚 `selfRef`/`createInstance`/`hostVtable`,
          可选 `detachDomainRegistrations`/`clearDomainRegistrations`/
          `applyDeclaredResources`/`releaseInstanceResources`/`onInstanceEnabledChanged`/
          `onInstanceLoaded`/`onInstanceUnloaded`/`cascadeUnloadEnabledOnly`/`logTag`);
          agent 侧 `PluginManager` 与 client 侧 `ClientPluginManager` 都已接入
          (client 侧仅"加载"保留自有实现: dlopen 卸载到内部线程池 + 接口协商 +
          双端入口探测); 实例侧 `destroyPlugin()` 在 `PluginInstanceBase` 共用,
          派生类只需给出 `pluginDestroySymbol()`
    - [boost](agent/third_party/boost/)
        - asio
        - beast
        - process
        - exception
    - [codegraph-cpp](agent/third_party/codegraph-cpp/)
    - [cmark-gfm](agent/third_party/cmark_gfm/) (仓库目录名 `cmark_gfm`)
    - [curl](agent/third_party/curl/)
    - [fmt](agent/third_party/fmt/)
    - [FTXUI](agent/third_party/ftxui/)
    - [glob](agent/third_party/glob/)
    - [html2md](agent/third_party/html2md/)
    - [hyperscan](agent/third_party/hyperscan/)
    - [iconv] | [libiconv-native](agent/third_party/libiconv-native/)
    - [liburing](agent/third_party/liburing/)
    - [NeoGraph](agent/third_party/neograph/)
    - [MarkdownFTXUI](agent/third_party/markdown_ftxui/) (markdown 渲染)
    - [mimalloc](agent/third_party/mimalloc/) 内存分配器 (Linux/Windows 默认启用; macOS/iOS 无覆盖机制, 自动关闭, 见"编译"节)
    - [OpenSSL] 4.0.1 (源码目录 `agent/third_party/openssl-4.0.1/`; 缺失时 Linux/macOS 由
      `agent/script/deps/libbuild.sh` 自动下载源码, Windows 由 `deps/prepare_windows_deps.ps1` 取预编译包)
    - [quickjs](agent/third_party/quickjs/) (JS 插件引擎)
    - [simdjson](agent/third_party/simdjson/)
    - [sqlite3] | [sqlite3-cmake](agent/third_party/sqlite3-cmake/)
    - [uchardet](agent/third_party/uchardet/)
    - [yaml-cpp](agent/third_party/yaml-cpp/)
    - [zlib] | [zlib-ng](agent/third_party/zlib-ng/)
    - [zstd](agent/third_party/zstd/) (curl 的 zstd 内容编码: 固定版本 v1.5.7, 三平台显式
      `CURL_ZSTD=ON` 并关掉 `CURL_BROTLI`/`CURL_USE_NGHTTP2`, 只依赖自建静态库)

## 客户端界面层（描述层 / 适配 / kit）
- 插件不写界面代码: 只交一份 JSON 组件声明, 由**独立库 `cxx_pluginxx_ui`**（`agent/third_party/`,
  命名空间 `pluginxx::ui`）定义; 客户端 `parse` → `adapt(caps)` → 渲染（详见
  [ui-layer.md](docs/zh-cn/design/ui-layer.md) 与 [plugins.md](docs/zh-cn/design/plugins.md) §9）
- **改界面相关内容先看三处**:
  - 组件字段/枚举/适配规则 → 库的 `schema/ui.def.json`（改完在库仓库跑 `dart run tools/gen_ui.dart`
    并提交生成物, `--check` 是提交前的检查）；
  - 本端渲染与能力表 → `agent/client/src/io/tui/ui_components.cpp`（渲染 + 测量）与
    `tuiUiCapabilities()` / `kTuiBlockNames`（如实上报, 少声明只会降级, 多声明会画不出来）；
  - 插件侧组装 → `agentxx::ui::build` / `agentxx::ui::kit`（扩展 kit 生成物在
    `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`, 定义在 `agent/schema/`）
- **尺寸只有一个单位 u**（GUI 1u = 1 逻辑像素; 终端按能力段的 `cell` 换算成列/行, 四舍五入,
  留白可为 0, 固定尺寸至少 1 格）；另有 `{"percent": n}`（基准 = 直接父容器）与 `"auto"`；不允许负值
- **不要在渲染层写"我不支持谁"**: 由库的 `adapt(caps)` 统一降级（最多降到 `Text`）；未知 kind 走
  `fallback` 或跳过；超上限截断
- 控件**值变化即派发**（客户端把 `{id, value}` 合并进参数）；"一组值一起提交"是本项目域内约定
  (`__submit` / `__cancel`), 库不提供表单提交层; 控件形态 `buttons`/`select`/`checkbox`/
  `switch`/`text`/`number`/`password`（password 与 text 同一套输入与取值, 只显示打码）
- 列表块 `ListViewBase` / `ListView`（库 2026-10 新增, 同时新增 `password` 控件）已在本端支持:
  `layout` = list/grid/multiList/auto, 项点击动作参数补 `index` + `itemId`, `menu` 排成按钮行,
  `itemMenu` 只在 `selected` 项下展开, 编辑/加删/刷新等动作排成按钮行, `height` 超限补"还有 N 项",
  封面/图标终端不画（实现: `ui_components.cpp` 的 `renderListBlock`/`listButtonRows`）;
  扩展 kit 已重生成, 插件可直接用 `agentxx::ui::kit::listItem/menuItem`
- **词汇代次 (库 0.2, `uiApiVersion` 4) 的写法定下来后别再回去**: 语义色是 `color`
  (`tone` 已由库删除); 单内容容器 (`Block`/`Collapse`/`Expanded`/`SizedBox`/`Padding`/`Align`/
  `ThemeScope`) 的子块是 `child`（一个对象, 多块包一层 `Column`）; 动作 kind 只有
  `call`/`route`/`none`（字符串短写 = `call`, `dispatch`/`command` 已删）; 按钮 `variant` 是
  `normal`/`full`/`simple`, 选中态用 `highlight`, 高度用 `size`, `label` 可省（终端用 `glyph`）;
  新块 `ThemeScope` 与 `UISlot` 本端**不声明**（`adapt` 分别展开子节点 / 跳过, 终端没有
  内容运行时）; 扩展 kit 是 kitVersion 2（已重生成）
- 相关测试模块: `ui_kit`（扩展 kit + 能力矩阵适配）、`ui_items`（中断桥接/纯文本）、
  `tui_ui_items`（渲染/测量/命中）
- 将来的 GUI 客户端只需实现渲染 + 上报能力, 复用描述层/适配/kit; 清单见
  [ui-layer.md](docs/zh-cn/design/ui-layer.md) §11

## C++插件开发
- 三层关系: **agentxx 是主程序**; 它使用 cxx_* 库实现的**插件框架**动态加载插件。插件有两种:
  直接加载的**动态库插件**, 以及由 **JS 运行时插件** (`agentxx_javascript_engine`) 加载的
  **JS 插件**。(cxx_* 库的文档/注释里"主程序"是通用词, 不特指 agentxx)
- **JS 插件与 C++ 插件同一套生命周期**: 引擎按“一脚本 × 一 agent 挂载 = 一份 JSContext”建实例
  (`plugins_` 键 = `脚本名@agentId#mountSeq`), 脚本顶层就是该 agent 的实例初始化,
  注册归属用实例自己的 `PluginxxScopeRef`; agent 卸载只销毁自己的实例、不执行 JS 侧注销
  (主程序已按挂载记录撤销)。JS SDK 与 C++ 侧同名同义 (`registerTool` / `subscribe` / `publish` /
  `addSkillDir` / `registerToolPermission` / `getConfig` / `scope()` / `netCall` / `netFetch` /
  `submitAsyncWork` / `getPrompt` / `getMessages` / `getGraphJson` / `mountRoot` /
  `openChannel` / `registerTrigger` 等)。详见 plugins.md §12
  - **表成员一律返回 Promise, 脚本顶层可以写 `await`** (2026-11): 脚本整体包进 async 函数体
    执行 (`JS_EVAL_TYPE_GLOBAL`, 不用 module 模式 —— 同一 runtime 上 module 按文件名缓存,
    同一脚本的第二个实例会卡住), 所以注册事务写成 `await agentxx.registerTool(...)`. 业务失败
    (未受理/执行期失败/取消) 一律 resolve 成 `null`/`false`/空串 (永不 reject), 参数写错仍同步抛
    `TypeError`; 纯本地函数保持同步 (`log`/`jsonEscape`/`jsonGetString`/`scope()`/`setTimeout`/
    `clearTimeout`/`showToast`/`closeOverlay`/`requestCancel`); 必须当场给内容的回调仍同步
    (渲染器 `collapsed`/`expanded`、命令 `execute`)。同步等待原语 (`tableOpSyncWait`) 已从
    框架删除, 引擎不再有任何同步等表的地方
  - **引擎侧不变式 (改它时必看)**: ① 实例先登记再执行脚本 (脚本中途 await 时工具可能已被调用);
    ② 表调用桥由引擎持有, `user_data` 是堆上的 `JsBridgeToken` (序号不能当指针 —— 主程序会
    按指针读 8 字节标记); ③ 收尾要“取消结算 + 泵 job”循环到没有在飞桥 (桥的 transform 可能
    持着脚本引用, 直接丢会留下 gc 对象 → `JS_FreeRuntime` 断言); ④ 上下文/实例/桥的释放统一
    延后到“队列空 + 无待执行 job”时 (promise 续体会经 opaque 回到实例); ⑤ 定时器只持实例的
    `weak_ptr` (加载期实例还没进 `plugins_`)。详见 plugins.md §15.5
  - **client 侧脚本 (2026-11 完成, client 六张表已全部上桥)**: 同一动态库另导
    `agentxx_plugin_client_*` (`JsEngine::Side::Client`), 一份脚本一个实例 (client 表不带
    `PluginxxScopeRef`, 实例键 = `脚本名@client`); 脚本按 `agentxx.side` (`"agent"`|`"client"`)
    分支注册。桥按面分组: 展示 (`showToast` / `updateToolDecor` / `openOverlay` / `closeOverlay` /
    **声明式界面 `registerUiItem` / `registerUiContent` / `unregisterUiItem` / `unregisterUiContent` /
    `pushUiContent` / `updateUiSlot`** / `registerStatusItem` / `registerPanel` / `registerInfoSection`)、
    交互 (`registerCommand` / `bindAction` / `registerKeybind` / `setClientTimer` /
    `isRegionVisible`)、会话与跨端 (`getClientState` / `sendUserInput` / `requestCancel` /
    `sendPluginData`)、自身信息与通用表 (`getOwnInfo` / `getPluginArgs` / `getPluginConfigPath` /
    `getLanguage` / `setLanguage` / `getConfig` / `listPlugins` / `getPlugin`)、广播 (`subscribe` /
    `unsubscribe` / `publish` / `declareBroadcast` / `readBroadcast` / `endBroadcast`)、
    **网络 (`agentxx.net`, 与 agent 插件同一张表: `netCall` / `netCancel` / `netFetch` /
    `netDownload` / `netWsConnect` / `netWsSend` / `netWsClose` / `netHttpServe` /
    `netHttpRespond` / `netInfo`; 要结果的动作返回 Promise, `netWs*` / `netHttpRespond` 提交即返回)**。
    后台任务 / 会话运行时 / 图 / 提示词 / Skill-Memory-MCP
    资源不在 client 桥上 (那些是 agent 侧能力)
  - **Promise 续体由主循环泵**: 动作/定时器/快捷键/渲染/命令回调里写 `netFetch(...).then(...)`
    会执行 —— JS 线程在每个任务与每个定时器之后泵微任务 (单次上限 10000 个 job)
  - **展示项句柄是整数 token**: client 表的句柄是主程序侧的不透明指针, JS 的 number 存不下;
    桥在 `JsPluginCtx::clientHandles` 里换成 token (`0` = 主程序不支持或注册失败),
    更新/注销都用 token, 类别不对或已注销返回 false (不抛异常)
  - **渲染与命令回调也是异步操作契约 (2026-11)**: 主程序传入 `PluginxxOperatorNotify`,
    脚本回调把内容交回给它 —— 回调可以直接返回内容 (立即 `notify`, 等于同步完成),
    也可以返回 Promise, 完好后再交回。client io 线程不再等 JS 线程 (旧的 150 ms 同步桥
    `invokeRenderSync` / `invokeCallbackSync` 已删), 因此渲染/命令回调里调 client 表不会互等;
    代价是内容到得晚时界面先用默认渲染, 结果到了再重绘。
    动作/定时器/快捷键回调仍是投递式; 脚本里的表调用提交后立即返回 Promise
    (完成回调在 JS 线程结算), 所以**不要在 client io 线程上同步等**
  - 示例 `example_js`: 双入口 + `plugin.js` 按 side 分支; 清单同时声明 `agentxx.agent.core`
    与 `agentxx.client.msg_decor`; 用例 `client_plugins` 第 34 段
  - **脚本 SDK 与 C++ 插件 SDK 的对齐面 (2026-11)**: 能力行/功能埋点 (`provideCapability` /
    `providePoint` / `unprovideCapability` / `listCapabilities` / `capabilityInfo` /
    `invokeCapability`; 行归**脚本所在插件**、脚本回调在 JS 线程、`invokeCapability` 始终给
    Promise 且结论看 `ok`)、路径权限三态 (`checkPaths` / `filterPaths`, 主程序无权限中间件时
    给 `null`)、自身信息与配置路径 (`getOwnInfo` / `getPluginConfigPath`)、广播订阅的
    `options` (`intervalMs` / `mode`) 与 `onEnd` (对应 `subscribe_broadcast_ex`)、
    执行图节点类型 (`registerNodeType({type, run, configSchema?})` / `unregisterNodeType`;
    `run({nodeName, type, config, state, threadId})` 返回节点输出 `{writes, command, sends}`,
    同样是异步操作契约所以可以返回 Promise, 回调在 JS 线程; 类型须在建图前 (脚本顶层) 登记,
    随挂载卸载自动撤销; 脚本实例在 mount 之后才由 JS 线程建立, 要与首次建图严格同步须改用
    C++ 插件在 mount 里登记)、工具选项与取消 (`registerTool` 的 `timeoutMs` /
    `autoSummary` / `parallelSafe` / `repeatCallCheck`; 工具回调的 `ctx.isCanceled()`
    是协作式取消, 主程序只置标记)、`jsonEscape` / `jsonGetString`、client 侧能力行
    (进程级行; `providePoint` 只在 agent 侧);
    **故意不做**: `scheduler.*` / `cancel.op_cancel` / `tasks.*` / `coroutine_runtime.*`; 顺带修了两处旧 bug: 实例订阅表 `agents` 从未初始化 (脚本 `subscribe` / `onHook`
    的回调永远不执行)、一次派发会把同频道所有处理器都调一遍 (现按订阅下标各调一次)
  - **不要再为它加 agent 侧接口表**: 2026-11 曾按"agent 侧登记 + wire 往返"实现过一版
    (`agentxx.agent.tool_render` + 三条 wire 消息), 评估后整体回退 —— 渲染器注册面只在
    client 侧一处 (见 `resource/history/subagent-tool-parity/work.md` 的"第五步 (已回退)");
    现在的做法见 `resource/history/client-side-js-engine/`
- 插件接口为 **API v1**: 入口为 `agentxx_plugin_agent_create` /
  `agentxx_plugin_agent_destroy` 实例对 (client 侧 `agentxx_plugin_client_create` / `_destroy`)。
  【API v1 规范】全局 API 版本及全部接口表版本均重置为 1；明确 8 字节结构体对齐与定长基础类型 (`int32_t/int64_t/uint64_t`)；跨边界函数统一 `PLUGINXX_CALL` 调用约定；结构体参数一律传递指针 (`const Struct*`)，结构体返回值一律改为指针出参 (`Struct* out`) 并返回 `int32_t` 状态码；核心 vtable 精简为 `alloc/free` 操作 (去除了 `strdup`，采用头文件内联 `pluginxx_strdup`)。
  【生命周期契约 (必备)】所有插件必须导出 `agentxx_plugin_{agent,client}_{start,stop}`:
  `create` 只构造上下文 (`new Ctx + attachHost(host)`, 不注册/不起线程), `start` 是注册事务
  (在插件执行线程执行, 失败返回 `NULL + error` 由主程序回滚), `stop` 撤销自管资源
  (线程/定时器/订阅, 可重复), `destroy` 只释放本地对象。缺失 start/stop 的插件
  主程序拒绝加载 (不再支持 create 期注册的旧形态)。
  【create 事务是协程】`attachHost(host)` 是同步的 (只填 host / iface / log —— `spawn`
  依赖它们), 紧接着的业务初始化是协程 `onHostReady()` (订阅广播、读配置这类要调表的
  动作), 与注册事务一起由 `createCtxEntry` 进 `ctx.spawn(...)`；插件执行线程上不能
  同步等表, 所以这里只能是协程。自定义上下文 (自带 `init(host)`、不派生 `PluginBaseT`)
  仍走旧的同步路径。
  SDK 侧用 `AGENTXX_PLUGIN_AGENT_EXPORT(Ctx, Name, Ver, Desc, StartFn, StopFn)`
  (client 侧同名参数) 一次生成五个入口; 手写 create/destroy 的插件用
  `AGENTXX_PLUGIN_{AGENT,CLIENT}_LIFECYCLE_EXPORT(Ctx, StartFn, StopFn)` 只生成 start/stop。
  【关闭期仍可继续清理】`stop` / `destroy` 入口是"调用 → 恰好一次 notify"协议，可以在里面
  写 `finishLater(notify)` + `ctx.spawn(...)` + `co_await`（不必再用 `*Sync`）：实例进入
  `Closing`（以及停用期间的 `Disabled`）后调度原语 `register_task` / `sleep` / `offload`
  **仍然受理**，这些 lease 计入 inflight，`unloadAsync` 会等它们跑完才 destroy / dlclose；
  进入 `Closed` 后一律拒绝。业务表里只读查询、取消、广播订阅撤销这类"收尾"入口本就
  按 `allowClosing` 放行；写入/新注册类在关闭中照旧拒绝 —— 主程序在调到 `stop` 之前
  已按 owner 摘掉运行时资源（根/通道/定时器/触发器/工具/订阅），插件侧再收一遍只会
  拿到 `not_found`。`create` / `stop` / `destroy` 因此都不阻塞框架（安装卸载本身是
  协程 + 工作池 `dlopen`/`dlclose`）。示例见 `agent/plugins/example_runtime` 的
  `runtimeStop`；`agentxx_chatbot` 的 `stop` 保持同步是因为它要驱动自有 io 线程的
  平台层（`runOnIoBlocking` / `stopIo`），协程化没有收益。
  【多实例契约】同一动态库可被同进程内不同 agent 主程序各自创建多个并存实例:
  ① 禁止可变全局/函数级 static 缓存; ② 实例状态只能放 `*plugin_ctx` 堆块,
  回调经 `spec.user_data` 恢复; ③ 接口表查询结果存实例上下文。
  offload线程池适配异步接口 (`plugin_tool_sync.h`) 适配器为调用方内嵌存储 (PluginCtx 成员),
  随实例销毁释放。详见 docs/zh-cn/design/plugins.md §4 节"多实例三铁律"
- 为了尽量保持兼容性，主程序和插件之间的接口只能使用 C Api，不能使用 c++，插件将编译成动态库，然后按接口要求导出接口符号，由主程序运行时加载插件动态库后查找符号调用
- 主程序和插件编译时默认动态链接 c++ 标准库，减少体积；插件也可以自己静态链接c++标准库、libgcc_s
- 主程序和插件可以复用一些代码，比如一些工具函数，这部分复用代码需要静态链接进主程序和各自插件内，确保兼容不同版本的复用代码编译的主程序和插件可以加载运行
- 在主程序和插件的接口中不能传递标准库结构体，也不能传递复用代码里的结构体，这些都只能各自内部使用，且插件编译时应当只导出接口符号，其他符号全部隐藏

已实现的插件设计约束 (2026-08)：
- 导出符号控制: 插件动态库仅导出主程序按名查找的入口符号
  (`agentxx_plugin_agent_get_info/create/destroy` + client 侧 `agentxx_plugin_client_*`),
  由 `PLUGINXX_EXPORT` 宏标记入口函数 (见 `plugin_api.h`);
  构建侧统一配置: ELF `-fvisibility=hidden` + version script 白名单
  (隐藏第三方静态库符号; 白名单用通配符 `agentxx_plugin_agent_*`/`agentxx_plugin_client_*`,
  兼容单端插件在 Android lld --fatal-warnings 下链接),
  macOS `-exported_symbols_list`, MSVC 不自动导出 (仅 dllexport);
  见 `agent/plugins/CMakeLists.txt` 与各插件 CMakeLists
- 插件平台支持矩阵: 各插件并非全平台适配, 源码无对应平台真实实现时跳过编译;
  支持平台声明于各插件自身 CMakeLists.txt 开头 (经
  `agent/plugins/cmake/plugin_platform_support.cmake` 的 gate 函数判定,
  复用顶层传入的 XX_IS_*_D 变量), screen_capture/computer_use/
  text_selection_monitor 仅 Windows, audio_stream 全平台未实现,
  system_monitor 覆盖 windows/linux/android/macos (macOS 经 mach
  host_statistics + IOKit IOAccelerator 读取 CPU/内存/GPU/显存,
  Apple Silicon 为统一内存: 无独立显存, 按共享内存统计);
  跨平台插件默认放行; 见 docs/zh-cn/design/plugins.md §14
- 工具函数复用: 插件复用 `cxx_utilxx_base` / `cxx_utilxx` 两个独立静态库
  (拆分自原 `agentxx_util`; 基础件 log/json/json_view/string_util/env/system/
  container_util/hash/lru_cache/path_sanitize/stream/async_mutex/asio_error +
  契约 utilxx/cancel.h、utilxx/async_offload.h; 重依赖 http_client/http_server/
  ws_client/router/regex/aho_corasick/diff_util/crypto ——
  数据库封装 sqlite 与设置库 settings_db 已随本次调整迁回主程序 `agentxx/util/`,
  git worktree 封装在 `agentxx/tools/worktree.h` (仅 libagentxx 工具与测试包含),
  不进入工具库);
  libagentxx 与插件各自静态链接一份 (符号经导出控制隐藏, 互不冲突);
  插件 CMakeLists: `find_package(cxx_utilxx_base|cxx_utilxx)` +
  `target_link_libraries(PRIVATE cxx_utilxx_base_static|cxx_utilxx_static)`
  (cxx_utilxx 依赖 cxx_utilxx_base, 只链后者时经 INTERFACE 自动带上);
  依赖全部 PUBLIC 传递 (fmt/simdjson/uchardet/iconv + OpenSSL/html2md/Boost 头;
  条件依赖 hyperscan (cxx_utilxx) / io_uring (cxx_utilxx_base: system.cpp 的 asio 文件
  异步 I/O 探测) 在导出接口里**只声明库名**(`PkgConfig::hyperscan` + `hs_runtime` /
  `PkgConfig::uring`), 不含库文件路径; 静态库不携带依赖二进制, 谁链接谁解析 ——
  使用方须**先按开关 `pkg_check_modules` 出这些目标, 再 `find_package` 工具库 /
  agentxx_static** (导出目标会校验 INTERFACE 引用的目标是否已存在): lib/client/test/
  benchmark 按顶层 `AGENTXX_LINUX_IO_URING_SUPPORTED` / `AGENTXX_ENABLE_HYPERSCAN`
  开关判断, plugins 目录查找一次即覆盖全部插件目标 (插件侧无需任何配置);
  两个工具库自身构建按中性开关 `XX_LINUX_IO_URING_SUPPORTED` 判断
  (superbuild 由顶层 AGENTXX_LINUX_IO_URING_SUPPORTED 下发),
  插件链接后直接可用全部工具 (含 `utilxx_base/json.h`/`json_view.h` 自主 Json/JsonView);
  定位为内置插件便捷库 (与主程序同一 superbuild 构建、依赖齐全),
  第三方插件不需要它 (纯 C ABI 头即可, 甚至不用 C++);
  未引用模块按目标文件提取自动裁剪 (9 插件 DT_NEEDED 仅系统库);
  详见 `docs/zh-cn/design/plugins.md` §5 节
- 工具权限限制由插件声明 (2026-09): 插件在注册工具后经 `agentxx.agent.permission`
  接口表 (`register_tool_permission`/`unregister_tool_permission`, SDK 便捷层
  `registerReadPathPermission`/`registerWritePathPermission`/`registerToolPermission`)
  声明自身工具的权限限制 (作用域 读/写、目标来源 无/路径/文本、目标参数名 —— 目标值
  按参数实际 JSON 类型处理: 字符串为单目标、数组自动逐项、可选分类文本);
  权限中间件不再硬编码任何工具名 —— 未声明权限的工具不参与
  权限判定 (直接放行), 声明解析目标后仍由主程序统一按规则判定 (白/黑名单、
  permission.mode、记住的选择、工作区隔离、完全授权)。声明随工具注销/插件禁用卸载
  自动撤销; 非本实例工具名或非法枚举取值会被拒绝并记日志。
  模式/前缀参数工具 (glob/grep/list) 另用同表的 `check_paths` 批量查询实际产生路径的
  三态判定 (DENY/ALLOW/ASK, 不发起询问; SDK: `filterPathPermissions` 等), 逐项丢弃
  被拒或未获批准的路径 —— 声明目标只决定"是否询问一次", 逐路径复核才保证子目录
  拒绝规则不被 `**` 模式绕过; 详见 `docs/zh-cn/design/plugins.md` §8 节
- 功能埋点体系 (2026-10, 2026-11 插件面改走能力行): 核心在关键位置留出的功能埋点
  (`agentxx/feature/feature.h`: `PointBase` / `ProvidePoint<TReq,TValue>` / `JsonProvidePoint`,
  `registry.h`: 点表 + 清单, `points.h`: 三个取值型核心点与 `TokenEstimator`)。
  实现链 `plugin`(0) → `core`(1), 层内按 `(priority 升序, 登记序号)`; 调用两态:
  应用自己 `ask` (读+写值缓存、记置空标记) / 外部 `call` (只读缓存、不记置空、零副作用);
  三道保护: 载荷带 caller/viaCall、调用方自己的实现不问、同 (点, 调用方) 重入 → `busy`。
  错误码字符串 `not_callable|bad_args|no_impl|disabled|busy|failed`; 实现抛异常/非法 JSON/
  空对象都只等于"没意见"。压缩中间件经功能埋点取 token 与摘要 (见 `middlewares/summarization.cpp`)。
  统计只在开发者模式 (`dev_mode`, 启动期冻结) 收集。
  **插件面只有一套原语**: 功能埋点 id (唯一真源 `plugin/api/agentxx_point_ids.h`) 同时是
  一条能力行 (`agentxx.capabilities`, `impls: many` + `merge: first`, 只开 impl 阶段) 与
  一个同名广播频道 (`agentxx.broadcasts`) —— 要给值就 `providePoint` 登记实现行
  (回调回 JSON, `pointAnswer` 包成 `{"value":…}`, `{"disable":true}` 表示不参与),
  只想被通知就订阅同名频道; 旧的 `agentxx.agent.feature` 表与其 SDK
  (`defineFeaturePoint`/`provideFeature`) 已删。核心侧 `feature/points.h` 的点仍在,
  两边用 `setPluginPointId` 对上 (`agentxx.agent.context.countTokens` ↔
  `agentxx.agent.point.context.countTokens`)。测试: `feature_points` (核心侧),
  `plugin_point` (管理器侧), `plugin_feature` (插件面全流程), 示例插件 `example_feature`
  **官方能力 id (`agentxx.*`) 只能由主程序声明** (清单 `plugin/api/agentxx_capability_ids.h`,
  `PluginManager` 构造时按它声明, 形状同功能埋点): 插件只登记实现行, 自己声明会被框架拒
  (`... is not declared by the application`) —— 加官方能力 = 头里加一行
- 注册可逆与独占 slot (2026-10-07): 插件贡献分三类 —— **叠加型** (工具/权限声明/
  功能埋点实现行/图节点类型/广播订阅/能力/清单资源 skill·memory·mcp) 按 owner 记账: 禁用摘生效留记录,
  启用由 `start` 重新声明, 卸载全摘; **贡献型** (提示词) 记 `(owner,key,sequence,value)`
  并按基础值重新合成, 禁用/卸载只删自己的贡献 (不写回旧值, 不顶掉别人的贡献与用户直写);
  **独占型** (`set_graph_json` 执行图定义) 同时只允许一个占用者, 后到者被拒绝,
  占用者禁用/卸载恢复占用前的定义 (回到内置)。诊断: `PluginManager::registrationInventory`
  给出各分类**生效**计数 (0 = 已回到基线), 加载快照输出 `registration_total` 与图定义
  `definition_owner`; 加载失败由 `PluginManager::diagnosePluginPath` 给出"照什么改"的
  建议 (路径/清单/入口符号), 测试模块 `plugin_cleanup`

客户端 UI 组件层 (2026-09): 仪表盘/Info/装饰/overlay/中断描述共用同一套组件描述

(`agentxx.ui.item`, 数据层, 零 ABI 变更) 与同一份渲染实现:
- 描述层 `agent/lib/{include/agentxx/ui,src/ui}`: `item.h`/`item.cpp` 解析与纯文本降级
  (`plainText`)、`text_width.h` 终端列宽、`build.h` 链式构建器 (`agentxx::ui::Items`)
- 渲染层 `agent/client/.../io/tui/ui_components.{h,cpp}` (唯一实现): 文本/差异/状态图之外
  新增 横排(row)/分组框(box)/折叠(collapse)/表格(table)/树(tree)/键值(kv)/趋势图
  (sparkline)/计量条(meter)/控件(control)/提交行(submit)/自定义(custom); `canvas` 仅解析
  与降级。测量走 `measureItem` (内部渲染一次), 与真实布局高度一致
- 命中: 元素内子区域 `UiHitRegion` (局部坐标) + 滚动容器 `Scrollable::hitTestItem`
  (面板/Info/overlay/装饰不再用子项 `reflect`, 避免视口外子项残留命中区)
- 表单: 控件状态由主程序维护 (`UiFormState`; 点击/键盘/校验/取值只有一份实现),
  提交经动作通道回传 `__submit` + `{"values":{...}}` / `__cancel`;
  中断描述 (`InterruptView`) 也走同一套渲染与交互, 仅结果去处不同
  (结果通道回传 `{"values":{...}}`); 插件侧先注册内容 (`Content`) 再 `publish` 文档,
  overlay / 定时器 / 快捷键用 `showItemsOverlay`/`registerTimer`/`registerKeybind` 等
- 能力名 `agentxx.client.components` / `agentxx.client.form` / `agentxx.client.layout`
  (能力协商, 老主程序缺失即降级); 详见 `docs/zh-cn/design/plugins.md` §9.1~§9.6
  与 `docs/zh-cn/design/tui.md` §2.2/§2.6
- 定时器/快捷键新表 (2026-09): `agentxx.client.timer` (一次性/周期定时器,
  `pause_when_hidden` 区域不可见时顺延, 动画等级 Disabled 时拒绝注册, 禁用/卸载自动取消)
  与 `agentxx.client.keybind` (键位规范化 `normalizeKeybindSpec`, 界面侧
  `tui_keybind.h::keybindOfEvent`, 冲突先注册者优先, 无修饰键可打印字符不参与匹配);
  可见性快照由 UI 每帧上报 (`reportSidebarRegionVisibility`);
  设置弹窗的「快捷键」条目显示已注册条数并可打开只读列表弹窗
  (`KeybindListOverlay`: 键位 + 说明 + 归属插件; 抢不到键位的尝试以
  `ClientKeybindConflict` 记录列在"键位冲突"段)
- 补充约定 (2026-09-22): 单条 UI 描述 **1 MiB 上限** (`kUiJsonMaxBytes`; 入口拒绝整条更新
  并记日志, 注册表保持上次成功内容)、注册表条目带内容 `version`、通用字段 `when` 仅解析
  与往返保留 (渲染不处理)、树节点在有 `collapseExpanded` 时按"节点路径"键支持主程序管理
  折叠; 行元素内的 `reflect` 框由元素自有节点 (`OwnedReflect`, 见
  `agent/client/include/agentxx-client/io/tui/framework/owned_reflect.h`) 持有 —— 接入点只搬
  元素也不会悬空 (行渲染 `renderItem`/`mergeTextButton` 与命中登记
  `UiHitRegistry::add/addRegions` 都必须经它绑定 Box); 中断 ↔ 组件层唯一映射
  `middleware::itemOf/blockOf` + `preset::blocksOf`;
  SDK 便捷方法另有 `panelItems`(就地构建自动提交)/`setToolDecor`/`Items::form`
- 测试: 组件层解析/渲染/命中 `ui_items` + `tui_ui_items`; 表单 `tui_form`;
  接入点 (面板/Info/overlay) `tui_widget`·`tui_form`, 装饰 `tui_tool_header`; 插件全流程
  (含老主程序降级) `plugin_sdk`·`client_plugins`

客户端 UI 与远程交互补充 (2026-09):
- 跨设备附件选择: 远程模式下 client 与 server 不同设备时 (deviceId 比对; HelloAck 携带服务端设备 id
  与会话工作目录), 文件选择弹窗多出「本地 / 服务端」标签页 (同设备不渲染该行); 服务端页经
  `ListDir` / `ListDirResult` 列举 (服务端线程池扫描, 路径全程 UTF-8), 选中服务端文件只发送
  `pathOrUrl` (不含 base64), 由服务端自行读取编码 (BaseAgent 收到 dataUrl 为空且 pathOrUrl 为本地
  路径的附件时按路径加载, 卸载到线程池); 实现见 `io/tui/components/file_picker_overlay.cpp` 与
  `session_server_agent_io.cpp` 的 WireListDir 分支; 中文路径一律经
  `utilxx_base::pathToUtf8Generic` / `utf8ToPath` 转换 (Windows 本地代码页会导致乱码)
- 完全授权状态: `GetPermissionState` / `SetFullAuth` / `PermissionState` 三消息
  (状态源在权限中间件 `PermissionMiddlewareHandle::isFullAuthorized`, 客户端只持镜像; 点击先乐观更新,
  服务端广播回来校准); TUI Info 侧边栏底部工作目录行显示/切换该状态 (见 tui.md §2.8)
- Info 面板会话标题段 (2026-11): Info tab 内容区**第一段**显示当前会话标题
  (来自会话库 `meta.title`: 首条用户消息预览或用户改名; 无标题时显示"( 未命名 )"),
  Append/Context 段与插件段落排在它之后; 下发通道 `WireContextStats.sessionTitle`
  (空串不发, 客户端只接受非空值且切换会话时清空), 服务端缓存 `ContextStats::title`
  (加载时由 `LoadedSession::title` 恢复、首条用户消息落盘时经 `onAppendViewMessage`
  同步、改名后由 `handleRenameSession` 写入), 见 tui.md §2.7
- Info 面板 Context 段 (2026-10): 显示本会话累计消耗的 token
  (已消耗/缓存/输入/输出 + 缓存命中率), Append 段与插件段落排在它之后 (见 tui.md §2.7);
  数据源 = 会话累计用量 `SessionUsageTotals` (`Session::contextStats->usage`, 与用量记录
  `SessionStore` 的 `usage` 表在同一处结算 —— modelcall.cpp 的 `recordUsage`), 经
  `WireContextStats` 的追加字段 (`promptTokens`/`completionTokens`/`totalTokens`/
  `cachedPromptTokens`) 下发 (统一组装点 `agentxx/agent/io/context_stats_wire.h` 的
  `toWireContextStats`); 会话首次加载时由用量记录聚合恢复, 跨进程重启连续; 与状态栏的
  "上下文占用" 不是一个量 (后者随压缩回落); 未收到用量时显示"( 无数据 )";
  缓存量取上游 `usage` 回报的缓存字段 (字段名各家不同, 逐个候选解析:
  OpenAI `prompt_tokens_details.cached_tokens` / Responses `input_tokens_details.cached_tokens` /
  DeepSeek `prompt_cache_hit_tokens` / Anthropic 形态 `cache_read_input_tokens`, 见
  `openai_provider.cpp` 的 `parseCachedUsage`), 上游不回报时恒为 0
- 更新检查: `agentxx-client/update_check.{h,cpp}` 请求 GitHub `/releases/latest` (读 302 `Location`,
  对端直接回 JSON 时读 `tag_name`; 超时各 8s; 仅比较三段版本号; 失败只记日志不打扰); 启动延迟 3 秒检查,
  受设置项 `tui.checkUpdateOnStartup` 控制; 设置条目可即时检查 (有新版本开弹窗 / 已最新或失败给 toast),
  打开下载页经 `util/open_url.h` 校验 http/https 后交系统浏览器
- 设置弹窗: 条目按 界面/显示/更新/其他 分组, 内容超出终端高度时内容区限高可滚动
  (`vscroll_indicator | yframe`, 选中项带 focus 自动滚入视口, 滚轮 = 上/下移动选中项)
- 消息列表项的附件段 (2026-11, 所有消息角色共用): 展开态在消息末尾列附件
  (`|- n个附件（点击打开）` + 每条一行 `|- 类型: 文件名 大小`, 行点击在文件管理器中定位),
  折叠态只在折叠头行最右侧显示 `n个附件`; `Assistant`/`Interrupt` 不可折叠, 总是列表;
  可折叠角色名单唯一来源 `isCollapsibleRole`, 实现见 tui.md §2.18
  (`appendAttachmentList` / `appendAttachmentCount` / `attachmentListLinesOf`)
- 用户消息的初始折叠态 (2026-11): TUI 收到消息时判定一次 —— 正文换行 > 5 个或按码点计
  > 200 字则建行时折叠; 这是客户端唯一替 agent 决定折叠默认值的地方 (其余角色仍由 agent
  给定), 用户后续点击不再被覆盖 (整份 `onSync` 重建除外), 见 tui.md §2.18
- 添加模型配置 (2026-10): 选择模型弹窗 (F2) 顶部固定条目「+ 添加模型配置」打开表单弹窗
  (`ModelConfigOverlay`, 基本字段 + 高级项; 控件用组件描述层构建器 + 共用表单交互);
  提交经新线消息 `WireAddModel` 交服务端 `SessionServerAgentIO::handleAddModel`:
  校验 (`agentxx::agent::validateNewModelConfig`, 与客户端同一套规则) →
  写入 `{data_dir}/agentxx-config.yaml` 的 `model.list`
  (`agentxx::agent::appendModelConfigToYamlFile`, 文件不存在则创建, 按行插入保留注释,
  写入前内存回读校验) → 注册到 `ModelProviderRegistry` + `AgentConfig::availableModels` →
  当前会话立即切换 → 回 `WireAddModelResult` + `WireModelInfo` (先落盘后注册,
  避免"能用但重启消失"); 回执成功客户端 setPendingModel + toast;
  见 tui.md §2.11
- 配置归属 (2026-10-25): **每条配置只由真正使用它的那一侧读**, 界面进程不参与模型等
  agent 决策。`agent/client/main.cpp` 拆成两个装配函数 —— `applyPluginListConfig` (两侧共用:
  `plugin.list` 原样填进 `AgentConfig::plugins`, 由两个插件管理器按条目 `sides` 再过滤) 与
  `applyServerRuntimeConfig` (MCP/Skill/Memory/权限/子代理/worktree/dev_mode/会话语言/插件挂载);
  主分支用 `clientOnlyMode = !agentUrl.empty()` 分流: 远程 client 只填 `data_dir` +
  `plugin.list`, 不装配模型、不设 `work_dir`、不调 `validateStartupConfig` (以前会因“没有可用模型”
  直接拒绝启动), `--dump-config`/`--dump-diagnostics` 同样只导出本进程那部分并说明“其余在服务端看”;
  归属清单与判定规则见 `docs/zh-cn/design/configuration.md` 第 5 节, `config-keys.md` 表格新增
  「归属」列 (生成物, 由 `config_keys` 的 `keyOwnerOf` 出, 新增键没归类会让该模块失败)
- 空列表 banner 艺术字 `AGENT++`: 右侧 `++` 由 `BannerArtComponent`
  (`agent/client/include/agentxx-client/io/tui/components/banner_art.h`, 门槛 `High`)
  在启动阶段播放一次变形动画 —— 先画成两个与 AGENT 同风格的大字 `+`, 再变形为机器人图案
  (21 帧 × 70ms; 首帧 5 帧保持, 之后加号由外向内收回 + 机器人图案由眼睛向外长出);
  帧由 `bannerArtFrames()` 首次访问时生成 (每帧 6 行 × 68 列定宽, 末帧 = 原静态艺术字),
  播放期间 banner 子项不可跨帧缓存; 等级不足/播放结束 = 静态末帧; 见 tui.md §2.10
- share store 内存策略: 会话库 `store` 表为唯一数据源, 内存仅保留
  `SessionShareStore::kCacheCapacity` (3) 条 LRU 缓存; 首次访问某会话只取回 `max(id)` 作自增计数
  (内存占用与条目数无关); id 大于 lastId (从未分配) 按参数错误抛异常; 已不支持删除条目
- 分页参数统一命名 (2026-10): `agentxx_filesystem_read` 与 `agentxx_share_store` 的分页参数
  统一为 `offset`/`limit` (均按行计); `agentxx_share_store` 的 `opt` 取值为 `get`/`new`/`update`
  (原 `insert`/`set`), 且 `offset`/`limit` **仅 `get` 时有效** (`new`/`update` 传入即忽略, 文本原样存储)
- 插件数据目录规范 (2026-11): 布局唯一实现在
  `agent/lib/include/agentxx/plugin/plugin_paths.h` —— `{data_dir}/plugins/data/{插件 id}/`
  是插件自己的持久化位置 (缓存/索引/截图/媒体/下载/状态), `{data_dir}/plugins/installed/`
  预留给以后的安装式插件; `data_dir` 为空时一律空串 (= 不落盘, **不**回退 `~/.agentxx`)。
  主程序在 `PluginManager` / `ClientPluginManager` 的 `createInstance` 就算好并建好目录
  (实例缓存 `dataDir`), 经 `get_own_info` 的 `dataDir` 字段交给插件; 插件侧写
  `co_await ctx.dataDirAsync()` (两端同名), **不要**自己拼 `data_dir` (也不要经
  `get_config` 读主程序 dataDir 再拼子目录)。插件 id 做目录名时会安全化
  (`[A-Za-z0-9._-]` 以外换 `_`, 改过名的追加短哈希, `a/b` 与 `a_b` 不撞车); 目录按
  插件 id 划分、不按 agent 划分。`http.download` 也落在插件数据目录下的
  `data/downloads/` (由 `PluginNetService` 传入插件数据根)。现有写入方:
  planning (`plans/`) / codegraph (`sqlite/codegraph/`) / screen_capture (`captures/`) /
  chatbot (`media/{账号}/`)
- 插件工具提示词归属 (2026-10): 插件工具的提示词 (depict + 参数说明) 写在**插件自身**字面量里
  (少数插件经 `agentxx.agent.prompt` 接口表注入, 如 execute_command/codegraph/planning);
  `AgentPrompt::toolPrompt` (prompt.cpp) 只保留内置工具 (share_store / subagent /
  git_worktree / event / async_start / async_query / async_await / async_cancel),
  并保持**表中存在同名条目时覆盖插件提示词**的逻辑 (改动插件工具文案只需改插件)
- 工具集调整 (2026-10): 文件系统新增 `agentxx_filesystem_move` / `_copy` / `_remove`
  三个写类工具 (权限: move/copy 声明 `src` 写作用域, 另一个目标 `dst` 在工具内用只读三态
  查询复核; remove 声明 `path`); `read` 单次输出上限 2000 行 / 256 KiB (超过直接报错不截断);
  `grep` 的 `output_mode` 增加 `count` (只给命中文件数与命中总数); `glob` 的 `type` 声明为
  字符串数组; `web_fetch` 与 `web_fetch_markdown` 合并为 `web_fetch` (`format` = markdown|raw);
  `execute_command` 的 `all_output` 改名 `full_output`; `rag_search` 的 `top_k` 改名 `limit`;
  `string_regexp` 增加 `ignore_case`; `web_fetch` 的 `header` 声明为 object
- 多模态工具结果 (2026-11): `ToolResult` 可带 `attachments` (`MediaAttachment`:
  `type` / `display_name` / `mime_type` / `path_or_url` / `size_bytes`); 文件系统插件新增
  `agentxx_filesystem_read_media` (入参 `path`, 声明读路径权限; 配额 图片 10MB / 音频 25MB /
  视频 50MB); 只在模型条目声明了 `image_input` / `audio_input` / `video_input` 时才投递 ——
  执行完按模型能力过滤, 再经线程池把本地文件转成 Data URL, 以紧随 tool 结果的一条观察型
  `user` 消息 (带 `AutoInserted`) 注入上下文 (避开上游对 `role:"tool"` 多模态内容的 400);
  展示层另行把附件挂在 Tool 行上 (`ViewMessage::attachments`), 两层互不依赖; 跨边界的
  两段上报见 [plugins.md](docs/zh-cn/design/plugins.md) §8.4, 类型与配额见
  `agent/lib/include/agentxx/agent/media_attachment.h`
- 搜索结果的"无匹配"不是错误 (2026-11): `agentxx_filesystem_grep` 的两种空结果
  —— `file_patterns` 没展开出任何文件、或文件扫了但没有内容命中 —— 都返回 `Ok`,
  正文写明"扫了多少文件 / 用了什么模式" (与 grep 退出码 1 同语义); 只有参数错
  (含正则编译失败) 才是 `Failed`。`list` 的通配路径无匹配仍按失败处理
  (请求的路径确实不存在, 与"搜了一圈没搜到"不同)。
- 工具结果与错误约定 (2026-11 重构): 工具返回 `agentxx::util::ToolResult{text, status}`,
  **成败只由 `status` 决定** (`Ok`/`Failed`/`Interrupted`/`Canceled`), `text` 只给模型读
  - 工具实现: 参数检查失败抛 `std::invalid_argument`、运行期错误抛 `std::runtime_error`
    (库内工具) 或直接返回 `ToolResult::fail(<错误内容>)` (插件工具经 SDK 边界变成失败状态,
    不再向调用方抛); `text` 里**不要**写 `[Error: ...]` 前缀, 也不要返回 `{"error": ...}` 形态
  - 执行层 (`nodes/toolcall.cpp`) 是唯一的文本排版处 (`util::toolResultTextForModel`):
    只有 `Failed` 会被套上 `[Error: <text>]` (多行时首行 `[Error]` 后接原文), `Canceled` /
    `Interrupted` 在无正文时补 `[Canceled]` / `[Interrupt]` 占位, `Ok` 原样透传
  - 失败标记只写在展示消息上 (`ViewMessage::ToolData::status`, 随 `update_message` 的整条工具行下发),
    **客户端只看该字段**, 不再解析结果文本; 出现在文本里的 `[Error: ...]` 只是给模型看的排版,
    不代表状态 (工具可能正常返回一段含该字样的内容)
  - 插件边界: `agentxx.agent.tools` 表 v4, 工具结果**分两段**上报 ——
    `AgentxxPluginToolNotify.done(host_ud, status, result, payload)`:
    `result` = `ToolResult.text` (**原样字节**, 插件不猜编码; 主程序按 `needsUtf8Conversion`
    判定后才 `autoConvertToUtf8`), `payload` = 除正文外的元数据 JSON
    (如 `{"attachments":[…]}`; 无元数据传空串, 零开销); 另有 `done_text` (只有正文)
    与 `done_frame` (整帧) 两个便捷入口, 主程序侧统一由 `makeToolNotify` 填
    (`agent/lib/include/agentxx/plugin/tool_result_frame.h`)
  - **正文绝不进 JSON**: 阶段一曾用 `__agentxx_tool_media__` 信封把元数据塞进正文串,
    正文被迫参与 JSON 转义/转码 (`packEnvelope`/`unpackEnvelope` 已删); 现在两段经
    `[uint32 正文长][uint32 元数据长][正文][元数据]` 裸帧过 `PluginxxOpCore`
    (它只有一个字符串完成包, 库不可改), 帧只在进程内 SDK ↔ 主程序之间流动
  - **通知器入口必须由 host 侧提供, 插件侧 Job 只存值**: `destroyFrame()`
    (→ cleanup → delete Job) 先于 `notifyHost()` 执行, 通知器引用 Job 内存就是
    use-after-free (ASan 实测); 取消时连元数据一起清
  - 插件工具成败仍由状态位表达 (`PLUGINXX_OPERATOR_OK`/`FAILED`/`CANCELED`);
    `toolAsync` 的协程体 (含 `onWorkerAsync` 包装的阻塞工作体) 可以直接返回 `ToolResult`;
    插件互调用 `callToolAsync` (返回正文) 或 `callToolResultAsync` (返回完整 `ToolResult`,
    工具失败不抛、看 `status`, 取消抛 `CanceledException`)
- 输入分页 (2026-10): 单条输入达到 `AgentConfig::userInputSummaryLimitLength` (默认 8K utf8 字符,
  0=关闭) 即把原文经 share store 卸载, 上下文/请求只留开头片段 + `agentxx_share_store` 取回提示
  (模型按行取回); 覆盖两处入口 —— 队列里的用户消息进入轮次时 (`BaseAgent::runTurnAsync`)
  与 next-step/inject 注入 (`nodes/session_context.cpp` 的 `drainPendingSessionInputs`);
  **展示历史与 TurnStart 回显保留完整原文** (只压缩模型看到的那份);
  与 toolcall 输出压缩共用同一实现/提示格式 (agentxx::util::offloadShareStoreIfOversized),
  阈值与判定见加载快照 `limits.user_input_summary_limit`
- markdown 代码块折行: FTXUI 对超出盒宽的元素是裁剪而非折行, 故 ``` 围栏内容在构建期
  按显示宽度折行 (`markdown::wrap_line_by_width`, 见 markdown_ftxui 的 `build_code_block`):
  折行宽度 = 可用宽度 - 左右各 1 列内边距 - 外层缩进 (块引用每层 2 列 / 列表项前缀,
  构建期经 `tl_indent` + `IndentScope` 累加); `estimateMarkdownLines` 用同一函数统计
  行数, 两侧算法必须保持一致 (改动折行规则时两处同步)
- 可观测性 (2026-10-07): `agentxx::util::KeyMetrics` 记轮次终态/TTFT/
  模型调用与用量/工具终态/压缩, 挂在 `AgentContext::metrics`, 加载快照含 `metrics` 段;
  `agentxx::util::buildDiagnosticsText` + CLI `--dump-diagnostics` 导出
  环境/指标/加载(含配置 JSON)/会话摘要/日志尾部, 默认不含消息正文、不含凭据取值
  (内容过 `redactSecrets`); 日志尾部经 `enableLogCapture` 的进程内环形缓冲捕获
  (只保留最近 512 行: 诊断捕获、TUI `TUILogSink`、FFI 日志环同一个上限)
- 事件中枢与异步挂起 (2026-11, 详见 [events.md](docs/zh-cn/design/events.md)):
  `agentxx::events::EventHub` (`AgentContext::eventHub`, 每个根一份) = 有状态记录
  (`EventRecord`: kind/state/历史值) + 等待句柄 (`EventWait`: mode first|each|all,
  delivery next-step|inject|next-turn|none) + 投递; 它**建在总线之上** (只订阅 `plugin.`
  前缀; 内置源直接 `publishValue` 不走总线), 总线仍只做通知; 名字规则唯一实现在
  `agentxx/event/naming.h` —— 三族命名空间 (内置 agent 端 `agentxx.agent.*` / 内置 client 端
  `agentxx.client.*` / 插件 `plugin.<插件名>.*`), 写侧只能落在自己那一族的根下 (插件写
  `plugin.*`, 不限定插件名, 只建议用自己的)、读侧可跨族但必须全名,
  **框架只校验不补前缀**; 中枢事件名**就是**总线主题, 内置值事件统一在
  `agentxx.agent.event.` 段 (与强类型主题分开), `turn.`/`tool.`/`async.`/`timer.`/`host.`
  子段保留给框架; 功能埋点 id 同一套规则 (`agentxx.agent.point.*` / `plugin.<名>.*`);
  投递文本是三段纯文本 `[Event] <名字>` / `[Info]` (mode/wait/status/ref/label/note) /
  `[Content]` (值本身: 对象/数组给紧凑 JSON 原样、字符串给原文、多值给 JSON 数组 ——
  **不解释字段, 不动别人自定义的 JSON**; 只对 `agentxx.agent.async.*` 把 `content`
  产物正文按原文单独给出; 没值时段标记写 `[Content: empty]`, 与命令工具的空段
  (`[StdOut: empty]` / `[StdErr: empty]`) 同一种写法, 常量在 `event/text_sections.h`);
  超长整段转 share store,
  阈值 = `toolcallSummaryLimitOutputLength` 与 `event.value_max_bytes` 取小 ——
  首行仍以 `[Event]` 开头 (不命中工具失败前缀, 提示词也按这个首行识别事件输入);
  展示历史里它是 `ViewMessage::Role::Event` (LLM 上下文仍是 `user` 消息;
  角色由 `ViewMessage::roleOfInputSource(source)` 推导, 默认折叠, 界面上是
  `+ [事件] <名字> · <内容预览>` 折叠头 —— 标记与前缀高亮色, 折叠态名字/内容 dim,
  预览取 `[Content]` 段首行, 见 tui.md §2.17); 往会话塞输入统一经 `SessionInputSink`
  (实现 = `SessionServerAgentIO`, 弱引用挂 `Session::inputSink`), 空闲开新一轮 / 在跑写
  `Session::pendingInputs_`; 轮末把落在最后一次模型调用之后的 next-step 输入提升为下一轮
  (`rolloverLeftoverNextStepInputs`, 仅在有驱动端时)。内置事件源
  `agentxx.agent.event.turn.start`/`.turn.end`/`.tool.end.<工具名>`/
  `.timer.<名字>` 先问 `wants()` 再发 (后台任务的 `agentxx.agent.async.done` 是唯一
  落在 `agentxx.agent.event.` 段外的内置值事件, 见下面的后台任务段)。
  **模型侧工具族** (2026-11): `agentxx_async_run` (`tool` + `args` + `notify`, 默认 `true` =
  结果自动插回上下文 + `delayMs` 起跑延时 + `queueTimeoutMs`/`runTimeoutMs` 两个时限) /
  `agentxx_async_query` (`group` 六档或 `id`; 延时中的项开头标签 `*`) /
  `agentxx_async_await` (`id` + `timeoutMs`) / `agentxx_async_manager`
  (`opt` = `cancel` / `delay`, `id` 数组, `delayMs`; 早期的 `group` 批量参数已删),
  以及只管发布侧的
  `agentxx_async_emit` (`event` + `value` / `end:true`, 建事件时可选
  `public_publish` / `label`; 可以指向任意合法事件名, 能不能发看该事件创建时是否声明了
  公开 (`PublishMask`), 创建者自己与框架段内的内置源不受限)。早期的 `watch`/`await`/`status`/
  `list`/`works`/`cancel` 参数与 `after_ms`/`every_ms` 已删除 (模型不再等任意事件、不再自建定时器),
  `agentxx_tool_async` 已改名为 `agentxx_async_run` (早期还叫过 `agentxx_async_start`)。**事件中枢恒常驻**:
  `event.enable` 配置键已删除 (插件面 `AGENTXX_PLUGIN_EVENT_ERR_UNSUPPORTED` 只给没有中枢的
  嵌入环境/老主程序)。配置键 `event.*`
  (value_max_bytes/wait_timeout_ms/max_waits_session/allow_headless_turn/delivery)。
  诊断: `KeyMetrics` 的 `events.*` 三计数 + 加载快照 `event_hub` 段 +
  `--dump-diagnostics` 的 `## event hub`; 测试模块 `event_hub` /
  `event_tools` / `event_delivery` / `event_subagent` / `async_tools` / `plugin_broadcast`。
  插件面**没有**事件中枢表 (`agentxx.agent.event` 已删): 发值/收值/结束都走广播表
  (`agentxx.broadcasts`), 中枢只做“记录 + 等待 + 投递给会话”的内部机制。
  示例插件 `example_event` (声明频道 / 发布 / 订阅 / 读当前值 / 结束)。
- 后台任务 (async work, 2026-11, 详见 [events.md](docs/zh-cn/design/events.md) 第 8 节):
  `agentxx::agent::AsyncWorkManager` (`agent/lib/{include/agentxx/agent/async_work.h,src/agent/async_work.cpp}`,
  由 `AgentHost` 持有并通过 `friend` 访问其私有接口) = 任务表 (`AsyncWorkEntry`: kind/state/
  queueKey/时间戳/结果) + 每队列 FIFO + 额度 + 结束 linger 清扫 + 取消/查询 + 指标记账;
  `kind` = `agent` (起一个 agent 跑任务) 或 `tool` (把一次工具调用放到后台跑,
  入口 `agentxx_async_run`; 权限在提交时按目标工具
  问一次、取消是通知式的尽力而为 (`AsyncWake`, 不再 50 ms 轮询); 工具在创建者身上查 —— 内置/中间件工具走
  `AgentContext::builtinToolIndex` (对象归图引擎, 任务期间锁住 `AgentContext::engine`),
  插件/动态注册的在 `toolRegistry`; **除了 `agentxx_async_run` 自己, 任何工具都可以**
  (含其他后台任务管理工具、内置工具), 参数原样转交并补 `sessionId` /
  `tool_call_id`)。**延时**: `AsyncWorkSpec::delay` (`agentxx_async_run` 的 `delayMs`) 未到
  时任务一直是 `queued`, pump 跳过它 (不占名额、不挡后面的); 到期靠管理器一条共享
  `asio::steady_timer` 唤醒重推; `AgentHost::startAsyncWorkNow`
  仍可抹掉剩余延时 (内部 API; 模型侧已删 `start_now`, 用
  `agentxx_async_manager {opt:"delay", id:["..."], delayMs:0}`)。**三个时限**:
  `queueTimeoutMs` (延时结束→起跑, 到点出队按 `failed` 收尾) / `runTimeoutMs`
  (起跑→结束, 两种任务都算数: agent 任务置令牌由引擎停下, tool 任务只结束等待) /
  `agentxx_async_await` 的 `timeoutMs` (只结束这次等待, 不动任务); 排队/运行两条超时走
  同一个 `finishEntry` (发结果事件 + 界面通知 + 释放会话存储占用 + 队列补位)。**子代理回归同步**: `agentxx_subagent` 不再隐式异步 (删掉了
  `async_work.enable` 决定形态的老行为), 要后台跑就 `agentxx_async_run
  {tool:"agentxx_subagent", args:{subagent, message, ...}}` —— 参数与直接调用完全一致,
  内部按 `kind=agent` 提交; 受理返回 `{started:true, asyncId}`、正文 `Async started, id=...`。
  **notify 默认开**: 任务收尾时由 `AsyncWorkManager::finishEntry` 直接交给会话 (不经
  事件等待; 轮次在跑 → 下一次模型调用前插入; 轮次已结束 → 入队开新一轮;
  `notify:false` 只落任务表)。**有人等着就不重复投**: `agentxx_async_await` 在任务未结束
  时在条目上登记一次等待 (`AsyncResultTicket` + `AsyncWake`，和任务表同一把锁)，
  收尾时正文直接交给等待方、本次不再投递；任务早已结束时 await 读任务表再给一份
  (工具语义)。投递复用 `EventHub::deliver` 的决策段，`source` 仍是
  `event:agentxx.agent.async.done` (界面/协议零改动)；事件本身只做广播，仍是单一事件名
  `agentxx.agent.async.done` (`naming.h` 的 `kAgentAsyncPrefix`，值里用 `asyncId` 区分，
  `asyncId` 就是任务 agent 的 `sessionId`)。
  并发只有每队列额度 (默认队列 = 创建者 agentId, `async_work.max_concurrent` 默认 3),
  **不设**排队条数/嵌套深度/全局上限。取消/改延时: `agentxx_async_manager {opt:"cancel"|"delay", id, delayMs}`
  (只限本会话启动的, `id` 可传数组)、`AgentHost::cancelAsyncWorks(ctx)` (排队中的
  直接出队并立即发终态, 运行中的置取消令牌, 被取消同样发终态)。等待与取消都用 `AsyncWake`
  (共享 `steady_timer` + 原子计数): 完成/取消/超时 `signal()` 立即唤醒等待方, 旧版的
  50 ms 定时器轮询已删。`kind=tool` 的工具本体拿不到任务令牌
  (`execute_async(const Json&)` 无取消参数), 取消只结束等待。查询: `agentxx_async_query`
  (`group` = `all`(本会话)/`queued`/`running`/`done`/`failed`/`canceled`, 或 `id`)。
  取消令牌独立于轮次, 子代理上下文继承父 hub; 压缩等内部直调一律同步。
  配置 `async_work.*`: `enable`/`max_concurrent`/`interrupt_policy`(bubble|deny|allow)/
  `session_store`/`session_store_keep_days`/`linger_ms`/`result_max_bytes`。
  **中断策略**: `bubble` 把权限询问/HIL 冒泡到创建者会话 (创建者已销毁按拒绝);
  `deny`/`allow` 不冒泡, 在任务自己的会话总线上注册固定应答器
  (`installAsyncInterruptResponders`: 权限一律拒绝/允许, 其他 HIL 中断 deny 按取消收尾 /
  allow 用空结果恢复)。**会话落盘** (可选): 目录 `{创建者会话目录}/agent/{asyncId}`,
  提交时按 (存储根, asyncId) `claimSession` 独占、任务结束 `releaseSession`;
  创建者无 `dataDir`/`sessionStoreDirectory` 时明确拒绝 (不默默不落盘);
  `session_store_keep_days` > 0 时, 提交带落盘任务时顺手清掉过期任务会话目录。
  诊断: `KeyMetrics` 与加载快照的 `async_work` 段; 测试 `async_work` /
  `async_tools` / `event_subagent` / `event_tools`。**界面**: TUI Info 侧边栏「后台任务」段 (排在 Context 段
  之后、Append 段之前) 经 `WireContextStats.asyncWorks` 追加字段下发 (最多 10 条, 为空不带,
  老客户端忽略), 分类显示为 `|- 运行 n` / `|- 排队 n` / `|- 完成 n` 三段 (完成段条目带
  单字符标记 `#`/`x`/`-`, 排队条目不显示排队位, 所有列表项统一 hint 色), 只展示不给取消入口 (`info.asyncWork*`
  一组文案键; 测试 `tui_widget` 的 `test_info_sidebar_async_works`);
  **刷新**由任务表驱动: 提交/起跑/终态/排队中取消经 `SessionInputSink::onAsyncWorksChanged`
  通知创建者会话的端点, 端点合并后重推统计, 有排队/运行条目时按秒续推 (测试 `async_work`
  的 `test_works_changed_notification`); 详见
  [tui.md](docs/zh-cn/design/tui.md) §2.7。**插件接入示例** (`agentxx_chatbot`,
  测试 `chatbot_task` / `plugin_example_chatbot`): 业务任务记录在 `chatbot_task.{h,cpp}` (纯逻辑,
  编进测试), 模型工具 `chatbot_task` (`submit`/`status`/`cancel`/`list`) + 命令
  `/agentxx-cmd task ...` + 侧边栏「机器人」栏的「后台任务」段; 提交快照里的人设插件清单
  用 `plugins.exclude` 把自己排除 (后台任务没有聊天会话, `chatbot_*` 在那边定位不到对象);
  **结果回调是插件投递而不是 `notify_delivery`** —— 插件提交的任务挂在内置根的中枢上
  (`runtimeSubmitAsyncWork` 用 `primaryAgent_` 上下文), 而插件自己开的会话属于它的根,
  中枢投递会因 "session not found" 丢掉。**模型注册表已下沉到 `AgentHost`** (2026-11-05):
  所有根/子代理/后台任务共用一份 `ModelProviderRegistry` (同名模型 `getProvider` 返回
  同一个实例, 运行时 `AddModel`/`RemoveModel` 对所有人立即生效); HTTP keep-alive 连接池
  本来就是 `utilxx::HttpClient` 的进程级单例。**聊天消息投递 (2026-11)**: 会话正在跑时
  新到的消息按 `delivery: next-step` 插进本轮 (`flush()` 通道忙时改投 next-step, 不再攒到
  TURN_END), 模型在下一次调用前就能看到; 被动回复的 `msg_id` 过期 (群 5 分钟 / 单聊 60 分钟,
  同一 `msg_id` 群最多 5 次) 时自动改写成带 `@发送者` 的主动消息重投, 并在
  `chatbot_send_message` 的返回里带 `warning`; 该工具默认等平台结果
  (`behavior.sendResultWaitMs`, 默认 4000, 0 = 只排队), 失败才算失败。
- 会话运行时 (2026-10): `agentxx.agent.runtime` 表让插件挂自己的**根 agent**
  (`mount_root`: 只能放 `start`, `config_json` 给提示词/工具白名单, `mount_plugins` 给挂载策略,
  默认 `include_creator=false` 切断递归) 并在上面开**会话通道** (`open_channel` 一个
  `sessionId` 一条; 事件 `READY`/`TURN_*/DELTA_*`/`INTERRUPT`/`CLOSED`; 输入/取消/换模型/
  应答中断; 查询状态/上下文/清单), 另有**触发器** (QUEUE/COALESCE/DROP_IF_BUSY, 背压
  64 条/8 KB) 与**定时器**。预算: 根数 = `AgentHost::Config::maxRoots` (默认 8, 含内置根),
  每根 64 通道, 每实例 256 触发器+定时器; 禁用/卸载按 owner 整批回收。
  通道事件回调在根所属 io 线程,**不得同步阻塞**。SDK 便捷层在
  `plugin_kit.h` (`AgentIfaces::runtime` + `mountRoot`/`openChannel`/`sendText`/`addTrigger`
  等), 示例插件 `agent/plugins/example_runtime`, 测试 `plugin_agent_runtime` (199 条,
  主程序侧语义) 与 `plugin_example_runtime` (49 条, 真实插件全流程); 详见
  [plugins.md](docs/zh-cn/design/plugins.md) §19。
  **后台任务入口 (v2)**: `submit_async_work` (参数 `AgentxxPluginAsyncWorkSpec`,
  返回 `asyncId` = 任务会话 id) / `cancel_async_work` / `get_async_work` /
  `list_async_work`, SDK `submitAsyncWork`/`cancelAsyncWork`/`getAsyncWorkJson`/
  `listAsyncWorkJson`; 只能碰本实例提交的 (owner `plugin:<实例名>`), `on_event` 回调在
  容器 io 线程、实例释放后不再进入插件代码。
  注: 提示词只按 **agent 级** 支持修改 (根 `config_json` 的 `prompt`), **不做**会话级
  提示词来源 —— 一个 agent 管理的会话、提示词、插件等保持一致
- 插件表调用只有两种形态 (2026-11): **asio 异步操作** (`xxxAsync(...)` /
  `pluginxx::asyncTableOp(ctx, ex, start)`; agent 侧 kit 的 `tableOpAsync` /
  `sendInputAsync` / `openChannelAsync` / `submitAsyncWorkAsync` 等 `*Async` 入口都是这一类的包装),
  以及 **回调** `tableOpCallback(ctx, start, done)` (同步函数里发起时要结果时用)。
  **插件协程一律是 `asio::awaitable`**, 插件源码只用 `*Async` 入口 (任务体、工具体、能力体、
  图节点体都一样, 取消统一走 `asio::cancellation_signal`); 25 个内置插件已全部是这一形态
  (`toolAsync` 56 处)。kit 自制的 `pluginxx::Task<T>` / `TableOpTicket` / `whenAll` /
  `tableOp` / `sleep` / `offload` / `yield` / `invoke_cap` 与它们的 awaiter 类型
  **已全部删除** (2026-11, 见 `resource/history/coroutine-unify/`), `boundaries` 规则 16
  会拦它们回退。
  **这一类的文本参数一律按值 (`std::string`)**: `asio::awaitable` 的帧只在参数上做复制,
  引用/视图在“发起后不立即 `co_await`”时 (例子: `spawnIo` 交给另一个执行器) 就是悬空读
  (实测 ASan `stack-buffer-overflow`)。
  阻塞包装 (`tableOpBlocking` /
  `invoke_capability_blocking` / `call_tool_blocking` / kit 侧 `*Blocking`)、同步等待原语
  `pluginxx::tableOpSyncWait` 与它服务的同步桥 (`SyncBridgeCallback` + `OpCore::commit`
  就地回调) **已全部删除**; 运行时与后台任务的 `*Sync` 便捷形态同样删除 (`mountRootSync`
  / `openChannelSync` / `submitAsyncWorkSync` ...), client 侧 `clientTableOp` /
  `clientTableText` / `clientTableHandle` 也没了。现在的替代: 要结果就写协程
  (`co_await *Async(...)`), 不要结果用 `*NoWait` / `clientTableCall`。
  `boundaries` 规则 16 扫这些名字拦回退。
  插件执行线程上仍不等待: kit 入口用 `refuseOnPluginThread`, 在插件执行线程上直接返回
  失败并带原因文本 (操作已提交但拿不到结果)。`tableOpCallback` 的 `user_data` 必须是一块
  至少 8 字节的真实内存 (主程序会对它按指针读 8 字节), 因此内部用带 `magic` 字段的
  `Holder` 包住函子 —— 直接 `new Done(...)` 时空函子只有 1 字节, ASan 会报
  heap-buffer-overflow。插件代码一律异步/提交即返回: `finishLater(notify)` + `ctx.spawn(...)` +
  `return later.provider()`, 表调用逐条 `co_await`; 挂载带挂载级状态时返回自己的状态对象
  (unmount 收到它)
- **插件执行线程 (2026-11)**: 插件代码不再跑在主程序 io 线程上。`PluginRuntime::pluginExecutor`
  (空 = 与改造前完全一致) 由主程序绑定: agent 侧 `AgentHost::loadPluginsAsync` 起一条
  `pluginxx::PluginExecutorThread` (`agentxx-plugin`), client 侧由
  `ClientPluginManager` **首次加载插件时自动起** (`agentxx-client-plugin`, 没有开关)。
  所有"主程序 → 插件"的调用经
  `pluginxx::dispatchToPlugin(inst, label, fn, opts)` 投到那条线程 (派发时取 `InstanceLease`,
  拿不到就丢弃并计数; 同实例 FIFO, `stop` 也走同一条队列); 状态仍只在 io 线程。
  io 线程永不阻塞等插件线程; 反向的"插件线程同步等 io"也不再放行 (kit 全部入口是
  `refuseOnPluginThread`), 插件要结果就写协程或回调形态。
  **加载期与卸载期**：`dlopen`/`create` 走 `runLoaderTask`（agent 侧与 client 侧都投
  线程池，没有线程池时退回调用线程），`get_info` 只返静态元数据；`destroy` 在卸载线程
  上执行，约定只释放本地对象（不调表、不起线程，线程与注册已在 `stop` 收完）。
  `scheduler.is_io_thread` 名字未改, 语义变成"当前线程是不是该插件的执行线程"。
  目标线程模型: agent io + agent 插件 + client io + client UI + client 插件 + 后台任务池。
  诊断: `pluginCallbackStats()` (次数/平均/最大/超预算/dropped/unschedulable;
  预算固定为框架默认 100 ms, 嵌入方经 `setPluginCallbackBudget` 可改, 暂无 yaml 键)。测试模块 `plugin_executor`
  (含真实 `AgentHost` 加载 `agentxx_javascript_engine`、派发/FIFO/租约/预算/生命周期)。详见
  [plugins.md](docs/zh-cn/design/plugins.md) §15.3
- client 侧六张表同一套契约 (2026-11): `agentxx.client.ui` / `session` / `wire` / `self` /
  `timer` / `keybind` 全部 v2 异步, **没有保留的同步成员** (连 `is_visible` 也走异步);
  渲染回调与命令 `execute` 也是异步 (主程序给 `PluginxxOperatorNotify`, 回调可立即
  `notify` 交出内容 = 同步完成)。插件按“要不要结果”选写法: **不要结果**用
  `clientTableCall(...)` 或 `ClientPluginBase` 的提交即返回方法 (`showOverlay` /
  `showToast` / `open*`), 界面内容用 `clientRegisterContentAsync` + `Content::publish`,
  **要结果**用
  `co_await clientTableOpAsync(ctx, ...)` + `clientHandleOf<T>` (没有同步入口: 插件执行
  线程与 client io 线程是两条线程, 等结果一律协程或 `tableOpCallback` 形态)。
  回答型回调收尾用 `notifyText` / `notifyError`
  (回调要把 `notify` 的两个字段按值带走再传给协程, 指针在回调返回后不再可用)。
  新写的注册事务用协程形态: `ClientPluginBase` 继承
  `pluginxx::PluginBaseT<ClientIfaces>` (有 `ctx.spawn(...)` / `bridge()`), 用
  `finishLater(notify)` + `co_await clientTableOpAsync(ctx, ...)` + `clientHandleOf<T>`
  (参考 `example_plugin` 的 client start); `ClientIfaces` 的 `tasks` 供 `spawn` 登记取消。
  client 定时器另有**回调未返回就跳过到期**的规则 (`ClientTimerImpl::inFlight`),
  否则慢回调返回后会连着补跑积压触发。
  **入参都是借用视图**: 主程序投递前必按值拷贝 (`copyView`), 否则跨线程执行时
  heap-use-after-free (ASan 实测); 派发到插件线程的闭包同理, 不得捕注册表快照里的指针
  (只捕回调与它的 userData)
- 接口表数量: agent 侧 18 张 (9 张通用表 `<应用名>.*` 即 `agentxx.*`: broadcasts/capabilities/
  scheduler/tasks/cancel/plugins/config/json/log + 9 张业务表 `agentxx.agent.*`,
  不含两侧都有的 `agentxx.net`;
  业务表含 `agentxx.agent.session` (共享存储 / 工作目录 / 取消查询 + **会话消息读写**:
  展示历史与 LLM 上下文各一套 `get/count/set/append/update`; `append`/`update` 都是复数,
  `update` 按消息 id 定位; LLM 消息的 id 只在进程内稳定; 旧的 `agentxx.agent.context` 表
  与 `emit_message_tip` 已删)、
  `agentxx.agent.mount` 挂载查询 `list`/`get`,
  以及 `agentxx.agent.runtime` 会话运行时 —— 插件挂自己的根 agent
  (`mount_root`/`unmount_root`)、在上面开关会话通道 (`open_channel`/`close_channel`/
  `send_input`/`cancel`/`select_model`/`respond_interrupt`)、查询
  (`get_channel_state`/`get_context_messages`/`list_runtime`) 与事件驱动
  (`register_trigger`/`emit_event`/`register_timer`), **v2 表尾追加后台任务四成员**
  (`submit_async_work`/`cancel_async_work`/`get_async_work`/`list_async_work`; 只能碰本实例
  提交的, owner = `plugin:<实例名>`, 禁用/卸载按 owner 批量取消; 参数
  `AgentxxPluginAsyncWorkSpec` 尾部追加了 `tool_name`/`tool_args_json` 支撑 `kind=tool`、
  再追加 `delay_ms`/`queue_timeout_ms` 支撑起跑延时与排队时限, 基线停在 `offsetof(tool_name)`,
  读侧用 `specHas` 判定)。**v3 起 21 个成员全部改成异步操作契约**: 受理即返回, 句柄 id 与
  查询结果经 `payload` 交回 (id 是十进制文本), 业务失败的原因文本形如
  `open_channel: conflict`, 详见 [plugins.md](docs/zh-cn/design/plugins.md) §19,
  client 侧 16 张 (9 张框架通用表 + `agentxx.net` + 6 张自有表 `agentxx.client.*`:
  ui/session/wire/self/timer/keybind)
- **网络能力 `agentxx.net` 是通用表** (两侧都提供, 不计入上面的 9 张业务表):
  插件不自己建连接 —— HTTP / WebSocket / TCP / UDP / HTTP 服务端都经这张表转给
  `utilxx::NetHub` (自有网络线程, 按插件实例记账; 禁用/卸载时 `shutdownOwner` 整批收掉)。
  两个入口 `call` (异步操作契约, 没有同步版本; `cb = NULL` = 提交完不管) / `cancel`;
  **表入口结果码只表示受理层面**, 业务结论在
  结果 JSON 的 `ok` 里 (连不上/超时是 `code=OK` + `ok:false`)。入口码取
  `pluginxx/api/result.h` 的通用段 (`PLUGINXX_RESULT_*`; 网络实现的内部错误 -99 在表入口换成
  `ERR_INTERNAL` -999), 结果 JSON 的 `error` 给**名字** (通用段名称 + 网络段
  `utilxx/net_error.h`; 2026-11 起 `bad_args`→`invalid_argument`、`too_many`→`busy`、
  `cancelled`→`canceled`、`not_running`/`closed`→`not_connected`、`no_data_dir`→`write_failed`,
  旧名不再产生)。事件发到
  `plugin.<插件 id>.net` 广播 (载荷带 `kind` + `id`; `ws.connect` 只发起, 握手完成看
  `ws.open`)。SDK: `co_await netCall(ctx, op, args)` / `netFetch` / `netDownload` /
  `netHttpServe` / `netInfo` (要结果), `netSubmit` 与包装 `netWsConnect` / `netWsSend` /
  `netWsClose` / `netHttpRespond` (提交完不等), asio 形态 `netFetch(ex, host, net, url, options, token)`;
  **不再提供阻塞等待**: 确实需要阻塞的插件自己写“回调 + 条件变量”小助手
  (完成回调在插件执行线程派发), **不得在插件执行线程上等** (`scheduler.is_io_thread`
  先问一句)。
  4 个网络插件已全部迁完 (`websearch` / `rag_search` / `text_selection_monitor` / `chatbot`),
  插件里不再出现 `utilxx/http_client.h` / `ws_client.h`; 详见
  [plugins.md](docs/zh-cn/design/plugins.md) §22
- 接口表版本与基线 (**当前代次 9** (agent 侧) / **9** (client 侧), 全局 API 版本 = 9:
  v2 是多 agent 挂载换代;
  v3 把通用表里的业务成员 (会话工作目录 / 取消查询 / 工具提示词) 迁回 agentxx 业务表
  并把 "agent" 用词泛化为 "作用域"; v4 = 工具结果换代 (成败改由状态位表达);
  v5 = 迁移到 `cxx_pluginxx` 0.3.0 (旧通知表与事件表删除 → 广播频道 + 能力实现行,
  client 侧 `events`/`json`/`log` 三张表删除, 能力行带 scope);
  v6 = 工具结果两段上报 (`AgentxxPluginToolNotify`, `agentxx.agent.tools` 抬到 4);
  v7 = 表成员全改**异步操作契约** (agent 9 张业务表 + 运行时会话表 + 框架通用表;
  SDK 只留 `co_await xxxAsync(...)` / `tableOpCallback`, 删掉全部阻塞形态);
  v8 = 插件接口重构 (入口符号统一 `agentxx_agent_plugin_*` / `agentxx_client_plugin_*`,
  `get_info` 改填表, `create` 合并 start 且与 stop/destroy 同一套异步"恰好一次 notify" 协议;
  每端一个管理器启动即建 — 一条插件执行线程 + 一个工作池, 工具只剩 `tool`);
  v9 = 会话消息读写 (`agentxx.agent.session` 抬到 5: 删 `emit_message_tip`, 追加展示历史与
  LLM 上下文的 `get/count/set/append/update` 十项; 旧 `agentxx.agent.context` 表删除);
  client 侧 `AGENTXX_CLIENT_PLUGIN_API_VERSION` = **9** (client 六张表改异步 +
  渲染/命令回调改 notify; client 侧没有保留的同步成员);
  业务表 `version` = `MIN_VERSION` = 2 ~ 5, 通用表见 `pluginxx/api/tables.h`,
  基线 = 重置时的完整布局):
  - **库里的默认值不改**: cxx_pluginxx 的 `abi.h` 中 `PLUGINXX_API_VERSION` /
    `PLUGINXX_MIN_API_VERSION` 恒保持 1 (多主程序共用); agentxx 在 `agent/CMakeLists.txt`
    用 `AGENTXX_PLUGIN_API_VERSION` 选项向全局 FLAGS 追 `-D...=9` 覆盖, 并随 `CMAKE_ARGS`
    传给 cxx_pluginxx 的嵌套构建 (installed targets 的 INTERFACE 定义随之变成 9)
  - 改代次时注意构建缓存: 覆盖时必须**先剔旧值再追加** (否则嵌套 ExternalProject
    会一直用缓存里的上一代值编译)
  - `agentxx.config` 现有 `get_config/get_plugin_args/get_plugin_config_path/get_language/set_language`,
    `agentxx.cancel` 只有 `op_cancel`; `get_session_work_dir`/`is_canceled` 在
    `agentxx.agent.session`, `get_tool_prompt` 在 `agentxx.agent.prompt`
  - 每张表**四件套齐全**: IID + `struct_size` + `version`/`_VERSION` + `_MIN_VERSION` +
    `_BASELINE_SIZE`; `plugin_iface_meta.h` 各一条 `IfaceMeta` 特化
  - 整表判定 `IID 命中 && version >= MIN_VERSION && struct_size >= BASELINE_SIZE`
    (`pluginxx::validateInterface`, 不再写死字面量 1);
    追加段成员必须 `pluginxx::ifaceHas<&表::成员>(t)` 判定 (只判空不够)
  - 改动规则: 成员只能追加在表尾 (基线不变 + `VERSION` +1 + `ifaceHas`);
    重排/改签名/删成员 → 换 IID; `MIN_VERSION` 只在破坏性改动时 +1
  - 跨边界结构体 (spec / input) 统一带 `struct_size`: 填充方填长度, 读取方用
    `agentxx/plugin/api/plugin_spec.h` 的 `specSizeOk` / `specHas` 判定
  - 业务表入口一律返 `agentxx_result.h` 的 `AGENTXX_RESULT_*` (`OK` = 0, 失败在
    `-5000 ~ -5010`, 段位由 `pluginxx/api/result.h` 约定给应用): 新写/改动入口不写裸 `-1`/`0`,
    判定用宏名, 拼文本用 `agentxx::plugin::resultName(code)`; 句柄 id / 条数 / 0-1 查询不是返回码;
    框架通用表 (`agentxx.*`) 与 `agentxx.net` 仍用 `PLUGINXX_RESULT_*`; 全表与分类见
    docs/zh-cn/design/plugins.md §8.3
  - 自检: `boundaries` 逐表校验四件套与**成员顺序清单**; `plugin_runtime` 校验判定
    三态与布局偏移; 详见 docs/zh-cn/design/plugins.md §17
- 通知型功能埋点派发 (2026-11, 原 `agentxx.agent.hooks` 表已删除):
  - 7 个通知点各在调用点发一次广播 (`agentxx.agent.point.turn.start` / `turn.end` /
    `model.start` / `model.run` / `model.end` / `tool.start` / `tool.end`), 插件**订阅同名频道**
    即收到; 没有处理器注册表、优先级、撤销句柄 —— 收不收、谁先谁后由广播订阅与派发顺序决定
  - 主程序侧只有一个派发器 `PluginHookDispatchHandle` (中间件句柄名 `plugin_points`),
    属于**挂载**而不是插件: 建挂载时挂上, 插件禁用/启用/卸载/轮末清理都不动它,
    拆挂载 (`unmountAgentAsync`) 或挂载析构时摘掉
  - 载荷固定 `{agentId, sessionId, point}` (不给会话内容, 不随上下文增长); 订阅侧按 `agentId`
    过滤其它 agent 的通知
  - 清单 `PluginMount::hooksJson()` (`points` 段进加载快照, 管理器入口在多挂载时给数组);
    派发记录 (`stat` 段: 次数 / 上次耗时) 只在开发者模式收集
  - 测试模块 `plugin_dispatch`
- LLM 上下文归属 (2026-09): **会话是上下文唯一权威**, 图状态里没有 `messages` 通道
  (`state.serialize()` / checkpoint / 插件 stateJson 与上下文大小无关):
  - `Session` 存 typed 上下文 (`std::vector<neograph::ChatMessage>` + `messagesVersion`),
    Json 形态 (`Session::llmMessagesJson()`) 只在落库 / `WireGetContext` / 插件查询时惰性生成;
    写入口只有 `appendMessages`/`replaceMessages`/`replaceMessagesFromJson`/`truncateMessages`
    (插件经 `agentxx.agent.session` 的 `*_llm_messages` 成员走同一批入口, 消息 id 由会话维护)
  - 节点/中间件经 `agent/lib/include/agentxx/nodes/session_context.h` 读写
    (`sessionMessages` 只读借用不得跨 co_await; `appendSessionMessages` 追加 + 发同名通道写事件;
    `updateMessagesMeta` 刷新图状态里的只读影子通道 `xx_messagesMeta`)
  - 事件: 消息写入方先写会话再发 `{"channel":"messages","value":[...]}` CHANNEL_WRITE,
    EventBridge 只做 UI 展开 + 请求节流落盘 (不再追加消息); 图定义默认不再声明 `messages` 通道,
    **插件写该通道的 writes 没有兼容路径**: 按“写入未知通道”失败, 要改会话内容用会话运行时的
    `send_input` 或会话表的 `append_llm_messages`/`update_llm_messages` (曾经由 `PluginGraphNode`
    改写为会话写入, 2026-11 删掉)
  - 路由: `llm` 节点按本轮是否有 tool_calls 返回 `Command.goto_node` (tools/agent_end),
    默认图只用静态边; 节点级 `xx_autoRoute=false` (图定义里该节点的额外键会合并进
    `NodeContext.extra_config`) 可交回图定义路由
  - 图条件 `xx_has_tool_calls` (agentxx 注册, 见 `agentxx/nodes/graph_conditions.h`):
    自定义图/插件重写图时用它替代内置 `has_tool_calls` (后者读图状态的 `messages`
    通道, 新架构下恒为 false); 语义 = 最后一条 assistant 是否带 tool_calls,
    读 `xx_messagesMeta.last_assistant_tool_calls`, 无该通道时回退扫描 `messages` 通道;
    `BaseAgent::initRegisterNodes` 同时注册到 per-agent 与进程级全局条件表
    (自建 GraphRegistry 的主程序需自行调用 `registerAgentGraphConditions`)
  - 中断/异常不再需要"整份上下文快照 + 回灌": 会话不随图状态回滚, 节点抛出前已写入的消息保留
- 展示历史归属 (2026-11, 协议 v4, 详见 [index.md](docs/zh-cn/design/index.md) 的
  "Delta" 与 "展示历史 (viewMessages) 与客户端副本"): **agent 是展示历史的唯一写者**, 客户端只维护副本
  - 消息边界/正文归组/耗时/默认折叠/id 全在 `EventBridge` 决定; 客户端 `ViewReplica`
    (`agent/lib/include/agentxx/agent/io/view_replica.h`) 只做三种动作: 按 id 追加文本、整条 upsert、
    丢弃流式项 —— **不得**再写归组/合并/回填启发式
  - 一段一行 (思考 → 正文 → 思考 = 3 行), 因此未定稿的段永远在列表末尾;
    正在输出的那一段在会话的直播槽 `Session::streamingView` (不进 viewMessages / 不落盘 / 不参与分页),
    定稿时用预留 id 走 `appendViewMessage`, 中途接入的客户端从 `WireSyncPayload.streaming` 拿到它
  - 协议只有 6 个消息级 op (`stream_begin`/`text_token`/`thinking_token`/`insert_message`/
    `update_message`/`stream_end`) + 6 个界面状态 op; **工具行就是普通历史行**
    (插入=调用开始, 更新=结果到达, 成败与耗时都在行上), 没有 tool_start/tool_end
  - **工具行的参数文本按工具 schema 自愈**: 建行 (`EventBridge::handleChannelWrite`)、
    历史尾窗加载、分页读取三处都经 `agentxx::util::autoFixedToolArgsJson`
    (schema 来自 `ToolRegistry::parametersOf`: 静态登记表 + 插件工具定义), 与执行前的
    `util::autoFixToolArgsTypes` 是同一份实现 —— 特化渲染器 / 工具装饰 / 展开体看到的
    参数类型就是工具实际收到的, **渲染器里不要再写 string↔数组、单对象↔对象数组一类的兼容**;
    未登记 schema 的工具 (或插件已卸载后的历史) 保留模型原文即为正确行为
  - **工具行的内容形状**: `agentxx.client.tool` 上的**声明项 + 内容**(没有回调注册接口)
    声明项 `data` = `{"tool":…,"displayName":…}`, 生成函数拿 `agentxx.client.tool.*` 变量。
    显示名在声明项注册时确定、UI 线程同步可读 (第一帧就见名字, 按调用改名走
    `update_tool_decor`); 折叠头只取内容纯文本首行的**不含 `" · "`** 文本 (` · ` 由 TUI 统一加),
    展开体只取 `blocks` 且**只在展开时生成**; 两部分各有缓存键 (`#c`/`#e`)、输入特征与版本号。
    C++ 插件用 kit 的 `clientRegisterToolRowAsync` (`ToolRowSpec{summary, body}`), JS 插件用
    `registerUiItem` + `registerUiContent`。已删除: 回调式注册 (`register_tool_renderer` /
    `registerToolRenderer`, 不保留别名)、声明式模版 (`template_json`/`summaryKey`)、
    “名称结果” (`#工具名` 键) 机制、运行中参数预览。布局变过, **旧插件 DLL 必须重建**
    (见 [plugins.md](docs/zh-cn/design/plugins.md) 的“工具特化渲染架构”)
  - **状态栏项 / 侧边栏面板 / Info 段落也是"声明项 + 内容"**: kit 用
    `co_await clientRegisterContentAsync(ctx, ContentSpec{.slot, .id, .title, .data, .deps, .generate})`
    注册 (`status` / `panel` / `info` 槽位, 面板与 Info 的文档也是 `{"blocks":[…]}`、状态栏是一行 `{"blocks":[…]}`)。
    `generate` 留空就是"只推不算": 数据由频道回调更新时算好文档就 `Content::publish(doc)`,
    它记住这一份并推给主程序, 生成函数 (插件执行线程) 之后回的是那份拷贝 —— **不要**在生成函数里
    直接读别的线程写的状态。九个子能力成员 (`register_status_item` / `update_status_item` /
    `unregister_status_item` / `register_panel` / `update_panel` / `unregister_panel` /
    `register_info_section` / `update_info_section` / `unregister_info_section`) 与三个句柄类型
    **已删除** (`agentxx.client.ui` v5), 三处只有"声明项 + 内容"这一条路径;
    JS 桥对应的 `registerStatusItem` 一类全局同时删除
  - **参数自愈的适用范围**: 凡是把参数交给工具的地方都用这一份实现 —— 前台工具调用
    (`ToolcallWrapNode`, 内置工具与插件工具不区分) 与后台工具任务 (`AsyncWorkManager` 的
    `kind=tool`, 提交后执行前); 数值取整与布尔认词规则见
    [index.md](docs/zh-cn/design/index.md) 的“参数自愈”条目
  - 客户端自造行 (中断表单/瞬态提示) 一律用 `local_` 前缀 id, agent 的 op 永不命中它们;
    整份同步会重建副本, 本地行随界面态丢弃 (新中断请求到达时重新建行)
  - 取消/出错时已产出的半截内容定稿成行并落盘: 展示历史会比 LLM 上下文多一条未说完的 assistant 消息
  - 定稿对账**只增不减**: `messages` 通道写入时只有"定稿文本完整包含行文本"才整条替换,
    其它不一致保留行文本 —— 流式中断后重试时定稿文本只含最后一次尝试的内容, 覆盖等于
    把用户已看到的内容抹掉 (LLM 上下文丢掉还是保留那次半截输出, 展示都是追加)
  - 不做旧版本兼容: wire `kVersion`/`kMinVersion` 同抬到 4, FFI API 抬到 4
    (v4 = 提交 + 回执); 改协议时同时改 `agent/schema/wire-schema.json`
    与 `docs/zh-cn/design/wire-protocol-fields.md` (`AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成)
- FFI C API (v4, 2026-11): 对外导出面收敛为 **15 个符号**, 业务能力全部进
  `agentxx_ffi_call({op,args,timeoutMs})` 的 op (27 个) —— 提交返回 `reqId`, 结果经
  `EVT_RESULT` 送达 (每个受理的 reqId **恰好一条**回执), `agentxx_ffi_call_cancel` 只停
  等待; 事件 payload 改为**归回调所有** (结构体与正文同一块堆内存, 回调
  `agentxx_ffi_free(payload)` 释放整块 —— 因此 `NativeCallable.listener` 这类异步投递可用);
  `stop` 异步
  (`EVT_STOPPED` 是最后一件事), `destroy` 只在 Created/Stopped 成功。对应关系:
  旧同步查询 → `model.list` / `context.get` / `session.list`; 旧 `send_wire` →
  `permission.*` / `input.queue.*` / `session.rename` / `fs.list_dir` / `plugin.data_up`;
  旧 `tool_*` → `hosttool.*`; 旧 `set_delta_batch` → `delta.set_batch` (默认关闭)。
  改 FFI 接口时同步改 `docs/zh-cn/design/ffi.md` (中/英)、`agent/ffi/dart/ffigen.yaml`
  与示例 `agent/example/ffi/dart/`; 导出白名单只有 `agent/lib/ffi_symbols.map` 一份
  (MSVC 也从它生成导出列表)
- 测试模块: client 侧 19 个 (含 `banner_art` `update_check` `tui_form` `tui_surface` `tui_theme` `tui_ui_items` `tui_widget`),
  同步组另有 `view_replica`(副本语义) `json` `json_view` `json_reflection` `interrupt_ui` `ui_items` `plugin_runtime` `plugin_sdk` `plugin_bridge`
  `chatbot_task`,
  插件挂载组另有 `plugin_host_mount` (一管理器 + 多 agent) `plugin_multi_mount` (示例插件全流程);
  插件执行线程组 `plugin_executor` (派发/FIFO/租约/预算/OpCore/生命周期/驱动票/广播处理器 +
  真实 `AgentHost` 加载 `agentxx_javascript_engine`)
- 命令执行环境与输出编码 (2026-10-18, 插件 `agentxx_execute_command`): 子进程固定下发
  `PYTHONIOENCODING=utf-8` / `PYTHONUTF8=1` / `JAVA_TOOL_OPTIONS` (stdout/stderr 编码 +
  `-Dfile.encoding=UTF-8`, JDK 17 及以前默认字符集也是 GBK) / `NO_COLOR` / `TERM=dumb` /
  `PAGER=cat` / `GIT_PAGER=cat` / `PWD`, Windows 另有系统代码页变量
  `AGENTXX_EXEC_OEM_CODEPAGE` / `AGENTXX_EXEC_ANSI_CODEPAGE`;
  **原生工具的混合编码输出工具侧不改写** (整段本地编码仍由 `autoConvertToUtf8` 统一处理;
  按行/按段猜测样本太短、uchardet 易认错, 会把正常 UTF-8 文本弄坏), 由提示词引导模型自行处理:
  ① 命令开头切控制台解码
  `[Console]::OutputEncoding=[Text.Encoding]::GetEncoding([int]$env:AGENTXX_EXEC_OEM_CODEPAGE); <命令>`
  (字符串重载在 PowerShell 7 上不接受代码页数字, 必须 `[int]` 转换);
  ② 原生工具写文件 (cmd 层重定向, 字节直通) 后用显式编码读回, 如
  `cmd /c "net share > %TEMP%\ns.txt 2>&1"; [IO.File]::ReadAllText("$env:TEMP\ns.txt",[Text.Encoding]::GetEncoding([int]$env:AGENTXX_EXEC_OEM_CODEPAGE))`
  —— 两个提示词写法都已实测可用; 把原生输出接进 PowerShell 管道/变量会在 PowerShell 侧先解码
  (留下 U+FFFD, 无法还原)
- 命令工具的 `cwd` 参数 (2026-11, 插件 `agentxx_execute_command`): 两条命令工具
  (`agentxx_execute_bash_command` / `agentxx_execute_windows_command`) 都接受可选 `cwd`
  —— 相对路径按会话工作目录展开, 目录必须已存在 (否则按参数错误失败, 不会带着错目录启子进程);
  boost.process 路径用它作 `process_start_dir` + `PWD` 预设, popen 回退路径用 `cd` 命令前缀
  (未给 `cwd` 时仍是原来的会话工作目录/进程 cwd)。提示词里另写了多行文本的写法:
  PowerShell 用 Here-String (`@'` ... `'@`, 结尾标记必须顶格), cmd.exe 没有 heredoc 也
  没有 Here-String (多行内容先落文件再执行)

- offload 工作线程池 (2026-10-25): `PluginManager::setWorkerThreadPool()` 由创建方注入
  (`AgentHost` 注入进程共享池 / `BaseAgent` 自建管理器注入 `agentContext->threadPool`);
  `postToWorkerThread` 取值顺序 = 注入池 → 主 agent 上下文的池 → 管理器自建私有池 (只建一次),
  因此 agent 上下文未挂载 / 已释放 / 池不可用时 `onWorkerAsync` / `offloadAsync` 仍可执行, 不再统一报
  `plugin offload: no thread pool`。同时: `~AgentContext` 只对**自建**管理器
  (`AgentContext::pluginManagerOwned`) 调 `shutdownAll()` (共享管理器不随单个 agent 卸载);
  `PluginMount::unmountAllAsync` 改取实例快照后逆序卸载 —— 原先在 `entries_` 上逆序迭代而
  `unmountOneAsync` 会 erase 该项, 是失效迭代器 UB (Debug/ASan 下断言
  `can't decrement invalidated vector iterator`)
- 用途模型来源可见 (2026-10-25): 分层加载后逐个打印
  `[Config] model.use.<键>: '<值>' (overlay|base[ overrides base '<旧值>'])`;
  `AgentContext::getSessionCurrentModelName` 判断 registry 是否就绪看的是**表里有没有模型**
  (`size() > 0`), 不是指针非空 —— 进程共享的注册表在 `AgentHost::create` 就挂到上下文上了
  (插件 `start` 里挂的根要能查模型), 模型却要到 `init()` 才注册; 只看指针会把 init 前的查询
  解析成空串 (TUI 状态栏显示"未选择", 必须手动选一次)。未就绪时优先返回会话已选模型,
  否则返回 `AgentConfig::defaultModelName()` (规则与 init 建表同一份: `model.use.*` 的条目名 →
  上游名恰好是条目名 → 字典序第一条; 没有可用模型列表时用主模型上游名), 所以客户端启动早期
  (init 前, 握手即发 `WireGetModel`) 与 init 之后拿到的模型名一致

## 编译
- 平台/编译器/架构宏: **全项目只有一份判定**, 在
  `agent/third_party/cxx_utilxx_base/cmake/xx_platform_macros.cmake` —— 主工程、
  `agent/lib`、插件目录、`cxx_utilxx` / `cxx_pluginxx` 都 include 它 (按
  调用方传入的 `CXX_UTILXX_BASE_PLATFORM_MACROS` → 同仓并列源码目录 → 已安装到包目录
  的包变量 顺序查找); 取值经 `_AGENTXX_COMMON_CMAKE_ARGS` 传给嵌套构建, 脚本只补
  未定义的变量, 因此嵌套/独立构建的判定一致。变量打包在
  `XX_PLATFORM_COMPILE_DEFINITIONS` 里, 各工程直接引用, 不再手抄宏列表。
  代码中一律使用 `XX_IS_*_D` (勿使用编译器内置平台宏):
  - 平台: `XX_IS_LINUX_D` / `XX_IS_WIN_D` / `XX_IS_MACOS_D` / `XX_IS_ANDROID_D` / `XX_IS_IOS_D`
  - 工具链: `XX_IS_MSVC_D` / `XX_IS_GCC_D` / `XX_IS_CLANG_D` /
    `XX_IS_MINGW_D` (Windows 目标 + 非 MSVC, 取代 `__MINGW32__`)
  - 架构: `XX_IS_X86_64_D` / `XX_IS_X86_32_D` / `XX_IS_ARM64_D` / `XX_IS_ARM32_D` /
    `XX_IS_RISCV64_D` / `XX_IS_LOONGARCH64_D` (取代 `_M_X64` / `__x86_64__` 一类);
    `boundaries` 规则 17 ("平台宏") 扫 `#if` 指令里的内置宏, 回退会被拦
  - **例外: 导出的 C ABI 接口头** (`agentxx/ffi_api.h`、`agentxx/plugin/api/**`、
    `pluginxx/api/**` 及它们引用的头) 继续用编译器内置宏 —— 这些头要"只给头文件
    就能用" (第三方插件/外部语言不经过我们的 CMake), 不能依赖 `-DXX_IS_*`
- 工具库 (cxx_utilxx_base/cxx_utilxx/cxx_pluginxx) 的条件依赖 (io_uring/hyperscan)
  不在导出接口里写死路径, 只声明库名 (`PkgConfig::uring` /
  `PkgConfig::hyperscan` + 裸库名 `hs_runtime`); 各构建目录在自己的 CMakeLists
  依赖查找段直接 `pkg_check_modules` (顺序: 先查依赖库的依赖, 再 find_package
  工具库本体 / agentxx_static): lib/client/test/benchmark/plugins 按顶层
  `AGENTXX_LINUX_IO_URING_SUPPORTED` / `AGENTXX_ENABLE_HYPERSCAN` 开关判断,
  cxx_utilxx/cxx_pluginxx 自身构建按中性 `XX_LINUX_IO_URING_SUPPORTED` 判断
  (superbuild 由顶层 AGENTXX_LINUX_IO_URING_SUPPORTED 下发; cxx_utilxx_base 的
  构建开关 CXX_UTILXX_BASE_LINUX_IO_URING_SUPPORTED 与之同源, 一并下发)
- 三个自研工具库 (cxx_utilxx_base/cxx_utilxx/cxx_pluginxx) 按独立发布维护:
  库内不使用主程序专名 (代码/注释/示例都不出现本项目名与仓库路径; 项目专用标识
  一律留在主程序), 构建变量统一 `XX_*` 前缀 (`XX_INSTALL_DIR` /
  `XX_EXEC_INSTALL_PREFIX` / `XX_LINUX_IO_URING_SUPPORTED` + `XX_IS_*_D` 平台宏),
  未传入时各自回退默认值; superbuild 在公共参数里下发 XX_* 取值
  (见 agent/CMakeLists.txt 的 _AGENTXX_COMMON_CMAKE_ARGS)。
  **平台/编译器/架构判定不在各库里各留一份**: 只有
  `cxx_utilxx_base/cmake/xx_platform_macros.cmake` 一份, 各库与主程序按
  "`CXX_UTILXX_BASE_PLATFORM_MACROS` (调用方传入或 find_package 给) → 同仓并列的
  `../cxx_utilxx_base/cmake/...`" 查找后 include; 安装时该脚本随包存放,
  `cxx_utilxx_baseConfig.cmake` 会把它导出给使用方
- 对外标识 (HTTP `Server` 头 / `User-Agent`) 的 `产品名/版本号`: **编译期常量**,
  不再有运行期 setter。构建 `cxx_utilxx_base` 时必须声明 `-DXX_PRODUCT_NAME=<名字>`
  与 `-DXX_VERSION_STRING=<版本号>` (顶层取 `AGENTXX_PRODUCT_NAME` 默认 `Agentxx` /
  `AGENTXX_VERSION`, 经两个自研库嵌套构建的 `CMAKE_ARGS` 传入; 名字只允许
  RFC 9110 token 字符, 版本号只允许字母数字与 `. + -`, 空值与非法值在配置期直接失败,
  头文件里另有 `#error` 与 `static_assert` 兜底)。两者以 **PUBLIC** 编译定义随
  `cxx_utilxx_base` 的导出目标传播, 所以 cxx_utilxx / libagentxx / 客户端 / 插件
  天然一致 (`cxx_utilxx` 的 CMakeLists 也声明同名变量并与它核对, 不一致直接失败),
  不需要在 `BaseAgent` / `client/main.cpp` 里各设一次
- Linux:
    - 使用 shell 脚本编译: [linux_debug_build.sh](agent/script/linux_debug_build.sh) 或 [linux_release_build.sh](agent/script/linux_release_build.sh)
- Windows:
    - 使用 bat 脚本编译: [windows_debug_build.bat](agent/script/windows_debug_build.bat) 或 [windows_release_build.bat](agent/script/windows_release_build.bat)
- macOS:
    - 使用 shell 脚本编译: [macos_debug_build.sh](agent/script/macos_debug_build.sh) 或 [macos_release_build.sh](agent/script/macos_release_build.sh)
      (依赖自构建 Boost/OpenSSL; arm64 默认关闭 hyperscan; release strip 后自动
      ad-hoc 重签名; mimalloc 在 macOS 自动关闭, 见上)
- Android:
    - 在 Linux 上使用 shell 脚本交叉编译: [cross_android_release_build.sh](agent/script/cross_android_release_build.sh)
- 编译脚本创建的 build 目录一般为:
    - debug_build: `agent/build/linux-debug/` 或 `agent/build/windows-debug/` 或 `agent/build/macos-debug/`
    - release_build: `agent/build/linux-release/` 或 `agent/build/windows-release/` 或 `agent/build/macos-release/`
    - cross_android_release_build: `agent/build/android-release/`
    - 注意，修改文件时不建议修改 build 目录内的文件，编译时可能被覆盖
- **插件动态库不随顶层 ALL 构建产出**: `plugins/` 是 lib 的子工程 (`add_subdirectory`),
  顶层 `cmake --build agent/build/windows-debug` 只编译插件目标的 .obj, 不生成
  `exec/plugins/<插件名>/*.dll`。改了插件源码 / 抬了插件 API 代次后必须对**内层 lib
  构建目录**点名插件目标, 否则 `exec/plugins` 里还是上一代库 (运行时报
  "插件 API 版本过低" 或加载被拒):
```bash
# Windows (pwsh): 全部插件 / 只编指定插件 / 只看可编目标
# - 自动化/无人值守请带 -NoProfile: 用户 profile 里的东西会拖慢启动 (不影响脚本本身)
# - 全部插件从零编译约 4~8 分钟, 单个通常 10~90 秒; 自动化调用的超时给到 15 分钟以上
pwsh -NoProfile -File agent/script/build_plugins.ps1
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_filesystem agentxx_math
pwsh -NoProfile -File agent/script/build_plugins.ps1 -List
pwsh -NoProfile -File agent/script/build_plugins.ps1 -KeepGoing   # 某个失败也继续编剩下的

# Linux / macOS
agent/script/build_plugins.sh
agent/script/build_plugins.sh agentxx_filesystem agentxx_math
agent/script/build_plugins.sh --config Release --jobs 8 --list
```
    - 两种模式: 指定了插件名 (或 `-PerTarget`) 时**逐个目标**调 `cmake --build
      <build>/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build --config <CFG> --target
      <插件名>` (内层目录才有 CMakeCache.txt 与插件目标), 每个目标一行 `(i/n) <名字> ok
      (12.5s)` 进度、失败点名、`-KeepGoing` 时继续编剩下的; 不指定目标时一次把全部目标
      交给 cmake (由构建系统并行, 总耗时最短), 失败时用 outputs 里的 `(未重新链接)` 定位
      未编成的插件
    - 结束时打印 `exec/plugins/<插件名>` 下最新的库文件时间戳; 时间戳早于本次开始的目标标
      `(未重新链接)` (增量构建没有重新链接它, 不是错误)
    - **同一构建目录只允许一个构建在跑**: 脚本用 `<lib-build>/.build_plugins.lock`
      (Windows 是文件、Linux/macOS 是 `.build_plugins.lock.d/` 目录) 记录 pid;
      检测到别的构建在跑直接退出码 `3` 并提示等它结束, 不再两个 MSBuild 在同一个
      工程文件上互等 (那看起来就是"卡住")
    - 只按插件名选目标时目标名 = `agent/plugins/` 下的目录名; 当前平台不支持的插件
      (见 plugins.md 平台支持矩阵) 不会出现在列表里
- LTO (Release 默认开启, 开关 `AGENTXX_ENABLE_LTO`): MSVC 用 `/GL`(编译)+`/LTCG`(链接),
  GCC/Clang 用 `-flto=auto`/`-flto=thin`; **全部产物都参与 LTO** (无例外项):
  - 三库 (`cxx_utilxx_base`/`cxx_utilxx`/`cxx_pluginxx`) 动态库改为**显式导出**:
    头文件用 `UTILXX_BASE_API`/`UTILXX_API`/`PLUGINXX_API` 标注 (dllexport /
    visibility default), 默认不导出任何符号 —— 因为 `WINDOWS_EXPORT_ALL_SYMBOLS`
    要解析 `.obj` 符号表生成 `.def`, 而 `/GL` 产物无符号表 (dumpbin:
    `File Type: ANONYMOUS OBJECT`), 二者互斥。
    实测导出数: base 3144→208, utilxx 46163→119, pluginxx 1273→27 (无公开 API 缺失);
    静态使用方由目标接口定义 `CXX_*_STATIC` → 宏为空 (非 dllimport)
  - **导出类带标准库成员的声明要包一层警告开关**: MSVC `/W4` 会对导出类里的
    `std::string`/`std::mutex` 一类成员报 C4251/C4275 (使用方编译该头时也报)。
    这类头文件在声明前后成对写 `UTILXX_BASE_DLL_IFACE_WARN_PUSH` / `..._POP`
    (utilxx / pluginxx 同名宏前缀不同, 定义在各库 `export.h`, 非 MSVC 为空),
    并注明理由 (库与使用方始终同一编译器 + 同一 CRT, 成员布局一致)。
    新增这类导出类时照此办理, 不要用全局 `/wd4251` 关掉整份警告
  - hyperscan: fat runtime (运行期多微架构分发, 仅 Linux) **固定禁用** (与 LTO 互斥),
    改用编译期基线 ISA (按目标架构自动选择: x86_64 → `x86-64-v2`, x86 → `core2`),
    从而 hyperscan 也参与 LTO
- 链接期体积优化 (Release, GCC/Clang, 非交叉, 仅 Linux/Android):
  - ICF 相同代码合并 `-Wl,--icf=all` (开关 `AGENTXX_ENABLE_ICF`, 默认 ON):
    仅 mold/gold/lld 支持, 用默认 bfd 时自动跳过。实测体积收益 (已 strip 产物):
    `agentxx` -3.2%, `libagentxx.so` -2.7% (未 strip 产物因符号表合并看起来更多)
  - 符号表裁剪仍由发布脚本完成 (`script/*_build.sh` 的 `strip`), 不在链接期做
    (直接 `cmake --build` 的产物会保留符号表, 属预期)
- 内存分配器 (mimalloc, **默认关闭**, 见 docs/zh-cn/design/index.md "内存占用与分配器调整"):
  - 开关在顶层 `agent/CMakeLists.txt`: `AGENTXX_ENABLE_MIMALLOC` (默认 OFF) 与
    `AGENTXX_MIMALLOC_LINK=STATIC|SHARED` (默认 STATIC, 静态并入产物);
    各构建脚本默认也不打开 (需要时设 `AGENTXX_ENABLE_MIMALLOC=ON`);
    默认关闭的原因: 长上下文运行 (每轮都把整段上下文序列化/渲染) 下它保留已释放的
    大块内存、常驻是系统分配器的 2~4 倍 (提交量 5~6 倍), 而 CPU 收益有限
    (2026-09-28 重测: 200K 组总 CPU −18%, 100K 组与系统分配器接近;
    Windows release 实测见 docs/zh-cn/design/benchmark.md 第 10、12 节);
    TUI 5 档长会话复测 (2026-11-30, 同文件 §20.9): 默认参数 RSS +22~31 MB、提交
    ×4.4~6.2、峰值 +31~33 MB; 调参 (`MIMALLOC_PURGE_DELAY=0` +
    `MIMALLOC_PAGE_COMMIT_ON_DEMAND=1`) 后 2 GB 档只高 1.5 MB, 但峰值仍高 11~13 MB
    源码是 `agent/third_party/mimalloc` 子模块, 经 ExternalProject 构建安装
    (`MI_INSTALL_TOPLEVEL` / `MI_OPT_ARCH=OFF` 通用 CPU 基线 / `MI_ALLOW_THP=OFF`)
  - 只作用于**最终程序** (`agentxx`/`agentxx_test`/`agentxx_benchmark`), 接入逻辑
    在 `agent/cmake/agentxx_mimalloc.cmake`: STATIC 用 `-Wl,-u,malloc` 保证从静态库
    取出定义 malloc/free 的目标文件 (程序自身定义进入动态符号表 → 同进程的
    libstdc++/dlopen 插件也走 mimalloc, 不会跨模块 free 不匹配); SHARED 用
    `-u mi_version` 保留 `libmimalloc.so` 依赖, 并把 SONAME 文件装到 exec
  - 插件 (agent/plugins) 不接入 (内置合并进 libagentxx 的随最终程序用 mimalloc,
    独立编译的插件动态库跟随主程序进程); `libagentxx.so` 自身也不链接分配器
  - THP 必须关: 上游 Linux 默认 `MI_ALLOW_THP=FULL` 时按 2 MB 大页保留内存,
    实测 RSS 翻倍 (19.6 → 37.4 MB); 需要 THP 时运行时用 `MIMALLOC_ALLOW_THP=1`
  - sanitizer 与 mimalloc 互斥 (ASan 需独占 malloc, 同开会启动崩溃): 非 Release 且
    `AGENTXX_ENABLE_SANITIZER=ON` 时顶层自动关闭 mimalloc
  - Windows/MSVC + 动态 CRT (`/MD`) 下静态覆盖不生效 (上游以 `_DLL` 判定), 需真正
    接管分配器要用 `-DAGENTXX_MIMALLOC_LINK=SHARED`
  - macOS/iOS 无可用覆盖机制, 顶层**自动关闭** (`XX_IS_MACOS_D`/`XX_IS_IOS_D`
    时强制 `AGENTXX_ENABLE_MIMALLOC=OFF`): Mach-O 采用两层次命名空间, libc++/
    系统框架对 `malloc/free` 的引用在链接期已绑定 libSystem, 主可执行文件的静态
    覆盖只作用于自身 (且 `_malloc` 不在导出符号表中), 跨模块释放会在 `mi_free`
    崩溃 (实测 Release `agentxx` 启动即崩); 这与 ELF 不同 (GNU ld 把被共享库
    引用的 `malloc` 放入 `.dynsym` 从而全进程插入)。强制接管只能用
    `DYLD_INSERT_LIBRARIES` 预加载 mimalloc 动态库 (非自包含分发)
  - 实测 (Release, 对比调优后的 glibc): 200K 上下文服务端 RSS +5.5~6.6 MB, 但 user
    -27% / sys -67% / wall -25%; 数据见 docs/zh-cn/design/benchmark.md 第 9 节;
    更贴近日常的"长上下文 + 每轮大缓冲"负载在 Windows 上实测 (第 10 节): 专用工作集
    2~3.7 倍, 总 CPU 只省 ~10% —— 这是默认改为关闭的依据
- 内存占用优化 (与体积无关, 见 docs/zh-cn/design/index.md "内存占用与分配器调整"):
  - `agentxx::util::tuneProcessAllocator()` (BaseAgent 构造时调用; 客户端 main 也调用):
    glibc 下 `mallopt(M_ARENA_MAX, 1)` —— 线程多时 glibc 默认每个线程建一个 arena
    (每个预留 64 MB 地址空间), 实测 VmSize 610 MB → 290 MB / 1285 MB → 387 MB;
    Windows 无对应参数 (空实现)
  - `releaseFreeHeapPages()` (轮末调用): glibc `malloc_trim(0)` / Windows `_heapmin`,
    归还堆内空闲页 (实测服务端 RSS -1.7 ~ -2.8 MB)
  - 未固定 `M_MMAP_THRESHOLD`/`M_TRIM_THRESHOLD`: 固定后 mmap/munmap 系统调用激增
    (服务端系统态时间 +60%, 场景耗时 +15%), 收益与轮末主动归还重合
- Debug 插桩: 单一开关 `AGENTXX_ENABLE_SANITIZER` (默认 ON) 同时启用 ASan + UBSan
  (GCC/Clang: `-fsanitize=address` + `-fsanitize=undefined -fno-sanitize-recover=undefined`)
  与插件框架定向探针 (`lib/src/plugin/*.cpp`、`test/plugin/*.cpp`); MSVC 只有 ASan
  (`/fsanitize=address`), UBSan/探针自动忽略; 已移除 TSAN 支持。
  插桩与探针**都只在非 Release 配置生效** (`XX_IS_RELEASE_D=0`): Release 无 sanitizer
  编译/链接参数, 探针若仍插桩会因缺少 `__ubsan_handle_*` 运行库符号而链接失败
- 为了减少编译输出内容展示，只捕捉关键词，可以参考: `./path/to/linux_debug_build.sh 2>&1 | grep -E -i "Built target|error|warn" | tail -10`

## 常见问题
- LLM 请求失败**一律重试**，一轮请求的停止条件只有两个：取消、达到 `llm.max_retry`
  (2026-11 策略调整)：错误分类 (`agentxx/nodes/llm_error.h`) 只决定退避等多久，不参与
  "值不值得重试"。不要在错误文本/状态码上加"这类不重试"的判断，也不要按 400/413 与
  `context length` 一类字样推断"上下文超限 → 先压缩再重试"（误判代价是白压一次历史，
  而上下文长度只由默认超过上限 75% 触发的自动压缩处理）。两条警告原文在该文件头部
- LLM 建连与 SSE 保活的既有约束（2026-11）: `connect_timeout` 是 **DNS+TCP+TLS 的总预算**,
  默认 30 秒, 必须大于系统自己的 SYN 超时（Windows 21 秒）—— 设得更短时, 丢一个 SYN 就会被
  `cancel_after` 提前取消, `asio::async_connect` 连解析出的第二个地址都试不到（曾默认 16 秒,
  弱网下表现为每次尝试固定死在 16.0 秒、报 `timeout: …已中止 I/O 操作 [system:995]`）;
  SSE 在应用层结束（`[DONE]`/`message_stop`/`response.completed`）后, HTTP 层用后台协程读到
  chunked 终止块再把连接还回池（`RequestConfig::sseFinishGrace`, 默认 1 秒）, provider 不需要
  也不应该再调任何"延迟关闭"接口。诊断包 `## http pool` 可看 `reused` 与 DNS 缓存命中。
  **收尾的两个硬约束**（否则会互相踩踏）: ① 那段读的计时器回调在操作结束后**不得再关连接** ——
  收尾一结束连接就可能已回池并被下一条请求借走, 晚到的 `close` 让别人拿到本地已关闭的 socket,
  下一条请求立刻报 `bad_descriptor`（Windows 文本 `提供的文件句柄无效` / `[system:10009]`, 8~50 ms
  就失败、0 字节）; ② 收尾没干净读完（超时/读错）的连接一律不还池。这两条由
  `resource/history/llm-sse-pool-race/` 的用例守着（`http` 模块的
  `test_http_client_sse_tail_timer_after_release`）。
  详见 `resource/history/llm-network-stability/`
- **重试会重新跑一遍压缩判定**: `modelcall` 的重试循环每次都调
  `handle->onModelcallRunFunc` (中断恢复后也从头重新执行), 所以"改写上下文"的代码必须让
  触发依据跟着失效 —— 自动/手动压缩写完会话后要把 `graphDataKey_LLMTokenUsage` 改写成压缩
  后的 token 数 (它只由**成功**调用写入, 失败重试不刷新): 不改写就会按压缩前的旧值判定
  "仍超 75%", 同一轮内反复压缩 (现场一次调用连出三条 `Summarized LLM Context` 提示, 还多
  派生了两次压缩子代理)。冷却分支命中时只跳过, 不要复位 `summarizationLastMsgCount`
- **"卡在 llm 节点很久、既不超时也不重试、日志什么都没有"** 先看块间超时为什么没触发:
  `read_chunk_timeout` 按"这次读有没有收到字节"重置, 上游/网关的保活心跳 (SSE 注释
  `: ping`、Anthropic 的 `{"type":"ping"}`、空 delta 事件) 就能让它永不到期。补的判据是
  **语义空闲**: `provider_common.h` 的 `StreamOutputWatchdog` 只把解析出的正文/思考/工具参数
  分片算进展, 上限取 `model.list[].output_idle_timeout` (秒, 默认 600, 0=关闭), 到点由既有的
  读超时机制关连接 → modelcall 按传输失败重试 (错误文本 `LLM stream idle timeout: ...`);
  等待期间每 60 s 一条 WARN (单请求最多 8 条)。新增 provider 流式解析时必须在
  正文/思考/工具参数分片处调 `StreamProgress::noteOutput()`, 否则该 provider 只剩心跳时
  又会被判成"一直在等"
- Windows/MSVC 禁止添加 `/FS` `/MP` 编译选项: 命令行出现重复 `/FS` 时
  VS18/MSVC 14.51 的 FileTracker 会失效 (子编译进程不写 per-file 跟踪记录),
  导致每次构建都全部重编 (增量编译完全失效)。参数经 superbuild 多层 CMake
  传递极易重复叠加, 故项目统一不使用这两个选项, 各 CMakeLists 中已有注释标记
- **VS 生成器不会在同一个工程内并行编译** (2026-11-13): 单个 `.vcxproj` 里的
  ClCompile 是一个接一个跑的, `cmake --build --parallel N` 只在工程之间并行。
  所以 lib/test/client 的源文件都经 `agent/cmake/agentxx_split_sources.cmake`
  拆成"每块 ≤ 8 个源文件"的多个 OBJECT 工程 (开关 `AGENTXX_MSVC_SPLIT_OBJECTS`,
  默认 ON, 只对 MSVC 生效) —— 实测 lib 全量重建 861 s → 194 s, test 1510 s → 317 s。
  **不要用 `/p:UseMultiToolTask=true` 代替**: 它会隐式带上 `/FS`, 实测改 6 个文件
  重编 56 个 (见上一条), 增量编译直接失效
- 编译速度相关的其他固定配置 (2026-11-13): `CMAKE_CXX_SCAN_FOR_MODULES=OFF`
  (本项目不用 C++20 模块, 但 VS 生成器每个工程都会跑 `ComputeStdModulesCompileInputs`
  / `GetLibraryModuleSources`, 实测每次构建白花 ~10 s)、MSVC 也启用 PCH
  (`AGENTXX_ENABLE_PCH`, 只预编译 std/fmt/asio/boost.exception)、MSVC 的
  静态库与动态库共用同一批 .obj (导出标记是 `ffi_api.h` 里无条件的
  `__declspec(dllexport)`, 与目标无关, 不必各编一遍)。数据见
  [resource/history/build-speed/work.md](resource/history/build-speed/work.md)
- Windows/MSVC 编译并行度: `windows_debug_build.bat` / `windows_release_build.bat`
  默认 `--parallel %NUMBER_OF_PROCESSORS%` (可用 `AGENTXX_BUILD_PARALLEL` 覆盖)
- Windows 增量编译还会被 **vcpkg 用户级集成**的开关切换破坏 (2026-10-10): 由
  `vcpkg integrate install` 装在 `%LOCALAPPDATA%\vcpkg\vcpkg.user.props` / `.targets`,
  集成是否生效只看环境变量 `VCPkgLocalAppDataDisabled` / `VcpkgEnabled` —— 生效时
  `vcpkg.targets` 会给每个工程补 `...\vcpkg\installed\<triplet>\include` 等编译/链接参数,
  于是"构建脚本 (script/windows_*_build.bat 里清了这两个变量) 编译的产物"与
  "终端/IDE 直接 `cmake --build` (未清) 编译的产物"命令行不同, MSVC FileTracker
  判源文件过期 → 每次都从依赖库开始全部重编 (实测单个依赖库 12/14 个源文件重编,
  全树小时级)。顶层 `agent/CMakeLists.txt` 现在会在 `{build}/Directory.Build.props`
  固定关闭 vcpkg (`VCPkgLocalAppDataDisabled=1` / `VcpkgEnabled=false`),
  脚本/终端/IDE 各入口命令行一致, 无需再手工切换环境变量
- 如果遇到编译器崩溃 (ICE)，直接重新运行编译尝试即可; 也可能是内存不足或内存中的缓存占用太多了，可以清理一下再编译试试; 如果多次运行都崩溃，则可能确实代码有问题，需要重新检查一下。
```sh
# 清理内存缓存
sudo echo 1 > /proc/sys/vm/drop_caches
sudo echo 2 > /proc/sys/vm/drop_caches
sudo echo 3 > /proc/sys/vm/drop_caches
```
- 编译如果警告`不应忽略函数返回值`时，如果函数返回值是协程值(比如asio::awaitable<>)则必须处理，需要 co_await，否则该协程函数没有启动执行，相当于没调用
- Windows 控制台状态是**共享的**, 不是进程私有的 (TUI 乱码/画面漂移的已知来源):
  子进程默认继承 agent 进程的控制台, 其中任何调用 `SetConsoleOutputCP` 的程序
  (`chcp`、批处理脚本、部分原生工具) 会改掉父进程所在控制台的代码页, 退出后不恢复。
  代码页一变, TUI 的 UTF-8 输出整屏乱码, 且列宽假设失效 (中文 3 字节按 936 解码约 3 列,
  而 FTXUI 按 2 列排版) -> 行宽溢出触发终端折行 -> FTXUI 每帧"光标上移 dimy-1 行"的
  **相对**帧首定位落错行, 画面逐帧下移并在底部累积空白 (看起来像最新消息边距异常),
  表现成"界面卡住", 重启即恢复。对策 (两层, 都要保留):
  ① 创建子进程时不让它共享控制台 —— `agentxx_execute_command` 与 MCP client 在 Windows
  用 `CREATE_NO_WINDOW` (`boost::process v2` 的 `process_creation_flags<CREATE_NO_WINDOW>`);
  ② 输出侧自检 `agentxx-client/util/console_state.h` 的 `ConsoleStateGuard::check()`
  (TUI 每帧开头 + CLI 每次输出前): 代码页与必需的模式位被改就改回来, TUI 还要写
  `consoleRealignSequence()` 清屏回原点重新对齐 (相对定位自己回不来)。
  **判据只取"缺了就一定坏"的位** (输出 VT 处理; 输入 VT 输入 + 窗口事件);
  不要管 `ENABLE_LINE_INPUT`/`ENABLE_ECHO_INPUT`/WRAP —— conhost 开 VT 输入后仍保持
  前两位为 1, 当判据会每帧误报 -> 每帧清屏 -> 启动动画持续闪烁 (已踩过);
  写回失败要停止重试。
  详见 `resource/history/fix-tui-console-codepage/index.md`
- 测试程序在 debug 下**断言不要弹框** (2026-11-12): 调试 CRT 的断言默认弹模态对话框
  (`ucrtbased!CrtDbgReport` → `MessageBoxW`), 无人值守跑测试时会卡住; 更麻烦的是
  MessageBox 会创建输入法窗口 (延迟加载 `MSCTF.dll` → `SogouTSF.ime`/`SogouPY.ime`),
  装了搜狗输入法的机器上它自己在窗口过程里有 heap-use-after-free, ASan 抓住直接 abort,
  真正的断言文本被盖掉 (现象是"某模块随机 abort, 栈里全是搜狗 DLL")。`agent/test/test.cpp`
  的 `main` 已把 `_CRT_WARN/_CRT_ERROR/_CRT_ASSERT` 的 report mode 改成
  `_CRTDBG_MODE_FILE` + `_CRTDBG_FILE_STDERR` (断言文本进日志, 终止语义不变)。
  同批排查还发现 `utilxx::HttpServer` 析构要先 `workers_.clear()` (`serveTcp` 协程帧里的
  `Untracker` 会回调已析构的 `connMutex_`/`trackedConns_`), 详见
  `resource/history/plugin-refactor-4/work.md` 的补充段
- TUI 消息列表出现"一整段空白/间距被撑大", 先查是不是**视觉为空的消息**
  (2026-10-25): 模型偶尔把 U+200B 之类的零宽占位符当正文输出, 独占一条 assistant
  消息 —— 每条消息自带一行尾部空行, 这种消息就渲染成 2 行纯空白, 相邻 tool 消息之间
  看起来像"边距非常大"; 拖选复制出来就是"只含一个零宽字符的行"。
  判据在 `agent/lib/include/agentxx/util/invisible_text.h` 的 `isVisuallyBlank`:
  写入侧 (`EventBridge` 的 assistant content)、读取侧 (`SessionStore::loadSession` /
  `loadViewMessagesAfter`) 都过滤, 渲染侧 `isBlankMessage` 不再给这种消息加尾部空行。
  注意 `msgIdCounter` 缺失时要用**解析行数**推算 (被过滤的消息也占过 id)。
  "思考"消息带耗时 (`durationMs > 0`) 或加密思考 token 统计时保留。
  详见 `resource/history/fix-tui-blank-message/index.md`
- `utf8IsAvail` 的默认参数筛的是"**有内容且合法且不含 U+FFFD**" (`cxx_utilxx_base` 2026-11 起:
  空串 / 首字节 `'\0'` 返回 false; 默认 `allowBackstop = false`, 含替换字符也算不可用):
  判断"这段文本是不是合法 UTF-8"(落库、内联文本附件、修复前检查) 一律传
  `allowBackstop = true`, 只有真的想把 U+FFFD 当乱码时才用默认值; 只看合法性、不筛空串用
  `utf8GetLengthCheckAvail`。详见
  [work.md](resource/history/cxx-libs-result-codes/work.md) 第 7 步
- TUI 提示消息 (`ViewMessage::Role::Tip`) 的展示约定 (2026-10-25): 折叠标记、级别文本与正文都按
  级别着色 (Info = `hintColor`, Warning = `thinkingColor`, Error = `errorColor`), 折叠态的单行
  预览 (含分隔符 `· `) 再叠加 `theme.dim()`, 展开态正文**按 markdown 渲染** (与 Assistant/Think
  同一套 `renderMarkdown`, 行高估算用 `estimateMarkdownLines`) 且不加 dim; 头部前缀 `msg.tipPrefix`
  去掉了旧的 `#` 分隔符 (现为 ` [提示] ` / ` [提示] 警告`); 提示可带 `tip->running` 标记
  (如"正在压缩上下文"),
  此时折叠标记位置显示加载点阵 (门槛动画等级 High, 等级不足退回静态 +/-), 该消息块
  不跨帧缓存, 帧循环由 `MessageListComponent::hasRunningMessage()` 维持; 运行标记由发起方
  在同一条消息 (同一 id) 的两次写入上置位/清除 (见 `middlewares/summarization.cpp`),
  从会话库读回历史时一律清掉 (`SessionStore` 的 `clearRunningTipFlag`), 避免重启后一直转
- 改了 `agent/lib/include/` 下的头文件后, 只编内层 test/client 构建目录**不够** (2026-11-08):
  它们用 `find_package(agentxx_static)` 指向安装前缀 `{build}/agentxx-project-install/include`,
  那份头由 `agentxx_lib_repo` 的 install 步骤刷新 (顶层构建时 `BUILD_ALWAYS`/`INSTALL_ALWAYS`
  才会跑)。直接编 `agentxx_test_repo-...-build` / `agentxx_client_repo-...-build` 时用的还是上一份头,
  现象是"测试断言与源码对不上"(例如已删的兼容分支仍在生效)。两种正确做法: 构建**顶层**目录,
  或先在内层 lib 构建目录编 `agentxx_static` 再 `cmake --install <lib-build> --config Debug`
- 启动日志出现 `Plugin `xxx` subscribe rejected: no event source (scope ref absent)`: 插件在 `start` 里以**空引用**订阅主程序总线 (kit 基类自动订阅 `plugin.agentxx.round_start`), 而主 agent 的事件总线当时还没建 —— 旧实现把总线建在 `init()` 的 `event_bus` 步骤, 晚于插件加载 (`loadPluginsAsync`)。现在 `BaseAgent` 构造函数就调 `initEventBus()` (幂等, `init()` 只确认存在), 插件在 `start` 里就能订阅; 看到这条警告说明总线那一侧又退回了延迟创建 (现象: 插件收不到轮次事件, 加载日志 `events=0`)
- Android release (aarch64) 链接共享库时报 `relocation R_AARCH64_ADR_PREL_PG_HI21 cannot be used against symbol 'poly1305_blocks_sve2'`, 是 OpenSSL 4.0.1 aarch64 汇编的上游缺陷 (跨目标文件直接取全局符号地址、未写 `.hidden`, 静态 libcrypto.a 链进 .so 时该符号可抢占): 顶层 `agent/CMakeLists.txt` 已对 Android 共享库加 `-Wl,--exclude-libs=ALL` 处理, 详见 `resource/history/android-release-openssl-reloc/index.md`
- chatbot 插件里说的“消息时间对不上” (2026-10-31): 平台时间戳 (`2026-10-29T12:03:09+08:00`)
  早先只取前 19 个字符、后缀一律当 UTC, 时间点早一个时区, 显示时再按本地时区转一次 →
  消息钟点整体偏一个时区。现在解析 (`parseRfc3339Time`) 会真的用上 `Z` / `±HH:MM` / `±HHMM` / `±HH`
  与小数秒, 时间点与偏移一起留在 `InboundEvent::timestampOffsetMinutes`; 显示统一经
  `agent/plugins/agentxx_chatbot/chatbot_time.{h,cpp}`, 时区由 `behavior.timezone` 决定
  (`auto` 默认跟平台时间戳 / `system` / `+08:00` / `Asia/Shanghai`), 写错的时区在 `start`
  校验时报配置错误。每轮输入首部另有一行「当前时间 + 时区」告诉模型消息时间用哪套时区
- 多模态附件按模型声明的能力投递 (2026-11-04): 图片/音频/视频只有模型条目声明了对应开关
  (`image_input` / `audio_input` / `video_input`) 才会投给模型 —— 没声明的类型上游通常整轮拒绝
  (HTTP 400, 现象是“发了附件后机器人再也不出声”), 且 base64 附件会永久留在会话上下文里每轮重发。
  `BaseAgent::runTurnAsync` 在组用户消息前就按类型剔掉, 正文末尾补一行
  `[附件未传给模型] N 个图片 (模型配置 image_input = false)…` (展示用的 attachments 与 TurnStart
  增量不变), `modelcall::build_params` 另把老会话上下文里已有的 `image_urls`/`audio_urls`/
  `video_urls` 按同一套开关剔掉, 老会话自行恢复; 判据函数 `mediaInputEnabled` 与提示文案
  `describeSkippedMedia` 在 `conversation_types.h`。**默认全 false = 纯文本模型**, 所以发图/语音
  前要先在模型条目里把对应项打开 (TUI 附件按钮也看同一组开关)。chatbot 侧另补了一条:
  带附件的输入被主程序按参数错误拒绝时 (单文件超 10/25/50MB 上限), `flush` 会去掉 `attachments`
  重投一次, 正文不会再跟着一起丢 (见 `resource/history/media-capability-gating/index.md`)
- asio 对象 (特别是 `asio::experimental::concurrent_channel`, 即 `ChannelAgentIOTransport`
  的两端) **必须在它所属的 io_context 之前析构** (2026-11-30): channel 析构要走
  `service_->destroy(impl_)`, 而 `service_` 指向 io_context 的 service 对象 ——
  io_context 先死就是访问已释放内存。Linux 上的现象是收尾偶发卡死 (线程停在 channel 的
  mutex 上, 栈为 `_Sp_counted_ptr_inplace<basic_concurrent_channel<...>>::_M_dispose`) 或 glibc
  断言 abort (`pthread_mutex_lock.c:94: Assertion 'mutex->__data.__owner == 0' failed`),
  Windows 上往往只是静默地读到“看似未加锁”的旧内存。所以:
  ① client 端点 (TUI/CLI 等) 不要被比它 io_context 更长寿的对象强持有 ——
  `AgentContext::initNotifier` 这类回调里用 `weak_ptr`;
  ② 收尾按“两端传输 → 端点 → io_context”顺序显式释放, 不要依赖局部变量析构顺序;
  ③ 产品侧已有先例: `mode_runners.cpp` 先 `runtime->stop()` 并等驱动循环退出再返回
  (见该处注释)。基准里的对应修复在 `bench_resource_real.cpp` / `bench_resource.cpp`
