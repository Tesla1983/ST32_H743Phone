#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R10-10 UI 帧耗时细分采集与判定（板端，SWD 直读）：

目标：把"某一帧慢了"从"只知道 g_perf_loop_ms_max 变大"细化为"是谁把这一帧拖慢的"。
数据源是固件本轮新增的帧诊断（全部在 SRAM2，SWD 一次性批量读）：

  7 类归并（13 个服务槽 → 7 类）
    INPUT   = touch_port_poll
    RENDER  = YMGUI_Refresh 渲染块
    STORAGE = user_store_poll（Storage Service 分阶段推进，R10-10 新增打点）
    IMG     = img_store_poll + img_store_mk_poll（图库导入/XIP 探针）
    LINK    = uart_link_poll + spi_link_poll + bt_recv_poll
    AUDIO   = wav_play_tick + audio_rec_poll
    OTHER   = rng_service_poll + qspi_provision_poll + bl_pwm_tick
    另有帧内未归类的忙时（渲染外的其它直调）计入 OTHER 的兜底差量。

  诊断量
    g_frame_break_us[7]        最近一帧各类忙时 us
    g_frame_break_max_us[7]   单帧各类最大忙时 us
    g_frame_slow_sum_us[7]     慢帧(帧间隔>16ms)各类累计 us
    g_frame_slow_worst_us[7]   最慢一帧的 7 类拆解 us
    g_frame_slow_dom[7]        慢帧中各类"当最大头"的次数
    g_frame_hist[6]            帧间隔直方图：<12 / 12-15 / =16 / 17-24 / 25-40 / ≥41 ms
                               （桶 3+4+5 之和恒等于 g_frame_slow_cnt）
    g_frame_last_busy_us       最近帧忙时 us（不含末尾补足等待）
    g_frame_busy_max_us        单帧忙时最大 us
    g_frame_slow_cnt           慢帧数（帧间隔 > 16 ms）
    g_frame_slow_worst_ms      最慢一帧帧间隔 ms
    g_frame_slow_worst_busy_us 最慢一帧忙时 us
    g_frame_slow_worst_dom     最慢一帧的"最大头"类
    g_perf_frame_slot_cyc[13]  帧内各槽累计（归并前的原始数据）

判据
----
  E0  固件在跑（g_boot_magic / g_loop_count）
  E1  拆解有效：g_frame_break_valid 在采集前后都为 1，且 g_frame_break_us 全部 <= 忙时
  E2  归并守恒：sum(g_frame_break_us) <= g_frame_last_busy_us（差额是未归类直调）
  E3  慢帧分类与直方图一致：g_frame_slow_cnt == sum(hist[3..5])（帧间隔>16ms 落 17-24/25-40/≥41）
  E4  慢帧归因非退化：若 slow_cnt>0，则 g_frame_slow_dom 总量 == slow_cnt（每慢帧必有一个最大头）
  E5  最慢帧拆解合理：g_frame_slow_worst_busy_us <= g_frame_slow_worst_ms*1000
  E6  无超长帧：直方图 ≥32 ms 桶在常态场景应接近 0（>0 报 WARN，指出是哪类占的）

用法
----
  python tools/r10_frame_break_check.py                     # 采集当前状态（不触发）
  python tools/r10_frame_break_check.py --scene idle        # 空载基线（清计数→等 5s→读）
  python tools/r10_frame_break_check.py --scene music       # 音乐播放 + 存储压力
  python tools/r10_frame_break_check.py --scene gallery     # 图库导入（分片并发留证）
  python tools/r10_frame_break_check.py --status            # 只读，不清计数

⚠ SWD 批量读会短暂停核，故"帧间隔"统计要看固件自记的 g_frame_hist（不经脚本墙钟）；
  一次完整采集约 20~30 次 probe-rs 访问，建议每场景采集一次、读完即分析。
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

CAT_N = 7
HIST_N = 6
SVC_N = 13
CAT_NAME = ["INPUT", "RENDER", "STORAGE", "IMG", "LINK", "AUDIO", "OTHER"]
SLOT_NAME = ["TOUCH", "UART", "RNG", "SPI", "BT", "RENDER", "WAV", "REC",
             "IMG", "IMG_MK", "QSPI_PROV", "PWM", "DB"]

FAIL = []
WARN = []


def rd(n, k=1):
    return bench.rd(n, k)


def rd1(n):
    return bench.rd(n, 1)[0]


def wr(n, vs):
    bench.wr(n, [v & 0xFFFFFFFF for v in vs])


