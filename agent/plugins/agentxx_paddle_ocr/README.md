# agentxx_paddle_ocr —— 本地 OCR 插件

把图片里的文字读出来, 供模型或其他插件使用:

- **工具** `paddle_ocr`: 识别一张本地图片, 默认按段落输出 markdown;
- **能力** `plugin.agentxx_paddle_ocr.ocr`: 同一次识别, 返回带每行文字、坐标与版面区域的 JSON。
- **可选阶段** (给了对应模型路径才启用): 版面分区、整页方向转正、文本行方向转正、文档去扭曲。

推理在本进程内完成: 插件链接 ONNX Runtime（动态库）, 用一条专用线程按队列执行任务,
模型常驻内存, 空闲一段时间后释放。只处理本地文件, 网络图片请调用方先存成临时文件。
整条流程都是 C++: 模型文件、字典、推理都直接读原文件, 不需要 Python 或其他脚本参与。

## 1. 支持平台

源码与配置在五个平台上是同一份, 模型档位和路径全部由插件参数决定, 不按平台区分:

| 平台 | 编译 | ONNX Runtime |
|---|---|---|
| Windows / Linux / macOS | 支持 | 动态库（`onnxruntime.dll` 随主程序一起分发）；静态链接可选 |
| Android / iOS | 支持 | 只接受静态库，暂未出产物 |

在移动端把 `ppocr.dir` 写成绝对路径 (或应用沙箱里的路径), 桌面端相对路径按进程当前目录解析。

## 2. 准备模型

模型放在 `resource/models/paddleocr/` (已被 `.gitignore` 忽略), 按档位分目录:

```
resource/models/paddleocr/
  ppocr_v6/tiny/{det,rec}/inference.onnx + inference.yml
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
# 可选: 文本行方向分类 (0/180 度)
curl.exe -L --create-dirs -o "$root/textline_ori/inference.onnx" `
  "https://huggingface.co/PaddlePaddle/PP-LCNet_x0_25_textline_ori_onnx/resolve/main/inference.onnx"
curl.exe -L -o "$root/textline_ori/inference.yml" `
  "https://huggingface.co/PaddlePaddle/PP-LCNet_x0_25_textline_ori_onnx/resolve/main/inference.yml"
# 可选: 整页方向分类 (0/90/180/270 度)
curl.exe -L --create-dirs -o "$root/doc_ori/inference.onnx" `
  "https://huggingface.co/PaddlePaddle/PP-LCNet_x1_0_doc_ori_onnx/resolve/main/inference.onnx"
curl.exe -L -o "$root/doc_ori/inference.yml" `
  "https://huggingface.co/PaddlePaddle/PP-LCNet_x1_0_doc_ori_onnx/resolve/main/inference.yml"
# 可选: 文档去扭曲 (UVDoc)
curl.exe -L --create-dirs -o "$root/unwarp/inference.onnx" `
  "https://huggingface.co/PaddlePaddle/UVDoc_onnx/resolve/main/inference.onnx"
curl.exe -L -o "$root/unwarp/inference.yml" `
  "https://huggingface.co/PaddlePaddle/UVDoc_onnx/resolve/main/inference.yml"
# 可选: 表格结构 (SLANet_plus)
curl.exe -L --create-dirs -o "$root/table/inference.onnx" `
  "https://huggingface.co/PaddlePaddle/SLANet_plus_onnx/resolve/main/inference.onnx"
curl.exe -L -o "$root/table/inference.yml" `
  "https://huggingface.co/PaddlePaddle/SLANet_plus_onnx/resolve/main/inference.yml"
```

**识别字典**直接取识别模型目录里 `inference.yml` 的 `PostProcess.character_dict`,
下载完就能用, 不用再生成 `keys.txt`。如果手里已经有 `keys.txt` (每行一个字符),
也可以放在 `ppocr_v6/<档位>/rec/keys.txt` 或由 `rec.keys` 指定, 插件优先用它。

## 3. 准备 ONNX Runtime（动态库）

ONNX Runtime 官方发布的就是动态库, 插件链接它的导入库, 运行期加载 `onnxruntime.dll`
(Linux / macOS 是对应后缀的同名库)。构建会把动态库复制到 `exec/` 与
`exec/plugins/agentxx_paddle_ocr/`, 和主程序放在一起, 插件加载时能在可执行文件目录里找到。

```
resource/libs/onnxruntime/
  include/            头文件
  onnxruntime.dll     运行库
  onnxruntime.lib     导入库 (构建时链接用)
```

- 插件自带的 C API 头是 API 版本 32, 要配 ONNX Runtime 1.32 的动态库; 换版本时三个文件一起换掉再构建;
- 放在别处用 `-DAGENTXX_PADDLE_OCR_ORT_DIR=<目录>` 指定;
- 插件目录里也会放一份, 方便单独运行自检程序。

