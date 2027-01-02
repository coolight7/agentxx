# ggml 插件：完整模型支持与 MiniMax-H3 视频生成

## 基准

- 日期：2026-12-16
- 提交：`b10f082b`
- 难度：B
- 分类：新功能

## 目标
- 查清 agentxx_ggml 插件是否把 stable-diffusion.cpp / llama.cpp 的全部模型支持编进来，
  缺的按 audio.cpp 的做法补齐（独立动态库 + 全部模型族）。
- 插件增加视频生成能力，实测加载 `D:\0Acoolight\ai\minimax-h3` 生成 5 秒视频。
- 分析官方用的 Qwen3-VL-32B 文本编码器能否换成 `D:\0Acoolight\ai\qwen3.5-9B-GGUF`。
- 图片 / 视频生成用的文本编码器不写死：可引用已配置的文本模型（`llm-model`），
  同一份配置里同时加载文本服务和 sd 服务时不必重复写路径。

## 状态
- 完成

## 范围
- `agent/plugins/agentxx_ggml/CMakeLists.txt`：sd.cpp 改为独立动态库（自带补丁版 ggml）。
- `agent/plugins/agentxx_ggml/engines/sd_engine.*`、`runtime/engine.h`、`runtime/model_pool.*`、
  `tav_config.*`、`tav_panel_source.cpp`、`agentxx_ggml.cpp`、`selftest.cpp`、`README.md`。
- 子模块：`third_party/stable-diffusion.cpp/{ggml,thirdparty/libwebp,thirdparty/libwebm}`。
- 不做：CUDA 后端开关（本次只验证 Vulkan）、视频参考输入（ref2va 的图片 / 视频 / 音频输入）、
  进度回调、真实内存共享（sd.cpp 的 C 接口没有接收外部已加载 LLM 的入口）。

## 关键决策
- sd.cpp 用补丁版 ggml 单独编成 `stable-diffusion.dll`，与 audio.cpp 一样由插件通过
  C 接口链接：上游 ggml 模式下 sd.cpp 拒绝 INT8 convrot 模型、F8 GGUF，也没有
  SageAttention / 自定义算子；符号空间也和 llama.cpp 的 ggml 不兼容。
- 视频文件用 sd.cpp 的 DGL `video::save` 写出（复用它的 AVI / WebM / WebP 写出器）。
- `llm-model` / `llm-vision-model` 引用同一配置里另一个模型条目的路径：配置层面复用，
  权重由 sd.cpp 自己的 LLM 加载器读入（接口没有共享已加载权重的入口）。

## 结论

### 模型支持是否完整
- llama.cpp：全部文本架构无条件编译，没有模型族开关，文本模型支持是完整的；只有
  `tools/mtmd`（多模态视觉 / 音频塔，提供 `libmtmd`）因为 `LLAMA_BUILD_TOOLS=OFF` 没编，
  插件也没有多模态输入工具，这次不改。
- sd.cpp：原来用 `add_subdirectory` 静态链接 + `SD_USE_UPSTREAM_GGML=ON`，模型族源码都在
  编译里，缺的是模型格式与算子支持：INT8 convrot / W4 权重、F8 GGUF 被上游直接拒绝，
  F8 safetensors 只能按 F16 加载，SageAttention / CuTe attention 和扩展算子不注册，
  WebP / WebM 也被关掉。现在改成和 audio.cpp 一样，用 sd.cpp 自带的补丁版 ggml 单独
  编成 `stable-diffusion.dll`（`SD_USE_UPSTREAM_GGML=OFF`、WebP/WebM 随子模块自动开），
  模型支持与上游一致。

### 视频生成
- 插件新增 `kind: video`（或 `args.task` 为 `vid_gen` 等）、`video_generate` 工具、
  `agentxx_ggml_selftest --video` 自检、面板的帧率 / 帧数 / 文本编码器详情。
- 实测 MiniMax-H3（864x480、124 帧、24fps、20 步、Sol-H3-VAE 解码）一次出片 948s：
  加载 158s、采样 758s、解码 32s；输出 9.4MB AVI，画面连贯，带 5.17s 立体声音轨。
  冒烟尺寸（384x224、5 帧、2 步）233s。

### Qwen3.5-9B 能否替代 Qwen3-VL-32B
- 不能。`Qwen3.5-9B` 是 `qwen35` 架构（hidden 4096、32 层，其中 24 层线性注意力），
  sd.cpp 的 MiniMax-H3 条件编码器固定按 `LLMArch::QWEN3_VL` 加载，并要求 hidden 5120 且
  50/64 层（32B 变体），或者 Qwen3-VL-4B / 8B 配 P-H3 连接器 / ClipProj 投影。
- 它本身在 llama.cpp 里能正常加载推理，可以当普通文本模型用。

### 文本编码器不写死 / 复用已配置的文本模型
- sd 模型条目的 `llm-model` / `llm-vision-model` 写同一份配置里另一个模型条目的名字，
  加载时解析成该条目的文件路径（`args` 里显式给了路径则以 `args` 为准），
  被引用模型的文件大小也计入内存估算。
- 只能是配置层面的复用：sd.cpp 的 C 接口没有“传入外部已加载 LLM”的入口，权重仍由
  sd.cpp 自己的加载器再读一份。
