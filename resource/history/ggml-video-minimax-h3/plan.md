# 计划：ggml 插件完整模型支持与 MiniMax-H3 视频生成

## 1. 背景

agentxx_ggml 插件同时包了 llama.cpp（文本）、stable-diffusion.cpp（图片 / 视频）、
audio.cpp（语音）。audio.cpp 按 `AUDIOCPP_MODEL_SET=full` 编了全部模型族；sd.cpp 与
llama.cpp 没有“模型族编译开关”，但插件给 sd.cpp 传了 `SD_USE_UPSTREAM_GGML=ON`
（为了共用 llama.cpp 的 ggml）和 `SD_WEBP=OFF` / `SD_WEBM=OFF`，这两处直接砍掉了
一部分模型与媒体格式支持。插件目前只有图片生成，没有视频生成，MiniMax-H3 这类
视频模型用不了。

## 2. 现状调查

### 2.1 插件构建（`agent/plugins/agentxx_ggml/CMakeLists.txt`）

- llama.cpp：`add_subdirectory(third_party/llama.cpp)`，`LLAMA_BUILD_TESTS/EXAMPLES/SERVER/TOOLS/COMMON OFF`，
  `GGML_VULKAN` / `GGML_METAL` 跟插件选项走，`GGML_BACKEND_DL OFF`。所有模型架构都在
  `src/llama-model.cpp` 的 switch 里无条件编译，没有模型族开关；`tools/mtmd`（多模态）
  随 `LLAMA_BUILD_TOOLS OFF` 不编。
- stable-diffusion.cpp：`add_subdirectory(third_party/stable-diffusion.cpp)` 静态链接进插件，
  `SD_USE_SYSTEM_GGML=ON`、`SD_USE_UPSTREAM_GGML=ON`、`SD_GGML_SOURCE_DIR=third_party/llama.cpp/ggml`、
  `SD_WEBP=OFF`、`SD_WEBM=OFF`、`SD_USE_SYSTEM_GGML` 复用 llama 的 ggml。
  模型源码 `src/model/*/*.cpp` 全部在 `SD_LIB_SOURCES` 的 glob 里，模型族本身是全的。
- `SD_USE_UPSTREAM_GGML=ON` 的后果（`docs/guides/int8_convrot.md:14`、
  `docs/guides/quantization_and_gguf.md:10`、`docs/development/ggml_extensions.md:243`）：
  - INT8 convrot / W4A4 / W4A8 模型（safetensors）加载时报错，直接不能用；
  - F8 GGUF 被拒，F8 safetensors 一律当 F16 载入（显存翻倍）；
  - `src/core/cuda|vulkan|metal` 的扩展算子、SageAttention、CuTe attention 不注册。
- `SD_WEBP=OFF` / `SD_WEBM=OFF`：`video::save` / `video::load` 少了 WebP / WebM 两种容器，
  参考视频与输出格式只用得到 AVI（或 FFmpeg 外部程序）。
- audio.cpp：`ExternalProject` 单独配置，`AUDIOCPP_MODEL_SET=full`，产出 `audiocpp.dll`，
  插件链接导入库并把 DLL 复制到插件目录（`_GGML_AUDIO_BUILD` = `<构建根>/ggml-audio`）。

### 2.2 视频生成

- sd.cpp C 接口：`sd_vid_gen_opt_create` / `sd_generate_video` / `sd_result_get_video` /
  `sd_result_get_audio` / `sd_result_get_fps` / `sd_result_get_kind`。选项键：
  `diffusion_model_path`、`vae_path`、`audio_vae_path`、`llm_path`、`llm_vision_path`、
  `embeddings_connectors_path`、`fps`、`video_frames`、`width`、`height`、
  `sample.steps`、`sample.guidance.txt_cfg`、`seed`、`sample.method` 等
  （`third_party/stable-diffusion.cpp/docs/guides/c_api.md`）。
- 上下文选项 `model_path` 与 `diffusion_model_path` 二选一（`src/api/generation.cpp:76`）。
- 保存视频：C 接口只给张量，没有保存函数；DGL 有 `video::save(path, video, audio=...)`，
  通过 `sd_ctx_get_dgl_ctx()` + `sd_dgl_run()` 可以把结果张量当输入交给它写文件。
