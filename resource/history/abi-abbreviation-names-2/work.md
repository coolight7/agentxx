# 实施记录

## 进度
- [x] 第一步：统计与计划（2027-01-01）
- [x] 第二步：`ERR` → `ERROR`
- [x] 第三步：`IFACE` → `INTERFACE`（宏、类型名、复合标识符、两个头文件改名）
- [x] 第四步：`GEN_STATUS`、`IMPL`、`STATS`、`CTX`、`CANCELLED`
- [x] 第五步：`REQ` → `REQUEST`（`INTERRUPT_REQUEST`、`requestId`、`request_id`、`Request*` 类型）
- [x] 第六步：重新对齐被改名撑开的注释列（`ffi_api.h` 错误码块与事件枚举、`plugin_api.h` 通道事件枚举）
- [x] 第七步：debug 构建 + 跑测试（2027-01-01）

## 第一步：统计与计划

- 新建 `resource/history/abi-abbreviation-names-2/` 的 `index.md`、`plan.md`、`work.md`。
- 关键约束（写在 `plan.md` §2.2）：
  - Windows SDK（`basetyps.h` / mingw 的 `combaseapi.h`）把 `interface` 定义成 `struct`，
    `agent/plugins/agentxx_planning/planning_common.cpp` 同时包含 `<windows.h>` 与 `ctx.iface.*`，
    所以**单独成词的 `iface` 不能改成 `interface`**；只改宏名、类型名与复合标识符。
  - `reqId` 是 wire 协议字段（`agent/schema/wire-schema.json` 50 处），不是 FFI 私有的键，
    改它要连 schema、生成文档、Dart SDK、测试一起改。
  - `PLUGINXX_IFACE_*`、`PLUGINXX_RESULT_ERR_*`、`PLUGINXX_CAPABILITY_*` 定义在自研子模块
    `agent/third_party/cxx_pluginxx` 里；`UTILXX*_DLL_IFACE_WARN_*` 在 `cxx_utilxx` /
    `cxx_utilxx_base` 里。三者都是 git 子模块，改动留在子模块工作区，需要各自提交并更新指针。

## 第二步：ERR → ERROR

- 替换（含 `cxx_pluginxx`）：`AGENTXX_FFI_ERR_*` 391、`AGENTXX_RESULT_ERR_*` 242、
  `PLUGINXX_RESULT_ERR_*` 70（项目 7 + 子模块 63）、文档短名 `ERR_STATE` / `ERR_ARG` / … 74。
- 没动：Windows 常量 `ERROR_SUCCESS`、`STDERR_FILENO`、测试标记字符串 `ERR_TAIL_8M`、局部变量 `err`。

## 第三步：IFACE → INTERFACE

- 宏名：`PLUGINXX_IFACE_*`（117 + 子模块 145）、`AGENTXX_PLUGIN_IFACE_*`（188）、
  `AGENTXX_IFACE_CLIENT_*`（94）、`AGENTXX_PLUGIN_QUERY_IFACE`（2）；
  随后补上 `AGENTXX_INTERFACE_UI*`、`*_DLL_INTERFACE_WARN_*` 与测试里的
  `AGENTXX_ABI_VALUE_*_INTERFACE_*`。
- 类型名：`*Iface` → `*Interface`、`IfaceMeta` → `InterfaceMeta`（项目 939 + 子模块 246）。
- 复合小写标识符：`ifaces` → `interfaces`、`ifaceHas` → `interfaceHas`、
  `ifaceHasVersion` → `interfaceHasVersion`、`ifaceTimer` / `ifacePermission` / … 共 40 个文件。
- 文件改名：`agentxx/plugin/api/plugin_iface_meta.h` → `plugin_interface_meta.h`、
  `pluginxx/api/iface_meta.h` → `pluginxx/api/interface_meta.h`（含 include 守卫与全部 include）。
- 没动：单独成词的 `iface`（`ctx.iface.tools` 一类字段与局部名，1168 处）。

