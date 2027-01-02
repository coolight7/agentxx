# 编译警告清理 (agentxx + cxx_*)

## 基准

- 日期：2026-11-29
- 提交：`36576c41`
- 难度：B
- 分类：优化

- 状态: 已完成
- 目标: Debug / Release 完整重编时, 本项目代码与自研基础库 (cxx_utilxx_base /
  cxx_utilxx / cxx_pluginxx / cxx_pluginxx_ui) 不再产生编译警告
- 详细方案与现状调查: [plan.md](plan.md)
- 实施记录: [work.md](work.md)

## 结论

- Debug(ASan) 与 Release(LTO) 两条线上, 本项目代码与 `agent/third_party/cxx_*`
  四个自研库在 `/W4` 下已无警告: Debug clean 全量 exit=0 / 0 条, Debug 增量 0 条,
  Release clean 全量 exit=0 / 最后 6 条 (5 处) 已修, Release 增量复核 0 条。
  实测数据表见 [work.md](work.md) 的"验证数据"。
- 剩余警告全部在第三方依赖里 (quickjs / uchardet / codegraph-cpp 的 tree-sitter
  scanner), 按"其他依赖库不用动"的要求保留, 清单同见 work.md。
- 处理办法只有三类, 没有用全局 `/wd` 放宽警告:
  1. 真正的代码问题或有更合适 APIs 的地方改代码 (OpenSSL 4.0 的 `SSL_set1_host`
     → `X509_VERIFY_PARAM_set1_host`; `std::getenv` → `utilxx_base::getEnv`;
     benchmark 的 `_open` → `_sopen_s`; 路径拼接改 `pathToUtf8Generic`)。
  2. 无行为影响的写法清理: 不用的形参不具名 / 直接删掉, 同名遮蔽的局部变量改名,
     丢弃 `[[nodiscard]]` 的结果显式 `(void)`, 不可达的 `return` 删掉, 死函数删掉。
  3. 编译器看不到"这是外部约定"的地方就局部关: 三个 `export.h` 各一对
     `XXX_DLL_IFACE_WARN_PUSH/_POP` 宏包住导出类声明 (C4251/C4275),
     插件 kit 的 `invokeGraphNode` 与测试插件里的 `getenv` 各自局部 pragma。
- 与计划不一致的地方: 原计划里"`_CrtMemState` 在 Release 也不报错所以不用管"
  是错的 —— Release 下 CRT 宏是空的, 变量成了未引用 (C4101), 最终按
  `defined(_MSC_VER) && defined(_DEBUG)` 收掉; 插件 kit 的 C4702 是用局部 pragma
  解决的 (没走"测试侧换写法"的备选方案), 因为它确实是"节点实现可以只抛出"这个
  约定带来的误报。
- 注意: `cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx` 是子模块, 改动在各自仓库里
  尚未提交; `agent/test/plugin/test_plugin_broadcast.cpp` 里那处注释用词是既有问题
  (上一次提交留下), 跑测试时才暴露, 本次顺手改掉。
