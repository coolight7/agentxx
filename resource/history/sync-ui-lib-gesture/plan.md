# 计划：同步界面描述层（手势块）

## 1. 背景

工作区里的 `agent/third_party/cxx_pluginxx_ui` 被 `git pull` 到 `3fcfb55`（仓库锁的是 `0f6c7e8`），
新增提交 `6a20328 新增手势操作相关UI组件`：`uiApiVersion` 5 → 6，`Item` 多出近百个 `Action`
字段。不跟着调整的后果：

- 生成的 kit 仍写 `apiVersion = 5`，与库不一致；
- `Item` 体积涨了近 3 倍，原来按值传 `Item` 的代码栈帧跟着涨，直接栈溢出；
- 用旧库编出来的插件动态库与新主程序混用，`Action` 字段读到错位内存。

## 2. 现状调查

### 2.1 库这一侧的改动

- `include/pluginxx/ui/item.h`：`struct Action`（153 行，136 字节）、`struct Item`（314 行）；
  495 行起是 `onTap` / `onDoubleTap` / `onLongPress*` / `onSecondaryTap*` / `onTertiaryTap*` /
  `onPan*` / `onScale*` / `onPointer*` / `onHover` / `cursor` 等字段。
  实测 `sizeof(Item)` 4896 → 14504 字节。
- `schema/ui.def.json` 181~183 行：`GestureDetector` / `GestureListener` / `MouseRegion` 的
  适配规则都是 `flatten`（客户端不支持时只展开子块）。
- `include/pluginxx/ui/capabilities.h:55`：`int apiVersion = gen::kUiApiVersion;`，
  `src/parse.cpp:2031` 把它写进能力 JSON。所以客户端上报的 `apiVersion` 自动变成 6，
  TUI 侧不需要改代码，只需要改文档里的示例。

### 2.2 主程序里按值传 `Item` 的地方

- `agent/lib/src/middlewares/interrupt_ui.cpp`：
  - `itemOf(const InterruptUiBlock&)` 返回 `std::optional<pluginxx::ui::Item>`，
    内部十三个分支各 `return withIndentColumns(std::move(item), indentCols);`；
  - `withIndentColumns(pluginxx::ui::Item item, int indentCols)` 按值收参，
    MSVC 在每个调用点都留一份 14 KB 的参数临时对象；
  - `itemOf` 里还有一个按值返回的 `withIndent` lambda，同样每个调用点一份临时对象。
  实测 `dumpbin /disasm` 里 `itemOf` 的栈帧是 `mov eax, 9E6D8h`（≈ 634 KB）。
- `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`：kit 都是返回 `Item` 的内联函数，
  返回时是移动，不额外拷一份。
- 渲染侧 `agent/client/.../tui/ui_components.cpp` 用 `const Item&` 收参，不受影响；
  `kTuiBlockNames` 里也没有这三个手势块。

### 2.3 插件动态库

`agent/plugins/*` 与 `agent/build/windows-debug/exec/plugins/*` 下的插件把
`cxx_pluginxx_ui_static` 与自己那份 `Item` 一起编进 DLL。`agentxx_ggml_tav` 的 DLL 是
20:34 编的（子模块更新之后，但用的是当时安装前缀里还没更新的库），`client_plugins`
跑到它的面板渲染时在 `pluginxx::ui::Action::empty()`（`parse.cpp:1979` ← `dumpBlocks` ←
`ClientPluginBase::blocksJson` ← `TavClientCtx::render`）报 heap-use-after-free。

## 3. 方案

1. **改 `withIndentColumns` 的签名**：`pluginxx::ui::Item&& item`，缩进为 0 时
   `return std::move(item);`；十三个调用点改成 `withIndentColumns(std::move(item), indentCols)`，
   删除 `itemOf` 里按值返回的 `withIndent` lambda。验证：`ui_items`、`tui_interrupt`。
2. **重新生成 kit**：`pwsh -NoProfile -File agent/script/gen_ui_kit.ps1`，
   确认只有 `agent/js/agentxx_ui_kit.js` 的 `apiVersion` 变化。
3. **重编 `agentxx_ggml_tav` 插件**：`cmake -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON` 配置内层构建目录，
   再编 `agentxx_ggml_tav` 目标。验证：`client_plugins`。
4. **文档**：`docs/{zh-cn,en}/design/ui-layer.md` 补手势块、`Item` 体积与插件重编的说明，
   能力段示例的 `apiVersion` 改成 6。
5. **全量回归**：`agentxx_test --log-level warn`，`boundaries` 检查停用词与接口表。

## 4. 边界与兼容

- 界面描述层的 JSON 结构只增不改：旧插件写的组件树（没有手势字段）新客户端照样能解析，
  所以没用到 UI 的插件不重编也能跑；用到 UI 且跨边界传 `Item` 的必须重编。
- `uiApiVersion` 抬到 6 只影响能力段里的数字，没有版本闸门，客户端不会因此拒收内容。
- TUI 不实现手势块：适配规则 `flatten` 已经保证"画不出来就展开子块"，不需要改渲染层。

## 5. 验证

- `agentxx_test ui_items`、`agentxx_test tui_interrupt`：栈溢出消失。
- `agentxx_test client_plugins`：插件面板渲染不再 UAF。
- 全量 `agentxx_test --log-level warn`：无 ASan 报告、无失败模块。
- `agentxx_test boundaries`：注释用词与接口表数量检查。

## 6. 风险

- 插件编译要重编 llama.cpp / stable-diffusion.cpp，耗时 20~40 分钟；失败时把
  `exec/plugins/agentxx_ggml_tav/libagentxx_ggml_tav.dll` 改名让测试跳过该段，并说明未重建。
- 内层构建目录的 `AGENTXX_ENABLE_PLUGIN_GGML_TAV` 被改成 ON，会留在缓存里；
  顶层缓存仍是 OFF，不影响常规构建。
