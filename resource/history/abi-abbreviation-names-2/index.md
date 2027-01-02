# 对外名字里的缩写改成完整单词（第二轮）

## 基准
- 日期：2027-01-01
- 提交：`ecc1d9c2`
- 难度：A
- 分类：重构

## 目标
- 接着上一轮（`abi-abbreviation-names`，`EVT` → `EVENT`），把候选清单里确认过的缩写改完整：
  `ERR`、`IFACE`、`GEN_STATUS`、`REQ`、`IMPL`，外加 `STATS`、`CTX`、`CANCELLED`。
- 上一轮破坏性重构还没发布，本轮同样不保留旧插件、旧程序的兼容。

## 状态
- 已完成（2027-01-01）：八个缩写都改完，debug 构建与测试通过（唯一失败是 `input_delivery` 的既有不稳定）。

## 范围
- 对外 ABI 常量与类型名：`agent/lib/include/agentxx/**`、`agent/lib/src/**`、
  `agent/third_party/cxx_pluginxx/**`（自研插件库，`PLUGINXX_IFACE_*`、`PLUGINXX_RESULT_ERR_*`、
  `Pluginxx*Iface`、`IfaceMeta` 都在这里）。
- 线协议字段：`agent/schema/wire-schema.json` 与由它生成的
  `docs/zh-cn/design/wire-protocol-fields.md`。
- 内置与示例插件、测试、基准、Dart 绑定与示例、`docs/{zh-cn,en}`、`AGENTS.md`。
- 不做：`resource/history/` 里的旧记录、`agent/third_party/` 里除 `cxx_pluginxx` 以外的依赖、
  局部短名（`ctx`、`req`、`reqMsgs` 等变量）。

## 关键决策
- 单独成词的 `iface` 不改（字段名、局部名、`ctx.iface.*`）：Windows SDK 的 `basetyps.h` /
  `combaseapi.h` 把 `interface` 定义成 `struct`，而
  `agent/plugins/agentxx_planning/planning_common.cpp` 同时包含 `<windows.h>` 与 `ctx.iface.*`，
  改成 `interface` 会编不过。全大写宏名、`*Iface` 类型名、`IfaceMeta`、复合标识符
  （`ifaces` / `ifaceHas` / `ifaceTimer`）与两个头文件名（`plugin_interface_meta.h` /
  `interface_meta.h`）都改了。
- `reqId` 不只是 FFI 应答 JSON 的键，也是 wire 协议字段（`wire-schema.json`），
  本次连 schema、生成的字段文档、Dart SDK 与测试一起改。
- 局部短名（`ctx`、`req`、`reqMsgs`、`Req` 之外的 `req*` 变量）保持；`_REQ_TYPE` / `_RESP_TYPE`
  两个模板参数、测试宏形参 `IMPL_FN` / `IMPL_ASYNC_FN` 也保持。
- 三个自研子模块（`cxx_pluginxx`、`cxx_utilxx`、`cxx_utilxx_base`）的改动留在各自工作区，
  需要分别在子模块仓库提交并更新 agentxx 的子模块指针。

## 结论
- 199 个文件改动，全部是名字与注释；被改名撑开的注释列（`ffi_api.h` 错误码块与事件枚举、
  `plugin_api.h` 通道事件枚举）已重新对齐。
- debug 构建通过；`boundaries`、`wire_schema`、`wire_roundtrip`、`ffi_c_api`、`plugin_runtime`、
  `plugin_bridge`、`plugin_sdk`、`plugins` 全过；全量 55969 条通过，4 条失败在 `input_delivery`
  （既有不稳定，见 `work.md`）。
- 子模块改动还没提交，需要分别在 `cxx_pluginxx` / `cxx_utilxx` / `cxx_utilxx_base`
  仓库提交并更新指针。
- 详细记录见 `work.md`。

## 合入上游后重放

- 两个改名提交重放到上游 `bca05973` 上（16 个文件冲突）：冲突文件取上游内容后按两轮规则重新改名，
  核对过"上游没动过的文件与改名前逐字节一致"；提交为 `ecc1d9c2`、`184944e2`。
- 重放后 debug 构建通过，定向 8 个模块全过；全量 56129 条通过，1 条失败是 `plugin_runtime`
  第 2793 行的时序竞争（单独跑也会偶现），另有插件销毁场景的 LeakSanitizer 报告（框架按设计保留
  插件上下文），都在 `work.md` 第八、九步。
