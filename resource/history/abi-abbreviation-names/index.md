# 对外名字里的缩写改成完整单词（EVT → EVENT 等）

## 基准
- 日期：2027-01-01
- 提交：`bca05973`
- 难度：B
- 分类：重构

## 目标
- `AGENTXX_FFI_EVT_*` 改成 `AGENTXX_FFI_EVENT_*`，`AGENTXX_PLUGIN_CHANNEL_EVT_*` 改成
  `AGENTXX_PLUGIN_CHANNEL_EVENT_*`，同一批的 `AGENTXX_PLUGIN_ASYNC_WORK_EVT_*` 一并改成
  `AGENTXX_PLUGIN_ASYNC_WORK_EVENT_*`；注释与文档里的简写 `EVT_XXX` 同步改成 `EVENT_XXX`。
- 把仓库里其余缩写排查一遍，列出还值得改成完整单词的候选、影响面与建议，写进 `plan.md` §7，
  等确认后再动（本轮只改 `EVT`）。
- 上一轮破坏性重构还没发布，本轮不保留旧插件、旧程序的兼容。

## 状态
- 已完成（2027-01-01）：`EVT` 三族常量与注释、文档里的简写全部改成 `EVENT`；其余缩写候选留在 `plan.md` §7 等确认。

## 范围
- FFI 头与实现：`agent/lib/include/agentxx/ffi_api.h`、`agent/lib/src/ffi/`。
- 插件接口头与实现：`agent/lib/include/agentxx/plugin/api/plugin_api.h`、`agent_plugin_kit.h`、
  `agent/lib/src/plugin/plugin_manager_runtime.cpp`、`agent/lib/src/agent/io/plugin_channel_agent_io.{h,cpp}`。
- 内置插件与示例插件：`agent/plugins/agentxx_chatbot`、`agentxx_javascript_engine`、
  `agentxx_planning`、`example_runtime`。
- 测试与基准：`agent/test/test_ffi_c_api.cpp`、`agent/test/plugin/test_plugin_agent_runtime.cpp`、
  `agent/test/plugin/test_client_plugins.cpp`、`agent/benchmark/bench_resource.cpp`。
- Dart 绑定与示例：`agent/ffi/dart/lib/agentxx_ffi_bindings.dart`、`agent/ffi/dart/ffigen.yaml`、
  `agent/ffi/dart/README.md`、`agent/example/ffi/dart/`。
- 文档：`docs/zh-cn/design/{ffi,plugins,ui-layer,benchmark}.md` 与 `docs/en/design/{ffi,plugins,ui-layer}.md`。
- 待办：`TODOS.md` 里「AGENTXX_FFI_EVT_* 重构为 AGENTXX_FFI_EVENT_*」这条随本次完成删除。
- 不做：`resource/history/` 里旧记录的文件；`agent/third_party/`；其它缩写（见 `plan.md` §7）。

## 关键决策
- 只替换名字里的缩写：`ERR`、`IFACE`、`GEN_STATUS`、`ARG` 等缩写不在本轮范围，先列入候选清单。
- 名字只出现在编译期常量、注释与文档里：FFI 事件类型与插件通道事件的 `kind` 都是整数，
  没有字符串形式的名字，改动不影响已写入会话库的数据，也不需要 API 版本号以外的兼容处理。
- 顺手修的两处：`planning_client.cpp` 里过时的 `EVT_SESSION_SWITCH` 注释改成现在的广播名
  `client.session_switch`；`host_endpoint.cpp` 与 `test_event_hub.cpp` 里的 `kEvt*` 常量一并改成 `kEvent*`。
- Dart 绑定文件由 ffigen 生成，本次按同一规则手改（枚举常量按字母排序，改后顺序不变），
  真机环境有 Dart/LLVM 时可用 `agent/script/gen_ffi_dart_bindings.ps1` 复核。

## 结论
- 改了 47 个文件（551 行增、552 行删），全部是名字与注释，没有改任何逻辑。
- debug 构建通过，插件动态库随构建产出；`boundaries`、`ffi_c_api` 与全量测试通过，
  唯一失败在 `input_delivery` 的 `test_session_file_created_on_first_input`（第 1207 行），
  该用例在 11-30 的旧构建上通过、在当前的会话存储 / 预热改造后失败，与本次改名无关。
- 详细记录见 `work.md`，其余缩写候选与建议见 `plan.md` §7。
