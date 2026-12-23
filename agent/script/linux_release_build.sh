#!/bin/bash

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
src_dir="$script_dir/../"
build_dir="$script_dir/../build/linux-release"

# ===== 依赖库自构建 (Hermetic deps) =====
# 自动构建本项目所需的 Boost/OpenSSL (不依赖系统 apt 库):
#   - 优先使用用户/环境变量指定的已安装路径 (BOOST_ROOT / OPENSSL_ROOT_DIR)
#   - 否则若 third_party 下已有预构建目录则复用
#   - 否则用 third_party/boost、openssl-4.0.1 源码自行编译, 产物落到
#     third_party/boost-linux-build-release|OpenSSL-linux-build
# 跳过自动构建 (缺失时直接报错): AGENTXX_SKIP_AUTO_DEPS=1 ./linux_release_build.sh
source "$script_dir/deps/libbuild.sh"
source "$script_dir/deps/build_common.sh"
agxxdeps_src_dir="$src_dir/third_party"

if [[ "${AGENTXX_SKIP_AUTO_DEPS:-0}" != "1" ]]; then
    # 未显式指定 BOOST_ROOT 且本地无预构建产物时, 自动编译 Boost (release)
    if [[ -z "${BOOST_ROOT:-}" && ! -f "$src_dir/third_party/boost-linux-build-release/include/boost/version.hpp" ]]; then
        agxxdeps_ensure_boost "$src_dir/third_party/boost-linux-build-release" "release" "boost-linux-release" || exit 1
    fi
    # 未显式指定 OPENSSL_ROOT_DIR 且本地无预构建产物时, 自动编译 OpenSSL
    if [[ -z "${OPENSSL_ROOT_DIR:-}" && ! -f "$src_dir/third_party/OpenSSL-linux-build/include/openssl/opensslv.h" ]]; then
        agxxdeps_ensure_openssl "$src_dir/third_party/OpenSSL-linux-build" "openssl-linux" || exit 1
    fi
fi

# ===== ragel (hyperscan 语法生成器, 需要时自动构建) =====
# AGENTXX_ENABLE_HYPERSCAN 未显式设为 OFF 时默认 ON, 需 ragel;
# 自建产物目录优先加入 PATH (产物 > 系统), 自建失败自动回退系统已装 ragel
if [[ "${AGENTXX_ENABLE_HYPERSCAN:-ON}" != "OFF" && "${AGENTXX_SKIP_AUTO_DEPS:-0}" != "1" ]]; then
    if ! command -v ragel >/dev/null 2>&1; then
        # agxxdeps_ensure_ragel 把自建产物的 bin 目录写入 agxxdeps_ragel_bin
        # (使用系统 ragel 时为空); 非空就放到 PATH 最前面
        agxxdeps_ensure_ragel || { echo "[deps] ragel 准备失败, 如需继续请设置 AGENTXX_ENABLE_HYPERSCAN=OFF"; exit 1; }
        if [[ -n "${agxxdeps_ragel_bin:-}" && -d "$agxxdeps_ragel_bin" ]]; then
            export PATH="$agxxdeps_ragel_bin:$PATH"
        fi
        unset agxxdeps_ragel_bin
    fi
fi

# ===== 编译加速配置 (ccache; 缓存目录/大小可用环境变量覆盖) =====
agxx_build_setup_ccache "$src_dir"
# 内存不足/频繁编译器崩溃(ICE) 时调小: AGENTXX_BUILD_PARALLEL=4 ./linux_release_build.sh
AGENTXX_BUILD_PARALLEL="${AGENTXX_BUILD_PARALLEL:-$(nproc)}"
# libbuild.sh 使用同一并行数 (必须在 env check 之后定义, 依赖检查需快进)
agxxdeps_parallel="$AGENTXX_BUILD_PARALLEL"

if [[ -z "${BOOST_ROOT:-}" && -d "$src_dir/third_party/boost-linux-build-release/" ]]; then
    BOOST_ROOT=$(cd "$src_dir/third_party/boost-linux-build-release/" && pwd)
fi
if [[ -z "${OPENSSL_ROOT_DIR:-}" && -d "$src_dir/third_party/OpenSSL-linux-build/" ]]; then
    OPENSSL_ROOT_DIR=$(cd "$src_dir/third_party/OpenSSL-linux-build/" && pwd)
fi

# ===== 编译环境前置检查 (工具链/内存, 失败即清晰报错) =====
# 先于依赖下载/构建执行; 检查内容见 deps/build_common.sh 的 agxx_build_env_check
agxx_build_env_check linux "linux_release_build.sh"

# ===== 读取统一版本号 (agent/VERSION) =====
agxx_build_read_version "$src_dir"

# 内存分配器: mimalloc 默认关闭 (实测长上下文负载下常驻内存明显更高, 见
# docs/zh-cn/design/benchmark.md 第 10 节); 需要时 AGENTXX_ENABLE_MIMALLOC=ON
agxx_build_prepare_cmake_args "linux-release" \
    -DBOOST_ROOT="${BOOST_ROOT}" \
    -DOPENSSL_ROOT_DIR="${OPENSSL_ROOT_DIR}"
cmake -B "$build_dir" -S "$src_dir" "${agxx_build_cmake_args[@]}"

if [[ $? -ne 0 ]]; then
    echo "cmake config failed!"
    exit 1
fi

