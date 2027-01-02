# TUI 侧边栏卡顿 + 插件 tab 切换修复

## 基准

- 日期：2026-12-09
- 提交：`8e7516dd`
- 难度：B
- 分类：优化

- 需求:
```md
请排查 tui 中侧边栏的性能，尤其是插件注册的侧边栏，打开后经常能明显感觉到界面卡顿；
另外请修复插件注册的侧边栏切换按钮，行为应该跟内置的保持一致，目前插件注册的侧边栏
切换按钮只有点击展开侧边栏内容，再点击不会关闭
```

## 根因

1. **切换按钮**: `SidebarComponent::handleListMouse` 只给常驻标签 (Info/Logs) 写了
   "已激活再点一次取消激活"; 动态 tab (插件面板) 分支只有 `activeTab_ = idx`。
2. **卡顿**: 面板内容每帧都重建。`Scrollable` 每帧调用渲染回调, 旧实现每帧
   `parseBlocks` + `formFor` + `renderItems`, 元素指针随之每帧都变 —— `Scrollable`
   的高度缓存因此全部失效, 每帧重新测量**整份**内容 (与视口大小无关)。
   流式输出 / 加载动画 / 插件定时刷新时每秒几十帧, 面板一打开就明显卡顿。
   Info 侧边栏的插件段落同理 (Info 是默认打开的常驻 tab)。
3. 顺带: `Spinner` / `Collapse.loading` 在建元素时取帧, 元素一旦跨帧复用动画就定格,
   所以缓存前必须先把取帧挪到绘制阶段。

## 做法

- 新增 `UiContentCache` (`content_cache.h`): 按内容 (插槽 + 内容 id) 缓存渲染产物
  (子项元素 + markdown 渲染器)。键 = 内容版本 `rev` / 可用宽度 / 表单状态版本
  `UiFormState::version` / 界面版本 / 注册表快照指针。
- `TUIClientAgentIO::pluginContentRender` 成为面板与 Info 段落的唯一渲染入口:
  键命中直接返回上次的子项 (不解析、不建元素), 变化时才走 `formFor` + `renderItems`
  + `reportRegionSize`。
- `uiContentVersion_` 在主题切换、界面语言切换、折叠展开状态变化时 +1。
- 新增 `SpinnerGlyphNode` (绘制阶段按墙上时间取帧), `Spinner` 与 `Collapse.loading`
  改用它; 缓存元素里的动画继续转。
- 动态 tab 点击: 已激活再点一次 `activeTab_ = -1` (与常驻标签一致), 按钮保留。
- 删除按帧轮换的 `sidebarMdBuilders_` (渲染器改由缓存项持有)。

## 结论

- 缓存命中时每帧只拷一份子项列表 (元素指针不变), `Scrollable` 的高度缓存保持有效,
  每帧成本与视口大小相关而不是与整份内容相关。
- 实测 (120 行合成面板, debug + ASan): 命中缓存 0.93 ms/帧, 每帧重建时约 1.3 s/帧
  (解析 307 ms + 建元素 982 ms); 调试构建放大了绝对值, 但量级差异说明问题。
  明细见 `work.md`。
- 切换按钮与内置 Info/Logs 行为一致: 已激活再点关闭内容区, 再点重新展开。
- 测试: `tui_sidebar` 45 / `tui_widget` 217 / `tui_ui_items` 318 / `tui_form` 83 /
  `tui_scroll` 1061 / `tui_settings` 562 / `tui_stream` 193 / `tui_interrupt` 303 /
  `tui_lazy_view` 3851 / `tui_model` 160 / `tui_context_overlay` 98 /
  `tui_tool_header` 179 / `tui_surface` 839 / `tui_theme` 22 / `boundaries` 22 全部通过。
  `client_plugins` 的 6 条失败是插件面板文案与当前 ggml_tav 源码不一致的既有问题,
  与本次改动无关 (见 `work.md`)。
- 已知取舍: Info 段落的缓存项在被移除后仍留在表里 (体积小, 进程退出回收), 面板 tab
  关闭时会随 `removePluginPanelTab` 释放。

## 涉及文件

- 新增: `agent/client/include/agentxx-client/io/tui/content_cache.h`、
  `agent/client/src/io/tui/content_cache.cpp`
- 修改: `agent/client/include/agentxx-client/io/tui/agent_tui.h`、
  `agent/client/include/agentxx-client/io/tui/components/sidebar.h`、
  `agent/client/src/io/tui/agent_tui.cpp`、
  `agent/client/src/io/tui/components/sidebar.cpp`、
  `agent/client/src/io/tui/tui_sidebar_content.cpp`、
  `agent/client/src/io/tui/ui_components.cpp`
- 测试: `agent/test/client/test_tui_sidebar.cpp`、`test_tui_widget.cpp`、
  `test_tui_ui_items.cpp`
- 文档: `docs/zh-cn/design/tui.md` (§2.6 / §3.3.3 / §4)
