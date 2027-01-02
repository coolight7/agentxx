# 实施状态清单

> 相关文档: [index.md](index.md) · [security.md](security.md) · [plugins.md](plugins.md) ·
> [tui.md](tui.md) · [benchmark.md](benchmark.md)
>
> 本文是**单一实施状态清单**：功能融合比较文档（`resource/history/compare-agent/*.md`）
> 中每条设计的当前状态、代码位置和验收位置都记在这里。新增能力时先在此登记，
> 不要在各处零散写 TODO。
>
> 状态取值：**已实施**（有代码 + 有测试）· **部分实施**（限定范围完成）·
> **待实施**（已核定可行，未做）· **不做**（已核定不采用）· **未来计划**（保留方向，不排期）。

## 1. 架构与加载

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| ARC-1 | 核心边界可执行检查 | 已实施 | `agent/test/core/test_boundaries.cpp`（测试模块 `boundaries`） |
| ARC-2 | 目录级规则文件 | 已实施 | `agent/{lib,client,plugins,test}/AGENTS.md` |
| ARC-3 | 加载清单和启动断言 | 已实施 | `agent/lib/src/agent/base_agent.cpp`（`InitStep` 清单 + `verifyStartupAssembly`） |
| ARC-5 | 分阶段关闭与后台任务结束 | 已实施（不等待轮次） | `util/task_scope.{h,cpp}` + `BaseAgent::shutdownAsync`（停止输入 → 后台任务取消与收尾 → 关插件 → 刷盘）+ `AgentContext::markShuttingDown`；模块 `task_scope`、`shutdown_stages` |
| ARC-6 | 生效加载快照（启动日志 + `--dump-config`） | 已实施（限定范围） | `agent/lib/{include/agentxx/agent,src/agent}/assembly_snapshot.*`（配置侧 + 运行侧快照、渲染、启动日志）+ `agent/client/main.cpp` 的 `--dump-config`；模块 `assembly_snapshot`、`assembly_snapshot_io` |
| ARC-7 | 新能力不进入核心框架 | 已实施（纪律） | `agent/lib/AGENTS.md` |
| ARC-8 | 处理方使用窄接口（试点） | 部分实施（试点结论：不新增一层） | 现有等价窄接口：上下文 `nodes/session_context.h`（读/写入口 + 影子通道刷新）、权限走总线服务 `service.permission.check/reverify`、工具注册 `agentxx_agent_tools` 表 + `ToolAssemblyRecord`、子代理 `service.subagent`（`AgentHost::spawnBatch`）；四处都有测试替身用例（`prompt_stability_io` / `permission` / `assembly_snapshot_io` / `subagent_bus`），再包一层 C++ 窄视图属重复抽象，故不新增 |
| ARC-4 / ARC-7b / ARC-9 | 子系统配置视图 / 千行文件拆分 / 业务与策略分离 | 不做 | 提高内聚、无功能收益 |

## 2. 轮次与输入投递

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| LOOP-1 | 持久化收件箱（两段状态） | 已实施 | 会话库 `session_input` 表（schema v2）+ `SessionRuntime::recoverPendingInputs`；模块 `input_delivery` |
| LOOP-2 | `next-step` / `next-turn` / `inject` | 已实施 | `wire_protocol.h`（`delivery`）、`context.h`（待注入输入）、`nodes/session_context.cpp`（`drainPendingSessionInputs`）、`nodes/modelcall.cpp`；模块 `input_delivery` |
| LOOP-3 | 投递结果显式化 | 已实施 | `reply` 的 `data`（`status` / `delivery` / `itemId` / `reason` / `detail`）+ `InputStatus` / `InputRejectReason`；TUI 应答提示；模块 `input_delivery`、`wire_roundtrip` |
| LOOP-4 | QueueState 状态机 | 已实施 | `SessionQueueState`（`idle/running/paused/draining`）+ 队列同步携带状态；模块 `input_delivery` |
| LOOP-11 | `collect` 合并投递 | 已实施 | `EndpointConfig::collectWindow` + `flushCollectWindow`；模块 `input_delivery` |
| LOOP-5 / LOOP-6 / LOOP-7 / LOOP-8 / LOOP-9 / LOOP-10 | 幂等键 / 轮次表 / 请求抢占 / 步骤快照 / 优雅取消 / 失败结构化留痕 | 不做 | 现有中断+插入+重跑、view 消息记录与错误提示已覆盖需求 |

## 3. 上下文、提示词、技能与记忆

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| PRM-1 | stablePrefix / dynamicSuffix | 已实施 | `agent/context.cpp`（稳定段含运行时稳定附加段: 记忆文件/技能清单拼进 system 消息末尾，随前缀命中缓存）+ `nodes/modelcall.cpp`（末尾动态消息仅预留给插件/今后功能 + 稳定段哈希 + 动态段缺失告警）；模块 `prompt_stability`、`prompt_stability_io` |
| PRM-2 | 段落排序号（`order`） | 已实施（限定：只加 order） | `agent/prompt.{h,cpp}`（`PromptSectionMeta` / `setAppendSection` / `orderedAppendSections`）；模块 `prompt_stability` |
| PRM-4 | 记忆文件过大警告 | 已实施（限定：只告警） | `middlewares/memory_file.{h,cpp}`（`kOversizeWarnChars = 8000`）；模块 `plugin_resources` |
| PRM-5 | 技能优先级与同名裁决 | 已实施 | `middlewares/skill.{h,cpp}`（`SkillDirEntry` 优先级 + 同名裁决 + 来源展示）；模块 `prompt_stability_io` |
| PRM-7 | 请求体结构断言 + 稳定段哈希断言 | 已实施（限定：不做整段提示词快照） | 模块 `prompt_stability` / `prompt_stability_io` |
| CMP-3 | 结构化摘要与尾部原文 | 已实施 | `agent/lib/src/agent/prompt.cpp`（固定小节 Goal/Done/In progress/Blocked/Key facts/Next） |
| CTX-1 ~ CTX-9 | 来源化上下文 / 三态来源 / 消息来源 / 只读快照 / 历史替换记录 / 自定义条目 / 附件引用 / 工作上下文 / 会话重建入口 | 不做（CTX-7 暂缓：需先明确 provider 侧形态） | `flags`/`extra` 不进请求体、`history_contents` 保留旧版本等机制已覆盖需求 |

