# 局域网探测日志反复告警

## 基准

- 日期：2026-12-07
- 提交：`56cbd298`
- 难度：B
- 分类：bug 修复

## 目标

- 会话结束后仍持续出现的 `[W] [http] connect ... host=<ip>:<port>` 告警停止输出。
- 已判离线的设备不再每 30 秒探测一次。
- 长期没有联系的设备从发现表里删掉，不让记录无限增长。

## 状态

- 已完成

## 范围

- `agent/third_party/cxx_utilxx`：`RequestConfig` 增加"失败不写告警日志"开关。
- `agent/lib/src/control/discovery.cpp`、`agent/lib/include/agentxx/control/constants.h`：
  探测跳过离线设备、探测失败不写告警、过期设备从表里删掉。
- `agent/test/core/test_http.cpp`：开关的回归测试。
- `docs/zh-cn/design/control-plane.md`、`docs/en/design/control-plane.md`：说明探测日志与设备过期规则。

不做：设备离线的 7 分钟判定（与 musicxx 对齐，保持不变）；runtime 注册文件的清理。

## 关键决策

- 告警来自 `utilxx::HttpClient` 的建连阶段日志，调用方无法屏蔽。加一个按请求生效的
  开关，而不是按模块改日志级别：只影响主动声明"失败是正常结果"的后台调用。
- 离线设备不探测：对端退出后继续每 30 秒连一次没有意义；重新广播会自动恢复在线。

## 结论

- 探测请求带 `logConnectFailure = false`，连不上的设备只留调试日志。
- 已判离线的设备不参与探测；30 分钟没有联系的设备从发现表里删掉。
- 验证：`agentxx_test http`，以及构建 `agentxx_test` 与 `agentxx_cli`。
