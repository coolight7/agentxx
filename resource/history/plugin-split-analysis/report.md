# 报告：哪些模块与功能适合拆成插件，以及本体要补的插件能力

> 记录日期：2027-01-02，代码基准 `eacc79f5`。
> 同目录 [index.md](index.md) 是任务卡片，[plan.md](plan.md) 是实施计划，[work.md](work.md) 是过程记录。

## 0. 结论速览

下表是全文的压缩版，详细依据见第 4 节，缺口的完整清单见第 5 节。

| 编号 | 候选 | 现状能否直接拆 | 需要补的能力 | 收益 | 建议 |
|---|---|---|---|---|---|
| S1 | git worktree（工具 + 会话绑定 + 权限隔离 + 提示词 + 配置） | 否 | 会话工作目录写入、会话文件系统隔离登记 | 高：lib 不再依赖 `Boost::process`（另一处是 MCP 客户端），lib 内少约 1300 行 git 封装 | 第一梯队 |
| S2 | 技能加载（`SkillMiddleware`） | 否 | 插件可登记的提示词段落来源（文档已规划、未实现）、资源清单广播 | 中高：技能格式与加载策略可独立演进 | 第一梯队 |
| S3 | 记忆文件注入（`MemoryFileMiddleware`） | 否 | 同上 | 中：与 S2 一起做，共用一份接口 | 第一梯队 |
| S4 | `agentxx_share_store` 工具 | 大体可以 | 工具的输出摘要句柄（内置 `SummarizationToolHandle` 的插件等价物） | 低，但可作为工具插件化的试金石 | 可选 |
| S5 | 会话三工具 `agentxx_agent_run` / `_cancel` / `_query` | 部分可以 | 会话表补"最近一轮结果"；待处理中断与 agent 类型清单走广播 | 中：约 900 行 + 中间件注入逻辑外移 | 第二梯队 |
| S6 | 上下文压缩（`SummarizationMiddleware`） | 只能替换摘要实现 | 压缩前清理的取值点；中间件注册能力 | 中 | 只做"摘要实现走插件"，调度留核心 |
| S7 | LLM Provider（OpenAI / Anthropic / Responses） | 否 | 模型 provider 注册接口 | 中 | 先补接口，内置 provider 不拆 |
| S8 | MCP 客户端 | 否 | 流式 HTTP（SSE）网络能力、动态工具定义、输出摘要句柄、失败组件上报 | 高：lib 去掉 `Boost::process`，MCP 协议跟随插件演进 | 第二梯队 |
| S9 | MCP 服务端（HTTP / 命令桥） | 部分可以 | 全量工具调用接口；命令表已可用 | 中 | 第二梯队 |
| S10 | A2A 服务端 | 部分可以 | 根会话的事件订阅、会话接口补齐 | 中 | 第二梯队 |
| S11 | ACP 服务端（stdio） | 否 | 宿主机 stdin/stdout 无法由插件访问 | 低 | 不拆 |
| S12 | 控制面（HTTP 命令面、CLI、MCP 桥、深链接、局域网发现） | 否 | 一大组会话 / 模型 / 权限 / 工具 / 事件接口 | 低到中 | 保留核心；以后按命令组迁移 |
| S13 | 进化训练 | 否 | 无 | 低 | 不拆（保留为运行形态） |
| S14 | 诊断包、加载快照、关键指标 | 否 | 直接读核心内部状态 | 低 | 不拆 |
| S15 | 客户端更新检查 | 可以 | 设置项注册、版本信息（广播） | 低 | 可选 |
| S16 | 客户端会话 / 模型 / 设置弹窗 | 否 | 客户端请求面 | 低 | 不拆 |

本体要补的能力按类别汇总（详细提议见第 5 节）：

- **会话表**：写会话工作目录、会话元数据读写（持久化）、最近一轮结果查询。
- **权限表**：登记与清除会话文件系统隔离边界（授权策略的读取用 `permission.get_state` 命令，变化通知走广播 B6；策略写入本轮没有候选需要）。
- **工具表**：调用任意已注册工具（含内置）、工具输出摘要句柄、注册后更新工具定义。
- **提示词表**：登记提示词段落来源并给文本生成回调、请求刷新（文档已列、尚未实现）。
- **模型面**：模型清单与增删、provider 注册。
- **网络表**：流式 HTTP（SSE / 分块读取），供 MCP 客户端、控制面发现类插件使用。
- **广播**：会话状态、上下文统计、权限状态、模型清单、待处理中断、工作目录变化、agent 类型清单、资源清单、主程序信息、语言、压缩起止、会话起止、模型切换。
- **功能埋点**：压缩前清理、标题生成、工具参数修正、模型请求改写、诊断包插件段。

本轮的前提是**不保留旧版本与旧插件的兼容**（agentxx 此前已有破坏性重构未发布）：接口表可以按需要重排成员并重置四件套，两张带数字后缀的 IID 改回不带后缀的名字；`worktree.enable` 与 `subagent.enable` 两个配置键删除，默认配置样例直接写拆出去的插件条目；跨边界的参数与结果统一成载荷结构体 `PluginxxPayloadView`（`meta` + `data[]`，见 5.9）。细节见 5.0。

## 1. 判定标准

拆分一个模块之前先过下面四道判断，第 4 节对每个候选逐条给出结论：

1. **可关闭**：关掉它，核心会话（模型调用、工具调用、上下文、持久化）还能完整运行吗？不能的（会话、图、上下文、持久化、端点）不进候选。
2. **依赖面**：它读写了哪些核心内部状态？（`Session` 的三件部件、`AgentContext`、`AgentHost`、`HostEndpoint`、中间件链、图状态、`EventBus`）。只依赖公开接口或一组窄接口的，才有拆分价值。
3. **现有插件接口能否表达**：`agentxx.*` 接口表、广播、能力、功能埋点、资源贡献、运行时表（`agentxx_agent_runtime2`）、命令表（`agentxx_agent_control`）合计能不能拼出同样的行为。
4. **收益**：减少核心依赖或体积、隔离平台依赖、跟随插件独立更新、给第三方留出扩展点。只减少几百行而不带来依赖或扩展性变化的，收益记为低。

项目自己的规矩也支持这个方向：`agent/lib/AGENTS.md` 写明"核心框架只做会话生命周期、上下文、持久化框架与加载；新能力优先落到 `nodes/`、`middlewares/`、`tools/`、插件或独立工具库"，`docs/zh-cn/design/roadmap.md` 的 ARC-7 也是同一条纪律。本报告并不是重新提一个新方向，而是把"现在还没拆、卡在哪"逐条找出来。

## 2. 插件平台现状（能力基线）

### 2.1 已经拆出去的（先例）

`agent/plugins` 下已经是插件的：文件系统 9 工具、命令执行 2 工具、数学、网络搜索 2 工具、RAG 检索、字符串 2 工具、系统时间、规划（工具 + 客户端渲染）、系统监控、CodeGraph、媒体（`agentxx_mediaxx`）、屏幕捕获、键鼠控制、文本选择监听、音频流、聊天机器人、JS 引擎与 JS 执行工具、本地推理（`agentxx_ggml`）。它们的共同点是：只依赖"注册工具 + 声明权限 + 提示词 + 客户端展示"这四类接口，不碰会话内部状态。

已经用功能埋点挂到插件上的两处：附件格式准备与类型识别（`agentxx.agent.media.prepare` / `.detect`，`agentxx_mediaxx` 实现）、权限与中断询问的处理链（`agentxx.agent.interrupt`，`example_feature` 演示）。这两处是"核心保留流程，具体处理交给插件"的样板，第 5 节的很多提议都沿用它。

### 2.2 Agent 侧接口表一览（20 张 + 网络表）

业务表 11 张（`agentxx.agent.*`）：`tools`（注册 / 注销 / 互调）、`control`（命令表）、`permission`（工具权限声明 + 路径三态查询）、`session`（共享存储、工作目录与临时目录查询、展示历史与 LLM 上下文读写、会话控制七项）、`model`（只读主模型配置）、`prompt`（主程序提示词与工具提示词读写）、`resources`（技能目录 / 记忆文件 / MCP 服务注册）、`graph`（节点类型与执行图）、`type`（agent 模板）、`mount`（挂载查询）、`runtime`（IID `agentxx_agent_runtime2`，本轮改回 `agentxx_agent_runtime`；会话运行时：挂根、通道、触发器、定时器、后台任务）。

通用表 9 张：`broadcasts`、`capabilities`、`scheduler`、`plugins`、`config`、`cancel`、`json`、`log`、`tasks`。另有网络表 `agentxx_plugin_net`（HTTP / WebSocket / TCP / UDP / HTTP 服务端）。

客户端侧 17 张：9 张通用表 + 网络表 `agentxx_plugin_net` + `agentxx.ui` + `agentxx.client.*` 六张。

### 2.3 调用形态与生命周期（对拆分的影响）

- 表成员都是异步操作约定：受理返回句柄，结果经完成回调恰好一次交回；插件协程一律 `asio::awaitable`（[plugins.md §8.0](../../../docs/zh-cn/design/plugins.md)）。
- 插件回调跑在插件执行线程，不进入主程序 io 线程；主程序 io 线程也不等插件（§15.3）。
- 注册类调用必须在 `mount` / `start` 的事务里完成并等待结果；禁用 / 卸载由主程序按挂载记录整批撤销。
- 主程序可以"保留核心流程 + 声明一个取值型功能埋点 + 给核心实现留一份默认实现"，插件登记实现行后优先取插件结果（`feature.h` 的取值链：插件层 priority 默认 0，核心实现默认 1000）。

### 2.4 插件现在做不到的事（缺口基线）

这一节是从接口表与代码里逐项核对的"做不到"，第 5 节的提议都由它推出：

