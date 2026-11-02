#!/usr/bin/env bash
# flash_dongle.sh —— 烧录 RNG 最小固件（FireDAP / SWD）
#
# 用法：
#   bash firmware/rng_dongle/flash_dongle.sh                 # 烧 build-dongle/rng_dongle.elf
#   bash firmware/rng_dongle/flash_dongle.sh --restore       # 回刷完整 GUI 固件镜像
#
# 为什么必须跟一次 reset：
#   probe-rs download 结束后内核停在 halt 状态，不 reset 的话固件根本不会跑，
#   现象是"烧录成功但串口无响应"（本项目已踩过一次，见 docs/DEVELOPMENT_LOG.md:4588）。
set -euo pipefail

CHIP="STM32H743VITx"
PROBE="0416:5021"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BACKUP="${ROOT}/firmware/backup/ymgui-h743-full-20261101.bin"

export PATH="/e/.cargo/bin:${PATH}"

if [[ "${1:-}" == "--restore" ]]; then
    IMG="${BACKUP}"
    [[ -f "${IMG}" ]] || { echo "[FAIL] 找不到回刷镜像：${IMG}" >&2; exit 1; }
    echo "[info] 回刷完整 GUI 固件（约 1.69 MB，预计 ~225 s）"
else
    IMG="${ROOT}/build-dongle/rng_dongle.elf"
    [[ -f "${IMG}" ]] || { echo "[FAIL] 先构建：cmake --build build-dongle" >&2; exit 1; }
    echo "[info] 烧录 RNG 最小固件"
fi

echo "[1/2] download ${IMG}"
probe-rs download --probe "${PROBE}" --chip "${CHIP}" "${IMG}"

echo "[2/2] reset（不 reset 固件不会开始跑）"
probe-rs reset --probe "${PROBE}" --chip "${CHIP}"

echo "[OK] 完成。验收：py -3.12 firmware/rng_dongle/test_dongle.py"
