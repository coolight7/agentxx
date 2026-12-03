# 实施记录

## 约定改动

| 项 | 改前 | 改后 |
|---|---|---|
| 新增能力 | 只加 op 名, 不加符号 | 加具名导出函数 (结构体入参) + 同名 op |
| 具名函数实现 | — | 结构体 → op 参数 JSON → `FfiAgentRuntime::call` (与 `agentxx_ffi_call` 同一条路径) |
| API 版本 | 5 | 6 |
| 导出面 | 24 | 27 |

`agentxx_ffi_get_capabilities` 的 `features` 增加 `typed_symbols`。

## 新增的三个符号

| 符号 | op | 结构体 | 文件 |
|---|---|---|---|
| `agentxx_ffi_cli_exec` | `cli.exec` | `AgentxxFFICliRequest` | `ffi_api.h` / `ffi_api.cpp` |
| `agentxx_ffi_input_send` | `input.send` | `AgentxxFFIInputSend` | 同上 |
| `agentxx_ffi_host_tool_respond` | `hosttool.respond` | `AgentxxFFIHostToolResult` | 同上 |

共同约定: `struct_size` 必须等于 `sizeof(结构体)`; 字符串成员是 `AgentxxStringView`;
`timeout_ms < 0` 用 op 默认值, `0` 不限, `> 0` 该毫秒数; 同步参数错误返回
`AGENTXX_FFI_ERR_INVALID` / `_JSON` 且不发应答。

`cli.exec` 的参数结构: 外层 `{cmd, args, sessionId?}` —— 命令自己的参数在 `args` 里,
与 `opCliExec` 的读法一致 (`sessionId` 必须在外层)。

