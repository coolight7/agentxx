# 实施记录：接入界面描述层的客户端定义

## 进度

- [x] 新增定义文件 `agent/schema/agentxx-ui-blocks.def.json`（只追加枚举取值）
- [x] 生成脚本加 `--ext-ui`，跑一次生成（`agentxx_ui_blocks.g.h` / `agentxx-ui-blocks.md`）
- [x] 安装入口 `installAgentxxUiDefinition()`，接到 `main.cpp` / `test.cpp` / FFI `create`
- [x] 用例：角色色解析与渲染、外来块忽略
- [x] 升子模块指针 + 构建 + 定向测试
- [x] 全量回归
- [x] 文档（`ui-layer.md` 中英、`docs/README.md`）

## 每一步改了什么

### 1. 定义文件与生成物

`agent/schema/agentxx-ui-blocks.def.json`：

```json
{ "schemaVersion": 2, "client": "agentxx", "blocks": [],
  "enums": { "color": ["tool", "thinking", "user", "assistant", "system"] } }
```

`blocks` 是空的：agentxx 没有专属块（`kTuiBlockNames` 全是库的基础组件）。生成物里因此没有
块表与字段表，只有 `kClientNamespace` / `kClientEnums` / `installClientBlocks()`。

`agent/script/gen_ui_kit.ps1`：加 `--ext-ui <定义文件>` 与
`--blocks-namespace 'agentxx::ui::blocks'`，把 `agentxx_ui_blocks.g.h` 摆到
`agent/lib/include/agentxx/plugin/api/`、`agentxx-ui-blocks.md` 摆到 `docs/zh-cn/design/`。
`--source-note` 也加上这份定义（生成物头部能看到两份定义文件的来源）。

重新生成时 `agentxx_ui_kit.g.h` / `agentxx_ui_kit.js` 跟着变了两行：一处是头部注释里的定义来源，
一处是 `ThemeScope` 的说明（库把 `musicxx 用 text / surface …` 换成了不点名的写法）。

### 2. 安装点

- `agent/lib/include/agentxx/plugin/client_ui_content.h`：声明
  `void installAgentxxUiDefinition();`（说明写清“没装时角色色会退回 `normal`”）。
- `agent/lib/src/plugin/client_plugin_ui_content.cpp`：包含生成的块表头，实现里调
  `agentxx::ui::blocks::installClientBlocks()`。
- 调用点三处（重复调用等价）：
  - `agent/client/main.cpp`：`main()` 里日志模块级别设置之后；
  - `agent/test/test.cpp`：跑测试模块之前（用例与正式启动同一份配置）；
  - `agent/lib/src/ffi/ffi_api.cpp`：`agentxx_ffi_create` 里（嵌入方程序不走 `main`）。

### 3. 用例

`agent/test/client/test_tui_ui_items.cpp` 新增一段：解析 `Text` 的 `color` 为 `tool` / `THINKING` /
`nope`，断言分别是 `tool` / `thinking` / `normal`；再渲染一次，断言首格前景色是主题的 `toolColor`。

`agent/test/core/test_ui_kit.cpp` 改了一处：原来拿 `musicxx.Shader` 当“本端不支持的专属块”，
现在别的客户端的块整块忽略（不是降级），样本换成 `other.Shader`，完整能力下也断言只剩 6 项；
`tuiCaps()` 里去掉按 `musicxx.Shader` 名字排除的那条。

### 4. 注释与文档

- `agent/client/include/agentxx-client/io/tui/ui_components.h` 与
  `agent/client/src/io/tui/ui_components.cpp`：能力段说明里的 `musicxx.Shader` 改成
  “别的客户端的块整块忽略 / 本命名空间里不认识的块按未知组件处理”。
- `docs/zh-cn/design/ui-layer.md` 新增 §2.1“客户端定义：语义色”（定义文件、生成物、安装点、
  没装时的表现）；`docs/en/design/ui-layer.md` 同步 §2.1，并把 `musicxx.Shader` 那句改成
  “别的客户端的块整块忽略”。
- `docs/README.md` 的生成物清单补上 `agentxx_ui_blocks.g.h` 与两份 `agentxx-ui-*.md`。

## 验证

- 构建：`cmake --build agent/build/windows-debug --config Debug --parallel 8` 成功。
- 定向：`agentxx_test ui_items ui_kit tui_ui_items boundaries ui_capabilities ui_snapshot client_plugins
  --log-level warn` → passed=1633 failed=0。
- 全量回归：`agentxx_test --log-level warn` → passed=44948 failed=0。

## 遇到的问题

- **基础组件的 `color` 不认追加取值**：库的 `parseClientFields` 会让客户端块的字段用上追加取值，
  但基础组件的 `fieldColor()` 只查编译进库的表。agentxx 没有专属块，照原样接入等于“追加了也没人用”，
  `"color":"tool"` 仍会被夹成 `normal`。在库仓库补了这一处（`fieldColor()` / `colorsOf()` 先查
  基础表、查不到再看已安装的定义，Dart 侧同形）。
- **生成物的安装循环字段名对不上**：`ClientEnumValue` 的字段叫 `name`，生成的代码写
  `entry.enumName`，编译直接失败（musicxx 没声明枚举，这条路径以前从没被编过）。库仓库把字段改名
  `enumName`，并在库用例里按生成物的写法编一遍这段循环。
- **安装调用放错了位置**：`agent/client/main.cpp` 里 `#if defined(AGENTXX_ENABLE_MIMALLOC_D)` 出现两次
  （头文件区一次、`main()` 里一次），按第一次替换会把调用丢到文件作用域，报
  `error C4430 / C2556`。改成锚定 `main()` 里那段注释。
- **boundaries 规则 15 命中库注释里的“宿主”**：库在规则 15 的检查范围内（自研 `cxx_*`），
  `client.h` 与 Dart 侧 16 处“宿主”统一改成“客户端命名空间 / `<客户端>`”。
