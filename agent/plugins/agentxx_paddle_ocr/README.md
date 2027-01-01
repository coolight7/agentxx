# agentxx_paddle_ocr —— 本地 OCR 前端插件

把图片里的文字读出来，供模型或其他插件使用：

- **工具** `paddle_ocr`：识别一张本地图片，默认按段落输出 markdown；
- **能力** `plugin.agentxx_paddle_ocr.ocr`：同一次识别，返回带每行文字、坐标与版面区域的 JSON。

推理不在这个插件里：它经能力 `plugin.agentxx_ggml.paddle_ocr` 交给
[`agentxx_ggml`](../agentxx_ggml/README.md) 插件的 `paddle-ocr` 引擎，模型文件、阈值与任务队列
都配在 ggml 插件那边（见 ggml README 的 OCR 一节）。本插件只做三件事：校验图片路径、
调 ggml 的能力、把结果整理成文字 / markdown 输出。只处理本地文件，网络图片请调用方先存成临时文件。

## 1. 支持平台

`windows` / `linux` / `macos` / `android` / `ios` 都编：本插件没有平台相关代码，也没有
链接推理运行库。推理所在 `agentxx_ggml` 插件的平台范围与开关见它的 README（移动端默认只编
llama.cpp 与 OCR 引擎）。

## 2. 启用插件

除了本插件，还需要启用 `agentxx_ggml` 并配一条 `engine: paddle-ocr` 的模型：

```yaml
plugin:
  list:
    - path: ${AGENTXX_EXEC_DIR}/plugins/agentxx_paddle_ocr
      enabled: true
      args:
        model: ocr-small              # 可选: ggml 里那条 OCR 模型的 name; 空 = 让 ggml 挑唯一一个
        task_timeout_ms: 600000       # 单次调用等结果的上限 (毫秒; 0 = 不限, 最大 24 小时)

    - path: ${AGENTXX_EXEC_DIR}/plugins/agentxx_ggml
      enabled: true
      args:
        models:
          - name: ocr-small
            engine: paddle-ocr
            det: { model: D:/models/paddleocr/ggml/det_small.gguf }
            rec: { model: D:/models/paddleocr/ggml/rec_small.gguf }
            # 可选阶段: layout / cls / doc_ori / unwarp / table, 给了 model 才启用
```

插件清单用 `optional_depends: [agentxx_ggml]` 声明这层关系：没有装 ggml 插件时本插件照常
加载，调用时返回“无法调用 `plugin.agentxx_ggml.paddle_ocr`”的明确错误。

### 2.1 插件参数

| 键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `model` | string | 空 | 传给 ggml 的 OCR 模型名；空 = 让 ggml 挑唯一一个 OCR 模型（配了多个时必须写） |
| `task_timeout_ms` | int | `600000` | 单次调用等结果的上限（毫秒）；`0` = 不限，超过 24 小时按 24 小时算 |

旧参数（`ppocr` / `det` / `rec` / `layout` / `cls` / `doc_ori` / `unwarp` / `table` /
`det_model` / `det_thresh` / `rec_model` / `layout_model` / `table_model` / `model_dir` /
`model_size` / `idle_release_ms`）已经搬到 ggml 插件的 OCR 模型分段，这里写了不生效，
启动日志会逐条列出被忽略的键。

## 3. 工具参数（`paddle_ocr`）

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `image` | string | 必填 | 本地图片路径（PNG/JPG/BMP/WebP/GIF） |
| `keep_structure` | bool | `true` | 保留换行与段落；`false` 按阅读顺序拼成一段 |
| `markdown` | bool | `true` | 输出 markdown（段落空行、列表、标题）；`false` 纯文本 |
| `with_boxes` | bool | `false` | 正文末尾附区域与文字行的 JSON（坐标） |

相对路径按会话工作目录解析；文件不存在时直接返回错误，不会调 ggml。

## 4. 能力接口

```json
// 入参
{"image": "page.png", "keepStructure": true, "markdown": true, "withBoxes": false, "workDir": ""}
// 返回
{"ok": true, "text": "...", "elapsedMs": 1234,
 "lines": [{"text": "...", "score": 0.99, "box": [x1, y1, x2, y2]}],
 "regions": [{"kind": "paragraph_title", "score": 0.9, "box": [...], "order": 0,
              "lines": [...], "markdown": "<table>...</table>"}]}
```

- 下划线与驼峰两种键名都认（`keep_structure` / `keepStructure` 等）；
- `docAngle` 只在整页方向转正过（非 0）时出现；
- `regions` 只在 ggml 那边启用了版面模型时出现，按阅读顺序排列；不在任何区域里的文字行
  会归入一个 `text` 区域，不会丢；表格区域的 `markdown` 是 HTML 表格（整页表格在顶层
  `table` 字段里，由前端拼成 HTML）；
- 取消：等待能力结果期间每 50ms 看一次取消令牌，取消后立即返回，迟到的结果被丢弃。

## 5. 正文怎么拼

ggml 返回的 `lines` / `regions` / `table` 由这里渲染成给模型读的正文：

- 有版面区域时按区域顺序拼：标题加 `#`（文档标题）或 `##`（段落 / 图表标题），公式用
  `$$...$$` 包起来，图片区域在 markdown 下输出占位 `[figure]`，表格区域用 HTML 表格
  （关了 markdown 或没保留结构时改用区域内的文字行）；
- 没有区域但有整页表格（`table` 字段）时输出表格 HTML，选项同上；
- 都没有时把文字行按位置整理成段落（同一行的碎片合并、按垂直间距切段、列表项各自成段、
  中英文之间按需补空格）；
- 没有任何文字时正文是 `No text detected in the image.`。

## 6. 限制

- 没有公式识别：公式区域只按行输出并用 `$$` 包起来；
- 版面阶段认出的表格区域，如果 ggml 那边没配 `table` 模型，只输出区域内的文字行；
- 倾斜文本用轴对齐包围框裁剪，明显倾斜的图片识别率会下降；
- 只做本地图片；PDF 与网络图片需要调用方先转成本地图片。

## 7. 测试与自检

- 纯逻辑（段落整理、表格 HTML、配置解析、结果 JSON 解析）在
  `agentxx_test paddle_ocr`（`agent/test/plugin/test_paddle_ocr.cpp`）；
- 推理的端到端自检在 ggml 插件里，走与能力同一条路（模型池 + 队列 + `TavCapabilities::runOcr`）：

```powershell
# 先配一个 ocr 的 args JSON（模型路径用绝对路径）
agent/build/windows-debug/exec/plugins/agentxx_ggml/agentxx_ggml_selftest.exe `
  --ocr ocr_args.json resource/testdata/paddle_ocr_sample.png out.json
```

自检程序需要把 `exec` 加进 `PATH`（调试构建的 ASan 运行库在那里）。
