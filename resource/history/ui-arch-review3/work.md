# 插件界面架构复查 3：实施记录

## 状态

- 已完成：R4、R3、R2、R1、R5。
- 已全量验证并提交（见下方“验证汇总”与“提交”）。

## 验证汇总

- agentxx 全量 `agentxx_test --log-level warn`：`passed=45357 failed=0`。
  中途两次在后台同时跑构建时的全量出现过与本次改动无关的计时用例失败
  （`client_plugins` 最短间隔用例、`input_delivery` 注入请求用例），机器空闲时单独重跑
  两个模块都通过（1181 / 140 项）。
- agentxx `build_plugins.ps1` 全部插件重编成功；`client_plugins` / `plugin_sdk` /
  `boundaries` / `ui_*` / `tui_ui_items` / `plugin_runtime` / `plugin_bridge` 均零失败。
- musicxx 包：`musicxx_pluginxx_test` 381 项全过；`musicxx_extern_plugin_test` 573 项 1 失败
  （改动前就存在的 `切换后设置页显示的速率随之变化`）；`flutter test test/ui_model_test.dart` 7 项全过。
- musicxx 应用：`flutter test test/modules/extern_plugin_test.dart` 176 项 1 失败
  （改动前就存在的 `ExternPluginPlatform_c（平台能力）…` 文案断言），新增的单条事件用例通过。
- 提交：
  - cxx_pluginxx `f72d779`（内容快照规范名 + 注册规则下沉）；
  - agentxx `e46ac7b9`（子模块）、`f12f3ed3`（代码与文档），以及本次记录提交；
  - musicxx 包 `214fb1f`；musicxx 应用 `7da42105`。

## 改动记录

### R4 删掉只剩转发的 `ExternPluginUiParse_c`（musicxx 应用）

- `lib/plugin/externPlugin/ui/ExternPluginUiPipeline.dart`：新增顶层
  `ensureMusicxxUiBlocks()`（幂等，内部 `installMusicxxUiBlocks()`），`create()` 的
  `normalize` 改调它。
- 删除 `lib/plugin/externPlugin/ui/ExternPluginUiParse.dart`。
- `ExternPluginStore.dart`（import + `initDo`）、`ui/ExternPluginUiCaps.dart`（import +
  `adapt()` 改用包内 `installMusicxxUiBlocks()`，避免与管线互相 import）。
- `test/modules/extern_plugin_test.dart`：用例组改用 `ensureMusicxxUiBlocks()` +
  `normalizeContentPayload` / `isContentDocument` / `parseDocument`；包内
  `test/flutter_test_config.dart` 注释改名。
- 验证：`flutter test test/modules/extern_plugin_test.dart` 只余既有失败
  `ExternPluginPlatform_c（平台能力）不可用原因…`。

### R3 内容 JSON 只写规范名（JS 侧不动）

- `cxx_pluginxx/src/ui_content.cpp`：抽出 `contentItemJson()`，一条内容只写
  `id` / `short` / `plugin` / `slot` / `title?` / `subtitle?` / `routes?` / `order` /
  `minIntervalMs` / `inputs` / `rev`；新增 `UiRegistry::contentJson(fullId)`（R5 单条事件用）。
  头文件注释同步。
- musicxx `lib/src/ui.dart`：`MusicxxPluginUIContent.fromJson` 只认规范名，删 `depict` /
  `deps` / `short` 三个旧名 getter。
- musicxx `src/tests/test_host.cpp`：内容快照断言 `"depict"` → `"subtitle"`。
- 包内 `test/ui_model_test.dart`：示例 JSON 去掉旧名，断言同步。
- `src/host/js/js_engine.cpp` 未改（JS 侧仍两种名字）。
- 验证：agentxx `client_plugins` 1181 项通过；musicxx `flutter test test/ui_model_test.dart`
  7 项通过；`musicxx_pluginxx_test` 381 项通过；`musicxx_extern_plugin_test` 572 项 1 失败
  （既有失败 `切换后设置页显示的速率随之变化`）。

### R2 注册校验与覆盖注册规则下沉

- `cxx_pluginxx/include/pluginxx/host/ui_content.h` + `src/ui_content.cpp` 新增：
  `parseContentStringList`（空文本 / null = 空列表，其余必须是字符串数组）、
  `applyContentSpec`（校验 deps / routes、规范化后写入字段、只保留生成函数与它的参数，
  不存借用视图）、`inheritContentResult`（覆盖注册沿用 `seq` / `rev` / 上一次结果）。
- agentxx `client_plugin_ui_content.cpp` `registerUiContent`：改用 `applyContentSpec` +
  `inheritContentResult`，广播未声明的告警保留；覆盖注册从"原地改字段"改为"替换记录"。
- musicxx `musicxx_host_ui.cpp` `registerUiContent`：改用同一对入口；`validDependency`
  前缀检查保留；删掉手写的 deps / routes 校验与字段拷贝。
- 验证：见 R3 的构建与测试结果（同一批构建覆盖）。

### R1 合并 agentxx 声明式 UI 接口表

