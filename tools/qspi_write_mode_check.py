#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""QSPI 分段写专项：不擦除页编程、相同内容跳过、0→1 擦除、部分写保留。

板上固件需含 qspi_write_mode_poll()。仅使用专用扇区 QSPI_VERIFY_LOOP_ADDR
(0x000FE000)，结束后固件恢复整扇 0xFF。脚本会等待图库/分段写空闲。

    python tools/qspi_write_mode_check.py
"""
import sys
import time

sys.path.insert(0, "tools")
import bench  # noqa: E402

try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass

KEYS = ["g_qspi_wr_test_req", "g_qspi_wr_test_rc", "g_qspi_wr_test_step",
        "g_qspi_wr_test_noerase", "g_qspi_wr_test_erase", "g_qspi_wr_test_bad",
        "g_qspi_wr_noerase_cnt", "g_qspi_erase_cnt", "g_fault", "g_loop_count"]


def snap():
    return dict(zip(KEYS, [bench.rd(k)[0] for k in KEYS]))


def main():
    base = snap()
    if base["g_qspi_wr_test_rc"] != 0xFFFFFFFF:
        print("[FAIL] 测试状态未初始化；请先复位板子")
        return 1
    deadline = time.time() + 15.0
    while time.time() < deadline:
        if (bench.rd("g_img_busy")[0] == 0 and bench.rd("g_img_test")[0] == 0
                and bench.rd("s_split_busy")[0] == 0):
            break
        time.sleep(0.2)
    else:
        print("[FAIL] 15s 内写路径未空闲，拒绝触发")
        return 1

    bench.wr("g_qspi_wr_test_req", [1])
    deadline = time.time() + 15.0
    while time.time() < deadline:
        s = snap()
        if s["g_qspi_wr_test_rc"] != 0xFFFFFFFF:
            break
        time.sleep(0.2)
    else:
        print("[FAIL] 15s 内专项未完成")
        return 1

    print("结果：rc=0x%08x step=%d bad=%d noerase_cnt=%d erase_cnt=%d "
          "noerase_delta=%d erase_delta=%d fault=%d"
          % (s["g_qspi_wr_test_rc"], s["g_qspi_wr_test_step"],
             s["g_qspi_wr_test_bad"], s["g_qspi_wr_noerase_cnt"],
             s["g_qspi_erase_cnt"],
             s["g_qspi_wr_noerase_cnt"] - base["g_qspi_wr_noerase_cnt"],
             s["g_qspi_erase_cnt"] - base["g_qspi_erase_cnt"], s["g_fault"]))
    fails = []
    if s["g_qspi_wr_test_rc"] != 0 or s["g_qspi_wr_test_bad"] != 0:
        fails.append("固件专项失败")
    if s["g_qspi_wr_noerase_cnt"] - base["g_qspi_wr_noerase_cnt"] != 1:
        fails.append("空白/仅 1→0 写入未恰好命中一次 noerase 分支")
    # 测试自身初始化擦 1 次 + 0→1 擦 1 次 + 收尾恢复擦 1 次。
    if s["g_qspi_erase_cnt"] - base["g_qspi_erase_cnt"] != 3:
        fails.append("擦除次数异常（预期初始化 + 0→1 + 收尾共 3 次）")
    if s["g_fault"] != 0:
        fails.append("g_fault 非 0")
    for f in fails:
        print("[FAIL] " + f)
    if fails:
        return 1
    print("[PASS] 空白直接编程 / 重复写跳过 / 0→1 擦除 / 部分写保留 / 整扇读回一致")
    return 0


if __name__ == "__main__":
    sys.exit(main())
