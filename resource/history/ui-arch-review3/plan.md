# 插件界面架构复查 3：实施计划（R1–R5）

## 1. 目标与范围

按 `index.md` 第一节实施 R1–R5（R6 明确不做、R7 属新设计工作、运行时统一暂不做）：

| 项 | 内容 | 涉及工程 |
|---|---|---|
| R1 | agentxx 的声明式 UI 接口表与共享 `PluginxxUiIface` 合并 | agentxx |
| R2 | 内容注册校验与"覆盖注册"规则下沉到 `pluginxx::host` | cxx_pluginxx、agentxx、musicxx 包 |
| R3 | 宿主到 Dart 的内容 JSON 只写规范名（JS 侧不动） | cxx_pluginxx、musicxx 包、musicxx 应用 |
| R4 | 删掉只剩转发的 `ExternPluginUiParse_c` | musicxx 应用 |
| R5 | `musicxx.ui.contents` 事件改成单条推送 | musicxx 包、musicxx 应用 |

兼容性前提（已确认）：musicxx 只保 JS 插件兼容，动态库插件接口、宿主到 Dart 的事件、
agentxx 的接口表都可以破坏性修改；`src/host/js/js_engine.cpp` 给 JS 看的名字与 JSON
形状保持不变。

## 2. 现状调查

### 2.1 R1 现状

**共享表**（`agent/third_party/cxx_pluginxx/include/pluginxx/api/ui.h`）

- `PluginxxUiIface` 12 个成员：`register_entry` / `unregister_entry` / `list_entries` /
  `register_content` / `unregister_content` / `push_content` / `list_contents` /
  `update_slot` / `define_slot` / `undefine_slot` / `list_slots` / `notify`；
- IID 为 `PLUGINXX_APP_ID("ui")`（agentxx 构建下 = `agentxx.ui`），版本 4，基线 = 整表；
- 三个 spec（`PluginxxUiEntrySpec` / `PluginxxUiContentSpec` / `PluginxxUiSlotSpec`）
  agentxx 已经在用。

**agentxx 重复表**（`agent/lib/include/agentxx/plugin/api/client_plugin_api.h`，209–455 行）

- `AGENTXX_IFACE_CLIENT_UI` = `AGENTXX_TABLE_ID("client_ui")` = `agentxx_client_ui`，版本 5；
- `AgentxxClientUiIface` 19 个成员：前 8 个是命令 / toast / 工具装饰 / 动作 / overlay
  （自有），后 11 个（`register_ui_item` … `list_ui_slots`）与共享表一一对应，签名、语义相同，
  只差名字。

**实现**

- `agent/lib/src/plugin/client_plugin_manager.cpp`
  - `xx_cquery_interface`（约 2180 行）按 IID 分发，`AGENTXX_IFACE_CLIENT_UI` → `clientUiIface()`；
  - `clientUiIface()`（约 3246 行）是函数内静态表，初始化 19 个成员；
  - 11 个包装 `xx_cregister_ui_item`（2725）… `xx_clist_ui_slots`（3040）已经是按"借用视图先拷贝、
    异步操作约定"写好的，签名与共享表成员一致，可以直接复用；
  - `xx_cshow_toast`（2324）用 `uiAdapter->onToast(text, level)` 出提示，可作为共享表
    `notify` 的落点（`notify` 收 JSON 对象，取 `text` / `level`）。
- `agent/lib/include/agentxx/plugin/api/plugin_iface_meta.h`：`IfaceMeta<AgentxxClientUiIface>`
  特化 + 两条 `static_assert`；没有 `IfaceMeta<PluginxxUiIface>`。
- `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h`
  - `ClientIfaces`（14–100 行）只有一个 `ui` 成员指向 `AgentxxClientUiIface`；
  - `detail::clientSubmitContentAsync`（约 200 行）、`clientPushContent`（672）、
    `clientRefreshContent`（693）、`Content` 类（约 730–860）都经它调表；
  - `clientUpdateToolDecor` / `clientOpenOverlay` / `clientBindAction` / toast 便捷入口
    （1150–1350）也用它。
