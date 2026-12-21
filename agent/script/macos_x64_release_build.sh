#!/bin/bash
set -euo pipefail
# macOS x86_64 (Intel) release 交叉编译 —— 在 Apple Silicon 上产出 x86_64 产物
#
# 本机就是 Intel 时请直接用 macos_release_build.sh (本脚本会转交给它)。
#
# 产出: {build}/exec 下 agentxx / libagentxx.dylib / 插件, 与 arm64 版同一套布局
#   - 目标架构经 CMAKE_TOOLCHAIN_FILE 传入, 顶层会把该变量转给嵌套 ExternalProject,
#     依赖库 (fmt/zstd/curl/sqlite/quickjs...) 因此也是 x86_64
#
# 依赖 (与 arm64 分开存放, 互不影响):
#   - Boost: third_party/boost-macos-build-release-x86_64 (只编用到的 6 个库)
#   - OpenSSL: third_party/OpenSSL-macos-build-x86_64 (darwin64-x86_64-cc)
#
# 用法:
#   ./macos_x64_release_build.sh
#   AGENTXX_SKIP_AUTO_DEPS=1 ./macos_x64_release_build.sh
#   AGENTXX_BUILD_PARALLEL=4 ./macos_x64_release_build.sh
script_dir=$(cd "$(dirname "$0")" && pwd)
src_dir="$script_dir/../"
build_dir="$script_dir/../build/macos-release-x86_64"
toolchain_file="$build_dir/macos-x86_64.toolchain.cmake"
third_party_dir="$src_dir/third_party"

# 本机已是 Intel: x86_64 就是本机架构, 走常规脚本
if [[ "$(uname -m)" != "arm64" && "$(uname -m)" != "aarch64" ]]; then
    echo "[info] 本机架构为 $(uname -m), 直接使用 macos_release_build.sh"
    exec "$script_dir/macos_release_build.sh" "$@"
fi

AGENTXX_BUILD_PARALLEL="${AGENTXX_BUILD_PARALLEL:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

if ! command -v cmake >/dev/null 2>&1; then
    echo "[env] 缺少 cmake"
    exit 1
fi
if ! command -v xcrun >/dev/null 2>&1; then
    echo "[env] 未找到 xcrun, 请先安装 Xcode 命令行工具"
    exit 1
fi

# ===== 依赖: Boost (x86_64 静态库) =====
# 需要的是主工程链接用到的 6 个库; b2 的构建产物按属性分目录, 与 arm64 共存于同一源码树
if [[ -z "${BOOST_ROOT:-}" ]]; then
    BOOST_ROOT="$third_party_dir/boost-macos-build-release-x86_64"
fi
if [[ ! -f "$BOOST_ROOT/lib/libboost_process.a" ]]; then
    if [[ "${AGENTXX_SKIP_AUTO_DEPS:-0}" == "1" ]]; then
        echo "[deps] 未找到 x86_64 Boost: $BOOST_ROOT (已设置 AGENTXX_SKIP_AUTO_DEPS=1)"
        exit 1
    fi
    boost_src="$third_party_dir/boost"
    if [[ ! -x "$boost_src/b2" ]]; then
        if [[ ! -f "$boost_src/bootstrap.sh" ]]; then
            echo "[deps] 未找到 Boost 源码: $boost_src (请先跑一次 macos_release_build.sh 或手动下载)"
            exit 1
        fi
        (cd "$boost_src" && ./bootstrap.sh) || exit 1
    fi
    echo "[deps] 开始自编译 Boost (x86_64): $boost_src -> $BOOST_ROOT"
    mkdir -p "$BOOST_ROOT"
    (
        cd "$boost_src" || exit 1
        ./b2 install --layout=system --prefix="$BOOST_ROOT" \
            cflags=-fPIC cxxflags=-fPIC link=static runtime-link=shared \
            runtime-debugging=off address-model=64 architecture=x86 variant=release \
            -j"$AGENTXX_BUILD_PARALLEL" \
            --with-atomic --with-container --with-context --with-date_time \
            --with-filesystem --with-process
    ) || {
        echo "[deps] Boost (x86_64) 构建失败"
        exit 1
    }
fi
if [[ ! -f "$BOOST_ROOT/lib/libboost_process.a" ]]; then
    echo "[deps] Boost (x86_64) 产物缺失: $BOOST_ROOT/lib/libboost_process.a"
    exit 1
fi

# ===== 依赖: OpenSSL (x86_64 静态库) =====
if [[ -z "${OPENSSL_ROOT_DIR:-}" ]]; then
    OPENSSL_ROOT_DIR="$third_party_dir/OpenSSL-macos-build-x86_64"