## 4. 持久化与崩溃恢复

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| STO-1 | 会话目录内核级写租约 | 已实施 | `agent/lib/{include/agentxx/agent,src/agent}/writer_lease.*`；模块 `writer_lease` |
| STO-2 | schema 版本校验与会话日志恢复 | 已实施 | `session_db.cpp`（`kSchemaVersion=5` 校验，旧库/高版本库拒绝打开）；`session_journal.h/.cpp` 与 `session_journal_db.h/.cpp`（`journal` 表帧校验 CRC32、尾部裁断、投影重放与重建、`writer_epoch`）；模块 `session_schema` |
| STO-8 | 用量记录 | 已实施 | `session_store`（`usage` 表）+ `nodes/modelcall.cpp`；模块 `usage_ledger` |
| STO-11 | settings_db 乐观版本 | 已实施 | `util/settings_db.*`；模块 `settings_db` |
| STO-12 | 会话标题与检索（存储层） | 已实施 | `session_store`（`sessionTitle` / `setSessionTitle` / `searchSessions`）；模块 `session_schema` |
| STO-12b | 标题/检索的协议与 TUI 入口（RET-1a） | 已实施（TUI 检索入口已移除） | `list_sessions.keyword` + `rename_session`（`reply.data = {title}`）+ `SessionInfo.snippet`；端点 `handleRenameSession` / `listSessionsFor`；TUI 会话弹窗保留 `Ctrl+R` 改名（弹窗检索行已删除，关键词检索能力仍在协议与存储层）；模块 `session_admin`、`wire_roundtrip`、`tui_surface` |
| STO-4 | `view_message.seq` + `session_focus.afterViewSeq` 增量补拉 | 已实施（限定范围） | `session_store.cpp`（显式序号 + `loadViewMessagesAfter`）、`session_endpoint.cpp`（增量补拉策略）；模块 `session_sync` |
| STO-5 | 持久化语义分级（`persistNow` / `persistThrottled`） | 已实施 | `Session::persistNow` / `persistThrottled`（用户输入/工具结算/压缩完成/轮次终态立即写入磁盘）；模块 `persist_semantics` |
| STO-9 | 持久化降级可见（首次写失败推 `MessageTip`） | 已实施（限定范围） | `SessionStore::lastWriteError` + 会话持久化回调；模块 `persist_semantics` |
| STO-13 | 会话导出与取证包 | 已实施（并入 OBS-4） | `agent/diagnostics.*` 的 session 段（可选含消息正文，默认只有计数与用量）+ CLI `--dump-diagnostics`；模块 `observability` |
| STO-3 / STO-6 / STO-7 / STO-10 | 事件序列表 / turn-attempt 表 / 启动清账 / 大写入不阻塞 io 线程 | 不做 | 读模型已足够；`viewMessages` 可直接返回记录 |

## 5. 工具系统

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| TOOL-1 | 分阶段并行 prepare / dispatch / finalize | 已实施 | `nodes/toolcall.cpp`（prepare/run/finalize 三段）；模块 `toolcall_parallel` |
| TOOL-2 | 并发分类与上限 | 已实施 | `tools/tool.h`（`supportsParallel`）+ `AgentConfig::toolParallelMaxConcurrency`；插件 flags `AGENTXX_PLUGIN_TOOL_FLAG_PARALLEL_SAFE` |
| TOOL-3 | 并行取消与收尾 | 已实施 | `nodes/toolcall.cpp`（按声明顺序写回、已完成结果保留、未完成补 `[Canceled]`）；模块 `toolcall_parallel` |
| TOOL-16 | 按规范化文件路径排队执行 | 已实施 | `plugins/agentxx_filesystem/filesystem_impl.h`（`PathLockTable` / `lockPathBlocking` / `lockPathAsync`，写与读-改-写共用同一把锁）；模块 `filesystem` |
| TOOL-17 | 执行环境加固（`NO_COLOR` / `TERM` / `PAGER` / locale / `PWD` / 输出编码 UTF-8：`PYTHONIOENCODING` / `PYTHONUTF8` / `JAVA_TOOL_OPTIONS`（含 `file.encoding`）；系统代码页变量 `AGENTXX_EXEC_*_CODEPAGE`；原生工具的混合编码输出**不做按段改写**（整段保证是合法 UTF-8：按系统代码页转，判定不出时非法字节换 U+FFFD），读不准的部分由提示词引导模型自行切控制台解码或写文件后显式读回） | 已实施 | `plugins/agentxx_execute_command/execute_command_impl.h`（`kEnvPresets` + `resolveEnvPresets`）与 `execute_command_env.h`（`systemCodePages` / `consoleEncodingSection`）；模块 `command` |
| TOOL-12 | 工具可用性诊断（并入 ARC-6 快照） | 已实施（限定范围） | `AgentContext::ToolAssemblyRecord` + `assembly_snapshot.cpp`（来源 / 开关 / 被白名单过滤原因）；模块 `assembly_snapshot_io` |
| TOOL-4 / TOOL-5 / TOOL-6 / TOOL-7 / TOOL-8 / TOOL-9 / TOOL-10 / TOOL-11 / TOOL-13 / TOOL-15 | 分发层超时 / 结果守卫 / 聚合预算 / 结构化定位符 / 结构化结果 / 单调 guard / 错误状态 / 公告身份 / 审批身份绑定 / 后置上下文 | 不做 | 各工具自带超时、share_store 定位、异常分类已覆盖；插件为受信代码（见 [security.md](security.md)） |
| TOOL-14 | 延迟工具暴露级别 | 后续计划 | 现有延迟加载不完善，暂不启用 |

