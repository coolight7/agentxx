#!/usr/bin/env bash
# 受检模块失败操作序列的自动缩短，算法是 ddmin
#
# 做什么：给一份操作文件，首行是 `module <模块名>`，其后每行一个操作。脚本反复删掉一段操作，
# 用 Lean 模型的 gen_vectors --expects 与 C++ 模块的 agentxx_test --verify-eval 各算一遍，
# 只要两边结果仍然不一致就保留更短的序列，最后打印最短的失败序列与不一致的那一行。
#
# 说明：
#   - 操作文件的写法见 agent/test/lean/GenVectors.lean 的 `--expects`；
#     agentxx_test state_machine 失败时会把失败段写到临时目录的 agentxx_verify_repro_*.txt
#   - 每次求值各调用一次 lake exe 与 agentxx_test，--max-runs 限制最多跑多少次求值
#
# 用法：
#   agent/script/verify_shrink.sh --ops repro.txt
#   agent/script/verify_shrink.sh --ops repro.txt --out minimal.txt
set -euo pipefail

ops_file=""
out_file=""
test_exe=""
max_runs=200

while [ $# -gt 0 ]; do
  case "$1" in
    --ops) ops_file="${2:-}"; shift 2 ;;
    --out) out_file="${2:-}"; shift 2 ;;
    --test-exe) test_exe="${2:-}"; shift 2 ;;
    --max-runs) max_runs="${2:-}"; shift 2 ;;
    -h|--help)
      echo "用法: verify_shrink.sh --ops <操作文件> [--out <输出文件>] [--test-exe <agentxx_test>] [--max-runs N]"
      exit 0
      ;;
    *)
      if [ -z "$ops_file" ]; then
        ops_file="$1"
        shift
      else
        echo "[verify_shrink] 未知参数: $1" >&2
        exit 2
      fi
      ;;
  esac
done
if [ -z "$ops_file" ]; then
  echo "[verify_shrink] 需要操作文件，用 --ops <文件> 指定" >&2
  exit 2
fi
if [ ! -f "$ops_file" ]; then
  echo "[verify_shrink] 打不开操作文件: $ops_file" >&2
  exit 2
fi

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
agent_dir="$(cd "$script_dir/.." && pwd)"
lean_dir="$agent_dir/test/lean"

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
  echo "[verify_shrink] 找不到 lake，需要 Lean 4 工具链: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH" >&2
  exit 1
fi

if [ -z "$test_exe" ]; then
  for candidate in \
    "$agent_dir/build/linux-debug/exec/agentxx_test" \
    "$agent_dir/build/linux-release/exec/agentxx_test" \
    "$agent_dir/build/macos-debug/exec/agentxx_test" \
    "$agent_dir/build/macos-release/exec/agentxx_test"
  do
    if [ -x "$candidate" ]; then
      test_exe="$candidate"
      break
    fi
  done
fi
if [ -z "$test_exe" ] || [ ! -x "$test_exe" ]; then
  echo "[verify_shrink] 找不到 agentxx_test，或它不可执行，用 --test-exe 指定" >&2
  exit 1
fi

# 读操作文件：`module mX` 行定模块，其余行去掉 `| 预期` 后留下操作文本
module=""
ops=()
while IFS= read -r raw; do
  t="$(printf '%s' "$raw" | sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//')"
  [ -z "$t" ] && continue
  case "$t" in \#*) continue ;; esac
  read -r -a words <<< "$t"
  if [ "${#words[@]}" -eq 2 ] && [ "${words[0]}" = "module" ]; then
    module="${words[1]}"
    continue
  fi
  t="${t%%|*}"
  t="$(printf '%s' "$t" | sed -e 's/[[:space:]]*$//')"
  [ -z "$t" ] && continue
  ops+=("$t")
done < "$ops_file"
if [ -z "$module" ]; then
  echo "[verify_shrink] $ops_file 缺少首行 'module <模块名>'" >&2
  exit 2
fi

tmp_root="$(mktemp -d)"
trap 'rm -rf "$tmp_root"' EXIT
ops_tmp="$tmp_root/ops.txt"
out_dir="$tmp_root/out"
runs=0

