# 插件界面架构合并（引用订阅下沉 + agentxx 渲染/挂载重构 + musicxx 输入瘦身）

## 基准

- 日期：2026-12-15
- 提交：`8d719812`
- 难度：A
- 分类：重构

## 目标

- 把"文档里引用了哪些值 → 订阅哪些值"下沉到运行时：宿主不再自己算 `watched`，两端（C++ / Dart）同一套；
- agentxx 的内容渲染改成"运行时出文档 + 记忆化"，去掉每帧重复解析与整份快照全量求值；
- agentxx 的面板内容改成挂载驱动（不打开就不生成），对齐 musicxx 的用法；
- musicxx 的 `inputs` 只留"生成函数要读的"，绑定值靠自动订阅，旧插件不改也能跑；
- 顺带把 agentxx 四套界面重复的"求值 → 比较 → 换 rev → 通知"收成一处，kit 生成脚本合一份。

## 状态

- 已完成（批次 A 到 F 都做完，细节与提交见 `work.md`）。

## 范围

- `cxx_pluginxx_ui`：`value.*`（新增 `broadcastTableOfJson`）、`runtime.*`（按引用自动订阅、三态通知）、Dart `content_hub.dart` / 新增引用收集、夹具与两端运行器；
- agentxx：`ClientPluginManager` 的内容/快照/挂载，TUI 消费点（`status_bar.cpp` / `ui_components.cpp` / `agent_tui.cpp`），
  浮层与装饰的求值样板；FFI 只保证 `agentxx_ffi_client_ui_*` 的字段语义不变；
- musicxx：`MusicxxUiContentPipeline_c` 之外不放新逻辑；示例插件与文档改成"inputs 只写生成要读的"；
- 不做：工具行内容迁进运行时、musicxx 的 shader/纹理渲染层、跨端代理机制（那是 agentxx 自己的 client↔agent 拆分）。

## 关键决策

- **引用自动订阅是"只增能力"**：`ContentRegistration.watched` 仍保留（宿主显式声明用），运行时在结果落地后按
  `collectValueRefs` 自动补上 `refs.all`（订阅）与 `refs.live`（通知）；
- **`inputs` 的含义统一为"生成函数要读的值"**：只影响重新生成；渲染需要的其它值靠引用自动订阅与取值；
- **agentxx 可以破坏性改**（未发布）：快照结构、挂载 API 都不做兼容；
- **musicxx 保持旧插件可跑**：旧插件把绑定名字全写进 `inputs` 时行为不变（只是多生成几次），新插件可以少写；
- 库的公开 API 只增不改：自动订阅属于运行时的内部行为。

## 结论

- 结果里引用到的值由运行时自动订阅（C++ / Dart 同一套）：声明的 `inputs` 变化请插件重新生成，
  引用到的值变化只重画；宿主显式 `watched` 只留给“结果里没出现、但值变了要只重画”的 id；
- 内容渲染交给运行时：`render` 返回 `std::shared_ptr<const Document>`，按 `rev` 与引用值指纹记忆化，
  同一份输入在多次快照里是同一个对象，TUI 不再逐帧解析与适配；
- agentxx 面板改成挂载驱动：界面开 tab 才 `attachUiSlot`（引用计数，第一次挂上才激活、请求一次），
  全部关掉后 `detachUiSlot`；常驻位置仍然自动激活；
- 弹窗与工具装饰的“求值 → 比较 → 换 rev → 通知”收进 `client_ui_surface.{h,cpp}`；
  工具行与内容侧没改（工具行的版本号由缓存按写入序号给，内容侧已经用快照文本比较）；
- musicxx 的 `inputs` 只写生成函数要读的值，示例、文档与生成器同步；旧插件不改也能跑；
- kit 生成脚本合到共享库 `tools/gen_ui_kit.ps1`，agentxx 与 musicxx 的脚本只留参数与调用，
  两侧跑一次生成物无变化；
- 剩余：musicxx 应用 `extern_plugin_test.dart` 那条预先失败的用例与本次改动无关，留在那边处理；
  共享库的提交只在本地子模块克隆里，还没推 GitHub。
