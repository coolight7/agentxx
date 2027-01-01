# 计划：对外名字里的缩写改成完整单词（第二轮）

## 1. 背景

上一轮把 `EVT` 改成了 `EVENT`，并在 `abi-abbreviation-names/plan.md` §7 列了其余缩写候选。
本轮按确认的清单继续：`ERR`、`IFACE`、`GEN_STATUS`、`REQ`、`IMPL`，外加 `STATS`、`CTX`、
`CANCELLED`。项目上一轮破坏性重构未发布，本轮不保留兼容。

## 2. 现状调查

### 2.1 各缩写的分布

| 缩写 | 代表名字 | 定义位置 | 命中文件 |
|---|---|---|---|
| `ERR` | `AGENTXX_FFI_ERR_*`、`AGENTXX_RESULT_ERR_*`、`PLUGINXX_RESULT_ERR_*`、文档里的短名 `ERR_STATE` 等 | `ffi_api.h`、`agentxx_result.h`、`cxx_pluginxx/.../result.h` | 项目 21 + `cxx_pluginxx` 6 |
| `IFACE` | `PLUGINXX_IFACE_*`、`AGENTXX_PLUGIN_IFACE_*`、`AGENTXX_IFACE_CLIENT_*`、`AGENTXX_PLUGIN_QUERY_IFACE`、`AgentxxPlugin*Iface`、`Pluginxx*Iface`、`IfaceMeta` | `cxx_pluginxx/.../tables.h`、`iface_meta.h`、`plugin_api.h`、`client_plugin_api.h` | 项目 60 + `cxx_pluginxx` 13 |
| `GEN_STATUS` | `AGENTXX_PLUGIN_CHANNEL_EVENT_GEN_STATUS`、示例插件里的显示名 `GEN_STATUS`、`plugins.md` 通道事件表 | `plugin_api.h` | 5 |
| `IMPL` | `PLUGINXX_CAPABILITY_PHASE_IMPL`、`PLUGINXX_CAPABILITY_PHASE_MASK_IMPL`、`PLUGINXX_CAPABILITY_IMPLS_ONE` / `_MANY` | `cxx_pluginxx/.../capability` 头 | 项目 7 + `cxx_pluginxx` 4 |
| `REQ` | `AGENTXX_FFI_EVENT_INTERRUPT_REQ`、wire 与 FFI JSON 字段 `reqId`、`out_req_id`、`req_id`、`ReqSubagentBatch` 等 14 个 `Req*` 类型 | `ffi_api.h`、`wire-schema.json`、`wire_messages.h`、各 `Req*` 结构 | 项目 81 |
| `STATS` | `AGENTXX_FFI_EVENT_CONTEXT_STATS`、`AGENTXX_PLUGIN_CHANNEL_EVENT_CONTEXT_STATS`、示例显示名 `CONTEXT_STATS` | `ffi_api.h`、`plugin_api.h` | 11 |
| `CTX` | 基准环境变量前缀 `AGENTXX_TUI_CTX_*` / `AGENTXX_SRV_CTX_*`、测试标记 `MARKER_CTX_OUT_OF_GRAPH_STATE` | `agent/benchmark/**`、`prepare` | 6 |
| `CANCELLED` | 设计文档里与 `CANCELED` 混用的拼写 | `docs/{zh-cn,en}/design/plugins.md` | 2 |

### 2.2 三个要先落定的约束

1. **小写 `iface` 不能单独改成 `interface`**：`agent/third_party/cross-windows/toolchain/` 的
   `basetyps.h:61` 与 `combaseapi.h:87` 都有 `#define interface struct`（Windows SDK 的
   `basetyps.h` 一样）。`agent/plugins/agentxx_planning/planning_common.cpp:14` 包含 `<windows.h>`，
   同文件 155、160 行用 `ctx.iface.*`，改成 `ctx.interface.*` 会展开成 `ctx.struct.*` 编不过。
   所以只改全大写宏名、`*Iface` / `IfaceMeta` 这些长的类型名与复合标识符
   （`ifaces` / `ifaceHas` / `ifaceTimer`，以及两个头文件名），单独成词的 `iface`
   （`ctx.iface.*` 一类字段、局部名、说明文字）保持。
2. **`reqId` 是 wire 协议字段**，不只是 FFI 应答信封：`agent/schema/wire-schema.json` 里有 50 处，
   `wire_messages.h`、`host_endpoint.cpp`、`session_endpoint.cpp`、生成的
   `docs/zh-cn/design/wire-protocol-fields.md` 都跟着它。改这一个字段要连 schema、生成物、测试一起改。
3. **`PLUGINXX_IFACE_*`、`PLUGINXX_RESULT_ERR_*`、`PLUGINXX_CAPABILITY_*` 在 `cxx_pluginxx`**：
   那是自研插件库（在 `agent/third_party/cxx_pluginxx`），改完要删掉构建目录里的对应产物让它重编
   （见 `work.md`）。

### 2.3 不改的

- 局部短名：`ctx`（7420 处）、`req`（1726 处）、`reqMsgs` / `reqPtr` / `reqJson` / `activateReq`
  等局部变量与函数参数。
- 模板参数 `_REQ_TYPE` / `_RESP_TYPE`（`event_bus.h`），`RESP` 不在本轮清单里。
- 测试宏参数 `IMPL_FN` / `IMPL_ASYNC_FN`（`test_filesystem_tools.cpp`），只是宏形参。
- Windows 常量 `ERROR_SUCCESS` 等、OpenSSL `EVP_MD_CTX`、测试标记字符串 `ERR_TAIL_8M`。

