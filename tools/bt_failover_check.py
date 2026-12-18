#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""并发矩阵：蓝牙传输中途模拟 SPI 失联 → 降级 UART8 → 恢复 → 文件完整性。

流程：
  1) 清空图库；触发 $?BTF,TEST 收 128x96 BMP（36,966 B）；
  2) 收到一部分字节后写 g_spi_sim_dead=1（模拟 SPI 链路线断；心跳超时后命令自动切
     UART8，ESP32 侧 SPI 静默 >1s 切回串行口）；
  3) 等会话结束（成功或失败），记录降级/恢复计数、字节数、坏块、删除重传错误；
  4) 写 g_spi_sim_dead=0，等链路恢复 healthy=1；
  5) 判据：降级确实发生（g_spi_degrade_n+1）；若会话最终 done+1 / rc=0 /
     bytes==期望 / imp_final==0 / 图库+1 则 PASS；任何一个不满足如实 FAIL 并打印现场。

用法：python tools/bt_failover_check.py [--bt-w 128 --bt-h 96]
退出码：0 PASS；1 FAIL；2 前置不满足。
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench
import img_check as ic


def rd1(n):
    return bench.rd(n, 1)[0]


def wr1(n, v):
    bench.wr(n, [v & 0xFFFFFFFF])


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def bmp_bytes(w, h):
    return 54 + ((w * 3 + 3) // 4) * 4 * h


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
    ap = argparse.ArgumentParser()
    ap.add_argument("--bt-w", type=int, default=128)
    ap.add_argument("--bt-h", type=int, default=96)
    ap.add_argument("--timeout", type=float, default=45.0)
    args = ap.parse_args()
    BW, BH = args.bt_w, args.bt_h
    want = bmp_bytes(BW, BH)

    need = ("g_bt_recv_req", "g_bt_recv_w", "g_bt_recv_h", "g_bt_done",
            "g_bt_rc", "g_bt_bytes", "g_bt_err", "g_bt_imp_final",
            "g_spi_sim_dead", "g_spi_healthy", "g_spi_degrade_n", "g_spi_recover_n")
    if not ic.health() or not all(n in bench.T for n in need):
        print("[FAIL] 缺符号或固件没在跑")
        return 2
    if rd1("g_spi_healthy") != 1:
        print("[FAIL] 初始 SPI 链路不健康（先看 link_health_check.py）")
        return 2

    # 清空图库
    wr1("g_img_rc", 0xAAAAAAAA)
    wr1("g_img_test", 3)
    t0 = time.time()
    while time.time() - t0 < 15:
        if rd1("g_img_busy") == 0 and rd1("g_img_rc") not in (0xAAAAAAAA, 0xFFFFFFFF):
            break
        time.sleep(0.05)
    base_cnt = rd1("g_img_count") if "g_img_count" in bench.T else 0

    done0 = rd1("g_bt_done")
    deg0 = rd1("g_spi_degrade_n")
    rec0 = rd1("g_spi_recover_n")
    crc0 = rd1("g_bt_crc_bad") if "g_bt_crc_bad" in bench.T else 0
    wr1("g_bt_recv_w", BW)
    wr1("g_bt_recv_h", BH)
    wr1("g_bt_recv_req", 1)
    print("== 1. 触发蓝牙收文件 %dx%d（%d B）" % (BW, BH, want))

    # 等收到一部分（或 0.8s）后制造 SPI 失联
    t0 = time.time()
    injected = False
    while time.time() - t0 < 10.0:
        if rd1("g_bt_bytes") >= max(2000, want // 4):
            injected = True
            break
        if rd1("g_bt_done") > done0:
            break
        time.sleep(0.05)
    if not injected:
        print("[WARN] 会话在注入前就结束或没收到 25% 数据：bytes=%s done+%s"
              % (rd1("g_bt_bytes"), rd1("g_bt_done") - done0))
    wr1("g_spi_sim_dead", 1)
    print("== 2. 注入 SPI 失联（g_spi_sim_dead=1）@bytes=%s" % rd1("g_bt_bytes"))

    t0 = time.time()
    done = False
    err = 0
    while time.time() - t0 < args.timeout:
        if rd1("g_bt_done") > done0:
            done = True
            break
        e = rd1("g_bt_err")
        err = e
        if e != 0:
            break
        time.sleep(0.1)
    elapsed = time.time() - t0

    imp_final = 0xFFFFFFFF
    if done:
        t1 = time.time()
        while time.time() - t1 < 25.0:
            v = rd1("g_bt_imp_final")
            if v != 0xFFFFFFFF:
                imp_final = v
                break
            time.sleep(0.1)
    time.sleep(0.3)
    bt_bytes = rd1("g_bt_bytes")
    bt_rc = s32(rd1("g_bt_rc"))
    crc_d = (rd1("g_bt_crc_bad") - crc0) if "g_bt_crc_bad" in bench.T else 0
    degraded = rd1("g_spi_degrade_n") - deg0
    healthy_during = rd1("g_spi_healthy")
    cnt_end = rd1("g_img_count") if "g_img_count" in bench.T else -1

    print("== 3. 撤销注入并等链路恢复")
    wr1("g_spi_sim_dead", 0)
    t1 = time.time()
    while time.time() - t1 < 10.0:
        if rd1("g_spi_healthy") == 1:
            break
        time.sleep(0.15)
    rec_d = rd1("g_spi_recover_n") - rec0
    healthy_after = rd1("g_spi_healthy")

    print("  会话：done+%d rc=%d bytes=%d/%d err=%d imp_final=0x%X 耗时=%.1fs"
          % (rd1("g_bt_done") - done0, bt_rc, bt_bytes, want, err, imp_final, elapsed))
    print("  链路：degrade+%d recover+%d healthy(会话中)=%d healthy(恢复后)=%d crc_bad+%d"
          % (degraded, rec_d, healthy_during, healthy_after, crc_d))
    print("  图库：%s -> %s · g_fault=%d g_shell_rc=%d"
          % (base_cnt, cnt_end, rd1("g_fault"), rd1("g_shell_rc")))

    fails = []

    def chk(name, ok, detail=""):
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                               (" (%s)" % detail) if detail and not ok else ""))
        if not ok:
            fails.append(name)

    print("== 4. 判据")
    chk("中途注入后确实降级（degrade+1）", degraded >= 1, "degrade+%d" % degraded)
    chk("会话最终完成（未判死）", done and err == 0, "done=%s err=%d rc=%d" %
        (done, err, bt_rc))
    chk("会话成功 rc==0", bt_rc == 0, "rc=%d" % bt_rc)
    chk("字节数完整", bt_bytes == want, "%d != %d" % (bt_bytes, want))
    chk("蓝牙图导入成功", imp_final == 0, "imp_final=0x%X" % imp_final)
    chk("图库 +1", cnt_end == base_cnt + 1, "%s -> %s" % (base_cnt, cnt_end))
    chk("链路自动恢复 healthy=1", healthy_after == 1 and rec_d >= 1,
        "healthy=%d recover+%d" % (healthy_after, rec_d))
    chk("g_fault==0 g_shell_rc==0", rd1("g_fault") == 0 and rd1("g_shell_rc") == 0)
    if crc_d > 0:
        print("  [WARN] 蓝牙坏块重传增量 = %d" % crc_d)

    print("== 结果：%s（%d 项失败）" % ("PASS" if not fails else "FAIL", len(fails)))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
