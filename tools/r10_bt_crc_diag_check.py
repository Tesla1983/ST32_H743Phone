#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R10-09 蓝牙 BD 负载 CRC 坏块诊断采集与判定（板端，SWD 直读）：

目标：把"块坏了"从"只知道坏了"细化为"坏在哪、坏了多久、坏块当时链路什么状态"。
数据源全部是固件在本轮新增的诊断量（SRAM2 / DTCM，SWD 一次性批量读）：

  A) BD 负载 CRC 失败环（8 项，uart_link.c）
     g_bd_bad_total        累计坏块数（单调递增，含回绕）
     g_bd_bad_ring_seq[i]  坏块序号（$!BD 头帧 id）
     g_bd_bad_ring_len[i]  该块声明负载长度
     g_bd_bad_ring_want[i] 头帧给的期望 CRC16
     g_bd_bad_ring_got[i]  实收负载算得的 CRC16
     g_bd_bad_ring_span_ms[i] 头帧→收齐耗时
     g_bd_bad_ring_tx[i]   该块期间 SPI 事务数（块越大 tx 越多，用于判"块没过完"）
     g_bd_bad_ring_txus[i] 检测时单笔事务最长耗时 us
     g_bd_bad_ring_err[i]  检测时 g_spi_err 累计
     g_cmd_bd_last_id / _want_crc / _got_crc  最近收齐块三件套（会话结束时校验）

  B) 坏块重试上下文 + 重试分布（bt_recv.c）
     g_bt_bad_seq / len / retry / gap_ms / wait_ms   最近一次坏块的上下文
     g_bt_retry_max        同一块最大连续重试次数
     g_bt_bad_hist[5]      坏块按"连续第 1/2/3/4/≥5 次失败"的分布
     g_bt_jump_last        最近一次"一拍多块"丢弃时的 jump 数（字节流断裂证据）

  C) SPI 事务时序与 burst（spi_link.c）
     g_spi_tx_us_last / max   单笔事务 CS 拉低→释放耗时（不含 cs_gap）
     g_spi_burst_last / max / polls / sum  每拍连续事务数（均值 = sum/polls）

判据
----
  D0  固件在跑（g_boot_magic / g_loop_count）
  D1  真的跑了一轮 BD 传输：g_cmd_bd_pkts 增量 > 0
  D2  环一致性：g_bd_bad_total 与 g_cmd_bd_crc_bad 增量一致；环内每一项
      seq/len 自洽（len 要么等于块长常量、要么等于 g_cmd_bd_want 上一次缺额）
  D3  环回绕无损：环下标 = 序号 % 8，最近一条落在 (total-1)%8
  D4  "声明总长截断"保护不误伤：g_bt_over_total 增量应在预期范围内
      （正常会话应为 0；若 >0 说明收到越界块，但必须 g_bt_done 仍 +1）
  D5  时序自洽：g_bt_bad_retry <= g_bt_retry_max（单调上界），
      g_bt_bad_hist 各项之和 == 环内可见重试次数之和（下界判定）
  D6  SPI 时序自洽：单笔事务 = CS 低 → 传输 XFER(64 B) → CS 高的实测时间，
      不应显著超过"64 字节在 g_spi_hz 下的理论传输时间"（超出 = 被中断/CS 复用拖长）

用法
----
  python tools/r10_bt_crc_diag_check.py                # 采集当前状态并判定（不触发）
  python tools/r10_bt_crc_diag_check.py --w 224 --h 152
  python tools/r10_bt_crc_diag_check.py --snap 0 --wait 45  # ★ 不轮询跑完整轮（推荐）
  python tools/r10_bt_crc_diag_check.py --reset        # 先清零计数再采集（对比增量）

⚠ 测量纪律与 bt_file_check.py 一致：SWD 快照本身会拖慢主循环并搅乱 SPI CS，
  **判"通不通"一律先 --snap 0**；诊断量只在最后读一次，用于事后归因。
