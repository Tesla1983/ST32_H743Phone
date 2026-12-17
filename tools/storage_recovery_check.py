#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""存储异常与掉电恢复验收（P1-B，2026-12-18）—— 全部是整数判据。

覆盖两条持久化链路：
  A. W25Q128 图库索引（16 B/条，magic+flags+off+len+w+h）
  B. TF 卡 FatFs（笔记/图片文件、磁盘 I/O 异常）

四个用例：
  ① 索引坏条目拒收 + 旧格式兼容
     - 注入"掉电写一半"的条目（magic/flags 已落、off/len/w/h 是垃圾）→ 必须被当空槽；
     - 注入"结构合法但 CRC 错"的条目 → 必须被拒；
     - 注入旧固件格式的合法条目（flags 仅 VALID）→ 必须仍被认（向后兼容）；
     - 判据：垃圾条目不占张数/不阻塞分配（新图复用槽 0）、新条目带正确 CRC14、
       旧格式条目占槽 0 时新图落到槽 1 且张数为 2。
  ② 图库导入中途掉电（NRST 复位）
     - 导入 320×400 BMP 进行到第 4 个切片时复位；重启后：主循环正常、g_fault=0、
       索引里**没有半条有效条目**、g_img_state/g_img_busy 归零；
     - 再完整导入同一张图：rc=0、slot=0、count=1、used=307,200，证明无残留阻塞。
  ③ 文件写入中断（重传/接收被断电打断 → 卡上留下半截文件）
     - 用 g_img_mk 写 200×150 BMP 的前 40% 后复位；重启后：文件系统可挂、原有文件可读；
     - 对半截 BMP 触发导入：必须干净失败（rc≠0）且**不写索引**、不产生故障；
     - 删除半截文件成功；跑 FatFs 自检挂载/读写/删全过（失配 0）。
  ④ FatFs I/O 异常注入与自愈
     - g_fs_io_fail=1 让第 1 次磁盘访问失败：自检应明确失败（mount_rc≠0 或写失败）、
       不挂死；清零后重跑自检全过；
     - 同一异常打到笔记保存（走 fatfs_ensure_mounted 缓存挂载路径）：保存失败给出
       负返回码；异常消失后再次保存/读回逐字节一致（g_note_rc=0、g_note_cmp=0）。

