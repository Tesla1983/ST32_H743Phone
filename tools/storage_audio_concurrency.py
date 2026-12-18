#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""并发矩阵：音乐播放 + 用户数据落盘（通讯录/待办/聊天事务写）。

验证同步 FatFs 事务写（含临时文件/改名/回读校验）不会拖垮音频：
  - 播放 TOKYOHOT.WAV 起播成功后，依次执行 联系人追加、待办追加、聊天追加，
    再 mode5 重载校验，最后 mode9 清理恢复基线；
  - 硬判据：窗口内 g_ao_under_dma / g_ao_underrun / g_wav_underrun 增量 == 0；
    数据写入/重载/清理结果正确；播放全程保持；g_fault==0、g_shell_rc==0。

用法：python tools/storage_audio_concurrency.py
退出码：0 PASS；1 FAIL；2 前置不满足。
"""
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


def db(mode):
    bench.wr("g_db_test_res", [0] * 8)
    wr1("g_db_test", mode)
    t0 = time.time()
    while time.time() - t0 < 6.0:
        if rd1("g_db_test") == 0:
            break
        time.sleep(0.02)
    time.sleep(0.05)
    return bench.rd("g_db_test_res", 8)


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
    need = ("g_wav_test", "g_wav_state", "g_ao_playing", "g_ao_under_dma",
            "g_ao_underrun", "g_wav_underrun", "g_db_test", "g_db_test_res",
            "g_db_rc", "g_db_saves")
    if not ic.health() or not all(n in bench.T for n in need):
        print("[FAIL] 缺符号或固件没在跑")
        return 2

    # 基线清理（不要求音乐中；此时不在测量窗口）
    r = db(9)
    base_nc, base_nt = r[0], r[1]
    if base_nc >= 8 or base_nt >= 5:
        print("[SKIP] 卡上数据已满：联系人 %d / 待办 %d" % (base_nc, base_nt))
        return 2

    print("== 1. 起播音乐")
    wr1("g_wav_test", 1)
    t0 = time.time()
    ok_play = False
    while time.time() - t0 < 6.0:
        if rd1("g_wav_state") == 1 and rd1("g_ao_playing") == 1:
            ok_play = True
            break
        time.sleep(0.05)
    if not ok_play:
        print("[FAIL] 音乐起播失败：wav_state=%d playing=%d wav_rc=%s"
              % (rd1("g_wav_state"), rd1("g_ao_playing"),
                 rd1("g_wav_rc") if "g_wav_rc" in bench.T else "?"))
        return 2

    # 窗口起点（必须在任何 stop_music 之前锁存）
    u_dma0 = rd1("g_ao_under_dma")
    u_all0 = rd1("g_ao_underrun")
    u_wav0 = rd1("g_wav_underrun")
    saves0 = rd1("g_db_saves")

    print("== 2. 音乐播放中执行用户数据事务写")
    t_op0 = time.time()
    r1 = db(1)                    # 追加联系人（写 CONTACTS.TXT）
    t1 = time.time() - t_op0
    r2 = db(7)                    # 追加待办（写 TASKS.TXT）
    t2 = time.time() - t_op0 - t1
    r3 = db(4)                    # 追加聊天（写 CHAT_13900000099.TXT）
    t3 = time.time() - t_op0 - t1 - t2
    playing_mid = rd1("g_ao_playing")
    r5 = db(5)                    # 丢掉缓存重载校验（读三个文件）
    r6 = db(8)
    playing_end = rd1("g_ao_playing")

    # 锁存欠载增量（在停播前）
    d_dma = rd1("g_ao_under_dma") - u_dma0
    d_all = rd1("g_ao_underrun") - u_all0
    d_wav = rd1("g_wav_underrun") - u_wav0

    print("== 3. 停播并清理")
    wr1("g_wav_test", 2)
    time.sleep(0.5)
    r9 = db(9)
    saves_d = rd1("g_db_saves") - saves0

    print("  事务写墙钟(含SWD)：联系人 %.2fs · 待办 %.2fs · 聊天 %.2fs · 重载 %.2fs"
          % (t1, t2, t3, time.time() - t_op0 - t1 - t2 - t3))
    print("  结果：db1 idx=%s nc=%s | db7 idx=%s nt=%s | db4 rc=%s | db5 C=%s T=%s chat=%s p1d=%s"
          % (r1[0], r1[1], r2[0], r2[1], r3[0], r5[0], r5[1], r5[4], r5[5]))
    print("  待办末条：is_tx=%s done=%s | 清理后 C=%s T=%s"
          % (r6[3], r6[4], r9[0], r9[1]))
    print("  音频：playing mid=%s end=%s | 增量 under_dma=%d underrun=%d wav_underrun=%d"
          % (playing_mid, playing_end, d_dma, d_all, d_wav))
    print("  落盘次数 +%d · g_db_rc=%d · g_fault=%d g_shell_rc=%d"
          % (saves_d, rd1("g_db_rc"), rd1("g_fault"), rd1("g_shell_rc")))

    fails = []

    def chk(name, ok, detail=""):
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                               (" (%s)" % detail) if detail and not ok else ""))
        if not ok:
            fails.append(name)

    print("== 4. 判据")
    chk("音频 DMA 欠载增量 == 0", d_dma == 0, "under_dma+%d" % d_dma)
    chk("总欠载增量 == 0", d_all == 0, "underrun+%d" % d_all)
    chk("WAV 补数欠载 == 0", d_wav == 0, "wav_underrun+%d" % d_wav)
    chk("播放全程保持", playing_mid == 1 and playing_end == 1)
    chk("联系人写入成功", r1[0] == base_nc and r1[1] == base_nc + 1,
        "idx=%s nc=%s" % (r1[0], r1[1]))
    chk("待办写入成功", r2[0] == base_nt and r2[1] == base_nt + 1,
        "idx=%s nt=%s" % (r2[0], r2[1]))
    chk("聊天写入成功", r3[0] == 0, "rc=%s" % r3[0])
    chk("重载数据一致", r5[0] == base_nc + 1 and r5[1] == base_nt + 1
        and r5[5] == 1 and r6[3] == 1, "C=%s T=%s p1d=%s is_tx=%s"
        % (r5[0], r5[1], r5[5], r6[3]))
    chk("清理恢复基线", r9[0] == base_nc and r9[1] == base_nt, "%s/%s" % (r9[0], r9[1]))
    chk("确实执行了落盘", saves_d >= 2, "saves+%d" % saves_d)
    chk("g_fault==0 g_shell_rc==0", rd1("g_fault") == 0 and rd1("g_shell_rc") == 0)

    print("== 结果：%s（%d 项失败）" % ("PASS" if not fails else "FAIL", len(fails)))
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