write_ops() {
  {
    printf 'module %s\n' "$module"
    if [ "$#" -gt 0 ]; then printf '%s\n' "$@"; fi
  } > "$ops_tmp"
}

# 两边各算一遍：不一致返回 0，一致或某一边算不出来时返回 1
mismatch() {
  runs=$((runs + 1))
  write_ops "$@"
  if ! ( cd "$lean_dir" && "$lake" exe gen_vectors "$out_dir" --expects "$ops_tmp" > /dev/null ); then
    return 1
  fi
  if ! "$test_exe" --verify-eval "$ops_tmp" > "$tmp_root/cpp_raw.txt"; then
    return 1
  fi
  grep -v '^#' "$out_dir/expects.txt" | sed -e 's/[[:space:]]*$//' > "$tmp_root/lean.txt" || true
  sed -e 's/[[:space:]]*$//' "$tmp_root/cpp_raw.txt" > "$tmp_root/cpp.txt"
  ! cmp -s "$tmp_root/lean.txt" "$tmp_root/cpp.txt"
}

if ! mismatch "${ops[@]}"; then
  echo "[verify_shrink] 这份操作序列两边结果一致，没有可缩短的失败"
  exit 1
fi

# ddmin：把序列切成 n 段，逐段删除，还能复现就留下更短的，并把 n 减小；
# 一轮都删不掉时把分块变细，n 翻倍，直到每块只有一步
cur=("${ops[@]}")
n=2
while [ "${#cur[@]}" -ge 2 ] && [ "$runs" -lt "$max_runs" ]; do
  count=${#cur[@]}
  chunk=$(( (count + n - 1) / n ))
  reduced=0
  i=0
  while [ "$i" -lt "$n" ]; do
    start=$(( i * chunk ))
    if [ "$start" -ge "$count" ]; then break; fi
    end=$(( start + chunk ))
    if [ "$end" -gt "$count" ]; then end=$count; fi
    cand=()
    j=0
    while [ "$j" -lt "$count" ]; do
      if [ "$j" -lt "$start" ] || [ "$j" -ge "$end" ]; then
        cand+=("${cur[$j]}")
      fi
      j=$((j + 1))
    done
    if mismatch "${cand[@]}"; then
      cur=("${cand[@]}")
      if [ "$n" -gt 2 ]; then n=$((n - 1)); fi
      reduced=1
      break
    fi
    i=$((i + 1))
    if [ "$runs" -ge "$max_runs" ]; then break; fi
  done
  if [ "$reduced" -eq 0 ]; then
    if [ "$n" -ge "${#cur[@]}" ]; then break; fi
    n=$((n * 2))
    if [ "$n" -gt "${#cur[@]}" ]; then n=${#cur[@]}; fi
  fi
done

write_ops "${cur[@]}"
( cd "$lean_dir" && "$lake" exe gen_vectors "$out_dir" --expects "$ops_tmp" > /dev/null )
grep -v '^#' "$out_dir/expects.txt" | sed -e 's/[[:space:]]*$//' > "$tmp_root/lean.txt" || true
"$test_exe" --verify-eval "$ops_tmp" | sed -e 's/[[:space:]]*$//' > "$tmp_root/cpp.txt"

echo "[verify_shrink] 最短失败序列，${#cur[@]} 步，求值 $runs 次:"
echo "module $module"
if [ "${#cur[@]}" -gt 0 ]; then printf '%s\n' "${cur[@]}"; fi
diff_out="$(diff "$tmp_root/lean.txt" "$tmp_root/cpp.txt" || true)"
if [ -n "$diff_out" ]; then
  echo "[verify_shrink] 两边结果不一致，< 是模型，> 是实现:"
  printf '%s\n' "$diff_out"
fi
if [ -n "$out_file" ]; then
  {
    printf 'module %s\n' "$module"
    if [ "${#cur[@]}" -gt 0 ]; then printf '%s\n' "${cur[@]}"; fi
  } > "$out_file"
  echo "[verify_shrink] 已写到 $out_file"
fi
