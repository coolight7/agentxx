#!/usr/bin/env bash
# 受检模块多种子随机扫描：每个种子生成一套随机操作序列，Lean 模型与 C++ 实现各算一遍再逐行比对
#
# 做什么：
#   1. 用 lake exe gen_vectors 按种子生成各模块的向量文件，内容是随机操作序列
#   2. 去掉每行的 `| 预期结果`，写成操作文件。首行是 `module <模块名>`，写法见 gen_vectors --expects
#   3. Lean 模型跑 `gen_vectors --expects`，C++ 实现跑 `agentxx_test --verify-eval`，逐行比对
#   4. 不一致的序列存到 --out 目录，并调用 verify_shrink.sh 缩到最短
#
# 用法：
#   agent/script/verify_scan.sh
#   agent/script/verify_scan.sh --seed 1,2,3 --steps 300 --tool-steps 200
#   agent/script/verify_scan.sh --test-exe <agentxx_test 路径> --out <目录>
set -euo pipefail

seeds="1,2,3,4,5"
steps=600
tool_steps=400
test_exe=""
out=""
max_shrink=200
no_shrink=0

while [ $# -gt 0 ]; do
  case "$1" in
    --seed) seeds="${2:-}"; shift 2 ;;
    --steps) steps="${2:-}"; shift 2 ;;
    --tool-steps) tool_steps="${2:-}"; shift 2 ;;
    --test-exe) test_exe="${2:-}"; shift 2 ;;
    --out) out="${2:-}"; shift 2 ;;
    --max-shrink) max_shrink="${2:-}"; shift 2 ;;
    --no-shrink) no_shrink=1; shift ;;
    -h|--help)
      echo "用法: verify_scan.sh [--seed 1,2,3] [--steps N] [--tool-steps N] [--test-exe <agentxx_test>] [--out <目录>] [--max-shrink N] [--no-shrink]"
      exit 0
      ;;
    *)
      echo "[verify_scan] 未知参数: $1" >&2
      exit 2
      ;;
  esac
done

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
  echo "[verify_scan] 找不到 lake，需要 Lean 4 工具链: 设置 AGENTXX_LEAN_BIN 或把它放进 PATH" >&2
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
  echo "[verify_scan] 找不到 agentxx_test，先编译，或用 --test-exe 指定" >&2
  exit 1
fi

if [ -z "$out" ]; then
  out="${TMPDIR:-/tmp}/agentxx_verify_scan"
fi
mkdir -p "$out"

modules=(session tool task event extension subscriber)
declare -A module_files=(
  [session]=session_vectors.txt
  [tool]=tool_vectors.txt
  [task]=task_vectors.txt
  [event]=event_vectors.txt
  [extension]=extension_vectors.txt
  [subscriber]=subscriber_vectors.txt
)

tmp_root="$(mktemp -d)"
trap 'rm -rf "$tmp_root"' EXIT
mkdir -p "$tmp_root/expects"

failures=0
compared=0
total_steps=0

IFS=',' read -r -a seed_list <<< "$seeds"
for seed in "${seed_list[@]}"; do
  seed="${seed// /}"
  gen_dir="$tmp_root/gen_$seed"
  mkdir -p "$gen_dir"
  if ! ( cd "$lean_dir" && "$lake" exe gen_vectors "$gen_dir" \
      --seed "$seed" --steps "$steps" --tool-steps "$tool_steps" > /dev/null ); then
    echo "[verify_scan] 种子 $seed: gen_vectors 失败" >&2
    exit 1
  fi
  for module in "${modules[@]}"; do
    vector_file="$gen_dir/${module_files[$module]}"
    if [ ! -f "$vector_file" ]; then
      echo "[verify_scan] 种子 $seed: 缺少 $(basename "$vector_file")"
      failures=$((failures + 1))
      continue
    fi
    ops_path="$tmp_root/ops_$module.txt"
    {
      echo "module $module"
      # 去掉注释、空行与每行的 `| 预期结果`，剩下的就是操作
      while IFS= read -r line || [ -n "$line" ]; do
        t="${line#"${line%%[![:space:]]*}"}"
        t="${t%"${t##*[![:space:]]}"}"
        [ -z "$t" ] && continue
        case "$t" in \#*) continue ;; esac
        case "$t" in
          *"|"*)
            t="${t%%|*}"
            t="${t%"${t##*[![:space:]]}"}"
            ;;
        esac
        [ -n "$t" ] && echo "$t"
      done < "$vector_file"
    } > "$ops_path"

    if ! ( cd "$lean_dir" && "$lake" exe gen_vectors "$tmp_root/expects" \
        --expects "$ops_path" > /dev/null ); then
      echo "[verify_scan] 种子 $seed / $module: gen_vectors --expects 失败"
      failures=$((failures + 1))
      continue
    fi
    compared=$((compared + 1))
    awk '{ sub(/[ \t\r]+$/, ""); print }' "$tmp_root/expects/expects.txt" \
      | grep -v '^#' > "$tmp_root/lean.txt" || true
    if ! "$test_exe" --verify-eval "$ops_path" > "$tmp_root/cpp_raw.txt"; then
      echo "[verify_scan] 种子 $seed / $module: agentxx_test --verify-eval 失败"
      failures=$((failures + 1))
      continue
    fi
    awk '{ sub(/[ \t\r]+$/, ""); print }' "$tmp_root/cpp_raw.txt" > "$tmp_root/cpp.txt"
    lean_n=$(wc -l < "$tmp_root/lean.txt" | tr -d ' ')
    cpp_n=$(wc -l < "$tmp_root/cpp.txt" | tr -d ' ')
    total_steps=$((total_steps + lean_n))
    if [ "$lean_n" = "$cpp_n" ] && diff -q "$tmp_root/lean.txt" "$tmp_root/cpp.txt" > /dev/null; then
      echo "[verify_scan] 种子 $seed / $module: $((lean_n)) 步一致"
      continue
    fi
    failures=$((failures + 1))
    echo "[verify_scan] 种子 $seed / $module: 不一致，模型 $lean_n 行，实现 $cpp_n 行"
    diff -u "$tmp_root/lean.txt" "$tmp_root/cpp.txt" | head -n 20 || true
    repro="$out/scan_${module}_seed${seed}.txt"
    cp "$ops_path" "$repro"
    echo "[verify_scan] 复现文件: $repro"
    if [ "$no_shrink" = "0" ]; then
      bash "$script_dir/verify_shrink.sh" --ops "$repro" \
        --out "$out/min_${module}_seed${seed}.txt" \
        --test-exe "$test_exe" --max-runs "$max_shrink"
    fi
  done
done

if [ "$failures" -gt 0 ]; then
  echo "[verify_scan] $compared 组里有 $failures 组不一致"
  exit 1
fi
echo "[verify_scan] 全部一致，${#seed_list[@]} 个种子 × ${#modules[@]} 个模块，共比对 $total_steps 步"
