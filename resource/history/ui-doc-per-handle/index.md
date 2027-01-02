# 同一插槽多个挂载点的文档按句柄求值

## 基准

- 日期：2026-12-16
- 提交：`dc85e03f`
- 难度：B
- 分类：新功能

## 目标

- 修掉问题 4：同一插槽有两个挂载点、作用域不同时，插槽里每份内容只有一份文档
  （按最后激活的挂载点的 args / values 求值），另一个挂载点看到的是别人的作用域。
- 文档与文档版本按 (内容, 句柄) 各存一份；增量事件按句柄推；客户端按句柄存条目与文档。
- 生成结果仍是一份：作用域取“拥有该条目的句柄”（最后激活、`ids` 为空或包含它的那个），
  `update_scope` 只重请这个句柄关心的条目。

## 状态

- 已完成（2026-12-16）

## 范围

- 涉及：
  - cxx_pluginxx_ui（子模块）：`src/runtime.cpp`、`include/pluginxx/ui/runtime.h`、
    `src/host/content_host.cpp`、`include/pluginxx/ui/host/content_host.h`、`tests/test_runtime.cpp`；
  - agentxx：`client_plugin_manager.h`、`client_plugin_ui_content.cpp`、`test_client_plugins.cpp`、
    `docs/{zh-cn,en}/design/ffi.md`、`docs/{zh-cn,en}/design/ui-layer.md`；
  - musicxx 宿主：`musicxx_host.h`、`musicxx_host_ui.cpp`、`src/tests/test_host.cpp`、`src/include/musicxx_extern_plugin_api.h`
    （包内 `docs/plugin-ui.md` 写的是插件怎么写内容，没有记主程序推给应用的事件，所以没改它）；
  - mymusic：`HostPluginUiContentSource.dart`、`test/modules/extern_plugin_test.dart`、
    `docs/architecture/09-extern-plugin-integration.md`。
- 不做：生成结果按 (内容, 作用域) 存多份（方案 B）。同一份内容被两个作用域不同的挂载点
  同时看、且生成函数读了 `scope:` 输入时，生成结果按“拥有该条目的句柄”的作用域来。

## 关键决策

- 句柄号作为文档记忆化的作用域键（句柄不复用）；`0` = 主程序自带作用域 / 位置当前作用域
  （不带句柄的读取：快照、`client_ui.content`）。
- 运行时记忆化从 `rendered[内容全名]` 改成 `rendered[内容全名][作用域键]`；“值变了”的标号
  从 `set<内容全名>` 改成 `map<内容全名, 标号>`，每条记忆化记下自己算完时的标号，
  这样各作用域的文档互不清对方的脏标记。
- 句柄取消激活时把它在各处的文档记忆化与缓存清掉（句柄号只增不减，不清会一直涨）。
- 生成上下文：`contextOf` 从最近激活的句柄往前找第一个 `ids` 为空或包含这条内容的；
  `updateScope` 只重请该句柄 `ids` 里的条目。
- 协议：`activate` 应答形状不变（`items[]` 用这次句柄的作用域，`slotVersion` 是该句柄自己的
  版本，从 1 起）；增量事件加 `handle` 字段，`slotVersion` 按句柄各自计数。
  忽略 `handle` 的老读者行为与以前一样。