### 3.1 静态链接（可选, 以后再考虑）

静态链接的构建分支保留着：把静态库放到 `resource/libs/onnxruntime/static/<平台>-<架构>/`
(Windows 用 `onnxruntime.lib`, 其他平台用 `libonnxruntime.a`), 或用
`-DAGENTXX_PADDLE_OCR_ORT_STATIC_LIB=<库文件>` 指定, 构建就改链静态库、不再复制动态库。
静态库要从 ONNX Runtime 源码编 (`--build_shared_lib OFF`), 且是 Release 的 `/MD` 运行时,
所以用静态库时插件也要在 Release 配置下构建。`-DAGENTXX_PADDLE_OCR_REQUIRE_STATIC=ON`
可以在找不到静态库时直接跳过本插件 (Android / iOS 默认就是这个行为)。

- 目录名取 `static/<平台>-<架构>/`, 平台是 `win` / `linux` / `macos` / `android` / `ios`,
  架构是 `x64` / `arm64` / `armv7`; 也可以直接把库放在 `static/` 下。
- 静态库要按目标平台各编一份 (iOS 用设备架构, Android 按 ABI), 其 `ORT_API_VERSION` 要和
  插件自带的 C API 头一致 (当前 32)。
- 需要用到的其他库 (例如厂商运行时) 用 `-DAGENTXX_PADDLE_OCR_ORT_EXTRA_LIBS=<库;库>` 追加。

准备好运行库后构建: `agent/script/windows_debug_build.bat` 会带上插件;
插件单独构建用 `pwsh -File agent/script/build_plugins.ps1 agentxx_paddle_ocr`。

## 4. 启用插件

`agentxx-config.yaml`:

```yaml
plugin:
  list:
    - path: ${AGENTXX_EXEC_DIR}/plugins/agentxx_paddle_ocr
      enabled: true
      args:
        ppocr:
          dir: D:/models/paddleocr        # 必填; 相对路径按进程当前目录解析
          size: medium                    # tiny / small / medium
```

完整参数 (未写的用默认值)。参数按阶段分组, 每组只管自己那一段;
`ppocr` 是基础识别的位置, `det` / `rec` 是它的两个子阶段, 其余每组都是可选阶段:

```yaml
args:
  ppocr:
    dir: ""                       # 必填: 含 ppocr_v6/ (与可选 layout/) 的目录
    size: medium                  # 档位: 只决定 det.model / rec.model / rec.keys 的默认值
  det:
    model: ""                     # 空 = ppocr_v6/<size>/det/inference.onnx
    limit_side_len: 960           # 检测时长边缩到这个值以内
    thresh: 0.2                   # 概率图二值化阈值
    box_thresh: 0.45              # 文本框平均概率阈值
    unclip_ratio: 1.4             # 文本框外扩
  rec:
    model: ""                     # 空 = ppocr_v6/<size>/rec/inference.onnx
    keys: ""                      # 空 = ppocr_v6/<size>/rec/keys.txt; 没有该文件时读 inference.yml
    batch_size: 1                 # 当前 ONNX 权重按单样本导出, 保持 1
    max_width: 3200               # 识别输入宽度上限
  layout:                         # 给了 model 才启用版面
    model: ""                     # layout/inference.onnx
    threshold: 0.5                # 区域分数阈值
  cls:                            # 给了 model 才启用文本行方向 (0/180)
    model: ""                     # textline_ori/inference.onnx
    threshold: 0.9                # 置信度下限, 低于它不旋转
  doc_ori:                        # 给了 model 才启用整页方向 (0/90/180/270)
    model: ""                     # doc_ori/inference.onnx
    threshold: 0.0                # 置信度下限; 0 = 总是按 top1 转正
  unwarp:                         # 给了 model 才启用去扭曲
    model: ""                     # unwarp/inference.onnx
    max_side: 1600                # 去扭曲前把长边缩到这个值以内
  table:                          # 给了 model 才启用表格结构
    model: ""                     # table/inference.onnx
  idle_release_ms: 300000         # 空闲释放: >0 空闲多少毫秒后释放; 0 队列空即释放; <0 常驻
  task_timeout_ms: 600000         # 单次调用等结果的最长时间 (毫秒; 0 = 不限)
```

环境变量 `AGENTXX_PADDLE_OCR_MODEL_DIR` 可以覆盖 `ppocr.dir`。
每 agent 的挂载参数 (`mount.args`) 按插件名覆盖同一组键, 只需写想改的那几项。

旧版的平铺写法 (`model_dir` / `det_thresh` / `layout_model` ...) 已不再生效,
启动日志会逐条提示对应的新位置。

