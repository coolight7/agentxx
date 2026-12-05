# 实施记录

## 进度
- [x] 修 `test_plugin_host_mount` 的接口表计数与清单 (2026-12-06)
- [x] `example_feature` 命令注册被拒时降级挂载 (2026-12-06)
- [x] `agentxx_paddle_ocr` 清单接口名改成点号写法 (2026-12-06)
- [x] 重新生成 `docs/zh-cn/design/test-modules.md` (2026-12-06)
- [x] 构建 + 全量测试 (2026-12-06)

## 1. 接口表计数
- `agent/test/plugin/test_plugin_host_mount.cpp`：`kInterfaceTableCount` 断言 18 → 19，
  `iids[]` 补 `AGENTXX_PLUGIN_IFACE_AGENT_CONTROL`，段标题与文件头清单里的"20 张表"
  一并改成 19。
- 验证：`agentxx_test plugin_host_mount` 148 项通过。

## 2. `example_feature` 挂载
- `agent/plugins/example_feature/example_feature.cpp`：`register_command` 被拒时
  不再 `throw`，改为 `ctx.log.warn` 记原因并继续；两条命令都注册成功才做
  `app.ping` 探测（`commandsReady` 标记）。
- 运行结果：测试日志里出现
  `example_feature: register_command(echo) rejected, command face disabled: 本 agent 没有控制面: 无法注册命令`，
  挂载继续，功能埋点实现行照常登记。
- 验证：`agentxx_test plugin_feature` 37 项通过（此前 8 项失败）。

## 3. OCR 清单接口名
- `agent/plugins/agentxx_paddle_ocr/plugin.yaml`：`pluginxx.capabilities` /
  `pluginxx.config` → `agentxx.agent.capabilities` / `agentxx.agent.config`，
  并加一行注释说明为何只写 agent 侧。
- 验证：`agentxx_test` 全量里不再出现
  `plugin ... client 侧接口声明未被 TUI 主程序支持` 与 `optional interface ... not
  supported by host` 告警；`test_client_plugins` 的 `missingOptional.empty()` 通过。
- `docs/zh-cn/design/plugins.md` 清单声明层补一条命名约定（agent 侧与通用表写法），
  避免以后再写成 `pluginxx.config`。英文页该节尚未同步（文首已注明翻译基准）。

## 4. 测试模块清单文档
- `AGENTXX_UPDATE_TEST_MODULES=1 agentxx_test test_modules` 重新生成，
  diff 只有模块总数 148 → 150 与新增的 `startup_check`、`paddle_ocr` 两行。

## 验证
- `agent/script/windows_debug_build.bat`：exit 0，无 `error` / `warning C`。
- `agentxx_test --log-level warn`：`Total: passed=44892 failed=0`。
- `git ls-files --eol`：本轮改过的文件都是 `w/lf`。

## 遗留事项
- 命令注册失败一律降级（含真正的重名冲突），只能从 WARN 日志看到，没有回给调用方。
- agent 侧目前不校验清单接口名，`agentxx.agent.capabilities` 这类名字只是声明，
  写错不会报错。
