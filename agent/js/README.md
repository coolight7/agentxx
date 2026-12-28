# agent/js —— JS 插件用的界面 kit

这个目录放**给 JS 插件用**的脚本。这些文件都是生成物，改定义后跑 `agent/script/gen_ui_kit.ps1`
或统一入口 `agent/script/gen_all.ps1 ui_kit` 重新生成。

| 文件 | 说明 |
|---|---|
| `agentxx_ui_kit.js` | agentxx 扩展 kit：插件界面描述层的组件加载函数，写全局 `pluginxx.ui.kit`。内容是**合并后的超集**，包含基础 kit 的全部组件 + agentxx 自己的留白规则与常用组合，只加载它一个就够 |

## 当前状态：JS 侧已有界面入口

agentxx 的 JS 插件通过 `agentxx_javascript_engine` 的 `interpreter.js` 能力桥接，接口有
**工具 / 回调 / 事件 / 会话资源 / 定时器 / 界面内容**，具体见引擎里的 `registerTool` / `onHook` /
`subscribe` / `addSkillDir` / `registerUiItem` / `registerUiContent` 等。

界面只有一条路：**声明项 + 内容**。旧的状态栏项 / 面板 / Info 段落成员在 `agentxx.client.ui`
v5 里已删除，kit 侧对应的包装也一起删了：

| 全局 | 作用 |
|---|---|
| `registerUiItem(spec)` / `unregisterUiItem(id)` | 声明项：`{id, slot, data, order}`，`slot` 形如 `agentxx.client.status` / `agentxx.client.panel` / `agentxx.client.info` / `agentxx.client.tool`；标题在内容上 |
| `registerUiContent(spec)` / `unregisterUiContent(id)` | 内容：`{slot, id, title, depict, order, deps, routes, generate}`，`generate(values)` 返回一棵块树 |
| `pushUiContent(id, doc)` | 推一份现成的文档，状态由回调或网络更新时使用 |
| `updateUiSlot(slot)` | 让主程序按当前变量重新生成该插槽的内容 |
| `openOverlay(spec)` / `closeOverlay()` / `showToast(text, level)` | 浮层与提示 |

这份 kit 生成的组件描述与 C++ 侧来自同一份定义：同一个生成器、同一套组件表，不会分叉；
插件内容直接用：

```js
// plugin.js
const kit = pluginxx.ui.kit;

// 不传 env：产出中立描述，由客户端渲染前自己适配，这是默认做法
const row = kit.listRow({ title: '切歌次数', trailing: '3' });

// 传 env：入参是客户端能力摘要，kit 挑更合适的变体；能力摘要见客户端状态快照的 ui 段
const items = [
  kit.title({ text: '系统' }),
  kit.toolCallRow({ name: 'grep', depict: '在 src 下搜索 TODO', status: '完成', statusColor: 'success' }),
  kit.diagramBlock({ mermaid: 'stateDiagram-v2\n  [*] --> A' }),
];
```

## 加载方式：JS 引擎一个插件一个脚本

`interpreter.js` 能力**每个插件只装一个脚本、各自一个 JS 上下文**，所以 kit 不能当第二个
脚本单独加载 —— 把它放在插件脚本之前即可：

1. **构建期拼接**，推荐做法：插件自己的 `CMakeLists.txt` 用 `add_custom_command` 把
   `agentxx_ui_kit.js` 与 `plugin.js` 按顺序拼成一个发布用的脚本；
2. **粘贴**：直接把 `agentxx_ui_kit.js` 的内容放在 `plugin.js` 开头。脚本顶层是
   `(function (global) { … })(globalThis)`，不注册任何工具/回调。

## 纪律

- kit 只加载、不含逻辑；组件字段与适配规则见描述层生成的 `docs/ui-schema.md`；
- 尺寸只有一个单位 u，GUI 1u = 1 逻辑像素，终端客户端按自己的能力换算；
- 新增组件 / 改留白要改 `agent/schema/agentxx-ui-kit.def.json`，重新生成后把生成物一起提交。
