#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""主循环并发压力测试：音乐播放 + BMP 图库导入 + 触摸滑动 (+ 蓝牙收文件)

配合 docs/MAIN_LOOP_LATENCY_PLAN.md：
  - 固件已实现 g_perf_* 打点时：主循环逐服务 max 耗时 / >2ms 次数 / 拍内忙时；
  - 未实现打点时：只用既有诊断（g_tick_ms_max / g_img_* / g_ao_* / g_wav_*）照常跑，
    逐服务表自动跳过并提示。

硬性 PASS 判据（--no-bt / --no-music 时对应项自动跳过）：
  1. 手动 BMP 导入：g_img_rc == 0、g_img_out_bytes == w*h*2、g_img_last_slices >= 4、
     且导入完成时 g_img_count == 基线+1（清空图库后基线=0）；
  2. 蓝牙自测（默认开）：g_bt_done 增加、g_bt_rc == 0、g_bt_bytes == 预期、
     g_bt_imp_final == 0，最终 g_img_count == 基线+2（手动图 + 蓝牙图各一张）；
  3. 音频（默认开）：g_ao_under_dma / g_wav_underrun 在测试窗口内增量 == 0；
  4. 触摸（默认开）：注入后 home_index 变化（滑动翻页）；
  5. g_fault == 0、g_shell_rc == 0。
并发期间主循环持续推进：g_img_busy_ticks / g_img_busy_refr 增长（WARN 级，不强 FAIL）。

用法：
    python tools/loop_concurrency_check.py
    python tools/loop_concurrency_check.py --no-bt
    python tools/loop_concurrency_check.py --w 256 --h 192 --bt-w 160 --bt-h 120
    python tools/loop_concurrency_check.py --no-music --no-touch --no-bt
    python tools/loop_concurrency_check.py --keep-gallery   # 不清空图库（计数断言放宽）

依赖：
  - 音乐：TF 卡上有 /YMGUI/MUSIC/TOKYOHOT.WAV（g_wav_test=1 固定播放它）
  - 蓝牙：ESP32 在线且 bt_file 自测可用（$?BTF,TEST）
  - 触摸：g_bdtap_* 注入 + home_index 可读

⚠ 取样时机（2026-12-17 修正）：g_ao_under_dma / g_ao_underrun 必须在 stop_music()
  之前锁存。停播淡出期间 wav_play_stop() 已清 feeder，环被抽干，DMA 半缓冲缺口会被记入
  g_ao_under_dma（纯播放无导入也会 +10~13），先停后读会把停播阶段错算进并发窗口。
