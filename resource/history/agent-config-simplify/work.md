# 实施记录

## 进度
- [x] 1. 删除 `agentxx mcp` 形态
- [x] 2. websearch 配置迁到插件 args
- [x] 3. 去掉 `enableToolFiltering`, 由 `toolWhitelist` 控制
- [x] 4. 局域网发现提速
- [x] 5. `toolParallelMaxConcurrency` 放宽到 [1, 128]
- [x] 6. `toolExecutionDisabled` 提示不可调用工具
- [x] 7. 去掉 `eventValueMaxBytes`
- [x] 8. 去掉 `eventMaxWaitsSession`
- [x] 9. `event.allow_headless_turn` 覆盖断线与无客户端
- [x] 10. `asyncWorkSessionStore` 默认 true, 删保留天数
- [x] 11. 会话列表磁盘占用 (wire + FFI)
- [x] 12. 删 `isSystemWSL`
- [x] 13. 构建 + 测试 + 文档

## 改动
### 1. 删除 `agentxx mcp` 形态
- 删 `agent/client/include/agentxx-client/control/mcp_stdio.h` 与
  `agent/client/src/control/mcp_stdio.cpp`。
- `agent/client/main.cpp`: 去掉 include、`mcpArgIndex`、`"mcp"` 分支与帮助行。
- `docs/zh-cn/design/control-plane.md`: 删 §6.2 与形态表里的 `mcp`, 后续小节编号顺延。
- 控制面的 `POST /mcp` (`McpBridge`) 保留 —— 它是命令表的出口, 不是运行形态。

### 2. websearch 配置迁到插件 args
- `AgentConfig`: 删 `websearchModel` / `websearchApiUrl` / `websearchConvertHtml2markdown`。
- `agent/client/config_loader.{h,cpp}`: 删 `useModelWebSearch`、`model.use.web_search`
  解析与 `applyWebSearchModelToConfig`; `main.cpp` 删 4 处调用。
- `agent/lib/src/ffi/ffi_runtime.cpp`: 配置 JSON 不再接受 `websearchApiUrl`。
- `plugin_manager_domain_services.cpp::getModelConfigJson`: 只给
  baseUrl / apiKey / modelName / ragDocsPaths。
- `plugin_manager_runtime_config.cpp`: 不再把 base 的 websearch 字段拷给插件根。
- `config_validation.cpp` / `assembly_snapshot.cpp`: 删 websearch 校验与快照段。
- 插件 `agentxx_websearch`: 改为经 `get_plugin_args` 读
  `api_url` / `convert_html2markdown` / `model.{base_url,api_key,model_name,read_chunk_timeout}`。

### 3. 工具白名单
- 删 `AgentConfig::enableToolFiltering`; `base_agent.cpp` 改为 `!whitelist.empty()` 即过滤
  (过滤原因 `not in toolWhitelist`), `toolRegistry->setNameFilter` 同规则。
- `agent_host.cpp`: 子代理 `tools: []` 改为"空工具定义 (`requestToolsOverride`) +
  `toolExecutionDisabled`"; 继承父工具的分支只清白名单。
- 同步删除 `config_validation.cpp` 的白名单为空警告、`assembly_snapshot.cpp` 的
  `features.tool_filtering`、插件根配置对 `enableToolFiltering` 的识别, 以及
  `agentxx_chatbot` / `example_runtime` 示例里写这个键的地方。

### 4. 局域网发现
- `control/discovery.cpp`: 查询报文带单播应答位; 新增 `startupBurst()`
  (0/200/800/3000 ms 连发, 800 ms 那次顺带广播); `probeDevices()` 每设备一条协程
  (一轮最多 16 台, 跳过刚见过的设备); `handleDatagram` 抽出 `applyTxt` 并新增
  `applyLateRecord`, 只有 SRV/TXT/A 的报文也能补记录。
- `control/commands_app.cpp`: `devices --refresh` 改为自适应等待 (每 50 ms 轮询,
  设备数静默 150 ms 即返回, 最多 1200 ms)。

### 5. 并行上限
- `toolcall.cpp::toolParallelLimit()` 夹到 128; `toolcall.h`、`config.h` 注释与
  `config_validation.cpp` 的区间文案同步。

