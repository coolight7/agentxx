# 插件界面绑定广播与就地更新

## 基准

- 日期：2026-12-12
- 提交：`650930ad`
- 难度：S
- 分类：新功能

## 目标

- 插件交给主程序的界面 JSON，任何一处都能声明绑定（`broadcasts` + `{"$bind": …}`）：
  广播值变化后由主程序就地重算、只重画那一块，插件不用重发 JSON、不用关掉重开弹窗。
- 覆盖全部界面入口：注册内容（状态栏 / 面板 / Info 段落 / 工具行插槽）、
  通用 overlay（`open_overlay` CUSTOM）、工具装饰（`update_tool_decor`）、
  插件自定义工具行渲染结果。
- 数据来源只剩"广播"一种概念：内置数据源（客户端状态、区域尺寸、工具调用数据）
  改成广播或 `local`，删掉"变量 / 数据源"这层额外概念与相关代码、注释、文档。
- 插件要记的名字只有五个：`broadcasts` / `$bind` / `local` / `data` / `options_json`；
  旧名字（`vars` / `deps` / `src` / `payload` / `args` / `extra_json`）在 agentxx 文档里合并；
  共享库为已发布消费者保留 `vars` / `src` 的解析（deprecated）。
- 客户端与 agent 端发布的广播都能进绑定（agent 端按需代理，见下方关键决策）。
- 每条绑定可以声明不随某条广播更新（`follow: false`，默认跟随），省掉不必要的重算与重画；
  它不冻结取值，别处触发重算时照样读当前值。
- 绑定在嵌套容器里同样生效（列表项自定义内容、列表头尾、工具栏、插槽回退块、
  客户端专属块的块字段），列表项 / 表格 / 键值对这类结构里的值位置同样可绑定。

## 状态

- 待开始。agentxx 侧按破坏性重构做：**不抬版本、不留旧写法兼容**；
  共享库是 musicxx 已发布版本在用的，保留 `src` / `vars` 解析与 `deps_json` 形状。

## 范围

在范围内：

- `agent/third_party/cxx_pluginxx_ui/`：`Document` 加 `broadcasts`（`vars` 保留为别名）、
  `AttrBind.follow`、嵌套容器求值、依赖收集 `collectBindTopics()`、列表 / 表格 /
  键值对的值位置、重复子块修复、库测试；`src` / `topics` 保留（deprecated）。
- `agent/third_party/cxx_pluginxx/`：`BroadcastRegistry` 的声明回调（按需代理用）。
- `agent/lib/include/agentxx/agent/io/wire_protocol.h` / `agent_io_transport.h`、
  `agent/lib/src/agent/io/{wire_protocol,session_server_agent_io}.cpp`：代理 watch 消息与
  端点登记。
- `agent/lib/src/plugin/`、`agent/lib/include/agentxx/plugin/`：广播声明与发布、
  内容 / overlay / 工具装饰 / 工具行的更新路径、适配器接口、SDK 头。
- `agent/client/`：TUI 适配器、弹窗就地更新、区域尺寸上报、`options_json` 改名。
- `agent/schema/ids.def.json` 与生成物 `agentxx_broadcast_ids.h`。
- `agent/plugins/`：受影响的示例与内置插件（chatbot / ggml / example 等）。
- `agent/test/`：`client_plugins` / `tui_surface` / `tui_form` 等模块。
- `docs/zh-cn/design/`（ui-layer / plugins / events / ffi）与英文对应章节。

不在范围内：

- MERMAID / TEXT / DIFF 三种文本型 overlay 的绑定（payload 是文本，不是块树）。
- 写回型绑定（表单输入回写广播）。
- 每帧求值（musicxx 的 `value_runtime`）；本期只在广播变化时求值。
- UISlot 嵌套渲染（TUI 未实现；`local.data` 先预留名字）。
- agent 端广播的全量跨端转发：除两个已有前缀之外，其余名字只在界面用到时按需代理。

