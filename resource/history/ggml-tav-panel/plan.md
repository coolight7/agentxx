# 计划

## 现状调查

- `agent/plugins/agentxx_chatbot/chatbot_client.cpp`：client 侧注册 `panel` 插槽内容的
  写法（`clientRegisterContentAsync` + `Content::publish` + 订阅广播 + ready/连接状态
  补发 refresh）。
- `agent/plugins/agentxx_chatbot/chatbot_panel.cpp` / `chatbot_panel_ui.cpp`：快照 JSON
  协议（`v` 版本字段）、`panelItemsOf` 渲染、文案函数。
- `agent/plugins/agentxx_chatbot/agentxx_chatbot.cpp`（§侧边栏快照发布）：agent 侧
  `request_driver` + `publishPluginBroadcastNoWait`，回调在主程序 IO 线程。
- `agent/client/src/io/tui/ui_components.cpp` 的 `Collapse`：`id` 必填，展开状态由
  客户端 `collapseExpanded(ownerId, id, defaultValue)` 按 `内容 id + 项 id` 记录。
- `agent/plugins/agentxx_ggml_tav/runtime/model_pool.*`：状态在 `statusJson()` 里，
  内部加锁，可从工具线程读；`runtime/task_queue.*` 同理。
- `agent/test/plugin/test_client_plugins.cpp` 13b：加载真实插件 DLL、投一条快照、
  断言面板内容与 refresh 行为。

## 步骤

1. `tav_panel.h/.cpp`：快照结构、JSON 读写、面板渲染（Collapse + KV）。
2. `runtime/model_pool.*`：加 `ModelState` 与 `states()`，`statusJson()` 改用它。
3. `runtime/task_queue.*`：加 `QueueState` / `state()` 与变更回调 `setChangeHook`。
4. `tav_panel_source.h/.cpp`：由配置 + 模型池 + 队列组装快照（参数、状态、占用、错误）。
5. `agentxx_ggml_tav.cpp`：面板发布器（脏标记 + driver ticket）、订阅 refresh 与
   client_attached、队列变更挂钩、stop 清理。
6. `tav_client.cpp`：client 入口，注册面板、订阅快照、ready/connected 补发 refresh。
7. CMake 加源文件；selftest 加 `--panel` 打印快照 JSON。
8. `agentxx_test client_plugins` 增加 ggml_tav 面板用例（插件存在时才跑）。
9. 构建、selftest `--panel`、`client_plugins`、`boundaries`；E2E 跑一次面板刷新链路。
10. 文档：`docs/zh-cn/design/plugins.md` §24.5、插件 README、plugin.yaml 版本。