| 做不到 | 依据 |
|---|---|
| 写会话工作目录 | `agentxx_agent_session` 只有 `get_session_work_dir` / `get_session_temp_dir`；`AgentContext::setSessionWorkDir` 只被 ACP 服务端调用 |
| 登记会话文件系统隔离边界或会话级路径规则 | `agentxx_agent_permission` 只有工具权限声明与只读的 `check_paths`；隔离边界只有 `PermissionGroupState::setSessionIsolation`（核心经总线事件 `EventSetSessionIsolation` 设置） |
| 写会话元数据（语言、标题、工作目录绑定等） | 会话表没有 set 类成员；`SessionMeta` 的 worktree 绑定只在内存，重启后丢失 |
| 登记提示词段落来源 | `agentxx_agent_prompt` 只有 `get_prompt` / `set_prompt` / `get_tool_prompt`；`PromptSourceRegistry` 只有 C++ 入口。`plugins.md` §8.2 已写明"第二期留位"未做 |
| 安装中间件或会话级回调 | 插件面没有中间件注册；能挂的只有图节点类型（`agentxx_agent_graph`） |
| 调用内置 / 中间件 / MCP 工具 | `call_tool` 只查插件工具表（`plugin_manager_capability.cpp`：`call_tool: plugin tool not available`）；控制命令 `tool.call` 是 `Local`，插件不能调 |
| 工具输出摘要句柄 | `SummarizationToolHandle` 只有内置 `XXToolBase` 能覆写，`AgentxxPluginToolSpec` 没有对应字段 |
| 注册后更新工具定义 | 工具的 `name` / `description` / `parameters_json` 在注册时固定，没有 update 成员 |
| 读 agent 类型清单 | `agentxx_agent_type` 只有注册 / 注销；类型注册表每个 agent 一份，插件拿不到清单 |
| 读会话资源清单（技能目录、记忆文件、MCP 服务） | `agentxx.config.get_config` 只返回 `dataDir` / `projectRoot` / `language` / 插件目录 / 平台（`plugin_manager_domain_services.cpp` 的 `configJson`） |
| 注册 LLM Provider（新的 api 类型） | `ModelProviderRegistry::createProvider` 只认内置类型；`agentxx_agent_model` 只有 `get_config` |
| 改模型清单 / 切模型 | 插件能调命令 `model.list` / `model.select`（`RemoteSafe`），但 `model.add` / `model.remove` 是 `Local`，且插件不能挂模型变更通知 |
| 读权限状态、改授权策略 | `permission.get_state` 命令插件可调（读状态用命令，变化通知用广播 B6）；`permission.set_access_policy` 是 `Local` 拒绝插件，本轮没有候选需要写入，不补 |
| 应答根会话的待处理中断 | `interrupt.respond` 是 `Local`；运行时表的 `respond_interrupt` 只对自己开的通道有效 |
| 订阅根会话事件（增量、轮次结束、上下文统计） | 广播里只有 `notify.*` 七条通知点，没有 `delta` / `context_stats` / `pending_interrupts` 这类频道；通道事件只属于 `agentxx_agent_runtime` 自己开的通道 |
| 流式 HTTP（SSE） | `agentxx_plugin_net` 的 `http.fetch` 一次性取回正文，没有流式读取操作 |
| 客户端插件注册宿主工具（转发到 agent 执行） | 线协议有 `host_tool_register`，客户端六张表里没有对应入口 |
| 客户端插件发起会话列表 / 切会话 / 选模型 / 列服务端目录 | `agentxx_client_session` 只有 `get_client_state` / `send_user_input` / `request_cancel` |

同时要记清楚已经具备、容易被误认为缺口的能力：

- **命令表就是插件的第六个出口**：`CommandFace::Plugin` 在多数内置命令上都有；`RemoteSafe` 的命令插件经 `call_command` 可以调（`session.new` / `list` / `select` / `rename` / `compact` / `context` / `stats`、`input.send` / `cancel` / 队列三件、`model.list` / `select`、`permission.get_state`、`interrupt.list`、`tool.list`、`async.list` / `cancel`、`event.read`、`lan.devices` / `status` / `info` / `help`、`agent.list`、`app.ping` / `info` / `commands`）。所以不少"控制面能力"并不需要新接口表。
- **会话创建面已经很宽**：`run_agent_session` 的字段与 `agentxx_agent_run` 一一对应（模板、系统提示词、工具白名单、插件挂载、MCP、技能、记忆、RAG、工作目录、语言、授权策略、`access_policy` 等）。
- **插件可以发值进事件中心**：广播表发布的 `plugin.*` 会转发到事件总线，事件中心订阅了 `plugin.` 前缀；插件只是没有"登记等待与查询事件记录"的表。
- **能力与功能埋点共用一份实现**：取值型功能埋点就是应用声明的能力行，插件登记实现行即可参与取值链。

## 3. 模块清点

### 3.1 `agent/lib` 按目录（`.cpp` 与 `.h`，不含构建目录）

| 目录 | 文件数 | 行数 | 内容 | 归属判断 |
|---|---|---|---|---|
| `agent/`（含 `io/`、`stream/`） | 72 | 32945 | 会话、Host、上下文、提示词、持久化、端点与 Wire、流式事件翻译、后台任务、训练、诊断 | 核心；个别功能见候选 S13、S14 |
| `plugin/` | 54 | 22704 | 插件管理器、接口表实现、客户端插件管理器 | 核心（插件机制本身） |
| `control/` | 33 | 8657 | 控制面：命令表与命令实现、HTTP 路由、MCP 桥、发现与设备、深链接与链接注册、进程身份 | 见候选 S12 |
| `protocol/` | 7 | 8833 | LLM provider 3 个、MCP 客户端与服务端、A2A、ACP | 见候选 S7 ~ S11 |
| `ffi/` | 13 | 6128 | 纯 C ABI 导出与 op 分发 | 核心 |
| `nodes/` | 7 | 4338 | `modelcall` / `toolcall` / `agentcall` / `session_context` / `llm_error` | 核心 |
| `middlewares/` | 8 | 3912 | 权限组、权限、压缩、技能、记忆、子代理注入 | 见候选 S2、S3、S6 |
| `tools/` | 7 | 3061 | 共享存储、子代理会话三工具、异步工具族、事件发布工具、worktree | 见候选 S1、S4、S5 |
| `event/` | 3 | 2066 | 事件中心 | 核心 |
| `feature/` | 5 | 1919 | 功能埋点注册表与首批点 | 核心 |
| `verify/` | 8 | 1708 | 受检模块（状态机） | 核心 |
| `util/` | 5 | 1498 | 异常、关键指标、设置库、sqlite、任务范围 | 核心 |
| `ui_desc/` | 2 | 1439 | 中断描述与预设模板 | 核心（客户端也用） |
| `store/` | 2 | 257 | 会话共享存储值表 | 核心（会话状态） |
| `base/` | 1 | 35 | 公共基础类型 | 核心 |
| `include/` 其余头 | — | — | 与上面各目录对应 | — |

### 3.2 候选模块的尺寸

| 候选 | 主要文件 | 约行数 | 依赖的核心内部 |
|---|---|---|---|
| S1 worktree | `tools/git_worktree.cpp` 622、`include/agentxx/tools/worktree.h` 665、`prompt.cpp` 的 worktree 提示词段、`config.h` 的 `enableWorktree`、`session_meta.h` 的 `WorktreeBinding`、`permission_group.cpp` 的隔离判定、`agent_host.cpp` 的子代理继承 | 1300 左右（其中 665 行是 git 子进程封装） | `Session` 元数据、权限组隔离边界、子代理配置派生 |
| S2 技能 | `middlewares/skill.cpp` 439 + 头 | 约 500 | `PromptSourceRegistry`、`skillDirPaths` 配置、资源应用器 |
| S3 记忆文件 | `middlewares/memory_file.cpp` 303 + 头 | 约 350 | 同上 |
| S4 `agentxx_share_store` | `tools/share_store.cpp` 243 | 243 | 会话共享存储（会话表已有读写成员）、摘要句柄 |
| S5 会话三工具 | `tools/subagent.cpp` 810、`middlewares/subagent_manager.cpp` 76 | 约 900 | `AgentHost` 派生子代理、`agentTypes` 注册表、`events::RequestAgentRun` |
| S6 压缩 | `middlewares/summarization.cpp` 1373 | 约 1450 | `Session` 上下文、提示消息、子代理服务、两个取值点 |
| S7 Provider | `protocol/openai_provider.cpp` 2306、`anthropic_provider.cpp` 613、`provider_common.h`、`provider_http.h` | 约 3300 | `ModelProviderRegistry`、流式请求与重试约定 |
| S8 MCP 客户端 | `protocol/mcp_client.cpp` 2320 + 头、`code_agent.cpp` 的加载段 | 约 2500 | 工具注册、权限声明、启动组件信息 |
| S9 MCP 服务端 | `protocol/mcp_server.cpp` 1553 + 头 | 约 1700 | 无产品入口（只有测试）；命令表在控制面另有一份精简实现 |
| S10 A2A | `a2a_server.cpp` 1022、`a2a_client.cpp` 171 | 约 1300 | 客户端被 `HostMessaging` 用于远程 agent 消息；服务端无产品入口 |
| S11 ACP | `acp_server.cpp` 848 | 约 900 | `agentxx acp` 运行形态；读写宿主 stdin/stdout |
| S12 控制面 | `control/` 33 个文件 + 头 24 个 | 约 10400 | `HostEndpoint` / `AgentEndpoint` / `SessionRuntime` 的直接服务方法、`AgentHost` |
| S13 训练 | `training.cpp` 1543、`client/src/train/train.cpp` 269 | 约 1800 | 直接构造 `BaseAgent` / `CodeAgent` |
| S14 诊断与指标 | `diagnostics.cpp` 500、`assembly_snapshot.cpp` 964、`util/observability.cpp` 370 | 约 1800 | 直接读核心内部状态与插件管理器 |
| S15 更新检查 | `client/src/update_check.cpp` 179、`agent_tui_update.cpp` 176、`overlays_update_notice.cpp` 109 | 约 500 | TUI 设置项、版本常量 |

### 3.3 客户端 `agent/client` 功能块

| 功能块 | 代表文件 | 判断 |
|---|---|---|
| TUI 渲染与组件（含 `ui_components*` 系列） | `ui_components*.cpp`、`components/*` | 核心：组件描述层在本端只有一份渲染实现，渲染层不判断"支持谁" |
| TUI 端点与请求 | `agent_tui_endpoint.cpp`、`agent_tui.cpp` | 核心 |
| 客户端插件管理器与适配 | 在 `lib/src/plugin/client/` | 核心（插件机制本身） |
| 设置、主题、语言 | `tui_settings.cpp`、`tui_theme.cpp`、`tui_i18n.cpp` | 核心 |
| 更新检查 | 见 S15 | 可拆，收益低 |
| 会话 / 模型选择、设置、上下文、队列等弹窗 | `components/overlays_*.cpp` | 核心：缺客户端请求面，且是主要交互 |
| 训练模式、JSONL 模式、CLI 运行形态、远程命令行 | `train.cpp`、`jsonl_mode.cpp`、`cli_runner.cpp`、`cli_client.cpp` | 属于运行形态，不是插件候选 |
| 配置加载 | `config_loader*.cpp` | 核心（客户端专属读取，见配置归属规则） |

