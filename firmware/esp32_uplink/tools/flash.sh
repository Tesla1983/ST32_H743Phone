#!/usr/bin/env bash
# 烧录到指定串口（默认 COM8）
#
# 注意：刻意 **不接管道**，否则 idf.py 的真实退出码会被管道末端命令覆盖。
set -u

cd "$(dirname "$0")/.." || exit 1
# shellcheck source=idf_env.sh
source tools/idf_env.sh

PORT="${1:-COM8}"
BAUD="${2:-460800}"     # CH340 上 460800 比较稳；想更快可试 921600

echo ">>> 烧录到 $PORT (baud=$BAUD)"
idf -p "$PORT" -b "$BAUD" flash
rc=$?
echo "<<< flash 退出码 = $rc"
exit $rc
