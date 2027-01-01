# 实施记录

## 进度
- [x] 任务文档与初步调查（2026-12-31）
- [x] 模型转换器（ONNX → GGUF + 图程序）
- [x] 图程序解释器与 ggml 执行（det / rec / cls / doc_ori / unwarp / table / layout 已对上参考值）
- [x] layout 验证
- [x] table（含 Loop 解码）
- [x] ggml 插件配置、模型池、能力、面板
- [x] TaskQueue 多工作线程与 `queue_workers` 能力
- [x] `paddle_ocr` 插件改为能力调用并删除 ONNX
- [x] Android / iOS 构建调整（CMake 与条件编译，未在移动端实测）
- [x] 测试、文档、清理

## 第一步：文档与调查（2026-12-31）
- 新建 `resource/history/paddle-ocr-ggml/{index,plan,work}.md`。
- 调查了本地 6 类 ONNX 模型的算子构成、现有插件与 ggml 插件的结构，结论写在 `plan.md` §2。
- 本机 Python 有 `onnx` 1.17、`numpy`、`safetensors`，没有 `onnxruntime`/`gguf`；参考输出用 `onnx.reference.ReferenceEvaluator` 或直接读原插件输出。

## ggml 插件接入（1 月 1 日）

- `tav_config.h` / `tav_config.cpp`：`EngineKind::PaddleOcr`（`paddle-ocr`）、`ModelKind::Ocr`（`ocr`）、
  `OcrStageConfig` / `PaddleOcrSpec`（阶段 `det` / `rec` / `layout` / `cls` / `doc_ori` / `unwarp` / `table`，
  `detLimitSideLen` 960、`detThresh` 0.2、`detBoxThresh` 0.45、`detUnclipRatio` 1.4、`recMaxWidth` 3200、
  `recBatchSize` 1、`layoutThreshold` 0.5、`clsThreshold` 0.9、`docOriThreshold` 0、`unwarpMaxSide` 1600）、
  `parseOcrSpec`（`det` 与 `rec` 必填，顶层 `path` 与未知键告警，阶段选项只认表里的键，数值按范围截断）、
  `ocrStages()`、`resolveOcrStagePaths()`、`estimateModelBytes` 按阶段累加；`QueuePolicy::workers`
  （旧 `max_parallel` 报错并忽略）；paddle-ocr 在 `args` 里只认 `threads`。
- `runtime/engine.h`：`OcrRequest` / `OcrLine` / `OcrTableCell` / `OcrTableStructure` / `OcrRegionKind` /
  `OcrRegionResult` / `OcrResult` / `OcrModel`、`EngineSet::loadOcr`。
- `runtime/model_pool.{h,cpp}`：`ResidentModel::ocr` 与 `useMutex`；`loadEntry` 的 `PaddleOcr` 分支；
  `acquire` 里先把各阶段路径按 baseDir 补全。
- `runtime/task_queue.{h,cpp}`：多工作线程（`workers_`、`setWorkers`、`workers`、`spawnWorkerLocked`；
  `runLoop` 取到任务后锁 `model->useMutex`，同模型串行、不同模型并行）；`QueueState` 加 `workers` / `busy`，
  `current` 用逗号连接；状态 JSON 加 `workers` / `busy`。
- `tav_capability.{h,cpp}`、`tav_capability_register.h`：`TavCapabilities::runOcr`（入参 `image` /
  `imageBase64` / `model`，返回 `ok`、`elapsedMs`、`docAngle`、`lines`、`regions`、整页 `table`；失败为
  `{"ok":false,"error":...}`）与 `queueWorkers`（`{"workers":n}` 或 `{"add":n}`）；能力短名 `paddle_ocr`、
  `queue_workers`（全名 `plugin.agentxx_ggml.*`），`runOcr` 经 `offloadAsync` 交给主程序工作池。
- `agentxx_ggml.cpp`：引擎、能力与面板接入；用 `AGENTXX_GGML_WITH_SD` / `AGENTXX_GGML_WITH_AUDIO` 条件编译
  （成员、硬件列表、设备切换、引擎构造与 loader、summary 与 status 版本串、图片与视频工具块、语音工具块、
  stop 时 reset；宏为 0 时版本串写 `disabled`）。
- `tav_client.cpp`：client 侧同样登记两条能力（`registerTavCapabilitiesAsync`）。
- `tav_panel_source.cpp`：`appendOcrDetails` 显示各阶段模型名与阈值，OCR 模型不显示“模型文件/目录”。
- `selftest.cpp`：新增 `--ocr <args.json|file> <image> [out.json]`，走模型池 + 队列 + `TavCapabilities::runOcr`。
- `CMakeLists.txt`：平台门加 `android ios`；`_GGML_MOBILE` 下 `AGENTXX_GGML_SD` / `AGENTXX_GGML_AUDIO`
  默认 OFF；新增 `AGENTXX_GGML_SD` 选项与 `agentxx_ggml_engine_definitions`（给插件和 selftest 设两个宏）；
  SD 的 ExternalProject、链接与 runtime 复制都包在开关里；selftest 目标要两边都开；`llama.cpp` 子模块必须存在，
  sd / audio 子模块缺失时对应开关在配置阶段自动关掉。

