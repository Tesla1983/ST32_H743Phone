#!/usr/bin/env python3
"""
重启检测器：打开 COM10 一直读，掉线(异常/超时)就关掉重开(不做复位脉冲)，
统计这 60s 内出现了几次 ESP32 boot banner（ets / ESP32 WiFi Station / rst:）。

判据：
  - 出现 >=2 次 boot banner  → ESP32 在崩溃重启循环（固件问题）
  - 一次 banner 都没有、只是端口时有时无 → 纯 CH340/供电层掉线（硬件问题）
"""
import serial, time, datetime

PORT, BAUD, WIN = "COM10", 921600, 60.0

def ts(): return datetime.datetime.now().strftime("%H:%M:%S")

def main():
    t0 = time.time()
    boots = 0
    drops = 0
    last_boot = None
    print(f"[{ts()}] 重启检测开始 {WIN:.0f}s（重开时不发复位脉冲）")
    while time.time() - t0 < WIN:
        try:
            ser = serial.Serial(PORT, BAUD, timeout=0.5)
        except Exception:
            time.sleep(0.5); continue
        silent = 0.0
        try:
            while time.time() - t0 < WIN:
                chunk = ser.read(4096)
                if not chunk:
                    silent += 0.5
                    if silent > 6.0:
                        drops += 1
                        print(f"[{ts()}] DROP (>{silent:.0f}s 静默) 累计 {drops}")
                        break
                    continue
                silent = 0.0
                t = chunk.decode("utf-8", errors="replace")
                if any(k in t for k in ("ESP32 WiFi Station","ets Main","ets Jun","rst:","Rebooting","Brownout","Guru Meditation","assert failed")):
                    boots += 1
                    last_boot = ts()
                    print(f"[{ts()}] BOOT/RESET #{boots}  -> {t.strip()[:80]}")
        except Exception as e:
            drops += 1
            print(f"[{ts()}] DROP (异常 {type(e).__name__}) 累计 {drops}")
        finally:
            try: ser.close()
            except Exception: pass
        time.sleep(0.3)
    print("\n=== 结论 ===")
    print(f"boot/reset 横幅次数: {boots}")
    print(f"掉线次数: {drops}")
    if boots >= 2:
        print(">>> ESP32 在崩溃重启循环（固件/供电导致复位）")
    elif boots == 0:
        print(">>> 未见 ESP32 重启横幅 → 纯 CH340/供电层 USB 掉线（硬件问题）")
    else:
        print(">>> 仅 1 次横幅（可能是首次连接的正常启动），倾向硬件层掉线")

if __name__ == "__main__":
    main()
