#!/bin/bash
set -euo pipefail
# =============================================================================
# agentxx 构建脚本公共步骤 (被 agent/script/*_build.sh source)
# -----------------------------------------------------------------------------
# 这里只放多个平台脚本共用的准备与参数生成:
#   - agxx_build_read_version <src_dir>     读取 agent/VERSION 到 AGENTXX_VERSION
#   - agxx_build_setup_ccache <src_dir>     配置 ccache 缓存环境变量 (装了才启用)
#   - agxx_build_env_check <platform> <名字> 检查基础工具、编译器版本与并行内存提示
#   - agxx_build_prepare_cmake_args <配置> [额外参数...]
#                                           生成 CMake 参数数组 agxx_build_cmake_args
#   - agxx_build_strip_resign <exec_dir>    macOS 发布产物 strip 后重新 ad-hoc 签名
#
# 平台->开关的映射在 agent/cmake/agentxx_build_profile.cmake, 这里只传配置名字。
# =============================================================================

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    echo "ERROR: build_common.sh 是函数库, 请用 source 引入, 不要直接执行" >&2
    exit 2
fi

# ===== 依赖清单 (agent/script/deps/deps.list) =====
# 每行: 名字|版本|下载地址|sha256|提交号 (提交号只对 git 来源使用, 其它可留空;
# # 开头为注释). 读取结果写入 agxx_build_dep_version / _url / _sha256 / _commit.
# 可用 AGENTXX_DEPS_MANIFEST 指定另一份清单 (排查/测试用).
agxx_build_manifest_path() {
    if [[ -n "${AGENTXX_DEPS_MANIFEST:-}" ]]; then
        echo "$AGENTXX_DEPS_MANIFEST"
    else
        echo "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/deps.list"
    fi
}

agxx_build_manifest_get() {
    local want="$1" file line name ver url sha commit
    file="$(agxx_build_manifest_path)"
    if [[ ! -f "$file" ]]; then
        echo "[deps][ERROR] 依赖清单不存在: $file" >&2
        return 1
    fi
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%$'\r'}"
        [[ -z "$line" || "$line" == \#* ]] && continue
        IFS='|' read -r name ver url sha commit <<< "$line"
        if [[ "$name" == "$want" ]]; then
            agxx_build_dep_version="$ver"
            agxx_build_dep_url="$url"
            agxx_build_dep_sha256="$sha"
            agxx_build_dep_commit="$commit"
            return 0
        fi
    done < "$file"
    echo "[deps][ERROR] 依赖清单缺少条目: $want ($file)" >&2
    return 1
}

# 读取统一版本号 (agent/VERSION 或仓库根 VERSION); 已设置 AGENTXX_VERSION 时沿用
agxx_build_read_version() {
    local src_dir="$1"
    if [[ -z "${AGENTXX_VERSION:-}" ]]; then
        local ver_file="$src_dir/VERSION"
        if [[ ! -f "$ver_file" ]]; then
            ver_file="$src_dir/../VERSION"
        fi
        if [[ -f "$ver_file" ]]; then
            AGENTXX_VERSION="$(head -n 1 "$ver_file" | tr -d '[:space:]')"
        fi
    fi
    AGENTXX_VERSION="${AGENTXX_VERSION:-0.1.0}"
    export AGENTXX_VERSION
    echo "[version] Agentxx version: ${AGENTXX_VERSION}"
}

# 启用 ccache (未安装时跳过)
# 用法: agxx_build_setup_ccache <src_dir> [默认缓存上限, 缺省 3G]
agxx_build_setup_ccache() {
    local src_dir="$1" default_max="${2:-3G}"
    if command -v ccache >/dev/null 2>&1; then
        export CCACHE_DIR="${CCACHE_DIR:-$HOME/.cache/ccache-agentxx}"
        export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-$default_max}"
        export CCACHE_COMPRESS="${CCACHE_COMPRESS:-1}"
        export CCACHE_BASEDIR="${CCACHE_BASEDIR:-$(cd "$src_dir" && pwd)}"
    fi
}

