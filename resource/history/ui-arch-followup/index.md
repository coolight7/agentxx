# 插件界面架构复查后的整改（运行时记忆化、通知链路接通、求值下沉）

## 基准

- 日期：2026-12-15
- 提交：`e698efbd`
- 难度：B
- 分类：重构

## 目标

按 `resource/history/ui-arch-review/index.md` 的复查结论，实施其中最值得做的几项：

- 共享库内容运行时：记忆化键补上作用域、值变化只让被引用的内容重算（脏标记）、去掉只为字节数的整份 JSON 序列化、
  订阅按批调用；
- 共享库 C++ 界面求值/判定：文档求值保形、默认管线带出求值文本、动画判定下沉，agentxx 删掉自写的同类实现；
- agentxx 接上内容运行时的值变化通知（`notifyVariableChanged` + 槽位监听），删掉主程序重复的 `live`/`input` 规则；
- Dart 默认管线与 C++ 对齐，musicxx 的内容管线收缩到只做自己的包装与能力适配。

## 状态

- 已完成（四个批次与后续补做全部做完；实现与验证记录见 `work.md`）。

## 范围

- 共享库 `cxx_pluginxx_ui`：`include/pluginxx/ui/runtime.h`、`value.h`、`src/runtime.cpp`、`value.cpp`、
  `dart/lib/src/content_hub.dart`、`bind.dart`、`pluginxx_ui.dart`、夹具与两端测试、文档；
- agentxx：`agent/lib/src/plugin/client_plugin_ui_binding.{h,cpp}`、`client_plugin_ui_content.cpp`、
  `client_ui_surface.cpp`、`client_plugin_manager.{h,cpp}`、插件界面测试；
- musicxx 包：`lib/plugin/externPlugin/ui/MusicxxUiContentPipeline.dart`（应用侧）；
- 两个仓库的子模块指针与 musicxx 应用的包指针。
- 复查里的其余项：`UiValueRuntime` 下沉、`blocksOf` / `dataOf` 等形状工具下沉、快照条目共享（A2）、
  生成函数等待者下沉（B6）、作用域键名约定（B8）都在后续补做里做了；
- 不做：kind 词表统一（B7）—— 按设计，共享库注册与管理只看字符串，`kind` 由各项目自己解析
  （不同项目、同一项目的 TUI 与将来 GUI 支持的 kind 都可能不同）；musicxx 原生宿主的迁移已补做
  （见 `work.md`）。

## 关键决策

- agentxx 未发布，可以破坏性改内部接口（`ContentRenderPipeline` 删除、`ContentEntry::bytes` 删除只影响库与 agentxx）；
- musicxx 旧插件必须照常运行：Dart 侧只新增能力（`$bind` 认广播短名表、`applyValues`），不删不改已有行为；
- C++ 运行时的 `selectable` / `pageBackground` 等槽位形态逻辑保留（与 Dart 对齐，夹具覆盖），本轮不动；
- 两端 `ContentRuntime`（C++）与 `ContentHub`（Dart）的差异写进 `docs/integration.md`，不强行补平。

## 结论

- 共享库 `cxx_pluginxx_ui`（本地提交 `3884958` → `f992910`，未推）：
  - 运行时记忆化含作用域、值变化用脏标记（引用到该值的内容才标脏，只重解析引用它的那条）、
    C++ 去掉 `ContentEntry::bytes`（Dart 保留，音乐客户端自省接口在读）、订阅按批
    （`watchMany` / `unwatchMany`）；
  - `applyDocumentValues` / `hasValuePositions` / `runsAnimation` 下沉到库；
    `DefaultContentPipeline` 留下求值文本与调用次数（`resolvedText()` / `calls()`）与可选告警出口；
  - `ContentRuntime::refsOf(itemId)` 取回最近结果的引用集；
  - Dart：`applyBinds` 认广播表短名，新增 `applyValues` / `hasValuePositions`，
    `DefaultContentPipeline` 用文档广播表跑 `$bind` + 变量与插值、没有值位置时原文解析。
- agentxx（`04fa9add`）：删掉自写的 `ContentRenderPipeline`、`hasValuePosition` / `shapeOf`、
  `hasUiAnimation`；内容值变化改走 `notifyVariableChanged` + 插槽监听（被通知到的插槽才重画快照，
  只通知 json 真的变了的条），`contentTopics_` 只剩远端需求（`inputs` ∪ `refsOf` 的 `all`）；
  `UiContentVariables` 批量订阅只重建一次需求。
