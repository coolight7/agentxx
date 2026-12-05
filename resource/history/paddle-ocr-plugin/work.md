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

## 8. 后续改动：直接链接、专用线程、三档模型、版面阶段

用户要求：改为直接链接 ONNX Runtime、用本进程内的线程与任务队列而不是额外进程、模型常驻并
按空闲时间释放、只支持本地文件、下载 tiny/small/medium 三档、把可选模型阶段做成"配置了路径
才启用"。

改动：

- **链接 ONNX Runtime**：删除 `onnx_engine.cpp`（运行期 `dlopen`）与 `http_util.cpp`（不再下载图片），
  新增 `onnx_runtime.cpp`：链接 `onnxruntime.lib`，用 `OrtGetApiBase` 取 API 表；输入类型按模型
  自报的 float32/int64 填；输出支持 float32/int64/int32。CMake 把运行库复制到主程序目录
  （插件加载器用的是普通 `LoadLibraryW`，依赖库按"可执行文件目录 → 系统目录 → PATH"查找），
  并支持 `-DAGENTXX_PADDLE_OCR_ORT_STATIC_LIB=` 换成自己编的静态库。
- **专用线程 + 队列**：新增 `ocr_worker.cpp`；插件启动时起一条线程，工具与能力把任务入队，
  同一时刻只跑一个任务；`idle_release_ms` 解释为 `> 0` 空闲后释放（默认 300000）、`0` 队列空即释放、
  `< 0` 常驻，释放时写一行日志。
- **只读本地文件**：`loadLocalImage` 负责相对路径解析与解码，去掉网络下载与 `agentxx.net` 依赖。
- **三档模型**：`resource/models/paddleocr/ppocr_v6/{tiny,small,medium}/{det,rec}`；`model_size`
  决定默认路径，`det_model` / `rec_model` / `rec_keys` 仍可单独覆盖。三档字典分别为 6 904、
  18 708、18 708 个字符，`keys.txt` 由各自的 `inference.yml` 生成。
- **版面阶段**：新增 `layout_engine.cpp`（PP-DocLayout_plus-L，输入 `image` 800×800 与
  `im_shape`/`scale_factor`，导出输出是 `[N,6]` = 类别、分数、x1、y1、x2、y2）。区域按类型渲染
  （标题加 `#`/`##`、表格用区域文字、图片占位），文字行按中心点归到区域。
- `ocr_layout.cpp` 增加 `orderRegions` 与 `renderRegions`；测试覆盖档位补全、空闲释放配置、
  区域排序与渲染。

验证：

- 插件与自检程序构建无警告；`agentxx_test paddle_ocr` 31 项、`boundaries` 22 项、
  `config_validation` 47 项全部通过。
- 自检：tiny / small / medium 三档都识别出标题、中文与数字；tiny 与 small 在 `idle_release_ms=0`
  下确认释放（日志出现释放记录）；版面阶段在样例图上得到 3 个区域并输出 `## PaddleOCR OCR Test`。
- 控制面端到端（small 档 + 版面，`idle_release_ms=0`）返回带标题的 markdown，耗时 17.7 s（含首次加载）。

未完成：

- 表格结构（SLANet_plus）：模型已下载并跑通推理，但结构 token 解码与单元格行列还原不正确
  （输出的 token 序列与预期不符），按"宁可不出错"的原则未接入流水线，配置项也一并去掉。
- 文本行/整页方向分类、公式识别、文档去扭曲：官方只发布 Paddle 权重（无 ONNX），需要
  paddle2onnx 转换；本次尝试安装 paddlepaddle/paddle2onnx 未完成，未接入。
## 9. 平台声明、静态链接与去脚本化（2026-12-05）

按用户要求做的四点改动：插件声明支持 Android/iOS；ONNX Runtime 静态链接进插件动态库；
模型选择不做系统分化、只由配置决定；整条流程不依赖 Python 或其他脚本。

改动文件：