## TaskQueue 多线程与 `queue_workers`

- 配置 `queue.workers`（1~64，默认 1）；旧 `queue.max_parallel` 报错并忽略。
- 任务执行时在 `ResidentModel::useMutex` 上排队：同一模型的任务串行，不同模型可以在多个工作线程上同时跑。
  测试 `testTaskQueueWorkers` 验证两模型并行 `maxActive == 2`、运行中 `setWorkers(4)` / `(1)`、`state` 的
  `busy` / `current` 与 `statusJson` 的 `workers` / `busy`。

## paddle_ocr 插件改为薄前端并删除 ONNX（1 月 1 日）

- `agentxx_paddle_ocr.cpp` 重写：经 `invoke_capability` 调用 `plugin.agentxx_ggml.paddle_ocr`（同步等待并每
  50ms 查一次取消），解析返回的 JSON 成 `OcrOutcome` 后按原有的 `renderText` / `renderRegions` /
  `renderTableHtml` 渲染；登记 `plugin.agentxx_paddle_ocr.ocr` 能力、挂载 `paddle_ocr` 工具（参数不变），
  旧配置键只给弃用提示。
- `ocr_config.{h,cpp}` 只留 `model`、`task_timeout_ms`；`ocr_service.{h,cpp}` 只留结果解析、文字排版与 JSON
  输出；`table_codec.{h,cpp}` 只留 `TableCell` / `TableStructure` / `renderTableHtml`。
- 删除：`onnx_runtime.*`、`ppocr_engine.*`、`layout_engine.*`、`orient_engine.*`、`unwarp_engine.*`、
  `table_engine.*`、`ocr_worker.*`、`image_io.*`、`image_ops.*`、`model_yaml.*`、`selftest.cpp`、
  `third_party/`（含 stb_image.h）；`agent/plugins/CMakeLists.txt` 去掉 yaml-cpp 与相关源文件。
- `plugin.yaml`：版本 1.1.0，描述改为薄前端；依赖写 `optional_depends: [agentxx_ggml]` 而不是计划里的
  `depends`：ggml 插件默认不参与构建（`AGENTXX_ENABLE_PLUGIN_GGML=OFF`），写强制依赖会让未编 ggml 时
  paddle_ocr 加载失败并破坏 `plugins` / `client_plugins` 的现有用例；调用 `paddle_ocr` 时 ggml 插件不在会
  返回明确错误。

## 构建与条件编译验证

- `-DAGENTXX_GGML_SD=OFF -DAGENTXX_GGML_AUDIO=OFF` 配置后编 `agentxx_ggml` 成功（配置日志显示 selftest 目标
  未创建，编译进入关闭分支），再恢复 ON 重新配置并编 `agentxx_ggml`、`agentxx_ggml_selftest` 成功。
- Android / iOS 未实测：本机没有交叉编译环境，只做了平台门、条件编译与上面这个关引擎分支的验证。

## 测试

- `agentxx_test --log-level warn paddle_ocr`：`passed=103 failed=0`（配置、结果解析、文字排版、表格 HTML）。
- `agentxx_test --log-level warn ggml_runtime`：`passed=163 failed=0`（新增 `testOcrConfig`、`testOcrModelPool`
  的 OCR 分支、`testTaskQueueWorkers`、`testEstimateModelBytes` 的 OCR 累加）。
- `agentxx_test --log-level warn plugins`：`passed=764 failed=0`；`client_plugins`：`passed=1437 failed=0`。
  机器负载高时 `plugins` 第 38 节 1000 次并发用例超时过一次，单独重跑通过，与本次改动无关。
- `agentxx_test --log-level warn boundaries config_keys`：`passed=26` 与 `passed=211`，全过。
- 自检端到端（Vulkan1，RTX 4060 Ti）：`ocr_min_gpu.json` + `paddle_ocr_sample.png` 识别 7 行文字，与预期
  一致（4.6s）；`ocr_full_gpu.json` 同上图全阶段 7 行、3 个区域（30s，当时机器较忙）；`ocr_table.json` +
  `paddle_ocr_table.png` 整页表格 22 个 token、8 个单元格，单元格文字为 Name / Value / Alice / 28 / Bob / 35。

## 问题与修复

