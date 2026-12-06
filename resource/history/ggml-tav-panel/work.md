# 完成情况

## 改动文件

- 新增 `agent/plugins/agentxx_ggml_tav/tav_panel.h` / `tav_panel.cpp`：快照结构、JSON
  读写（结构版本 `v` = 1）、面板组件摆放。两边共用的协议层，不引用引擎与模型池。
- 新增 `tav_panel_source.h` / `tav_panel_source.cpp`：由配置 + 模型池 + 队列组装快照，
  每个模型整理成"标签 / 值"的参数行（文件、引擎、上下文、采样、尺寸、模型族、占用、
  常驻与空闲释放、最近使用、上次错误）。
- 新增 `tav_client.cpp`：client 端入口，注册 `panel` 插槽内容（id
  `agentxx_ggml_tav.models`，标题「本地推理」），订阅快照频道，客户端就绪 / 重连时
  请求刷新。
- `agentxx_ggml_tav.cpp`：面板发布器（脏标记 + `request_driver` ticket + 主程序 IO
  线程发布）、订阅 `agentxx.client.plugin.agentxx_ggml_tav.refresh` 与
  `agentxx.agent.host.client_attached`、队列变更挂钩、挂载时补一份、stop 时取消 ticket；
  版本抬到 0.2.0。
- `runtime/model_pool.*`：加 `ModelState` / `states()`；`releaseIdle` 返回是否真的释放了
  模型（空闲循环每 500ms 一次，不释放时不该刷新面板）。
- `runtime/task_queue.*`：加 `QueueState` / `state()`、`setChangeHook`，在提交 / 取任务 /
  模型加载完 / 任务结束 / 空闲释放时通知；`statusJson` 复用 `state()`。
- `selftest.cpp`：加 `--panel`（打印快照 JSON，不加载模型），配置读取抽成
  `readConfigText`。
- `CMakeLists.txt`：新源文件进插件与自检目标；`audiocpp.dll` 只复制到插件目录
  （后续改成主程序从插件目录找依赖，见文末）。
- `plugin.yaml`：版本 0.2.0，描述补上面板。
- `agent/test/plugin/test_client_plugins.cpp`：新增 13c 分组（加载真实插件、断言标题 /
  等待提示 / 折叠 / 摘要 / 参数 / 坏载荷容错 / 刷新主题 / 卸载清理），插件未构建时跳过。
- 文档：`docs/zh-cn/design/plugins.md` §24.2、§24.4、§24.5 与插件 README、
  `agentxx-config.yaml` 的插件注释。
- 记录：`resource/history/ggml-tav-panel/`。

## 验证

- 构建：`agentxx_ggml_tav`、`agentxx_ggml_tav_selftest`、`agentxx_test` 均通过。
- `--panel`：三个模型（llama / audio / 参数写错）输出正确，`estimatedMb` 保留一位小数，
  写错的键进 `errors` 且面板只显示条数。
- `agentxx_test client_plugins`：972 项通过（含 13c 面板用例）。
- `agentxx_test plugins`：723 项通过；`boundaries`：22 项通过。
- 真实进程：`agentxx --dump-config` 加载插件（v0.2.0、5 个工具、事件订阅 3 条），
  `agentxx stdio` 里 client 插件加载/卸载正常。
- 未做图形化的 TUI 目视检查：面板文档内容由 13c 用例断言，`Collapse` 的点击展开由终端
  渲染层按 id 维护（已有实现）。

## 遗留

- 端到端只在文本/音频上跑过推理；图像仍需扩散模型。
- GPU 后端、Linux/macOS 未实测。

## 追加: 依赖只放插件目录 + 行首加载动画

### 改动文件

- `agent/third_party/cxx_pluginxx/src/loader.cpp`：Windows 上用
  `GetFullPathNameW` 取绝对路径后调 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)`，
  依赖从插件所在目录开始找；取不到绝对路径时回退 `LoadLibraryW`。
- `agent/plugins/agentxx_ggml_tav/CMakeLists.txt`：删掉 Windows 把 `audiocpp.dll` 复制到
  主程序目录的 POST_BUILD，只保留复制到插件目录。
- `tav_panel.h`：`PanelModelView` 加 `running`；新增 `kPanelToggleAction`（`ggml_tav.toggle`）、
  `kPanelAnimationMs`（120）、`PanelViewState`（客户端记的展开表）。
- `tav_panel.cpp`：模型行不再用 `Collapse`，改成带动作的 `Text`：行首 `+` / `-`，推理中换成
  10 帧 braille 动画（按快照 `tick` 取帧），标题在推理中写「运行中」；展开体缩进两格。
- `tav_panel_source.cpp`：`running = state->loading || state->refs > 0`。
- `tav_client.cpp`：注册 `ggml_tav.toggle` 动作（切换 `view.expanded` 后重推），
  `clientBindAction` 绑到 kit 的 `ActionController`。
- `agentxx_ggml_tav.cpp`：动画循环（`ctx.spawn` + `sleepAsync`，与 `system_monitor`
  同写法，有任务在执行时每 120ms 打脏标记）、`start` 里拉起、`stop` 置 `started` 后
  循环自行退出。
- `agent/test/plugin/test_client_plugins.cpp`：13c 断言改为 `+ asr-local` / `⠸ qwen-local` /
  「运行中」/ `ggml_tav.toggle`，再用 `dispatchAction` 验证展开与 `- asr-local`。
- 文档：`docs/zh-cn/design/plugins.md` §14 产物布局、§24.2、§24.5；
  `docs/en/design/plugins.md` 产物布局；插件 `README.md`。

### 验证

- `client_plugins`：976 项通过（13c 含动画帧、点击展开、错误文本）。
- `plugins`：723 项通过；`boundaries`：22 项通过。
- 删除 `exec/audiocpp.dll` 后插件仍能加载（`client_plugins` 13c 加载真实插件成功）；
  临时改名插件目录里的 `audiocpp.dll` 复测，加载报 error 126 且 13c 失败，说明依赖确实
  只从插件目录取。
- `--panel` 快照出现 `running` 字段（`false`）；真实进程 `agentxx server` 加载 v0.2.0
  插件，启动后推了 5 份快照（配置变化与客户端请求），`stop` 后进程正常退出。

### 遗留

- 本机没有模型文件，推理期间的 120ms 推送节奏与「运行中」只在客户端渲染用例里验证过，
  没跑过真实推理。
- TUI 目视（动画观感）未做。
