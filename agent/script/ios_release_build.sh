#!/bin/bash
set -euo pipefail
# iOS arm64 release 交叉编译 (在 macOS 上使用 Xcode 的 iPhoneOS SDK)
#
# 产出: {build}/exec 下的 libagentxx.dylib、libagentxx_static.a 与 plugins/ 下各插件
#   - iOS 上没有 TUI/测试/基准, 默认只编库与插件 (AGENTXX_BUILD_CLIENT/TEST/BENCHMARK=OFF)
#   - 主程序库供宿主 App 链接; 设备侧签名由宿主 App 负责, 这里只做 strip
#
# 依赖:
#   - Boost: 默认复用 third_party/boost-macos-build-release (只用头文件), 也可 BOOST_ROOT=...
#   - OpenSSL: 默认自建到 third_party/OpenSSL-macos-build-ios (ios64-xcrun), 也可 OPENSSL_ROOT_DIR=...
#
# 用法:
#   ./ios_release_build.sh
#   AGENTXX_SKIP_AUTO_DEPS=1 ./ios_release_build.sh     # 只编主工程, 依赖必须已存在
#   IOS_DEPLOYMENT_TARGET=17.0 ./ios_release_build.sh   # 调整最低系统版本 (默认 16.4)
script_dir=$(cd "$(dirname "$0")" && pwd)
src_dir="$script_dir/../"
build_dir="$script_dir/../build/ios-release"
toolchain_file="$build_dir/ios.toolchain.cmake"
third_party_dir="$src_dir/third_party"

# ===== 最低系统版本 =====
# 16.4: std::to_chars 的浮点重载从 iOS 16.3 起可用 (neograph 的 canonical JSON 用到);
# 再低的系统版本需要改掉这处写法
IOS_DEPLOYMENT_TARGET="${IOS_DEPLOYMENT_TARGET:-16.4}"

# ===== 并行 =====
AGENTXX_BUILD_PARALLEL="${AGENTXX_BUILD_PARALLEL:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"

# ===== 环境检查 =====
if ! command -v xcrun >/dev/null 2>&1; then
    echo "[env] 未找到 xcrun, 请先安装 Xcode 命令行工具"
    exit 1
fi
if ! xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1; then
    echo "[env] 未找到 iPhoneOS SDK (xcrun --sdk iphoneos --show-sdk-path 失败)"
    echo "  请在 Xcode 中安装 iOS 平台组件"
    exit 1
fi
if ! command -v cmake >/dev/null 2>&1; then
    echo "[env] 缺少 cmake"
    exit 1
fi
echo "[env] iPhoneOS SDK: $(xcrun --sdk iphoneos --show-sdk-path)"

# ===== 依赖: OpenSSL (ios64-xcrun) =====
openssl_install="$third_party_dir/OpenSSL-macos-build-ios"
if [[ -z "${OPENSSL_ROOT_DIR:-}" ]]; then
    OPENSSL_ROOT_DIR="$openssl_install"
fi
if [[ ! -f "$OPENSSL_ROOT_DIR/include/openssl/opensslv.h" ]]; then
    if [[ "${AGENTXX_SKIP_AUTO_DEPS:-0}" == "1" ]]; then
        echo "[deps] 未找到 iOS 版 OpenSSL: $OPENSSL_ROOT_DIR (已设置 AGENTXX_SKIP_AUTO_DEPS=1)"
        exit 1
    fi
    # 源码目录: openssl-4.0.1 (与本项目其他平台的依赖源码一致)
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
    echo "[deps] 开始自编译 OpenSSL for iOS: $ossl_src -> $openssl_install"
    echo "[deps] 注意: OpenSSL 只支持源码内构建, 会先 make distclean 该源码目录"
    (
        cd "$ossl_src" || exit 1
        make distclean >/dev/null 2>&1 || true
        ./Configure no-shared ios64-xcrun --prefix="$openssl_install" \
            --openssldir="$openssl_install" &&
            make -j"$AGENTXX_BUILD_PARALLEL" &&
            make install_sw install_ssldirs
    ) || {
        echo "[deps] OpenSSL for iOS 构建失败"
        exit 1
    }
fi
if [[ ! -f "$OPENSSL_ROOT_DIR/include/openssl/opensslv.h" ]]; then
    echo "[deps] OpenSSL 安装产物缺失: $OPENSSL_ROOT_DIR"
    exit 1
fi

# ===== 依赖: Boost (只用头文件) =====
if [[ -z "${BOOST_ROOT:-}" ]]; then
    BOOST_ROOT="$third_party_dir/boost-macos-build-release"
fi
if [[ ! -f "$BOOST_ROOT/include/boost/version.hpp" ]]; then
    echo "[deps] 未找到 Boost 头文件: $BOOST_ROOT/include/boost/version.hpp"
    echo "  可先执行 macos_release_build.sh (会自动构建 Boost) 或用 BOOST_ROOT=... 指定"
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
# 顶层 superbuild 会把 CMAKE_TOOLCHAIN_FILE 传给嵌套 ExternalProject (fmt/zstd/curl/
# sqlite/quickjs...), 依赖库因此与主工程同为 iOS 目标
mkdir -p "$build_dir"
cat > "$toolchain_file" <<EOF
# 由 ios_release_build.sh 生成
set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_OSX_SYSROOT iphoneos CACHE STRING "" FORCE)
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET ${IOS_DEPLOYMENT_TARGET} CACHE STRING "" FORCE)
EOF

# ===== 配置 + 编译 + 安装 =====
# - codegraph 关闭: 它的文件监视用 macOS 专有的 FSEvents, iOS 上没有
# - Boost.Process 关闭: iOS 上不能 fork/exec, execute_command 插件本身也不支持 iOS
# - hyperscan / mimalloc: 平台不支持 (arm64 无 hyperscan, iOS 无分配器覆盖机制)
cmake -B "$build_dir" -S "$src_dir" \
    -DCMAKE_TOOLCHAIN_FILE="$toolchain_file" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$IOS_DEPLOYMENT_TARGET" \
    -DAGENTXX_VERSION="${AGENTXX_VERSION}" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DBOOST_ROOT="$BOOST_ROOT" \
    -DOPENSSL_ROOT_DIR="$OPENSSL_ROOT_DIR" \
    -DAGENTXX_BUILD_CLIENT=OFF \
    -DAGENTXX_BUILD_TEST=OFF \
    -DAGENTXX_BUILD_BENCHMARK=OFF \
    -DAGENTXX_ENABLE_PLUGIN_CODEGRAPH=OFF \
    -DAGENTXX_ENABLE_HYPERSCAN=OFF \
    -DAGENTXX_ENABLE_BOOST_PROCESS=OFF \
    -DXX_IS_RELEASE_D=1 \
    -DCMAKE_BUILD_TYPE=Release \
    -DAGENTXX_ENABLE_MIMALLOC=OFF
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

# ===== 裁剪符号 =====
# iOS 库的签名由宿主 App 在集成时完成, 这里只 strip (不重新签名, 设备侧 ad-hoc 无效)
if [[ "${AGENTXX_SKIP_STRIP:-0}" != "1" ]]; then
    echo "[strip] strip release artifacts"
    while IFS= read -r _f; do
        strip -S -x "$_f" || {
            echo "ERROR: strip 失败: $_f"
            exit 1
        }
    done < <(find "$build_dir/exec/" -type f \( -name "*.dylib" -o -name "*.so" \) 2>/dev/null)
    unset _f
fi

echo "[done] iOS arm64 release 产物: $build_dir/exec"
