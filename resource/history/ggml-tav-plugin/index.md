# agentxx_ggml_tav 插件

## 基准

- 日期：2026-12-06
- 提交：`a1a75923`
- 难度：A
- 分类：新功能

## 目标

- 在 agentxx 里用**一个插件**提供本地文本、音频、图像、视频模型的推理能力：
  文本生成由 llama.cpp 负责，语音识别与语音合成由 audio.cpp 负责，图像与视频生成由
  stable-diffusion.cpp 负责。
- 三个上游项目都以 ggml 为计算核心。插件只链接**一份 ggml**，避免同名 C 符号冲突、
  重复初始化后端、同一份显存被多套运行时重复占用。
- 模型由配置声明，进程内可同时配置多个模型；实际驻留由内存预算决定，按需加载、
  空闲释放、空间不够时按策略换出。
- 推理任务统一排队，默认同一时刻只跑一个重任务，避免本地 CPU/GPU 被多任务争抢。

## 状态

- 已实施：插件可编译并加载，`ggml_tav_status` 列出设备与预算；文本生成、语音合成、
  语音识别都已端到端验证（Qwen2.5-0.5B-Instruct、pocket_tts、sense_asr），
  图像生成等待模型到位。
- `agentxx_test boundaries` 与 `agentxx_test plugins` 通过。

## 范围

- 新增 `agent/plugins/agentxx_ggml_tav/`：插件源码、构建脚本、配置示例、自检程序。
- 新增三个上游子模块：`third_party/llama.cpp`、`third_party/stable-diffusion.cpp`、
  `third_party/audio.cpp`。
- 修改 `agent/plugins/CMakeLists.txt`：登记插件开关与加载项。
- 文档：插件说明、设计文档中新增一节、提交记录。
- 不做：模型下载、训练与微调、分布式推理、移动端适配（Android/iOS 先跳过）。

## 关键决策

- **ggml 只有一份**：以 llama.cpp 自带的 ggml 为准，其余两个项目改为使用同一个
  `ggml` 目标。stable-diffusion.cpp 有现成的 `SD_USE_SYSTEM_GGML` 与
  `SD_USE_UPSTREAM_GGML` 开关。
- **audio.cpp 单独编成动态库**：它自带的 ggml 带扩展类型与图切分接口，和 llama.cpp 的
  ggml 不能共用符号空间，所以用它自带的 C ABI（`include/audiocpp.h`）编出
  `audiocpp.dll`，插件按 C ABI 调用，不直接依赖它内部 C++ 框架的类型。
- **三个上游库都静态链接进插件**，插件目录旁只多一个 `audiocpp` 动态库。
- **stable-diffusion.cpp 走它自带的 C API**（`include/stable-diffusion.h`）。
- **llama.cpp 走 `llama.h`**，上下文与采样循环写在插件里，便于接入取消与统一队列。
- 插件默认不随主构建编译：没有初始化子模块时给出提示并跳过；显式打开后再编译。
- 重任务由插件自己的一个工作线程串行执行；工具协程只提交任务并等待结果，不占主程序
  io 线程。

## 结论

- 三份 ggml 的冲突只能靠“各用各的”解决：llama + sd 共用一份（sd 有复用开关），
  audio.cpp 用自带的编成独立动态库，插件经 C ABI 调用。调度、内存预算、模型池仍然
  只有一份。
- 构建上有三处必须处理：`GGML_MAX_NAME=160` 全局一致、audio.cpp 整个构建加 `/utf-8`、
  上游库改为静态链接（否则还要随插件分发 `llama.dll` / `ggml*.dll`）。
- 运行时已经能用：`--status` 列出 CPU 设备与内存预算，`--llm` 生成正常回答，
  `--tts` 产出 WAV，`--asr` 把这段 WAV 还原成同一句话；图像需要扩散模型，
  构建与调用路径已打通，模型到位即可验证。
