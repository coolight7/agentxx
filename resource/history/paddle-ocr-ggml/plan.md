# 计划：paddle OCR 改用 ggml

## 1. 背景

`agentxx_paddle_ocr` 插件现在链接 ONNX Runtime 做 PP-OCRv6 等模型的推理。ONNX Runtime 一方没有可用的 Vulkan 后端，GPU 加速只有 CUDA / DirectML / OpenVINO / WebGPU 等分平台的选项；agentxx_ggml 插件里已经有一套带 Vulkan / Metal / CPU 后端的 ggml 与统一的内存预算、任务队列、设备切换与侧栏面板。

目标是把 OCR 推理整体搬进 agentxx_ggml，并且**不再保留 ONNX Runtime**：

- `agentxx_ggml` 新增 `paddle-ocr` 引擎类型与 `ocr` 模型种类，内部实现全部阶段（det、rec、layout、cls、doc_ori、unwarp、table）；
- `agentxx_paddle_ocr` 插件保留，作为薄前端：`paddle_ocr` 工具、`plugin.agentxx_paddle_ocr.ocr` 能力、屏幕识别快捷键等额外功能，经 ggml 插件的能力调用推理；
- 配置按阶段分段写，每段带自己的模型文件路径；
- 任务队列支持配置或经插件能力增减工作线程，不写死成固定两条；
- Android / iOS 继续支持 OCR。

## 2. 现状调查

### 2.1 `agentxx_paddle_ocr` 插件

| 文件 | 职责 |
|---|---|
| `agentxx_paddle_ocr.cpp` | 插件入口；注册工具 `paddle_ocr` 与能力 `plugin.agentxx_paddle_ocr.ocr`；`runRequest` 把任务交给工作线程 |
| `ocr_service.cpp` | `OcrPipeline::run`：整页方向 (`doc_ori`) → 去扭曲 (`unwarp`) → 版面 (`layout`) → 检测/识别 (`ppocr`) → 文字行归入区域 → 表格 (`table`) → 渲染；`formatOcrText`、`ocrOutcomeToJson` |
| `ppocr_engine.cpp` | `PpOcrEngine::recognize`：检测（DBNet 后处理）、按框裁剪、文本行方向 (`cls`)、批量识别与 CTC 解码、字典加载（`keys.txt` 或 `inference.yml`） |
| `layout_engine.cpp` | `LayoutEngine::detect`：PP-DocLayout_plus-L（输入 800×800，`im_shape`、`scale_factor`），输出 `[N,6]` 区域 |
| `orient_engine.cpp` | `OrientEngine::classify`：PP-LCNet 分类（文本行 0/180、整页 0/90/180/270） |
| `unwarp_engine.cpp` | `UnwarpEngine::unwarp`：UVDoc 去扭曲 |
| `table_engine.cpp` | `TableEngine::run`：SLANet_plus 表格结构 |
| `ocr_layout.cpp` | 区域排序与文本/markdown 渲染 |
| `image_io.cpp` / `image_ops.cpp` | stb_image 解码、旋转、裁剪、缩放等 |
| `model_yaml.cpp` | 解析 `inference.yml` 的 `PostProcess.character_dict` |
| `onnx_runtime.cpp` | ONNX Runtime C API 封装（`OrtRuntime`、`OrtModel::load/run`） |
| `ocr_config.cpp` | 解析 `args`，旧平铺键提示 |
| `third_party/onnxruntime/` | ONNX Runtime C API 头文件 |

现有配置项（`ocr_config.h`）：`ppocr.dir/size`、`det.model/limit_side_len/thresh/box_thresh/unclip_ratio`、`rec.model/keys/batch_size/max_width`、`layout.model/threshold`、`cls.model/threshold`、`doc_ori.model/threshold`、`unwarp.model/max_side`、`table.model`、`idle_release_ms`、`task_timeout_ms`。

模型文件在本地 `resource/models/paddleocr/`（不进版本库）：

