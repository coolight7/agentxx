# 实施记录

## 进度
- [x] 第 1 步：主程序批量询问入口（events / InterruptRequest / 权限中间件 / SessionIO / 卡片预设），2027-01-02
- [x] 第 2 步：插件接口表 ask_paths（表定义、vtable、挂载、SDK），2027-01-02
- [x] 第 3 步：文件系统插件 runWithPathPermissions 改批量询问，2027-01-02
- [x] 第 4 步：文档与测试，2027-01-02
- [x] 第 5 步：构建与全量测试验证，2027-01-02

## 第 1 步：主程序批量询问入口

- `agent/lib/include/agentxx/event/events.h`
  - `RequestPermission` 追加 `std::vector<std::string> targets`：多个目标合并成一次询问时填写，
    `target` 留空；单个目标仍只用 `target`。`RespPermission.remember` 注释补批量语义（每个目标各一条规则）。
- `agent/lib/include/agentxx/feature/points_interrupt.h`、`agent/lib/src/feature/points_interrupt.cpp`
  - `InterruptRequest` 追加 `targets`；JSON 只写非空字段，`fromJson` 读可选字符串数组。
- `agent/lib/include/agentxx/middlewares/permission.h`、`src/middlewares/permission.cpp`
  - 抽出 `requestPermissionForTargets`（一批目标共用一次询问）：处理链与总线请求按单/多目标
    分填 `target` / `targets`；`remember` 给每个目标各注册一条规则；`allowAll` 同原来。
  - `requestPermission` 按单元素列表委托，签名与行为不变。
  - 新增公开 `askPathPermissions`：逐条规范化并 `decideTarget`，`Allow` / `Deny` 直接给结论，
    `Ask` 去重后合并成一次询问，允许记 `Allow`，拒绝或问不到人记 `Deny`。
- `agent/lib/src/agent/io/session_io.cpp`：权限卡片在有 `targets` 时走多目标重载，`arg.arg` 带
  `targets` 数组。
- `agent/lib/include/agentxx/ui_desc/interrupt_presets.h`、`src/ui_desc/interrupt_presets.cpp`
  - `permissionCard` 新增多目标重载：前 20 条目标逐条列出，超出写 `• … (+N)`；
    `summary.detail` 单目标为路径，多目标为 `首个目标 (+N)`；有目录目标时附 `interrupt.rememberDir`。

## 第 2 步：插件接口表 ask_paths

- `agent/lib/include/agentxx/plugin/api/plugin_api.h`：权限表 v4（`MIN_VERSION` = 4，
  `BASELINE_SIZE` = `sizeof`；旧插件无需兼容，基线与最低版本重置），
  表尾追加 `ask_paths`，新结构 `AgentxxPluginPermissionAskPathsQuery`（多 `tool_name` /
  `arguments_json`）与基线宏。
- `agent/lib/include/agentxx/plugin/api/plugin_spec.h`：新结构的 `SpecBaseline` 特化。
- `agent/lib/src/plugin/plugin_vtable_common.h`：`deferredScopedTableCall` 从
  `plugin_vtable_session.cpp` 搬来共用（能挂起等协程的完成通道）。
- `agent/lib/src/plugin/plugin_vtable_permission.cpp`：实现 `xx_ask_paths`（校验同 `check_paths`，
  判定数组 JSON 文本交回），登记到 `g_interfacePermission`。
- `agent/lib/include/agentxx/plugin/plugin_mount.h`、`src/plugin/plugin_manager_adapters.cpp`：
  `PluginMount::askPermissionPaths` → 中间件 `askPathPermissions`，返回值转成 0/1。
- `agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`：`askPathPermissionsAsync`，
  权限表不可用或调用失败时返回空数组。

## 第 3 步：文件系统插件

