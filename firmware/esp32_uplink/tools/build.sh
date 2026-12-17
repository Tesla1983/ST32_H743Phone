#!/usr/bin/env bash
# 编译工程
#
# 注意：刻意 **不接管道**（不写 `| tail`）。把 idf.py 的输出接进管道会让
# 管道最后一个命令的退出码覆盖 idf.py 的真实退出码，从而把失败读成成功。
set -u

cd "$(dirname "$0")/.." || exit 1
# shellcheck source=idf_env.sh
source tools/idf_env.sh

echo ">>> idf.py build  (IDF_PATH=$IDF_PATH)"
idf build
rc=$?
echo "<<< build 退出码 = $rc"
exit $rc
