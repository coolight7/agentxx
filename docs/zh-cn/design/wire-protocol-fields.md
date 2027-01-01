# Wire 协议字段清单

> 本文是**生成物**, 请勿手工编辑。字段与示例值的完整形态见
> `agent/schema/wire-schema.json`。
>
> 重新生成: 设 `AGENTXX_UPDATE_WIRE_SCHEMA=1` 运行测试模块 `wire_schema`
> (生成后请人工 review diff 再提交)。
>
> 相关文档: [index.md](index.md) · [配置与设置边界](configuration.md)

协议版本: `7` · 消息类型数: 43

字段类型按序列化后的 JSON 取值推导 (`array<T>` 表示数组, `object{...}` 展开一层
字段); 省略的字段表示该字段可缺省 (取零值/默认值), 老对端不认识的新字段会被忽略。

| # | 消息 | `type` | 字段 (JSON 类型) |
|---:|---|---|---|
| 0 | hello | `hello` | `type` string, `protocolVersion` integer, `token` string, `capabilities` array<string> |
| 1 | hello_ack | `hello_ack` | `type` string, `ok` boolean, `protocolVersion` integer, `capabilities` array<string>, `deviceId` string, `plugins` array<object{name:string, version:string, interfaces:array<string>}>, `agents` array<object{agentId:string, name:string, primary:boolean}> |
| 2 | reply | `reply` | `type` string, `requestId` integer, `ok` boolean, `reason` string, `error` string |
| 3 | error | `error` | `type` string, `code` string, `message` string |
| 4 | log | `log` | `type` string, `level` integer, `message` string |
| 5 | broadcast_watch | `broadcast_watch` | `type` string, `watch` array<string>, `unwatch` array<string>, `requestId` integer |
| 6 | broadcast_value | `broadcast_value` | `type` string, `topic` string, `data` string |
| 7 | agent_list | `agent_list` | `type` string, `agents` array<object{agentId:string, name:string, primary:boolean}> |
| 8 | session_focus | `session_focus` | `type` string, `agentId` string, `sessionId` string, `lastSeq` integer, `afterViewSeq` integer, `historyTail` integer, `language` string, `requestId` integer |
| 9 | session_unfocus | `session_unfocus` | `type` string, `agentId` string, `sessionId` string, `requestId` integer |
| 10 | list_sessions | `list_sessions` | `type` string, `agentId` string, `beforeMs` integer, `beforeId` string, `limit` integer, `keyword` string, `kinds` array<string>, `requestId` integer |
| 11 | rename_session | `rename_session` | `type` string, `agentId` string, `sessionId` string, `title` string, `requestId` integer |
| 12 | model_add | `model_add` | `type` string, `agentId` string, `sessionId` string, `name` string, `modelType` string, `baseUrl` string, `apiPath` string, `apiKey` string, `modelName` string, `modelContextMaxToken` integer, `maxConcurrentConnections` integer, `connectTimeoutSeconds` integer, `readChunkTimeoutSeconds` integer, `sslVerify` integer, `sendThinking` boolean, `requestReasoningSummary` boolean, `imageInput` boolean, `audioInput` boolean, `videoInput` boolean, `extraApiConfig` object{k:integer}, `extraHeaders` object{H:string}, `requestId` integer |
| 13 | model_remove | `model_remove` | `type` string, `agentId` string, `sessionId` string, `name` string, `requestId` integer |
| 14 | permission_set | `permission_set` | `type` string, `agentId` string, `sessionId` string, `accessPolicy` string, `requestId` integer |
| 15 | host_tool_register | `host_tool_register` | `type` string, `agentId` string, `tools` array<object{name:string, description:string, inputSchema:object, timeoutSec:integer, maxConcurrent:integer}>, `requestId` integer |
| 16 | host_tool_unregister | `host_tool_unregister` | `type` string, `agentId` string, `names` array<string>, `requestId` integer |
| 17 | host_tool_call | `host_tool_call` | `type` string, `agentId` string, `sessionId` string, `name` string, `argsJson` string, `timeoutSec` integer, `requestId` integer |
| 18 | plugin_data_up | `plugin_data_up` | `type` string, `agentId` string, `topic` string, `data` string, `requestId` integer |
| 19 | get_append_component_info | `get_append_component_info` | `type` string, `agentId` string, `requestId` integer |
| 20 | model_list | `model_list` | `type` string, `agentId` string, `models` array<string>, `capabilities` array<object{name:string, image_input:boolean, audio_input:boolean, video_input:boolean}> |
| 21 | permission_state | `permission_state` | `type` string, `agentId` string, `accessPolicy` string |
| 22 | plugin_data | `plugin_data` | `type` string, `agentId` string, `topic` string, `data` string |
| 23 | user_input | `user_input` | `type` string, `agentId` string, `sessionId` string, `text` string, `model` string, `delivery` string, `attachments` array<object{type:string, display_name:string, mime_type:string, path_or_url:string, data_url:string, size_bytes:integer}>, `requestId` integer |
| 24 | cancel | `cancel` | `type` string, `agentId` string, `sessionId` string, `requestId` integer |
| 25 | select_model | `select_model` | `type` string, `agentId` string, `sessionId` string, `model` string, `requestId` integer |
| 26 | pending_interrupts | `pending_interrupts` | `type` string, `revision` integer, `items` array<object{agentId:string, sessionId:string, interruptId:integer, agentType:string, sessionTitle:string, node:string, handle:string, argJson:string, createdAtMs:integer, deadlineMs:integer}> |
| 27 | interrupt_response | `interrupt_response` | `type` string, `agentId` string, `sessionId` string, `interruptId` integer, `result` object{allow:string}, `canceled` boolean, `requestId` integer |
| 28 | delta | `delta` | `type` string, `agentId` string, `sessionId` string, `seq` integer, `text` string, `msgId` string, `tool_name` string, `startTimeMs` integer, `durationMs` integer, `tps` number, `nodeName` string, `think` object{reasoning_tokens:integer, is_encrypted:boolean}, `message` object{role:string, text:string, startTimeMs:integer, durationMs:integer, tool:object{tool_name:string, tool_call_id:string, tool_result:string, tool_finished:boolean}}, `kind` string |
| 29 | sync | `sync` | `fromIndex` integer, `agentId` string, `sessionId` string, `deltaSeq` integer, `totalMessages` integer, `lastViewSeq` integer, `incremental` boolean, `messages` array<object{role:string, text:string, startTimeMs:integer, durationMs:integer, source:string, collapsed:boolean}>, `message_queue` array<object{id:string, text:string, createdAtMs:integer, model:string, delivery:string, recovered:boolean}>, `queue_state` string, `type` string |
| 30 | turn_result | `turn_result` | `type` string, `agentId` string, `sessionId` string, `hasError` boolean, `interrupted` boolean, `startTimeMs` integer, `durationMs` integer, `errorMessage` string |
| 31 | context_stats | `context_stats` | `type` string, `agentId` string, `sessionId` string, `contextTokens` integer, `maxContextTokens` integer, `tps` number, `promptTokens` integer, `completionTokens` integer, `totalTokens` integer, `cachedPromptTokens` integer |
| 32 | model_info | `model_info` | `type` string, `agentId` string, `sessionId` string, `currentModel` string |
| 33 | queue_update | `queue_update` | `type` string, `agentId` string, `sessionId` string, `items` array<object{id:string, text:string, createdAtMs:integer}>, `state` string |
| 34 | session_title | `session_title` | `type` string, `agentId` string, `sessionId` string, `title` string |
| 35 | async_works | `async_works` | `type` string, `agentId` string, `sessionId` string, `items` array<object{id:string, name:string, state:string, elapsedMs:integer, queueAhead:integer}> |
| 36 | compact_context | `compact_context` | `type` string, `agentId` string, `sessionId` string, `requestId` integer |
| 37 | get_context | `get_context` | `type` string, `agentId` string, `sessionId` string, `tail` integer, `requestId` integer |
| 38 | clear_message_queue | `clear_message_queue` | `type` string, `agentId` string, `sessionId` string, `requestId` integer |
| 39 | remove_queue_item | `remove_queue_item` | `type` string, `agentId` string, `sessionId` string, `itemId` string, `requestId` integer |
| 40 | interrupt_and_run_next | `interrupt_and_run_next` | `type` string, `agentId` string, `sessionId` string, `requestId` integer |
| 41 | get_view_messages | `get_view_messages` | `type` string, `agentId` string, `sessionId` string, `beforeIndex` integer, `count` integer, `requestId` integer |
| 42 | list_dir | `list_dir` | `type` string, `agentId` string, `sessionId` string, `path` string, `allowedExtensions` array<string>, `requestId` integer |

