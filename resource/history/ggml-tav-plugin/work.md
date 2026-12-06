# 实施记录

## 进度

- [x] 第一步：子模块与插件外壳（配置、运行时骨架、工具注册、CMake）
- [x] 第二步：共享运行时与引擎适配（llama / sd / audio）源码
- [x] 调研结论：audio.cpp 不能与 llama.cpp 共用同一份 ggml，改为独立动态库
- [x] 第三步：编译通过并修正接口差异
- [x] 第四步：llama 文本端到端（Qwen2.5-0.5B-Instruct）
- [ ] 第五步：sd.cpp 图片与 audio.cpp 语音端到端（需要对应模型）
- [ ] 第六步：文档、测试、提交记录

## 第一步：子模块与插件外壳

- 新增三个子模块（浅克隆）：
  - `third_party/llama.cpp`（含内置的 `ggml/`，不是嵌套子模块）
  - `third_party/stable-diffusion.cpp`
  - `third_party/audio.cpp`
- 新增插件目录与文件：
  - `agentxx_ggml_tav.cpp`（生命周期、配置、工具注册）
  - `tav_config.h/.cpp`（插件参数解析、模型路径与占用估算）
  - `runtime/{ggml_env,model_pool,task_queue}.{h,cpp}`、`runtime/{engine,path_util}.h`
  - `engines/{llama_engine,sd_engine,audio_engine}.{h,cpp}`
  - `plugin.yaml`、`README.md`、`CMakeLists.txt`
- `agent/plugins/CMakeLists.txt`：新增 `AGENTXX_ENABLE_PLUGIN_GGML_TAV`（默认 OFF）与加载项。

## 调研结论：ggml 复用边界

- llama.cpp 自带的 ggml 是 1.2.0；stable-diffusion.cpp 提供
  `SD_USE_SYSTEM_GGML` / `SD_USE_UPSTREAM_GGML`，可以直接复用这个目标。
  - 需要全局 `GGML_MAX_NAME=160`（sd.cpp 的静态断言），并让 `ggml` 目标的
    `SOURCE_DIR` 指向 `llama.cpp/ggml/src`（`cmake_policy(SET CMP0160 OLD)`）。
- audio.cpp 的 `external/ggml` 是 0.12.0 的分支，用到了
  `GGML_TYPE_TQ2_1`、`ggml_graph_slice`、`ggml_graph_set_n_nodes`、
  `ggml_backend_graph_region`、`ggml_backend_dev_init_with_impl` 等扩展，
  用 llama.cpp 的 ggml 编译会直接报未声明。结论：
  - 插件里只保留一份 ggml（llama.cpp 的）；
  - audio.cpp 用它自己的 ggml 单独编成 `audiocpp` 动态库，插件通过 `audiocpp.h`
    的 C ABI 调用；
  - 两个 ggml 各自在自己的动态库内，符号不冲突；调度与内存预算仍由插件统一管理。

## 已验证

- 三个工程能在同一个 CMake 配置里共存（llama + sd 共用一个 ggml，audio 由空壳目录
  接入）—— 这一步是在临时验证工程里做的，之后因为上面的结论，audio 改为独立工程。
- `stable-diffusion` 静态库与 `llama` 静态库用同一份 ggml 编译成功（Debug）。
- `audio.cpp` 用自带 ggml、`AUDIOCPP_MODEL_SET=custom` + `AUDIOCPP_MODELS=pocket_tts,sense_asr`
  成功产出 `audiocpp.dll`（Release，约 8 分钟）。

## 构建中遇到的问题

- llama.cpp 浅克隆时因长路径失败：开启 `git config --global core.longpaths true` 后补齐。
- MSVC 源码按 GBK 解码导致 audio.cpp 字符串字面量报错：单独构建时统一加 `/utf-8`；
  在插件里改为通过 `CMAKE_PROJECT_INCLUDE` 引入 `cmake/audio_utf8.cmake`。
- `GGML_PREC_DEFAULT` 在新版 ggml 改名为 `GGML_PREC_UNDEFINED`：只影响临时验证工程
  （audio 用自带 ggml 后不再需要）。
- audio 的 ExternalProject 不能用深层内层构建目录：MSBuild 文件跟踪器的 tlog 路径超过
  260 字符。构建目录改到外层构建根下（`agent/build/<cfg>/ggml-tav-audio`）。
- `stbi_write_png` 在 `stable-diffusion.lib` 里没有定义（LNK2019）：新增
  `runtime/stb_write_impl.cpp` 单独编一份实现。
- 内层构建的 `BUILD_SHARED_LIBS=ON` 让 llama.cpp 与 ggml 变成单独的 dll：插件目录内
  关掉该变量，三个上游库改为静态链接，插件只剩 `audiocpp.dll` 一个外部依赖。
- 单独运行自检程序会卡住：调试构建带 ASan，缺少 `clang_rt.asan_dynamic-x86_64.dll` 时
  弹出系统对话框而不退出。把主程序目录加进 `PATH` 即可。
- `boundaries` 提示两处：`selftest.cpp` 用了停用词 `链路`；`ggml_env.cpp` 用了
  `_WIN32`。已改为“调用路径”与 `XX_IS_WIN_D`。

## 验证结果

