# 配置与运行形态整理

## 基准
- 日期：2026-12-11
- 提交：`98a53163`
- 难度：B
- 分类：重构

## 目标
- 移除 `agentxx mcp` 运行形态 (stdio MCP 服务)。
- 把 websearch 的模型/接口配置从 `AgentConfig` 与 yaml 迁移到插件自己的 `args`。
- 精简 `AgentConfig`: 去掉 `enableToolFiltering`、`eventValueMaxBytes`、
  `eventMaxWaitsSession`、`asyncWorkSessionStoreKeepDays`、`isSystemWSL`。
- 放宽 `toolParallelMaxConcurrency` 到 [1, 128]。
- `toolExecutionDisabled` 改为"提示不可调用工具并继续一轮", 压缩提示词声明不可调用工具。
- `event.allow_headless_turn` 覆盖"客户端断开/无客户端"的会话执行。
- `asyncWorkSessionStore` 默认改为 true。
- 会话列表带上磁盘占用 (wire + FFI), 供界面侧查看与清理决策。

## 状态
- 已完成

## 范围
- `agent/lib` (config / base_agent / modelcall / toolcall / summarization prompt /
  event hub / async_work / session_store / wire_protocol / control discovery)
- `agent/client` (config_loader / main / mcp_stdio 删除 / TUI 会话列表)
- `agent/plugins/agentxx_websearch`
- `agent/test` (config_keys / config_validation / assembly_snapshot / agent_host /
  plugin runtime / async_work)
- `docs/zh-cn` 与 `docs/en` 对应章节
- 不做: 局域网发现的 mDNS 协议层重写; 会话删除功能本身 (只提供占用数据)

## 关键决策
- 只移除 `agentxx mcp` 形态, 保留控制面的 `POST /mcp` 桥 (不是"模式", 是命令表出口)。
- websearch 配置整体搬进插件 `args` (`api_url` / `convert_html2markdown` / `model.*`),
  主程序不再解析这三个键; 插件经 `get_plugin_args` 读取, 仍支持 `${VAR}` 展开。
- `toolWhitelist` 为空 = 不过滤; 子代理 `tools: []` 用"空工具定义 + 禁止执行工具"表达,
  不再依赖过滤开关。
- 事件内容的压缩改由用户输入队列统一处理 (`userInputSummaryLimitLength`), 事件层不再
  二次卸载; 每会话等待数上限取消, 只保留全局等待数上限。
- `toolExecutionDisabled` 遇到 tool_calls 时写入"不可调用"的工具结果并继续一轮,
  每次都如实回"不可调用", 不设次数上限, 由模型自己停止调用。
- 局域网发现提速: 查询带单播应答位、启动连发更密、探测并发、`refresh` 改自适应等待。

## 结论
- 见 `work.md` 的验证记录; 会话删除的界面与接口未在本次实现。