"""

import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

import bench
import img_check as ic

try:
    import ribbon_check as rc
except Exception:
    rc = None


PERF_SVC_NAMES = [
    "TOUCH", "UART", "RNG", "SPI", "BT", "RENDER",
    "WAV", "REC", "IMG", "IMG_MK", "QSPI_PROV", "PWM",
]
# 主循环热路径（应该一直很低）：这些槽位 >2ms 才值得打 WARN
PERF_HOT = {0, 1, 2, 3, 4, 11}
PERF_REQUIRED = (
    "g_perf_svc_ms_max", "g_perf_svc_over2ms", "g_perf_svc_calls",
    "g_perf_reset", "g_perf_loop_ms_max", "g_perf_loop_over16",
)

SENT = (0xAAAAAAAA, 0xFFFFFFFF)
CARD = "/YMGUI/t_conc.bmp"


def has(n):
    return n in bench.T


def rd1(n):
    return bench.rd(n, 1)[0]


def wr1(n, v):
    bench.wr(n, [v & 0xFFFFFFFF])


def perf_present():
    return all(has(n) for n in PERF_REQUIRED)


def perf_reset():
    if perf_present():
        wr1("g_perf_reset", 1)
        time.sleep(0.1)


def make_test_bmp(w, h):
    """造一张带随时间变化色块的 24bpp BMP，保证每次导入都触发真实扇区擦写。"""
    ic.make_test_bmp(w, h)
    from PIL import Image, ImageDraw
    im = Image.open(ic.TMP_BMP)
    d = ImageDraw.Draw(im)
    seed = int(time.time() * 10) % 240
    bw = max(4, w // 16)
    bh = max(4, h // 16)
    d.rectangle([0, 0, bw, bh], fill=(seed + 8, 255 - seed, (seed * 7) % 256))
    im.save(ic.TMP_BMP, "BMP")
    with open(ic.TMP_BMP, "rb") as f:
        return f.read()


def put_file(blob, path, chunk=512):
    """走板级夹具把 blob 分片写到 TF 卡 path（同 img_slice_check.put_file）。"""
    ic.wr8(bench.T["g_img_path"][0], path.encode("ascii") + b"\0")
    bench.wr("g_img_mk_total", [0])
    sb = bench.T["s_blk"][0] if "s_blk" in bench.T else 0x30001A00
    for i in range(0, len(blob), 4096):
        part = blob[i:i + 4096]
        ic.wr8(sb, part, chunk=chunk)
        bench.wr("g_img_mk_len", [len(part)])
        bench.wr("g_img_mk_rc", [0xAAAAAAAA])
        bench.wr("g_img_mk", [1 if i == 0 else 2])
        if not ic.wait_done("g_img_mk_rc", 60):
            return False
        if rd1("g_img_mk_rc") != 0:
            return False
    return rd1("g_img_mk_total") == len(blob)


def bmp_bytes(w, h):
    # 24bpp BMP：14+40 头，行按 4 字节对齐，底向上。与 bt_recv 的自测长度公式一致。
    return 54 + 4 * ((3 * w + 3) // 4) * h


def wait_gallery_clear(timeout=15.0):
    wr1("g_img_rc", 0xAAAAAAAA)
    wr1("g_img_test", 3)
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_img_busy") == 0 and rd1("g_img_rc") not in SENT:
            return rd1("g_img_rc")
        time.sleep(0.05)
    return None


def start_music(timeout=5.0):
    wr1("g_wav_test", 1)
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_wav_state") == 1 and rd1("g_ao_playing") == 1:
            return True
        time.sleep(0.05)
    return False


def stop_music():
    wr1("g_wav_test", 2)
    for _ in range(8):
        if rd1("g_wav_state") == 0:
            return True
        time.sleep(0.1)
    return False


def print_perf():
    if not perf_present():
        print("  [i] 未检测到 g_perf_*（固件尚未实现打点），跳过逐服务耗时表")
        return None
    n = len(PERF_SVC_NAMES)
    try:
        ms = bench.rd("g_perf_svc_ms_max", n)
        ov = bench.rd("g_perf_svc_over2ms", n)
        calls = bench.rd("g_perf_svc_calls", n)
        loop_ms = rd1("g_perf_loop_ms_max")
        loop_ov = rd1("g_perf_loop_over16")
    except Exception as e:
        print("  [WARN] 读取 g_perf_* 失败：%s" % e)
        return None
    print("  %-10s %10s %10s %10s" % ("slot", "calls", "max_ms", ">2ms"))
    hot_warn = []
    for i, name in enumerate(PERF_SVC_NAMES):
        mark = ""
        if i in PERF_HOT and ms[i] > 2:
            mark = "  <== 热路径 >2ms"
            hot_warn.append((name, ms[i]))
        print("  %-10s %10d %10d %10d%s" % (name, calls[i], ms[i], ov[i], mark))
    print("  loop busy: max %d ms, >16ms 拍数 %d" % (loop_ms, loop_ov))
    return {"ms": ms, "over2": ov, "calls": calls,
            "loop_ms": loop_ms, "loop_over16": loop_ov, "hot_warn": hot_warn}


def main():
    ap = argparse.ArgumentParser(
        description="主循环并发压测：音乐 + BMP 导入 + 触摸 (+ 蓝牙收文件)")
    ap.add_argument("--w", type=int, default=192, help="手动导入 BMP 宽（默认 192）")
    ap.add_argument("--h", type=int, default=128, help="手动导入 BMP 高（默认 128）")
    ap.add_argument("--bt-w", type=int, default=224, help="蓝牙自测图宽（默认 224）")
    ap.add_argument("--bt-h", type=int, default=152, help="蓝牙自测图高（默认 152）")
    ap.add_argument("--no-bt", action="store_true", help="不触发蓝牙收文件")
    ap.add_argument("--no-music", action="store_true", help="不播放音乐")
    ap.add_argument("--no-touch", action="store_true", help="不注入触摸滑动")
    ap.add_argument("--keep-gallery", action="store_true", help="不清空图库（计数断言放宽）")
    ap.add_argument("--jpg", action="store_true", help="手动导入改用 JPEG（需 Pillow；推荐 284x230）")
    ap.add_argument("--img-timeout", type=float, default=40.0)
    ap.add_argument("--bt-timeout", type=float, default=60.0)
    args = ap.parse_args()

    global CARD
    if args.jpg:
        CARD = "/YMGUI/t_conc.jpg"
    W, H = args.w, args.h
    BTW, BTH = args.bt_w, args.bt_h
    use_bt = not args.no_bt
    use_music = not args.no_music
    use_touch = not args.no_touch
    perf = perf_present()

    print("== 0. 健康检查（%dx%d BMP / BT %s / 音乐 %s / 触摸 %s）"
          % (W, H, "开" if use_bt else "关",
             "开" if use_music else "关", "开" if use_touch else "关"))
    if not ic.health():
        print("[FAIL] 固件没在跑 / 诊断符号缺失")
        return 1
    if not has("g_img_test") or not has("g_img_out_bytes"):
        print("[FAIL] 缺图库诊断符号")
        return 1
    print("[i] 打点：%s" % ("g_perf_* 存在" if perf else "未实现（仅用既有诊断）"))

    # ---------- 准备阶段（均不计入测量窗口）----------
    if rc is not None:
        rc.goto_home()
        time.sleep(0.3)

    if not args.keep_gallery:
        print("== 1. 清空图库")
        rc0 = wait_gallery_clear()
        if rc0 != 0:
            print("[FAIL] 清空图库失败 rc=%s" % rc0)
            return 2
    base_count = rd1("g_img_count") if has("g_img_count") else 0

    fmt = "JPEG" if args.jpg else "BMP"
    print("== 2. 造 %dx%d %s 并写卡 %s" % (W, H, fmt, CARD))
    if args.jpg:
        import jpeg_check as jc
        blob = jc.make_jpeg(W, H)
    else:
        blob = make_test_bmp(W, H)
    if not put_file(blob, CARD):
        print("[FAIL] 写卡失败（g_img_mk_rc=%s）" % (rd1("g_img_mk_rc") if has("g_img_mk_rc") else "?"))
        return 5
    print("   ok %d bytes" % len(blob))
    wr1("g_img_scale", 1)

    # 预置触摸滑动的起止坐标（按当前桌面页选方向）
    seq0 = None
    page0 = None
    if use_touch:
        need = ("g_bdtap_x", "g_bdtap_y", "g_bdtap_dx", "g_bdtap_dy",
                "g_bdtap_seq", "home_index")
        if not all(has(k) for k in need):
            print("[WARN] 缺触摸注入/页面符号，自动 --no-touch")
            use_touch = False
        else:
            seq0 = rd1("g_bdtap_seq")
            page0 = rd1("home_index")
            if page0 < 2:
                x, dx = 285, -260
            else:
                x, dx = 35, 260
            wr1("g_bdtap_x", x)
            wr1("g_bdtap_y", 200)
            wr1("g_bdtap_dx", dx)
            wr1("g_bdtap_dy", 0)

    if use_bt:
        if not all(has(k) for k in ("g_bt_recv_req", "g_bt_recv_w", "g_bt_recv_h")):
            print("[WARN] 缺蓝牙接收符号，自动 --no-bt")
            use_bt = False
        else:
            wr1("g_bt_recv_w", BTW)
            wr1("g_bt_recv_h", BTH)

    # 清诊断计数（窗口起点）
    for n in ("g_tick_ms_max", "g_tick_ms_over20",
              "g_img_slice_ms_max", "g_img_slice_cyc_max", "g_img_last_slices",
              "g_img_busy_ticks", "g_img_busy_refr",
              "g_ao_under_dma", "g_ao_underrun", "g_wav_underrun", "g_img_cyc"):
        if has(n):
            wr1(n, 0)
    perf_reset()
    wr1("g_img_rc", 0xAAAAAAAA)

    # ---------- 测量窗口：并发触发 ----------
    print("== 3. 触发并发：音乐 -> 蓝牙 -> 图像导入 -> 触摸")
    if use_music:
        if not all(has(k) for k in ("g_wav_test", "g_wav_state", "g_ao_playing", "g_wav_rc")):
            print("[WARN] 缺 WAV 符号，自动 --no-music")
            use_music = False
        else:
            if not start_music():
                print("[FAIL] 音乐起播失败：g_wav_rc=%s g_wav_state=%s g_ao_playing=%s"
                      % (rd1("g_wav_rc"), rd1("g_wav_state"), rd1("g_ao_playing")))
                print("       ⇒ 检查 TF 卡 /YMGUI/MUSIC/TOKYOHOT.WAV 是否存在")
                return 6
    bt0 = {}
    if use_bt:
        bt0["done"] = rd1("g_bt_done")
        bt0["sess"] = rd1("g_bt_sess")
        bt0["crc"] = rd1("g_bt_crc_bad") if has("g_bt_crc_bad") else 0
        wr1("g_bt_recv_req", 1)                 # 发 $?BTF,TEST（开始异步收文件）
    wr1("g_img_test", 1)                         # 手动 BMP 导入开始
    t_win = time.time()
    if use_touch and seq0 is not None:
        wr1("g_bdtap_seq", seq0 + 1)             # 导入窗口内注入一次桌面横滑

    # ---------- 等手动导入完成（此刻应仍在蓝牙收包窗口内）----------
    img_rc = None
    img_seen_busy = False
    t0 = time.time()
    while time.time() - t0 < args.img_timeout:
        b = rd1("g_img_busy")
        r = rd1("g_img_rc")
        if b == 1:
            img_seen_busy = True
        if b == 0 and r not in SENT:
            img_rc = r
            break
        time.sleep(0.05)
    img_done_at = time.time() - t_win
    img_out = rd1("g_img_out_bytes")
    img_last_slices = rd1("g_img_last_slices") if has("g_img_last_slices") else -1
    img_count1 = rd1("g_img_count") if has("g_img_count") else -1
    playing_mid = rd1("g_ao_playing") if (use_music and has("g_ao_playing")) else -1

    print("   手动导入(%s)：rc=%s busy_seen=%s out_bytes=%d slices=%s count=%s (%.1fs 墙钟含SWD开销)"
          % (fmt, img_rc, img_seen_busy, img_out, img_last_slices, img_count1, img_done_at))
    if img_rc != 0:
        print("[FAIL] 手动导入失败 rc=%s" % img_rc)
        if use_music:
            stop_music()
        if use_bt:
            wr1("g_bt_recv_req", 2)
        return 3

    # ---------- 等蓝牙会话结束 + 它自己的图库导入落库 ----------
    bt = None
    if use_bt:
        print("== 4. 等蓝牙收文件完成")
        want = bmp_bytes(BTW, BTH)
        done_ok = False
        bt_err = 0
        t0 = time.time()
        while time.time() - t0 < args.bt_timeout:
            d = rd1("g_bt_done")
            if d > bt0["done"]:
                done_ok = True
                break
            e = rd1("g_bt_err") if has("g_bt_err") else 0
            s = rd1("g_bt_sess")
            if e != 0 and s > bt0["sess"]:
                bt_err = e
                break
            time.sleep(0.05)
        imp_final = 0xFFFFFFFF
        if done_ok:
            t1 = time.time()
            while time.time() - t1 < 25.0:
                v = rd1("g_bt_imp_final") if has("g_bt_imp_final") else 0
                if v != 0xFFFFFFFF:
                    imp_final = v
                    break
                time.sleep(0.1)
            time.sleep(0.2)                     # 等可能的尾块/统计稳定
        bt = {
            "done": rd1("g_bt_done") - bt0["done"],
            "sess": rd1("g_bt_sess") - bt0["sess"],
            "rc": rd1("g_bt_rc"),
            "bytes": rd1("g_bt_bytes"),
            "want": want,
            "err": bt_err,
            "crc_bad": (rd1("g_bt_crc_bad") - bt0["crc"]) if has("g_bt_crc_bad") else 0,
            "imp_final": imp_final,
            "count_final": rd1("g_img_count") if has("g_img_count") else -1,
        }
        print("   done+%d rc=%s bytes=%d/%d err=%s crc_bad+%d imp_final=0x%X count=%s"
              % (bt["done"], bt["rc"], bt["bytes"], want, bt["err"], bt["crc_bad"],
                 bt["imp_final"], bt["count_final"]))

    # ---------- 音频欠载必须在 stop_music() 之前锁存 ----------
    # ⚠ stop_music() 的淡出（≥300 ms）里 wav_play_stop() 已清 feeder，环形缓冲会被抽干，
    #   dma_fill_half 会把这段按类记成 g_ao_under_dma/g_ao_underrun（与导入窗口无关）。
    #   实验证实：纯播放、不做任何导入，stop 时也会 +10~13。所以先在窗口末尾读，再停播。
    under_dma = rd1("g_ao_under_dma") if has("g_ao_under_dma") else -1
    under_all = rd1("g_ao_underrun") if has("g_ao_underrun") else -1
    wav_und = rd1("g_wav_underrun") if has("g_wav_underrun") else -1

    # ---------- 停音乐，读其余结果 ----------
    music_stopped = True
    if use_music:
        music_stopped = stop_music()
        time.sleep(0.2)

    tick_max = rd1("g_tick_ms_max")
    tick_o20 = rd1("g_tick_ms_over20")
    busy_ticks = rd1("g_img_busy_ticks")
    busy_refr = rd1("g_img_busy_refr")
    slice_ms_max = rd1("g_img_slice_ms_max") if has("g_img_slice_ms_max") else -1
    fault = rd1("g_fault")
    shell_rc = rd1("g_shell_rc") if has("g_shell_rc") else 0

    page_after = None
    if use_touch and page0 is not None and has("home_index"):
        page_after = rd1("home_index")

    print("== 5. 汇总")
    print("  音频：ao_under_dma=%d ao_underrun=%d wav_underrun=%d playing_mid=%d stopped=%s"
          % (under_dma, under_all, wav_und, playing_mid, music_stopped))
    print("  主循环：g_tick_ms_max=%d ms  over20=%d  img_slice_ms_max=%s ms"
          % (tick_max, tick_o20, slice_ms_max))
    print("  并发留证：busy_ticks=%d busy_refr=%d" % (busy_ticks, busy_refr))
    if use_touch and page0 is not None:
        print("  触摸：home_index %s -> %s" % (page0, page_after))
    print("  健康：g_fault=%d g_shell_rc=%d" % (fault, shell_rc))

    p = print_perf()

    # ---------- 判定 ----------
    results = []

    def chk(name, ok, detail=""):
        results.append((name, ok, detail))

    chk("手动 %s 导入 rc==0" % fmt, img_rc == 0, "rc=%s" % img_rc)
    # 缩放/硬件解码路径的输出尺寸可能与源图不同，按设备端实际输出宽高断言。
    out_w = rd1("g_img_out_w") if has("g_img_out_w") else W
    out_h = rd1("g_img_out_h") if has("g_img_out_h") else H
    # JPEG 可按 g_img_scale 原尺寸或降采样输出；两者都以设备端尺寸/字节一致为准。
    ok_full = (img_out == W * H * 2)
    ok_scaled = (out_w > 0) and (out_h > 0) and (img_out == out_w * out_h * 2)
    chk("手动 %s 输出字节数正确（%dx%d 或 %dx%d）" % (fmt, W, H, out_w, out_h),
        ok_full or ok_scaled,
        "%d != %d/%d" % (img_out, W * H * 2, out_w * out_h * 2 if out_w and out_h else -1))
    chk("手动导入确实分片", img_last_slices >= 4, "last_slices=%s" % img_last_slices)
    if not args.keep_gallery and not use_bt:
        chk("手动导入后图库 +1（基线下）", img_count1 == base_count + 1,
            "count=%s base=%s" % (img_count1, base_count))

    if use_bt:
        chk("蓝牙会话完成 done 增加", bt["done"] >= 1, "done+%d" % bt["done"])
        chk("蓝牙 rc==0", bt["rc"] == 0, "rc=%s err=%s" % (bt["rc"], bt["err"]))
        chk("蓝牙字节数正确", bt["bytes"] == bt["want"],
            "%d != %d" % (bt["bytes"], bt["want"]))
        # CRC 坏块有重传兜底（单跑也会 +3）：记录增量作链路质量证据，不直接判 FAIL；
        # 硬判据是最终字节数、rc、图库导入结果与音频欠载。
        if bt["crc_bad"] > 0:
            print("  [WARN] 蓝牙坏块重传增量 = %d（已由重传恢复，最终字节/导入正确）" % bt["crc_bad"])
        chk("蓝牙图导入成功(imp_final==0)", bt["imp_final"] == 0,
            "imp_final=0x%X" % bt["imp_final"])
        if not args.keep_gallery:
            chk("最终图库 +2（手动图 + 蓝牙图）", bt["count_final"] == base_count + 2,
                "count=%s base=%s" % (bt["count_final"], base_count))

    if use_music:
        chk("音频 DMA 欠载增量 == 0", under_dma == 0, "g_ao_under_dma=%s" % under_dma)
        chk("总欠载增量 == 0", under_all == 0, "g_ao_underrun=%s" % under_all)
        chk("WAV 补数欠载 == 0", wav_und == 0, "g_wav_underrun=%s" % wav_und)

    if use_touch and page0 is not None:
        chk("触摸滑动生效（home_index 变化）", page_after != page0,
            "%s -> %s" % (page0, page_after))

    if not args.no_touch and has("g_img_busy_ticks"):
        # WARN 级证据，不算 FAIL；只报告
        if busy_ticks == 0 or busy_refr == 0:
            print("  [WARN] busy_ticks/refr 没有增长：窗口内可能没观测到并发渲染")

    chk("g_fault == 0", fault == 0, "g_fault=%d" % fault)
    chk("g_shell_rc == 0", shell_rc == 0, "g_shell_rc=%d" % shell_rc)

    print("== 6. 判据")
    bad = 0
    for name, ok, detail in results:
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                              (" (%s)" % detail) if (detail and not ok) else ""))
        if not ok:
            bad += 1
    if p is not None and p["hot_warn"]:
        print("  [WARN] 热路径 >2ms: " + ", ".join("%s=%dms" % x for x in p["hot_warn"]))
    if p is not None and p["loop_over16"] > 0:
        print("  [WARN] 拍内忙时 >16ms 的拍数 %d" % p["loop_over16"])
    if tick_o20 > 0:
        print("  [WARN] g_tick_ms_over20=%d（帧间隔 >20ms 的拍数，含擦写/导入拖尾）" % tick_o20)

    print("== 结果：%s（%d 项失败）"
          % ("PASS" if bad == 0 else "FAIL", bad))
    return 0 if bad == 0 else 4


if __name__ == "__main__":
    sys.exit(main())
