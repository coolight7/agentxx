# agentxx 资源基准报告

- 时间: `20261130_125405`
- 版本: `2026.1011.0`  构建: `Release`
- 系统: `macOS`  CPU 核数: 8  物理内存: 0.0 GB
- 被测程序: `/Users/coolight/0Acoolight/program/agentxx/agent/build/macos-release-x86_64/exec/agentxx_benchmark`

> 指标定义: RSS=常驻物理内存; PSS=按共享比例分摊后的常驻; 私脏=私有脏页
> (最接近"真实独占"); 堆在用=glibc uordblks; 堆空闲=已 free 但保留在堆内(碎片);
> 可回收=malloc_trim(0) 后 RSS 下降量 (归还系统); 匿名=匿名映射常驻。

## 1. 总览 (各模式 × 采样点)

| 模式 | 侧 | 采样点 | RSS | PSS | 私脏 | 匿名 | 峰值RSS | 堆在用 | 堆空闲 | 线程 | fd | CPU空闲% | CPU繁忙% | tokens | view/llm | 备注 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| tui_longctx | self | ctx20mb | 101.20 | 0.00 | 79.88 | 79.88 | 101.20 | 1.13 | 1.66 | 25 | 45 | -1.0 | 0.0 | 20976256 | 303/81 | 累计内容 20.0MB (真实轮次 2.0MB + 注入历史 18.0MB; 第 240 轮/共 240 条); 服务端回报用量 27487228 token; 活上下文 87419 / 上限 300000 (区间峰值 224253); 压缩 2 次 (累计 2); 展示窗口 303 条/2.4MB/总 3028 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 27.9MB; 区间 240 轮 + 注入 0.2 s (每轮均 107 ms); 渲染 1260 帧/平均 0.041 ms |
| tui_longctx | self | ctx100mb | 106.63 | 0.00 | 85.28 | 85.28 | 106.64 | 1.14 | 1.66 | 25 | 45 | -1.0 | 0.1 | 104862936 | 303/83 | 累计内容 100.0MB (真实轮次 2.0MB + 注入历史 98.0MB; 第 241 轮/共 241 条); 服务端回报用量 27586104 token; 活上下文 89626 / 上限 300000 (区间峰值 89626); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 13270 条; 客户端 102 条/834.3KB; 内存内容合计 3.6MB; 会话库磁盘 113.0MB; 区间 1 轮 + 注入 1.0 s (每轮均 113 ms); 渲染 5 帧/平均 0.038 ms |
| tui_longctx | self | ctx200mb | 106.64 | 0.00 | 85.29 | 85.29 | 106.64 | 1.14 | 1.67 | 25 | 45 | -1.0 | 0.1 | 209721136 | 303/85 | 累计内容 200.0MB (真实轮次 2.0MB + 注入历史 198.0MB; 第 242 轮/共 242 条); 服务端回报用量 27687193 token; 活上下文 91833 / 上限 300000 (区间峰值 91833); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 26072 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 220.1MB; 区间 1 轮 + 注入 1.3 s (每轮均 115 ms); 渲染 8 帧/平均 0.043 ms |
| tui_longctx | self | ctx1gb | 125.21 | 0.00 | 103.86 | 103.86 | 125.22 | 1.15 | 1.66 | 25 | 45 | -1.0 | 0.0 | 1073748360 | 303/87 | 累计内容 1.00GB (真实轮次 2.0MB + 注入历史 1022.0MB; 第 243 轮/共 243 条); 服务端回报用量 27790496 token; 活上下文 94040 / 上限 300000 (区间峰值 94040); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 131546 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 1.07GB; 区间 1 轮 + 注入 10.4 s (每轮均 120 ms); 渲染 6 帧/平均 0.038 ms |
| tui_longctx | self | ctx2gb | 125.22 | 0.00 | 103.87 | 103.87 | 125.23 | 1.16 | 1.66 | 25 | 45 | -1.0 | 0.0 | 2147490784 | 303/89 | 累计内容 2.00GB (真实轮次 2.0MB + 注入历史 2.00GB; 第 244 轮/共 244 条); 服务端回报用量 27896013 token; 活上下文 96247 / 上限 300000 (区间峰值 96247); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 262620 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 2.14GB; 区间 1 轮 + 注入 13.1 s (每轮均 123 ms); 渲染 7 帧/平均 0.038 ms |

## 2. 分阶段内存归属 (定位"哪一步吃掉多少内存")


### tui_longctx / self (分阶段)

| 阶段 | RSS | 增量Δ | PSS | 堆在用 | 匿名 | 耗时(ms) | 说明 |
|---|---|---|---|---|---|---|---|
| process_base | 8.23 | +0.00 | 0.00 | 0.07 | 3.43 | 0 | 仅流式 mock LLM 服务; agent/TUI 未构建 |
| agent_constructed | 8.64 | +0.40 | 0.00 | 0.08 | 3.68 | 63 | CodeAgent + io_context 线程已创建 |
| tui_started | 11.34 | +2.71 | 0.00 | 0.27 | 4.49 | 73 | FTXUI 界面线程启动, 首帧已渲染 |
| agent_init_done | 18.82 | +7.48 | 0.00 | 0.49 | 5.95 | 1472 | AgentHost + agent init + 5 插件挂载完成 |
| warmup_turn_done | 24.91 | +6.09 | 0.00 | 0.54 | 7.30 | 384 | 首轮流式对话完成 |
| ctx20mb | 101.23 | +76.32 | 0.00 | 1.13 | 79.88 | 26014 | 累计 20.0MB, 活上下文 87419 token, 压缩 2 次, 会话库 27.9MB |
| ctx100mb | 106.63 | +5.41 | 0.00 | 1.14 | 85.28 | 1248 | 累计 100.0MB, 活上下文 89626 token, 压缩 2 次, 会话库 113.0MB |
| ctx200mb | 106.64 | +0.00 | 0.00 | 1.15 | 85.29 | 1501 | 累计 200.0MB, 活上下文 91833 token, 压缩 2 次, 会话库 220.1MB |
| ctx1gb | 125.21 | +18.58 | 0.00 | 1.15 | 103.86 | 10618 | 累计 1.00GB, 活上下文 94040 token, 压缩 2 次, 会话库 1.07GB |
| ctx2gb | 125.22 | +0.01 | 0.00 | 1.16 | 103.87 | 13354 | 累计 2.00GB, 活上下文 96247 token, 压缩 2 次, 会话库 2.14GB |

## 3. 模块级内存分解 (smaps)


## 4. 逻辑内存 (各模块数据结构自身占用)


### tui_longctx / self / ctx20mb

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 2.45 MB | 303 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 343.3 KB | 81 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 23.7 KB | 303 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 27.87 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |

### tui_longctx / self / ctx100mb

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 2.45 MB | 303 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 351.9 KB | 83 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 23.7 KB | 303 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 113.05 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |

### tui_longctx / self / ctx200mb

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 2.45 MB | 303 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 360.6 KB | 85 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 23.7 KB | 303 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 220.07 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |

### tui_longctx / self / ctx1gb

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 2.45 MB | 303 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 369.2 KB | 87 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 23.7 KB | 303 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 1097.94 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |

### tui_longctx / self / ctx2gb

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 2.45 MB | 303 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 377.9 KB | 89 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 23.7 KB | 303 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 2188.88 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |
