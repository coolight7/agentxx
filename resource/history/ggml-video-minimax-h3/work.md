# 实施记录

## 进度
- [x] 现状调查：插件 CMake、sd.cpp 构建选项、视频接口、MiniMax-H3 约束、本地模型文件
- [x] 步骤 1：sd.cpp 独立动态库 + 补丁版 ggml（子模块、CMake、插件重编）
- [x] 步骤 2：视频生成（引擎 / 模型池 / 工具 / 配置 / 自检）
- [x] 步骤 3：`llm-model` / `llm-vision-model` 引用
- [x] 步骤 4：构建与 MiniMax-H3 实测（5 秒 864x480 出片，948s）
- [x] 文档与任务记录收尾

## 现状调查
- 插件 CMake：llama.cpp 静态链接（全部架构无条件编译，`mtmd` 随 TOOLS 关闭不编）；
  sd.cpp 静态链接且 `SD_USE_UPSTREAM_GGML=ON`、`SD_WEBP=OFF`、`SD_WEBM=OFF`；
  audio.cpp 走 ExternalProject 出 `audiocpp.dll`、`AUDIOCPP_MODEL_SET=full`。
- sd.cpp 用上游 ggml 时：INT8 convrot / W4 模型加载被拒、F8 GGUF 被拒、扩展算子不注册。
- 视频：C 接口 `sd_generate_video`；文件写出走 DGL `video::save`。
- MiniMax-H3 文本编码器：固定按 QWEN3_VL 加载；32B 版（hidden 5120 / 50 层）或
  4B + P-H3 / ClipProj、8B + ClipProj。
- Qwen3.5-9B：arch `qwen35`，hidden 4096、32 层（24 层线性注意力），不是 Qwen3-VL。
- 本地缺 video VAE 与 audio VAE，已后台下载。
- 实测结论（小尺寸冒烟）：`--video` 跑通 MiniMax-H3（384x224、5 帧、2 步，233s），
  产出 AVI（MJPEG + PCM 立体声 32kHz），帧画面是模糊青色块（2 步只够看出颜色）。

## 步骤 1：sd.cpp 独立动态库

- 初始化子模块 `third_party/stable-diffusion.cpp/{ggml,thirdparty/libwebp,thirdparty/libwebm}`
  （ggml 为 leejet/ggml@5db9ef67，带 `ggml-ext.h` / `ggml-graph.h`）。网络用 ghfast.top 镜像。
- `agent/plugins/agentxx_ggml/CMakeLists.txt`：
  - 去掉 sd.cpp 的 `add_subdirectory`、`SD_USE_UPSTREAM_GGML=ON` 与 `cmake_policy(CMP0160 OLD)`；
  - 新增 ExternalProject `agentxx_ggml_sdcpp`，构建目录 `AGENTXX_GGML_SD_BUILD_DIR`
    （默认 `<外层构建>/ggml-sd`），`SD_BUILD_SHARED_LIBS=ON`、`SD_USE_UPSTREAM_GGML=OFF`、
    `SD_WEBP/SD_WEBM` 按子模块是否存在自动开、`SD_VULKAN` 跟 `AGENTXX_GGML_VULKAN`、
    `SD_METAL` 跟 macOS，`GGML_NATIVE/OPENMP` 同前；
  - 插件与 selftest 改为链接 `_GGML_SD_LINK`（Windows 多配置为
    `ggml-sd/$<CONFIG>/stable-diffusion.lib`）并 `add_dependencies`；
    POST_BUILD 把 `stable-diffusion.dll` 复制到插件目录。
- 结果：`ggml-sd/bin/Debug/stable-diffusion.dll`（约 119MB）+ `ggml-sd/Debug/stable-diffusion.lib`。

## 步骤 2：视频生成

- `runtime/engine.h`：`VideoRequest` / `VideoResult` / `VideoModel`，`EngineSet::loadVideo`。
- `tav_config.{h,cpp}`：`ModelKind::Video`（`video` / `vid`）；`isVideoSdTask()` 认
  `vid_gen` / `video` / `t2v` / `i2v` / `t2av` / `i2av` / `ref2va` / `fl2va` / `flf2v`；
  `mapStableDiffusionArg` 补 `fps` / `video-frames` / `max-vram` / `llm` / `llm-vision` /
  `embeddings-connectors`；sd 分支认 `llm-model` / `llm-vision-model` / `offload-to-cpu`
  （展开成 `params_backend: "*=cpu"`，已有值时前置拼接，和 CLI 的 `prepend_backend_assignment` 一致）；
  `inferKind` 按 task 与 options 判断视频。
- `runtime/model_pool.{h,cpp}`：`ResidentModel` 增加 `video`；`resolveReferencesLocked()`
  把 `llmModel` / `llmVisionModel` 解析成别的条目的路径写进 `llm_path` / `llm_vision_path`
  （args 里显式给出时优先；找不到报配置错误）；`estimateEntryBytesLocked()` 把被引用模型
  的文件大小算进 sd 条目；`loadEntry` 按 kind 调 `loadVideo` / `loadImage`。
- `engines/sd_engine.{h,cpp}`：`SdEngine::loadVideo` 与 `SdVideoModelImpl`（加载同图片；
  生成走 `sd_vid_gen_opt_create` + `sd_generate_video`，取消看门狗同图片；写文件用
  `sd_ctx_get_dgl_ctx` + `sd_dgl_run` 跑 DGL `video::save`，音频 `trim_audio = true`，
  没有音频回调时 `require_file_access` 直接放行）。
- `agentxx_ggml.cpp`：新增 `video_generate` 工具（`seconds`+`fps` 换算 `video_frames`，
  输出 JSON 含音频信息），并注册写路径权限。
- `tav_panel_source.cpp` / `tav_panel.h`：详情加帧率、帧数、文本编码器、视觉编码器。
- `selftest.cpp`：新增 `--video <config> <out.avi> [prompt]`，环境变量
  `GGML_SELFTEST_WIDTH/HEIGHT/FPS/FRAMES/STEPS` 覆盖尺寸与步数。

## 步骤 3：llm-model 引用

- 配置里 sd 条目可写 `llm-model: <模型名>` / `llm-vision-model: <模型名>`，
  模型池在加载时解析成路径；模型估算内存时把被引用文件大小算进来
  （minimax-h3 主配置估算 23386.8MB，面板详情显示"文本编码器: 模型 qwen3vl-32b"）。
- 9B 结论：`Qwen3.5-9B`（arch `qwen35`）可以作 llama.cpp 的文本模型（实测能加载推理），
  但不能当 MiniMax-H3 的文本编码器：sd.cpp 固定按 `LLMArch::QWEN3_VL` 加载，32B 变体要求
  hidden 5120 与 50/64 层，4B/8B 要 P-H3 连接器或 ClipProj，Qwen3.5 不是 Qwen3-VL。

## 步骤 4：构建与实测

已完成的验证：
- 插件重编：`build_plugins.ps1 agentxx_ggml` 通过（117s），`libagentxx_ggml.dll` 与
  `stable-diffusion.dll` 都在 `exec/plugins/agentxx_ggml/`。
- `agentxx_ggml_selftest.exe --status`：llama 1.1.1-dev、sd master-1199-6f3aac6、audio dev；
  设备 Vulkan0（核显）/ Vulkan1（RTX 4060 Ti 16GB）/ CPU。
- selftest 目标用 `cmake --build <内层构建> --config Debug --target agentxx_ggml_selftest` 编出。
- `--config` / `--panel-items` 主配置通过：minimax-h3 判为 kind=video、13 个选项；
  `--llm` 跑 Qwen3.5-9B 成功（84s）。

