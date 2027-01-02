# agentxx_mediaxx 插件

## 基准
- 日期：2026-12-10
- 提交：`82e2afec`
- 难度：A
- 分类：新功能

## 目标
- 新增插件 `agentxx_mediaxx`：随插件一起分发 `ffmpeg.exe`、`ffprobe.exe`、`libmediaxx.dll`。
- 提供工具与能力：读取两个可执行文件路径；在插件自己的排队工作线程上调用
  `libmediaxx` 的 `mediaxx_execute_ffmpeg` / `mediaxx_execute_ffprobe` /
  `mediaxx_execute_fftools_cancel` / `mediaxx_get_audio_visualization` /
  `mediaxx_analyse_audio_chorus` / `mediaxx_analyse_picture_color`。

## 状态
- 已完成

## 范围
- 新增：`agent/plugins/agentxx_mediaxx/`（插件源码、`plugin.yaml`、`CMakeLists.txt`、自检程序）
- 修改：`agent/plugins/CMakeLists.txt`（新增开关与加载）、`docs/zh-cn/design/plugins.md`（插件清单）
- 不涉及：`libmediaxx` 源码本身（在 mymusic 仓库里，只按 `src/mediaxx.h` 的导出使用）

## 关键决策
- 动态加载 `libmediaxx.dll`（`LoadLibraryW` + `GetProcAddress`），不在链接期依赖导入库：
  库缺失时插件照常启动，调用时给出明确错误；也不会把 74MB 依赖放进可执行文件目录。
- 单线程 FIFO 队列：`libmediaxx` 的 ffmpeg/ffprobe 内部本来就串行，且视频分析也会动
  libav 全局状态，多任务同时进库没有意义。
- 阻塞体写在 `onWorkerAsync`（主程序工作池线程）里，工作线程只跑一次库调用：
  插件执行线程（io 线程）始终不被占住。
- 取消：阻塞体每 50ms 读一次工具令牌；正在跑的 ffmpeg/ffprobe 任务才调
  `mediaxx_execute_fftools_cancel()`，排队中的任务直接标记为已取消、不再执行。

## 结论
- 插件已可编译、加载、全部工具可用（详见 `work.md`）。
- 验证：自检程序全部通过；真实主程序里 8 个工具、3 条权限、8 条能力注册成功并且逐个工具
  调用成功（含进程内 ffmpeg、频谱写出、副歌、取色、取消）；`boundaries` 与插件相关测试模块全过。
- 遗留：其它平台没有 libmediaxx 产物，插件按平台 gate 跳过；`mediaxx_execute_ffmpeg` 的参数
  原样交给库（相对路径按进程当前目录）。
