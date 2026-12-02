# 计划

## 一、约定与版本

| 项 | 现在 | 改动 |
|---|---|---|
| 新增能力 | 只加 op 名 | 加导出函数符号 + 同名 op |
| 符号入参 | 结构体 (仅客户端插件界面一组) | 新增的能力一律结构体入参 |
| API 版本 | `AGENTXX_FFI_API_VERSION` = 5 | 6 (导出面 24 → 27) |

导出符号数与 `ffi_symbols.map` 白名单必须一致; 文档里的数字同步改。

## 二、新增符号

三个入口都走"提交 + `EVT_RESULT`"模型: 返回 `reqId`, 结果经事件回来。

| 符号 | op | 结构体 |
|---|---|---|
| `agentxx_ffi_cli_exec` | `cli.exec` | `AgentxxFFICliRequest` |
| `agentxx_ffi_input_send` | `input.send` | `AgentxxFFIInputSend` |
| `agentxx_ffi_host_tool_respond` | `hosttool.respond` | `AgentxxFFIHostToolResult` |

字段:

```c
AgentxxFFICliRequest      { struct_size, cmd, args_json, session_id, timeout_ms }
AgentxxFFIInputSend       { struct_size, text, model, delivery, attachments_json, timeout_ms }
AgentxxFFIHostToolResult  { struct_size, call_id, ok, result_json, error, timeout_ms }
```

- `timeout_ms`: `< 0` 按 op 默认值; `0` 不限; `> 0` 该毫秒数;
- 字符串成员用 `AgentxxStringView` (借用, 调用期间有效);
- `struct_size` 必须等于 `sizeof(结构体)` (以后追加字段时放宽为 `>=`)。

## 三、实现位置

1. `agent/lib/include/agentxx/ffi_api.h`: 结构体 + 声明 + 版本说明;
2. `agent/lib/src/ffi/ffi_api.cpp`: 三个函数, 内部拼 op 请求 JSON 调
   `FfiAgentRuntime::call`, 与 `agentxx_ffi_call` 同一条路径;
3. `agent/lib/ffi_symbols.map`: 白名单加三个符号, 改文件头约定;
4. `agent/test/test_ffi_c_api.cpp`: 参数校验 (NULL / struct_size / 必填) + 正常提交;
5. `agent/benchmark/bench_resource.cpp`: 导出面自检的 dlsym 列表加三个;
6. `agent/ffi/dart/ffigen.yaml`: 函数与结构体白名单加三个 (有 dart 就重生成绑定);
7. 文档: `docs/zh-cn/design/ffi.md` (§1、§4.3、§4.4、§4.13)、`docs/en/design/ffi.md`、
   `AGENTS.md` §3.7;
8. 记录: 本目录 `work.md`。

## 四、验证

- 构建: `agent/script/windows_debug_build.bat`;
- 测试: `agentxx_test ffi_c_api boundaries`;
- 手工: 用 `cli.exec` 符号跑一次 `app.ping`/`session.list`, 与 op 结果比对;
- 导出面: `dumpbin /exports` 或基准自检确认三个新符号可见。