# [parallel] 并行编译会大幅增加内存占用，内存不够/经常编译器崩溃ICE 可以降低或指定为 1
echo "[build] parallel jobs: ${AGENTXX_BUILD_PARALLEL}"
cmake --build "$build_dir" --config Release --parallel "${AGENTXX_BUILD_PARALLEL}"

if [[ $? -ne 0 ]]; then
    echo "cmake build failed!"
    exit 1
fi

cmake --install "$build_dir" --config Release

if [[ $? -ne 0 ]]; then
    echo "cmake install failed!"
    exit 1
fi

# ===== 复制 C++/系统运行时到 exec (release 发布分发) =====
# - 目标: {build}/exec 与 agentxx 同目录携带 libstdc++/libgcc_s 等，
#   参考 client/CMakeLists.txt `install(... DESTINATION "${AGENTXX_EXEC_INSTALL_PREFIX}")`
#   的 exec 目录布局，解压即运行，无需目标机安装同版本 GCC。
# - 运行期加载: 产物已带 $ORIGIN (优先搜索自身所在目录, 见
#   agent/cmake/agentxx_runtime_search_path.cmake), 复制到同目录的运行库即
#   优先生效, 不会被目标机器上的旧版系统 libstdc++ 抢先命中
# - 跳过: AGENTXX_SKIP_BUNDLE_RUNTIME=1 ./linux_release_build.sh
if [[ "${AGENTXX_SKIP_BUNDLE_RUNTIME:-0}" != "1" ]]; then
    EXEC_DIR="$build_dir/exec"
    CXX_BIN="${CXX:-c++}"
    echo "[runtime] bundle C++ runtime libs -> $EXEC_DIR (CXX_BIN=$CXX_BIN)"
    # 1) 主产物 libstdc++/libgcc_s (经编译器自报路径拷贝, 不依赖 ldd 输出格式)
    for _lib in libstdc++.so.6 libgcc_s.so.1; do
        _p=""
        if command -v "$CXX_BIN" >/dev/null 2>&1; then
            _p=$("$CXX_BIN" -print-file-name="$_lib" 2>/dev/null)
        fi
        if [[ "$_p" == /* && -f "$_p" ]]; then
            cp -L -v "$_p" "$EXEC_DIR/" || {
                echo "ERROR: 复制 C++ 运行时失败: $_p"
                exit 1
            }
        fi
        unset _p
    done
    unset _lib
    # 2) 反查 exec 下全部产物的真实动态依赖 (ldd), 将解析到绝对路径的
    #    非系统库按需补拷 (不预设列表: 避免拷贝 libatomic/libgomp 等
    #    x86_64 上根本用不到的库)。agentxx/agentxx_test 等 ldd 可见,
    #    运行期 dlopen 的 plugins/*.so 则逐个单独扫描。
    if command -v ldd >/dev/null 2>&1; then
        while IFS= read -r _f; do
            [[ -f "$_f" ]] || continue
            echo "[runtime] scan deps of: $_f"
            while IFS= read -r _line; do
                case "$_line" in
                    *' => '/*) ;;
                    *) continue ;;
                esac
                _src=$(echo "$_line" | sed -n 's/.*=> \([^ ]*\) .*/\1/p')
                _name=$(basename "$_src")
                # 跳过: 标准库/系统自带的 (libc/libm/libdl/ld-linux/libpthread/librt/libmvec...)
                case "$_name" in
                    libstdc++.so*|libgcc_s.so*|libc.so*|libm.so*|libdl.so*|ld-linux*|libpthread.so*|librt.so*|libmvec.so*|libresolv.so*|libutil.so*|libcrypt.so*) continue ;;
                esac
                if [[ ! -f "$EXEC_DIR/$_name" ]]; then
                    if [[ "$_src" == /* && -f "$_src" ]]; then
                        echo "[runtime] extra dep: $_name <- $_src"
                        cp -L -v "$_src" "$EXEC_DIR/" || {
                            echo "ERROR: 复制额外依赖失败: $_src"
                            exit 1
                        }
                    else
                        echo "WARNING: no absolute path for dep $_name of $_f (may need manual copy)"
                    fi
                fi
                unset _src _name
            done < <(ldd "$_f" 2>/dev/null)
            unset _line
        done < <(find "$EXEC_DIR" -type f \( -name "agentxx" -o -name "agentxx_*" -o -name "lib*.so*" \) ! -name "*.a" 2>/dev/null | sort -u)
        unset _f
    fi
    echo "[runtime] exec libs:"
    ls -lh "$EXEC_DIR/"*.so* 2>/dev/null || true
fi

strip --strip-all "$build_dir/exec/agentxx"
strip --strip-all "$build_dir/exec/agentxx_benchmark"
strip --strip-unneeded "$build_dir/exec/libagentxx.so"
find "$build_dir/exec/" -type f -name "*.so*" -exec strip --strip-unneeded {} \;

# ===== 归档发布包 (AGENTXX_PACKAGE_RELEASE=1 时自动执行) =====
if [[ "${AGENTXX_PACKAGE_RELEASE:-0}" == "1" && -n "$AGENTXX_VERSION" ]]; then
    dist_dir="$src_dir/build/dist"
    mkdir -p "$dist_dir"
    pkg_file="$dist_dir/agentxx-v${AGENTXX_VERSION}-linux-x86_64.tar.gz"
    echo "[package] Packing release archive -> $pkg_file"
    tar -czf "$pkg_file" -C "$build_dir/exec" .
    echo "[package] Done: $pkg_file"
fi