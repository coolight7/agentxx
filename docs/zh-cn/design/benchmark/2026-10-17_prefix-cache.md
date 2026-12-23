# 2026-10-17 实测: 压缩请求的前缀复用 (Windows Debug + ASan)

> 原 [benchmark.md](../benchmark.md) 第 18 节; 节号沿用原文档编号, 场景、采集指标与数据标注规范见主文档。

## 18. 压缩请求的前缀复用: 模拟前缀缓存实测 (Windows Debug + ASan, 2026-10-17)

系统提示词改为"来源注册 + 按需刷新"后, 上下文压缩不再另起一段请求前缀, 而是复用父会话
已缓存的前缀 (设计见 [index.md](../index.md) 架构设计第 6 小节)。本节记录命中量的度量方式与
本轮实测。

### 18.1 度量方式

- 测试内的模拟服务 (`agent/test/fixtures/llm_simulator.cpp` 的 `startDaSimServer`) 保存上一个
  请求; 新请求到达时按"工具定义 JSON → system 文本 → messages 逐条公共前缀"顺序比较,
  按 4 字节 ≈ 1 token 折算, 把命中的量写进 `usage.prompt_tokens_details.cached_tokens`。
- 主程序侧沿用已有的缓存用量解析 (`openai_provider.cpp` 的 `parseCachedUsage`), 命中量
  进入用量记录与 `KeyMetrics`, 测试直接断言, 不额外插桩。
- 模块: `agentxx_test.exe prompt_cache_prefix` (25 断言, 约 8s)。

### 18.2 结果 (长历史会话: 两轮普通对话后手动压缩)

| 请求 | cached / prompt (token) | 命中率 | 说明 |
|---|---|---|---|
| 第 2 轮普通请求 | 2060 / 14379 | 0.143 | 只与上一轮请求的公共部分重合 (上一轮请求短, 新增消息占大头) |
| 压缩请求 (子代理) | 14386 / 14842 | 0.969 | system + 工具定义 + 父会话全部消息逐字节相同, 只有末尾压缩指令是新增 |
| 压缩后父会话下一请求 | — | — | 断言 system 前缀与压缩请求逐字节相同 (上下文已换成 system / 压缩指令 / 摘要 三条) |

改动前的对照: 压缩子代理清空了技能与记忆目录、且 `tools=[]`, system 与工具定义都与父请求
不同 → 公共前缀为 0, 整段 (本例 14842 token) 全部按新 prompt 重新计算。

### 18.3 复现

```bash
agentxx_test.exe prompt_cache_prefix
# [INFO] 2nd turn request: cached/prompt = 2060/14379 (ratio 0.143264)
# [INFO] compact request: cached/prompt = 14386/14842 (ratio 0.969276)
```

### 18.4 真实 provider 实测 (2026-10-17/18, 三轮: 修复前 / 补子代理记账 / 对齐压缩请求前缀)

环境: `deepseek/deepseek-v4.1-flash` (OpenAI 兼容网关 `api.commandcode.ai`, 上游会回报
`prompt_cache_hit_tokens`, 主程序按 `usage` 解析后写入用量记录 `usage.cached_prompt_tokens`),
Windows Debug + ASan, 临时 `data_dir` (会话库 `{data}/sqlite/sessions/<sessionId>/session.db`),
工具集 = `agentxx_filesystem` 6 个 + `agentxx_execute_command` 1 个 (工具定义约 5.2K token)。

负载: 每轮一条长输入 (含 40K~60K 字符填充文本), 模型只回 `ok`。输入超过
`userInputSummaryLimitLength` (默认 8K utf8 字符) 时按规则分页 (头部片段 + share store 提示),
因此**每轮上下文增长约 8K 字符**, 请求 token 每轮涨约 3.4K。

#### 普通轮次 (前缀缓存随历史增长)

| 轮次 | prompt | cached | cached/prompt |
|---|---|---|---|
| 2 | 12100 | 8576 | 0.709 |
| 5 | 22226 | 18816 | 0.847 |
| 8 | 32353 | 28928 | 0.894 |
| 11 | 42479 | 39040 | 0.919 |
| 12 | 45855 | 42368 | **0.924** |

同样前缀的重复请求 (上一轮中断后重发, 前缀与 system/工具完全一致):
`25472 / 25619 = 0.994`。

结论: system + 工具定义 + 历史消息前缀在真实 provider 上确实命中; 历史越长, 命中占比越高
(固定前缀约 5.2K token, 之后每轮新增的全是新内容)。

#### 压缩 (补齐子代理用量记账后重测)

