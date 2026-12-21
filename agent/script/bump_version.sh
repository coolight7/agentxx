#!/bin/bash
# ==============================================================================
# Agentxx 版本管理辅助脚本
#
# 用法:
#   ./bump_version.sh               # 显示当前版本
#   ./bump_version.sh <new_version> # 更新版本为 <new_version> (如 0.2.0, 1.0.0-rc1)
# ==============================================================================

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
agent_dir="$script_dir/.."
root_dir="$script_dir/../.."

version_file="$agent_dir/VERSION"
root_version_file="$root_dir/VERSION"

# 读取当前版本
if [[ -f "$version_file" ]]; then
    current_version=$(head -n 1 "$version_file" | tr -d '[:space:]')
else
    current_version="unknown"
fi

if [[ $# -eq 0 ]]; then
    echo "Current Agentxx version: $current_version"
    echo "Usage: $0 <new_version>"
    exit 0
fi

new_version="$1"

# 基础格式校验: 三段数字 (可带预发布 / 构建后缀), 例如 0.2.0、1.0.0-rc1.
if [[ ! "$new_version" =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?(\+[0-9A-Za-z.-]+)?$ ]]; then
    echo "Error: Invalid version format '$new_version'."
    echo "Expected format like: 0.2.0, 1.0.0-rc1, 2026.1011.0"
    exit 1
fi

echo "Updating Agentxx version: $current_version -> $new_version"

# 写入 agent/VERSION
printf "%s\n" "$new_version" > "$version_file"
echo "  Updated: $version_file"

# 根目录 VERSION 只在它已经存在时同步 (不主动创建这个文件)
if [[ -f "$root_version_file" ]]; then
    printf "%s\n" "$new_version" > "$root_version_file"
    echo "  Updated: $root_version_file"
fi

echo ""
echo "Version successfully updated to: $new_version"
echo "Next steps for release:"
if [[ -f "$root_version_file" ]]; then
    echo "  1. git add agent/VERSION VERSION"
else
    echo "  1. git add agent/VERSION"
fi
echo "  2. git commit -m \"构建: 更新版本到 $new_version\""
echo "  3. git tag -a \"v$new_version\" -m \"Release v$new_version\""
echo "  4. ./linux_release_build.sh (or AGENTXX_PACKAGE_RELEASE=1 ./linux_release_build.sh)"
