#!/usr/bin/env bash
# Explicitly invoked on the user's Ubuntu 24.04 CVM; no kernel tuning.
set -euo pipefail
if [[ $(uname -s) != Linux || ! -f /etc/os-release ]]; then
    echo '请在 Ubuntu 24.04 CVM 上运行。' >&2
    exit 2
fi
source /etc/os-release
if [[ ${ID:-} != ubuntu || ${VERSION_ID:-} != 24.04 ]]; then
    echo '本依赖安装脚本适用于 Ubuntu 24.04；其他发行版见 docs/13-linux-cvm.md。' >&2
    exit 2
fi
if [[ $EUID -ne 0 ]]; then
    echo '安装系统软件需要管理员权限，请运行：sudo bash tools/linux_setup.sh' >&2
    exit 2
fi
apt-get update
apt-get install -y build-essential cmake ninja-build python3 libsqlite3-dev git perl procps util-linux
if ! apt-get install -y linux-tools-common "linux-tools-$(uname -r)"; then
    echo "基础构建依赖已安装；未能安装内核 $(uname -r) 对应的 perf。请按云厂商内核版本安装 perf，见 docs/13-linux-cvm.md。" >&2
    exit 1
fi
perf --version
