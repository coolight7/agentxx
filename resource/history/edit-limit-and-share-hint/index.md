# edit 大小上限与转存提示修正

## 基准
- 日期：2026-12-26
- 提交：`56e81e4f`
- 难度：C
- 分类：bug 修复

## 目标
- filesystem 插件 edit 工具读取整文件的大小上限放宽到 10 MiB
- 修正转存到 share store 时提示消息的行号区间: 行号从 0 开始, 到总行数减 1 结束, 并给出显示的行数与隐藏的行数

## 状态
- 已完成

## 范围
- `agent/plugins/agentxx_filesystem/filesystem_impl.h`: edit 整文件体量预检
- `agent/lib/src/agent/share_store_offload.cpp`, `agent/lib/include/agentxx/agent/share_store_offload.h`: 转存提示文本
- 测试: `agent/test/core/test_filesystem_tools.cpp`, `agent/test/core/test_share_store.cpp`, `agent/test/client/test_tui_scroll.cpp`

## 关键决策
- edit 的同步与异步实现都先把整个文件读进内存再替换写回, 不是流式读取; 所以保留大小上限, 单独定义 `kEditMaxBytes = 10 * 1024 * 1024`, 不再与 read 共用 `kReadMaxBytes`
- 转存提示的行号改为 0 基, 并写明显示与隐藏的行数; 没有隐藏行时写 `hide 0 lines`

## 结论
- 已改完并验证: Windows debug 构建通过, `filesystem` / `share_store` / `tui_scroll` 测试全过, `boundaries` 通过
