#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""
命令通道验收 —— **用 PC 冒充 STM32**
=============================================================================
为什么要有这个脚本
-----------------------------------------------------------------------------
命令通道是 STM32 → ESP32 方向。要验收它，本来得先把 STM32 的 TX 接到 ESP32 的
RX 上；但在接线状态未知时去驱动一根不知道接了什么的引脚，是**不该做**的事
（两个推挽驱动器撞在同一条线上会形成直通电流）。

所以换个思路：把命令口临时切到 UART0（CONFIG_UPLINK_CMD_PORT_SAME），
此时 PC 的 COM10 正经 CH340 驱动着 UART0 的 RX(GPIO3) —— **单一驱动源，零风险**。
PC 直接往串口敲 $?PING，就能完整验证对端命令通道的实现是否正确，
包括最麻烦的 $!BD（头帧 + 定长裸负载 + CRC-16）。

    ⚠ 验完必须把 sdkconfig.defaults 改回 UPLINK_CMD_PORT_OTHER 并重烧：
      SAME 只是验收态，出厂必须是 OTHER（见该文件里的注释）。

判据
-----------------------------------------------------------------------------
  ① $?PING  → 收到 $!RS,PING,1,<uptime_ms>
  ② $?WEA   → 收到 $!RS,WEA,1，且随后 30 s 内出现 $WD 天气帧
  ③ $?WGET  → 收到 $!BD,<id>,<len>,<crc16> 且**恰好收到 len 字节负载**，
              负载的 CRC-16 与头帧声明一致，且与 PC 自己抓的同一 URL 内容
              逐字节相同（截断到 len）

用法
-----------------------------------------------------------------------------
  python tools/cmd_check.py --port COM10
  python tools/cmd_check.py --port COM10 --url http://example.com
  python tools/cmd_check.py --port COM10 --skip-wget
