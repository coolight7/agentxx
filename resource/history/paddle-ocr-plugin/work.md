# 工作记录：OCR 插件（agentxx_paddle_ocr）

## 1. 改动文件

### 新增插件目录 `agent/plugins/agentxx_paddle_ocr/`

| 文件 | 内容 |
|---|---|
| `agentxx_paddle_ocr.cpp` | 生命周期入口；`start` 读插件参数，`mount` 注册工具 `paddle_ocr`、读路径权限、能力 `ocr` |
| `ocr_types.h` | 图片、检测框、识别行、请求/结果结构 |
| `ocr_config.h/.cpp` | 插件参数解析、挂载参数覆盖、模型路径解析、`readEnvVar` |
| `image_io.h/.cpp` | stb_image 解码、灰度/BGR 转换、base64 编解码、MIME 判断 |
| `ocr_layout.h/.cpp` | 行合并、段落切分、列表/标题处理、markdown 与纯文本输出 |
| `onnx_engine.h/.cpp` | 运行期加载 `onnxruntime.dll`（`LoadLibraryW`/`dlopen`），只用 C API |
| `ppocr_engine.h/.cpp` | PP-OCRv6 检测（DB 后处理）与识别（CTC 解码） |
| `http_util.h/.cpp` | 在工作线程同步等待 `pluginxx.net` 的 http 结果 |
| `vl_client.h/.cpp` | PaddleOCR-VL 客户端（OpenAI 兼容接口），可启动并结束 `llama-server`；后续按用户要求删除，见 §7 |
| `ocr_service.h/.cpp` | 取图 → 选后端 → 识别 → 文本/JSON |
| `selftest.cpp` | 开发自检程序（不随 ALL 构建） |
| `third_party/stb_image.h` | 图片解码单头文件副本 |
| `third_party/onnxruntime/*.h` | ONNX Runtime C API 头（运行期动态加载，不链接导入库） |
| `plugin.yaml` | 插件清单 |
| `CMakeLists.txt` | 独立动态库 + 内置合并两个分支；构建后复制 `plugin.yaml` 与 `onnxruntime.dll` |
| `README.md` | 配置、用法、限制说明 |

### 修改的已有文件

- `agent/CMakeLists.txt`：新增 option `AGENTXX_ENABLE_PLUGIN_PADDLE_OCR`。
- `agent/plugins/CMakeLists.txt`：同名 option + `agentxx_load_plugin(agentxx_paddle_ocr ...)`。
- `agent/test/CMakeLists.txt`：把 `ocr_layout.cpp`、`ocr_config.cpp`、`image_io.cpp` 加入 `agentxx_test_SOURCES`
  （测试用同一份实现，不复制逻辑）。
- `agent/test/test.cpp`：注册测试模块 `paddle_ocr`。
- `agent/test/plugin/test_paddle_ocr.cpp`、`agent/test/include/agentxx-test/plugin/test_paddle_ocr.h`：纯逻辑测试。
- `agentxx-config.yaml`：`plugin.list` 增加 `agentxx_paddle_ocr`（`enabled: true`）。
- `.gitignore`：忽略 `/resource/libs/`（ONNX Runtime 运行库）。
- `docs/zh-cn/design/plugins.md`：新增插件说明（§13.2）。
- `docs/en/design/plugins.md`：插件表新增一行。

### 资源

- `resource/testdata/paddle_ocr_sample.png`：1000×560 测试图（标题 + 英文 + 中文 + 三项列表）。
- `resource/libs/onnxruntime/onnxruntime.dll`：构建时复制到插件目录（不进版本库）。
- `resource/models/paddleocr/`：模型目录（不进版本库）。

## 2. 实现要点