| 模型 | 文件大小 | 来源 |
|---|---|---|
| PP-OCRv6 det tiny / small / medium | 1.78 / 9.88 / 62.03 MB | HF `PaddlePaddle/PP-OCRv6_*_det_onnx` |
| PP-OCRv6 rec tiny / small / medium | 4.46 / 21.16 / 76.55 MB | HF `PaddlePaddle/PP-OCRv6_*_rec_onnx` |
| layout（PP-DocLayout_plus-L） | 129.74 MB | HF `PP-DocLayout_plus-L_onnx` |
| doc_ori（PP-LCNet_x1_0） | 6.79 MB | HF `PP-LCNet_x1_0_doc_ori_onnx` |
| textline_ori（x0_25 / x1_0） | 1.02 / 6.78 MB | HF `PP-LCNet_x0_25_textline_ori_onnx` |
| unwarp（UVDoc） | 31.68 MB | HF `UVDoc_onnx` |
| table（SLANet_plus） | 7.78 MB | HF `SLANet_plus_onnx` |

### 2.2 模型的 ONNX 图结构（用 onnx 1.17 读本地文件统计）

- **PP-OCRv6 det**（tiny/small 85 个 Conv，medium 124 个）：Conv（分组卷积全部是 depthwise，`group == 通道数`）、ConvTranspose 2×2（2 或 4 个）、Resize（nearest，6 个）、SE 块（`GlobalAveragePool` 或 `ReduceMean` + 1×1 Conv + ReLU + 1×1 Conv + `HardSigmoid` + `Mul`）、`HardSigmoid`、`Erf`（GELU 展开）、Relu、`ReduceMean`、Concat、MaxPool 2×2、Sigmoid。没有 `Shape`/`Slice` 等动态形状节点；BN 已并进卷积（无 BN 节点）。残差 Add 的偏置来自单独的 `[1,C,1,1]` 常量。
- **PP-OCRv6 rec**（tiny 37 Conv，small 57，medium 62）：基本块与 det 类似（depthwise + SE + GELU），末尾：
  - tiny：`AveragePool [3,2]` 把高度压到 1，做一次 1×5 depthwise + BN + HardSwish，再 1×1 卷积 + BN + HardSwish，`MatMul`(160→80) → `MatMul`(80→6906) → `Softmax`；无 `Shape` 节点。
  - small/medium：含 `Shape`/`Slice`/`Squeeze`/`Concat`/`Reshape`（从输入宽高算形状）、`layer_norm`（`ReduceMean`/`Sub`/`Pow`/`Sqrt`/`Div`）、多头注意力（`Reshape`→`Transpose`→`Slice` Q/K/V → `MatMul`/`Softmax`/`MatMul`→`Transpose`/`Reshape`）、`MatMul`(120→360/240) 等；输出 18710 类。
- **doc_ori / textline_ori**：PP-LCNet 分类网（32 个 Conv，含 depthwise 5×5、3×3，BN 27 个，HardSigmoid 30 个，GlobalAveragePool 3 个，1 个 MatMul，Softmax）；输入固定 224×224 / 80×160；**权重放在 156 个 `Constant` 节点里**（不是 initializer）。
- **unwarp（UVDoc）**：UNet（45 Conv，dilation 最大 18，pad 最大 18，BN 44，Relu，PRelu 1，Concat，Pad，2 个 bilinear `Resize`，align_corners），最后 1 个 `GridSample`（bilinear，align_corners=1，zeros padding）；含 `Shape`/`Slice`/`Reshape`。
- **table（SLANet_plus）**：CNN 主干 77 Conv + 73 BN + 73 HardSwish + FPN（Resize nearest/Concat/GlobalAveragePool/HardSigmoid/Relu）+ 1 个 `Loop`（循环体 190 个节点：GRU cell、Softmax 注意力、线性层、`ArgMax`、`OneHot`、`ScatterElements`、`Gather`、`Range`、`Tile`、`Less`/`Where`/`Min`、`If`）；Loop 体带 256 维隐状态、序列长 501；模型输出两个张量：结构 `[..., 8]` 与单元格框 `[..., 50]`。
- **layout（PP-DocLayout_plus-L）**：RT-DETR 结构，2657 个节点：Conv 110（含 18 个 5×5 depthwise）、BN 98、MatMul 116、Transpose 88、Softmax 13、`GridSample` 18 个（可变注意力，bilinear，align_corners=0，zeros padding）、`TopK` 2 个、`GatherND` 3 个、大量 `Shape`/`Slice`/`Reshape`/`Unsqueeze`/`Squeeze`/`Concat`/`Cast`（形状计算）、`Range`/`Mod`/`Tile`/`Expand`/`Where`/`Clip`/`ReduceSum`/`ReduceMax`/`Split`/`MaxPool`/`Resize`/`Log`/`Erf`。

