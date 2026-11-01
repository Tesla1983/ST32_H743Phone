#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
h743_rng.py — 从 STM32H743 硬件 RNG（COM9 / CH340）拉取认证真随机字节。

依赖：pyserial（系统 Python 3.12 自带）。

识别策略（不写死 COM 号）：
    扫描所有 CH340(V1D:PID=1A86:7523) 端口，逐一发送 $?PING 探测，
    能回 $!PONG 的才是本 RNG 加密狗。这样即使有多块 CH340 也不会认错。

DTR 极性（见用户手册 3.3）：CH340 的 DTR 拉高会置 MCU 的 BOOT0 高 → 进 ISP/bootloader；
    运行时必须保持 DTR 低（BOOT0 低）让固件正常跑。

用法：
    python h743_rng.py 32                 # 拉 32 字节（二进制输出到 stdout）
    python h743_rng.py 64 --hex           # 以 hex 文本输出
    python h743_rng.py --list             # 列出候选 CH340 端口
    python h743_rng.py 256 --port COM9    # 指定端口
"""
import sys
import os
import time
import argparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import serial
import serial.tools.list_ports as lp

CH340_VID = 0x1A86
CH340_PID = 0x7523
BAUD = 115200
REQ_CAP = 4096  # 与固件 RNG_MAX_REQ 一致


def _xor(data: bytes) -> int:
    x = 0
    for b in data:
        x ^= b
    return x


def find_rng_port(preferred=None, timeout=0.6):
    """按行为识别 RNG 加密狗：发 $?PING，回 $!PONG 即命中。"""
    if preferred:
        ports = [p for p in lp.comports() if p.device == preferred]
    else:
        ports = [p for p in lp.comports() if p.vid == CH340_VID and p.pid == CH340_PID]
    for p in ports:
        try:
            ser = serial.Serial(p.device, BAUD, dsrdtr=False, rtscts=False, timeout=timeout)
        except Exception:
            continue
        try:
            # 运行态极性（2026-11-01 实测钉死，与 flash_cube.py 原理图反推相反）：
            #   dtr=True  -> BOOT0 低 = 正常固件运行态（实测：此态回 $!PONG）
            #   dtr=False -> 芯片停在 bootloader/无响应（实测：PING 无应答）
            #   rts=True  -> NRST 低 = 复位；rts=False -> NRST 高 = 运行
            # 坑：pyserial 打开串口时 Windows 默认 rts=True，会立刻把 NRST 拉低复位
            # 芯片；必须显式设 rts=False 释放。释放后芯片从 flash 冷启动，
            # 固件初始化（含 QSPI 字库校验 ~20s+）期间不响应命令，必须等够再 PING。
            ser.dtr = True
            ser.rts = False
            time.sleep(25.0)   # 等固件完整启动（含 QSPI 字库校验）
            for _ in range(6):
                ser.reset_input_buffer()
                ser.write(b"$?PING\r\n")
                # 坑：read_until(expected, size) 第二参是 size（最大读入字节数）不是超时！
                # 传 2.0 只会读 2 字节永远匹配不到 $!PONG。正确：只给 expected，靠
                # 构造时的 timeout 参数控制等待。
                line = ser.read_until(b"\r\n")
                if b"$!PONG" in line:
                    return ser
                time.sleep(0.3)
            ser.close()
        except Exception:
            try:
                ser.close()
            except Exception:
                pass
    return None


class H743RNG:
    def __init__(self, ser=None, port=None):
        self.ser = ser or find_rng_port(port)
        if self.ser is None:
            raise RuntimeError(
                "未找到 H743 RNG 加密狗（无 CH340 端口回应 $!PONG）。\n"
                "请确认板子已烧入含 RNG 服务的固件且以正常模式运行（BOOT0 低）。"
            )
        # 确保运行态（2026-11-01 实测极性）：dtr=True(BOOT0 低) + rts=False(NRST 高)。
        # 注意：rts=True 是 NRST 低=复位，会冻住芯片；必须 rts=False。
        self.ser.dtr = True
        self.ser.rts = False
        self.ser.timeout = 2.0
        time.sleep(0.3)

    def read(self, n, retries=4):
        n = max(1, min(int(n), REQ_CAP))
        last_err = None
        for _ in range(retries):
            try:
                self.ser.reset_input_buffer()
                self.ser.write(("$?RND,%d\r\n" % n).encode())
                # read_until 第二参是 size 不是超时！只给 expected，靠 self.ser.timeout 控制。
                hdr = self.ser.read_until(b"\r\n")
                if b"$!ERR" in hdr:
                    last_err = "device RNG error"
                    time.sleep(0.05)
                    continue
                star = hdr.rfind(b"*")
                if not hdr.startswith(b"$!RND,") or star < 0:
                    last_err = "bad header: %r" % hdr
                    time.sleep(0.05)
                    continue
                prefix, hh = hdr[:star], hdr[star + 1 : star + 3]
                try:
                    given = int(hh, 16)
                except ValueError:
                    last_err = "bad checksum hex"
                    continue
                if _xor(prefix) != given:
                    last_err = "checksum mismatch"
                    continue
                try:
                    m = int(prefix[len(b"$!RND,") :])
                except ValueError:
                    last_err = "bad length field"
                    continue
                m = min(m, REQ_CAP)
                buf = bytearray()
                while len(buf) < m:
                    chunk = self.ser.read(m - len(buf))
                    if not chunk:
                        break
                    buf.extend(chunk)
                if len(buf) == m:
                    return bytes(buf)
                last_err = "short payload %d/%d" % (len(buf), m)
            except Exception as e:
                last_err = "exception: %s" % e
            time.sleep(0.05)
        raise RuntimeError("拉取 RNG 失败: %s" % last_err)

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser(description="从 H743 硬件 RNG 拉取认证真随机字节")
    ap.add_argument("count", nargs="?", type=int, default=32, help="字节数 (1..4096)")
    ap.add_argument("--port", default=None, help="指定串口（默认按行为探测）")
    ap.add_argument("--hex", action="store_true", help="以 hex 文本输出")
    ap.add_argument("--list", action="store_true", help="列出候选 CH340 端口")
    args = ap.parse_args()

    if args.list:
        for p in lp.comports():
            if p.vid == CH340_VID and p.pid == CH340_PID:
                print("%s  VID:PID=%04X:%04X  %s" % (p.device, p.vid or 0, p.pid or 0, p.description))
        return

    rng = H743RNG(port=args.port)
    try:
        data = rng.read(args.count)
    finally:
        rng.close()

    if args.hex:
        print(data.hex())
    else:
        sys.stdout.buffer.write(data)


if __name__ == "__main__":
    main()