- **两个后端**
  - `ppocr`：进程内 ONNX Runtime，检测 + 识别，只用 ONNX Runtime C API，运行期按路径加载动态库，
    缺库时报"找不到 onnxruntime"而不是加载失败退出。
  - `vl`：把整张图以 data URL 交给 `llama-server` 的 `/v1/chat/completions`，提示词要求输出 markdown；
    服务地址、模型名、超时、是否自动启动 `llama-server`、权重与视觉投影路径都在配置里。
  - `auto`（默认）：`markdown=true` 且配置了 VL 地址时先用 VL，失败回落到 PP-OCRv6 并写 warn 日志说明原因。
- **参数**：`image`（必填，路径或 http(s)）、`keep_structure`（默认 true）、`markdown`（默认 true）、
  `backend`（`auto`/`ppocr`/`vl`）、`with_boxes`（默认 false）。
- **输出**：正文是给模型读的文本（markdown 或纯文本）；坐标、后端、耗时放在 `ToolResult` 的元数据，
  不混在正文里。
- **能力**：短名 `ocr`，完整 id `plugin.agentxx_paddle_ocr.ocr`，入参与工具参数同名（驼峰），
  返回 `{"ok":true,"text":"...","backend":"ppocr","lines":[...],"elapsedMs":123}`。
- **版面恢复**（无版面模型时的近似做法）：按中心 y 排序 → 纵向重叠合并成行 → 行高与行距判断段落 →
  超大字行按标题、常见项目符号统一成 `- ` → CJK 之间不加空格，拉丁词之间加空格。

## 3. 实现中遇到的问题

- **rec ONNX 权重只支持单样本**：一次传多行时只有第一行有结果。`rec_batch_size` 默认改为 1，
  并在配置注释、README、设计文档里写明原因。
- **识别输入右侧补零**：按官方 `CrnnResizeImg` 补 0，不能复制边缘像素，否则窄图或批量时识别为空。
- **`OnnxEngine::load` 自锁**：入口加锁后内部再调 `unload()` 会重复加锁，改成私有的 `unloadLocked()`。
- **测试构建拿到旧目标**：`exec/agentxx_test.exe` 是旧副本，新测试只出现在
  `agentxx_test_repo-build/Debug/agentxx_test.exe`，跑测试要用后者（见 implementation-notes 的头文件/产物提示）。
- **平台宏与停用词**：`boundaries` 规则 17 要求平台判定用 `XX_IS_*_D`（原来写的 `_WIN32`/`__APPLE__` 已替换）；
  注释与 README 里的停用词（`拉起`、`票据`）已按对照表改写。

## 4. 验证

构建（Windows debug）：

```
cmake --build agent/build/windows-debug/agentxx_lib_repo-prefix/src/agentxx_lib_repo-build \
  --config Debug --target agentxx_paddle_ocr agentxx_paddle_ocr_selftest
```

结果：`agentxx_paddle_ocr.dll` 与 `agentxx_paddle_ocr_selftest.exe` 生成在
`agent/build/windows-debug/exec/plugins/agentxx_paddle_ocr/`，同目录已复制 `onnxruntime.dll`；无警告。

测试（Windows debug，用 `agentxx_test_repo-build/Debug/agentxx_test.exe`）：

| 命令 | 结果 |
|---|---|
| `agentxx_test --log-level warn paddle_ocr` | 20 通过 |
| `agentxx_test --log-level warn boundaries` | 22 通过 |
| `agentxx_test --log-level warn config_validation` | 47 通过 |

模型自检 `agentxx_paddle_ocr_selftest.exe`：配置解析 6 项、路径解析 3 项、base64 2 项、VL 请求/响应 3 项
全部通过；用真实 PP-OCRv6 权重识别 `resource/testdata/paddle_ocr_sample.png`，输出识别出标题
`PaddleOCR OCR Test`、中文与数字，`[PASS] 识别出英文标题/中文/数字`，最后 `ALL PASSED`。

插件加载（`agentxx --dump-config`）：

- `agentxx_paddle_ocr v1.0.0 [enabled] load=62ms mounts=1(root) events=1 caps=1`
- 注册工具 `paddle_ocr`、该工具权限、能力 `plugin.agentxx_paddle_ocr.ocr`。