各模型共有算子：`Conv`、`Add`、`Mul`、`Div`、`Sub`、`Relu`、`HardSigmoid`、`Sigmoid`、`Softmax`、`MatMul`、`Concat`、`Reshape`、`Transpose`、`Squeeze`、`Unsqueeze`、`Slice`、`Shape`、`Cast`、`ReduceMean`、`Erf`、`Resize`、`Pool`、`BatchNormalization`（少量）、`Identity`（大量导出噪声）。

### 2.3 `agentxx_ggml` 插件

- `runtime/engine.h`：`EngineKind`（`LlamaCpp` / `StableDiffusionCpp` / `AudioCpp`）、`ModelKind`（`Text` / `Image` / `Video` / `Asr` / `Tts`）、`ModelSpec`、`LlmModel` / `ImageModel` / `VideoModel` / `AudioModel`、`EngineSet`（`loadLlm` / `loadImage` / `loadVideo` / `loadAudio`）。
- `runtime/model_pool.h/.cpp`：`ModelPool::acquire/release/loadEntry/estimateEntryBytesLocked`；`ResidentModel` 按种类放模型指针；`estimateModelBytes` 支持文件或目录。
- `runtime/task_queue.h`：`TaskQueue` 只有一个工作线程 `worker_`（注释写明重任务串行执行的原因：避免两个大模型同时抢 CPU/显存）；`QueuePolicy::maxParallel` 目前固定为 1。
- `runtime/ggml_env.h/.cpp`：初始化 ggml 后端、列出设备（`devices()`）、读取内存。
- `tav_config.h/.cpp`：`EngineKind` / `ModelKind` 的解析与名字表、`ModelSpec` 的各字段、`parseTavConfig` / `mergeTavConfig`、`estimateModelBytes`、`resolveModelPath`。
- `agentxx_ggml.cpp`：读配置、建模型池与队列、注册五个工具（`ggml_status`、`llm_generate`、`image_generate`、`video_generate`、`audio_transcribe`、`audio_speak`）、侧栏面板数据、`--list-devices` 路径；**没有声明任何插件能力**。
- `engines/llama_engine.cpp`（文本，`llama.cpp` 静态链接，含 ggml、`gguf` API）、`engines/sd_engine.cpp`（调 `stable-diffusion.dll`）、`engines/audio_engine.cpp`（调 `audiocpp.dll`）。
- `CMakeLists.txt`：平台门 `windows linux macos`；`add_subdirectory(llama.cpp)` 后把 `llama` 静态链接进插件；sd.cpp、audio.cpp 用 ExternalProject 编成独立动态库再复制到插件目录；Vulkan 默认开（找不到 SDK 时关）。
- `tav_panel.cpp` / `tav_panel_source.cpp` / `tav_client.cpp`：侧栏面板与设备选择。
- `selftest.cpp`：自检程序。
- 测试：`agent/test/plugin/test_ggml_runtime.cpp`、`agent/test/plugin/test_paddle_ocr.cpp`。

插件间调用机制：`cxx_pluginxx` 的 `capabilities` 表（`register_capability` / `invoke_capability`），短名由主程序补成 `plugin.<插件 id>.<名字>`；`example_js_execute_command` 调 `plugin.agentxx_javascript_engine.interpreter.js` 是现成例子。

