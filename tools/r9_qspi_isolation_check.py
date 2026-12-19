#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R9-03 QSPI 统一故障隔离验收：

1) 启动校验正常：g_qspi_verify_rc==0、无锁存、主循环在跑；
2) 最终 mmap 恢复失败注入（qspi_suspend_probe --inject-final-mmap）：
   rc=38、latch=1、reason 记录、渲染停止，15s 后受控复位并恢复；
3) 图库清空收尾映射失败注入（g_img_inj_clear_mmap=1 + g_img_test=3）：
   清库不再返回成功（g_img_rc==RC_QSPI=10、g_img_qspi_rc!=0）、latch=1、
   reason=0x12、渲染停止，受控复位后恢复。

说明：所有注入只走 SWD 诊断入口；不涉及物理断电。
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

FAIL = []


def rd(n, k=1):
    return bench.rd(n, k)[0]


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def reset():
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(1.8)
    t0 = time.time()
    while time.time() - t0 < 6 and rd("g_loop_count") == 0:
        time.sleep(0.1)


def wait_until(fn, timeout=5.0, step=0.05):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if fn():
            return True
        time.sleep(step)
    return False


def chk(cond, msg):
    print(("[OK  ] " if cond else "[FAIL] ") + msg)
    if not cond:
        FAIL.append(msg)


def check_boot_healthy(tag):
    ok = (rd("g_qspi_fault_latch") == 0 and rd("g_qspi_verify_rc") == 0)
    l0 = rd("g_loop_count")
    time.sleep(0.5)
    l1 = rd("g_loop_count")
    chk(ok and l1 > l0, "%s：启动校验通过、无锁存、主循环在跑（loop %d→%d）" % (tag, l0, l1))


def main():
    reset()
    check_boot_healthy("复位后")

    # ---- 1) 最终 mmap 失败（复用已有探测注入）----
    print("== 1. 探测清理后最终 enter_mmap 失败（--inject-final-mmap）==")
    r = subprocess.run([sys.executable, "tools/qspi_suspend_probe.py",
                        "--inject-final-mmap", "--repeat", "1"],
                       capture_output=True, text=True, encoding="utf-8", errors="ignore")
    tail = [ln for ln in r.stdout.splitlines() if ln.strip()]
    for ln in tail[-6:]:
        print("  " + ln)
    chk(r.returncode == 0, "探测注入验收 PASS（rc=%d）" % r.returncode)
    check_boot_healthy("受控复位后")

    # ---- 2) 图库清空收尾映射失败 ----
    print("== 2. 图库清空收尾映射失败（g_img_inj_clear_mmap=1）==")
    l0 = rd("g_loop_count")
    refr0 = rd("g_mark_refr")
    bench.wr("g_img_inj_clear_mmap", [1])
    bench.wr("g_img_test", [3])
    ok = wait_until(lambda: rd("g_qspi_fault_latch") != 0, 5.0)
    chk(ok, "清库后映射失败触发故障锁存")
    if ok:
        reason = rd("g_qspi_fault_reason")
        qrc = rd("g_img_qspi_rc")
        irc = rd("g_img_rc")
        chk(reason == 0x12, "锁存原因 = 0x12 清库映射失败（实际 0x%x）" % reason)
        chk(qrc != 0, "g_img_qspi_rc 记录非零错误（%d）" % qrc)
        chk(irc == 10, "g_img_rc = RC_QSPI(10) 未伪报成功（%d）" % irc)
        r1 = rd("g_mark_refr")
        time.sleep(0.6)
        r2 = rd("g_mark_refr")
        chk(r2 == r1, "锁存后渲染停止（g_mark_refr %d→%d）" % (r1, r2))
        l1 = rd("g_loop_count")
        print("  诊断窗口：loop %d→%d，等待 15s 受控复位 ..." % (l0, l1))
        time.sleep(16.5)
    check_boot_healthy("清库故障复位后")

    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