fi
if [[ ! -f "$OPENSSL_ROOT_DIR/include/openssl/opensslv.h" ]]; then
    if [[ "${AGENTXX_SKIP_AUTO_DEPS:-0}" == "1" ]]; then
        echo "[deps] 未找到 x86_64 OpenSSL: $OPENSSL_ROOT_DIR (已设置 AGENTXX_SKIP_AUTO_DEPS=1)"
        exit 1
    fi
    ossl_src=""
    for cand in "$third_party_dir/openssl-4.0.1" "$third_party_dir"/openssl*; do
        if [[ -f "$cand/Configure" ]]; then
            ossl_src="$cand"
            break
        fi
    done
    if [[ -z "$ossl_src" ]]; then
        echo "[deps] 未找到 OpenSSL 源码 (期望 third_party/openssl-4.0.1)"
        exit 1
    fi
    echo "[deps] 开始自编译 OpenSSL (x86_64): $ossl_src -> $OPENSSL_ROOT_DIR"
    echo "[deps] 注意: OpenSSL 只支持源码内构建, 会先 make distclean 该源码目录"
    (
        cd "$ossl_src" || exit 1
        make distclean >/dev/null 2>&1 || true
        ./Configure no-shared darwin64-x86_64-cc --prefix="$OPENSSL_ROOT_DIR" \
            --openssldir="$OPENSSL_ROOT_DIR" &&
            make -j"$AGENTXX_BUILD_PARALLEL" &&
            make install_sw install_ssldirs
    ) || {
        echo "[deps] OpenSSL (x86_64) 构建失败"
        exit 1
    }
fi
if [[ ! -f "$OPENSSL_ROOT_DIR/include/openssl/opensslv.h" ]]; then
    echo "[deps] OpenSSL 安装产物缺失: $OPENSSL_ROOT_DIR"
    exit 1
fi

# ===== 版本号 =====
_ver_file="$src_dir/VERSION"
if [[ ! -f "$_ver_file" ]]; then
    _ver_file="$src_dir/../VERSION"
fi
if [[ -f "$_ver_file" ]]; then
    AGENTXX_VERSION="${AGENTXX_VERSION:-$(head -n 1 "$_ver_file" | tr -d '[:space:]')}"
fi
echo "[version] Agentxx version: ${AGENTXX_VERSION:-0.1.0}"

# ===== 工具链文件 =====
mkdir -p "$build_dir"
cat > "$toolchain_file" <<'EOF'
# 由 macos_x64_release_build.sh 生成: 目标架构 x86_64 (构建机可为 Apple Silicon)
set(CMAKE_OSX_ARCHITECTURES "x86_64" CACHE STRING "" FORCE)
EOF

# ===== 配置 + 编译 + 安装 =====
# hyperscan 关闭: 上游只有 x86 后端, 交叉构建还要 ragel; 需要时在 Intel 上原生编译
cmake -B "$build_dir" -S "$src_dir" \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain_file" \
    -DAGENTXX_VERSION="${AGENTXX_VERSION}" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DBOOST_ROOT="$BOOST_ROOT" \
    -DOPENSSL_ROOT_DIR="$OPENSSL_ROOT_DIR" \
    -DAGENTXX_BUILD_CLIENT=ON \
    -DAGENTXX_BUILD_TEST="${AGENTXX_BUILD_TEST:-OFF}" \
    -DAGENTXX_BUILD_BENCHMARK="${AGENTXX_BUILD_BENCHMARK:-ON}" \
    -DAGENTXX_ENABLE_HYPERSCAN=OFF \
    -DAGENTXX_ENABLE_BOOST_PROCESS=ON \
    -DXX_IS_RELEASE_D=1 \
    -DCMAKE_BUILD_TYPE=Release \
    -DAGENTXX_ENABLE_MIMALLOC=OFF \
    -DAGENTXX_MIMALLOC_LINK=STATIC
if [[ $? -ne 0 ]]; then
    echo "cmake config failed!"
    exit 1
fi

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

# ===== 裁剪符号 (x86_64 产物同样需要 ad-hoc 签名才能在本机 Rosetta 下运行) =====
_strip_resign() {
    local _f="$1"
    [[ -f "$_f" ]] || return 0
    strip -S -x "$_f" || {
        echo "ERROR: strip 失败: $_f"
        return 1
    }
    if command -v codesign >/dev/null 2>&1; then
        codesign --force --sign - "$_f" || {
            echo "ERROR: codesign 失败: $_f"
            return 1
        }
    fi
}
if [[ "${AGENTXX_SKIP_STRIP:-0}" != "1" ]]; then
    echo "[strip] strip + ad-hoc resign release artifacts"
    _strip_resign "$build_dir/exec/agentxx"
    _strip_resign "$build_dir/exec/agentxx_test"
    _strip_resign "$build_dir/exec/agentxx_benchmark"
    _strip_resign "$build_dir/exec/libagentxx.dylib"
    while IFS= read -r _f; do
        _strip_resign "$_f"
    done < <(find "$build_dir/exec/" -type f \( -name "*.dylib" -o -name "*.so" \) 2>/dev/null)
    unset _f
fi
unset -f _strip_resign

echo "[done] x86_64 release 产物: $build_dir/exec"
