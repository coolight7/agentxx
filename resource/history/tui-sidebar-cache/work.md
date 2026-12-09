# 工作记录: TUI 侧边栏卡顿 + 插件 tab 切换

## 改动

### 1. 切换按钮行为 (插件 tab 再点关闭)

- `agent/client/src/io/tui/components/sidebar.cpp`
  `handleListMouse` 的动态 tab 分支补上"已激活则取消激活": `activeTab_ = -1`,
  按钮保留在 tabs 列表里 (与常驻标签 Info/Logs 完全一致)。
- `agent/client/include/agentxx-client/io/tui/components/sidebar.h`
  类注释同步 (常驻标签与动态 tab 行为一致)。

### 2. 插件内容渲染缓存

- 新增 `agent/client/include/agentxx-client/io/tui/content_cache.h` +
  `agent/client/src/io/tui/content_cache.cpp`
  - `UiContentKey`: 内容版本 / 可用宽度 / 表单状态版本 / 界面版本 / 注册表快照
  - `UiContentRender`: 子项 (`ScrollItem`) + markdown 渲染器 (与元素同寿命)
  - `UiContentCache::get/find/erase/clear/buildCount`
- `agent/client/src/io/tui/agent_tui.cpp`
  - 新增 `pluginContentRender(content, width, registry)`: 面板与 Info 段落的唯一渲染入口;
    命中缓存时直接返回上次的子项, 重建时才 `formFor` + `renderItems` +
    `reportRegionSize`。
  - `renderPluginPanel` 改为走该入口 (返回子项的一份拷贝, 元素指针不变)。
  - `removePluginPanelTab` 一并丢弃该面板的缓存。
  - `handleSidebarRegionClick` (折叠展开)、`refreshLanguage`、`openSettings` 的
    `onThemeChange` 推进 `uiContentVersion_`。
  - 删除帧循环里的 `sidebarMdBuilders_` 轮换 (渲染器改由缓存项持有)。
- `agent/client/src/io/tui/tui_sidebar_content.cpp`
  - `renderInfoSidebar` 的插件段落改走 `pluginContentRender`; 删除已无用的
    `appendPluginItems`。
- `agent/client/include/agentxx-client/io/tui/agent_tui.h`
  - 新增 `UiContentCache uiContentCache_` / `uint64_t uiContentVersion_` /
    `pluginContentRender` / `touchUiContentVersion`, 删除 `sidebarMdBuilders_`。

### 3. 加载动画改为绘制阶段取帧

- `agent/client/src/io/tui/ui_components.cpp`
  - 新增 `SpinnerGlyphNode` (1 格宽自绘节点, `Render` 时按墙上时间取帧) 与
    `spinnerGlyph()`; `Spinner` 与 `Collapse.loading` 的动画帧改用它。
  - 否则缓存复用元素后动画会定格在建元素那一刻的帧上。

### 4. 测试

- `agent/test/client/test_tui_sidebar.cpp`: 新增场景 5b (动态 tab 再点取消激活 →
  再点重新展开, 按钮始终在列表里)。
- `agent/test/client/test_tui_widget.cpp`: 新增 `test_panel_content_render_cache`
  (连续渲染元素指针相同; 插件推送新内容后重建且新内容上屏; 重建后再次复用)。
- `agent/test/client/test_tui_ui_items.cpp`:
  - 加载动画场景补 "同一个元素隔一帧再绘会换字" (证明取帧在绘制阶段)。
  - 新增 `UiContentCache` 场景 (同键复用、五类输入各自触发重建、不同内容互不影响、
    `erase` 后重建)。

### 5. 文档

- `docs/zh-cn/design/tui.md`: §2.6 补渲染缓存与绘制期取帧; §3.3.3 新增缓存键表格与
  生命周期说明; §4 回归表补两行 (tab 切换、每帧重建导致的卡顿)。

## 验证

构建: `agent/script/windows_debug_build.bat` (debug + ASan), 成功。

测试 (全部通过):

| 模块 | 结果 |
|---|---|
| `tui_sidebar` | 45 |
| `tui_widget` | 217 (含新增 `test_panel_content_render_cache`) |
| `tui_ui_items` | 318 (含新增缓存场景与"同一个元素再绘会换帧") |
| `tui_form` | 83 |
| `tui_scroll` | 1061 |
| `tui_settings` | 562 |
| `tui_stream` | 193 |
| `tui_interrupt` | 303 |
| `tui_lazy_view` | 3851 |
| `tui_model` | 160 |
| `tui_context_overlay` | 98 |
| `tui_tool_header` | 179 |
| `tui_surface` | 839 |
| `tui_theme` | 22 |
| `boundaries` | 22 |

`client_plugins` 有 6 条失败 (`tavPanel()` 里 "内存: 常驻 ..." / `"id":"model:qwen-local"` 等断言),
与本改动无关: 这些断言读的是插件生成的 JSON, 而当前 `agentxx_ggml_tav` 源码已改成
`tav_panel_source.cpp` 的新结构 (源码里根本没有这些文案), 属插件与测试期望的既有不一致;
本次改动没有触碰插件代码与 `client_plugin_ui_content.cpp`。

### 实测对比 (120 行的合成面板, debug + ASan, 空闲机器 ~14% CPU)

| 情形 | 单次 `renderPluginPanel` |
|---|---|
| 命中缓存 (内容与输入不变) | **0.93 ms** |
| 每帧重建 (旧行为: 解析 + 建元素 + 转子项) | **~1.3 s** (解析 307 / 建元素 982) |

debug + ASan 会放大绝对耗时, 但比例说明问题: 旧实现每帧的开销与整份内容成正比, 面板
越大越卡; 缓存后每帧只剩"拷一份子项" (120 行约 0.6 ms) + 视口内子项的布局与绘制。
另外 `Scrollable` 的高度缓存也随之有效 (元素指针不变), 不再每帧重新测量整份内容
(这部分不计入上表, 是旧实现额外的开销)。

测量代码是临时的, 完成后已删除 (仅保留 `test_panel_content_render_cache` 的元素复用断言)。

## 备注

- 展开状态 (折叠分组) 的唯一修改点是 `handleSidebarRegionClick`, 已在那里推进界面版本;
  `collapseStates_` 的注释写明了"翻转后必须调用 `touchUiContentVersion()`"。
- 缓存项持有元素与 markdown 渲染器, 面板 tab 关闭 (`removePluginPanelTab`) 时一并释放;
  Info 段落被移除后缓存项留在表里 (体积小, 进程退出回收), 重复打开不会重建。
- 未改 `renderLogWindow` (它已按行缓存元素, 每帧只拷贝 512 行以内的子项)。
