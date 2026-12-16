# 实施记录

## 进度
- [x] 1. cxx_pluginxx 清单解析返回 `sides` 原文
- [x] 2. agentxx 解释端声明 (`plugin_sides.h/.cpp`)
- [x] 3. 两侧加载路径按清单 `sides` 跳过 / 校验
- [x] 4. 内置插件 `plugin.yaml` 补 `sides` (29 个)
- [x] 5. `ClientIfaces` 补 `capabilities` 字段 (client 侧能力表查询入口)
- [x] 6. 文档: plugins.md (zh/en)、configuration.md (zh/en)、`agent/plugins/AGENTS.md`
- [x] 7. 测试: 解析、两侧跳过 / 校验、内置清单声明、client 能力表
- [x] 8. 构建 + 测试 + 换行自检

## 改动

### 1. cxx_pluginxx (子模块 `agent/third_party/cxx_pluginxx`, 未提交)
- `include/pluginxx/host/manifest.h`: 新增 `struct PluginManifestSides { std::vector<std::string> names; bool empty() const; }`;
  `parsePluginManifest` / `parsePluginManifestFromString` / `parseBuiltinManifest` 表尾追加
  `PluginManifestSides* sides = nullptr`; 文件头注释补端声明一项。
- `src/manifest.cpp`: `parseManifestNode` 读 `sides` 段: 必须是列表, 逐项取标量;
  标量 / 映射等非列表写法与列表里的非标量项记警告并忽略。三个入口传递 `sides`。
  取值含义不解释, 由主程序解释。
- 已单独重编并安装 cxx_pluginxx (嵌套构建目录 → `agent/build/windows-debug/agentxx-project-install`)。

### 2. agentxx 端声明解释
- 新增 `agent/lib/include/agentxx/plugin/plugin_sides.h`、`agent/lib/src/plugin/plugin_sides.cpp`:
  - `struct PluginDeclaredSides { bool declared; bool agent; bool client; }`;
  - `parsePluginDeclaredSides(sides, hint)`: 只认 `agent` 与 `client` (不区分大小写, 没有 `both`),
    未知取值记警告忽略, 一项都没认出按未声明处理 (`declared = agent || client`)。
- `agent/lib/include/agentxx/plugin/plugin_framework.h`: 加 `using pluginxx::PluginManifestSides;`。

### 3. 两侧加载路径
- `agent/lib/src/plugin/plugin_manager_lifecycle.cpp` (`PluginManager::loadPluginAsync`):
  - `builtin://` 分支: `parseBuiltinManifest(..., &manifestSides)`; 声明了但不含 agent →
    `XX_LOGI` 并返回空 (不打开动态库)。
  - 目录分支: `parsePluginManifest(..., &manifestSides)`; 声明了但不含 agent → `XX_LOGI`
    并返回空; 记录 `declaredClientAlso` / `declaredAgentSide`。
  - `allowSkipMissingEntry = allowClientOnlySkip && !declaredAgentSide`: 清单显式声明 agent
    却缺 agent 入口按失败处理 (不再当"另一端的插件"静默跳过), 并记加载建议日志。
  - 加载成功后若声明含 client 且 `inst->dlHandle` 非空: 查 `AGENTXX_CLIENT_PLUGIN_SYMBOL_CREATE`,
    缺则 `XX_LOGW` (清单与库对不上, 以库为准)。
- `agent/lib/src/plugin/client_plugin_manager.cpp` (`ClientPluginManager::loadNativeAsync`):
  - 目录分支解析 `sides`; 声明了但不含 client → `XX_LOGI` 并返回空 (先于脚本分派)。
  - `!entryFn` 分支: 声明含 client 却缺 client 入口 → `XX_LOGE` 拒绝加载 (优先于
    `requiredEntrySides` 预检与 `allowMissingEntry` 静默跳过)。
  - 加载成功后若声明含 agent: 查 `AGENTXX_AGENT_PLUGIN_SYMBOL_CREATE`, 缺则 `XX_LOGW`。

### 4. `ClientIfaces::capabilities`
- `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h`:
  - `struct ClientIfaces` 追加成员 `const PluginxxCapabilitiesIface* capabilities = nullptr;`
    (通用能力表, `ClientPluginManager` 的 `xx_cquery_interface` 经 `queryGenericPluginIface`
    已提供该表);
  - `ClientIfaces::query` 查询 `PLUGINXX_IFACE_CAPABILITIES`。
