#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""并发矩阵：录音 + 蓝牙收文件（两个任务同时写 TF 卡）。

流程：
  1) 清空图库，确认录音空闲、音乐停播；
  2) g_rec_test=1 起录（真实 ES8311 ADC → /YMGUI/RECORD/REC_xxxx.WAV）；
  3) 录音进行中触发蓝牙自测收文件（$?BTF,TEST w×h BMP → /YMGUI/PIC → 自动导入图库）；
  4) 蓝牙会话与图库导入结束后停录（g_rec_test=2）；
  5) 硬判据：录音字节>0、g_rec_werr==0、WAV 头自检通过、文件大小==44+data、
     g_cap_lost/g_cap_ovr==0；蓝牙 done+1、rc==0、bytes==期望、imp_final==0；
     g_fault==0、g_shell_rc==0。g_rec_write_ms_max / crc_bad 作证据（WARN 级）。

用法：python tools/rec_bt_concurrency.py [--bt-w 224] [--bt-h 152]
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
    ap.add_argument("--bt-w", type=int, default=224)
    ap.add_argument("--bt-h", type=int, default=152)
    args = ap.parse_args()
    BW, BH = args.bt_w, args.bt_h

    need = ("g_rec_test", "g_rec_state", "g_rec_rc", "g_rec_bytes", "g_rec_werr",
            "g_rec_write_ms_max", "g_rec_hdr_ok", "g_rec_fsize",
            "g_bt_recv_req", "g_bt_recv_w", "g_bt_recv_h", "g_bt_done",
            "g_bt_rc", "g_bt_bytes", "g_bt_err", "g_bt_imp_final")
    if not ic.health() or not all(n in bench.T for n in need):
        print("[FAIL] 缺符号或固件没在跑")
        return 2
    if rd1("g_wav_state") != 0:
        wr1("g_wav_test", 2)
        time.sleep(0.5)

    # 清空图库（计数简单，避免重复图被去重）
    wr1("g_img_rc", 0xAAAAAAAA)
    wr1("g_img_test", 3)
    t0 = time.time()
    while time.time() - t0 < 15:
        if rd1("g_img_busy") == 0 and rd1("g_img_rc") not in (0xAAAAAAAA, 0xFFFFFFFF):
            break
        time.sleep(0.05)
    base_cnt = rd1("g_img_count") if "g_img_count" in bench.T else 0

    fails = []

    def chk(name, ok, detail=""):
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                               (" (%s)" % detail) if detail and not ok else ""))
        if not ok:
            fails.append(name)

    done0 = rd1("g_bt_done")
    crc0 = rd1("g_bt_crc_bad") if "g_bt_crc_bad" in bench.T else 0
    rec_files0 = rd1("g_rec_files") if "g_rec_files" in bench.T else 0
    wr1("g_bt_recv_w", BW)
    wr1("g_bt_recv_h", BH)

    print("== 1. 起录（g_rec_test=1）")
    wr1("g_rec_test", 1)
    t0 = time.time()
    rec_ok = False
    while time.time() - t0 < 10.0:
        if rd1("g_rec_state") == 1:
            rec_ok = True
            break
        time.sleep(0.1)
    if not rec_ok:
        print("[FAIL] 录音未启动：state=%d rc=%d pending=%s" % (
            rd1("g_rec_state"), s32(rd1("g_rec_rc")),
            rd1("g_rec_pending") if "g_rec_pending" in bench.T else -1))
        return 2
    print("   录音中：g_es_adc_on=%s" % (rd1("g_es_adc_on") if "g_es_adc_on" in bench.T else "?"))

    print("== 2. 录音期间触发蓝牙收文件 %dx%d" % (BW, BH))
    wr1("g_bt_recv_req", 1)
    want = bmp_bytes(BW, BH)
    t0 = time.time()
    bt_done = False
    bt_err = 0
    while time.time() - t0 < 60.0:
        if rd1("g_bt_done") > done0:
            bt_done = True
            break
        e = rd1("g_bt_err")
        if e != 0:
            bt_err = e
            break
        time.sleep(0.05)
    imp_final = 0xFFFFFFFF
    if bt_done:
        t1 = time.time()
        while time.time() - t1 < 25.0:
            v = rd1("g_bt_imp_final")
            if v != 0xFFFFFFFF:
                imp_final = v
                break
            time.sleep(0.1)
    rec_only_still_running = (rd1("g_rec_state") == 1)

    print("== 3. 停录（g_rec_test=2）")
    wr1("g_rec_test", 2)
    t0 = time.time()
    while time.time() - t0 < 8.0:
        if rd1("g_rec_state") == 0:
            break
        time.sleep(0.05)
    time.sleep(0.2)

    rec_rc = s32(rd1("g_rec_rc"))
    rec_bytes = rd1("g_rec_bytes")
    rec_fsize = rd1("g_rec_fsize")
    rec_werr = rd1("g_rec_werr")
    rec_hdr_ok = rd1("g_rec_hdr_ok")
    rec_wmax = rd1("g_rec_write_ms_max")
    cap_lost = rd1("g_cap_lost") if "g_cap_lost" in bench.T else -1
    cap_ovr = rd1("g_cap_ovr") if "g_cap_ovr" in bench.T else -1
    bt_bytes = rd1("g_bt_bytes")   # 每次会话 reset_session 清零 s_recv，完成值即本次字节
    bt_rc = s32(rd1("g_bt_rc"))
    bt_err = rd1("g_bt_err")
    crc_d = (rd1("g_bt_crc_bad") - crc0) if "g_bt_crc_bad" in bench.T else 0
    cnt_end = rd1("g_img_count") if "g_img_count" in bench.T else 0

    print("  录音：rc=%d bytes=%d fsize=%d werr=%d hdr_ok=%d write_max=%dms cap_lost=%d cap_ovr=%d 录音中保持着=%s"
          % (rec_rc, rec_bytes, rec_fsize, rec_werr, rec_hdr_ok, rec_wmax,
             cap_lost, cap_ovr, "是" if rec_only_still_running else "否"))
    print("  蓝牙：done+%d rc=%d bytes=%d/%d err=%d crc_bad+%d imp_final=0x%X"
          % (rd1("g_bt_done") - done0, bt_rc, bt_bytes, want, bt_err, crc_d, imp_final))
    print("  文件数：图库 %s→%s · 录音文件数 %s→%s"
          % (base_cnt, cnt_end, rec_files0,
             rd1("g_rec_files") if "g_rec_files" in bench.T else "?"))
    print("  健康：g_fault=%d g_shell_rc=%d" % (rd1("g_fault"), rd1("g_shell_rc")))

    print("== 4. 判据")
    chk("录音全程保持（蓝牙并发期间未中断）", rec_only_still_running)
    chk("录音成功结束 rc==0", rec_rc == 0, "rc=%d" % rec_rc)
    chk("录音数据非空", rec_bytes > 0, "bytes=%d" % rec_bytes)
    chk("录音无写卡失败", rec_werr == 0, "werr=%d" % rec_werr)
    chk("WAV 头自检通过", rec_hdr_ok == 1, "hdr_ok=%d" % rec_hdr_ok)
    chk("WAV 文件大小==44+数据", rec_fsize == 44 + rec_bytes,
        "%d != %d" % (rec_fsize, 44 + rec_bytes))
    chk("采集环无丢失/溢出", cap_lost == 0 and cap_ovr == 0,
        "lost=%d ovr=%d" % (cap_lost, cap_ovr))
    chk("蓝牙会话完成", bt_done and rd1("g_bt_done") > done0)
    chk("蓝牙 rc==0 且无错误", bt_rc == 0 and bt_err == 0, "rc=%d err=%d" % (bt_rc, bt_err))
    chk("蓝牙字节数正确", bt_bytes == want, "%d != %d" % (bt_bytes, want))
    chk("蓝牙图导入成功", imp_final == 0, "imp_final=0x%X" % imp_final)
    chk("图库 +1", cnt_end == base_cnt + 1, "%s -> %s" % (base_cnt, cnt_end))
    chk("g_fault==0 g_shell_rc==0", rd1("g_fault") == 0 and rd1("g_shell_rc") == 0)
    if crc_d > 0:
        print("  [WARN] 蓝牙坏块重传增量 = %d（已重传恢复，最终字节/导入正确）" % crc_d)
    if rec_wmax > 20:
        print("  [WARN] 录音单次写卡最长 %d ms（并发写卡压力证据）" % rec_wmax)

    print("== 结果：%s（%d 项失败）" % ("PASS" if not fails else "FAIL", len(fails)))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
