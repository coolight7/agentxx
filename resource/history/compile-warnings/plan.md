# 编译警告清理 (agentxx + cxx_*)

## 目标

`windows_debug_build.bat` (MSVC /W4 / Debug, ASan) 与 `windows_release_build.bat`
(MSVC /W4 / Release, LTO) 完整重编后, **本项目自己的代码**与**自研基础库**不再产生
编译警告。

范围:

- `agent/lib`、`agent/client`、`agent/test`、`agent/plugins`(内置插件)、`agent/ffi`
- `agent/third_party/cxx_utilxx_base`、`cxx_utilxx`、`cxx_pluginxx`、`cxx_pluginxx_ui`
- **不动**其它第三方依赖 (fmt / FTXUI / NeoGraph / codegraph-cpp / hyperscan /
  quickjs / simdjson / yaml-cpp / uchardet / cmark-gfm / curl / zlib / iconv /
  glob / html2md / MarkdownFTXUI / Boost / OpenSSL)

## 现状调查

`/W4` 已开启 (`agent/CMakeLists.txt` 的 `_AGENTXX_MSVC_*_FLAGS`), 之前没有人清理过,
所以警告数量大 (完整重编 debug: 报告 1095 条, 去重后 197 处)。按警告号分类:

| 警告 | 去重处数 | 来源 | 处理方向 |
|---|---|---|---|
| C4251 / C4275 | 60 + 5 | cxx_* 公开头: 导出类带 `std::string`/互斥量/容器成员, 或基类是非导出类型 | 在这些库的导出头里局部关闭该提示 (库与使用方始终同一编译器 + 同一 CRT) |
| C4100 | 59 | 默认虚实现 / 回调 / 空实现里未引用的形参 | 不引用就不具名 (`/*param*/`), 局部冗余形参直接删除 |
| C4834 | 23 | 测试里 `co_await ...sendClose()` 丢弃 `[[nodiscard]]` 返回值 | 显式 `(void)`, 需要看结果的改成断言 |
| C4456 / C4457 / C4458 | 17 + 1 + 7 | 内层变量遮蔽外层同名变量 / 形参 / 类成员 | 按用途改名 |
| C4996 | 7 | `std::getenv` (MSVC 安全告警) 与 OpenSSL 4.0 的 `SSL_set1_host` | 改用 `utilxx_base::getEnv`; SSL 改 `X509_VERIFY_PARAM_set1_host` |
| C4005 | 6 | codegraph 自建的 `XX_LOG*` 宏与 utilxx_base 重名; 测试里 `NOMINMAX` 重复定义 | `#undef` 后再定义 (保留按实例日志) / `#ifndef` 保护 |
| C4505 | 6 | 示例插件里的 `*GuardLogger` 与测试辅助函数没人用 | 删除 |
| C4702 | 5 | `catchError<bool>` 里 `rethrow_exception` 后的 `return true`; 循环里第一轮必返回 | 改用 `catchError<>` (void 版) / 去掉循环 |
| C4129 | 2 | 测试插件里字符串写成了 `{"{\json\:"}` | 写成正确的转义 `{"json":` |
| C4189 | 2 | 取到就没再用过的局部变量 | 删除 |
| C4245 | 1 | `OBJID_CLIENT`(LONG) 传给要求 DWORD 的形参 | 显式 `static_cast` |

release 侧另有 C4701 (未初始化), 首次收集时出现在 `third_party/uchardet`
(不改该依赖), 需要在完整 release 清单出来后复核本项目代码是否也有。

## 方案

1. **cxx_* 的 C4251/C4275**: 在三个 `export.h` 里各加一对宏
   `XXX_DLL_IFACE_WARN_PUSH` / `_POP` (MSVC 下 `#pragma warning(push)` +
   `disable : 4251 4275`), 在声明这类类的头文件里局部包住声明。理由:
   这些库的导出类本来就带标准库成员, 库与使用方是同编译器 + 同 CRT 构建,
   成员布局一致; 用 `#pragma` 包在**头文件**里, 外部使用方 /W4 也不会再看到。
2. 其余全部在代码处按上表逐个修, 不新增 `/wd` 开关 (不把新问题藏起来)。
3. 修完重编两个配置做验证, 用同一份脚本统计 (见下面"验证")。

## 边界

- 不改第三方依赖; 不引入新的构建设置开关; 不改变任何运行时行为
  (除 C4129 那一处字符串写错、语义本来就是 `{"json":` 的修正)。
- `agent/third_party/cxx_*` 属本项目自研库, 允许修改; 其它 third_party 不动。

## 验证

1. Debug 完整重编 (`clean` 内层构建目录后跑 `windows_debug_build.bat`), 日志过滤
   `warning C`, 期望 0 条 (本项目与 cxx_* 范围内)。
2. Release 完整重编同上。
3. `agentxx_test` 跑一遍主要模块 (`--log-level warn`), 确认改动没有破坏行为。
