# agentxx 资源基准报告

- 时间: `20261130_120830`
- 版本: `2026.1011.0`  构建: `Release`
- 系统: `macOS`  CPU 核数: 8  物理内存: 0.0 GB
- 被测程序: `/Users/coolight/0Acoolight/program/agentxx/agent/build/macos-release/exec/agentxx_benchmark`

> 指标定义: RSS=常驻物理内存; PSS=按共享比例分摊后的常驻; 私脏=私有脏页
> (最接近"真实独占"); 堆在用=glibc uordblks; 堆空闲=已 free 但保留在堆内(碎片);
> 可回收=malloc_trim(0) 后 RSS 下降量 (归还系统); 匿名=匿名映射常驻。

## 1. 总览 (各模式 × 采样点)

| 模式 | 侧 | 采样点 | RSS | PSS | 私脏 | 匿名 | 峰值RSS | 堆在用 | 堆空闲 | 线程 | fd | CPU空闲% | CPU繁忙% | tokens | view/llm | 备注 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| real_tui | self | startup_ready | 18.34 | 0.00 | 6.27 | 6.27 | 18.34 | 0.77 | 27.23 | 15 | 45 | -1.0 | -1.0 | 0 | 0/0 | 启动完成: TUI 首帧 + agent init + 插件加载完成, 未开始对话 |
| real_tui | self | startup | 21.42 | 0.00 | 7.19 | 7.19 | 21.44 | 1.02 | 34.98 | 24 | 45 | 0.0 | 0.0 | 0 | 3/3 | 真实 TUI (FTXUI 运行中), Channel, tail=100; 累计渲染32帧, 空转窗口20帧/平均0.037ms |
| real_tui | self | ctx100k | 25.11 | 0.00 | 10.83 | 10.83 | 25.12 | 3.58 | 40.42 | 24 | 45 | -1.0 | 0.0 | 99216 | 354/354 | 注入固定组 + 尾窗同步/分页(300条); 同步窗口渲染3帧/平均0.08ms/最大0.11ms; 传输(client→server 10/server→client 37) |
| real_tui | self | ctx200k | 32.19 | 0.00 | 15.70 | 15.70 | 32.20 | 6.11 | 41.89 | 25 | 45 | -1.0 | 0.0 | 199280 | 708/708 | 注入固定组 + 尾窗同步/分页(300条); 同步窗口渲染3帧/平均0.07ms/最大0.09ms; 传输(client→server 14/server->client 46), 渲染输出 0.3 MB |

## 2. 分阶段内存归属 (定位"哪一步吃掉多少内存")


### real_tui / self (分阶段)

| 阶段 | RSS | 增量Δ | PSS | 堆在用 | 匿名 | 耗时(ms) | 说明 |
|---|---|---|---|---|---|---|---|
| process_base | 12.62 | +0.00 | 0.00 | 0.13 | 4.62 | 0 | 仅 mock LLM 服务; agent/TUI 未构建 |
| agent_constructed | 12.92 | +0.30 | 0.00 | 0.21 | 4.80 | 62 | CodeAgent + io_context 线程已创建 |
| tui_started | 15.89 | +2.97 | 0.00 | 0.65 | 5.45 | 90 | FTXUI 界面线程启动, 首帧已渲染 |
| agent_init_done | 18.08 | +2.19 | 0.00 | 0.77 | 6.08 | 85 | agent init + 0 插件加载完成 |
| warmup_turn_done | 21.33 | +3.25 | 0.00 | 1.00 | 7.09 | 617 | 首轮真实对话完成 (流式渲染) |
| ctx100k_ready | 22.98 | +1.66 | 0.00 | 3.11 | 8.70 | 2187 | 已注入 ~100K token 历史并完成同步/渲染 |
| ctx200k_ready | 29.52 | +6.53 | 0.00 | 5.64 | 13.03 | 808 | 已注入 ~200K token 历史并完成同步/渲染 |

## 3. 模块级内存分解 (smaps)


## 4. 逻辑内存 (各模块数据结构自身占用)


### real_tui / self / startup_ready

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.config` | 29.6 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.tool_names` | 305 B | 6 | 本 agent 工具名列表 |
| `agent.session.llm_messages` | 2 B | 0 | LLM 上下文 (JSON dump 字节) |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / startup

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.config` | 29.6 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.llm_messages` | 12.6 KB | 3 | LLM 上下文 (JSON dump 字节) |
| `agent.session.view_messages` | 1.1 KB | 3 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.tool_names` | 305 B | 6 | 本 agent 工具名列表 |
| `agent.session.msg_index` | 240 B | 3 | msgId→下标索引估算 80B/条 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 1.1 KB | 3 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / ctx100k

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 499.3 KB | 354 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 395.3 KB | 354 | LLM 上下文 (JSON dump 字节) |
| `agent.config` | 29.6 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.session.msg_index` | 27.7 KB | 354 | msgId→下标索引估算 80B/条 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.tool_names` | 305 B | 6 | 本 agent 工具名列表 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 430.6 KB | 300 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |

### real_tui / self / ctx200k

| 模块 | 字节 | 条目 | 说明 |
|---|---|---|---|
| `agent.session.view_messages` | 1001.9 KB | 708 | 展示历史 (字段长度求和 + 对象开销) |
| `agent.session.llm_messages` | 781.4 KB | 708 | LLM 上下文 (JSON dump 字节) |
| `agent.session.msg_index` | 55.3 KB | 708 | msgId→下标索引估算 80B/条 |
| `agent.config` | 29.6 KB | 1 | 系统提示词/工具提示词 JSON + 模型配置 |
| `agent.graph.definition` | 490 B | 1 | 执行图 JSON 定义 |
| `agent.tool_names` | 305 B | 6 | 本 agent 工具名列表 |
| `agent.middleware.graph_data` | 0 B | 1 | graphData 为 std::any, 仅统计会话数 |
| `client.tui.messages` | 430.6 KB | 300 | 客户端已加载的展示消息 (shared_ptr 持有) |
| `client.tui.model_info` | 146 B | 1 | 模型列表与能力 |