## 6. LLM provider 与成本

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| LLM-2 | 错误分类与重试策略 | 已实施 | `nodes/llm_error.{h,cpp}`（分类 + 有界指数退避 + `retry-after`；**任何失败都重试**，`llm.max_retry` 是次数上限的唯一来源，分类只影响等待基数（网络 1s / 超时与未知 2s / 服务端 3s / 限流 5s）；网络/传输层故障单列一类并判在所有状态码规则之前，只为拿最短退避（连接/读写、域名解析、TLS 与证书、代理与隧道、HTTP/2 流控、平台 socket 错误码、响应流没走完的 ` &#124; stream: recv=…B` 后缀；状态码只在**独立成词**时才算，否则字节数里的 `403` 会把读超时判成鉴权）；**不允许**再加"这类不重试"的判断，也不允许从错误文本推断上下文超限）+ `nodes/modelcall.cpp`（停止重试只有取消与达到 `llm.max_retry`）；模块 `llm_error`、`agent`、`fake_provider` |
| LLM-3 | 溢出一次性压缩重试 | 已移除 | 已删除：按错误文本/状态码判定"上下文超限"经常误判（400/413 与 `context length` 一类字样并不等于真超限），误判的代价是白压一次历史；上下文长度只由自动压缩处理（超过上限 75% 触发）。说明与警告见 `nodes/llm_error.h` |
| LLM-5 | 假 provider | 已实施 | `agent/test/include/agentxx-test/fixtures/fake_provider.h`（脚本化固定流/错误/延迟/工具调用 + 请求记录）+ 模块 `fake_provider`；本地 HTTP 模拟器继续覆盖 provider 内部解析 |
| LLM-7 | 处理方退出取消 | 已实施 | `agentxx/nodes/provider_call_scope.h`（`ProviderCallScope`：`fork` 出单次调用取消域，RAII 在处理方放弃时只中止本次调用）+ `nodes/modelcall.cpp` 接线；模块 `provider_call_scope` |
| LLM-8 | 缓存断点与缓存用量 | 已实施 | Anthropic 请求加载（`ModelConfig::cacheControl` + `AnthropicProvider::applyCacheBreakpoints`：系统提示/工具定义/最后一条正文消息加 `cache_control` 断点，跳过末尾动态段）+ 用量换算（`input_tokens + cache_read + cache_creation` → `prompt_tokens`，缓存写入量经 `provider_common.h` 额外字段进用量记录 `usage.cache_write_prompt_tokens`，schema v3）；模块 `anthropic_provider`、`fake_provider`、`session_schema`、`config_loader` |
| LLM-13 | HTTP 录制回放 | 已实施 | `agent/test/include/agentxx-test/fixtures/http_recorder.h`（`HttpRecorder` 录制器 / `HttpPlayer` 回放器 / `HttpFixture` 固定装置 + 脱敏）；模块 `http_recorder` |
| LLM-4 / LLM-6 | 静默看门狗 / 流式拼接唯一实现 | 已实施 | provider 内拼接 + 看门狗（`index.md` 协议支持一节有说明） |
| LLM-1 / LLM-9 / LLM-10 / LLM-11 / LLM-12 | 模型能力元数据 / 轮次局部回退 / 凭据分层 / 连接状态 / 结构化输出入口 | 不做（9、12 后续计划） | 不补价格与能力元数据；provider 全走 HTTP |

## 7. 上下文压缩与预算

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| CMP-1 / CMP-2 / CMP-4 / CMP-5 / CMP-6 / CMP-7 / CMP-8 / CMP-9 | 预算统一规则 / 剪枝-度量-摘要 / 原文可回取 / 压缩事务 / 恢复元数据 / 质量门 / 缓存前缀 / 记忆提醒 | 不做（CMP-8 保持现状） | 现状：确定性清理 → 子代理摘要 → `hardTruncate`；原文在 `viewMessages` 可查 |

## 8. 权限与安全

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| SEC-2 | 权限决定与理由（`decision/reason/rule/target`） | 已实施 | `middlewares/permission.{h,cpp}`（`PermissionReason` / `PermissionDecision` / `explainTarget`）；模块 `permission` |
| SEC-5 | 执行前目标复验（批准目标 = 实际执行目标） | 已实施 | `service.permission.reverify` + `reverifyApprovedTargets` + `nodes/toolcall.cpp` 的 prepare 末尾复验；模块 `permission` |
| SEC-9 | 安全责任与边界文档 | 已实施 | [security.md](security.md) |
| TST-10 | 安全负面测试（判定规则正确性） | 部分实施 | 模块 `permission`（配置拒绝优先于授权策略 `allow`、工作区隔离优先于白名单、未声明权限放行）；软链接越界用例待补（依赖 SEC-6 未来计划） |
| SEC-1 / SEC-3 / SEC-4 / SEC-7 / SEC-8 / SEC-10 / SEC-11 / SEC-13 / SEC-14 / SEC-15 | 危险工具声明全覆盖 / 审批持久化 / 出网策略 / 审计 / 项目信任 / 规则定义分离 / 样例校验 / 先读后编辑 / 内容扫描 / 通用动作权限 | 不做 | 见 [security.md](security.md) §1 三条基本判断 |
| SEC-6 / SEC-12 | 符号链接真实路径 / 可选沙箱后端 | 未来计划 | 真隔离路径；实施前先定平台能力与文案 |