# 编译环境前置检查: 基础工具、构建工具、c++26 编译器版本与并行内存提示
# 用法: agxx_build_env_check linux|macos <脚本名>
agxx_build_env_check() {
    local platform="$1" script_name="$2"
    local need_basic="" need_tools="" _t _ok _ver _mem_gb

    for _t in tar make python3; do
        command -v "$_t" >/dev/null 2>&1 || need_basic="${need_basic}${_t} "
    done
    if ! command -v curl >/dev/null 2>&1 && ! command -v wget >/dev/null 2>&1; then
        need_basic="${need_basic}curl|wget "
    fi
    if [[ -n "$need_basic" ]]; then
        echo "[env] 缺少基础工具: $need_basic"
        if [[ "$platform" == "macos" ]]; then
            echo "  请安装: xcode-select --install (或 brew install curl python3)"
        else
            echo "  请安装: sudo apt-get install -y curl tar make python3"
        fi
        exit 1
    fi

    for _t in cmake make; do
        command -v "$_t" >/dev/null 2>&1 || need_tools="${need_tools}${_t} "
    done
    if [[ "$platform" != "macos" ]]; then
        command -v ninja >/dev/null 2>&1 || command -v ninja-build >/dev/null 2>&1 \
            || need_tools="${need_tools}ninja "
    fi
    if [[ -n "$need_tools" ]]; then
        echo "[env] 缺少构建工具: $need_tools"
        if [[ "$platform" == "macos" ]]; then
            echo "  请安装: brew install cmake (或从 https://cmake.org/download/ 安装)"
        else
            echo "  请安装: sudo apt-get install -y cmake ninja-build make"
        fi
        exit 1
    fi

    _ok=0
    if [[ "$platform" == "macos" ]]; then
        # macOS 优先 Apple clang >= 16, 其次 g++ >= 14
        if command -v clang++ >/dev/null 2>&1; then
            _ver=$(clang++ --version 2>/dev/null | head -1 | grep -o -E '[0-9]+' | head -1)
            if [[ "${_ver:-0}" -ge 16 ]]; then
                _ok=1
            else
                echo "[env] clang++ 版本过低 (${_ver:-未知}), 推荐 Apple clang >= 16 (c++26)"
                echo "  请更新 Xcode 命令行工具: xcode-select --install"
            fi
        fi
        if [[ "$_ok" == "0" ]] && command -v g++ >/dev/null 2>&1; then
            _ver=$(g++ -dumpversion 2>/dev/null | cut -d. -f1)
            if [[ "${_ver:-0}" -ge 14 ]]; then
                _ok=1
            else
                echo "[env] g++ 版本过低 (${_ver:-未知}), 推荐 g++ >= 14 (c++26)"
            fi
        fi
        if [[ "$_ok" == "0" ]]; then
            echo "[env] 未找到可用的 c++26 编译器 (Apple clang >= 16 或 g++ >= 14), 请先安装"
            exit 1
        fi
    else
        # Linux 优先 g++ >= 14, 其次 clang++ >= 18
        if command -v g++ >/dev/null 2>&1; then
            _ver=$(g++ -dumpversion 2>/dev/null | cut -d. -f1)
            if [[ "${_ver:-0}" -ge 14 ]]; then
                _ok=1
            else
                echo "[env] g++ 版本过低 (${_ver:-未知}), 建议 g++ >= 14 (c++26); 否则易触发编译器内部错误"
                echo "  安装: sudo apt-get install -y g++-14 && sudo update-alternatives --install /usr/bin/g++ g++ /usr/bin/g++-14 100"
            fi
        fi
        if [[ "$_ok" == "0" ]] && command -v clang++ >/dev/null 2>&1; then
            _ver=$(clang++ --version 2>/dev/null | head -1 | grep -o -E '[0-9]+' | head -1)
            if [[ "${_ver:-0}" -ge 18 ]]; then
                _ok=1
            else
                echo "[env] clang++ 版本过低 (${_ver:-未知}), 推荐 clang++ >= 18"
            fi
        fi
        if [[ "$_ok" == "0" ]]; then
            echo "[env] 未找到可用的 c++26 编译器 (g++>=14 或 clang++>=18), 请先安装"
            exit 1
        fi
    fi

    # 提示并行内存风险 (每个 c++26 TU 编译约需 1~2GB)
    if [[ "$platform" == "macos" ]]; then
        _mem_gb=$(( $(sysctl -n hw.memsize 2>/dev/null || echo 0) / 1024 / 1024 / 1024 ))
    else
        _mem_gb=$(free -g 2>/dev/null | awk '/^Mem:/{print $2}')
    fi
    if [[ -n "${_mem_gb:-}" && "${_mem_gb:-0}" -gt 0 && "${AGENTXX_BUILD_PARALLEL:-0}" -gt "$_mem_gb" ]]; then
        echo "[env] 提示: 并行数 ${AGENTXX_BUILD_PARALLEL} > 可用内存 ${_mem_gb}GB, 若频繁 ICE 请降低:"
        echo "  AGENTXX_BUILD_PARALLEL=4 ./${script_name}"
    fi
}

