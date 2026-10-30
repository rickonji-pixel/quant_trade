#!/usr/bin/env bash
# 在 CVM 上本地编译，不复用 Mac 的 CMake 缓存或二进制。
set -euo pipefail
ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
if [[ $(uname -s) != Linux ]]; then
    echo '此脚本用于 Linux/CVM；Mac 请使用原有 CMake 构建命令。' >&2
    exit 2
fi
PYTHON=${PYTHON:-python3}
JOBS=${JOBS:-2}
for tool in cmake ninja c++ "$PYTHON"; do
    command -v "$tool" >/dev/null || { echo "缺少依赖：$tool，见 docs/13-linux-cvm.md" >&2; exit 2; }
done
"$PYTHON" - <<'PY'
import sqlite3, sys
if sys.version_info < (3, 10):
    raise SystemExit('需要 Python >= 3.10；可用 PYTHON=python3.10 bash tools/linux_build.sh 指定解释器。')
if sqlite3.sqlite_version_info < (3, 37):
    raise SystemExit('Python 的 SQLite 运行库需要 >= 3.37。')
print('Python:',sys.version.split()[0], 'SQLite:',sqlite3.sqlite_version)
PY
FLAGS='-O2 -DNDEBUG -g -fno-omit-frame-pointer'
cmake -S "$ROOT" -B "$ROOT/build/linux-o2" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="$FLAGS" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=ON -DQUANT_SANITIZER= \
    -DPython3_EXECUTABLE="$(command -v "$PYTHON")"
cmake --build "$ROOT/build/linux-o2" -j "$JOBS"
cmake -S "$ROOT/benchmark" -B "$ROOT/build/linux-structures-o2" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="$FLAGS" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build "$ROOT/build/linux-structures-o2" -j "$JOBS"
ctest --test-dir "$ROOT/build/linux-o2" --output-on-failure -j 1
printf '\n构建与测试完成。整体服务：%s\n基础结构：%s\n' \
    "$ROOT/build/linux-o2/cpp_trader" "$ROOT/build/linux-structures-o2/structure_benchmark"