- `agent/plugins/agentxx_filesystem/agentxx_filesystem.cpp`：
  `runWithPathPermissions` 增加 `toolName` / `argumentsJson`，list / glob / grep 分别传
  `kNameList` / `kNameGlob` / `kNameGrep` 与 `args_json`。
  - 先 `checkPathDecisionsAsync` 一次查全部候选（`PathRecorder` 上限 8192 < 单批 16384）；
  - 查询不可用（长度不符）仍跳过过滤（原行为）；
  - 收集 `Ask`（去重）一次 `askPathPermissionsAsync`；成功则按应答改写成 `Allow` / `Deny`；
    失败或无人应答则保持 `Ask`，按未获批准过滤。

## 第 4 步：文档与测试

- 文档：`docs/zh-cn/design/plugins.md`（接口表行、§8 权限约定、中断处理链字段）、
  `security.md` §2.3、`index.md` 权限判定一节、`ffi.md` 卡片约定；`docs/en/design/` 对应页同步。
- 测试：
  - `test_interrupt_bus.cpp`：新增 `test_permission_ask_paths_batch`（混合路径只问一次、
    卡片只列未获批准目标、remember 给各目标注册规则、拒绝整批记 Deny、无总线按拒绝）；
  - `test_interrupt_ui.cpp`：新增 `test_preset_permission_card_multi_targets`（目标行、
    目录提示行、超过 20 条的截断行）；
  - `test_plugins.cpp` 38d-4 新增 (5b)：`ask_paths` 成员存在、非法入参不受理、
    list 端到端（ask 模式一次询问含 11 个未获批准条目、允许后出现、拒绝后过滤）；
  - `test_boundaries.cpp`：成员清单加 `ask_paths`；
  - `test_plugin_abi_c17.c`：权限表版本断言改 4，补新入参结构对齐检查。

## 第 5 步：构建与验证

- 构建：`cmake --build agent/build/linux-debug --config Debug --parallel 8`，成功。
- 定向测试（`--log-level warn`）：
  - `permission interrupt_bus interrupt_ui`：715 通过，0 失败；
  - `boundaries filesystem`：321 通过，0 失败；
  - `plugins`：758 通过，0 失败，1 跳过；
  - `plugin_runtime`：849 通过，0 失败；
  - `acp`：单独跑 3 次通过。
- 全量测试：
  - 第 1 次 `passed=56721 failed=1`，失败的是 `plugin_runtime` 里权限表版本断言
    （`test_plugin_abi_c17.c` 还写着 3），改为 4 后通过；
  - 第 2 次在 `acp` 模块段内 SIGSEGV（退出 139），崩溃栈是
    `utilxx::HttpServer::serve` 协程帧在 `io_context` 析构时被销毁，与本次改动无关，
    单独跑 `acp` 3 次都通过，按偶发问题处理，未修复；
  - 第 3 次 `EXIT=0`：`passed=56722 failed=0 skipped=4`（跳过的是
    `screen_capture` / `text_selection` / `http` / `plugins` 各 1 条）。
- 按用户确认的“有破坏性重构未发布，不兼容旧版本与旧插件”，把权限表 v4 改成破坏性
  重置（`MIN_VERSION` = 4、`BASELINE_SIZE` = `sizeof`），去掉 `interfaceHas` 判定与
  文档里的旧插件兼容说法；重新构建（含插件）、定向测试（`permission` / `interrupt_bus` /
  `interrupt_ui` / `plugin_runtime` / `plugins` / `boundaries` / `filesystem`）与全量
  测试均通过：`EXIT=0`，`passed=56722 failed=0 skipped=4`。

## 遗留事项
- JS SDK 暂未暴露 `ask_paths`，需要时再补生成配置与示例。
- ask 模式下对工作目录外的目录调用 list / glob / grep 会提示两次：先问声明的参数路径
  （`path` / `file_patterns`），再问枚举出的未获批准条目（一张卡片）。若希望只弹一次，
  可后续去掉这三个工具的参数级目标，或让条目询问沿用当次批准结果。