## 3. 方案

### 3.1 总体结构

```
agentxx_paddle_ocr 插件 (tool paddle_ocr / capability plugin.agentxx_paddle_ocr.ocr / 热键、渲染)
   │  capability plugin.agentxx_ggml.paddle_ocr  (JSON 入参/返回)
   ▼
agentxx_ggml 插件
   ├─ engine: paddle-ocr  (engines/paddle_ocr/)
   │    ├─ GGUF 加载 + 图程序解释器 (ggml)
   │    └─ 图像解码、预处理、后处理、流水线
   ├─ ModelPool / TaskQueue (多工作线程) / devices / 面板 / 状态
   └─ capability paddle_ocr、queue_workers
```

### 3.2 模型格式与转换器

- 每个阶段一个 `.gguf`：`det.gguf` / `rec.gguf` / `layout.gguf` / `cls.gguf` / `doc_ori.gguf` / `unwarp.gguf` / `table.gguf`；模型文件由用户在各自分段里给绝对或相对路径。
- GGUF 内容：
  - 张量：模型权重（F32，沿用 ONNX 里的张量名），卷积/矩阵乘权重按运行时需要的布局存放；
  - 元数据：`agentxx.paddle_ocr.arch`（如 `ppocr-v6-det`）、`agentxx.paddle_ocr.version`、`agentxx.paddle_ocr.program`（图程序 JSON）、rec 的字符表 (`...rec.chars`)、layout 的区域标签表 (`...layout.labels`)、table 的结构类别与单元格字典等。
- 转换器 `agent/plugins/agentxx_ggml/tools/convert_paddle_ocr_to_gguf.py`（开发期工具，需要 Python + `onnx` + `numpy`；运行期不用 Python）：
  - 读本地官方 ONNX，去掉 `Identity`；
  - 融合：GELU 展开 → `gelu`，`HardSigmoid`+`Mul` → `hard_swish`，LayerNorm 展开 → `layer_norm`，`GlobalAveragePool` / `ReduceMean [2,3]` → `spatial_mean`；
  - `BatchNormalization` → 预计算 `scale`/`shift` 两个常量（或直接融合到前一层），图程序里用 `mul`+`add`；
  - 权重布局：Conv `[OC, IC/g, KH, KW]` → `[KW, KH, IC/g, OC]`（depthwise 单独标记），MatMul 权重转置为 ggml 的 `[K, N]`（ne0=K 连续），int 常量（形状辅助常量）写进图程序的 `ints` 表；
  - 生成图程序 JSON（节点：op、输入 operand 列表、输出 operand 列表、属性；operand 可以是值编号、权重名或整数常量编号）。
- 转换产物放 `resource/models/paddleocr/ggml/<模型名>.gguf`（不在版本库）；README 记录转换命令。

### 3.3 运行时：图程序解释器

新增 `engines/paddle_ocr/ocr_ir.*` 与 `ocr_interp.*`：

