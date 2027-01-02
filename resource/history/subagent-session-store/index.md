# 子代理会话存储跟随主会话与续跑

## 基准
- 日期：2026-12-29
- 提交：`a7383382`
- 难度：S
- 分类：新功能

## 目标
- 删掉 `async_work.session_store` 配置键，不再引入 `subagent.session_store`：子代理（同步、后台任务、后台工具里的子代理）的会话是否写入会话库，一律跟随创建者主会话的 `enableSessionStore`。
- 压缩子代理（同上下文模式）保持不建会话库。
- `agentxx_subagent` 增加 `session_id` 续跑：指定时加载该子代理会话继续执行，不存在返回错误；不指定时新建会话，开启会话存储时在结果里返回会话 id。
- 去掉 `agentxx_async_run` 对 `agentxx_subagent` 的特化分支，按普通工具名与参数调用同一个工具，使直接调用与后台调用行为一致。

## 状态
- 已完成（2026-12-29）；已提交（10b3d35a）

## 范围
- 配置与后台任务：`agent/lib/include/agentxx/agent/config.h`、`config_map.h`、`agent/lib/src/agent/async_work.cpp`、`agent/lib/include/agentxx/agent/async_work.h`、`agent/lib/src/agent/assembly_snapshot.cpp`、`agent/client/include/agentxx-client/config_loader.h`、`agent/client/src/config_loader_sections.cpp`、`agent/client/main.cpp`、`agent/lib/src/plugin/plugin_manager_runtime_config.cpp`、`agent/lib/include/agentxx/plugin/api/plugin_api.h`（字段保留，运行时忽略）、`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`、`agent/lib/src/plugin/plugin_vtable_runtime.cpp`、`agent/plugins/agentxx_javascript_engine/js_engine_agent_bridge.cpp`。
- 子代理与工具：`agent/lib/src/agent/agent_host.cpp`、`agent/lib/include/agentxx/base/subagent_task.h`、`agent/lib/include/agentxx/event/events.h`、`agent/lib/include/agentxx/tools/subagent.h`、`agent/lib/src/tools/subagent.cpp`、`agent/lib/src/tools/async_tools.cpp`、`agent/lib/src/agent/prompt.cpp`。
- 测试：`agent/test/core/test_agent_host.cpp`、`test_subagent_tool.cpp`、`test_async_tools.cpp`、`test_async_work.cpp`、`test_config_keys.cpp`、`agent/test/plugin/test_plugin_agent_runtime.cpp` 等。
- 文档：`docs/zh-cn/design/index.md`、`events.md`、`plugins.md`、`configuration.md` 与英文对应页，`config-keys.md` / `config-keys.json` 由测试生成。
- 不做：会话删除入口（当前代码没有删除会话的功能）；子代理会话的自动清理；跨父会话续跑。

## 关键决策
- 子代理会话目录沿用后台任务约定：`{创建者存储根}/{父会话 id}/agent/{子代理会话 id}/session.db`，父会话目录删除时子代理文件随目录一起清掉。
- 子代理会话存储开关只看创建者的 `AgentConfig::enableSessionStore` 与存储根能否算出；没有目录时只在内存，不报错。
- 插件 C 接口 `AgentxxPluginAsyncWorkSpec.session_store` 保留字段位置以兼容旧插件，运行时忽略；SDK 的 `AsyncWorkOptions.sessionStore` 删除。
- 续跑参数在工具 schema 里沿用已有的 `session_id` 键（`sessionId` 由执行层注入调用方会话 id，模型传不了）；内部字段叫 `resumeSessionId`，与同上下文标记 `SubagentTask::sessionId` 分开。
- 续跑使用 `UserText` 输入模式，向恢复出的子代理会话追加一条 user 消息；新建照旧用 `Messages` 模式写 system + user。
- `agentxx_async_run` 调 `agentxx_subagent` 走普通工具任务（`kind=tool`）；后台执行没有 AgentRunner 中断循环，由子代理工具在检测到后台任务上下文时直接经总线请求派发。
- 模型调用时不再把 `tasks[].sessionId` 原样转发，模型侧的 `session_id` 只表示续跑，内部同上下文模式仍走 `sessionId`（压缩等 `executeInternalAsync` 路径不受影响）。

## 结论
- 子代理会话存储只看创建者主会话的 `enableSessionStore`：开则写到
  `{创建者存储根}/{清洗后的父会话 id}/agent/{子代理会话 id}/session.db`，关则只在内存；
  同上下文模式（压缩）始终不建会话库。后台任务提交时不再计算存储根、不再占用会话库。
- 结果里带会话 id：正常结果正文末尾附 `\n\n[subagent session: <id>]`，错误对象多一个
  `sessionId` 键；只有子代理会话库文件确实存在时才带。
- 续跑：`agentxx_subagent` 的 `session_id` 参数指定已有子代理会话，存在则追加一条 user 消息继续跑，
  不存在 / 未开存储 / 同上下文冲突都返回错误；模型调用时执行层注入的 `sessionId` 不再转发，
  内部同上下文模式不受影响。
- 仓库没有删除会话的入口，子代理会话目录挂在父会话目录下，删父会话目录时一起清掉；
  没有另做自动清理。
- `agentxx_async_run` 不再特化 `agentxx_subagent`，按普通工具提交（`kind=tool`）；后台执行时
  子代理工具检测到后台任务参数（`async_work_id`）直接经 `Topic::Subagent` 总线请求派发。
- 配置键 `async_work.session_store` 删除，`config-keys.md` 与 `config-keys.json` 已重新生成（67 个键）；
  插件 C 接口保留 `session_store` 字段位置，运行时忽略。
- 验证：编译通过；`agentxx_test` 全部相关模块共 13818 项通过、0 失败
  （两批：11960 + 1858）；改动文件均为 UTF-8 无 BOM + LF。
- 未覆盖：续跑时同一子代理会话正被占用（claim 拒绝）没有单独的自动化用例，机制沿用原
  `claimStoreRoot`，只改了错误文案。
