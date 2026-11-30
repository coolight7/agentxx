# agentxx 资源基准报告

- 时间: `20261130_125304`
- 版本: `2026.1011.0`  构建: `Release`
- 系统: `macOS`  CPU 核数: 8  物理内存: 0.0 GB
- 被测程序: `/Users/coolight/0Acoolight/program/agentxx/agent/build/macos-release-x86_64/exec/agentxx_benchmark`

> 指标定义: RSS=常驻物理内存; PSS=按共享比例分摊后的常驻; 私脏=私有脏页
> (最接近"真实独占"); 堆在用=glibc uordblks; 堆空闲=已 free 但保留在堆内(碎片);
> 可回收=malloc_trim(0) 后 RSS 下降量 (归还系统); 匿名=匿名映射常驻。

## 1. 总览 (各模式 × 采样点)

| 模式 | 侧 | 采样点 | RSS | PSS | 私脏 | 匿名 | 峰值RSS | 堆在用 | 堆空闲 | 线程 | fd | CPU空闲% | CPU繁忙% | tokens | view/llm | 备注 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| real_tui | self | startup_ready | 20.93 | 0.00 | 8.06 | 8.06 | 20.94 | 0.50 | 1.13 | 16 | 45 | -1.0 | -1.0 | 0 | 0/0 | 启动完成: TUI 首帧 + agent init + 插件加载完成, 未开始对话 |
| real_tui | self | startup | 28.44 | 0.00 | 10.04 | 10.04 | 28.45 | 0.88 | 1.15 | 26 | 45 | 0.0 | 0.0 | 0 | 3/3 | 真实 TUI (FTXUI 运行中), Channel, tail=100; 累计渲染20帧, 空转窗口19帧/平均0.072ms |
| real_tui | self | ctx100k | 33.50 | 0.00 | 14.74 | 14.74 | 33.51 | 1.25 | 1.05 | 26 | 45 | -1.0 | 0.0 | 99216 | 354/354 | 注入固定组 + 尾窗同步/分页(300条); 同步窗口渲染4帧/平均0.08ms/最大0.11ms; 传输(client→server 10/server→client 37) |
| real_tui | self | ctx200k | 39.31 | 0.00 | 20.53 | 20.53 | 39.31 | 1.54 | 1.16 | 26 | 45 | -1.0 | 0.0 | 199280 | 708/708 | 注入固定组 + 尾窗同步/分页(300条); 同步窗口渲染4帧/平均0.13ms/最大0.18ms; 传输(client→server 14/server->client 46), 渲染输出 0.4 MB |

## 2. 分阶段内存归属 (定位"哪一步吃掉多少内存")


### real_tui / self (分阶段)

| 阶段 | RSS | 增量Δ | PSS | 堆在用 | 匿名 | 耗时(ms) | 说明 |
|---|---|---|---|---|---|---|---|
| process_base | 11.16 | +0.00 | 0.00 | 0.07 | 6.32 | 0 | 仅 mock LLM 服务; agent/TUI 未构建 |
| agent_constructed | 11.43 | +0.26 | 0.00 | 0.08 | 6.45 | 57 | CodeAgent + io_context 线程已创建 |
| tui_started | 13.70 | +2.27 | 0.00 | 0.28 | 6.93 | 83 | FTXUI 界面线程启动, 首帧已渲染 |
| agent_init_done | 20.60 | +6.90 | 0.00 | 0.49 | 7.88 | 1589 | agent init + 5 插件加载完成 |
| warmup_turn_done | 24.82 | +4.23 | 0.00 | 0.52 | 8.88 | 611 | 首轮真实对话完成 (流式渲染) |
| ctx100k_ready | 30.96 | +6.13 | 0.00 | 1.14 | 12.21 | 2188 | 已注入 ~100K token 历史并完成同步/渲染 |
| ctx200k_ready | 35.25 | +4.29 | 0.00 | 1.44 | 16.47 | 818 | 已注入 ~200K token 历史并完成同步/渲染 |

## 3. 模块级内存分解 (smaps)


## 4. 逻辑内存 (各模块数据结构自身占用)


### real_tui / self / startup_ready

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.session.llm_messages` | 2 B | 0 | LLM 上下文 (JSON dump 字节) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / startup

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.session.llm_messages` | 13.8 KB | 3 | LLM 上下文 (JSON dump 字节) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.session.view_messages` | 1.1 KB | 3 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.session.msg_index` | 240 B | 3 | msgId→下标索引估算 80B/条 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 1.1 KB | 3 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / ctx100k

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 499.3 KB | 354 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 396.6 KB | 354 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 27.7 KB | 354 | msgId→下标索引估算 80B/条 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 430.6 KB | 300 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / ctx200k

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 1001.9 KB | 708 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 782.6 KB | 708 | LLM 上下文 (JSON dump 字节) |
| `agent.session.msg_index` | 55.3 KB | 708 | msgId→下标索引估算 80B/条 |
| `agent.config` | 35.4 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.plugins.tool_schema` | 22.1 KB | 14 | 工具 name/description/parameters JSON (每轮调用 LLM 都会发送) |
| `agent.plugins.registry` | 2.3 KB | 5 | 插件名/路径/工具名注册信息 |
| `agent.tool_names` | 1.1 KB | 20 | 本 agent 工具名列表 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 430.6 KB | 300 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.append_components` | 328 B | 5 | MCP/Skill/Memory 加载信息 |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
