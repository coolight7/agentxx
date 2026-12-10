# 计划：agentxx_mediaxx 插件

## 1. 背景

`resource/ffmpeg/` 里已有 libmediaxx 的 Windows 产物（`ffmpeg.exe`、`ffprobe.exe`、
`libmediaxx.dll`）。libmediaxx 是 mymusic 的媒体库，把这套能力接进 agent 后，
模型可以直接：

- 用进程内 ffmpeg/ffprobe 做转码、截图、取元数据（不用装系统 ffmpeg）；
- 拿到两个可执行文件路径，交给命令工具在子进程里跑（需要进度、需要独立进程时）；
- 分析音频频谱/波形、判断副歌区间、提取封面主色。

不做的代价：这些能力只能由 mymusic 前端用，agent 侧无法复用，也没法在会话里
让模型处理媒体文件。

## 2. 现状调查

### 2.1 libmediaxx 的导出（`mymusic/package_extend/mediaxx/src/mediaxx.h`）

| 函数 | 说明 |
|---|---|
| `mediaxx_execute_ffmpeg(args, argsSize, &stdout, &stderr, &log)` | `args` 是 JSON 字符串数组；首项以 `-` 开头时库自动补程序名 |
| `mediaxx_execute_ffprobe(...)` | 同上 |
| `mediaxx_execute_fftools_cancel()` | 另一个线程调用；正在跑的那次以 255 结束 |
| `mediaxx_get_audio_visualization(file, &spectrums, &waveform, &log, maxSeconds)` | 返回频谱字节数；波形帧数 = 频谱字节数 / 256 |
| `mediaxx_analyse_audio_chorus(spectrums, n, waveform, n, durationMs, configJson, &result, &log)` | 返回 1 成功 / 0 输入非法 |
| `mediaxx_analyse_picture_color(file, data, dataSize, &result, &log)` | 返回 1 成功 / 0 失败；`data` 为空时按文件路径读 |

- 返回值常量：`MEDIAXX_FFTOOLS_OK=0` / `ERROR=1` / `ABORTED=2` / `CANCELED=255` /
  `BAD_ARGS=-1`。
- 所有出参都用 `mediaxx_free` 释放（库自带 CRT，不能用自己的 `free`）。
- `ffmpeg.exe` / `ffprobe.exe` 自身依赖同目录的 `libmediaxx.dll`（导入表已确认），
  三个文件必须放在同一目录。
- 实际 DLL 已导出上述 6 个函数（`resource/ffmpeg/libmediaxx.def` 是 2026-09 的旧版本，
  少列了 fftools 与 chorus 这批，不要按 def 判断）。

### 2.2 插件框架约束（`docs/zh-cn/design/plugins.md`、`agent/plugins/AGENTS.md`）

- 插件只经 `agentxx/plugin/api/*` 的 C ABI 通讯；`create` 建上下文、`start` 注册、
  `mount` 做 agent 级注册、`stop` 撤销自管资源。
- 多实例：不放可变全局，实例状态只在插件上下文堆块里。
- 工具体只能是 `asio::awaitable<T>`；阻塞工作写 `onWorkerAsync(...)`（主程序工作池）。
- 工具权限要声明（`agentxx.agent.permission`），可声明目标参数名。
- 参考实现：`agent/plugins/agentxx_paddle_ocr/`（自身工作线程 + `onWorkerAsync` +
  `capabilityAsync` + 插件参数读取 + 平台 gate + 资源拷贝）。

### 2.3 仓库内可复用的东西

- `utilxx_base/string_util.h`：`utf8ToPath` / `pathToUtf8Generic` /
  `toCurrentSystemAbsolutePath` / `expandUserHomePath`（Windows 下走宽字符，避免乱码）。
- `utilxx_base/json.h`：参数的读写与结果拼装。
- 插件框架：`ArgReader`、`ToolSchemaBuilder`、`toolAsync`、`capabilityAsync`、
  `onWorkerAsync`、`offloadAsync`、`pluginxx_cancel_is_requested`、
  `registerReadPathPermissionAsync`、`finishLater`、`PluginBase::spawn`。
- 构建：`agent/script/build_plugins.ps1` 自动发现插件目标，新增插件不用改脚本。

### 2.4 现有实现里没有的东西

- 仓库里没有 ffmpeg / mediaxx 相关代码（`agent/lib`、`agent/plugins` 都没有）。
- `get_own_info` 的 JSON 里有 `path`（插件路径）与 `dataDir`（插件数据目录）两个字段
  （`agent/lib/src/plugin/plugin_manager_*.cpp`），可用它定位插件自己的目录。

## 3. 方案

分 7 步，每步结束编译一次（`build_plugins.ps1 agentxx_mediaxx`）。

### 步骤 1：插件骨架与构建

- 新建 `agent/plugins/agentxx_mediaxx/`：`plugin.yaml`、`CMakeLists.txt`。
- `CMakeLists.txt`：平台 gate 只放行 Windows（当前只有 Windows 产物），检查
  `resource/ffmpeg/` 三个文件存在；两种模式（独立动态库 / 内置 OBJECT）；
  编译后把三个文件拷到 `{exec}/plugins/agentxx_mediaxx/bin/`。
- `agent/plugins/CMakeLists.txt`：新增 `AGENTXX_ENABLE_PLUGIN_MEDIAXX`（默认 ON）与
  `agentxx_load_plugin(agentxx_mediaxx ...)`。
- 验证：`build_plugins.ps1 agentxx_mediaxx` 产出 dll 与 `bin/` 三个文件。

### 步骤 2：动态库加载与位置解析（`mediaxx_library.*`、`mediaxx_paths.*`）

