#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
flash_uart.py — 经 CH340(USART1) 走 STM32 系统 bootloader 烧录 H743。

背景（见用户手册 3.3）：CH340 的 DTR 拉高 → MCU 的 BOOT0 高 → 进 ISP/bootloader。
      运行时必须保持 DTR 低（BOOT0 低）。烧录用 DTR 高 + 复位进 bootloader。

流程：
  1) 打开端口，置 DTR 高（BOOT0 高），并尝试用 RTS 脉冲复位（经典 DTR=BOOT0 / RTS=NRST 舞步）。
  2) 发 0x7F 同步，等 0x79(ACK)。若拿到 ACK → bootloader 就绪。
  3) 否则提示：请按板上的 RESET 键（BOOT0 已置高）使其进入 bootloader，再重试。
  4) 就绪后：读 ID → 全片擦除 → 按 256 字节分页写入 → 读回校验 → Go(0x08000000) 运行。

注意：bootloader 是固化的 ROM，不会因烧录失败而变砖；最坏情况是重试或重新进 bootloader。

用法：
    python flash_uart.py COM9 build/ymgui-h743.bin
    python flash_uart.py COM9 build/ymgui-h743.bin --no-verify
    python flash_uart.py --list
"""
import sys
import os
import time
import argparse

import serial
import serial.tools.list_ports as lp

CH340_VID = 0x1A86
CH340_PID = 0x7523
BAUD = 115200
ACK = 0x79
NACK = 0x1F
FLASH_BASE = 0x08000000
WRITE_CHUNK = 256


def _chk(data: bytes) -> int:
    x = 0
    for b in data:
        x ^= b
    return x & 0xFF


class STM32Bootloader:
    def __init__(self, port, baud=BAUD):
        # STM32 系统 bootloader 的 USART 接口固定为 8E1（偶校验），与运行时固件的 8N1 不同
        self.ser = serial.Serial(port, baud, timeout=2.0, parity=serial.PARITY_EVEN,
                                 dsrdtr=False, rtscts=False)
        # 关键：先确保 DTR 低（BOOT0 低），避免一打开就把板子踢进 ISP 之外的怪状态
        self.ser.dtr = False
        self.ser.rts = False

    def close(self):
        try:
            self.ser.close()
        except Exception:
            pass

    # ---- 低层 ----
    def _ack(self, label=""):
        b = self.ser.read(1)
        if not b:
            raise RuntimeError("无响应 (timeout) %s" % label)
        v = b[0]
        if v == ACK:
            return True
        if v == NACK:
            raise RuntimeError("收到 NACK %s" % label)
        raise RuntimeError("非法响应 0x%02X %s" % (v, label))

    def _cmd(self, cmd_byte):
        self.ser.write(bytes([cmd_byte, cmd_byte ^ 0xFF]))
        return self._ack("cmd=0x%02X" % cmd_byte)

    def sync(self, tries=6):
        for _ in range(tries):
            self.ser.write(b"\x7F")
            b = self.ser.read(1)
            if b and b[0] == ACK:
                return True
            time.sleep(0.1)
        return False

    def get_id(self):
        self._cmd(0x02)
        n = self.ser.read(1)[0]  # 字节数-1
        pid = self.ser.read(n + 1)
        self._ack("get_id")
        # 小端？STM32 返回 PID 为 2 字节，通常高字节先到
        return pid

    def erase_all(self):
        # H7 使用扩展擦除命令 0x45；0xFFFF 表示全片擦除（mass erase）
        self._cmd(0x45)
        # 主机->bootloader: 0xFFFF(全片擦除特殊码) + 校验和(= 0xFF ^ 0xFF = 0x00)
        self.ser.write(bytes([0xFF, 0xFF, 0x00]))
        self._ack("erase_all")

    def write_mem(self, addr, data):
        self._cmd(0x31)
        a = addr.to_bytes(4, "big")
        self.ser.write(a + bytes([_chk(a)]))
        self._ack("write_addr")
        ln = (len(data) - 1).to_bytes(1, "big")
        self.ser.write(ln + data + bytes([_chk(ln + data)]))
        self._ack("write_data")

    def read_mem(self, addr, n):
        self._cmd(0x11)
        a = addr.to_bytes(4, "big")
        self.ser.write(a + bytes([_chk(a)]))
        self._ack("read_addr")
        self.ser.write(bytes([(n - 1) & 0xFF, _chk(bytes([(n - 1) & 0xFF]))]))
        self._ack("read_len")
        buf = bytearray()
        while len(buf) < n:
            c = self.ser.read(n - len(buf))
            if not c:
                break
            buf.extend(c)
        return bytes(buf)

    def go(self, addr):
        self._cmd(0x21)
        a = addr.to_bytes(4, "big")
        self.ser.write(a + bytes([_chk(a)]))
        self._ack("go")

    # ---- 高级 ----
    def enter_bootloader(self):
        """置 BOOT0 高并尝试复位进 bootloader。返回是否同步成功。"""
        self.ser.dtr = True  # BOOT0 高
        # 经典舞步：RTS 低→高 产生一次复位（若 RTS 接 NRST 即生效；不接也无妨）
        self.ser.rts = True
        time.sleep(0.05)
        self.ser.rts = False
        time.sleep(0.2)
        if self.sync():
            return True
        # 再试一次（有的板子在 open 时 DTR 已被拉过，补一拍）
        self.ser.dtr = False
        time.sleep(0.05)
        self.ser.dtr = True
        self.ser.rts = True
        time.sleep(0.05)
        self.ser.rts = False
        time.sleep(0.2)
        return self.sync()

    def flash(self, binpath, verify=True):
        with open(binpath, "rb") as f:
            img = f.read()
        print("固件大小: %d 字节" % len(img))

        pid = self.get_id()
        print("器件 ID: %s" % " ".join("%02X" % b for b in pid))

        print("全片擦除 ...")
        self.erase_all()

        print("写入中 ...")
        addr = FLASH_BASE
        total = len(img)
        written = 0
        pos = 0
        while pos < total:
            chunk = img[pos : pos + WRITE_CHUNK]
            if len(chunk) < WRITE_CHUNK:
                chunk = chunk + b"\xFF" * (WRITE_CHUNK - len(chunk))
            self.write_mem(addr, chunk)
            addr += WRITE_CHUNK
            pos += WRITE_CHUNK
            written += WRITE_CHUNK
            if (written // WRITE_CHUNK) % 32 == 0:
                sys.stderr.write("\r  已写 %d / %d 字节" % (written, total))
                sys.stderr.flush()
        sys.stderr.write("\n")

        if verify:
            print("读回校验中 ...")
            addr = FLASH_BASE
            pos = 0
            while pos < total:
                n = min(WRITE_CHUNK, total - pos)
                back = self.read_mem(addr, n)
                if back != img[pos : pos + n]:
                    raise RuntimeError("校验失败 @0x%08X" % addr)
                addr += WRITE_CHUNK
                pos += WRITE_CHUNK
            print("校验通过 ✓")

        print("跳转运行新固件 ...")
        self.ser.dtr = False  # BOOT0 低：以正常模式运行
        self.go(FLASH_BASE)
        print("完成。新固件已在运行（COM9 现可发 $?PING / $?RND,<n>）。")


def main():
    ap = argparse.ArgumentParser(description="经 USART1 bootloader 烧录 H743")
    ap.add_argument("port", nargs="?", default=None, help="串口（默认按 CH340 探测）")
    ap.add_argument("file", nargs="?", default="build/ymgui-h743.bin")
    ap.add_argument("--no-verify", action="store_true")
    ap.add_argument("--wait-file", default=None,
                    help="置 BOOT0 高后轮询该文件；文件出现即视为已手动复位，开始烧录（用于本机无交互场景）")
    ap.add_argument("--list", action="store_true", help="列出候选 CH340 端口")
    args = ap.parse_args()

    if args.list:
        for p in lp.comports():
            if p.vid == CH340_VID and p.pid == CH340_PID:
                print("%s  VID:PID=%04X:%04X  %s" % (p.device, p.vid or 0, p.pid or 0, p.description))
        return

    # 选端口
    port = args.port
    if not port:
        cand = [p.device for p in lp.comports() if p.vid == CH340_VID and p.pid == CH340_PID]
        if not cand:
            print("未找到 CH340 端口。")
            sys.exit(2)
        port = cand[0]
        print("使用端口: %s" % port)

    bl = STM32Bootloader(port)
    try:
        if not bl.enter_bootloader():
            print("\n[需要手动进入 bootloader]")
            print("  CH340 DTR 已拉高（BOOT0 高）。请按一下板上的 RESET 键，")
            print("  板子会进入系统 bootloader。")
            if args.wait_file:
                    print("  已启用自动轮询：请按一下板上的 RESET 键（BOOT0 已为高），")
                    print("  板子进入系统 bootloader 后本工具会自动同步并开始烧录。")
                    import time as _t
                    import os as _os
                    old_to = bl.ser.timeout
                    bl.ser.timeout = 0.3  # 短超时快速探测 0x7F
                    synced = False
                    for _ in range(600):  # 最多 ~20 分钟
                        if bl.sync():
                            synced = True
                            break
                        if _os.path.exists(args.wait_file):
                            try:
                                _os.remove(args.wait_file)
                            except Exception:
                                pass
                        _t.sleep(0.2)
                    bl.ser.timeout = old_to
                    if not synced:
                        print("等待信号文件超时，未进入 bootloader。")
                        bl.close()
                        sys.exit(10)
            else:
                try:
                    input("  按回车继续 ...")
                except EOFError:
                    print("（非交互环境：请在本地手动复位后重新运行本脚本。）")
                    bl.close()
                    sys.exit(10)
                if not bl.sync():
                    print("仍未能进入 bootloader，请确认 RESET 已按下且 BOOT0 为高。")
                    bl.close()
                    sys.exit(10)
        bl.flash(args.file, verify=not args.no_verify)
    finally:
        bl.close()


if __name__ == "__main__":
    main()
