# 计划：配置与运行形态整理

## 1. 背景
- `agentxx mcp` 是"把控制命令当 MCP 工具给 stdio 客户端"的协议转换层, 已有 HTTP `/mcp`
  覆盖相同用途, 多一份实现要跟着命令表改动。
- websearch 的三个配置键 (`websearchApiUrl` / `websearchConvertHtml2markdown` /
  `websearchModel`) 挂在 `AgentConfig` 上, 但只有 `agentxx_websearch` 插件用它们, 属于
  "主程序替插件存配置"。插件已有 `args` 通道, 应当自管。
- `enableToolFiltering` + `toolWhitelist` 两个字段表达一件事 (白名单是否生效), 容易配错;
  事件中心的两项阈值/上限与用户输入队列的压缩职责重叠; `asyncWorkSessionStoreKeepDays`
  是"按天清理"的早期做法, 与"删除由调用方决定"的方向冲突。
- `isSystemWSL` 只写不读。

## 2. 现状调查
### 2.1 `agentxx mcp`
- 入口: `agent/client/main.cpp` 的 `mcpArgIndex` 分支 → `runControlMcpStdio`
  (`agent/client/src/control/mcp_stdio.cpp`), 每条 `tools/call` 变成 `POST /cli`。
- HTTP 侧 `POST /mcp` 由 `agentxx::control::McpBridge` (`lib/src/control/mcp_bridge.cpp`)
  提供, 与命令表 (`CommandSpec::faces` 带 `mcp`) 共用一份实现。
- 文档: `docs/zh-cn/design/control-plane.md` §1 / §6.2 / §8, `docs/en` 对应章节。

### 2.2 websearch 配置
- 写入方: `client/src/config_loader.cpp` (`model.use.web_search` →
  `YamlAppConfig::useModelWebSearch`), `main.cpp` 的 `applyWebSearchModelToConfig`
  (4 处调用), `ffi_runtime.cpp` (`websearchApiUrl`)。
- 读取方: `agentxx_websearch` 插件经 `agentxx.agent.model` 的 `get_config`
  (`plugin_manager_domain_services.cpp::getModelConfigJson`) 读三个键;
  `plugin_manager_runtime_config.cpp` 把 base 的值拷给插件派生根。
- 校验/快照: `config_validation.cpp` (websearch model 合法性)、
  `assembly_snapshot.cpp` (model 段 `websearch`)。
- 键目录: `docs/zh-cn/design/config-keys.md` 的 `model.use.web_search` 由
  `agent/test/core/test_config_keys.cpp` 生成。

### 2.3 工具白名单
- `AgentConfig::enableToolFiltering` + `toolWhitelist`。
- 使用点: `base_agent.cpp` (静态工具过滤 + `toolRegistry->setNameFilter`)、
  `agent_host.cpp` (子代理 `tools` 策略 / 继承父工具时关闭过滤)、
  `config_validation.cpp` (白名单为空的警告)、`assembly_snapshot.cpp` (features)、
  `plugin_manager_runtime_config.cpp` (插件根不继承白名单), 以及 5 处测试。

### 2.4 局域网发现
- `control/discovery.cpp`: mDNS 浏览 (查询 0/1/3 秒后每 30 秒)、`probeDevices()` 每 30 秒
  逐个 `GET /active` (超时 3 秒, 串行)、`cleanupDevices()` 每 60 秒。
- `control_plane.cpp::cmdLanDevices` 的 `refresh=true` 固定等 1200 ms 再读表。
- `handleDatagram` 只按 PTR 记录建设备, 单独到达的 SRV/TXT/A 报文被丢弃, 设备要靠后续
  带 PTR 的报文补齐名字与端口。

### 2.5 `toolExecutionDisabled`
- 写入方: `summarization.cpp` (压缩子代理: `tools=[]` + 继承请求工具 + 禁用执行)。
- 读取方: `modelcall.cpp` (`callLLM` 里直接把 tool_calls 清空并走 `agent_end`);
  `agent_host.cpp` / `async_work.cpp` / `events.h` 只做传递。
- 压缩指令模板: `AgentPrompt::summarizePrompt` (`prompt.cpp` 默认值, 可被 yaml 覆盖)。

### 2.6 事件中心与用户输入压缩
- `EventHub::contentText()` 按 `Config::contentLimitLength` 把超长值写进会话 store;
  阈值 = `min(eventValueMaxBytes, toolcallSummaryLimitOutputLength)`。
- 投递路径最后都走 `SessionServerAgentIO::submitTurnInput` → `BaseAgent::runTurnAsync`,
  后者已按 `userInputSummaryLimitLength` 把超长输入转存 `StoreNamespace::Input`。
- `Config::maxWaitsPerSession` (由 `eventMaxWaitsSession` 覆盖) 在 `registerWait` 里限制
  单会话等待数。

### 2.7 headless 轮次
- `EventHub` 只在 "没有驱动端点 (`Session::inputSink`)" 且 `allowHeadlessTurn` 时自己开一轮。
- 有驱动端点但客户端全断开时, `SessionServerAgentIO::onDisconnect` 起 `gracePeriod`
  定时器, 到期 `onCancel("grace_period_expired")` 取消轮次。

