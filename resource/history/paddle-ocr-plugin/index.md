# OCR 插件（agentxx_paddle_ocr）

## 目标
- 新增插件 `agentxx_paddle_ocr`，读取本地 PaddleOCR 模型，对图片做文字识别。
- 使用 PP-OCRv6（检测 + 识别）在本进程内完成识别；PaddleOCR-VL-1.8 作为文档级
  markdown 识别后端（经 llama.cpp 服务）。
- 注册工具 `paddle_ocr`，参数支持 `keep_structure`（默认 true）与 `markdown`（默认 true）。
- 通过能力表开放同一次识别，供主程序或其他插件调用。

## 状态
- 完成（VL 真实权重推理待补测）

## 范围
- 新增 `agent/plugins/agentxx_paddle_ocr/`（插件源码、CMake、plugin.yaml、测试用样例图片）。
- 修改 `agent/plugins/CMakeLists.txt` 增加插件开关与加载项。
- 新增 `agent/test/plugin/test_paddle_ocr.cpp` 与测试注册。
- 模型放到 `resource/models/paddleocr/`（不进版本库）。
- 不做：PDF 逐页解析、表格结构还原、版面模型（PP-DocLayoutV4）的完整文档流水线。

## 关键决策
- 推理运行时用 ONNX Runtime（动态加载 `onnxruntime.dll`，只用 C API 头），不引入
  Paddle Inference：PP-OCRv6 官方同时发布 ONNX 权重，Windows 上 ONNX Runtime 部署更简单。
- PaddleOCR-VL-1.8 是 0.9B 视觉语言模型，官方给出的 C++ 用法是 llama.cpp 服务
  （`llama-server --mmproj`）。插件按 OpenAI 兼容接口调用该服务，可配置为自动拉起
  `llama-server`；不可用时回落到 PP-OCRv6 并说明原因。
- 图片解码用 stb_image（单头文件，放插件目录自行维护），不引入 OpenCV。
- 配置来自插件挂载参数（`plugin.list[].args` / `plugin.mount[].args`），模型目录有默认值
  与环境变量兜底。

## 结论
- 插件已可用：`paddle_ocr` 工具与 `plugin.agentxx_paddle_ocr.ocr` 能力在 Windows debug 下加载、注册、
  调用均通过；PP-OCRv6 真实权重识别样例图得到标题、中文、数字与列表结构。
- 后端分两条路：PP-OCRv6 进程内 ONNX Runtime（只动态加载 C API，不引 Paddle Inference）；
  PaddleOCR-VL-1.8 走 llama.cpp 的 `llama-server`（OpenAI 兼容接口），不可用时回落到 PP-OCRv6
  并写 warn 日志说明原因。`auto` 默认按“配置了 VL 地址且要 markdown”选择后端。
- 参数 `keep_structure` 与 `markdown` 默认都是 true：正文给模型读，坐标/后端/耗时放结果元数据。
- 限制：没有版面模型，表格不还原成管道表；PP-OCRv6 的 ONNX 识别权重按单样本导出，
  `rec_batch_size` 只能保持 1。
- 未验证：本机没有 `llama-server`，PaddleOCR-VL-1.8 只用 mock 服务验证了协议；模型文件已全部
  下完（主权重 935,768,736 字节与视觉投影 881,770,560 字节，SHA256 均与上游一致）。
- 详细改动与验证见 [work.md](work.md)。