| 文件 | 内容 |
|---|---|
| `agent/plugins/agentxx_paddle_ocr/CMakeLists.txt` | 平台 gate 改为 `windows linux macos android ios`；按 `static/<平台>-<架构>/` 查找 ONNX Runtime 静态库并静态链接（含各平台系统库）；移动端只接受静态库；`-DAGENTXX_PADDLE_OCR_ORT_STATIC_LIB` 显式指定、`-DAGENTXX_PADDLE_OCR_ORT_EXTRA_LIBS` 追加依赖、`-DAGENTXX_PADDLE_OCR_REQUIRE_STATIC` 强制静态；动态链接退路只在桌面平台保留 |
| `agent/plugins/agentxx_paddle_ocr/model_yaml.h/.cpp` | 新增：按行解析 `inference.yml` 的 `PostProcess.character_dict`（块状/行内列表、引号与 `''` 转义、行尾注释） |
| `agent/plugins/agentxx_paddle_ocr/ppocr_engine.h/.cpp` | 字典加载改为 `loadDictionary`：有 `keys.txt` 用它，没有就读识别模型同目录的 `inference.yml`；`model_dir` 为空时给出明确错误；`unload` 同步改名 |
| `agent/plugins/agentxx_paddle_ocr/ocr_config.h` | `modelDir` 不再有默认值（模型放哪由配置决定，各平台一致） |
| `agent/plugins/agentxx_paddle_ocr/agentxx_paddle_ocr.cpp` | 启动日志：`model_dir` 未配置时写 warn，日志里显示 `<not set>` |
| `agent/plugins/agentxx_paddle_ocr/layout_engine.cpp` | 调试开关改用 `readEnvVar`，去掉 MSVC 的 `getenv` 警告 |
| `agent/plugins/agentxx_paddle_ocr/selftest.cpp` | 新增 `inference.yml` 字典解析、与 `keys.txt` 条目数对比、无 `keys.txt` 时识别、`model_dir` 未配置时报错四个用例 |
| `agent/test/plugin/test_paddle_ocr.cpp`、`agent/test/CMakeLists.txt` | 新增 `testYamlDictionary`（块状/行内/错误路径/标量解码）与 `model_dir` 默认空断言；测试源码加入 `model_yaml.cpp` |
| `agent/plugins/agentxx_paddle_ocr/README.md` | 重写：平台表、静态链接目录布局与参数、字典读 `inference.yml`、`model_dir` 必填、不需要 Python 的说明、paddle2onnx 的作用 |
| `docs/zh-cn/design/plugins.md`、`docs/en/design/plugins.md` | §13.2 与插件表按静态链接、五平台、配置选模型、字典读模型文件改写；§14 平台矩阵补一句 |
| `agentxx-config.yaml` | 该插件的示例注释改为 `args.model_dir` 必填（`enabled` 保持用户原值） |

设计要点：

- **静态库布局**：`resource/libs/onnxruntime/static/<平台>-<架构>/`（Windows 用 `onnxruntime.lib`，
  其他平台用 `libonnxruntime.a`），也可以直接把库放 `static/`；目录不存在时才考虑动态库。
- **平台与模型解耦**：配置键与档位在所有平台相同，`model_dir` 无默认值，移动端由使用方给绝对路径。
- **字典来自模型文件**：`PostProcess.character_dict` 与 `keys.txt` 是同一份字典的两种写法；
  自检在三档上对比条目数（6904 / 18708 / 18708）一致，并跑通只用 `inference.yml` 的识别。

验证：

- 插件、自检程序、`agentxx_test` 构建无警告。
- `agentxx_test paddle_ocr boundaries config_validation`：52 / 22 / 47 全通过。
- 自检 `ALL PASSED`：三档字典条目数与 `keys.txt` 一致；tiny/small 空闲释放；版面 3 个区域；
  没有 `keys.txt` 时用 `inference.yml` 正常识别；`model_dir` 未配置时给出错误。
- 静态链接分支：临时放一个占位 `static/win-x64/onnxruntime.lib` 后 configure 报
  `linking static ONNX Runtime: ...`；`REQUIRE_STATIC=ON` 且没有静态库时报
  `static ONNX Runtime not found under .../static/win-x64; plugin skipped`。

