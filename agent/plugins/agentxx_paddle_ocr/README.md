# agentxx_paddle_ocr —— 本地 OCR 插件

把图片里的文字读出来, 供模型或其他插件使用:

- **工具** `paddle_ocr`: 识别一张本地图片, 默认按段落输出 markdown;
- **能力** `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 返回带每行文字、坐标与版面区域的 JSON。

推理在本进程内完成: 插件链接 ONNX Runtime, 用一条专用线程按队列执行任务,
模型常驻内存, 空闲一段时间后释放。只处理本地文件, 网络图片请调用方先存成临时文件。

## 1. 准备模型

模型放在 `resource/models/paddleocr/` (已被 `.gitignore` 忽略), 按档位分目录:

```
resource/models/paddleocr/
  ppocr_v6/tiny/{det,rec}/inference.onnx + inference.yml + rec/keys.txt
  ppocr_v6/small/{det,rec}/...
  ppocr_v6/medium/{det,rec}/...
  layout/inference.onnx        # 可选: 版面检测 (PP-DocLayout_plus-L)
```

三档体积 (检测 + 识别):

| 档位 | 检测 | 识别 | 说明 |
|---|---|---|---|
| `tiny` | 1.8 MB | 4.5 MB | 最快, 适合移动端与大批量 |
| `small` | 9.9 MB | 21 MB | 精度与速度折中 |
| `medium` | 62 MB | 77 MB | 默认, 精度最高 |

下载 (PowerShell; 国内可用 ModelScope 地址替换 huggingface.co):

```powershell
$root = "resource/models/paddleocr"
foreach ($size in @("tiny","small","medium")) {
  curl.exe -L --create-dirs -o "$root/ppocr_v6/$size/det/inference.onnx" `
    "https://huggingface.co/PaddlePaddle/PP-OCRv6_${size}_det_onnx/resolve/main/inference.onnx"
  curl.exe -L -o "$root/ppocr_v6/$size/det/inference.yml" `
    "https://huggingface.co/PaddlePaddle/PP-OCRv6_${size}_det_onnx/resolve/main/inference.yml"
  curl.exe -L -o "$root/ppocr_v6/$size/rec/inference.onnx" `
    "https://huggingface.co/PaddlePaddle/PP-OCRv6_${size}_rec_onnx/resolve/main/inference.onnx"
  curl.exe -L -o "$root/ppocr_v6/$size/rec/inference.yml" `
    "https://huggingface.co/PaddlePaddle/PP-OCRv6_${size}_rec_onnx/resolve/main/inference.yml"
}
# 可选: 版面模型
curl.exe -L --create-dirs -o "$root/layout/inference.onnx" `
  "https://huggingface.co/PaddlePaddle/PP-DocLayout_plus-L_onnx/resolve/main/inference.onnx"
curl.exe -L -o "$root/layout/inference.yml" `
  "https://huggingface.co/PaddlePaddle/PP-DocLayout_plus-L_onnx/resolve/main/inference.yml"
```

`keys.txt` 是每行一个字符的字典 (顺序与训练时一致)。用 Python 从各自的 `inference.yml` 生成:

```python
import yaml
for size in ("tiny", "small", "medium"):
    base = f"resource/models/paddleocr/ppocr_v6/{size}/rec"
    with open(f"{base}/inference.yml", encoding="utf-8") as f:
        chars = yaml.safe_load(f)["PostProcess"]["character_dict"]
    with open(f"{base}/keys.txt", "w", encoding="utf-8", newline="\n") as f:
        for ch in chars:
            f.write(str(ch) + "\n")
```

## 2. 准备 ONNX Runtime

插件**链接** ONNX Runtime, 不再运行期 `dlopen`:

- 构建时用 `resource/libs/onnxruntime/onnxruntime.lib` (Linux: `libonnxruntime.so`);
- 运行期需要 `onnxruntime.dll` 在**主程序目录**或系统搜索路径里 (构建会复制到
  `exec/` 与插件目录);
- 想完全静态链接, 用 ORT 源码 `--build_shared_lib OFF` 编出静态库, 把它传给
  `-DAGENTXX_PADDLE_OCR_ORT_STATIC_LIB=<lib>`。

准备好运行库后构建: `agent/script/windows_debug_build.bat` 会带上插件;
插件单独构建用 `pwsh -File agent/script/build_plugins.ps1 agentxx_paddle_ocr`。

## 3. 启用插件

`agentxx-config.yaml`:

```yaml
plugin:
  list:
    - path: ${AGENTXX_EXEC_DIR}/plugins/agentxx_paddle_ocr
      enabled: true
      args:
        model_dir: resource/models/paddleocr   # 相对启动目录; 也可用绝对路径
        model_size: medium                     # tiny / small / medium
