# 计划：测试失败修复（debug 全量测试 12 项）

## 1. 背景
debug 构建因 `exec/plugins/agentxx_chatbot/libagentxx_chatbot.pdb` 损坏而链接失败，
删掉该 PDB 重新构建后通过。构建恢复后跑全量测试，出现 12 个失败：

| 模块 | 失败数 | 现象 |
|---|---|---|
| `test_modules` | 1 | `test-modules.md` 与 `test.cpp` 注册表不一致 |
| `plugin_host_mount` | 2 | 期望 18 张 agent 接口表，实际 19 |
| `plugin_feature` | 8 | `example_feature` 挂载失败，插件实现行没登记 |
| `test_client_plugins` | 1 | `agentxx_paddle_ocr` 的 client 侧声明未被 TUI 支持集满足 |

不修的话，全量测试一直红，后续改动无法用"测试通过"作为验证依据。

## 2. 现状调查

### 2.1 测试模块清单（`agent/test/core/test_test_modules.cpp`）
- `parseModules` 解析 `agent/test/test.cpp` 里的 `runSync(` / `run(` / `runCtx(` 调用。
- `buildModulesDoc` 生成文档文本，`checkGeneratedArtifact` 与
  `docs/zh-cn/design/test-modules.md` 逐字节比对；`artifactUpdateMode("AGENTXX_UPDATE_TEST_MODULES")`
  为真时直接覆盖写。
- 现状：`test.cpp` 新增了 `startup_check`（`co_await run("startup_check", ...)`），
  文档还停在 148 个模块。

### 2.2 接口表计数（`agent/test/plugin/test_plugin_host_mount.cpp:582`）
- `PluginManager::kInterfaceTableCount` 已是 `9 + 10 = 19`（`plugin_manager.h:217`），
  `test_boundaries` 的数量与名字规则也按 19 校验。
- 本测试仍写 `size_t{18}`，`iids[]` 里也缺 `f110324f` 新增的
  `AGENTXX_PLUGIN_IFACE_AGENT_CONTROL`（`agent_control` 表）。

### 2.3 `example_feature` 挂载失败（`agent/plugins/example_feature/example_feature.cpp`）
- `featureAgentSetup` 在 `ctx.iface.control->register_command` 被拒时
  `throw std::runtime_error`，挂载事务按失败回滚。
- 拒绝原因来自 `plugin_manager_vtable.cpp:3207`：`ctx->controlPlane` 为空即拒。
  控制面只在 `client/main.cpp:242` 与 `lib/src/ffi/ffi_runtime.cpp:364` 设置。
- `plugin_feature` 的夹具（`test/plugin/test_plugin_feature.cpp` 的 `Fixture`）只有
  `AgentContext` + `PluginManager`，没有 `BaseAgent`，因此拿不到控制面，
  `ControlPlane::create` 需要 `shared_ptr<BaseAgent>`，夹具里造不出来。
- 同一个函数里已有的处理：主程序的 `countTokens` 点登记被拒时只记日志继续
  （第 3 段），说明"宿主提供的可选面不满足 → 降级"是本插件的既有写法。

### 2.4 `agentxx_paddle_ocr` 清单声明（`agent/plugins/agentxx_paddle_ocr/plugin.yaml`）
- `interfaces.optional` 写了 `pluginxx.capabilities` / `pluginxx.config`。
  这两个是 `plan.md` 里描述接口表时的口头称呼，不是清单里用的名字。
- 全仓其它清单统一用点号写法：`agentxx.agent.config` / `agentxx.agent.cancel` /
  `agentxx.agent.tools` …
- 校验规则：`plugin_interfaces.cpp:sideCaresAboutInterface` 只把 `agentxx.agent.*`
  判给 agent 侧、`agentxx.client.*` 判给 client 侧，其余名字两侧都要检查；
  而 client 侧支持集只来自 `TuiPluginAdapter::supportedInterfaces()`
  （`agent/client/include/agentxx-client/io/tui/tui_plugin_adapter.h`），里面没有通用表名，
  于是加载时告警，测试的 `missingOptional.empty()` 断言失败。

## 3. 方案

1. `test_plugin_host_mount.cpp`：`size_t{18}` → `size_t{19}`；`iids[]` 补
   `AGENTXX_PLUGIN_IFACE_AGENT_CONTROL`（放在 tools/permission 之后，与其它表的顺序风格一致），
   同步该段注释里的数字。
2. `example_feature.cpp`：`register_command` 被拒时记一条日志并继续后面的登记；
   命令不可用时跳过 `app.ping` 探测（命令都没注册上，再调没有意义）。
3. `agentxx_paddle_ocr/plugin.yaml`：两个名字改为 `agentxx.agent.capabilities` /
   `agentxx.agent.config`。
4. 重新生成 `docs/zh-cn/design/test-modules.md`：`AGENTXX_UPDATE_TEST_MODULES=1 agentxx_test test_modules`，
   再 review diff。
5. 重新构建（`agent/script/windows_debug_build.bat`），跑全量测试确认 0 失败。

## 4. 边界与兼容
- 插件清单只改名字，`api_version` / IID / 表结构都不动，不需要升插件 API 代次。
- `example_feature` 行为变化：没有控制面的 agent 上挂载不再失败，改由日志说明命令不可用。
  有控制面的根 agent 行为不变（命令照常注册）。
- 接口表数量与名字仍由 `test_boundaries` 校验，本轮只改测试里过期的常量。

## 5. 验证
- `agent/script/windows_debug_build.bat`：构建通过。
- `agentxx_test --log-level warn`：0 失败。
- 复查 `docs/zh-cn/design/test-modules.md` 的 diff 只包含新增模块。
- 手工确认运行时不再出现 `pluginxx.capabilities` 相关的
  `optional interface ... not supported by host` 告警（paddle OCR 相关）。

## 6. 风险
- 命令注册失败降级会掩盖真正的重名冲突（只能从 WARN 日志看到）。
- 若以后 agent 侧也开始校验清单接口名，`agentxx.agent.capabilities` 这类名字需要
  进入登记表；当前不校验，不影响加载。