- 插件目标 `agentxx_ggml_tav` 编译通过，产出
  `agent/build/windows-debug/exec/plugins/agentxx_ggml_tav/libagentxx_ggml_tav.dll`（Debug，约 110MB）
  与同目录的 `audiocpp.dll`（约 15MB）、`plugin.yaml`。
- `dumpbin /dependents` 确认插件只依赖 `audiocpp.dll` 与系统库，没有 `llama.dll` / `ggml*.dll`。
- `agentxx_ggml_tav_selftest --status`：llama `1.1.1-dev`、sd `master-1199-6f3aac6`、
  audio `dev`，设备为 CPU（AMD Ryzen 5 5600G），可用内存 34.7GB。
- `--llm` 用 `resource/models/Qwen2.5-0.5B-Instruct-Q4_K_M.gguf`：13 个提示 token，
  输出 11 个 token，文本“Three primary colors are red, blue, and yellow.”。
- `--config` 用一段 JSON 验证配置解析：模型表、`kind` 推断、`policy`、`reserve_mb`
  都按预期输出。
- `--tts` 用 `resource/models/audio/pocket-tts-english-q8_0.gguf` + 内置声音 `alba`：
  输出 24kHz 单声道 WAV，2.48 秒，文件约 119KB。pocket_tts 必须给声音：内置声音读模型
  同目录的 `embeddings/<voice_id>.safetensors`，或给参考音频。
- `--asr` 用 `resource/models/audio/sensevoice-small-q8-audiocpp-v1.gguf` 识别上一步的
  WAV，结果与原文一致（“Hello from the local text to speech engine.”），语音往返链路走通。
- sense_asr 默认要用 audio.cpp 内置的 VAD，而它按“模块目录/assets/...”查找：构建时把
  `third_party/audio.cpp/assets/framework/models`（共 1.8MB）复制到插件目录旁，
  插件从任何工作目录启动都能找到。
- 自定义 VAD：模型 `args` 里的 `session-option` / 带点键变成 audio.cpp 的会话选项，
  工具参数 `vad_path` 再覆盖一次（映射为 `<family>.vad_model_path`）。
  验证方式：把插件目录的 `assets` 改名后，不带选项的 ASR 按预期报找不到 VAD；
  模型 `args` 里给 `sense_asr.vad_model_path` 后正常识别出同一句话。
- 新配置形状与 32K 上下文：`--config` 校验四个引擎的参数映射与警告；`--llm` 用默认 32K
  上下文跑通（33 秒内完成加载与生成）；`--tts` / `--asr` 重新跑通。
- `agentxx_test boundaries`：passed=22 failed=0；`agentxx_test plugins`：passed=723 failed=0。

## 配置形状调整

- 模型条目只保留 `name` / `engine` / `path`（另有池参数 `keep_resident` / `idle_release_ms` /
  `estimated_mb`），其余参数全部放进 `args`，键名跟随上游命令行：
  - `llama-cpp`：`ctx-size`、`n-gpu-layers`、`threads`、`threads-batch`、`batch-size`、
    `ubatch-size`、`n-predict`、`temp`、`top-k`、`top-p`、`seed`、`chat-template`、
    `mmap` / `mlock` / `load-mode`、`flash-attn`；
  - `stable-diffusion-cpp`：`width`、`height`、`steps`、`cfg-scale`、`seed`、`batch-count`、
    `sampling-method`、`scheduler`、`vae`、`clip-l`、`t5xxl` 等，映射到 sd 选项表键；
    其余键（含带点的）原样交给上游；
  - `audio-cpp`：`family`、`task`、`mode`、`backend`、`device`、`threads`、`language`、
    `voice-id`、`voice-ref`、`session-option`、`load-option`；带点键算会话选项。
- 引擎名改为完整写法 `llama-cpp` / `stable-diffusion-cpp` / `audio-cpp`，只认全写；
  简写、下划线键与旧参数名（含 `args` 里的池参数）按“插件未发布不保留兼容”一并删除，
  写了会给配置错误或未知键警告。
- llama 默认上下文从 4096 改为 32768（`ctx-size`），并支持 `batch-size` / `ubatch-size` /
  `threads-batch` / `load-mode` / `flash-attn` / `chat-template` 与采样默认值。
- 工具参数同步上游叫法：`n_predict`、`temp`、`top_k`、`top_p`、`seed`、`chat_template`、
  `sampling_method`、`batch_count`、`voice_ref`；旧的 `max_tokens` / `temperature` /
  `sampler` / `voice_path` 已删除，不作为别名读取。
- 参数优先级：工具参数 > 模型 `args` > 上游默认值；sd 的生成默认值先铺 `args`
  里的选项表键，再用工具显式值覆盖。

## 遗留事项

- 图像（sd.cpp）需要扩散模型，本轮未跑端到端：已开始拉取
  `second-state/stable-diffusion-v1-5-GGUF` 的 Q4_0 版本（1.5GB），到位后跑一次
  256x256、4 步的生成。
- 环境里的下载速度很低且会中途停住（HF 与 ModelScope 都一样），模型下载不属于项目工作，
  这里只靠分段续传拉取。
- GPU 后端（CUDA/Vulkan/Metal）只有构建选项，未实测。
