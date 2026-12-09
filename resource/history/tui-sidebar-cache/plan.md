# TUI 侧边栏卡顿排查 + 插件 tab 切换修复

- 难度: B
- 类型: 性能修复 + 交互修复
- 时间: 2026-12-09
- 需求:
```md
请排查 tui 中侧边栏的性能，尤其是插件注册的侧边栏，打开后经常能明显感觉到界面卡顿；
另外请修复插件注册的侧边栏切换按钮，行为应该跟内置的保持一致，目前插件注册的侧边栏
切换按钮只有点击展开侧边栏内容，再点击不会关闭
```

## 现状调查

### 1. 插件 tab 再点不关闭

`SidebarComponent::handleListMouse` (`agent/client/src/io/tui/components/sidebar.cpp`):

- 常驻标签 (Info/Logs): 已激活再点一次走 `activeTab_ = -1` (取消激活)
- 动态 tab (插件面板): 只有 `activeTab_ = idx`, 没有"已激活则取消"分支

### 2. 打开插件面板后每帧都在重建整份内容

帧循环 (UI 线程) 每帧调用 `sidebar_->Render()` →
`Scrollable::OnRender()` → 渲染回调 → `TUIClientAgentIO::renderPluginPanel()`。
旧实现里这条路径每帧都做:

1. `pluginxx::ui::parseBlocks(content->parsed)`: 把整份描述 JSON 转成组件项
2. `formFor(...)`: `initFormState` + `collectControlIds` (每次分配一组控件 id)
3. `renderItems(...)`: 为整份内容建元素 (几十到几百行)
4. `Scrollable::ListView::SetBox` 的 Pass 1: 元素指针每帧都变 (新元素), 高度缓存
   全部失效 → 每帧重新测量**全部**子项 (`layoutAndMeasure`), 再加 Pass 2 可见项定位

也就是说: 每帧开销 ∝ 整份面板内容, 而不是 ∝ 视口大小。界面在流式输出、加载动画
(90ms 一帧)、插件定时刷新时每秒要重绘几十帧, 面板一打开每一帧都被整份内容拖住,
手感就是"明显卡顿"。

Info 侧边栏同理: `renderInfoSidebar` 每帧对每个插件 Info 段落重复 1~3 (即使 Info
是默认打开的常驻 tab, 面板没开也有这份开销)。

### 3. 加载动画在建元素时取帧

`ui_components.cpp` 的 `Spinner` 与 `Collapse.loading` 用 `text(tuiSpinnerFrame())`
在建元素时取帧。元素一旦跨帧复用 (缓存), 动画就会定格 —— 这是"能不能缓存"的前置
条件, 必须先把取帧挪到绘制阶段。

## 做法

- **缓存** (新增 `agent/client/include/agentxx-client/io/tui/content_cache.h`):
  `UiContentCache` 按内容 (插槽 + 内容 id) 缓存一次渲染的产物 (子项元素 + markdown
  渲染器)。键 `UiContentKey` = 内容版本 (`ClientUiContentView::rev`) / 可用宽度 /
  表单状态版本 (`UiFormState::version`) / 界面版本 / 注册表快照指针。
- **唯一入口**: `TUIClientAgentIO::pluginContentRender(content, width, registry)`,
  面板 (`renderPluginPanel`) 与 Info 段落 (`renderInfoSidebar`) 都走它; 命中时只把
  子项列表拷一份出去 (元素指针不变)。
- **界面版本**: `uiContentVersion_` 在主题切换、界面语言切换、折叠展开状态变化时
  +1 (这三类输入会让渲染结果变化, 但内容版本与表单版本都不变)。
- **加载动画**: 新增 `SpinnerGlyphNode` (绘制阶段按墙上时间取帧), `Spinner` 与
  `Collapse.loading` 的标记改用它; 缓存元素里的动画继续转。
- **切换按钮**: 动态 tab 与常驻标签一致 —— 已激活再点一次 `activeTab_ = -1`,
  按钮保留在列表里, 再点一次重新展开。
- 顺带: `sidebarMdBuilders_` (按帧轮换的 markdown 渲染器容器) 不再需要, 渲染器改由
  缓存项持有 (与元素同寿命), 帧循环里的轮换逻辑一并删掉。

## 涉及文件

- `agent/client/include/agentxx-client/io/tui/content_cache.h` (新增)、
  `agent/client/src/io/tui/content_cache.cpp` (新增)
- `agent/client/include/agentxx-client/io/tui/agent_tui.h`、
  `agent/client/src/io/tui/agent_tui.cpp`、`agent/client/src/io/tui/tui_sidebar_content.cpp`
- `agent/client/include/agentxx-client/io/tui/components/sidebar.h`、
  `agent/client/src/io/tui/components/sidebar.cpp`
- `agent/client/src/io/tui/ui_components.cpp` (SpinnerGlyphNode)
- 测试: `agent/test/client/test_tui_sidebar.cpp`、`test_tui_widget.cpp`、
  `test_tui_ui_items.cpp`
- 文档: `docs/zh-cn/design/tui.md`