"""

import argparse
import binascii
import sys
import time
import urllib.request

try:
    import serial
except ImportError:
    print("需要 pyserial：用 IDF 的 venv python 跑本脚本")
    sys.exit(2)


# ----------------------------- 协议工具 ------------------------------------ #

def xor8(text):
    """对 '?<CMD>[,<args>]' 这一段逐字节 XOR（不含 '$'、'*'）"""
    x = 0
    for ch in text.encode("utf-8"):
        x ^= ch
    return x


def build_cmd(text, crlf=True):
    """'$?<CMD>,...*HH\\r\\n'"""
    return "$%s*%02X%s" % (text, xor8(text), "\r\n" if crlf else "")


def crc16_ccitt(data):
    """CRC-16/CCITT-FALSE：poly 0x1021，初值 0xFFFF。与固件逐位一致。"""
    c = 0xFFFF
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if (c & 0x8000) else (c << 1) & 0xFFFF
    return c


def parse_bd_header(line):
    """'$!BD,<id>,<len>,<crc16>*HH' → (id, len, crc16, xor_ok)"""
    if not line.startswith("$!BD,"):
        return None
    star = line.find("*")
    if star < 0:
        return None
    body = line[1:star]
    claimed = line[star + 1:star + 3]
    ok = (("%02X" % xor8(body)) == claimed.upper())
    f = body.split(",")
    if len(f) < 4:
        return None
    try:
        return int(f[1]), int(f[2]), int(f[3], 16), ok
    except ValueError:
        return None


# ----------------------------- 串口会话 ------------------------------------ #

class Session(object):
    """一边收字节一边攒，支持「按行」与「按长度」两种收取模式。"""

    def __init__(self, ser):
        self.ser = ser
        self.buf = bytearray()
        self.lines = []          # 已收下的完整行（bytes）

    def pump(self, seconds):
        """收 seconds 秒，把能切出来的行放进 self.lines"""
        end = time.time() + seconds
        while time.time() < end:
            n = self.ser.in_waiting
            chunk = self.ser.read(n if n else 1)
            if chunk:
                self.buf += chunk
                self._split()
            else:
                time.sleep(0.01)
        return self.lines

    def _split(self):
        while True:
            i = self.buf.find(b"\n")
            if i < 0:
                break
            line = bytes(self.buf[:i]).rstrip(b"\r")
            del self.buf[:i + 1]
            self.lines.append(line)

    def drain_lines(self):
        out = self.lines
        self.lines = []
        return out

    def read_exact(self, n, seconds):
        """恰好收 n 个字节（$!BD 的裸负载）。不够返回 None。"""
        end = time.time() + seconds
        while len(self.buf) < n and time.time() < end:
            w = self.ser.in_waiting
            chunk = self.ser.read(w if w else 1)
            if chunk:
                self.buf += chunk
            else:
                time.sleep(0.005)
        if len(self.buf) < n:
            return None
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out


def wait_for_prefix(sess, prefix, seconds):
    """等到出现以 prefix 开头的行，返回该行；超时返回 None"""
    end = time.time() + seconds
    while time.time() < end:
        sess.pump(0.2)
        for ln in sess.drain_lines():
            s = ln.decode("utf-8", "replace")
            if s.startswith(prefix):
                return s
    return None


# ------------------------------- 用例 -------------------------------------- #

def case_ping(sess, ser, tries=3):
    print("=" * 70)
    print("① $?PING  握手")
    frame = build_cmd("?PING")
    for i in range(1, tries + 1):
        print("   第 %d 次发送: %s" % (i, frame.strip()))
        sess.drain_lines()
        ser.write(frame.encode())
        r = wait_for_prefix(sess, "$!RS,PING,", 5.0)
        if r is not None:
            print("   收到: %s" % r)
            ok = r.startswith("$!RS,PING,1,")
            print("   [%s] PING 握手" % ("PASS" if ok else "FAIL"))
            return ok
    print("   [FAIL] %d 次都没收到 $!RS,PING —— 对端没在听，或命令口配错了" % tries)
    return False
    print("   收到: %s" % r)
    ok = r.startswith("$!RS,PING,1,")
    print("   [%s] PING 握手" % ("PASS" if ok else "FAIL"))
    return ok


def case_weather(sess, ser):
    print("=" * 70)
    print("② $?WEA  开机主动拉天气（受理回执 + 真的等到 $WD）")
    frame = build_cmd("?WEA")
    print("   发送: %s" % frame.strip())
    sess.drain_lines()
    ser.write(frame.encode())
    r = wait_for_prefix(sess, "$!RS,WEA,", 5.0)
    if r is None:
        print("   [FAIL] 5 s 内没有收到 $!RS,WEA")
        return False
    print("   收到: %s" % r)
    f = r.split("*")[0].split(",")
    rc = int(f[2]) if len(f) > 2 else 0
    if rc <= 0:
        print("   [FAIL] 对端不受理（rc=%d，通常 = WiFi 没连上）" % rc)
        return False
    wd = wait_for_prefix(sess, "$WD,", 30.0)
    if wd is None:
        print("   [FAIL] 已受理但 30 s 内没等到 $WD")
        return False
    print("   收到: %s" % wd)
    print("   [PASS] 主动拉天气")
    return True


def case_wget(sess, ser, url):
    print("=" * 70)
    print("③ $?WGET  通用 HTTP 通道（头帧 + 定长裸负载 + CRC-16）")
    frame = build_cmd("?WGET,1,%s" % url)
    print("   发送: %s" % frame.strip()[:96])
    sess.drain_lines()
    ser.write(frame.encode())

    # --- 头帧 ---
    hdr = None
    end = time.time() + 20.0
    while time.time() < end:
        sess.pump(0.2)
        for ln in sess.drain_lines():
            s = ln.decode("utf-8", "replace")
            if s.startswith("$!BD,"):
                hdr = s
                break
            if s.startswith("$!RS,WGET,"):
                print("   [FAIL] 对端回的是失败响应: %s" % s)
                return False
        if hdr:
            break
    if hdr is None:
        print("   [FAIL] 20 s 内没收到 $!BD 头帧")
        return False

    parsed = parse_bd_header(hdr)
    if parsed is None:
        print("   [FAIL] 头帧解析不了: %s" % hdr)
        return False
    bid, blen, bcrc, xor_ok = parsed
    print("   头帧: %s" % hdr)
    print("   id=%d  len=%d  crc=0x%04X  XOR=%s" % (bid, blen, bcrc, "OK" if xor_ok else "BAD"))
    if not xor_ok:
        print("   [FAIL] 头帧 XOR 不对")
        return False

    # --- 裸负载：按长度收 ---
    payload = sess.read_exact(blen, 20.0)
    if payload is None:
        print("   [FAIL] 只收到 %d/%d 字节负载（超时）" % (len(sess.buf), blen))
        return False
    print("   负载: %d 字节，实际 CRC=0x%04X" % (len(payload), crc16_ccitt(payload)))
    if crc16_ccitt(payload) != bcrc:
        print("   [FAIL] CRC 不匹配（声明 0x%04X）" % bcrc)
        return False

    # --- 与 PC 自己抓的同一 URL 比对 ---
    ok = True
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "cmd-check/1.0"})
        ref = urllib.request.urlopen(req, timeout=15).read()
        n = min(len(ref), blen)
        if ref[:n] == payload[:n]:
            print("   [PASS] 与 PC 抓取内容逐字节一致（比对前 %d 字节，PC 侧总长 %d）"
                  % (n, len(ref)))
        else:
            ok = False
            diff = sum(1 for a, b in zip(ref[:n], payload[:n]) if a != b)
            print("   [FAIL] 与 PC 抓取内容不一致：%d/%d 字节不同" % (diff, n))
            print("     PC : %s" % binascii.hexlify(ref[:48]).decode())
            print("     板 : %s" % binascii.hexlify(payload[:48]).decode())
    except Exception as e:
        print("   [跳过内容比对] PC 抓不到该 URL: %s" % e)
    return ok


# ------------------------------- 主流程 ------------------------------------ #

def main():
    ap = argparse.ArgumentParser(description="命令通道验收（PC 冒充 STM32）")
    ap.add_argument("--port", default="COM10", help="帧口/命令口所在的串口（默认 COM10）")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--url", default="http://t.weather.sojson.com/api/weather/city/101010100",
                    help="WGET 用例要取的 URL")
    ap.add_argument("--skip-wget", action="store_true")
    args = ap.parse_args()

    print("命令通道验收 —— PC 冒充 STM32，端口 %s @ %d" % (args.port, args.baud))
    print("⚠ 对端必须烧的是 CONFIG_UPLINK_CMD_PORT_SAME 的固件，否则收不到命令")

    ser = serial.Serial(args.port, args.baud, timeout=0.2)
    ser.dtr = False
    ser.rts = False
    time.sleep(0.3)
    ser.reset_input_buffer()

    # 预热：刚烧完或刚复位时 app_main 还没跑到 uplink_uart_init()，
    # 这时候发出的命令 UART 驱动还没装好，必然丢失（实测第 1 次 PING 就是这样丢的）。
    print("预热 5 s（等对端跑到 app_main）...")
    time.sleep(5.0)
    ser.reset_input_buffer()

    sess = Session(ser)
    results = []
    try:
        results.append(("PING", case_ping(sess, ser)))
        results.append(("WEA", case_weather(sess, ser)))
        if not args.skip_wget:
            results.append(("WGET", case_wget(sess, ser, args.url)))
    finally:
        ser.close()

    print("=" * 70)
    bad = [n for n, ok in results if not ok]
    for n, ok in results:
        print("  %-6s %s" % (n, "PASS" if ok else "FAIL"))
    if bad:
        print("[FAIL] 命令通道有未通过项: %s" % ", ".join(bad))
        sys.exit(1)
    print("[PASS] 命令通道三个用例全部通过")
    sys.exit(0)


if __name__ == "__main__":
    main()