## 第四步：GEN_STATUS / IMPL / STATS / CTX / CANCELLED

- `AGENTXX_PLUGIN_CHANNEL_EVENT_GEN_STATUS` → `…_GENERATION_STATUS`，示例插件显示名与文档表格同步（6 处）。
- `PLUGINXX_CAPABILITY_PHASE_IMPL` → `…_IMPLEMENTATION`、`…_PHASE_MASK_IMPL` → `…_PHASE_MASK_IMPLEMENTATION`、
  `PLUGINXX_CAPABILITY_IMPLS_ONE/MANY` → `…_IMPLEMENTATIONS_ONE/MANY`，另两处注释里的
  `PLUGINXX_CAPABILITY_IMPLS_*` 也改了。
- `…_EVENT_CONTEXT_STATS` / `…_CONTEXT_STATS` → `…_CONTEXT_STATISTICS`（16 处，含文档事件表与示例显示名）。
- 基准环境变量前缀 `AGENTXX_TUI_CTX_*` / `AGENTXX_SRV_CTX_*` → `…_CONTEXT_*`（25 处，含 `benchmark*.md`）；
  测试标记 `MARKER_CTX_OUT_OF_GRAPH_STATE` → `MARKER_CONTEXT_OUT_OF_GRAPH_STATE`。
- 文档里 4 处 `CANCELLED` → `CANCELED`。
- 没动：局部 `stats` / `ContextStats` / wire 名 `context_stats`、测试宏形参 `IMPL_FN` / `IMPL_ASYNC_FN`。

## 第五步：REQ → REQUEST

- `AGENTXX_FFI_EVENT_INTERRUPT_REQ` → `…_INTERRUPT_REQUEST`（18 处，含 Dart 绑定与文档）。
- `reqId` → `requestId` 1324 处（wire schema、wire 消息结构、FFI 应答信封、Dart SDK、测试、基准、文档），
  连带 `nextReqId` / `withReqId` / `outReqId` / `interruptReqId` / `wsReqId` / `channelReqId` /
  `appendInfoReqId_` / `allocReqId` / `reqIds` / `okReqId` 等一并改。
- `req_id` → `request_id` 84 处（含 `out_req_id` → `out_request_id`）。
- `Req*` 类型 14 个 → `Request*`：`RequestSubagentBatch`、`RequestPermission`、`RequestInterrupt`、
  `RequestAgentRun`、`RequestHostMessage`、`RequestToolPermissionCheck`、`RequestAgentQuery`、
  `RequestAgentCancel`、`RequestSubagentExecute`、`RequestHostSpawn`、`RequestIdAllocFn`、`RequestType`、
  `RequestCrossAgent`、`RequestPermissionReverify`（237 处），改前确认过没有与现有 `Request*` 撞名。
- 没动：局部变量 `req`（1726 处）与 `reqMsgs` / `reqPtr` / `reqJson` / `activateReq` 等局部名，
  模板参数 `_REQ_TYPE` / `_RESP_TYPE`（`RESP` 不在本轮清单）。

## 第六步：对齐修正

- `ffi_api.h` 错误码块：名字变长 2 字符，按原样式把数值列右对齐重排（`#define {名字:<27} {值:>3} ///<`）。
- `ffi_api.h` 事件枚举与 `plugin_api.h` 通道事件枚举：把 `///<` 注释列统一到 42 / 53 列。
- 其余文件对比 HEAD 逐块检查过，改名前后的相对对齐没有变化，没有再动。

## 第七步：构建与测试

- 子模块改动要让内层重编：删掉 `agent/build/linux-debug` 里 `cxx_pluginxx_repo`、
  `cxx_utilxx_repo`、`cxx_utilxx_base_repo` 的 `*-build` 与 `*-stamp` 目录，再跑
  `AGENTXX_BUILD_PARALLEL=10 bash agent/script/linux_debug_build.sh`（debug 增量，约 25 分钟）。
  插件动态库随 lib 构建一起产出，不需要单独跑 `build_plugins.sh`。