## 说明

- 每个 `type` 对应 `WireMessage` 变体的一个成员; 服务端按 `type` 分派, 未知
  `type` 返回 `nullopt` (连接不断开)。
- `delta` 里与具体 `type` 相关的字段: `streamRole` 只在 `stream_begin` 上出现
  (段角色: assistant/think), `genPhase` 只在 `gen_status` 上出现 (waiting/
  tool_call/done)。提示与中断表单也是 `insert_message` / `update_message`
  的整条展示消息 (角色 tip / interrupt), 没有单独的提示增量。
- `message` 是整条展示消息 (`insert_message` / `update_message`): 消息边界、正文、
  工具参数与结果、成败、耗时、默认折叠都在这一条里; 文本增量 (`text_token` /
  `thinking_token`) 只带追加的文本。
- 文本增量的目标行就是 `msgId` 对应的那条: 通常是尾部流式项 (`stream_begin` 下发的 id);
  同一模型步骤里思考/正文交错时, 目标是该角色**已落定**的行 (客户端按 id 追加到那一行,
  不新开流式项), 见 [tui.md](tui.md) §2.19。
- 请求必带 `requestId` 且必回一条 `reply` (同一个连接可以同时有多条未完成请求, 按
  `requestId` 配对); 推送不带 `requestId`。
- 地址: 会话级消息带 `agentId` + `sessionId`, agent 级带 `agentId`, 连接级不带地址。
- `error.code` 取值见 `WireErrorCode`: not_handshaken / unknown_type / bad_frame /
  internal (连接级错误); 请求失败走 `reply` 的 `reason` (取值见 `WireReplyReason`)。
- 连接阶段取值见 `WireConnectionStage`: unhandshaken / ready / reconnecting /
  draining (未握手前只接受 `hello`)。
- 心跳 (`ping` / `pong`) 是裸 JSON, 不进入 `WireMessage` 变体。