### 6. `toolExecutionDisabled`
- `modelcall.cpp`: 有 tool_calls 时写回 assistant(tool_calls) 与每调用一条
  "不可调用"的工具结果 (`kToolDisabledNoticePrefix`), 然后回 `llm` 再要一次;
  不设次数上限, 每次都如实回, 由模型自己停止调用。
- `prompt.cpp`: 默认 `summarizePrompt` 增加"本次不能调用任何工具"两行。
- `events.h` / `config.h` 字段注释同步。

### 7-8. 事件阈值与等待上限
- 删 `eventValueMaxBytes` / `eventContentLimitLength()` / `EventHub::Config::contentLimitLength`:
  事件值不再在事件层裁剪, 投递后由用户输入队列按 `userInputSummaryLimitLength` 转存。
- 删 `eventMaxWaitsSession` / `Config::maxWaitsPerSession`: 等待数只受全局 `maxWaits` 约束。
- `contentText(eventName, values)` 不再需要会话参数, `async_work.cpp` 调用点同步。

### 9. headless
- `SessionServerAgentIO::agentConfigAllowsHeadlessTurn()`: `allow_headless_turn` 打开时
  `startGraceTimer()` 直接返回 —— 不起宽限定时器、不取消正在跑的轮次, 输入来源不限。

### 10. 后台任务
- `asyncWorkSessionStore` 默认 true; 删 `asyncWorkSessionStoreKeepDays` 与
  `purgeExpiredSessionDirs()`; 插件根配置不再识别 `sessionStoreKeepDays`。
- 默认值开启后新增回退: 沿用默认值但没有可写目录时退回"不写盘"并记警告
  (显式要求写盘仍然拒绝提交), 否则没配 `data_dir` 的嵌入方每个任务都会失败。

### 11. 会话列表占用
- `SessionInfo::storeBytes` (`session_store.cpp::sessionDirBytes` 统计会话目录文件总和)。
- `WireSessionList::totalBytes`; `wire_protocol.h` 的序列化/反序列化同步。
- TUI `overlays.cpp`: 会话弹窗副标题改为"最近活动时间 + 占用大小"。
- FFI `session.list` 直接复用同一条 wire 消息, 文档补字段说明。

### 12. `isSystemWSL`
- 删字段与 `buildDefaultConfig` 里的赋值 (`utilxx_base::isRunningInWSL()` 不再调用)。

## 验证
- 构建: `agent/script/windows_debug_build.bat` 通过 (Windows debug, MSVC 18); 末尾
  `copy exec` 因 Agentxx 自身占用失败, 不影响 `exec` 内程序与测试。
- 插件: `agentxx_websearch` 源码随顶层构建编出 (`libagentxx_websearch.dll`)。
- 测试: `agent/build/windows-debug/exec/agentxx_test.exe --log-level warn` 全量跑通;
  期间修掉两处: `event_subagent` / `async_work` 因默认写盘 + 无 dataDir 而全部失败
  (见 §10 的回退), `test_event_hub` 的旧阈值断言改为"原样投递"。
- 收尾复核 (只跑受影响模块): `boundaries` / `event_hub` / `event_subagent` /
  `async_work` / `agent_host` / `plugin_agent_runtime` / `prompt_cache_prefix` /
  `summarization` 全部通过 (908 + 519 条断言)。
- 生成物: `AGENTXX_UPDATE_CONFIG_KEYS=1` 与 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 重新生成
  (`config-keys.md` / `config-keys.json` / `wire-protocol-fields.md` / `wire-schema.json`)。
- 与本次无关的既有失败: `ui_snapshot` 的 `form_controls` 两份基线差异 (提交/取消按钮
  的布局), 本次未改界面布局, 未处理。

## 遗留事项
- 会话删除动作本身未实现: 本次只让 agent-io / FFI / TUI 拿到占用数据
  (`storeBytes` / `totalBytes`), 删除入口需要单独设计 (删除中的会话、正在跑的轮次)。
- 事件值按用户输入阈值 (默认 8 K 字符) 转存, 若该阈值被配成 0, 超长事件值会整段进上下文。
- `toolExecutionDisabled` 不设提示次数上限: 模型反复要工具时每次都回"不可调用",
  由模型自己停止调用 (若某个模型始终不停, 只能靠取消轮次结束)。
