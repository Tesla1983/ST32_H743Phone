#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R10-05/06：v3 双槽存储与音乐 / 录音+蓝牙 并发回归（板端）。

阶段 1：音乐播放 + v3 异步存储压力（200 事务：联系人/聊天/待办轮换）
  硬判据：压力事务零失败、完成数=提交数；窗口内 g_ao_under_dma /
  g_ao_underrun / g_wav_underrun 增量 == 0；播放全程保持；冷复位后数据一致。
阶段 2：录音 + 蓝牙收文件 + v3 异步存储压力（120 事务）三路并发
  硬判据：蓝牙 rc/字节/导入正确、图库 +1；录音 rc=0、werr=0、WAV 头通过、
  大小==44+数据、采集无丢失/溢出；压力事务零失败；g_fault==0。

用法：python tools/r10_v3_concurrency_check.py [--bt-w 160] [--bt-h 120]
退出码：0 PASS；1 FAIL；2 前置不满足。
"""
import argparse
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench  # noqa: E402
import img_check as ic  # noqa: E402

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
except Exception:
    pass

FAIL = []


def rd1(n):
    return bench.rd(n, 1)[0]


def wr1(n, v):
    bench.wr(n, [v & 0xFFFFFFFF])


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def wait_until(fn, timeout=10.0, step=0.05):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if fn():
            return True
        time.sleep(step)
    return False


def chk(cond, msg):
    print(("[OK  ] " if cond else "[FAIL] ") + msg)
    if not cond:
        FAIL.append(msg)


def reset():
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(1.6)
    t0 = time.time()
    while time.time() - t0 < 5 and rd1("g_loop_count") == 0:
        time.sleep(0.1)


def mode(m, arg=None, settle=0.15):
    if arg is not None:
        wr1("g_db_test_arg", arg)
    bench.wr("g_db_test_res", [0] * 8)
    wr1("g_db_test", m)
    time.sleep(settle)
    t0 = time.time()
    while time.time() - t0 < 4.0 and rd1("g_db_test") != 0:
        time.sleep(0.02)
    return bench.rd("g_db_test_res", 8)


def bmp_bytes(w, h):
    return 54 + 4 * ((3 * w + 3) // 4) * h


def start_music(timeout=5.0):
    wr1("g_wav_test", 1)
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_wav_state") == 1 and rd1("g_ao_playing") == 1:
            return True
        time.sleep(0.05)
    return False


def stop_music(timeout=3.0):
    wr1("g_wav_test", 2)
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_wav_state") == 0:
            return True
        time.sleep(0.1)
    return False


def run_stress(count, timeout=240.0):
    """启动 N 个异步事务压力并等待完成；返回 (submitted, done_delta, fail_delta, stress_fail, elapsed)。"""
    d0 = rd1("g_db_svc_done")
    f0 = rd1("g_db_svc_fail")
    wr1("g_db_stress_req", count)
    mode(28, settle=0.05)
    t0 = time.time()
    while time.time() - t0 < timeout:
        act = rd1("g_db_stress_active")
        sub = rd1("g_db_stress_submitted")
        if act == 0 and sub >= count and rd1("g_db_svc_pending") == 0:
            break
        time.sleep(0.2)
    elapsed = time.time() - t0
    return (rd1("g_db_stress_submitted"), rd1("g_db_svc_done") - d0,
            rd1("g_db_svc_fail") - f0, rd1("g_db_stress_fail"), elapsed)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bt-w", type=int, default=160)
    ap.add_argument("--bt-h", type=int, default=120)
    ap.add_argument("--music-count", type=int, default=200)
    ap.add_argument("--io-count", type=int, default=120)
    args = ap.parse_args()
    BW, BH = args.bt_w, args.bt_h

    need = ("g_db_test", "g_db_test_res", "g_db_stress_req", "g_db_stress_active",
            "g_db_stress_submitted", "g_db_stress_fail", "g_db_svc_done",
            "g_db_svc_fail", "g_db_svc_pending", "g_wav_test", "g_wav_state",
            "g_ao_playing", "g_ao_under_dma", "g_ao_underrun", "g_wav_underrun",
            "g_img_test", "g_img_rc", "g_img_busy", "g_img_count",
            "g_rec_test", "g_rec_state", "g_rec_rc", "g_rec_bytes", "g_rec_werr",
            "g_rec_hdr_ok", "g_rec_fsize", "g_bt_recv_req", "g_bt_recv_w",
            "g_bt_recv_h", "g_bt_done", "g_bt_rc", "g_bt_bytes", "g_bt_err",
            "g_bt_imp_final")
    if not ic.health() or not all(n in bench.T for n in need):
        print("[FAIL] 缺符号或固件没在跑")
        return 2

    # 基线清理
    reset()
    mode(9)
    mode(38)
    wait_until(lambda: rd1("g_db_svc_pending") == 0, 15.0)
    reset()
    base = mode(5)
    c_base, t_base = base[0], base[1]
    chk(c_base > 0 and t_base > 0, "基线 联系人=%d 待办=%d" % (c_base, t_base))

    # ================= 阶段 1：音乐 + v3 异步存储压力 =================
    print("== 阶段 1：音乐 + v3 异步存储压力（%d 事务）==" % args.music_count)
    if not start_music():
        print("[FAIL] 音乐起播失败：wav_rc=%d state=%d playing=%d" %
              (rd1("g_wav_rc") if "g_wav_rc" in bench.T else -1,
               rd1("g_wav_state"), rd1("g_ao_playing")))
        return 2
    a0_dma = rd1("g_ao_under_dma")
    a0_all = rd1("g_ao_underrun")
    a0_wav = rd1("g_wav_underrun")
    sub, done_d, fail_d, sfail, el = run_stress(args.music_count, timeout=300.0)
    # 音频欠载必须在 stop_music() 之前锁存
    d_dma = rd1("g_ao_under_dma") - a0_dma
    d_all = rd1("g_ao_underrun") - a0_all
    d_wav = rd1("g_wav_underrun") - a0_wav
    playing_mid = rd1("g_ao_playing")
    stopped = stop_music()
    print("  压力：sub=%d done+%d fail+%d stress_fail=%d 用时 %.1fs (%.2f 事务/s)" %
          (sub, done_d, fail_d, sfail, el, sub / el if el > 0 else 0.0))
    print("  音频：ao_under_dma+%d ao_underrun+%d wav_underrun+%d playing_mid=%d stopped=%s" %
          (d_dma, d_all, d_wav, playing_mid, stopped))
    chk(sub == args.music_count and done_d + fail_d == args.music_count,
        "事务完成+失败=提交总数（%d+%d=%d）" % (done_d, fail_d, args.music_count))
    chk(fail_d == 0 and sfail == 0, "v3 存储压力零失败（fail=%d stress_fail=%d）" % (fail_d, sfail))
    chk(d_dma == 0 and d_all == 0 and d_wav == 0,
        "音乐并发窗口音频欠载增量全为 0（%d/%d/%d）" % (d_dma, d_all, d_wav))
    chk(playing_mid == 1 and stopped, "播放全程保持并正常停止")

    reset()
    v = mode(5)
    chk(v[0] == c_base and v[1] == t_base, "冷复位后条数一致（%d/%d）" % (v[0], v[1]))
    c6 = mode(6)
    t8 = mode(8)
    chk(c6[2] == 0 and t8[2] == 0, "冷复位后联系人/待办未封锁")
    # 清理压力数据回基线
    d1 = rd1("g_db_svc_done")
    mode(38)
    wait_until(lambda: rd1("g_db_svc_done") - d1 >= 3 and rd1("g_db_svc_pending") == 0, 15.0)
    reset()
    v = mode(5)
    chk(v[0] == c_base and v[1] == t_base, "阶段 1 清理后回到基线（%d/%d）" % (v[0], v[1]))

    # ================= 阶段 2：录音 + 蓝牙 + v3 异步存储 =================
    print("== 阶段 2：录音 + 蓝牙 + v3 异步存储压力（%d 事务）==" % args.io_count)
    if rd1("g_wav_state") != 0:
        stop_music()
    wr1("g_img_rc", 0xAAAAAAAA)
    wr1("g_img_test", 3)
    wait_until(lambda: rd1("g_img_busy") == 0 and rd1("g_img_rc") not in (0xAAAAAAAA, 0xFFFFFFFF), 15.0)
    base_cnt = rd1("g_img_count")
    done0 = rd1("g_bt_done")
    crc0 = rd1("g_bt_crc_bad") if "g_bt_crc_bad" in bench.T else 0
    wr1("g_bt_recv_w", BW)
    wr1("g_bt_recv_h", BH)

    wr1("g_rec_test", 1)
    if not wait_until(lambda: rd1("g_rec_state") == 1, 10.0):
        print("[FAIL] 录音未启动：state=%d rc=%d" % (rd1("g_rec_state"), s32(rd1("g_rec_rc"))))
        return 2
    wr1("g_bt_recv_req", 1)
    sub2, done2, fail2, sfail2, el2 = run_stress(args.io_count, timeout=300.0)
    # 等待蓝牙收文件/导入完成（压力可能先结束）
    want = bmp_bytes(BW, BH)
    imp_final = 0xFFFFFFFF
    bt_done = False
    t0 = time.time()
    while time.time() - t0 < 90.0:
        if rd1("g_bt_done") > done0:
            bt_done = True
        if bt_done:
            vv = rd1("g_bt_imp_final")
            if vv != 0xFFFFFFFF:
                imp_final = vv
                break
        if rd1("g_bt_err") != 0 and rd1("g_bt_done") <= done0:
            break
        time.sleep(0.1)
    rec_still = (rd1("g_rec_state") == 1)
    wr1("g_rec_test", 2)
    wait_until(lambda: rd1("g_rec_state") == 0, 8.0)
    time.sleep(0.2)

    rec_rc = s32(rd1("g_rec_rc"))
    rec_bytes = rd1("g_rec_bytes")
    rec_fsize = rd1("g_rec_fsize")
    rec_werr = rd1("g_rec_werr")
    rec_hdr = rd1("g_rec_hdr_ok")
    bt_bytes = rd1("g_bt_bytes")
    bt_rc = s32(rd1("g_bt_rc"))
    bt_err = rd1("g_bt_err")
    crc_d = (rd1("g_bt_crc_bad") - crc0) if "g_bt_crc_bad" in bench.T else 0
    cnt_end = rd1("g_img_count")
    cap_lost = rd1("g_cap_lost") if "g_cap_lost" in bench.T else 0
    cap_ovr = rd1("g_cap_ovr") if "g_cap_ovr" in bench.T else 0

    print("  压力：sub=%d done+%d fail+%d stress_fail=%d 用时 %.1fs" %
          (sub2, done2, fail2, sfail2, el2))
    print("  录音：rc=%d bytes=%d fsize=%d werr=%d hdr_ok=%d cap_lost=%d cap_ovr=%d 全程保持=%s" %
          (rec_rc, rec_bytes, rec_fsize, rec_werr, rec_hdr, cap_lost, cap_ovr, rec_still))
    print("  蓝牙：done+%d rc=%d bytes=%d/%d err=%d imp_final=0x%X crc_bad+%d 图库 %s→%s" %
          (rd1("g_bt_done") - done0, bt_rc, bt_bytes, want, bt_err, imp_final,
           crc_d, base_cnt, cnt_end))
    print("  健康：g_fault=%d g_shell_rc=%d" % (rd1("g_fault"), rd1("g_shell_rc")))

    chk(sub2 == args.io_count and done2 + fail2 == args.io_count and fail2 == 0 and sfail2 == 0,
        "三路并发下 v3 存储事务零失败（done+%d fail+%d stress_fail=%d）" % (done2, fail2, sfail2))
    chk(rec_still, "录音全程保持（与 BT/存储并发期间未中断）")
    chk(rec_rc == 0 and rec_bytes > 0 and rec_werr == 0 and rec_hdr == 1,
        "录音成功且无写错（rc=%d bytes=%d werr=%d hdr=%d）" % (rec_rc, rec_bytes, rec_werr, rec_hdr))
    chk(rec_fsize == 44 + rec_bytes, "WAV 大小==44+数据（%d == %d）" % (rec_fsize, 44 + rec_bytes))
    chk(cap_lost == 0 and cap_ovr == 0, "采集环无丢失/溢出（%d/%d）" % (cap_lost, cap_ovr))
    chk(bt_done and bt_rc == 0 and bt_err == 0, "蓝牙会话完成且无错误（rc=%d err=%d）" % (bt_rc, bt_err))
    chk(bt_bytes == want, "蓝牙字节数正确（%d == %d）" % (bt_bytes, want))
    chk(imp_final == 0, "蓝牙图导入成功（imp_final=0x%X）" % imp_final)
    chk(cnt_end == base_cnt + 1, "图库 +1（%s→%s）" % (base_cnt, cnt_end))
    chk(rd1("g_fault") == 0 and rd1("g_shell_rc") == 0, "无故障（fault=%d shell_rc=%d）" %
        (rd1("g_fault"), rd1("g_shell_rc")))
    if crc_d > 0:
        print("  [WARN] 蓝牙坏块重传增量=%d（已重传恢复，最终字节/导入正确）" % crc_d)

    # 清理第二阶段压力数据（录音/图库保留，与既有并发脚本一致）
    d1 = rd1("g_db_svc_done")
    mode(38)
    wait_until(lambda: rd1("g_db_svc_done") - d1 >= 3 and rd1("g_db_svc_pending") == 0, 15.0)
    reset()
    v = mode(5)
    chk(v[0] == c_base and v[1] == t_base, "阶段 2 清理后回到基线（%d/%d）" % (v[0], v[1]))

    print("\n==== %s（%d 项失败） ====" % ("PASS" if not FAIL else "FAIL", len(FAIL)))
    return 0 if not FAIL else 1


if __name__ == "__main__":
    sys.exit(main())
