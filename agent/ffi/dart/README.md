# agentxx_ffi_bindings

Dart FFI bindings for `libagentxx` C API (`agent/lib/include/agentxx/ffi_api.h`).

## Usage

```dart
import 'dart:ffi';
import 'package:agentxx_ffi_bindings/agentxx_ffi_bindings.dart';

void main() {
  final dylib = DynamicLibrary.open('libagentxx_shared.dll');
  final bindings = AgentxxFfiBindings(dylib);

  print('API Version: ${bindings.agentxx_ffi_api_version()}');
}
```

## 调用模型 (API v4)

所有业务操作都走一个入口: 提交 `{"op":..,"args":..}` 拿回 `requestId`, 结果经
`on_event` 的 `AGENTXX_FFI_EVENT_RESULT` (`{requestId, op, ok, result?|error?}`) 回来。
事件 payload 归回调所有: 结构体与正文是库分配的**一块**堆内存, 取完正文后用
`agentxx_ffi_free(payload)` 释放整块，`agentxx_ffi_string_free` 只用于出参式接口的字符串内容。
因为结构体也在那块内存上, 用 `NativeCallable.listener` 把回调延后到调用方 isolate 处理也不会悬垂。

高层封装见 `agent/example/ffi/dart`，包含提交 + `Future` 应答、取消令牌与事件流。

## Regenerating Bindings

To regenerate bindings after updating `ffi_api.h` (在仓库根执行):

```powershell
pwsh -NoProfile -File agent/script/gen_ffi_dart_bindings.ps1
# LLVM 不在系统默认目录或 PATH 里时显式给目录:
pwsh -NoProfile -File agent/script/gen_ffi_dart_bindings.ps1 -LlmPath D:/LLVM
```

说明:

- `ffigen.yaml` 不写死本机的 LLVM 路径，`boundaries` 规则 19 会检查；脚本按
  `-LlmPath` → 环境变量 `LLVM_PATH` → PATH 里的 `clang` 找到 LLVM 目录，写一份临时配置
  `ffigen.local.yaml`，内容为原配置加 `llvm-path`，再调 `dart run ffigen`，跑完删掉临时配置；
- 也可以自己复制 `ffigen.yaml` 加 `llvm-path` 后 `dart run ffigen --config ffigen.local.yaml`
  先在本目录跑 `dart pub get`；
- ffigen 19 从 `--config` 指定的文件读配置；旧版从 `pubspec.yaml` 的 `ffigen:` 段读, 不再使用；
- 生成物要随 `ffi_api.h` 的改动一起提交，规则 19 会比对导出符号与 `AGENTXX_FFI_API_VERSION`。
