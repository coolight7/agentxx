# 测试失败修复（debug 全量测试 12 项）

## 基准
- 日期：2026-12-06
- 提交：`8112363f`
- 难度：B
- 分类：bug 修复

## 目标
- 修掉 `agentxx_test` 里 12 个断言失败，让 debug 全量测试回到 0 失败。
- 顺带确认 debug 构建失败（损坏 PDB）已不再复现。

## 状态
- 完成

## 范围
- `agent/test/plugin/test_plugin_host_mount.cpp`：接口表计数与清单。
- `agent/plugins/example_feature/example_feature.cpp`：命令注册被拒时的处理。
- `agent/plugins/agentxx_paddle_ocr/plugin.yaml`：清单接口名。
- `docs/zh-cn/design/test-modules.md`：按生成物重新生成。
- 不做：agent 侧清单接口校验（当前不校验，见"关键决策"）。

## 关键决策
- `example_feature` 的命令注册失败改为记日志继续挂载，而不是抛出中断挂载。
  原因：根 agent 有控制面（`client/main.cpp` 与 FFI 运行时装），子 agent 与裸
  `PluginManager` 夹具没有；绑定在命令面上的失败不应让功能埋点、工具一起不可用。
  插件本来对"表缺失"就是降级处理，这里与之统一。
- 接口名不改框架：清单里的名字用点号写法（`agentxx.agent.capabilities` /
  `agentxx.agent.config`），与 `agentxx_filesystem` 等既有清单一致；client 侧按前缀
  过滤，不再把它当作 TUI 需要支持的能力名。
- 测试模块清单文档按既有生成方式重新生成（`AGENTXX_UPDATE_TEST_MODULES=1`），不手改。

## 结论
- 12 个失败全部修掉，见 [work.md](work.md) 的验证小节。
- 生成物 `docs/zh-cn/design/test-modules.md` 已同步新增的 `startup_check` 模块。
