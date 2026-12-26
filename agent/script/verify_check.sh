#!/usr/bin/env bash
# 受检模块的完整检查（Lean 证明 + 测试向量 + ESBMC 有界检查）
#
# 依次运行 lean_check.sh 与 esbmc_check.sh；不进普通构建，也不进 CI。
# ESBMC 未安装（退出码 2）时只报告跳过，不让整体失败。
#
# 用法：
#   agent/script/verify_check.sh [--check]
set -uo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! "$script_dir/lean_check.sh" "$@"; then
  echo "[verify_check] lean_check 失败" >&2
  exit 1
fi

"$script_dir/esbmc_check.sh"
esbmc_exit=$?
if [ "$esbmc_exit" = "2" ]; then
  echo "[verify_check] 跳过 ESBMC（未安装）"
elif [ "$esbmc_exit" != "0" ]; then
  echo "[verify_check] esbmc_check 失败" >&2
  exit 1
fi

echo "[verify_check] 全部通过"
exit 0
