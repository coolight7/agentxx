# 平台/编译器宏统一 (XX_*_D 单一来源)

## 基准

- 日期：2026-11-29
- 提交：`a2d4d487`
- 难度：B
- 分类：重构

- 状态: 已完成
- 关联: [plan.md](plan.md) / [work.md](work.md)

## 目标

1. 平台/编译器/架构的判定只有一份: `cxx_utilxx_base/cmake/xx_platform_macros.cmake`。
   `cxx_utilxx` / `cxx_pluginxx` / `cxx_pluginxx_ui` / agentxx / plugins 都从这里取,
   不再各自维护一份推导逻辑。
2. 代码里一律用 `XX_IS_*_D`, 不再直接写 `_WIN32` / `_MSC_VER` / `__linux__` /
   `__APPLE__` / `__ANDROID__` / `__GNUC__` / `__clang__` / `__MINGW32__` / `_M_*`。
3. 例外 (必须保持"只有头文件就能用", 不能依赖 CMake 定义): 导出给外部的 C ABI 接口
   —— `agentxx/ffi_api.h`、`agentxx/plugin/api/**`、`pluginxx/api/**` —— 以及它们
   引用的头文件。这几处继续用编译器内置宏。

## 结论

- 能统一, 而且只需要改"查找那一份脚本"的几行: 四份脚本内容本来就一样, agentxx 顶层
  那份也是同一套判定。现在只留 `cxx_utilxx_base` 里的一份, 其他项目按
  "`CXX_UTILXX_BASE_PLATFORM_MACROS` (调用方传 / find_package 给) → 同仓并列的
  `../cxx_utilxx_base/cmake/...`" 查找后 include, 都找不到才报错 (不退回本地复制)。
- 顺带解决两件事: ① `agent/lib` 与 `agent/plugins` 作为独立/嵌套工程时原本拿不到
  判定脚本, 现在自己 include (独立构建 plugins 目录时不会再"全部平台都判 false");
  ② 手抄的 11 行 `XX_IS_xxx=${XX_IS_xxx}` 编译定义列表删掉了, 统一用
  `XX_PLATFORM_COMPILE_DEFINITIONS`, 以后加宏只改脚本一处。
- 新增架构判定 (`XX_IS_X86_64_D` 等 6 个), `cxx_pluginxx` 上报架构名时不再用
  `_M_X64` / `__aarch64__` 一类内置宏。
- 代码侧替换约 45 处; 例外按上面的 C ABI 清单保留, 并新增 `boundaries` 规则 17
  ("平台宏") 扫 `#if` 指令行拦回退 (已验证能拦住故意写的 `#if defined(_WIN32)`)。
- 与本任务无关但必须处理的现状: 期间 `cxx_pluginxx` 子模块被合到上游 main,
  `PluginxxHostVtable` 前面新增 `struct_size` / `version` 表头 (破坏性 ABI 变化),
  本仓 8 处 vtable 初始化与一份 C 静态断言随之更新, 否则整棵树编译不过。
- 验证: Debug (ASan) 与 Release (LTO) 均 exit=0, 本项目代码 0 warning/0 error;
  release 全量测试 148 模块 / 44370 条断言全过, debug 全量除 `ffi_c_api` 的
  既有抖动 (单跑全过) 外全过。
- 还留一份重复: `cmake/xx_rpath.cmake` 四个库各一份 (内容相同)。本次按"只统一
  平台宏"的范围未动; 需要的话可以用同一套查找方式收敛, 工作量与本步相当。
