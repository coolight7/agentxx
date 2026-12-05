# agentxx_paddle_ocr —— 本地 OCR 插件

把图片里的文字读出来, 供模型或其他插件使用:

- **工具** `paddle_ocr`: 识别一张图片, 默认按段落输出 markdown;
- **能力** `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 返回带每行文字与坐标的 JSON。

两个后端:

| 后端 | 模型 | 运行方式 | 适合 |
|---|---|---|---|
| `ppocr` (默认) | PP-OCRv6 检测 + 识别 (ONNX) | 插件进程内, ONNX Runtime | 截图、单据、单行/多行文字 |
| `vl` | PaddleOCR-VL-1.8 (GGUF) | 外部 llama.cpp 的 `llama-server` | 整页文档转 markdown (标题、表格、公式) |

`backend=auto` (默认) 在 `markdown=true` 且配置了 VL 地址时优先用 VL, 否则用 PP-OCRv6。

## 1. 准备模型

模型放在 `resource/models/paddleocr/` (已被 `.gitignore` 忽略):

```
resource/models/paddleocr/
  ppocr_v6/det/inference.onnx
  ppocr_v6/det/inference.yml
  ppocr_v6/rec/inference.onnx
  ppocr_v6/rec/inference.yml
  ppocr_v6/rec/keys.txt              # 由 rec 的 inference.yml 里 character_dict 生成
  paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF.gguf
  paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF-mmproj.gguf
```

下载 (PowerShell; 国内可用 ModelScope 地址替换 huggingface.co):

```powershell
$root = "resource/models/paddleocr"
curl.exe -L --create-dirs -o "$root/ppocr_v6/det/inference.onnx" `
  https://huggingface.co/PaddlePaddle/PP-OCRv6_medium_det_onnx/resolve/main/inference.onnx
curl.exe -L -o "$root/ppocr_v6/det/inference.yml" `
  https://huggingface.co/PaddlePaddle/PP-OCRv6_medium_det_onnx/resolve/main/inference.yml
curl.exe -L -o "$root/ppocr_v6/rec/inference.onnx" `
  https://huggingface.co/PaddlePaddle/PP-OCRv6_medium_rec_onnx/resolve/main/inference.onnx
curl.exe -L -o "$root/ppocr_v6/rec/inference.yml" `
  https://huggingface.co/PaddlePaddle/PP-OCRv6_medium_rec_onnx/resolve/main/inference.yml
```

`keys.txt` 是每行一个字符的字典 (顺序与训练时一致)。用 Python 从 `inference.yml` 生成:

```python
import yaml
with open("resource/models/paddleocr/ppocr_v6/rec/inference.yml", encoding="utf-8") as f:
    chars = yaml.safe_load(f)["PostProcess"]["character_dict"]
with open("resource/models/paddleocr/ppocr_v6/rec/keys.txt", "w", encoding="utf-8", newline="\n") as f:
    for ch in chars:
        f.write(ch + "\n")
```

PaddleOCR-VL-1.8 的两个 GGUF 文件从
`PaddlePaddle/PaddleOCR-VL-1.8-GGUF` 下载到 `paddleocr_vl_1_8/`。

## 2. 准备 ONNX Runtime

插件按路径动态加载 `onnxruntime.dll` (Linux: `libonnxruntime.so`), 不链接导入库。
把 ONNX Runtime 官方的 Windows x64 包解开, 取 `runtimes/win-x64/native/onnxruntime.dll`
放到 `resource/libs/onnxruntime/` (这个目录也被忽略)。构建时插件会把它复制到
`exec/plugins/agentxx_paddle_ocr/`; 也可以直接放到插件目录或用 `args.onnxruntime`
指定绝对路径。

## 3. 启用插件

`agentxx-config.yaml`:

```yaml
plugin:
  list:
    - path: ${AGENTXX_EXEC_DIR}/plugins/agentxx_paddle_ocr
      enabled: true
      args:
        model_dir: resource/models/paddleocr   # 相对启动目录; 也可用绝对路径