## 4. 逐个候选分析

每节按同一个顺序写：现状（代码位置）→ 依赖的核心内部 → 现有插件接口能否表达 → 缺什么 → 收益与风险 → 结论。

### 4.1 不进候选的核心部分

这些模块不满足第 1 节的第 1 / 2 条（关掉就跑不起来，或者直接维护会话内部状态），不分期实施，也不建议以后为了"瘦身"去拆：

- **会话与上下文**：`AgentContext`、`Session`、`LlmContext`、`ViewHistory`、`SessionMeta`。"会话是 LLM 上下文的唯一权威"是写在 `agent/lib/AGENTS.md` 与 `docs/zh-cn/design/index.md` 的不变量，写入只经 `Session::appendMessages` / `replaceMessages` / `truncateMessages` 一族入口。
- **图与节点**：`nodes/modelcall.cpp`、`toolcall.cpp`、`agentcall.cpp`、`session_context.cpp`、`llm_error.cpp`。模型调用重试规则（任何失败都重试）、工具三段执行与并行规则都在这里。
- **端点与 Wire**：`agent/io/` 下的 `HostEndpoint` / `AgentEndpoint` / `SessionRuntime` / `wire_protocol` / 各 transport。
- **持久化**：`session_store` / `session_journal*` / `session_tables` / `session_db` / `session_catalog` / `session_claims` / `writer_lease` / `checkpoint_store`。
- **权限判定**：`middlewares/permission.cpp`、`permission_group.cpp`、`permission_types.h`。规则怎么判留在核心（安全边界），插件只能写入"会话隔离边界"这一类输入（见 5.1 的 I2）。
- **提示词拼接**：`prompt.cpp`、`prompt_sources.cpp`。所有段落的文本拼接与稳定前缀哈希只有一份实现。
- **事件中心**：`event/hub.cpp`。有状态记录、等待匹配与投递决策。
- **功能埋点注册表**：`feature/feature.cpp`、`registry.cpp`、`points_*.cpp`。
- **插件机制本身**：`plugin/*`（含 `plugin/client/*`）、`pluginxx` 框架。
- **FFI 与受检模块**：`ffi/*`、`verify/*`。
- **附件准备流程**：`agent/attachment_prepare.cpp`。格式转换与类型识别已经是插件点（`media.prepare` / `media.detect`），核心只做读文件、编码、按模型能力过滤与正文说明。
- **资源应用器**：`resource_applier.cpp`。插件声明的技能目录 / 记忆文件 / MCP 服务在这里合并与撤销。
- **会话标题与检索**：`session_catalog.cpp`。
- **配置加载与校验**：`agent/config_*.cpp`、客户端 `config_loader*.cpp`。
- **与核心语义绑定的内置工具**：`agentxx_async_run` / `_query` / `_await` / `_manager`（`AsyncWorkManager`）、`agentxx_async_emit`（事件中心）。它们就是模型侧访问这两个核心机制的入口。

### 4.2 S1 git worktree（工具 + 会话绑定 + 权限隔离）

**现状**

- 工具：`agent/lib/src/tools/git_worktree.cpp` 622 行，`GitWorktreeTool` 支持 `create` / `info` / `status` / `remove`；在 `agent/lib/src/agent/code_agent.cpp` 里按 `config->enableWorktree` 注册。
- git 子进程封装：`agent/lib/include/agentxx/tools/worktree.h` 665 行，argv 直调、不经 shell、超时整组终止，使用 `boost/process.hpp`。`agent/lib/CMakeLists.txt` 的 `AGENTXX_ENABLE_BOOST_PROCESS` 开关为它和 MCP 客户端的 stdio 传输而存在，开启时会出现在 lib 的导出依赖里。
- 会话绑定：`SessionMeta::WorktreeBinding{name, path, branch, baseRef}`（`include/agentxx/agent/session_meta.h`）。`bindSession` 写绑定并发布会话总线事件 `EventSetSessionIsolation`；`unbindSession` 清掉绑定并发布 `EventClearSessionIsolation`。
- 生效路径：`AgentContext::getSessionWorkDir` 先看绑定路径，再看会话工作目录覆写（`setSessionWorkDir`，目前只有 ACP 服务端在用），最后是 agent 级 `work_dir`。文件工具、权限路径规范化、命令子进程 cwd、插件的 `get_session_work_dir` 都读这一个值。
- 权限隔离：`PermissionGroupState::setSessionIsolation` 写 `SessionFsIsolation{allowPath, denyWritePath}`；判定在 `permission_group.cpp` 的路径判定里：主检出子树写拒绝、worktree 子树例外（`PermissionReason::WorktreeIsolation`）。
- 子代理继承：`agent/lib/src/agent/agent_host.cpp` 派生时把 `getSessionWorkDir` 结果写进子配置，并置 `overrides.inheritedWorktreePath`。
- 提示词与配置：`prompt.cpp` 的 `kGitWorktreePrompt` 与工具提示词；`config.h` 的 `enableWorktree`（yaml `worktree.enable`）；`assembly_snapshot.cpp` 的 `features["worktree"]`；`plugin_manager_domain_services.cpp` 的 `sessionWorkDir` 也读绑定。

**依赖的核心内部**

三处：会话元数据（绑定）、权限组（隔离边界）、子代理配置派生（工作目录继承）。其余都是公开行为。

**现有接口能否表达**

- 提示词：`set_prompt {"appendSystemPrompts":{"git-worktree":"…"}}` 已有，且代码库本来就要求"初始化期一次性注入"（避免进入 / 退出 worktree 时 system prompt 抖动），插件在 `mount` 里设置正好符合。
- 工具与权限声明：插件工具注册 + 路径权限声明可用；会话表的 `get_session_work_dir` 可读。
- 读绑定：插件可以把"当前绑定"记在自己的数据目录里（按会话 id 存），不依赖核心。
- **缺三样**：
  1. 写会话工作目录（`set_session_work_dir`）；
  2. 登记与清除会话文件系统隔离边界（`set_session_isolation` / `clear_session_isolation`）；
  3. 绑定要跨重启保留的话，需要会话元数据读写（现在的 `WorktreeBinding` 只在内存，重启后丢失，这是现有实现的缺口，不是拆分造成的）。

**收益与风险**

- 收益：lib 少约 1300 行（其中 665 行是 git 封装），并且去掉 lib 对 `Boost::process` 的一处依赖（另一处是 MCP 客户端 stdio；两处都拆掉后 lib 可以彻底不依赖 Boost.process）；worktree 的命名、保留策略、脏检查可以独立更新。
- 风险：权限边界的行为必须逐条保持一致（主检出写拒绝、worktree 子树例外、隔离优先于白名单与授权策略）；子代理继承依赖 `getSessionWorkDir`，拆分后要先写工作目录、再派生子代理；提示词要在初始化期设置而不是每次绑定后改。

**配置键**：`worktree.enable` 随拆分删除，涉及 `config_loader.cpp` 的 `isKnownTopLevelKey`、`agent/lib/include/agentxx/agent/config.h` 的 `enableWorktree`、`config_map.h` 的 `kWorktreeEnable`、客户端 `config_loader.h` / `config_loader_sections.cpp` 的 `worktreeEnable` 与 `main.cpp` 的赋值、`assembly_snapshot.cpp` 的 `features["worktree"]`、`config-keys.md` 与 `configuration.md`。是否启用 worktree 改为在 `plugin.list` 里挂 `agentxx_worktree`；旧 yaml 里残留的 `worktree.enable` 走现有的"未知顶层键，忽略并警告"路径（`config_loader.cpp`），不另写迁移提示。

**结论**：第一梯队。前置是 5.1 的 I1（写工作目录）与 I2（会话隔离登记），再加会话元数据持久化（I9）；`worktree.enable` 删除，默认配置样例里加上 `agentxx_worktree`（见 5.0）。

### 4.3 S2 技能加载 / S3 记忆文件注入

**现状**

- `SkillMiddlewareHandle`（`middlewares/skill.cpp` 439 行）：构造时向 `PromptSourceRegistry` 注册来源，键 `skills`、归属 `core:skills`、order 200、稳定段、全局共享（`perSession = false`）。`build` 里扫描 `skillDirPaths` 与资源应用器登记的目录，解析 `SKILL.md` 的 YAML 头，按来源优先级裁决同名技能，拼出"技能清单"文本。`skillDirPaths` 来自 `AgentConfig`；插件经 `agentxx_agent_resources` 的 `register_skill_dir` 也能加目录（`resource_applier.cpp` 统一去重与撤销）。
- `MemoryFileMiddlewareHandle`（`middlewares/memory_file.cpp` 303 行）：注册来源，键 `memory`、归属 `core:memory`、order 100、稳定段、`perSession = true`（相对路径按会话工作目录解析）、压缩后刷新。文件内容包成 `<MemoryFile src="...">` 段；单文件超过 8000 字符记一条警告。
- 启动组件信息：`appendComponentInfo.skills` / `.memoryFiles` 在 `code_agent.cpp` 里按目录与文件填，TUI 的 Append 组件弹窗展示。

**依赖的核心内部**

`PromptSourceRegistry`（C++ 入口）、`AgentConfig` 的两个路径列表、资源应用器的变更通知（`markDirty`）。

**现有接口能否表达**

`set_prompt` 只能设整段静态文本（`system` / `append:<key>` / `tool:<name>`），既不能按会话（记忆文件要按会话工作目录解析相对路径），也不能按刷新时机重取内容（资源变更、压缩后）。`register_skill_dir` / `register_memory_file` 只解决"目录从哪来"，不解决"内容怎么算"。这两个中间件是 `plugins.md` §8.2 里写明"第二期留位"的提示词段落来源（`set_session_section` / `remove_session_section` / `request_refresh`）的对应物。

**缺什么**

插件可登记的提示词段落来源（5.1 的 I3，本轮定为表回调：插件登记 `{key, order, slot, perSession, refreshOnCompaction, timeout, build回调}`，核心在 `ensureFresh` 时调插件，沿用异步操作约定、超时、取消、失败保留旧文本与诊断计数），以及当前生效目录清单（I16 改为广播 `agentxx.agent.resources`，见 5.3 的 B11；`get_config` 里没有技能目录与记忆文件）。

**收益与风险**

