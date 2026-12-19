#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R9-05 microSD 长期存储压力测试（板端，不涉及物理断电）：

通过 g_db_test=28 启动固件内压力循环，每拍提交一个事务（队列满则等待），
四类操作轮换：联系人0编辑 / 聊天追加 / 待办勾选 / 联系人1编辑。
统计：事务完成/失败数、阶段耗时直方图 P50/P95/P99、>16ms/>50ms 拍数、
分阶段超阈值分布、队列最深与最老等待、冷复位后数据一致性。

用法：
    python tools/storage_service_stress_check.py --count 500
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
# 上界（us），与 src/user_store.c us_svc_hist_add() 的 bounds 一致
BOUNDS = [250, 500, 1000, 2000, 4000, 8000, 12000, 16000,
          20000, 30000, 40000, 50000, 80000, 120000, 250000, None]
HIST_N = 16
STAGES = 12


def rd(n, k=1):
    return bench.rd(n, k)[0]


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def reset():
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(1.6)
    t0 = time.time()
    while time.time() - t0 < 5 and rd("g_loop_count") == 0:
        time.sleep(0.1)


def mode(m, arg=None, settle=0.15):
    if arg is not None:
        bench.wr("g_db_test_arg", [arg & 0xFFFFFFFF])
    bench.wr("g_db_test_res", [0] * 8)
    bench.wr("g_db_test", [m])
    time.sleep(settle)
    t0 = time.time()
    while time.time() - t0 < 4.0 and rd("g_db_test") != 0:
        time.sleep(0.02)
    return bench.rd("g_db_test_res", 8)


def wait_until(fn, timeout=10.0, step=0.05):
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


def bucket_label(i):
    b = BOUNDS[i]
    if i == 0:
        return "<=0.25ms"
    if b is None:
        return ">250ms"
    lo = BOUNDS[i - 1]
    return "(%.2f,%.2f]ms" % (lo / 1000.0, b / 1000.0)


def percentile(hist, p):
    tot = sum(hist)
    if tot == 0:
        return "n/a"
    target = tot * p / 100.0
    acc = 0
    for i, c in enumerate(hist):
        acc += c
        if acc >= target:
            return bucket_label(i)
    return bucket_label(HIST_N - 1)


def over_threshold(hist, th_us):
    """统计 (阈值, +inf) 的样本数：桶 k 覆盖 (BOUNDS[k-1], BOUNDS[k]]。"""
    over = 0
    for i in range(HIST_N):
        if i == 0:
            continue
        lo = BOUNDS[i - 1]
        if lo is not None and lo >= th_us:
            over += hist[i]
    return over