## 3. 方案（分步替换规则）

1. `ERR` → `ERROR`
   - `AGENTXX_FFI_ERR_` → `AGENTXX_FFI_ERROR_`
   - `AGENTXX_RESULT_ERR_` → `AGENTXX_RESULT_ERROR_`
   - `PLUGINXX_RESULT_ERR_` → `PLUGINXX_RESULT_ERROR_`
   - 文档与注释里的短名 `ERR_STATE` / `ERR_ARG` / `ERR_JSON` / `ERR_NOT_FOUND` / `ERR_TIMEOUT` /
     `ERR_PERMISSION` / `ERR_BUSY` / `ERR_NO_MEMORY` / `ERR_INTERNAL` / `ERR_CONFLICT` /
     `ERR_NOT_OWNER` / `ERR_UNSUPPORTED` / `ERR_NO_AGENT` / `ERR_LIMIT` / `ERR_FAILED` →
     `ERROR_*`（逐名单替换，不碰 `ERR_TAIL_8M`）
2. `IFACE` → `INTERFACE`
   - `PLUGINXX_IFACE_` → `PLUGINXX_INTERFACE_`
   - `AGENTXX_PLUGIN_IFACE_` → `AGENTXX_PLUGIN_INTERFACE_`
   - `AGENTXX_IFACE_CLIENT_` → `AGENTXX_INTERFACE_CLIENT_`
   - `AGENTXX_PLUGIN_QUERY_IFACE` → `AGENTXX_PLUGIN_QUERY_INTERFACE`
   - `Iface`（大写 I）→ `Interface`：`AgentxxPlugin*Iface`、`Pluginxx*Iface`、`IfaceMeta`
   - 复合小写标识符里的 `iface` → `interface`（`ifaces`、`ifaceHas`、`ifaceTimer` 等），
     单独成词的 `iface` 不动
   - 两个头文件改名：`agentxx/plugin/api/plugin_iface_meta.h` → `plugin_interface_meta.h`、
     `pluginxx/api/iface_meta.h` → `pluginxx/api/interface_meta.h`（含 include 与守卫宏）
3. `GEN_STATUS` → `GENERATION_STATUS`（枚举名、示例显示名、文档表格）
4. `IMPL` → `IMPLEMENTATION`：`PLUGINXX_CAPABILITY_PHASE_IMPL`、
   `PLUGINXX_CAPABILITY_PHASE_MASK_IMPL`、`PLUGINXX_CAPABILITY_IMPLS_ONE` / `_MANY`
5. `STATS` → `STATISTICS`：`..._EVENT_CONTEXT_STATS`、`..._CONTEXT_STATS` → `..._CONTEXT_STATISTICS`
6. `CTX` → `CONTEXT`：`AGENTXX_TUI_CTX_` / `AGENTXX_SRV_CTX_` 前缀与 `MARKER_CTX_OUT_OF_GRAPH_STATE`
7. `CANCELLED` → `CANCELED`（文档里统一拼写）
8. `REQ` → `REQUEST`
   - `EVENT_INTERRUPT_REQ` → `EVENT_INTERRUPT_REQUEST`
   - `reqId` → `requestId`（同时覆盖 `nextReqId` / `withReqId` / `outReqId` / `interruptReqId` /
     `wsReqId` / `channelReqId` / `appendInfoReqId_` / `allocReqId` / `reqIds` / `okReqId` 等）
   - `req_id` → `request_id`（覆盖 `out_req_id` → `out_request_id`）
   - `Req<大写开头>` → `Request<大写开头>`：`ReqSubagentBatch`、`ReqPermission`、`ReqInterrupt`、
     `ReqAgentRun`、`ReqHostMessage`、`ReqToolPermissionCheck`、`ReqAgentQuery`、`ReqAgentCancel`、
     `ReqSubagentExecute`、`ReqHostSpawn`、`ReqIdAllocFn`、`ReqType`、`ReqCrossAgent`、
     `ReqPermissionReverify`
9. 重新生成 `docs/zh-cn/design/wire-protocol-fields.md`：
   `AGENTXX_UPDATE_WIRE_SCHEMA=1 ./agent/build/linux-debug/exec/agentxx_test wire_schema`
   （实际执行：全局改名已把文档同步到 `requestId`，`wire_schema` 校验通过，不需要重生成）

## 4. 边界与兼容

- 不保留旧名别名；插件与本库一起重编。
- `AGENTXX_FFI_API_VERSION`、插件 API 版本号都不动：只改名字，不加删成员。
- 改到 `agent/third_party/cxx_pluginxx`：按规则删掉构建目录里它的内层产物让它重编。
- wire 协议字段 `reqId` → `requestId`：两端都在本仓库，一起改；已有会话库里没有这个字段（只在报文里）。

## 5. 验证

- 残留检查：按上面每条的旧名 grep（排除 `agent/build`、`resource/history`）。
- 构建：`AGENTXX_BUILD_PARALLEL=10 bash agent/script/linux_debug_build.sh`（debug 目录已存在，
  增量；`cxx_pluginxx` 需先删构建目录）。
- 测试：`boundaries`、`ffi_c_api`、`wire_schema`、`wire_roundtrip`、`plugin_runtime`、`plugin_bridge`、
  `plugin_sdk`、`plugins`，再全量。

## 6. 风险

- `Iface` 全局替换会命中注释里的同名词，无害但要通读 diff 抽查。
- `reqId` 改动会打乱 wire-schema 生成物，需要重跑生成并 review diff。
- 改 `cxx_pluginxx` 头文件影响所有插件与 lib，重编面大；漏改一处表现是编译错误。
