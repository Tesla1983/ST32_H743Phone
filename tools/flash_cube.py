#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
flash_cube.py — 经 CH340(USART1) 给 STM32H743VIT6 烧录，认芯片不绑 COM。

【认芯片，不绑 COM 口】
  按 VID:PID (CH340 = 1A86:7523) 遍历所有 CH340，对“已进系统 bootloader 并回
  ACK(0x79)”的端口调用 CubeProgrammer 烧录。绝不写死任何 COM 号。

【一键下载自举电路（原理图 + 用户手册 3.3）】
  CH340 的 DTR 经反相管接 BOOT0、RTS 经反相管接 NRST，即标准 STM32 一键下载
  电路。pyserial：dtr=True->DTR#低->(反相)->BOOT0 高；rts=True->RTS#低->
  (反相)->NRST 低(复位)。进 bootloader 舞步：dtr 保持高(BOOT0 高)+rts 脉冲复位。

【烧录实现】
  复用官方 STM32CubeProgrammer（经 UART 对“小命令”稳定，可读取 Chip ID/擦除），
  但若首握手错位导致写失败，则重新干净进 bootloader 并重试，最多 MAX_TRIES 次。
  烧完用一键下载舞步复位运行新固件。
"""
import sys
import time
import subprocess
import serial
import serial.tools.list_ports as lp

CH340_VID = 0x1A86
CH340_PID = 0x7523
BAUD = 115200
ACK = 0x79
CLI = r"C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe"
BIN = "build/ymgui-h743.bin"
MAX_TRIES = 6


def find_ch340_ports():
    return [p.device for p in lp.comports()
            if p.vid == CH340_VID and p.pid == CH340_PID]


def probe_ack(ser, tries=12):
    for _ in range(tries):
        ser.write(b"\x7F")
        if ser.read(1) == b"\x79":
            return True
        time.sleep(0.1)
    return False


def enter_bootloader(ser):
    try:
        ser.dtr = False
        ser.rts = False
    except Exception:
        pass
    time.sleep(0.1)
    ser.dtr = False
    ser.rts = True
    time.sleep(0.05)
    ser.rts = False
    time.sleep(0.15)
    if probe_ack(ser):
        ser.dtr = False
        return True
    ser.dtr = True
    ser.rts = False
    time.sleep(0.05)
    ser.rts = True
    time.sleep(0.15)
    if probe_ack(ser):
        ser.dtr = True
        return True
    try:
        ser.dtr = False
        ser.rts = False
    except Exception:
        pass
    return False


def run_firmware(ser):
    try:
        ser.dtr = True
        ser.rts = True
        time.sleep(0.05)
        ser.rts = False
        time.sleep(0.2)
        ser.dtr = False
    except Exception:
        pass


def cube_flash(port):
    rc = subprocess.run([
        CLI, "-c", "port=%s" % port, "br=%d" % BAUD, "parity=even",
        "-d", BIN, "0x08000000", "-v",
    ])
    return rc.returncode


def main():
    ports = find_ch340_ports()
    print("发现 CH340 端口: %s" % (ports or "无"), flush=True)
    if not ports:
        print("未找到 CH340，请确认 J2 已连接电脑。", flush=True)
        sys.exit(2)

    for attempt in range(1, MAX_TRIES + 1):
        print("", flush=True)
        print("===== 尝试 %d/%d =====" % (attempt, MAX_TRIES), flush=True)
        found = None
        ser = None
        for port in ports:
            print("探测 %s (一键下载舞步)..." % port, flush=True)
            try:
                s = serial.Serial(port, BAUD, timeout=0.4, parity=serial.PARITY_EVEN,
                                  dsrdtr=False, rtscts=False)
            except Exception as e:
                print("  %s 打开失败: %s" % (port, e), flush=True)
                continue
            try:
                if enter_bootloader(s):
                    found = port
                    ser = s
                    print("  >> %s 已进入系统 bootloader (ACK)" % port, flush=True)
                    break
                print("  %s 未进入 bootloader" % port, flush=True)
            finally:
                if found is None:
                    try:
                        s.close()
                    except Exception:
                        pass
        if not found:
            print("未能进入 bootloader，稍后重试...", flush=True)
            time.sleep(1.0)
            continue

        # 关掉我们占用的串口（此前验证：关闭不会把板子踢出 bootloader），交 CLI
        try:
            ser.close()
        except Exception:
            pass

        print("调用 CubeProgrammer 烧录 %s ..." % BIN, flush=True)
        rc = cube_flash(found)
        if rc == 0:
            print("烧录+校验完成（尝试 %d）。" % attempt, flush=True)
            # 自动复位运行
            try:
                s2 = serial.Serial(found, BAUD, timeout=0.4, parity=serial.PARITY_EVEN,
                                   dsrdtr=False, rtscts=False)
                run_firmware(s2)
                s2.close()
                print("已自动复位。若未运行新固件，请断开 BOOT0 短接并按一次 RESET。",
                      flush=True)
            except Exception as e:
                print("自动复位失败(%s)，请手动断开 BOOT0 短接并按 RESET。" % e, flush=True)
            sys.exit(0)
        else:
            print("尝试 %d 失败(rc=%d)，重进 bootloader 重试..." % (attempt, rc), flush=True)
            time.sleep(1.0)

    print("", flush=True)
    print("UART 路径多次重试均失败。建议改用板载原生 USB DFU(J1) 烧录：", flush=True)
    print("  1) 拔掉 J2，把 J1(原生 USB-C, PA11/PA12) 连电脑；", flush=True)
    print("  2) BOOT0 短 3.3V + 按 RESET 进 DFU（设备管理器出现 STM Device in DFU Mode）；", flush=True)
    print("  3) 用 CubeProgrammer 经 USB 烧录（同样认芯片不绑 COM）。", flush=True)
    sys.exit(1)


if __name__ == "__main__":
    main()
