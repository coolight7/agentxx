# agentxx 资源基准报告

- 时间: `20261130_120412`
- 版本: `2026.1011.0`  构建: `Release`
- 系统: `macOS`  CPU 核数: 8  物理内存: 0.0 GB
- 被测程序: `/Users/coolight/0Acoolight/program/agentxx/agent/build/macos-release/exec/agentxx_benchmark`

> 指标定义: RSS=常驻物理内存; PSS=按共享比例分摊后的常驻; 私脏=私有脏页
> (最接近"真实独占"); 堆在用=glibc uordblks; 堆空闲=已 free 但保留在堆内(碎片);
> 可回收=malloc_trim(0) 后 RSS 下降量 (归还系统); 匿名=匿名映射常驻。

## 1. 总览 (各模式 × 采样点)

| 模式 | 侧 | 采样点 | RSS | PSS | 私脏 | 匿名 | 峰值RSS | 堆在用 | 堆空闲 | 线程 | fd | CPU空闲% | CPU繁忙% | tokens | view/llm | 备注 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| tui_longctx | self | ctx20mb | 80.91 | 0.00 | 59.06 | 59.06 | 80.92 | 13.26 | 74.74 | 24 | 45 | -1.0 | 0.0 | 20976256 | 303/81 | 累计内容 20.0MB (真实轮次 2.0MB + 注入历史 18.0MB; 第 240 轮/共 240 条); 服务端回报用量 27487228 token; 活上下文 87419 / 上限 300000 (区间峰值 224253); 压缩 2 次 (累计 2); 展示窗口 303 条/2.4MB/总 3028 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 27.9MB; 区间 240 轮 + 注入 0.2 s (每轮均 104 ms); 渲染 1246 帧/平均 0.025 ms |
| tui_longctx | self | ctx100mb | 80.92 | 0.00 | 59.06 | 59.06 | 80.94 | 13.30 | 74.70 | 24 | 45 | -1.0 | 0.1 | 104862936 | 303/83 | 累计内容 100.0MB (真实轮次 2.0MB + 注入历史 98.0MB; 第 241 轮/共 241 条); 服务端回报用量 27586104 token; 活上下文 89626 / 上限 300000 (区间峰值 89626); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 13270 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 113.0MB; 区间 1 轮 + 注入 0.8 s (每轮均 118 ms); 渲染 8 帧/平均 0.020 ms |
| tui_longctx | self | ctx200mb | 80.92 | 0.00 | 59.06 | 59.06 | 80.94 | 13.33 | 74.67 | 24 | 45 | -1.0 | 0.0 | 209721136 | 303/85 | 累计内容 200.0MB (真实轮次 2.0MB + 注入历史 198.0MB; 第 242 轮/共 242 条); 服务端回报用量 27687193 token; 活上下文 91833 / 上限 300000 (区间峰值 91833); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 26072 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 220.1MB; 区间 1 轮 + 注入 1.1 s (每轮均 110 ms); 渲染 7 帧/平均 0.021 ms |
| tui_longctx | self | ctx1gb | 80.97 | 0.00 | 59.11 | 59.11 | 80.98 | 13.36 | 74.64 | 24 | 45 | -1.0 | 0.0 | 1073748360 | 303/87 | 累计内容 1.00GB (真实轮次 2.0MB + 注入历史 1022.0MB; 第 243 轮/共 243 条); 服务端回报用量 27790496 token; 活上下文 94040 / 上限 300000 (区间峰值 94040); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 131546 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 1.07GB; 区间 1 轮 + 注入 9.0 s (每轮均 113 ms); 渲染 6 帧/平均 0.023 ms |
| tui_longctx | self | ctx2gb | 80.98 | 0.00 | 59.12 | 59.12 | 81.00 | 13.40 | 74.60 | 24 | 45 | -1.0 | 0.0 | 2147490784 | 303/89 | 累计内容 2.00GB (真实轮次 2.0MB + 注入历史 2.00GB; 第 244 轮/共 244 条); 服务端回报用量 27896013 token; 活上下文 96247 / 上限 300000 (区间峰值 96247); 压缩 0 次 (累计 2); 展示窗口 303 条/2.4MB/总 262620 条; 客户端 100 条/817.6KB; 内存内容合计 3.6MB; 会话库磁盘 2.14GB; 区间 1 轮 + 注入 11.0 s (每轮均 142 ms); 渲染 6 帧/平均 0.026 ms |

## 2. 分阶段内存归属 (定位"哪一步吃掉多少内存")


### tui_longctx / self (分阶段)

| 阶段 | RSS | 增量Δ | PSS | 堆在用 | 匿名 | 耗时(ms) | 说明 |
|---|---|---|---|---|---|---|---|
| process_base | 9.39 | +0.00 | 0.00 | 0.13 | 1.45 | 0 | 仅流式 mock LLM 服务; agent/TUI 未构建 |
| agent_constructed | 9.98 | +0.59 | 0.00 | 0.21 | 1.83 | 61 | CodeAgent + io_context 线程已创建 |
| tui_started | 13.50 | +3.52 | 0.00 | 0.67 | 2.86 | 88 | FTXUI 界面线程启动, 首帧已渲染 |
| agent_init_done | 20.58 | +7.08 | 0.00 | 1.16 | 4.98 | 1450 | AgentHost + agent init + 5 插件挂载完成 |
| warmup_turn_done | 25.27 | +4.69 | 0.00 | 1.66 | 6.25 | 381 | 首轮流式对话完成 |
| ctx20mb | 80.92 | +55.66 | 0.00 | 13.27 | 59.06 | 25247 | 累计 20.0MB, 活上下文 87419 token, 压缩 2 次, 会话库 27.9MB |
| ctx100mb | 80.92 | +0.00 | 0.00 | 13.31 | 59.06 | 1055 | 累计 100.0MB, 活上下文 89626 token, 压缩 2 次, 会话库 113.0MB |
| ctx200mb | 80.92 | +0.00 | 0.00 | 13.34 | 59.06 | 1283 | 累计 200.0MB, 活上下文 91833 token, 压缩 2 次, 会话库 220.1MB |
| ctx1gb | 80.97 | +0.05 | 0.00 | 13.37 | 59.11 | 9232 | 累计 1.00GB, 活上下文 94040 token, 压缩 2 次, 会话库 1.07GB |
| ctx2gb | 80.98 | +0.02 | 0.00 | 13.40 | 59.12 | 11283 | 累计 2.00GB, 活上下文 96247 token, 压缩 2 次, 会话库 2.14GB |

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
| `agent.plugins.registry` | 2.2 KB | 5 | 插件名/路径/工具名注册信息 |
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
| `agent.plugins.registry` | 2.2 KB | 5 | 插件名/路径/工具名注册信息 |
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
| `agent.plugins.registry` | 2.2 KB | 5 | 插件名/路径/工具名注册信息 |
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
| `agent.plugins.registry` | 2.2 KB | 5 | 插件名/路径/工具名注册信息 |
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
| `agent.plugins.registry` | 2.2 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 819.2 KB | 100 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
| `__store.session_db` | 2188.88 MB | 4 | 会话持久化文件 (磁盘, 不计入合计) |