- `client_plugin_api.h`：新增 `AGENTXX_IFACE_UI` / `_VERSION` / `_MIN_VERSION` /
  `_BASELINE_SIZE` 与 `typedef PluginxxUiIface AgentxxUiIface`（IID = `PLUGINXX_IFACE_UI`
  → `agentxx.ui`）；`AgentxxClientUiIface` 删掉 11 个声明式成员，版本 5 → 6，只剩命令 /
  toast / 工具装饰 / 动作 / overlay。
- `client_plugin_manager.cpp`：新增 `sharedUiIface()`（函数内静态 `PluginxxUiIface`，
  11 个成员复用原包装 + 新 `xx_cnotify` 落 toast）、`xx_cquery_interface` 增
  `PLUGINXX_IFACE_UI` 分支、`xx_cnotify`（收 `{text, level}` 或纯文本）；包装的日志 /
  错误标签改用共享表成员名（`ui.register_entry` 一类）。`clientUiIface()` 只剩 8 个成员。
- `client_plugin_manager.h`：`kInterfaceTableCount = 10 + 7`。
- `plugin_iface_meta.h`：注明共享表 `IfaceMeta<PluginxxUiIface>` 在 `pluginxx/api/iface_meta.h`。
- `client_plugin_kit.h`：`ClientIfaces::ui` 改指共享表、新增 `clientUi`；`clientSubmitContentAsync`
  与 `clientPushContent` / `clientRefreshContent` / `Content` 改共享成员名；
  `showToast` / `showOverlay` / `setToolDecor` / `clearToolDecor` 与命令 / 动作入口改 `clientUi`。
- 插件：`agentxx_javascript_engine`（成员改名 + `clientUi`，捕获的指针按用途分开）、
  `agentxx_planning` / `agentxx_chatbot` / `agentxx_ggml` / `agentxx_system_monitor` /
  `example_plugin`（`ctx.iface.ui` → `clientUi`）；`agentxx_codegraph` 本来就查 client 表。
- `plugin_interfaces.h`：新增 `ClientDeclarativeUi = PLUGINXX_IFACE_UI`；TUI 适配器的
  `supportedInterfaces()` 增这一项（CLI 不支持声明式界面，不加）。
- 测试：`test_plugin_sdk.cpp` 新增 `g_fakeUi`（共享表）并从伪 client 表删 11 个成员、
  分发 `PLUGINXX_IFACE_UI`、legacy 也返回空；`test_client_plugins.cpp` 的助手类型 / 成员名 /
  查询 IID 改共享表，`ClientIfaces::query(...).ui` → `.clientUi`；
  `test_client_start_fail.cpp` 两个表分别查；`test_boundaries.cpp` 成员清单裁到 8 项、
  client 数量期望 16 → 17、规则注释更新。
- 文档：`docs/zh-cn/design/plugins.md`（数量、`agentxx.ui` 表行、`agentxx_client_ui` v6、
  §9.6 表成员、能力协商条目）、`docs/zh-cn/design/index.md`（17 张 client）、
  `docs/zh-cn/design/tui.md`（§2.6 注册入口）、`docs/zh-cn/design/ui-layer.md` 与
  `docs/en/design/ui-layer.md`（`push_content`）、`docs/en/design/plugins.md`（表清单）、
  `AGENTS.md` §3.3 数量与清单。
- 验证：`agentxx_test`：`boundaries` 22、`client_plugins` 1181、`plugin_sdk` 143、
  `ui_snapshot` 22、`ui_capabilities` 44、`ui_items` 117、`ui_kit` 165、`plugin_runtime` 844、
  `plugin_bridge` 72、`tui_ui_items` 334 全过；`build_plugins.ps1` 全部插件重编成功。

### R5 内容事件单条推送（musicxx 包 + 应用）

- 宿主 `musicxx_host_ui.cpp`：`registerUiContent` 推 `{action:"register", id, item}`；
  `unregisterUiContent` 推 `{action:"unregister", id, itemId}`；`detachUiEntries` 在摘除前
  收集内容 id，推 `{action:"detach", id, removed:[…]}`；`uiContentsJson` 整表 RPC 保留。
- 文档与绑定：`src/include/musicxx_extern_plugin_api.h` 注释 + ffigen 重新生成
  `lib/src/bindings_generated.dart`；`lib/src/events.dart`、`lib/src/manager.dart`、
  `docs/plugin-ui.md` 同步。
- Dart 传输层 `MusicxxUiContentTransport.dart`：`_onContentsChanged` 按 `action` 分派
  （`register` → `_applyRegistered`，`unregister` → `_applyUnregistered`，`detach` →
  逐条注销，未知形状退回 `syncAll()`）；删掉整批复原拼接与 `_withSeq`；新增 `_nextSeq`
  与 `_seqFor`（覆盖注册沿用旧号，新内容取下一个号）；`syncContents` 用 `_seqFor`。
- 测试：`src/tests/test_host.cpp` 增单条形状断言；`test/modules/extern_plugin_test.dart`
  新增"内容变化事件一条一条来：注册 / 注销 / 摘除"用例。
- 验证：`musicxx_extern_plugin_test` 573 项 1 失败（既有失败 `切换后设置页显示的速率随之变化`）；
  `flutter test test/modules/extern_plugin_test.dart` 176 项 1 失败（既有失败
  `ExternPluginPlatform_c（平台能力）…`）；`flutter analyze` 改动文件无新问题。
