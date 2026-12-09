# 计划：把 agentxx_ggml_tav 插件改名为 agentxx_ggml

## 1. 背景

插件最早只做文本 / 音频 / 图像（TAV）推理，名字里带着这段缩写。现在它已经是一个通用的
本地 ggml 推理插件：文本、语音、图像三类引擎，设备表、模型池、内存预算、任务队列、
侧边栏面板都在里面，再加能力时名字继续沿用旧缩写只会误导。

不改名的代价：配置示例、工具名、事件主题、面板 id 里到处是 `ggml_tav`，使用者要先知道
这段历史才能读懂名字。

## 2. 现状调查

### 2.1 目录与子模块

- `agent/plugins/agentxx_ggml_tav/`：插件源码、`cmake/`、`runtime/`、`engines/`、
  `third_party/`、自检程序。
- `third_party/llama.cpp`、`third_party/stable-diffusion.cpp` 是标准子模块：工作区里只有
  `.git` 文件，真正的 git 目录在 `.git/modules/agent/plugins/agentxx_ggml_tav/third_party/<名字>`，
  并且模块配置里写了绝对定位用的 `core.worktree`。
- `third_party/audio.cpp` 自带一份完整 `.git` 目录，跟着目录移动即可。
- `.gitmodules` 有三条对应路径与 section 名。

### 2.2 插件名出现的位置

| 位置 | 内容 |
|---|---|
| `agent/plugins/CMakeLists.txt:49` | 选项 `AGENTXX_ENABLE_PLUGIN_GGML_TAV` |
| `agent/plugins/CMakeLists.txt:356` | `agentxx_load_plugin(agentxx_ggml_tav ...)` |
| 插件 `CMakeLists.txt:11` | `set(PLUGIN_NAME agentxx_ggml_tav)` |
| 插件 `CMakeLists.txt:38-46` | 构建选项 `AGENTXX_GGML_TAV_*` |
| 插件 `CMakeLists.txt:120-122` | audio.cpp 外部构建目录 `{build}/ggml-tav-audio` |
| `agentxx_ggml_tav.cpp:40` | `kPluginName` |
| `agentxx_ggml_tav.cpp:41` | 工具名 `ggml_tav_status` |
| `agentxx_ggml_tav.cpp:1164/1168` | `agentxx_plugin_agent_get_info` 的 name 与描述 |
| `tav_client.cpp:406` | client 入口的 name |
| `tav_panel.h:26/30/34/38/42/45` | 面板 id、快照频道、刷新频道、两个动作名、控制频道 |

### 2.3 C++ 命名空间

`agentxx_ggml_tav` 出现在 `engines/*`、`runtime/*`、`tav_config.*`、`tav_panel.*`、
`tav_panel_source.*`、`tav_client.cpp`、`selftest.cpp`，共 15 个文件（每个文件两处：
打开与关闭）。

### 2.4 配置、测试、文档

- `agentxx-config.yaml:506-514`：注释与 `plugin.list[].path`。
- `agent/test/plugin/test_client_plugins.cpp:2076-2200`：13c 分组，按插件名找目录、订阅
  面板 id、断言刷新主题、卸载。
- `docs/zh-cn/design/plugins.md` §14 两处、§24 整节；`docs/zh-cn/design/tui.md` 一处；
  `docs/zh-cn/design/ui-layer.md` 两处；`docs/en/design/plugins.md` 两处；
  `docs/en/design/ui-layer.md` 两处。
- `agent/script/build_plugins.ps1` / `.sh` 按构建树里的目标名枚举插件，不写死名字，不用改。

### 2.5 约束

- `resource/history/` 是历史记录，旧记录里的 `agentxx_ggml_tav` 按事实保留。
- 子模块的 git 目录路径随目录名变化，必须一起改，否则 `git submodule status` 报错、
  构建时找不到源码。
