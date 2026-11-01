#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
flash_dfu.py — 经板载原生 USB DFU(J1) 给 STM32H743VIT6 烧录。

【认芯片，不绑 COM 口】
  DFU 是 USB 设备(VID 0483)，CubeProgrammer 按 USB 设备识别，完全不碰任何 COM 号。
  本脚本先确认系统里出现了 ST DFU 设备，再调用 CubeProgrammer 经 USB 烧录+校验。

【进入 DFU（用户手册 / 标准做法）】
  1) 拔掉 J2(CH340)，把 J1(原生 USB-C, PA11/PA12) 连到电脑；
  2) 保持 BOOT0 高：杜邦线把 P2 排针 BOOT0(P2-5) 短接 3.3V(P2-3/P2-4)，
     或直接把板上 BOOT0 跳线帽拨到 3.3V 侧；
  3) 按一次 RESET —— 板子进入系统 bootloader 的 USB DFU 模式；
  4) 设备管理器中应出现 “STM Device in DFU Mode”(VID 0483)；
  5) 运行本脚本。

【烧完后】断开 BOOT0 短接，按一次 RESET，板子即从新固件启动。
"""
import sys
import subprocess

CLI = r"C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe"
BIN = "build/ymgui-h743.bin"


def has_dfu():
    try:
        out = subprocess.run(
            ["powershell", "-NoProfile", "-Command",
             "Get-PnpDevice -PresentOnly | Where-Object {$_.InstanceId -match 'VID_0483' "
             "-or $_.Name -match 'DFU|STM Device'} | Select-Object -ExpandProperty Name"],
            capture_output=True, text=True, timeout=30).stdout
        return "DFU" in out or "STM Device" in out, out.strip()
    except Exception as e:
        return False, str(e)


def main():
    ok, info = has_dfu()
    print("已枚举 ST/DFU 设备检查:", flush=True)
    print(info or "(无)", flush=True)
    if not ok:
        print("", flush=True)
        print("未发现 STM DFU 设备。请确认：", flush=True)
        print("  1) J1(原生 USB-C) 已连电脑；", flush=True)
        print("  2) BOOT0 短接 3.3V 且按过 RESET 进入 DFU；", flush=True)
        print("  3) 设备管理器出现 “STM Device in DFU Mode”。", flush=True)
        sys.exit(2)

    # 经 USB DFU 烧录（先试 USB1，失败再试 USB2）
    for port in ("USB1", "USB2"):
        print("", flush=True)
        print("经 %s 烧录 %s ..." % (port, BIN), flush=True)
        rc = subprocess.run([CLI, "-c", "port=%s" % port,
                             "-d", BIN, "0x08000000", "-v"])
        if rc.returncode == 0:
            print("烧录+校验完成（%s）。断开 BOOT0 短接并按 RESET 运行新固件。"
                  % port, flush=True)
            sys.exit(0)
        print("  %s 失败(rc=%d)，尝试下一个端口..." % (port, rc.returncode), flush=True)
    print("USB DFU 烧录失败，请检查 DFU 设备状态后重试。", flush=True)
    sys.exit(1)


if __name__ == "__main__":
    main()
