# OCR 插件（agentxx_paddle_ocr）

## 基准
- 日期：2026-12-05
- 提交：`ada66a9a`
- 难度：S
- 分类：新功能

## 目标
- 新增插件 `agentxx_paddle_ocr`，读取本地 PaddleOCR 模型，对图片做文字识别。
- 使用 PP-OCRv6（检测 + 识别）在本进程内完成识别。
- 注册工具 `paddle_ocr`，参数支持 `keep_structure`（默认 true）与 `markdown`（默认 true）。
- 通过能力表开放同一次识别，供主程序或其他插件调用。

## 状态
- 完成（PaddleOCR-VL 后端已按用户要求移除）

## 范围
- 新增 `agent/plugins/agentxx_paddle_ocr/`（插件源码、CMake、plugin.yaml、测试用样例图片）。
- 修改 `agent/plugins/CMakeLists.txt` 增加插件开关与加载项。
- 新增 `agent/test/plugin/test_paddle_ocr.cpp` 与测试注册。
- 模型放到 `resource/models/paddleocr/`（不进版本库）。
- 不做：PDF 逐页解析、表格结构还原、版面模型流水线、PaddleOCR-VL 类视觉模型后端
  （文档结构交给主程序里带图片输入的模型）。

## 关键决策
- 推理运行时用 ONNX Runtime（动态加载 `onnxruntime.dll`，只用 C API 头），不引入
  Paddle Inference：PP-OCRv6 官方同时发布 ONNX 权重，Windows 上 ONNX Runtime 部署更简单。
- 只做进程内 OCR，不接外部推理服务：PaddleOCR-VL-1.8 本质是 0.9B 视觉语言模型，
  需要另跑 llama.cpp 的 `llama-server`，与主程序已有的图片输入能力重叠，按用户要求移除。
- 图片解码用 stb_image（单头文件，放插件目录自行维护），不引入 OpenCV。
- 配置来自插件挂载参数（`plugin.list[].args` / `plugin.mount[].args`），模型目录有默认值
  与环境变量兜底。

## 结论
- 插件已可用：`paddle_ocr` 工具与 `plugin.agentxx_paddle_ocr.ocr` 能力在 Windows debug 下加载、注册、
  调用均通过；PP-OCRv6 真实权重识别样例图得到标题、中文、数字与列表结构。
- PP-OCRv6 在插件进程内用 ONNX Runtime 执行（只动态加载 C API，不引 Paddle Inference）。
- 参数 `keep_structure` 与 `markdown` 默认都是 true：正文给模型读，坐标与耗时放结果元数据
  （`with_boxes` 时坐标附在正文末尾）。
- 限制：没有版面模型，表格不还原成管道表；PP-OCRv6 的 ONNX 识别权重按单样本导出，
  `rec_batch_size` 只能保持 1。
- 详细改动与验证见 [work.md](work.md)。