- 目的: 双端插件的 client 入口 / 纯 client 插件与 agent 侧一样用 `pluginxx::capabilityAsync`
  等 kit 入口声明、登记、调用能力 (之前聚合体里没有这个字段, 只能自己查表)。

### 5. 内置插件清单 `sides` (列表)
29 个 `agent/plugins/*/plugin.yaml` 都在 `interfaces:` 之前插入 `sides: [...]` 行 (LF, 无 BOM):
- `sides: [agent, client]` (11): `agentxx_chatbot`、`agentxx_codegraph`、`agentxx_execute_command`、
  `agentxx_filesystem`、`agentxx_ggml`、`agentxx_javascript_engine`、`agentxx_planning`、
  `agentxx_system_monitor`、`agentxx_websearch`、`example_plugin`，以及脚本插件 `example_js`。
- `sides: [agent]` (18): `agentxx_audio_stream`、`agentxx_computer_use`、`agentxx_llm_uncensored`、
  `agentxx_math`、`agentxx_mediaxx`、`agentxx_paddle_ocr`、`agentxx_rag_search`、
  `agentxx_screen_capture`、`agentxx_string`、`agentxx_system`、`agentxx_text_selection_monitor`、
  `example_event`、`example_feature`、`example_graph_node`、`example_js_execute_command`、
  `example_multi_mount`、`example_resources`、`example_runtime`。
- 内置插件没有纯 client 插件。

### 6. 文档
- `docs/zh-cn/design/plugins.md` §7 重写: 端划分表 (类型 / `sides` / 入口符号 / 加载侧)、
  两个加载条件、双端插件两端各自的注册与跨端通道、声明与入口对不上时的处理、脚本插件
  `agentxx.side`; §8.2 补一句 `AgentIfaces` 与 `ClientIfaces` 都带 `capabilities`。
- `docs/en/design/plugins.md`: 对应 §7、§8.2 同步英文。
- `docs/zh-cn/design/configuration.md`、`docs/en/design/configuration.md`: `plugin.list` 段
  补配置 `sides` 与清单 `sides` 的分工 (配置只能缩小范围)。
- `agent/plugins/AGENTS.md`: 清单必须写 `sides`; 双端插件两端各写自己的入口与上下文,
  不在某一端入口注册另一端的项。

### 7. 测试
- `agent/test/plugin/test_plugin_resources.cpp`: 解析 `sides` (标量 `both`、列表
  `[Agent, CLIENT]`、`client`、未知值、缺失) 与 `parsePluginDeclaredSides` 结果。
- `agent/test/plugin/test_plugin_resources.cpp`: 解析 `sides` (列表 `[agent, client]`、
  `[Agent, CLIENT]`、`[client]`、`[both, server]` 全不认识、`[server, agent]` 混写、
  标量 `agent` 被拒按未声明、缺失) 与 `parsePluginDeclaredSides` 结果。
- `agent/test/plugin/test_client_plugins.cpp`:
  - 29.2 段扫描内置插件清单: 断言 `sides` 已声明且能认出至少一端;
  - 新增 11.5 段: 临时目录 + 现有插件库手写清单 —— `sides: [agent]` 时 client 侧
    `loadNativeAsync` 返回空且插件表无记录; `sides: [agent, client]` 时正常加载;
    `agentxx_math` (只有 agent 入口) 写 `sides: [agent, client]` → client 加载失败;
  - 第 5 节加一条断言: `ClientIfaces::query(hostView()).capabilities != nullptr`。
- `agent/test/plugin/test_plugins.cpp`: 新增第 43 节 —— `agentxx_math` 写 `sides: [client]`
  时 agent `loadPluginAsync` 返回空且 `find` 为 null; 写 `sides: [agent]` 时正常加载并卸载。

### 8. 清理
- 删除过期构建产物目录 `agent/build/windows-debug/exec/plugins/agentxx_ggml_tav` 与
  `agent/build/windows-debug-output/plugins/agentxx_ggml_tav` (源码已无该插件, 旧清单无
  `sides`, 会让 client 侧扫描内置清单的断言失败)。

## 排查结论 (内置插件端划分与能力注册)