- 使用方：`agent/plugins/agentxx_javascript_engine/agentxx_javascript_engine.cpp`
  （`iface.ui->register_ui_item` 等约 18 处，另有 `show_toast` / `update_tool_decor` /
  `open_overlay` / `close_overlay` / 命令 / 动作绑定）、`agentxx_codegraph.cpp:1230`
  （直接 `queryInterface<AgentxxClientUiIface>(..., AGENTXX_IFACE_CLIENT_UI)`）、
  `agentxx_planning.cpp`（`ctx.ui = ctx.iface.ui`，只用 `update_tool_decor`）、
  `agentxx_chatbot/chatbot_client.cpp`、`agentxx_ggml/tav_client.cpp`、
  `agentxx_system_monitor`、`example_plugin`（都只用自有成员）。
- 测试：`agent/test/plugin/test_client_plugins.cpp`（263–294、4103、5175）、
  `agent/test/plugin/dso_plugins/test_client_start_fail/test_client_start_fail.cpp`（212–249）、
  `agent/test/plugin/test_plugin_sdk.cpp`（伪造表 `g_fakeClientUi` 300–320、查询分发 454/469、
  1098/1244）、`agent/test/core/test_boundaries.cpp`（规则 8 名称扫描 451–530、
  数量检查 1472–1500）、`agent/test/plugin/test_plugin_host_mount.cpp`（只查 agent 侧 19 张）。
- 计数：`ClientPluginManager::kInterfaceTableCount = 10 + 6`（`client_plugin_manager.h:651`），
  `PluginManager::kInterfaceTableCount = 9 + 10`。
- 文档：`docs/zh-cn/design/plugins.md` §（client 16 张表、`agentxx_client_ui` 行、9.6 节）、
  `docs/en/design/plugins.md` 表行、`AGENTS.md` §3.3 的接口表数量。

### 2.2 R2 现状

- agentxx：`agent/lib/src/plugin/client_plugin_ui_content.cpp`
  - `registerUiContent`（805–890）：校验 `deps_json`（数组、元素非空字符串、未声明的广播只告警）、
    `routes_json` **不校验**；覆盖注册时**原地改**已有记录（`slot/title/depict/routesJson/depsJson/
    order/minIntervalMs/spec`），天然保留 `seq` / `rev` / `lastJson` / `lastData` / `hasResult`。
- musicxx：`src/host/musicxx_host_ui.cpp`
  - `registerUiContent`（401–560）：校验 `deps_json`（数组或 null、字符串、`validDependency`）、
    `routes_json`（数组、非空字符串）；覆盖注册时**新建** `UiContent` 再搬
    `seq/rev/lastJson/lastData/hasResult`。
- 结论：两边规则集合不同（agentxx 不查 routes、musicxx 查依赖前缀），但**形状校验**与
  **覆盖注册保留哪些字段**是同一件事，可以下沉。
- 共享库现成设施：`pluginxx::host::UiContent`（`include/pluginxx/host/ui_content.h`）、
  `UiRegistry::load` 一族在 `src/ui_content.cpp`；`UiContent::inputs()` 已带解析缓存。

### 2.3 R3 现状

- `agent/third_party/cxx_pluginxx/src/ui_content.cpp` 的 `UiRegistry::contentsJson`（179–233）
  每个内容写两份名字：`shortId` + `short`、`depict` + `subtitle`、`deps` + `inputs`
  （`entriesJson` 的 `type` + `slot` 不在此项范围）。
- 读方：
  - musicxx `lib/src/ui.dart` 的 `MusicxxPluginUIContent.fromJson`（两种都认）与旧名 getter
    `depict` / `deps` / `short`；
  - musicxx `src/host/js/js_engine.cpp`（1136、1159–1164 等）自己拼 JS 对象，两个名字都写，
    不经过 `contentsJson`；
  - agentxx `listUiContents` → 客户端 UI 表 `list_contents`，仓内没有调用方。
- musicxx 包内与测试都没有使用 `depict` / `deps` / `short` 三个 getter。

### 2.4 R4 现状

- `lib/plugin/externPlugin/ui/ExternPluginUiParse.dart` 的 `ExternPluginUiParse_c` 四个成员：
  `normalize` / `isDocument` / `parse` 都是转发共享库，只有 `ensureClientDefinition` 是自己的。
- 调用方：`ExternPluginStore.dart:82/410`、`ui/ExternPluginUiCaps.dart:5/114`、
  `ui/ExternPluginUiPipeline.dart:12/18/31`、`test/modules/extern_plugin_test.dart:33` 与
  4054–4152 的用例；`package_extend/musicxx_extern_plugin/test/flutter_test_config.dart:3` 注释。
