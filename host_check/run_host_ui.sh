#!/usr/bin/env bash
# ===========================================================================
# 宿主 UI 对拍脚本：构建无头宿主并跑三套脚本（home / pages / interact）
#
# 产出 13 张 320×480 的 raw565（小端 uint16 RGB565，与板端整帧镜像同格式，
# 可直接逐字节比较）+ 对应 PNG（便于目视）。
#
# 用法: bash host_check/run_host_ui.sh [输出目录(相对仓库根，默认 host_check/out/current)]
# 要求: 在仓库根运行（或由本脚本自行 cd 过去）；原生 Windows exe 不认 /c 路径，
#       所以输出目录保持为相对路径传给它。
# ===========================================================================
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
H=host_check
OUT="${1:-$H/out/current}"

bash "$H/build_host.sh" >/dev/null

# 选一个真正能跑的 Python：Windows 上 PYTHON 环境变量 / `python3` 常指向失效的
# 转发壳（如 C:\...\Python313-32\python.exe 不存在），所以每个候选都用
# `-c "print(1)"` 验证通过才采用（CI 的 Ubuntu 用 python3）。
PY=
if [ -n "${PYTHON:-}" ] && "$PYTHON" -c "print(1)" >/dev/null 2>&1; then
  PY=$PYTHON
fi
if [ -z "$PY" ]; then
  case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) _py_cands="python python3" ;;
    *)                    _py_cands="python3 python" ;;
  esac
  for cand in $_py_cands; do
    if command -v "$cand" >/dev/null 2>&1 && "$cand" -c "print(1)" >/dev/null 2>&1; then
      PY=$cand
      break
    fi
  done
fi
[ -n "$PY" ] || { echo "找不到可用的 Python（可设 PYTHON=...）"; exit 1; }

for s in home pages interact; do
  mkdir -p "$OUT/$s"
  rm -f "$OUT/$s"/*.raw565 "$OUT/$s"/*.png
  HOST_SCRIPT="$H/ui_scripts/$s.scr" HOST_OUT="$OUT/$s" "$H/build/phone_host.exe" >/dev/null
  for f in "$OUT/$s"/*.raw565; do
    "$PY" "$H/raw565_to_png.py" "$f" "${f%.raw565}.png" 320 480 >/dev/null
  done
done

echo "done -> $OUT"
sha256sum "$OUT"/*/*.raw565
