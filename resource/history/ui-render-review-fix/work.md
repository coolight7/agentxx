# 实施记录

## 进度

- [x] 记录：建任务目录与计划（2026-12-16）
- [x] 第一步：agentxx 宿主与作用域（2026-12-16）
- [x] 第二步：musicxx 宿主（2026-12-16）
- [x] 第三步：musicxx 应用（Dart）（2026-12-16）
- [x] 第四步：文档（2026-12-16）
- [x] 第五步：验证与提交（2026-12-16）

## 第一步：agentxx 宿主与作用域

- `agent/lib/include/agentxx/plugin/client_plugin_manager.h`
  - 新增 `renderScopeOfContent` / `contentBaseScope` 声明与 `ContentScopeCache`、`uiContentScopes_`。
  - `UiSlotStream` 注释改明：最后一份激活撤下后状态留着，版本号按位置单调。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`
  - `deactivateUiSlotOnIo`：`active` 归零时不再 `erase` 整条 `UiSlotStream`，改为清
    `listener` / `items` 并把 `active` 留在 0（版本号保留）；摘监听、清待推集合照旧。
  - 新增 `mergeParentScopeValues`（匿名命名空间）、`contentBaseScope`（按内容缓存：内容信息与
    `lastData` 没变就复用，不每次解析 data）、`renderScopeOfContent`（内容作用域 +
    `activeScope(slot)` 的 args、摊平父链后的 values，内容自己的 values 最后覆盖）。
  - `uiHost()` 的 `options.renderScopeOf` 改调 `renderScopeOfContent`。
  - `publishUiContentSnapshot()` 清 `uiContentViewCache_` 时一起清 `uiContentScopes_`。
- `agent/test/plugin/test_client_plugins.cpp`：新增 35d 用例（作用域进文档、`update_scope`
  改文档、取消最后一个句柄后再激活同一槽位版本号接着涨）。
- 验证：`windows_debug_build.bat --quick lib test` 成功；`agentxx_test --log-level warn client_plugins`
  `passed=1265 failed=0`（原 1245，新增 20 条断言）。

## 第二步：musicxx 宿主

- `src/host/musicxx_host.h`：`uiSlotListeners_` / `UiSlotFeedState` 注释。
- `src/host/musicxx_host_ui.cpp`
  - `activateUiSlot`：监听改到激活有效之后再挂（无效句柄不再留监听）。
  - `deactivateUiSlot`：最后一份激活撤下时清 `feed.items`、摘监听，不再 `uiSlotFeed_.erase`
    （版本号保留）。
- `src/tests/test_host.cpp`：槽位激活段末尾加「取消后再次激活同一槽位，版本号接着涨」。
- 验证：`tools/build_native.ps1 -Config Debug -WithTests` 成功；
  `musicxx_extern_plugin_test.exe ./plugins` `checks=600 failed=0`；
  `musicxx_pluginxx_test.exe` `checks=381 failed=0`。

## 第三步：musicxx 应用（Dart）

- 新增 `lib/plugin/externPlugin/HostPluginUiPort.dart`：`HostPluginUiPort` 抽象与
  `RuntimeHostPluginUiPort`（每次调用现取运行时）。
- `lib/plugin/externPlugin/HostPluginUiContentSource.dart`
  - 构造改为建 `RuntimeHostPluginUiPort`；新增 `HostPluginUiContentSource.withPort` 给单测。
  - 修版本：`_release` 不再清 `_slotVersion`，最后一个句柄释放时清 `_itemsBySlot[slot]`。
  - 修重启：`reset()` 把还挂着的句柄 `hostHandle` 清零、`valid = true`、完成 `ready`，记
    `_needReactivate`；`syncAll()` 成功后按嵌套深度重新激活（`_reactivateHandles`）；
    首次激活与重新激活共用 `_activateHandle`。
  - 修嵌套：`_release` 同时把 `valid` 置 false；`_activateHandle` 在父句柄已释放 / 无效时
    把子激活置无效、不再发激活请求。
  - 优化：`documentOf` 对 `documentVersion == 0` 的条目按 json 对象同一性缓存、没有内容时清
    缓存；`_onContentResult` 的调试日志按 `ExternPluginDebugMode_c.enabled` 短路；
    `candidatesOf` 用 `_contentsBySlot` 索引；`_notifySlots` 把多槽位通知合成一次 `onChanged`。
- `test/modules/extern_plugin_test.dart`：新增「内容来源：激活状态机（假宿主端口）」5 个用例
  （释放后版本保留、旧快照只补缺、重启后重新激活、父句柄释放后的子激活、`documentOf` 缓存）
  与假端口 `_FakeHostPluginUiPort`。
- 验证：`dart analyze`（改动文件）无新问题；`flutter test test/modules/extern_plugin_test.dart`
  182 条全部通过；其余 6 个插件界面测试模块 184 条全部通过。

## 第四步：文档

- `docs/zh-cn/design/ffi.md` / `docs/en/design/ffi.md` §4.13：`slotVersion` 按插槽单调
  （重启后从 1 开始）；`activate` / `update_scope` 的 `args` / `values` 在求值后的文档里也
  读得到。
- `docs/zh-cn/design/ui-layer.md` / `docs/en/design/ui-layer.md` §12.6：补作用域进文档与
  版本号单调的说明。

## 第五步：验证与提交

- agentxx：`windows_debug_build.bat --quick lib test`；`client_plugins` 1265、`ffi_c_api` 625、
  `boundaries` 22 通过；全量 `agentxx_test --log-level warn` `passed=45515 failed=0`。
  （之前一次全量运行出现过 5 条失败但日志没留下来；重跑全量一次通过，总数比改动前
  45495 多 20 条，就是 35d 新增的断言。）
- boundaries 报的用词问题：ui 内容的 5 处注释改成「插槽 / 主程序」；
  cxx_pluginxx_ui 子模块文档里上一任务留下的 3 处（「东西」「槽位」）也在子模块修了。
- musicxx 宿主：`tools/build_native.ps1 -Config Debug -WithTests`；
  `musicxx_extern_plugin_test.exe ./plugins` `checks=600 failed=0`；`musicxx_pluginxx_test.exe`
  `checks=381 failed=0`。
- mymusic：`dart analyze`（改动文件）无新问题；`flutter test test/modules/extern_plugin_test.dart`
  182 条全过；其余 6 个插件界面测试模块 184 条全过。
- `git ls-files --eol` 改过的文件都是 `w/lf`。

## 遗留事项

- 问题 4（同一插槽多个挂载点、不同作用域只有一份文档）按约定没做。
- 优化（f）只做了「内容基础作用域按内容缓存」，没有把快照求值限制到已激活插槽：那样会改变
  `snapshot` / `_content` 对未激活内容返回的 `json`（现在是求值后的文本）。
