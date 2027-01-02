# Agentxx 整体设计文档

> 相关文档: [plugins.md](plugins.md) (纯 C ABI 写法) · [ffi.md](ffi.md) (FFI 接口设计) · [tui.md](tui.md) (TUI 实现与架构) · [ui-layer.md](ui-layer.md) (界面描述层/适配/kit) · [agentxx-ui-kit.md](agentxx-ui-kit.md) (扩展 kit 生成物) · [benchmark.md](benchmark.md) (资源与性能基准) · [security.md](security.md) (安全责任与边界) · [control-plane.md](control-plane.md) (控制面: 命令行/HTTP/MCP) · [configuration.md](configuration.md) (配置与设置边界) · [config-keys.md](config-keys.md) (配置键目录, 生成物) · [wire-protocol-fields.md](wire-protocol-fields.md) (Wire 协议字段清单, 生成物) · [events.md](events.md) (事件中心与后台任务) · [implementation-notes.md](implementation-notes.md) (实现注意事项) · [writing-style.md](writing-style.md) (注释与文档写作规范) · [test-modules.md](test-modules.md) (测试模块清单, 生成物) · [roadmap.md](roadmap.md) (实施状态清单)

## 目录

- [概述](#概述)
- [功能效果](#功能效果)
    - [核心对话能力](#核心对话能力)
    - [工具调用 (ToolCall)](#工具调用-toolcall)
    - [Git Worktree 模式 (yaml `worktree.enable`, 默认关闭)](#git-worktree-模式-yaml-worktreeenable-默认关闭)
    - [中间件系统](#中间件系统)
    - [事件系统](#事件系统)
    - [多会话与并发](#多会话与并发)
    - [远程通信](#远程通信)
    - [协议支持](#协议支持)
    - [客户端 UI](#客户端-ui)
    - [训练系统](#训练系统)
    - [扩展能力](#扩展能力)
- [使用方法](#使用方法)
    - [编译](#编译)
    - [运行测试](#运行测试)
    - [配置文件](#配置文件)
    - [命令行使用](#命令行使用)
    - [JSONL 模式 (脚本驱动)](#jsonl-模式-脚本驱动)
    - [作为库使用](#作为库使用)
- [架构设计](#架构设计)
    - [整体架构](#整体架构)
    - [数据流](#数据流)
    - [核心设计模式](#核心设计模式)
    - [连接与重连机制](#连接与重连机制)
    - [内存占用与分配器调整](#内存占用与分配器调整)
- [代码结构](#代码结构)
    - [文件编码与换行](#文件编码与换行)
    - [关键依赖关系](#关键依赖关系)
- [附录 A: 核心数据模型 (conversation_types.h)](#附录-a-核心数据模型-conversation_typesh)
- [附录 B: 插件系统 v1 要点 (详见 plugins.md)](#附录-b-插件系统-v1-要点-详见-pluginsmd)
- [附录 C: 会话工作目录多源回退 (AgentContext::getSessionWorkDir)](#附录-c-会话工作目录多源回退-agentcontextgetsessionworkdir)

---

## 概述

Agentxx 是一个使用 C++23 实现的 AI Agent 框架，编译器启用 C++26/C17 标准。核心设计目标：

- **跨平台**: 支持 Linux x86_64 (含 WSL 扩展)、Windows 10+ x86_64、Android 5.0+
- **多形态编译**: 可编译为独立可执行程序、动态库、静态库，仅依赖基本系统库
- **高并发**: 单线程/多协程交错执行多会话，无需线程锁
- **分层解耦**: Client 负责 UI 渲染与用户交互，Agent (BaseAgent/CodeAgent) 负责会话运行、LLM API 调用、ToolCall 执行
- **多连接模式**: 支持 client+agent 同进程 (线程间 Channel 直连) 和 client 经 WebSocket 连接远程 agent server

---

## 功能效果

### 核心对话能力

- **多轮对话**: 支持完整的多轮对话管理，维护展示历史 (库里的历史按 append-only 追加, 会话内存只常驻尾部窗口) 和会话 LLM 上下文 (可压缩的调用上下文) 双消息集
  - **会话是 LLM 上下文的唯一权威**: 上下文以 typed 形式 (`std::vector<neograph::ChatMessage>`) 存在会话里, 带单调递增版本号 `messagesVersion`; Json 形态 (`Session::llmMessagesJson()`) 只在持久化 / `get_context` / 插件查询等边界按需惰性生成
  - **图状态不再持有上下文**: neograph 执行图里没有 `messages` 通道, `state.serialize()` (每 super-step checkpoint、VALUES 事件、插件 stateJson) 的载荷与上下文大小无关; 需要上下文内容或要改写上下文的插件经会话接口表 `agentxx_agent_session` (IID `agent_session3`) 的 `get_llm_messages` / `append_llm_messages` 一类成员读写, 图状态里的只读通道 `xx_messagesMeta` 只给条数/版本/末尾消息摘要
  - 上下文变更只经 `Session::appendMessages` / `replaceMessages` / `truncateMessages` 单一入口 (节点与中间件经 `agentxx/nodes/session_context.h` 的入口调用), 不再有"图状态写通道 + 轮末整体覆盖核对"的双份拷贝
  - ReAct 循环路由由 `llm` 节点按"本轮是否有 tool_calls"返回 `Command.goto_node` (tools / agent_end) 给出, 不再依赖读上下文的条件边; 节点级 `xx_autoRoute=false` 可关闭, 交由图定义/自定义路由节点接管
- **流式输出**: LLM 响应以增量 Delta 事件推送 (stream_begin / text_token / thinking_token / insert_message / update_message / stream_end + 界面状态类 turn_start / turn_end / node_start / node_end / gen_status)，每个 Delta 携带单调递增 seq 用于重放与同步; **展示历史的唯一写者是 agent**: 消息边界/正文归组/耗时/折叠默认值/id 全在 agent 端决定, 客户端只按 op 维护副本 (按 id 追加文本 / 整条 upsert / 丢弃流式项), 不再有归组与事后补齐的猜测逻辑; 提示行与中断表单行也由服务端写入并以 insert_message / update_message 下发, 客户端不造本地行 (见下文 "展示历史 (viewMessages) 与客户端副本")
- **多模型支持**: 运行时按会话 (sessionId) 动态切换模型，支持 OpenAI Chat Completions、Anthropic Messages、OpenAI Responses (Codex) 三种 Provider 协议
- **弱网下的请求稳定性**: LLM 请求走 `utilxx::HttpClient` 的 keep-alive 连接池; `connect_timeout` (yaml `model.list[].connect_timeout`, 默认 30 秒) 是 DNS + TCP + TLS 的**总预算**, 必须覆盖系统自己的 SYN 超时 (Windows 为 21 秒), 否则丢一个 SYN 就会被提前取消、解析出的其余地址一次也试不到; 建连失败的错误文本带 `stage=connect|tls` / `host` / 耗时 (不再只有一句本地化的 `已中止 I/O 操作`)。SSE 在应用层结束 (`[DONE]` / `message_stop` / `response.completed`) 后, HTTP 层在**后台**继续读到 chunked 终止块 (`RequestConfig::sseFinishGrace`, 默认 1 秒) 再把连接还回池, 请求本身立即返回; 收尾的两条硬规则: ① 读超时的计时器回调在**操作结束之后不再关连接** (否则会关掉已经还回池、甚至已被下一条请求借走的连接, 下一条请求立刻以 `bad_descriptor` 失败); ② 收尾没干净读完 (超时 / 读到一半出错) 的连接一律不还池。`bad_descriptor` 与 eof / connection reset 同属"连接已在本地失效、请求未发出", 复用它的请求会换新连接自动重试一次。池的空闲窗口 60 秒 (小于常见网关 keep-alive 的空闲超时)。域名解析结果进程内缓存 60 秒, 解析失败或超时时回退到上一次成功的地址。`--dump-diagnostics` 的 `## http pool` 段给出每个端点 active/idle/created/reused 与 DNS 缓存命中统计, 用来确认连接是否真的在复用。
- **上下文压缩**: SummarizationMiddleware 在上下文接近模型 token 上限时自动压缩历史消息，支持 toolcall 输出去重与截断; 压缩请求带上**当前完整上下文** (system + 全部消息) 与末尾压缩指令, 由压缩子代理决定哪些信息必须保留 (模板要求写清末尾要点: 进行中的动作、最近一次工具调用与其结果、下一步; 同时告知模型摘要提取完成后上下文重新充足, 摘要里不得保留旧会话的上下文状态 —— 占比、"上下文将满/不足" 一类旧结论), 压缩结果覆盖回 `[system] | [user 压缩指令] | [assistant 摘要]` —— **不再原样保留最近消息** (否则刚压完的上下文立刻被最近消息重新填满); 压缩请求中的 thinking 只保留最新一条 (旧轮 thinking 对续写没有价值, 加密 thinking 也无法按字符估算 token); 压缩完成后**立即**把压缩结果写回会话上下文并请求节流写入磁盘 (崩溃/被杀时不丢压缩结果, 重启后不会因上下文重新超限而反复压缩), 同一会话压缩互斥 (手动 Summy Context 与轮内自动压缩不并发), 压缩提示消息按挂起 id 复用 (中断续跑不产生重复提示), 提示带 `tip->running` 标记: 开始时置位 (界面在折叠标记处显示加载动画), 结果写回时清除; 结果写回时提示正文为 `Summarized LLM Context {旧}->{新}/{上限} · {耗时}`, 后面用空行分隔一段 `[Result]` —— 段内是本次压缩写回上下文的摘要正文 (只有真正做了 LLM 压缩才有, 硬截断兜底不追加); 空行分隔是为了 TUI 展开态按 markdown 渲染时 `[Result]` 单独成行 (相邻单换行会合并成空格); 失败与冷却处理: 压缩失败按轮内计数累积 (`graphDataKey_summarizationFailCount`), 连续失败 >= 2 次或 token 占用 >= 95% 上限时降级**硬截断** (按 token 预算丢弃最旧消息) 回退; "上次压缩后消息增长不足 2 条" 视为冷却期 (`graphDataKey_summarizationLastMsgCount`), 命中时本次不做任何改写 (不追加提示消息、不重写会话、不复位该计数 —— 复位会让再下一次触发升级成又一次真实压缩); 触发依据 `graphDataKey_LLMTokenUsage` 记的是"上一次**成功**调用回报的用量", 失败重试与中断恢复都不会刷新它, 而压缩换掉了整份请求载荷, 所以自动与手动压缩写完会话都把它改写为压缩后的 token 数 —— 不改写就会让同一轮的后续尝试继续按压缩前的旧值判断, 反复触发压缩; 手动压缩等待上限 5 分钟 (子代理卡住时不无限占用 io 线程, 超时走硬截断); 队列输入 (用户消息) 与 next-step/inject 注入输入单条达到 `userInputSummaryLimitLength` (默认 8K 字符, 0=关闭) 时原文经 share store 卸载, 上下文/请求里只留开头片段与取回提示 (提示里给的是句柄, 如 `input:3`, 模型用 `agentxx_share_store` 按句柄取回), 展示历史与轮次回显仍是完整原文 —— 与 toolcall 输出压缩共用同一套判定与提示格式 (见 `agentxx::util::offloadShareStoreIfOversized`)
- **思维链展示**: 支持 LLM 的 thinking/reasoning_content 流式输出与展示
- **节点级事件**: NodeStart/NodeEnd 事件标记 Graph 节点执行生命周期，便于 UI 展示进度

### 工具调用 (ToolCall)

丰富的工具集，按功能分类。编程基础类工具 (文件系统 / 命令执行 / 网络 /
知识检索 / 字符串 / 系统时间 / 规划写入) 已从 lib 内置实现拆分为**独立插件**
(同名同行为, 见 `agent/plugins/agentxx_*`)，经 yaml `plugin.list` 段配置加载，
或构建期经 `AGENTXX_PLUGIN_BUILTIN_LIST`
合并编译进 libagentxx (默认不内置)；lib 内仅保留 share_store / subagent / git_worktree /
event / async_* 及延迟加载加载 (`ToolSkillSearchSubAgentTask` 模板类, 当前未独立注册为 tool)：

| 分类 | 工具 | 说明 |
|------|------|------|
| **文件系统** | `agentxx_filesystem_list` | 列出文件/文件夹信息 (大小、类型、修改时间)，支持递归与 `path` 通配 (`*` / `?` / `[...]` / `**`：含通配符时展开模式并列出匹配条目本身，`recursive` 再逐层展开匹配到的目录) |
| | `agentxx_filesystem_read` | 按行读取文本文件，支持 `offset`/`limit`；单次调用输出上限 2000 行 / 256 KiB，超过直接报错，不截断；读大文件用分页或先 grep 定位 |
| | `agentxx_filesystem_write` | 创建/覆盖文本文件 |
| | `agentxx_filesystem_edit` | 精确字符串替换编辑文本文件 (一次性改多处: `edits` 数组按顺序生效, 每段只替换第一处匹配; 任一段匹配不到则整次调用不写盘; 某段 `old_str` 与 `new_str` 相同只在结果里给警告并跳过该段, 不当作错误) |
| | `agentxx_filesystem_glob` | 按 glob 模式搜索文件 (`type` 可按文件类型过滤，取值为字符串或字符串数组) |
| | `agentxx_filesystem_grep` | 按纯文本 (text_patterns) / 正则 (regex_patterns) 搜索文件内容 (可同时指定取并集)；`output_mode` 取 `files_with_matches` / `content` / `count` (count 只给命中文件数与命中总数) |
| | `agentxx_filesystem_move` | 移动/重命名文件或目录 (同文件系统内为移动，跨设备回退为复制后删源；目标已存在时需 `overwrite`) |
| | `agentxx_filesystem_copy` | 复制文件或目录 (目录递归复制；目标已存在时需 `overwrite`) |
| | `agentxx_filesystem_remove` | 删除文件或目录 (删除目录需显式 `recursive`) |
| **命令执行** | `agentxx_execute_bash_command` | 执行 Linux shell 命令，支持超时控制 (Linux/macOS)；插件启动时探测 python/node 可用性与版本并写入工具提示词 |
| | `agentxx_execute_windows_command` | 执行 Windows 命令，默认 PowerShell (插件启动时自动探测 pwsh/powershell 并注入可执行文件名与版本号到工具提示词)，未找到时回退 cmd.exe (Windows / WSL 下调用) |
| | `example_js_execute_command` | 通过 QuickJS 解释器执行 JavaScript 代码 (execute_bash_command 的 JS 等价物, 依赖插件 `agentxx_javascript_engine`) |
| **数学计算** | `agentxx_math_calculate` | 数学表达式解析与计算 (四则运算、幂、阶乘、位运算、比较逻辑、常量、三角/双曲/对数/组合排列等函数、隐式乘法) |
| **网络** | `agentxx_web_search` | 网络搜索 (DuckDuckGo / 模型搜索) |
| | `agentxx_web_fetch` | HTTP GET 获取网页内容：`format` = `markdown` (默认) 转 Markdown / `raw` 返回原文 |
| **知识检索** | `agentxx_rag_search` | 基于向量相似度的知识库语义搜索 |
| **代码分析** | `agentxx_codegraph_search` | 按名称搜索代码符号 |
| | `agentxx_codegraph_context` | 获取符号的定义、调用者、被调用者 |
| | `agentxx_codegraph_callers` / `agentxx_codegraph_callees` | 调用图正向/反向追踪 |
| | `agentxx_codegraph_path` | 查找两符号间的调用流程径 |
| | 实际注册 5 工具 (search/context/callers/callees/path; 日志 `loaded (6 tools)` 中的第 6 个是 client 侧 Info 段, 非 agent 工具); 仅当该插件经 yaml `plugin.list` 段配置加载且编译启用 `AGENTXX_ENABLE_PLUGIN_CODEGRAPH` 时注册 |
| **规划** | `agentxx_planning` | 两层任务规划 (Mermaid 状态图 + Todo List + 备忘录; 双端插件: 规划持久化到 `<插件数据目录>/plans/{thread}.json` (即 `{data_dir}/plugins/data/agentxx_planning/plans/`), 发布 `plugin.agentxx_planning.planning` 事件, client 侧经类型级工具渲染器 (实时+历史回溯) 与实时装饰+Info 段落渲染, 订阅 `agentxx.agent.host.client_attached` 做接入重发自愈) |
| **agent 会话** | `agentxx_agent_run` | 新建或在既有 agent 会话上跑一条 user 消息 (`agentSessionId` 空 = 新建, 非空 = 在该会话上继续, 内存里没有则从会话库加载); `agent_type` 选模板 (内置默认 `agentxx.agent_task`; 模板来自 `AgentTypeRegistry`, 内置/代码注册名 `agentxx.<名字>`, 插件注册名 `plugin.<插件名>.<名字>`); `attachments` 随消息带媒体附件 (文件路径或 URL, 最多 5 个); **只能经 `agentxx_async_run` 启动** (启动方式 `asynchronous_only`, 模型直接调用按失败结果交回); 会话由 `SessionRuntime` 驱动, 关注它的连接拿到同步与增量; 等包含这条消息的轮次跑完后返回结果, 会话有自己的会话库时末尾附 `[agent session: <id>]` (再传回 `agentSessionId` 续跑); 空闲超时与数量上限按 `AgentHost::Config::agentSessionIdleTimeout` / `maxAgentSessions` 回收 (默认 5 分钟 / 5 个) |
| | `agentxx_agent_cancel` | 取消 agent 会话当前正在跑的轮次 (只取消当前轮, 队列置为暂停不清空, 下一次 `run` 解除暂停) |
| | `agentxx_agent_query` | 查询 agent 会话 (`opt` = info / interrupt / result): 状态、待处理中断列表、最近一轮结果 |
| | `tool_skill_search` 逻辑 | 延迟加载工具/技能的搜索: `ToolSkillSearchSubAgentTask` 仅为 system prompt 模板 (当前未独立注册为 tool, 由 subagent 按需内联检索逻辑) |
| **数据** | `agentxx_share_store` | 文本寄存，节省上下文。条目标识是句柄 `命名空间:id` (`tool:` 手动存储 / `call:` 工具输出 / `input:` 用户与注入输入 / `event:` 事件值与后台任务结果), 各命名空间的 id 在同一会话里独立编号; 存储只属于会话 |
| **事件/后台** | `agentxx_async_emit` | 发布值 / 结束事件流 (`value` + `end`)；能不能发由事件创建时声明的发布者决定 |
| | `agentxx_async_run` | 把**一次工具调用**放后台跑 (`agentxx_agent_run` 也一样按普通工具提交; `synchronous_only` 的工具 (包括它自己) 不能放后台, 按参数错误拒), `notify` 默认 true，开启时结果自动插回上下文; `delayMs` 起跑延时、`queueTimeoutMs`/`runTimeoutMs` 排队与运行时限 (运行超时到点按取消收尾); 后台任务只有工具任务一种; 只在 `async_work.enable` 时注册 |
| | `agentxx_async_query` | 查本会话的后台任务 (`group` 六档 / `id` 单条, 含结果正文; 延时中的项开头 `*`) |
| | `agentxx_async_await` | 阻塞本轮等某条任务 (`timeoutMs` 默认 30s, 上限 5min) |
| | `agentxx_async_manager` | `opt`=`cancel` 取消任务, `opt`=`delay` 改起跑延时, `0` = 去掉; `id` 是 id 数组 |
| | `agentxx_string_html_to_markdown` | HTML 转 Markdown |
| | `agentxx_string_regexp` | 正则搜索/替换/移除 |
| **系统** | `agentxx_get_current_datetime` | 获取当前日期时间 |
| | `agentxx_get_system_core_info` | 获取 CPU (使用率/逻辑核数)/内存/GPU 使用率 (Windows/Linux/Android/macOS) |
| **UI 控制** | `agentxx_ui_control_keyboard_mouse` | Windows 键鼠控制 (仅 Windows, 由 `agentxx_computer_use` 插件提供, depends: screen_capture) |
| **屏幕捕获** | `agentxx_screen_capture` | 屏幕截图/流式捕获 (仅 Windows) |
| **音频流** | `agentxx_audio_stream` | 系统/程序/麦克风音频流捕获 (**全平台跳过构建**: WASAPI 实现未启用, 当前仅桩实现; 平台支持见 plugins.md) |
| **文本选择监听** | `agentxx_text_selection_monitor` | 系统级文本选择事件流 (仅 Windows UIAutomation) |
| **JS 执行** | `example_js_execute_command` | QuickJS 执行 JS 代码 (depends: `agentxx_javascript_engine` 的 `interpreter.js` 能力) |

工具特性：
- **自动压缩**: 工具输出超过阈值 (`toolcallSummaryLimitOutputLength`, 默认 2K) 且该 tool 启用 `autoSummaryOutput` 时压缩摘要 (经 share_store 卸载原文); 自带分页参数的工具不启用 (例如 `agentxx_filesystem_read` 的 `offset`/`limit`: 读多少行由调用方决定, 结果原样返回); 自带裁剪的工具也不启用 (命令执行类按 stdout/stderr 分别裁剪到 30k 字符, 保留 `[ExitCode]`/`[StdOut]`/`[StdErr]` 三段结构)
- **延迟加载**: 插件工具按需注册；`XXToolBase::canDelayLoad` 标记可延迟工具 (默认 true), 初始仅名称注入 system prompt
- **名字兼容**: 模型给出的工具名先精确匹配, 未命中时忽略大小写找唯一一个 (`Read_File` 能找到 `read_file`; 工具名只忽略大小写, 不忽略下划线; 只差大小写的两个名字同时存在时不猜, 按未找到处理)。查找经 `agentxx::util::findByNameIgnoreCase`, 覆盖 `ToolRegistry` (`find`/`contains`/`parametersOf`)、`ToolcallWrapNode` 的静态工具列表与 `AgentContext::builtinToolIndex` (前台调用、后台工具任务、控制面 `tool.call`); 解析出执行体后结果消息与工具事件的 `tool_name` 用工具自己的写法。注册时只差大小写的名字直接拒绝, 避免查找出现歧义
- **参数自愈**: `agentxx::util::autoFixToolArgsTypes` 按 JSON Schema 自动修正参数名与类型, 提高模型兼容性。参数名忽略大小写与下划线: 声明 `delayMs`/`TIMEOUT`/`target_ARGS` 而传入 `delayms`/`timeout`/`targetArgs` 时改成声明写法 (只在声明名未精确传入、且比较写法唯一命中一个传入键时改; 只改 schema 顶层的 `properties`, 执行层注入的 `sessionId`/`tool_call_id` 不参与)。类型改正: string↔数组/数值/布尔互转, 单对象↔对象数组, 枚举大小写。数值收紧: 字符串必须是**整串**数值才转 (`"100 lines"` 不转), 小数写法与浮点值按“相近整数”取整 (与向上取整相差不超过 1e-6 时向上取整, 否则向下取整: `3.7` → 3、`4.999999999` → 5、`-3.7` → -4); 布尔字符串忽略首尾空白与大小写, `true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` 为真、`false`/`no`/`n`/`off`/`disable`/`disabled`/`0` 为假 (其它文本保持原样)。**凡是把参数交给工具的地方都走这一份实现**: 前台工具调用 (`ToolcallWrapNode::autoFixArgsType` 在工具拿到参数前)、后台跑的工具任务 (`AsyncWorkManager` 在任务提交后、执行前)、控制面 `tool.call`; 展示历史里的工具行参数文本 (实时写入 / 历史加载 / 分页读取) 也按同一规则自愈 —— 内置工具与插件工具一视同仁, 特化渲染器与展开体看到的参数名与形态就是工具实际收到的, 渲染器不需要再写兼容分支 (schema 取自工具自己的定义; 展示侧经 `ToolRegistry::parametersOf`: 静态工具登记表 + 插件工具定义)
- **重复调用检查**: 启用检查的 tool 在同一 llm↔tool 链内连续同名同参调用达阈值 (`toolcallRepeatCheckThreshold`, 默认 5, 0=禁用) 时经中断询问通道让用户确认，防止模型陷入死循环；重置轮次时自愈。内置工具用构造参数 `XXToolBase::repeatCallCheck` 开启；插件工具用注册 flags `AGENTXX_PLUGIN_TOOL_FLAG_REPEAT_CALL_CHECK` 开启 (默认关闭；当前 `agentxx_filesystem` 的 read/list/glob/grep/write、`agentxx_planning`、`agentxx_string_html_to_markdown`、`agentxx_get_current_datetime` 已开启)
- **受限并行执行**: 同一条 assistant 消息声明的多个 tool_call 拆成三段执行 ——
  prepare (参数修正 + 权限 + 重复确认) 与 finalize (结果定稿) 按声明顺序串行，
  run (执行体) 只对**显式声明并行安全**的工具并发 (内置工具 `XXToolBase::supportsParallel`，
  插件工具注册 flags `AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE`；文件读/list/glob/grep 已声明)。
  未声明的工具保持独占并形成顺序屏障 (写文件、命令执行、交互询问仍严格按声明顺序)；
  并发上限 `AgentConfig::toolParallelMaxConcurrency` (默认 4，夹到 [1, 32])；
  结果始终按原始 `tool_call_id` 顺序写回，完成顺序不影响提交顺序；取消时已完成结果保留、
  未完成的补 `[Canceled]` 占位
- **去重机制**: 文件读写等工具支持 SummarizationToolHandle，重复调用时截断旧结果
- **上下文修复优化**: `ModelCallWrapNode::repairMessages` 在调用 LLM 前自动检查和修复上下文结构，包括合并连续同角色消息、规范化 tool_call 与 tool_result 配对；同时采用按需验证与最小拷贝优化，显著降低深轮次对话的开销
- **事件驱动取消**: 命令执行等重型工具接入插件开发框架通用设施 `CancelRegistry`，支持跨线程排他防悬挂锁与即时回调通知，在 Windows 与 Linux/POSIX 下毫秒级即时终止子进程组与管道，而非单纯依赖休眠轮询
- **MCP 扩展与容错**: 通过 MCP Client 连接外部 MCP Server，动态注册远程工具 (支持 HTTP SSE 和 stdio 传输, 命名空间前缀隔离, 工具调用整体超时默认 120s — 可由 yaml `mcp.list[].timeout` 配置; 内部固定超时: 单请求 60s / 初始化 10s)；初始化失败的组件统一记录于 `appendComponentInfo.failedComponents`，供 UI 集中查看和统计

### Git Worktree 模式 (yaml `worktree.enable`, 默认关闭)

开启后注册 `agentxx_git_worktree` 工具 (`agentxx::tools::GitWorktreeTool`) 。设计目标: 同一仓库
目录启动的多个 agent 会话各自在独立 worktree 内开发, 代码修改互不影响
(参考 Claude Code `--worktree` / `EnterWorktree` 的分层约束设计)。

- **工具操作**: `create` (创建+绑定) / `info` (列表+当前绑定) / `status`
  (未提交变更与未合并提交摘要) / `remove` (删除; 默认保留策略下唯一删除入口)
- **创建即绑定**: create 成功即写入 `WorktreeBinding` (`session_meta.h`)
  (`{repoRoot}/.agentxx/agent/worktrees/{name}`, 分支 `agentxx/wt-{name}`,
  基于 base_ref 参数默认当前 HEAD), 该会话后续所有相对路径解析基准、
  命令执行子进程初始目录自动切换到 worktree —— 正确行为是平台默认行为而非依赖模型自觉;
  同时向 `.git/info/exclude` 追加 `.agentxx/` (本地生效不污染 tracked 文件)
- **权限隔离边界** (代码级约束): 绑定时向 PermissionMiddleware 注册每会话隔离
  (`SessionFsIsolation`): 主检出子树写操作 DENY (读不受限), 隔离优先于白名单/
  模式默认规则; worktree 子树 (`allowPath`) 是该约束的例外 —— worktree 位于主检出
  `.agentxx/agent/worktrees/` 内, 其读写按已注册规则照常处理 (否则会话对自身工作区
  的写操作也会被拒绝); filesystem 工具的相对路径经 `normalizePermissionPath(path,
  sessionId)` 按 worktree 解析, 权限规则与实际访问路径稳定匹配
- **插件流程跟随**: 插件接口表 `agentxx_agent_session` 的
  `get_session_work_dir(host, agent, session_id)` (worktree 绑定优先, 为空回退默认会话工作目录; v3 之前挂在通用表 `pluginxx.config` 上); filesystem 插件
  改为每次 execute 按注入的 sessionId 动态解析 (原 entry 时静态缓存),
  execute_command 插件同语义 —— 会话绑定后两个插件的路径基准即时切换
- **子代理继承**: AgentHost 派生子代理时把父会话当前生效的工作目录写入子代理
  配置 (worktree 绑定 > 会话工作目录覆写 > agent 配置的 work_dir; worktree
  绑定时另带 `overrides.inheritedWorktreePath` 标记), 并共用父会话的权限组 (规则表与
  根默认授权策略同一份, 授权策略沿创建者会话继承, worktree 会话隔离边界按会话 id 复制
  一条), 其 permission Ask 默认规则/全部工具链自动落入同一工作目录
- **生命周期**: worktree 始终保留 (keep 策略), 不随会话结束删除; remove 操作
  经双层脏检查 (未提交变更/未跟踪文件/未合并提交, 无上游时回退统计分支全部提交),
  有工作成果时拒绝并提醒先 commit, 仅 force=true 可强制删除
- 底层 git 封装见 `agent/lib/include/agentxx/tools/worktree.h` (argv 直调不经
  shell, 超时整组终止; 测试模块 `worktree`; 需 `AGENTXX_ENABLE_BOOST_PROCESS=ON`,
  该开关同时决定 libagentxx 是否导出 git 子进程执行实现)

### 中间件系统

采用栈式中间件架构，在 Graph 节点执行前后插入处理逻辑：

| 中间件 | 功能 |
|--------|------|
| **PermissionMiddleware** | 工具调用权限控制 (授权策略、权限组归属与会话继承见下一节)，经事件总线向用户请求授权 (HIL)。**工具在运行时自己查权限**: 工具在访问路径前自己调 `agentxx_agent_permission` 接口表的 `ask_paths` / `check_paths` (作用域 读/写, 见 [plugins.md](plugins.md) §8)，主程序不在调用前预检，也不保存声明表；中间件内不硬编码任何工具名。文件系统权限按最长前缀匹配文件夹规则，支持 `*` 通配符：`/data/projects` 的规则对其下任意子路径生效，且父链规则可回退 (见 `XXRouter::get` 的 `prefix_fallback`)。默认规则由 yaml `permission.mode` 决定 (Ask=工作目录内 ALLOW + 其余 INTERRUPT / AllAsk=全部 INTERRUPT / Pass=全部 ALLOW / Deny=全部 DENY)，白名单 (whitelist) 始终放行、黑名单 (blacklist) 始终拒绝 (同路径黑名单优先)，未命中任何规则时由 `noRuleOperator` 回退。客户端可"记住本次选择"：权限询问卡片由声明式 UI 描述渲染 (见 [interrupt_ui.h](/agent/lib/include/agentxx/ui_desc/interrupt_ui.h) 与预设模板 `preset::permissionCard`)，勾选值经中断结果 `values.remember` 回传，IO 端点据此在应答 (`RespPermission.remember`) 中带回用户意图，由权限中间件注册路径规则 (后续直接放行/拒绝不再询问；客户端与端点都不参与权限语义，规则表归权限组所有)。记住目录时该规则自动覆盖其全部子目录与文件 (同一最长前缀匹配语义)，读、写各自一套规则互不影响 |
| **SkillMiddleware** | 技能文件 (SKILL.md) 的渐进式发现与加载 |
| **MemoryFileMiddleware** | 上下文文件 (Memory) 读取与缓存，内容拼接到 system 消息末尾，这段前缀稳定，可被上游 KV/前缀缓存命中 |
| **SummarizationMiddleware** | 上下文 token 统计与自动压缩，防止超出模型上下文窗口 |
| **SubagentManagerMiddleware** | agent 会话管理: 持有 `SubAgentManagerTool` 单实例 (`service.subagent.execute` 执行服务, 始终注册供上下文压缩等内部路径调用), 按 yaml `subagent.enable` 决定是否向模型注入 `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` 三个工具 |
| **AgentHost** | 进程级 agent 主程序: 主 agent 与子代理平等注册 (AgentNode), 派生独立 agent 运行子代理, 在根与每个子代理的全局总线上 serve service.subagent (委派扁平化: 嵌套委派与根委派同路径), HostBus 跨 agent 消息路由, 生命周期回收 |
| **EventBridge** | 将 GraphEngine 事件翻译为 EventBus 强类型事件 |
| **LogPrint** | 调试日志输出中间件 (条件编译，按配置控制日志级别) |

#### 权限判定与授权策略 (`AccessPolicy`)

权限状态按**根 agent** 一份, 由 `PermissionGroupState` (`agentxx/middlewares/permission_group.h`) 保存,
同一根下的会话与派生 agent 共用这一份: 规则表 (白名单、黑名单、记住的选择)、权限模式、根默认
授权策略、会话隔离边界与判定代次都在里面。派生 agent 在 `init` 前就接入创建者的权限组, 不再
复制; 任一会话“记住本次选择”写的规则或根默认授权策略的改动对整个根立即生效。需要独立权限控制时
另起一个根 agent (自带一份权限组)。

授权策略取值 `ask` (默认) / `allow` / `deny`, 按会话解析: 会话自己的覆盖 → 创建者会话的覆盖 → …
→ 根默认。子代理创建时默认不写覆盖 (继承创建者会话), 也可经请求字段 `access_policy` 写入覆盖;
运行时用控制命令 `permission.set_access_policy`、FFI `permission.set_access_policy` 或线协议
`permission_set` 设置 (带 `sessionId`) 或清掉 (`inherit`) 某个会话的覆盖。

- `ask`: 按规则表与 `permission.mode` 判定; 需要询问时先问功能埋点 `agentxx.agent.interrupt`
  的处理链 (实现回答 `{decision: "allow"|"deny", reason?}`), 没有实现给出值再经会话总线交给界面;
- `allow`: 配置拒绝路径与工作区隔离拒绝之后一律允许, 规则表不参与; 权限询问按允许处理, 中断
  询问按已处理、空结果继续 (原“完全授权”);
- `deny`: 需要询问的场合直接拒绝, 规则表已有的允许规则仍然允许; 中断询问按取消处理。

路径判定顺序: 工作区隔离写拒绝 → 配置拒绝路径 → 会话有效策略为 `allow` → 规则表命中 →
未命中按 `noRuleOperator` → 结果需要询问且会话有效策略为 `deny` 时改判拒绝。客户端只显示和
切换根默认策略 (侧栏按钮 `ask` / `allow` / `deny` 三态), 会话覆盖不提供界面。会话移除 (空闲回收、
销毁、根卸载、一次性派生会话结束、训练评估会话清理) 时清掉该会话在权限组里的覆盖、创建者关系、
隔离边界与判定代次。旧的 `AsyncInterruptPolicy`、固定应答器 `installAsyncInterruptResponders`
与配置键 `async_work.interrupt_policy` 已删除。

权限询问可以一次带多个目标: `RequestPermission.targets` (单目标仍用 `target`)。插件接口
`agentxx_agent_permission` 的 `ask_paths` 把一次工具调用枚举出的未获批准路径去重后合并成
一次询问 (一张权限卡片列出这批目标, 最多逐条显示 20 条), 应答覆盖整批: 允许的记允许,
拒绝或无人应答都按拒绝; `remember` 给每个目标各注册一条规则。文件系统 `list` / `glob` /
`grep` 的条目就是这样问的: 先 `check_paths` 三态判定, 未获批准的再交给 `ask_paths` 问一次。

### 事件系统

- **EventBus**: 强类型事件总线，支持单向事件流 (`EventStream<T>`) 和请求-响应流 (`RequestResponseStream<Req, Resp>`)
- **事件主题**: 按 `Topic` 命名空间常量组织，范围覆盖 `agent.*`、`service.*`、`io.*`
- **订阅机制**: 支持常驻订阅和执行次数限制 (execHit) 的自动移除订阅
- **HIL (Human-in-the-Loop)**: 中断/权限请求经 RequestResponseStream 派发到客户端 UI，支持超时
- **定时器**: EventBus 内置定时器事件流，支持 once/repeat 模式

#### 事件中心 (EventHub) 与后台任务 (async work)

总线只传递“通知”，不保存“值”：一次工具调用必须同步返回，所以“现在没有结果、有了再继续”只能靠反复查询。
`agentxx::events::EventHub` 在总线之上补一层**有状态的记录 + 等待句柄 + 投递**：

- 每个根一份事件中心，即 `AgentContext::eventHub`，在 `BaseAgent::init` 的 `event_hub` 步骤建；
  根与它的子代理共用这一份：子代理在 `init` 前继承父/根的 `eventHub`，只标记借用；
  不同根各自一份、互相隔离；只订阅总线 `plugin.` 前缀，插件往总线发自己那一族的值就等于
  往事件中心发值；内置源不走总线，直接 `publishValue`。`EventHub` 不保存 `AgentContext`，
  等待登记时附带登记方给的目标回调 `EventTarget`；会话侧的规则都写在
  `makeSessionEventTarget` 里，包括找会话、忙闲、投递模式与起轮；命名规则见 [events.md](events.md) 第 1 节与
  [plugins.md](plugins.md) §21；
- 等待分组标签 `groupKey` 不参与投递路由，只用于按组查询/取消：主程序 agent 约定
  `session:<sessionId>`，由 `makeSessionEventTarget` 自动填；借用共享 hub 的 agent 关停时按它取消
  自己会话的等待；插件可用 `plugin:<插件名>:<子分组>` 或沿用同一格式；
- 模型侧的工具族：`agentxx_async_run` 开始一条后台任务，参数为 `tool` + `args` + `notify` +
  `delayMs` / `queueTimeoutMs` / `runTimeoutMs`；`agentxx_async_query` / `_await` /
  `_manager` 分别用来查、阻塞等、取消与改延时，以及只管发布侧的
  `agentxx_async_emit`，参数为 `value` / `end`；`notify` 默认 `true` —— 任务收尾时把结果投递回
  会话，空闲开新一轮、在跑则插到下一次模型调用前；
- “往会话塞一轮输入”统一经 `SessionInputSink`，由会话运行时 `SessionRuntime` 实现，
  弱引用登记在 `Session::inputSink`，保证一个会话同一时刻只有一个驱动者；
- 内置事件源：`agentxx.protect.event.turn.start` / `.turn.end` / `.tool.end.<工具名>` /
  `.timer.<名字>`，只在有人等时发布；
- 后台任务的结果统一发 `agentxx.protect.event.async.done`，和上面几条同属框架保留段
  `agentxx.protect.event.`；值里用 `asyncId` 区分是哪一条，没有 `kind` 字段。

后台任务由 `agentxx::agent::AsyncWorkManager` 管，它由 `AgentHost` 的 `AsyncWorkService` 持有，见
`agent/lib/include/agentxx/agent/async_work_service.h` 与 `async_work.h`：任务表 + 每队列 FIFO + 额度，
额度由 `async_work.max_concurrent` 控制，默认 3，队列 = 创建者 agentId；不设排队条数/嵌套深度/
全局上限。后台任务只有一种：把**一次工具调用**放到后台 (`AsyncWorkSpec` 只有工具任务字段)；
要跑 agent 会话用 `agentxx_agent_run` (只能经 `agentxx_async_run` 启动) 或插件会话表的
`run_agent_session`。`agentxx_async_run` 返回 `{started:true, asyncId}`，后台跑完/失败/取消都发终态。
取消与改延时经 `agentxx_async_manager`，其中 `opt` = `cancel` / `delay`，`id` 可以是数组；agent
关停走 `AsyncWorkService::cancelByCreator`。

工具在创建者的**工具注册表**里查，表里有内置、中间件、插件与动态注册的工具；参数原样转交，
权限在提交时按目标工具问一次。三个时限各管一段：`queueTimeoutMs` 管延时结束到起跑，超时出队；
`runTimeoutMs` 管起跑到结束，到点置取消令牌并叫醒等待方，任务按取消收尾 (结果事件、回调与通知
照发)；`agentxx_async_await` 的 `timeoutMs` 只管这次等待，不影响任务。等待与取消都是通知式的，
靠 `AsyncWake`，不再轮询。
**结果回到会话只有一条路径**：任务收尾时 `AsyncWorkManager::finishEntry` 直接交给
会话，走 `makeSessionEventTarget` 的投递回调，规则同 [events.md](events.md) 第 4 节，
`source` 仍是 `event:agentxx.protect.event.async.done`；`agentxx_async_await` 在任务未结束时先挂一张
等待登记 `AsyncResultTicket`，与任务表用同一把锁，收尾时正文交给等待方、本次不再投递；
任务早已结束时 await 直接读任务表，再给一份是工具语义。事件本身只做广播，
不再负责会话投递。
事件中心**常驻**，早期 `event.enable` 开关已删。

细节如状态机、投递决策表、文本格式、预算、诊断与配置项见 [events.md](events.md) 第 8 节；
配置键 `event.*` / `async_work.*` 见 [config-keys.md](config-keys.md)。

### 多会话与并发

- **Session 隔离**: 每个 sessionId 独立的 Session (graph ctx 字段名为 thread_id, 两者同值)，包含 IO、EventBus、ContextStats、CancelToken、模型选择、消息历史
  - Session 是聚合门面: 展示历史在 `ViewHistory` (`view_history.h`)、LLM 上下文在 `LlmContext` (`llm_context.h`)、元数据 (取消令牌/模型名/语言/worktree/deltaSeq) 在 `SessionMeta` (`session_meta.h`); 旧访问方法保留并转发到对应部件 (`viewHistory()` / `llmContext()` / `meta()`)
- **SessionsManager**: 会话管理器，按 sessionId 取/建 Session (仅 agent io_context 线程访问，无需锁保护); `SessionStore` 特指其挂接的 SQLite 持久化实例
- **单检查点存储**: engine 使用 `InMemorySingleCheckpointStore` (SingleCheckpointStore 策略基类,
  模板方法 save = saveImpl 持久化最新 + evictImpl 淘汰历史)。agentxx 只依赖
  load_latest 的最新 checkpoint 与挂载其上的 pending writes (中断/resume 恢复),
  不使用 fork / 时间旅行 (get_state_history), 因此每 thread 仅保留最新 checkpoint,
  存储开销从 O(super-steps) 降为 O(threads), 轮末无需手动裁剪
- **活动状态**: Idle / Streaming / ExecutingTool / WaitingInput 四种状态
  (注: 目前仅 ExecutingTool/Idle 被 LogPrint 中间件实际写入, Streaming/WaitingInput
  为预留; UI 活动状态实际经 Delta 事件流完成)
- **展示历史尾部窗口**: 会话对象里只常驻最近 N 条展示消息 (`session.view_window_messages`, 默认 400, 0 = 全部常驻), 更早的行留在会话库、按绝对下标 (`seq - 1`) 回库读取; 客户端的分页语义不变 (见 "展示历史 (viewMessages) 与客户端副本")。没有会话库时不淘汰 (内存是唯一副本)
- **线程绑定 (单线程读写)**: Session 与三个部件都继承 `IoThreadBound` (`io_thread_bound.h`): `bindIoThread()` 绑定 io 线程, `assertIoThread()` 强制校验可变状态仅在 io 线程读写 (Session::bindIoThread 把三个部件一并绑定)；client/UI 不直接读取，需要时由 io 线程拷贝后经 Wire 消息 (Sync/Delta) 传输，因此无需快照/锁同步
- **取消/切模型**: UI 线程的取消/切模型操作通过 Wire 消息 (WireCancel/WireSelectModel) 发往 agent 线程处理，避免跨线程竞争
- **异步互斥锁**: `AsyncMutex` 基于 asio concurrent_channel 实现协程安全的互斥，不会阻塞线程，适用于协程跨越 co_await 临界区

#### 会话 SQLite 持久化 (消息上下文 / viewMessages / share_store)

- 开关: `AgentConfig::enableSessionStore` (默认关闭; agentxx 在 `buildDefaultConfig` 中开启)。
  开启后由 BaseAgent 创建 `SessionStore` 并注入 AgentContext
  (`AgentContext::sessions->sessionStore`; 要求 dataDir 非空或显式指定了
  `sessionStoreDirectory`, 否则自动禁用仅存内存):
  - 会话消息状态恢复/写入数据库 (经 `SessionsManager` 在创建 Session 时挂接)
  - 会话作用域的共享存储条目 (`store` 表, 见下)
  - 内存窗口上限 `session.view_window_messages` (yaml, 默认 400, 0 = 不淘汰):
    只对开了会话库的会话生效 —— 没库就没有可回读的副本
- 数据目录: `{dataDir}/sqlite/sessions/{sessionId}/` (sessionId 经 `sanitizeSessionId` 清洗为安全目录名:
  非法字符替换/超长截断/Windows 保留名规避, 发生改写时附加 FNV hash 尾缀防碰撞;
  dataDir 由 yaml `data_dir` 指定, **未配置 dataDir 且未指定 sessionStoreDirectory 时不持久化**:
  设置/会话/codegraph 数据仅存内存, BaseAgent 初始化时输出警告)
- 全局会话表 `{会话存储根}/list.db`: 一张 `sessions` 表记每个会话的列表信息 (会话 id / 标题 /
  标题来源 / 最近活动时间 / 种类 / agent 类型 / 创建者会话); 会话列表、分页与检索只查这张表,
  不逐个打开 `session.db`。`kind` 取会话库 meta `session_kind`: `agent` 是根会话, `subagent` 是
  派生会话; 默认只列根会话, `kinds` 带 `subagent` 才列派生会话; 一次性子代理不写会话库, 也不进
  索引。写会话库的列表字段 (标题 / 自动标题 / 最近活动时间等) 时顺带更新索引行 (失败只记日志);
  索引缺失按空列表, `PRAGMA user_version` 不符 (重构前的旧索引) 报不兼容, 不再扫描会话目录重建
- 所有会话的库都在会话存储根下同层: `{会话存储根}/{清洗后的会话 id}/session.db`
  (主会话与 agent 会话共用这个根, 不再按父会话目录嵌套; 一次性子代理不写会话库)
- 分库设计 (单库 `session.db`, 启用 WAL + busy_timeout), schema 版本 `kSchemaVersion=5`:
  - `journal` 表: 会话日志 (权威记录), 每行一帧事件 (`seq` 主键 / `kind` 种类 /
    `payload` 载荷文本 / `length` 帧长 / `crc32` 校验); 每次写入在同一事务里追加一帧、
    应用投影并推进进度计数 (`meta.committed_seq` / `meta.projection_seq`)
  - 投影表 (由日志事件得到): `view_message` (展示历史, 每消息一行 JSON, `seq` 主键即绝对下标 + 1;
    只解析尾部窗口, 更早的行按 `seq` 区间查询; 窗口淘汰只删内存, 这张表一行不删)、
    `llm_context` (会话 LLM 上下文, 单行整体替换)、`session_input` (输入收件箱)、`usage` (用量记录),
    以及 `meta` 里的计数与标题 (viewSeqCounter / msgIdCounter / title / titleSource / lastActiveMs / sessionId)
  - `meta` 其余键: schema_version / generation / writer_epoch (每次打开写连接加一) /
    session_format_version (会话库格式版本, 当前 1; 缺失或版本不符的会话拒绝读写, 不做迁移)
  - `store` 表: 共享存储条目, 主键 `(ns, id)`, `ns` 取 `tool` / `call` / `input` / `event`;
    每个命名空间的 id 自增 = 该命名空间现有最大 id + 1, 重启后延续;
    读取按 id 直接查库 (内容只存一份, 不在进程内存里留副本) ——
    与消息历史同一生命周期 (随 session 创建/删除); 存储只属于会话,
    不再有 agent / 主程序作用域的库文件
  - 恢复: 打开写连接时校验已提交前缀的帧 (序号连续、长度与 CRC32 对得上):
    尾部不完整 (最后一帧损坏, 或已提交序号之后缺帧) 裁到最后一个完整帧, 清空投影按日志重放,
    再补一条 `Recovery` 事件; 投影落后按日志补播缺的帧, 投影超前整份重建;
    中间损坏 (坏帧后面还有帧, 或序号不连续) 拒绝打开并记写失败原因。
    只读加载 (`loadSession` / 分页 / 增量补拉) 遇尾部不完整或投影落后时按日志在内存里重放,
    中间损坏拒绝打开 (返回空)
  - 旧版本库 (schema_version 不是 5) 与更新的版本都拒绝打开: 不做迁移, 旧会话目录由用户自行清理
- **展示历史窗口化** (内存只留尾部, 更早的回库读):
  - 写: `appendViewMessage` 追加到窗口尾并入待写入磁盘队列; `viewWindowBase()` / `viewMessageCount()`
    给出窗口起点与历史总条数, 窗口内第 i 条的绝对下标恒为 `base + i`
  - 淘汰: 窗口超过 `viewWindowCap()` 时**成批**删掉头部 (每次至少 cap/4 —— 逐条
    `erase(begin())` 在长会话里是 O(n) 搬移, 分批后摊还成本可忽略), 只释放内存;
    淘汰后写回 (`updateViewMessage`) 命中不到行时只写库、不改内存
  - 读: 取段统一走 `collectViewRange(start, end, out)`, 窗口覆盖不到时经
    `SessionStoreHooks::onLoadViewPage` 回库读那一页 (`WHERE seq > start AND seq <= end`, 走主键);
    库里的行也不全 (还在节流窗口内没写入磁盘) 时**整页失败**, 端点回空页让客户端停止上拉
  - 无会话库 (或 `session.view_window_messages = 0`) 时不淘汰: 内存是唯一副本,
    淘汰等于永久丢掉更早的历史
  - 老库里视觉为空的行 (只有空白/零宽占位符) 读取期**不再过滤**: 它们照样占绝对下标、
    照常参与分页传输, TUI 不显示 (CLI 可能打印一行空行); 过滤只发生在 agent 定稿处
  - 附件 `dataUrl` 写入数据库时已剔除, 淘汰后读回的只有文件名/大小 —— 与"重启后同样拿不到原图"一致
- 接入点:
  - `SessionsManager::getOrCreate`: 创建 Session 时从 SQLite 恢复展示历史**尾部窗口**
    (`loadSession(id, tailCount)` 走 `ORDER BY seq DESC LIMIT ?`, 只解析这一批) 与 LLM 上下文
    (Json → typed 转换一次), 同时带回窗口首条绝对下标与历史总条数;
    恢复 msgIdCounter 保证新消息 id 不冲突 —— 只读尾窗时行数不等于总条数,
    msgIdCounter / 总条数都由 `SELECT COUNT(*), MAX(seq)` 取;
    并绑定 `SessionStoreHooks` (std::function 回调, 定义在 `session_store_hooks.h`, 不依赖 sqlite 头)
  - `Session::appendViewMessage` / `updateViewMessage`: 追加/写回经节流器写入数据库
    (消息 + 计数事务提交; update 按 msg.id 更新对应行, 如 tool 结果写回
    toolFinished/toolResult/collapsed, 保证重启恢复的历史与内存状态一致)
  - **持久化节流** (`kPersistThrottleMs` = 3s, 见 `agent/persist_throttle.h`): 首次触发立即写入磁盘,
    窗口内的后续触发合并 (view 压入待写入磁盘的操作队列保持 append/update 顺序回放;
    llm 仅更新内存), 等下次触发或轮末强制补存时统一写回。目的: 进程在轮次中途
    被杀/崩溃/自杀 (如 agent 执行 taskkill 清理自身) 时, 已结算的消息最多丢失
    一个节流窗口 (<3s), 而非整轮 —— 如果 viewMessages 逐条即时写入数据库、
    llmContext 仅轮末保存, 反复中途被杀的会话会出现"view 完整而 llm 上下文
    滞后/为空"
    - 队列元素只记录**绝对下标** (`PendingViewOp.absIndex`), 不持有消息副本: 展示历史
      append-only (下标稳定), 回放时按 `absIndex - viewWindowBase()` 取行。逐条深拷贝会让
      窗口内每条消息在内存中存在两份 (实测注入 200K token 历史时多占约 1 MB)
    - 窗口淘汰**只在待写入磁盘队列为空时**进行 (队列非空就置 `viewEvictPending_`, flush 之后再试):
      队列里的绝对下标因此总能取到行, 也不会出现"窗口里删了、库里还没写"
    - `ViewHistory::restoreWindow` 整体替换窗口前先清空队列 (旧下标失效)
  - `EventBridge::handleChannelWrite`: LLM 上下文增量的结算挂点 —— 节点把
    assistant 回复 / tool 结果写入会话上下文后, 发出与旧 messages 通道写入同形的
    事件 (`{"channel":"messages","value":[...]}`), EventBridge 据此展开 view 消息
    (UI 增量) 并请求一次节流写入磁盘 (`Session::requestSaveLlmMessages`)。事件本身
    不再携带"追加"语义 (消息已由写入方写进会话), 因此不会重复追加;
    system 注入 / 压缩回写等不产生该事件
  - `BaseAgent::runSessionTurnAsync`: 轮末调用 `Session::persistNow("turn-end")` (整表替换，
    权威终态) + flushViewMessages (补存节流窗口内未写入磁盘的 view 操作)，主轮次、内部路径与
    子代理走同一处
  - `AgentContext::store` (`ValueStore`): 共享存储的唯一读写入口, 见下方“共享存储与句柄”
- 容错: 所有写入数据库失败仅记录错误日志, 不影响内存状态与对话主流程 (尽力而为持久化);
  读取路径在目录不存在时直接返回空, 不创建目录/空文件 (避免 subagent 等
  只读访问产生垃圾目录)
- 组成: `SessionStore` 是对外入口; 内部由 `SessionDb` (`session_db.h/.cpp`: 连接缓存、写租约、
  schema 版本校验与恢复入口、事务与读写操作的公共流程)、会话日志与投影 (`session_journal.h/.cpp`:
  日志帧与 CRC32; `session_journal_db.h/.cpp`: 日志验证/重放/恢复、投影应用、事件载荷)、
  各表读写对象 (`session_tables.h/.cpp`: `ViewMessageTable` / `LlmContextTable` /
  `SessionInputTable` / `UsageTable` / `ShareStoreTable`)、会话列表索引
  (`session_list_db.h/.cpp`: `SessionListDb`, `{存储根}/list.db`) 与会话目录检索
  (`session_catalog.h/.cpp`: `SessionCatalog`, 列举/检索/标题) 组成
- 连接缓存 (LRU): 写路径按 sessionId 缓存已打开的 `session.db` 连接 (由 `SessionDb` 管理),
  同时保持打开的连接数上限 `kMaxOpenSessionDbs` (32), 超出时关闭最久未使用的连接 ——
  每个连接占用 fd + WAL + page cache, 长期运行 (会话很多) 时不淘汰会持续占用文件描述符
  (Linux 默认 `ulimit -n` 常为 1024) 直至无法打开新库; 淘汰只关连接不丢数据 (WAL 自动
  checkpoint, 下次写入重开)
- 只读路径: 每次打开临时只读连接 (不取写租约、不建目录/空库); 列举、分页与检索读
  `list.db`, 不再逐个打开会话库; 重建索引时扫描会话目录, 扫描期间不加锁
- 写失败记录: `SessionDb` 记录最近一次写失败原因与每个会话最近一次写失败原因
- 线程安全: 写路径由 `SessionDb` 的内部互斥锁保护; 常规使用下调用发生在 agent io
  线程 (Session 绑定线程/工具执行), 锁仅在多线程并发访问时生效

#### 共享存储 (share store) 与句柄

放不进上下文的大段文本 (工具输出、用户输入、事件值、后台任务结果) 统一经
`AgentContext::store` (`agentxx::store::ValueStore`) 寄存, 上下文里只留开头片段与一个句柄。

**存储只属于会话**: 内容一律写当前会话的会话库 (`store` 表), 不另建 agent / 主程序库。
一个会话库只有一个写进程 (见会话写租约), 所以多个进程共用 `data_dir` 时不会互相覆盖。

- **命名空间** (`StoreNamespace`): 每个命名空间自己一套 id 数列, 各自从 1 开始
  - `tool`: `agentxx_share_store` 工具手动存储
  - `call`: 工具输出原文
  - `input`: 用户输入与 next-step/inject 注入输入
  - `event`: 事件值与后台任务结果
  - `broadcast`: 预留, 目前没有写入方
- **句柄** (`StoreRef`): `命名空间:id` (`call:7` / `tool:3` / `input:2` / `event:12`)。
  纯数字 (`7`) 按 `tool` 解析, 兼容历史提示里的旧写法; 带 `session/` / `agent/` / `host/`
  前缀的旧句柄会返回明确错误
- **id 分配**: 由会话库内部分配 (`SessionStore::addShareStoreItem`), 同一个会话里单调递增、
  重启后延续, 不再有内存计数器
- **没有会话库时**: 用进程内副本 (只保证本进程可见), id 同样从 1 开始递增;
  有会话库但写失败 (磁盘满 / 写租约被别的进程持有) 时 `put` 返回 0, 调用方保留原文,
  不退回进程内存 (否则同一个 id 可能对应两份内容)
- **会话树**: 子代理与父会话共用一份存储 (`ValueStore::forSessionTree`), 子代理写下的正文,
  父会话按同一个句柄就能读到
- **生命周期**: 随会话库一起删除; 事件值与任务结果在投递 / 查询到某个会话时才写入该会话
- **写入方**: `agentxx::util::offloadShareStoreIfOversized` / `offloadToolResultIfOversized`
  (`agent/lib/include/agentxx/agent/share_store_offload.h`), 提示文本里带句柄
- **事件与后台任务**: 事件值先留在进程内存 (有字节预算), 投递时再写接收会话的 `event`
  命名空间; 后台任务结果留在任务项里, 投递 / 查询时写入请求方会话 (见 [events.md](events.md))

#### 会话切换 (TUI 会话选择弹窗)

连接属于进程 (host 端点), 不绑定会话; 一条连接可以同时关注多个会话 (可跨根),
切换会话 = 客户端换一个关注对象, 不重连、不换 transport:

```
TUI [F3] 打开会话选择弹窗 → list_sessions 请求 (服务端把阻塞 I/O 交给线程池)
  → 服务端回 reply (data = {sessions[], totalCount, hasMore, totalBytes}; 按最近活动时间降序)
  → 用户确认 → session_unfocus{旧会话} + session_focus{新会话, historyTail, language}
  → HostEndpoint::handleSessionFocus → AgentEndpoint::getOrCreateSession (按需建会话运行时)
      → 先回 reply (data = {workDir, title})
      → 再只向这条连接推该会话的状态: sync (按 historyTail 尾窗分页; 0=完整同步)
        + model_info + context_stats + async_works + queue_update (能力允许时)
        + 未解决的中断询问; 该根首次被本连接关注时再补 model_list + permission_state
  → 客户端 (TUI) 更新本地当前会话 id; 消息历史/模型名/上下文统计随推送整体更新
```

- 仅当无进行中轮次时切换 (客户端前置拦截)
- 不再有“一端切换会话、其它端跟着切”: 各连接各自决定关注哪些会话, 服务端不广播会话切换后的
  同步, 也没有会话绑定可跟随 (旧 `WireSyncPayload.sessionId`、`followServerSession` 已删除)
- 新会话历史由 SessionStore 从持久化恢复 (不存在时创建空会话)
- 会话列表数据源: 会话存储根下的列表索引 `list.db` (记 sessionId / title / lastActiveMs /
  kind / agentType / creatorSessionId; 默认只列根会话, `kinds` 带 `subagent` 才列派生会话;
  一次性子代理不写库不登记) + 会话目录文件大小 (`storeBytes`,
  列表总计在 `totalBytes`): 界面显示占用, 供用户判断清理哪些; 索引缺失按空列表, 旧索引
  (`user_version` 不符) 报不兼容
- 模型清单一律由服务端按根推送 `model_list` (含各模型多模态能力 `capabilities`), 会话当前模型
  由 `model_info` 推送: 客户端据此判断输入框右侧 [ @︎ ] 按钮是否展示; 客户端侧模型能力表
  与会话无关 (来自 agent 配置), 跨 Sync 保留不清空

#### 统一轮次流程 (主轮次 / 内部路径 / 子代理)

所有驱动一轮会话执行的入口都调用 `BaseAgent::runSessionTurnAsync(TurnRequest)`：
主轮次 `runTurnAsync`、内部消息轮次 `runInternalAsync` (A2A、ACP、训练、一次性输入)、
子代理 `AgentHost::spawnOneTask`。核心按同一顺序完成：

- 会话获取与 io 线程绑定；插件轮次边界 (`flushPendingCleanup` / `onTurnBegin` / `onTurnEnd`)
- 会话总线：已有就复用 (子代理可能已按 HIL 策略设好父会话总线或自己的固定应答器)，
  没有就新建；请求带 `io` 时把端点注册到总线；`session->io` 为空表示 headless
- 指标 `noteTurnStart`、轮次开始时间、`agentxx.protect.event.turn.start` (事件中心与
  `EventAgentTurnStart`)
- `EventBridge`：图事件转成展示历史写入、tps 统计与总线事件；请求的额外回调作为
  `origCb` 先转发 (内部路径收集正文，子代理发布进度)
- `selectModel`、检查残留的 `savedGraphData` 重建恢复结果
- 输入：`UserText` 模式做正文 UTF-8 转换、超长写入 share store、附件能力检查与准备、
  写用户展示行与会话上下文并 `persistNow("user-input")`；`Messages` 模式按需把 user
  消息写进展示历史，再 `replaceMessages` 作为本轮上下文
- `EventBridge::handleTurnStart`、`emitDelta(TurnStart)`、取消令牌登记 (调用方给了就复用，
  否则本轮新建，并绑定会话与跨线程快照)
- `AgentRunner::run` 统一处理运行、中断处理与恢复；`max_steps` 写 1<<30，
  `stream_mode` 取 EVENTS/TOKENS/UPDATES
- 出错与取消写进 `TurnResult` 与提示行；轮末清 `savedGraphData`、计算 tps 与时长、
  写轮次统计提示、`turn.end`、轮末补入下一轮、`persistNow("turn-end")`、
  `emitDelta(TurnEnd)`、指标与受检会话模块的写入代次作废

没有 IO 端点 (`io == nullptr`) 的路径仍写入展示历史、持久化与轮次事件：
`EventBridge` 不建直播流式段、不推实时增量和 tps 统计，`Session::emitViewDelta` 直接返回。
内部路径与子代理的提示行 (错误、取消、中断、轮次统计) 与 `message_tip` 通道同样写入展示历史；
主轮次 `runTurnAsync(io=nullptr)` 的 headless 调用保持原行为，不写提示行 (用户行、助手行、
工具行照常写入)。一次性子代理的展示历史只留在自己的会话里, 不写会话库; agent 会话的展示
历史在自己的会话运行时里, 有自己的会话存储时一并写盘 (目录与主会话同层)。
`runInternalAsync` 在核心返回后按原语义抛出取消或错误；`AgentHost::spawnOneTask` 用同一核心
运行子代理，取消或未处理的中断按响应字段返回。

#### agent 会话执行流程 (agentxx_agent_run → SessionRuntime → 会话库)

模型侧的三个工具由 `SubagentManagerMiddlewareHandle` 注入 (按 `AgentConfig::enableSubagent`):
`agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query`。它们只经本 agent 的总线
请求主程序的 agent 会话服务 (`agentxx.agent.service.agent.run` / `.cancel` / `.query`);
`agentxx_agent_run` 的启动方式是 `asynchronous_only`, 模型直接调用由执行层返回失败结果, 只能经
`agentxx_async_run` 启动。`SubAgentManagerTool` 只做 `service.subagent.execute` 的执行服务,
留给内部路径 (上下文压缩等一次性子代理) 使用。

`agent_type` 取自调用者上下文里的 `AgentTypeRegistry` (`agentxx/agent/agent_type.h`, 每个 agent 一份):
构造时登记内置 `agentxx.agent_task`, 插件经 `agentxx.agent_type` 接口表在自己的挂载里登记
`plugin.<插件名>.<名字>`。名字由注册方写全, 框架只校验不补前缀; 未知类型报错并列出可用名。

```
父会话经 agentxx_async_run 提交: agentxx_async_run {tool:"agentxx_agent_run", args:{...}}
  → AgentRunTool::execute_async → 总线请求 agentxx.agent.service.agent.run
  → AgentHost::runAgentSession(req, callerCtx)
      → 找创建者所属根 (rootAgentIdOf) 与根端点 (HostEndpoint::findAgentEndpoint)
      → agentSessionId 空: 由统一创建实现 createAgentSessionFromRequest 新建会话
          (派生 agent 节点、派生配置、会话存储跟随创建者开关、权限继承、事件中心共用、
           模型按 model.use.subagent 固定; 会话种类 subagent; 写 meta session_kind / agent_type)
      → 非空: 内存里有登记则复用; 没有则按会话库加载 (库里没有该会话 / 旧格式则报错)
      → 用 SessionRuntimeOptions(agent, kind, agentType, 创建者) 取/建 SessionRuntime
          (根端点 getOrCreateSession); 登记 AgentSessionRecord (只留登记字段)
      → 投递输入: 目标空闲按 next-turn 开新一轮; 正在跑且无附件按 next-step 注入本轮;
          带附件按 next-turn 排队
      → 等包含这条消息的轮次跑完 (轮次结果序号) 后组装 RespAgentRun;
          正常结果末尾由工具附 [agent session: <id>] (会话有自己的会话库时)
  → SessionRuntime (与根会话同一套驱动):
      → 经统一轮次核心 runSessionTurnAsync 跑一轮
      → 进度与结果经 SessionIO 推给关注它的连接: sync / delta / turn_result /
          context_stats / queue_update / 中断询问 (没有 agent.progress / agent.done 总线事件)
      → 中断与权限: 会话自己的总线上注册应答器, 询问进 AgentHost 的待处理中断表
          (与主会话同一张表; 客户端按 agentId (所属根) + sessionId + interruptId 应答)
      → 取消: SessionRuntime::cancelTurn() (只取消当前轮, 队列置暂停, 不自动开轮)
      → 查询: 运行时状态 (运行中 / 排队 / 中断 / 最近一轮结果); 冷会话只读会话库, 不加载
      → 回收: 空闲超时 (agentSessionIdleTimeout, 默认 5 分钟) 或超过上限 (maxAgentSessions,
          默认 5 个) 时停运行时并撤登记, 历史留在会话库; 在跑、排队或有关注的会话不回收;
          创建者销毁时级联销毁它的会话
```

- agent 会话的会话 id 新建时为 `agent_<agent_type>_<agentId>_<seq>`; 结果末尾附
  `[agent session: <id>]`, 把它作为 `agentSessionId` 传给 `agentxx_agent_run` 可续跑同一个会话
  (内存没有时先从会话库加载; 会话库里也没有则返回会话不存在)
- 会话存储跟随创建者主会话的 `enableSessionStore`: 开启时与主会话同层写到
  `{会话存储根}/{agent 会话 id}` (同一存储根下每个会话一个目录; 删掉主会话目录不影响
  agent 会话的目录); 没开存储时只在内存, 回收即消失
- 从磁盘加载时只恢复会话库里有的内容 (LLM 上下文、展示历史、标题、待处理中断记录与
  图 checkpoint); 事件记录、后台任务表、权限记住的规则、图执行的内存状态不恢复
- 待处理中断记录 (meta `pending_interrupts`) 与图 checkpoint (meta `graph_checkpoint` /
  `graph_pending_writes`) 随会话写入会话库: 重启或重新加载会话后按原 `deadlineMs` 恢复等待,
  回答后从中断处继续执行
- agent 模板的 `system_prompt` 非空时作新建会话的系统提示词 (并要求原样保留); 为空则沿用
  调用会话的系统提示词 (内置 `agentxx.agent_task` 就是空)

#### 内部委派流程 (NodeInterrupt → 总线派发 → 一次性子代理)

内部路径 (上下文压缩等) 经 `RequestSubagentBatch` / `service.subagent.execute` 派发一次性子代理:
走统一创建实现, 一次性预设 (不写会话库、不接受外部输入、不建运行时也不登记), 跑一轮后回收节点。

```
内部调用方 (上下文压缩等) 发起 RequestSubagentBatch / service.subagent.execute
  → SubAgentManagerTool (单实例, service.subagent.execute 始终注册)
      → 校验任务参数 (agentType 合法 + message/messages 至少其一)
      → MiddlewareContext::requestInterrupt: 首次存储中断参数 ({tasks: [...]})
        到 graphData, 抛出 NodeInterrupt → engine checkpoint 暂停父图
  → AgentRunner (统一中断循环, 主 agent 与子代理共用同一实现):
      → 逐个解析 graphData 中的 interrupt args, 按 handle name 分派:
        - "subagent" 中断: 解析 RequestSubagentBatch (共享实现
          parseSubagentBatchFromInterrupt), 经本 agent 的全局总线
          service.subagent 请求委派
        - 其他中断 (权限询问等 HIL): 经会话总线 service.interrupt 请求,
          超时取 IO 端点 interruptTimeout 配置; 等待与列表由待处理中断表负责
  → AgentHost::spawnBatch → spawnOneTask:
      → 每个任务转成 events::RequestAgentRun, 预设 enableSessionStore=false、
        acceptExternalInput=false, 调统一创建实现 createAgentSessionFromRequest:
        - 派生配置 makeSubagentConfig(parentConfig, SubagentInherit): 缺省 (inherit 全关)
          = 轻量子代理 (不建 MCP 连接 / 不加载插件 / 不注入父级 Skill、Memory);
          inherit 全开 = 与主会话同一套插件 / 工具 / MCP / Skill / Memory;
          tools: [] / toolExecutionDisabled 的纯文本运行即使要求继承也跳过插件挂载
        - 模型在创建时按 model.use.subagent 固定
        - 独立 AgentNode (独立 AgentContext / engine / 中间件栈), 与主 agent 平等
      → 工作目录与权限继承: work_dir 取父会话当前生效的工作目录 (worktree 绑定 >
        会话工作目录覆写 > agent 配置); 派生 agent 共用创建者的权限组 (规则表、权限模式与
        根默认授权策略同一份, 授权策略按会话沿创建者继承), worktree 会话隔离边界按会话 id
        抄到子会话
      → 子代理构造完成后, 主程序在其全局总线上 serve service.subagent
        (与根 agent 总线 attachRoot 挂接对称): 嵌套委派与根委派完全同路径
      → HIL 冒泡: 子代理会话共享父会话总线 (不共享父会话 IO 端点);
        权限/中断询问经总线直达父会话 IO 端点 (主会话经 SessionRuntime 应答器
        路由到待处理中断表), HIL 超时用父 IO 端点的配置
      → 子代理整轮经统一轮次核心 runSessionTurnAsync 运行; 没有 IO 端点,
        展示历史只写入自己的会话 (不写会话库); 同上下文模式与父会话共用 sessionId 与整段前缀
      → 取消令牌传递: 父取消级联中止子代理
      → 运行结束 (成功/错误/取消) 主程序立即回收 AgentNode
  → 结果经 interruptResult channel 写回 graphData
  → AgentRunner resume_async 恢复父图, execute_async 按
    (tool_call_id + "_") + (result_id | 任务序号) 提取结果返回
    (单任务返回纯文本, 多任务返回 json 数组)
```

- 一次性子代理不写会话库 (没有会话 id 可带回), 也不能续跑; 需要续跑或可关注的 agent 会话用
  `agentxx_agent_run` / `run_agent_session`
- 子代理是独立 agent: 与根 agent 同构 (AgentNode), 消息上下文完全隔离 (同上下文模式除外)
- 中断处理循环唯一实现 (AgentRunner): 主 agent 与子代理共用, 差异统一为
  hooks (checkpoint 持久化 / 事件回调 / resume 前后处理);
  委派超时不限制 (子代理可能长时间运行)
- 中断结果 key 规则 (tool_call_id + "_") + (result_id | 任务序号) 统一到
  共享实现 (makeSubagentResumeKey / buildSubagentResumeValues), 写入侧
  (AgentRunner) 与读取侧 (SubAgentManagerTool) 同一函数, 前缀避免同一轮
  多个中断的序号 key 互相覆盖, 支持同轮多任务并发
- subagent 管理中间件 (SubagentManagerMiddlewareHandle) 同时负责把 agent 会话三工具
  注入模型, 与上下文压缩 (经 service.subagent.execute 直接调用) 解耦
- 中断处理完成后清理 graphData 中的 interrupt args (避免同轮再次中断时
  重复处理已完成的任务)
- 跨 agent 消息 (agent.message): 本地 mailbox 路由 (持久会话 agent 扩展点),
  或经 A2A 桥接转发远程 agent (HostMessaging::registerRemoteAgent); 未注册目标返回明确的
  not-implemented 错误

### 远程通信

- **WebSocket 服务**: 控制面的 HTTP 服务提供 `/agent` WS 路由（`control/agent_ws.*`，所有开
  HTTP 的形态都有）；鉴权通过后把连接交给
  `host->endpoint()->serveTransport(transport)`；进程内连接也走同一入口
- **连接属于进程 (`HostEndpoint`)**: 每个 `AgentHost` 一个 `HostEndpoint`，跑在 host io 线程，
  单线程无锁；连接不绑定会话；每个根在端点里有一个 `AgentEndpoint`，在根挂载/卸载时创建/移除；
  每个会话一个按需创建的 `SessionRuntime`，负责轮次驱动、发布与关注状态；队列在 `SessionInbox`、
  delta 重放在 `DeltaReplayBuffer`、同步载荷在 `sync_builder`、中断与压缩应答在
  `InterruptBroker`、断线宽限在 `GraceTimer`、输入记录在 `InputLedger`，见 `agent/io/` 下的同名头。
  端点内部按职责拆成成员对象: `HostEndpoint` 持连接表 (`ConnectionTable`, 每条连接的关注集合与
  广播订阅也记在这条连接上) 与出站分发/会话观察者 (`SessionEventFanout`);
  `AgentEndpoint` 持会话目录 (`AgentSessionDirectory`)、模型与权限状态 (`AgentModelPermissions`)
  与 host tool 桥 (`AgentHostToolBridge`)。数据归属不变：权限中间件、会话表、会话总线、
  事件中心仍留在 `AgentContext`
- **寻址**: 会话地址是 `(agentId, sessionId)`，agent 级消息带 `agentId`，连接级消息不带地址。
  `agentId` 是会话**所属根**的 id，取自 `AgentHost::roots()` 的 `MountedRoot::agentId`：内置根固定
  `root`，插件根用插件指定的 `rootId`。**每个会话都属于某个根**：根会话与派生会话 (`subagent`)
  共用同一份地址空间，派生会话的 `agentId` 也是所属根，关注、同步、增量推送、取消与中断与根
  会话同一套路由。客户端从 `hello_ack.agents` 取 `primary=true` 的根作为默认根；根挂载/卸载/
  改名后向全部连接广播 `agent_list`
- **会话种类与可见性**: 会话分两种 `kind`：`agent` (根会话：主会话、插件根会话、代码建的根会话)
  与 `subagent` (派生会话：`agentxx_agent_run`、插件或代码建的 agent 会话，带 `agentType` 与
  `creatorSessionId`)。种类写在会话库 meta `session_kind` 里 (首次写库前先写)，列表索引按它筛选；
  `list_sessions` 的 `kinds` 为空只列根会话，带 `subagent` 才列派生会话。一次性子代理
  (`acceptExternalInput=false`，上下文压缩等内部路径用) 只在内存里跑一轮：不写会话库、
  不登记、不进列表，也不能关注或注入外部输入
- **会话回收**: 派生会话空闲超时 (`AgentHost::Config::agentSessionIdleTimeout`) 到点，或超过
  数量上限 (`maxAgentSessions`) 时停止它的运行时，历史留在会话库：`query_session` 仍按 `idle`
  答复，再提交输入按“不在运行”失败，续跑要经 `agentxx_agent_run` / `run_agent_session`
  (带 `agent_session_id`)。有任一连接或插件关注该会话时不回收，超出上限时优先汰换无人关注的
  最久未用会话；创建者销毁时级联销毁它的会话
- **关注集合 (`session_focus` / `session_unfocus`)**: 一条连接可以同时关注多个会话，可跨根。
  `session_focus{agentId, sessionId, lastSeq, afterViewSeq, historyTail, language}` 把该会话
  加入关注集合，已在集合里则刷新：先回 `reply`，`data: {workDir, title}`，再只向这条连接
  推该会话的状态，包括 `sync` 的完整 / 尾窗 / 增量补拉 / delta 重放，以及 `model_info`、`context_stats`、
  `async_works`、能力允许时的 `queue_update` (待处理中断不随关注补发: 握手完成后拿到当前
  全量列表, 之后每次变化由主程序广播新列表)；这是该根第一个被
  本连接关注的会话时再补 `model_list` 与 `permission_state`。会话对象还没加载时先等它从会话
  库读出来再推，不能把“还没读出来”当成空会话；会话还没有展示历史时，比如新建会话、或还没
  写入消息，同样回一份零条消息的完整同步：客户端切换会话时靠它把上一会话的展示历史整体
  替换掉。关注只决定收哪些会话消息；请求按
  地址路由，与是否关注无关，应答只回发起连接。`session_unfocus` 把会话移出关注集合，之后
  不再收该会话的推送
- **Wire Protocol (v7)**: 双向 JSON 消息协议。**完整消息类型与字段表以
  [wire-protocol-fields.md](wire-protocol-fields.md) 为准**，这份表是生成物，由测试模块 `wire_schema`
  逐字节校验。约定：`{"type": "<类型>", "requestId"?, "agentId"?, "sessionId"?, ...payload}`；
  请求必带 `requestId` 且必回一条 `reply{requestId, ok, reason?, error?, data?}`，失败原因取
  `WireReplyReason`，如 `agent_not_found` / `invalid_args` / `invalid_state` / `io_error`；
  连接级错误走 `error{code, message}`；推送不带 `requestId`。消息目录：
  - 连接级：`hello` / `hello_ack` / `reply` / `error` / `log` / `broadcast_watch` /
    `broadcast_value` / `agent_list`
  - 关注：`session_focus` / `session_unfocus`
  - agent 级：`list_sessions` / `rename_session` / `model_add` / `model_remove` /
    `permission_set` / `host_tool_register` / `host_tool_unregister` /
    `get_append_component_info` / `plugin_data_up`；下行推送 `model_list` / `permission_state` /
    `plugin_data`
  - 会话级：`user_input` / `cancel` / `select_model` / `interrupt_response` /
    `interrupt_and_run_next` / `clear_message_queue` / `remove_queue_item` / `get_context` /
    `compact_context` / `get_view_messages` / `list_dir`；下行推送 `delta` / `sync` /
    `turn_result` / `context_stats` / `model_info` / `queue_update` / `session_title` /
    `async_works`；服务端发起的请求 `host_tool_call`
  - 容器级：下行推送 `pending_interrupts` (全部会话的待处理中断全量列表, 含修订号; 握手
    完成后首推, 任何增删改后广播给所有连接); 应答 `interrupt_response` 按 `agentId` +
    `sessionId` + `interruptId` 定位到待处理中断表
  - 排队消息管理: 执行中排队由服务端按会话维护并经 `queue_update` 同步, 客户端可删除单条
    (`remove_queue_item`) / 清空队列 (`clear_message_queue`) / 打断当前轮次立即执行队列首条
    (`interrupt_and_run_next`); 插件事件经 `plugin_data` (agent→client 下行) /
    `plugin_data_up` (client→agent 上行) 原样转发
  - 带数据的应答统一放 `reply.data`，编解码见 `replyData*ToJson` / `replyData*FromJson`：
    `session_focus` 回 `{workDir, title}`；`select_model` 回 `{model}`；`user_input` 回
    `{status, delivery, itemId?, reason?, detail?}`，其中 `status=rejected` 时 `ok=false`，`reason` 取
    `InputRejectReason`；`list_sessions` 回 `{sessions[], totalCount, hasMore, totalBytes}` (请求带
    `kinds`，列表项带 `kind` / `agentType` / `creatorSessionId`)；
    `rename_session` 回 `{title}`；`model_add` / `model_remove` 回 `{name}`；`permission_set` 回
    `{accessPolicy}` (根默认策略)；`host_tool_register` 回 `{registered[], failed[]}`；`host_tool_unregister` 回
    `{removed[]}`；`get_append_component_info` 回 `{notifications[]}`；`get_context` 回
    `{messages[]}`；`get_view_messages` 回 `{startIndex, totalCount, messages[]}`；`list_dir` 回
    `{currentDir, parentDir, entries[]}`
- **客户端注册工具 (反向调用)**: 客户端经 `host_tool_register` / `host_tool_unregister`
  在服务端注册/注销本机工具 (名称/描述/JSON Schema/超时), 模型调用该工具时服务端从注册了该
  工具的连接里选一条发 `host_tool_call{agentId, sessionId, name, argsJson, timeoutSec, requestId}`,
  客户端执行后回 `reply{requestId, ok, data: {result}}` 或 `ok=false`，此时 `reason=tool_failed`;
  服务端侧以 `HostTool` (继承 XXToolBase, 见 `agentxx/tools/host_tool.h`) 接入统一工具调度。
  FFI 外部注册工具走同一套结构 (见 [ffi.md](ffi.md))
- **上行多模态附件**: `user_input.attachments` 携带附件列表 (字段见
  [wire-protocol-fields.md](wire-protocol-fields.md)); 服务端受理前校验大小
  (图片 10MB / 音频 25MB / 视频 50MB) 与条数 (单条 ≤5), 超限回 `reply`：`ok=false`,
  `data.status="rejected"`, `data.reason="attachment_too_large"|"too_many_attachments"`,
  `reason` 归 `invalid_args`; 附件的 `dataUrl` 直接可用, 只给 `pathOrUrl` 时由服务端
  自行读取编码 (跨设备选服务端文件的情形)
- **附件格式处理交给插件**: 本体只做三件事: 读本地文件转 Base64、按模型开关
  (`image_input` 一类) 过滤、把没投递的附件与原因写进模型看到的正文。格式判断与转换由
  功能埋点 `agentxx.agent.media.prepare` 的插件实现负责 (`agentxx_mediaxx` 用 ffmpeg
  把 bmp/tiff 转 png、把 ogg/flac/m4a 转 mp3); 没有插件时按扩展名判断的类型与 MIME
  原样发送 (上游可能拒绝, 见 [implementation-notes.md](implementation-notes.md) §12)。
  历史会话里的旧格式附件不再自动修复
- **附件类型识别**: MIME 为空 (后缀认不出) 时问一次 `agentxx.agent.media.detect`,
  插件按内容给出类型与 MIME; 没插件时该附件按“无法判断文件类型”跳过
- **断线重连**: 客户端自动重连; 传输层重连后重发 `hello`，只带鉴权与版本/能力；会话续传
  由客户端端点在收到 `hello_ack` 后重发 `session_focus` 完成：`lastSeq` 供增量 delta 重放
  其中 seq 不连续、`lastSeq` 早于重放缓冲、或客户端记录的序号高于服务端当前 seq 时回退完整 `sync`，
  服务端进程重启或会话重建后 seq 从 0 重新计数；`afterViewSeq` 供展示历史增量补拉；
  `sync.deltaSeq` 携带快照序号，快照已含 seq <= deltaSeq 的全部增量，客户端据此重置去重序号。
  新连接在端点眼里是一条新连接——旧连接的关注集合、广播订阅与 host tool 注册随断开清掉，
  所以重连后要重新关注会话
- **历史分页 (viewMessages 尾窗同步)**: 长会话恢复时服务端仅同步末尾窗口, 条数取自
  `session_focus.historyTail` (远程 TUI 声明 100 = 本地 TUI 的 `kTuiInitialSyncTailCount`,
  远程 CLI 声明 0 = 完整同步; 未声明 (-1) 时用 `EndpointConfig::initialSyncTailCount`,
  由 `LocalHostRuntime::Config` 传给 host 端点配置);
  `sync.fromIndex` 携带窗口起始绝对下标、`sync.totalMessages` 携带会话总消息数。
  客户端 (TUI) 向上滚动接近窗口顶部时发送 `get_view_messages(beforeIndex, count)` 分页拉取更早历史,
  服务端以 `reply` 回应，`data: {startIndex, totalCount, messages[]}`; 分页只由上滚
  触发 (下滚是在离开顶部), 且请求在飞与请求结束后的短时间 (300ms) 内滚轮一律
  丢弃: 这两段时间里攒的行数按"新增区高度尚未补齐"的列表算, 落实下来会一路
  穿过刚加载出来的那一段。展示历史为
  append-only, 绝对下标 (= `seq - 1`) 恒定, 前插不影响既有下标 (无竞态)。
  服务端自己的内存窗口 (默认 400 条) 与这里的同步窗口是两个量: 取段一律经
  `Session::collectViewRange` —— 内存没有就回库读那一页, 读不到整页时回空页。
  TUI 侧前插后经
  LazyScrollable::notifyPrepended 做滚动锚定 (既有条目缓存/实测高度随索引
  平移保留, 偏移按新增区高度在 prepareLayout 内按新快照全额补偿并随
  实测增量趋于稳定), 视口内容保持稳定 —— 平移条数取 `ViewReplica::prependRows`
  返回的实际前插条数, 少算会让视口跳到刚加载出来的那一段开头
- **客户端本地消息条数上限**: 客户端 (TUI) 的保留窗口 = max(末尾 100 条展示消息
  (kLocalMessageLimit), 视口顶行及其后的全部 + 视口上方 3 条
  (kLocalMessageViewportMargin)); 末尾追加消息或增量补拉后按这个窗口清理头部消息
  (数据 + 渲染缓存 + 命中区下标, 经 LazyScrollable::notifyTrimmedHead 平移, 视口零跳变),
  不再要求滚动位置在底部 —— 用户上滚查看历史时也清理视口之前的更旧消息。
  清理同时把历史窗口起点右移 (HistoryWindow::noteTrimmedHead), 右移量就是被删条数
  (客户端副本里的行全部来自服务端, 提示与中断表单行也在服务端展示历史里) ——
  上滚到窗口顶部时仍按页拉回。历史分页前插与整体同步不触发清理; 分页请求进行中
  推迟清理, 请求结束后 (页未应用 / 失败 / 超时) 补做; 只限条数不按字节
- **Grace Period**: 默认客户端断开不影响会话 (轮次继续执行); 打开
  `EndpointConfig::stopWhenAllClientsDisconnected` 后，它由 `LocalHostRuntime::Config`
  的同名项传入，全部界面连接 (角色 `Ui`; 控制面不建连接,
  不参与这个判断) 断开且轮次活动时按 `gracePeriod` 等待重连, 期满仍无界面连接则取消轮次并
  结束挂起的中断
- **多个 client-io 接入同一 host 端点 (1:N)**: `HostEndpoint` 可以同时接入多个 client-io
  (界面 TUI/CLI、插件通道、FFI 等; 控制面直接调用 host 端点, 不建连接), 但连接不再绑定会话:
  连接表与每连接的关注集合
  (`agentId` + `sessionId` → 历史尾窗)、广播订阅、host tool 注册都在 host 端点里按连接记录;
  会话状态 (消息队列 / 当前模型 / 上下文统计 / 中断等待) 由该会话的 `SessionRuntime` 持有并修改,
  client-io 之间不直接通信:
  - 只回发起方: 所有请求的 `reply` (按 `requestId` 配对; 调用方自己分配 `requestId`, 同一连接可以同时有
    多条未完成请求)
  - 发给定会话的关注者: 实时增量 (`delta`)、`sync`、轮次结果 (`turn_result`)、`context_stats`、
    `queue_update`、中断询问与过期、`model_info`、`session_title`、`async_works`
  - 发给所有连接: agent 级推送 (`model_list` / `permission_state` / `plugin_data`)、根清单
    `agent_list`、连接级 `broadcast_value`
  - 每个连接分别在 `session_focus` 里声明自己的 `historyTail`; 某条连接断开后, 它在本端点上的
    记录 (关注项 / 广播订阅 / host tool) 随之清理
- **进程内直连**: ChannelAgentIOTransport 零序列化 Channel 传输，同进程内 client 与 agent 直连
- **传输层抽象**: `AgentIOTransportBase` 提供统一的 `connect/recv/send/close/alive` 接口，对调用方隐藏传输细节

### 协议支持

| 协议 | 角色 | 说明 |
|------|------|------|
| **OpenAI API** | Client | 兼容 OpenAI Chat Completions API (流式/非流式)，支持 thinking/reasoning_content |
| **Anthropic API** | Client | Anthropic Messages API，支持 extended thinking、tool_use |
| **MCP** | Client + Server | Model Context Protocol，支持 2024-11-05 至 2026-07-28 多版本协商，HTTP SSE + stdio 传输 |
| **A2A** | Client + Server | Agent-to-Agent 协议 v1.0，任务管理 (SendMessage/GetTask/CancelTask/ListTasks) |
| **ACP** | Server | Agent Communication Protocol，stdio 服务模式 |

### 客户端 UI

- **组件描述能力 (`agentxx.ui.item`)**: 插件的面板/Info 段落/工具装饰/overlay 与中断描述的
  内容块使用同一套组件描述 (JSON 组件树), 由客户端**唯一渲染实现**
  ([ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h)) 统一渲染
  (测量与渲染同源, 行数估算与真实布局一致)。各能力如下:
  - 组件描述由**独立库 `cxx_pluginxx_ui`** 定义，它就是界面描述层，位于 `agent/third_party/` 子模块，
    与渲染器无关: 同一份 JSON 经 `parse` → `resolve` → `adapt(caps)` 处理，其中 `resolve`
    按广播值对属性绑定求值，之后既能画在终端也能画在 GUI，详见 [ui-layer.md](ui-layer.md)；
    组件全集见库生成的 `docs/ui-schema.md`
  - 本项目 TUI 支持的组件: `Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` /
    `Expanded` / `Spacer` / `SizedBox` / `Padding` / `Align` / `Collapse` / `Spinner` / `KV` /
    `Table` / `Tree` / `Progress` / `Badge` / `Control` / `Markdown` / `Icon` / `Diff` /
    `Sparkline` / `Diagram` / `ListViewBase` / `ListView`；未实现的可选块有 `Stack` / `Image` /
    `musicxx.Shader`，由适配降级；控件形态支持 `buttons` / `select` / `checkbox` /
    `switch` / `text` / `number` / `password`，其中 password 与 text 同一套输入与派发,
    界面打码、提交值仍为明文
  - 列表块 (`ListViewBase` / `ListView`) 在终端按项渲染，布局有 `list`/`grid`/`multiList` 三种,
    项点击参数带 `index`/`itemId`，`menu`/`itemMenu` 与编辑动作排成按钮行，`height` 限高并提示剩余项
  - 尺寸只有一个单位 u：GUI 1u = 1 逻辑像素，终端按能力段的 `cell` 换算成列/行；
    另有 `{"percent": n}` 与 `"auto"`；文本可带 i18n，取值为 `TextValue{key,fallback,args}`
  - 降级: 未知 kind 渲染 `fallback`；行式前端 (CLI/日志) 用描述层的 `plainText` 输出纯文本
  - 插件侧用描述层构建器与 kit 配合生成，用到 `agentxx::ui::build` / `agentxx::ui::kit::…`，
    扩展 kit 在产品 [agentxx_ui_kit.g.h](/agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h) 里；
    经 `Content::publish` (内容) 与 `showItemsOverlay`/`setToolDecor` 提交;
    能力协商用客户端状态快照的 `ui` 段，经 `uiCapabilities()` / `supportsBlock()` 判断
- **插件表单**: 面板/Info 段落/overlay 内的控件由**主程序维护状态** (值/勾选/选中/焦点/校验),
  插件不进入 UI 线程; 结果经动作通道回传 (`__submit` + `{"values":{...}}` / `__cancel`),
  `commitOnPick` 的候选项点击即提交
- **TUI 模式**: 基于 FTXUI 的终端 UI，支持：
  - 消息列表 (User/Event/Assistant/Thinking/Tool/System/Tip 角色)
  - 可折叠消息 (用户消息/事件输入/Thinking/Tool/System/Tip) 点击整块切换折叠:
    用户消息开头是 `-` (展开) / `+` (折叠, 单行预览), 事件输入默认折叠并以
    `+ [事件] <名字>` 折叠头展示 (仿工具配色), 详见 [tui.md](tui.md) §2.17 / §2.18
  - Thinking/Tool 消息自动折叠/展开 (执行中展开，完成后折叠; 用户在流式思考上
    手动点击展开的除外 —— 提交写入磁盘时保持展开)
  - 消息与流式末尾 Thinking 支持点击折叠/展开: 已提交消息点击切换
    msg.collapsed; 流式输出中的末尾 Think 子项点击切换共享状态覆盖态
    (TUIRenderState::streamThinkOverride, 三态: 未点击跟随 TailThinkingMode
    设置 / 点击折叠 / 点击展开)。覆盖态的生命周期 = 当前流: 用户手动展开过的
    思考流在定稿行到达时据此保持展开 (`onDelta` 把覆盖态写到同 id 的行上,
    思考结束不自动折回), 定稿与新流开始时重置为 -1, 使下一次思考回到设置模式
    的默认展示 (放在共享状态而非组件内: 提交发生在 client 线程, 需读取 UI 线程
    的点击结果); 命中区域由上一帧 visibleBoxes 反推 (collapsibleBoxes_ +
    collapsibleIsStream_ 区分消息区/流式区)
  - 流式 token 实时渲染 (COW 按需拷贝避免 O(n²) 累积拷贝)
  - 权限询问卡片 + "记住本次选择" (中断 UI 描述驱动; 勾选值经结果 options 回传,
    由权限处理器在 agent 侧注册路径规则)
  - 模型选择器 (运行时切换)
  - 右侧边栏 (日志窗口 / 信息面板 / Planning 展示)
  - 待发送消息队列 (执行中排队，轮次结束自动派发; 队列由服务端按会话维护并经
    MessageQueueUpdate 推送, 客户端只展示服务端推送的队列, 发送消息时不往本地队列插入内容,
    删除/清空也等服务端推送更新, 多客户端看到同一份队列; 支持删除单条 / 清空队列 /
    打断当前轮次立即执行首条 —— insert 按钮, 经 WireRemoveQueueItem/WireClearMessageQueue/WireInterruptAndRunNext)
  - 模型选择待应用机制: 模型选择弹窗确认后不即时切换, 而是随下一条发送的用户消息
    (WireUserInput.model) 携带, agent 执行新一轮时自动应用 (远程 --model 参数同路径);
    立即切换仍可经 WireSelectModel
  - 多模态文件输入 (yaml `models[].image_input/audio_input/video_input`):
    仅当前模型支持任一多模态输入时, 输入框右侧展示 [ @︎ ] 按钮
    (无键盘快捷键, 鼠标点击经 `modal_->pushModal` 打开 FilePickerOverlay);
    弹窗按模型能力过滤可选类型 (图片 png/jpg/jpeg/webp/gif/bmp; 音频
    wav/mp3/ogg/m4a/aac/flac; 视频 mp4/mov/webm/mkv; 非媒体不展示,
    不支持类型灰显不可选), 目录导航 (↑/↓ + Enter + Esc + 鼠标; 弹窗为
    纯导航列表, 不含文件名过滤输入框);
    - **同一设备**: 选中后客户端读取并 Base64 编码为 RFC 2397 Data URL, 经大小预检
      (图像 ≤10MB / 音频 ≤25MB / 视频 ≤50MB / 单次 ≤5, 超限 toast 拒绝)
      挂载到输入框上方附件托盘 (✕ 可移除, Enter 随文本打包经
      WireUserInput.attachments 发送); 服务端排队保留附件并拼接为
      ChatMessage image/audio/video_urls 送入 Provider; 消息列表以卡片展示
      附件元信息 (点击调系统查看器打开, 远端 dataUrl 先写入磁盘临时目录);
      SQLite 写入数据库剥离 dataUrl 仅留元数据; 上下文压缩时旧附件降级为
      [用户附带了图片/音频/视频] 纯文本标签
    - **跨设备 (远程模式且 client 与 server 设备不同)**: 弹窗顶部多出
      「本地 / 服务端」两个标签页 (Tab 键或点击切换; 同设备时不渲染标签页,
      不占用点击区域), 服务端页经 `list_dir` 请求列举 **服务端**目录
      (应答 `reply.data = {currentDir, parentDir, entries[]}`; 路径在两端一律 UTF-8;
      扫描在服务端线程池执行, 不阻塞 agent io 线程; 初始目录为服务端会话工作目录,
      由 `session_focus` 的应答 `data.workDir` 给出);
      选中服务端文件时附件**只带 pathOrUrl 不带 base64**, 不经客户端搬运,
      由服务端读取并编码后送入 Provider (附件大小上限同样在服务端校验);
      设备判定: 内置直连模式必然同设备, 远程模式比对 hello_ack 的
      deviceId (32 位 MD5) 与客户端自身 deviceId
  - 文件编辑 diff 对比渲染
  - 中断询问的**声明式 UI 描述**渲染 (通用机制, TUI 不含任何具体询问类型
    ——含权限询问——的特化分支): agent 侧在 `InterruptHandleArg.ui`
    (schema 见 [interrupt_ui.h](/agent/lib/include/agentxx/ui_desc/interrupt_ui.h))
    声明头行分段与**有序块列表**, 客户端 `InterruptOverlay` (弹窗) 复用声明式组件层
    统一负责渲染/命中区域/交互/结果生成:
    - **中断不再在消息列表里放可点击表单**: 服务端把待处理中断汇总到主程序的
      待处理中断表, 向所有已连接客户端推全量列表 (`WirePendingInterrupts`, 含修订号);
      客户端在输入框上方显示 `· 待处理中断 (n个)   处理`, 点"处理"打开弹窗列出全部会话的
      中断, 选中一条进入表单 (`InterruptOverlay` 按描述渲染)。描述可含多个控件块,
      用户一次提交全部值; 描述**自包含** (客户端不读取消息上的其他字段)
    - **内容块可自由组合** (自定义渲染): `text` (样式/缩进/硬折行) / `markdown`
      (富文本, 客户端按 markdown 渲染; 行式前端打印原文) / `diff` / `separator` /
      `gap`; 预留 `custom` 块 (组件名 + 属性; 客户端组件渲染器未实现前渲染
      `fallback` 文本)
    - **控件块按交互形态声明** (`control`): `buttons` (候选项按钮,
      `commitOnPick` 点击即提交) / `select` (竖直单选列表) / `checkbox` /
      `text` / `number` (`integer`/`min`/`max`/`step`); 校验失败在该控件下方提示
      并阻止提交; 键盘作用于最近点击的控件 (焦点由点击切换)。**协议内没有
      "参数类型" (bool/int/enum...) 概念** —— 需要"若干类型化输入 + 确认"形态时由
      生产者用预设模板 ([interrupt_presets.h](/agent/lib/include/agentxx/ui_desc/interrupt_presets.h):
      `preset::inputForm`/`permissionCard`/`confirmCard`) 生成描述
    - 结果**恒为对象形态** `{"values": {"<控件 id>": 值}}` (复选框=布尔/数值控件=
      数值/按钮与列表=候选项原始值/文本=字符串); 空对象 = 未应答/取消。权限询问的
      "记住此选择" 即勾选控件 (id `remember`), **规则注册在 agent 侧完成**
      (权限处理器按 `values.remember` 经总线注册路径规则), 客户端不参与权限语义
    - **等待提示由服务端写入**: 中断建立时服务端在源会话展示历史里插入一条不可点击的
      `Role::Tip` 行 (`TipData::interrupt`: `interruptId` / `status` (pending / handled /
      canceled / timeout / invalid) / `node` / `handle` / `resultText`); 提交/取消/超时/失效时
      服务端用 update_message 覆盖同一条行。客户端只把表单值或取消经
      `WireInterruptResponse` (按 `agentId` + `sessionId` + `interruptId` 定位,
      取消带 `canceled` 标志) 回传
    - 描述**必填**: 走客户端的中断必须携带描述 (生产者用预设模板/构建器构造);
      不进入客户端渲染路径的中断可为空。
      描述缺失/非法按约定错误处理 (诊断行且不可交互); 未知块类型忽略/降级
      (向前兼容); **不保留历史版本兼容**
    - 命中区域按**描述块下标** + 控件 id + 子序号定位; 渲染与估算同源: 单一布局
      过程 (行模型) 同时产出渲染元素与行数, 避免布局与估算两处不一致
      (见 [interrupt_view.h](/agent/client/include/agentxx-client/io/tui/components/interrupt_view.h));
      内容块渲染与插件工具装饰 items 复用同一实现
      ([ui_components.h](/agent/client/include/agentxx-client/io/tui/ui_components.h))
  - Mermaid stateDiagram-v2 状态图渲染 (消息中 ```mermaid 代码块 / Plan 弹窗显示 roadmap 状态图)
  - 代码块长行折行显示: FTXUI 对超出盒宽的元素是**裁剪**而不是折行, 故 ``` 围栏内的
    代码在构建期按显示宽度折行 (`markdown::wrap_line_by_width`, 见
    markdown_ftxui 的 `build_code_block`): 折行宽度 = 可用宽度 - 左右各 1 列内边距 -
    外层缩进 (块引用前缀每层 2 列、列表项前缀), 多字节/双宽字符不拆开;
    消息高度估算 (`agentxx::client::estimateMarkdownLines`) 用同一折行实现计数,
    避免折行后消息高度被低估 (低估会让滚动偏移偏小, 底部内容被推出视口)
  - 上下文 token 占用状态栏
  - 主题切换 (持久化到 {dataDir}/sqlite/global.db)
  - 弱化文字 (dim) 按主题分流, 不使用 `ftxui::dim`: 该属性由终端按"前景色亮度减半"
    实现, 浅色背景上深色文字会更深、与白底对比更强, 与弱化意图相反; 故深色主题沿用
    终端 `dim` 属性, 浅色主题改为把前景色向所在单元格背景色混合 (变淡, 无前景色的
    单元格以正文色为基准), 统一入口为 [tui_theme.h](/agent/client/include/agentxx-client/io/tui/tui_theme.h)
    的 `TUITheme::dim()`
  - 弹窗面性风格: 不使用边框与分割线, 标题栏/内容区/底部提示栏分别以主题的
    `surfaceHeaderColor`/`surfaceColor`/`surfaceFooterColor` 背景色区分 (错误类弹窗标题栏用
    `surfaceErrorHeaderColor` + 错误色标题文字); 弹窗打开时屏幕下层以 `surfaceScrimColor`
    铺满衬托弹窗表面
  - 弹窗外框 (+ 角标 + 统一留白): 弹窗是纯色填充的矩形, 四角以 "+" 角标绘制 (字符前景取
    内容区背景色、背景取弹窗外部色, 角标横向占 2 列: "+" 与其后/前的留白), 且由外框统一提供
    留白 —— 上下左右各 2 格内边距、
    标题栏/内容区/底部提示栏之间各 1 行间距, 因此标题文本与内容行都不需要自带首尾空格
    (翻译表相应键也已去掉装饰性空格); 弹窗按自然尺寸居中, 高度被约束时由内容区吸收多余高度;
    外框见 [surface.h](/agent/client/include/agentxx-client/io/tui/surface.h)
    (`TuiSurfaceStyle` + `tuiSurfacePopup`/`tuiSurfaceFrame`),
    配色定义见 [tui_theme.h](/agent/client/include/agentxx-client/io/tui/tui_theme.h)
  - 会话选择弹窗 (F3): 列出持久化会话 (`list_sessions`, keyset 游标分页按最近活动降序),
    确认后发 `session_unfocus` + `session_focus` 关注新会话, 服务端回推新会话 sync (尾窗分页)/
    model_info/context_stats;
    每项的副标题是最近活动时间 + 占用大小 (`storeBytes`), 便于发现体积大的会话;
    当前会话在列表里高亮 (名称行标注 `( 当前 )` 并用强调色加粗, 选中时按选中配色),
    首页到达后自动把选中项落到当前会话上 (用户尚未自己移动选择时)
  - 设置弹窗: 条目按 界面/显示/更新/其他 分组 (条目表驱动, 见
    [tui.md](tui.md) §2.4), 内容超出终端可用高度时内容区限高并可滚动
    (选中项自动滚入视口, 滚轮 = 上/下移动选中项); "更新"组含「启动时检查更新」开关与
    「检查更新」条目, "其他"组含「快捷键」条目 (显示已注册条数, 激活后打开只读列表弹窗)
  - Info 侧边栏底部三行: 工作目录行 (`{目录名} [ 授权按钮 ] {绝对路径}`, 授权按钮显示
    当前根默认授权策略 `ask` / `allow` / `deny` 并可点击切换; 状态属 agent 侧权限组, 客户端只持镜像,
    握手/查询取初值、服务端变更广播校准)、`Agentxx <版本> · 连接方式` 行、发现新版本时的
    更新提示行 (点击复制发布页链接)
  - Logs 侧边栏底部两行: 当前会话 session-id 行 (`Session <id>`, 点击复制到系统剪贴板 ——
    便于把日志对应到具体会话) 与 `{当前节点} [ Menu ]` 行 (点击打开日志菜单)
  - 更新检查 (可选): 启动时延迟 3 秒查询 GitHub Release (`/releases/latest` 的 302 Location
    或 JSON `tag_name`, 超时各 8 秒, 失败只记日志), 仅当最新版本大于当前编译版本才提示;
    受设置项 `tui.checkUpdateOnStartup` 控制; 即时检查经设置条目触发, 结果以弹窗
    (有新版本)/toast (已最新或失败) 反馈; 详见 [tui.md](tui.md) §2.9
  - 历史分页加载: 恢复长会话时初始仅展示服务端末尾窗口 (本地模式 100 条),
    向上滚动接近窗口顶部时经 WireGetViewMessages 自动分页拉取更早历史,
    前插后滚动锚定保持视口稳定; 到达会话开头 (historyWindowStart=0) 后不再请求
  - 本地条数上限: 客户端只保留最近 100 条展示消息 —— 末尾追加超出上限、且滚动位置
    在底部时清理视口上方未被显示的头部消息 (数据 + 渲染缓存 + 命中区下标同步平移,
    并右移历史窗口起点, 上滚可再按页拉回); 前插与整体同步不触发, 见
    [tui.md](tui.md) §3.5
  - 启动连接状态 (banner 提示): TUI 启动后消息列表 banner 按连接状态显示 ——
    启动中 (Connecting, 输入暂不允许发送, 提示未就绪) /
    连接失败 (Failed, 显示"连接失败 + [重试]"可点击按钮重新连接) / 已连接 (正常输入);
    本地模式由 `LocalHostRuntime` 启动到就绪时回调 `onServerReady` 置就绪,
    远程模式由 mode_runners 连接协程驱动 (ConnState 存于 TUIRenderState::connState)
  - 启动进度逐步展示: agent init() 各阶段 (模型注册表/中间件/加载 MCP server/RAG/
    加载插件(含运行环境检测: python/node 与 PowerShell 探测)等) 经
    AgentContext::ThreadSafeInitNotifier (互斥锁保证线程安全)
    → ClientAgentIOBase::onServerProgress 上报, "启动中"banner 同步显示当前执行的操作,
    完成后显示按键提示 (banner itemKey 计入
    connState+startupProgress 使 LazyScrollable 缓存失效重建)
    远程模式由 mode_runners 连接协程驱动 (ConnState 存于 TUIRenderState::connState)
  - 多语言与国际化 (tui_i18n.h 翻译表): 界面显示语言已完全与 YAML 解耦，统一由 TUI 设置窗口直接切换并持久化到 `{dataDir}/sqlite/global.db` 的 `tui.lang` (支持 Auto 自动识别系统语言 / ZhCn 简体中文 / EnUs 英文)，运行时无锁查表且支持格式化占位符。会话与模型提示词语言则由 Agent 端独立支持 `getLanguage/setLanguage`
    消息列表的角色标签与 Tip 级别文本同样随语言切换 (折叠态形如
    `+ [Think] ...` / `+ [Tip] Warn · ...`，中文为 `+ [思考] ...` /
    `+ [提示] 警告 · ...`；展开态只显示 `- [Tip] Warn` 前缀, 正文在下一行;
    Warning/Error 才附加级别文本, Info 级别不附加 (前缀为 `[Tip]` 后直接接预览分隔符))，
    头部前缀的列宽预算按标签实际显示宽度计算 (markdown::utf8_display_width),
    不按英文宽度写死; 切换语言时消息列表渲染缓存整体失效重建
    (agent_tui 的 onLanguageChange → MessageListComponent::invalidateCache)
  - 屏幕上方 toast 提示
  - 鼠标拖选复制: 左键拖选后松开复制到系统剪贴板 (Windows 走 Win32 API,
    其他平台走 OSC 52 转义序列, 依赖终端支持: stdout 不是终端时不写并报失败;
    复制结果经 toast 提示)
  - 自动滚动吸附底部 (Scrollable 组件)
  - 系统资源占用 (CPU/内存) 与 CodeGraph 索引状态: 渲染已迁移到对应插件的
    client 侧 (agentxx_system_monitor 侧边栏 Info 栏段落 + 命令 /sysinfo /
    agentxx_codegraph Info 栏段落); 采集/定时亦在插件内
    (agentxx_system_monitor 在 agent 侧周期采集并 publish usage 事件, 经
    WirePluginData 通道回传 client 插件渲染), TUI 不发起资源请求、不解析/
    不渲染插件载荷
  - Info 面板 Context 段: 侧边栏 Info tab 内容区第一段显示本会话**累计消耗**的
    token 用量 (已消耗 / 缓存 / 输入 / 输出 + 缓存命中率), Append 段 (已加载组件) 与
    插件 Info 段落排在它之后; 数据随 `WireContextStats` 下发 (服务端每次推送携带当前
    累计值, 客户端覆盖显示, 与状态栏的"上下文占用"不是同一个量 —— 后者随压缩回落),
    服务端尚未推送过用量时显示"( 无数据 )"; 详见 [tui.md](tui.md) §2.7
  - 插件 Info 栏段落扩展: client 插件可在 `info` 插槽注册内容向侧边栏
    Info tab 注入段落 (标题 + 组件项, 与面板同一套描述层), 渲染在
    Append 组件列表之后; TUI 每帧从 client 插件注册表快照读取, 无需缓存
- **TUI 渲染模块化**: 将消息列表、侧边栏、弹窗、编辑工具渲染拆分到独立文件
- **LazyScrollable (Flutter ListView.builder 风格)**: 消息列表采用懒构建渲染架构 ——
  通过 itemCount/itemKey/estimateHeight/buildItem 回调描述列表，仅构建与视口相交的
  可见子项并局部布局/绘制；已构建子项按 LRU 有界缓存 (条数 + 源字节双预算)，
  窗口外旧消息的**渲染结果**缓存被淘汰；消息数据本身另有条数上限 (见"客户端本地
  消息条数上限": 只保留最近 100 条, 超出部分在末尾追加时清理)；未进入视口的
  子项使用估算高度，
  进入视口后实测修正。失效 key 采用消息指针 + 廉价 O(1) 特征 (内容变化必然伴随
  指针变化，见 TUISharedState::mutableMessage)，避免对全部消息文本逐帧哈希。
  布局分两阶段: 先构建/实测可见子项 (修正估算高度)，再以修正后的总高度与滚动
  偏移统一定位 —— 避免基于估算偏移定位导致当前帧与后续帧位置不一致 (流式输出
  逐 token 高度估算偏差会造成帧间 ±1 行抖动)
- **TUILogSink**: XX_LOG 日志输出接入 TUI 右侧日志面板; 支持**按模块调级别**
  (`AGENTXX_LOG_MODULES=前缀=级别,...`, 见下)
- **CLI 模式**: 基于 stdin/stdout 的简洁命令行交互

#### 按模块调日志级别 (`AGENTXX_LOG_MODULES`)

日志条目带"模块名": `XX_LOG*` 宏自动取源文件基名 (`logModuleOf(__FILE__)`, 如
`modelcall` / `session_store`), 插件经主程序日志表的日志记为 `plugin.<插件名>`。
环境变量 `AGENTXX_LOG_MODULES` 按模块名或前缀单独设置最低级别:

```bash
# 只把 modelcall 与 toolcall 调到 trace/debug, 其余模块保持全局级别
AGENTXX_LOG_MODULES="modelcall=debug,toolcall=trace" agentxx tui

# 插件日志整体只留警告以上, 但 codegraph 插件单独放开
AGENTXX_LOG_MODULES="plugin.=warn,plugin.agentxx_codegraph=debug" agentxx tui
```

- 级别取 `trace|debug|info|warn|error` (大小写不敏感); 非法段跳过并打印一行 `[Log]` 提示
- 语义是"低于该级别的日志**直接丢弃**"(不入队, 不受 sink 侧全局级别影响);
  `Out` 级别 (XX_OUT) 恒不被拦
- 多条命中时**最长前缀**生效 (长度相同时后设置者胜); 未命中任何条目的模块不受影响
- `LogDispatcher::setModuleLevel/clearModuleLevels` 是同一能力的 API (主程序/嵌入方可直接调用)

### 训练系统

- **进化训练**: EvolutionTrainingAgent 实现提示词自动优化
  - 变异策略: 字符级随机变异 (UTF-8 码点安全) + LLM 生成变异; 子代评估前预去重
  - 评估: 运行测试用例集，支持精确匹配和 LLM 评分; 用例顺序随机打乱消除早终偏置;
    单用例失败计 0 分不终止训练; 评估后立即清理会话 (内存/SQLite 不随训练累积)
  - 优化: 基于反馈的 LLM 提示词补丁生成; patch 经规范化过滤空串字段
    (约定 ""=保持不变) 防止 prompt 被误清空
  - 精英复评: 每代对 top N 精英复评并做 EMA 平滑 (PromptVariant.smoothedScore),
    降低 LLM 评分噪声对排序/收敛判定的影响
  - 收敛检测与去重 (hash 相同再做完整字段比对防碰撞误删)
  - 取消支持: 配置 cancelToken 在代/用例边界轮询, 取消后保存进度优雅退出
    (train 模式经 asio::signal_set 接入 SIGINT/SIGTERM, 再次 Ctrl+C 强制终止)
  - 持久化: 原子保存 (临时文件+rename) + 备份轮转; 空 population 存档拒绝加载
- **训练配置**: 支持独立的训练模型、评分模型、优化模型;
  评分器/优化器使用轻量 BaseAgent (无工具链), 训练代理使用完整 CodeAgent

### 扩展能力

以下能力均已从 lib 内置拆分为 `agent/plugins/` 下的独立插件 (经 yaml `plugin.list` 段配置加载, 见 plugins.md):

| 模块 | 说明 |
|------|------|
| **ScreenCapture** | 屏幕截图与流式捕获 (多屏支持; 插件 `agentxx_screen_capture`, 仅 Windows) |
| **AudioStream** | 系统音频/麦克风/程序音频流捕获 (插件 `agentxx_audio_stream`, 全平台跳过构建: 实现未启用) |
| **TextSelectionMonitor** | 系统级文本选择事件监听 (插件 `agentxx_text_selection_monitor`, 仅 Windows UI Automation) |
| **CpuGpuMonitor** | CPU/内存/GPU 使用率查询 (插件 `agentxx_system_monitor`, Windows 经 PDH/DXGI、Linux/Android 解析 `/proc`+sysfs、macOS 经 mach `host_statistics` + IOKit `IOAccelerator`; 工具 + 周期采集 + client 侧渲染; 能力 `agentxx.system_usage` 给出当前系统负担快照 —— CPU/GPU 占用、内存与显存的占用率与**可用量/总量**) |
| **CodeGraphManager** | 代码索引与符号分析 (基于 codegraph-cpp; 已拆分为插件 `agentxx_codegraph`): 索引范围由插件参数配置 (yaml `plugin.list` 段该插件条目的 `args`，字段语义由插件定义)：`paths` 加载路径列表 (可多个目录，未配置时按 `load_cwd` 默认索引当前工作目录)、`ignore_paths` 忽略路径 (支持 `*` 通配符)、`use_gitignore` 默认忽略 `.gitignore` 规则与 `.gitmodules` 子模块目录；遍历按目录剪枝 (忽略目录整棵子树不进入)，文件监听增量索引应用同一套过滤；sqlite 数据库存于 `<插件数据目录>/sqlite/codegraph/<折叠路径>/index.db`，也就是 `{data_dir}/plugins/data/agentxx_codegraph/sqlite/codegraph/...`；深层折叠 + 单段截断控制长度，路径前缀匹配复用；插件数据目录由主程序加载实例时建好，未配置 `data_dir` 时插件自动跳过、索引不写入磁盘 |



---

## 使用方法

### 编译

```bash
# Linux Debug
bash agent/script/linux_debug_build.sh

# Linux Release
bash agent/script/linux_release_build.sh

# Windows Debug
agent\script\windows_debug_build.bat

# Windows Release
agent\script\windows_release_build.bat

# Windows Release (Linux 交叉编译)
bash agent/script/cross_windows_release_build.sh

# Android (Linux 交叉编译)
bash agent/script/cross_android_release_build.sh
```

编译产物位于 `agent/build/{platform}-{mode}/exec/` 目录。

构建配置预设: 平台脚本只传 `-DAGENTXX_BUILD_PROFILE=<名字>` 与平台特有参数 (工具链、依赖目录、
生成器等), 通用开关默认值集中在 `agent/cmake/agentxx_build_profile.cmake`: `linux-debug`、
`linux-release`、`macos-debug`、`macos-release`、`macos-x64-release`、`ios-release`、
`android-release`、`cross-windows-release`、`windows-debug`、`windows-release`。命令行显式传入的
`-D` 变量 (或已有构建缓存中的值) 优先于预设; `agent/script/deps/build_common.sh` 保存 shell
构建脚本共用的版本读取、ccache、环境检查、CMake 参数生成与 macOS strip/resign 步骤。
依赖版本、下载地址、sha256 与固定提交号集中在 `agent/script/deps/deps.list`，
`libbuild.sh`、`build_common.sh`、`prepare_windows_deps.ps1` 与 `cross_windows_release_build.sh`
共用这份清单；下载内容按清单校验，缺失或校验不符直接报错。

测试与基准程序不再直接编译 `client/src` 或插件源码，改为链接构建时安装到安装前缀的静态库
它们的包含根都是安装前缀，不再把 `plugins/` 源码目录当包含根：
- `agentxx_client_static` 在 `agent/client/CMakeLists.txt` 里定义，导出包 `agentxx_client`，内容是客户端实现；
  `agentxx` 可执行程序与测试/基准链接同一份。测试需要的 `AGENTXX_TUI_TEST_ACCESS` 辅助方法
  集中在 `agent/client/src/io/tui/tui_test_access.cpp`，只对该文件打开宏；正式程序不引用这些
  符号，链接静态库时不会带入它的目标文件。
- `agentxx_chatbot_logic` / `agentxx_paddle_ocr_logic` / `agentxx_ggml_logic` 三个目标在
  `agent/plugins/CMakeLists.txt` 里定义，导出包 `agentxx_plugin_logic`，内容是三个插件的纯逻辑实现，
  插件动态库与测试链接同一份。
- 测试直接包含的插件 `*_impl.h` 与纯逻辑头，涉及 `filesystem` / `execute_command` / `system` /
  `websearch` / `rag_search` / `string` / `math` / `chatbot` / `paddle_ocr` / `ggml`，由 lib
  构建装到安装前缀的 `include/` 下。

### 运行测试

```bash
# 运行所有测试
path/to/agentxx_test

# 遇到错误立即终止
path/to/agentxx_test --fail-fast

# 仅运行指定模块
path/to/agentxx_test string_util regex agent
```

可用测试模块: **完整清单见 [test-modules.md](test-modules.md)** (生成物, 由测试模块 `test_modules`
逐字节校验; 重新生成: `AGENTXX_UPDATE_TEST_MODULES=1 path/to/agentxx_test test_modules`)。
常用模块举例: `boundaries` (分层/用词/接口表自检) `config_keys` (配置键目录) `wire_schema`
(Wire 字段表) `string_util` `regex` `agent` `mcp` `plugins` `tui_stream` `tui_form`。
- 平台限定: `screen_capture` / `text_selection` 仅 Windows 有真实实现 (其余平台跳过); 测试入口另有 Warn/Error 输出 sink (`TestWarnErrorLogSink`), 插件加载失败等库内错误不再静默丢失

测试源目录划分: 根目录 (入口 `test.cpp`) / `core/` (lib 核心) / `plugin/` (插件系统与具体插件集成) / `client/` (TUI/CLI, 仅 `AGENTXX_BUILD_CLIENT` 编译) / `fixtures/` (各测试共用的夹具实现);
测试头文件统一放在 `include/agentxx-test/` 下与源码同名的子目录 (`core/` `plugin/` `client/` `fixtures/`), 源码一律以
`#include "agentxx-test/<子目录>/test_xxx.h"` 引用 —— 不以源码目录作为 include 根, 避免与其它库的同名头文件产生歧义。
共用夹具头放 `fixtures/` (`http_recorder.h` / `endpoint_fixture.h` / `fake_provider.h` / `llm_simulator.h` 等,
较长的实现放 `agent/test/fixtures/*.cpp`), `core/` / `plugin/` / `client/` 只保留模块声明头。
- 测试模块注册: 模块清单只在 `agent/test/include/agentxx-test/test_module_list.h` 写一份
  (`AGENTXX_TEST_MODULE_LIST`, 名字 / 调度类 / 构建类 / 函数名), `test.cpp` 按它展开注册，
  `test_modules` 按它生成清单文档。
新增测试模块约定: 头文件仅保留函数声明; 断言计数器定义在模块 cpp 的匿名命名空间内,
并在 cpp 内 `#define XX_TEST_PASSED g_xxx_passed` / `#define XX_TEST_FAILED g_xxx_failed`
映射 test_framework.h 断言宏, 测试函数末尾 `return TestResult{g_xxx_passed, g_xxx_failed};`
—— 禁止在头文件做宏覆盖或 extern 导出计数器 (跨 TU 宏泄漏曾导致多模块计数错乱)。

### 配置文件

配置文件为 YAML 格式 (默认 `{程序运行目录}/agentxx-config.yaml`, 支持 agentxx --config 指定文件路径)，
按 base + overlay 两层加载 (见下方"分层配置"; base 为数据目录下的 `agentxx-config.yaml`, overlay 覆盖 base)，
其中部分变量支持 `${VAR}` 环境变量替换：
> 每条键**由哪一侧读**见 [configuration.md](configuration.md) 第 5 节，可能是跑 agent 的服务端、只做界面的客户端，或两侧各自读自己那份；键清单与归属列见 [config-keys.md](config-keys.md)。

```yaml
model:
  # 合并策略 (可选; 与 base 层叠加时生效, 默认 merge = 继承并叠加)
  # overwrite:
  #   mode: merge          # merge(默认) | replace(整段只用本层, 不继承 base)
  #   remove:              # 从合并结果中剔除 base 的指定模型 (按 name)
  #     - some-old-model
  list:
    - name: "my-model"
      type: "openai"              # "openai" / "anthropic" / "openai-responses"
      base_url: "https://api.example.com"
      api_key: "${MY_API_KEY}"    # 从 .env 或系统环境变量解析
      model_name: "gpt-4"
      api_path: ""                # 自定义 API 路径 (如 "/v1/chat/completions"); 空则用默认
      send_thinking: false        # 是否把 thinking/reasoning_content 随上下文发送给模型
      request_reasoning_summary: true # send_thinking 开启时, 是否请求上游返回思考摘要 (Responses
                                  # API 的 include 参数)。opencode-muse-spark 等网关不支持
                                  # reasoning.summary_text 变体, 需设 false, 否则 API 400
                                  # (unknown variant reasoning.summary_text);
                                  # 也可用 extra_api_config 显式指定 include 数组覆盖
      ssl_verify: null            # true/false 显式控制 TLS 证书验证; 省略用默认策略
      connect_timeout: 16
      read_chunk_timeout: 60      # 相邻数据块的间隔上限 (块间超时, 不是总时长);
                                  # 每个字节到达都会重新计时 —— SSE 注释心跳
                                  # (: ping)、tool 参数增量都算数据。上游在生成较长
                                  # 工具参数期间一个字节不发时, 这个值就是全部容忍度
                                  # (实测网关把 tool_calls 参数攒到最后才发 -> 60 秒
                                  # 必超时, 需按该上游调大到 180~300)
                                  # - 已收到结束原因 (finish_reason / stop_reason)
                                  #   后改用收尾宽限 max(10s, 本值/5) (且不超过本值):
                                  #   默认 60 -> 12 秒, 只等正式结束标记;
                                  #   宽限到点或连接断开都按"已完整"收尾
      output_idle_timeout: 600    # 多久没有**有效输出** (正文/思考/工具参数分片) 就按超时处理
                                  # (秒; 0 = 关闭, 默认 600)。块间超时按"收到任意字节"
                                  # 重置, 上游/网关持续发保活心跳 (: ping 注释、
                                  # `{"type":"ping"}`、空 delta) 时它永远不到期 —— 这种
                                  # 情况下请求会一直挂在 llm 节点上, 本上限负责打断并重试;
                                  # 等待期间每 60 秒记一条 WARN (最多 8 条)
      max_concurrent_connections: 5   # 该模型 API 端点的最大并发连接数 (默认 5, 0=不限制)
                                      # LLM 请求启用 HTTP keep-alive 连接池: 空闲连接复用,
                                      # 超过上限的并发请求排队等待空闲连接
      image_input: false              # 是否支持图像输入 (多模态; 默认 false)
      audio_input: false              # 是否支持音频输入 (多模态; 默认 false)
      video_input: false              # 是否支持视频输入 (多模态; 默认 false)
                                      # 任一为 true 时 TUI 输入框右侧展示 [ @︎ ] 按钮;
                                      # 文件选择弹窗按此过滤可选类型 (图片 png/jpg/jpeg/webp/gif/bmp
                                      # ≤10MB; 音频 wav/mp3/ogg/m4a/aac/flac ≤25MB;
                                      # 视频 mp4/mov/webm/mkv ≤50MB; 单次消息附件 ≤5)。
                                      # 客户端读取并 Base64 编码为 RFC 2397 Data URL 传输;
                                      # 跨设备 (远程且 client/server 设备不同) 时弹窗多出
                                      # 「本地/服务端」标签页, 选服务端文件只传路径, 由服务端
                                      # 自行读取编码 (见"客户端 UI / 多模态文件输入");
                                      # SQLite 写入数据库剥离 dataUrl 仅留元数据; 上下文压缩时旧附件
                                      # 降级为 [用户附带了图片/音频/视频] 纯文本标签
                                      #
                                      # video_input 另外在**服务端**生效 (三者同理): 未声明的类型
                                      # 不会收到对应附件 (绝大多数端点收到不支持的 `video_url`
                                      # 一类内容块直接整轮 400), 正文末尾改为一行
                                      # 「[附件未传给模型] N 个图片 (模型配置 image_input = false)…」
                                      # 并保留文件名/路径; 已写进上下文里的旧附件在请求前也会被剔掉
      model_context_max_token: 128000
      cache_control: false            # 是否在请求体里加 prompt 缓存断点
                                      # 仅 `type: anthropic` 生效: 在稳定前缀末尾
                                      # (系统提示 / 工具定义 / 最后一条正文消息) 加
                                      # cache_control 断点, 上游把这些内容缓存下来供后续
                                      # 请求命中 (费用与首 token 延迟都更低);
                                      # 默认关闭: 部分 Anthropic 兼容网关不认识该字段
      extra_headers:              # 额外 HTTP 请求头 (如自定义鉴权/网关原样转发)
        x-custom-header: "value"
      extra_api_config:           # 合并到请求 body 的扩展配置
        temperature: 0.7
      # 输出 token 上限自动发送 params.max_tokens: 普通模型发送 max_tokens,
      # 新模型 (o1/o3/o4/gpt-5 等) 自动切换为 max_completion_tokens 字段

  # 各模式/用途使用的模型名 (对应上面 list 中的 name; 原顶层 `use_model` 段)
  use:
    default: "my-model"           # 主模型
    subagent: "my-model"          # 子代理模型 (创建时固定到子代理会话; 未指定用主模型)
    acp: "my-model"               # ACP 服务模式模型
    train: "my-model"             # 训练模型
    train_scorer: "my-model"      # 训练评分模型
    train_optimizer: "my-model"   # 训练优化模型

mcp:
  list:
    - namespace: "agentxx.my_mcp"    # 命名空间统一写成 agentxx.<名字>: 不带前缀时自动补上
                                       # agentxx.protect.* 拒绝 (配置里写了就跳过该条目)
      url: "http://localhost:3000/mcp"
      timeout: 120                     # 工具调用整体超时 (秒, 0=不限制; 默认 120)
                                       # 内部固定超时: 单请求 60s / 初始化 10s

# 统一数据根目录 (留空/不配置 = 不持久化: 设置/会话/codegraph 仅存内存,
# 重启后无法恢复; 支持 ~ 与 ${VAR} 展开, 相对路径按工作目录解析)
# 特殊关键字 `default` (仅 tui/cli 模式): 使用当前系统数据目录
#   - Linux/macOS: ~/.agentxx/
#   - Windows: %APPDATA%/agentxx/
# 配置后数据子路径:
#   - {data_dir}/sqlite/global.db                     全局设置 (TUI 设置等)
#   - {data_dir}/sqlite/sessions/{sessionId}/          会话数据 (session.db, 含共享存储的 store 表)
#   - {data_dir}/sqlite/sessions/list.db               全局会话表 (会话列表基本信息)
#   - {data_dir}/plugins/data/{插件 id}/               插件自己的数据 (规划/索引/截图/媒体/下载)
#   - {data_dir}/plugins/installed/                    安装式插件落点 (预留)
# data_dir: ~/.agentxx

# 会话工作目录 (留空/不配置 = 使用进程当前工作目录, 即启动目录)
# - 支持 ~ 与 ${VAR} 展开, 相对路径按程序工作目录解析
# - 生效范围: permission.mode=ask 默认放行范围 / filesystem 工具与权限校验的
#   相对路径解析基准 / 命令执行子进程初始目录 / 插件 projectRoot (get_config;
#   如 codegraph 未配置 paths 时默认索引该目录)
# - 用途: server 部署与嵌入多实例 (FFI 多句柄) 场景下, agent 的工作目录跟随
#   配置而非进程启动目录 (workDir 为空时行为与旧版完全一致)
# work_dir: ${AGENTXX_WORK_DIR}

# 技能目录列表 (SKILL.md 渐进式发现与加载; 相对路径按工作目录解析)
skill:
  list:
    - "./skills"

# 会话与模型提示词语言 (zh-cn / en; 不支持 auto, 留空或不配置 = "en")
# - 属于可分发配置: 显式配置后, 客户端连接时携带的界面语言 (TUI 设置 `tui.lang`)
#   不再覆盖它; 未配置时客户端界面语言生效
# - 界面显示语言与它互不影响, 见 docs/zh-cn/design/configuration.md
# language: zh-cn

# 上下文文件列表 (Memory; 内容拼接到 system 消息末尾, 属于稳定前缀, 可命中上游 KV/前缀缓存)
memory:
  list:
    - "./AGENT.md"

# agent 会话委派开关 (默认 true; false 时不向模型注入 agentxx_agent_run /
# agentxx_agent_cancel / agentxx_agent_query 三个工具; 事件总线服务
# service.subagent.execute 仍注册, 程序内部路径如上下文压缩不受影响)
subagent:
  enable: true

# git worktree 模式 (默认 false)
# - 开启后注册 `agentxx_git_worktree` 工具 + 每轮注入 worktree 行为提示词:
#   提示模型在涉及代码修改的任务开始时创建独立 worktree 并绑定会话,
#   实现同仓库多会话并行开发互不影响 (详见下方 "Git Worktree 模式")
worktree:
  enable: false

# 插件配置 (列表段 `plugin.list`; 所有插件统一经 path 外置指定加载, 不区分内置/外置;
# 相对路径按程序工作目录解析为绝对路径; 编译产物位于 exec/plugins/<插件名>/;
# CodeGraph 即由此加载: 需编译启用 AGENTXX_ENABLE_PLUGIN_CODEGRAPH)
# - 段结构: `overwrite` 合并策略 (merge 默认 / replace) + `remove` 按 path 剔除继承项
plugin:
  list:
    - path: "./plugins/agentxx_codegraph"  # 插件动态库路径 或 插件目录 (含 plugin.yaml 时按清单分派)
      enabled: true                        # 默认 true
      sides: [agent, client]              # 运行端列表 (agent / client, 不写 = 两端都挂载; 只挂列出的端)
      config: ""                           # 插件配置文件路径或目录 (可选; 支持 ~ 与 ${VAR}, 相对路径按工作目录解析;
                                           # 主程序规范化为绝对路径后经 get_plugin_config_path 原样转给插件)
      args:                                # 插件参数 (主程序原样保存并整体传递, 字段语义由插件定义)
        # ---- agentxx_codegraph 参数 ----
        paths:                             # 加载(索引)路径列表 (可选, 可多个目录)
          - "/path/to/proj_a"
        ignore_paths:                      # 忽略路径列表 (支持 * 通配符; 命中即跳过)
          - "**/third_party/**"
        load_cwd: true                     # 未配置 paths 时默认加载当前工作目录
        use_gitignore: true                # 默认忽略 .gitignore 规则/.gitmodules 子模块/.git
                                           # 索引库: {data_dir}/plugins/data/agentxx_codegraph/sqlite/codegraph/<折叠路径>/index.db
                                           # (插件数据目录由主程序提供; data_dir 未配置时不写入磁盘、插件自动跳过)
    - path: "./plugins/agentxx_websearch"
      args:
        # ---- agentxx_websearch 参数 (搜索配置全在插件自己这里) ----
        api_url: "https://duckduckgo.com/html/?q={}"  # 传统搜索接口, `{}` 处填关键词
        convert_html2markdown: true                   # 接口返回 HTML 时转 Markdown
        # model:                                      # 配了就用模型搜索代替 api_url
        #   base_url: "https://api.example.com/v1"
        #   api_key: "${WEBSEARCH_API_KEY}"
        #   model_name: "speaker-1"
        #   read_chunk_timeout: 100

# 权限询问处理模式 (默认 ask, 见 PermissionMode)
# - ask:     当前工作目录内允许读写, 其他路径询问用户 (默认)
# - all_ask: 所有路径读写均询问用户
# - pass:    全部放行, 不询问
# - deny:    全部拒绝, 不询问
permission:
  mode: ask
  whitelist:      # 始终放行路径 (最长前缀匹配, 支持 * 通配; 优先级高于模式默认规则)
    list: []
  blacklist:      # 始终拒绝路径 (与白名单同路径时黑名单优先)
    list: []
```

> **Codex (Responses API) 配置示例**:
> ```yaml
> model:
>   list:
>     - name: "openai-responses"
>       type: "openai-responses"          # 使用 OpenAI Responses API (/responses)
>       base_url: "https://api.openai.com"  # 或 ChatGPT Codex 兼容网关
>       api_key: "${CODEX_API_KEY}"
>       model_name: "gpt-5-codex"
>       extra_api_config:                 # 可选覆盖: 推理强度 / 是否写入磁盘等
>         reasoning:
>           effort: "high"
> ```

环境变量加载优先级: `程序内置变量` > `--env 覆盖文件` > `.env 文件` > `系统环境变量` > 保留 `${VAR}` 原样。
程序内置变量 (main 启动时注入, 供 yaml `${VAR}` 展开使用):
- `${AGENTXX_WORK_DIR}`: 程序启动后的工作目录 (正斜杠格式)
- `${AGENTXX_EXEC_DIR}`: agentxx 可执行程序所在目录 (正斜杠格式)

**分层配置 (base + overlay)**:

agentxx 启动时按两层加载配置, 用于"全局默认配置 + 项目局部覆盖":

| 层 | 配置文件 | .env |
|----|----------|------|
| overlay (上层) | `--config` 指定 (默认 `{工作目录}/agentxx-config.yaml`) | `{工作目录}/.env`, 其次 overlay 配置所在目录/.env |
| base (底层) | `{data_dir}/agentxx-config.yaml` | `{data_dir}/.env` |

- base 目录取自 overlay 的 `data_dir` (支持 `~` / `${VAR}` / 相对路径 / `default` 关键字);
  overlay 未配置 `data_dir` 或 overlay 配置不存在时取系统数据目录
  (Linux/macOS: `~/.agentxx/`, Windows: `%APPDATA%/agentxx/`) —— 即工作目录无配置时
  直接加载数据目录下的配置
- 只加载一层 base (base 内的 `data_dir` 不再向下查找)
- base 与 overlay 指向同一文件 (如 `--config <data_dir>/agentxx-config.yaml`) 时只加载一次,
  不会因"同一配置当成两层"而出现重复条目
- base 配置缺失/解析失败仅告警跳过 (不影响 overlay 启动); overlay 配置解析失败则报错退出
- 定位 base 用的 `data_dir` 仅由 overlay 的环境变量展开 (base 的 `.env` 此时尚未加载);
  两层合并后的最终 `data_dir` 用合并后的环境变量解析

**列表段结构** (`model` / `plugin` / `mcp` / `skill` / `memory` /
`permission.whitelist` / `permission.blacklist`):

```yaml
model:
    overwrite:                 # 与 base 的合并策略 (可省略; 默认 mode: merge)
        mode: merge            # merge(默认: 继承并叠加 base) | replace(整段只用本层)
        remove:                # 可选: 从合并结果中剔除的条目 (按身份匹配)
            - old-model
    list:                      # 本层条目 (可省略 = 空列表)
        - name: my-model
          type: openai
    use:                       # model 段专属: 各用途使用的模型名 (原顶层 use_model)
        default: my-model
plugin:
    overwrite: {mode: merge, remove: [agentxx_codegraph]}
    list:
        - path: builtin://agentxx_filesystem
skill:
    overwrite: {mode: replace}  # 只用本层技能列表 (不写 list = 清空继承)
    list: [./skills]
permission:
    mode: ask
    whitelist:
        overwrite: {mode: merge, remove: [/home/other]}
        list: [/workspace]
```

- 段值必须是映射; 旧写法直接给列表 (`skill: [a, b]`) 或空字符串 (`skill: ""`)
  已不再支持, 会记警告并忽略该段
- `remove` 匹配身份: `model` 按 `name`; `plugin` 按 `path`
  (`name` 与 `builtin://<name>` 写法也可匹配); `mcp` 按 `namespace`;
  `skill` / `memory` / 权限名单按字符串本身 (按原始文本比较, 不展开 `${VAR}`)
- `remove` 在两种模式下都生效 (从最终结果中剔除, 含本层 `list` 中的条目);
  未匹配到任何条目时记警告
- 策略只由 overlay 层生效 (base 作为底层没有继承对象, 其 `overwrite` 忽略)
- 清空 base 的某个列表段: `overwrite: {mode: replace}` + 不写 `list`
- 旧键 `models` / `plugins` / `use_model` 已删除: 改用 `model.list` / `plugin.list` /
  `model.use`; 它们会按未知顶层键告警并忽略。

**其他配置段的合并规则** (base 为底, overlay 覆盖; 仅 overlay 出现的键才覆盖 base):

| yaml 键 | 规则 |
|---------|------|
| 标量 (`data_dir` / `work_dir` / `subagent.enable` / `worktree.enable` / `permission.mode` 等) | overlay 覆盖 |
| 映射 (`permission` 其余键 / `subagent` / `worktree`; 模型条目的 `extra_headers`、`extra_api_config`; 插件条目的 `args`) | 逐键递归合并, 同键 overlay 覆盖; 映射内的列表整体覆盖 |
| 列表段 (见上方段结构) | 按 `overwrite` 策略: 默认按键归并 (身份同 `remove` 匹配规则) 或追加去重; `mode: replace` 则整段不继承 |
| 其他列表 | overlay 整体覆盖 |
| 显式空值 (`key:` 无内容 = null) | 视为该层未配置, base 项保留 |

`.env` 变量: 同名变量舍弃 base 值 (overlay 优先), 查找顺序扩展为
`程序内置变量` > `--env 覆盖文件` > `overlay .env` > `base .env` > `系统环境变量`;
合并后的变量同时用于展开**两层** yaml 的 `${VAR}` (即 base 配置可引用项目 `.env` 中的密钥)。

示例 (全局配置放数据目录, 项目配置放项目目录):

```yaml
# ~/.agentxx/agentxx-config.yaml (base: 全局模型/插件/技能)
data_dir: default
model:
    list:
        - name: gpt-5
          type: openai-responses
          base_url: https://api.example.com
          api_key: ${LLM_API_KEY}      # 密钥放 ~/.agentxx/.env
          model_name: gpt-5
    use:
        default: gpt-5
skill:
    list:
        - ~/.agentxx/skills
plugin:
    list:
        - path: builtin://agentxx_codegraph
        - path: builtin://agentxx_system_monitor
```

```yaml
# {项目}/agentxx-config.yaml (overlay: 仅写项目差异)
data_dir: default                # 用于定位 base (~/.agentxx/)
skill:
    overwrite:
        mode: merge              # 默认值, 可省略
        remove: [~/.agentxx/skills]  # 本项目不加载全局技能
    list:
        - ./skills
permission:
    mode: pass                   # 覆盖 base 的 permission.mode
model:
    list:
        - name: gpt-5
          model_name: gpt-5.1    # 同名模型: 只覆盖该字段, base_url/api_key 保留
plugin:
    overwrite:
        remove: [agentxx_codegraph]  # 本项目不需要 base 的代码索引插件
    list:
        - path: builtin://agentxx_planning
```

启动日志会输出实际生效的两层路径与 `.env` 合并统计，并逐个给出 `model.use.*`
的来源层，便于确认“改的是哪一层生效了”:

```
[Config] Loaded layered config: base=~/.agentxx/agentxx-config.yaml + overlay=agentxx-config.yaml (overlay overrides base)
[Config] Loaded 2 variables from .env (base .env: 2, dropped by overlay: 1)
[Config] model.use.default: 'gpt-5' (overlay overrides base 'gpt-4.1')
[Config] model.use.subagent: 'gpt-5-mini' (base)
```

### 命令行使用

```bash
agentxx [mode] [options]
```

**模式:**

| 模式 | 说明 |
|------|------|
| `tui` | TUI 交互模式 (默认) |
| `cli` | 命令行 stdio 交互模式 |
| `server` | 启动 WebSocket agent 服务 |
| `jsonl` | stdin/stdout 逐行 JSON (Wire 协议) 一次性运行模式 (见下) |
| `acp` | ACP stdio 服务模式 |
| `train` | 训练模式 |

**选项:**

| 选项 | 说明 |
|------|------|
| `-h, --help` | 显示帮助 |
| `-v, --version` | 显示版本信息 (`Agentxx v<版本>`, 版本常量见 `agentxx/version.h`) |
| `--config <path>` | 配置文件路径 (默认: agentxx-config.yaml) |
| `--env <path>` | 覆盖式环境变量文件路径 |
| `--agent <url>` | 远程 agent server 地址 (ws://host:port/agent) |
| `--token <token>` | 认证 token (也可由 url 查询串携带: `ws://host:port/agent?token=xxx`) |
| `--model <model>` | 远程模型名称 |
| `--host <host>` | 服务监听地址 (默认: 127.0.0.1) |
| `--port <port>` | 服务监听端口 (默认: 7007) |
| `--session-id <id>` | `jsonl` 模式使用的会话 id (默认自动生成, 见 `hello_ack`) |
| `--train-root <dir>` | 训练模式的项目根目录 (默认从可执行文件位置向上找含 `agent/` 与 `resource/` 的目录) |
| `--train-testcases <file>` | 训练模式的额外用例文件 (默认 `./training_testcases.json`, 存在就追加到目录用例后面) |
| `--train-top-k <N>` | 训练保留的 top N 个 prompt 变体 (默认 100) |
| `--train-mutate-count <N>` | 每轮选取多少个做变异 (默认 5) |
| `--train-children <N>` | 每个选中变体生成几个子代 (默认 2) |
| `--train-convergence <0~1>` | 收敛阈值 (默认 0.7) |
| `--train-quiet` | 训练时不打印详细日志 |

**典型用法:**

```bash
# 本地 TUI 模式 (同进程 client + agent)
agentxx tui --config agentxx-config.yaml

# 本地 CLI 模式
agentxx stdio --config agentxx-config.yaml

# 启动 WebSocket 服务
agentxx server --host 0.0.0.0 --port 17000 --config agentxx-config.yaml

# 连接远程 agent (TUI)
agentxx tui --agent ws://192.168.1.100:17000/agent --token xxx

# 连接远程 agent (CLI)
agentxx stdio --agent ws://192.168.1.100:17000/agent?token=xxx

# JSONL 一次性运行 (脚本/其它语言驱动; 见 "JSONL 模式" 一节)
agentxx jsonl --config agentxx-config.yaml < request.jsonl > response.jsonl

# ACP stdio 服务
agentxx acp --config agentxx-config.yaml

# 训练模式
agentxx train --config agentxx-config.yaml
```

### JSONL 模式 (脚本驱动)

`jsonl` 模式与 `server` 模式共用同一套 Wire 协议与同一份端点和会话运行时, 只把传输换成
stdin/stdout 的逐行 JSON, 让外部脚本或其它语言的进程直接驱动一个会话 (无需 WebSocket,
也无需写 C++ 客户端):

```
stdin  : 一行一条 client → server 消息 (hello / session_focus / user_input / cancel / select_model ...)
stdout : 一行一条 server → client 消息 (hello_ack / reply / delta / turn_result ...)
stderr : 日志与诊断 (不混进 stdout, 保证 stdout 可逐行解析)
```

报文格式与 WebSocket 传输完全一致 (同一份 `WireMessage` 定义, 见
[wire-protocol-fields.md](wire-protocol-fields.md)), 只是分帧方式不同。

约定:

- **地址由对端填写**: 消息带 `agentId` 与 `sessionId`。`agentId` 内置根固定为 `root`;
  `sessionId` 是任意字符串, 第一次 `session_focus` 时服务端按需建出会话运行时。握手后先发
  `session_focus{agentId, sessionId, historyTail: 0}` 关注要用的会话，其中 `historyTail: 0` 表示完整同步,
  服务端回 `reply`，`data` 带 `workDir` / `title`，并推该会话的 `sync` 等状态
- **响应不等于轮次完成**: `user_input` 的应答是 `reply`，`data.status` 为 `started` / `queued` /
  `steered` 等只表示输入已受理, 轮次结束以 `turn_result` 为准 (`hasError` / `interrupted` /
  `errorMessage`); 进程退出码只表示"是否正常跑完", 不表示轮次结果
- **一次性运行**: stdin EOF 后不再受理新输入, 但连接保留，进行中的轮次与排队输入的推送照常写出，
  等它们跑完 (默认最多 300 秒) 再退出; 收到 `SIGINT`/`SIGTERM` 时同样收尾, 但等待时限很短
  (5 秒, 不等长轮次跑完)
- 非法行不会中断会话: 本端回一条 `{"type":"error","code":"bad_frame","message":...}`
  后继续读下一行; 空行忽略
- **支持携带多模态附件 (attachments)**: `user_input` 可携带附件列表 (每个附件包含 `type`:
  image|audio|video, `display_name`, `mime_type`, `size_bytes`, `data_url` 或 `path_or_url`)。
  服务端受理前校验: 超过大小限制 (图片 10MB, 音频 25MB, 视频 50MB) 以 `attachment_too_large`
  拒绝, 单条消息超过 5 个附件以 `too_many_attachments` 拒绝，应答 `reply` 的 `ok=false`,
  `data.status="rejected"`, `data.reason` 为上述原因
- 连接阶段与 WS 一致: 未握手前只接受 `hello`；其余带 `requestId` 的请求回 `reply`
  `reason="invalid_state"`, 并推一条 `error{code:"not_handshaken"}`

最小示例:

```bash
printf '%s\n' '{"type":"hello"}' \
              '{"type":"session_focus","agentId":"root","sessionId":"s1","historyTail":0,"requestId":1}' \
              '{"type":"user_input","agentId":"root","sessionId":"s1","text":"你好","requestId":2}' \
  | agentxx jsonl --config agentxx-config.yaml \
  | jq -c 'select(.type=="reply" or .type=="turn_result")'
```

实现位置: 传输层 `agent/lib/{include/agentxx/agent/io,src/agent/io}/jsonl_io_transport.*`
(`JsonlAgentIOTransport` + 单行编解码 `jsonlEncodeMessage` / `jsonlDecodeLine`),
运行模式 `agent/client/src/io/jsonl/jsonl_mode.cpp`。
测试模块: `jsonl_mode` (分帧与传输联调)、`jsonl_runner` (一次性运行收尾与 stdout 纪律)。

### 作为库使用

```cpp
#include "agentxx/agent/code_agent.h"

auto config = std::make_shared<agentxx::agent::AgentConfig>();
config->model.baseUrl   = "https://api.openai.com";
config->model.apiKey    = "sk-...";
config->model.modelName = "gpt-4";

agentxx::agent::CodeAgent agent(config);

asio::co_spawn(*agent.ioCtx, [&]() -> asio::awaitable<void> {
    co_await agent.init();

    // 单轮对话 (非流式, 返回完整输出文本)
    auto result = co_await agent.runSingleInputAsync("session_1", "Hello!");

    // 会话执行一轮对话 (流式增量经 io 端点推送; io 传 nullptr 为 headless 模式)
    auto turn1 = co_await agent.runTurnAsync("session_1", "Hi", io);
    auto turn2 = co_await agent.runTurnAsync("session_1", "Tell me more", io);

    // 自定义消息调用 (可带 system prompt, 返回完整输出)
    std::vector<neograph::ChatMessage> msgs = {
        {.role = "system", .content = "You are helpful."},
        {.role = "user", .content = "Hello"},
    };
    auto output = co_await agent.runOverMsgsTurnAsync("session_2", msgs);
}, asio::detached);

agent.ioCtx->run();
```

---

## 架构设计

### 整体架构

```
┌─────────────────────────────────────────────────────────────────┐
│                        Client 层                                │
│  ┌──────────┐  ┌──────────┐  ┌──────────────────────────────┐  │
│  │ TUIClientAgentIO │  │StdIOClientAgentIO│  │   Remote Client (WS)         │  │
│  │  (FTXUI) │  │ (stdio)  │  │   WsAgentIOTransport         │  │
│  └────┬─────┘  └────┬─────┘  └──────────┬───────────────────┘  │
│       │              │                   │                      │
│       └──────────────┼───────────────────┘                      │
│                      │ ClientAgentIOBase                        │
│                      │ (sendToPeer/onPeerMessage/onDelta/       │
│                      │  requestSessionFocus/...)                │
├──────────────────────┼──────────────────────────────────────────┤
│               Transport 层 (AgentIOTransportBase)               │
│  ┌─────────────────────────────────────────────────────────┐    │
│  │  ChannelAgentIOTransport (进程内, 零序列化 Channel)      │    │
│  │  WsAgentIOTransport (跨进程/设备, JSON over WebSocket)   │    │
│  │  connect() / recv() / send() / close() / alive()        │    │
│  └─────────────────────────────────────────────────────────┘    │
├─────────────────────────────────────────────────────────────────┤
│                        Agent 层                                 │
│  ┌─────────────────────────────────────────────────────────┐    │
│  │  控制面 /agent WS 路由 / HostEndpoint (host 级连接端点)    │    │
│  │  HostEndpoint: 连接表/关注集合/路由 ─ AgentEndpoint (每根)  │    │
│  │  SessionRuntime (每会话): 队列/delta 缓冲/重放/grace period │    │
│  └──────────────────────┬──────────────────────────────────┘    │
│                         │                                       │
│  ┌──────────────────────▼──────────────────────────────────┐    │
│  │              BaseAgent / CodeAgent                       │    │
│  │  ┌─────────────────────────────────────────────────┐    │    │
│  │  │              GraphEngine (ReAct Loop)            │    │    │
│  │  │                                                  │    │    │
│  │  │  __start__ → agent_start → llm → [has_tools?]   │    │    │
│  │  │                              ↑         │         │    │    │
│  │  │                              └── tools ←┘         │    │    │
│  │  │                                        │         │    │    │
│  │  │                                   agent_end      │    │    │
│  │  │                                        │         │    │    │
│  │  │                                     __end__      │    │    │
│  │  └─────────────────────────────────────────────────┘    │    │
│  │                                                          │    │
│  │  BaseAgent: 核心基础设施 + ReAct 循环 + 会话执行         │    │
│  │  CodeAgent: 继承 BaseAgent, 添加编程工具/中间件          │    │
│  │                                                          │    │
│  │  ┌────────────┐ ┌────────────┐ ┌────────────────────┐   │    │
│  │  │ ModelCall  │ │ Toolcall   │ │ AgentStart/End     │   │    │
│  │  │ WrapNode   │ │ WrapNode   │ │ WrapNode           │   │    │
│  │  └─────┬──────┘ └─────┬──────┘ └────────┬───────────┘   │    │
│  │        │              │                  │               │    │
│  │  ┌─────▼──────────────▼──────────────────▼───────────┐   │    │
│  │  │           Middleware Stack (栈式中间件)             │   │    │
│  │  │  SubagentManager → Summarization → Permission      │   │    │
│  │  │  → Skill → MemoryFile → LogPrint                   │   │    │
│  │  │  (planning/worktree 为插件+工具形态, 非中间件)       │   │    │
│  │  └───────────────────────────────────────────────────┘   │    │
│  │                                                          │    │
│  │  ┌───────────────────────────────────────────────────┐   │    │
│  │  │                    Tools                           │   │    │
│  │  │  Filesystem | Command | Web | RAG | CodeGraph     │   │    │
│  │  │  Planning | SubAgent | ShareStore | MCP | ...     │   │    │
│  │  └───────────────────────────────────────────────────┘   │    │
│  │                                                          │    │
│  │  ┌───────────────────────────────────────────────────┐   │    │
│  │  │                  Providers                         │   │    │
│  │  │  OpenAIProvider | AnthropicProvider                │   │    │
│  │  │  ModelProviderRegistry (运行时模型切换)             │   │    │
│  │  └───────────────────────────────────────────────────┘   │    │
│  └──────────────────────────────────────────────────────────┘    │
│                                                                  │
│  ┌──────────────────────────────────────────────────────────┐    │
│  │                   EventBus (事件总线)                      │    │
│  │  EventStream<T> (单向) | RequestResponseStream<Req,Resp>  │    │
│  │  Topics: Token/ToolCall/Interrupt/Permission/Subagent/... │    │
│  └──────────────────────────────────────────────────────────┘    │
│                                                                  │
│  ┌──────────────────────────────────────────────────────────┐    │
│  │                   Protocol Servers                        │    │
│  │  McpServer | A2aServer | StdioAcpServer                  │    │
│  └──────────────────────────────────────────────────────────┘    │
│                                                                  │
└──────────────────────────────────────────────────────────────────┘
```

### 数据流

#### 同进程模式 (Channel 直连)

```
User Input → TUIClientAgentIO/StdIOClientAgentIO
    → ClientAgentIOBase.sendUserInput() (WireUserInput 带 agentId + sessionId + requestId)
    → ChannelAgentIOTransport::send() (client 端, 零序列化)
    → ChannelAgentIOTransport::recv() (server 端)
    → HostEndpoint::serveTransport → onConnectionMessage (按地址路由)
    → AgentEndpoint::routeSessionMessage → SessionRuntime::handleUserInput
    → SessionRuntime::run() → BaseAgent.runTurnAsync(…, io = 会话运行时自身, 它实现 SessionIO)
        → GraphEngine (ReAct Loop)
            → ModelCallWrapNode → OpenAI/Anthropic Provider → LLM API
            → ToolcallWrapNode → Tools (filesystem/command/web/...)
        → Delta 事件流
    → SessionIO::publish() → SessionRuntime::publishFromSession()
        (新 delta 写入重放缓冲后交 HostEndpoint::publishSession 只发关注该会话的连接)
    → ChannelAgentIOTransport::send() (server 端)
    → ChannelAgentIOTransport::recv() (client 端)
    → TUIClientAgentIO/StdIOClientAgentIO.onPeerMessage() → onDelta() (protected 被动回调)
    → UI 渲染
```

#### 远程模式 (WebSocket)

```
User Input → TUIClientAgentIO/StdIOClientAgentIO
    → ClientAgentIOBase.sendUserInput()
    → WsAgentIOTransport::send() (client, JSON 序列化)
    → WebSocket 网络传输
    → 控制面 /agent WS 路由 → 鉴权 → serveTransport (交给 host 端点)
    → HostEndpoint::serveTransport (WsAgentIOTransport, JSON 反序列化)
    → onConnectionMessage → AgentEndpoint → SessionRuntime (同上)
    → HostEndpoint::publishSession (新 delta 写入重放缓冲后转发)
    → WsAgentIOTransport::send() (server, JSON 序列化)
    → WebSocket 网络传输
    → WsAgentIOTransport::recv() (client, JSON 反序列化)
    → TUIClientAgentIO/StdIOClientAgentIO.onPeerMessage() → onDelta() (protected 被动回调)
    → UI 渲染
```

> 两种模式的结构完全一致 (client 端点 + `HostEndpoint`/`AgentEndpoint`/`SessionRuntime` +
> transport), 仅 transport 实现不同。**强制 transport**: 两端点之间通信必须经 transport,
> 不存在无 transport 的直连模式; `runTurnAsync(io=nullptr)` 的 headless 场景除外 (无 io 即无
> 实时增量输出, 展示历史照常写入会话)。`HostEndpoint` 可以一条客户端连接都没有 (本地运行壳不建客户端端点时经
> `submitLocalMessage` 本地投递): 此时没有事件输出, 输入经会话运行时的 `submitTurnInput` /
> 本地投递送入, 客户端断开默认不停止会话 (可选开关见
> `EndpointConfig::stopWhenAllClientsDisconnected`)。

### 核心设计模式

#### 1. Graph Engine + ReAct Loop

BaseAgent 的核心执行引擎基于 NeoGraph 图引擎，构建 ReAct (Reasoning + Acting) 循环：

```
__start__ → agent_start → llm → [conditional: xx_has_tool_calls?]
                                  ├─ yes → tools → llm (循环)
                                  └─ no  → agent_end → __end__
```

- **agent_start**: 初始化会话状态、注入 system prompt、刷新临时数据
- **llm (ModelCallWrapNode)**: 调用 LLM API，支持动态模型切换、消息修复、重试
  - 重试策略见 `nodes/llm_error.h`：**任何失败都重试**，`llm.max_retry` 是次数上限的
    唯一来源，取消除外；错误分类只决定退避等待，例如网络 1s / 超时与未知 2s / 服务端 3s /
    限流 5s，`retry-after` 优先；它**不参与"值不值得重试"的判断**
  - 网络/传输层故障单列一类，判在所有状态码规则之前，只为拿最短退避：连接/读写、域名
    解析、TLS 与证书、代理与隧道、HTTP/2 流控、平台 socket 错误码、响应流没走完的
    `| stream: ...` 诊断后缀；这类文本里同时出现的 `401`/`403`/`400` 状态码或鉴权字样
    不会改变分类
  - 不要按错误文本或网络响应做"这类不重试"、"上下文超限 → 先压缩再重试"的判断：
    前者会把本来重试一次就能过去的失败直接结束本轮；后者经常误判，因为 400/413 与
    `context length` 一类字样并不等于真超限，误判的代价是白压缩一次历史，信息真的
    丢了。上下文长度只由自动压缩处理，超过模型上限 75% 时由
    `SummarizationMiddlewareHandle` 触发
  - 本轮循环路由由节点按"是否有 tool_calls"返回 `Command.goto_node` (tools / agent_end)
    给出；默认图只用静态默认边，不声明条件边，`xx_autoRoute=false` 可关闭该行为，
    交给图定义的条件边接管
  - 图定义用条件边时请使用 `xx_has_tool_calls`，它读会话上下文影子通道
    `xx_messagesMeta.last_assistant_tool_calls`，**不要**用内置 `has_tool_calls`，
    它读图状态的 `messages` 通道，而 agentxx 的上下文由会话持有，恒为 false
- **tools (ToolcallWrapNode)**: 分发执行工具调用，支持自动压缩输出
- **agent_end**: 清理临时数据、保存状态
- **Node events**: 每个节点执行时发出 NodeStart/NodeEnd 事件，传递节点名称

#### 2. 栈式中间件 (WrapHandleBaseNode)

中间件以栈式顺序执行，类似 HTTP 中间件：

```
start1 → start2 → start3
            ↓         ↓
          error     baseRun
            ↓         ↓
end1  ←   end2  ←   end3
```

- 每个中间件实现 `onHandleStart` / `onHandleEnd` 回调 (可分别挂载到 agent_start、modelcall、toolcall)
- start 阶段异常时跳过 baseRun，直接执行对应的 end
- 支持 `neograph::graph::CancelledException` / `NodeInterrupt` 的重新抛出
- 中间件按会话 (sessionId) 维护独立 State
- 实际注册栈 (按 `handles` 压入顺序; BaseAgent 先压 SubagentManager/Summarization/Permission,
  CodeAgent 再压 Skill/MemoryFile/LogPrint): SubagentManager → Summarization → Permission
  → Skill → MemoryFile → LogPrint。planning (`agentxx_planning` 插件, 经 prompt 接口表
  注入 `appendSystemPrompts[plugin.planning]`) 与 worktree (CodeAgent 初始化期静态追加 system
  prompt + `agentxx_git_worktree` 工具) 均为插件/工具形态, 不再是独立中间件
  (历史 `PlanningMiddleware` / `WorktreeMiddleware` 已移除)

#### 取消设计 (CancelToken 双通道)

取消基于 `neograph::graph::CancelToken` (每轮次创建, 存于 Session)，两条传播路径：

1. **轮询检查点 (主路径)**: 在逻辑边界手动调用 `throw_if_cancelled()` / `is_cancelled()`，
   取消点可控、异常路径可预期：
   - graph 每个 super-step 之间 (engine)
   - toolcall 分发前 / 每个 tool 执行前后 (ToolcallWrapNode)
   - LLM 调用前、重试等待后 (ModelCallWrapNode)
2. **asio 信号中断 (仅限可安全中止的耗时 IO)**: `CancelToken::cancel()` 经绑定的
   executor emit `cancellation_signal`，中断正在进行的 LLM HTTP 流、socket 读写、定时器等，
   在 co_await 点表现为 `system_error(operation_aborted)`。这是唯一允许产生
   `operation_aborted` 的场景。

边界转换规则 (exception.h `isCancelAbort` / wrap_handle.h)：

- `operation_aborted` + 令牌已取消 ⇒ 转换为 `neograph::graph::CancelledException` 向上传播 (取消语义)；
  `catchError/catchErrorAsync` 传入 cancelToken 参数启用该转换
- `operation_aborted` + 令牌未取消/无令牌 ⇒ 按超时错误处理 ("timeout: ...")
- 所有 catch-all / `catch(std::exception&)` 站点必须先重抛
  `neograph::graph::CancelledException` / `NodeInterrupt`，禁止忽略取消信号 (EventStream::publish、
  WrapHandleBaseNode、catchError 等均遵循)
- tool 经 `ContextualAsyncTool` 接收 `ToolExecutionContext{cancel_token}`，
  可轮询取消或传播到其传输层；toolcall 被取消时已完成的 tool 结果暂存
  graphData (interruptToolcallCache) 后再重抛
- 线程池卸载 (`offloadCancellableAsync`): 工作线程同步执行不挂起, asio 信号无法抢占,
  等待方 co_await 也不会提前返回 —— 带 CancelToken 的重载额外启动 watcher 协程
  轮询令牌, 取消时置位 cancelFlag, 使 "会话取消 -> 工作线程轮询退出" 的通知生效
  (filesystem_list/glob/grep 已接入)
- **插件事件驱动取消 (`CancelRegistry`)**: 针对跨进程命令执行 (如 `agentxx_execute_command` 的 bash/PowerShell 子进程) 与长耗时插件任务，单纯休眠轮询无法及时打断阻塞中的子进程。框架在 `plugin_kit.h` 提供了实例级 `CancelRegistry` 机制：
  - 任务启动时通过 `registerCallback(sessionKey, cb)` 注册取消动作，例如向子进程组发送 `SIGKILL` / `TerminateProcess` 并关闭输出管道，同时获取 `ScopedRegistration` RAII 守卫；
  - 主程序触发取消或重置时，即时调用已注册的取消动作，内部通过排他互斥锁与生命周期状态标记保证即使任务正在退出也不会发生回调访问已悬挂对象的竞争；
  - 若注册时会话已处于取消态，立即在锁外同步执行取消回调，避免错过时机；新轮次开始时由 `PluginBase` 自动监听 `plugin.agentxx.round_start` 清空会话取消标记。

不可中断段 (收尾/持久化) 不依赖"异常恰好没传到"，需显式防护：
catch `neograph::graph::CancelledException` → 完成必要收尾 → rethrow，或用
`asio::this_coro::reset_cancellation_state` 过滤取消信号。

#### 3. AgentIOBase / ClientAgentIOBase 端点模型 + Transport 层

两端点都通过 `AgentIOTransportBase` 传输层通信: 服务端端点是 `HostEndpoint` (继承 `AgentIOBase`),
client 端点是 `ClientAgentIOBase` 的子类 (`TUIClientAgentIO` / `StdIOClientAgentIO` /
`EmbeddedClientAgentIO`)。`AgentIOBase` 只管一个端点与它的对端之间的连接处理 (收包循环与按连接
发送), 连接状态归各自子类: client 端点只连一个对端, 服务端端点的连接表在 `HostEndpoint` 里。
两端点之间为对称消息传递: **发送经 `sendToPeer()` (唯一出站口), 接收经
`runTransportLoop()` → `onPeerMessage()` 分发到 protected 被动回调**。
接口按角色标注: [双向] / [client] / [server]：

```
AgentIOBase (连接处理: 收包循环与按连接发送)
    ├── nextReqId() [双向]        → 分配请求序号 (请求带 requestId 且必有一条 reply)
    ├── sendOnConnection() [双向] → 经一条连接发送 WireMessage (static; 判空、判活、比较发送状态)
    ├── serveConnection() [双向]  → 收包循环: 从 transport 读消息交 onConnectionMessage, 结束后调
    │                                 onConnectionClosed (子类 co_await 调用)
    └── (protected)
        ├── onConnectionMessage() [双向] → 收到一条消息 (子类按连接分发)
        └── onConnectionClosed() [双向]  → 连接已结束 (子类清理该连接的状态)

ClientAgentIOBase : AgentIOBase (client 端点: TUIClientAgentIO / StdIOClientAgentIO / EmbeddedClientAgentIO)
    ├── sendToPeer() [client]        → 发送 WireMessage 到对端 (virtual, 唯一出站口;
    │                                  须已设置 transport, 否则记错误日志并丢弃)
    ├── setTransport() / transport() / setEventSink() [client] → transport 与事件接收器注入
    ├── runTransportLoop() [client]  → 收包循环: 经 serveConnection 读消息交 onPeerMessage
    ├── requestCancel() [client]     → 请求取消 (返回 requestId)
    ├── requestSessionFocus() / requestSessionUnfocus() [client] → 关注 / 取消关注一个会话
    │                                  (关注参数按会话记下, 重连后据此重新关注)
    ├── requestSelectModel() [client] → 请求切换会话模型
    ├── requestAppendComponentInfo() [client] → 拉取启动信息 (Plugin/MCP/Skill/Memory)
    ├── requestViewMessagesPage() / requestSessionListPage() / requestRenameSession() [client]
    ├── requestPluginDataUp() [client] → 插件数据上行
    ├── sendUserInput() [client]     → 发送用户输入
    ├── setAgentId() / agentId() [client] → 默认根 id (取 hello_ack 里 primary 的根)
    ├── onServerReady() / onRuntimeStopping() / onServerProgress() [client] → 运行壳通知
    └── (protected)
        ├── onPeerMessage() [client] → 收消息分发 (默认分发到下面四个回调, 子类覆写扩展)
        ├── onDelta() / onSync() [client] → 增量事件 / 完整同步 (仅由 onPeerMessage 分发, 外部不得直调)
        ├── onTurnResult() / onContextStats() [client] → 轮次结束通知 / 上下文统计更新
        ├── handleHelloAck() [client] → 首次只记下; 传输层重连后再收到时按上次关注的参数
        │                                 给每个会话重发关注 (带上次的序号续传)
        ├── handlePendingInterrupts() [client] → 对比新旧待处理中断列表, 调下面两个回调
        └── onInterruptAppeared() / onInterruptDisappeared() [client] → 新出现 / 消失一条中断
                                           (子类实现怎么问用户: 界面弹窗、命令行问答、插件事件)

SessionRuntime 实现 SessionIO (会话运行时, 也是交给 BaseAgent 的会话输出口)
    ├── SessionIO::publish() → SessionRuntime::publishFromSession():
    │      新产出的 Delta (seq 单调守卫) 先写入重放缓冲再交 HostEndpoint::publishSession
    │      (只发关注该会话的连接); 重放 delta (seq <= 缓冲尾) 不重复入缓冲;
    │      缓冲按条数上限裁剪 (deltaBufferCap=4096), 超限丢最旧 → 客户端按 seq 缺口回退完整 sync
    ├── SessionIO::requestInterrupt() → 登记到主程序的待处理中断表 (写源会话 Tip、向所有连接推全量
    │                        列表并等 WireInterruptResponse; 超时或会话结束时失效/取消)
    ├── SessionIO::interruptTimeout() / onViewMessagesReplaced() / hasConfirmedValues()
    ├── SessionIO::registerSessionBus() / unregisterSessionBus() → 与会话级 EventBus 绑定/解绑
    ├── SessionRuntime::run() → 驱动循环: 取输入 → 执行轮次 → 推送结果
    ├── SessionRuntime::stop() → 停止驱动循环 (关闭输入 channel/取消轮次/fail pending)
    └── SessionRuntime::handleGetViewMessages() → 历史分页请求: 按绝对下标取段 [before-count, before)
           (经 Session::collectViewRange: 内存窗口没有时回库读页), 回 reply.data =
           {startIndex, totalCount, messages[]} (append-only 下标恒定无竞态; 页读不全 /
           会话不匹配回空页, count=0 用默认页大小 100)

HostEndpoint / AgentEndpoint (服务端连接与路由; 每个 AgentHost 一个端点)
    ├── connections_ (ConnectionTable) → 每条连接一条记录: role (Ui / Control), capabilities,
    │                    handshaken, 超时/缓冲覆盖参数, host tool 名表, 关注集合
    │                    (SessionKey{agentId, sessionId} → FocusState{historyTail}),
    │                    进程级广播订阅 (tokens / pending); 断线删掉这条记录就全清掉
    ├── fanout_ (SessionEventFanout) → 出站分发 (publishSession / publishAll / replyOk / replyFail)
    │                    与会话事件观察者
    ├── agents_ → agentId → AgentEndpoint
    │      ├── sessions_ (AgentSessionDirectory) → sessionId → SessionRuntime (+ 退役列表)
    │      ├── modelPermissions_ (AgentModelPermissions) → 模型清单/增删、权限状态与权限事件订阅
    │      ├── hostTools_ (AgentHostToolBridge) → host tool 调用/应答/注册表同步
    │      └── routeSessionMessage() → 按 sessionId 找到/建出 SessionRuntime 再转发;
    │             handleListSessions / RenameSession / ModelAdd / ModelRemove / PermissionSet /
    │             HostToolRegister / HostToolUnregister / GetAppendComponentInfo / PluginDataUp
    ├── onConnectionMessage(): hello / broadcast_watch / reply 在 host 级处理;
    │      agent 级按 agentId 找 AgentEndpoint; 会话级按 (agentId, sessionId) 转 SessionRuntime
    ├── 出站: publishSession (只发关注该会话的连接) / publishAgent / publishHost
    ├── replyOk / replyFail → 统一 WireReply (按请求 requestId 只回发起连接)
    └── 根挂载/卸载 → 更新 agents_, 广播 agent_list, 清掉该根的全部关注项与 host tool 登记

AgentIOTransportBase (传输层抽象)
    ├── connect(hello)     → 建立连接并发送握手
    ├── recv()             → 接收 WireMessage (协程阻塞)
    ├── send(msg)          → 发送 WireMessage
    ├── close()            → 关闭传输
    └── alive()            → 传输是否存活
```

事件产出路径: `BaseAgent` 进程内直调其轮次输出口 (`SessionIO`, 由 `SessionRuntime` 实现) ——
增量事件经 `io->publish(delta)` 推送 (会话运行时缓冲后经 host 端点转发
关注该会话的 client), 上下文统计经 `io->publish(context_stats)`; BaseAgent 不关心
transport 细节。`runTurnAsync(io=nullptr)` 为 headless 模式, 不产出实时增量事件,
展示历史与轮次统计仍写入会话; 内部路径 (`runInternalAsync`) 与子代理同样没有 IO 端点,
经统一轮次核心走同一条流程。

##### EventBridge: GraphEvent → 会话增量 Delta + EventBus 适配层

`EventBridge` 是 BaseAgent 与 neograph 引擎之间的唯一事件翻译器
(替代旧版散落在 BaseAgent 里的 llm callback 逻辑):

```
neograph GraphEngine (run_stream_async)
    └── GraphStreamCallback (每事件一次)
          └── EventBridge::operator()(GraphEvent)
                ├── 1. 转发原始回调 origCb (若存在)
                ├── 2. 按事件类型分派:
                │     ├── LLM_TOKEN     → publishModelToken (总线, 无订阅者零开销)
                │     │                   + emitDelta(TextToken/ThinkToken,
                │     │                   切换 chunk 类型时附带节点内计时)
                │     │                   + 生成阶段标记 chunk → emitDelta(GenStatus):
                │     │                     请求已发出 → Waiting (等待响应);
                │     │                     首个 tool_call 分片 → ToolCall (参数未
                │     │                     接收完, 内容无法展示); 节点结束/出错
                │     │                     → Done (清除占位提示)。标记不是模型
                │     │                     输出文本, 不计入正文/思考/tps
                │     ├── CHANNEL_WRITE → handleChannelWrite:
                │     │                   - 开头先把未定稿的流式段写成行
                │     │                   - "message_tip" 通道 → 服务端写一条 Role::Tip
                │     │                       展示行 + insert_message (headless 不发增量,
                │     │                       仍写展示历史)
                │     │                   - "messages" 通道:
                │     │                     assistant → reconcileSegment: 本步骤
                │     │                       没有段就新建行; 单段就对齐定稿
                │     │                       文本/耗时 (同 id, 只增不减: 定稿
                │     │                       文本包含行文本才替换, 文本一致不发
                │     │                       增量), 多段只合并元数据; 然后
                │     │                       tool_calls 逐条 insert_message
                │     │                       (工具行就是普通历史行)
                │     │                     tool → 按 tool_call_id 写回该行 + 整条
                │     │                       update_message (成败/耗时都在行上)
                │     │                   - 含 LLM 输出时推送 WireContextStats
                │     ├── NODE_START/END → 节点计时 + Delta::NodeStart/NodeEnd
                │     └── ERROR          → publishError (总线, 不产 Delta,
                │                         由 WireTurnResult 统一报告)
                └── emitDelta: 分配会话级单调递增 seq (统一经
                       Session::nextDeltaSeq, EventBridge 与 SessionRuntime
                       的新产出 Delta 共用入口)
                               后经 io->publish 发送; io 为空 (headless) 时不发实时增量
```

- 有状态: 维护最近 chunk 类型 (content/thinking 切换计时)、节点开始时间
- 生命周期: `makeCallback()` 经 `shared_from_this` 持有, 回调期间本对象存活;
  AgentContext 以 weak_ptr 持有, 总线发布前 lock 检查
- 新增 GraphEvent 处理只需扩展本类, 无需修改 BaseAgent
- 状态拆成三个小对象: 步骤段行表 (`StepRowTable` / `ToolRowMap`,
  `stream/event_bridge_rows.h`)、tps 统计 (`EventBridgeTps`,
  `stream/event_bridge_tps.h`)、总线事件发布器 (`EventBridgePublisher`,
  `stream/event_bridge_publisher.h`); `EventBridge` 只做事件分派与增量下发
- 消息级增量，即 `InsertMessage` / `UpdateMessage`，不由这里直接发: 展示历史写入生效后
  由 `ViewHistory` 经 `Session` 的增量回调发出，持久化模式下写库成功才发；需要客户端
  立即看到的写入随后调 `flushViewMessages()` 提交。流式 token、节点起止等瞬时增量仍由
  `EventBridge::emitDelta` 即时发出

**tps (token/s) 生成速度统计** (EventBridge 持有一个 `EventBridgeTps`, 双级统计):
- 流级 (窗口推送): 每次 ModelCall 流开始 (节点开始后首个 token) 计时, 每
  `tpsPushIntervalSec_` (默认 1s) 推送一次**最近窗口**内的平均速度 (窗口内
  token 增量 / 窗口时长, 而非自流开始以来的累计平均, 反映当前实际速度)
- 当前速度存在 `ContextStats::tps` (界面显示的唯一来源): 窗口内没有新 token 时
  保留上一次的值, 只在流结束 (节点结束/出错/换轮) 时清零 —— 其它统计推送
  (后台任务每秒刷新、工具结果、压缩完成、改名) 都带上这份值, 状态栏的速度在
  模型调用期间不会闪一下
- 轮级 (TurnEnd 展示): 一轮内所有 ModelCall 的累计估算 token / 累计流式耗时,
  TurnEnd Delta 携带 tps 字段, 并写入轮次统计提示的结构化数据 (`TipData::turnStats`);
  同一份数据还包括本轮 token 用量 (总量 / 缓存 / 输入 / 输出, 在 `ContextStats::turnUsage`
  里每轮开始时清零并在本轮累加) 与本轮上下文压缩次数 (`ContextStats::turnCompactionCount`)；
  提示消息的 `text` 保留单行摘要 (`模型 · 速度 · 耗时 · 时间`) 作为回退文本
- token 估算与 SummarizationMiddleware 共用 `countTokensForUtf8Str` 算法
  (ascii ≈ 4 字符/token, 非 ascii ≈ 1.1 字符/token; 无 summarization 时内置回退)

#### 4. EventBus 强类型事件

```cpp
// 单向事件流
auto& stream = bus.get<EventModelToken>("agent.model.token");
stream.subscribe([](const EventModelToken& e) -> asio::awaitable<void> {
    // 处理 token
});
co_await stream.publish(EventModelToken{.token = "hello"});

// 请求-响应流 (HIL)
auto& rr = bus.getRR<RequestPermission, RespPermission>("service.permission");
rr.serve([](const RequestPermission& req, size_t corrId) -> asio::awaitable<RespPermission> {
    co_return RespPermission{.decision = RespPermission::Decision::Allow};
});
auto resp = co_await rr.request(RequestPermission{.category = "filesystem_write"});
```

事件主题 (Topic) 命名规范: `<scope>.<subject>[.<detail>]`

| Topic | 事件类型 | 方向 | 说明 |
|-------|---------|------|------|
| `agent.turn.start` | EventAgentTurnStart | 单向 | 轮次开始 |
| `agent.turn.end` | EventAgentTurnEnd | 单向 | 轮次结束 |
| `agent.model.start` | EventModelCallStart | 单向 | 模型调用开始 |
| `agent.model.token` | EventModelToken | 单向 | 模型输出 token |
| `agent.model.end` | EventModelCallEnd | 单向 | 模型调用结束 |
| `agent.tool.start` | EventToolCallStart | 单向 | 工具调用开始 |
| `agent.tool.end` | EventToolCallEnd | 单向 | 工具调用结束 |
| `subagent.progress` | EventSubagentProgress | 单向 | Subagent 进度 |
| `io.display` | EventDisplay | 单向 | 通用显示输出 |
| `io.user_input` | EventUserInput | 单向 | 用户输入 |
| `io.cancel` | EventCancel | 单向 | 取消信号 |
| `agent.error` | EventError | 单向 | 错误通知 |
| `service.interrupt` | RequestInterrupt / RespInterrupt | RR | 中断 HIL |
| `service.permission` | RequestPermission / RespPermission | RR | 权限询问 |
| `service.subagent` | RequestSubagentBatch / RespSubagentBatch | RR | Subagent 委派 (统一批量, 单任务 = 1 个 task) |
| `service.crossagent` | RequestCrossAgent / RespCrossAgent | RR | 跨 agent 查询 |

主程序总线 (HostBus, AgentHost 持有, 跨 agent 路由):

| Topic | 类型 | 方向 | 说明 |
|---|---|---|---|
| `agent.spawn` | RequestHostSpawn / RespHostSpawn | RR | 派生子代理 (不限制嵌套深度) |
| `agent.message` | RequestHostMessage / RespHostMessage | RR | 任意→任意 agent 消息 (mailbox / A2A 桥接) |

#### 5. 会话隔离与无锁设计

```
AgentHost (进程级主程序)
    ├── ioCtx                (共享 io_context, 多 agent 单线程/多协程交错)
    ├── blockingPool         (共享阻塞操作线程池, 避免每 agent 一份)
    ├── hostBus              (主程序总线: agent.spawn/message)
    └── AgentRegistry        (AgentNode 注册表: 主 agent 与子代理平等)
         ├── "root" → AgentNode (主 agent, 独立 BaseAgent)
         └── "agent_N" → AgentNode (子代理, 独立 BaseAgent)

AgentContext
    ├── agentConfig          (全局共享配置)
    ├── middlewareHandleContext (中间件句柄)
    ├── bus                  (全局事件总线)
    ├── modelRegistry        (模型注册表)
    ├── promptSources        (PromptSourceRegistry: 提示词段落来源与刷新, 按需读盘)
    ├── host                 (主程序引用, attachRoot/派生时注入)
    └── sessions (SessionsManager)
         ├── "session_1" → Session (聚合门面)
         │     ├── io                    (SessionIO)
         │     ├── bus                   (会话级事件总线)
         │     ├── contextStats          (std::atomic 字段, 跨线程安全)
         │     ├── activity              (Activity)
         │     ├── viewHistory()         (ViewHistory: 展示历史尾部窗口/淘汰/持久化队列/直播槽)
         │     ├── llmContext()          (LlmContext: 上下文消息 + 消息 id + JSON 缓存 + 节流写入)
         │     └── meta()                (SessionMeta: deltaSeq/cancelToken/modelName/language/worktree)
         └── "session_2" → Session
               └── ...

线程安全策略:
  - io 线程: 读写 Session 的三个部件 ViewHistory / LlmContext / SessionMeta (assertIoThread 强制校验)
  - client/UI: 不直接读取, 由 io 线程拷贝后经 Wire 消息 (Sync/Delta) 传输
  - 取消/切模型: 经 Wire 消息发往 agent 线程处理
  - SessionsManager: 仅在 agent io_context 线程访问, 无需锁
  - contextStats: std::atomic 字段, 跨线程可读 (Summarization 写, IO 经 Wire 推送)
  - AsyncMutex: 协程安全的互斥锁, 用于跨越 co_await 的临界区保护
```

#### 6. 系统提示词加载: 来源注册与按需刷新

系统提示词的文本拼接只有一处实现 (`AgentContext::buildSystemPromptStable` /
`buildSystemPrompt`), 段落来源统一登记在 `PromptSourceRegistry`
(`agent/lib/include/agentxx/agent/prompt_sources.h`, 挂在 `AgentContext::promptSources`):

- **分组**: 静态附加段 (`PromptSectionSlot::Stable`) 与运行时文档段
  (`PromptSectionSlot::Dynamic`) **分开存**, 只统一视图
  (`PromptSectionView { key, text, order, owner, scope, slot }`)；静态段属于可缓存前缀,
  动态段拼在末尾
- **来源** (`PromptSource`): key / owner / order / scope / perSession /
  refreshOnCompaction / timeout / build 协程。内置来源两个: `memory` (记忆文件,
  perSession, 压缩后刷新) 与 `skills` (技能清单, 全局)。两者都按"解析后路径集合指纹 +
  每个文件 mtime/size"缓存内容, 路径集合不变且文件未变时不读盘
- **刷新入口只有一处**: `PromptSourceRefreshHandle::onModelcallStartFunc`
  (model call 的 start 回调, 一轮一次) → `ensureFresh(ctx)`。脏标记来源三类:
  资源变更 (`addMemoryFiles` / `addSkillDirs` 等)、上下文压缩写回之后
  (`AfterCompaction`)、显式请求 (`Explicit`)
- 刷新带超时 (由来源自己声明) 并传播取消; 单个来源失败只保留上次文本并计数, 不影响请求
- 会话回收: `dropSession(sessionId)` 随会话清理释放 perSession 文本
- 观测: `KeyMetrics::notePromptRefresh` 记刷新次数 / 变化段数 / 失败数 / 段落字符数；
  加载快照 `prompt_sources` 段与 `--dump-diagnostics` 给出同一份元数据 (不含正文)

**没有文件监听, 也没有轮询**: 外部改动记忆文件或技能目录不会自己生效, 要等一次压缩或
资源变更触发刷新。这样 system 前缀在一轮之内永远是稳定的, 上游的前缀缓存不会被无谓打断。

**压缩请求的前缀复用**: 压缩子代理按父会话已缓存的请求前缀发请求
(子配置的瞬时覆写 `overrides.keepProvidedSystemMessage` / `overrides.requestToolsOverride` /
`overrides.toolExecutionDisabled`):
保留调用方给的 system 消息不重建、工具定义原样继承父会话上一次请求、不执行任何工具
(模型仍返回 `tool_calls` 时忽略)。于是"工具定义 + system + 历史消息前缀"与父请求
逐字节相同, provider 的前缀缓存可以直接命中 (实测见 [benchmark/2026-10-17_prefix-cache.md](benchmark/2026-10-17_prefix-cache.md) 第 18 节);
压缩写回后标记来源脏, 下一轮请求前再刷新。

这三项开关必须经**中断参数**完整传递 (自动压缩走
`SubAgentManagerTool` → 中断参数 → `AgentRunner` → `AgentHost`): 工具侧漏解析会让子代理
退回自己的工具集与 system, 前缀从工具段就不一致 (曾经发生过, 见 [benchmark/2026-10-17_prefix-cache.md](benchmark/2026-10-17_prefix-cache.md) 18.4);
压缩载荷也不要附带清理 —— 裁剪阈值别加余量、别清理 thinking
(`send_thinking` 打开时每条 assistant 的 `reasoning_content` 都进请求体),
否则一次无谓的改动就让整段前缀失效。

#### 7. 主程序加载与子代理用量

**加载入口统一**: `AgentHost` 持有插件管理器 (进程一份): 一次 `create` +
`loadPluginsAsync()` (拓扑排序 + 依赖 + `create`/`start` 各一次), 每个 agent 在 `init` 时
自己 `mountAgentAsync` (agent 级注册都在插件的 `mount` 回调里)。
各运行形态的顺序都是 `create({ioCtx, pluginList})` → `co_await loadPluginsAsync()` →
把 `pluginHost()` 放进 `AgentContext::pluginManager` → `agent->init()` →
`attachRoot(agent)` (进程内 `tui`/`cli` 在 `mode_runners.cpp`, `jsonl` 在 `jsonl_mode.cpp`,
`server` 在 `main.cpp`, FFI 在 `ffi_runtime.cpp`)。
要点:

- 加载**与 `AgentConfig::enableSubagent` 无关** —— 该开关只决定是否把
  `agentxx_agent_run` / `agentxx_agent_cancel` / `agentxx_agent_query` 工具注入给模型;
  程序内部路径 (上下文压缩) 同样依赖 `service.subagent`, 缺主程序时会报
  `no server registered` 并退化为硬截断
- 返回值必须由调用方持有到会话结束 (总线 handler 只持 `weak_ptr`)
- **会话存储根独占**: agent 开始用某个存储根前先登记
  (`SessionClaims::claimStoreRoot`), 路径规范化后相同即冲突 (同一份磁盘会话只能由
  一个 agent 写), 记 ERROR 并拒绝该 agent, 不等写库时才发现; 子代理开了会话存储时
  按 (存储根, 子代理会话 id) 只占自己那一条会话, 没开存储的直通过; agent 关闭时释放
- **加载快照分两段**: `plugins` 是进程角度 (每插件挂载数 / 挂载到哪些 agent / 清单资源 /
  禁用原因), `plugins_agent` 是本 agent 角度 (本挂载装了哪些插件 + 各插件实体计数),
  界面与诊断不必自己拼这两份事实
- **`plugin_executor` 段** (2026-11): 插件执行线程是否启用与回调统计 (`enabled` /
  `budget_ms` / `callbacks` / `total_micros` / `max_micros` / `over_budget` / `dropped` /
  `unschedulable`), 看“是不是插件在拖慢执行器”; 线程模型见
  [plugins.md](plugins.md) §15.3

**子代理用量计入父会话**: 子代理有自己的 `AgentContext` / `SessionsManager`, 直接记账会记进
子代理自己的会话 (用户看不见)。`AgentHost::spawnOneTask` 派生时把父上下文的记账目标
写进子上下文 (`AgentContext::usageAccountSessions` + `usageAccountSessionId`),
模型调用 (`modelcall.cpp` 的 `recordUsage`) 优先记到该目标:

- 用量记录 (`usage` 表) 与会话累计用量都落在用户看得见的父会话上 (压缩子代理的 prompt/cached
  因此可查, 见 [benchmark/2026-10-17_prefix-cache.md](benchmark/2026-10-17_prefix-cache.md) 第 18.4 节)
- 嵌套委派沿用最外层已确定的目标, 一次调用只记一笔 (不重复计数)

#### 8. LLM 流式请求的超时与收尾 (2026-11)

LLM 请求路径上没有总时长上限, 只有三个期限 (都在 `utilxx::RequestConfig`):
`connectTimeout` (DNS+TCP+TLS)、`sendTimeout` (写请求体)、`readChunkTimeout`
(相邻数据块间隔); 另有一条**语义**上限 `output_idle_timeout` (多久没有有效输出,
见下文 "无有效输出上限")。`readChunkTimeout` **是块间超时而不是总时长**: 每个到达的字节都会重新
计时, SSE 注释心跳 (`: ping`)、`event: ping`、`tool_calls.function.arguments` 增量都算数据,
所以“上游在生成较长工具参数期间一个字节不发”是唯一能把长工具调用判成超时的形态
(实测会上报 `SSE read-body timeout after 60000 ms`, 见
[llm-stream-timeout-grace](../../../resource/history/llm-stream-timeout-grace/index.md))。

处理策略 (公共配置与诊断函数在 `agentxx/protocol/provider_common.h`,
流式请求与错误收尾在 `agentxx/protocol/provider_http.h` 的 `SseStreamRunner`):

- **发送期限**: `max(60s, ceil(body/16KiB) 秒)`, 即要求上行至少 16 KiB/s
  (`llmSendTimeout`)。工具库默认的 `HttpClient::calcTimeoutBySize` 按 64 KiB/s 推算,
  慢上行/网关暂不读 body 时会误判为写请求超时, 因此 provider 一律显式传入。
- **收尾宽限**: 已收到结束原因 (`finish_reason` / `message_delta.stop_reason`) 后,
  等正式结束标记 (`[DONE]` / `message_stop`) 的块间上限改为
  `max(10s, readChunkTimeout/5)` 且不超过 `readChunkTimeout` 本身
  (`streamFinishGraceTimeout`); 通过 `RequestConfig::readChunkTimeoutPerRead` 让 HTTP 层
  **逐次读**取样, 不需要取消信号也不影响 `[DONE]` 的即时停止。
- **收尾判定**: 已见结束原因时, 宽限到点或连接在结束标记前断开都按“已完整”收尾并记
  warning (只可能缺 usage, 正文与工具参数都已完整)。只有“既没结束标记也没结束原因”
  才继续报截断/超时交给 modelcall 重试。Responses API 没有“生成结束”的中间事件,
  仍以 `response.completed` 为结束标记。
- **诊断**: 超时/传输失败的错误文本末尾附一行 ASCII 进度
  `| stream: recv=..B events=.. idle=..ms finish=.. tools=.. args=..B name=..`
  (`streamFailureSuffix`), 用于区分“上游一直没发字”与“发到一半停了”;
  `API error (HTTP ...)` 这类上游业务错误保持原文不加后缀。

##### 无有效输出上限 (`output_idle_timeout`)

块间超时按“这次读有没有返回字节”重置, 而网关/上游在等待生成时会持续发保活心跳
(SSE 注释 `: ping`、Anthropic 的 `{"type":"ping"}`、空 delta 事件) —— 这些字节让
`readChunkTimeout` **永远不到期**: 一次已经没有产出的请求可以无限期挂在 llm 节点上,
既不超时也不重试, 日志里也不会有任何警告 (实测卡十几分钟, 只能手动取消)。

补的判据是“语义空闲”: `StreamProgress::noteOutput()` 只在解析出**有效输出**时刷新
(正文分片 / 思考分片 / 工具名与参数分片), 心跳不刷新:

- `StreamOutputWatchdog::nextReadTimeout()` 把下一次读的超时压成
  `min(块间超时, 距上限还剩多少)`; 上限已到时返回 1 ms, 由 HTTP 层既有机制关闭连接,
  modelcall 按普通传输失败重试 (错误文本写作 `LLM stream idle timeout: no output for N ms`);
- 等待期间每 60 s 记一条 WARN (`[llm] no output for N ms while streaming ... still waiting`),
  单次请求最多 8 条 —— 下次再出现“卡住”时日志里能直接看出卡在哪一步;
- 上限取 `model.list[].output_idle_timeout` (秒, 默认 600, 0 = 关闭); 收到结束原因后
  仍按收尾宽限取样, 不会因本上限提前砍掉 `[DONE]` 的等待;
- 已见结束原因 (`finishSeen`) 的那种“只剩心跳”的收尾阶段: 上限到点后按
  “已完整”收尾 (salvage), 不重试。

### 连接与重连机制

#### WsAgentIOTransport 内部结构 (客户端模式)

```
客户端 (WsAgentIOTransport)
  ├── establishConnection(): wsConnect + 失败重试 (退避 reconnectBackoff, 可取消)
  ├── writeLoop():    writeQueue (concurrent_channel, cap=4096) → ws send
  ├── readLoop():     ws recv → 反序列化 → recvQueue (concurrent_channel, cap=256)
  │                     → recv() 处理; 断线后进入自动重连循环:
  │                       重连 → 重建 writeQueue → 重发 hello (只带鉴权与版本/能力;
  │                       会话地址与同步参数在 session_focus 里, 由客户端端点收到
  │                       hello_ack 后重发)
  ├── heartbeatLoop(): 每 heartbeatInterval 发送 Ping
  └── Delta 去重: 收到 delta 时更新 lastDeltaSeq_, 重放重复投递的
      seq <= last 直接丢弃, 避免 UI 重复渲染
      收到 sync 时按 sync.deltaSeq **覆盖**记录的序号 (快照已含
      seq <= deltaSeq 的全部增量): 服务端重启/会话重建后 seq 从 0 重新
      计数, 若保留旧序号 (如 100) 会把新增量全部判为重复而丢弃 ——
      表现为重连成功、历史快照也拿到了, 但界面再也不刷新
```

- 写/读队列均为有界 concurrent_channel: `send` 返回 `TransportSendStatus` (`Sent` / `QueueFull` / `Closed`)，队列满或已关闭时记计数并限频告警，同时把未受理结果交给上层 (`ClientAgentIOBase::sendToPeer` / 端点发布函数返回 false)；队列关闭使挂起的 async_receive 抛异常, 循环自然退出
- hello_ack 在 connect() 握手阶段被处理, 不进入 runTransportLoop 的消息流; 内部自动重连后的 hello_ack 会进入接收流, 客户端端点据此重新关注会话
- 服务端模式 (控制面 `/agent` WS 路由注入已建立的 WsClient): 不发送 hello, 不重连,
  握手由 host 端点 (`HostEndpoint::serveTransport` 读到 hello) 完成

握手与地址: `hello` / `hello_ack` 是连接级 (不带地址); 会话地址 `(agentId, sessionId)`
由 `session_focus` 与各会话级消息携带。下面是一条连接上的典型顺序:

```
Client                              Server (HostEndpoint / AgentEndpoint / SessionRuntime)
  │                                    │
  │──── hello {token, protocolVersion, capabilities} ────────→│ 验证 token / 版本
  │←── hello_ack {ok, protocolVersion, capabilities, deviceId, plugins, agents[]} ──│
  │                                    │
  │──── session_focus {agentId, sessionId, historyTail, lastSeq, afterViewSeq, language, requestId=1} →│
  │←── reply {requestId=1, ok, data:{workDir, title}} ──│
  │←── sync {fromIndex, totalMessages, deltaSeq, …} ─│ 完整/尾窗同步
  │←── model_list / model_info / permission_state / context_stats / async_works / queue_update …
  │                                    │
  │──── user_input {agentId, sessionId, text, requestId=2} ──→│ SessionRuntime::handleUserInput
  │←── reply {requestId=2, ok, data:{status:"started", delivery}} ──│ 受理应答 (不表示轮次结束)
  │                                    │ runTurnAsync()
  │←── delta (stream_begin, seq=1) ────│ 段开始 (角色 + 思考元数据 + id)
  │←── delta (text_token, seq=2) ──────│
  │←── delta (text_token, seq=3) ──────│
  │←── delta (insert_message, seq=4) ─│ 段定稿成行 (同一 id)
  │←── delta (insert_message, seq=5) ─│ 工具行 (未完成)
  │←── delta (update_message, seq=6) ─│ 工具结果写回 (整条)
  │←── context_stats ─────────────────│ token 用量推送 (含流式期间窗口平均 tps)
  │←── turn_result ───────────────────│ 轮次结束
  │                                    │
  │  [连接断开]                         │ 连接从连接表摘掉 (关注集合/广播订阅/host tool 随连接清理);
  │                                    │ 全部界面连接都断开且开了 stopWhenAllClientsDisconnected 时启动 grace 定时器
  │                                    │
  │──── hello ────────────────────────→│ 重新握手 (新连接, 尚无关注项)
  │←── hello_ack ──────────────────────│
  │──── session_focus {…, lastSeq=3, afterViewSeq, historyTail} ──→│ 重新关注
  │←── reply + sync / delta 重放 ──────│ lastSeq 在缓冲里: 增量重放 seq>lastSeq 的 delta;
  │                                    │ afterViewSeq 可补拉展示历史增量;
  │                                    │ seq 不连续 / 缓冲里没有 / 服务端重启 (seq 从 0) 回退完整 sync;
  │                                    │ 客户端按 sync.deltaSeq 重置记录的去重序号
  │                                    │
  │──── cancel {…, requestId} ────────────→│ 取消当前轮次 → reply
  │──── select_model {model, requestId} ──→│ 切换会话模型 → reply (data:{model}) + 推 model_info
  │                                    │
  │←── model_list {models[], capabilities[]} ─│ 按根推送 (选模型/增删模型后重推; 首次关注该根时补)
  │←── model_info {currentModel} ──────│ 按会话推送 (当前模型变更时)
  │←── permission_state {agentId, accessPolicy} ─│ 按根推送 (状态变更广播; 首次关注该根时补)
  │──── permission_set {agentId, sessionId?, accessPolicy, requestId} →│ 改根默认或会话覆盖, 广播新状态 → reply (data:{accessPolicy})
  │                                    │
  │──── get_append_component_info {agentId, requestId} →│ 查询 Plugin/MCP/Skill/Memory 组件加载信息
  │←── reply {data:{notifications[]}} ─│
  │                                    │
  │──── get_context {agentId, sessionId, tail?, requestId} →│ 查询当前会话上下文
  │←── reply {data:{messages[]}} ──────│
  │                                    │
  │ (可选) 日志转发
  │←── log (level, message) ──────────│ 服务端日志实时推送
  │                                    │
  │ 无上行权限规则消息: "记住本次选择" 随    │
  │ 中断结果 values.remember 回传,         │
  │ 规则由服务端权限处理器注册              │
  │                                    │
  │ (可选) 会话选择弹窗 (TUI F3)
  │──── list_sessions {beforeMs, beforeId, limit, keyword, requestId} →│ 列举持久化会话 (阻塞 I/O 交给线程池)
  │←── reply {data:{sessions[], totalCount, hasMore, totalBytes}} ─│
  │──── session_unfocus{旧} + session_focus{新, historyTail, language} →│ 换关注对象 (不重连)
  │←── reply {data:{workDir, title}} + sync / model_info / context_stats … │
  │                                    │
  │ (可选) 历史分页 (TUI 向上滚动到窗口顶部)
  │──── get_view_messages {beforeIndex, count, requestId} →│ 切片 [max(0,before-count), before)
  │←── reply {data:{startIndex, totalCount, messages[]}} ─│ 客户端前插 + 滚动锚定, 视口内容稳定
  │                                    │
  │ (可选) 跨设备附件选择 (client 与 server 不同设备时, 文件选择弹窗多出"服务端"标签页)
  │──── list_dir {path, allowedExtensions, requestId} →│ 服务端目录扫描 (线程池执行, UTF-8 路径);
  │←── reply {data:{currentDir, parentDir, entries[]}} ─│ 只回目录与媒体文件, 条目带 supported
  │                                    │ 选中服务端文件时附件只带 pathOrUrl (不含 base64),
  │                                    │ 由服务端自行读取并编码 (不经客户端搬运)
  │                                    │
  │ (可选) 中断过期通知
  │←── interrupt_expired {agentId, sessionId, id} ─│ 中断超时/断线宽限期满(开关打开时)/会话取消时,
  │                                    │ 客户端关闭该表单通道并结束等待; 行状态由服务端
  │                                    │ update_message (Expired + 折叠) 下发
```

### 内存占用与分配器调整

- **分配器可选 mimalloc** (`agent/CMakeLists.txt` 的 `AGENTXX_ENABLE_MIMALLOC`,
  **默认 OFF**; `AGENTXX_MIMALLOC_LINK=STATIC|SHARED`, 默认 STATIC):
  - 默认关闭的原因: 它把释放的内存留在自己的页队列里 (惰性归还), 在"每轮都要
    序列化/渲染整段上下文"的长上下文形态下, 常驻内存是系统分配器的 2~4 倍
    (提交量 5~6 倍; Windows release 实测见 [benchmark/2026-09-26_88fee6e0-linux-windows.md](benchmark/2026-09-26_88fee6e0-linux-windows.md)
    第 10 节与 [benchmark/2026-09-28_c957b504-windows.md](benchmark/2026-09-28_c957b504-windows.md) 第 12 节)。TUI 长会话 5 档 (20M~2G 累计内容) 复测同向: 默认参数 RSS
    +22~31 MB、提交 ×4.4~6.2、峰值 +31~33 MB; 运行期调参
    (`MIMALLOC_PURGE_DELAY=0` + `MIMALLOC_PAGE_COMMIT_ON_DEMAND=1`) 后 2 GB 档只高
    1.5 MB, 但峰值仍高 11~13 MB (见 [benchmark/2026-11-28_tui-longctx-gb.md](benchmark/2026-11-28_tui-longctx-gb.md) §20.9)
  - 作用范围只有**最终程序** (`agentxx` / `agentxx_test` / `agentxx_benchmark`),
    接入逻辑集中在 `agent/cmake/agentxx_mimalloc.cmake` (分配器为第三方依赖
    [mimalloc](https://github.com/microsoft/mimalloc), 源码在 `agent/third_party/mimalloc`):
    静态链接把 mimalloc 的分配器并入产物
    (程序自身的 `malloc/free` 定义进入动态符号表, 同进程的 `libstdc++`、dlopen 的
    插件也一起走 mimalloc, 全程只有一个分配器, 不会出现跨模块 free 不匹配);
    动态链接则让 `libmimalloc.so` / `mimalloc.dll` 排在 libc 之前接管
  - 不受影响: `libagentxx.so` (FFI/嵌入) 与 `exec/plugins/*.so` 插件动态库自身不
    链接分配器, 跟随主程序进程的分配器 (库若自行覆盖 `malloc`, 主程序的其他模块仍走
    各自分配器, 反而容易跨模块 free 不匹配); 内置合并进 libagentxx 的插件随最终
    程序使用 mimalloc
  - 关键取舍: **关闭透明大页** (`-DMI_ALLOW_THP=OFF`, 上游 Linux 默认 FULL)。THP 下
    mimalloc 以 2 MB 为单位保留内存、释放小对象后大页不拆分常驻, 实测同一场景
    RSS 从 ~19.6 MB 变成 ~37.4 MB; 需要 THP 换 TLB 性能时可用环境变量
    `MIMALLOC_ALLOW_THP=1` 在运行时打开 (运行期选项, 覆盖编译期默认值)
  - 与 sanitizer 互斥: ASan 需独占 `malloc` 拦截, 非 Release 构建开启
    `AGENTXX_ENABLE_SANITIZER` (默认开) 时顶层会自动关闭 mimalloc (实测同时启用
    即启动崩溃); 需要在 Debug 下验证 mimalloc 时用 `-DAGENTXX_ENABLE_SANITIZER=OFF`
  - Windows/MSVC 用动态 CRT (`/MD`) 时 mimalloc 的**静态覆盖不生效** (上游以 `_DLL`
    判定, 避免与 CRT 分配器混用), 需要真正接管请用
    `-DAGENTXX_MIMALLOC_LINK=SHARED` (随产物部署 `mimalloc.dll` + `mimalloc-redirect.dll`)
  - macOS/iOS 上**不可用, 顶层自动关闭** (`XX_IS_MACOS_D`/`XX_IS_IOS_D` 时强制
    `AGENTXX_ENABLE_MIMALLOC=OFF`): Mach-O 采用两层次命名空间, `libc++` 与系统
    框架对 `malloc/free` 的引用在链接期已绑定 `libSystem`, 主可执行文件的静态覆盖
    只作用于自身 (且 `_malloc` 不在导出符号表中), 跨模块释放会在 `mi_free` 崩溃
    (实测 Release `agentxx` 启动即崩)。ELF 不同: GNU ld 会把被共享库引用的
    `malloc` 放进 `.dynsym`, 由运行期符号插入使全进程统一走 mimalloc。强制接管
    只能用 `DYLD_INSERT_LIBRARIES` 预加载 mimalloc 动态库 (非自包含分发)
  - 实测 (Release, 同机同场景, 对比调优后的 glibc): 常驻内存略升 (200K 上下文
    服务端 +5.5~6.6 MB, 启动 +0.4 MB), CPU 明显下降 (真实 server 驱动 705 轮:
    user 2280→1670 ms, sys 1120→370 ms, wall 3611→2700 ms); 详见
    [benchmark/2026-09-26_88fee6e0-linux-windows.md](benchmark/2026-09-26_88fee6e0-linux-windows.md) 的"内存分配器 mimalloc 实测" (第 9 节 Linux,
    第 10 节 Windows 长上下文 —— 后者是默认改为关闭的依据)
  - 接入是否真正生效可这样确认: 启动日志会打印 `[Allocator] mimalloc <主.次.修订>`
    (见 `agent/client/main.cpp`, 只在启用时输出), 运行期可用 `MIMALLOC_SHOW_STATS=1`
    看分配器自己的页/arena 统计; 目前没有专门的测试模块覆盖"链接上了但没接管"
- **进程级分配器参数** (`agentxx/util/allocator_tuning.h`, 由 `BaseAgent` 构造时自动调用):
  - glibc: `M_ARENA_MAX=1` —— 只使用主 arena。glibc 默认按线程竞争各建一个 arena,
    每个 arena 预留 64 MB 地址空间, 实测进程 VmSize 因此达到 400 MB ~ 1.3 GB;
    限定单 arena 后降到 ~135 MB, 私有脏页集中到主堆也更容易归还
  - Windows: CRT 堆 (NT 堆/段堆) 无 arena 参数, 参数调整为**空实现**;
    归还空闲页用 `_heapmin`
  - 用户自行设置 `MALLOC_ARENA_MAX` 时不再覆盖该值
  - 轮末 (`BaseAgent::runTurnAsync` 结束) 调用 `releaseFreeHeapPages()`
    (glibc `malloc_trim(0)` / Windows `_heapmin`), 把本轮大块临时缓冲
    (LLM 请求/响应体、工具输出) 释放后留在堆内的页归还系统
  - 进程以 mimalloc 作为分配器时这两项都没有实际作用 (mimalloc 不使用 glibc 堆,
    自身按清空延迟归还空闲页, 默认 1s, 可用 `MIMALLOC_PURGE_DELAY` 调整);
    保留是为了关闭 mimalloc 时 glibc/CRT 依旧有对应的调整手段
  - 未固定 `M_MMAP_THRESHOLD`/`M_TRIM_THRESHOLD`: 基准对比显示固定这两个阈值会
    明显增加 mmap/munmap 系统调用 (服务端系统态时间 +60%, 场景耗时 +15%),
    而内存收益与"轮末主动归还"基本重合
- **会话消息持久化队列不持有消息副本**: 见上文"持久化节流" (`PendingViewOp.index`)
- **服务端重连重放缓冲上限**: 只按条数 (`deltaBufferCap`=4096) 裁剪, 超限丢最旧
  (字节上限未实现, 见 [roadmap.md](roadmap.md))
- 优化前后的基准数据 (RSS/VmSize/体积) 见 [benchmark/2026-09_memory-volume.md](benchmark/2026-09_memory-volume.md) 第 8 节

### 关闭顺序 (资源释放)

Agent 与插件涉及 io_context / 线程池 / 动态库, 释放顺序有隐式约定, 按以下顺序执行:

1. 停止输入与轮次: 调用运行时/端点的 `stop()` (客户端退出或收到退出信号时也会取消当前轮次),
   使会话驱动循环退出 (客户端断开本身默认不停会话);
2. `co_await agent->shutdownAsync()`: 在 agent io 线程上执行插件 stop → lease 归零
   → destroy/dlclose 全流程 (失败仅记日志: 未完成的实例保持 CloseFailed 并保留
   上下文/动态库, 越权 dlclose 更危险); 必须在 io_context 停止之前完成, 否则
   插件的 stop 事务没有可用的 io 线程;
3. `agent->ioCtx->stop()` 并 join/等待 `run()` 返回: 停止会话协程、定时器与线程池任务;
4. 释放持有者: `BaseAgent`/`AgentContext` 析构 (AgentContext 析构时会告警仍有
   未关闭的插件实例 —— 说明第 2 步未完成), 之后才释放 transport / 客户端对象。

参考实现: `agent/client/src/mode_runners.cpp` (`shutdownAgentPlugins` + 各模式的收尾)。

---

## 代码结构

```
agent/
├── lib/                          # libagentxx 核心库
│   ├── include/agentxx/
│   │   ├── agentxx.h             # 库总入口头文件
│   │   ├── ffi_api.h             # FFI 纯 C ABI 导出约定 (唯一跨语言稳定接口, 见 ffi.md)
│   │   ├── version.h             # 版本常量 (agentxx::kVersion; `--version` 与 TUI 更新检查使用)
│   │   ├── base/                 # 公共基础类型 (只依赖 utilxx_base, 不依赖 agent)
│   │   │   ├── input_types.h     # InputDelivery / kInputSourceEventPrefix (输入投递词汇)
│   │   │   ├── data_paths.h      # dataDir / sqlite / sessions 路径解析
│   │   │   ├── runtime_flags.h   # devMode (功能埋点与配置两侧都读的进程级开关; 不让 feature 反向依赖 agent)
│   │   │   ├── media_attachment.h # 媒体附件数据结构
│   │   │   ├── subagent_inherit.h # SubagentInherit (子代理继承开关)
│   │   │   └── subagent_task.h    # SubagentTask (委派请求与后台任务共用的子代理任务参数)
│   │   ├── agent/                # Agent 核心
│   │   │   ├── base_agent.h      # BaseAgent 基类 (核心基础设施 + ReAct 循环 + 会话执行)
│   │   │   ├── code_agent.h      # CodeAgent (继承 BaseAgent, 编程工具/中间件)
│   │   │   ├── agent_host.h      # AgentHost 进程级主程序 (主 agent 与子代理平等注册/派生/回收)
│   │   │   │                     #   AgentNode / AgentRegistry / spawnBatch / HostBus / 端点与控制面挂点
│   │   │   ├── async_work_service.h # AsyncWorkService (后台任务服务: 持有 AsyncWorkManager 的队列/额度/任务表)
│   │   │   ├── session_claims.h  # SessionClaims (会话存储根独占与会话独占)
│   │   │   ├── host_messaging.h  # HostMessaging (跨 agent 消息: 本地 mailbox / A2A 桥接)
│   │   │   ├── agent_runner.h    # AgentRunner 统一 "引擎运行+中断处理+恢复" 循环 (主 agent 与子代理共用)
│   │   │   ├── resource_applier.h # 插件会话资源 (Skill/Memory/MCP) 声明应用与冻结
│   │   │   ├── config.h          # AgentConfig (AgentSettings + SubagentOverrides)
│   │   │   │                     #   / ModelConfig (ModelConnectionConfig + ModelRequestOptions + ModelCapabilities)
│   │   │   ├── config_static.h   # 静态路径配置 + 全局运行开关 (enableBenchmark)
│   │   │   ├── context.h         # AgentContext / Session / SessionsManager / ContextStats
│   │   │   │                     #   Session: 聚合门面, 状态转发到 ViewHistory / LlmContext / SessionMeta
│   │   │   ├── view_history.h    # ViewHistory: 展示历史尾部窗口 + 淘汰 + 持久化队列 + 直播槽
│   │   │   ├── llm_context.h     # LlmContext: LLM 上下文消息 + 消息 id + JSON 缓存 + 节流写入
│   │   │   ├── session_meta.h    # SessionMeta: 语言/模型名/worktree/取消令牌/deltaSeq/稳定前缀指纹
│   │   │   ├── session_store_hooks.h # SessionStoreHooks (会话持久化回调) + makeSessionStoreHooks
│   │   │   ├── io_thread_bound.h # IoThreadBound (状态单线程约束: bindIoThread/isIoThread/assertIoThread)
│   │   │   ├── persist_throttle.h # kPersistThrottleMs / persistClockMs (持久化节流窗口)
│   │   │   ├── checkpoint_store.h # 单检查点存储: SingleCheckpointStore 策略基类 +
│   │   │   │                     #   InMemorySingleCheckpointStore (每 thread 仅最新,
│   │   │   │                     #   save 时自动淘汰历史, O(super-steps) -> O(threads))
│   │   │   ├── conversation_types.h # Delta(含NodeStart/End/seq/timing) / SyncPayload
│   │   │   │                     #   SyncPayload / ViewMessage (UI 展示消息, role 拆分子结构) /
│   │   │   │                     #   AppendComponentNotification
│   │   │   ├── model_registry.h  # ModelProviderRegistry (运行时模型切换)
│   │   │   ├── session_store.h   # 会话 SQLite 持久化对外入口 (SessionStore; 内部由下层三组组成)
│   │   │   │                     #   (journal/view_message/llm_context/meta/store/usage/session_input 表),
│   │   │   │                     #   按 sessionId 分目录, 读取路径不创建目录
│   │   │   ├── session_journal.h # 会话日志帧 (事件种类 / 载荷 / 帧长 / CRC32)
│   │   │   ├── session_journal_db.h # 会话日志与投影 (追加事件、校验帧、重放、恢复、事件载荷构造)
│   │   │   ├── session_db.h      # SessionDb (连接缓存 / 写租约 / schema 版本校验与恢复 / 事务与读写公共流程)
│   │   │   ├── session_tables.h  # 各表读取与投影应用 (ViewMessageTable / LlmContextTable /
│   │   │   │                     #   SessionInputTable / UsageTable / ShareStoreTable)
│   │   │   ├── session_catalog.h # SessionCatalog (会话目录列举 / 分页 / 检索 / 标题与 meta)
│   │   │   ├── prompt.h          # AgentPrompt / ToolPrompt 声明 (提示词文本在 src/agent/prompt.cpp,
│   │   │   │                     #   含会话级占位符 ${work_dir}/${temp_dir}/${session_id})
│   │   │   ├── training.h        # EvolutionTrainingAgent 进化训练 (变异/评估/优化/收敛检测)
│   │   │   ├── diagnostics.h     # 诊断包导出 (AgentHost/Context/SessionStore 汇总)
│   │   │   ├── share_store_offload.h # 单条文本过长时经 share store 卸载
│   │   │   │                     #   (队列输入分页与 toolcall 输出压缩共用同一套判定/提示)
│   │   │   ├── tool_access.h     # 动态工具表的两个入口 (节点用: appendDynamicToolDefinitions / findDynamicTool)
│   │   │   │                     #   节点不直接包含插件工具注册表的头
│   │   │   ├── stream/             # 流式事件投影
│   │   │   │   ├── event_bridge.h  # EventBridge (GraphEvent -> WireDelta / 展示历史 / 总线事件)
│   │   │   │   ├── event_bridge_rows.h  # 步骤段行表 / 工具行映射
│   │   │   │   ├── event_bridge_tps.h  # tps 统计 (流级窗口 + 轮级平均)
│   │   │   │   └── event_bridge_publisher.h  # 总线事件发布器
│   │   │   └── io/               # 远程通信
│   │   │       ├── host_endpoint.h   # HostEndpoint (连接表/路由) + AgentEndpoint (每根) +
│   │   │       │                     #   SessionRuntime (每会话: 轮次驱动/发布/关注状态, 实现 SessionIO) +
│   │   │       │                     #   部件见下
│   │   │       ├── connection_table.h    # ConnectionTable (每条连接一条记录: 连接 / 角色 / 能力 /
│   │   │       │                         #   握手 / 参数 / host tool 名表 / 关注集合 / 广播订阅)
│   │   │       ├── session_io.h      # SessionIO (交给 BaseAgent 的会话输出口)
│   │   │       ├── session_event_fanout.h  # SessionEventFanout (出站分发与会话事件观察者)
│   │   │       ├── agent_session_directory.h # AgentSessionDirectory (根的会话运行时目录与退役列表)
│   │   │       ├── agent_model_permissions.h # AgentModelPermissions (根的模型配置与权限状态)
│   │   │       ├── agent_host_tool_bridge.h  # AgentHostToolBridge (根的 host tool 调用与应答)
│   │   │       ├── session_inbox.h   # SessionInbox (消息队列/队列状态/collect 合并)
│   │   │       ├── delta_replay_buffer.h # DeltaReplayBuffer (按 seq 追加的增量重放缓冲)
│   │   │       ├── sync_builder.h    # sync_builder (完整 / 尾窗 / 增量补拉的同步载荷构建)
│   │   │       ├── interrupt_broker.h # InterruptBroker (中断询问 pending/超时 + 压缩应答)
│   │   │       ├── grace_timer.h     # GraceTimer (断线宽限定时器)
│   │   │       ├── input_ledger.h    # InputLedger (输入记录持久化: session_input 表)
│   │   │       ├── wire_protocol.h   # Wire Protocol 消息类型与序列化
│   │   │       ├── agent_io.h        # AgentIOBase (连接处理) 与 ClientAgentIOBase (client 端点操作约定)
│   │   │       ├── client_event_sink.h # 客户端事件接收器 (向 client 插件系统转发端点事件)
│   │   │       ├── plugin_channel_agent_io.h # 插件通道的 client 端点 (服务端事件转成通道事件回调)
│   │   │       ├── wire_messages.h   # Wire 协议数据结构 (WireMessage 及各 Wire* 消息)
│   │   │       ├── transport.h       # 传输层抽象基类 (connect/recv/send/close/alive)
│   │   │       ├── model_wire.h      # ModelConfig <-> WireModelAdd 转换 (只给需要的调用方)
│   │   │       ├── channel_io_transport.h # 进程内 Channel 传输 (零序列化)
│   │   │       └── ws_io_transport.h  # WebSocket 传输 (JSON 编解码/心跳/重连)
│   │   ├── event/                # 强类型事件系统
│   │   │   ├── events.h          # 事件类型定义 (Topic 命名空间 / Event structs)
│   │   │   ├── event_bus.h       # EventBus / EventStream / RequestResponseStream / TimerEventStream
│   │   │   └── event_host.h      # HostBus 事件类型 (agent.spawn/message/progress/done)
│   │   ├── nodes/                # Graph 节点
│   │   │   ├── wrap_handle.h     # WrapHandleBaseNode 栈式中间件基类
│   │   │   ├── modelcall.h       # ModelCallWrapNode (LLM 调用, 动态模型切换)
│   │   │   ├── toolcall.h        # ToolcallWrapNode (工具分发, 自动压缩)
│   │   │   └── agentcall.h       # AgentStart/EndCallWrapNode (会话生命周期)
│   │   ├── plugin/               # 插件系统 (热插拔原生 C++ 插件, 纯 C ABI, API v1 —— 冻结核心 vtable + 20 张 agent 接口表 + 17 张 client 接口表)
│   │   │   │                     #   插件框架 (C ABI 约定 / SDK 核心 / 主程序运行时 / 加载 / 清单解析) 已拆为
│   │   │   │                     #   agent/third_party/cxx_pluginxx (命名空间 pluginxx); 本目录只保留主程序业务实现
│   │   │   │                     #   接口表实现按表拆在 src/plugin/plugin_vtable_<表>.cpp, plugin_manager_vtable.cpp 只做分发;
│   │   │   │                     #   plugin/client/ 下的 client 侧管理器与界面描述层运行时仍在 libagentxx (FFI 运行时需要)
│   │   │   ├── api/              # 插件 API 头 (插件/主程序共用 C ABI 约定 + 插件 SDK; 主程序侧引用也走 api/ 前缀)
│   │   │   │   ├── plugin_api.h      # umbrella: 包含 pluginxx/api/{abi,tables}.h + agent 业务表
│   │   │   │   │                     #   (tools/permission/session/model/prompt/resources/graph)
│   │   │   │   ├── client_plugin_api.h # 仅含 pluginxx/api/{abi,tables}.h + client 业务表 (UI 无关语义层)
│   │   │   │   ├── plugin_kit.h      # SDK 两端共用部分 header-only: 含 pluginxx/kit/kit.h 并以 using 把通用名
│   │   │   │   │                     #   引入 agentxx::plugin (PluginStringView/PluginString/Task/sleep/offload/
│   │   │   │   │                     #   spawn/PluginBaseT/...), 另有广播 / 网络便捷入口、生命周期入口公共实现
│   │   │   │   │                     #   (createCtxEntry / destroyCtxEntry) 与 agentxx::ui 别名
│   │   │   │   ├── agent_plugin_kit.h # SDK agent 侧 header-only: AgentInterfaces、tool (kit 协程体/同步体/asio
│   │   │   │   │                     #   协程体)、ToolSchemaBuilder、providePoint、图节点、路径权限查询与询问、
│   │   │   │   │                     #   call_tool、会话运行时 / 后台任务、PluginBase、AGENTXX_AGENT_PLUGIN_*_EXPORT
│   │   │   │   ├── client_plugin_kit.h # SDK client 侧 header-only: ClientInterfaces、client 六张表调用、
│   │   │   │   │                     #   界面组件、ClientPluginBase、ActionController、AGENTXX_CLIENT_PLUGIN_*_EXPORT
│   │   │   │   ├── plugin_guard.h    # 边界异常守卫 (通用部分在 pluginxx/kit/guard.h + client 日志表重载)
│   │   │   │   └── agentxx_ui_kit.g.h # agentxx 扩展 kit (生成物; 命名空间 agentxx::ui::kit,
│   │   │   │   │                     #   自包含基础 kit; 定义见 agent/schema/agentxx-ui-kit.def.json)
│   │   │   ├── plugin_framework.h # 把插件框架 (pluginxx) 类型以逐条 using 引入 agentxx::plugin;
│   │   │   │                     #   通用部分实现见 agent/third_party/cxx_pluginxx/include/pluginxx/
│   │   │   │                     #   (kit/{kit,guard}.h; runtime/{runtime,driver,instance_base,manager_base,op_driver}.h
│   │   │   │                     #    host/{loader,manifest,abi_util,capability_registry,capability_chain,
│   │   │   │                     #          broadcast_registry,domain_services,host_core,tables_impl,lifecycle}.h)
│   │   │   ├── plugin_interfaces.h # 接口协商 (三层协商的声明/校验) + 接口名目录 (plugin_interfaces)
│   │   │   ├── builtin_plugins.h # 内置插件清单导出声明 (get_builtin_plugins / get_builtin_manifests; 只看清单时不用带 plugin_manager.h)
│   │   │   ├── plugin_manager.h  # PluginManager 业务部分 (工具/权限/图/提示词/资源/功能埋点) /
│   │   │   │                     #   PluginTool (C 回调→线程池卸载执行) /
│   │   │   │                     #   PluginHookDispatchHandle (挂载级单派发器, 7 个通知型功能埋点);
│   │   │   │                     #   十张通用表的状态与方法继承自 pluginxx::PluginHostCore,
│   │   │   │                     #   加载/启停/禁用启用/卸载/级联继承自 pluginxx::PluginHostLifecycle
│   │   │   │                     #   (业务数据经 pluginxx::DomainServices + 生命周期扩展点提供)
│   │   │   ├── plugin_command_port.h # 插件命令接口表 (agentxx.agent.control) 的转交端口:
│   │   │   │                     #   控制面实现并装到 PluginManager 上, 插件模块不直接依赖控制面头
│   │   │   ├── client/           # client 侧插件管理器与界面描述层运行时 (保留在 libagentxx: FFI 运行时由库加载和管理 client 插件)
│   │   │   │   ├── client_plugin_manager.h # ClientPluginManager (client 侧加载/UI 注册表/命令管线;
│   │   │   │   │                     #   卸载与启停继承 pluginxx::PluginHostLifecycle, 加载为 client 特有实现)
│   │   │   │   ├── client_ui_content.h # 声明式界面内容运行时 (installAgentxxUiDefinition 等)
│   │   │   │   ├── ui_variables.h # 界面变量作用域 (pluginxx::ui::ScopeBuilder 的三段名字)
│   │   │   │   └── builtin_tool_renderers.h # 内置工具渲染器 (客户端专用展示)
│   │   │   ├── plugin_graph_node.h # PluginGraphNode (插件自定义图节点, 统一 Operation 完成协议)
│   │   │   └── tool_registry.h   # 动态插件工具查表 (shared_ptr 保活, 静态工具名冲突检测)
│   │   ├── middlewares/          # 中间件
│   │   │   ├── middleware.h      # MiddlewareContext (中间件上下文 + 图状态临时数据) / State 基类
│   │   │   │                     #   图状态临时数据键为 MiddlewareGraphDataKey<T>: 键名即存储名, 值类型由键推导
│   │   │   ├── interrupt_handle_arg.h # InterruptHandleArg (中断参数 + 中断 UI 描述; 客户端只解析它, 不用带 middleware.h)
│   │   │   ├── middleware_handle.h # BaseMiddlewareHandleInterface / BaseMiddlewareHandle / MiddlewareWrapHandle / MiddlewareHooks
│   │   │   ├── middleware_chain.h # snapshotMiddlewareHandles (节点取 handle 快照的入口, 不带出上下文完整头)
│   │   │   ├── permission.h      # PermissionMiddleware (工具权限 HIL)
│   │   │   ├── skill.h           # SkillMiddleware (技能发现与加载)
│   │   │   ├── memory_file.h     # MemoryFileMiddleware (上下文文件注入)
│   │   │   ├── subagent_manager.h # SubagentManagerMiddleware (agent 会话工具注入 + 内部委派, 持有 SubAgentManagerTool)
│   │   │   └── summarization.h   # SummarizationMiddleware (上下文压缩)
│   │   ├── tools/                # 工具 (lib 内仅保留 share_store / subagent / tool_skill_search 模板 / git_worktree;
│   │   │                         #   文件系统/命令/网络/知识检索/字符串/系统时间/规划等已拆分为 agent/plugins 下独立插件)
│   │   │   ├── tool.h            # XXToolBase / XXToolWrap 工具基类
│   │   │   ├── share_store.h     # 会话级文本寄存 (agentxx_share_store)
│   │   │   ├── subagent.h        # agent 会话三工具 (agentxx_agent_run / cancel / query) 与内部子代理管理工具
│   │   │   ├── tool_skill_search.h # 工具/技能延迟加载搜索子代理任务 (逻辑已内联, 当前未独立注册为 tool)
│   │   │   └── git_worktree.h    # Git Worktree 工具 (create/info/status/remove, yaml worktree.enable 开启)
│   │   ├── protocol/             # 协议实现
│   │   │   ├── openai_provider.h  # OpenAI Chat Completions API (流式/非流式/SSE)
│   │   │   ├── anthropic_provider.h # Anthropic Messages API (thinking/tool_use)
│   │   │   ├── mcp_client.h      # MCP Client (HTTP SSE + stdio, 多版本协商)
│   │   │   ├── mcp_server.h      # MCP Server (HTTP + stdio, tool/resource/prompt)
│   │   │   ├── a2a_client.h      # A2A Client (Agent Card / SendMessage / Task 管理)
│   │   │   ├── a2a_server.h      # A2A Server (JSON-RPC, 任务状态机)
│   │   │   ├── acp_server.h      # ACP Server (stdio 模式)
│   │   │   ├── provider_common.h # 各 LLM Provider 与模型调用节点共用 helper
│   │   │   │                     #   (唯一 tool_call id 生成 / 空响应判定)
│   │   │   ├── provider_http.h   # LLM Provider 共用的 HTTP 请求与 SSE 流读取
│   │   │   └── protocol_base.h   # JSON-RPC 公共工具 (JsonRpcSession)
│   │   ├── ui_desc/              # 公共界面描述 (中断表单, 只依赖 pluginxx::ui)
│   │   │   ├── interrupt_ui.h    # 中断描述块 / 控件 / 提交结果约定
│   │   │   └── interrupt_presets.h # 预置模板 (permissionCard / inputForm / confirmCard)
│   │   ├── util/                 # 工具类 —— 图引擎/主程序耦合件 + 主程序专用数据库工具
│   │       ├── exception.h       # 异常分类与统一捕获 (neograph 取消/中断语义 + utilxx_base::catchError*)
│   │       ├── neograph_json_bridge.h # utilxx_base::Json <-> neograph::json 桥接
│   │       ├── cancel_adapter.h  # neograph::graph::CancelToken -> utilxx::CancelToken 适配器
│   │       ├── sqlite.h          # 轻量 RAII sqlite3 封装 (SqliteDb/Stmt, WAL + busy_timeout)
│   │       └── settings_db.h     # 全局设置 KV 库 ({dataDir}/sqlite/global.db)
│   │       (说明: 其余通用工具已拆为独立工程, 见下方 third_party/ 与"基础库"小节;
│   │        sqlite/settings_db 为主程序专用, 不进入通用工具库)
│   └── src/                      # 实现文件 (与 include 目录结构对应; util/ 下为
│                                 #   sqlite.cpp / settings_db.cpp, ui/ 下为 item.cpp / text_width.cpp)
│
├── third_party/                  # 第三方依赖 (含本项目自研的三个独立库)
│   ├── cxx_utilxx_base/          # 基础件: log/json/json_view/string_util/env/system/
│   │                             #   container_util/hash/lru_cache/path_sanitize/stream/
│   │                             #   async_mutex/asio_error + utilxx::CancelToken 与 offload
│   ├── cxx_utilxx/               # 重依赖工具: http_client/http_server/ws_client/router/
│   │                             #   regex/aho_corasick/diff_util/crypto (无数据库依赖;
│   │                             #   git 工作树封装属本项目, 见 lib/include/agentxx/tools/worktree.h)
│   ├── cxx_pluginxx/             # 插件框架: api/(abi.h,tables.h) + kit/(kit.h,guard.h) +
│   │                             #   runtime/(runtime,driver,instance_base,manager_base,op_driver) +
│   │                             #   host/(loader,manifest,abi_util,capability_registry,capability_chain,
│   │                             #         broadcast_registry,domain_services,host_core,tables_impl,lifecycle)
│   │                             #   —— 十张通用表的定义与实现 (PluginHostCore/入口) 以及
│   │                             #      加载/启停/卸载/级联框架 (PluginHostLifecycle) 都在此
│   └── (其余: boost/fmt/simdjson/sqlite3/OpenSSL/neograph/yaml-cpp/...)
│
├── client/                       # agentxx 可执行程序与客户端实现静态库 (agentxx_client_static)
│   ├── main.cpp                  # 入口: 参数解析 → 配置加载 → 模式分发
│   ├── cmake/agentxx_clientConfig.cmake.in # 导出包 agentxx_client 的配置模板
│   ├── include/agentxx-client/
│   │   ├── config_loader.h       # YAML 配置加载 / .env 解析 / 环境变量替换
│   │   ├── mode_runners.h        # 运行模式入口 (local/remote × tui/cli, 统一调用)
│   │   ├── update_check.h        # GitHub Release 更新检查 (302 Location / JSON 双路径, 版本比较)
│   │   ├── io/
│   │   │   ├── stdio/
│   │   │   │   ├── agent_stdio.h # StdIOClientAgentIO (stdin/stdout 交互)
│   │   │   │   ├── cli_plugin_adapter.h # CLI 插件适配器 (命令管线/client 事件转发)
│   │   │   │   └── stdin_reader.h # 异步 stdin 读取器
│   │   │   └── tui/
│   │   │       ├── agent_tui.h   # TUIClientAgentIO (FTXUI 终端 UI, 接收/显示/排队/权限/日志)
│   │   │       ├── tui_plugin_ui_state.h # TuiPluginUiState (插件界面适配的状态: 折叠态/内容缓存/表单/面板与 overlay)
│   │   │       ├── tui_plugin_ui_adapter.h # TuiPluginUiAdapter (插件界面适配: 内容渲染/表单/侧边栏面板/overlay 可见性/动画重绘; 外部能力经 TuiPluginUiHost 传入)
│   │   │       ├── tui_plugin_adapter.h # TUI 插件适配器 (UI 注册表/命令管线/client 事件转发)
│   │   │       ├── scrollable.h  # Scrollable (一次性构建的可滚动容器, 侧边栏等短列表用)
│   │   │       ├── lazy_scrollable.h # LazyScrollable (懒构建+LRU有界缓存+视口局部渲染)
│   │   │       ├── scroll_common.h # 两个滚动容器共用逻辑 (元素布局测量/滚轮事件)
│   │   │       ├── markdown_block.h # Markdown 块渲染缓存 (按块缓存, 配合 LazyScrollable)
│   │   │       ├── plugin_ui_items.h # 插件 UI 描述注册表快照 (面板/Info/状态栏/装饰/overlay)
│   │   │       ├── ui_components.h   # 组件描述 agentxx.ui.item 的**唯一渲染实现** (渲染 + 测量 + 行内命中区域)
│   │   │       ├── tui_keybind.h  # 键位规范化与 FTXUI 事件 → 键位串 (插件快捷键匹配)
│   │   │       ├── tui_theme.h   # TUI 主题配色 (含弹窗 surface* 面性风格配色)
│   │   │       ├── surface.h     # 弹窗面性风格外框 (+ 角标 + 内外留白 + 三区域拼接)
│   │   │       ├── framework/    # TUI 框架层
│   │   │       │   ├── tui_state.h       # TUI 状态聚合 (消息/侧边栏/排队输入等)
│   │   │       │   ├── tui_context.h     # TUI 渲染上下文 (theme/state/尺寸/服务端信息)
│   │   │       │   ├── tui_settings.h    # TUI 全局设置单例 (主题/动画/日志等级/更新检查开关)
│   │   │       │   ├── modal_container.h # 弹窗容器 (模态阻塞事件与渲染)
│   │   │       │   ├── ui_hit.h          # 命中登记表 UiHitRegistry (帧首清空 + 渲染时登记 + 坐标查询)
│   │   │       │   ├── ui_action_list.h  # 声明式条目列表 (键盘/鼠标/选中/分组标题统一实现)
│   │   │       │   ├── owned_reflect.h   # 元素自持的反射框 (元素跨帧缓存时 Box 不悬空)
│   │   │       │   └── tui_i18n.h       # 界面翻译表 (en/zh 两列, 缺键回退)
│   │   │       ├── text_layout.h # 文本布局辅助 (行数估算/硬折行; 消息列表与中断视图共用)
│   │   │       └── components/   # TUI 渲染组件
│   │   │           ├── message_list.h # 消息列表渲染
│   │   │           ├── interrupt_view.h # 中断输入项通用视图 (渲染/估算/交互; 形态由 UI 描述数据决定)
│   │   │           ├── sidebar.h      # 右侧边栏 (日志/信息/Planning)
│   │   │           ├── overlays.h     # 弹窗汇总头 (包含 overlays/ 下的每弹窗头; 模型/会话/设置/关于/
│   │   │           │                  #   更新提示/待发队列/上下文/mermaid/text/diff/custom/文件选择;
│   │   │           │                  #   文件选择实现见 src/io/tui/components/file_picker_overlay.cpp)
│   │   │           ├── overlays/      # 弹窗类按文件拆开: overlay_common.h (公共包含与前向声明),
│   │   │           │                  #   overlay_options.h (尺寸与外观选项), overlay_factory.h
│   │   │           │                  #   (createUniversalOverlay / overlayBlocksOf), 其余每弹窗一个头
│   │   │           ├── input_bar.h    # 输入栏
│   │   │           ├── status_bar.h   # 状态栏 (上下文占用/活动状态/插件状态项)
│   │   │           └── spinner.h      # 加载动画
│   │   ├── train/                # 训练模式 (train.h: EvolutionTrainingAgent 加载/用例加载/进化循环入口)
│   │   └── util/                 # 客户端工具 (util.h 通用小工具 / clipboard.h 剪贴板 / open_url.h 打开浏览器)
│   └── src/                      # 实现文件
│       ├── main.cpp
│       ├── config_loader.cpp      # 分层配置加载 / yaml 段合并 / yaml 根节点转 YamlAppConfig
│       ├── config_loader_yaml.h, config_loader_yaml.cpp # .env 与 yaml 底层辅助 (文件读取, 内置 ${VAR}, YAML 转 JSON, 只读节点访问)
│       ├── config_loader_sections.h, config_loader_sections.cpp # yaml 各配置段解析 (model / mcp / skill+memory / 顶层选项 / server / event / session / async_work / dev_mode / permission / plugin)
│       ├── mode_runners.cpp
│       ├── update_check.cpp     # 更新检查实现
│       ├── io/
│       │   ├── stdio/agent_stdio.cpp, stdin_reader.cpp
│       │   └── tui/
│       │       ├── agent_tui.cpp        # 线程与组件树生命周期 (构造/析构, start/stop, 上下文与组件树构建, 帧循环与全局键鼠, 帧统计)
│       │       ├── agent_tui_endpoint.cpp # 客户端端点与请求应答 (协议收发, 请求登记与应答配对, 分页/输入/连接重试)
│       │       ├── agent_tui_ui_actions.cpp # 界面状态与动作分发 (弹窗/菜单/侧边栏 tab/语言/toast/重绘)
│       │       ├── tui_plugin_ui_adapter.cpp # 插件界面适配 TuiPluginUiAdapter (内容渲染缓存, 表单状态与提交, 面板与可见性)
│       │       ├── agent_tui_update.cpp  # 更新检查的界面部分 (结果展示与弹窗)
│       │       ├── agent_tui_internal.h  # 上面几个文件共用的小工具 (消息折叠 / 动画常量)
│       │       ├── markdown_block.cpp, plugin_ui_items.cpp
│       │       ├── tui_theme.cpp, tui_settings.cpp, tui_i18n.cpp
│       │       ├── scrollable.cpp
│       │       ├── lazy_scrollable.cpp  # LazyScrollable 懒构建渲染实现
│       │       ├── text_layout.cpp      # 文本布局 (折行/行数估算)
│       │       ├── ui_components.cpp    # 组件描述唯一渲染入口 (能力段/适配/对外渲染测量入口, 行渲染分发与公共渲染 helper)
│       │       ├── ui_components_base.cpp # 基础换算 (尺寸, 文案, 文本折行, 行模型, 加载动画)
│       │       ├── ui_components_blocks.cpp # 块渲染 (diff / 图表 / 按钮 / 表格 / 键值 / 树 / 进度 / 迷你图)
│       │       ├── ui_components_form.cpp # 交互控件与表单 (控件渲染, 表单初始化/命中/键盘输入/取值)
│       │       ├── ui_components_item_blocks.cpp # 叶子块渲染 (文本/按钮/徽标/图标/加载动画/折叠/结构化块)
│       │       ├── ui_components_item_containers.cpp # 容器块渲染 (Row/Column/SizedBox/Padding/Align/Block 等)
│       │       ├── ui_components_list_block.cpp # 列表块 (ListViewBase / ListView) 与列表行/按钮行
│       │       ├── ui_components_internal.h # 上面几个文件共用的内部件 (ui_detail 命名空间)
│       │       ├── tui_sidebar_content.cpp # 侧边栏内容 (日志/信息/Planning)
│       │       ├── tui_log_sink.cpp        # TUI 日志接收器
│       │       ├── tui_test_access.cpp     # TUI 测试辅助方法 (仅本文件打开 AGENTXX_TUI_TEST_ACCESS, 正式程序不引用)
│       │       ├── framework/              # TUI 框架层实现 (ui_action_list/tui_settings/...)
│       │       └── components/             # 渲染组件实现: message_list / sidebar / overlays /
│       │                                   #   file_picker_overlay / input_bar / status_bar /
│       │                                   #   interrupt_view / spinner
│       │                                   #   弹窗按类别分文件: overlays.cpp (通用 text/diff/custom + mermaid, 带
│       │                                   #   共用小函数 overlays_internal.h), overlays_model.cpp (模型/会话选择),
│       │                                   #   overlays_settings.cpp (设置), overlays_log_menu.cpp (Logs 菜单),
│       │                                   #   overlays_update_notice.cpp / overlays_keybind_list.cpp /
│       │                                   #   overlays_about.cpp / overlays_failed_components.cpp (每个弹窗一个文件),
│       │                                   #   overlays_panels.cpp (待发队列/上下文)
│       │                                   #   interrupt_view 按职责拆成 interrupt_view.cpp (渲染 + 交互),
│       │                                   #   interrupt_view_layout.cpp (描述解析与布局), interrupt_view_state.cpp
│       │                                   #   (表单状态与提交通道), 共用小函数在 interrupt_view_internal.h
│       ├── train/train.cpp        # 训练实现
│       └── util/                  # util.cpp / clipboard.cpp / open_url.cpp
│
├── test/                         # agentxx_test 测试程序 (链接安装前缀的 agentxx_client_static 与 agentxx_plugin_logic)
│   ├── test.cpp                  # 测试入口: 模块注册与调度 (同步/异步模块分组)
│   ├── core/                     # lib (agentxx 核心) 测试实现 (*.cpp)
│   ├── plugin/                   # 插件测试实现 (*.cpp; dso_plugins/ 与 negative_compile/ 下为独立编译的用例源码)
│   ├── client/                   # client 侧测试实现 (*.cpp; 仅 AGENTXX_BUILD_CLIENT 编译)
│   ├── fixtures/                 # 共用夹具实现 (*.cpp; 与 include/agentxx-test/fixtures/ 同名对应)
│   └── include/agentxx-test/     # 测试头文件统一入口 (源码一律以 "agentxx-test/<组>/<模块>.h" 前缀引用, 与源码目录分离避免重名歧义)
│       ├── test_framework.h                   # 测试框架 (断言宏 / TestResult)
│       ├── test_module_list.h                 # 模块清单 (唯一来源: 名字 / 调度类 / 构建类 / 函数名)
│       ├── test_toolcall_args.h               # 工具参数类型自动修正测试
│       ├── test_ffi_c_api.h                   # FFI C API 测试 (生命周期/提交+应答/取消/超时/并发/HIL/headless)
│       ├── fixtures/                          # 各测试共用的夹具头 (声明或短实现; 长实现见 agent/test/fixtures/*.cpp)
│       │   ├── fake_provider.h                # 假 provider (脚本化响应/错误/延迟/工具调用 + 请求记录)
│       │   ├── http_recorder.h                # HTTP 录制/回放夹具 (HttpRecorder / HttpPlayer / HttpFixture)
│       │   ├── llm_simulator.h                # 本地 LLM 模拟器 (DaSimServer / startDaSimServer, 被多个模块复用)
│       │   ├── endpoint_fixture.h             # host 端点夹具 (EndpointFixture / EndpointIoScope)
│       │   ├── schema_artifact.h              # 生成物比对框架 (wire_schema / config_keys / test_modules)
│       │   ├── table_op.h                     # 插件表调用的同步等待 (tableOpWait / tableOpSubmit)
│       │   ├── plugin_thread_fixture.h        # 插件执行线程 + 工作池夹具
│       │   ├── coroutine_runner.h             # 在插件执行器上同步运行协程
│       │   ├── coro_util.h                    # 分离协程的闭包保活 (keepAliveRun)
│       │   ├── foreign_writer_lock.h          # 模拟外部进程持有会话目录写锁
│       │   └── ui_snapshot.h                  # UI 快照比较夹具
│       ├── core/                              # lib (agentxx 核心) 测试头 (与 core/*.cpp 同名模块)
│       │   ├── test_agent.h                   # CodeAgent 集成测试 (工具调用/多轮/权限模式/重试耗尽/异常拦截)
│       │   ├── test_agent_host.h              # AgentHost 主程序测试 (子代理派生/回收/agent 会话)
│       │   ├── test_training.h                # 进化训练测试 (变异/评估/优化/收敛判定/持久化)
│       │   ├── test_events.h                  # 事件类型测试
│       │   ├── test_event_stream.h            # EventBus / EventStream / RequestResponseStream 测试
│       │   ├── test_json.h                    # 自主 Json 解析/序列化测试
│       │   ├── test_json_view.h               # JsonView 只读视图测试
│       │   ├── test_json_reflection.h         # JSON 反射 (结构体 <-> Json) 测试
│       │   ├── test_interrupt_ui.h            # 中断描述 schema (块/控件/结果约定) 测试
│       │   ├── test_ui_items.h                # 组件描述解析/校验/纯文本降级测试
│       │   ├── test_event_bridge.h            # EventBridge 事件翻译测试
│       │   ├── test_interrupt_bus.h           # 中断总线 HIL 测试
│       │   ├── test_subagent_bus.h            # 子代理总线测试 (含批量委派/跨 agent 路由)
│       │   ├── test_concurrency.h             # 并发测试
│       │   ├── test_cancel.h                  # 取消语义测试 (CancelToken 双通道/operation_aborted 转换)
│       │   ├── test_message_supplement.h      # 消息补全/修复测试
│       │   ├── test_summarization.h           # 上下文压缩测试 (token 统计/去重/LLM 压缩)
│       │   ├── test_checkpoint_store.h        # 单检查点存储测试 (InMemorySingleCheckpointStore)
│       │   ├── test_graph_data.h              # graphData <-> Json/state 通道序列化测试 (中断 checkpoint 丢值回归)
│       │   ├── test_memgrowth.h               # 多轮内存增长测试 (泄漏检测)
│       │   ├── test_session_persistence.h     # 会话 SQLite 持久化测试 (消息/上下文/share store 写入数据库与重启恢复)
│       │   ├── test_remote_agent.h            # 远程 Agent (WS 传输 / host 端点) 测试
│       │   ├── test_mcp.h                     # MCP 协议测试 (多版本/HTTP/stdio)
│       │   ├── test_a2a.h                     # A2A 协议测试
│       │   ├── test_acp.h                     # ACP 协议测试
│       │   ├── test_websocket.h               # WebSocket 测试
│       │   ├── test_http.h                    # HTTP 客户端/服务器测试
│       │   ├── test_network_timeout.h         # 网络超时行为测试
│       │   ├── test_openai_provider.h         # OpenAI Provider 测试 (SSE/thinking/tool_calls/限流)
│       │   ├── test_anthropic_provider.h      # Anthropic Provider 测试
│       │   ├── test_string_util.h             # 字符串工具测试
│       │   ├── test_regex.h                   # 正则引擎测试
│       │   ├── test_diff_util.h               # Diff 工具测试
│       │   ├── test_aho_corasick.h            # Aho-Corasick 多模式匹配测试
│       │   ├── test_util_misc.h               # 杂项 util 测试
│       │   ├── test_settings_db.h             # 全局设置 SQLite 测试
│       │   ├── test_misc_fixes.h              # 杂项修复测试
│       │   ├── test_share_store.h             # ShareStore 测试
│       │   ├── test_subagent_tool.h           # 子代理工具参数校验与恢复测试
│       │   ├── test_worktree.h                # Git worktree 封装与隔离测试
│       │   ├── test_filesystem_tools.h        # 文件系统工具测试 (直测插件同一 *_impl.h 实现)
│       │   ├── test_command_tools.h           # 命令执行工具测试 (直测插件同一实现)
│       │   ├── test_math_tools.h              # 数学计算工具测试 (直测插件同一实现)
│       │   ├── test_web_search_tools.h        # 网络搜索测试 (直测插件同一实现)
│       │   ├── test_rag_search_tools.h        # RAG 搜索测试 (直测插件同一实现)
│       │   ├── test_string_tools.h            # 字符串工具测试 (html2md/regexp, 直测插件同一实现)
│       │   └── test_datetime_tool.h           # 日期时间工具测试 (直测插件同一实现)
│       ├── plugin/                            # 插件测试头 (与 plugin/*.cpp 同名模块)
│       │   ├── test_plugins.h                 # 插件系统测试 (加载/工具/事件/热插拔, 模块名 `plugins`)
│       │   ├── test_plugin_runtime.h          # 插件运行时测试 (生命周期/重试/取消/多实例句柄)
│       │   ├── test_plugin_sdk.h              # 插件 SDK 测试 (kit 工具/表单/组件/键位定时器 + 老主程序降级)
│       │   ├── test_plugin_bridge.h           # 插件桥接测试 (协程驱动桥/受控轮询/跨插件互调)
│       │   ├── test_plugin_resources.h        # 插件会话资源扩展测试 (Skill/Memory/MCP 声明式+运行时)
│       │   ├── test_plugin_multi_instance.h   # 插件多实例隔离测试 (三条硬性规则)
│       │   ├── test_client_plugins.h          # client 侧插件测试 (内置合并编译时跳过)
│       │   ├── test_codegraph_tools.h         # CodeGraph 插件集成测试 (search/context/callers/callees/path 共 5 工具)
│       │   ├── test_cpu_gpu_use.h             # system_monitor 插件集成测试 (系统资源监控)
│       │   ├── test_screen_capture.h          # screen_capture 插件集成测试 (仅 Windows)
│       │   └── test_text_selection_monitor.h  # text_selection_monitor 插件集成测试 (仅 Windows)
│       └── client/                            # client 侧测试头 (与 client/*.cpp 同名模块)
│           ├── test_config_loader.h           # YAML 配置加载测试
│           ├── test_mermaid_state.h           # Mermaid 状态图解析测试
│           ├── test_thread_id.h               # sessionId 生成唯一性测试 (模块名 `sessionId`)
│           ├── test_update_check.h            # GitHub Release 版本解析/比较与失败路径测试
│           ├── test_tui_input.h               # TUI 输入测试
│           ├── test_tui_interrupt.h           # TUI 中断交互测试
│           ├── test_tui_scroll.h              # TUI 滚动测试
│           ├── test_tui_settings.h            # TUI 设置持久化/更新检查条目/提示弹窗测试
│           ├── test_tui_sidebar.h             # TUI 侧边栏内容与段落测试
│           ├── test_tui_context_overlay.h     # 上下文弹窗命中测试
│           ├── test_tui_form.h                # 插件/中断表单交互测试
│           ├── test_tui_stream.h              # TUI 流式渲染测试
│           ├── test_tui_surface.h             # 弹窗面性外框/留白/角标测试
│           ├── test_tui_theme.h               # 主题配色与 dim 分流测试
│           ├── test_tui_ui_items.h            # 组件描述渲染/测量/命中区域测试
│           ├── test_tui_widget.h              # 弹窗/状态栏/输入栏命中与事件处理测试
│           └── test_tui_tool_header.h         # TUI 工具消息头部渲染测试
│
├── benchmark/                    # 性能与资源基准 (一般仅 release 编译)
│   ├── bench_resource*.cpp/h     # 资源基准场景: 六个真实轮次长上下文模块 (tui/stdio ×
│   │                             #   channel/ws、only_server、ffi), 见 design/benchmark.md
│   ├── bench_mem_probe.h         # 进程内存细项 (RSS/PSS/峰值/堆/碎片/可回收) 与
│   │                             #   smaps 模块级分解、分阶段增量追踪
│   ├── bench_mem_logical.h       # 逻辑内存统计 (会话消息/中间件/TUI 状态/持久化文件)
│   └── bench_util.h              # 结果结构 + 报告 (JSON/Markdown) + 基线对比
│                                 # 性能统计 (TUI 帧耗时等) 由全局标记控制: 基准程序启动时
│                                 #   打开 AgentConfigStatic::enableBenchmark, 正常使用默认关闭
│
├── third_party/                  # 第三方依赖
│   ├── boost/                    # asio / beast / process / exception
│   ├── codegraph-cpp/            # 代码图分析
│   ├── curl/                     # HTTP
│   ├── fmt/                      # 格式化
│   ├── FTXUI/                    # 终端 UI
│   ├── glob/                     # 文件 glob
│   ├── html2md/                  # HTML 转 Markdown
│   ├── hyperscan/                # 正则引擎
│   ├── iconv/                    # 字符编码转换
│   ├── liburing/                 # io_uring
│   ├── markdown_ftxui/           # markdown-ui: Markdown 渲染 (cmark-gfm 解析 + FTXUI DOM),
│   │                            #   含 Mermaid stateDiagram-v2 状态图渲染 (state_diagram.*)
│   ├── NeoGraph/                 # 图引擎 (LLM 调用/工具分发)
│   ├── OpenSSL/                  # TLS/SSL
│   ├── quickjs/                  # QuickJS (JS 插件引擎, submodule quickjs-ng, AGENTXX_ENABLE_PLUGIN_JS)
│   ├── simdjson/                 # JSON 解析
│   ├── sqlite3/                  # 数据库
│   ├── uchardet/                 # 编码检测
│   ├── yaml-cpp/                 # YAML 解析
│   └── zlib/                     # 压缩
│
├── ffi/                          # 其他编程语言绑定与客户端包
│   ├── dart/                     # Dart FFI 绑定 (ffigen.yaml 由 ffi_api.h 生成
│   │                             #   agentxx_ffi_bindings.dart; dart pub get + ffigen)
│   └── dart_wire/                # 纯 Dart wire 客户端包 (全消息模型 + JSON 编解码 +
│                                 #   WebSocket 连接管理; 不依赖 FFI 与原生库)
│
├── example/                      # 嵌入/绑定使用示例
│   └── ffi/dart/                 # Dart CLI 示例 (经 FFI 驱动 libagentxx:
│                                 #   流式渲染/HIL 权限与会话切换/mock LLM 基本功能检查)
│
├── plugins/                      # 插件 (独立动态库/目录, 仅依赖 plugin_api.h;
│                                 #   编译产物统一输出到 exec/plugins/<插件名>/;
│                                 #   CMakeLists.txt 另编出纯逻辑静态库 agentxx_*_logic 与测试用插件头,
│                                 #   导出包 agentxx_plugin_logic)
│   ├── cmake/agentxx_plugin_logicConfig.cmake.in # 导出包 agentxx_plugin_logic 的配置模板
│   ├── example_plugin/           # 示例 C++ 插件 (双端): 工具/功能埋点订阅/事件/能力/client 入口
│   ├── example_graph_node/       # Graph 扩展示例插件 (自定义节点类型 + set_graph_json 改图, 依赖 agent.graph 接口)
│   ├── example_js/               # JS 示例插件 (C++ 壳 + plugin.js; depends: javascript_engine)
│   ├── example_js_execute_command/ # JS 代码执行工具插件 (example_js_execute_command; depends: javascript_engine)
│   ├── example_resources/        # 会话资源贡献示例 (声明式与编程式 MCP/Skill/规则)
│   ├── example_feature/          # 功能埋点示例插件 (登记实现行 + 订阅同名频道)
│   ├── example_multi_mount/      # 一插件多 agent 挂载示例插件 (挂载作用域/会话/事件)
│   ├── agentxx_javascript_engine/ # QuickJS JS 运行时插件 (能力 interpreter.js; 专用 JS 线程+沙箱; agent/client 双入口)
│   ├── agentxx_codegraph/        # CodeGraph 代码分析插件 (search/context/callers/callees/path 共 5 工具 + client Info 栏段落)
│   ├── agentxx_filesystem/       # 文件系统 9 工具 (list/read/write/edit/glob/grep/move/copy/remove)
│   ├── agentxx_execute_command/  # 命令执行 2 工具 (bash/windows; 提示词模板在 prompts/*.txt)
│   ├── agentxx_math/             # 数学计算工具 (agentxx_math_calculate)
│   ├── agentxx_websearch/        # 网络搜索 2 工具 (web_search / web_fetch, format=markdown|raw)
│   ├── agentxx_rag_search/       # 向量语义搜索
│   ├── agentxx_string/           # 字符串 2 工具 (html_to_markdown/regexp)
│   ├── agentxx_system/           # 系统时间 (get_current_datetime)
│   ├── agentxx_planning/         # 规划工具 + client 侧 Plan 渲染 (类型级渲染器/实时装饰/Info 段落)
│   ├── agentxx_screen_capture/   # 屏幕捕获插件 (仅 Windows)
│   ├── agentxx_computer_use/     # 键鼠控制插件 (仅 Windows; depends: screen_capture)
│   ├── agentxx_system_monitor/   # 系统资源监控插件 (工具 + 周期采集 + client 侧 Info 栏渲染)
│   ├── agentxx_llm_uncensored/   # 附加系统提示词注入插件 (追加一段说话方式/内容要求的系统提示词段落)
│   ├── agentxx_audio_stream/     # 音频流捕获插件 (全平台跳过构建: 实现未启用)
│   └── agentxx_text_selection_monitor/ # 文本选择监听插件 (仅 Windows UIAutomation)
│
├── schema/                       # 客户端界面扩展 kit 的定义文件 (由描述层库的生成器产出
│                                 #   agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h
│                                 #   与 agent/js/agentxx_ui_kit.js; 见 gen_ui_kit.ps1)
│
├── js/                           # 给 JS 插件随目录分发的脚本
│   ├── agentxx_ui_kit.js         # agentxx 扩展 kit 的 JS 产物 (全局 pluginxx.ui.kit)
│   └── README.md                 # 用法与现状 (JS 侧界面入口与 kit 用法)
│
└── script/                       # 编译/测试脚本
    ├── deps/
    │   ├── build_common.sh       # shell 构建脚本共用步骤 (版本/ccache/环境检查/参数生成/strip)
    │   ├── deps.list             # 依赖版本、下载地址、sha256 与固定提交
    │   └── libbuild.sh           # Boost/OpenSSL/ragel 下载与自构建
    ├── gen_ui_kit.ps1            # 重新生成界面扩展 kit (改 schema/ 后跑)
    ├── linux_debug_build.sh
    ├── linux_release_build.sh
    ├── macos_debug_build.sh
    ├── macos_release_build.sh
    ├── macos_x64_release_build.sh
    ├── ios_release_build.sh
    ├── windows_debug_build.bat
    ├── windows_release_build.bat
    ├── cross_windows_release_build.sh
    └── cross_android_release_build.sh
```

### 文件编码与换行

- **本项目自己编写的文件统一 UTF-8 (无 BOM) + LF 行尾**: 代码 (`.h`/`.cpp`)、脚本
  (`.sh`/`.bat`/`.ps1`/`.py`)、文档 (`.md`)、配置 (`.yaml`/`.json`/`.env`)、schema 与
  生成物一律如此
  - 原因: 同一份文件要跨 Linux/Windows/macOS 使用; CRLF 会让 shell 脚本的 shebang
    失效、`git diff` 出现整文件噪声、字符串/哈希比对多出一个 `\r`
  - 中文按 UTF-8 直接存, 不做转义也不用 GBK; 文件不写 BOM (`\xEF\xBB\xBF` 会进
    字符串字面量, 破坏 `starts_with` 一类判断)
- `agent/third_party/` 是上游仓库 (含子模块), 保留上游的行尾与编码, **不强制改写**;
  本项目只保证自己新增/修改的文件是 LF
- Windows 侧注意: `Out-File`/`Set-Content`/`Add-Content` 与记事本默认写 CRLF, 部分 IDE
  新建文件也默认 CRLF —— 写文件时显式选 LF
- 自检: `git ls-files --eol` 看工作区与索引的行尾 (`w/lf` 为目标状态)

### 关键依赖关系

```
BaseAgent (基类)
  ├── GraphEngine (NeoGraph) + per-agent GraphRegistry
  │     ├── ModelCallWrapNode → OpenAIProvider / AnthropicProvider
  │     ├── ToolcallWrapNode → XXToolBase 工具集
  │     └── AgentStart/EndCallWrapNode
  ├── AgentRunner (统一中断循环, 主 agent 与子代理共用)
  ├── MiddlewareContext → 中间件栈
  ├── AgentContext
  │     ├── sessions (SessionsManager) → Session (per sessionId)
  │     │     ├── 展示历史尾部窗口 (仅 io 线程读写; 更早的按页回库, client 经 Wire 拷贝传输)
  │     │     ├── 会话 LLM 上下文 (typed 权威, io 线程读写; Json 形态按需生成)
  │     │     ├── cancelToken / modelName (io 线程读写)
  │     │     ├── activity / contextStats (atomic, 跨线程安全)
  │     │     ├── deltaSeq (普通 uint64_t, 仅 io 线程递增)
  │     │     └── io / bus (会话级)
  │     ├── sessions->sessionStore (SessionStore, SQLite 持久化; 可空)
  │     ├── ModelProviderRegistry (容器共享: 所有 AgentNode 一份, 见下)
  │     └── EventBus
  └── AgentConfig (可序列化 AgentSettings + 子代理瞬时覆写 SubagentOverrides)
        ├── ModelConfig = ModelConnectionConfig + ModelRequestOptions + ModelCapabilities
        └── AgentPrompt

AgentHost 进程级共享设施 (由容器注入给每个 AgentNode)
  ├── io_context (根与容器同一条线程)
  ├── thread_pool (插件阻塞工具 / 异步 offload)
  ├── ModelProviderRegistry (模型清单 + provider 实例缓存;
  │    同名模型的所有 agent 共用一个 provider / HTTP keep-alive 连接池)
  └── PluginManager (插件实例进程一份, 每个 agent 一份挂载)

CodeAgent (继承 BaseAgent)
  ├── 工具: lib 内仅 share_store/subagent/git_worktree (+延迟加载加载); 文件系统/命令/网络/
  │   RAG/字符串/系统时间/规划/CodeGraph 等全部经插件注入 (yaml plugin.list 段)
  └── 中间件: SubagentManager → Summarization → Permission → Skill → MemoryFile → LogPrint
      (planning/worktree 为插件+工具形态, 非中间件)

HostEndpoint (每个 AgentHost 一个; host io 线程单线程无锁)
  ├── connections_ (ConnectionTable: transport / 角色 / 能力 / 握手 / 参数 / host tool 名表 /
  │                    关注集合 / 广播订阅)
  ├── fanout_ (SessionEventFanout: 出站分发与会话事件观察者)
  ├── agents_ → AgentEndpoint
  │     ├── sessions_ (AgentSessionDirectory) → SessionRuntime (每会话, 按需创建)
  │     │     └── SessionRuntime (BaseAgent.runTurnAsync 经 SessionIO, 由它自己实现)
  │     │           ├── inbox_ (SessionInbox: 消息队列 / 队列状态 / collect 合并窗口)
  │     │           ├── deltaBuffer_ (DeltaReplayBuffer: 断线缓冲, 按条数上限)
  │     │           ├── interruptBroker_ (中断询问 pending/超时 + 压缩应答)
  │     │           ├── graceTimer_ (断线宽限定时器) / ledger_ (InputLedger: 输入记录持久化)
  │     │           └── 发布 / 展示历史同步 / 后台任务快照
  │     ├── modelPermissions_ (AgentModelPermissions: 模型清单/增删、权限状态)
  │     └── hostTools_ (AgentHostToolBridge: host tool 调用与应答)
  ├── 控制面 /agent WS 路由 → serveTransport (WS 连接或进程内 channel)
  └── ControlPlane (命令实现直连 AgentEndpoint / SessionRuntime; 会话事件经观察者回调)

Client (agentxx)
  ├── TUIClientAgentIO / StdIOClientAgentIO → ClientAgentIOBase
  ├── ChannelAgentIOTransport / WsAgentIOTransport → AgentIOTransportBase
  ├── ConfigLoader → YAML + .env
  └── ModeRunners → local/remote × tui/cli 组合
     ├── runLocalTuiUnified / runLocalCliUnified
     └── runRemoteTui / runRemoteCli

EventBus (事件总线)
  ├── EventStream<T> (单向: publish/subscribe/unsubscribe)
  ├── RequestResponseStream<Req, Resp> (双向: request/serve)
  └── 主题表 (Topic 命名空间常量)
```

---

## 附录 A: 核心数据模型 (conversation_types.h)

### ViewMessage (UI 展示消息)
- 通用字段: id (msgId, appendViewMessage 分配), role, text, startTimeMs/durationMs, collapsed
- 角色枚举 Role: User / Assistant / Think / System / Tool / Tip
- 角色专属 optional 子结构:
  - Tool: ToolData {toolName, toolCallId, toolResult, diff (edit diff 预留), toolFinished}
  - Think: ThinkData {reasoningTokens, isEncrypted}
  - Tip: TipData {tipLevel: Info/Warning/Error, running, interrupt (可选), turnStats (可选) }
    - TipInterrupt {interruptId, status (pending / handled / canceled / timeout / invalid), node, handle, resultText}: 中断的等待提示 (不可点击), 后续状态变化只改这一条
    - TurnStats {modelName, tps, promptTokens, completionTokens, totalTokens, cachedPromptTokens, compactionCount}: 轮次统计提示的结构化数据 (JSON `tip.turn_stats`, 字段 `model` / `tps` / `prompt_tokens` / `completion_tokens` / `total_tokens` / `cached_prompt_tokens` / `compaction_count`); 界面按它特化渲染, 旧对端继续读 `text` 单行摘要
  - 已删除: Role::Interrupt / InterruptData / InterruptStatus (改为待处理中断表 + Tip)
- 序列化: toJson/fromJson 供 Wire Sync 与写入数据库共用; 对应 role 下保证子结构非空

### Delta (流式增量事件, 统一 seq)
- Type: 消息级 6 个 stream_begin / text_token / thinking_token / insert_message / update_message / stream_end;
  界面状态类 5 个 turn_start / turn_end / node_start / node_end / gen_status
- 字段: seq (会话级单调递增, EventBridge 与 SessionRuntime 共用 `Session::nextDeltaSeq` 分配),
  msgId (消息级 op 一律按 id 寻址), text (流式段追加的文本), message (insert/update 时
  携带完整 ViewMessage), streamRole + think (stream_begin 时: 段角色与思考元数据),
  nodeName/startTimeMs/durationMs (节点与轮次计时), tps (turn_end 轮级平均速度),
  genPhase + toolName (gen_status 时)
- **工具行就是普通历史行**: 协议里没有 tool_start / tool_end —— 工具调用一开始就 insert_message
  一条 role=tool 的行 (正文是参数 JSON), 结果到达时 update_message 整条覆盖 (toolResult / toolFinished /
  status / durationMs 都在行上)。成败只由行里的 `status` 表示 (取值 `ok`/`failed`/`interrupted`/`canceled`,
  由执行层给出), 客户端不解析结果文本 (文本里出现 `[Error: ...]` 不代表失败)
- **提示行也是普通展示行**: 服务端写一条 role=tip 的行再按 id 下发
  (插入=insert_message, 状态更新=update_message); 没有单独的提示增量, 客户端也不再
  自造本地行 (副本里的行全部来自服务端)
- gen_status: 模型生成阶段占位提示 (Waiting 等待响应 / ToolCall 正在调用工具, toolName 为已解析出的
  工具名 / Done 清除), 仅 UI 展示不入历史。agent 侧在模型节点发出请求后发 Waiting, Provider 收到首个
  tool_call 分片时先定稿当前段再发 ToolCall, 节点结束/出错发 Done

### 展示历史 (viewMessages) 与客户端副本
- **agent 是唯一写者**: 什么时候切段、一段多长、耗时多少、默认折叠与否、id 怎么分配, 全在
  `EventBridge` 里决定; 客户端 (`ViewReplica`) 只做三种动作: 按 id 追加文本、整条 upsert、丢弃流式项
- **按模型步骤归组**: 一次模型调用 (一个模型节点) 里思考/正文**各至多一条行**; 上游把两者
  分多段交替送出时 (思考 → 正文 → 思考 → 正文, harmony 形态与部分网关转发 `reasoning_content`
  就是这样), 后一段并回同角色的那条行 (只下发该行的 token 增量), 不切成多条
  - 一条行只有一个正文槽, 所以"思考 + 正文"仍是两条行 (思考行在前、正文行在后); 与
    "一个 assistant 消息 = reasoning_content + content"的 LLM 上下文一一对应
  - 先正文后思考的罕见顺序按到达顺序落行 (思考行会排在正文行之后), 文字与历史一致, 只是块顺序不同
- **直播槽**: `ViewHistory::streamingView` 单独存正在输出的那一段 (不进 viewMessages,
  不占持久化序号、不写入磁盘、不参与分页); 定稿时用预留 id 走正常 `appendViewMessage`, 所以重连补拉/
  分页语义零改动; `WireSyncPayload.streaming` 把直播槽一并下发, 中途接入的客户端不会丢半截内容
  - 交错返回时直播槽可能是正文行, 而思考的后一段直接追加到已定稿的思考行 (客户端按 id 追加)
- **定稿后继续追加**: 重试提示 (`message_tip`) 与回退消息 (`messages`) 都是通道写入, 开头
  先定稿当前流式段, 所以网络失败重试后的输出按 id 追加到那条已定稿行 (`appendToStepRow`),
  不再开新段 (行顺序: 思考行 → 提示行 → 正文行); 客户端把这条"正在接收文本的已定稿行"
  记在 `TUIRenderState::liveRowId`, 界面在它头部继续显示加载动画 (见
  [tui.md](tui.md) §2.19), 新流开始 / 进入生成等待 / 节点或轮次结束时清空
  - 行正文落成定稿消息 (`messages` 写入) 之后再追加的文本属于下一条消息 (中断后重试),
    追加前先另起一段 (空行), 所以 `[Exception aborted]` 这类提示自己占一行,
    不与前后内容同行 (`StepRow::messageBoundary`)
- **定稿核对**: `messages` 通道写入时, 若该角色在本步骤只有一条行, 就把定稿文本/耗时
  对齐到同一 id 的行, 但**只增不减** —— 定稿文本完整包含行文本 (上游补发尾部) 才整条替换,
  其它不一致保留行文本 (流式中断后重试时定稿文本只含最后一次尝试的内容, 覆盖等于把用户
  已看到的内容抹掉, 无论 LLM 上下文丢掉还是保留那次半截输出); 文本一致就不发增量。
  行数超过一条 (异常的多次切段) 时只把思考元数据合并到第一条
- **取消/出错**: 已产出的半截内容照常定稿成行并写入磁盘 (用户看到过就进历史), 代价是展示历史比 LLM 上下文
  多一条未说完的 assistant 消息
- **不可见的行** (只有空白/零宽占位符) 在 agent 定稿处与客户端副本两处都过滤
- **内存只常驻尾部窗口**: 会话库里的展示历史是完整的 append-only 表, 会话对象只留最近
  `session.view_window_messages` 条 (默认 400, 0 = 全部常驻) 供写入/写回/增量补拉使用;
  这个窗口与"同步给客户端的尾窗"是两个独立的量 (后者由 `session_focus` 的 `historyTail` 决定)
  - 绝对下标 = `seq - 1`, 与库主键一一对应; 窗口记 `viewWindowBase()` 与总条数
    `viewMessageCount()`, "窗口内第 i 条"的绝对下标恒为 `base + i`
  - 超过上限时成批删掉头部 (每次至少 cap/4), **只释放内存, 库里一行不删**;
    淘汰后写回 (`updateViewMessage`) 命中不到行时只写库
  - 没有会话库时不淘汰 (内存是唯一副本, 淘汰等于永久丢历史)
- 旧版本兼容: 不做 —— wire 协议 `kVersion`/`kMinVersion` 同抬到 6 (连接上移 host 级、
  地址带 `agentId`、应答统一为 `reply`、`historyTail` 由 `session_focus` 声明),
  FFI API 当前为 7 (提交 + 应答; 导出面 33 个符号, 业务能力走具名导出函数与同名 op,
  见 [ffi.md](ffi.md))

### SyncPayload / MessageQueueItem
- SyncPayload {fromIndex (窗口首条绝对下标), messages[], streaming (直播槽, 可选), totalMessages, deltaSeq, messageQueue[], queueState, lastViewSeq, incremental, agentId, sessionId}
  - 完整同步: fromIndex=0, totalMessages==messages.size()
  - 尾窗同步: fromIndex=窗口起始下标 (>0 表示上方还有更早消息), totalMessages=会话总消息数, 客户端按 `get_view_messages` 分页拉取
  - deltaSeq: 快照序号 (= SessionMeta::deltaSeq, 即快照已包含 seq <= deltaSeq 的全部增量);
    客户端据此**覆盖**去重序号 —— 服务端进程重启/会话重建后 seq 从 0 重新计数,
    客户端若保留旧序号 (如 100) 会把之后 seq=1,2,... 的增量全部判为重复丢弃
    (表现为重连成功但界面永不刷新); 0 表示未提供 (客户端按 0 处理, 放行后续增量)
  - agentId / sessionId: 本份快照的会话地址 (一条连接可同时关注多个会话, 客户端据此分流)
- MessageQueueItem {id, text, model (待应用模型, 空=默认), createdAtMs}
- `session_focus.historyTail`: 客户端声明"恢复会话时要多少条尾窗" (0 = 完整同步, -1 = 未声明,
  由服务端 `initialSyncTailCount` 决定; 协议 v5 之前这里放的是链式哈希, 已删除 ——
  一致性由"绝对下标 = `seq - 1`"天然保证)

### Wire 协议分页语义
- `list_sessions`: keyset 游标 {beforeMs, beforeId, limit, keyword?} 按 lastActiveMs 降序分页; 服务端回 `reply.data = {sessions[], totalCount, hasMore, totalBytes}`
- `get_view_messages`: {beforeIndex, count} 请求 [max(0,before-count), before) 区间; 服务端回 `reply.data = {startIndex, totalCount, messages[]}` (append-only 下标恒定, 无竞态)
- `get_context` 等同步查询: 阻塞等待服务端 `reply` (最长 10s, 同一句柄同一时刻仅允许一个未完成的请求)

---

## 附录 B: 插件系统 v1 要点 (详见 plugins.md)

- COM 风格接口表查询: 核心 vtable 冻结 (alloc/free + query_interface; 原先放 strdup 的位置已移出 vtable, 改为基于 alloc 的头文件内联 `pluginxx_strdup`), 能力按 IID 字符串查询独立接口表 (每张表四件套: IID + `struct_size` + `version`/`_VERSION` + `_MIN_VERSION` + `_BASELINE_SIZE`; 判定 = `version >= MIN_VERSION` 且 `struct_size >= BASELINE_SIZE`); 插件级要求 `api_version >= PLUGINXX_MIN_API_VERSION`
- Agent 侧 20 张接口表: 9 张通用表 (`agentxx.*`: log / json / config / plugins / broadcasts / capabilities / scheduler / tasks / cancel, 另有不计入的 `agentxx_plugin_net`) + 11 张业务表 (`agentxx.agent.*`: tools / control / permission / session / model / prompt / resources / graph / mount / runtime / agent_type); 会话消息 (展示历史与 LLM 上下文各五个成员) 在 `session` 表里, 原来的 `context` 表已并入并删除; 命令表 (`control`) 让插件注册与调用控制面命令; agent 类型模板表 (`agent_type`) 让插件登记 `plugin.<插件名>.<名字>` 形式的 `agent_type` (内置/代码注册走 `agentxx.<名字>`)
- Client 侧 17 张接口表: 9 张通用表 (与 agent 侧同一套: log / json / config / plugins / broadcasts / capabilities / scheduler / tasks / cancel) + 1 张网络表 `agentxx_plugin_net` (两侧都提供) + 7 张业务表 (共享的声明式界面表 `agentxx.client.ui_content` 加 `agentxx.client.*` 六张: ui / session / wire / self / timer / keybind; 详见 client_plugin_api.h)。客户端事件走广播频道, 不再有 `events` / `json` / `log` 三张表
- 附加成员与结构体规则: 表成员只能追加在表尾 (基线不变 + `interfaceHas` 判定), 重排/改签名/删成员要换 IID; 跨边界结构体 (spec/input) 统一带 `struct_size` (填充方填长度, 读取方 `specSizeOk`/`specHas` 判定) —— 见 plugins.md §17
- 现代 SDK (plugin_kit.h): 
  - `AGENTXX_AGENT_PLUGIN_EXPORT` / `AGENTXX_CLIENT_PLUGIN_EXPORT` 声明式导出宏, 自动包裹 C ABI 异常守卫与实例上下文生命周期
  - `ToolSchemaBuilder` 链式参数构建器，自动与主程序 `toolPrompt` 提示词覆盖融合
  - `ArgReader` 强类型参数读取: 字符串转整数/浮点要求**整个**字符串都是数值 (不接受 `"100 lines"` 这种前缀匹配, 整数还要求落在目标类型范围内), JSON 浮点值转整数按“相近整数”取整 (与向上取整相差不超过 1e-6 时向上, 否则向下), 字符串转布尔忽略大小写认 `true`/`yes`/`y`/`on`/`enable`/`enabled`/`1` 与 `false`/`no`/`n`/`off`/`disable`/`disabled`/`0`, 读不到时交回默认值或报参数错误
  - `CancelRegistry` 框架级事件驱动取消注册表，提供会话取消即时回调与 `ScopedRegistration` 防悬挂互斥保护
  - `PluginBase` 状态基类 + `Task<T>` 锚定协程 + `sleep/yield/offload/call_tool/invoke_cap` awaiter
  - `tool/capability/providePoint/spawn` 便捷注册族
- 多实例三条硬性规则: 禁止可变全局 static / 状态经 user_data 闭包恢复 / 接口表缓存入实例上下文
- 导出控制: -fvisibility=hidden + version script 白名单 (PLUGINXX_EXPORT), 单端插件兼容 Android lld
- 平台支持: 各插件 CMakeLists 开头经 plugin_platform_support.cmake 判定 (screen_capture/computer_use/text_selection_monitor 仅 Windows, system_monitor 覆盖 Windows/Linux/Android/macOS 等)
- 工具复用: 内置插件经 `cxx_utilxx_base` / `cxx_utilxx` 静态库复用全部基础工具
  (各自静态链接, 符号隐藏互不冲突; 见 `docs/zh-cn/design/plugins.md` §5)

---

## 附录 C: 会话工作目录多源回退 (AgentContext::getSessionWorkDir)

回退链 (优先级从高到低):
1. WorktreeBinding.path (worktree 模式已绑定)
2. AgentContext::sessionWorkDirs_[sessionId] (会话级覆写, 如 ACP session/new 携带的客户端 cwd, mutex 保护任意线程注入)
3. AgentConfig::resolvedWorkDir() (yaml work_dir / 进程 cwd)
- 调用方统一经 getSessionWorkDir(sessionId) 取值, 不直接读进程 cwd / workDir
- 失效时返回空串由调用方处理 (如 Permission Ask 模式无 workDir 时不注册默认放行规则)

`AgentContext::getSessionBaseWorkDir(sessionId)` 取同一回退链去掉第 1 项 (不含 worktree 绑定) 的
结果, 即会话"真实所在目录" (会话覆写 > agent 配置 / 进程 cwd), 供展示类用途取值:
worktree 绑定是运行期经 `agentxx_git_worktree` 工具切换的临时状态 (工具结果里已说明相对路径
基准切换), 因此系统提示词的工作目录占位符取基准值 —— 进出 worktree 不会改变系统提示词。

### 会话临时目录与提示词占位符

- 会话临时目录: `AgentContext::sessionTempDir(sessionId)` = `{系统临时目录}/agentxx/{会话 ID}/`
  (`std::filesystem::temp_directory_path` + 目录段经 `SessionStore::sanitizeSessionId` 清洗,
  与会话数据目录同一套规则: 非法字符替换/超长截断加哈希/空 ID 记为 `default`)
  - 只做路径拼接, 不创建目录 (写文件时由工具创建父目录); 取不到系统临时目录时返回空串
- 系统提示词占位符 (写在提示词文本里, 由 `AgentPrompt::renderVars` 替换, 见
  `AgentContext::buildSystemPrompt` 的末尾统一替换):
  | token | 取值 |
  |-------|------|
  | `${work_dir}` | 会话工作目录基准值 (不含 worktree 绑定, 见上) |
  | `${temp_dir}` | 会话临时目录 (上一条) |
  | `${session_id}` | 会话 ID (空会话 ID 记为 `default`) |
  - 只做固定 token 的纯文本替换, 不按 fmt 模板解析: 自定义提示词里的 `{` `}` (JSON 片段/路径)
    不会触发解析异常; 取值取不到时替换为 `unknown`
  - 替换在拼接完成后统一执行, 自定义 `systemPrompt` 与各附加段 (`appendSystemPrompts`) 都生效
- 提示词文本统一放在 `agent/lib/src/agent/prompt.cpp` (构造函数里初始化):
  `prompt.h` 只声明成员与取值方式, 改提示词文本不会牵连所有包含该头文件的编译单元
  - **归属**: `systemPrompt` 只放人设 (身份 / 代码任务的工作方式 `Working on Code` / `Response Style`);
    主程序约定与通用准则直接放在附加段表里 —— `agentxx.runtime` (`Agent Runtime` + `Context Markers`)、
    `agentxx.workdir` (会话工作目录 / 临时目录)、`agentxx.behavior` (通用作业准则);
    它们不单独设 order, 与插件段一起按键名排序
  - 附加段键按前缀分归属: 内置段 `agentxx.` 开头, 插件写的段 `plugin.` 开头
    (插件写入入口只收 `plugin.` 开头的键, `agentxx.*` 与 `agentxx.protect.*` 拒绝)
  - 自定义人设 (FFI 的 `system` 键 / 插件 `prompt.systemPrompt` / `makeSubAgentConfig`)
    只替换 `systemPrompt`, 内置段照样拼进 system 消息; 主程序与配置可按同名键覆盖,
    JSON 给 `null` 则删除 (允许的定制)
  - 内置段不被训练改写: 字符级变异与 LLM 补丁都按
    `AgentPrompt::isBuiltinSectionKey` (键名 `agentxx.` 前缀) 跳过
  - 表中**只放内置工具** (share_store / subagent / git_worktree); 插件工具的提示词写在插件自身字面量里
    (少数插件经 `agentxx_agent_prompt` 接口表注入, 如 execute_command / codegraph / planning),
    表里仍保留“同名条目存在时覆盖插件提示词” (定制/本地化时可用)