- musicxx：包子模块指针升到新库；`MusicxxUiContentPipeline_c` 改用库的 `hasValuePositions` +
  `applyValues`，保留自己的 `{view}` 形状归一与能力适配；旧插件写完整 id / 不写 `$bind` 时行为不变。
- 验证：库 C++ 测试 141 通过、Dart 197 通过；agentxx `client_plugins` 1175 通过，
  `boundaries config_keys ui_items ui_kit ffi_c_api plugin_runtime plugin_sdk plugin_bridge
  ui_snapshot ui_capabilities tui_*` 全通过；musicxx 包 24 + 契约校验通过，应用 extern_plugin 测试
  377 通过（1 条预存失败与本次无关）。
- 已知差异（未拉平）：Dart 没有 `runsAnimation(document)` 与按帧值运行时（模型不保留
  节点原文）；Dart 的 `var` 不认广播表短名；Dart `applyBinds` 把表达式里取不到的根名也记进
  `missing`；Dart 管线在文档没有值位置时不做变量的空跑（普通占位 `{n}` 不再被清成空串）。
  详见 `work.md` 与库的 `docs/integration.md`。
- 补做（未推远端）：共享库 `6365aaf` 把注释里的项目名改成中性说法，Dart 补上
  `applyDocumentValues` 与 `runsAnimation(node)`，C++ 补上 `blocksOf` / `dataOf`、
  `broadcastTableOfJson` 的可选 `notes` 出口与 `FrameValueRuntime`；agentxx 删掉自写的
  `blocksOf` / `dataOf` 与 `UiValueRuntime` 实现，界面文档缓存键从裸指针改成 `documentVersion`；
  musicxx 包 / 应用指针跟着升，内容管线改走 `applyDocumentValues`。
  仍未做：kind 词表统一（B7，见下）。
- 补做（未推远端）：共享库加作用域构造器 `ScopeBuilder` / `scopeValueId`（B8），`cxx_pluginxx` 加
  `UiRegistry::storeContentResult` 与 `host/ui_generate.h`（B6）；agentxx 的快照条目改成不可变对象、
  没变的条目复用同一个（A2），`finishUiGeneration` 只解析一次结果，生成等待者改用共享库的
  `runUiGenerate`，`UiScope` 四个工厂改用 `ScopeBuilder`。kind 词表统一（B7）不做 —— 共享库
  只按字符串注册与管理，`kind` 由各项目自己解析（各项目、甚至同一项目不同界面支持的 kind 不同）；
  按同一约定，`cxx_pluginxx` 也删掉了 `UiSlotKind` 与它的解析表（只留 `UiSlotDecl::kind` /
  `kindTextOf` 的字符串，agentxx 改用自己的 `contains` 判定）。
  musicxx 包升了子模块并跟进迁移：`musicxx_host_ui.cpp` 的原生生成改用 `runUiGenerate`
  （提交 `aea4122` / `7fdff8a`，应用包指针 `55549673`），随后子模块再升到删枚举的提交
  （包 `3bc7769`、应用 `c68f90ae`）；原生测试 `musicxx_pluginxx_test` 381 通过，
  `musicxx_extern_plugin_test` 572 检查 / 1 条预存失败（`切换后设置页显示的速率随之变化`，把
  `musicxx_host_ui.cpp` 还原后重编同样失败）。详见 `work.md` 的补做、跟进与收尾三节。
- 收尾（未推远端）：`UiSlotDecl` 的 `id` / `kind` 改成 `std::string_view`（借用视图，目录自己复制；
  `UiSlotCatalog` 补复制 / 移动语义），`fillPluginInfo` 与 agentxx 的两个元信息入口参数改成
  `std::string_view`，musicxx 的 `capabilityChangedPayloadJson(action)` 也改 `std::string_view`
  （提交 `24ffcc4` / `90ef62b2` / `76a82af0`，musicxx 包 `124d979` / `f1bacbc`、应用 `056ebbbf`）。
  其余 `const char*` 已排查：C ABI 字符串入参本来就用 `PluginxxStringView`，剩下的属于
  `dlsym` / QuickJS 这类要求 NUL 结尾的调用、对外 FFI 的固定形态与静态文本表，保持原样；
  逐类原因见 `work.md` 的“`const char*` 排查”一节。