- `installMusicxxUiBlocks` 定义在包内 `lib/src/musicxx_ui_blocks.dart`。

### 2.5 R5 现状

- 宿主：`src/host/musicxx_host_ui.cpp`
  - `registerUiContent`（542–545）推 `{action:"register", id:pluginId, contents:[该插件全部内容]}`；
  - `unregisterUiContent`（571–575）推 `{action:"unregister", …, contents:[…]}`；
  - `detachUiEntries`（962–990）推 `{action:"detach", …, contents:[…]}`；
  - `uiContentsJson`（949）仍是整表 RPC（`list_ui_contents`），保留。
- Dart 传输层：`lib/plugin/externPlugin/MusicxxUiContentTransport.dart`
  - `_onContentsChanged`（约 273）把"其它插件"的注册从 `_registered` 拼回 `MusicxxPluginUIContent`
    再交给 `syncContents`；
  - `syncContents`（107）做整批差分，`_withSeq`（约 320）沿用旧 `seq`。
- 事件常量与文档：`lib/src/events.dart:65`、`manager.dart:376`、
  `lib/src/bindings_generated.dart:1336`、`src/sdk/include/musicxx_extern_plugin_api.h`。
- 测试：`src/tests/test_host.cpp:2726`（只查事件名存在）、
  `test/modules/extern_plugin_test.dart:3647–3720`（整批差分用例）。

## 3. 实施步骤

### 步骤 1：R4 删转发层（musicxx 应用）

1. `ui/ExternPluginUiPipeline.dart`
   - 新增顶层函数 `ensureMusicxxUiBlocks()`（幂等，内部 `installMusicxxUiBlocks()`）；
   - `create()` 的 `normalize` 调它；
   - 文件头注释改为说明"块定义在这里装"。
2. 删除 `ui/ExternPluginUiParse.dart`。
3. `ExternPluginStore.dart`（82、410）、`ui/ExternPluginUiCaps.dart`（5、114）改调
   `ensureMusicxxUiBlocks()`（后者改为 `import 'ExternPluginUiPipeline.dart'`）。
4. 测试：`test/modules/extern_plugin_test.dart` 的 `ExternPluginUiParse_c（…）` 组改用
   `ensureMusicxxUiBlocks()` + 库的 `normalizeContentPayload` / `isContentDocument` /
   `parseDocument`；`package_extend/.../test/flutter_test_config.dart` 注释改名字。

### 步骤 2：R3 内容 JSON 去掉旧名

1. `cxx_pluginxx/src/ui_content.cpp` `contentsJson`：只写 `id` / `short` / `plugin` / `slot` /
   `title?` / `subtitle?` / `routes?` / `order` / `minIntervalMs` / `inputs` / `rev`；
   头文件注释同步。
2. musicxx `lib/src/ui.dart`：`MusicxxPluginUIContent.fromJson` 只认规范名，删 `depict` / `deps` /
   `short` 三个 getter；构造函数参数保持 `shortId` / `subtitle` / `inputs`（Dart 侧规范名）。
3. musicxx `src/tests/test_host.cpp`：`"depict":"…"` 断言改为 `"subtitle":"…"`。
4. 检查 agentxx 侧读 `contentsJson` 的地方（`listUiContents` 只透传，仓内无解析），无需改。
5. `js_engine.cpp` 不动。

### 步骤 3：R2 注册规则下沉

1. `cxx_pluginxx/include/pluginxx/host/ui_content.h` + `src/ui_content.cpp` 新增：
   - `bool parseContentStringList(std::string_view text, std::string_view field, bool requiredNonEmpty, std::vector<std::string>* out, std::string* err)`；
     空文本 / JSON null → 空列表；必须是字符串数组；`requiredNonEmpty` 时元素非空。
   - `bool applyContentSpec(UiContent& content, const PluginxxUiContentSpec& spec, std::string* err)`：
     校验 `deps_json`（元素非空）/ `routes_json`（元素非空），把 `id`（由宿主给的短名不动）、
     `title` / `depict` / `routesJson` / `depsJson`（空 → `[]`）/ `order` / `minIntervalMs` /
     `spec` 写进 `content`；不动 `plugin` / `pluginId` / `fullId` / `slot` / `seq` / `rev` /
     `lastJson` / `lastData` / `hasResult`。
   - `void inheritContentResult(UiContent& content, const UiContent& existing)`：搬
     `seq` / `rev` / `lastJson` / `lastData` / `hasResult`。