## 改动的文件

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/ffi_api.h` | 版本 5 → 6 与变更说明; 三个结构体与声明; 调用模型注释改为"两种等价入口"; 客户端插件界面那组"只加 op 名"的说明改掉 |
| `agent/lib/src/ffi/ffi_api.cpp` | `submitOp` / `svText` 两个辅助函数 (放在 `AgentxxFFIAgent` 定义之后的 `extern "C++"` 里, 避免 MSVC C4190); 三个导出函数; `features` 加 `typed_symbols` |
| `agent/lib/src/ffi/ffi_runtime.cpp` | 同一份 `features` 清单加 `typed_symbols` |
| `agent/lib/ffi_symbols.map` | 白名单 24 → 27; 文件头约定改写 |
| `agent/test/test_ffi_c_api.cpp` | `FfiTestClient` 抽出 `parseReply` / `waitFor` / `cliExec` / `inputSend` / `hostToolRespond`; 新增 21 项断言 (参数校验 + 正常提交 + 与 op 结果一致) |
| `agent/benchmark/bench_resource.cpp` | 导出面自检的 dlsym 列表加三个新符号, 注释里的符号数改为"白名单里的符号" |
| `agent/ffi/dart/ffigen.yaml` | 函数与结构体白名单加三项; 运行命令补 `--config ffigen.yaml` |
| `agent/ffi/dart/lib/agentxx_ffi_bindings.dart` | 重新生成 (`dart pub get` + `dart run ffigen --config ffigen.yaml`) |
| `docs/zh-cn/design/ffi.md` | §1 两条目标改写; §4.3 符号清单 27 与版本历史; §4.4 加"具名入口 ↔ op"对照表; §4.13 的理由改成"结构体入参" |
| `docs/en/design/ffi.md` | 对应章节同步 |
| `AGENTS.md` | §3.7 改为"每个能力 = 具名导出函数 + 同名 op", 27 个符号 |

## 验证

```bash
agent/script/windows_debug_build.bat          # 两次: 第一次报 C2027 (辅助函数在结构体定义之前), 调整后通过
agent/build/windows-debug/exec/agentxx_test.exe --log-level warn ffi_c_api boundaries
```

- `ffi_c_api`: 521 项通过 (原 500, 新增 21)
- `boundaries`: 22 项通过 (用词检查全仓库清零)
- `llvm-readobj --coff-exports libagentxxd.dll`: 恰好 27 个 `agentxx_ffi_*` 符号,
  含 `agentxx_ffi_cli_exec` / `agentxx_ffi_input_send` / `agentxx_ffi_host_tool_respond`
- `dart run ffigen --config ffigen.yaml`: 绑定里出现三个新函数与三个结构体

## 注意

- 辅助函数不能放在 `extern "C"` 里: `svText` 返回 `std::string` 会触发 MSVC C4190;
  现在放在 `AgentxxFFIAgent` 定义之后的 `extern "C++"` 块中;
- `dart run ffigen` 必须带 `--config ffigen.yaml`, 不带会报
  "Couldn't find an entry for 'ffigen' in pubspec.yaml"。

## 第二轮: 去掉具名入口的 JSON 往返

用户指出: 三个具名函数最后都调 `FfiAgentRuntime::call(requestJson, ...)`, 那里会把参数拼成
信封 dump 成文本再 parse, 等于多一层 JSON 转换。改法:

| 改动 | 说明 |
|---|---|
| `FfiAgentRuntime::call` | 只负责解析信封, 然后走 `submitPrepared` |
| `FfiAgentRuntime::submitArgs` | 参数已解析: 不 dump 不 parse (`cli.exec` 用) |
| `FfiAgentRuntime::submitBody` | 自带执行体: 完全不走 JSON (`input.send` / `hosttool.respond` 用) |
| `agent::buildUserInput` | 从已分开的字段组装 `WireUserInput`; `parseUserInputJsonValue` 也改成先取字段再调它 —— 校验只有一份 |
| `ffi::emitUserInput` / `emitHostToolResult` | op 与具名入口共用的投递函数 |

结果: `input.send` 与 `hosttool.respond` 一个 JSON 对象都不构 (附件数组文本仍需解析,
因为它本身是可变形状); `cli.exec` 只构一次命令参数对象。

回归陷阱 (已经踩过):

- `parseAttachments` 一开始把所有错误都报成 `AGENTXX_FFI_ERR_JSON`, 而附件"不是数组"
  应当报 `AGENTXX_FFI_ERR_INVALID` (与 op 一致); 测试第 969 行因此失败, 已改;
- 投递函数定义在 `ffi_ops.cpp` 的匿名命名空间里会与头文件声明构成二义 (C2668),
  已移到名字空间外、`opsDefinition` 之前。

验证: `windows_debug_build.bat` exit 0; `ffi_c_api` 521 项、`boundaries` 22 项全过。

## 第三轮: 其余 FFI 导出函数审计

用户要求检查除三个具名入口之外的全部导出函数 (共 27 个), 找出同类问题。逐条结论:

| 发现 | 处理 |
|---|---|
| 能力清单有**两份** (ffi_api.cpp 的 NULL 句柄分支与 `FfiAgentRuntime::getCapabilities`), 已经漏同步过一次 | 新增 `ffi::capabilitiesJson()` (ffi_ops.cpp) 作单一来源; 删掉 `getCapabilities()`; `features` 用常量表列一次 |
| `agentxx_ffi_strdup_n` 对 `data != NULL && size == 0` 会分配 1 字节并回非空指针, 与 NULL 视图两种结果 | 空视图统一归一为空输出, 不分配 |
| 客户端界面组入参不校验: 空 `id` / `name` / `keys` / `tool_call_id`、越界枚举、负尺寸、非法 `conn_state` 都静默当默认值 | 全部改回 `AGENTXX_FFI_ERR_INVALID`; `conn_state` 只认 `connecting` / `ready` / `reconnecting` / `stopped` (空 = `connecting`) |
| `dispatchAction` / `invokeCommand` 把非法 `args_json` / `value_json` 只写日志, 当空对象继续 | 改成返回错误码 (`ERR_JSON` 语法错 / `ERR_INVALID` 非对象), 仍然只解析一次; 旧 `bool` 返回值改为 `int32_t` + `handledOut` |
| `create` 失败一律 `ERR_CONFIG`, JSON 语法错也是 | **不改**: `agentxx_ffi_create` 返回指针, C 面没有错误码出口, 原因只经 `log`; 曾试过给 `create` 加 `int32_t* outCode`, 因为无消费者又撤掉 |
| `FfiClientPluginService::dispatchAction` 先 parse 再 `args.dump()` 交给管理器 | **不改**: 管理器签名是 `std::string argsJson`, 改签名会牵动 TUI 与插件测试; 只是一次 dump, 不是往返 |
| `invokeCommand` 的 parse → `parsed.dump()` | **不改**: 同上 (`postCommandInvocation` 收文本)。校验已就位, 非对象值不再被静默忽略 |
| `fillString` 对最大约 1 MiB 的快照多一次 memcpy | **不改**: C 契约要求 malloc 缓冲, 属固有成本 |
| `ffi_api.h` 里 `get_capabilities` 注释还写 `"apiVersion":4`, features 清单也缺 `typed_symbols` | 改成 `<AGENTXX_FFI_API_VERSION>` 并补齐 features |

验证: `windows_debug_build.bat` exit 0; `ffi_c_api` 552 项 (原 521, 新增客户端界面组 31 项)、
`boundaries` 22 项全过。

注: 其余 25 个 op 目前仍只有通用入口 (`agentxx_ffi_call`); 新增能力的约定是“具名符号 +
同名 op”, 旧 op 可按需分批补具名入口, 本次未动 (属新增能力而非缺陷)。