### 2.8 后台任务会话落地与清理
- `AsyncWorkManager::submit` 按 `asyncWorkSessionStore` 决定是否算存储根,
  并按 `asyncWorkSessionStoreKeepDays` 调 `purgeExpiredSessionDirs`。

### 2.9 会话列表
- `SessionInfo` (`conversation_types.h`) 只有 sessionId/title/lastActiveMs/snippet;
  `SessionStore::listSessions*` 扫目录读 meta, 不带占用; wire `makeSessionList` 直接
  序列化 `SessionInfo`; FFI `session.list` op 复用同一条 wire 消息。

## 3. 方案
1. 删除 `agentxx mcp`: 删 `mcp_stdio.{h,cpp}`、`main.cpp` 的 include/参数/分支/帮助行、
   文档 §6.2 与形态表。
2. websearch 迁移: 删三处字段与四类读写点; 插件改为读 `args`
   (`api_url` / `convert_html2markdown` / `model.{base_url,api_key,model_name,read_chunk_timeout}`)。
3. 白名单: 去掉开关, `toolWhitelist` 非空即过滤; 子代理 `tools: []` 改成
   "空请求工具定义 + `toolExecutionDisabled`"; 清掉校验/快照/插件根的相关分支与测试。
4. 局域网: 查询置单播应答位; 启动 0/250/1000/3000 ms 连发; `cmdLanDevices` 自适应等待
   (变化后 150 ms 静默或 1200 ms 封顶); 探测改并发 (上限 4) 并跳过刚见过的设备;
   处理只有 SRV/TXT/A 的报文。验证: 手工跑 `agentxx cli devices --refresh` 看耗时。
5. `toolParallelMaxConcurrency`: `toolParallelLimit()` 夹到 [1, 128], 同步改注释、校验文案、
   测试取值。
6. `toolExecutionDisabled`: `callLLM` 遇到 tool_calls 时写入提示性工具结果并回到 `llm`,
   连续两轮仍只要工具才清空收尾; 压缩提示词补一行"本次不可调用工具"。
7. 事件阈值: 删 `eventValueMaxBytes` / `eventContentLimitLength()` / hub
   `contentLimitLength`; `contentText` 只做渲染 (超长由输入队列压缩)。
8. 等待上限: 删 `eventMaxWaitsSession` / hub `maxWaitsPerSession` 及检查。
9. headless: `SessionServerAgentIO` 在 `allowHeadlessTurn` 时不起宽限定时器、不取消轮次,
   并更新配置注释 (任意输入、客户端断开也继续)。
10. 后台任务: `asyncWorkSessionStore` 默认 true; 删保留天数与 `purgeExpiredSessionDirs`。
11. 会话占用: `SessionInfo::storeBytes` + `WireSessionList::totalBytes`; store 列举时统计目录
    大小; TUI 会话列表显示大小; FFI 经 `session.list` 自动可见; 重新生成 wire 字段文档。
12. 删 `AgentConfig::isSystemWSL` 与 `buildDefaultConfig` 的赋值。

## 4. 边界与兼容
- `agentxx mcp` 形态消失: 在 `--help` 与文档里如实说明; 用它的脚本改为 `agentxx cli`。
- websearch 三个配置键不再生效: 需要用户把值搬到 `plugin.list[].args`;
  加载器不再解析 `model.use.web_search` (整段忽略, 不报错)。
- `event.value_max_bytes` / `event.max_waits_session` / `async_work.session_store_keep_days`
  删除: 旧 yaml 里出现时按"不认识的键"处理 (加载器只读已知键), 不报错。
- `event.allow_headless_turn` 语义扩大: 旧配置打开的用户会看到"客户端断开也继续跑",
  默认值不变 (false)。
- wire 增字段 (向后兼容): `session_list.totalBytes` / 条目 `storeBytes`, 旧客户端忽略。
- `toolWhitelist` 空串 = 不过滤: 旧配置若靠 `enableToolFiltering=true` + 空白名单表达
  "无工具", 迁移为子代理 `tools: []` (主程序内部路径已改)。

## 5. 验证
- 构建: `agent/script/windows_debug_build.bat`; 插件: `agent/script/build_plugins.ps1 agentxx_websearch`。
- 测试: `agentxx_test --log-level warn config_keys config_validation assembly_snapshot
  agent_host plugin_agent_runtime plugin_example_runtime async_work events event_stream
  session_persistence wire_protocol discovery lan`。
- 重新生成 `config-keys.md` / `config-keys.json` (`AGENTXX_UPDATE_CONFIG_KEYS=1`) 与
  `wire-protocol-fields.md` (`AGENTXX_UPDATE_WIRE_SCHEMA=1`)。
- 手工: `agentxx --help` 无 mcp; `agentxx --dump-config` 无 websearch 段;
  `agentxx cli devices --refresh` 耗时可接受。

## 6. 风险
- 事件层不再卸载超长值, 若用户输入队列的阈值被配成 0, 超长事件值会整段进上下文
  (降级为"按配置不压缩"的原语义, 文档写明)。
- `toolExecutionDisabled` 新增一轮 ReAct, 压缩请求可能多一次 LLM 调用 (上限两轮)。
- 局域网发现并发探测会同时建立多个连接 (上限 4), 对端 HTTP 服务压力可比之前略高。
- 宽限期跳过会改变 "客户端断开 30 秒后取消" 的旧行为, 只对显式打开该开关的配置生效。
