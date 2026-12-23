#!/bin/bash

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
src_dir="$script_dir/../"
build_dir="$script_dir/../build/macos-release"

# ===== 依赖库自构建 (Hermetic deps) =====
# 自动构建本项目所需的 Boost/OpenSSL (不依赖 Homebrew/系统安装库):
#   - 优先使用用户/环境变量指定的已安装路径 (BOOST_ROOT / OPENSSL_ROOT_DIR)
#   - 否则若 third_party 下已有预构建目录则复用
#   - 否则用 third_party/boost、openssl-4.0.1 源码自行编译, 产物落到
#     third_party/boost-macos-build-release|OpenSSL-macos-build
# 跳过自动构建 (缺失时直接报错): AGENTXX_SKIP_AUTO_DEPS=1 ./macos_release_build.sh
source "$script_dir/deps/libbuild.sh"
source "$script_dir/deps/build_common.sh"
agxxdeps_src_dir="$src_dir/third_party"

# ===== hyperscan (x86_64 专用) =====
# 上游 hyperscan 仅支持 x86 (SSE4.2+/AVX), Apple Silicon (arm64) 无实现;
# 未显式设置时: arm64 自动关闭, x86_64 保持开启 (需要 ragel)
if [[ -z "${AGENTXX_ENABLE_HYPERSCAN:-}" ]]; then
    if [[ "$(uname -m)" == "arm64" || "$(uname -m)" == "aarch64" ]]; then
        AGENTXX_ENABLE_HYPERSCAN=OFF
    else
        AGENTXX_ENABLE_HYPERSCAN=ON
    fi
fi

# 并行编译任务数: 默认取 CPU 核数; 内存不足/频繁编译器崩溃(ICE) 时调小:
#   AGENTXX_BUILD_PARALLEL=4 ./macos_release_build.sh
AGENTXX_BUILD_PARALLEL="${AGENTXX_BUILD_PARALLEL:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
# libbuild.sh 使用同一并行数 (必须在 env check 之后定义, 依赖检查需快进)
agxxdeps_parallel="$AGENTXX_BUILD_PARALLEL"

if [[ "${AGENTXX_SKIP_AUTO_DEPS:-0}" != "1" ]]; then
    # 未显式指定 BOOST_ROOT 且本地无预构建产物时, 自动编译 Boost (release)
    if [[ -z "${BOOST_ROOT:-}" && ! -f "$src_dir/third_party/boost-macos-build-release/include/boost/version.hpp" ]]; then
        agxxdeps_ensure_boost "$src_dir/third_party/boost-macos-build-release" "release" "boost-macos-release" || exit 1
    fi
    # 未显式指定 OPENSSL_ROOT_DIR 且本地无预构建产物时, 自动编译 OpenSSL
    if [[ -z "${OPENSSL_ROOT_DIR:-}" && ! -f "$src_dir/third_party/OpenSSL-macos-build/include/openssl/opensslv.h" ]]; then
        agxxdeps_ensure_openssl "$src_dir/third_party/OpenSSL-macos-build" "openssl-macos" "macos" || exit 1
    fi
fi

# ===== ragel (hyperscan 语法生成器, 需要时自动构建) =====
# AGENTXX_ENABLE_HYPERSCAN=ON 时需要 ragel (macOS 默认关闭, 见上);
# 自建产物目录优先加入 PATH (产物 > 系统), 自建失败自动回退系统已装 ragel
if [[ "${AGENTXX_ENABLE_HYPERSCAN}" != "OFF" && "${AGENTXX_SKIP_AUTO_DEPS:-0}" != "1" ]]; then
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

if [[ -z "${BOOST_ROOT:-}" && -d "$src_dir/third_party/boost-macos-build-release/" ]]; then
    BOOST_ROOT=$(cd "$src_dir/third_party/boost-macos-build-release/" && pwd)
fi
if [[ -z "${OPENSSL_ROOT_DIR:-}" && -d "$src_dir/third_party/OpenSSL-macos-build/" ]]; then
    OPENSSL_ROOT_DIR=$(cd "$src_dir/third_party/OpenSSL-macos-build/" && pwd)
fi

# 默认生成器: 有 ninja 用 ninja (增量更快), 否则用 CMake 默认 (Unix Makefiles)
_generator_args=()
if command -v ninja >/dev/null 2>&1; then
    _generator_args=(-G Ninja)
fi

# ===== 编译环境前置检查 (工具链/内存, 失败即清晰报错) =====
# 先于依赖下载/构建执行; 检查内容见 deps/build_common.sh 的 agxx_build_env_check
agxx_build_env_check macos "macos_release_build.sh"

# ===== 读取统一版本号 (agent/VERSION) =====
agxx_build_read_version "$src_dir"

# macOS/iOS: mimalloc 的静态覆盖无法对 libc++/系统框架生效 (Mach-O 两层次
# 命名空间, 见顶层 CMakeLists 说明), 顶层会自动关闭; 这里默认 OFF, 避免
# 产生误导性告警。确需实验可显式 AGENTXX_ENABLE_MIMALLOC=ON (可能启动崩溃)
agxx_build_prepare_cmake_args "macos-release" \
    -DBOOST_ROOT="${BOOST_ROOT}" \
    -DOPENSSL_ROOT_DIR="${OPENSSL_ROOT_DIR}"
cmake -B "$build_dir" -S "$src_dir" \
    "${_generator_args[@]}" \
    "${agxx_build_cmake_args[@]}"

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

# ===== 裁剪符号 =====
# - macOS 上标准 C++ 运行库 (libc++) 随系统分发, 无需像 Linux 一样复制
#   libstdc++/libgcc_s 到 exec (见 script/linux_release_build.sh)
# - arm64 可执行文件必须携带有效签名 (链接期由 clang 自动 ad-hoc 签名),
#   strip 会使签名失效, 因此裁剪后必须重新 ad-hoc 签名, 否则内核拒绝加载
#   (表现为 "zsh: killed")
# - 跳过: AGENTXX_SKIP_STRIP=1 ./macos_release_build.sh
# - strip -S 只去调试信息 (符号表还在); 再加 -x 去掉本地符号, 体积约为 -S 的 2/3
#   (arm64 agentxx 39.2MB → 24.9MB), 本地符号对排查栈回溯没用, 发布产物按发布裁剪
# ===== 裁剪符号并重新签名 (见 deps/build_common.sh) =====
agxx_build_strip_resign "$build_dir/exec"

# ===== 归档发布包 (AGENTXX_PACKAGE_RELEASE=1 时自动执行) =====
if [[ "${AGENTXX_PACKAGE_RELEASE:-0}" == "1" && -n "$AGENTXX_VERSION" ]]; then
    dist_dir="$src_dir/build/dist"
    mkdir -p "$dist_dir"
    pkg_file="$dist_dir/agentxx-v${AGENTXX_VERSION}-macos-$(uname -m).tar.gz"
    echo "[package] Packing release archive -> $pkg_file"
    tar -czf "$pkg_file" -C "$build_dir/exec" .
    echo "[package] Done: $pkg_file"
fi