未完成（受环境限制）：

- 本机无法取得或编译 ONNX Runtime 静态库：GitHub 不可访问（源码与发布物都下不到），
  NuGet 官方包只有动态库。因此本机构建仍走动态链接退路；静态链接代码路径已实现并用占位库
  验证了 configure 行为，真正的静态产物需要在能拿到 `libonnxruntime.a` / `onnxruntime.lib`
  的环境里再编一次。
- Android / iOS 只做了声明与构建分支，没有交叉编译验证：两端的静态库需要按 ABI 各备一份。

## 10. 改用 yaml-cpp 与"继续用动态库"的决定

两件事：

1. **字典解析改用项目已有的 yaml-cpp**（`agent/third_party/yaml-cpp`，静态库，`agentxx_chatbot`
   已在用）：`model_yaml.cpp` 只保留 `YAML::Load` + `PostProcess.character_dict`，删掉自写的
   300 行按行解析器与 `decodeYamlScalar`；CMake 加 `find_package(yaml-cpp REQUIRED)`，
   插件、内置合并目标、自检程序都链接 `yaml-cpp::yaml-cpp`。
   验证：`paddle_ocr` 50 项、`boundaries` 22 项、`config_validation` 47 项通过；自检三档字典
   条目数仍为 6904 / 18708 / 18708，与 `keys.txt` 一致。

2. **网络重试结论与决定**：Clash 在 `127.0.0.1:7897`（系统代理未开），走代理后 GitHub 上
   其他仓库（vscode/linux/onnx/flatbuffers/protobuf/abseil）与 gitlab 都能下载，但
   `microsoft/onnxruntime` 的 raw/codeload/API/各分支全部 404（用户说明是微软把部分仓库
   转为私有做安全审查）；gitcode 镜像能 `ls-remote` 拿到 v1.32.0，但 `git clone` 在 0 字节处
   停滞（直连、代理、`protocol.version=0` 都试过），archive 地址返回的是站点 HTML；
   gitee 无此镜像，ghproxy 一类镜像对该仓库 404；PyPI/NuGet 没有任何带静态库的包
   （`onnxruntime-static`、`onnxruntime-cpp` 均 404）。

   决定：**继续用动态库**，静态链接分支保留到以后：
   - 插件与 README、设计文档改回"动态库是默认形态"（`onnxruntime.dll` 随主程序分发）；
   - 静态库分支、`REQUIRE_STATIC`、`static/<平台>-<架构>/` 目录约定保留，放好库就自动改链；
   - 静态库要注意是 Release 的 `/MD` 运行时，插件也要用 Release 构建（否则 LNK2038）。

## 11. 方向分类、去扭曲与表格结构（2026-12-06）

官方 Hugging Face 现已提供 ONNX 权重，直接下载即可，不再需要 paddle2onnx 转换：
`PaddlePaddle/PP-LCNet_x0_25_textline_ori_onnx`、`PP-LCNet_x1_0_doc_ori_onnx`、`UVDoc_onnx`、
`SLANet_plus_onnx`，已下载到 `resource/models/paddleocr/{textline_ori,doc_ori,unwarp,table_onnx}`。

