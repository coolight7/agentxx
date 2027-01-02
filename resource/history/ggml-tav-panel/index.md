# ggml_tav 侧边栏「本地推理」栏

## 基准

- 日期：2026-12-06
- 提交：`9747d1fd`
- 难度：B
- 分类：新功能

## 目标

`agentxx_ggml_tav` 增加 client 端入口：在侧边栏注入「本地推理」tab，列出配置里每个模型
的状态，默认全部折叠，点标题展开看参数与运行信息。

## 结果

- 新增 client 入口 `tav_client.cpp`（面板 id `agentxx_ggml_tav.models`）。
- agent 侧新增面板快照发布（频道 `plugin.agentxx_ggml_tav.panel`），状态变化与客户端
  请求时各推一份。
- 协议、渲染、快照组装拆在 `tav_panel.*` / `tav_panel_source.*`，不依赖引擎代码。
- 文档：`docs/zh-cn/design/plugins.md` §24.5、插件 README。

## 关键决定

- 快照由 agent 侧整理成"可显示"的数据（状态、参数、估算占用、错误），client 只负责
  摆放组件与文案，与 chatbot 面板同一条路。
- 折叠状态由客户端按 `Collapse.id` 维护：插件每份快照都写 `expanded: false`，用户点开
  之后重新推送不会把它收回去（终端渲染层按 id 记住用户的选择）。
- agent 侧没有自己的 io 线程：快照在**主程序 IO 线程**上生成并发布（广播回调就在那条
  线程），状态变化从队列线程经 `request_driver` 请一张 ticket 转到 IO 线程，避免同步
  `publish` 与工具执行互等。
- 面板只在"有事发生"时推：提交任务、模型加载完成、任务结束、空闲换出、挂载新增模型、
  客户端请求。不做定时轮询。