# 按构建配置生成 CMake 配置参数, 结果放在数组 agxx_build_cmake_args 里
# 用法: agxx_build_prepare_cmake_args <配置名> [平台额外参数...]
#   配置名见 agent/cmake/agentxx_build_profile.cmake (linux-debug / windows-release 等)
#   环境变量 AGENTXX_ENABLE_MIMALLOC / AGENTXX_MIMALLOC_LINK / AGENTXX_ENABLE_HYPERSCAN
#   明确设置时作为显式值传给 CMake, 覆盖配置默认值
agxx_build_prepare_cmake_args() {
    local profile="$1"
    shift
    agxx_build_cmake_args=(
        -DAGENTXX_BUILD_PROFILE="${profile}"
        -DAGENTXX_VERSION="${AGENTXX_VERSION}"
        -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
        "$@"
    )
    if [[ -n "${AGENTXX_ENABLE_HYPERSCAN:-}" ]]; then
        agxx_build_cmake_args+=(-DAGENTXX_ENABLE_HYPERSCAN="${AGENTXX_ENABLE_HYPERSCAN}")
    fi
    if [[ -n "${AGENTXX_ENABLE_MIMALLOC:-}" ]]; then
        agxx_build_cmake_args+=(-DAGENTXX_ENABLE_MIMALLOC="${AGENTXX_ENABLE_MIMALLOC}")
    fi
    if [[ -n "${AGENTXX_MIMALLOC_LINK:-}" ]]; then
        agxx_build_cmake_args+=(-DAGENTXX_MIMALLOC_LINK="${AGENTXX_MIMALLOC_LINK}")
    fi
}

# macOS 发布产物: strip 去掉调试信息与本地符号后重新 ad-hoc 签名
# (strip 会使签名失效, 不重签的 arm64 程序会被内核拒绝加载)
agxx_build_strip_resign() {
    local exec_dir="$1"
    if [[ "${AGENTXX_SKIP_STRIP:-0}" == "1" ]]; then
        return 0
    fi
    echo "[strip] strip + ad-hoc resign release artifacts"
    local _f
    for _f in \
        "$exec_dir/agentxx" \
        "$exec_dir/agentxx_test" \
        "$exec_dir/agentxx_benchmark" \
        "$exec_dir/libagentxx.dylib"; do
        agxx_build_strip_resign_one "$_f" || return 1
    done
    while IFS= read -r _f; do
        agxx_build_strip_resign_one "$_f" || return 1
    done < <(find "$exec_dir/" -type f \( -name "*.dylib" -o -name "*.so" \) 2>/dev/null)
}

agxx_build_strip_resign_one() {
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
