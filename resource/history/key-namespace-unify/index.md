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

- 已完成（2027-01-02）：按 [plan.md](plan.md) 的 9 步实施，每步一个代码提交加一个记录提交，
  详见 [work.md](work.md)。后来按要求做了两件事：回退 3.5（MCP 命名空间前缀），
  修了后来合入的 `agentxx_ggml` 编译错误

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
| 4 | MCP | 命名空间统一加 `agentxx.` 前缀（`agentxx.<名字>`）；**2027-01-02 按要求回退**（点会进工具名） |
| 5 | 两段式排查 | 三条广播改到 `agentxx.client.*`；`agentxx.system_usage` 两端共用不改；`agentxx.ui` 改 `agentxx.client.ui_content` |
| 6 | 段内写法 | 允许混用；agentxx 内置统一成 snake_case（只有两条埋点 id 是 camelCase） |
| 7 | 工具名与插件名前缀 | 共用 `agentxx_` 没问题，工具名用插件名作前缀；`mediaxx_*` 改成 `agentxx_mediaxx_*` |
| 8 | 插件 key 归属 | 只要在 `plugin.*` 即可，不强制第二段是自己的插件 id；pluginxx 与 UI id 的归属检查一起放松 |
| 9 | 兼容 | 破坏性重构还没发布，不保留旧名字，不做旧名映射 |
| 10 | 对插件的检查 | 以信任为主，检查只用来防误用、防写错 |

## 结论

| 步骤 | 提交 | 内容 |
|---|---|---|
| 3.1 | `3d11c534` | 保留事件名迁到 `agentxx.protect.*`，取消 `kReservedEventSegments` |
| 3.2 | `c6b11f9d` | 提示词附加段键统一 `agentxx.*` / `plugin.*`；插件写入入口按拒绝处理 |
| 3.3 | `d5d32274` | 提示词来源与功能埋点归属的 `core:` 前缀改成 `agentxx.*` |
| 3.4 | `e2cb67c2` | 三条广播改 `agentxx.client.*`；`agentxx.ui` 改 `agentxx.client.ui_content`（子模块 `cxx_pluginxx` `5f332fa`） |
| 3.5 | `e904b4d2` | MCP 命名空间统一 `agentxx.<名字>`（`normalizeMcpNamespace`，各入口规范化）——**已回退：`80a0341f`** |
| 3.6 | `b8f71dab` | 两条驼峰埋点 id 改 snake_case，重新生成 id 头 |
| 3.7 | `4d6dfc15` | `agentxx_mediaxx` 的 6 个工具名加 `agentxx_` 前缀 |
| 3.8 | `0f0aae0b` | 插件命名空间只校验 `plugin.` 根（子模块 `cxx_pluginxx` `476bfb1`），界面插槽与 agent 类型名同步 |
| 3.9 | `169b3c36` | 例子与注释里的旧名字（JS 执行工具别名合一、`agentxx_fs_read`、AGENTS.md 表名） |

- 验证：`windows_debug_build.bat --quick` 通过；全量 `agentxx_test` 56857 条通过、0 失败
  （161 个模块）；`gen_ids.ps1 -Check` 通过；`build_plugins.ps1 agentxx_mediaxx` 通过。
  全量测试后回退了 3.5、修了 `agentxx_ggml`（`a9ae69fb`），之后重跑：内层 lib 工程
  （含全部内置插件）整体编过，`config_map`(105) / `config_loader`(471) / `plugin_resources`(121) /
  `config_keys`(208) / `boundaries`(26) 全过。无参数的 `windows_debug_build.bat` 未重跑
  （顶层依赖工程安装要 35 分钟）
- 与计划的差异：
  - 3.7 里 `mediaxx_library.cpp` 的 `take("mediaxx_*", ...)` 与 `mediaxx_ops.h` / `mediaxx_worker.h`
    里的 `mediaxx_*` 是 libmediaxx 的导出符号，不是工具名，未改
  - 3.5 除计划列的 `addMcpServer` 外，还改了配置读取（`readAgentMcpServers`、`applyMcpServers`、
    `parseMcpServerEntry`）与 `removeMcpServer`，不然插件里的短名跟主配置里的全名对不上
  - 3.6 顺手修了 `example_js/plugin.js:567` 的错名（2.9 表里记在 3.9）
- 遗留：
  - MCP 命名空间保持裸名（3.5 已回退）
  - `agentxx.ui.item` / `agentxx.client.components` 两条能力名不在确认名单里，未改
  - `resource/release-src/agentxx-config*.yaml` 注释里的插件路径还写着 `agentxx_execute_javascript`
  - `agentxx_test plugins` 第 38 段并发压力用例在机器忙时可能不过（5s 窗口内 1000 并发没完成）