## 9. 客户端与 UI

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| UI-1 | 客户端模型层（分页窗口 / 队列镜像 / 重连 seq） | 已实施 | `client/.../io/tui/model/{history_window,queue_mirror}.{h,cpp}`（值类型，随渲染快照复制）+ TUI 接线；模块 `tui_model`、`tui_scroll`、`tui_stream`；边界见 `boundaries` 的模型层规则 |
| UI-2 | UI 快照夹具（固定尺寸文本 + 命中区基线） | 已实施（含 TST-5） | `agent/test/{client/test_ui_snapshot.cpp,include/agentxx-test/fixtures/ui_snapshot.h}` + 基线 `agent/test/snapshots/ui/`；模块 `ui_snapshot`（一条命令更新 `AGENTXX_UPDATE_UI_SNAPSHOTS=1`） |
| UI-3 | 未知组件宽容降级（补两个测试） | 已实施 | `test_tui_ui_items.cpp`（未知字段 / 高版本组件 / 未知枚举值）；模块 `tui_ui_items` |
| UI-4 | 渲染层边界测试 | 已实施 | 模块 `tui_ui_items`（空注册表渲染）+ `boundaries`（渲染层 include 规则） |
| UI-5 | 输入栏硬件光标（终端不支持时降级） | 已实施 | `tuiHardwareCursorSupported()`（`ui_components.*`）+ 能力段 `terminal.hardware_cursor`（唯一来源）；模块 `ui_capabilities`、`tui_input` |
| UI-9 | 能力与体验级别声明 | 已实施 | 客户端能力段 JSON 追加 form/layout/terminal 体验字段（`client/include/agentxx-client/io/tui/tui_plugin_adapter.h`）；模块 `ui_capabilities` |
| UI-6 / UI-8 / UI-10 | Markdown offload / 进度卡 slot / 文案检查 | 不做 | 现有渲染与测量共用实现足够 |
| UI-7 | 统一浮层管理器 | 未来计划 | 需要时再引入最小浮层模型 |

## 10. 协议与服务形态

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| PRO-1 | 消息往返测试 | 已实施 | 模块 `wire_roundtrip`（全消息类型往返 + 幂等 + 未知字段/类型兼容）；`remote_agent` 亦有协议往返段 |
| PRO-3 | 协议版本与能力握手 | 已实施 | `WireProtocol` 常量 + `WireHello/WireHelloAck` 的版本与能力字段；服务端版本检查（不静默降级）、客户端重连声明与拒绝处理；模块 `wire_roundtrip` / `remote_agent` |
| PRO-4 | 生成 `wire-schema.json` 与字段文档 | 已实施 | 模块 `wire_schema`（每条消息一个示例 → 生成 `agent/schema/wire-schema.json` + [wire-protocol-fields.md](wire-protocol-fields.md)，逐字节比对做新鲜度校验，`AGENTXX_UPDATE_WIRE_SCHEMA=1` 一条命令更新） |
| PRO-5 | 连接阶段与错误分类 | 已实施 | `WireConnectionStage`（unhandshaken/ready/reconnecting/draining）+ 传输 `stage()/setStage()` + WS 流转 + 未握手拒绝业务消息（`reply.reason = invalid_state` + `WireErrorCode::NotHandshaken`）；请求失败走 `WireReply.reason`（`WireReplyReason`），连接级错误走 `WireError`；模块 `input_delivery`、`remote_agent` |
| PRO-7 | 会话 ID 校验统一化 | 已实施 | `HostEndpoint` 按地址 `(agentId, sessionId)` 统一校验与路由（根不存在回 `reply.reason = agent_not_found`，会话级请求缺 `sessionId` 回 `invalid_args`，未关注会话按需建出）；`remote_agent` 的 `session scope validation` 用例 |
| PRO-8 | stdio JSONL 一次性运行 | 已实施 | `agent/lib/{include/agentxx/agent/io,src/agent/io}/jsonl_io_transport.*`（`JsonlAgentIOTransport` + `jsonlEncodeMessage`/`jsonlDecodeLine`）+ `agent/client/src/io/jsonl/jsonl_mode.cpp`（`agentxx jsonl`）；模块 `jsonl_mode`、`jsonl_runner`；见 [index.md](index.md) §命令行使用 "JSONL 模式" |
| PRO-11 | 统一错误对象与 wire 错误码 | 部分实施 | `WireErrorCode`（`wire_messages.h`，未知码按 `Internal`）+ 会话校验/错误应答已用；工具与节点边界的统一错误对象待补 |
| PRO-2 / PRO-6 / PRO-9 / PRO-10 / PRO-12 | 幂等键 / durable after 游标 / daemon / 开放 SDK / 结果状态元数据 | 不做（6 并入 STO-4） | 已支持常驻 server、同进程合并启动、FFI |

## 11. 插件与扩展机制

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| PLG-1 | 注册可逆与清理审计 | 已实施 | `PluginMount::registrationInventory`（按生效事实计数; `PluginManager::registrationInventory` 逐挂载汇总）+ `PluginListView` 诊断字段；模块 `plugin_cleanup` |
| PLG-2 | 声明式贡献集合与重算 | 已实施 | 提示词贡献模型（`PromptKeyState`：base + 按 sequence 的全部存活贡献，删除 owner 贡献后重新合成）+ `plugins.md` §15.7；模块 `plugin_cleanup` |
| PLG-4 | 独占能力 slot（执行图定义） | 已实施 | `PluginMount::setGraphJson` / `releaseGraphDefinitionSlot`（占用者记载 + 他人占用被拒 + 禁用/卸载恢复占用前定义; 独占按挂载算, 每个 agent 一份）；模块 `plugin_cleanup` |
| PLG-6 | 加载树与域视图查询 | 已实施（限定：并入 ARC-6 快照） | `--dump-config` + 启动加载快照两段: `plugins`（进程角度: 挂载数/挂载到哪些 agent/清单资源）+ `plugins_agent`（本 agent 角度: 各插件实体计数）；`--dump-diagnostics` 含 `## plugin mounts` 与 `## session store roots` |
| PLG-7 | 教学式错误与信任声明 | 已实施 | `PluginManager::diagnosePluginPath`（路径/清单/入口符号逐项给出怎么改）+ 加载失败 WARN + `plugins.md` §15.7 信任声明；模块 `plugin_cleanup`、`plugin_resources` |
| PLG-8 | 文档分页与接口表数字校验 | 部分实施（拆分不做） | 接口表名称集合与数量常量（`PluginManager::kInterfaceTableCount` = 21 / `ClientPluginManager` = 9）由 `boundaries` 规则 7/8/9/10 校验（含 `index.md`）；`plugins.md` §8 澄清通用表查询 IID；文档拆分经核定不做（纯重组、收益低于改动成本） |
| PLG-12 | 一次加载 / 多 agent 挂载 | 已实施 | `PluginManager`（进程一份：实例表 + 挂载表）+ `PluginMount`（每 agent 一份: 工具/权限/回调/提示词/功能埋点/图/资源）+ `AgentHost::loadPluginsAsync` + `plugin.mount` 策略；引用 `PluginxxScopeRef` 定位 agent, 会话存储根按 agent 独占；模块 `plugin_host_mount`、`plugin_multi_mount`；见 `plugins.md` §18 |
| PLG-10 | 插件加载耗时与注册计数诊断 | 已实施（限定范围） | `plugin_manager.h`（`PluginListView` 诊断字段）+ `plugin_manager_lifecycle.cpp`（加载耗时 + 加载摘要日志）；模块 `assembly_snapshot_io` |
| PLG-3 / PLG-5 / PLG-9 / PLG-11 | 细粒度变更事件 / manifest schema / 作用域过滤 / 加载许可 | 不做 | 无派生缓存；`args` 原样转发；子代理白名单已实现 schema 与执行同时不可见 |

