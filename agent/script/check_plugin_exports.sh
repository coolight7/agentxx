#!/usr/bin/env bash
# 插件导出符号校验
#
# 约定 (见 docs/zh-cn/design/plugins.md §5 与各插件 CMakeLists):
# - 插件动态库只导出主程序按名查找的入口符号:
#   agent 侧 `agentxx_agent_plugin_{get_info,create,stop,destroy}` (另可选 `_mount` / `_unmount`),
#   client 侧 `agentxx_client_plugin_{get_info,create,stop,destroy}`,
#   每个库至少要完整导出其中一套 (create / stop / destroy 缺一个都不能加载);
# - 第三方静态依赖与复用工具库的符号必须隐藏 (ELF: -fvisibility=hidden +
#   version script; macOS: -exported_symbols_list; MSVC: 仅 dllexport)。
#
# 用法:
#   ./agent/script/check_plugin_exports.sh [plugin-dir]
# 默认目录: 脚本所在仓库按平台推出 (Linux: agent/build/linux-debug/exec/plugins,
#           macOS: agent/build/macos-debug/exec/plugins)
# 退出码: 0 = 全部通过; 1 = 存在白名单外符号、缺必需入口或 nm 失败; 2 = 用法/环境错误
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
case "$(uname -s)" in
    Darwin) default_plugin_dir="${script_dir}/../build/macos-debug/exec/plugins" ;;
    *)      default_plugin_dir="${script_dir}/../build/linux-debug/exec/plugins" ;;
esac
plugin_dir="${1:-${default_plugin_dir}}"

if [ ! -d "$plugin_dir" ]; then
    echo "[check_plugin_exports] plugin dir not found: $plugin_dir" >&2
    exit 2
fi

if ! command -v nm >/dev/null 2>&1; then
    echo "[check_plugin_exports] nm not available" >&2
    exit 2
fi

allowed_re='^agentxx_(agent|client)_plugin_(get_info|create|stop|destroy)$|^agentxx_agent_plugin_(mount|unmount)$'

has_complete_entry_set() {
    local symbols="$1" prefix candidate missing
    for prefix in agent client; do
        missing=0
        for candidate in create stop destroy; do
            if ! printf '%s\n' "$symbols" | grep -qx "agentxx_${prefix}_plugin_${candidate}"; then
                missing=1
                break
            fi
        done
        if [ "$missing" -eq 0 ]; then
            return 0
        fi
    done
    return 1
}

checked=0
failed=0
while IFS= read -r so; do
    [ -n "$so" ] || continue
    checked=$((checked + 1))
    # macOS 需要 -gU; Linux 用 -D (动态符号表). 两次都失败要报错, 不能当作空列表放行.
    if ! raw=$(nm -D --defined-only "$so" 2>/dev/null); then
        if ! raw=$(nm -gU "$so" 2>/dev/null); then
            failed=$((failed + 1))
            echo "[check_plugin_exports] FAIL $(basename "$so"): nm failed" >&2
            continue
        fi
    fi
    # Mach-O 的符号带前导下划线, 统一去掉后再比对.
    symbols=$(printf '%s\n' "$raw" | awk 'NF { print $NF }' | sed 's/^_//' | sort -u)
    if [ -z "$symbols" ]; then
        failed=$((failed + 1))
        echo "[check_plugin_exports] FAIL $(basename "$so"): no defined symbols" >&2
        continue
    fi

    lib_failed=0
    unexpected=$(printf '%s\n' "$symbols" | grep -v -E "$allowed_re" || true)
    if [ -n "$unexpected" ]; then
        lib_failed=1
        echo "[check_plugin_exports] FAIL $(basename "$so") exports non-entry symbols:" >&2
        printf '%s\n' "$unexpected" | sed 's/^/    /' >&2
    fi

    if ! has_complete_entry_set "$symbols"; then
        lib_failed=1
        echo "[check_plugin_exports] FAIL $(basename "$so") is missing a complete entry set:" >&2
        echo "    need agentxx_agent_plugin_{create,stop,destroy} (get_info 可选)" >&2
        echo "    or   agentxx_client_plugin_{create,stop,destroy}" >&2
    fi
    if [ "$lib_failed" -ne 0 ]; then
        failed=$((failed + 1))
    fi
done < <(find "$plugin_dir" \( -name '*.so' -o -name '*.dylib' \) -type f 2>/dev/null | sort)

if [ "$checked" -eq 0 ]; then
    echo "[check_plugin_exports] no plugin library found under $plugin_dir" >&2
    exit 2
fi

if [ "$failed" -ne 0 ]; then
    echo "[check_plugin_exports] $failed/$checked plugin(s) failed" >&2
    exit 1
fi

echo "[check_plugin_exports] OK: $checked plugin libraries export a complete entry set"
