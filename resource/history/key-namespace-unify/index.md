# key 命名空间与前缀统一

## 基准

- 日期：2027-01-02
- 提交：`7ff98cee`
- 难度：S
- 分类：重构

## 目标

- 框架保留名集中到一个可检查的段 `agentxx.protect.*`，各组件在该段下占自己的子段（事件中心占 `agentxx.protect.event`）
- 内置提示词附加段键、运行时提示词来源与归属、功能埋点归属统一用 `agentxx.*`；插件写的提示词附加段键用 `plugin.*`
- 内置 id 的段内写法统一为 snake_case
- 排查两段式的接口 / 广播 / 能力：需要区分 client 与 agent 的在第二段写明
- MCP 命名空间加 `agentxx.` 前缀；`agentxx_mediaxx` 的 6 个工具改回 `agentxx_mediaxx_*`
- 插件自建 key 只校验 `plugin.` 根，不再要求第二段是本插件 id
- 修正文档、注释与示例里的旧名字

## 状态

- 规划完成，未开始实施

## 范围

| 位置 | 内容 |
|---|---|
| `agent/lib/include/agentxx/event/naming.h` | 删掉保留子段表，新增 `agentxx.protect.*` 的判定 |
| `agent/lib/src/event/hub.cpp`、`base_agent.cpp`、`nodes/toolcall.cpp` 等 | 内建事件改名、命名校验 |
| `agentxx/agent/prompt.h`、`prompt.cpp`、`code_agent.cpp`、`summarization.cpp` | 提示词附加段键 `agentxx.*` / `plugin.*` |
| `agentxx/middlewares/memory_file.h`、`skill.h`、`feature/points.h` 等 | `core:` 归属改成 `agentxx.*` |
| `agent/schema/ids.def.json` | 广播 id、功能埋点 id 改名 |
| `agent/lib/src/protocol/mcp_client.*`、`resource_applier.cpp` | MCP 命名空间加 `agentxx.` 前缀 |
| `agent/third_party/cxx_pluginxx/.../host_core.h`、`client_plugin_ui_content.cpp` | 放松插件 id 归属检查 |
| `agent/plugins/agentxx_mediaxx/` | 工具名改成 `agentxx_mediaxx_*` |
| `docs/zh-cn`、`docs/en` | 对应章节 |

不做：命令短名的命名空间隔离；跨插件工具注册的检查；`agentxx.default`、`agentxx.agent_task`、
`agentxx.core`、`agentxx.info` / `agentxx.logs`、`agentxx.Diff` / `agentxx.Diagram` 这类
不属于接口 / 广播 / 能力的两段式名字。

## 关键决策

| # | 决策 | 结论 |
|---|---|---|
| 1 | 保留段 | 用 `agentxx.protect.*` 一个根；组件自己定子段（事件中心用 `agentxx.protect.event.`）；模型、插件、配置都不能用这个段 |
| 2 | 提示词附加段 | 内置键改成 `agentxx.*`（`agentxx.runtime` / `agentxx.workdir` / `agentxx.behavior` / `agentxx.skill` / `agentxx.git_worktree` / `agentxx.summarization`）；插件键用 `plugin.<名字>` |
| 3 | 运行时提示词来源与归属 | 键与归属都用 `agentxx.*`（`agentxx.memory` / `agentxx.skills`）；其余 `core:` 归属一并改掉 |
| 4 | MCP | 命名空间统一加 `agentxx.` 前缀（`agentxx.<名字>`） |
| 5 | 两段式排查 | 三条广播改到 `agentxx.client.*`；`agentxx.system_usage` 两端共用不改；`agentxx.ui` 改 `agentxx.client.ui_content` |
| 6 | 段内写法 | 允许混用；agentxx 内置统一成 snake_case（只有两条埋点 id 是 camelCase） |
| 7 | 工具名与插件名前缀 | 共用 `agentxx_` 没问题，工具名用插件名作前缀；`mediaxx_*` 改成 `agentxx_mediaxx_*` |
| 8 | 插件 key 归属 | 只要在 `plugin.*` 即可，不强制第二段是自己的插件 id；pluginxx 与 UI id 的归属检查一起放松 |
| 9 | 兼容 | 破坏性重构还没发布，不保留旧名字，不做旧名映射 |
| 10 | 对插件的检查 | 以信任为主，检查只用来防误用、防写错 |

## 结论

（实施完成后补）
