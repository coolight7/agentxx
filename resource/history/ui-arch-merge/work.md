# 实施记录

## 进度

- [x] 批次 A：引用订阅下沉（共享库 C++ / Dart、夹具、agentxx 去掉 `setWatchedInputs`）
- [ ] 批次 B：agentxx 快照出 `Document` + 记忆化 + TUI 去掉每帧解析/适配
- [ ] 批次 C：agentxx 面板挂载驱动
- [ ] 批次 D：agentxx 四套界面求值样板合并
- [ ] 批次 E：musicxx 示例与文档（`inputs` 只写生成要读的）
- [ ] 批次 F：kit 生成脚本合一份

## 记录

### 批次 A

共享库 `cxx_pluginxx_ui`（提交 `f4964ce` 内容运行时: 结果里引用到的值自动订阅）：

- `include/pluginxx/ui/value.h` / `src/value.cpp`：新增 `broadcastTableOfJson(raw)`：取顶层 `broadcasts`
  （兼容旧键 `vars`），只收 `string → string`，跳过固定名 `local`；
- `src/runtime.cpp`：
  - `Impl` 新增 `refs`（内容全名 → `ValueRefs`）；
  - 新增 `syncSlotWatches(slot)`：订阅集合 = `inputs ∪ watched ∪ refs.all`（去掉 `scope:`），与
    `slotWatched` 求差集；替换原来的 `subscribeSlot` / `releaseUnusedWatches`；
  - `applyResult` 成功后用 `collectValueRefs(json, broadcastTableOfJson(json))` 记引用，`all` 变了才重算订阅；
  - `notifyVariableChanged`：`inputs` 通知 + 请求；`watched ∪ refs.live` 只通知；
  - `valuesFor` 加上 `refs.all`；`applyRegistered` / `activate` / `setWatched` 一律走 `syncSlotWatches`；
  - `Unregistered` / `detachPlugin` / `detachAll` 清 `refs` 后重算（`detachAll` 清空订阅表）；
- `include/pluginxx/ui/runtime.h`：`watched` 改成“主程序显式声明”，`notifyVariableChanged` /
  `setWatchedInputs` 注释同步；
- Dart：新增 `dart/lib/src/refs.dart`（`ValueRefs`、`broadcastTableOfJson`、`collectValueRefs`，与 C++
  `RefWalker` 同规则）；`content_hub.dart` 加 `_refs` / `_syncSlotWatches` / `_liveOf`，删掉
  `_subscribeSlot` / `_releaseUnusedWatches`，`_onVariableChanged` 三态，`_valuesFor` 加 `refs.all`，
  `_detachAll` 改为按回调直接退订并清 `_slotWatchedDeps`；`pluginxx_ui.dart` 导出 `refs.dart`；
- 测试：C++ `tests/test_runtime.cpp` 新增“结果里引用的值自动订阅”“插件卸载退掉结果引用到的订阅”
  （共 133 个用例）；夹具 `fixtures/content-runtime-basic.json` 新增“结果里引用的值自动订阅，
  follow: false 的不重画”；Dart 新增 `dart/test/refs_test.dart`（9 个用例）；
- 文档：`CHANGELOG.md`、`docs/integration.md` 里“只重画的订阅”改成“结果里引用到的值自动订阅”。

agentxx：

- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：`refreshContentTopics` 去掉
  `uiRuntime().setWatchedInputs(...)`（订阅由运行时从生成结果里收）；子模块指针升到 `f4964ce`。

验证：

- 共享库：`agentxx-ui-build.bat` 通过；`cxx_pluginxx_ui_tests` 133 个用例 0 失败；
- Dart：`dart analyze` 无问题；`dart test` 188 个用例通过；
- agentxx：`windows_debug_build.bat --quick all` 通过；`agentxx_test client_plugins` passed=1148 failed=0；
  `agentxx_test boundaries` passed=22 failed=0。