控制面端到端（`agentxx server --config <临时配置> --port 7023` + `POST /cli`）：

```
{"cmd":"tool.call","args":{"name":"paddle_ocr",
 "args":{"image":"resource/testdata/paddle_ocr_sample.png","keep_structure":true,"markdown":true}}}
```

返回 `status=ok`，正文为带段落与列表的 markdown（耗时约 10 s）。`markdown=false`、`keep_structure=false`、
缺图报错、`backend=vl`（对本地 mock 服务）均按预期返回。

## 5. 模型

| 文件 | 大小 | 状态 |
|---|---|---|
| `ppocr_v6/det/inference.onnx` | 62,032,837 | 完成 |
| `ppocr_v6/rec/inference.onnx` | 76,554,979 | 完成 |
| `ppocr_v6/rec/inference.yml` | 150,580 | 完成 |
| `ppocr_v6/rec/keys.txt` | 74,947（18,708 行） | 完成（由 `character_dict` 生成） |
| `ppocr_v6/det/inference.yml` | 886 | 完成 |
| `paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF-mmproj.gguf` | 881,770,560 | 完成，SHA256 `7562bdda...ab567` 与上游一致 |
| `paddleocr_vl_1_8/PaddleOCR-VL-1.8-GGUF.gguf` | 935,768,736 | 完成，SHA256 `01583c92...414ac` 与上游一致 |

`keys.txt` 由 `rec/inference.yml` 的 `character_dict` 逐行生成，识别解码按此表查下标。

## 6. 剩余事项

- PaddleOCR-VL-1.8 真实权重未做端到端推理：本机没有 `llama-server` 可执行文件，插件侧的协议
  （请求体、响应解析、去掉代码围栏）已用本地 mock 服务验证。补测方法：装好 llama.cpp 后
  `llama-server -m PaddleOCR-VL-1.8-GGUF.gguf --mmproj PaddleOCR-VL-1.8-GGUF-mmproj.gguf --port 8118 --alias ...`，
  再把 `vl.base_url` 指过去跑 `paddle_ocr`。两个 GGUF 已下完并校验过 SHA256。
  （该后端随后被移除，见 §7；模型文件仍在磁盘上，未再使用。）

## 7. 后续改动：移除 PaddleOCR-VL 后端

用户判断 PaddleOCR-VL-1.8 本质就是视觉语言模型（LLM），而主程序已有图片输入能力，
不值得为它维护一个额外的 `llama-server` 进程，因此删掉 `backend=vl` 与 `auto` 选择逻辑。

删除内容：

- `vl_client.h/.cpp`（OpenAI 兼容请求、响应解析、`llama-server` 进程管理）整体删除。
- `OcrConfig::vl`（`VlConfig`）与 `vl.*` 配置项、`applyVlJson`。
- 工具参数 `backend`（只剩一个后端，不再需要选择），能力入参同步去掉。
- 结果里 `backend` 与 `vlError` 字段，以及回落时的 warn 日志。
- `selftest` 与测试里的 VL 请求/响应用例（改为校验 `rec_batch_size` 默认值）。
- README、设计文档 §13.2、`agentxx-config.yaml` 注释里的 VL 说明与 `plugin.yaml` 描述。

验证：插件与自检程序重新构建无警告；`agentxx_test paddle_ocr` 19 项通过；
`boundaries` 22 项、`config_validation` 47 项通过；`agentxx_paddle_ocr_selftest` ALL PASSED；
控制面 `tool.call` 返回同一份 markdown（约 5.9 s）。
- 表格不还原成管道表、倾斜文本用轴对齐框裁剪（识别率略低于官方最小面积矩形做法）。
- `rec_batch_size` 保持 1；换成支持批量的权重后可调大。
- 英文文档只加了插件表一行，§13.2 的完整说明暂未翻译。
