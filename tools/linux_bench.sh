#!/usr/bin/env bash
# 无分析器的独立性能基线；与 perf 诊断轮次分开。
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
if [[ $(uname -s) != Linux ]]; then echo '请在 Linux/CVM 运行。' >&2; exit 2; fi
PYTHON=${PYTHON:-python3}
OUT=${1:-"$ROOT/build/cvm-results-$(date +%Y%m%d-%H%M%S)"}
if [[ -e "$OUT" ]]; then echo "拒绝覆盖已有目录：$OUT" >&2; exit 2; fi
mkdir -p -- "$OUT"
OUT=$(cd -- "$OUT" && pwd)
# Do not use /tmp for the databases: it may be tmpfs, masking disk persistence latency.
"$PYTHON" -B "$ROOT/tools/run_structure_benchmarks.py" \
    --binary "$ROOT/build/linux-structures-o2/structure_benchmark" \
    --output "$OUT/structures" --rounds "${ROUNDS:-3}" --count "${COUNT:-10000000}"
"$PYTHON" -B "$ROOT/tools/service_load.py" \
    --binary "$ROOT/build/linux-o2/cpp_trader" --output "$OUT/service" \
    --rates "${RATES:-100,300,600,1000,1500}" --duration "${DURATION:-10}" --warmup "${WARMUP:-2}" \
    --rounds "${ROUNDS:-3}" --ack-delay-ms "${ACK_DELAY_MS:-1}"
printf '\n结果目录：%s\n' "$OUT"