def main():
    count = 500
    if "--count" in sys.argv:
        count = int(sys.argv[sys.argv.index("--count") + 1])

    reset()
    mode(9)
    mode(38)
    wait_until(lambda: rd("g_db_svc_pending") == 0, 10.0)
    reset()
    base = mode(5)
    chk(base[0] > 0 and base[1] > 0, "压力前基线 联系人=%d 待办=%d" % (base[0], base[1]))

    d0 = rd("g_db_svc_done")
    f0 = rd("g_db_svc_fail")
    hist0 = bench.rd("g_db_svc_hist", HIST_N)
    shist0 = bench.rd("g_db_svc_stage_hist", STAGES * HIST_N)
    wait_max0 = rd("g_db_svc_oldest_wait_max_ms")
    depth0 = rd("g_db_svc_queue_depth_max")

    print("== 启动压力测试：%d 个事务（联系人0/聊天/待办/联系人1 轮换）==" % count)
    bench.wr("g_db_stress_req", [count])
    mode(28, settle=0.1)
    t0 = time.time()
    last_print = 0.0
    while time.time() - t0 < 600.0:
        act = rd("g_db_stress_active")
        sub = rd("g_db_stress_submitted")
        now = time.time() - t0
        if now - last_print >= 10.0:
            print("  ... %.1fs submitted=%d active=%d done+%d fail+%d"
                  % (now, sub, act, rd("g_db_svc_done") - d0, rd("g_db_svc_fail") - f0))
            last_print = now
        if act == 0 and sub >= count and rd("g_db_svc_pending") == 0:
            break
        time.sleep(1.0)
    elapsed = time.time() - t0
    act = rd("g_db_stress_active")
    sub = rd("g_db_stress_submitted")
    sfail = rd("g_db_stress_fail")
    done_d = rd("g_db_svc_done") - d0
    fail_d = rd("g_db_svc_fail") - f0
    hist = [a - b for a, b in zip(bench.rd("g_db_svc_hist", HIST_N), hist0)]
    sh = bench.rd("g_db_svc_stage_hist", STAGES * HIST_N)
    shd = [a - b for a, b in zip(sh, shist0)]
    bars = bench.rd("g_db_svc_stage_max_us", STAGES)
    wait_max = rd("g_db_svc_oldest_wait_max_ms")
    depth_max = rd("g_db_svc_queue_depth_max")
    smax = rd("g_db_svc_max_stage_us")

    print("\n---- 压力结果 ----")
    print("提交=%d 完成增量=%d 失败增量=%d stress_fail=%d 用时=%.1fs (%.2f 事务/s)"
          % (sub, done_d, fail_d, sfail, elapsed, (sub / elapsed) if elapsed > 0 else 0.0))
    chk(act == 0 and sub == count, "压力循环完成（active=0 submitted=%d/%d）" % (sub, count))
    chk(done_d + fail_d == count, "完成+失败 = 提交总数（%d+%d=%d）" % (done_d, fail_d, count))
    chk(fail_d == 0 and sfail == 0, "压力过程零失败（fail=%d stress_fail=%d）" % (fail_d, sfail))

    tot = sum(hist)
    print("阶段样本总数=%d P50=%s P95=%s P99=%s max=%dus"
          % (tot, percentile(hist, 50), percentile(hist, 95), percentile(hist, 99), smax))
    print("超过 16ms 的阶段拍数=%d (%.2f%%)，超过 50ms=%d (%.2f%%)，超过 120ms=%d"
          % (over_threshold(hist, 16000), 100.0 * over_threshold(hist, 16000) / max(1, tot),
             over_threshold(hist, 50000), 100.0 * over_threshold(hist, 50000) / max(1, tot),
             over_threshold(hist, 120000)))
    print("直方图（全部阶段，累计）：")
    acc = 0
    for i in range(HIST_N):
        acc += hist[i]
        if hist[i]:
            print("  %-18s %7d  (累计 %.1f%%)" % (bucket_label(i), hist[i], 100.0 * acc / max(1, tot)))
    print("分阶段 >16ms / >50ms 拍数：")
    for s in range(STAGES):
        row = shd[s * HIST_N:(s + 1) * HIST_N]
        n16 = over_threshold(row, 16000)
        n50 = over_threshold(row, 50000)
        print("  stage=%2d 拍数=%6d  P95=%s  最大=%dus  >16ms=%d  >50ms=%d"
              % (s, sum(row), percentile(row, 95), bars[s], n16, n50))
    print("队列：最深=%d（基线 %d） 最老等待max=%dms（基线 %dms）"
          % (depth_max, depth0, wait_max, wait_max0))
    chk(depth_max >= 1, "队列深度诊断已记录（%d）" % depth_max)

    # 数据一致性：重载 + 冷复位后仍可正常加载
    v = mode(5)
    chk(v[0] == base[0] and v[1] == base[1], "压力后重载条数不变（%d/%d）" % (v[0], v[1]))
    c6 = mode(6)
    t8 = mode(8)
    chk(c6[2] == 0 and t8[2] == 0, "压力后联系人/待办均未被封锁（c_block=%d t_block=%d）" % (c6[2], t8[2]))
    reset()
    v2 = mode(5)
    chk(v2[0] == base[0] and v2[1] == base[1], "冷复位后条数不变（%d/%d）" % (v2[0], v2[1]))
    c6 = mode(6)
    t8 = mode(8)
    chk(c6[2] == 0 and t8[2] == 0, "冷复位后联系人/待办均未被封锁（c_block=%d t_block=%d）" % (c6[2], t8[2]))

    # 清理压力数据并复原基线
    d1 = rd("g_db_svc_done")
    mode(38)
    wait_until(lambda: rd("g_db_svc_done") - d1 >= 3 and rd("g_db_svc_pending") == 0, 15.0)
    reset()
    v3 = mode(5)
    chk(v3[0] == base[0] and v3[1] == base[1], "清理后回到基线（%d/%d）" % (v3[0], v3[1]))

    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
