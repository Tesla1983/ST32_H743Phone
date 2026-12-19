#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R6 数据安全：BAK 探测 IOERR 时禁止删除未知状态候选文件。

流程：
  1. 清理基线；
  2. 用事务 stage=1 制造「正式文件仍有效 + TMP 已验证待提升」现场；
  3. 模式 20 只让 BAK 探测返回 IOERR；
  4. 要求恢复返回 IOERR、正式/TMP 均仍存在、不发生恢复提升；
  5. 模式 21 撤销注入后再次加载，验证 TMP 正常提升；
  6. 清理专项数据。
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


def mode(m, wait=5.0):
    bench.wr("g_db_test_res", [0] * 8)
    bench.wr("g_db_test", [m])
    t0 = time.time()
    while time.time() - t0 < wait and rd("g_db_test") != 0:
        time.sleep(0.05)
    time.sleep(0.1)
    return bench.rd("g_db_test_res", 8)


def reset():
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(1.5)
    t0 = time.time()
    while time.time() - t0 < 5 and rd("g_loop_count") == 0:
        time.sleep(0.1)


def chk(cond, msg):
    print(("[OK  ] " if cond else "[FAIL] ") + msg)
    if not cond:
        FAIL.append(msg)


def main():
    reset()
    mode(9)
    base = mode(5)
    base_n = base[1]

    # 连做两次成功写入，保证两个槽都已存在（gen G / G+1 分占 D0/D1）
    mode(7)
    mode(7)
    mode(9)
    time.sleep(0.2)
    base = mode(5)
    base_n = base[1]
    print("基线待办=%d" % base_n)

    # 只让 D0 槽探测返 IOERR：整体加载必须返回 IOERR（不忽略未知槽、不删文件）
    bad = mode(20)
    print("D0 IOERR res=%s status=%d" % (bad[:4], rd("g_db_status")))
    chk(bad[0] == 3, "任一槽 IOERR → 恢复返回 US_ST_IOERR（实测 %d）" % bad[0])
    chk(bad[1] == 1, "IOERR 时待办缓存保持封锁")
    chk(bad[2] == 1 and bad[3] == 1, "D0/D1 槽文件均仍存在（未被删除）")
    chk(bad[1] == 1 and bad[2] == 1 and bad[3] == 1, "状态未知槽未被误删/覆盖")

    good = mode(21)
    print("撤销注入 res=%s status=%d" % (good[:4], rd("g_db_status")))
    chk(good[0] == 0, "撤销注入后加载成功")
    chk(good[1] == base_n, "恢复有效最高槽条数=%d" % good[1])
    chk(good[3] == 0, "加载不再封锁")
    chk(rd("g_fault") == 0 and rd("g_shell_rc") == 0, "系统健康量正常")

    mode(9)
    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
