#!/usr/bin/env python3
"""
温和存在性轮询：只查系统里 COM9 / COM10 在不在，**绝不打开串口**，
用来排除"我的探测脚本反复开关端口导致 CH340 反复枚举"这个干扰因素。

每 1s 记一次：COM9 在否 / COM10 在否。
- 若 COM10 频繁消失而 COM9 稳定 → 故障在 ESP32 板子（其 CH340 或供电）。
- 若两者都频繁消失 → 故障在主机 USB（线/口/集线器）。
- 若 COM10 其实稳定 → 之前的高频掉线是我的激进探测自伤造成的假象。
"""
import serial.tools.list_ports as lp
import time, datetime

def present(dev):
    for p in lp.comports():
        if p.device == dev:
            return True, p.hwid
    return False, ""

WINDOW = 90.0
t0 = time.time()
last9 = None
last10 = None
ch9 = 0   # COM9 消失次数
ch10 = 0  # COM10 消失次数
print(f"[{datetime.datetime.now():%H:%M:%S}] 温和轮询开始，窗口 {WINDOW:.0f}s（不开串口）")
while time.time() - t0 < WINDOW:
    p9, h9 = present("COM9")
    p10, h10 = present("COM10")
    if last9 is not None and p9 != last9:
        ch9 += 1
        print(f"[{datetime.datetime.now():%H:%M:%S}] COM9 {'出现' if p9 else '消失'} (累计消失 {ch9})  {h9}")
    if last10 is not None and p10 != last10:
        ch10 += 1
        print(f"[{datetime.datetime.now():%H:%M:%S}] COM10 {'出现' if p10 else '消失'} (累计消失 {ch10})  {h10}")
    last9, last10 = p9, p10
    time.sleep(1.0)
print(f"\n=== 结果 ===")
print(f"COM9  (另一颗CH340) 状态变化/消失次数: {ch9}")
print(f"COM10 (本ESP32)     状态变化/消失次数: {ch10}")
