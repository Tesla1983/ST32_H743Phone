#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Flash / RAM 分区预算闸门（STM32H743 主固件 + ESP32 上行固件）。

为什么单独设一道：
  - 可复现性闸门保证"CI 产物 == 板上固件"，但不管**产物有没有把内存吃光**；
  - 本脚本把"每个物理内存区用了多少、门槛多少"变成确定性判据：
    FLASH 2 MB、DTCM 128 KB（heap0 余量）、AXI 512 KB（heap1 余量）、
    D2/D3 各 SRAM（NOLOAD 段）、ESP32 factory 2 MB 分区与 IRAM/DRAM 静态占用。
  - 只读 ELF / .bin / size.json，**不依赖 arm-none-eabi-size / nm**：内置最小
    ELF32 符号表解析，Windows 本机与 Linux CI 同样可跑。

用法：
  python3 ci/check_size_budget.py stm32 build/ymgui-h743.elf build/ymgui-h743.bin
  python3 ci/check_size_budget.py esp32 firmware/esp32_uplink
      （读 build/esp32_com8_wifi.bin、build/size.json、partitions.csv；
        size.json 由 `idf.py size --format json2 --output-file build/size.json` 生成）

退出码：0 = 全部在预算内（允许 WARN）；1 = 有 FAIL。
阈值在 ci/size_budget.json，口径说明在 docs/SIZE_BUDGET.md。
"""

import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BUDGET = os.path.join(HERE, "size_budget.json")

# 物理内存区基址（linker/stm32h743vit6.ld 的 MEMORY 定义）
DTCM_BASE = 0x20000000
AXI_BASE = 0x24000000
SRAM_BASES = {
    "SRAM1": 0x30000000,
    "SRAM2": 0x30020000,
    "SRAM3": 0x30040000,
    "SRAM4": 0x38000000,
}
DTCM_SPAN = 131072
AXI_SPAN = 524288


class Report:
    def __init__(self):
        self.fails = 0
        self.warns = 0

    def ok(self, msg):
        print("  [OK  ] " + msg)

    def warn(self, msg):
        self.warns += 1
        print("  [WARN] " + msg)

    def fail(self, msg):
        self.fails += 1
        print("  [FAIL] " + msg)

    def note(self, msg):
        print("  [INFO] " + msg)


def _cstr(data, off):
    end = data.find(b"\x00", off)
    if end < 0:
        end = len(data)
    return data[off:end].decode("utf-8", "replace")


def read_elf_symbols(path):
    """解析 ELF32 小端符号表 → {name: value}（只取第一个定义）。"""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise ValueError("不是 32 位小端 ELF：%s" % path)
    e_shoff = struct.unpack_from("<I", data, 0x20)[0]
    e_shentsize, e_shnum, _e_shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    if e_shoff == 0 or e_shnum == 0:
        raise ValueError("ELF 没有段表（可能已 strip）：%s" % path)
    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 40 > len(data):
            raise ValueError("ELF 段表越界：%s" % path)
        (sh_name, sh_type, _flags, sh_addr, sh_offset, sh_size,
         sh_link, _info, _align, sh_entsize) = struct.unpack_from("<IIIIIIIIII", data, off)
        secs.append({
            "name_off": sh_name, "type": sh_type, "addr": sh_addr,
            "offset": sh_offset, "size": sh_size, "link": sh_link,
            "entsize": sh_entsize,
        })
    syms = {}
    for s in secs:
        if s["type"] != 2 or s["entsize"] == 0:   # SHT_SYMTAB
            continue
        if s["link"] >= len(secs):
            raise ValueError("symtab 的 strtab 索引非法：%s" % path)
        strtab = secs[s["link"]]
        n = s["size"] // s["entsize"]
        for i in range(n):
            off = s["offset"] + i * s["entsize"]
            if off + 16 > len(data):
                break
            st_name, st_value, _st_size, _info, _other, _shndx = \
                struct.unpack_from("<IIIBBH", data, off)
            name = _cstr(data, strtab["offset"] + st_name)
            if name and name not in syms:
                syms[name] = st_value
    return syms


def require_syms(syms, names, rep):
    missing = [n for n in names if n not in syms]
    if missing:
        rep.fail("ELF 缺少链接符号：%s（链接脚本被改过或用了 -s 剥符号？）" % ", ".join(missing))
        return False
    return True


def pct(used, total):
    return 100.0 * used / total if total else 0.0


def check_ratio(rep, label, used, total, warn_ratio, max_ratio, unit="B"):
    r = pct(used, total)
    detail = "%s：%s / %s %s（%.2f%%）" % (label, f"{used:,}", f"{total:,}", unit, r)
    if r > max_ratio * 100.0:
        rep.fail(detail + "，超过红线 %.0f%%" % (max_ratio * 100.0))
    elif r > warn_ratio * 100.0:
        rep.warn(detail + "，超过黄线 %.0f%%" % (warn_ratio * 100.0))
    else:
        rep.ok(detail)


# ---------------------------------------------------------------------------
# STM32H743
# ---------------------------------------------------------------------------

def check_stm32(elf_path, bin_path, cfg, rep):
    print("== STM32H743 固件尺寸预算 ==")
    if not os.path.isfile(elf_path):
        rep.fail("找不到 ELF：%s" % elf_path)
        return
    if not os.path.isfile(bin_path):
        rep.fail("找不到 bin：%s" % bin_path)
        return

    try:
        syms = read_elf_symbols(elf_path)
    except ValueError as e:
        rep.fail(str(e))
        return

    # ---- FLASH：bin 字节数就是烧进 flash 的真实占用 ----
    flash_total = cfg["flash_total"]
    flash_used = os.path.getsize(bin_path)
    check_ratio(rep, "FLASH（bin）", flash_used, flash_total,
                cfg["flash_warn_ratio"], cfg["flash_max_ratio"])
    rep.note("FLASH 余量：%s B（%.1f%%）" %
             (f"{flash_total - flash_used:,}", pct(flash_total - flash_used, flash_total)))

    # ---- DTCM：静态 + sbrk 16K + 栈 32K + heap0 ----
    dtcm_syms = [
        "_sdata", "_edata", "_sbss", "_ebss",
        "_sbrk_start", "_sbrk_end",
        "_heap0_start", "_heap0_end", "_estack",
    ]
    if require_syms(syms, dtcm_syms, rep):
        sd, ed = syms["_sdata"], syms["_edata"]
        sb, eb = syms["_sbss"], syms["_ebss"]
        ks, ke = syms["_sbrk_start"], syms["_sbrk_end"]
        h0s, h0e = syms["_heap0_start"], syms["_heap0_end"]
        sp = syms["_estack"]
        dtcm_bytes = cfg["dtcm_bytes"]

        static = (ed - sd) + (eb - sb)
        sbrk = ke - ks
        heap0 = h0e - h0s
        stack = sp - h0e
        region_end = DTCM_BASE + dtcm_bytes

        if sd < DTCM_BASE or sp > region_end:
            rep.fail("DTCM 布局越界：_sdata=0x%08X _estack=0x%08X（区域 0x%08X..0x%08X）" %
                     (sd, sp, DTCM_BASE, region_end))
        if not (sd <= ed <= sb <= eb <= ks <= ke <= h0s <= h0e <= sp):
            rep.fail("DTCM 区间顺序/重叠异常：sdata..edata、sbss..ebss、sbrk、heap0、栈 必须首尾相接不重叠")
        if sbrk < 16384:
            rep.fail("sbrk 保留区被压缩：%d B < 16,384 B（stdio 缓冲靠它）" % sbrk)
        if stack < 32768:
            rep.fail("栈被压缩：%d B < 32,768 B（YMGUI 事件派发递归深）" % stack)
        if heap0 < cfg["dtcm_heap0_min"]:
            rep.fail("heap0 余量不足：%s B < 门槛 %s B（实测峰值 31,920 B，26.6 KB 时 build_ui 已崩）" %
                     (f"{heap0:,}", f"{cfg['dtcm_heap0_min']:,}"))
        else:
            rep.ok("heap0 余量：%s B / %s B（%.1f%%），门槛 %s B（高于实测峰值 %s B）" %
                   (f"{heap0:,}", f"{dtcm_bytes:,}", pct(heap0, dtcm_bytes),
                    f"{cfg['dtcm_heap0_min']:,}", "31,920"))
        fixed = static + sbrk + stack
        rep.note("DTCM 固定占用：静态(.data+.bss) %s B · sbrk %s B · 栈 %s B ⇒ 合计 %s / %s B（%.1f%%，含对齐空隙）；其余 %s B 为 heap0" %
                 (f"{static:,}", f"{sbrk:,}", f"{stack:,}",
                  f"{fixed:,}", f"{dtcm_bytes:,}", pct(fixed, dtcm_bytes), f"{heap0:,}"))

    # ---- AXI SRAM：帧镜像 300 KB + heap1 + SD IDMA 缓冲 8 KB ----
    axi_syms = [
        "_frame_buf", "_frame_buf_end", "_heap1_start", "_heap1_end",
        "_ssddma_bss", "_esddma_bss",
    ]
    if require_syms(syms, axi_syms, rep):
        fb, fbe = syms["_frame_buf"], syms["_frame_buf_end"]
        h1s, h1e = syms["_heap1_start"], syms["_heap1_end"]
        sds, sde = syms["_ssddma_bss"], syms["_esddma_bss"]
        axi_bytes = cfg["axi_bytes"]
        axi_end = AXI_BASE + axi_bytes
        frame = fbe - fb
        heap1 = h1e - h1s
        sd_dma = sde - sds

        if fb != AXI_BASE or sde > axi_end:
            rep.fail("AXI 布局越界：_frame_buf=0x%08X _esddma_bss=0x%08X（区域 0x%08X..0x%08X）" %
                     (fb, sde, AXI_BASE, axi_end))
        if not (fb <= fbe <= h1s <= h1e <= sds <= sde):
            rep.fail("AXI 区间顺序/重叠异常：帧镜像、heap1、SD IDMA 缓冲必须互不重叠")
        if frame != cfg["frame_bytes"]:
            rep.fail("帧镜像缓冲大小变了：%d B（应 = 320×480×2 = %d B）" % (frame, cfg["frame_bytes"]))
        else:
            rep.ok("帧镜像：%s B（320×480×2，固定在 AXI 起始）" % f"{frame:,}")
        if sd_dma < cfg["sd_dma_min"]:
            rep.fail("SD IDMA 缓冲被压缩：%d B < %d B（SDMMC1 IDMA 只能访问 AXI）" %
                     (sd_dma, cfg["sd_dma_min"]))
        else:
            rep.ok("SD IDMA 缓冲：%s B（AXI 尾部）" % f"{sd_dma:,}")
        if heap1 < cfg["axi_heap1_min"]:
            rep.fail("heap1 余量不足：%s B < 门槛 %s B（实测峰值约 87 KB）" %
                     (f"{heap1:,}", f"{cfg['axi_heap1_min']:,}"))
        else:
            rep.ok("heap1 容量：%s B / %s B（%.1f%% AXI），门槛 %s B（实测峰值约 87 KB）" %
                   (f"{heap1:,}", f"{axi_bytes:,}", pct(heap1, axi_bytes),
                    f"{cfg['axi_heap1_min']:,}"))
        rep.note("AXI 拆分：帧镜像 %s B + heap1 %s B + SD IDMA %s B = %s / %s B" %
                 (f"{frame:,}", f"{heap1:,}", f"{sd_dma:,}",
                  f"{frame + heap1 + sd_dma:,}", f"{axi_bytes:,}"))

    # ---- D2/D3 SRAM：静态 NOLOAD 段 ----
    sram_groups = [
        ("SRAM1", [
            (".bss_dma", "_sdma_bss", "_edma_bss"),
            (".bss_prov", "_sprov_bss", "_eprov_bss"),
            (".bss_sd", "_ssd_bss", "_esd_bss"),
            (".bss_img", "_simg_bss", "_eimg_bss"),
            (".bss_audio", "_saudio_bss", "_eaudio_bss"),
        ]),
        ("SRAM2", [
            (".bss_ime", "_sime_bss", "_eime_bss"),
            (".bss_sram2", "_ssram2_bss", "_esram2_bss"),
        ]),
        ("SRAM3", [
            (".bss_sram3", "_ssram3_bss", "_esram3_bss"),
        ]),
        ("SRAM4", []),
    ]
    warn_r = cfg["sram_warn_ratio"]
    max_r = cfg["sram_max_ratio"]
    for region, items in sram_groups:
        total = cfg["sram"][region]
        base = SRAM_BASES[region]
        names = [sym for _n, s, e in items for sym in (s, e)]
        if names and not require_syms(syms, names, rep):
            continue
        used = 0
        spans = []
        for name, s, e in items:
            a, b = syms[s], syms[e]
            if b < a:
                rep.fail("%s 段 %s 边界倒置：0x%08X..0x%08X" % (region, name, a, b))
            if a < base or b > base + total:
                rep.fail("%s 段 %s 越界：0x%08X..0x%08X（区域 0x%08X..0x%08X）" %
                         (region, name, a, b, base, base + total))
            spans.append((a, b, name))
            used += (b - a)
        spans.sort()
        for (a1, b1, n1), (a2, b2, n2) in zip(spans, spans[1:]):
            if b1 > a2 and b1 > a1 and a2 < b2:
                rep.fail("%s 段重叠：%s 与 %s（0x%08X > 0x%08X）" % (region, n1, n2, b1, a2))
        detail_label = "%s 静态占用（%s）" % (region, " + ".join(n for n, _s, _e in items) or "未使用")
        check_ratio(rep, detail_label, used, total, warn_r, max_r)
        if used:
            rep.note("%s 余量：%s B（%.1f%%）" % (region, f"{total - used:,}", pct(total - used, total)))


# ---------------------------------------------------------------------------
# ESP32
# ---------------------------------------------------------------------------

def parse_int(text):
    t = text.strip()
    if t.lower().endswith("k"):
        return int(t[:-1], 0) * 1024
    if t.lower().endswith("m"):
        return int(t[:-1], 0) * 1024 * 1024
    return int(t, 0)


def read_partitions(csv_path):
    parts = []
    with open(csv_path, "r", encoding="utf-8-sig") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            cols = [c.strip() for c in line.split(",")]
            if len(cols) < 5 or cols[0].lower() == "name":
                continue
            name, ptype, subtype, offset, size = cols[:5]
            if not offset:
                raise ValueError("分区 %s 没有显式 offset（本工程要求固定偏移表）" % name)
            parts.append({
                "name": name, "type": ptype, "subtype": subtype,
                "offset": parse_int(offset), "size": parse_int(size),
            })
    return parts


def check_esp32(project_dir, cfg, rep):
    print("== ESP32 上行固件尺寸预算 ==")
    build_dir = os.path.join(project_dir, "build")
    bin_path = os.path.join(build_dir, "esp32_com8_wifi.bin")
    size_path = os.path.join(build_dir, "size.json")
    csv_path = os.path.join(project_dir, "partitions.csv")

    for p, what in ((bin_path, "bin"), (size_path, "size.json"), (csv_path, "partitions.csv")):
        if not os.path.isfile(p):
            hint = "（CI 里先跑 `idf.py size --format json2 --output-file build/size.json`）" \
                if what == "size.json" else ""
            rep.fail("找不到 %s：%s %s" % (what, p, hint))
            return

    # ---- 分区表：所有分区必须落在物理 flash 内；factory 分区是 app 预算 ----
    flash_bytes = cfg["flash_bytes"]
    try:
        parts = read_partitions(csv_path)
    except ValueError as e:
        rep.fail("解析分区表失败：%s" % e)
        return
    if not parts:
        rep.fail("分区表为空：%s" % csv_path)
        return
    factory = None
    for p in parts:
        end = p["offset"] + p["size"]
        if end > flash_bytes:
            rep.fail("分区 %s 越界：0x%X..0x%X 超出 %s B flash" %
                     (p["name"], p["offset"], end, f"{flash_bytes:,}"))
        if p["name"] == cfg["factory_partition"]:
            factory = p
    if factory is None:
        rep.fail("分区表里找不到 app 分区 `%s`" % cfg["factory_partition"])
        return
    for a, b in zip(parts, parts[1:]):
        if a["offset"] + a["size"] > b["offset"]:
            rep.fail("分区 %s 与 %s 重叠/未按偏移升序" % (a["name"], b["name"]))
    rep.ok("分区表：%d 个分区，最大结束地址 0x%X ≤ flash 0x%X（%s B）" %
           (len(parts), max(p["offset"] + p["size"] for p in parts), flash_bytes, f"{flash_bytes:,}"))

    # ---- app bin vs factory 分区 ----
    bin_size = os.path.getsize(bin_path)
    if bin_size > factory["size"]:
        rep.fail("bin %s B 超过 factory 分区 %s B" % (f"{bin_size:,}", f"{factory['size']:,}"))
    else:
        check_ratio(rep, "app bin / factory 分区",
                    bin_size, factory["size"],
                    cfg["app_warn_ratio"], cfg["app_max_ratio"])
        free = factory["size"] - bin_size
        rep.note("factory 分区（offset 0x%X, %s B）余 %s B（%.1f%%）" %
                 (factory["offset"], f"{factory['size']:,}", f"{free:,}",
                  pct(free, factory["size"])))
    rep.note("未被分区分走的 flash 空间（%s B，含 bootloader/分区表与未划区，约 4 MB 的 %.1f%%）" %
             (f"{flash_bytes - sum(p['size'] for p in parts):,}",
              pct(flash_bytes - sum(p["size"] for p in parts), flash_bytes)))

    # ---- IRAM / DRAM / RTC SLOW 静态占用（idf.py size --format json2）----
    try:
        with open(size_path, "r", encoding="utf-8") as f:
            sj = json.load(f)
    except (OSError, ValueError) as e:
        rep.fail("读取 size.json 失败：%s" % e)
        return
    layout = {item.get("name"): item for item in sj.get("layout", [])}
    for name, lim in cfg["ram"].items():
        item = layout.get(name)
        if not item or not item.get("total"):
            rep.fail("size.json 缺少内存区 `%s`" % name)
            continue
        used = int(item.get("used", 0))
        total = int(item.get("total", 0))
        free = int(item.get("free", total - used))
        if used + free != total:
            rep.fail("%s 数据自相矛盾：used %s + free %s != total %s" %
                     (name, f"{used:,}", f"{free:,}", f"{total:,}"))
        check_ratio(rep, name, used, total, lim["warn_ratio"], lim["max_ratio"])
        rep.note("%s 余量：%s B（%.1f%%）" % (name, f"{free:,}", pct(free, total)))
    total_img = sj.get("total_size")
    if total_img:
        rep.note("idf.py size 报告的镜像合计：%s B（.bin 含填充为 %s B）" %
                 (f"{int(total_img):,}", f"{bin_size:,}"))


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    target = sys.argv[1]
    cfg_path = os.environ.get("SIZE_BUDGET_CONFIG") or DEFAULT_BUDGET
    with open(cfg_path, "r", encoding="utf-8") as f:
        cfg = json.load(f)
    rep = Report()

    if target == "stm32":
        if len(sys.argv) != 4:
            print(__doc__)
            return 2
        check_stm32(sys.argv[2], sys.argv[3], cfg["stm32"], rep)
    elif target == "esp32":
        if len(sys.argv) != 3:
            print(__doc__)
            return 2
        check_esp32(sys.argv[2], cfg["esp32"], rep)
    else:
        print("未知目标：%s（只支持 stm32 / esp32）" % target)
        return 2

    print()
    if rep.fails:
        print("[FAIL] %d 项超预算，%d 项警告。" % (rep.fails, rep.warns))
        print("       超预算不要直接抬 ci/size_budget.json 的阈值：先按 docs/SIZE_BUDGET.md 的归属")
        print("       把数据挪到余量充足的区（或删冗余代码/资源），确需调整门槛必须写清原因。")
        return 1
    if rep.warns:
        print("[PASS] 全部在预算内，%d 项警告（进入黄线，后续改动注意余量）。" % rep.warns)
    else:
        print("[PASS] 全部在预算内。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
