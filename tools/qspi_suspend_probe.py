#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""P2 事实探测：W25Q128 擦除挂起(75h/7Ah)期间能否恢复 XIP 读。

背景
----
导入窗口单拍 47~49 ms 全花在 qspi_erase_sector() 的 wait_busy() 上（4 KB 扇区擦除）。
`docs/CONCURRENCY_MATRIX.md` 与 `docs/MAIN_LOOP_LATENCY_PLAN.md` §10 把它列为
P2 体验项（预擦除/擦除挂起）。本脚本**先量后改**：不改主写路径，只触发固件里
独立的 SWD 钩子，用留空扇区验证芯片与 QUADSPI 控制器是否支持
"发起擦除 → 挂起 → 恢复 mmap → XIP 读常量区 → Resume → 擦除完成"。

用法
----
    python tools/qspi_suspend_probe.py            # 触发一次并判定
    python tools/qspi_suspend_probe.py --repeat 3 # 连跑 3 次看稳定性

判据（硬）
--------
    g_qspi_sus_rc == 0；挂起后 sr1.BUSY == 0 且 sr2.SUS == 1；
    Resume 后 BUSY 曾置位、最终 BUSY == 0 且 SUS == 0；pattern_ok == 1；
    xip_bad == 0；erase_ff == 1；探测后 g_fault == 0 且 g_loop_count 仍在涨。
    目标扇区先编程并读回已知图案，再擦除验证整扇全 FF，排除假通过。