- 收益：约 850 行中间件离开核心；技能格式（`SKILL.md` 字段）、同名裁决规则、技能目录来源可以跟随插件演进；核心只留"段落来源注册表 + 稳定前缀缓存"。
- 风险：`PromptSourceRegistry` 的三条约定必须原样保留（不监听文件、不轮询、唯一刷新入口在 model call 开始）；`appendComponentInfo` 的清单要么由核心继续按配置路径统计，要么改由插件发布广播，需要定下来。

**结论**：第一梯队，前置是 I3 与资源清单广播（B11）。两个中间件建议一起拆（同一个接口、同一类风险）。

### 4.4 S4 `agentxx_share_store` 工具

**现状**：`tools/share_store.cpp` 243 行，`SessionShareStoreTool`，工具名 `agentxx_share_store`，读写会话共享存储（`AgentContext::store` / `store/value_store`）；`createSummarizationToolHandle` 返回 `SummarizationToolHandle`，使同一 id 的重复调用在摘要时截断旧结果。核心的"工具输出过长卸载"与"队列输入过长卸载"在 `share_store_offload.cpp`，不依赖这个工具类。

**现有接口**：会话表 `get_share_store` / `add_share_store`（v6 只按会话 + 命名空间），插件拿到 `sessionId` 就能做同样的读写；参数校验与提示文本可以照抄工具描述。

**缺什么**：`SummarizationToolHandle` 的插件等价物（5.1 的 I4）。工具的可选参数（`id` / `offset` / `limit` / `opt` / `namespace`）由插件自己声明，不需要核心改动。

**收益与风险**：收益低（243 行；存储本身是核心状态必须保留）。风险也低。它的价值是当"工具插件化 + 摘要句柄"的试金石。

**结论**：可选，和 I4 一起做。

### 4.5 S5 会话三工具（`agentxx_agent_run` / `_cancel` / `_query`）

**现状**：`tools/subagent.cpp` 约 810 行，`AgentRunTool` / `AgentCancelTool` / `AgentQueryTool` 与 `SubAgentManagerTool`；`middlewares/subagent_manager.cpp` 76 行，按 `config.enableSubagent` 决定是否把三个工具注入模型。工具把请求发给 `AgentHost`（`events::RequestAgentRun` 经 `Topic::AgentService`）。`SubAgentManagerTool` 另注册 `service.subagent.execute`，供上下文压缩等内部路径使用（不面向模型）。

**现有接口**：

- 会话表的会话控制七项（文档里记作 v8 追加）：`run_agent_session` 的参数与 `RequestAgentRun` 字段一一对应（含 `agent_type` / `messages` / `tools_json` / `plugin_mount_json` / `working_directory` / `access_policy` / `language` 等）；`cancel_session` 与会话界面的取消一致；`query_session` 返回 `{sessionId, kind, agentType, state, running, queueSize, title, lastOutcome, lastError}`。
- 工具启动方式位：`asynchronous_only` 已有，对应 `agentxx_agent_run` 只能经 `agentxx_async_run` 启动。

**缺什么**：

- `query` 的 `opt=interrupt`（待处理中断列表）与 `opt=result`（最近一轮结果）在 `query_session` 里没有；`query_session` 只给 `lastOutcome` / `lastError`。待处理中断是一份当前值，改为广播 `agentxx.agent.interrupt.pending`（B8）；最近一轮结果由会话表补 `last_turn_result`（I6）。
- `agent_type` 的 enum 来自每个 agent 一份的 `AgentTypeRegistry`，插件读不到类型清单（`agentxx_agent_type` 只有注册 / 注销），改为广播 `agentxx.agent.types`（B10）。
- 三个工具的参数说明与提示词在 `prompt.cpp`（`agentxx_agent_run` 一族的 `depict` / `args`），插件可以自己写等价文本。
- 内部路径 `service.subagent.execute` 不走会话表：拆分时这部分（`SubAgentManagerTool`）要留在核心，或由核心自己的服务提供，否则上下文压缩会断。

**收益与风险**：约 900 行离开核心；但三个工具是模型默认的委派入口，"默认配置要挂上插件才有子代理工具"是一次可见的行为变化。`subagent.enable` 配置键随拆分删除（涉及 `config_loader.cpp` 的 `isKnownTopLevelKey`、`config.h` 的 `enableSubagent`、`config_map.h` 的 `kSubagentEnable`、`plugin_manager_runtime_config.cpp` 里 `mount_root` 配置的 `enableSubagent` 字段、`middlewares/subagent_manager.cpp`、客户端 `config_loader.h` / `main.cpp`、`config-keys.md` 与 `configuration.md`），是否注入模型由插件是否挂载决定，默认配置样例里加上这个插件。另外工具走 `agentxx_async_run` 后台任务与 `service.subagent` 的中断注入路径，拆分后行为要逐条回归。

**结论**：第二梯队。前置是 5.1 的 I6（最近一轮结果）与广播 B8（待处理中断）、B10（agent 类型清单）。

### 4.6 S6 上下文压缩

**现状**：`middlewares/summarization.cpp` 1373 行。职责分两半：

- 调度：token 统计、75% 阈值触发、去重与清理（`SummarizationToolHandle`）、thinking 清理、多模态降级、写回会话、提示消息（`TipData::running` 与结果文本）、失败计数与硬截断回退、冷却判断、手动压缩、同会话互斥、压缩后标记提示词来源脏。
- 摘要生成：派生一次性子代理（经 `service.subagent.execute`），只产出摘要文本。

**现有接口**：取值型功能埋点 `agentxx.agent.context.summarize`（摘要文本）与 `agentxx.agent.context.countTokens`；核心实现与插件实现共用一条取值链，插件登记实现行后先取插件结果（`feature.h`：插件层 priority 默认 0，核心实现 1000）。

**结论**：整体拆分不现实——调度与 `Session` 的写回、提示行、统计键、冷却键、子代理中断路径绑在一起，拆出去后核心仍要留一份等价的调度（否则压缩不可用）。能做的是：

- 摘要实现走插件（接口已有，插件写一个 `providePoint("agentxx.agent.context.summarize")` 即可替换）；
- 再补一个取值点 `agentxx.agent.context.prune`（压缩前的清理决策：返回要丢弃或改写的消息位置），让插件参与清理策略；
- 中间件注册能力（5.1 的 I11）是长期方向，但不为本项先做。

### 4.7 S7 LLM Provider

**现状**：`protocol/openai_provider.cpp` 2306 行、`anthropic_provider.cpp` 613 行，共用 `provider_common.h` / `provider_http.h`；`ModelProviderRegistry::createProvider` 按 `ModelConfig` 的 api 类型选择实现。模型清单来自配置与运行期 `model.add`（控制面命令，`Local`）。

**现有接口**：`agentxx_agent_model` 只有 `get_config`。`model.list` / `model.select` 插件可用 `call_command` 调（`RemoteSafe`），`model.add` / `model.remove` 是 `Local`，插件调不了。

**缺什么**：provider 注册（新表或 `agentxx_agent_model` 表尾：`register_provider_type(type, create回调)`）、模型增删、模型清单与当前模型的变更通知（广播，见 5.3）。

**收益与风险**：收益是第三方模型接入不用改核心；风险是 provider 与核心约定绑得很深（重试统一规则、缓存断点、SSE 收尾宽限、语义空闲看门狗，见 `index.md` 架构第 8 节），把内置 provider 拆出去会让这些约定跨边界。所以只补扩展位，内置实现不拆。

### 4.8 S8 MCP 客户端

**现状**：`protocol/mcp_client.{h,cpp}` 约 2320 行，支持 HTTP SSE 与 stdio 传输、多版本协商（2024-11-05 到 2026-07-28）、`initialize` / `discover` / `listTools` / 工具调用、订阅通知；`McpClientTool` 继承 `XXToolBase` 进 `ToolRegistry`。`agent/lib/src/agent/code_agent.cpp` 在 `init` 里按 `config->mcpServerUrls` 逐个连接、列工具、建工具；失败计入组件信息。插件也能经 `agentxx_agent_resources` 的 `register_mcp_server` 加 MCP 服务（走 `resource_applier.cpp`）。MCP 工具目前没有声明权限（未声明的工具不参与权限判定）。

**依赖与缺口**：

- **流式 HTTP**：MCP 的旧版传输是 SSE（长连接、逐事件读），`agentxx_plugin_net` 的 `http.fetch` 是一次性取回正文，没有流式读取操作 → 见 5.1 的 I7。
- **动态工具**：MCP 工具在运行时批量产生，且 2026-07-28 有工具清单变化通知；插件工具的定义在注册时固定，没有"注册后更新定义"（I5），清单变化只能整批注销后再注册（同名注册会冲突，顺序要按先注销后注册）。
- **stdio 子进程**：插件可以自己 spawn（`agentxx_execute_command` 已这么做），前提是去掉 lib 的 `Boost::process` 依赖后各插件自带该依赖。
- **组件信息**：MCP 初始化失败要在 TUI 的 Failed 组件弹窗里看到（`appendComponentInfo.failedComponents`），插件没有接口写入 → I8。
- **摘要句柄**：MCP 工具的返回可能很长，现在靠 `AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY` 走核心的"整段卸载"；与内置工具一致的去重行为需要 I4。

**收益与风险**：收益高——lib 去掉 `Boost::process`（和 S1 一起），MCP 协议版本演进只改插件，未启用 MCP 的环境不加载这段代码。风险是协议实现的细节多（版本协商、两种传输、工具清单变化通知），拆分时要保证现有测试随实现走。

**结论**：第二梯队，前置 I7、I5、I4、I8。

### 4.9 S9 MCP 服务端 / S10 A2A / S11 ACP

**MCP 服务端**（`protocol/mcp_server.cpp` 1553 行）：HTTP 与 stdio 两种运行方式，调用方用 `addTool` / `addResource` / `addPrompt` 填处理函数，`runStdio` 直接读宿主 stdin。**产品里没有入口**，只有测试调用；控制面的 `POST /mcp` 是另一份精简实现（`control/mcp_bridge.cpp`，只做 `initialize` / `ping` / `tools/list` / `tools/call`，工具来自命令表）。`roadmap.md` 的 PRO-14 已经把它列为"以后要把入口与插件导出做出来"。

判断：它本来就没人用，搬进插件最合适（HTTP 面用 `agentxx_plugin_net` 的 `http.serve`，工具与命令用 `call_command` / 全量工具调用 I12）；stdio 面不适合插件。要保留"与主程序共用端口"，需要新的宿主 HTTP 挂载接口（I13），否则插件另开端口。

