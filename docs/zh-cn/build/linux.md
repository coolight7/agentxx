# Linux 可执行程序/动态库 编译

- 系统环境: Linux
- C++ 标准: Requires C++26+.
- 编译器推荐: Linux/gcc 16.1. 此前使用 gcc 13.2 编译时，部分协程函数会导致编译器自身崩溃

---
- 有两种方式开始编译 
  - [自动编译脚本](#自动编译脚本); 自动处理了大部分操作
  - [手动编译](#手动编译); 手动控制 Boost、OpenSSL 等库的编译、版本、参数
---

## 自动编译脚本

- 执行构建脚本即可 (`agent/script/linux_debug_build.sh` / `linux_release_build.sh`)
- 脚本会自动准备全部编译环境与依赖库, 无需手动安装 apt 库，自动处理:
>
> 1. **环境前置检查**: `cmake` / `ninja` / `make` / `curl|wget` / `tar` / `python3`
>    与 C++26 编译器 (`g++>=14` 或 `clang++>=18`), 缺失时直接报错并给出安装命令。
> 2. **依赖自构建** (全部使用自己编译的库, 不用系统或 apt 安装库):
>    `Boost 1.92` (debug/release 两版) 与 `OpenSSL 4.0.1` 由源码自动编译到
>    `agent/third_party/boost-linux-build-{debug,release}/` 与
>    `agent/third_party/OpenSSL-linux-build/`; 已有产物自动复用。
>    `ragel` (hyperscan 代码生成器) 优先用系统已装版本, 缺失时下载源码自建。
>
- 相关环境变量 (可选):

| 变量 | 说明 |
| --- | --- |
| `AGENTXX_SKIP_AUTO_DEPS=1` | 跳过自动构建 (依赖目录缺失时直接报错) |
| `AGENTXX_DEPS_FORCE=1` | 忽略复用, 强制重建依赖 (ragel 除外, 它优先复用系统版) |
| `BOOST_ROOT` / `OPENSSL_ROOT_DIR` | 手动指定已安装路径, 优先于自动构建 |
| `AGENTXX_ENABLE_HYPERSCAN=OFF` | 关闭 hyperscan, 则不需要 ragel |
| `AGENTXX_BUILD_PARALLEL=N` | 并行任务数 (debug 默认 4, release 默认 CPU 核数) |
| `AGENTXX_ENABLE_MIMALLOC=ON` | 打开 mimalloc 内存分配器 (**默认 OFF**, 用系统 glibc 分配器; 长上下文常驻内存代价见 [benchmark/2026-09-26_88fee6e0-linux-windows.md](../design/benchmark/2026-09-26_88fee6e0-linux-windows.md) 第 10 节与 [benchmark/2026-09-28_c957b504-windows.md](../design/benchmark/2026-09-28_c957b504-windows.md) 第 12 节) |
| `AGENTXX_MIMALLOC_LINK=SHARED` | 动态链接 mimalloc (`libmimalloc.so`), 默认 `STATIC` 静态并入产物 |

## 手动编译

- 准备编译环境，使用 apt 等工具安装: `cmake`、`ninja-build`、`make`、`curl|wget`、
  `tar`、`python3`、可选 `ccache` /
  `ragel` (hyperscan 需要), 例如:
```sh
sudo apt-get install -y cmake ninja-build ccache zip ragel \
    libtool autoconf automake make bzip2 xz-utils unzip curl wget
```
- `g++>=14` (或 `clang++>=18`) 建议安装 GCC 16.1

### 编译 Boost 1.92

- 安装可以通过系统包管理器直接安装，但需要注意版本，推荐和本项目的开发版本一致 `1.92`
- 自行编译:
```sh
# https://github.com/boostorg/boost/releases/
# 下载 release/boost-xxx-cmake.tar.gz 解压到 agent/third_party/boost/
cd boost/
./bootstrap.sh

# 创建 third_party/boost-linux-build-debug 和 third_party/boost-linux-build-release 目录
boost_source_dir=$PWD

boost_install_debug_dir="${boost_source_dir}/../boost-linux-build-debug/"
mkdir -p "$boost_install_debug_dir"
boost_install_debug_dir=$(cd "$boost_install_debug_dir" && pwd)

boost_install_release_dir="${boost_source_dir}/../boost-linux-build-release/"
mkdir -p "$boost_install_release_dir"
boost_install_release_dir=$(cd "$boost_install_release_dir" && pwd)

cd "$boost_source_dir"

export CXXFLAGS="-fPIC"
export CFLAGS="-fPIC"

./b2 install --layout=system --prefix="${boost_install_debug_dir}" cflags=-fPIC cxxflags=-fPIC link=static runtime-link=shared runtime-debugging=on address-model=64 variant=debug 

./b2 install --layout=system --prefix="${boost_install_release_dir}" cflags=-fPIC cxxflags=-fPIC link=static runtime-link=shared runtime-debugging=off address-model=64 variant=release

# 如果调整了一些参数想重新构建，可以先执行清理:
# ./b2 --clean-all
# rm -rf bin.v2
```
### 源码编译 openssl
- 编译
```sh
cd {项目根目录}/agent/third_party/
wget https://github.com/openssl/openssl/releases/download/openssl-4.0.1/openssl-4.0.1.tar.gz
tar -xzvf openssl-4.0.1.tar.gz
cd openssl-4.0.1

openssl_source_dir=$PWD
openssl_build_dir="$openssl_source_dir/../OpenSSL-linux-build"
mkdir -p "$openssl_build_dir"
openssl_build_dir=$(cd "$openssl_build_dir" && pwd)

cd "$openssl_source_dir"

./Configure no-shared --pic --prefix="$openssl_build_dir" --openssldir="$openssl_build_dir" '-Wl,-rpath,$(LIBRPATH)'
make
make install
```
### agentxx 编译
- 启动编译 agentxx，会自动下载其他依赖库，编译成功后自动运行 命令行 client:
```sh
cd {项目根目录}
./agent/script/linux_debug_build.sh
./agent/build/linux-debug/exec/agentxx_cli
```
- - release 编译可以运行:
```sh
cd {项目根目录}
./agent/script/linux_release_build.sh
./agent/build/linux-release/exec/agentxx_cli
```

## 编译结果

- 可执行文件: `agent/build/{platform}-{mode}/exec/agentxx_cli` / `agentxx_test` / `agentxx_benchmark`
- 插件动态库 (独立动态库模式): `agent/build/{platform}-{mode}/exec/plugins/<插件名>/` (含 `plugin.yaml` 清单时按目录分派)
- 共享库 (FFI): `agent/build/{platform}-{mode}/lib/libagentxx_shared.so` (导出 C 符号见 `agent/lib/ffi_symbols.map`)
- 运行期动态库搜索路径: 上述可执行文件与共享库都写入 `$ORIGIN` (RUNPATH), 即
  **优先从产物自身所在目录** 搜索动态库依赖, 之后才查 `LD_LIBRARY_PATH`/系统目录。
  因此 release 分发把 `libstdc++.so.6` / `libgcc_s.so.1` 复制到 exec 目录后, 目标
  机器上更旧的系统 `libstdc++` 不会被优先加载 (避免 `GLIBCXX_3.4.xx not found`)。
  该路径由 `agent/cmake/agentxx_runtime_search_path.cmake` 在构建/安装期写入
  (可执行文件与 `libagentxx.so` 为 `$ORIGIN`, `exec/plugins/<插件名>/*.so` 为
  `$ORIGIN:$ORIGIN/../..` 以回查 exec)

## 内存分配器 (mimalloc)

默认使用系统分配器 (glibc), 可选 [mimalloc](https://github.com/microsoft/mimalloc) 接管
最终程序的 `malloc/free/new/delete` (源码为 `agent/third_party/mimalloc` 子模块), 可用开关:

| cmake 参数 | 默认 | 说明 |
| --- | --- | --- |
| `-DAGENTXX_ENABLE_MIMALLOC=ON` | OFF | 打开后由 mimalloc 接管, 同时构建 mimalloc 库; **默认保持关闭**, 原因是长上下文负载下常驻内存明显更高 (见 [benchmark/2026-09-26_88fee6e0-linux-windows.md](../design/benchmark/2026-09-26_88fee6e0-linux-windows.md) 第 10 节与 [benchmark/2026-09-28_c957b504-windows.md](../design/benchmark/2026-09-28_c957b504-windows.md) 第 12 节) |
| `-DAGENTXX_MIMALLOC_LINK=STATIC` | STATIC | 分配器静态并入 `agentxx_cli`/`agentxx_test`/`agentxx_benchmark` (无额外运行库依赖) |
| `-DAGENTXX_MIMALLOC_LINK=SHARED` | | 链接 `libmimalloc.so.3`, 由 `install` 一并装到 `exec/` (与产物同目录, 随产物分发) |

- 生效范围只有最终程序; `libagentxx.so` (FFI/嵌入) 与 `exec/plugins/*.so` 插件动态库
  自身不链接分配器, 跟随主程序进程 (静态链接时插件 `.so` 经符号覆盖同样走 mimalloc)
- 非 Release 构建默认开启 sanitizer (ASan 需独占 `malloc`), 此时顶层会**自动关闭**
  mimalloc; 需要在 Debug 下验证 mimalloc 时用 `-DAGENTXX_ENABLE_SANITIZER=OFF`
- 关闭透明大页 (`-DMI_ALLOW_THP=OFF`, 上游默认 FULL): THP 下 mimalloc 按 2 MB 大页
  保留内存, 实测同场景 RSS 约翻倍; 需要 THP 换 TLB 性能时用环境变量
  `MIMALLOC_ALLOW_THP=1` 运行时打开
- 常驻内存与 CPU 的实测对比见 [benchmark/2026-09-26_88fee6e0-linux-windows.md 第 9 节](../design/benchmark/2026-09-26_88fee6e0-linux-windows.md)

## Debug 构建加速

Debug 构建脚本 (`script/linux_debug_build.sh`) 默认已启用以下加速手段，可直接使用:

| 手段 | 说明 |
| --- | --- |
| ccache | 缓存编译结果，增量/重复/切分支构建大幅提速。未安装时自动跳过 (`apt-get install ccache`)。缓存目录默认 `~/.cache/ccache-agentxx`，可用环境变量 `CCACHE_DIR` / `CCACHE_MAXSIZE` (默认 3G) 覆盖 |
| 快速链接器 | 自动检测并使用 mold (>25x 于默认 bfd，大体积二进制链接尤其明显)，其次 gold；均无则用默认。可用 `-DAGENTXX_LINKER=mold\|gold\|bfd` 强制指定 |
| PCH | 预编译稳定第三方头 (std/fmt/asio/boost.exception 等)，项目自身头不参与，改动项目头不会触发全量重编。可用 `-DAGENTXX_ENABLE_PCH=OFF` 关闭 |
| 并行度 | 并行任务数默认取 CPU 核数 (原为 4)，可用环境变量 `AGENTXX_BUILD_PARALLEL` 覆盖，例如内存不足/编译器 ICE 时: `AGENTXX_BUILD_PARALLEL=4 ./script/linux_debug_build.sh` |
| 源码单次编译 | GCC/Clang 下 lib 的 62 个源文件经 OBJECT 库只编译一次，动态/静态库复用同一批 .o (原为编译两次)，编译时间近乎减半 |

### 更快的可选配置

默认 Debug 构建开启 sanitizer 插桩 (ASan + UBSan + 插件框架定向探针) 与调试符号 (`-g`)。若日常迭代不需要插桩/断点符号，可通过 cmake 选项显著加快编译与链接 (产物缩小 3 倍左右):

```sh
cmake -B build/linux-debug -S agent \
    -DAGENTXX_ENABLE_SANITIZER=OFF \   # 关闭 ASan + UBSan + 插件框架探针
    ...其余参数与 linux_debug_build.sh 一致
```

- `AGENTXX_ENABLE_SANITIZER=OFF`: 去掉 `-fsanitize=address` / `-fsanitize=undefined` (含插件框架定向探针)，编译与链接均显著加快 (仍保留 `-fno-omit-frame-pointer` 便于调试/性能分析)。MSVC 下该开关只对应 `/fsanitize=address` (UBSan 无实现)。插桩与定向探针只在非 Release 配置生效，Release 构建不含 sanitizer 参数
- `AGENTXX_ENABLE_LTO=OFF`: Release 构建关闭 LTO (`-flto`)，链接更快、产物更易调试 (默认 ON)
- hyperscan 的 fat runtime (运行期多微架构分发) 固定关闭，改用编译期基线 ISA (x86_64 → `x86-64-v2`，x86 → `core2`，按目标架构自动选择)，从而 hyperscan 一同参与 LTO 并保持对多种 CPU 的兼容
- 三库 (`cxx_utilxx_base` / `cxx_utilxx` / `cxx_pluginxx`) 动态库同样只导出显式标注的 API，详见 [Windows 编译](windows.md) 的"符号导出"小节
- 建议日常开发全开 OFF，提交前/定位疑难问题时再开回 ON 全量构建验证一次

## 常见错误
- [FAQ 更多问题](FAQ.md)

### linux 上运行到 网络相关的代码会卡很久?
- 可能是 asio 版本问题，在某些 Boost 版本(如 1.91)的asio可能在启用 io_uring 后有 bug，可以更换其他 Boost 版本。

### 边运行边重建
- `exec/` 目录里的可执行文件、动态库、插件、随包携带的 `libstdc++`/`libgcc_s` 都可能正被**运行中的** `agentxx_cli` 映射到内存。
- 构建时对这些文件做原地覆盖(cp / strip 打开文件后截断写入) 会让映射页在文件变短的瞬间失效, 运行中的进程读到这些页会直接 **SIGBUS 崩溃** (转储里表现为 `BUS_ADRERR`, 出错地址落在被覆盖的动态库上, 调用栈在 `ld.so` 的惰性符号解析路径)