#!/usr/bin/env bash
# ===========================================================================
# 宿主自检总闸门（CI 用）：构建 → --selftest → UI 脚本两遍确定性比对
#
# 与 CI 的固件可复现性是互补的两道门：
#   - 固件哈希闸门：干净环境产物 == 板上固件（逐字节）；
#   - 本脚本：同一份 phone_shell 源码在宿主桩下的界面逻辑（selftest）与
#     三套 UI 脚本导出的 13 张 320×480 raw565 全部通过、且两次运行逐字节相同。
#
# 输出一律落在 build/ 下（被 .gitignore 忽略），不污染 host_check/out。
# ===========================================================================
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
H=host_check

bash "$H/build_host.sh" >/dev/null

# ---- 1. 界面逻辑自检 ----
set +e
SELF_OUT=$("$H/build/phone_host.exe" --selftest 2>&1)
SELF_RC=$?
set -e
echo "$SELF_OUT"
if [ "$SELF_RC" -ne 0 ] || ! echo "$SELF_OUT" | grep -q "phone_shell selftest: OK"; then
  echo "FAIL: --selftest rc=$SELF_RC"
  exit 1
fi
echo "OK: --selftest 0 失败 (rc=0)"

# ---- 2. 三套 UI 脚本：两遍，逐字节确定性 + 帧格式检查 ----
OUT1=build/host_ci_run1
OUT2=build/host_ci_run2
rm -rf "$OUT1" "$OUT2"
bash "$H/run_host_ui.sh" "$OUT1" >/dev/null
bash "$H/run_host_ui.sh" "$OUT2" >/dev/null

n=$(ls "$OUT1"/*/*.raw565 | wc -l | tr -d ' ')
if [ "$n" != "13" ]; then
  echo "FAIL: 期望 13 张 raw565，实际 $n"
  exit 1
fi
for f in "$OUT1"/*/*.raw565; do
  rel=${f#"$OUT1"/}
  sz=$(stat -c %s "$f")
  if [ "$sz" != "307200" ]; then
    echo "FAIL: 尺寸不对 $rel ($sz != 307200)"
    exit 1
  fi
  if ! cmp -s "$f" "$OUT2/$rel"; then
    echo "FAIL: 两次运行不一致 $rel"
    exit 1
  fi
done
echo "OK: 13/13 raw565，两次运行逐字节相同"
sha256sum "$OUT1"/*/*.raw565 | sed "s#  $OUT1/#  #" | sort -k2