**A2A 服务端**（`a2a_server.cpp` 1022 行）：同样只有测试调用，无产品入口。客户端（`a2a_client.cpp` 171 行）被 `HostMessaging` 用来给远程 agent 发消息（`registerRemoteAgent`），属于跨 agent 消息路径。

判断：服务端可按插件重写（JSON-RPC over HTTP + 会话表）；客户端留在核心。前置是 I7（HTTP 服务）与会话事件订阅（I14），否则插件拿不到这轮什么时候跑完。

**ACP 服务端**（`acp_server.cpp` 848 行）：`agentxx acp` 运行形态，读写进程 stdin/stdout（`StdioAcpServer`），并在 `session/new` 里调用 `AgentContext::setSessionWorkDir` 注入客户端给的 cwd。

判断：插件拿不到宿主进程的 stdin/stdout，不拆。为了它加"宿主 stdio 服务"接口与收益不相称。

### 4.10 S12 控制面

**现状**：`agent/lib/src/control/` 33 个文件 8657 行，`include/agentxx/control/` 24 个头 1783 行：

- 命令表：`command_registry` / `command_router` / `command`，45 条内置命令（`builtin_commands.cpp`），实现分布在 `commands_app.cpp` / `commands_session.cpp` / `commands_lan.cpp` / `commands_common.cpp`。
- HTTP 面：`control_http` / `control_routes` / `control_auth` / `control_stream`，自描述与帮助 `cli_description` / `help_text` / `info`。
- MCP 桥：`mcp_bridge.cpp`。
- 深链接与系统链接注册：`deeplink.cpp`、`uri_scheme.cpp`。
- 进程身份与注册文件：`identity.cpp`、`device_table.cpp`、`peer_store.cpp`。
- 局域网发现：`discovery.cpp`、`mdns.cpp`、`net_peer.cpp`。
- 插件命令端口：`plugin_control_port.cpp`（把插件命令接进命令表）。

它直接调用 `HostEndpoint` / `AgentEndpoint` / `SessionRuntime` 的服务方法（`listSessions` / `submitUserInput` / `waitTurnResult` / `compactContext` / `cancelTurn` / `respondInterrupt` / `selectModel` / `addModel` / `setAccessPolicy` …），并用 `AgentHost::setControlPlane` 挂在 host 上。插件没有这些对象。

**哪些部分可能拆**：

- **单个命令组**可以移到插件命令（`agentxx_agent_control` 的 `register_command`）。例如 `lan.*`（`commands_lan.cpp` 378 行 + `commands_lan.cpp` 依赖的发现 / 设备 / 令牌存储）。前置：插件需要 mDNS / 组播发现能力（`plugin_net` 只有 UDP / TCP / HTTP，没有组播与 mDNS 封装，I15），并且 `lan.token.*` / `lan.peers.*` 是 `Local` 命令，插件来源不算本机（`allowPluginLocal` 或新安全级要定）。
- **MCP 桥**（`mcp_bridge.cpp` 269 行）本质上只是"命令表 → MCP 工具"的翻译，`app.commands`（插件可调）能拿到命令清单，`call_command` 能调命令。它可以做成一个插件（HTTP 服务 + tools）。限制是它要和主程序共用一个 HTTP 端口 —— 插件只能另开端口，需要 I13（往主程序 HTTP 服务挂路由）。
- **深链接与链接注册**是进程级（要写系统注册表、接收进程再转发），不适合插件。

**结论**：控制面保留核心。原因：它与端点、进程身份、HTTP 监听共用实现；拆出去会遇到"两个 HTTP 端口"和"插件来源不算本机"两个语义问题。以后可单独评估 `lan.*` 或 MCP 桥。

### 4.11 S13 进化训练

**现状**：`agent/lib/src/agent/training.cpp` 1543 行，`client/src/train/train.cpp` 269 行。`EvolutionTrainingAgent` 直接构造 `BaseAgent` / `CodeAgent`（评分器、训练代理、优化器），跑代循环、评估、变异、分数平滑、存档与备份轮转。`agentxx train` 是一个独立运行形态。

**为什么不合适**：`runtime2` 的 `mount_root` 每次只给一份 `AgentConfig`，训练每代都要换系统提示词，只能反复建根（进程内根上限 8，`AgentHost::Config::maxRoots`）；训练还要直接读模型输出文本、控制会话清理（`promptSources->dropSession`）。这些与"插件驱动根"的设计不合。

**结论**：不拆。要瘦身的话方向是拆成独立程序或示例，不是插件。

### 4.12 S14 诊断 / 加载快照 / 关键指标

**现状**：`diagnostics.cpp` 500 行（`--dump-diagnostics` 的诊断包，含 metrics / event hub / verify checks / http pool / assembly / session / background tasks / plugins / plugin mounts / session store roots / 日志尾）、`assembly_snapshot.cpp` 964 行（启动加载快照与 `--dump-config`）、`util/observability.cpp` 370 行（关键指标）。

**为什么不合适**：三份输出都在读核心内部状态（会话存储、事件中心、插件管理器、HTTP 连接池、受检计数、日志环）。要交给插件就得先把这些状态做成接口，成本高于收益。

**可选方向**：在诊断包里加一段"插件提供的文本"，即新增一个取值型功能埋点 `agentxx.agent.diagnostics.section`（入参 `{agentId}`，实现行返回若干行文本），核心拼诊断包时向插件要。列在第 5 节的可选清单里。

### 4.13 S15 客户端更新检查 / S16 客户端弹窗

**S15 更新检查**：`client/src/update_check.cpp` 179 行（GitHub Release 查询 + 版本比较），界面部分在 `agent_tui_update.cpp` 176 行与 `overlays_update_notice.cpp` 109 行，设置项 `tui.checkUpdateOnStartup` 在 TUI 设置里。可以用客户端插件 + `agentxx_plugin_net` 的 `http.fetch` 重写，缺的是"客户端设置项注册"（插件无法往 TUI 设置弹窗加条目）与版本信息（可用 `app.info` 命令或自带的编译期版本）。收益低，放到最后做；做的话先补"客户端设置项注册"这条通用接口。

**S16 客户端弹窗与请求面**：会话选择、模型选择、上下文、待发队列、重命名等弹窗在 `components/overlays_*.cpp`，它们发 Wire 请求（`requestSessionListPage` / `requestSelectModel` / `requestCancel` 等）。`agentxx_client_session` 只有 `get_client_state` / `send_user_input` / `request_cancel`。结论是不拆：这些是主要交互，也是 `TUIState` 的直接视图。若以后要让插件做类似界面，先补客户端请求面（`request_session_list` / `request_focus_session` / `request_select_model` / `request_list_dir` / `request_view_messages_page` 等），那是另一件事。

## 5. 本体要补的接口、能力、广播与功能埋点

下面每项都写：编号、位置、要做什么、为哪几个候选服务、改动规则。

### 5.0 本轮前提：不保留旧版本与旧插件兼容

agentxx 此前已有破坏性重构未发布，所以这一轮不保留旧表布局与旧插件的兼容，按下面五条做：

1. **接口表可以按需要改布局**：新成员加在表尾或合适的位置，`VERSION` 与 `MIN_VERSION` 重置为 1，`BASELINE_SIZE` 写 `sizeof(表)`；读取方不再用 `interfaceHas` 判断新成员。后续正式发布后再按 `plugins.md` §17 的只追加规则走；§17 补一句"未发布版本内允许重置 IID 与四件套"。
2. **两张带数字后缀的 IID 改回不带后缀的名字**：`agentxx_agent_session3` → `agentxx_agent_session`，`agentxx_agent_runtime2` → `agentxx_agent_runtime`。改动点：`plugin_api.h` 的两个 `AGENTXX_TABLE_ID` 宏与注释、`plugin_interface_meta.h`、`plugin_manager_vtable.cpp`、`plugin_vtable_runtime.cpp`、`agent_plugin_kit.h`、测试（`test_plugin_agent_runtime.cpp`、`test_plugin_host_mount.cpp`、`test_plugin_sdk.cpp`、`test_boundaries.cpp`）与文档（`plugins.md`、`events.md` 与英文对应章节）。`boundaries` 从宏解析表名，表数量不变（agent 侧 20 张、client 侧 17 张）。
3. **删除两个配置键**：`worktree.enable` 与 `subagent.enable`。涉及 `config_loader.cpp` 的 `isKnownTopLevelKey`、`agent/lib/include/agentxx/agent/config.h`（`enableWorktree` / `enableSubagent`）、`config_map.h`（`kWorktreeEnable` / `kSubagentEnable`）、`config_loader_sections.cpp`、客户端 `config_loader.h`（`worktreeEnable` / `enableSubagent`）与 `main.cpp` 的赋值、`assembly_snapshot.cpp` 的 `features[...]`、`plugin_manager_runtime_config.cpp` 里 `mount_root` 配置的 `enableSubagent` 字段、`middlewares/subagent_manager.cpp`、`config-keys.md` 与 `configuration.md`，以及相关测试（`test_config_keys.cpp`、`test_config_loader.cpp`、`test_assembly_snapshot.cpp`、`test_plugin_agent_runtime.cpp`、`test_plugin_example_*`）。旧 yaml 里残留的这两个键走现有的"未知顶层键，忽略并警告"路径，不写专门的迁移提示。
4. **默认配置样例直接写插件条目**：`resource/release-src/agentxx-config.yaml` 的 `plugins.list`（已含文件系统、命令、系统、网络搜索、规划）追加拆出去的插件，根目录开发用的 `agentxx-config.yaml` 同步。
5. **跨边界的参数与结果统一成载荷结构体**：原来那一段字符串（约定 JSON）换成 `PluginxxPayloadView`（`meta` 一段 + `data[]` 多段原始字节）；工具结果的两段上报并进同一个结构体，`tool_result_frame.h` 那套两段帧去掉；集中一次改完，不保留旧形态。细节见 5.9。

广播与接口表的取舍见 5.7：一份当前值且要通知变化的改走广播，按会话分开、带参数或大载荷的读取仍走接口表。

### 5.1 要补的接口项（I1 ~ I16）

I1 ~ I16 是第 2.4 节缺口对应的编号，实施计划按编号引用。其中 I10 与 I16 本轮改成广播（5.3 的 B10、B11），这里只留一句说明。

**I1 写会话工作目录**（`agentxx_agent_session`）

