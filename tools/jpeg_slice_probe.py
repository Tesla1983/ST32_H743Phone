#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""JPEG 导入切片耗时诊断（P1-C）：定位最坏单拍是 4 KB 读 / 扇区擦除 / 页编程哪一段。

逐轮导入一张内容完全不同的 284×230 JPEG（每轮换 8×8 随机缩略图 ⇒ 所有扇区都必须擦写，
避免"内容相同跳过擦除"把最坏值测没），读：
  g_img_slice_ms_max    该轮最坏 img_store_poll 切片
  g_qspi_wr_ms_total_max 最坏一次 qspi_write（4 KB 读-改-擦-写回）总耗时
  g_qspi_wr_max_read / max_erase / max_prog
                        最坏那次 qspi_write 内部的 读取 / 扇区擦除 / 16 页编程 分段
  g_qspi_wr_ms_erase_max / prog_max  各分段全轮最大值

用法：python tools/jpeg_slice_probe.py [--rounds 5] [--w 284] [--h 230]
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench
import img_check as ic

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
except Exception:
    pass

CARD = "/YMGUI/t_jprobe.jpg"
SENT = (0xAAAAAAAA, 0xFFFFFFFF)


def rd1(n):
    return bench.rd(n, 1)[0]


def wait_done(name, timeout=90):
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = rd1(name)
        if v not in SENT:
            return v
        time.sleep(0.03)
    return None


def put_file(blob, path, chunk=1024):
    ic.wr8(bench.T["g_img_path"][0], path.encode("ascii") + b"\0")
    bench.wr("g_img_mk_total", [0])
    sb = bench.T["s_blk"][0]
    for i in range(0, len(blob), 4096):
        part = blob[i:i + 4096]
        ic.wr8(sb, part, chunk=chunk)
        bench.wr("g_img_mk_len", [len(part)])
        bench.wr("g_img_mk_rc", [0xAAAAAAAA])
        bench.wr("g_img_mk", [1 if i == 0 else 2])
        if ic.wait_done("g_img_mk_rc", 60) is False:
            return False
        if rd1("g_img_mk_rc") != 0:
            return False
    return rd1("g_img_mk_total") == len(blob)


def make_jpeg(w, h, seed):
    from PIL import Image
    # 8×8 随机缩略图放大：平滑好压（文件小、上传快），但每轮颜色/纹理完全不同 ⇒ 所有扇区都要擦
    rnd = bytes(((seed * 37 + i * 91 + (i * i * 13)) & 0xFF) for i in range(8 * 8 * 3))
    im = Image.frombytes("RGB", (8, 8), rnd).resize((w, h), Image.BILINEAR)
    tmp = os.path.join(os.environ.get("TEMP", "."), "img_jprobe.jpg")
    im.save(tmp, "JPEG", quality=80)
    with open(tmp, "rb") as f:
        return f.read()


def clear_gallery():
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [3])
    v = wait_done("g_img_rc", 20)
    return v == 0


def main():
    w, h, rounds = 284, 230, 5
    args = sys.argv[1:]
    if "--rounds" in args:
        rounds = int(args[args.index("--rounds") + 1])
    if "--w" in args:
        w = int(args[args.index("--w") + 1])
    if "--h" in args:
        h = int(args[args.index("--h") + 1])

    if not ic.health():
        return 1
    print("JPEG %dx%d x %d 轮（每轮全擦写；P1-C 分段写后每块 = 擦除拍 + 页编程拍）" % (w, h, rounds))
    print("轮  slices  wall  切片max  擦max  写max  rc")
    for r in range(rounds):
        if not clear_gallery():
            print("clear failed")
            return 1
        blob = make_jpeg(w, h, r + 1)
        if not put_file(blob, CARD):
            print("put_file failed")
            return 1
        for n in ("g_img_slice_ms_max", "g_qspi_wr_ms_total_max",
                  "g_qspi_wr_ms_read_max", "g_qspi_wr_ms_erase_max",
                  "g_qspi_wr_ms_prog_max", "g_qspi_wr_max_read",
                  "g_qspi_wr_max_erase", "g_qspi_wr_max_prog",
                  "g_qspi_wr_erase_cnt"):
            bench.wr(n, [0])
        t0 = time.time()
        ic.wr8(bench.T["g_img_path"][0], CARD.encode("ascii") + b"\0")
        bench.wr("g_img_rc", [0xAAAAAAAA])
        bench.wr("g_img_test", [1])
        rc = wait_done("g_img_rc", 120)
        wall = time.time() - t0
        print("%2d  %5d  %4.1fs  %3d ms  %3d ms  %3d ms  %s" % (
            r + 1, rd1("g_img_slices"), wall, rd1("g_img_slice_ms_max"),
            rd1("g_qspi_wr_ms_erase_max"), rd1("g_qspi_wr_ms_prog_max"), rc))
        if rc != 0:
            break
    clear_gallery()
    return 0


if __name__ == "__main__":
    sys.exit(main())
