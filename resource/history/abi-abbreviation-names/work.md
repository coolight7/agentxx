# 实施记录

## 进度
- [x] 第一步：统计 `EVT` 与其它缩写的出现位置，写 `index.md` / `plan.md`（2027-01-01）
- [x] 第二步：替换 `EVT` 名字（头文件、源码、插件、测试、基准、文档、Dart 绑定）（2027-01-01）
- [x] 第三步：全仓库残留检查与 `TODOS.md` 待办清理（2027-01-01）
- [x] 第四步：debug 构建、编译插件、跑测试（2027-01-01）

## 第一步：统计与计划

- 排查方式：按标识符切分统计（`_` 与驼峰都切开）。
  - `EVT` 命中 569 处，分布在 45 个文件；只有三个前缀：`AGENTXX_FFI_EVT_*`、
    `AGENTXX_PLUGIN_CHANNEL_EVT_*`、`AGENTXX_PLUGIN_ASYNC_WORK_EVT_*`，另有注释与文档里的简写
    `EVT_XXX`，以及三个局部常量 `kEvtClientAttached` / `kEvtServerPlugins` / `kEvtPrefix`。
  - 其它缩写按出现次数排：`ERR` 781、`IFACE` 434、`ARG` 113、`REQ` 35、`CTX` 34、`STATS` 24、
    `IMPL` 18、`INIT` 12、`ACK` 11、`OOM` 8、`GEN` 6。筛选结果与建议写进 `plan.md` §7。
- 新建了 `resource/history/abi-abbreviation-names/` 的 `index.md`、`plan.md`、`work.md`。

## 第二步：替换 EVT 名字

- 替换规则（对 45 个命中文件整体执行）：
  - `AGENTXX_FFI_EVT_` → `AGENTXX_FFI_EVENT_`
  - `AGENTXX_PLUGIN_CHANNEL_EVT_` → `AGENTXX_PLUGIN_CHANNEL_EVENT_`
  - `AGENTXX_PLUGIN_ASYNC_WORK_EVT_` → `AGENTXX_PLUGIN_ASYNC_WORK_EVENT_`
  - 前面不是标识符字符的 `EVT_` → `EVENT_`（覆盖注释与文档里的简写 `EVT_READY` 一类）
- 改动 47 个文件（45 个命中文件 + `host_endpoint.cpp`、`test_event_hub.cpp`），共 551 行增、552 行删。
  - FFI 常量与注释：`agent/lib/include/agentxx/ffi_api.h`、`agent/lib/src/ffi/*`。
  - 插件通道事件与后台任务事件阶段：`plugin_api.h`、`agent_plugin_kit.h`、`plugin_channel_agent_io.cpp`、
    `plugin_manager_runtime.cpp`、`client_io.cpp` 与插件接口头里的注释。
  - 插件：`agentxx_chatbot`、`agentxx_javascript_engine`、`example_runtime`。
  - 测试与基准：`test_ffi_c_api.cpp`、`test_plugin_agent_runtime.cpp`、`test_client_plugins.cpp`、
    `bench_resource.cpp`。
  - 文档：`docs/zh-cn/design/{ffi,plugins,ui-layer,benchmark}.md`、
    `docs/en/design/{ffi,plugins,ui-layer}.md`。
  - Dart：`agent/ffi/dart/lib/agentxx_ffi_bindings.dart`（ffigen 生成物，按同一规则手改，枚举常量
    仍按字母排序）、`ffigen.yaml` 注释、`agent/ffi/dart/README.md`、`agent/example/ffi/dart/*`。
- 单独手改的三处：
  - `agent/plugins/agentxx_planning/planning_client.cpp` 的 `EVT_SESSION_SWITCH` 注释改成
    「广播 `client.session_switch`」——那个事件名早已不存在，现在的实现是订阅该广播。
  - `agent/lib/src/agent/io/host_endpoint.cpp` 的 `kEvtClientAttached` / `kEvtServerPlugins`
    与 `agent/test/core/test_event_hub.cpp` 的 `kEvtPrefix` 改成 `kEvent*`。
  - `TODOS.md` 里「AGENTXX_FFI_EVT_* 重构为 AGENTXX_FFI_EVENT_*」这条待办删除。

## 第三步：残留检查与待办

- `grep -rn 'EVT'`（排除 `agent/build`、`agent/third_party`、`resource/history`）没有命中；
  `grep -rn 'kEvt'` 同样没有命中。
- `git ls-files --eol` 检查 47 个改动文件全部是 `w/lf`。

## 第四步：构建与测试

- 先试了 release 增量构建：构建目录 `agent/build/linux-release` 的上次构建在 11-30，
  公共头一改等于全量重编（连第三方依赖都重新编），太慢，改为 debug 构建。
- 构建：`AGENTXX_BUILD_PARALLEL=10 bash agent/script/linux_debug_build.sh`，耗时约 48 分钟（从零
  配置 `agent/build/linux-debug`，含第三方依赖）。构建脚本的全量构建已经顺带产出全部内置插件动态库
  （`exec/plugins/*/lib*.so`，时间戳 04:45~04:50），不再单独跑 `build_plugins.sh`。
- 定向测试：`agentxx_test --log-level warn boundaries ffi_c_api` → passed=656 failed=0。
- 全量测试：`agentxx_test --log-level warn` → passed=55969 failed=4 skipped=5，4 条都在
  `input_delivery`；单独再跑该模块 → passed=151 failed=1。
  - 3 条 inject 相关断言（1345 / 1350 / 1366 行）只在全量跑时出现，是机器忙导致的等待超时；
    单独跑通过。
  - 1 条稳定失败在 `test_input_delivery.cpp:1207`（`test_session_file_created_on_first_input`，
    预期会话预热后磁盘上还没有会话目录）。它与本次改名无关：同一条用例在 11-30 的 release
    构建（提交 `cccd7308`）上通过，而 `cccd7308..HEAD` 之间改了会话创建与预热路径
    （`05d7e5d7` 新增全局会话表 `list.db`、`a7656d85` 等会话运行时改造提交）；断言本身也不关心
    事件名。这条需要另开任务处理。
  - 跳过的 5 条在 `screen_capture` / `text_selection` / `http` / `plugins`，属环境相关跳过。

## 遗留事项

- `input_delivery` 的 `test_session_file_created_on_first_input` 第 1207 行失败：会话预热阶段
  就建了会话目录，看起来是会话存储 / 预热路径的既有问题，需要单独排查。
- `plan.md` §7 的缩写候选（`ERR`、`IFACE`、`GEN`、`REQ`、`IMPL` 等）还没改，等确认。
- 若要让 Dart 绑定与头部严格一致，可在装有 Dart 与 LLVM 的机器上跑一次
  `agent/script/gen_ffi_dart_bindings.ps1` 复核手改结果。

