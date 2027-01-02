# 插件界面渲染检查后的修复

## 基准

- 日期：2026-12-16
- 提交：`69c2df5f`
- 难度：C
- 分类：bug 修复

## 目标

- 修掉上一轮检查发现的三个问题：槽位版本号归零后的竞态、宿主重启后挂载点不重新激活、
  FFI 内容通道里 `activate` / `update_scope` 的 `args` / `values` 不进文档求值。
- 修掉嵌套子激活在父句柄已释放时当顶层激活的问题。
- 顺带做几项不改变行为的优化（条目缓存清理、候选索引、通知合并、作用域缓存等）。
- 补上对应的测试。

## 状态

- 已完成

## 范围

- 涉及：
  - agentxx：`client_plugin_ui_content.cpp`、`client_plugin_manager.h`、`test_client_plugins.cpp`、
    `ffi.md`、`ui-layer.md`；
  - musicxx 宿主：`musicxx_host_ui.cpp`、`musicxx_host.h`、`src/tests/test_host.cpp`；
  - musicxx 应用：`HostPluginUiContentSource.dart`、`ExternPluginStore.dart`（如需要）、
    `test/modules/extern_plugin_test.dart`。
- 不做：同一槽位多个挂载点、不同作用域只有一份文档（问题 4，已约定暂缓）；
  不改 `cxx_pluginxx_ui` 的公开接口。

## 关键决策

- 槽位版本号改为按槽位单调：宿主释放最后一个句柄时只清条目基准，不清版本；
  Dart 侧释放时不清 `_slotVersion`，只清这张槽位的条目缓存。
- 宿主重启由内容来源自己处理：`reset()` 把现有句柄作废（不向新宿主发 deactivate），
  下一次 `syncAll()` 按原参数重新激活（父句柄先于子句柄）。视图不需要知道重启这件事。
- agentxx 的内容渲染作用域改成「内容自己的信息 + 这个槽位当前激活作用域的 args 与
  摊平后的 values」；`renderScopeOf` 的结果按内容缓存，内容信息或数据没变就复用。
- Dart 状态机的测试通过一个可注入的宿主端口做（生产实现仍每次现取运行时）。

## 结论

- 三个 bug 与嵌套激活的边界问题已修：宿主侧的插槽版本号按插槽单调（agentxx / musicxx 两边）；
  Dart 内容来源在宿主重启后自己重新激活还挂着的句柄（旧句柄号不再发给新宿主）；agentxx 的
  内容文档带上激活作用域的 args 与 values；父句柄已释放时子激活置无效。
- 顺带做了几项优化（条目释放即清、`documentOf` 缓存补全、调试日志短路、候选索引、
  通知合并、内容基础作用域缓存），并补了 C++（两边宿主）与 Dart 的测试。
- 验证：agentxx `client_plugins` 1265、`ffi_c_api` 625、`boundaries` 22 通过，全量
  `agentxx_test` passed=45515 failed=0；musicxx 宿主 `musicxx_extern_plugin_test` 600、
  `musicxx_pluginxx_test` 381 通过；mymusic `extern_plugin_test.dart` 182 与其余 6 个
  插件界面测试模块 184 通过。
- 遗留：问题 4（同插槽多挂载点不同作用域只有一份文档）未做；快照只对激活位置求值没改
  （会改变 `snapshot` / `_content` 对未激活内容返回的 `json`）。