| 请求 | prompt | cached | cached/prompt |
|---|---|---|---|
| 前一条普通请求 (第 10 轮) | 39090 | 35712 | 0.914 |
| **压缩请求 (子代理)** | 39300 | **0** | **0.000** |
| 压缩后父会话第一条 | 5720 | 5248 | 0.917 |

- 压缩请求现在能读到了: `AgentHost::spawnOneTask` 把父会话的记账目标写进子代理上下文
  (`AgentContext::usageAccountSessions`), 自动压缩经总线到达 (`spawnBatch(req)` 不带父上下文)
  时回退到根会话; 用量记录 `usage` 表与会话累计用量都落在父会话 (prompt 39300 = 前一条 39090 +
  压缩指令, 摘要 completion 416)。
- **该轮压缩请求的缓存命中是 0** (父请求 0.914), 与测试内模拟器 (0.969) 不一致;
  当时的最可疑项是压缩请求多出的 `tool_choice: "none"`. 该猜测在第三轮被证伪, 见下节。
- 压缩后父会话第一条: `5248 / 5720 = 0.917` —— 上下文已换成
  `system | [Please describe previous conversation] | 摘要 | [Please continue]`,
  命中的 5248 token 就是 system + 工具定义, 说明压缩没有破坏后续请求的前缀对齐 (A5/A7)。

#### 压缩请求缓存不命中: 定位与修复 (第三轮)

先证伪 `tool_choice` 猜测: 去掉压缩请求注入的 `tool_choice: "none"`
(`AgentConfig::toolChoiceNoneSupported` 字段一并删除, 不执行工具靠 `callLLM` 忽略
`tool_calls` 已足够), 重测仍为 `cached = 0` —— 差异不在该字段。

为定位真实差异, 在 `modelcall` 的请求加载末尾加了一条 debug 日志 (不含正文, 只有指纹),
`AGENTXX_LOG_MODULES='modelcall=debug'` 打开:

```
[modelcall] request prefix (session=...): msgs= chars= system=<hash> tools=<hash>(<n>)
  head=<hash> toolOverride=<yes|no> toolsDisabled=<yes|no>
  first=[ i:role:chars+thinking/chars hash ... ]
```

逐条消息的哈希覆盖"正文 + thinking + 工具调用"(三者都会进请求体), 否则 thinking 的差异
会看不见。对真实会话逐请求比对后, 找到三个真实原因:

1. **自动压缩路径把三个前缀对齐开关丢了** (根因)。自动压缩经
   `topic service.subagent.execute` → `SubAgentManagerTool::execute_async` → 中断参数 →
   `AgentRunner` → `parseSubagentBatchFromInterrupt` → `AgentHost::spawnOneTask`。
   工具侧自己的 `TaskArg` 只解析了 `subagent/system_prompt/message/messages/sessionId/
   tools/enable_summarization/result_id`, **没有** `keep_provided_system` /
   `inherit_request_tools` / `disable_tool_execution` —— 三个开关在中断参数里就被丢掉了,
   到 `AgentHost` 时一律按 false 处理: 子代理没保留调用方的 system 消息、也没继承父请求的
   工具定义, 退回自己的工具集 (`agentxx_fileshare` 过滤后 middleware 追加的
   `agentxx_share_store`, 共 1 个)。工具段因此从请求开头就与父请求不一致, 整段前缀命中不了。
   实测指纹: 父请求 `tools=a84e86f99e5bc928(8)`, 压缩请求 `tools=e3cbf1e7b0d61e04(1)`。
   修复: 工具侧解析并原样写回中断参数 (缺省不写 = false, 保持旧行为), 回归用例见
   `subagent_tool` 的 S3.C。
2. **压缩载荷裁剪阈值过紧** (第二个原因)。压缩请求载荷 = 父会话刚发成功的同一批消息 +
   末尾一条指令, 但裁剪判断用 `countTokens(...) > modelMaxToken * 0.95`, 而本项目的 token
   估算在这类中英混排负载上比上游实际计费**高约 25%**: 自动压缩在 75% 上限处触发时,
   估算值已越过 0.95 线, 于是每次都"先丢掉最旧一条消息"。丢最旧消息会让前缀从第一条起
   不一致 (实测压缩请求的消息列表少了第 1 条 user 消息), 命中率只剩 system + 工具段。
   修复: 裁剪上限用模型上下文上限本身 (不再乘 0.95), 真超限由上游报错后按失败计数走
   硬截断回退 (见 `summarization.cpp` 的注释)。