```

完整参数 (未写的用默认值):

```yaml
args:
  model_dir: resource/models/paddleocr
  model_size: medium              # 档位: 只决定下面三个路径的默认值
  det_model: ""                   # 空 = ppocr_v6/<model_size>/det/inference.onnx
  rec_model: ""                   # 空 = ppocr_v6/<model_size>/rec/inference.onnx
  rec_keys: ""                    # 空 = ppocr_v6/<model_size>/rec/keys.txt
  det_limit_side_len: 960         # 检测时长边缩到这个值以内
  det_thresh: 0.2                 # 概率图二值化阈值
  det_box_thresh: 0.45            # 文本框平均概率阈值
  det_unclip_ratio: 1.4           # 文本框外扩
  rec_batch_size: 1               # 当前 ONNX 权重按单样本导出, 保持 1
  rec_max_width: 3200             # 识别输入宽度上限
  idle_release_ms: 300000         # 空闲释放: >0 空闲多少毫秒后释放; 0 队列空即释放; <0 常驻
  layout_model: ""                # 给了才启用版面: layout/inference.onnx
  layout_threshold: 0.5           # 版面区域分数阈值
```

环境变量 `AGENTXX_PADDLE_OCR_MODEL_DIR` 可以覆盖 `model_dir`。

## 4. 工具参数

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径 (PNG/JPG/BMP/WebP/GIF) |
| `keep_structure` | bool | `true` | 保留换行与段落; `false` 按阅读顺序拼成一段 |
| `markdown` | bool | `true` | 输出 markdown (段落空行、列表、标题); `false` 纯文本 |
| `with_boxes` | bool | `false` | 正文末尾附区域与文字行的 JSON (坐标) |

相对路径按会话工作目录解析。

## 5. 能力接口

```json
// 入参
{"image": "page.png", "keepStructure": true, "markdown": true}
// 返回
{"ok": true, "text": "...", "elapsedMs": 1234,
 "lines": [{"text": "...", "score": 0.99, "box": [x1, y1, x2, y2]}],
 "regions": [{"kind": "paragraph_title", "box": [...], "lines": [...]}]}
```

`regions` 只在启用版面模型时出现, 按阅读顺序排列。

## 6. 工作方式

- 插件启动时创建一条工作线程, 工具与能力都把任务放进它的队列;
- 模型在第一次任务时加载, 后续任务复用, 同一时刻只跑一个任务;
- 空闲达到 `idle_release_ms` 后释放模型内存 (下次任务重新加载), 日志里会记一行
  `OCR models released after idle ...`;
- `idle_release_ms: 0` 适合批处理: 队列空了就释放; 负数适合常驻服务。

## 7. 限制

- 没有表格结构、公式、文本行/整页方向分类: 这些模型官方只发布 Paddle 权重,
  需要先转 ONNX, 插件暂未接入; 版面模型能给出区域类型与阅读顺序, 表格只输出区域内的文字行。
- 倾斜文本用轴对齐包围框裁剪, 明显倾斜的图片识别率会下降。
- PP-OCRv6 的 ONNX 权重一次只处理一行 (批量输入只有第一行有结果), `rec_batch_size` 默认 1。
- 只做本地图片; PDF 与网络图片需要调用方先转成本地图片。

## 8. 自检

插件目录里的 `selftest.cpp` 检查文本整理、配置解析、base64、工作线程与空闲释放,
并在模型存在时按 tiny / small / medium 各跑一次识别, 另外跑一次版面阶段:

```powershell
cmake --build agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build `
  --target agentxx_paddle_ocr_selftest --config Debug
$env:PATH = "agent/build/windows-debug/exec;$env:PATH"
agent/build/windows-debug/exec/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr_selftest.exe `
  resource/testdata/paddle_ocr_sample.png resource/models/paddleocr
```