- 解析 GGUF（`gguf_init_from_file`），把权重做成 `ggml_tensor`（weight ctx），读出元数据。
- 解释器按输入形状（例如 det 的 `H×W`、rec 的 `48×W`）执行图程序：
  - **整型值**（`Shape`、`Slice`、`Squeeze`、`Concat`、`Cast`、`Add`/`Mul`/`Div`/`Mod`、`Range`、`Equal`/`Less`、`Where` 等）在构图时用 C++ 整数数组求值，供 `Reshape`/`Slice`/`Resize`/`Transpose` 等当参数；
  - **浮点值**用 ggml 算子构建图：`conv`（`ggml_conv_2d_direct` / `ggml_conv_2d_dw_direct`，带偏置 `add`）、`conv_transpose`、`matmul`（按 ggml 布局转置后 `ggml_mul_mat`）、逐元素（`add/sub/mul/div/pow/sqrt/log/exp/abs/neg/max/min/clip/where`）、激活（`relu/sigmoid/tanh/hard_sigmoid/gelu_erf/hard_swish/silu/leaky_relu`、`prelu`）、`softmax`（按轴 `permute` 到 ne0 再算）、`reduce_mean`/`reduce_max`/`reduce_sum`（按轴 `reshape` 成 2D 再聚合）、`spatial_mean`、`pool`（`ggml_pool_2d`）、`resize`（`ggml_interpolate`，nearest / bilinear，`ALIGN_CORNERS` 标志）、`pad`、`concat`、`split`、`reshape`、`transpose`、`slice`、`squeeze`/`unsqueeze`、`tile`、`expand`；
  - **特殊算子**（`grid_sample`、`topk`、`gather_nd`）：输入是运行时中间结果，执行到它们时先把前面的 ggml 图算完，把输入拷到宿主机，用 C++ 计算，结果作为后续图段的输入（分段执行）。`grid_sample` 同时给 layout 与 unwarp 用；`topk`/`gather_nd` 给 layout 的查询选择与输出筛选用；
  - 分段执行：一个图程序按特殊算子切成若干 ggml 图段，每段用 `ggml_gallocr` 分配并 `ggml_backend_sched` 计算；图按输入形状缓存（同形状复用）。
- 数值语义细节按 ONNX 定义实现，并在转换脚本中按需改写成好实现的形态（例如 `Reshape` 的 0/-1 语义在转换时展开）。

### 3.4 SLANet_plus 表格模型

- 主干部分是普通 CNN + FPN，走解释器；
- `Loop` 解码器（GRU + 注意力 + 线性头，最多 501 步）在 C++ 里按循环体语义手写：权重从 GGUF 取，矩阵乘与小运算用 ggml（小张量走 CPU 后端），循环逻辑、`ArgMax`/`OneHot`/索引写入用 C++ 数组；
- 输出结构与现有的 `table_engine` 解码（结构 token → 单元格行列表 → HTML）一致；转换器为 table 模型生成自定义 op `slanet_decoder`（或解析时识别 Loop），引擎调用它。

### 3.5 引擎与配置

`tav_config.h`：

- `EngineKind` 增加 `PaddleOcr`（名字 `paddle-ocr`）；
- `ModelKind` 增加 `Ocr`（名字 `ocr`）；
- `ModelSpec` 新增 OCR 分段字段：

```cpp
struct OcrStageModel { std::string model; bool enabled = false; };
struct PaddleOcrSpec {
    OcrStageModel det, rec, layout, cls, docOri, unwarp, table;
    int   detLimitSideLen = 960; float detThresh = 0.2f; float detBoxThresh = 0.45f; float detUnclipRatio = 1.4f;
    int   recMaxWidth = 3200;
    float layoutThreshold = 0.5f;
    float clsThreshold = 0.9f;
    float docOriThreshold = 0.0f;
    int   unwarpMaxSide = 1600;
};
```

- 解析 `args`：`det: {model, limit_side_len, thresh, box_thresh, unclip_ratio}` 与 `rec: {model, max_width}` 必填；`layout/cls/doc_ori/unwarp/table: {model, ...}` 出现且 `model` 非空才启用；未知键给出配置告警；`path` 不再使用（给了就告警）；
- 模型文件路径按插件的 `baseDir` 解析（复用 `resolveModelPath` 的相对路径规则）；
- `estimateEntryBytesLocked` 对 OCR 模型按所有启用的模型文件大小求和。

`engine.h` 增加：

```cpp
struct OcrLine { std::string text; float score; float box[4]; };   // 坐标沿用现有 JSON 的 x1,y1,x2,y2
struct OcrRegionResult { std::string kind; float score; float box[4]; int order; std::vector<OcrLine> lines; std::string markdown; };
struct OcrRequest { std::string imagePath; std::vector<uint8_t> imageBytes; };
struct OcrResult { bool ok; std::string error; std::vector<OcrLine> lines; std::vector<OcrRegionResult> regions;
                   int docAngle = 0; long long elapsedMs = 0; std::string text; };
class OcrModel { virtual bool recognize(const OcrRequest&, OcrResult&, const CancelCheck&, std::string& error) = 0; };
```