## 12. 配置

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| CFG-1 | 配置补齐与统一校验（键路径 + 来源 + 致命/警告） | 已实施（限定范围） | `agent/lib/{include/agentxx/agent,src/agent}/config_validation.*` + `agent/client/main.cpp` 的 `validateStartupConfig`；模块 `config_validation` |
| CFG-8 | 设置与配置边界（YAML / settings_db / 安全状态） | 已实施 | `docs/zh-cn/design/configuration.md` + `AgentConfig::languageExplicit` 接线 |
| CFG-9 | 生成式配置键目录 | 已实施 | `agent/test/core/test_config_keys.cpp`（键目录表 + 真实加载校验 + `config_loader.cpp` 源码扫描）、生成物 `agent/schema/config-keys.json` 与 [config-keys.md](config-keys.md)（`AGENTXX_UPDATE_CONFIG_KEYS=1` 一条命令更新）；共用生成器框架 `agent/test/include/agentxx-test/fixtures/schema_artifact.h`；模块 `config_keys` |
| CFG-10 | 配置运行侧归属（服务端 / 客户端 / 两侧） | 已实施 | [configuration.md](configuration.md) 第 5 节（运行形态表 / 键归属表 / 客户端显示项来源 / 新增键该放哪）+ `agent/client/main.cpp` 的 `clientOnlyMode`（`applyPluginListConfig` 两侧共用、`applyServerRuntimeConfig` 只给跑 agent 的进程）；[config-keys.md](config-keys.md) 新增「归属」列（`config_keys` 的 `keyOwnerOf`，未归类会让模块失败） |
| CFG-2 / CFG-3 / CFG-4 / CFG-5 / CFG-6 / CFG-7 | 配置版本迁移 / 来源清单 / 模型元数据 / 世代快照 / 凭据分层 / 项目信任 | 不做（3 并入 ARC-6） | 结构变化用告警 + 内存态适配；不写版本、不改源文件 |

## 13. 检索、诊断与监控

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| RET-1a | 会话搜索/改名的协议与 TUI 入口 | 已实施（TUI 检索入口已移除） | `list_sessions.keyword`、`rename_session`（`reply.data = {title}`）、`SessionInfo.snippet`；TUI 会话弹窗保留 `Ctrl+R` 改名（检索行已删除，关键词检索能力仍在协议与存储层）；模块 `session_admin`、`tui_surface` |
| OBS-3 | 关键指标（首 token / 轮次耗时 / 压缩次数等） | 已实施 | `util/observability.*`（`KeyMetrics`：轮次终态/TTFT/轮次耗时/模型调用与用量（含缓存读+写）/工具四终态/压缩前后 token）+ 加载快照 `metrics` 段；模块 `observability`、`fake_provider` |
| OBS-4 | 诊断包导出 | 已实施 | `agent/diagnostics.*`（`buildDiagnosticsText` + `redactSecrets` + 日志环形捕获：只保留最近 512 行，与 TUI `TUILogSink`、FFI 日志环同上限）+ CLI `--dump-diagnostics`；模块 `observability` |
| OBS-5 | 模块级日志开关 | 已实施 | `utilxx_base/log.h`（`LogEntry::module` + `logModuleOf` + `LogDispatcher::setModuleLevel/clearModuleLevels` + `applyLogModuleLevelSpec`）、主程序插件日志记为 `plugin.<名字>`（`pluginxx/host/tables_impl.h`）、CLI `AGENTXX_LOG_MODULES=前缀=级别,...`；模块 `log_modules`；见 [index.md](index.md) §按模块调日志级别 |
| RET-1b / RET-2 / RET-3 / RET-4 / RET-5 / OBS-1 / OBS-2 | FTS5 索引 / 标题元数据独立 / 附件校验元数据 / 结构化定位符 / opId / `get_diagnostics` / telemetry 边界 | 不做（RET-2 已并入 STO-12、OBS-2 保留为设计约束） | 逐会话子串扫描够用；share_store 已有行定位提示 |

## 14. 测试与检查