| 文件 | 内容 |
|---|---|
| `orient_engine.h/.cpp` | 方向分类：文本行 160×80/两类，整页 224×224/四类（短边 256 + 居中裁剪）；输出先看是不是概率分布，是就直接取最大，否则补一次 softmax |
| `unwarp_engine.h/.cpp` | UVDoc 去扭曲：输入整图 BGR/0..1，输出同尺寸展平图（模型输出就是图，不是位移场） |
| `table_codec.h/.cpp` | 表格结构与 HTML（纯逻辑）：按 PaddleOCR 的 `TableLabelDecode` 建字典（`merge_no_span_structure` 去 `<td>`、补 `<td></td>`，前后加 sos/eos）、逐位置 argmax、td token 取框、文字按中心点入格、HTML 转义 |
| `table_engine.h/.cpp` | SLANet_plus 推理：长边缩到 488 再右下补零，ImageNet 归一化；从同目录 `inference.yml` 读结构字典 |
| `ocr_service.*` | 流水线顺序：整页方向 → 去扭曲 → 版面 → 识别 → （表格区域）表格结构；结果 JSON 增加 `docAngle` |
| `ocr_config.*` | 新键 `cls_model` / `cls_threshold` / `doc_ori_model` / `doc_ori_threshold` / `unwarp_model` / `unwarp_max_side` / `table_model` |
| `selftest.cpp` | 新增方向分类（正向/倒置/顺时针 90 度）、流水线级方向修正、去扭曲（尺寸、亮度、识别）、表格（token、单元格、HTML）用例；另加 `--probe` 打印模型输入输出 |
| `agent/test/plugin/test_paddle_ocr.cpp` | 新增方向/去扭曲配置解析与 `testTableCodec`（字典构建、解码、文字入格、HTML 转义） |
| 文档 | README（模型下载、参数、7.1~7.3 三个阶段）、`plugins.md` §13.2、英文插件表 |

关键结论：

- **分类模型输出已经是 softmax 概率**，再套一次 softmax 会把 0.9999 压成 0.73，导致阈值判断错误；
- **整页方向模型给出的是当前倾角**，转正要反方向旋回去（顺时针 90 度 → 需要顺时针 270 度）；
- **UVDoc 的 ONNX 输出是展平后的图**（PaddleX 的 `doctr_img`），不是网格；大图先缩小再跑；
- **SLANet_plus 的结构输出是逐位置类别概率**（[1,T,50]），字典 48 项 + sos/eos 正好 50 类，
  不再靠猜 token 序列。

验证：

- 自检 `ALL PASSED`：方向（正向 0.99999 / 倒置 0.99989）、整页顺时针 90 度判为 90 度且转正后识别正确、
  去扭曲 1000×560 耗时约 320 ms、表格解出 8 个单元格并生成 HTML；
- `agentxx_test paddle_ocr` 81 项通过。

未完成：

- **公式识别**：官方 `PaddlePaddle/PP-FormulaNet_plus-L_onnx` 仓库只有 README，没有 `inference.onnx`。
  可用的第三方来源有：`jinzhenj/PP-FormulaNet_plus-M_onnx`（单文件 566 MB，内含 UniMERNet 分词器，
  输入是 1×1×384×384 灰度图）与 `ningpp/PP-FormulaNet_plus-L-ONNX`（encoder 366 MB +
  decoder 329 MB + `tokenizer.json`，需要自己写贪心解码与 KV cache）。两者都要求：
  实现自回归解码、读 tokenizer 词表把 id 转回 LaTeX、处理公式区域的预处理（单通道、384×384）。
  这是一项独立任务，本轮未开工。

## 12. 公式识别不再做、主配置补上 OCR 参数示例

用户的决定：公式识别不做了。上面两个第三方来源（`jinzhenj/PP-FormulaNet_plus-M_onnx`、
`ningpp/PP-FormulaNet_plus-L-ONNX`）只作为以后想重启时的线索保留，插件里不加公式阶段，
`ocr_service` 的流水线也不再预留公式分支。

主配置 `agentxx-config.yaml` 里原来 OCR 只有 4 行注释加 `path` / `enabled`，看不出要配什么。
现在改成：

- 逐键说明：`model_dir`（必填，也可用环境变量）、`model_size`（档位）、`det_model` / `rec_model` /
  `rec_keys`（含"没有 `keys.txt` 时读同目录 `inference.yml`"的说明）、`det_*` 四个检测参数、
  `rec_batch_size` / `rec_max_width`、`idle_release_ms` 三种取值的含义、以及五个可选阶段的模型路径与阈值；
  每项后面括号里写默认值，和 `ocr_config.h` 保持一致；
- `args:` 示例只留必填与常用的三项（`model_dir` / `model_size` / `idle_release_ms`），
  可选阶段用注释列出相对 `model_dir` 的路径，需要时去掉注释即可；
