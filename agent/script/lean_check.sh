#!/usr/bin/env bash
# Lean 4 模型证明与测试向量生成（独立脚本；不进普通构建，也不进 CI）
#
# 做什么：
#   1. lake build 机检 agent/test/lean 下的全部模型与证明（0 error 0 warning）
#   2. lake exe gen_vectors 重新生成 agent/test/fixtures/state_machine/*.txt
#      （C++ 测试 agentxx_test state_machine 回放这些向量）
#   3. -c/--check 模式下不覆盖仓库里的文件，只比对是否一致
#
# 用法：
#   agent/script/lean_check.sh
#   agent/script/lean_check.sh --check
#
# Lean 工具链查找顺序：$AGENTXX_LEAN_BIN → PATH → $HOME/.elan/bin → /opt/lean/bin
set -euo pipefail

CHECK=0
for arg in "$@"; do
  case "$arg" in
    -c|--check) CHECK=1 ;;
    *)
      echo "[lean_check] 未知参数: $arg" >&2
      exit 2
      ;;
  esac
done

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
agent_dir="$(cd "$script_dir/.." && pwd)"
lean_dir="$agent_dir/test/lean"
fixture_dir="$agent_dir/test/fixtures/state_machine"

lake=""
for candidate in \
  "${AGENTXX_LEAN_BIN:-}/lake" \
  "$(command -v lake 2>/dev/null || true)" \
  "$HOME/.elan/bin/lake" \
  "/opt/lean/bin/lake"
do
  if [ -n "$candidate" ] && [ -x "$candidate" ]; then
    lake="$candidate"
    break
  fi
done

if [ -z "$lake" ]; then
  echo "[lean_check] 找不到 lake（Lean 4 工具链）: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH" >&2
  exit 1
fi
echo "[lean_check] lake = $lake"

cd "$lean_dir"

echo "[lean_check] lake build"
"$lake" build

if [ "$CHECK" = "1" ]; then
  tmp="$(mktemp -d)"
  "$lake" exe gen_vectors "$tmp"
  diff_found=0
  for file in "$tmp"/*; do
    name="$(basename "$file")"
    if [ ! -f "$fixture_dir/$name" ]; then
      echo "[lean_check] 缺少生成物: $fixture_dir/$name"
      diff_found=1
      continue
    fi
    if ! diff -q "$file" "$fixture_dir/$name" > /dev/null; then
      echo "[lean_check] 生成物与仓库不一致: $fixture_dir/$name"
      diff_found=1
    fi
  done
  rm -rf "$tmp"
  if [ "$diff_found" = "1" ]; then
    echo "[lean_check] 请运行不带 --check 的本脚本重新生成测试向量并提交"
    exit 1
  fi
  echo "[lean_check] 测试向量与仓库一致"
else
  echo "[lean_check] 生成测试向量"
  "$lake" exe gen_vectors "$fixture_dir"
fi

echo "[lean_check] 通过"