- table 模型没有输出表格：`convert_paddle_ocr_to_gguf.py` 的 `read_yaml_chars` 在列表项与
  `character_dict:` 同缩进时提前结束（PaddleOCR 的 table yml 就是同缩进），table 字典只读到 3 项，解码出来
  的 token 全被当成无效。改成“`- ` 开头且缩进不小于字典缩进就是列表项”，重新生成 `table.gguf`（328 ops、
  546 tensors、dict 50），整页与区域表格都恢复。
- `boundaries` 规则 15 报 30 处用词：`宿主` 24 处改“主机”，`矩阵` 2 处改成“投影权重”，`串起来` 2 处改成
  “依次执行”，`归一化` 2 处改成“限制到”“像素标准化”。
- 清理：去掉 `ocr_graph.cpp` 的 `GGML_OCR_TRACE` / `GGML_OCR_DUMP` 调试代码与 `ocr_table_model.cpp` 的
  `[dbg]` 打印；`opGather(const ProgramOp&)` 去掉未用参数名消除 C4100。
- 删除临时文件：`agent/plugins/agentxx_ggml/tools/__pycache__/`、`resource/temp/check_yaml_parse.py`。

## 文档

- `docs/zh-cn/design/plugins.md`：§13.2 改为薄前端，§14 平台支持补充，§24 标题与表加 paddle-ocr，§24.2
  构建开关与子模块规则，§24.3 运行时（多线程、能力、模型种类、分段配置），§24.4 自检 `--ocr` /
  `--ocr-graph`，§24.5 面板参数，新增 §24.6 OCR 引擎。
- `docs/en/design/plugins.md`：只更新 `agentxx_paddle_ocr` 表格行（该页本来就未同步 §16 以后的章节）。
- `agent/plugins/agentxx_ggml/README.md`：补 OCR 引擎、转换器、`queue.workers`、能力、构建开关、`--ocr`
  自检、设备选择。
- `agent/plugins/agentxx_paddle_ocr/README.md`：重写为薄前端说明。

## 转换器与解释器（2026-12-31 至 2027-01-01）
- `agent/plugins/agentxx_ggml/tools/convert_paddle_ocr_to_gguf.py`：自写 GGUF v3 写出器，整理 ONNX 图
  （去 Identity/Dropout、GELU 链融合、Pow→sqr/sqrt、权重原样加 `.bias`/`.t`、常量折叠），
  program JSON 里另存 `weights`（权重的 ONNX 逻辑形状）与 `characters` 等元数据。
- `BatchNormalization` 改为发射 `bn` 算子（`[x, bn.N.scale, bn.N.shift]`，scale/shift 存一维数组），
  由解释器按实际秩把一维数组对齐到通道维，不再在转换期折成 4 维常量。
- `Resize` 支持运行时 sizes（`concat(shape[0:2], [712, 488])` 这类）：sizes 作为 `resize` 的
  第 2 个输入；运行时 scales 直接报错。
- 解释器在 `agent/plugins/agentxx_ggml/engines/paddle_ocr/`：
  `ocr_program.{h,cpp}`（program 解析）、`ocr_hostops.{h,cpp}`（gridSample / topK / gatherNd /
  where / padReflect / reduceMax 等宿主实现）、`ocr_graph.{h,cpp}`（`GraphModel` + `Runner`，
  逐 op 建立 ggml 图并按需分多次 compute）。
- 图按需分段：宿主机算子（reduce_max / pad reflect / cast 浮点转整 / where / topk / gather_nd /
  grid_sample）需要把张量拷回宿主时把当前段算完拷回，下一段再把值上传成新叶子。
- 踩过的坑（已修）：
  - 上传的张量要 `ggml_set_input`，否则它作为视图 view_src 时调度器不给它分配后端；
  - `ggml_permute` 的参数含义是“源维 k 挪到 axis_k”，softmax / reduce / transpose 三处都按这个改了；
  - `batch_norm` 折成 4 维常量与实际秩不对；
  - 深度卷积（group == c）与池化 max 的 pad 掩码符号；
  - 浮点二元算子的广播要按 numpy 规则对齐到 4 维；
  - `jInts` / `jNums` 失败时不能清空出参（否则读越界）；
  - `flushAndFetch` 原先只处理 `produced_` 里的值，漏了程序输入与跨段活跃值，改为遍历整个 `values_`；
  - 宿主机算子入口不再先 `asFloat`（会把宿主机数据上传成孤立张量，调度器找不到缓冲区），
    统一用 `Runner::fetchHost({名字...})`；
  - 拷回宿主的张量必须 `ggml_set_output`（gallocr 否则会把它的内存让给后面的算子，
    算完读回来是别的值）。之前 Add.83 等中间 dump 出现大误差就是这个原因。
