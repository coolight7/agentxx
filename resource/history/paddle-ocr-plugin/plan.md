# 计划：OCR 插件（agentxx_paddle_ocr）

## 1. 背景

主程序已经有图片读取工具（`agentxx_filesystem_read_media`）与视觉模型输入，但没有本地 OCR：
识别图片文字要依赖外部服务或视觉模型，速度和离线可用性都不稳定。PaddleOCR 官方发布了
PP-OCRv6（检测 + 识别）与 PaddleOCR-VL-1.8（文档级视觉语言模型），可以在本机跑。
本任务把两者接进插件体系，提供 `paddle_ocr` 工具与同名能力。

## 2. 现状调查

### 2.1 PaddleOCR 官方 C++ 流程

- 检测：`deploy/cpp_infer` 的 `DBDetector` 走 `DetResizeForTest`（等比例缩放、边长取 32 的倍数）
  → `NormalizeImage`（mean 0.485/0.456/0.406，std 0.229/0.224/0.225，BGR）→ 模型 →
  `DBPostProcess`（阈值二值化、连通域轮廓、`unclip` 外扩、按框内平均概率过滤、坐标映射回原图）。
- 识别：`CRNNRecognizer` 按框裁剪 → `CrnnResizeImg`（高 48、保持宽高比、右侧补 0）→
  模型 → `CTCLabelDecode`（取 argmax、去 blank=0、去连续重复、按下标查字典）。
- 方向分类（可选）：`ClsPostProcess`，本次不启用（PP-OCRv6 的识别模型已覆盖常见方向）。
- PaddleOCR-VL-1.8 是 0.9B 视觉语言模型；官方给的 C++ 用法是 llama.cpp：
  `llama-server --model ... --mmproj ...`，PaddleOCR 侧经 OpenAI 兼容接口调用
  （`--vl_rec_backend llama-cpp-server`）。

### 2.2 本项目插件接口

- 入口：`AGENTXX_AGENT_PLUGIN_EXPORT(Ctx, 名字, 版本, 描述, 注册事务, stop, mount, unmount)`
  （`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`）。
- 配置：`pluginxx.config` 表的 `get_plugin_args`（yaml `plugin.list[].args`）；
  每个 agent 的挂载参数另有 `AgentxxPluginAgentMountSpec::config_json`。
- 工具：`toolAsync(ctx, ref, 名字, 描述, schema, onWorkerAsync(体))`，体返回
  `std::string` 或 `ToolResult`；阻塞工作放工作池。
- 能力：`capabilityAsync(ctx, 短名, 实现行)`；插件自己的 id 由主程序补成
  `plugin.<插件名>.<短名>`。调用方用 `invoke_cap`/`invokeCapAsync`。
- 网络：`pluginxx.net` 表的 `http.fetch`（`netCallWait` 形态用于工作线程）。
- 日志：`ctx.log.info/warn/error`；不允许 `std::cout`。

## 3. 方案

### 3.1 结构

```
agent/plugins/agentxx_paddle_ocr/
  agentxx_paddle_ocr.cpp   生命周期 / 工具 / 能力注册
  ocr_config.h/.cpp        参数解析、模型目录定位
  ocr_types.h              图片、文本框、识别结果
  image_io.h/.cpp          stb_image 解码、BGR float 转换、base64
  onnx_engine.h/.cpp       动态加载 onnxruntime.dll（只用 C API），会话封装
  ppocr_engine.h/.cpp      检测 + 识别（含 DB 后处理、CTC 解码）
  ocr_layout.h/.cpp        行/段落恢复、markdown 生成
  vl_client.h/.cpp         PaddleOCR-VL 客户端（llama-server，OpenAI 兼容接口）
  third_party/stb_image.h  图片解码（插件自带副本）
  plugin.yaml
  CMakeLists.txt
```

`resource/models/paddleocr/` 放模型（不进版本库）：

```
ppocr_v6/det/inference.onnx + inference.yml
ppocr_v6/rec/inference.onnx + inference.yml
ppocr_v6/rec/keys.txt            （由 inference.yml 的 character_dict 生成）
paddleocr_vl_1_8/*.gguf
```

### 3.2 后端选择

- `backend=ppocr`：进程内 ONNX Runtime。默认后端。
- `backend=vl`：把整张图交给 llama-server（`/v1/chat/completions`，图片用 data URL），
  提示词要求输出 markdown；服务地址与模型名来自配置。不可用时返回明确错误。
