# 插件改名：agentxx_ggml_tav → agentxx_ggml

## 基准
- 日期：2026-12-10
- 提交：`6c584dfa`
- 难度：B
- 分类：重构

## 目标
- 把插件目录、动态库、目标名、工具名、事件主题与动作名里的 `ggml_tav` 统一改成 `ggml`。
- 同步配置示例、测试与设计文档，让名字与实际能力（本地 ggml 推理）对得上。
- 顺带给出 `agentxx_paddle_ocr` 增加 Vulkan 支持的方案分析。

## 状态
- 已完成（构建与测试通过）

## 范围
- `agent/plugins/agentxx_ggml_tav/` → `agent/plugins/agentxx_ggml/`（含三个上游子模块）。
- `agent/plugins/CMakeLists.txt`、`agent/plugins/agentxx_ggml/CMakeLists.txt`、`plugin.yaml`、`README.md`。
- `agent/test/plugin/test_client_plugins.cpp` 的 13c 分组。
- `agentxx-config.yaml`、`docs/zh-cn/design/*`、`docs/en/design/*`、`.gitmodules`。
- 新增 `resource/history/paddle-ocr-vulkan/`：OCR 插件 Vulkan 支持的分析。
- 不做：给 paddle_ocr 真正实现 Vulkan（本次只分析）。

## 关键决策
- C++ 命名空间 `agentxx_ggml_tav` 一并改成 `agentxx_ggml`，避免插件名与命名空间不一致。
- `tav_config.*`、`tav_panel.*`、`tav_panel_source.*`、`tav_client.cpp` 的文件名与
  `TavConfig` / `TavPluginCtx` 等类型名保留：TAV 指文本/音频/图像这套能力，不指插件名。
- 工具名 `ggml_tav_status` 改成 `ggml_status`，面板 id / 频道 / 动作名同样去掉 `tav`。
- `resource/history/` 里的旧记录按历史事实保留，不改名、不改内容。

## 结论
- 插件可以按新名字构建、加载，侧边栏面板与工具注册正常；`client_plugins` 13c 分组通过。
- 旧配置需要手改：`plugin.list[].path` 指向 `exec/plugins/agentxx_ggml`，工具名换成
  `ggml_status`；旧的 `exec/plugins/agentxx_ggml_tav/` 目录不会再被构建更新。
- 详细改动见 [plan.md](plan.md) 与 [work.md](work.md)；OCR 的 Vulkan 分析见
  [../paddle-ocr-vulkan/plan.md](../paddle-ocr-vulkan/plan.md)。
