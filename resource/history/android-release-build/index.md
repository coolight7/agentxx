# Android release 交叉编译 (NDK r29) 与体积数据

## 基准

- 日期：2026-11-30
- 提交：`cccd7308`
- 难度：C
- 分类：优化

## 目标

用 `agent/script/cross_android_release_build.sh` 在 Linux 上交叉编译 Android arm64-v8a
release 包, 把产物体积写回 `README.md` / `docs/en/README.md`。顺带验证上一轮新增的
自带 zstd 在 Android 交叉编译下可用。

## 结论

- 构建通过 (2026/11/30, 基线 commit `cccd7308`), 产物在
  `agent/build/android-release/arm64-v8a/exec/`。
- curl 的 `supported_features` 含 `zstd`、不含 HTTP/2; `libagentxx.so` 的 `NEEDED`
  只有 `libdl/libm/libc++_shared/libc`, zstd 静态链入、不新增运行时依赖。
- 体积 (MiB, llvm-strip 之后): `agentxx` 28.0M, `libagentxx.so` 23.3M,
  插件 13 个 (chatbot 6.6M / codegraph 38.3M / execute_command 2.0M /
  filesystem 2.7M / javascript_engine 1.9M / websearch 1.8M / rag_search 1.7M /
  string 1.9M / system_monitor 875K / planning 769K / system 507K /
  math 482K / llm_uncensored 381K), 运行时库 `libc++_shared.so` 1.3M。

## 过程中修的两个问题

### 1. zstd 在 Android 上编不过 (`qsort_r` 隐式声明)

- 现象: `lib/dictBuilder/cover.c` 报
  `call to undeclared function 'qsort_r'; ISO C99 and later do not support implicit function declarations`。
- 原因: zstd 的 `cover.c` 用 `_GNU_SOURCE` 判断"有没有 qsort_r", 它在 `__ANDROID__`
  下刻意不定义该宏 (注释写明 `NDK doesn't ship qsort_r()`); 而项目公共 C 参数
  (`_AGENTXX_C_FLAGS`) 统一带 `-D_GNU_SOURCE`, 这个定义绕过 zstd 自己的保护。
- 修法: `agent/CMakeLists.txt` 里只为 zstd 生成一份去掉 `-D_GNU_SOURCE` 的
  `CMAKE_C_FLAGS_{RELEASE,MINSIZEREL,RELWITHDEBINFO,DEBUG}` (仅 `XX_IS_ANDROID_D`),
  其余参数 (-O3 / LTO / 工具链) 原样保留, 让它走 `cover.c` 自带的 qsort 回退。

### 2. 客户端里多字节字符字面量 (`'•'`)

- 现象: `agent/client/src/io/tui/components/interrupt_view.cpp` 报
  `character too large for enclosing character literal type` (clang)。
- 原因: 用 `line.front() == '•'` 判断行首列表圆点, 但 `char` 字面量装不下 UTF-8
  三字节; MSVC/GCC 只是当多字符字面量处理, 实际永远匹配不上。
- 修法: 改成 `constexpr std::string_view kBullet = "•"` + `line.starts_with(kBullet)`,
  按 `kBullet.size()` 去掉前缀; 顺便把 `\r` 也归入前导空白。

## 环境注意 (不是代码问题)

- `third_party/glob` 的 `cmake/CPM.cmake` 会在配置期下载 CPM 与 `PackageProject.cmake`。
  GitHub 在本机 WSL 上偶发不可达 (第一次拉到 0 字节的 `CPM_0.35.1.cmake`,
  于是报 `Unknown CMake command "CPMAddPackage"`)。可用做法: 把上一次成功构建里的
  `glob_repo-build/cmake/CPM_0.35.1.cmake` 拷到目标构建目录后重跑, 或等网络恢复后
  删掉 `glob_repo-prefix` 重来。

## 验证

- Android: `cross_android_release_build.sh` 全流程 (configure → build → install →
  复制 `libc++_shared.so` → strip) 成功; 产物 `readelf -S` 无 `.symtab`。
- 改动同时影响本机编译: `interrupt_view.cpp` 在 WSL Linux (GCC 16.1, 客户端
  `agentxx` 目标) 与 Windows (MSVC 19.51, `agentxx_client_repo` 目标) 均重新编译并
  链接通过; Windows `exec/agentxx.exe` 24,126,976 字节 (23.0M), 与 README 原值一致。
