#!/usr/bin/env python3
"""
USB/串口掉线探测（只读诊断，不碰任何 GPIO）。

逻辑：
  - 持续监测 COM10（本项目 ESP32 的 CH340）。
  - 每次成功打开端口都做一次"干净复位握手"（复刻 monitor.py 的 EN 脉冲），
    因此**第一次**出现的 boot banner 是预期的，不计入"自重启"。
  - 同一次连接里若再出现 boot banner → ESP32 自己复位了（记为 self_reboot）。
  - read 抛异常或长时间无数据 → 判定端口掉线（drop_count++），关闭后回到
    "尝试重开"循环；这次重开后的 banner 记为"重连后"，不算自重启。
  - 同时每 2 秒 check 一次系统里是否还有 CH340@COM10（port_absent 事件）。

输出：掉线次数、自重启次数、端口消失次数、各事件时间戳。
"""
import serial, time, sys, datetime

PORT = "COM10"
BAUD = 921600
WINDOW = 180.0  # 总时长（秒）

def ts():
    return datetime.datetime.now().strftime("%H:%M:%S")

def do_reset_handshake(ser):
    # EN 拉低复位，GPIO0 保持高 → 正常启动
    try:
        ser.dtr = False
        ser.rts = True
        time.sleep(0.15)
        ser.rts = False
        time.sleep(0.05)
    except Exception:
        pass

def port_present():
    import serial.tools.list_ports as lp
    for p in lp.comports():
        if p.device == PORT and "1A86" in p.hwid:
            return True
    return False

def main():
    t0 = time.time()
    drop_count = 0
    self_reboot = 0
    port_absent = 0
    first_banner_in_conn = True
    last_port_check = 0
    events = []

    print(f"[{ts()}] 启动 USB 掉线探测，监测 {PORT} @ {BAUD}，窗口 {WINDOW:.0f}s")
    while time.time() - t0 < WINDOW:
        # 每 2s 查一次端口存在性
        if time.time() - last_port_check > 2.0:
            last_port_check = time.time()
            if not port_present():
                port_absent += 1
                events.append(f"[{ts()}] PORT_ABSENT (累计 {port_absent})")

        try:
            ser = serial.Serial(PORT, BAUD, timeout=0.5)
        except Exception as e:
            time.sleep(1.0)
            continue

        do_reset_handshake(ser)
        first_banner_in_conn = True
        conn_start = time.time()
        silent = 0.0
        try:
            while time.time() - t0 < WINDOW:
                chunk = ser.read(4096)
                if not chunk:
                    silent += 0.5
                    if silent > 8.0:
                        # 8 秒无任何字节 → 判掉线
                        drop_count += 1
                        events.append(f"[{ts()}] DROP (>{silent:.0f}s 静默, 累计 {drop_count})")
                        break
                    continue
                silent = 0.0
                text = chunk.decode("utf-8", errors="replace")
                # 检测 boot banner
                if ("ESP32 WiFi Station" in text or
                    "芯片      : model=" in text or
                    "rst:" in text or "Rebooting" in text or
                    "ets Main" in text or "Brownout" in text):
                    if first_banner_in_conn:
                        first_banner_in_conn = False
                        events.append(f"[{ts()}] BOOT (连接建立/重连, 正常)")
                    else:
                        self_reboot += 1
                        events.append(f"[{ts()}] SELF_REBOOT (ESP32 自行复位! 累计 {self_reboot})")
                        first_banner_in_conn = True  # 复位后是新的一次
                # 顺手抓错误关键字
                for kw in ("Brownout", "Guru Meditation", "assert failed", "abort()",
                           "WDT", "Task watchdog", "panic"):
                    if kw in text:
                        events.append(f"[{ts()}] ERR: {kw}")
        except Exception as e:
            drop_count += 1
            events.append(f"[{ts()}] DROP (异常 {type(e).__name__}, 累计 {drop_count})")
        finally:
            try:
                ser.close()
            except Exception:
                pass
        time.sleep(0.5)

    print("\n" + "=" * 60)
    print(f"探测结束 | 窗口 {WINDOW:.0f}s")
    print(f"  端口消失事件 (PORT_ABSENT): {port_absent}")
    print(f"  掉线次数 (DROP):            {drop_count}")
    print(f"  ESP32 自重启 (SELF_REBOOT): {self_reboot}")
    print("-" * 60)
    for e in events:
        print("  " + e)
    print("=" * 60)

if __name__ == "__main__":
    main()