- `backend=auto`（默认）：`markdown=true` 且 VL 已配置（地址存在）时优先 VL，否则 ppocr。
  原因：VL 才能给出标题/表格等文档结构；PP-OCRv6 只做文字与段落。

### 3.3 工具参数

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径（PNG/JPG/BMP/WebP）或 http(s) 地址 |
| `keep_structure` | boolean | true | 保留换行与段落；false 时按阅读顺序拼成一段 |
| `markdown` | boolean | true | 输出 markdown（段落间空行、列表/标题规整）；false 时输出纯文本 |
| `backend` | enum | auto | `auto` / `ppocr` / `vl` |
| `with_boxes` | boolean | false | 结果 JSON 里附每行文字与坐标（调试用） |

工具正文给模型读；坐标、后端、耗时放在 `ToolResult` 的第二段元数据里（避免正文噪声）。

### 3.4 能力

短名 `ocr`，完整 id `plugin.agentxx_paddle_ocr.ocr`。
入参 JSON：`{"image": "...", "keepStructure": true, "markdown": true, "backend": "auto"}`；
返回值：`{"ok":true,"text":"...","backend":"ppocr","lines":[{"text":"...","box":[x1,y1,x2,y2]}],"elapsedMs":123}`。
本次不做能力调用侧的图片读取（调用方给路径或 base64 由插件处理）。

### 3.5 版面恢复

1. 检测框按中心 y 排序；同一行（纵向重叠 > 50%）按 x 合并为一个行框。
2. 行高取中位数；行间垂直间距 > 0.6 倍行高、或行首明显缩进、或上一行以句末标点结束时，
   另起一段。
3. `keep_structure=false`：全部行按阅读顺序用空格拼成一段。
4. `markdown=true`：段落之间空一行；行高超过中位数 1.35 倍且字数不超过 40 的行按标题输出
   （`## `）；以 `-`/`•`/`·` 开头的行统一成 `- `。
5. `CJK` 字符之间拼接不加空格，拉丁词之间加空格。

限制：没有版面模型，表格不还原成管道表；需要表格/公式时用 VL 后端。

### 3.6 配置项（插件 args）

```yaml
plugin:
  list:
    - path: agentxx_paddle_ocr
      args:
        model_dir: resource/models/paddleocr
        onnxruntime: ""                 # 空 = 插件目录/系统 PATH 找 onnxruntime.dll
        det_model: ppocr_v6/det/inference.onnx
        rec_model: ppocr_v6/rec/inference.onnx
        rec_keys: ppocr_v6/rec/keys.txt
        det_limit_side_len: 960
        det_thresh: 0.2
        det_box_thresh: 0.45
        det_unclip_ratio: 1.4
        rec_batch_size: 8
        rec_max_width: 3200
        vl:
          base_url: ""                  # 例如 http://127.0.0.1:8118/v1
          model: PaddleOCR-VL-1.8-0.9B
          timeout_ms: 120000
          auto_start: false
          server_exe: ""
          model_path: paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF.gguf
          mmproj_path: paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF-mmproj.gguf
          gpu_layers: 99
```

`model_dir` 相对路径按会话工作目录解析；默认值同时尝试 `resource/models/paddleocr`。
环境变量 `AGENTXX_PADDLE_OCR_MODEL_DIR` 可覆盖（便于测试）。

### 3.7 测试

- 单元测试（`agent/test/plugin/test_paddle_ocr.cpp`）：
  行/段落/markdown 生成、CJK 拼接、框排序、配置解析、base64 编解码。
  这些不需要模型，始终跑。
- 模型测试：模型存在时对 `resource/testdata/paddle_ocr_sample.png` 做识别，断言包含
  “PaddleOCR” 与中文关键词；模型缺失时打印 SKIP。
- 插件加载测试：复用现有 `plugins` 模块的目录加载流程（构建产物放
  `exec/plugins/agentxx_paddle_ocr/`）。

## 4. 风险与未决

- 模型下载速度受网络限制（约 200 KB/s）；VL 权重 1.8 GB 需要较长时间，插件在模型缺失时
  明确报错而不是崩溃。
- llama.cpp 需要单独准备；本次不把 llama.cpp 源码放进仓库，只在文档里给命令。
- 检测后处理用轴对齐包围框（不做旋转矩形与透视裁剪），倾斜文本的识别率略低于官方
  实现；后续可补最小面积矩形。