## 5. 工具参数

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径 (PNG/JPG/BMP/WebP/GIF) |
| `keep_structure` | bool | `true` | 保留换行与段落; `false` 按阅读顺序拼成一段 |
| `markdown` | bool | `true` | 输出 markdown (段落空行、列表、标题); `false` 纯文本 |
| `with_boxes` | bool | `false` | 正文末尾附区域与文字行的 JSON (坐标) |

相对路径按会话工作目录解析。

## 6. 能力接口

```json
// 入参
{"image": "page.png", "keepStructure": true, "markdown": true}
// 返回
{"ok": true, "text": "...", "elapsedMs": 1234,
 "lines": [{"text": "...", "score": 0.99, "box": [x1, y1, x2, y2]}],
 "regions": [{"kind": "paragraph_title", "box": [...], "lines": [...]}]}
```

`regions` 只在启用版面模型时出现, 按阅读顺序排列; 不在任何区域里的文字行会归入一个
`text` 区域, 不会丢。

## 7. 工作方式

- 插件启动时创建一条工作线程, 工具与能力都把任务放进它的队列;
- 模型在第一次任务时加载, 后续任务复用, 同一时刻只跑一个任务;
- 空闲达到 `idle_release_ms` 后释放模型内存 (下次任务重新加载), 日志里会记一行
  `OCR models released after idle ...`;
- `idle_release_ms: 0` 适合批处理: 队列空了就释放; 负数适合常驻服务;
- 单次调用最多等 `task_timeout_ms` (默认 10 分钟, 0 = 不限); 超时或取消后调用方不再等结果,
  任务由工作线程自己收尾; 停止时队列里没开始的任务直接按失败返回。

### 7.1 方向分类 (可选)

- **整页方向** (`doc_ori.model`): 检测前先判断页面是否横倒 (0/90/180/270 度), 需要时把整张图
  转正, 后面的版面与识别都在转正后的图上做。模型给出的是当前倾角, 插件反方向旋回去;
  结果 JSON 里的 `docAngle` 是转正时顺时针旋转的角度 (未转正时不出现)。默认 `doc_ori.threshold: 0`
  表示总是按最可能的类别转正 (与 PaddleOCR 一致), 想保守一点可以调高。
- **文本行方向** (`cls.model`): 每行裁出来后先判断是否倒置, 置信度达到 `cls.threshold`
  (默认 0.9) 才转 180 度再识别。它只修正单行的字形方向, 阅读顺序靠整页方向或版面阶段。

### 7.2 文档去扭曲 (可选)

配置 `unwarp.model` 后用 UVDoc 把拍歪、卷曲的页面展平: 模型输入是整张图 (BGR, 0..1 归一化,
不缩放), 输出同尺寸的展平图, 插件直接用它做后续检测与识别。大图会先把长边缩到
`unwarp.max_side` (默认 1600) 再跑, 所以结果坐标相对缩小后的图。

### 7.3 表格结构 (可选)

配置 `table.model` 后, 版面阶段认出的表格区域会用 SLANet_plus 单独识别:

- 区域按 PaddleOCR 的预处理缩放到长边 488 并补零, 输出逐位置的结构类别与单元格框;
- 结构字典直接取模型同目录 `inference.yml` 的 `PostProcess.character_dict` (含
  `merge_no_span_structure` 处理), 不需要额外的字典文件;
- 单元格框按原图坐标还原, 行文字按中心点填进对应单元格, 最后拼成 HTML 表格;
- 只有 `markdown: true` 且 `keep_structure: true` 时才输出 HTML 表格, 否则表格里的文字按
  同一批文字行普通渲染 (纯文本 / 拼成一段);
- 没有版面结果时, 整张图当作一块表格处理。

## 8. 限制

- 没有公式识别: 官方没有可直接用的 ONNX 权重, 现有第三方权重需要自写自回归解码与分词, 暂未实现。
- 版面模型能给出区域类型与阅读顺序; 没配 `table.model` 时表格只输出区域内的文字行。
- 倾斜文本用轴对齐包围框裁剪, 明显倾斜的图片识别率会下降。
- PP-OCRv6 的 ONNX 权重一次只处理一行 (批量输入只有第一行有结果), `rec.batch_size` 默认 1。
- 只做本地图片; PDF 与网络图片需要调用方先转成本地图片。

## 9. 自检

插件目录里的 `selftest.cpp` 检查文本整理、配置解析、base64、`inference.yml` 字典解析、
工作线程与空闲释放, 并在模型存在时按 tiny / small / medium 各跑一次识别、跑一次版面阶段、
再跑一次"没有 keys.txt 只用 inference.yml"的识别:

```powershell
cmake --build agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build `
  --target agentxx_paddle_ocr_selftest --config Debug
$env:PATH = "agent/build/windows-debug/exec;$env:PATH"
agent/build/windows-debug/exec/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr_selftest.exe `
  resource/testdata/paddle_ocr_sample.png resource/models/paddleocr
```