"""
import sys
import time

sys.path.insert(0, "tools")
import bench  # noqa: E402

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

KEYS = [
    "g_qspi_sus_cnt", "g_qspi_sus_rc", "g_qspi_sus_sr1", "g_qspi_sus_sr2",
    "g_qspi_sus_xip_bad", "g_qspi_sus_xip_us", "g_qspi_sus_resume_ms",
    "g_qspi_sus_erase_ff", "g_qspi_sus_pre_ff", "g_qspi_sus_mode",
    "g_qspi_sus_addr", "g_qspi_erase_cnt", "g_qspi_wr_ms_erase_max", "g_tick_ms_max",
    "g_qspi_sus_resume_seen", "g_qspi_sus_final_sus", "g_qspi_sus_pattern_ok",
    "g_qspi_sus_final_busy", "g_qspi_sus_defer_cnt",
    "g_qspi_fault_latch", "g_qspi_fault_reason", "g_qspi_ab_windows", "g_qspi_ab_total_ms",
    "g_qspi_ab_max_win_us", "g_qspi_ab_xip_bad",
    "g_fault", "g_loop_count", "g_qspi_mm_ok",
]


def snap():
    return dict(zip(KEYS, [bench.rd(k)[0] for k in KEYS]))


def show(tag, s):
    print("[%s] cnt=%d rc=%d sr1=0x%02x sr2=0x%02x xip_bad=%d xip_us=%d "
          "resume_ms=%d erase_ff=%d pre_ff=%d mode=%d addr=0x%06x erase_cnt=%d "
          "wr_erase_max=%d tick_max=%d fault=%d loop=%d mm_ok=%d"
          % (tag, s["g_qspi_sus_cnt"], s["g_qspi_sus_rc"],
             s["g_qspi_sus_sr1"] & 0xFF, s["g_qspi_sus_sr2"] & 0xFF,
             s["g_qspi_sus_xip_bad"], s["g_qspi_sus_xip_us"],
             s["g_qspi_sus_resume_ms"], s["g_qspi_sus_erase_ff"],
             s["g_qspi_sus_pre_ff"], s["g_qspi_sus_mode"],
             s["g_qspi_sus_addr"], s["g_qspi_erase_cnt"], s["g_qspi_wr_ms_erase_max"],
             s["g_tick_ms_max"], s["g_fault"], s["g_loop_count"],
             s["g_qspi_mm_ok"]))


def one_hard(idx, base):
    """注入 Resume 失败 + 状态读取失败，验证失败关闭与受控复位请求。"""
    print("\n--- 第 %d 次硬故障注入 ---" % idx)
    bench.wr("g_qspi_fault_latch", [0])
    bench.wr("g_qspi_sus_probe", [0x600])  # bit9=Resume失败 bit10=状态读失败
    t0 = time.time()
    while time.time() - t0 < 4.0:
        if bench.rd("g_qspi_fault_latch")[0] != 0:
            break
        time.sleep(0.05)
    else:
        print("[FAIL] 未观察到 QSPI 故障锁存")
        return False
    rc = bench.rd("g_qspi_sus_rc")[0]
    fsus = bench.rd("g_qspi_sus_final_sus")[0]
    fbusy = bench.rd("g_qspi_sus_final_busy")[0]
    mode_now = bench.rd("g_qspi_sus_mode")[0]
    print("[结果] rc=%d latch=1 final_sus=%d final_busy=%d mode=0x%x"
          % (rc, fsus, fbusy, mode_now))
    if rc == 0:
        print("[FAIL] 硬故障被误报成功")
        return False
    if fsus != 0xFF or fbusy != 0xFF:
        print("[FAIL] 最终状态未标记为未知")
        return False
    print("[PASS] 状态未知时未恢复 mmap，故障锁存并等待受控复位")
    return True


def one_mask(idx, base, mask, expect_rc, expect_latch):
    """通用注入：mode bit8..12 分别模拟 mmap/Resume/状态/退出/BUSY 故障。"""
    print("\n--- 第 %d 次注入 mode=0x%x ---" % (idx, mask))
    bench.wr("g_qspi_fault_latch", [0])
    refr0 = bench.rd("g_mark_refr")[0] if "g_mark_refr" in bench.T else -1
    bench.wr("g_qspi_sus_probe", [mask])
    t0 = time.time()
    while time.time() - t0 < 4.0:
        if bench.rd("g_qspi_sus_cnt")[0] > base["g_qspi_sus_cnt"]:
            break
        time.sleep(0.05)
    time.sleep(0.2)
    rc = bench.rd("g_qspi_sus_rc")[0]
    latch = bench.rd("g_qspi_fault_latch")[0]
    reason = bench.rd("g_qspi_fault_reason")[0]
    fsus = bench.rd("g_qspi_sus_final_sus")[0]
    fbusy = bench.rd("g_qspi_sus_final_busy")[0]
    print("[结果] rc=%d latch=%d reason=0x%x final_sus=%d final_busy=%d"
          % (rc, latch, reason, fsus, fbusy))
    ok = (rc == expect_rc and latch == expect_latch)
    if ok and latch != 0:
        ok = (reason != 0)
    if ok and latch == 0:
        ok = (fsus == 0 and fbusy == 0)
    if ok and latch != 0:
        if mask == 0x2000:
            # Flash 状态已安全，仅控制器最终 mmap 恢复失败
            ok = (fsus == 0 and fbusy == 0)
            # 以“已观察到 latch=1”后的渲染计数为基线，再观察 0.4 s 是否继续增长
            refr_a = bench.rd("g_mark_refr")[0] if "g_mark_refr" in bench.T else -1
            time.sleep(0.4)
            refr_b = bench.rd("g_mark_refr")[0] if "g_mark_refr" in bench.T else -1
            print("[证据] 故障锁存后渲染停止：g_mark_refr %d -> %d" % (refr_a, refr_b))
            ok = ok and (refr_b == refr_a)
        else:
            ok = (fsus == 0xFF and fbusy == 0xFF)
    print("[%s] 注入结果符合预期" % ("PASS" if ok else "FAIL"))
    return ok


def one(idx, base, inject_fault=False, mode=None):
    print("\n--- 第 %d 次探测 ---" % idx)
    # 防护：探测复用 qspi_port.c 的 s_sector 4KB 缓冲（扫空闲扇区时整扇读进去）。
    # 若图库导入正处于"扇区已擦除、待下一拍页编程"态（s_split_busy=1），或导入
    # 本身在跑（g_img_busy=1），触发探测会覆盖待写回的扇区数据 ⇒ 必须等空闲。
    t0 = time.time()
    while time.time() - t0 < 15.0:
        if bench.rd("s_split_busy")[0] == 0 and bench.rd("g_img_busy")[0] == 0:
            break
        time.sleep(0.2)
    else:
        print("  [FAIL] 15 s 内图库导入未结束（s_split_busy/g_img_busy 仍非 0），"
              "探测复用 s_sector 会覆盖待写数据，已拒绝触发")
        return False
    # mode bit8 = 挂起后模拟 enter_mmap 失败；只用于验证异常清理路径。
    bench.wr("g_qspi_sus_probe", [mode if mode is not None else (0x101 if inject_fault else 1)])
    t0 = time.time()
    s = None
    while time.time() - t0 < 15.0:
        s = snap()
        if s["g_qspi_sus_cnt"] > base["g_qspi_sus_cnt"]:
            break
        time.sleep(0.15)
    if s is None or s["g_qspi_sus_cnt"] <= base["g_qspi_sus_cnt"]:
        print("[FAIL] 15 s 内 g_qspi_sus_cnt 未增加（主循环没跑 / 钩子未触发）")
        return False
    time.sleep(0.4)          # 让主循环多跑几拍，确认没卡死
    s = snap()
    show("结果", s)

    fails = []
    if inject_fault:
        if s["g_qspi_sus_rc"] != 16:
            fails.append("故障注入后 rc=%d，期望保留原错误 16" % s["g_qspi_sus_rc"])
        if s["g_qspi_sus_pattern_ok"] != 1:
            fails.append("故障注入前已知图案未写入/读回成功")
        # 异常出口直接走 cleanup，不执行正常路径的整扇读回；以 BUSY/SUS
        # 收敛作为恢复证据，erase_ff 仅在正常路径验收。
        if s["g_qspi_sus_resume_seen"] != 1 or s["g_qspi_sus_final_busy"] != 0 or s["g_qspi_sus_final_sus"] != 0:
            fails.append("故障注入后异常清理未完成 Resume/BUSY/SUS 状态收敛")
        if fails:
            for f in fails:
                print("  [FAIL] " + f)
            return False
        print("  [PASS] 挂起后异常出口仍 Resume，BUSY/SUS 已收敛，原错误码保留")
        return True
    if s["g_qspi_sus_rc"] != 0:
        fails.append("rc=%d（阶段错误，见 qspi_port.c 探测函数）" % s["g_qspi_sus_rc"])
    if s["g_qspi_sus_pre_ff"] != 1:
        fails.append("pre_ff=0：末端 32 个候选扇区都非空，固件已拒擦（防破坏设计生效）")
    if s["g_qspi_sus_pattern_ok"] != 1:
        fails.append("pattern_ok=0：擦前已知图案未写入/读回成功")
    if (s["g_qspi_sus_sr1"] & 1) != 0:
        fails.append("挂起后 SR1.BUSY 仍为 1 ⇒ 75h 未生效")
    if (s["g_qspi_sus_sr2"] & 0x80) == 0:
        fails.append("挂起后 SR2.SUS != 1 ⇒ 75h 未被芯片接受")
    if s["g_qspi_sus_resume_seen"] != 1:
        fails.append("Resume 后 BUSY 未置位 ⇒ 7Ah 未被芯片接受")
    if s["g_qspi_sus_final_busy"] != 0:
        fails.append("清理后 BUSY != 0 ⇒ 擦除未完成/状态读取失败")
    if s["g_qspi_sus_final_sus"] != 0:
        fails.append("清理后 SUS != 0 ⇒ Flash 仍挂起")
    if s["g_qspi_sus_xip_bad"] != 0:
        fails.append("挂起期间 XIP 读 %d 字节失配" % s["g_qspi_sus_xip_bad"])
    if s["g_qspi_sus_erase_ff"] != 1:
        fails.append("Resume 后扇区未擦成 0xFF")
    if s["g_fault"] != 0:
        faults = bench.rd("g_fault")[0]
        fails.append("g_fault=%d" % faults)
    if s["g_qspi_mm_ok"] != 1:
        fails.append("g_qspi_mm_ok=%d（映射未恢复）" % s["g_qspi_mm_ok"])
    l1 = s["g_loop_count"]
    time.sleep(0.3)
    l2 = bench.rd("g_loop_count")[0]
    if l2 <= l1:
        fails.append("g_loop_count 停滞（%d→%d），XIP 读把主循环卡住了" % (l1, l2))

    print("证据：探测扇区 0x%06X，pattern_ok=%d，挂起 SR2.SUS=%d，"
          "Resume BUSY_seen=%d，最终 BUSY=%d/SUS=%d，剩余擦除 %d ms，"
          "挂起期间 XIP 读 64B %d us，tick_max 增量=%d ms，defer=%d"
          % (s["g_qspi_sus_addr"], s["g_qspi_sus_pattern_ok"],
             1 if (s["g_qspi_sus_sr2"] & 0x80) else 0,
             s["g_qspi_sus_resume_seen"], s["g_qspi_sus_final_busy"],
             s["g_qspi_sus_final_sus"], s["g_qspi_sus_resume_ms"],
             s["g_qspi_sus_xip_us"], s["g_tick_ms_max"] - base["g_tick_ms_max"],
             s["g_qspi_sus_defer_cnt"]))
    if fails:
        for f in fails:
            print("  [FAIL] " + f)
        return False
    if mode is not None and (mode & 0x80000000):
        print("A/B 分时：windows=%d total=%dms max_window=%dus xip_bad=%d"
              % (s["g_qspi_ab_windows"], s["g_qspi_ab_total_ms"],
                 s["g_qspi_ab_max_win_us"], s["g_qspi_ab_xip_bad"]))
    print("  [PASS] 擦除挂起期间 XIP 读正常，Resume 能完成擦除")
    return True


def main():
    repeat = 1
    inject_fault = "--inject-fault" in sys.argv
    inject_hard = "--inject-hard" in sys.argv
    inject_exit = "--inject-exit" in sys.argv
    inject_timeout = "--inject-timeout" in sys.argv
    inject_final_mmap = "--inject-final-mmap" in sys.argv
    ab_mode = None
    if "--ab" in sys.argv:
        w_ms = int(sys.argv[sys.argv.index("--ab") + 1])
        ab_mode = 0x80000000 | ((w_ms & 0xFF) << 16) | 1
    if "--repeat" in sys.argv:
        repeat = int(sys.argv[sys.argv.index("--repeat") + 1])
    base = snap()
    show("基线", base)
    ok = True
    for i in range(1, repeat + 1):
        if inject_hard:
            if not one_hard(i, base):
                ok = False
            time.sleep(16.0)             # 等受控复位完成
            base = snap()
            continue
        if inject_exit:
            if not one_mask(i, base, 0x800, 18, 0):
                ok = False
            base = snap()
            continue
        if inject_timeout:
            if not one_mask(i, base, 0x1000, 39, 1):
                ok = False
            time.sleep(16.0)
            base = snap()
            continue
        if inject_final_mmap:
            if not one_mask(i, base, 0x2000, 38, 1):
                ok = False
            time.sleep(16.0)
            base = snap()
            continue
        if not one(i, base, inject_fault, ab_mode):
            ok = False
        base = snap()
    print("\n==== %s（%d 次）====" % ("PASS" if ok else "FAIL", repeat))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