- 样例保持 `enabled: false`，模型不入库，下载地址指向插件 README。

核对方式：

- 配置里的键与 `applyConfigJson` 逐个对上，`model_dir` 相对进程当前目录、阶段路径相对 `model_dir`
  的说明与 `resolvePath` 的用法一致；
- `agentxx_test/plugin/test_paddle_ocr.cpp` 的配置用例补上 `layout_threshold` 与 `table_model`，
  让示例里出现的键都有解析断言；
- `agentxx.exe --dump-config` 打印的插件行是
  `agentxx_paddle_ocr [disabled] args=[model_dir, model_size, idle_release_ms]`，`config issues[0]`；
- `agentxx_test --log-level warn paddle_ocr config_keys config_loader config_validation boundaries`
  → 819 项通过（原来 817，新增两条断言）。

剩余：移动端只做了构建分支与平台声明，没有交叉编译实测；静态库链接分支仍是占位库验证。

## 13. 插件参数改为按阶段分组

用户指出平铺键名的结构不好：键一多就分不清哪个属于哪一段，应该按结构体分。
现在插件参数改成按阶段分组，每组一个子对象，名字都用短键：

```yaml
args:
  ppocr: { dir: <模型根目录>, size: tiny|small|medium }
  det: { model, limit_side_len, thresh, box_thresh, unclip_ratio }
  rec: { model, keys, batch_size, max_width }
  layout: { model, threshold }
  cls: { model, threshold }
  doc_ori: { model, threshold }
  unwarp: { model, max_side }
  table: { model }
  idle_release_ms: 300000
```

代码里的 `OcrConfig` 同样拆开，不再是一堆平铺字段：`PpocrConfig` / `DetConfig` / `RecConfig` /
`LayoutConfig` / `OrientConfig`（`cls` 与 `doc_ori` 共用，默认阈值分别 0.9 与 0）/ `UnwarpConfig` /
`TableConfig`，各阶段的参数只在自己那份结构体里。

旧键与新位置对照（平铺写法已不生效，启动日志用 `legacyFlatArgs` 提示）：

| 旧键 | 新位置 |
|---|---|
| `model_dir` / `model_size` | `ppocr.dir` / `ppocr.size` |
| `det_model` / `det_limit_side_len` / `det_thresh` / `det_box_thresh` / `det_unclip_ratio` | `det.model` / `det.limit_side_len` / `det.thresh` / `det.box_thresh` / `det.unclip_ratio` |
| `rec_model` / `rec_keys` / `rec_batch_size` / `rec_max_width` | `rec.model` / `rec.keys` / `rec.batch_size` / `rec.max_width` |
| `layout_model` / `layout_threshold` | `layout.model` / `layout.threshold` |
| `cls_model` / `cls_threshold` | `cls.model` / `cls.threshold` |
| `doc_ori_model` / `doc_ori_threshold` | `doc_ori.model` / `doc_ori.threshold` |
| `unwarp_model` / `unwarp_max_side` | `unwarp.model` / `unwarp.max_side` |
| `table_model` | `table.model` |

改动文件：`ocr_config.h`（结构体拆分）、`ocr_config.cpp`（`subObject` 读子对象、
`legacyFlatArgs` 给旧键提示）、`ppocr_engine.*` / `ocr_service.*` / `layout_engine.*` /
`agentxx_paddle_ocr.cpp`（字段改名与提示日志）、`selftest.cpp` 与 `test_paddle_ocr.cpp`（改用分组写法，
新增旧键提示用例）、README 与 `plugins.md` §13.2、`agentxx-config.yaml` 示例。

验证：

- 自检 `ALL PASSED`（含新旧写法解析用例）；
- `agentxx_test --log-level warn paddle_ocr config_keys config_loader config_validation boundaries`
  → 无失败；
- `agentxx.exe --dump-config` 的插件行变成 `args=[ppocr, idle_release_ms]`，`config issues[0]`；
- 每个阶段字段只在自己那个子对象里读，只是给单个键时不覆盖其他段。