- `docs/zh-cn/design/wire-protocol-fields.md` 是生成物，本次由全局改名同步到 `requestId`，
  `wire_schema` 模块校验通过（文档与 schema 一致），所以没有重跑生成。
- 定向测试：
  - `boundaries wire_schema wire_roundtrip` → passed=1480 failed=0
  - `ffi_c_api plugin_runtime plugin_bridge plugin_sdk plugins` → passed=2453 failed=0 skipped=2
- 全量测试：passed=55969 failed=4 skipped=5，失败全部在 `input_delivery`（与上一轮同一组：
  1207 行 `test_session_file_created_on_first_input`，以及 1345 / 1350 / 1366 行的
  inject 等待超时）。单独跑该模块时失败数在 4~9 条之间浮动（连跑三次：9 / 4 / 4），
  属于该模块在重命名之前就有的时序不稳定，与本次改名无关（本轮改动只是名字）。

## 遗留事项

- 子模块（`cxx_pluginxx`、`cxx_utilxx`、`cxx_utilxx_base`）的改动还在各自工作区，需要分别提交并更新
  agentxx 的子模块指针；本次构建时删掉了 `agent/build/linux-debug` 里这三个子模块的内层构建目录，
  让 CMake 重新编译。
- 单独成词的 `iface`（1168 处）与局部短名 `ctx` / `req` 未改。

## 第八步：合入上游后重放（rebase 冲突处理）

- 上游合入 6 个提交（`48bf672d..bca05973`），两个改名提交往 `bca05973` 上重放时有 16 个文件
  冲突（上游改了同一片区域，改名要重放的那几行对不上）。
- 冲突文件一律先取上游内容，再用脚本按两轮规则重新改名（规则同第五步），不手工并改冲突块：
  - 上游没动过的文件，最终内容与改名前提交（`c73a042d`）逐字节一致，0 处差异；
  - 上游动过的文件 = 上游内容套一遍改名规则；`ffi_api.h` 错误码块与事件枚举、
    `plugin_api.h` 通道事件枚举按新名字重新对齐到 40 / 42 / 53 列；
  - `ecc1d9c2`（第一轮）只含 `EVT_*` 改名、`kEvt*` → `kEvent*`、`planning_client.cpp` 的过时注释
    与删掉 `TODOS.md` 那行；`184944e2`（第二轮）只有第二轮改名、文件改名
    `plugin_iface_meta.h` → `plugin_interface_meta.h`、三处对齐与子模块指针；
  - `resource/history/` 下的记录不参与改名，从原提交复制过来。
- 顺带纠正第一轮遗留的一处误合：`agentxx_chatbot.cpp` 的冲突当时按本地旧版落的，丢了上游
  `5a0aee36`（后台任务改成会话通道）在该文件的改动；现在该文件是上游内容加改名。
- 子树核对：`ecc1d9c2` / `184944e2` 与"上游内容 + 规则"逐文件比对，除上面列出的有意改动外无差异。

## 第九步：重放后的验证

- debug 构建通过。
- 定向测试：`boundaries wire_schema wire_roundtrip ffi_c_api plugin_runtime plugin_bridge plugin_sdk plugins`
  → passed=3938 failed=0 skipped=2。
- 全量测试：passed=56129 failed=1 skipped=5。唯一失败是 `plugin_runtime` 第 2793 行
  （`leaseCount >= 1`）：用例先读 `probe.calls` 与 `activeDriverCount`，再读 `leaseCount`，
  中间插件线程可能已经跑完并释放 lease，是用例自身的时序竞争；单独跑该模块 3 次失败 1 次。
  上两轮失败的 `input_delivery` 这次 152 条全过。
- 进程退出时 LeakSanitizer 报泄漏（全量约 238 KB，`plugins` 模块单独 6~7 KB，每次字节数不同）：
  来自用例里插件没等 stop 走完就销毁，框架按设计保留插件上下文与 DSO（日志里有
  `keeping plugin context and DSO loaded`），不是改名引起的。