模型文件（`D:\0Acoolight\ai\minimax-h3\`）：
- `minimax_h3_fl2va_pruned-Q4_K.gguf`（10.64GiB）
- `qwen3vl_32b_minimax_h3-Q2_K_M.gguf`（12.2GiB）
- `minimax_h3_audio_vae_fp32.safetensors`（577MiB）
- `minimax_h3_sol_vae_int8_convrot.safetensors`（1.99GB，sd.cpp 文档里的 Sol-H3-VAE
  蒸馏视频解码器，可当 `--vae` 用；INT8 ConvRot 权重靠补丁版 ggml 才载得进）
- `minimax_h3_video_vae_fp16.safetensors`（5.2GB）：只下了一半就停了，删了未下完的文件
  以免误用；要对比官方 VAE 再下

网络：hf-mirror.com 单连接只有 50~650KB/s 且会中途停；改为多连接分段续传
（`fetch.py`，8 线程，每段单独重试，1.35GB 不到 2 分钟下完；直连 huggingface.co 的
TLS 握手失败）。

### MiniMax-H3 实测

测试配置（临时目录）：
- `minimax_h3_smoke_sol.json`：384x224、5 帧、2 步，`llm-model: qwen3vl-32b` 引用，
  vae 用 Sol VAE，`offload-to-cpu`、`enable_mmap`。
- `minimax_h3_full_sol.json`：864x480、124 帧（24fps × 5 秒按 17k+5 对齐）、20 步、
  euler / discrete / cfg 1.0 / seed 42，其余同上。

运行前系统负载：CPU 8.3%，内存 26.8G/51.9G 已用（可用 25.1G），RTX 4060 Ti 显存
1G/16.1G（本 agent 自己在用，跑测试时 GPU 并非独占）。

| 用例 | 耗时 | 结果 |
|---|---|---|
| 冒烟 384x224 / 5 帧 / 2 步 | 233.4s | `output/smoke_sol.avi`，384x224、24fps、5 帧、带音频 |
| 正式 864x480 / 124 帧 / 20 步 | 948.3s | `output/minimax_h3_5s.avi`（9,378,314 字节），864x480、24fps、124 帧、5.17s，音频 32kHz 立体声 5.17s |

正式用例的时间构成：加载约 158s，采样 758s（首步 74.6s，其余每步 35~38s），
解码写文件约 32s。采样时显存约 14.9G/16.1G，系统剩余内存稳定在 4~5GB；
权重（10.6G 扩散 + 12.2G 文本编码器）靠 `offload-to-cpu` 留在内存里，
每步把权重搬去显存。

输出检查：
- AVI 里 124 个 `00dc`（MJPEG）帧 + 124 个 `01wb`（PCM f32 立体声）块；
- 抽帧看过第 0/40/80/123 帧：银灰虎斑小猫在浪上冲浪，画面连贯、角色一致；
- 音频 330,666 个 float 采样（165,333 立体声帧 = 5.167s），峰值 0.20、RMS 0.044，
  不是静音，按画面时长裁齐。

结论：插件（配置 → 模型池引用解析 → sd.cpp 加载四组件 → `sd_generate_video` →
DGL `video::save` 写 AVI → 结果回填）全链路跑通，视频和音轨都正常。

### 完整构建与检查
- `build_plugins.ps1 agentxx_ggml`：通过（首次 117s，改注释后增量 13~36s），
  `libagentxx_ggml.dll`、`stable-diffusion.dll`、`audiocpp.dll` 都在插件目录。
- `agentxx_ggml_selftest`：用内层构建 `--target agentxx_ggml_selftest` 编出，`--status`、
  `--config`、`--panel-items`、`--video` 都跑过。
- `agentxx_test boundaries`：先报 3 条用词违规（`免得`、2 处 `载入`），改完 22/0 通过。
- 未做的验证：`video_generate` 工具没在真实 agent 会话里调用过（工具层与 `image_generate`
  同构，引擎、配置、模型池、自检都已在上面跑通）；Vulkan 以外的后端（CUDA）没测。

## 遗留事项
- 官方 video VAE（`minimax_h3_video_vae_fp16.safetensors`，5.2GB）没下完，本次用 Sol VAE
  出片；想对比质量或要用图片 / 视频参考条件（需要它的编码器）再下。
- 16GB 显卡加 24GB 内存只够“能跑”：5 秒 864x480 要 16 分钟。想快可以减步数
  （如 8 步）、降分辨率，或以后开 CUDA 后端 / 把扩散权重放到显存里。
- `ref2va` 的参考图 / 视频 / 音频输入、`--hires` 二段采样、进度回调这次都没接。