| 编号 | 内容 | 状态 | 代码位置 / 验收 |
|---|---|---|---|
| TST-1 | 假 provider（固定流 / 错误 / 延迟 / tool call） | 已实施 | `agent/test/include/agentxx-test/fixtures/fake_provider.h` + 模块 `fake_provider`（经 `ModelProviderRegistry::setProvider` 注入） |
| TST-2 | Wire 往返与 schema 一致性 | 已实施 | 模块 `wire_roundtrip`（往返 + 兼容）+ `wire_schema`（生成物与实现一致性、覆盖度） |
| TST-3 | 持久化恢复测试 | 已实施 | 模块 `session_schema`（新库结构、旧库/高版本库拒绝、尾部不完整裁断、中间损坏拒绝、投影落后重放、投影超前重建、`writer_epoch`）；“崩溃未闭合轮次”随 STO-7 不做 |
| TST-4 | 并发与竞态清单 | 已实施 | 模块 `race_guards`（取消 vs 结算 / 中断应答进行中 / 并行乱序提交 / 执行中注销 / 节流 vs 轮末）+ `toolcall_parallel`；插件卸载与 inflight 由 `plugin_runtime`·`plugin_multi_instance` 覆盖 |
| TST-6 | 一致性测试框架 | 已实施 | 模块 `storage_consistency`（同一份键值语义跑 4 个后端：settings_db / SessionStore.store / share store 内存 / share store 回库） |
| TST-7 | 边界/导出/清理检查 | 已实施 | 模块 `boundaries` 15 条规则（`kRuleTable` 单一编号：依赖方向 / 渲染层 include / 导出白名单配置 / 接口表数量与名称集合与四件套与成员顺序 / UI 组件名 / 文档路径 / 客户端模型层 / JSONL 模式 stdout 纪律 / 称呼与用词）+ `agent/script/check_plugin_exports.sh`（二进制导出白名单）；插件注册清理基线见 PLG-1 |
| TST-8 | CI 一次命令检查 | 已实施 | `agent/script/gate.sh`（Linux/macOS: 构建 + 全模块 fail-fast + 导出白名单 + SDK 反例编译 + 可选基准）、`agent/script/gate.ps1`（Windows 等价物） |
| TST-9 | 测试隔离、耗时和脱敏 | 已实施 | 独立临时目录 + 每模块耗时/用例数（`test.cpp` 打印 `(N ms)`）+ 启动清凭据环境变量（`clearCredentialEnv`）+ `redactSecret` 脱敏助手（`agentxx-test/test_framework.h`） |
| TST-10 | 安全负面测试 | 部分实施 | 见 §8 |
| TST-5 | UI 快照夹具 | 已实施（并入 UI-2） | 见 §9 UI-2 |
| TST-11 / TST-12 / TST-13 / TST-14 / TST-15 | 产物级 e2e / 覆盖率检查 / 状态清单 / 守卫有效性用例 / 测试目录分组 | 部分实施 | 本文即 TST-13；TST-14 为 `agent/lib/AGENTS.md` 评审约定；benchmark 已覆盖真实两进程与 PTY |

## 15. 未来计划

| 编号 | 内容 | 触发条件 |
|---|---|---|
| SEC-12 | 可选沙箱执行后端（bubblewrap / Landlock / Seatbelt） | 需要在不可信内容或多用户环境部署时 |
| SEC-6 | 符号链接真实路径判定（先覆盖写操作） | 与 SEC-12 同批评估 |
| SEC-8 / CFG-7 | 项目信任（首次在项目路径启动时询问一次） | 需要加载不可信项目配置时 |
| UI-7 | 统一浮层管理器 | 浮层数量继续增长、锚点与层级规则开始重复时 |
| LLM-9 | 轮次局部模型回退 | 先定触发条件、候选模型来源与能力兼容校验 |
| LLM-12 | 结构化输出统一入口 | 出现第一个需要强制 JSON 输出的场景（标题生成 / 计划校验 / 抽取） |
| TOOL-14 | 延迟工具暴露级别 | 延迟加载实现完善后 |
| JOB-1 ~ JOB-12 | 作业表、进度、子代理记录、配额车道、fork 上下文、可继续子代理、定时任务、跨会话观察者 | 子代理改造排期时整体设计 |
| OBS-2 | telemetry 内容边界（设计约束） | 出现 telemetry 出口时 |
| PRO-13 | 重连重放缓冲的字节上限（现为只有条数上限 `deltaBufferCap`） | 单条增量载荷变大、或实测出现重放缓冲占用异常时；估算函数 `estimateWireDeltaBytes` / `estimateViewMessageBytes` 已删除，需要时按当时的数据结构重写 |
| PRO-14 | MCP / A2A 运行入口与插件导出 | 把 cli 入口的能力同步一份到 `McpServer` / `A2aServer`（当前只有库调用面与测试），并提供插件的注册/导出功能 |
| TRN-1 | 训练存档原子写与续训 | 训练系统完善时：`savePopulationToFile` 去掉“先删后改名”（直接 rename 覆盖）、加载时按 `.1 → .2 → .3` 回退备份、CLI 使用固定存档路径以支持续训 |

## 16. 修订记录

- 2026-10-05：建立本清单，按 §1~§15 汇总六篇比较文档的裁定结果与代码位置。- 2026-10-05：TOOL-1 / TOOL-2 / TOOL-3 / TOOL-17 标记为已实施（工具三段式执行 + 受限并行 + 命令执行环境加固）。
- 2026-10-06：按实施记录同步状态：LOOP-1/2/3/4/11、STO-4/5/9、PRM-1/2/4/5/7、SEC-2/5/9、
  TST-10、PRO-1/7/11、LLM-2/3、TOOL-1/2/3/12/17、CFG-8 与 UI-3/4 均已完成（详见
  `resource/history/compare-agent/work.md`）。
- 2026-10-06：ARC-6（启动加载快照 + `--dump-config`，含 CFG-3 / PLG-6 / PLG-10 / TOOL-12 诊断）
  与 CFG-1（结构化配置校验）标记为已实施；UI-2 与 TST-5 合并为"UI 快照夹具"并已实施；
  TST-8 一次命令检查脚本（`gate.sh` / `gate.ps1`）已实施。