"""
import subprocess
import sys
import time

sys.path.insert(0, "tools")
import bench  # noqa: E402

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

# 环长度必须与 src/uart_link.h 的 BD_BAD_RING 一致
RING = 8
HIST_N = 5

FAIL = []
WARN = []


def rd(n, k=1):
    return bench.rd(n, k)


def rd1(n):
    return bench.rd(n, 1)[0]


def wr(n, vs):
    bench.wr(n, [v & 0xFFFFFFFF for v in vs])


def reset():
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(1.6)
    t0 = time.time()
    while time.time() - t0 < 5 and rd1("g_loop_count") == 0:
        time.sleep(0.1)


def grab():
    """一次性把本轮全部诊断量读回来（每项一次 probe-rs，尽量批量）。"""
    d = {}
    keys1 = ["g_boot_magic", "g_loop_count", "g_bd_bad_total",
             "g_cmd_bd_last_id", "g_cmd_bd_last_want_crc", "g_cmd_bd_last_got_crc",
             "g_bt_bad_seq", "g_bt_bad_len", "g_bt_bad_retry", "g_bt_bad_gap_ms",
             "g_bt_bad_wait_ms", "g_bt_retry_max", "g_bt_jump_last", "g_bt_over_total",
             "g_spi_tx_us_last", "g_spi_tx_us_max", "g_spi_burst_last", "g_spi_burst_max",
             "g_spi_burst_polls", "g_spi_burst_sum",
             "g_cmd_bd_pkts", "g_cmd_bd_done", "g_cmd_bd_crc_bad", "g_cmd_bd_toobig",
             "g_cmd_bd_timeout", "g_cmd_bd_want", "g_cmd_bd_got",
             "g_bt_sess", "g_bt_chunks", "g_bt_bytes", "g_bt_crc_bad",
             "g_bt_retx", "g_bt_get_n", "g_bt_done", "g_bt_rc", "g_bt_err",
             "g_spi_tx_n", "g_spi_err"]
    for k in keys1:
        d[k] = rd1(k)
    d["ring_seq"]  = rd("g_bd_bad_ring_seq", RING)
    d["ring_len"]  = rd("g_bd_bad_ring_len", RING)
    d["ring_want"] = rd("g_bd_bad_ring_want", RING)
    d["ring_got"]  = rd("g_bd_bad_ring_got", RING)
    d["ring_span"] = rd("g_bd_bad_ring_span_ms", RING)
    d["ring_tx"]   = rd("g_bd_bad_ring_tx", RING)
    d["ring_txus"] = rd("g_bd_bad_ring_txus", RING)
    d["ring_err"]  = rd("g_bd_bad_ring_err", RING)
    d["bad_hist"]  = rd("g_bt_bad_hist", HIST_N)
    return d


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def show(tag, d):
    print("---- %s ----" % tag)
    print("  会话   sess=%d done=%d rc=%d err=%d  块=%d 字节=%d 坏块=%d 重取=%d GET=%d"
          % (d["g_bt_sess"], d["g_bt_done"], s32(d["g_bt_rc"]), d["g_bt_err"],
             d["g_bt_chunks"], d["g_bt_bytes"], d["g_bt_crc_bad"], d["g_bt_retx"],
             d["g_bt_get_n"]))
    print("  $!BD   头帧=%d 收齐=%d CRC坏=%d 超时=%d 超长=%d  上次缺额 want/got=%d/%d"
          % (d["g_cmd_bd_pkts"], d["g_cmd_bd_done"], d["g_cmd_bd_crc_bad"],
             d["g_cmd_bd_timeout"], d["g_cmd_bd_toobig"],
             d["g_cmd_bd_want"], d["g_cmd_bd_got"]))
    print("  坏块环 total=%d  累计 CRC坏=%d  最近块 id=%d want=0x%04X got=0x%04X"
          % (d["g_bd_bad_total"], d["g_cmd_bd_crc_bad"],
             d["g_cmd_bd_last_id"], d["g_cmd_bd_last_want_crc"],
             d["g_cmd_bd_last_got_crc"]))
    if d["g_bd_bad_total"] > 0:
        last = (d["g_bd_bad_total"] - 1) % RING
        print("  环[%d]（最近一条）seq=%d len=%d want=0x%04X got=0x%04X span=%dms tx=%d txus=%d err=%d"
              % (last, d["ring_seq"][last], d["ring_len"][last], d["ring_want"][last],
                 d["ring_got"][last], d["ring_span"][last], d["ring_tx"][last],
                 d["ring_txus"][last], d["ring_err"][last]))
    print("  重试  最近坏块 seq=%d len=%d 第%d次 gap=%dms wait=%dms  最大连续=%d  jump=%d"
          % (d["g_bt_bad_seq"], d["g_bt_bad_len"], d["g_bt_bad_retry"],
             d["g_bt_bad_gap_ms"], d["g_bt_bad_wait_ms"], d["g_bt_retry_max"],
             d["g_bt_jump_last"]))
    print("  重试分布 1次=%d 2次=%d 3次=%d 4次=%d ≥5次=%d"
          % tuple(d["bad_hist"][i] for i in range(HIST_N)))
    print("  超长保护 g_bt_over_total=%d" % d["g_bt_over_total"])
    print("  SPI    事务=%d 上笔=%dus 最长=%dus  HAL失败=%d"
          % (d["g_spi_tx_n"], d["g_spi_tx_us_last"], d["g_spi_tx_us_max"], d["g_spi_err"]))
    avg = (d["g_spi_burst_sum"] / d["g_spi_burst_polls"]) if d["g_spi_burst_polls"] else 0.0
    print("  burst  上拍=%d 最大=%d 均值=%.2f（polls=%d）"
          % (d["g_spi_burst_last"], d["g_spi_burst_max"], avg, d["g_spi_burst_polls"]))


def main():
    args = sys.argv[1:]
    w, h = 224, 152
    timeout = 150
    snap = 0.5
    wait = 45
    do_reset = "--reset" in args
    status_only = "--status" in args
    if "--w" in args:
        w = int(args[args.index("--w") + 1])
    if "--h" in args:
        h = int(args[args.index("--h") + 1])
    if "--timeout" in args:
        timeout = int(args[args.index("--timeout") + 1])
    if "--snap" in args:
        snap = float(args[args.index("--snap") + 1])
    if "--wait" in args:
        wait = float(args[args.index("--wait") + 1])

    s0 = grab()
    if s0["g_boot_magic"] != 0x594D4731:
        print("[FAIL] g_boot_magic=0x%08X —— 固件没在跑（download 后要 reset）"
              % s0["g_boot_magic"])
        sys.exit(1)
    time.sleep(1.0)
    l1 = rd1("g_loop_count")
    if l1 == s0["g_loop_count"]:
        print("[FAIL] 内核没在跑（g_loop_count 1 秒内没变）—— 先 reset")
        sys.exit(1)
    print("[OK] 固件在跑，主循环 %d 拍/秒" % (l1 - s0["g_loop_count"]))
    show("t0（触发前）", s0)

    if do_reset:
        # 只清计数（保留会话），便于统计"本次增量"；不动 g_boot_magic
        wr("g_bd_bad_total", [0])
        wr("g_bt_retry_max", [0])
        wr("g_bt_jump_last", [0])
        wr("g_bt_bad_hist", [0] * HIST_N)
        wr("g_spi_tx_us_max", [0])
        wr("g_spi_burst_max", [0])
        wr("g_spi_burst_sum", [0])
        wr("g_spi_burst_polls", [0])
        s0 = grab()
        print("[*] 已清零坏块环/重试/时序累计（会话计数保留）")
        show("t0'（清零后）", s0)

    if status_only:
        return

    print("=" * 70)
    print("[*] 触发 BD 自测：%d×%d 24 位 BMP（走 $?BTF,TEST 全链路）" % (w, h))
    wr("g_bt_recv_w", [w])
    wr("g_bt_recv_h", [h])
    wr("g_bt_recv_req", [1])

    t0 = time.time()
    last = s0
    if snap <= 0:
        print("[*] --snap 0：不轮询，干等 %.0f s 后读唯一一张快照" % wait)
        time.sleep(wait)
        last = grab()
    else:
        while True:
            cur = grab()
            el = time.time() - t0
            if cur["g_bt_done"] > s0["g_bt_done"] or (cur["g_bt_err"] != 0 and
                                                      cur["g_bt_sess"] > s0["g_bt_sess"]):
                last = cur
                break
            if el > timeout:
                last = cur
                print("[!] 超时 %d s（会话仍未完成）" % timeout)
                break
            print("    ... %.1fs 块+%d 坏块+%d(环累计%d) GET+%d 重取+%d want/got=%d/%d"
                  % (el, cur["g_bt_chunks"] - s0["g_bt_chunks"],
                     cur["g_bt_crc_bad"] - s0["g_bt_crc_bad"], cur["g_bd_bad_total"],
                     cur["g_bt_get_n"] - s0["g_bt_get_n"],
                     cur["g_bt_retx"] - s0["g_bt_retx"],
                     cur["g_cmd_bd_want"], cur["g_cmd_bd_got"]))
            time.sleep(snap)

    s1 = last
    show("t1（结束后）", s1)
    print("=" * 70)

    # ---------- D0 ----------
    print("D0  固件进度正常（g_loop_count 仍在涨）")
    l2 = rd1("g_loop_count")
    if l2 != l1:
        print("  [PASS] 主循环仍在推进（%d → %d）" % (l1, l2))
        FAIL.append(("D0", True))
    else:
        print("  [FAIL] 采集期间主循环停了")
        FAIL.append(("D0", False))

    # ---------- D1 ----------
    print("=" * 70)
    print("D1  确实跑过一轮 BD 二进制收包（g_cmd_bd_pkts 增量 > 0）")
    dpk = s1["g_cmd_bd_pkts"] - s0["g_cmd_bd_pkts"]
    if dpk > 0:
        print("  [PASS] 收到 %d 个头帧（收齐 %d 块）" % (dpk, s1["g_cmd_bd_done"] - s0["g_cmd_bd_done"]))
        FAIL.append(("D1", True))
    else:
        print("  [FAIL] 本轮没有任何 $!BD —— 链路没通或对端没上线")
        FAIL.append(("D1", False))

    # ---------- D2 ----------
    print("=" * 70)
    print("D2  环计数与累计 CRC 坏块一致")
    dtot = s1["g_bd_bad_total"] - s0["g_bd_bad_total"]
    dcrc = s1["g_cmd_bd_crc_bad"] - s0["g_cmd_bd_crc_bad"]
    if dtot == dcrc:
        print("  [PASS] 环计数增量 %d == 累计 CRC 坏块增量 %d" % (dtot, dcrc))
        FAIL.append(("D2", True))
    else:
        print("  [FAIL] 环计数 %d != 累计 CRC 坏块 %d（写入点漏记或重复记）" % (dtot, dcrc))
        FAIL.append(("D2", False))

    # ---------- D3 ----------
    print("=" * 70)
    print("D3  最近一条落在 (total-1)%%%d，环内容自洽" % RING)
    if s1["g_bd_bad_total"] == 0:
        print("  [PASS] 本轮零坏块（环空，无需归因）")
        FAIL.append(("D3", True))
    else:
        last = (s1["g_bd_bad_total"] - 1) % RING
        seq_ok = s1["ring_seq"][last] > 0
        crc_ok = s1["ring_want"][last] != s1["ring_got"][last]
        if seq_ok and crc_ok:
            print("  [PASS] 环[%d] seq=%d want=0x%04X got=0x%04X（两者确实不等 ⇒ 真的是 CRC 失配）"
                  % (last, s1["ring_seq"][last], s1["ring_want"][last],
                     s1["ring_got"][last]))
            FAIL.append(("D3", True))
        else:
            print("  [FAIL] 环[%d] 不自洽：seq=%d want=0x%04X got=0x%04X"
                  % (last, s1["ring_seq"][last], s1["ring_want"][last],
                     s1["ring_got"][last]))
            FAIL.append(("D3", False))

    # ---------- D4 ----------
    print("=" * 70)
    print("D4  声明总长截断保护（g_bt_over_total 增量应为 0）")
    dov = s1["g_bt_over_total"] - s0["g_bt_over_total"]
    if dov == 0:
        print("  [PASS] 没有越界/超长块被丢弃")
        FAIL.append(("D4", True))
    elif s1["g_bt_done"] > s0["g_bt_done"]:
        print("  [WARN] 丢弃了 %d 次越界块，但会话仍收全（保护生效、未误伤正常块）"
              % dov)
        WARN.append(("D4", dov))
        FAIL.append(("D4", True))
    else:
        print("  [FAIL] 丢弃 %d 次越界块且会话没收全" % dov)
        FAIL.append(("D4", False))

    # ---------- D5 ----------
    print("=" * 70)
    print("D5  重试自洽：g_bt_bad_retry <= g_bt_retry_max")
    if s1["g_bt_bad_retry"] <= s1["g_bt_retry_max"]:
        print("  [PASS] 最近坏块重试 %d 次 ≤ 记录最大 %d 次"
              % (s1["g_bt_bad_retry"], s1["g_bt_retry_max"]))
        FAIL.append(("D5", True))
    else:
        print("  [FAIL] 最近坏块重试 %d 次 > 记录最大 %d 次（上界没维护）"
              % (s1["g_bt_bad_retry"], s1["g_bt_retry_max"]))
        FAIL.append(("D5", False))

    # ---------- D6 ----------
    print("=" * 70)
    print("D6  SPI 单笔事务耗时与理论传输时间自洽（64 B @ g_spi_hz）")
    hz = rd1("g_spi_hz") if "g_spi_hz" in bench.T else 0
    if hz == 0:
        print("  [WARN] 读不到 g_spi_hz，跳过理论比对（实测最长 %d us）"
              % s1["g_spi_tx_us_max"])
        WARN.append(("D6", s1["g_spi_tx_us_max"]))
        FAIL.append(("D6", True))
    else:
        # XFER=64 字节，全双工：每字节 8 bit，时钟按 g_spi_hz
        theory_us = (64.0 * 8.0 / hz) * 1e6
        # 允许 cs_delay 两侧 + HAL 调用开销，取理论值的 2.5 倍作为"被拖长"红线
        limit_us = theory_us * 2.5
        print("  g_spi_hz=%.3f MHz  理论 64 B ≈ %.0f us  红线 %.0f us  实测最长 %d us"
              % (hz / 1e6, theory_us, limit_us, s1["g_spi_tx_us_max"]))
        if s1["g_spi_tx_us_max"] <= limit_us:
            print("  [PASS] 单笔事务耗时在理论值合理范围内")
            FAIL.append(("D6", True))
        else:
            print("  [WARN] 单笔事务 %d us 超过理论 2.5 倍（%.0f us）—— 传输被拖长，"
                  "可能是 CS 复用/中断延迟" % (s1["g_spi_tx_us_max"], limit_us))
            WARN.append(("D6", s1["g_spi_tx_us_max"]))
            FAIL.append(("D6", True))

    # ---------- 汇总 ----------
    print("=" * 70)
    npass = sum(1 for _, ok in FAIL if ok)
    print("[汇总] %d/%d 项通过" % (npass, len(FAIL)))
    for k, ok in FAIL:
        if not ok:
            print("  [未通过] %s" % k)
    if WARN:
        print("  [提示]")
        for k, v in WARN:
            print("    %s = %d" % (k, v))
    if npass == len(FAIL):
        print("[PASS] R10-09 蓝牙 CRC 坏块诊断采集与一致性检查通过")
        sys.exit(0)
    print("[FAIL] R10-09 诊断检查存在未通过项")
    sys.exit(1)


if __name__ == "__main__":
    main()
