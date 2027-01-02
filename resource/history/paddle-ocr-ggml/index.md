# paddle OCR 改用 ggml

## 基准
- 日期：2027-01-02
- 提交：`6077e344`
- 难度：B
- 分类：重构

## 目标
- 去掉 PaddleOCR 插件里的 ONNX Runtime，改为用 agentxx_ggml 插件的 ggml 推理；
- 在 agentxx_ggml 里新增 `paddle-ocr` 引擎与 `ocr` 模型种类，`agentxx_paddle_ocr` 插件只保留面向模型与用户的入口（`paddle_ocr` 工具、`plugin.agentxx_paddle_ocr.ocr` 能力、屏幕识别等额外功能）；
- 模型按 `det` / `rec` / `layout` / `cls` / `doc_ori` / `unwarp` / `table` 分段配置，每段写自己的模型文件路径，不再用顶层 `path` 指目录；
- 任务队列支持配置或经能力调用创建多个工作线程，不固定拆分；
- Android / iOS 平台继续支持 OCR；
- 完成后删除 ONNX Runtime 相关的代码、头文件、构建分支与运行期依赖。

## 状态
- 已完成

## 范围
- 新增 `agent/plugins/agentxx_ggml/engines/paddle_ocr/`（GGUF 加载、图程序解释器、OCR 流水线与后处理）；
- 新增模型转换工具 `agent/plugins/agentxx_ggml/tools/convert_paddle_ocr_to_gguf.py`（开发期使用，运行期不依赖 Python）；
- 修改 `tav_config`、`engine.h`、`model_pool`、`TaskQueue`、`agentxx_ggml.cpp`、面板与自检；
- 修改 `agent/plugins/agentxx_paddle_ocr/`：经能力调用 ggml，删除 ONNX Runtime；
- 修改 `agent/test/plugin/test_paddle_ocr.cpp`、相关文档与示例配置。

## 关键决策
- 运行时不再解释 ONNX 文件；转换器把官方 ONNX 图转成“GGUF 权重 + 图程序（JSON）”，运行时按图程序构建 ggml 图。这样六类模型共用一套执行代码，避免逐个模型手写图。
- 图程序里的整型张量（形状计算等）在构图时用宿主机整数运算求值；浮点张量用 ggml 图计算；GridSample、TopK、GatherND 与 SLANet 解码循环用 C++ 实现。
- 权重统一 F32，与现有 ONNX 权重一致；转换时处理卷积/矩阵乘的布局。
- 每个阶段一个 GGUF 文件；字典等随模型的元数据写进 GGUF，不再运行期读 `inference.yml`。
- 队列的多线程用通用实现（工作线程数可配置、可经能力增减）；同一模型的任务串行使用，不同模型的任务可并行。

## 结论
- ggml 插件新增 `paddle-ocr` 引擎（`engines/paddle_ocr/`，图程序解释器 + 检测 / 识别 / 版面 / 方向 /
  去扭曲 / 表格）与 `ocr` 模型种类，模型配置按 `det` / `rec` / `layout` / `cls` / `doc_ori` / `unwarp` /
  `table` 分段，每段写自己的 GGUF 模型与阈值；`agentxx_paddle_ocr` 改为薄前端，经能力
  `plugin.agentxx_ggml.paddle_ocr` 调推理，并删除 ONNX Runtime 的代码、头文件与构建分支；
  `resource/libs/onnxruntime/` 目录文件保留但不再使用。
- 队列多线程：`queue.workers` 配置与 `queue_workers` 能力，同一模型的任务串行、不同模型可并行。
- Android / iOS：平台门已放开，移动端默认只编 llama.cpp 与 OCR（`AGENTXX_GGML_SD` / `AGENTXX_GGML_AUDIO`
  默认关）；关掉两个引擎的桌面分支已编译验证，移动端未实测。
- 验证：`agentxx_test` 的 `paddle_ocr` 103、`ggml_runtime` 163、`plugins` 764、`client_plugins` 1437、
  `boundaries` 26、`config_keys` 211 全过；`agentxx_ggml_selftest --ocr` 在样例图与表格图上识别正确。
- 与计划的差异：`plugin.yaml` 用 `optional_depends: [agentxx_ggml]` 而非强制 `depends`（ggml 插件默认不
  参与构建，强依赖会让 paddle_ocr 加载失败），原因见 `work.md`。
- 遗留：移动端未实测；Vulkan 的浮点误差比 CPU 大，layout 分数接近的类会换位（识别文本一致）。
