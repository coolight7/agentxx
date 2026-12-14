# 插件界面架构合并（引用订阅下沉 + agentxx 渲染/挂载重构 + musicxx 输入瘦身）

## 目标

- 把"文档里引用了哪些值 → 订阅哪些值"下沉到运行时：宿主不再自己算 `watched`，两端（C++ / Dart）同一套；
- agentxx 的内容渲染改成"运行时出文档 + 记忆化"，去掉每帧重复解析与整份快照全量求值；
- agentxx 的面板内容改成挂载驱动（不打开就不生成），对齐 musicxx 的用法；
- musicxx 的 `inputs` 只留"生成函数要读的"，绑定值靠自动订阅，旧插件不改也能跑；
- 顺带把 agentxx 四套界面重复的"求值 → 比较 → 换 rev → 通知"收成一处，kit 生成脚本合一份。

## 状态

- 进行中（见 `work.md` 的进度）。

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

- 待补。