`EngineSet` 增加 `loadOcr`；`ResidentModel` 增加 `ocr` 指针；`ModelKind::Ocr`。

`agentxx_ggml.cpp`：

- 注册能力 `paddle_ocr`（短名，全名 `plugin.agentxx_ggml.paddle_ocr`），入参 JSON：`{"model": "可选模型名", "image": "路径"}` 或 `{"model": ..., "imageBase64": "..."}`；返回 JSON：`{"ok": true, "lines": [...], "regions": [...], "docAngle": 0, "elapsedMs": n, "text": "markdown"}`（`text` 由引擎渲染或插件渲染，见 3.6）；
- 注册能力 `queue_workers`（短名，全名 `plugin.agentxx_ggml.queue_workers`），入参 `{"workers": n}` 或 `{"add": n}`，返回当前工作线程数；
- 状态工具 `ggml_status` 输出包含 ocr 模型；面板按 `ocr` 类型显示。

### 3.6 `agentxx_paddle_ocr` 插件改造

- `plugin.yaml` 增加 `depends: [agentxx_ggml]`；
- 保留：工具 `paddle_ocr`（参数 `image`、`keep_structure`、`markdown`、`with_boxes` 不变）、能力 `plugin.agentxx_paddle_ocr.ocr`（返回 JSON 结构不变）、`formatOcrText` / `renderText` / `renderRegions` / `renderTableHtml` 等渲染代码与选区、快捷键等附加功能的接入点；
- `runRequest` 改为经 `invoke_capability("plugin.agentxx_ggml.paddle_ocr", args, timeout_ms)` 调用；结果 JSON 解析成 `OcrOutcome` 后走原有渲染；
- 配置：插件 `args` 里只留 `model`（可选，不写时由 ggml 挑唯一 ocr 模型）与旧的渲染相关默认值；识别阈值等配置归 ggml 的模型分段；旧键给出弃用提示；
- 删除：`onnx_runtime.*`、`third_party/onnxruntime/`、CMake 的 ONNX Runtime 分支、`ppocr_engine.*/layout_engine.*/orient_engine.*/unwarp_engine.*/table_engine.*/ocr_service.*/image_io.*/image_ops.*/ocr_layout.*/model_yaml.*` 中推理与预处理部分（搬进 ggml 引擎；纯渲染保留在插件，按实际情况拆分）；
- 平台声明保持 `windows linux macos android ios`。

### 3.7 TaskQueue 多工作线程

- `QueuePolicy` 用 `workers`（默认 1，配置 `queue.workers`；旧的 `max_parallel` 保留兼容或改成 workers）；
- `TaskQueue`：`start()` 按 `workers` 建线程；`setWorkers(n)`（增/减，运行中也可调用，减少时通过条件变量唤醒多余线程退出）；`state()` 显示当前线程数；
- `ResidentModel` 增加 `std::mutex useMutex`；`TaskQueue::runLoop` 取到任务后 `acquire` 模型，再锁 `useMutex` 执行 `fn`，执行完释放（同一模型的任务串行，不同模型的任务并行）；`ModelPool::acquire` 的加载等待逻辑保持；
- 插件能力 `queue_workers` 调 `setWorkers`；文档说明并发会争抢 CPU/显存。

### 3.8 平台（Android / iOS）

- `agentxx_ggml/CMakeLists.txt` 的平台门改为 `windows linux macos android ios`；
- 移动端不构建 sd.cpp / audio.cpp 外部工程（`AGENTXX_GGML_AUDIO=OFF` 语义自动生效），只编 llama.cpp（含 ggml、gguf）与 OCR 引擎；`AGENTXX_GGML_VULKAN` 在 Android 默认跟随 Vulkan SDK 是否可用，iOS 用 Metal（`AGENTXX_GGML_METAL`）；
- 检查 `tav_client.cpp` / `tav_panel.cpp` 的移动端编译（用到的主程序头是否平台受限）；
- `paddle_ocr` 插件的 `plugin.yaml` `sides` 与平台声明不变。

