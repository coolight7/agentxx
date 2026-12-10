# 实施记录

## 进度
- [x] 步骤 1：插件骨架与构建（2026-12-10）
- [x] 步骤 2：动态库加载与位置解析（2026-12-10）
- [x] 步骤 3：排队工作线程（2026-12-10）
- [x] 步骤 4：六个操作（2026-12-10）
- [x] 步骤 5：插件入口、工具与能力注册（2026-12-10）
- [x] 步骤 6：自检程序与验证（2026-12-10）
- [x] 步骤 7：文档（2026-12-10）

## 步骤 1：插件骨架与构建

新增 `agent/plugins/agentxx_mediaxx/`：

- `plugin.yaml`：清单（require core/tools，optional permission/capabilities/config）。
- `CMakeLists.txt`：平台 gate 只放行 Windows；检查 `resource/ffmpeg/` 三个文件，缺一个就
  `message(STATUS ...)` 后 `return()` 跳过；两种模式（SHARED / 内置 OBJECT）；把
  `ffmpeg.exe` / `ffprobe.exe` / `libmediaxx.dll` 拷到
  `{exec}/plugins/agentxx_mediaxx/bin/`；另有 `agentxx_mediaxx_selftest`（EXCLUDE_FROM_ALL，
  产物放 `exec/`，因为 Debug 的 ASan 运行库只部署在 exec 下）。
- `agent/plugins/CMakeLists.txt`：新增 `AGENTXX_ENABLE_PLUGIN_MEDIAXX`（默认 ON）与
  `agentxx_load_plugin(agentxx_mediaxx ...)`。

验证：`build_plugins.ps1 agentxx_mediaxx` 通过，产物 `libagentxx_mediaxx.dll` +
`bin/` 三个文件齐全。

## 步骤 2：动态库加载与位置解析

- `mediaxx_library.{h,cpp}`：`LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` +
  `GetProcAddress`（POSIX 分支用 `dlopen`）；建了 7 个入口，缺任何一个都卸载并按
  “版本不匹配”报错；`mediaxx_free` 单独存成 `freeBuffer`，所有库返回的内存都经它释放。
- `mediaxx_paths.{h,cpp}`：`pluginDirOf`（文件取父目录、目录原样、`builtin://` 返回空）、
  `executableDir`（`GetModuleFileNameW` / `/proc/self/exe`）、`resolveLocation`
  （按 `bin.dir` → 插件目录 `bin/` → 插件目录 → exec 下 `plugins/agentxx_mediaxx/bin` →
  exec 逐个打分，三个文件都在就停）、`describeMissing`（列出查过的目录与缺哪个文件）。

验证：日志打出 `agentxx_mediaxx: loaded .../bin/libmediaxx.dll` 与两个 exe 路径。

## 步骤 3：排队工作线程

`mediaxx_worker.{h,cpp}`：

- `MediaxxJob`：`phase`（queued/running/done）+ 取消标记 + 结果，用互斥量与条件变量交接；
- `MediaxxWorker`：一条线程 + `std::deque` 队列；`submit` 返回 job，`stop` 先摘队列
  （未开始的按已取消结束）再 join；`fftoolsRunning()` 给取消工具回报；
- `waitFor`：调用方线程阻塞等待，`isCanceled()` 为真时“排队的直接标取消、正在跑的
  ffmpeg/ffprobe 调一次 `onCancel`”，退出时把 `canceled` 打在结果上。

## 步骤 4：六个操作

`mediaxx_ops.{h,cpp}`：

- `runFftools`：JSON 数组 → 库 → 结果 JSON（`ok`/`statusCode`/`status`/`stdout`/`stderr`
  + 截断标记），单路超限时保留头尾；255 记为取消，其它非 0 记为 `commandFailed`；
- `collectVisualization`：库给频谱字节数，波形按“每帧 1 字节、帧数 = 频谱/256”取；
- `runAudioVisualization`：写 `<output_dir>/<时间戳>/spectrums.bin` 与 `waveform.bin`，
  返回路径、帧数、时长；
- `runAudioChorus`：音频文件先做可视化，或读已有的频谱/波形文件，再调库，结果补 `ok`；
- `runPictureColor`：按文件路径调库，结果补 `ok`；
- `readBinaryFile` / `withOkField` 等辅助。

验证由自检程序覆盖（见步骤 6）。

## 步骤 5：插件入口、工具与能力注册

`agentxx_mediaxx.cpp`：

- 上下文：配置、插件路径、数据目录、位置、库、工作线程；
- `start`：读参数（`argsJsonAsync`）→ 取 `get_own_info` 的 `path` / `dataDir` →
  解析位置 → 加载库（失败只记日志）→ 起工作线程 → 注册 8 条能力；
- `mount`：注册 8 个工具（路径 2 个、执行 3 个、分析 3 个；阻塞体全部走
  `onWorkerAsync`）+ 3 条读路径权限声明；
- `stop`：先调库的取消，再停线程、卸载库（对象不释放，避免收尾中的调用拿到空指针）。

## 步骤 6：自检程序与验证

- `selftest.cpp`：位置解析、加载库、起线程、`ffmpeg -version`、`ffprobe -version`、
  拒绝管道参数、生成 wav/png、频谱、副歌、取色、取消（`-re` 跑 60 秒输入，300ms 后取消）。
  结果：`ALL PASSED (0 failure(s))`。
- 真实主程序验证（临时配置只挂本插件，`agentxx server` + `agentxx cli`）：
  - 启动日志：8 个工具、3 条权限、8 条能力注册成功；
  - `cli tools` 列出 8 个 `mediaxx_*` 工具；
  - `tool.call` 逐个调用：两个路径正确；`-version`、生成 wav/png 成功；频谱写出 61 帧
    （6.1 秒 /10fps）；副歌返回 `sections: []`；取色返回库 JSON；空参数得到明确错误；
    取消工具回报 `fftoolsRunning: false`。
- `agentxx_test --log-level warn boundaries`：22 项全过（首次跑抓到 3 个停用词，已改）。
- `agentxx_test --log-level warn plugins plugin_resources plugin_multi_instance plugin_sdk`：
  1049 项全过。

## 步骤 7：文档

- `docs/zh-cn/design/plugins.md`：§13 插件表补一行，新增 §13.3（工具/能力/参数/加载与取消
  规则/平台/自检/限制），§14 平台支持一段补 mediaxx。
- `docs/en/design/plugins.md`：插件表补一行英文说明（该页仍晚于中文，未逐节翻译）。

## 复查记录

- 停用词：`免得` / `落盘` / `兜住` 已替换，`boundaries` 规则 15 通过。
- 编码：新增 14 个文件全部 UTF-8 无 BOM + LF。
- 删掉 `mediaxx_ops` 里没人用的 `runFftoolsCancel`（入口直接调库的取消，排队调没有意义）。
- `stop` 不再释放库与线程对象（只停线程 / 卸载库），避免收尾中的调用拿到空指针。
- 未改动 `agent/third_party/`；未改 `resource/ffmpeg/` 内的文件。
- 验证前后清理了临时数据：`build/windows-debug/exec/.agentxx-check`（临时配置的 data_dir）与
  临时目录里的配置 / 日志 / 自检素材。

## 剩余事项

- 其它平台（Linux / macOS）没有 libmediaxx 产物，插件按平台 gate 跳过；补产物后把平台名加进
  `agent/plugins/agentxx_mediaxx/CMakeLists.txt` 的判定即可。
- `mediaxx_execute_ffmpeg` 的参数不做路径改写（相对路径按进程当前目录），要稳定就传绝对路径。
