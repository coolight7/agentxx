# 计划：局域网探测日志反复告警

## 1. 背景

TUI 跑起来、会话也结束以后，日志里仍然每 30 秒出现一条：

```
[W] [http] connect failed after 2033 ms (stage=connect host=10.142.97.71:53168 endpoints=1): ...
```

`10.142.97.71:53168` 是本机上一个已经退出的 agentxx 实例的控制面端口（注册文件
`ax-6ba5197e.json`，pid 11348 已不存在）。它退出前用 mDNS 广播过自己，同一台机器上
运行中的实例把这条记录收进设备表后一直保留。

## 2. 现状调查

- `Discovery::tickLoop` 每秒累加计数，每 30 秒调用 `sendQuery()` 与 `probeDevices()`
  (`agent/lib/src/control/discovery.cpp`)。
- `Discovery::probeDevices()` 遍历 `devices_`，对每台设备请求 `http://<address>:<port>/active`；
  失败时按注释"探测失败不记错误日志"直接 `continue`。
- 真正写告警的是 `utilxx::HttpClient::createConnection` 里的 `runConnectStage`
  (`agent/third_party/cxx_utilxx/src/http_client.cpp`)，它不看调用方是否需要这条日志。
- `Discovery::cleanupDevices()` 只把 7 分钟没有联系的设备标成 `offline`，不删除记录；
  `probeDevices()` 也不检查 `offline`，因此死掉的设备会被一直探测。

## 3. 方案

1. `RequestConfig` 增加 `logConnectFailure`（默认 true）。`runConnectStage` 按其取值
   选择 WARN 或 DEBUG 输出；三个建连调用点传入该开关。
2. `Discovery::probeDevices()`：跳过 `offline` 设备；探测请求设 `logConnectFailure = false`；
   失败时写一条调试日志。
3. `Discovery::cleanupDevices()`：离线超过 `kDeviceForgetMs`（30 分钟）的设备从表里删掉。
4. 测试：`agent/test/core/test_http.cpp` 新增用例，用日志 sink 断言开关生效，
   并确认默认配置仍会写告警。
5. 文档：`control-plane.md` 补一段探测日志与过期规则。

## 4. 边界与兼容

- `RequestConfig` 只加字段、默认值保持原行为，其它调用方不受影响。
- 设备表结构不变，`lan.devices` 输出不变；离线设备仍按原规则 7 分钟判定。
- 重新广播会让删掉的设备重新出现，不需要持久化。

## 5. 验证

- `agentxx_test http`（新增用例）。
- `agentxx_test boundaries`（用词与分层）。
- 构建 `windows_debug_build.bat`。

## 6. 风险

- 开关误用到需要告警的调用方：只让 `discovery.cpp` 使用。
- 删除设备记录的时机过短会丢设备：取 30 分钟，远大于 7 分钟离线判定与 60 秒广播周期。
