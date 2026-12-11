# 实施记录

## 进度

- [ ] 阶段 1：库层 —— `Document` 加 `broadcasts`（`vars` 保留为 deprecated 别名）、
      `AttrBind.follow`、`src` / `topics` / `BindEnv` 字段保留、嵌套容器求值、
      `collectBindTopics()`、重复子块修复、库测试
- [ ] 阶段 2：overlay 就地更新 —— `UiVariableReader` / `UiScope`、登记与求值、
      `onOverlayUpdated`、关闭回传、`CustomOverlay::setDocument`、
      `broadcasts` / `data` / `options_json` 新名字
- [ ] 阶段 3：数据源统一为广播 —— `state` / `regions`、`local` / `data`、删掉变量概念、
      内容状态按 `ContentHub` 形状、能力段字段（`values.*` / `slots.*`）、
      生成输入（注册的 `broadcasts`）触发重生成、`minIntervalMs` 生效；agent 端广播按需代理
      （`broadcast_watch`、端点登记与初值、声明回调、重连重发、退订）
- [ ] 阶段 4：工具装饰与工具行 —— 依赖记录、版本失效、重新生成
- [ ] 阶段 5：SDK、能力、文档、示例、全量验证
- [ ] 阶段 6：列表项 / 表格 / 键值对等非 Item 结构的值绑定

## 每一步要记的内容

- 改了哪些文件、哪些函数
- 怎么验证的（构建命令、测试名、手工步骤与结果）
- 与计划不一致的地方、原因
- 剩下的问题
- 涉及绑定时额外记：watch 集合 / 计数（增加与归零）、`follow: false` 是否只影响触发
  而没有保留旧值、旧名字告警是否真的能看出来。

## momoxx 侧（另仓，本仓库只留约定）

- 弹窗 payload 改成文档：
  `{"broadcasts": {"v": "plugin.agentxx_momoxx.volume"}, "data": {...}, "blocks": [...]}`；
  音量广播形如 `{"devices":{"<cid>":{"value":30,"max":100,"known":true}}}`。
- 打开时把当前值需要的参数放进 `data`（求值时在 `local.data`），不要指望第一帧一定有
  广播值。
- 只读一次的标题类绑定写 `follow: false`；随推送变化的数字保持默认。
  注意 `follow: false` 不冻结值：弹窗因其他广播重算时照样读当前值。
- 不再需要"节流 + 关掉重开"的补画逻辑；Esc 关闭后广播继续到达不会出错。

## 共享仓库与 musicxx

- `PluginxxUiContentSpec.deps_json` 不改名：musicxx 的 C++ 宿主（`musicxx_host_ui.cpp` /
  `js_engine.cpp`）直接读写它；agentxx 的 kit 负责 `broadcasts`（名字 → id）到
  `deps_json`（id 数组）的转换，并把生成上下文换成名字键。
- 共享框架 `cxx_pluginxx` 的 `UiSlotCatalog` 变量清单与 `isKnownVariable()` 不动
  （musicxx 用它登记自己的变量）；agentxx 传空清单，`deps_json` 校验从拒绝改成告警。
- Dart 包与 musicxx 的 `{"var":…}` / 值表达式 / `ContentHub` 本轮不动；两套运行时并存。
- 共享 `cxx_pluginxx_ui` 的 `CHANGELOG.md` 与文档补一节 C++ `$bind` 方言说明；
  本轮**不删** `src` / `vars`（deprecated），`deps_json` 也不改名。
- 下一任务（与 musicxx 统一）的路线与 `local` → `scope:agentxx.*` 映射见
  `plan.md` §13.6。
- musicxx 升级子模块的检查清单见 `plan.md` §13.5。
