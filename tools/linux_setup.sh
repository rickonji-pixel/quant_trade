#!/usr/bin/env bash
# Ubuntu 22.04/24.04 dependencies; no kernel tuning or third-party repositories.
set -euo pipefail
INSTALL_PERF=1
case "${1:-}" in
    '') ;;
    --build-only) INSTALL_PERF=0 ;;
    *) echo '用法：bash tools/linux_setup.sh [--build-only]' >&2; exit 2 ;;
esac
if [[ $# -gt 1 ]]; then
    echo '用法：bash tools/linux_setup.sh [--build-only]' >&2
    exit 2
fi
if [[ $(uname -s) != Linux || ! -f /etc/os-release ]]; then
    echo '请在 Ubuntu 22.04 或 24.04 CVM 上运行。' >&2
    exit 2
fi
source /etc/os-release
printf '检测到发行版：%s；内核：%s\n' "${PRETTY_NAME:-${ID:-unknown} ${VERSION_ID:-unknown}}" "$(uname -r)"
case "${ID:-}:${VERSION_ID:-}" in
    ubuntu:22.04|ubuntu:24.04) ;;
    *)
        echo "暂不支持自动安装：ID=${ID:-unknown}, VERSION_ID=${VERSION_ID:-unknown}。请用 cat /etc/os-release 确认发行版；uname 显示的是内核版本。见 docs/13-linux-cvm.md。" >&2
        exit 2
        ;;
esac
if [[ $EUID -ne 0 ]]; then
    echo '安装系统软件需要管理员权限，请使用 sudo bash tools/linux_setup.sh；仅构建可加 --build-only。' >&2
    exit 2
fi
apt-get update
apt-get install -y build-essential cmake ninja-build python3 libsqlite3-dev git perl procps util-linux
if [[ $INSTALL_PERF -eq 0 ]]; then
    echo '构建依赖安装完成。下一步：bash tools/linux_build.sh'
    exit 0
fi
if ! apt-get install -y linux-tools-common "linux-tools-$(uname -r)"; then
    echo "基础构建依赖已安装，可先运行 bash tools/linux_build.sh；未能安装内核 $(uname -r) 对应的 perf。见 docs/13-linux-cvm.md。" >&2
    exit 1
fi
perf --version
