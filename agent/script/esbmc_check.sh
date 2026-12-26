#!/usr/bin/env bash
# ESBMC 有界检查（独立脚本；不进普通构建，也不进 CI）
#
# 对受检模块的纯转移函数做有界检查：不变量、数组下标、溢出与未定义行为。
# 入口与断言在 agent/test/lean/esbmc/*.cpp；展开步数与结论记录在
# docs/zh-cn/design/verification.md。
#
# 用法：
#   agent/script/esbmc_check.sh
#
# 退出码：0 = 检查通过；1 = 检查失败；2 = 找不到 esbmc（工具未安装）
#
# esbmc 查找顺序：$AGENTXX_ESBMC → PATH
set -euo pipefail

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
agent_dir="$(cd "$script_dir/.." && pwd)"
bmc_dir="$agent_dir/test/lean/esbmc"

# 展开步数：循环 4 步 + 余量（入口里的定长数组长度也是 4，多留几次给循环的收尾条件）
unwind=10

# --ir：用整数算术求解。入口里的状态都是小整数（轮次、代次、步号），整数算术与位向量
# 算术在这些值上结果相同；位向量编码下 Z3 要慢很多（见 verification.md 的 4.2 节）。
# --quiet：不打印循环展开信息，只留断言结果与结论。
solver_args=(--ir --quiet)

esbmc=""
if [ -n "${AGENTXX_ESBMC:-}" ] && [ -x "$AGENTXX_ESBMC" ]; then
  esbmc="$AGENTXX_ESBMC"
elif command -v esbmc > /dev/null 2>&1; then
  esbmc="$(command -v esbmc)"
fi

if [ -z "$esbmc" ]; then
  echo "[esbmc_check] 找不到 esbmc: 安装 ESBMC 后把它放进 PATH，或设置 AGENTXX_ESBMC 指向可执行文件" >&2
  exit 2
fi
echo "[esbmc_check] esbmc = $esbmc"

failed=0
for src in "$bmc_dir"/*.cpp; do
  name="$(basename "$src")"
  echo "[esbmc_check] $name (--unwind $unwind ${solver_args[*]})"
  if ! "$esbmc" "$src" --function main --unwind "$unwind" "${solver_args[@]}"; then
    echo "[esbmc_check] $name 检查失败"
    failed=1
  fi
done

if [ "$failed" != "0" ]; then
  exit 1
fi
echo "[esbmc_check] 通过"
