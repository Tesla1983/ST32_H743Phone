#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""P1-1 分片化验收：BMP 导入期间主循环/渲染持续推进 + 单切片耗时上限。

判据（全整数）：
  1) g_img_rc == 0 且 g_img_out_bytes == w*h*2；XIP 读回与主机参考逐字节失配 0；
  2) g_img_last_slices >= 4（确实分片，而不是一拍跑完）；
  3) g_img_slice_ms_max <= 120 ms、g_tick_ms_max <= 160 ms（老实现整张图一拍 200ms~数秒）；
  4) 导入期间 g_img_busy_ticks / g_img_busy_refr 明显增长（主循环与渲染没被憋死）；
  5) g_fault == 0。

用法：python tools/img_slice_check.py [--w 192] [--h 128]
"""
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench
import img_check as ic

CARD = "/YMGUI/t_slice.bmp"
SENTINELS = (0xAAAAAAAA, 0xFFFFFFFF)


def rd1(n):
    return bench.rd(n, 1)[0]


def wait_idle(rcname, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_img_busy") == 0 and rd1("g_img_state") == 0:
            if rd1(rcname) not in SENTINELS:
                return True
        time.sleep(0.05)
    return False


def put_file(blob, path, chunk=512):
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


def main():
    w, h = 192, 128
    args = sys.argv[1:]
    if "--w" in args:
        w = int(args[args.index("--w") + 1])
    if "--h" in args:
        h = int(args[args.index("--h") + 1])

    if not ic.health():
        return 1

    print("== ① 清空图库（避免去重 rc=17）")
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [3])
    if not wait_idle("g_img_rc", 10):
        print("[FAIL] clear timeout")
        return 1
    if rd1("g_img_rc") != 0:
        print("[FAIL] clear rc=%d" % rd1("g_img_rc"))
        return 1

    print("== ② 写入 %dx%d 测试 BMP 到 TF 卡" % (w, h))
    ic.make_test_bmp(w, h)
    # 加一块随时间变化的小色块：否则清空图库后复用同一槽位、内容又恰好与 QSPI 里
    # 上一轮相同的话，qspi_write 会因"扇区内容已相同"跳过擦写，测到的切片只有
    # ~6 ms（比较耗时），不是真实扇区擦写的最坏值（~55 ms）。
    from PIL import Image, ImageDraw
    im = Image.open(ic.TMP_BMP)
    d = ImageDraw.Draw(im)
    seed = int(time.time() * 10) % 240
    d.rectangle([0, 0, 15, 15], fill=(seed + 8, 255 - seed, (seed * 7) % 256))
    im.save(ic.TMP_BMP, "BMP")
    with open(ic.TMP_BMP, "rb") as f:
        blob = f.read()
    if not put_file(blob, CARD, chunk=512):
        print("[FAIL] put_file")
        return 5
    print("   ok %d bytes" % len(blob))

    print("== ③ 清零诊断并触发导入")
    for n in ("g_tick_ms_max", "g_tick_ms_over20", "g_img_slice_ms_max",
              "g_img_slice_cyc_max", "g_img_slices", "g_img_busy_ticks",
              "g_img_busy_refr"):
        bench.wr(n, [0])
    bench.wr("g_img_scale", [1])
    ic.wr8(bench.T["g_img_path"][0], CARD.encode("ascii") + b"\0")
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [1])

    t0 = time.time()
    while time.time() - t0 < 60:
        b = rd1("g_img_busy")
        st = rd1("g_img_state")
        rc = rd1("g_img_rc")
        if b == 0 and st == 0 and rc not in SENTINELS:
            break
        time.sleep(0.03)
    wall = time.time() - t0

    rc = rd1("g_img_rc")
    step = rd1("g_img_step")
    print("== ④ 结果")
    print("  rc=%d step=%d wall(SWD采样含开销)=%.2fs" % (rc, step, wall))
    if rc != 0:
        print("[FAIL] import rc=%d" % rc)
        return 3

    keys = ("g_img_out_bytes", "g_img_slice_ms_max", "g_img_slice_cyc_max",
            "g_img_slices", "g_img_last_slices", "g_tick_ms_max",
            "g_tick_ms_over20", "g_img_busy_ticks", "g_img_busy_refr",
            "g_img_cyc", "g_fault")
    d = {k: rd1(k) for k in keys}
    for k in keys:
        print("   %-20s = %d" % (k, d[k]))

    expect = w * h * 2
    ok = True
    if d["g_img_out_bytes"] != expect:
        print("[FAIL] out_bytes %d != %d" % (d["g_img_out_bytes"], expect))
        ok = False
    if d["g_img_last_slices"] < 4:
        print("[FAIL] 拍数太少，疑似没分片: %d" % d["g_img_last_slices"])
        ok = False
    if d["g_img_slice_ms_max"] > 120 or d["g_img_slice_ms_max"] == 0:
        print("[FAIL] 单切片最长 %d ms（期望 1..120）" % d["g_img_slice_ms_max"])
        ok = False
    if d["g_tick_ms_max"] > 160:
        print("[FAIL] 主循环最长拍 %d ms（期望 <=160）" % d["g_tick_ms_max"])
        ok = False
    if d["g_img_busy_ticks"] < 3:
        print("[FAIL] 导入期间主循环拍数太少 %d" % d["g_img_busy_ticks"])
        ok = False
    if d["g_img_busy_refr"] < 3:
        print("[FAIL] 导入期间渲染次数太少 %d" % d["g_img_busy_refr"])
        ok = False
    if d["g_fault"] != 0:
        print("[FAIL] g_fault=%d" % d["g_fault"])
        ok = False

    print("== ⑤ 像素内容比对（XIP 读回 vs 主机参考）")
    slot = rd1("g_img_slot")
    idx_addr = 0x90000000 + 0x00100000 + slot * 16
    tmp_idx = os.path.join(os.environ.get("TEMP", "."), "img_slice_idx.bin")
    ic.read_mem_to_file(idx_addr, 16, tmp_idx)
    with open(tmp_idx, "rb") as f:
        e = f.read(16)
    magic, flags, off, length = struct.unpack_from("<HHII", e, 0)
    ew, eh = struct.unpack_from("<HH", e, 12)
    data_addr = 0x90000000 + 0x00100000 + 4096
    tmp_xip = os.path.join(os.environ.get("TEMP", "."), "img_slice_xip.bin")
    ic.read_mem_to_file(data_addr + off, length, tmp_xip)
    with open(tmp_xip, "rb") as f:
        got = f.read()
    ref, rw, rh = ic.reference_rgb565(ic.TMP_BMP)
    mis = sum(1 for a, b in zip(got, ref) if a != b)
    print("  slot=%d magic=0x%04X flags=%d off=%d len=%d %dx%d mis=%d"
          % (slot, magic, flags, off, length, ew, eh, mis))
    if mis or magic != 0x4947 or (flags & 1) == 0 or length != expect:
        print("[FAIL] content")
        ok = False

    print("== ⑥ 重复导入去重回归（同一张再导应 rc=17 且不新增条目）")
    cnt0 = rd1("g_img_count")
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [1])
    if not wait_idle("g_img_rc", 60):
        print("[FAIL] dup import timeout")
        return 6
    rc2 = rd1("g_img_rc")
    cnt1 = rd1("g_img_count")
    print("   rc2=%d count %d -> %d" % (rc2, cnt0, cnt1))
    if rc2 != 17 or cnt1 != cnt0:
        print("[FAIL] dedup regression")
        ok = False

    if not ok:
        return 4
    print("[PASS] BMP 分片导入：内容一致 + 主循环/渲染在导入期间持续推进 + 去重回归")
    return 0


if __name__ == "__main__":
    sys.exit(main())
