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
    base_recover = rd("g_db_recover")

    # 制造 stage=1 现场：TMP 已验证，正式文件未动
    bench.wr("g_db_inj_stage", [1])
    stage = mode(7)
    hit = rd("g_db_inj_hit")
    chk(hit == 1 and stage[0] == 0xFFFFFFFF, "stage=1 注入命中，TMP 已写好")

    bad = mode(20)
    print("BAK IOERR 现场 res=%s status=%d recover=%d" %
          (bad[:4], rd("g_db_status"), rd("g_db_recover")))
    chk(bad[0] == 3, "恢复返回 US_ST_IOERR（实测 %d）" % bad[0])
    chk(bad[1] == 1, "正式文件仍存在")
    chk(bad[2] == 1, "TMP 仍存在，未被提升/删除")
    chk(rd("g_db_recover") == base_recover, "IOERR 期间不执行恢复提升/删除")

    good = mode(21)
    print("撤销注入后 res=%s status=%d" % (good[:4], rd("g_db_status")))
    chk(good[0] == 0, "撤销注入后加载成功")
    chk(good[1] > base_n, "TMP 正常提升，待办 %d→%d" % (base_n, good[1]))
    chk(rd("g_db_recover") > base_recover, "恢复计数增加")
    chk(rd("g_fault") == 0 and rd("g_shell_rc") == 0, "系统健康量正常")

    mode(9)
    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