3. **压缩前清理 thinking** (第三个原因, 也是最后一块)。模型配置 `send_thinking: true` 时,
   请求体里**每条** assistant 消息都带 `reasoning_content`
   (`chatMessagesToOpenAIJson` 逐条写入)。而压缩前会调
   `cleanThinkingMessages(toSummarize)` 只留最新一条 thinking, 于是压缩请求与父会话上一次
   请求从**第一条 assistant 消息**起就不一样了 —— 这正是"工具段已保持一致、前几条 user 消息
   也一致, 命中却仍只有 system + 工具段"的原因。
   修复: 删掉这个清理 (`cleanThinkingMessages` 一并删除)。压缩请求就是要"原样重发父会话
   刚发的那批消息", 任何附带清理都会让前缀失效；thinking 本来就被父请求发过, 不会多出成本。
   用逐条消息指纹可以看到修复前后同一条消息的差异:
   修复前 `2:assistant:0/84222325`(只哈希正文) 掩盖了 `+897` 字节的 thinking;
   修复后指纹按"正文 + thinking + 工具调用"计算, 压缩请求与父请求逐条相同。

修复后同配置重测 (第 6 次请求触发自动压缩, 12 条消息进压缩请求):

| 请求 | prompt | cached | cached/prompt | 请求指纹 |
|---|---|---|---|---|
| 压缩前普通请求 (第 5 轮) | 19071 | 17536 | 0.920 | tools `…(8)` |
| **压缩请求 (子代理)** | 20943 | **18944** | **0.905** | tools `…(8)` `toolOverride=yes toolsDisabled=yes`, 前 6 条消息指纹与上行逐条相同 |
| 压缩后父会话第一条 | 6130 | 5248 | 0.856 | — |

- 压缩请求命中 = 父请求的 token 数 (19071 → 18944, 差值是上游缓存块对齐), 也就是整段前缀
  都被复用; 修复前同一位置是 `6784/24915 = 0.272` (只剩 system + 工具段)。
- 压缩后父会话第一条 `5248/6130 = 0.856`: 上下文已换成
  `system | [Please describe previous conversation] | 摘要`, 命中的正是 system + 工具段。
- 剩余没命中的部分都是"本次请求新增的内容"(末尾指令 / 新增消息), 属于必然。
- 该结论与测试内模拟器一致 (0.969 vs 实测 0.905), 差距来自上游缓存块对齐与网关分流。

#### 实测中修掉的两个问题 (第一/二轮已实施)

1. **子代理用量没进用量记录**: 子代理的 `AgentContext` 没有 `sessionStore`, `recordUsage` 直接
   返回。已修: 派生时写入父会话记账目标 (见上), 嵌套委派沿用最外层目标不重复计数。
2. **`jsonl` / `server` 模式缺 `AgentHost`**: 只有进程内 `tui`/`cli` 与 FFI 加载过主程序,
   `jsonl` 里的加载还被 `enableSubagent` 门控。已修: 新增
   `AgentHost::attachRootAgentHost()` 公共入口, 四种运行形态统一在 `agent::init()` 之后调用,
   且与 `enableSubagent` 无关 (该开关只控制是否把 subagent 工具注入给模型)。
   修完后 `jsonl` 里自动压缩不再报 `service.subagent ... no server registered`。
   (该入口后来随着插件管理器上提拆分成了 `AgentHost::create` → `loadPluginsAsync` →
   `attachRoot`, 见 index.md 架构设计第 7 小节; 这里的记录保留当时的形态。)

复现方法 (对应上面表格):

```bat
@echo off
cd /d "{exec}"   :: 依赖同目录的 DLL
set AGENTXX_LOG_MODULES=modelcall=debug   :: 打印请求前缀指纹
set BASE={临时目录}
:: 先等 init 与插件加载完成再灌入输入 (太早会被 "stop accepting new input" 丢掉),
:: 输入结束后继续占住 stdin, 让轮次跑完
( ping -n 26 127.0.0.1 >nul & type "%BASE%\input.txt" & ping -n 300 127.0.0.1 >nul ) ^
    | agentxx.exe cli --config "%BASE%\measure.yaml" --env "%APPDATA%\agentxx\.env" > "%BASE%\out.log" 2>&1
```

- `measure.yaml` 关键项: `model_context_max_token: 30000` (让自动压缩在前几轮就触发)、
  `permission.mode: pass`、插件只留 `agentxx_filesystem` + `agentxx_execute_command`、
  `skill.list`/`memory.list` 置空 (去掉与工具无关的前缀差异)
- `input.txt`: 每行一条长输入 (40K 字符填充), 5 行足以触发一次自动压缩
- 读用量记录 (逐请求的 prompt / cached): `python read_usage.py {data}/sqlite/sessions/<sessionId>/session.db`
