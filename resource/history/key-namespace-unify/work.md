# 实施记录

## 进度

- [ ] 3.1 保留段 `agentxx.protect.*`
- [ ] 3.2 提示词附加段键 `agentxx.*` / `plugin.*`
- [ ] 3.3 `core:` 归属改成 `agentxx.*`
- [ ] 3.4 两段式：三条广播改 `agentxx.client.*`，`agentxx.ui` 改名
- [ ] 3.5 MCP 命名空间加 `agentxx.` 前缀
- [ ] 3.6 内置 id 改 snake_case
- [ ] 3.7 mediaxx 工具名改 `agentxx_mediaxx_*`
- [ ] 3.8 放松插件 id 归属检查
- [ ] 3.9 文档、注释、示例
- [ ] 3.10 生成物、构建与测试

## 遗留事项

- 规划阶段未开始实施
- 已确认（2027-01-02）：
  - `agentxx.ui` 改名 `agentxx.client.ui_content`
  - MCP 命名空间前缀写成 `agentxx.<名字>`
  - 提示词附加段键的前缀检查按拒绝处理