- 成员：`set_session_work_dir(agent, session_id, work_dir)`，`work_dir` 空串 = 清除覆盖。
- 行为：等价 `AgentContext::setSessionWorkDir`（线程安全的会话级覆写，优先级低于 worktree 绑定、高于 agent 级 `work_dir`）；同时在会话库 `meta` 表写一条 `work_dir`，会话重新加载时恢复（现在 ACP 注入的 cwd 只存在内存）。S1 拆出去后，worktree 不再用核心的绑定字段，改走这条覆写。
- 服务：S1；同时补上 ACP 会话重启后工作目录丢失的问题。
- 风险：`getSessionWorkDir` 的优先级（绑定 > 覆写 > 配置）不能变；会话回收 / 删除时要清掉这条 meta。
- 同一次把这张表的 IID 从 `agentxx_agent_session3` 改回 `agentxx_agent_session`，四件套重置（见 5.0）。

**I2 会话文件系统隔离边界**（`agentxx_agent_permission`）

- 成员：`set_session_isolation(agent, session_id, isolation_json)` 与 `clear_session_isolation(agent, session_id)`；`isolation_json` = `{"allow_path":"…","deny_write_path":"…"}`，对应 `SessionFsIsolation`。
- 行为：写进权限组的 `setSessionIsolation`（判定仍在核心：主检出子树写拒绝、`allowPath` 子树例外、优先于规则表与授权策略）；会话移除时随权限组一起清掉。
- 服务：S1。缺了它，插件只能做"路径重写"，做不到"主检出写拒绝"这一层安全约束。

**I3 提示词段落来源**（`agentxx_agent_prompt`；文档 §8.2 的"第二期留位"）

- 成员（定稿，表回调）：`register_prompt_source(agent, spec_json)` / `unregister_prompt_source(agent, key)` / `request_prompt_refresh(agent, session_id, reason)`；`spec_json` = `{key, order, slot: stable|dynamic, per_session, refresh_on_compaction, timeout_ms}`，另加一个文本生成回调（与工具注册同构：宿主给 notify，插件异步交回载荷结构体，`data[0]` 是段落文本、`meta` 是段落属性；没有意见 = 空 `data`，失败 = `FAILED`，见 5.9）。
- 行为：沿用 `PromptSourceRegistry` 的三条约定（不监听文件、不轮询、唯一刷新入口在 model call 开始）；归属按挂载记录，禁用 / 卸载自动撤销；刷新失败保留旧文本并计数；`per_session` 的文本随 `dropSession` 释放。回调在插件执行线程跑，`ensureFresh` 在 io 线程用协程等完成通知，不阻塞 io 线程。
- 服务：S2、S3；以后任何需要往 system 消息加按会话段的插件都靠它。
- 原方案 B（取值点 `agentxx.agent.prompt.section`）不做，5.2 与 5.4 里已删掉。

**I4 工具的摘要句柄**（`AgentxxPluginToolSpec` 表尾追加字段）

- 字段：`summarize` 回调（`void*(*…)(user_data, args_json, session_id, old_result, new_result, notify, error_out)` 一类）+ 一个 flag `AGENTXX_PLUGIN_TOOL_FLAG_SUMMARIZE_HANDLE`，对应内置的 `SummarizationToolHandle`（同一 `tool_calls` 链内的重复调用截断旧结果）。
- 行为：`SummarizationMiddleware` 在建消息摘要时按工具名查询句柄（现在是 `base_agent.cpp` 从 `XXToolBase::createSummarizationToolHandle` 收集）；插件工具的句柄走同一份收集逻辑。
- 服务：S4（`agentxx_share_store`）、S8（MCP 工具），也避免"插件工具只能整段卸载"这一处能力缺口。

**I5 注册后更新工具定义**（`agentxx_agent_tools`）

- 成员：`update_tool(agent, spec)`，要求同名且属本插件；可改 `description` / `parameters_json` / `flags`。
- 行为：更新后下一次模型请求重建工具定义；已注册的权限声明保持（工具名不变）；调用方正在执行的调用不受影响。
- 服务：S8（MCP 工具清单变化）、S5（`agent_type` enum 变化时 `agentxx_agent_run` 的参数说明变化）。

**I6 会话查询补齐**（`agentxx_agent_session`，与 I1 同一次）

- 成员：`last_turn_result(session_id)`（返回 `{content, canceled, interrupted, error}`）。
- 行为：与 `agentxx_agent_query` 命令的 `opt=result` 同一份数据，避免插件自己拼。
- 服务：S5、S10（A2A 服务端把一轮结果回给调用方）。
- 待处理中断不加表成员，改为广播 `agentxx.agent.interrupt.pending`（B8）。

**I7 流式 HTTP**（`agentxx_plugin_net`，op 与事件扩展，不是表成员）

- 操作：`http.stream`（或 `http.fetch` 增加 `stream: true`），完成前在 `plugin.<插件 id>.net` 频道推 `http.chunk`（`meta` 带 `requestId`，块内容放 `data[0]`，见 5.9）与 `http.end`（`meta` 带状态、headers、`ok`）；`netCancel` 可中断。
- 服务：S8（MCP 旧版 SSE 传输）、S12 的 MCP 桥插件（如果以后做）、任何要读 LLM 流式响应的插件。
- 说明：这是 `plugin_net` 的行为扩展，与接口表版本无关；需要同时在 `utilxx::NetHub` 上加流式入队能力。

**I8 组件信息上报**（新表 `agentxx_agent_components`，或 `agentxx_agent_mount` 表尾追加）

- 成员：`report_component(kind, name, ok, detail_json)` / `remove_component(kind, name, owner)`；`kind` 取 `skill|memory|mcp|prompt|other`。
- 行为：写进 `AgentContext::appendComponentInfo`（失败的进 Failed 组，成功的进 Append 组），`owner` 为插件实例名，卸载 / 禁用自动撤销。
- 服务：S8（MCP 服务连接失败要在 TUI 的 Failed 组件弹窗里看得到）；S2/S3 可选（技能 / 记忆清单如果由插件自己报则用得上）。

**I9 会话元数据读写**（`agentxx_agent_session`，与 I1 同一次；可选）

- 成员：`get_session_meta(session_id, key)` / `set_session_meta(session_id, key, value)`，键带插件名前缀（`plugin.<插件名>.<键>`），写进会话库 `meta` 表，会话删除时一起清掉。
- 服务：S1（worktree 绑定跨重启保留；如果 I1 已经把 `work_dir` 写进 meta，这一项可以只留给其它插件），其它需要"按会话记一点状态"的插件（如 planning 之外的新插件）。

**I10 agent 类型清单**（改为广播 B10，不加表成员）

- `agentxx_agent_type` 保持只有注册 / 注销；类型清单走广播 `agentxx.agent.types`（5.3 的 B10），注册 / 注销时由核心发布。
- 服务：S5（工具 enum 与说明）、任何要给模型列可选模板的插件。

**I11 中间件注册（长期，暂不做）**

- 现状：插件不能装中间件，也不能在 toolcall / modelcall 前后插入处理。能用的只有图节点类型与七条通知点。
- 若要做，需要先定线程模型（插件执行线程与 io 线程的边界、取消与超时的传播）与可插入的位置清单（`agent_start` / `modelcall` / `toolcall` / `agent_end`），这是一个独立设计题目，不在本轮。
- 替代路线：把最需要的几处做成取值型功能埋点（见 5.4），插件只给值、不控制执行流。

**I12 调用任意已注册工具**（`agentxx_agent_tools`，与 I5 同一次）

- 成员：`call_agent_tool(agent, session_id, tool_name, args_json)`，可调内置 / 中间件 / 插件 / MCP 工具；走同一份参数自愈与权限询问，结果两段回报。
- 服务：S9（MCP 服务端插件把 agent 的工具暴露出去）、S10（A2A）、以及"插件想复用内置工具"的一般需求（如 `agentxx_filesystem_read`）。
- 说明：现有 `call_tool` 只查插件工具表（见 2.4 的代码依据）；控制命令 `tool.call` 是 `Local`，插件被拒。两个来源要合成一个入口，避免插件绕道命令表。

**I13 往主程序 HTTP 服务挂路由**（`agentxx_plugin_net`，可选）

- 能力：`http.mount({prefix, handler})`，把插件的处理器挂在控制面的同一个 HTTP 服务上（`/agent` 与 `/cli` 之外的新前缀）。
- 服务：S12 的 MCP 桥插件、任何要"同一个端口对外"的插件。
- 说明：没有它，插件只能用 `http.serve` 另开端口，对"同一个进程一个端口"的部署习惯是破坏。

**I14 根会话事件订阅**（广播方案，已定；见 5.3）

- 把会话状态、上下文统计、待处理中断、模型切换、工具清单变化发布成应用频道（B1、B4、B5、B8、B9），插件订阅即可；语义是"值变了"，与现有广播表一致。
- 逐 token 的增量文本不放进广播：更新太频、总量大，而广播只留一份当前值。需要增量文本的插件经 `agentxx_agent_runtime` 自己开通道（通道事件本来就带 `DELTA_TEXT`）；A2A 服务端插件订阅会话状态，等一轮结束后用 `last_turn_result`（I6）取结果，不做逐 token 转发。
- 表方案（`subscribe_session_events` 交回与通道事件同形的事件）不做。
- 服务：S10、插件做面板 / 网关。

**I15 局域网发现（组播 / mDNS）**（`agentxx_plugin_net`，可选）

- 内容：UDP 组播收发与 mDNS 报文收发（广播、探测、应答），配合插件命令（`agentxx_agent_control`）可以承接 `lan.*` 命令组与设备发现。
- 服务：S12 里的 `lan.*` 迁移；只补能力，不改主程序发现实现。
- 说明：控制面现在自己实现 `discovery.cpp` / `mdns.cpp`；在它搬出去之前，这一项只需要在设计上留位。

**I16 会话资源清单**（改为广播 B11，不加表成员）

- 内容：广播 `agentxx.agent.resources`（5.3 的 B11，载荷 `{skillDirs, memoryFiles, mcpServers}`，每项带 `owner` 与来源），在配置加载与资源登记 / 撤销（`register_skill_dir` / `register_memory_file` / `register_mcp_server`）时由核心发布。
- 为什么需要：`agentxx.config.get_config` 只返回 `dataDir` / `projectRoot` / `language` / 插件目录 / 平台（`plugin_manager_domain_services.cpp` 的 `configJson`），`agentxx_agent_model.get_config` 只返回模型配置；S2/S3 拆成插件后，插件要知道当前有哪些目录要读（包括别的插件经 `register_skill_dir` 临时加上的）。
- 服务：S2、S3。

### 5.2 应用能力 id（主程序声明，插件实现或调用）

现有应用声明的能力只有 `agentxx.system_usage`（`agentxx_system_monitor` 实现），保持不变。本轮不新增应用能力 id：原准备加的三项各有去处。