- 逐模型数值对比（`ocr_diff.py` + `ort_ref.exe`，处理器与 ONNX Runtime 的参考输出对比，CPU 设备）：
  - det tiny (1,3,256,256)：max_abs 1.41e-7
  - rec tiny (1,3,48,320)：max_abs 9.48e-6
  - doc_ori (1,3,224,224)：max_abs 1.34e-7
  - cls textline_ori (1,3,80,160)：max_abs 6.56e-7
  - unwarp (1,3,128,128)：max_abs 1.39e-4（grid_sample 坐标放大误差，换 seed / 尺寸同量级）
  - rec tiny 走 Vulkan：max_abs 6.1e-4
  - det small / medium (1,3,256,256)：1.21e-7 / 1.30e-7
  - rec small / medium (1,3,48,320)：3.52e-5 / 1.11e-5（修了五维切片起点丢失的 bug 后才对上，见下）
  - table (1,3,488,488)：两个输出 (1,155,8) 与 (1,155,50)，max_abs 7.51e-6 / 2.44e-6

### 循环内的改动（1 月 1 日）
- `ocr_hostops`：新增 `transposeAny` / `concatAny` / `binaryBroadcast`，给逻辑维数超过 ggml 四维的值用。
- `Runner`：逻辑形状放不进 ggml 四维时（layout 的解码头有 5、6 维张量）留在宿主机上算，
  按需在 `opReshape` / `opTranspose` / `opSlice` / `opSqueeze` / `opConcat` / `opBinary` 里走宿主机分支；
  转换器去掉了这些张量的算子（Reshape/Unsqueeze/Squeeze/Mul/Add/Slice/Transpose/Concat/Shape）已全部覆盖。
- `Runner::fetchHost` 支持直接取权重（`weightHost`，按需拷一次，缓存在 `Impl::hostWeights`）。
- `sliceGgml` 的起点丢失：五维形状里会被丢掉的那个单位维在结果形状里换成了另一维，
  原来只看结果形状的维映射，算 slice 起点时把被丢掉那一维的起点漏了（rec small/medium 就是它）。
- `opMod` 的广播下标少了范围判断，短形状时下标下溢越界读（layout 最后一个 mod 算子卡在这里）。
- 转换器：整型空 initializer 当成真实的空数组常量（`reshape` 到标量要用它），
  空名字与空 initializer 统一当作“没给这个输入”（`given()`）。
- 转换器：`Loop` 换成自定义算子 `slanet_decoder`（table 模型）：权重登记为 `slanet.*`，
  在解释器里按循环体的步骤逐步手写（注意力读出 + GRU + 结构/位置两个头，按步号写数组，写出 eos 或步数到 501 就停）。
- 加载的模型：`det_{tiny,small,medium}.gguf`、`rec_{tiny,small,medium}.gguf`、`doc_ori.gguf`、
  `textline_ori.gguf`、`unwarp.gguf`、`layout.gguf`、`table.gguf`。

### layout 的验证与 tile 修正（1 月 1 日）
- `opTile` 的整型分支原来只按新形状填零；layout 最后一个 `tile(300, [1])` 的 `fetch_name_1` 因此是 0。
  改成按维重复拷贝输入数据，`fetch_name_1` 与参考一致。
- layout (1,3,800,800) 与 ONNX Runtime 对比：
  - CPU（`GGML_OCR_DEVICE=cpu`，约 10 分钟）：`fetch_name_0` (300,6) max_abs 1.62e-3、mean_abs 5.6e-5，
    分数最大差 1.1e-6，标签 300 行全一致，框坐标最大差 1.6e-3 像素；`fetch_name_1` 完全一致；
  - Vulkan0（默认 auto 选中的 AMD 核显）：分数最大差 4.0e-4，近似的分数对会互换行、标签有 74 行不同；
  - Vulkan1（RTX 4060 Ti）：分数最大差 1.9e-3，标签 162 行不同。
  - 结论：浮点误差在 CPU 上与其它模型同量级（1e-6 相对），Vulkan 后端的误差大一些（rec tiny 也见过
    6e-4），随机噪声输入下标签近似值会被换掉；这是后端精度差异，不是语义错误。
- `ocr_diff.py` 里的设备来自环境变量 `GGML_OCR_DEVICE`，不设时 selftest 用 auto，优先拿 GPU。

## 遗留事项

- Android / iOS 未在真机或交叉编译环境实测，只做了 CMake、条件编译与桌面侧关引擎分支的验证。
- `resource/libs/onnxruntime/` 目录保留未删（运行期不再使用），按计划只移除引用。
- Vulkan 后端浮点误差比 CPU 大，layout 分数接近的分类会换位（识别文本一致），属后端精度差异。
- 整页识别只跑了本地已转换的 det / rec tiny 与全阶段、表格组合；det / rec small / medium 只做过阶段级
  数值对比。