- MiniMax-H3 在 sd.cpp 里的要求（`src/conditioning/llm_conditioner.cpp:115-140`）：
  文本编码器固定按 `LLMArch::QWEN3_VL` 加载；
  - 带 P-H3 connector：要求 Qwen3-VL-4B（36 层、hidden 2560）；
  - 带 ClipProj（`embeddings_connectors_path`）：hidden 交给 ClipProj 的输入维度；
  - 都不带：只接受 hidden 5120 且 50/64 层的 MiniMax-H3 版 Qwen3-VL-32B，
    hidden 2560 提示要 P-H3 / ClipProj，hidden 4096 提示要 ClipProj。
- 版本识别（`src/model_loader.cpp:607`）：扩散模型张量名带
  `model.diffusion_model.` 前缀的 `video_patch_proj.weight` + `condition_proj.weight`，
  有 `audio_patch_proj.weight` 判为 `VERSION_MINIMAX_H3`。

### 2.3 本地模型文件

- `D:\0Acoolight\ai\minimax-h3\minimax_h3_fl2va_pruned-Q4_K.gguf`（11.4 GB，扩散模型，张量名无前缀）
- `D:\0Acoolight\ai\minimax-h3\minimax_h3_ref2va_pruned-Q4_K.gguf`（11.4 GB）
- `D:\0Acoolight\ai\minimax-h3\qwen3vl_32b_minimax_h3-Q2_K_M.gguf`（13.1 GB，含 `visual.*` 视觉塔）
- `D:\0Acoolight\ai\qwen3.5-9B-GGUF\Qwen3.5-9B-UD-Q4_K_XL.gguf`（arch `qwen35`，hidden 4096、32 层，
  24 层线性注意力 + 8 层全注意力）与 `mmproj-F16.gguf`（vision，projector `qwen3vl_merger`）
- 缺 MiniMax-H3 的视频 VAE 与音频 VAE，从 `Comfy-Org/MiniMax-H3` 下载
  `minimax_h3_video_vae_fp16.safetensors`（5.2 GB）与 `minimax_h3_audio_vae_fp32.safetensors`（0.6 GB）。

### 2.4 文本模型与 sd 文本编码器

- 插件 llama.cpp 引擎：`engines/llama_engine.cpp`，只做文本生成，一条模型一个 `path`。
- 插件 sd 引擎：`engines/sd_engine.cpp:load()` 只设 `model_path` / `n_threads` / `backend`，
  再 `applyOptions(options, spec.options)` 把 `args` 里剩下的键原样设进选项表；
  没有视频接口，`ImageModel` 只有 `generate`。
- 模型池 `runtime/model_pool.cpp:loadEntry()` 按 `spec.engine` 分派 `loadLlm` / `loadImage` / `loadAudio`。

## 3. 方案

### 步骤 1：sd.cpp 改为独立动态库 + 补丁版 ggml（完整模型支持）

- 初始化子模块 `stable-diffusion.cpp/ggml`、`thirdparty/libwebp`、`thirdparty/libwebm`。
- `CMakeLists.txt` 去掉 `add_subdirectory(stable-diffusion.cpp)`，改成
  `ExternalProject_Add(agentxx_ggml_sdcpp ...)`：
  - `-DSD_BUILD_SHARED_LIBS=ON -DSD_BUILD_EXAMPLES=OFF -DSD_BUILD_PCH=OFF`
  - `-DSD_USE_UPSTREAM_GGML=OFF`（用 sd.cpp 自带补丁版 ggml，模型支持全开）
  - `-DSD_WEBP=ON -DSD_WEBM=ON`（子模块存在时），Vulkan / Metal 跟插件选项
  - 构建目录 `<构建根>/ggml-sd`（`AGENTXX_GGML_SD_BUILD_DIR` 可覆盖），与 audio.cpp 一致
- 插件链接 `stable-diffusion.lib` 导入库，复制 `stable-diffusion.dll` 到插件目录。
- selftest 同样改链接导入库。
- 验证：重编插件，`agentxx_ggml_selftest --status` 打印 sd 版本，能加载以前被拒的模型。

### 步骤 2：视频生成

- `tav_config.h`：`ModelKind` 加 `Video`；`ModelSpec` 加 `llmModel` / `llmVisionModel`（下一节）。
  `parseModelKind("video")`；`inferKind`：sd 模型看 `args.task`（`vid_gen`）或带
  `video_frames` / `fps` 时判为视频，否则图片。