```

完整参数 (未写的用默认值):

```yaml
args:
  model_dir: resource/models/paddleocr
  onnxruntime: ""                 # 空 = 插件目录 / 应用目录 / PATH
  det_model: ppocr_v6/det/inference.onnx
  rec_model: ppocr_v6/rec/inference.onnx
  rec_keys: ppocr_v6/rec/keys.txt
  det_limit_side_len: 960         # 检测时长边缩到这个值以内
  det_thresh: 0.2                 # 概率图二值化阈值
  det_box_thresh: 0.45            # 文本框平均概率阈值
  det_unclip_ratio: 1.4           # 文本框外扩
  rec_batch_size: 1               # 当前 ONNX 权重按单样本导出, 保持 1
  rec_max_width: 3200             # 识别输入宽度上限
  vl:
    base_url: ""                  # 例如 http://127.0.0.1:8118/v1
    model: PaddleOCR-VL-1.8-0.9B  # llama-server 的 --alias
    timeout_ms: 120000
    auto_start: false             # 由插件启动 llama-server
    server_exe: ""                # 空 = PATH 里的 llama-server
    model_path: paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF.gguf
    mmproj_path: paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF-mmproj.gguf
    port: 8118
    gpu_layers: 99
    start_timeout_ms: 120000
```

环境变量 `AGENTXX_PADDLE_OCR_MODEL_DIR` 可以覆盖 `model_dir` (测试和换机器时方便)。

## 4. 工具参数

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径 (PNG/JPG/BMP/WebP/GIF) 或 http(s) 地址 |
| `keep_structure` | bool | `true` | 保留换行与段落; `false` 按阅读顺序拼成一段 |
| `markdown` | bool | `true` | 输出 markdown (段落空行、列表、标题); `false` 纯文本 |
| `backend` | string | `auto` | `auto` / `ppocr` / `vl` |
| `with_boxes` | bool | `false` | 正文末尾附每行文字与像素坐标 (JSON) |

相对路径按会话工作目录解析。

## 5. 能力接口

```json
// 入参
{"image": "page.png", "keepStructure": true, "markdown": true, "backend": "auto"}
// 返回
{"ok": true, "backend": "ppocr", "text": "...", "elapsedMs": 1234,
 "lines": [{"text": "...", "score": 0.99, "box": [x1, y1, x2, y2]}]}
```

其他插件经 `agentxx.capabilities` 的 `invoke` 调用
(`plugin.agentxx_paddle_ocr.ocr`)。

## 6. 启动 PaddleOCR-VL 后端

官方给出的 C++ 用法是 llama.cpp。先准备 `llama-server` (带 `--mmproj` 支持), 然后:

```bash
llama-server --model resource/models/paddleocr/paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF.gguf \
  --mmproj resource/models/paddleocr/paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF-mmproj.gguf \
  --alias PaddleOCR-VL-1.8-0.9B --host 127.0.0.1 --port 8118 \
  --ctx-size 16384 --n-gpu-layers 99 --parallel 1
```

把 `vl.base_url` 指到 `http://127.0.0.1:8118/v1` 即可; 也可以设 `vl.auto_start: true`
和 `vl.server_exe`, 由插件负责启动与结束进程。插件把整张图交给服务, 提示词要求输出
markdown; 版面切分 (PP-DocLayoutV4) 与逐区域识别不在本插件内。

## 7. 限制

- 没有版面模型: 表格不会还原成管道表, 多栏页面按从上到下排序; 需要文档结构时用 VL 后端。
- 倾斜文本用轴对齐包围框裁剪, 明显倾斜的图片识别率会下降。
- PP-OCRv6 的 ONNX 权重一次只处理一行 (批量输入只有第一行有结果), 所以
  `rec_batch_size` 默认 1; 换成支持批量的权重后再调大。
- 只做图片; PDF 需要先转成图片。

## 8. 自检

插件目录里的 `selftest.cpp` 检查文本整理、配置解析、base64 与 VL 响应解析, 并在模型
存在时对 `resource/testdata/paddle_ocr_sample.png` 跑一次 PP-OCRv6:

```powershell
# 先构建 (不参与 ALL)
cmake --build agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build `
  --target agentxx_paddle_ocr_selftest --config Debug
# 运行 (插件目录里有 onnxruntime.dll)
$env:PATH = "agent/build/windows-debug/exec;$env:PATH"
agent/build/windows-debug/exec/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr_selftest.exe `
  resource/testdata/paddle_ocr_sample.png resource/models/paddleocr
```