| 原提议 | 处理 |
|---|---|
| `agentxx.agent.host.info` | 改走广播 `agentxx.agent.host.info`（B12）：一份当前值，插件订阅或读缓存即可 |
| `agentxx.agent.context.prune` | 取值型功能埋点，见 5.4；它本身就是"应用声明的能力 + 插件实现行"，不在这里重复列 |
| `agentxx.agent.prompt.section` | 取消（I3 采用表回调） |

说明：应用声明的能力 id 由 `agentxx_capability_ids.h` 与 `agentxx_point_ids.h` 统一登记（源文件 `agent/schema/ids.def.json`）；能力是通用机制（一张通用表 `agentxx.capabilities`），不是每类能力一张表，详见 5.8。

### 5.3 广播频道（应用声明，插件订阅）

现有频道：`agentxx.agent.round.start`、`agentxx.protect.event.async.done`、`agentxx.agent.host.client_attached`、客户端侧若干、七条通知型功能埋点频道。缺的是"主程序有、界面拿得到、插件拿不到"的状态。建议补下面这些（编号 B1 ~ B13）：

| 编号 | 频道 | 缓存 | 载荷 | 用途 |
|---|---|---|---|---|
| B1 | `agentxx.agent.session.state` | latest | `{sessionId, kind, state: running\|interrupted\|idle, queueSize}` | 插件不必轮询 `query_session`；面板、机器人、调度类插件都用得上 |
| B2 | `agentxx.agent.session.list_changed` | none | `{reason: created\|renamed\|removed}` | 会话列表变化 |
| B3 | `agentxx.agent.session.work_dir_changed` | none | `{sessionId, workDir, source}` | S1 拆分后界面与其它插件跟随工作目录变化 |
| B4 | `agentxx.agent.session.context_stats` | latest | `{sessionId, contextTokens, maxContextTokens, tps, usage}` | 界面已有这个推送（Wire `context_stats`），插件侧没有 |
| B5 | `agentxx.agent.session.model_changed` | latest | `{sessionId, model}` | 模型切换通知 |
| B6 | `agentxx.agent.permission.state` | latest | `{agentId, accessPolicy, sessionId?, sessionAccessPolicy?}` | 权限模式 / 授权策略变化（客户端已有 `permission_state`） |
| B7 | `agentxx.agent.model.list` | latest | 模型清单 JSON | 模型增删与清单变化 |
| B8 | `agentxx.agent.interrupt.pending` | latest | 待处理中断全量列表（与 Wire `pending_interrupts` 同形） | 插件做审阅 / 转发 / 授权界面 |
| B9 | `agentxx.agent.tool.list_changed` | none | `{count, added[], removed[]}` | 工具注册变化（插件动态注册工具时其它插件可感知） |
| B10 | `agentxx.agent.types` | latest | `{types: [{name, depict, systemPrompt}]}` | agent 类型清单（原 I10）；`agentxx_agent_type` 注册 / 注销时发布 |
| B11 | `agentxx.agent.resources` | latest | `{skillDirs, memoryFiles, mcpServers}`，每项带 `owner` 与来源 | 资源清单（原 I16）；配置加载与资源登记 / 撤销时发布 |
| B12 | `agentxx.agent.host.info` | latest | `{version, commit, platform, runMode, runtimeId, agentId}` | 主程序信息（原 5.2 的 `agentxx.agent.host.info`）；更新检查、日志归属、网关的 `/info` |
| B13 | `agentxx.agent.language` | latest | `{language}` | 当前语言，插件生成文本时用；可选 |

使用上的两点约定：

- **按会话各一份的值**（B1、B4、B5）：一条频道只有一个缓存，多会话的变更会互相覆盖。插件订阅得到"哪个会话变了"，要拿某个会话的完整状态还是调会话表的 `query_session`，要拿全部会话调 `list_sessions`（详见 5.7）。
- **高频频道**：B4 上下文统计随每轮与流式更新，订阅时带 `options_json` 的 `intervalMs` 限频（订阅入参本来就支持 `{"intervalMs": 200, "mode": "delay|drop"}`）。

### 5.4 功能埋点

**新增取值型（能力面，插件登记实现行，核心保留默认实现）**

| 埋点 id | 入参 | 返回值 | 用途 |
|---|---|---|---|
| `agentxx.agent.context.prune` | `{agentId, sessionId, model, targetTokens, messages?}` | `{drop: [下标…], rewrite: [{index, text}…]}` | 压缩前的清理策略；没有实现按现状清理（S6） |
| `agentxx.agent.session.title` | `{agentId, sessionId, messages}` | `{title}` | 会话标题生成；现在的标题是首条消息的截断（`sessionTitlePreview`），插件可以用模型生成 |
| `agentxx.agent.tool.args_fix` | `{agentId, toolName, schema, args}` | `{args}` | 工具参数自愈（`util/tool_args_fix.cpp`），让项目按自己的模型习惯改 |
| `agentxx.agent.llm.request` | `{agentId, sessionId, model, headers?, body?}` | `{headers?, body?}` | 请求发出前的改写（代理、审计、补字段）；内置 provider 不拆，但请求内容可被插件改写 |
| `agentxx.agent.diagnostics.section` | `{agentId}` | `{lines: [...]}` | 诊断包追加一段插件文本（4.12 的可选方向） |

**新增通知型（只声明频道，插件订阅）**

| 埋点 id | 触发 | 载荷 |
|---|---|---|
| `agentxx.agent.notify.context.compact` | 压缩开始与结束 | `{agentId, sessionId, phase: start\|end, beforeTokens, afterTokens}` |
| `agentxx.agent.notify.permission` | 一次权限判定（或询问）有结论 | `{agentId, sessionId, toolName, decision, reason}` |
| `agentxx.agent.notify.session.start` / `.session.end` | agent 会话开始与结束（含派生会话） | `{agentId, sessionId, kind}` |
| `agentxx.agent.notify.model.switch` | 会话切换模型 | `{agentId, sessionId, model}` |

### 5.5 客户端侧补充

| 编号 | 位置 | 内容 | 服务 |
|---|---|---|---|
| C1 | 新表 `agentxx.client.settings`（或 `agentxx.client.self` 追加） | `register_setting(id, spec_json)` / `unregister_setting(id)`，把开关 / 选项加进 TUI 设置弹窗并持久化到 `global.db` | S15 更新检查；其它要开关的客户端插件 |
| C2 | `agentxx_client_session` 追加 | `request_session_list` / `request_session_focus` / `request_select_model` / `request_list_dir` / `request_view_messages_page` / `request_context` / `request_compact` / `request_rename_session`，结果经完成回调交回 | 若以后把会话 / 模型选择弹窗做成插件（S16） |
| C3 | 新表 `agentxx_client_hosttool`（或 `agentxx_client_session` 追加） | `register_host_tool(spec, executor)` / `unregister_host_tool(name)`，与线协议 `host_tool_register` 同一套结构 | TODOS 里的"客户端反向注入工具到 agent 端"；远端设备能力的客户端插件 |
| C4 | 广播 `agentxx.client.version` | 版本 / 提交 / 平台（latest，与 agent 侧 B12 同一份内容） | S15 更新检查不需要另调命令 |

### 5.6 明确不做

- 事件中心插件接口表（保持"广播表是插件通知面"的现状，文档已有取舍）；
- 为"读当前值"单独加表成员（先按 5.7 判断，合适就走广播）；
- 逐 token 流式文本放进广播（见 I14）；
- 中间件注册（I11 长期方向，不在本轮）；
- LLM provider 的内置实现外移（只留扩展位）；
- 客户端 markdown / 图表 / 组件渲染器的插件化（组件集合固定在 `cxx_pluginxx_ui` 与本端渲染器）；
- 宿主 stdio 服务（为 ACP 拆分而设，不做）。

### 5.7 广播与接口表的取舍

判据（五条都满足才适合改广播）：

1. 全局只有一份"当前值"，不是每个会话各一份；
2. 只关心最新值，错过中间变化没有影响；
3. 载荷小（几十到几百字节 JSON）；
4. 不需要参数，不需要区分"没有意见 / 空串 / 失败"这类三态，也不需要错误原因；
5. 读方可以异步拿到（订阅或读缓存），不需要"调用即得"的权威结果。

适合广播的：权限状态、模型清单与当前模型、语言、主程序信息、会话状态、上下文统计、待处理中断、工具清单变化、agent 类型清单、资源清单、工作目录变化（B1 ~ B13）。

保留接口表查询的：

- **按会话各一份的值**：一条频道只有一个缓存，多会话会互相覆盖；这类值要么订阅变更通知再按会话调表成员读（如 `query_session`），要么读一次全量（`list_sessions`）；
- **带参数的读取**：`get_context_messages(session_id, offset, limit)`、`query_session`、分页、按 key 查 meta；
- **大载荷**：消息、提示词全文、graph JSON、模型配置；
- **需要权威结果与错误原因**：写入后要确认成功、要区分三态的读取；
- **写入类操作**：一律是表成员，广播只有读缓存与订阅。

注册"读取值变更"不需要新的表成员：广播表的 `subscribe_broadcast` 已经带 `pushOnSubscribe` / `coalesce` / `options_json`（限频）；通知型功能埋点（`agentxx.agent.notify.*`）本身就是应用声明的广播频道。

不放进广播的：逐 token 的流式文本（更新太频、总量大，广播只留一份当前值），仍走 `agentxx_agent_runtime` 的通道事件；会话消息与上下文仍走接口表读写。

本轮按本节调整的项（原提议 → 现在）：

| 原提议 | 现在 |
|---|---|
| I6 的 `list_pending_interrupts` 表成员 | 广播 B8；I6 只留 `last_turn_result` |
| I10 `agentxx_agent_type.list` 表成员 | 广播 B10 |
| I16 `agentxx_agent_resources.list_resources` 表成员 | 广播 B11 |
| 5.2 的 `agentxx.agent.host.info` 能力 | 广播 B12 |
| I14 的表方案 / 广播二选一 | 广播（B1、B4、B5、B8、B9），不做表方案 |

### 5.8 能力登记是通用机制（不是每个能力一个接口）

能力（capability）走一张通用表 `agentxx.capabilities`（`agent/third_party/cxx_pluginxx/include/pluginxx/api/tables.h`，当前 v10）：`register_capability` / `unregister_capability`（`_ex` 按作用域注销一条实现行）/ `invoke_capability` / `capability_info` / `list_capabilities`。能力 id 分三类，来源不同：

