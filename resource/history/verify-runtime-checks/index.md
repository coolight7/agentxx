# 受检模块运行时检查完善（编译开关、等级、处理方式、状态核对、向量回放）

## 基准

- 日期：2026-12-27
- 提交：`4cf45956`
- 难度：B
- 分类：优化

## 目标

1. 编译开关控制运行时模块检查：Debug 构建默认开，Release 构建默认关，
   这样可以在打开时放开手脚做更完善的检查；
2. 两个配置：检查等级（低 / 中 / 高，默认中）与处理方式（警告 / 断言，默认警告），
   只在编译开关打开时有效；
3. 各接入点的模块判定统一走一个入口，按检查等级分类；处理方式为断言时直接断言失败；
4. EventHub 补产品状态与模块记录的核对（中：每次转移后核对这一条记录；高：sweep 全表核对）；
5. Lean 向量生成器从 M2 扩到 M1 / M3 / M4 / M5 / M6，C++ 测试逐行回放。

## 状态

- 已完成（分支 `wip/lean`）

## 范围

- `agent/lib/include/agentxx/verify/runtime.h`、`agent/lib/src/verify/runtime.cpp`（新增）
- `agent/CMakeLists.txt`、`agent/lib/CMakeLists.txt`（编译开关）
- 配置：`agent/client/include/agentxx-client/config_loader.h`、
  `agent/client/src/config_loader_sections.cpp`、`agent/client/main.cpp`、
  `agent/lib/include/agentxx/agent/config_map.h`、`agent/test/core/test_config_keys.cpp`、
  生成物 `agent/schema/config-keys.json` 与 `docs/zh-cn/design/config-keys.md`
- 接入点：`agent/lib/src/event/hub.cpp` 等 26 个引用 `verify::` 的文件
- 向量：`agent/test/lean/GenVectors.lean`、`agent/test/fixtures/state_machine/*.txt`、
  `agent/test/core/test_state_machine.cpp`
- 文档：`docs/zh-cn/design/verification.md`、`docs/en/design/verification.md`、
  `docs/zh-cn/design/configuration.md`、`AGENTS.md`

## 不做

- 其它模块（M1 / M3 / M5 / M6）的状态核对（本轮只在 EventHub 做）
- 把验证脚本挂进 CI
- 插件 ABI 凭据化与 `cxx_pluginxx` 分发计划

## 结论

见 `work.md`。
