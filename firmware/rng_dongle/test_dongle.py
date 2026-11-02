#!/usr/bin/env python3
"""
test_dongle.py —— RNG 最小固件（rng_dongle）验收脚本

用法：
    py -3.12 firmware/rng_dongle/test_dongle.py                # 默认 COM9 / 115200
    py -3.12 firmware/rng_dongle/test_dongle.py --port COM9 --bytes 200000

测的六件事（对应发布前必须过的关）：
  1. 开机应答延迟：从 open() 到第一个 $!PONG 的耗时（GUI 固件约 25 s，本固件目标 <1 s）
  2. $?VER：能报出固件标识（GUI 固件不答这条，可据此区分刷的是哪一版）
  3. $?RND：头帧 XOR 校验 + 定长负载完整性
  4. $?STAT：总字节 / 错误数 / 开机自检位
  5. 吞吐 + 单局取数延迟（每局 5 字节）
  6. 大批量取样落盘，供 rng_tests.py 做统计检验

⚠ 开串口必须先 dtr=True / rts=False：CH340 的 DTR 接 MCU 的 BOOT0，
  顺序反了会有一次 NRST 低脉冲 / 进 ISP，板子不放固件（见 docs/RNG_COM9_PLAN.md §2）。
"""
from __future__ import annotations

import argparse
import time

import serial


def open_port(dev: str, baud: int = 115200, timeout: float = 0.5) -> serial.Serial:
    s = serial.Serial()
    s.port = dev
    s.baudrate = baud
    s.timeout = timeout
    s.dsrdtr = False
    s.rtscts = False
    s.dtr = True          # BOOT0 = 低 → 运行态
    s.rts = False         # NRST 保持高
    s.open()
    return s


def ask(s: serial.Serial, cmd: bytes, tries: int = 5) -> bytes:
    for _ in range(tries):
        s.reset_input_buffer()
        s.write(cmd)
        line = s.read_until(b"\r\n")
        if line:
            return line
        time.sleep(0.05)
    return b""


def read_rnd(s: serial.Serial, n: int) -> tuple[bytes, bool]:
    s.reset_input_buffer()
    s.write(b"$?RND,%d\r\n" % n)
    hdr = s.read_until(b"\r\n")
    if not hdr:
        return b"", False

    star = hdr.rfind(b"*")
    if star < 0:
        return b"", False

    prefix, given = hdr[:star], hdr[star + 1:star + 3]
    x = 0
    for b in prefix:            # ⚠ XOR 覆盖 "$!RND,<n>" 全串（含 '$'）
        x ^= b
    ok = ("%02X" % x).encode() == given.upper()

    got = bytearray()
    deadline = time.time() + 5.0
    while len(got) < n and time.time() < deadline:
        chunk = s.read(n - len(got))
        if not chunk:
            break
        got += chunk
    return bytes(got), ok and len(got) == n


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM9")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--bytes", type=int, default=200_000, help="统计检验取样字节数")
    ap.add_argument("--out", default="_dongle_sample.bin")
    a = ap.parse_args()

    fails = 0

    def check(name: str, cond: bool, extra: str = "") -> None:
        nonlocal fails
        print(("  PASS  " if cond else "  FAIL  ") + name + (("  -> " + extra) if extra else ""))
        if not cond:
            fails += 1

    print("== 1) 打开串口 + 开机应答延迟 ==")
    t0 = time.time()
    s = open_port(a.port, a.baud)
    t_open = time.time() - t0

    t1 = time.time()
    pong = b""
    for _ in range(60):                       # 最多等 3 s
        s.reset_input_buffer()
        s.write(b"$?PING\r\n")
        pong = s.read_until(b"\r\n")
        if b"$!PONG" in pong:
            break
        time.sleep(0.05)
    t_pong = time.time() - t1
    print(f"   open() 耗时 {t_open * 1000:.0f} ms；open→首帧 PONG {t_pong * 1000:.0f} ms")
    check("$?PING 有应答", b"$!PONG" in pong, repr(pong[:24]))
    check("开串口后 1 s 内即应答（GUI 固件约 25 s）", t_pong < 1.0, f"{t_pong * 1000:.0f} ms")

    print("== 2) 固件标识 ==")
    ver = ask(s, b"$?VER\r\n")
    print("  ", ver.decode(errors="replace").strip())
    check("$?VER 返回 RNGDONGLE", ver.startswith(b"$!VER,RNGDONGLE"), repr(ver[:32]))

    print("== 3) 单次取数（头帧 XOR + 定长负载）==")
    for n in (1, 5, 64, 512, 4096):
        data, ok = read_rnd(s, n)
        check(f"$?RND,{n} 校验与长度", ok, f"{len(data)} B")

    print("== 4) 诊断计数 ==")
    stat = ask(s, b"$?STAT\r\n")
    print("  ", stat.decode(errors="replace").strip())
    check("$?STAT 格式正确", stat.startswith(b"$!STAT,"), repr(stat[:40]))

    print("== 5) 吞吐与单局延迟（每局 5 字节）==")
    lat = []
    got5 = 0
    for _ in range(50):
        t = time.time()
        d, ok = read_rnd(s, 5)
        if ok:
            got5 += 1
            lat.append((time.time() - t) * 1000)
    lat.sort()
    if lat:
        print(f"   5 B × 50 次：中位 {lat[len(lat)//2]:.1f} ms / p90 {lat[int(len(lat)*0.9)]:.1f} ms")
    check("50 次单局取数全部成功", got5 == 50, f"{got5}/50")

    print(f"== 6) 批量取样 {a.bytes} B ==")
    buf = bytearray()
    t0 = time.time()
    while len(buf) < a.bytes:
        d, ok = read_rnd(s, 4096)
        if not ok:
            print("  ! 一次请求失败，重试")
            continue
        buf += d
    dt = time.time() - t0
    open(a.out, "wb").write(buf[: a.bytes])
    print(f"   {a.bytes} B / {dt:.1f} s → {a.bytes / dt / 1024:.1f} KB/s（串口理论上限 11.5 KB/s）")

    stat2 = ask(s, b"$?STAT\r\n")
    print("  ", stat2.decode(errors="replace").strip())
    fields = stat2.decode(errors="replace").strip().lstrip("$!STAT,").split(",")
    total = int(fields[0]) if len(fields) > 0 and fields[0].isdigit() else -1
    errs = int(fields[1]) if len(fields) > 1 and fields[1].isdigit() else -1
    boot = int(fields[2]) if len(fields) > 2 and fields[2].isdigit() else -1
    check("累计字节数覆盖本次取样", total >= a.bytes, f"total={total}")
    check("SECS/CECS 恢复次数为 0", errs == 0, f"errs={errs}")
    check("开机自检位 = 1（源不卡死）", boot == 1, f"boot={boot}")
    print(f"   样本已写 {a.out}，下一步：py -3.12 rng_tests.py {a.out}")

    s.close()
    print("\n" + ("全部通过" if fails == 0 else f"失败 {fails} 项"))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
