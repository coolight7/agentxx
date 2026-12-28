# 常见问题

## 编译时编译器崩溃 GCC internal compiler error (ICE)
- GCC 自己崩溃了，直接重新编译就可以了
- 或是修改编译脚本，降低并行编译数量，有时可能是内存不足或内存硬件确实有问题导致的，多见于混用多种内存条时的兼容性问题
- 如果多次编译都不行，也可能是代码确实有问题，可以换到 windows 用 msvc 或Clang等其他编译器编译看看；也可以让AI检查一下崩溃时编译的文件

## AI 修改代码后可能运行仍无效果
- 有些 AI 编译时会直接指定 target 执行 make，但不 install，所以运行时用的可能还是老的可执行文件，可以手动执行 `agent/script/` 内的编译脚本后运行尝试

## Boost 编译静态库启用 fPIC:
- 添加 `cflags=-fPIC cxxflags=-fPIC` 即可
```sh
cd boost/

# 清理构建缓存
./b2 --clean-all
rm -rf bin.v2

./b2 cflags=-fPIC cxxflags=-fPIC {原本的参数}
```

## 新增依赖库时 cmake 使用 ExternalProject 还是 FetchContent
- 建议统一使用 `ExternalProject`，`FetchContent` 也能用，但两者执行时机不同：被 `FetchContent` 导入的库在 configure 阶段执行，它在库内用 `find_package` 找不到 `ExternalProject` 在 build 阶段才导入的库
- 统一使用`FetchContent`本项目尝试过，最开始由于`FetchContent`可以自动继承主项目的变量，觉得对跨平台和交叉编译方便，所以统一用它，但是它不支持非cmake项目，控制 install、build 细节也不足，因此最终统一使用 `ExternalProject`

## 增量编译失效

Windows 上同一个文件每次都重编，先查这三件事：

1. **vcpkg 用户级集成**：`vcpkg integrate install` 写的 `%LOCALAPPDATA%\vcpkg\vcpkg.user.props`
   / `.targets` 会按环境变量 `VCPkgLocalAppDataDisabled` / `VcpkgEnabled` 给每个工程补编译与
   链接参数。于是"构建脚本编的"与"终端或 IDE 直接 `cmake --build` 编的"命令行不同，MSVC
   FileTracker 判源文件过期，从依赖库开始全部重编。顶层 `agent/CMakeLists.txt` 现在会在
   `{build}/Directory.Build.props` 固定关闭 vcpkg，各入口命令行一致，不需要再手工切环境变量。
2. **`/FS` `/MP`**：命令行出现重复 `/FS` 时 VS18/MSVC 14.51 的 FileTracker 会失效，即子编译进程
   不写 per-file 跟踪记录，每次构建都全部重编。项目统一不使用这两个选项，因为参数经多层 CMake
   传递很容易重复叠加。也不要用 `/p:UseMultiToolTask=true` 代替：它会隐式带上 `/FS`。
3. **单个工程内的并行编译**：VS 生成器不会在同一个 `.vcxproj` 内并行编译，
   `cmake --build --parallel N` 只在工程之间并行。lib/test/client 的源文件经
   `agent/cmake/agentxx_split_sources.cmake` 拆成"每块 ≤ 8 个源文件"的多个 OBJECT 工程，
   开关是 `AGENTXX_MSVC_SPLIT_OBJECTS`，默认 ON，只对 MSVC 生效。实测 lib 全量重建
   861 s → 194 s，test 1510 s → 317 s。

另两个固定配置：`CMAKE_CXX_SCAN_FOR_MODULES=OFF`，即不用 C++20 模块，VS 生成器每次却会扫描
一遍，实测每次构建白花约 10 s；以及 MSVC 也启用 PCH，开关为 `AGENTXX_ENABLE_PCH`，只预编译
std / fmt / asio / boost.exception 头。

## 改了库头文件但测试/客户端行为没变

`agent/test` 与 `agent/client` 经 `find_package(agentxx_static)` 使用安装前缀
`{build}/agentxx-project-install/include` 里的头。只编内层
`agentxx_test_repo-...-build` / `agentxx_client_repo-...-build` 时，它们用的还是上一份头，
现象是"测试断言与源码对不上"，例如已删的兼容分支仍在生效。两种正确做法：

- 编**顶层**构建目录（会先刷新 lib 的 install 步骤）；
- 或先在内层 lib 构建目录编 `agentxx_static`，再 `cmake --install <lib-build> --config Debug`。

## 插件动态库没有更新

插件动态库不随顶层 ALL 构建产出，`plugins/` 是 lib 的子工程。改了插件源码或抬了插件 API
代次后，要对**内层 lib 构建目录**点名插件目标，否则 `exec/plugins` 里还是上一代库，运行时会报
"插件 API 版本过低"或加载被拒。用脚本编：

```bash
pwsh -NoProfile -File agent/script/build_plugins.ps1            # Windows 全部
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_math
agent/script/build_plugins.sh --list                            # Linux / macOS
```

同一构建目录只允许一个插件构建在跑，脚本用 `.build_plugins.lock` 记录 pid，
检测到另一个构建在跑时直接退出码 `3`，不再两个 MSBuild 在同一个工程上互等。

## 正在运行 agentxx_cli 和动态库占用
- 此时编译脚本在 windows 端是不能覆盖的，因为程序正在占用
- 而 linux 上虽然可以覆盖，但有可能会导致当前程序崩溃，出现段错误等问题
- Windows 末尾 copy `agentxx_cli` 失败不影响 `windows-debug` 内的程序与测试，不要为此结束正在运行的进程