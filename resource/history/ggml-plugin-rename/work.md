# 实施记录

## 进度
- [x] 移动目录并修复子模块接线
- [x] 改文件名、命名空间与名字常量
- [x] 改构建、配置示例与测试
- [x] 同步文档
- [x] 构建与测试验证
- [x] 写 OCR 插件的 Vulkan 分析

## 移动目录与子模块
- `agent/plugins/agentxx_ggml_tav` → `agent/plugins/agentxx_ggml`（文件系统移动，再 `git add -A`
  让 Git 记成重命名）。
- `.git/modules/agent/plugins/agentxx_ggml_tav` → `.../agentxx_ggml`；
  `third_party/llama.cpp/.git`、`stable-diffusion.cpp/.git` 的 `gitdir` 与两个模块 `config`
  的 `core.worktree` 同步改到新路径；`.git/config` 里三条 `submodule.<路径>` 段名也改掉。
- `.gitmodules` 三条 section 名与 path 改成新目录。
- 验证：`git submodule status --recursive` 三个上游子模块在原提交上、无报错，audio.cpp
  自带的 `.git` 目录跟着目录走。

## 改名字

替换规则（大小写敏感）：
- `ggml_tav` → `ggml`（覆盖 `agentxx_ggml_tav`、`ggml_tav_status`、`ggml_tav.toggle`、
  `agentxx_ggml_tav_selftest`、面板 id / 频道 / 动作名）
- `GGML_TAV` → `GGML`（CMake 开关与选项）
- `ggml-tav-audio` → `ggml-audio`、`ggml-tav-client` → `ggml-client`（日志 tag）
- `_TAV_` → `_GGML_`（CMake 局部变量）
- `TAV_SELFTEST_*` → `GGML_SELFTEST_*`（自检程序环境变量）
- 面板折叠项 id `tav:` → `ggml:`

改了这些文件：
- `agentxx_ggml_tav.cpp` → `agentxx_ggml.cpp`（`git mv`），命名空间 `agentxx_ggml_tav`
  → `agentxx_ggml`；`kPluginName`、`kToolStatus`、导出名与描述。
- `tav_client.cpp`（client 入口名、日志 tag、命名空间引用）。
- `tav_panel.h`（面板 id / 频道 / 动作 / 控制频道）、`tav_panel.cpp`（折叠 id）。
- `tav_config.*`、`tav_panel_source.*`、`engines/*`、`runtime/*`、`selftest.cpp`（命名空间）。
- `plugin.yaml`：`name`、`entry`、`version` 0.2.0 → 0.3.0；两个导出宏里的版本同步。
- 插件 `CMakeLists.txt`：`PLUGIN_NAME`、选项名、`_GGML_*` 变量、audio 外部构建目录
  `{build}/ggml-audio`、源文件列表、自检目标名。
- `agent/plugins/CMakeLists.txt`：`AGENTXX_ENABLE_PLUGIN_GGML` 与 `agentxx_load_plugin(...)`。
- `agentxx-config.yaml`：注释与 `plugin.list[].path`。

保留不改：`tav_config.*` / `tav_panel.*` / `tav_panel_source.*` / `tav_client.cpp` 的文件名与
`TavConfig` / `TavPluginCtx` / `TavClientCtx` 等类型名（TAV 指文本 / 音频 / 图像这套能力）。

## 配置与测试
- `agentxx-config.yaml`：注释、目标名、产物目录、工具名、插件路径。
- `agent/test/plugin/test_client_plugins.cpp` 13c 分组：插件名、面板 id、频道、动作名、
  局部变量名（`tavPath` / `tavPanel` / `tavInst` → `ggml*`）。
- 顺手修了这组里 6 条本来就失败的断言：面板早就改成顶部只写排队状态、折叠 id 改成
  `tav:`（现在 `ggml:`），测试还在断言旧的"内存 / 系统 / 队列"两行与 `model:` id。
  改之前先跑了一遍，确认失败正是这 6 条（`passed=980 failed=6`）。

## 文档
- `docs/zh-cn/design/plugins.md`：§14 两处、§24 整节（标题、构建路径、开关、工具名、
  自检程序名、面板 id 与频道、README 链接）。
- `docs/zh-cn/design/tui.md`、`docs/zh-cn/design/ui-layer.md`（两处）、
  `docs/en/design/plugins.md`（两处）、`docs/en/design/ui-layer.md`（两处）。
- 插件 `README.md`：全部改名，末尾加"从 agentxx_ggml_tav 改名"一节，写清升级要改的三处。
- §24.5 里"顶部两行是内存与队列摘要"与代码不符，按现在的面板改成"顶部一行写运行状态"。

## 构建与测试
- inner lib 构建（`agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build`）
  用 `cmake -S agent/lib -B <build> -DAGENTXX_ENABLE_PLUGIN_GGML=ON` 重配，新目标
  `agentxx_ggml` 及其 `agentxx_ggml_audiocpp` / `agentxx_ggml_selftest` 出现。
- 第一次 `build_plugins.ps1 agentxx_ggml` 失败在 audio.cpp 的外部配置：
  `Could NOT find Vulkan (missing: Vulkan_LIBRARY Vulkan_INCLUDE_DIR glslc)`。
  原因是当前 shell 没有 `VULKAN_SDK`，而嵌套构建不会继承外层缓存里的 Vulkan 路径。
  设 `VULKAN_SDK=D:/0Acoolight/App/vulkansdk/1.4` 后重跑。
- 第二次失败在 llama.cpp 的 Vulkan 着色器生成工程：它的构建缓存还在旧的
  `agentxx_ggml_tav` 源路径上（`CMake error ... does not match the source ... used to
  generate cache`）。删掉 `agent/build/windows-debug/ep/Build/vulkan-shaders-gen`；
  下一次报“系统找不到指定的路径”，因为 EP 的 configure 步骤先 `cd` 进这个目录，
  而 mkdir 步骤的戳记还在、不会重建目录。手工建回空目录后编译通过。
- 结果：`exec/plugins/agentxx_ggml/` 下有 `libagentxx_ggml.dll`、`audiocpp.dll`、
  `plugin.yaml`、`assets`；删掉旧的 `agentxx_plugins_builtin/agentxx_ggml_tav` 构建目录后
  `build_plugins.ps1 -List` 只剩 `agentxx_ggml`。
- `agentxx_ggml_selftest --status` 正常输出：llama 1.1.1-dev / sd master-1199 /
  audio dev，Vulkan 识别到 2 块卡（AMD 核显与 RTX 4060 Ti）。

## 测试结果（Debug，Windows）
- `agentxx_test client_plugins`：passed=987 failed=0（改之前是 980/6）。
- `agentxx_test plugins boundaries`：passed=745 failed=0（plugins 723、boundaries 22）。
- 测试二进制直接编在 `agentxx_test_repo-build/Debug/`，这里手工复制到 `exec/` 后运行
  （外层 INSTALL 步骤平时负责这件事）。


## OCR 的 Vulkan 分析
- 新增 `resource/history/paddle-ocr-vulkan/`（`index.md` 与 `plan.md`）：先做 ORT 的
  WebGPU 插件 EP（底层 Dawn 在 Windows / Linux / Android 走 Vulkan），模型不动；
  不达标再把 det + rec 迁到 ncnn / MNN。
