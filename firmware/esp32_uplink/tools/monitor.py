#!/usr/bin/env python3
"""
抓取 ESP32 串口日志（带超时，适合自动化 / 无人值守）。

用法:
    python tools/monitor.py --port COM8 --seconds 25

为什么不用 idf.py monitor：
  - 它是交互式的，退出要按 Ctrl+]，自动化里会一直挂着。

为什么打开串口后要手动动 DTR/RTS：
  - 打开串口后要手动设定 DTR/RTS：CH340 与 ESP32 之间接了自动复位电路
    （RTS→EN，DTR→GPIO0，与 esptool 同一套约定）。串口打开时这两个信号的电平
    不确定，可能把芯片一直摁在复位态，于是"能连上但一个字符都收不到"。
  - 默认做一次干净的正常启动复位：把 EN 拉低再放开，全程 **不拉低 GPIO0**
    （避免误入下载模式），复刻 esptool hard reset 的收尾电平（DTR=0, RTS=0）。

⚠️ 关于 --no-reset 的真实语义（已实测更正）
  在这类带自动复位电路的板上，**"打开串口"这个动作本身就会拉 EN → 芯片照样复位**，
  所以 --no-reset **并不能**保住芯片当前的运行现场。
  它的实际作用只是：不再额外发那一次显式的复位脉冲。
  实测证据：用 --no-reset 抓取时，日志里仍出现 `已运行=5 s` 这类从零起算的计时，
  说明芯片确实重新启动过。想读"当前现场"就不要靠这个参数，改看下面这招 ——
  把抓取窗口开长一点，等状态任务自己按周期（默认 30 s）上报即可。
"""

import argparse
import datetime
import os
import re
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial。请用 IDF 自带的 python 运行："
             "C:\\Espressif\\tools\\python\\v6.0.1\\venv\\Scripts\\python.exe")


# 关键标记 → 说明
MARKERS = [
    ("WiFi 连接成功",        "✅ 拿到了 IP"),
    ("[状态] 已连接",        "✅ 状态任务报告已连接"),
    ("本次扫描共发现",       "ℹ️  扫描到 AP"),
    ("目标 SSID",            "ℹ️  扫到了目标 SSID"),
    ("扫描列表里没有",       "⚠️  扫描里看不到目标 SSID"),
    ("连接断开",             "⚠️  出现断开"),
    ("NO_AP_FOUND",          "❌ 没找到该 SSID"),
    ("4WAY_HANDSHAKE_TIMEOUT", "❌ 握手超时（多半密码错）"),
    ("AUTH_FAIL",            "❌ 认证失败"),
    ("Guru Meditation",      "💥 崩溃"),
    ("abort()",              "💥 abort"),
    ("assert failed",        "💥 断言失败"),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM8")
    # 2026-10-09：帧口(UART0/GPIO1)被 uplink_uart_init() 重配到 921600，
    # 因此 **app 阶段的日志是 921600**。ROM(74880) 与 bootloader 阶段仍是 115200，
    # 那一段在这个波特率下是乱码 —— 正常，不是故障。要看那一段用 --baud 115200。
    ap.add_argument("--baud", type=int, default=921600)
    ap.add_argument("--seconds", type=float, default=20.0, help="抓取时长（秒）")
    ap.add_argument("--no-reset", action="store_true",
                    help="不发显式的复位脉冲（注意：打开串口本身仍会复位芯片，"
                         "见文件头说明）")
    ap.add_argument("--quiet", action="store_true", help="不实时打印，只在结束时给摘要")
    args = ap.parse_args()

    try:
        ser = serial.Serial(args.port, args.baud, timeout=0.1)
    except Exception as e:  # noqa: BLE001
        print(f"打开 {args.port} 失败: {e}", file=sys.stderr)
        return 1

    log_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "logs")
    os.makedirs(log_dir, exist_ok=True)
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    log_path = os.path.abspath(os.path.join(log_dir, f"monitor-{stamp}.log"))

    text = ""
    try:
        if args.no_reset:
            ser.dtr = False
            ser.rts = False
        else:
            # EN 拉低 → 复位；GPIO0 全程保持高 → 正常从 flash 启动
            ser.dtr = False
            ser.rts = True
            time.sleep(0.15)
            ser.rts = False
            time.sleep(0.05)

        t0 = time.time()
        while time.time() - t0 < args.seconds:
            chunk = ser.read(8192)
            if not chunk:
                continue
            piece = chunk.decode("utf-8", errors="replace")
            text += piece
            if not args.quiet:
                sys.stdout.write(piece)
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        ser.close()

    with open(log_path, "w", encoding="utf-8") as f:
        f.write(text)

    # ---- 摘要（用独立计数判断，不做"有无匹配"的模糊判断）----
    lines = [l.rstrip() for l in text.replace("\r\n", "\n").replace("\r", "\n").split("\n")]
    print("\n" + "=" * 66)
    print(f"抓取 {args.seconds:.0f} 秒，共 {len(lines)} 行，{len(text)} 字节")
    print(f"原始日志: {log_path}")
    print("-" * 66)
    for key, meaning in MARKERS:
        n = sum(1 for l in lines if key in l)
        if n:
            print(f"  {n:3d} 次  {meaning}   [{key}]")
    print("=" * 66)

    # 单独把最有价值的两行原文挑出来
    for pat in (r"IP\s+:", r"目标 SSID.*(在扫描列表中|扫描列表里没有)"):
        for l in lines:
            if re.search(pat, l):
                print("  >", l.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
