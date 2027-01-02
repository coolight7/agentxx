# 同步界面描述层（手势块）

## 基准

- 日期：2026-12-07
- 提交：`56cbd298`
- 难度：B
- 分类：重构

## 目标

- 子模块 `cxx_pluginxx_ui` 被更新到带手势块的版本（`uiApiVersion` 5 → 6）后，
  让主程序、生成物、测试重新一致。
- 修掉同步过程中暴露的栈溢出（`Item` 体积从 4.8 KB 涨到 14 KB）。
- 重建用旧版库编出来的插件动态库。

## 状态

- 已完成

## 范围

- `agent/lib/src/middlewares/interrupt_ui.cpp`：中断块转组件项时不再按值传 `Item`。
- `agent/lib/include/agentxx/middlewares/interrupt_presets.h`、`agent/lib/src/middlewares/interrupt_presets.cpp`：
  同样按值传 `Item` 的两处改成引用。
- `agent/js/agentxx_ui_kit.js`：重新生成，`kit.apiVersion` 抬到 6。
- `docs/zh-cn/design/ui-layer.md`、`docs/en/design/ui-layer.md`：补手势块、`Item` 体积与
  插件重编的说明，能力段示例的 `apiVersion` 改成 6。
- `agent/build/windows-debug/exec/plugins/agentxx_ggml_tav/`：重新编译插件动态库。

不做：TUI 不支持手势与指针事件，`kTuiBlockNames` 不动（适配规则是展开子块）；
不给三个手势块加构建器（库里也没有）。

## 关键决策

- **`withIndentColumns` 改成右值引用**：MSVC 为每个按值调用的调用点各留一份 14 KB 参数临时对象，
  `itemOf` 有十几个分支，实测栈帧 634 KB，`ui_items` / `tui_interrupt` 直接栈溢出。
  改成 `Item&&` 后只在调用点之间移动，栈帧回到正常大小。
- **TUI 不实现手势块**：终端没有指针事件，库的适配规则已经是 `flatten`（只展开子块），
  渲染层再写一遍"终端不支持"就是第二套实现。
- **插件要重编**：插件把描述层静态链接进自己的 DLL，头文件与静态库必须是同一版本；
  增量编译漏掉重编时两者混在一起，`Action` 字段就会读到错位内存（heap-use-after-free）。

## 结论

- `ui_items` 117 条、`tui_interrupt` 303 条通过（改之前两个模块都报 ASan 栈溢出）；
  `client_plugins` 986 条通过（插件重编后 UAF 消失）。
- 全量 `agentxx_test --log-level warn`：154 个模块、44945 条断言、0 失败，无 ASan 报告。
- 生成物只有 `agent/js/agentxx_ui_kit.js` 变化（`agentxx_ui_kit.g.h` 与 kit 文档没有内容变化）。
- 子模块指针从 `0f6c7e8` 换到 `3fcfb55` 不是本次改动的结果（会话期间工作区被 `git pull` 更新），
  本次只按新版本调整代码，没有回退子模块。