- **应用声明的能力**：写在 `agent/schema/ids.def.json`，生成 `agentxx_capability_ids.h`，由 `PluginManager` 的 `declareAppCapabilities()`（`plugin_manager_points.cpp`）声明；插件只能用 `providePointAsync` 一类接口登记实现行（调用 `register_capability`），自己声明应用 id 会被拒（`not_declared`）。取值型功能埋点就是这类能力行：插件层 priority 默认 0，核心实现 1000（`feature.h` 的取值链）。
- **插件自定义能力**：插件用短名登记，主程序按 `plugin.<插件 id>.<名字>` 补全（`pluginxx/host/id_rules.h`、`domain_services.h`）；登记时可声明 `impls: one|many`、`merge`、`phases`、`priority`、`timeoutMs`、`scope`（`example_feature` 插件是样板：第一次 `providePoint` 就顺带声明了它）。
- **通知型功能埋点**：不是能力，是应用声明的广播频道（`agentxx_broadcast_ids.h`），插件订阅即可。

所以"插件注册能力实现"与"插件声明自定义能力"各只有一条通用接口，不为每类能力新开接口表；只有业务接口是"一类业务一张表"（tools / control / permission / session / model / prompt / resources / graph / type / mount / runtime）。也正因如此，本轮新增的读值优先看广播（5.7），需要扩展位时才用能力。

### 5.9 跨边界载荷结构体（`PluginxxPayloadView`：`meta` + `data[]`）

**现状**：跨边界的调用参数、结果、事件载荷与完成回调都用一段 `PluginxxStringView`（`abi.h` 的 `PluginxxOperatorNotify.done(host_ud, status, payload)` 与 `PluginxxOperatorCallback(ud, status, payload)`；能力表的 `args_json`、广播表的 `payload_json`、自省成员的结果都是这一种），业务上约定这段字符串是 JSON。二进制只能 base64（`bodyBase64`、`dataBase64`）；工具结果为此单独开了两段（`AgentxxPluginToolNotify.done(status, result, payload)`），只有一段可用处再靠 `tool_result_frame.h` 拼两段帧。

**决定（2027-01-02，用户已确认）**：把这一段统一换成载荷结构体，`meta` 一段 + `data[]` 多段原始字节；集中一次改完（不保留旧形态，不做渐进），工具结果一起并进来。

结构定义（`pluginxx/api/abi.h`；沿用 `#pragma pack(push, 8)`，带 `struct_size`）：

```c
/// 一段附带名字的原始字节（借用视图，只在本次调用 / 回调期间有效）
typedef struct PluginxxDataView {
    PluginxxStringView name;  /* 可空；空 = 按下标约定 */
    PluginxxStringView bytes; /* 任意字节，不要求 UTF-8，不以 \0 结尾 */
} PluginxxDataView;

/// 跨边界载荷（借用视图）
typedef struct PluginxxPayloadView {
    uint32_t                  struct_size; /* sizeof(PluginxxPayloadView) */
    const PluginxxStringView* meta;        /* 可空 = 没有 meta */
    const PluginxxDataView*   data;
    uint32_t                  data_count;
} PluginxxPayloadView;
```

规则：

1. **全是借用视图**：入参与回调里的载荷只在本次调用 / 回调期间有效，要留就自己拷贝；只有出参 `error_out` 保持 `PluginxxString`（宿主堆分配、显式释放）。
2. **`meta` 不限定格式，也不限大小**：格式由各接口自己约定（今天大多数是 JSON，因为能力链与若干表按 JSON 解析）；"简短信息放 `meta`、大块数据放 `data`"只是写接口时的建议，不是框架校验。
3. **`data` 每项带 `name`，不加 media type 字段**：类型信息放 `meta` 或由接口约定（`name` 可带扩展名）；同一次载荷里 `name` 唯一，顺序有意义；下标约定只在 `name` 为空时用。
4. **错误路径不变**：`error_out` 与 `FAILED` 的文本是单段文本，不套载荷结构体。
5. **能力链只合并 `meta`**：`meta` 仍按 JSON 的 `patch` / `disable` / `cancel` / `stop` / `drop` 合并（before 行改的是 `meta` 里的入参）；`data` 默认由 impl 行给出、原样传给调用方；after 行不能按 `name` 合并 `data`，要么不给、要么整段替换。
6. **广播不做频道限制**：`cache: latest` 与 `cache: none` 的频道都能带 `data`；框架不替调用方判断"值不值得缓存"。
7. **不设框架级大小限制**：各接口在文档里写建议值即可。
8. **声明 / 登记类参数保持原样**：`decl_json`、`spec_json`、`config_json` 一类是固定字段的登记信息，不是调用数据，仍是 JSON 文本或 C 结构。

改造点：

| 位置 | 改什么 |
|---|---|
| `pluginxx/api/abi.h` | 新增 `PluginxxDataView` / `PluginxxPayloadView`；`PluginxxOperatorNotify.done` 与 `PluginxxOperatorCallback` 的 `payload` 改 `const PluginxxPayloadView*`；`PluginxxCapabilityStartFunction` 的 `args_json` 改 `const PluginxxPayloadView* args` |
| `pluginxx/api/tables.h` | 通用表逐表改：`capabilities`（`invoke_capability` 入参与完成回调、`capability_info` / `list_capabilities` 的结果）、`broadcasts`（`publish_broadcast`、`subscribe_broadcast(_ex)` 的 handler、`read_broadcast`、`end_broadcast` 的 reason）、`scheduler` / `tasks` / `config` / `log` 等带完成回调的成员；`error_out` 不变 |
| `pluginxx/api/net.h` | `call` 的入参与完成回调结果、广播事件；去掉 `bodyBase64` / `dataBase64`，二进制走 `data[]`；`http.fetch` 的 `responseType` 保留（选文本还是字节） |
| `pluginxx/host/host_core.h` | 能力链（`onRowDone` / `mergeJsonPatch` / after 行的 `{args,result}` 包装）改用载荷结构体：只解析与合并 `meta`，`data` 原样传 |
| `pluginxx/host/broadcast_registry.h` | 频道当前值缓存与投递改成载荷结构体的一份拷贝（含 `data`） |
| `agentxx/plugin/api/plugin_api.h` | 工具：`AgentxxPluginToolNotify` / `AgentxxPluginToolCallback` 并进载荷结构体（`meta` = 元数据 JSON 如 `{"attachments":[…]}`，`data[0]` = 正文原文）；删 `done_text` / `done_frame`；`AgentxxPluginToolInvoke.args_json` 与其它业务表的 `args_json` / `payload_json` 形参逐表改 |
| `agentxx/plugin/tool_result_frame.h` | 删除（两段帧不再需要） |
| `agentxx/plugin/api/agent_plugin_kit.h`、`client_plugin_kit.h`、`pluginxx/kit/kit.h` | 适配层给出 C++ 形态（`meta` 串 + data 视图数组）；`capabilityAsync`、`providePointAsync`、`pointAnswer`、`toolBodyResultTo`、`NetRequest.bodyBase64` 跟着改 |
| 20 张 agent 表 + 17 张 client 表 | 逐表把调用载荷换成结构体；表数量与四件套不变（见 5.0） |
| 测试与文档 | `plugin_sdk`、`plugin_broadcast`、`plugin_net`、`plugin_agent_runtime`、`plugin_example_*`、`boundaries`；`docs/zh-cn/design/plugins.md` §8.0 操作约定、§8 各表说明、§22 网络表与 `docs/en` 对应章节 |

顺序：这一步放在第 0 步的最前面（plan 的 0.0），后面新加的 I1 / I2 / I3 / I4 成员直接用新结构体，不写两遍。

## 6. 不拆或暂缓的结论汇总

| 候选 | 结论 | 一句话理由 |
|---|---|---|
| 4.1 列出的核心模块 | 不拆 | 关掉就跑不起来，或直接维护会话内部状态 |
| S6 压缩 | 只替换摘要实现 | 调度与 `Session` 写回、提示行、统计与冷却键绑定；摘要已可经取值点交给插件 |
| S7 Provider | 只补接口 | 内置 provider 与重试、缓存断点、流式收尾约定绑得深 |
| S11 ACP 服务端 | 不拆 | 插件拿不到宿主进程 stdin/stdout |
| S12 控制面 | 保留核心 | 与端点、进程身份、HTTP 监听共用实现；`lan.*` 与 MCP 桥以后可单独评估 |
| S13 训练 | 不拆 | 每代要换系统提示词，与"插件挂根"的模型不合；要瘦身就做成独立程序 |
| S14 诊断 | 不拆 | 直接读核心内部状态；只加可选的插件文本段 |
| S16 客户端弹窗 | 不拆 | 主要交互；缺客户端请求面且改动大 |
| S4 share_store 工具 | 可选 | 收益低，作为范式试点 |

## 7. 实施顺序建议（摘要，详细步骤见 plan.md）

1. **第 0 步：接口地基**——先做四件前置（5.0）：跨边界载荷统一成 `PluginxxPayloadView`（5.9）、两张 IID 改回不带后缀（`agentxx_agent_session`、`agentxx_agent_runtime`）并重置四件套、删除 `worktree.enable` 与 `subagent.enable` 两个配置键、把 5.3 的 B1 ~ B13 广播加进 `ids.def.json`。然后是 I1 写工作目录、I2 会话隔离、I3 提示词段落来源（表回调）、I4 工具摘要句柄，外加 I9 会话 meta。这一步只加接口与测试，不改现有行为。
2. **第 1 步：拆 S1 worktree、S2 技能、S3 记忆**——三块合计约 2200 行离开核心；worktree 拆完后 lib 只剩 MCP 客户端一处 `Boost::process`；默认配置样例加上这几个插件。
3. **第 2 步：网络与工具扩展**——I7 流式 HTTP、I5 更新工具定义、I8 组件信息、I12 全部工具调用。
4. **第 3 步：拆 S8 MCP 客户端、S9 MCP 服务端（顺带给出入口）、S10 A2A 服务端**——lib 去掉 `Boost::process` 依赖，协议相关内容全部跟插件走。
5. **第 4 步：S5 会话三工具（需要 I6 与广播 B8、B10）**——这是模型默认委派入口，默认配置样例里要加上 `agentxx_agent_session`。
6. **可选项：S15 更新检查（先补 C1）、S4 share_store 工具、provider 扩展位（4.7）、诊断包插件段。**

原 I10（agent 类型清单）与 I16（资源清单）改为广播 B10、B11，不再有对应的表成员。