2. agentxx `client_plugin_ui_content.cpp` `registerUiContent`：
   - 用 `applyContentSpec` 代替手写字段拷贝；`deps` 的"广播未声明只告警"扫描在它之后做；
   - 覆盖注册分支保留原逻辑（原地改），但字段来自 `applyContentSpec` 的临时对象或直接调用
     （保持原地改，不需要 `inheritContentResult`）。
3. musicxx `musicxx_host_ui.cpp` `registerUiContent`：
   - 用 `applyContentSpec` 取代 deps / routes 手写校验与字段拷贝；
   - `validDependency` 逐条检查保留（在 `applyContentSpec` 成功后对它解析出的 `inputs()` 做）；
   - 覆盖注册改用 `inheritContentResult(content, existing->second)`。
4. 两家的错误日志保留自己的前缀与措辞（`applyContentSpec` 的 `err` 作为后缀）。

### 步骤 4：R1 合并 agentxx 声明式 UI 接口表

1. `client_plugin_api.h`
   - 新增：`#define AGENTXX_IFACE_UI PLUGINXX_IFACE_UI`、
     `AGENTXX_IFACE_UI_VERSION` / `MIN_VERSION` / `BASELINE_SIZE`（直接取共享表的宏）与
     `typedef PluginxxUiIface AgentxxUiIface;`（宏名不以 `AGENTXX_IFACE_CLIENT_` 开头，
     不影响 `boundaries` 规则 8 的 client 表扫描）；
   - `AgentxxClientUiIface` 删掉 11 个声明式成员，`_VERSION` / `_MIN_VERSION` 提到 6，
     注释写明"声明式界面在 `agentxx.ui`"。
2. `client_plugin_manager.cpp`
   - 新增 `sharedUiIface()`（函数内静态 `PluginxxUiIface`，12 个成员 = 现有 11 个包装 +
     `xx_cnotify`）；
   - `xx_cquery_interface` 增加 `PLUGINXX_IFACE_UI` 分支；
   - 新增 `xx_cnotify`：解析 `message_json` 对象，取 `text`（或 `message`）与 `level`，
     经 `asyncClientTableCall` → `uiAdapter->onToast`；
   - `clientUiIface()` 只保留 8 个自有成员。
3. `plugin_iface_meta.h`：新增 `IfaceMeta<PluginxxUiIface>` + 两条自检。
4. `client_plugin_kit.h`
   - `ClientIfaces`：`ui` 改成 `const PluginxxUiIface*`（`agentxx.ui`），新增
     `clientUi`（`AgentxxClientUiIface*`，`agentxx.client.ui`）；`query()` 两条查询；
   - `clientSubmitContentAsync` 改用 `register_entry` / `unregister_entry` / `register_content`；
   - `clientPushContent` / `clientRefreshContent` 改用 `push_content` / `update_slot`；
   - `Content` 类与 `clientRegisterContentAsync` 的指针类型改共享表；
   - 自有成员（toast / 装饰 / overlay / 动作 / 命令）的便捷入口形参改 `const AgentxxClientUiIface*`，
     调用点改 `iface.clientUi`。
5. 使用方改名：
   - `agentxx_javascript_engine.cpp`：`register_ui_item` → `register_entry`、`unregister_ui_item` →
     `unregister_entry`、`register_ui_content` → `register_content`、`unregister_ui_content` →
     `unregister_content`、`push_ui_content` → `push_content`、`update_ui_slot` → `update_slot`；
     自有成员换成 `iface.clientUi`。
   - `agentxx_codegraph.cpp`、`agentxx_planning.cpp`、`agentxx_chatbot/chatbot_client.cpp`、
     `agentxx_ggml/tav_client.cpp`、`agentxx_system_monitor`、`example_plugin`：`iface.ui` →
     `iface.clientUi`（它们只用自有成员）。
6. 计数与测试
   - `ClientPluginManager::kInterfaceTableCount = 10 + 7`；
   - `test_boundaries.cpp`：数量期望 16 → 17、规则 8 注释、`plugins.md` 文档名清单；
   - `test_plugin_sdk.cpp`：新增 `g_fakeUi`（`PluginxxUiIface`，至少 `push_content` /
     `update_slot` / `register_entry` / `register_content`），`fakeQueryInterface` 分发
     `PLUGINXX_IFACE_UI`，`g_fakeClientUi` 删掉 11 个成员初始化；
   - `test_client_plugins.cpp`、`test_client_start_fail.cpp`：改用共享表成员名；
   - `boundaries` 名称扫描不覆盖 `agentxx.ui`，但 `plugins.md` 要写它。
