# 实施记录

## 进度

- [x] 第一步：`RequestConfig` 增加 `logConnectFailure`，`runConnectStage` 按开关输出
- [x] 第二步：`Discovery::probeDevices()` 跳过离线设备、静默探测
- [x] 第三步：`Discovery::cleanupDevices()` 删除长期没有联系的设备
- [x] 第四步：新增 `http` 测试用例
- [x] 第五步：文档补充
- [x] 第六步：两个 agentxx 实例的现场验证（探测失败不再写告警、判离线后停止探测）

## 第一步：`RequestConfig::logConnectFailure`

- `agent/third_party/cxx_utilxx/include/utilxx/http_client.h`：加字段与说明。
- `agent/third_party/cxx_utilxx/src/http_client.cpp`：`runConnectStage` 加参数，
  false 时把建连失败写到调试级别；三个调用点传 `config.logConnectFailure`。

## 第二步：探测不再刷告警

- `agent/lib/src/control/discovery.cpp`：`probeDevices()` 跳过 `offline` 设备，
  请求配置 `logConnectFailure = false`，失败写一条调试日志。

## 第三步：过期设备从表里删掉

- `agent/lib/include/agentxx/control/constants.h`：新增 `kDeviceForgetMs`（30 分钟）。
- `agent/lib/src/control/discovery.cpp`：`cleanupDevices()` 到点删除记录。

## 第四步：测试

- `agent/test/core/test_http.cpp`：`test_http_client_connect_failure_log()`，
  用日志 sink 断言：`logConnectFailure = false` 时不出现 `[http] connect`，
  默认配置下仍然出现。
- 结果：`agentxx_test --log-level warn http` 通过 401 条；`boundaries` 通过 22 条；
  `control_identity` / `control_info` / `control_uri` / `control_mcp` / `config_keys` /
  `network_timeout` / `websocket` / `remote_agent` / `mcp` / `acp` / `a2a` / `update_check`
  全部通过，合计约 2545 条断言、0 失败。

## 第五步：文档

- `docs/zh-cn/design/control-plane.md`：补探测与过期说明（英文版没有对应分册）。

## 第六步：现场验证

两个 `agentxx server` 实例（端口 7411 / 7412），B 观测方带
`AGENTXX_LOG_MODULES=http_client=warn`（只保留告警及以上）：

- B 发现 A：`ax-... -> 198.18.0.1:7411`；
- `taskkill` 杀掉 A 后，B 每 30 秒探测一次并失败，
  日志里出现 `[control] probe 198.18.0.1:7411 failed: connect failed after 2038 ms
  (stage=connect ...): 由于目标计算机积极拒绝，无法连接。 [system:10061]`，
  与用户看到的 2 秒级失败完全一致；
- 同一时段 `[http] connect` 条数为 0：这条日志已经是调试级别，不再进告警；
- 连续 11 分钟计数：t+1m 到 t+8m 每 2 条/分钟，t+8m 之后保持 16 条不再增长，
  说明 7 分钟判离线后停止探测。

## 遗留事项

- 本机注册目录里已退出实例的 `ax-*.json` 仍要等命令行调用时才清理（本次没有改）。
- 验证时发现本机构建目录里 `cxx_pluginxx_ui` 的库与 `libagentxx` 目标文件来自不同版本
  （构建过程中子模块被更新，安装头文件的时间戳早于目标文件，增量编译没有重编），
  表现为 `agentxx_test interrupt_ui` 的 ASan 越界；已删除 `agentxx_lib_repo-prefix` 重新编译，
  该模块恢复通过。
- `cxx_pluginxx_ui` 子模块工作区停在 `3fcfb55`（仓库锁定的是 `0f6c7e8`，会话期间被
  `git pull` 更新）。用这个版本编译后 `ui_items`、`tui_interrupt` 报 ASan 栈溢出，
  `client_plugins` 在 `pluginxx::ui::dumpBlockImpl` 报 heap-use-after-free；同一份代码用
  更新前的二进制（`windows-debug-output/agentxx_test.exe`，05:15）跑这三个模块全部通过。
  与本次改动无关，没有回退子模块。