- `runtime/engine.h`：`VideoRequest` / `VideoResult` / `VideoModel`，`EngineSet::loadVideo`。
- `engines/sd_engine.*`：`SdEngine::loadVideo()`；`SdVideoModelImpl::generate()` 调
  `sd_generate_video`，取消用 `sd_cancel_generation`（同图片）；结果 fps / 帧张量 / 音频张量
  通过 `sd_dgl_run` 的 `video::save` 写出（输出扩展名决定容器）。
- `runtime/model_pool.cpp`：`ResidentModel` 加 `video`，`loadEntry` 按 `kind` 挑 `loadVideo` / `loadImage`。
- `agentxx_ggml.cpp`：新增工具 `video_generate`（`prompt` 必填；`negative_prompt`、`model`、
  `width`、`height`、`seconds`、`fps`、`video_frames`、`steps`、`cfg_scale`、`seed`、
  `sampling_method`、`output_path`），写权限声明同 `image_generate`。
- `tav_config.cpp`：`mapStableDiffusionArg` 补 `fps`、`video-frames`、`llm`、`llm-vision`、
  `embeddings-connectors`、`offload-to-cpu`（展开成 `params_backend: "*=cpu"` 前缀）。
- 面板：`tav_panel_source.cpp` 补视频模型显示（类型 / 帧率 / 帧数）。
- `selftest.cpp`：`--video <args.json> <out.avi> [prompt]`，用于实测。

### 步骤 3：文本编码器不写死 + 复用已配置的文本模型

- `ModelSpec` 加 `llmModel` / `llmVisionModel`，`mapStableDiffusionArg` 识别
  `llm-model` / `llm-vision-model`（值是同一份配置里另一个模型条目的 `name`）。
- `ModelPool::loadEntry()`：sd 模型如果写了引用，按名字找条目、取其解析后的 `path`，
  写进 `resolved.options["llm_path"]` / `["llm_vision_path"]`（`args` 里显式写了的优先）。
  找不到时报“unknown model ... referenced by llm-model”。
- 预算：`estimateModelBytes` 之外，池里把被引用模型的文件大小也加进估算（sd 自己的
  LLM 加载器会再读一遍权重）。
- 说明：sd.cpp 的 LLM 是它自己用补丁版 ggml 实现的加载与推理，C 接口没有“传入已加载
  llama.cpp 模型”的入口，所以权重复用做不到，只能复用配置与文件路径。

### 步骤 4：构建与实测

- 编插件（`build_plugins.ps1 agentxx_ggml`），下载 VAE，用 `selftest --video` 跑
  MiniMax-H3：`minimax_h3_fl2va_pruned-Q4_K.gguf` + `qwen3vl_32b_minimax_h3-Q2_K_M.gguf` +
  `minimax_h3_video_vae_fp16.safetensors` + `minimax_h3_audio_vae_fp32.safetensors`，
  宽 864、高 480、24 fps、5 秒（120 帧，模型对齐到 124 帧）。
- 记录耗时、显存 / 内存占用、输出文件；抽一帧存 PNG 检查画面。

## 4. 边界与兼容

- 配置文件兼容：已有 `stable-diffusion-cpp` 条目不带 `kind` 时仍是图片模型。
- 新增可选键 `llm-model` / `llm-vision-model`、`fps` / `video-frames` 等，旧配置不用改。
- 插件目录多一个 `stable-diffusion.dll`（和 `audiocpp.dll` 同级）。
- 旧代码里 `kind: video` 曾被当成图片，现在会进 `video_generate`；文档写清楚。

## 5. 验证

- 构建：`pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_ggml`（Debug）。
- `agentxx_ggml_selftest --status`：llama / sd / audio 版本。
- `agentxx_ggml_selftest --config` / `--panel`：新键解析、视频模型识别、引用解析。
- `agentxx_ggml_selftest --video`：MiniMax-H3 出 5 秒视频。
- `agentxx_test boundaries`（文档 / 注释用词）。

## 6. 风险

- 补丁版 ggml + Vulkan 首次编译时间长（着色器生成 + 大量源文件）。
- 30 GB 权重对 16 GB 显存：要设 `params_backend: "*=cpu"`，速度可能很慢；GPU 还被
  其它进程占用（先看占用再解释耗时）。
- DGL `video::save` 的输入契约要试通；不通就退回到插件里自写 AVI 写出。