- `MediaxxLibrary`：`load(dllPath, error)` / `unload()` / `loaded()`，函数指针表
  `executeFfmpeg`、`executeFfprobe`、`fftoolsCancel`、`audioVisualization`、
  `analyseAudioChorus`、`analysePictureColor`、`free`；Windows 用 `LoadLibraryW`，
  其它平台用 `dlopen`（代码保留，当前平台 gate 只开 Windows）。
- `MediaxxLocation`：`pluginsDir`（插件文件所在目录）、`pluginPath`、`binDir`、
  `ffmpegPath`、`ffprobePath`、`dllPath`、查找失败原因。
- 查找顺序：插件参数 `bin.dir` → 插件目录下的 `bin/` → 插件目录 → 可执行文件目录下
  `plugins/agentxx_mediaxx/bin` → 可执行文件目录；都没有时返回"未找到"及尝试过的目录。
- 验证：自检程序打印解析结果。

### 步骤 3：排队工作线程（`mediaxx_worker.*`）

- 单线程 + FIFO 队列；任务体是 `std::function<MediaxxOutcome()>`。
- `submit(work, kind)` 返回 `shared_ptr<Job>`：`Job` 有 `phase`（queued/running/done）、
  `kind`（ffmpeg/ffprobe/other）、`outcome`。
- `runQueued(worker, cancelFn, job, token)`：阻塞等待（供工作池线程调用）——
  - 还没开始的任务：令牌已请求时从队列摘除并返回取消；
  - 已开始且是 fftools 任务：每 50ms 读令牌，请求了调 `mediaxx_execute_fftools_cancel()`；
  - 结束后交出任务结果。
- `stop()`：先调一次 `fftoolsCancel`，再清空队列、join。
- 验证：自检程序并发提交多个任务，确认顺序执行。

### 步骤 4：六个操作（`mediaxx_ops.*`）

- `executeFftools(ffmpeg)`：参数数组 → JSON → 调库 → 结果 JSON
  （`ok` / `status` / `statusCode` / `stdout` / `stderr` / 截断标记），单路上限
  `maxOutputChars`（默认 30000）。
- `audioVisualization`：库返回的频谱/波形写到 `output_dir`（默认
  `<dataDir>/cache/audio_visualization/<时间戳>/`），结果 JSON 给出路径与帧数。
- `audioChorus`：输入是音频文件（内部先做可视化）或已有的频谱/波形文件；结果原样
  返回库的 JSON。
- `pictureColor`：`file` → 库 JSON。
- `fftoolsCancel`：调库，并报告插件队列里是否有 fftools 任务在跑。
- 验证：自检程序用 ffmpeg 生成测试素材，逐个跑一遍。

### 步骤 5：插件入口、工具与能力注册（`agentxx_mediaxx.cpp`）

- `createCtxEntry`：`PluginBase` + 配置 + 位置 + 库 + 工作线程（空对象，`start` 才动）。
- `start`：读插件参数 → 解析位置 → 加载库（失败只记日志，工具仍可查路径）→ 起工作线程 →
  注册 8 条能力（短名，主程序补 `plugin.agentxx_mediaxx.`）。
- `mount`：注册 8 个工具（`mediaxx_ffmpeg_path`、`mediaxx_ffprobe_path`、
  `mediaxx_execute_ffmpeg`、`mediaxx_execute_ffprobe`、`mediaxx_cancel_ffmpeg`、
  `mediaxx_audio_visualization`、`mediaxx_analyse_audio_chorus`、
  `mediaxx_analyse_picture_color`）+ 对带路径参数的工具声明读/写权限。
- `stop`：取消在跑的调用、停工作线程、卸载库。
- 验证：agentxx 启动日志里能看到插件加载与工具注册。

### 步骤 6：自检程序与验证

- `selftest.cpp`（`EXCLUDE_FROM_ALL` 目标）：复用 `mediaxx_*` 源文件，直接跑
  六个操作：`-version`、生成 wav、可视化、副歌、生成 png、取色、取消。
- 跑：`build_plugins.ps1 agentxx_mediaxx` + `agentxx_test plugins`（回归）。

### 步骤 7：文档

- `docs/zh-cn/design/plugins.md` 的插件清单里补一行；`index.md` 补结论。

## 4. 边界与兼容

- 平台：只 Windows（无其它平台产物时 CMake 直接跳过，不产出空壳插件）。
- 库缺失：插件照常加载，路径工具返回查找结果，执行类工具返回明确错误；
  不会因为没放 dll 让整个插件加载失败。
- 输出大小：stdout/stderr 默认各 30000 字符（可被参数覆盖）后截断，避免把 4MB 输出
  直接塞进会话；频谱/波形写文件，不进会话正文。
- 多实例：库句柄、工作线程、配置都在实例上下文里；`stop` 可重复调用。

## 5. 验证

- `agent/script/build_plugins.ps1 agentxx_mediaxx`：编译通过、产物齐全。
- `agentxx_mediaxx_selftest`：六个操作全部成功（含取消）。
- `agentxx_test --log-level warn`：`plugins` / `plugin_resources` / `plugin_multi_instance`
  / `plugin_sdk` / `boundaries` 模块不受影响（`boundaries` 还会检查注释用词）。
- 手工：在 yaml 里加 `plugin.list` 条目后启动 agent，确认工具列表里出现 8 个工具。

## 6. 风险

- 74MB 的 `libmediaxx.dll` 拷进构建目录，构建产物变大（可接受，插件按需构建）。
- 进程内跑 ffmpeg 会替换 libav 的日志回调与 stdout：libmediaxx 已按调用加锁并在
  结束后恢复，插件侧再串行化一层。
- 取消依赖 `mediaxx_execute_fftools_cancel`：ffmpeg 正在写一半的输出文件不会被删除，
  工具说明里写明由调用方处理。
