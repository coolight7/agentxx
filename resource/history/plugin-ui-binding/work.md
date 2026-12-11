# 实施记录

## 进度

- [x] 阶段 1：库层 —— `Document` 加 `broadcasts`（`vars` 保留为 deprecated 别名）、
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

## 阶段 1：库层

改了哪些文件（共享仓库 `cxx_pluginxx_ui`，已单独提交 `d4e4651`）：

- `include/pluginxx/ui/item.h`：`AttrBind` 加 `follow`（默认 `true`），前移到结构化数据之前；
  `Document.vars` → `Document.broadcasts`；新增 `BroadcastTable`（名字 → 广播 id，
  `std::less<>` 查找）；列表项 / 表格列 / 单元格 / 键值对 / 菜单项 / 树节点各加 `binds`。
- `include/pluginxx/ui/resolve.h`：`BindEnv` 字段名不动；新增 `BindTopics`、
  `mergeBroadcasts()`、两个 `collectBindTopics()` 重载。
- `src/parse.cpp`：`bindingOf()` 读 `follow`（非布尔告警并按 `true`）；新增
  `collectStructBindings()`；`parseDocument()` 读 `broadcasts`，`vars` 作为 deprecated 别名
  （告警），`local` 保留名与非法项忽略；`dumpDocument()` 写 `broadcasts`；
  `dumpBindsInto()` 统一回写（`follow: false`、`src`、`fallback` 才有内容时写出）；
  列表项 / 表格 / 键值对 / 菜单 / 树节点的解析与回写成对。
- `src/resolve.cpp`：`resolveItem()` 先清空 `out.children` 再递归（修掉子块翻倍），并覆盖
  列表项 `custom`、`headerBlocks` / `footerBlocks` / `toolbar` / `slotFallback`、`client` 里
  `Blocks` 类型的字段；六种非块结构各自的属性写入函数；`resolveBind()` / `resolveStructBinds()`
  共用 fallback + 求值流程；`TopicWalker` 实现 all / live 依赖收集。
- `include/pluginxx/ui/build.h`：`bind()` 追加 `follow` 参数。
- `tests/test_parse.cpp`、`tests/test_resolve.cpp`：广播表往返、`vars` 别名告警、保留名与
  非法项、`follow` 解析与往返（非布尔告警）、非块结构值绑定往返、子块不重复、嵌套容器求值、
  列表/表格/键值对/树的值绑定求值、依赖收集的 all / live 与合并规则、`resolveDocument` 清表。
- `CHANGELOG.md`：补一节说明 C++ 侧的 `$bind` 方言调整（Dart 包不变）。

主程序侧同步（本仓库）：`agent/lib/src/plugin/client_plugin_ui_content.cpp` 的
`doc.vars` → `doc.broadcasts`，`hasAnimationBlock()` 的容器范围补 `custom` / `header` /
`footer` / `toolbar` / `fallback` 与 `client` 下的字段值。

怎么验证的：

```
cmake -S agent/third_party/cxx_pluginxx_ui -B <temp>/ui-tests -DCMAKE_BUILD_TYPE=Debug
      -DCMAKE_PREFIX_PATH=<build>/agentxx-project-install -DBOOST_ROOT=<third_party>/boost-windows-build-debug
cmake --build <temp>/ui-tests --config Debug
<temp>/ui-tests/Debug/cxx_pluginxx_ui_tests.exe
```

结果：`用例 79 个，失败 0 个，断言失败 0 条`（原有 68 个 + 新增 11 个）。
主程序库：`cmake --build agent/build/windows-debug --target agentxx_lib_repo` 通过。

与计划不一致：

- 计划把“非 Item 的值位置”（阶段 6）放在最后单独提交。实际实现时模型、解析与求值三处
  必须一起改才能让往返稳定，因此库层的这部分与阶段 1 一起完成并一起提交；客户端侧
  使用到这些位置的地方留到阶段 5 / 6 再补示例与文档。
- 键值对的属性名：JSON 字段名是 `k` / `v`，所以绑定属性名用它们；`key` / `value` 也接受。
  计划里写的是“属性名就是结构体字段名”，这里按 JSON 字段名（对外可见的名字）为准。

剩下的问题：无（库层）。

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