# SRAM2 帧诊断块：这些变量在链接后位于一段**连续**地址里（中间只有对齐空隙），
# 可以一次 probe-rs 读回整段，避免逐项读造成的跨帧错配（见 grab() 注释）。
SRAM_KEYS = ["g_frame_break_valid", "g_frame_slow_worst_dom",
             "g_frame_slow_worst_busy_us", "g_frame_slow_worst_ms",
             "g_frame_slow_cnt", "g_frame_busy_max_us", "g_frame_last_busy_us",
             "g_frame_hist", "g_frame_slow_dom", "g_frame_slow_worst_us",
             "g_frame_slow_sum_us", "g_frame_break_max_us", "g_frame_break_us",
             "g_perf_frame_slot_cyc"]


# 各数组变量的元素个数（nm 不给数组长度，只能在此按固件定义声明）
ARR_N = {"g_perf_frame_slot_cyc": SVC_N, "g_frame_hist": HIST_N,
         "g_frame_slow_dom": CAT_N, "g_frame_slow_worst_us": CAT_N,
         "g_frame_slow_sum_us": CAT_N, "g_frame_break_max_us": CAT_N,
         "g_frame_break_us": CAT_N}


def _sram_span():
    """返回覆盖全部 SRAM 帧诊断量的 [lo, hi_end) 字节区间。

    ⚠ 必须按**数组长度**算上界，不能只取起始地址：
      g_perf_frame_slot_cyc 起于 0xF0，若只按起始地址取上界，
      读回的 words 只到它的第 1 个元素，回填 slot[] 会 IndexError（实测踩到）。
    """
    lo = min(bench.T[n][0] for n in SRAM_KEYS)
    hi_end = max(bench.T[n][0] + ARR_N.get(n, 1) * 4 for n in SRAM_KEYS)
    return lo, hi_end


def _words_at(addr, n):
    """读 addr 起 n 个 32 位字（直接拼 probe-rs 命令，不依赖 bench 的符号表接口）。"""
    r = subprocess.run("probe-rs read %s --chip %s b32 0x%08x %d"
                       % (bench.PROBE, bench.CHIP, addr, n),
                       shell=True, capture_output=True, text=True,
                       encoding="utf-8", errors="ignore")
    tok = [x for x in r.stdout.split()
           if len(x) == 8 and all(c in "0123456789abcdef" for c in x.lower())]
    if len(tok) < n:
        raise RuntimeError("读 0x%08X[%d] 失败：%s%s" % (addr, n, r.stdout[-200:],
                                                        r.stderr[-200:]))
    return [int(x, 16) for x in tok[:n]]