用法：python tools/storage_recovery_check.py
退出码：0 全过；1 有 FAIL。
"""
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench
import img_check as ic

CARD_BMP = "/YMGUI/t_recover.bmp"
CARD_JPG = "/YMGUI/t_recover.jpg"
CARD_PART = "/YMGUI/t_partial.bmp"
IDX_XIP = 0x90000000 + 0x00100000
BLK = 4096
ENTRY = 16
MAGIC = 0x4947
FLAG_VALID = 0x0001
FLAG_CRC = 0x0002
SENT = (0xAAAAAAAA, 0xFFFFFFFF)

FAILS = []


def rd1(n):
    return bench.rd(n, 1)[0]


def ok(msg):
    print("  [OK  ] %s" % msg)


def fail(msg):
    print("  [FAIL] %s" % msg)
    FAILS.append(msg)


def check(cond, msg):
    if cond:
        ok(msg)
    else:
        fail(msg)
    return cond


# ---------------------------------------------------------------------------
# 与固件 img_entry_crc / img_entry_ok 同口径的独立实现（只用于核对索引）
# ---------------------------------------------------------------------------

def crc14(e):
    crc = 0xFFFF
    for i in range(16):
        if i in (2, 3):
            continue
        crc ^= e[i] << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc & 0x3FFF


def entry_ok(e):
    magic, flags, off, ln, w, h = struct.unpack_from("<HHIIHH", e, 0)
    if magic != MAGIC or (flags & FLAG_VALID) == 0:
        return False
    if flags & FLAG_CRC:
        if ((flags >> 2) & 0x3FFF) != crc14(e):
            return False
    if w == 0 or h == 0 or off % BLK != 0 or ln == 0 or off + ln > 0x200000 - 4096:
        return False
    return w * h * 2 == ln


def read_index():
    r = subprocess.run("probe-rs read %s --chip %s b8 0x%08x %d"
                       % (bench.PROBE, bench.CHIP, IDX_XIP, BLK),
                       shell=True, capture_output=True, text=True,
                       encoding="utf-8", errors="ignore")
    tok = [x for x in r.stdout.split()
           if len(x) == 2 and all(c in "0123456789abcdef" for c in x.lower())]
    if len(tok) < BLK:
        raise RuntimeError("读索引扇区失败：%s" % (r.stdout[:200] + r.stderr[:200]))
    return bytes(int(x, 16) for x in tok[:BLK])


def valid_slots(buf):
    out = []
    for i in range(256):
        e = buf[i * ENTRY:(i + 1) * ENTRY]
        if entry_ok(e):
            magic, flags, off, ln, w, h = struct.unpack_from("<HHIIHH", e, 0)
            out.append((i, off, ln, w, h, flags))
    return out


# ---------------------------------------------------------------------------
# 通用辅助
# ---------------------------------------------------------------------------

def reset_board(wait=2.0):
    """掉电重启（probe-rs reset 走 NRST，保留板级掉电语义的最接近手段）。
    复位后不等固定 12 s：只等主循环计数重新开始动（通常 1~3 s 起来）。"""
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(wait)
    t0 = time.time()
    while time.time() - t0 < 20:
        try:
            if rd1("g_boot_magic") == 0x594D4731:
                a = rd1("g_loop_count")
                time.sleep(0.5)
                if rd1("g_loop_count") != a:
                    return True
        except Exception:
            pass
        time.sleep(0.3)
    return False


def clear_gallery():
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [3])
    if not ic.wait_done("g_img_rc", 20):
        return False
    return rd1("g_img_rc") == 0


def inject_entry(kind, slot):
    bench.wr("g_img_inj_rc", [0xFFFFFFFF])
    bench.wr("g_img_inj_slot", [slot])
    bench.wr("g_img_inj_kind", [kind])
    t0 = time.time()
    while time.time() - t0 < 8:
        rc = rd1("g_img_inj_rc")
        if rc != 0xFFFFFFFF:
            return rc
        time.sleep(0.02)
    return None


def make_bmp(w, h):
    """生成一张带时间扰动的小图（保证与上次内容不同，避免去重/同扇区跳过）。"""
    from PIL import Image, ImageDraw
    ic.make_test_bmp(w, h)
    im = Image.open(ic.TMP_BMP)
    d = ImageDraw.Draw(im)
    seed = int(time.time() * 13) % 240
    d.rectangle([0, 0, 23, 23], fill=(seed + 5, 250 - seed, (seed * 11) % 256))
    im.save(ic.TMP_BMP, "BMP")
    with open(ic.TMP_BMP, "rb") as f:
        return f.read()


def make_jpeg(w, h):
    """小文件、多切片、且**每轮内容不同**：8×8 随机缩略图放大后存 JPEG。

    ⚠ 必须每轮不同：清空图库只擦索引扇区、不擦数据区。若两次导入内容逐字节相同，
    qspi_write_begin 会判定"无需写"而跳过擦除 ⇒ 导入快得测不到掉电中断（曾因此把
    复位落在导入完成之后，误判成"掉电后索引里有条目"）。"""
    from PIL import Image
    seed = int(time.time() * 1000) & 0xFFFF
    rnd = bytes(((seed * 37 + i * 91 + (i * i * 13)) & 0xFF) for i in range(8 * 8 * 3))
    im = Image.frombytes("RGB", (8, 8), rnd).resize((w, h), Image.BILINEAR)
    tmp = os.path.join(os.environ.get("TEMP", "."), "storage_recovery.jpg")
    im.save(tmp, "JPEG", quality=80)
    with open(tmp, "rb") as f:
        return f.read()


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
        if not ic.wait_done("g_img_mk_rc", 60):
            return False
        if rd1("g_img_mk_rc") != 0:
            return False
    return rd1("g_img_mk_total") == len(blob)


def start_import(path):
    ic.wr8(bench.T["g_img_path"][0], path.encode("ascii") + b"\0")
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [1])


def wait_import(timeout=120):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rd1("g_img_busy") == 0 and rd1("g_img_state") == 0:
            rc = rd1("g_img_rc")
            if rc not in SENT:
                return rc
        time.sleep(0.03)
    return None


def unlink_file(path):
    ic.wr8(bench.T["g_img_path"][0], path.encode("ascii") + b"\0")
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [7])
    if not ic.wait_done("g_img_rc", 20):
        return -1
    return rd1("g_img_rc")


def fs_bench():
    """触发 FatFs 自检；返回 (state, ok_dict)。"""
    for n in ("g_fs_state", "g_fs_mount_rc", "g_fs_write_rc", "g_fs_read_rc",
              "g_fs_mis", "g_fs_unlink_rc", "g_fs_close_rc", "g_fs_cyc"):
        bench.wr(n, [0xFFFFFFFF])
    bench.wr("g_fs_state", [0])
    bench.wr("g_fs_test", [1])
    t0 = time.time()
    while time.time() - t0 < 40:
        st = rd1("g_fs_state")
        if st in (1, 2):
            break
        time.sleep(0.05)
    st = rd1("g_fs_state")
    return st, {
        "mount": rd1("g_fs_mount_rc"),
        "write": rd1("g_fs_write_rc"),
        "close": rd1("g_fs_close_rc"),
        "read": rd1("g_fs_read_rc"),
        "mis": rd1("g_fs_mis"),
        "unlink": rd1("g_fs_unlink_rc"),
    }


def note_roundtrip():
    bench.wr("g_img_rc", [0xAAAAAAAA])
    bench.wr("g_img_test", [6])
    if not ic.wait_done("g_img_rc", 30):
        return None, None
    return rd1("g_note_rc"), rd1("g_note_cmp")


def as_i32(v):
    return v - 0x100000000 if v >= 0x80000000 else v


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------

def test_index_guard():
    print("=" * 66)
    print("① 图库索引坏条目拒收 + 旧格式兼容")
    print("=" * 66)
    if not clear_gallery():
        fail("清空图库失败，无法开始用例①")
        return

    r0 = inject_entry(1, 0)     # 撕裂条目
    r1 = inject_entry(2, 1)     # 结构合法但 CRC 错
    check(r0 == 0 and r1 == 0, "注入坏条目：kind1 rc=%s，kind2 rc=%s（期望 0）" % (r0, r1))
    idx = read_index()
    e0 = idx[0:ENTRY]
    e1 = idx[16:32]
    check(struct.unpack_from("<H", e0, 0)[0] == MAGIC and not entry_ok(e0),
          "槽0 撕裂条目：magic 正确、结构校验拒收")
    check(struct.unpack_from("<H", e1, 2)[0] & FLAG_CRC and not entry_ok(e1),
          "槽1 CRC 错条目：带 CRC 位、校验拒收")

    w, h = 128, 96
    blob = make_bmp(w, h)
    if not put_file(blob, CARD_BMP):
        fail("写测试图到 TF 卡失败")
        return
    start_import(CARD_BMP)
    rc = wait_import(90)
    slot = rd1("g_img_slot")
    cnt = rd1("g_img_count")
    used = rd1("g_img_used")
    check(rc == 0, "垃圾条目存在时导入 BMP：rc=%s（期望 0）" % rc)
    check(slot == 0, "新条目复用槽0（坏条目按空槽处理）：slot=%d（期望 0）" % slot)
    check(cnt == 1, "张数只算有效条目：g_img_count=%d（期望 1）" % cnt)
    check(used == w * h * 2, "已用字节=%d*%d*2=%d：g_img_used=%d" % (w, h, w * h * 2, used))

    idx = read_index()
    ents = valid_slots(idx)
    check(len(ents) == 1 and ents[0][0] == 0 and (ents[0][5] & FLAG_CRC) != 0,
          "索引复核：仅槽0 有效，flags=0x%04X 带 CRC 位" % (ents[0][5] if ents else 0))
    e0 = idx[0:ENTRY]
    check(entry_ok(e0) and ((struct.unpack_from("<H", e0, 2)[0] >> 2) & 0x3FFF) == crc14(e0),
          "槽0 条目 CRC14 与独立实现一致")

    # 旧格式兼容：flags 仅 VALID（无 CRC 位）的合法条目必须仍被认
    if not clear_gallery():
        fail("清空图库失败（旧格式用例前）")
        return
    r3 = inject_entry(3, 0)
    check(r3 == 0, "注入旧格式合法条目（flags=0x0001）：rc=%s" % r3)
    start_import(CARD_BMP)
    rc = wait_import(90)
    slot = rd1("g_img_slot")
    cnt = rd1("g_img_count")
    check(rc == 0, "旧格式条目共存时导入：rc=%s（期望 0）" % rc)
    check(slot == 1, "旧格式条目占槽0，新条目落槽1：slot=%d（期望 1）" % slot)
    check(cnt == 2, "旧格式条目被认作有效：g_img_count=%d（期望 2）" % cnt)
    clear_gallery()


def test_power_loss_import():
    print()
    print("=" * 66)
    print("② 图库导入中途掉电（NRST 复位）")
    print("=" * 66)
    if not clear_gallery():
        fail("清空图库失败，无法开始用例②")
        return
    # JPEG 文件小（传输快）但解码/擦写切片多（320×320 ≈ 50 块 ≈ 3.5 s），留足中断窗口。
    # 每轮内容随机不同，确保 50 个扇区都真的擦写（不会被"内容相同跳过擦写"缩成 1.3 s）。
    w, h = 320, 320
    blob = make_jpeg(w, h)
    if not put_file(blob, CARD_JPG):
        fail("写 JPEG 测试图失败")
        return
    # 触发导入后不等慢速 SWD 轮询（每次读 ~0.3 s，320×320 导入里读两次就错过窗口）：
    # 固定等 0.5 s 再发 NRST，复位命令本身还有 ~0.3~0.6 s 启动/连接延迟 ⇒ 必落在导入中途
    #（该图内容随机、50 个扇区全擦写，导入 ≈3 s；即便内容被跳过也 ≥1.7 s）。
    start_import(CARD_JPG)
    time.sleep(0.5)
    reset_board()
    check(rd1("g_shell_rc") == 0, "掉电重启后主循环正常：g_shell_rc=%d" % rd1("g_shell_rc"))
    check(rd1("g_fault") == 0, "掉电重启无故障：g_fault=%d" % rd1("g_fault"))
    check(rd1("g_img_busy") == 0 and rd1("g_img_state") == 0,
          "复位后状态机归零：busy=%d state=%d" % (rd1("g_img_busy"), rd1("g_img_state")))
    idx = read_index()
    ents = valid_slots(idx)
    check(len(ents) == 0, "索引里没有半条有效条目：valid=%d（期望 0）" % len(ents))

    # 再完整导入一次：必须成功，且数据区半成品被重新覆盖、无残留阻塞
    start_import(CARD_JPG)
    rc = wait_import(150)
    slot = rd1("g_img_slot")
    cnt = rd1("g_img_count")
    used = rd1("g_img_used")
    exp_len = w * h * 2
    check(rc == 0, "掉电后再导入同一张图：rc=%s（期望 0）" % rc)
    check(slot == 0 and cnt == 1, "槽位/张数正常：slot=%d count=%d" % (slot, cnt))
    check(rd1("g_img_out_bytes") == exp_len and used == (exp_len + 4095) // 4096 * 4096,
          "输出字节=%d / g_img_used=%d（按 4KB 对齐）" % (exp_len, used))
    idx = read_index()
    ents = valid_slots(idx)
    if ents:
        check(len(ents) == 1 and ents[0][2] == exp_len and ents[0][3] == w and ents[0][4] == h,
              "JPEG 索引条目正确：len=%d %dx%d" % (ents[0][2], ents[0][3], ents[0][4]))
    else:
        fail("导入成功后索引里没有有效条目")
    check(rd1("g_fault") == 0, "完整导入后 g_fault=0")
    clear_gallery()


def test_power_loss_partial_file():
    print()
    print("=" * 66)
    print("③ 文件写入中断（卡上残留半截文件）")
    print("=" * 66)
    blob = make_bmp(128, 96)
    part = blob[:int(len(blob) * 0.4)]
    if not put_file(part, CARD_PART):
        fail("写半截文件失败")
        return
    reset_board()
    check(rd1("g_shell_rc") == 0, "带半截文件重启后主循环正常：g_shell_rc=%d" % rd1("g_shell_rc"))
    check(rd1("g_fault") == 0, "重启后 g_fault=0")

    # 挂载状态：跑一遍 FatFs 自检（读写删与恢复后的卡）
    if not clear_gallery():
        fail("清空图库失败，无法开始用例③")
        return
    st, r = fs_bench()
    check(st == 2 and r["mount"] == 0 and r["write"] == 0 and r["read"] == 0
          and r["mis"] == 0 and r["unlink"] == 0,
          "重启后 FatFs 挂载/写/读/删全过：mount=%s mis=%s" %
          (r["mount"], r["mis"]))

    # 半截 BMP 导入：必须干净失败、不写索引
    start_import(CARD_PART)
    rc = wait_import(60)
    check(rc is not None and rc != 0, "半截 BMP 导入干净失败：rc=%s（≠0）" % rc)
    check(rd1("g_img_count") == 0, "半截导入不产生索引条目：g_img_count=%d" % rd1("g_img_count"))
    check(rd1("g_fault") == 0, "半截导入后 g_fault=0")
    idx = read_index()
    check(len(valid_slots(idx)) == 0, "索引仍为空：valid=%d" % len(valid_slots(idx)))

    # 清理半截文件
    urc = unlink_file(CARD_PART)
    check(urc == 0, "删除半截文件：rc=%s（期望 0）" % urc)


def test_fs_io_fault():
    print()
    print("=" * 66)
    print("④ FatFs I/O 异常注入与自愈")
    print("=" * 66)

    # 基线
    st, r = fs_bench()
    check(st == 2 and r["mount"] == 0 and r["mis"] == 0 and r["unlink"] == 0,
          "基线 FatFs 自检：mount=%s mis=%s unlink=%s" % (r["mount"], r["mis"], r["unlink"]))

    # 注入 1 次 I/O 失败：挂载阶段应明确失败，不能挂死
    bench.wr("g_fs_io_fail_hits", [0])
    bench.wr("g_fs_io_fail", [1])
    st, r = fs_bench()
    hits = rd1("g_fs_io_fail_hits")
    check(st in (1, 2) and hits == 1,
          "注入 1 次 I/O 失败：state=%d 命中=%d（期望 1）" % (st, hits))
    check(st == 1 and r["mount"] != 0,
          "丢一次盘访问时挂载明确失败：mount_rc=%s（≠0）" % r["mount"])
    check(rd1("g_fault") == 0, "I/O 失败不触发内核故障：g_fault=%d" % rd1("g_fault"))

    # 异常消失后自检必须恢复
    st, r = fs_bench()
    check(st == 2 and r["mount"] == 0 and r["write"] == 0 and r["mis"] == 0
          and r["unlink"] == 0,
          "异常消失后自检自愈：mount=%s mis=%s" % (r["mount"], r["mis"]))

    # 走缓存挂载路径（笔记保存）注入失败 → 再恢复
    bench.wr("g_fs_io_fail_hits", [0])
    bench.wr("g_fs_io_fail", [1])
    nrc, ncmp = note_roundtrip()
    hits = rd1("g_fs_io_fail_hits")
    check(nrc is not None and as_i32(nrc) < 0,
          "缓存挂载路径 I/O 失败：g_note_rc=%s（期望负值）" % (as_i32(nrc) if nrc is not None else None))
    check(hits >= 1, "笔记保存确实撞上注入的 I/O 失败：hits=%d" % hits)
    check(rd1("g_fault") == 0, "笔记 I/O 失败后 g_fault=0")

    nrc, ncmp = note_roundtrip()
    check(as_i32(nrc) == 0 and ncmp == 0,
          "异常消失后笔记保存/读回自愈：g_note_rc=%s cmp=%s" %
          (as_i32(nrc), ncmp))
    bench.wr("g_fs_io_fail", [0])


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
    if not ic.health():
        print("[FAIL] 固件没在跑，先 probe-rs reset")
        return 1
    for name in ("g_img_inj_kind", "g_img_inj_slot", "g_img_inj_rc",
                 "g_fs_io_fail", "g_fs_io_fail_hits"):
        if name not in bench.T:
            print("[FAIL] 固件缺少符号 %s —— 烧的是旧固件？" % name)
            return 1

    test_index_guard()
    test_power_loss_import()
    test_power_loss_partial_file()
    test_fs_io_fault()

    print()
    if FAILS:
        print("[FAIL] %d 项未通过：" % len(FAILS))
        for f in FAILS:
            print("  - %s" % f)
        return 1
    print("[PASS] 存储异常与掉电恢复 4 组用例全部通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