## 关键决策

- 数据只有一个来源：`BroadcastRegistry`。删掉 `uiBroadcastValues_` 这份第二缓存，
  初值、客户端自身广播、client 插件广播都从登记表读。
- 绑定没有额外的值缓存：同一份界面重算时全部绑定都读当前值；`follow: false` 只影响
  "这条广播要不要触发重算"（不冻结、不保留旧值）。
- 名称只保留五个：`broadcasts`（名字 → 广播）、`$bind`（属性表达式）、`local`
  （主程序填的界面信息）、`data`（插件给的常量数据）、`options_json`（通用界面选项，
  目前只有弹窗用）。`deps` 在插件面并入 `broadcasts`（内容注册的那张是生成输入），
  overlay `args` 并入 `data`，`extra_json` 改名；`$bind.src` 与 `payload` agentxx 不再写，
  共享库仍能解析。
- 共享框架的 `PluginxxUiContentSpec.deps_json` 不改名（musicxx 的 C++ 宿主直接读写）；
  agentxx 的 kit 在插件面提供 `broadcasts`（名字 → 广播 id），只把 id 写进 `deps_json`。
- 共享框架的 `UiSlotCatalog` 变量清单也不动（musicxx 用它登记自己的变量）；
  agentxx 构造目录时传空清单，`deps_json` 的校验从"拒绝未知"放宽成告警。
- 共享库的改动只有：`Document.vars` 改名 `broadcasts`（JSON 层保留 `vars` 别名）、
  新增 `AttrBind.follow` 与 `collectBindTopics()`；`src` / `topics` / `BindEnv` 字段名
  不动，已发布的 musicxx 不会因此编译不过。
- Dart 包（`{"var":…}` / 值表达式 / `ContentHub`）与 musicxx 不动：两套运行时并存，
  共享解析 / 模型 / kit；影响面与升级检查清单见 `plan.md` §13。
- agent 端广播按需代理：界面用到的名字、本端又拿不到当前值时，由 client io 向 agent
  端点登记 watch；端点读初值 + 订阅，之后用 `WirePluginData` 推回。`scope: system` 的
  调试 / 自省广播不代理，每连接有数量上限。
- 内置数据源改为广播：`agentxx.client.state`（会话 + 连接状态）、
  `agentxx.client.regions`（区域尺寸 + 可见性）；删除 `connection_state` 与 `ui_layout`。
- 局部数据只有一层 `local`（对应 musicxx 的 `scope:` 变量），按界面类型给不同字段；
  实现上是 `UiScope`，下一任务可映射成 `scope:agentxx.*`（`plan.md` §13.6），本轮不迁。
  插件给的常量数据放在 `local.data`，局部数据不触发更新。
- `follow` 只写在 `$bind` 里，默认跟随；广播表项没有 `follow`。内容的生成输入
  （注册的 `broadcasts`）变化一定重新生成。
- 界面分两类更新：快照类（overlay / 装饰）重新求值，生成类（内容 / 工具行）重新生成。
- 不新增接口表或成员；能力段只增字段：`bind`（`$bind`）+
  `values.bindings/interpolation/expressions` + `slots.*`，本轮 `values.*` 都 false，
  为下一任务接 `{"var":…}` 与每帧值留位。
- `$bind` 只做构建期；每帧动画留给下一任务的 `ValueRuntime`（参考 musicxx 的
  `value_runtime.dart`），每帧状态在客户端，不在管理器。
- 以后新增界面类型（新的 overlay / 插槽 / 渲染入口）必须按同一套接入：文档 + `local` +
  all/live 依赖、更新与清理，见 `plan.md` §3.5。

## 结论

- 设计与阶段见 `plan.md`；实施过程记在 `work.md`。
- 插件声明界面时的字段速查（五个名字、各 spec 字段、旧名对照）在 `plan.md` §12。