- 2026-10-06：ARC-5（分阶段关闭 + `TaskScope`，不等待当前轮次）与 TOOL-16（按规范化路径排队）
  标记为已实施；新增测试模块 `task_scope` / `shutdown_stages`。
- 2026-10-06：UI-9（界面能力段补体验级别字段：表单提交方式 / 布局形态 / 终端能力）
  标记为已实施；新增测试模块 `ui_capabilities`。
- 2026-10-07：LLM-5 / TST-1（假 provider 扩展点）与 TST-3（迁移中断用例）标记为已实施；
  新增测试夹具 `agentxx-test/fixtures/fake_provider.h` 与测试模块 `fake_provider`。
- 2026-10-07：PRO-4（Wire 协议字段清单生成物 `agent/schema/wire-schema.json` +
  [wire-protocol-fields.md](wire-protocol-fields.md)，模块 `wire_schema` 做新鲜度校验）、
  PRO-5（连接阶段 `WireConnectionStage` 与 `WireReplyReason` / `WireErrorCode` 错误分类）与
  TST-2（schema 与实现一致性）标记为已实施。
- 2026-10-07：RET-1a / STO-12b（会话检索与改名的协议、端点与 TUI 入口）标记为已实施：
  `WireListSessions.keyword`、`WireRenameSession` / `WireRenameSessionResult`、
  `SessionInfo.snippet`，TUI 会话弹窗检索行 + `Ctrl+R` 改名；新增测试模块 `session_admin`。
- 2026-10-07：LLM-7（单次 provider 调用取消域 `ProviderCallScope`）与 TST-9（每模块耗时打印、
  启动清凭据环境、脱敏助手）标记为已实施。
- 2026-10-07：PLG-8 部分实施（接口表数量常量 + `boundaries` 规则 8 校验文档数字与文件存在、
  `plugins.md` §8 澄清通用表查询 IID）与 TST-7 部分实施（边界检查含接口表数量）。
- 2026-10-08：PRO-8（stdio JSONL 一次性运行）标记为已实施：传输
  `JsonlAgentIOTransport`（一行一条 Wire 消息、stdin EOF 只结束输入不关闭输出、非法行回
  `WireError(BadFrame)` 不中断会话）+ `agentxx jsonl` 运行模式（读 stdin 行、写 stdout
  协议行、日志走 stderr、EOF 后等轮次跑完自动收尾）；新增测试模块 `jsonl_mode`、`jsonl_runner`。
- 2026-10-08：LLM-8（Anthropic 缓存断点与缓存用量）标记为已实施：`ModelConfig::cacheControl`
  （yaml `cache_control`，默认关闭）+ `AnthropicProvider::applyCacheBreakpoints`（系统提示 /
  工具定义 / 最后一条非动态段消息加 `cache_control` 断点）；用量换算为
  `prompt_tokens = input_tokens + cache_read + cache_creation`，缓存写入量经
  `provider_common.h` 的补充用量经额外字段写入用量记录新列 `usage.cache_write_prompt_tokens`
  （schema v3，模块 `session_schema` 覆盖 v2→v3 迁移）。
- 2026-10-08：PRO-8 之外的批次收尾（阶段 AD~AH）：
    - LLM-13（HTTP 录制回放夹具）已实施：`test/include/agentxx-test/fixtures/http_recorder.h`
      的 `HttpRecorder`（转发上游并录制请求摘要+响应）/ `HttpPlayer`（按顺序回放、不符即 400
      并给可读原因）/ `HttpFixture`（JSON 写入磁盘，头白名单 + 凭据只记存在标记 + 正文脱敏）；
      模块 `http_recorder`（81 项）。
    - CFG-9（配置键目录）已实施：`config_keys` 模块（49 个键 × 默认/样例两次真实加载 +
      `config_loader.cpp` 源码扫描检查）+ 生成物 `agent/schema/config-keys.json` 与
      [config-keys.md](config-keys.md)（`AGENTXX_UPDATE_CONFIG_KEYS=1` 一条命令更新），
      生成器框架与 PRO-4 共用（`test/include/agentxx-test/fixtures/schema_artifact.h`）；
      期间修掉 `config_loader` 的小数截断缺陷（`extra_api_config` 的 `0.7` 被写成 `0`）。
    - OBS-5（按模块日志级别）已实施：`LogEntry::module` + `logModuleOf(__FILE__)` +
      `LogDispatcher::setModuleLevel/clearModuleLevels` + `applyLogModuleLevelSpec`
      （CLI 读 `AGENTXX_LOG_MODULES`，主程序日志记为 `plugin.<名字>`）；模块 `log_modules`。
    - ARC-8（处理方窄接口试点）结论：**不新增一层窄视图** —— 四处等价窄接口已存在
      （`nodes/session_context.h`、`service.permission.*`、`agentxx_agent_tools` 表 +
      `ToolAssemblyRecord`、`service.subagent`），且都有测试替身用例；再包一层属重复抽象。
    - PLG-8 文档拆分经核定不做（保留数量/名称校验与 §8 澄清）。
    - 全部回归（Debug + ASan/UBSan）：**36,438 项断言 0 失败**（上一轮 35,985）。
- 2026-10-18：TOOL-17 扩展为"输出编码统一 UTF-8 + `PWD`"：命令执行插件把预设项
  整理成一张表 `kEnvPresets`（boost.process 路径写子进程环境表, popen 回退路径生成
  等价赋值前缀），新增 `PYTHONIOENCODING=utf-8` / `PYTHONUTF8=1` 与追加式
  `JAVA_TOOL_OPTIONS`（`sun.stdout/stderr.encoding` + `stdout/stderr.encoding`,
  不动用户已有选项）；`PWD` 取命令实际运行目录（会话工作目录, 默认即主程序运行目录,
  与子进程 cwd 一致）；`command` 模块新增子进程 UTF-8 编码、中文往返与 `PWD` 用例。
