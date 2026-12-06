# 实施记录

## 进度

- [x] 第一步：比对子模块改动，量出 `Item` 体积与 `itemOf` 栈帧（12-06）
- [x] 第二步：`withIndentColumns` 改成右值引用，删除按值的 `withIndent` lambda（12-06）
- [x] 第三步：重新生成 kit，`apiVersion` 抬到 6（12-06）
- [x] 第四步：重编 `agentxx_ggml_tav` 插件（12-06）
- [x] 第五步：中文与英文界面层文档（12-06）
- [x] 第六步：`interrupt_presets` 里同样按值传 `Item` 的两处一并改掉（12-07）
- [x] 第七步：全量测试回归（12-07）

## 第一步：子模块改动与体积

- 子模块 `agent/third_party/cxx_pluginxx_ui`：`0f6c7e8` → `3fcfb55`，含 `6a20328 新增手势操作相关UI组件`。
- `include/pluginxx/ui/item.h`：`struct Action` 136 字节；`Item` 4896 → 14504 字节；
  495 行起是 `onTap` / `onDoubleTap` / `onLongPress*` / `onSecondaryTap*` / `onPointer*` /
  `onHover` / `cursor` 等字段。
- `schema/ui.def.json`：`GestureDetector` / `GestureListener` / `MouseRegion` 的适配规则是 `flatten`。
- `dumpbin /disasm` 查 `agentxx::middleware::itemOf`：栈帧 `mov eax, 9E6D8h`（≈ 634 KB）。

## 第二步：不再按值传 `Item`

- `agent/lib/src/middlewares/interrupt_ui.cpp`：
  - `withIndentColumns(pluginxx::ui::Item item, int indentCols)` 改成
    `withIndentColumns(pluginxx::ui::Item&& item, int indentCols)`，缩进为 0 时 `return std::move(item);`；
  - 十三个调用点改成 `withIndentColumns(std::move(item), indentCols)`（行 582~849）；
  - 删除 `itemOf` 里按值返回的 `withIndent` lambda，注释写明原因。
- 验证：`agentxx_test ui_items` 117 条通过、`agentxx_test tui_interrupt` 303 条通过
  （改之前两个模块都报 ASan stack-overflow）。

## 第三步：重新生成 kit

- `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1`。
- 只有 `agent/js/agentxx_ui_kit.js` 变化：`kit.apiVersion = 5` → `6`；
  `agentxx_ui_kit.g.h` 与生成的 `agentxx-ui-kit.md` 内容没有变化。

## 第四步：重编 `agentxx_ggml_tav` 插件

- 原因：`exec/plugins/agentxx_ggml_tav/libagentxx_ggml_tav.dll` 是 20:34 编的，与当前库不一致；
  `client_plugins` 跑到它的面板渲染时在 `pluginxx::ui::Action::empty()`（`parse.cpp:1979` ←
  `dumpBlocks` ← `ClientPluginBase::blocksJson` ← `TavClientCtx::render`）报 heap-use-after-free。
  旧 DLL 里混着按旧 `Item` 布局编出来的对象文件（安装头文件的时间戳被还原，增量编译没有重编）。
- 命令（内层构建目录）：
  - `cmake -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON -S agent/lib -B <inner>`
  - `cmake --build <inner> --config Debug --target agentxx_ggml_tav`
- 结果：配置 42 秒、编译约 8 分钟，`libagentxx_ggml_tav.dll` 23:37:55 更新（117 MB）。
- 验证：`agentxx_test client_plugins` 986 条通过，UAF 消失。

## 第五步：文档

- `docs/zh-cn/design/ui-layer.md`：§1 补 `Item` 约 14 KB 与"参数用引用、插件要重编"的注意事项；
  §2 补 `uiApiVersion` 6 的三个手势块与 `flatten` 适配；§4 能力段示例 `apiVersion` 改成 6。
- `docs/en/design/ui-layer.md`：同步以上三处。

## 第六步：`interrupt_presets` 的两处按值传参

- `agent/lib/include/agentxx/middlewares/interrupt_presets.h`：`contentBlock(pluginxx::ui::Item)` →
  `contentBlock(const pluginxx::ui::Item&)`（只读，不必收一份拷贝）。
- `agent/lib/src/middlewares/interrupt_presets.cpp`：`withIndent(Item, int)` →
  `withIndent(Item&&, int)`，缩进为 0 时 `return std::move(item);`；四处调用点原本就传 `std::move`。
- 原因同上：`Item` 14 KB，按值传时每个调用点各留一份临时对象。

## 第七步：验证

- 重新构建：`agent/script/windows_debug_build.bat`，退出码 0（21 分钟；末尾复制到
  `windows-debug-output` 因运行中的 agentxx 占用文件而失败，不影响 `exec` 下的产物）。
- 受影响模块：`interrupt_ui` 338、`ui_items` 117、`ui_kit` 167、`plugin_sdk` 142、
  `tui_interrupt` 303、`tui_ui_items` 287、`interrupt_bus` 212、`client_plugins` 986，
  合计 2552 条、0 失败。
- 全量 `agentxx_test --log-level warn`：154 个模块，44945 条断言，0 失败，无 ASan 报告；
  改动前后各跑一次，结果一致。

## 遗留事项

- 内层构建目录的 `AGENTXX_ENABLE_PLUGIN_GGML_TAV` 为了重编插件临时改成 ON，之后已改回 OFF；
  已编出的 `libagentxx_ggml_tav.dll` 保留。
- 其它插件动态库仍是 11-29 / 12-01 编的（按旧 `Item` 布局），它们只把 JSON 交给主程序、
  不跨边界传 `Item`，所以不用重编；下次整体重编插件时会自然对齐。
