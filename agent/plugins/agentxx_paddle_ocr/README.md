# agentxx_paddle_ocr —— 本地 OCR 插件

把图片里的文字读出来, 供模型或其他插件使用:

- **工具** `paddle_ocr`: 识别一张图片, 默认按段落输出 markdown;
- **能力** `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 返回带每行文字与坐标的 JSON。

识别在插件进程内完成: PP-OCRv6 检测 + 识别, 推理用 ONNX Runtime。
适合截图、单据、单行/多行文字的读取; 文档结构 (标题、表格、公式) 建议交给带图片输入的
视觉模型, 本插件不依赖外部服务。

## 1. 准备模型

模型放在 `resource/models/paddleocr/` (已被 `.gitignore` 忽略):

```
resource/models/paddleocr/
  ppocr_v6/det/inference.onnx
  ppocr_v6/det/inference.yml
  ppocr_v6/rec/inference.onnx
  ppocr_v6/rec/inference.yml
  ppocr_v6/rec/keys.txt              # 由 rec 的 inference.yml 里 character_dict 生成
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

`PP-OCRv6` 还有 `tiny` / `small` 两档权重 (`PP-OCRv6_{tiny,small}_{det,rec}_onnx`),
CPU 较弱或想减小体积时换掉 `det_model` / `rec_model` 即可, 字典要换成对应权重的 `keys.txt`。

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
```

环境变量 `AGENTXX_PADDLE_OCR_MODEL_DIR` 可以覆盖 `model_dir` (测试和换机器时方便)。

## 4. 工具参数

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径 (PNG/JPG/BMP/WebP/GIF) 或 http(s) 地址 |
| `keep_structure` | bool | `true` | 保留换行与段落; `false` 按阅读顺序拼成一段 |
| `markdown` | bool | `true` | 输出 markdown (段落空行、列表、标题); `false` 纯文本 |
| `with_boxes` | bool | `false` | 正文末尾附每行文字与像素坐标 (JSON) |

相对路径按会话工作目录解析。

## 5. 能力接口

```json
// 入参
{"image": "page.png", "keepStructure": true, "markdown": true}
// 返回
{"ok": true, "text": "...", "elapsedMs": 1234,
 "lines": [{"text": "...", "score": 0.99, "box": [x1, y1, x2, y2]}]}
```

其他插件经 `agentxx.capabilities` 的 `invoke` 调用
(`plugin.agentxx_paddle_ocr.ocr`)。

## 6. 限制

- 没有版面模型: 表格不会还原成管道表, 多栏页面按从上到下排序。
- 倾斜文本用轴对齐包围框裁剪, 明显倾斜的图片识别率会下降。
- PP-OCRv6 的 ONNX 权重一次只处理一行 (批量输入只有第一行有结果), 所以
  `rec_batch_size` 默认 1; 换成支持批量的权重后再调大。
- 只做图片; PDF 需要先转成图片。

## 7. 自检

插件目录里的 `selftest.cpp` 检查文本整理、配置解析、base64, 并在模型存在时对
`resource/testdata/paddle_ocr_sample.png` 跑一次 PP-OCRv6:

```powershell
# 先构建 (不参与 ALL)
cmake --build agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build `
  --target agentxx_paddle_ocr_selftest --config Debug
# 运行 (插件目录里有 onnxruntime.dll)
$env:PATH = "agent/build/windows-debug/exec;$env:PATH"
agent/build/windows-debug/exec/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr_selftest.exe `
  resource/testdata/paddle_ocr_sample.png resource/models/paddleocr
```