7. 文档
   - `docs/zh-cn/design/plugins.md`：client 表数量 16 → 17、新增 `agentxx.ui` 行、
     `agentxx_client_ui` v6、9.6 节改到 `agentxx.ui`；
   - `docs/en/design/plugins.md` 同步；
   - `AGENTS.md` §3.3 数量与清单；
   - `docs/zh-cn/design/ui-layer.md`（若提到 `agentxx.client.ui` 的声明式成员，一并改）。

### 步骤 5：R5 内容事件单条推送

1. 宿主 `musicxx_host_ui.cpp`
   - `registerUiContent` 推 `{action:"register", id:pluginId, item:<该条内容 JSON>}`；
   - `unregisterUiContent` 推 `{action:"unregister", id:pluginId, itemId:fullId}`；
   - `detachUiEntries` 的内容分支推 `{action:"detach", id:pluginId, removed:[fullId…]}`
     （在 `detachOwner` 之前先收集）；
   - 需要一个"单条内容 JSON"的入口：`UiRegistry::contentJson(fullId)`（新增，复用
     `contentsJson` 的字段拼装）或在宿主侧用 `contentsJson(pluginId)` 过滤——用前者。
2. 事件文档：`src/sdk/include/musicxx_extern_plugin_api.h`、`lib/src/events.dart`、
   `lib/src/manager.dart`、`lib/src/bindings_generated.dart` 的注释。
3. Dart 传输层 `MusicxxUiContentTransport.dart`
   - `_onContentsChanged` 按 `action` 直接发 `ContentRegistered` / `ContentUnregistered`；
     未知形状回退 `syncAll()`；
   - `_registered` 保留给 detach 兜底、`syncAll` 与 `detachPlugin`；
   - 新增 `_nextSeq`，注册时新内容取 `++_nextSeq`，覆盖注册沿用旧 `seq`；
   - `syncContents` 用 `_seqOf` 取代 `_withSeq`，删掉整批差分里的"拼接"逻辑（同步仍按表差分）。
4. 测试
   - `src/tests/test_host.cpp`：事件断言补 `"action":"register"` 与 `"item"`；补一条
     "注销事件只有 itemId、没有整表"的检查（若现有用例能覆盖则只改注释）。
   - `test/modules/extern_plugin_test.dart`：新增"单条注册 / 注销事件"用例；整批同步用例保留。

## 4. 验证

- `cxx_pluginxx_ui` 独立测试（C++ 148 项 + `dart test` 211 项 + `dart analyze`）——R3/R5 不涉及 UI 库，
  但共享库改动后仍跑一次确认。
- `cxx_pluginxx` 自身测试（若有独立工程）与 `cmake --build … --target cxx_pluginxx_repo` 安装。
- agentxx：`agent\script\windows_debug_build.bat --quick all`；`agentxx_test --log-level warn`
  全量（重点 `boundaries`、`client_plugins`、`plugin_sdk`、`ui_snapshot`、`ui_capabilities`、
  `ui_items`、`ui_kit`、`config_keys`、`plugin_runtime`、`plugin_bridge`、`tui_ui_items`）。
- musicxx 原生：`tools/build_native.ps1 -Config Debug -WithTests`；
  `musicxx_pluginxx_test`、`musicxx_extern_plugin_test <output>/plugins`。
- musicxx 应用：`flutter test`（`test/modules/extern_plugin_test.dart` 等受影响文件）。
- 已知既有失败：`切换后设置页显示的速率随之变化`、`ExternPluginPlatform_c（平台能力）不可用原因…`
  两条与本轮无关，记录为"改动前就失败"。

## 5. 风险与回退

- R1 是破坏性接口表改动：agentxx 自家插件与测试跟着改；外部插件按 IID 查询会拿不到旧成员
  （预期行为，已确认可破坏）。
- R2 会让 agentxx 也开始校验 `routes_json`（以前不查）：只影响形状写错的内容注册，按参数错拒绝。
- R3/R5 都是宿主到 Dart 的事件/RPC 形状变化：音乐 App 与包同批更新；JS 侧形状不变。
- 每一步单独构建、单独提交；共享库改动先装到 `agentxx-project-install` 再编插件。