- audio.cpp 的外部构建目录名改变后，它记录的源目录与新路径不一致，第一次必须重新配置
  并全量重编；旧目录留着也不会被用到。
- 插件名属于对外变化：配置里的 `path`、面板 id、事件主题、工具名都会变，旧配置需要手改。

## 3. 方案

1. **移动目录**：`git mv agent/plugins/agentxx_ggml_tav agent/plugins/agentxx_ggml`，
   然后把 `.git/modules/agent/plugins/agentxx_ggml_tav` 移到新路径，改写两个 `.git`
   文件里的 `gitdir` 与两个模块配置里的 `core.worktree`，最后用 `git submodule status`
   确认三个子模块干净。
2. **改文件名与命名空间**：`agentxx_ggml_tav.cpp` → `agentxx_ggml.cpp`；
   `agentxx_ggml_tav` → `agentxx_ggml`（命名空间、名字常量、注释）。
3. **改名字常量**：`ggml_tav_status` → `ggml_status`，面板 id `agentxx_ggml.models`，
   频道 `plugin.agentxx_ggml.panel` / `plugin.agentxx_ggml.control` /
   `agentxx.client.plugin.agentxx_ggml.refresh`，动作 `agentxx_ggml.device_picker` /
   `agentxx_ggml.set_device`。
4. **改构建**：`PLUGIN_NAME`、开关名 `AGENTXX_ENABLE_PLUGIN_GGML`、内部选项
   `AGENTXX_GGML_*`、局部变量 `_TAV_*` → `_GGML_*`、audio 外部构建目录
   `{build}/ggml-audio`、源文件列表。
5. **改配置与测试**：`agentxx-config.yaml` 与 `test_client_plugins.cpp` 13c 分组。
6. **改文档**：zh-cn 为主，en 的两处说明同步；插件 README 全部改名。
7. **验证**：inner lib 构建用 `-DAGENTXX_ENABLE_PLUGIN_GGML=ON` 重配，
   `build_plugins.ps1 agentxx_ggml` 编译，跑 `client_plugins` 与 `plugins` 测试。

保留不改：`tav_*` 文件名与 `Tav*` 类型名（TAV 指文本 / 音频 / 图像这套能力），
`resource/history/` 里的旧记录。

## 4. 边界与兼容

- 对外可见的变化：插件目录名、动态库名（`libagentxx_ggml.dll/.so`）、`plugin.yaml` 的
  `name` / `entry`、工具名、面板 id、四个事件与动作名、CMake 开关名。
- 旧配置不会自动迁移：`plugin.list[].path` 指向旧目录时插件加载不到；旧工具名调用会
  返回未知工具。README 与设计文档里写一句，让使用者知道要改哪两处。
- 旧构建产物 `exec/plugins/agentxx_ggml_tav/` 不会被删除，也不会再更新；重新构建后使用
  新目录，旧目录可手工删除。
- 不改 plugin API 版本、不改接口表，插件与主程序的接口约定不变。

## 5. 验证

- `git submodule status`：三个上游子模块仍在原提交上，无报错。
- inner lib 构建重配后 `agentxx_plugins_builtin/agentxx_ggml` 目标存在。
- `pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_ggml` 成功，产物在
  `agent/build/windows-debug/exec/plugins/agentxx_ggml/`。
- `agentxx_test client_plugins`：13c 分组按新名字找到插件，面板标题与内容断言通过。
- `agentxx_test plugins`：插件加载与工具注册通过。
- `agentxx_test boundaries`：命名与用词规则不受影响。

## 6. 风险

- 子模块接线改错：报“not a git repository”或构建时找不到 `third_party/llama.cpp`。
  回滚方式是把目录与 `.git/modules` 路径改回原名。
- 全量重编耗时较长：三个上游 + Vulkan 着色器都要重编。
- 事件主题改名后，新旧版本混跑会收不到面板数据；同一份代码一起换，不做跨版本兼容。