### 3.9 删除 ONNX

- 完成并验证后删除 ONNX Runtime 相关代码与依赖：
  - `agent/plugins/agentxx_paddle_ocr/onnx_runtime.{h,cpp}`、`third_party/onnxruntime/`、CMake 中 ORT 查找/静态库分支；
  - 文档中的 ONNX 说明（README、docs 设计文档 §13.2 等）；
  - `resource/libs/onnxruntime` 的引用（目录文件不动，只是不再被构建使用）；
  - `inference.yml` 的运行期解析（转换器读取）；`model_yaml.cpp` 是否保留视转换脚本需要而定；
  - 插件测试里依赖 ORT 的用例改写为不依赖模型/依赖 ggml 的用例。

### 3.10 实施顺序

1. 写任务文档（本文件）。
2. 转换器 + 解释器（先 det tiny、rec tiny，自检对比 ONNX 参考输出）。
3. 补齐其余 det/rec 档位、doc_ori/cls、unwarp、layout、table。
4. ggml 插件接入：配置、引擎、模型池、能力、面板、状态。
5. TaskQueue 多线程与 `queue_workers` 能力。
6. `paddle_ocr` 插件改成经能力调用，删除 ONNX 代码与依赖。
7. Android/iOS 的 CMake 与编译检查。
8. 测试、文档、示例配置。

## 4. 边界与兼容

- `paddle_ocr` 工具参数、`plugin.agentxx_paddle_ocr.ocr` 能力与返回 JSON 字段保持原样（`ok` / `text` / `elapsedMs` / `docAngle` / `lines` / `regions`）；
- `plugin.agentxx_ggml.paddle_ocr` 是新能力，入参 `model`/`image`/`imageBase64`，返回结构化 JSON；
- 用户配置改变：OCR 模型配置从 `paddle_ocr` 插件的 `args` 移到 ggml 插件的 `models` 列表（按分段）；旧键给出弃用日志；
- 模型文件格式改变：需运行一次转换脚本生成 GGUF；旧 ONNX 文件不再被使用；
- 平台：桌面三平台与 Android/iOS 都走 ggml；移动端需要相应平台编译 ggml。

## 5. 验证

- 模型级：用 Python `onnx.reference.ReferenceEvaluator` 对同一输入跑原 ONNX，与本引擎输出逐阶段对比（数值误差阈值）；
- 端到端：改动前用现有 ONNX 插件对 `resource/testdata/paddle_ocr_sample.png` 及 selftest 图生成参考结果（lines/regions/text），改动后用 ggml 版本对比识别文本一致、坐标接近；
- 构建与测试：
  - `agent/script/windows_debug_build.bat --quick`（或完整构建）；
  - `agentxx_test paddle_ocr`、`agentxx_test boundaries`、`agentxx_test config_keys`、`agentxx_test plugin_*` 相关模块；
  - `agentxx_ggml_selftest`（新增 OCR 自检用例）；
  - `pwsh -File agent/script/build_plugins.ps1 agentxx_paddle_ocr` / `agentxx_ggml`（视需要）；
- 手工：配置示例启动、capability 调用、工具调用；
- 移动端：本机不能编译 Android/iOS，只做 CMake 逻辑检查并在文档说明未实测。

## 6. 风险

- 图程序解释器的算子语义（Resize/Pool/Slice/MatMul 布局/广播）容易和 ONNX 有偏差：用逐模型数值对比把住；
- layout 的 GridSample/TopK/GatherND 与动态形状计算：图段切分与宿主机算子实现复杂，需要重点测试；性能上多次分段拷贝可能偏慢；
- table 的 Loop 解码器复现难度高，容易和原输出不一致：先对照 ONNX Loop 体逐算子实现，再对比现有插件输出；
- 移动端构建未在本机实测；
- 解释器运行开销（构图、拷贝）可能导致单张图耗时偏大，必要时缓存图、减少分段。
