# 实施记录

## 进度
- [x] 建任务记录、现状调查与实施计划，2026-12-30
- [ ] 第一步：新增 `control/agent_ws.*`（`/agent` WS 路由与鉴权入口）
- [ ] 第二步：控制面统一 HTTP 服务所有权（删掉 `attach` / `attachHttpServer`）
- [ ] 第三步：`server` 形态改由控制面监听，`tui` / `stdio` 传 `agentPublic`
- [ ] 第四步：`LocalHostRuntime` 增加 `primaryRuntime`，修插件通道改端点配置、默认会话与停控制面的问题
- [ ] 第五步：改 `/info` 与测试，补新增用例
- [ ] 第六步：更新中文与英文文档，清理残留引用并全量验证

## 第一步：
未开始。

## 第二步：
未开始。

## 第三步：
未开始。

## 第四步：
未开始。

## 第五步：
未开始。

## 第六步：
未开始。

## 遗留事项
- 文档同步：`docs/zh-cn/design/control-plane.md` 的 §8/§9/§11、`docs/zh-cn/design/index.md` 与
  `docs/zh-cn/design/events.md`、`docs/en/design/index.md`
- 实施时核对 `LocalHostRuntime::create` 的全部调用点，确认只有插件通道传 `primaryRuntime=false`
- 实施时核对 `test_remote_agent.cpp` 第 11、18 节注释与 `ws_io_transport` 相关注释
