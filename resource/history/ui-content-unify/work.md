# 实施记录

## 进度

- [ ] 第 1 步：C++ 运行时补齐（`registrationsOf`、`updateScope`）
- [ ] 第 2 步：共享的主程序衔接层 `cxx_pluginxx_ui_host`，agentxx 改用
- [ ] 第 3 步：musicxx 主程序接入（运行时、变量读取、新 op 与事件）
- [ ] 第 4 步：Dart「内容来源」接口 + Flutter 渲染与 `ContentHub` 解耦
- [ ] 第 5 步：musicxx 应用切到主程序内容，删 Dart 状态机
- [ ] 第 6 步：agentxx GUI 的内容通道（FFI）
- [ ] 第 7 步：清理与文档

## 规划阶段

- 只写了 `index.md` / `plan.md`，没有改代码。
- 未决问题见 `plan.md` §6.2，等确认后从第 1 步开始。