- 2026-10-26: 按代码/文档/测试一致性精读（`resource/history/analyse-1/analyse.md`）同步: 接口表数量 20→21、Tip 前缀去 `#`、wire 消息清单改为以 `wire-protocol-fields.md` 为准并补 `host_tool_*`、插件目录与工具数量、权限声明工具清单; 新增 PRO-13 / PRO-14 / TRN-1 三条未来计划。
- 2026-11-05: JOB-1~JOB-12 中的“后台任务”部分实施（`resource/history/async-work/plan.md`）：
  `agentxx_subagent` 去掉 `async`/`event_name` 参数，改由 `async_work.enable` 控制；新增
  `agentxx::agent::AsyncWorkManager`（每队列 FIFO + 额度，不设全局/深度上限）、
  单一结果事件 `agentxx.protect.event.async.done` + `EventWaitSpec::match` 定向等待、
  事件工具新增 `works` 与 `id`；测试模块 `async_work`。剩下的作业表/进度/
  配额车道等仍按原计划单独立项（见 [events.md](events.md) 第 13 节“未做的事项”）。
- 2026-11-06: 后台任务补齐 `kind=tool`（异步工具）: 模型侧新增 `agentxx_tool_async`
  （权限在提交时按目标工具问一次, 只跑工具注册表里的工具）、`AsyncWorkManager` 新增
  `runToolWork`（参数补 `sessionId`/`tool_call_id`, 50 ms 轮询取消）、插件
  `AgentxxPluginAsyncWorkSpec` 尾部追加 `tool_name`/`tool_args_json`（基线停在
  `offsetof`, 旧插件按 `ERROR_ARG` 降级）。
- 2026-11-06 (工具族合并): 模型侧后台任务合并成 `agentxx_async_start` / `_query` / `_await` /
  `_cancel`，事件工具只留 `emit`/`end`（`watch` 与定时器参数删除）；
  `agentxx_async_start` 的 `notify` 默认 `true`（结果经 `next-step` 主动插回会话）；
  `agentxx_subagent` 回到同步语义，后台跑走 `async_start {tool:"agentxx_subagent"}`；
  事件中心常驻（删 `event.enable`）。详见 `resource/history/async-tool-family/`。
- 2026-11-06 (事件发布工具与权限): 事件工具更名为 `agentxx_async_emit`（参数：`event`、`value`、
  `end`、`public_publish`、`label`）；事件名不再由工具做白名单，
  能不能发由事件**创建时**声明的 `PublishMask` 决定（模型建事件用 `public_publish` 公开，
  插件面用 `publish_mask`），隐式创建仍限自建段；插件面 `AgentxxPluginEventSpec`
  尾部加 `publish_mask` + `ERR_DENIED`；工具结果改为“投递给谁/累计多少/还剩几个等待”的短句。
  详见 `resource/history/async-emit-tool/`。
- 2026-11-09 (延时排队与任意工具): `agentxx_async_run` 新增 `delayMs` 起跑延时（延时期间仍是
  `queued`、不占名额也不挡后面的任务，靠一条共享 `steady_timer` 到点重推）；
  `agentxx_async_await` 新增 `start_now`；异步启动**只拦它自己**，其余工具（含内置与
  其他后台任务工具）都能放后台，内置工具经 `AgentContext::builtinToolIndex` 在创建者身上查。
  详见 `resource/history/async-delay-and-any-tool/`。
- 2026-11-10 (改名 / 管理入口 / 三个时限 / 通知式等待): `agentxx_async_start` →
  **`agentxx_async_run`**，`agentxx_async_cancel` → **`agentxx_async_manager`**
  （`opt` = `cancel` / `delay`, `id` 支持数组, 删掉 `group`）；`await` 参数改 `timeoutMs`；
  新增 `queueTimeoutMs`（延时结束→起跑）与 `runTimeoutMs`（起跑→结束，两种任务都算数：
  agent 任务由引擎在检查点停下，tool 任务只结束等待），`AsyncWorkSpec::timeLimit` 改名
  `runTimeout` 并真正生效；查询列表用 `*` 标记延时中的排队项；`kind=tool` 执行方的
  50 ms 定时器轮询换成 `AsyncWake`（通知式，零延迟、无空转）；排队中被取消/超时也走
  统一收尾（发终态事件、释放会话存储占用、队列补位）。
  详见 `resource/history/async-run-manager-and-timeouts/`。
- 2026-11-10 (后台任务收尾): `agentxx_async_manager` 的 `id` 只声明为数组（模型给单个 id 由
  执行层按 schema 转数组，代码不再单独处理字符串）；`agentxx_async_await` 删掉 `start_now`
  （要提前起跑用 `agentxx_async_manager {opt:"delay", delayMs:0}`）；插件面
  `AgentxxPluginAsyncWorkSpec` 尾部追加 `delay_ms` / `queue_timeout_ms`（SDK
  `AsyncWorkOptions::delayMs` / `queueTimeoutMs`，旧插件填短结构体时读不到 = 不限）；
  主程序与插件源码里的原始字符串统一写成 `R"_(...)_"`（避免正文出现 `)"` 时提前结束）。
- 2026-12-19 (协议 v6 / 主程序级连接): 端点拆成 `HostEndpoint`（一条连接，按
  `(agentId, sessionId)` 寻址）+ `AgentEndpoint` + `SessionRuntime`；所有请求应答统一为
  `WireReply{requestId,ok,reason,error,data}`，删掉 `WireInputAck`/`WireAck`/`WireSessionList`/
  `WireSwitchSession` 等逐请求应答类型；会话关注改用 `session_focus`（带 `historyTail` /
  `afterViewSeq`）/ `session_unfocus`，模型列表按根走 `model_list`、模型信息按会话走
  `model_info`；连接阶段去掉 `unbound`；原服务端会话端点拆为 `HostEndpoint` /
  `AgentEndpoint` / `SessionRuntime`；控制面挂到 `AgentHost`；FFI API 7（33 个导出符号）。
  详见 `resource/history/agent-level-connection/`。