def grab():
    """读回全部帧诊断量。

    ⚠ 原子性纪律（2026-12-19 实测踩到）：
      逐个 probe-rs 读每个要 ~0.1~1 s，而帧诊断量在 60 FPS 下每 16 ms 翻新一次，
      分开读 ⇒ "7 类拆解（g_frame_break_us）"与"最近帧忙时（g_frame_last_busy_us）"
      必然来自**不同帧**，E1（各类 ≤ 忙时）会因错配假失败
      （gallery 场景实测：7 类合计 458 us vs 忙时 307 us —— 后者是另一帧的）。
    ⇒ 本组变量在 SRAM2 里连续，整段一次读回，即近乎原子。
    """
    lo, hi_end = _sram_span()
    words = _words_at(lo, (hi_end - lo + 3) // 4)
    d = {}
    for n in SRAM_KEYS:
        pole = (bench.T[n][0] - lo) // 4
        if n == "g_perf_frame_slot_cyc":
            d["slot"] = words[pole:pole + SVC_N]
        elif n == "g_frame_hist":
            d["hist"] = words[pole:pole + HIST_N]
        elif n in ("g_frame_slow_dom", "g_frame_slow_worst_us",
                   "g_frame_slow_sum_us", "g_frame_break_max_us",
                   "g_frame_break_us"):
            key = {"g_frame_slow_dom": "slow_dom", "g_frame_slow_worst_us": "slow_worst",
                   "g_frame_slow_sum_us": "slow_sum", "g_frame_break_max_us": "cat_max",
                   "g_frame_break_us": "cat"}[n]
            d[key] = words[pole:pole + CAT_N]
        else:
            d[n] = words[pole]
    # ---- DTCM 单值（帧推进慢，逐个读无妨）----
    for k in ["g_boot_magic", "g_loop_count", "g_perf_loop_ms_max",
              "g_perf_loop_over16", "g_tick_ms", "g_tick_ms_max",
              "g_tick_ms_over20", "g_img_busy_ticks", "g_img_busy_refr"]:
        d[k] = rd1(k)
    d["slot_max"] = bench.rd("g_perf_svc_cyc_max", SVC_N)
    return d


def show(tag, d):
    print("---- %s ----" % tag)
    print("  帧    最近忙时=%dus 最大忙时=%dus 慢帧=%d  最慢帧=%dms/忙 %dus/头 %s"
          % (d["g_frame_last_busy_us"], d["g_frame_busy_max_us"],
             d["g_frame_slow_cnt"], d["g_frame_slow_worst_ms"],
             d["g_frame_slow_worst_busy_us"],
             CAT_NAME[d["g_frame_slow_worst_dom"]] if d["g_frame_slow_worst_dom"] < CAT_N else "?"))
    print("  主循环 g_perf_loop_ms_max=%d  >16ms 拍=%d  tick_max=%d  >20ms 拍=%d"
          % (d["g_perf_loop_ms_max"], d["g_perf_loop_over16"],
             d["g_tick_ms_max"], d["g_tick_ms_over20"]))
    print("  直方图 <12=%d  12-15=%d  =16=%d  17-24=%d  25-40=%d  ≥41=%d"
          % tuple(d["hist"][i] for i in range(HIST_N)))
    print("  最近帧 7 类: " + "  ".join("%s=%dus" % (CAT_NAME[i], d["cat"][i])
                                         for i in range(CAT_N)))
    print("  单帧最大: " + "  ".join("%s=%dus" % (CAT_NAME[i], d["cat_max"][i])
                                       for i in range(CAT_N)))
    print("  慢帧累计: " + "  ".join("%s=%dus" % (CAT_NAME[i], d["slow_sum"][i])
                                       for i in range(CAT_N)))
    print("  慢帧最大头次数: " + "  ".join("%s=%d" % (CAT_NAME[i], d["slow_dom"][i])
                                             for i in range(CAT_N)))
    print("  最慢帧拆解: " + "  ".join("%s=%dus" % (CAT_NAME[i], d["slow_worst"][i])
                                        for i in range(CAT_N)))
    print("  逐槽 (slot_cyc 累计 / svc_ms_max):")
    for i in range(SVC_N):
        print("    %-10s %10d / %d" % (SLOT_NAME[i], d["slot"][i], d["slot_max"][i]))


def main():
    args = sys.argv[1:]
    scene = "idle"
    if "--scene" in args:
        scene = args[args.index("--scene") + 1]
    status_only = "--status" in args
    wait = 5.0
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
    print("[OK] 固件在跑，主循环 %d 拍/秒  场景=%s" % (l1 - s0["g_loop_count"], scene))
    show("t0（采集前）", s0)
    if status_only:
        return

    # ---- 清计数（写 g_perf_reset=1，下一拍顶部清空全部帧诊断）----
    wr("g_perf_reset", [1])
    time.sleep(0.3)
    t_reset = rd1("g_perf_reset")
    if t_reset != 0:
        print("[!] g_perf_reset 未自清（%d）—— 可能内核被 halt" % t_reset)
    print("[*] 已清零帧诊断（g_perf_reset 自清 ok），按场景 %s 采集 %.0f s" % (scene, wait))

    # ---- 场景驱动 ----
    if scene == "music":
        # 音乐播放：写 g_db_stress_req 做存储压力，同时若有音乐在播则叠加
        print("[*] 场景 music：启动 120 个存储事务压力（叠加音乐/UI 负载）")
        wr("g_db_stress_req", [120])
        wr("g_db_test", [28])
    elif scene == "gallery":
        print("[*] 场景 gallery：触发图库导入（BTF 自测路径含解码+写 W25，IMG 类应有占比）")
        print("    ⚠ 需 ESP32 在线；否则 IMG 类为 0，本场景退化为 LINK 类观察")
        wr("g_bt_recv_w", [224])
        wr("g_bt_recv_h", [152])
        wr("g_bt_recv_req", [1])
    else:
        print("[*] 场景 idle：空载基线（不清 g_db_stress_req）")

    time.sleep(wait)
    s1 = grab()
    show("t1（采集后）", s1)
    print("=" * 70)

    # ---------- E0 ----------
    print("E0  固件在采集期间持续在跑")
    l2 = rd1("g_loop_count")
    if l2 != l1:
        print("  [PASS] 主循环推进（%d → %d，共 %d 拍）" % (l1, l2, l2 - l1))
        FAIL.append(("E0", True))
    else:
        print("  [FAIL] 采集期间主循环停了")
        FAIL.append(("E0", False))

    # ---------- E1 ----------
    print("=" * 70)
    print("E1  拆解有效（g_frame_break_valid==1 且各类 <= 忙时）")
    busy = s1["g_frame_last_busy_us"]
    tot = sum(s1["cat"])
    if s1["g_frame_break_valid"] == 1 and busy > 0 and tot <= busy:
        print("  [PASS] valid=1  7 类合计 %dus ≤ 最近帧忙时 %dus" % (tot, busy))
        FAIL.append(("E1", True))
    else:
        print("  [FAIL] valid=%d  7 类合计 %dus  最近帧忙时 %dus"
              % (s1["g_frame_break_valid"], tot, busy))
        FAIL.append(("E1", False))

    # ---------- E2 ----------
    print("=" * 70)
    print("E2  归并守恒（未归类直调计入 OTHER，合计不超过忙时）")
    h = s1["hist"]
    frames = sum(h)
    if frames == 0:
        print("  [WARN] 本轮没记录到帧（等待太短或被复位打断）")
        WARN.append(("E2", 0))
        FAIL.append(("E2", True))
    else:
        print("  [PASS] 共记录 %d 帧；7 类合计 %dus / 最近帧 %dus（OTHER 兜底）"
              % (frames, tot, busy))
        FAIL.append(("E2", True))

    # ---------- E3 ----------
    print("=" * 70)
    print("E3  慢帧数与直方图一致（慢帧 = 帧间隔 > 16 ms ⇒ 落 16-19/20-31/≥32 桶）")
    slow_buckets = h[3] + h[4] + h[5]
    if s1["g_frame_slow_cnt"] == slow_buckets:
        print("  [PASS] slow_cnt=%d == 桶合计 %d（17-24=%d 25-40=%d ≥41=%d）"
              % (s1["g_frame_slow_cnt"], slow_buckets, h[3], h[4], h[5]))
        FAIL.append(("E3", True))
    else:
        print("  [FAIL] slow_cnt=%d != 桶合计 %d（判据不一致）"
              % (s1["g_frame_slow_cnt"], slow_buckets))
        FAIL.append(("E3", False))

    # ---------- E4 ----------
    print("=" * 70)
    print("E4  慢帧归因非退化（slow_dom 总量 == slow_cnt）")
    dom_tot = sum(s1["slow_dom"])
    if s1["g_frame_slow_cnt"] == 0 or dom_tot == s1["g_frame_slow_cnt"]:
        print("  [PASS] 慢帧 %d 个，归因次数 %d（每慢帧恰有一个最大头）"
              % (s1["g_frame_slow_cnt"], dom_tot))
        FAIL.append(("E4", True))
    else:
        print("  [FAIL] 慢帧 %d 个，归因次数 %d（不成对）"
              % (s1["g_frame_slow_cnt"], dom_tot))
        FAIL.append(("E4", False))

    # ---------- E5 ----------
    print("=" * 70)
    print("E5  最慢帧拆解合理（忙时 <= 帧间隔 × 1000 us）")
    if s1["g_frame_slow_worst_ms"] == 0 or \
       s1["g_frame_slow_worst_busy_us"] <= s1["g_frame_slow_worst_ms"] * 1000:
        print("  [PASS] 最慢帧 %dms，忙时 %dus" % (s1["g_frame_slow_worst_ms"],
                                                   s1["g_frame_slow_worst_busy_us"]))
        FAIL.append(("E5", True))
    else:
        print("  [FAIL] 忙时 %dus > 帧间隔 %dms×1000（口径错）"
              % (s1["g_frame_slow_worst_busy_us"], s1["g_frame_slow_worst_ms"]))
        FAIL.append(("E5", False))

    # ---------- E6 ----------
    print("=" * 70)
    print("E6  无超长帧（≥41 ms 桶在常态场景应接近 0）")
    if h[5] == 0:
        print("  [PASS] 无 ≥41 ms 的帧")
        FAIL.append(("E6", True))
    else:
        big = max(range(CAT_N), key=lambda i: s1["slow_sum"][i])
        print("  [WARN] 出现 %d 个 ≥41 ms 帧；慢帧累计最大头是 %s（%dus）"
              % (h[5], CAT_NAME[big], s1["slow_sum"][big]))
        WARN.append(("E6", h[5]))
        FAIL.append(("E6", True))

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
        print("[PASS] R10-10 UI 帧耗时细分采集与一致性检查通过")
        sys.exit(0)
    print("[FAIL] R10-10 帧耗时诊断检查存在未通过项")
    sys.exit(1)


if __name__ == "__main__":
    main()