- 双端插件 10 个 + 脚本插件 1 个 (`example_js`): `agentxx_chatbot` (agent 在
  `agentxx_chatbot.cpp`, client 在 `chatbot_client.cpp`)、`agentxx_codegraph`、
  `agentxx_execute_command`、`agentxx_filesystem`、`agentxx_ggml` (client 在
  `tav_client.cpp`)、`agentxx_javascript_engine` (同一个 `JsEngine` 按 `Side` 与
  `isClientSide()` 分流, client 桥 `clientBridgeCall` 独立)、`agentxx_planning` (手写
  `agentxx_client_plugin_*`, 独立 `ClientCtx`)、`agentxx_system_monitor`、
  `agentxx_websearch`、`example_plugin`。
- 其余 18 个只导出 `AGENTXX_AGENT_PLUGIN_EXPORT` / `AGENTXX_AGENT_PLUGIN_LIFECYCLE_EXPORT`。
- 双端插件的 client 注册都在各自 client 入口 / 上下文里完成 (`clientRegisterToolRowAsync` /
  `clientRegisterContentAsync` / `clientTableOpAsync` 等), agent 入口不触碰 client 表;
  未发现端混用。
- 能力注册 (`register_capability`) 目前只有 agent 侧内置插件在用 (`agentxx_javascript_engine`
  的 `interpreter.js`、`agentxx_mediaxx`、`agentxx_paddle_ocr`、`example_feature`、
  `example_plugin`、`agentxx_system_monitor` 的 `agentxx.system_usage`)。client 侧的通用表
  由 `ClientPluginManager` 经 `queryGenericPluginIface` 提供, 之前缺 `ClientIfaces::capabilities`
  字段 (本次已补); `agentxx_javascript_engine` 的 client 入口原本是直接
  `queryInterface<PluginxxCapabilitiesIface>` 查表。

## 验证

- 构建: 改了 `cxx_pluginxx` 后需先重编并安装它 (嵌套构建目录 →
  `agent/build/windows-debug/agentxx-project-install`), 再跑
  `agent/script/windows_debug_build.bat --quick`; `--quick` 不会重编 `cxx_pluginxx`,
  只装到安装前缀的旧库会导致标量 `sides` 仍被接受。
- 测试 (在 `agent/build/windows-debug/exec` 下, `--log-level warn`):
  - `boundaries plugin_sdk plugin_resources client_plugins plugins config_keys
    plugin_multi_instance plugin_bridge` → `boundaries` 22 / `plugin_sdk` 143 /
    `plugin_resources` 121 / `client_plugins` 1363 / `plugins` 730 / `config_keys` 211 /
    `plugin_multi_instance` 82 / `plugin_bridge` 72, 合计 2744 passed 0 failed。
  - 中途 `plugins` 第 38 节 (1000 并发 `call_tool` 压力测试, 5 秒等待窗口) 在系统 CPU
    占用 ~45% (VS Code cpptools 等其它进程) 时未跑满 (648 / 1), 单独重跑与整组重跑
    均 730 passed 0 failed; 与本任务改动无关 (该节只用 `example_plugin` 已加载的工具)。
- 换行 / 编码: `git ls-files --eol` 显示改过的跟踪文件均为 `i/lf w/lf`; 新增文件
  (`plugin_sides.h/.cpp`、`resource/history/plugin-sides/*`) 无 BOM、无 CR; 子模块
  `manifest.h` / `manifest.cpp` 为 `i/lf w/lf`。

## 遗留事项

- `agent/third_party/cxx_pluginxx` 子模块改动需单独提交并升子模块指针。
- 内置插件动态库 (exec/plugins, windows-debug-output) 未重编: 端声明由主程序读清单,
  插件库本身不需要改; 但 `libexample_plugin.dll` 等库若要使用 `ClientIfaces::capabilities`
  需重新编译插件 (下次 build_plugins 即可)。
- `agent/build/windows-debug-output/plugins/*/plugin.yaml` 是上次完整构建的拷贝, 还是旧内容
  (无 `sides`); 下次完整构建 (`windows_debug_build.bat` 带 `--copy`) 会从 exec 覆盖刷新。
- 纯 client 侧内置插件目前没有, 若以后新增需在清单写 `sides: [client]`。
