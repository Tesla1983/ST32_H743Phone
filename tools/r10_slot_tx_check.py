#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R10 双槽事务正确性 / 回滚删除失败 / 加载恢复等级验收（板端，不涉及物理断电）：

A) R10-01/02 连续失败不破坏最后有效数据：
   - 专用联系人「R10目标 / 13911120000」已提交（gen=G、槽 G&1）；
   - 连续三次修改入队，队首 stage5 失败 → 读盘仍为 baseline、另一槽被清掉；
   - 第二笔再失败（旧实现会以 gen G+2 选回 G&1 槽、FA_CREATE_ALWAYS 截断唯一
     有效数据）→ 修复后第二笔重排为 G+1 写另一槽并撤销，baseline 槽仍有效；
   - 第三笔随后成功（gen=G+1 写另一槽）→ 冷复位仍保持 R10C。
B) R10-03 异步失败但撤销删除失败 → 终态 -7（结果未知）：
   - stage5 注入 + g_db_inj_unlink_fail=1 → job 状态 -7、g_db_svc_unknown+1；
   - 目标槽残留完整新版本，重载得到新值（结果未知的两种可能之一），随后再提交成功。
C) R10-03 同步失败但撤销删除失败 → 返回 -7、g_db_unknown+1，重载后状态一致、后续可写。
D) R10-04 恢复等级：
   - 正常 v3：g_db_load_level==0；
   - 双槽损坏 + legacy v2 有效 → 回退旧版本并标记 US_LVL_LEGACY(2)。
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


def wr(n, vs):
    bench.wr(n, [v & 0xFFFFFFFF for v in vs])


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
        wr("g_db_test_arg", [arg])
    wr("g_db_test_res", [0] * 8)
    wr("g_db_test", [m])
    time.sleep(settle)
    t0 = time.time()
    while time.time() - t0 < 4.0 and rd("g_db_test") != 0:
        time.sleep(0.02)
    return bench.rd("g_db_test_res", 8)


def wait_until(fn, timeout=8.0, step=0.03):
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


def show(tag, r):
    print("  %s: count=%d code=%d blocked=%d st=%d lvl=%d gen=%d exist=0x%X valid=0x%X"
          % (tag, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]))


def main():
    reset()
    mode(9)
    for _ in range(6):                 # 清理上一轮中断可能残留的 R10 联系人
        r = mode(43)
        if r[0] == 0:
            break
    reset()
    mode(9)
    base = mode(5)
    c_base = base[0]
    chk(c_base > 0, "基线联系人=%d" % c_base)

    # ---------- 0. 准备专用联系人 ----------
    print("== 0. 准备专用联系人 R10目标 ==")
    r = mode(40)
    idx = r[1] - 1
    chk(s32(r[0]) >= 0 and r[1] == c_base + 1, "R10目标 提交成功（rc=%d count=%d）" % (s32(r[0]), r[1]))
    g0 = r[2]
    d = mode(42, arg=idx)
    show("baseline", d)
    chk(d[1] == 1 and d[5] == g0, "盘上 baseline=R10目标/13911120000 gen=%d" % g0)
    chk(d[4] == 0, "正常 v3 加载等级=0（%d）" % d[4])
    chk((d[6] & (1 << (g0 & 1))) != 0 and d[6] == d[7], "槽位一致：exist=valid 且含 gen 槽")

    # ---------- A. 连续双失败 ----------
    print("== A. R10-01/02 连续双失败（A 失败 → B 再失败 → C 成功） ==")
    f0 = rd("g_db_svc_fail")
    r = mode(41, settle=0.02)
    chk(r[7] != 0xEEEE and r[7] != 0xDDDD, "构造队列前无残留/目标存在（err=0x%X）" % r[7])
    j1, j2, j3 = r[1], r[2], r[3]
    chk(r[4] == 1 and r[0] == idx, "三次修改均已入队（idx=%d job=%d/%d/%d）" % (idx, j1, j2, j3))
    chk(wait_until(lambda: (rd("g_db_svc_fail") - f0 >= 1) and rd("g_db_svc_pause") != 0),
        "队首 A 失败后自动暂停")
    st1 = mode(27, arg=j1)
    chk(s32(st1[0]) == -4, "A job 状态=-4（%d）" % s32(st1[0]))
    d = mode(42, arg=idx)
    show("A失败后", d)
    chk(d[1] == 1 and d[5] == g0, "A 失败后盘上仍为 baseline（code=%d gen=%d）" % (d[1], d[5]))
    chk(d[6] == d[7] == (1 << (g0 & 1)), "仅 baseline 槽有效且另一槽已撤销（exist=0x%X valid=0x%X）" %
        (d[6], d[7]))

    # 第二笔：再注入 stage5 失败
    f1 = rd("g_db_svc_fail")
    wr("g_db_svc_inject_stage", [5])
    wr("g_db_svc_pause_on_fail", [1])
    wr("g_db_svc_pause", [0])
    chk(wait_until(lambda: (rd("g_db_svc_fail") - f1 >= 1) and rd("g_db_svc_pause") != 0),
        "第二笔 B 再次失败后自动暂停")
    st2 = mode(27, arg=j2)
    chk(s32(st2[0]) == -4, "B job 状态=-4（%d）" % s32(st2[0]))
    d = mode(42, arg=idx)
    show("B失败后", d)
    chk(d[1] == 1 and d[5] == g0, "连续双失败后盘上 baseline 完好（code=%d gen=%d）" % (d[1], d[5]))
    chk(d[2] == 0 and d[3] == 0, "加载未封锁且状态 OK（blocked=%d st=%d）" % (d[2], d[3]))
    chk(d[6] == d[7] == (1 << (g0 & 1)), "连续双失败后仅 baseline 槽有效（exist=0x%X valid=0x%X）" %
        (d[6], d[7]))

    # 第三笔：正常完成
    d0 = rd("g_db_svc_done")
    wr("g_db_svc_pause", [0])
    chk(wait_until(lambda: (rd("g_db_svc_done") - d0 >= 1) and rd("g_db_svc_pending") == 0),
        "恢复后第三笔 C 继续完成")
    st3 = mode(27, arg=j3)
    chk(s32(st3[0]) == 1, "C job 状态=1 成功（%d）" % s32(st3[0]))
    d = mode(42, arg=idx)
    show("C成功后", d)
    chk(d[1] == 4 and d[5] == g0 + 1 and d[0] == c_base + 1,
        "C 已提交：code=%d gen=%d count=%d" % (d[1], d[5], d[0]))
    chk(d[4] == 0 and d[2] == 0, "加载正常等级 0、未封锁")
    reset()
    d = mode(42, arg=idx)
    show("冷复位后", d)
    chk(d[1] == 4 and d[5] == g0 + 1 and d[0] == c_base + 1, "冷复位后 R10C/gen 保持")
    g1 = d[5]

    # ---------- B. 异步失败且撤销删除失败（结果未知） ----------
    print("== B. R10-03 异步：失败 + 撤销删除失败 → -7 未知终态 ==")
    f0 = rd("g_db_svc_fail")
    u0 = rd("g_db_svc_unknown")
    h0 = rd("g_db_inj_unlink_hits")
    wr("g_db_svc_inject_stage", [5])
    wr("g_db_inj_unlink_fail", [1])
    r = mode(44, arg=0, settle=0.03)
    chk(r[0] == idx and r[1] != 0, "R10X 提交入队（rc=%d job=%d）" % (s32(r[0]), r[1]))
    jid = r[1]
    chk(wait_until(lambda: rd("g_db_svc_fail") - f0 >= 1 and rd("g_db_svc_pending") == 0),
        "任务结束（fail+%d）" % (rd("g_db_svc_fail") - f0))
    st = mode(27, arg=jid)
    chk(s32(st[0]) == -7, "异步未知终态 job 状态=-7（%d）" % s32(st[0]))
    chk(rd("g_db_svc_unknown") - u0 == 1 and rd("g_db_inj_unlink_hits") - h0 == 1,
        "未知计数/删除注入各 +1（unknown+%d hits+%d）" %
        (rd("g_db_svc_unknown") - u0, rd("g_db_inj_unlink_hits") - h0))
    d = mode(42, arg=idx)
    show("未知终态读盘", d)
    chk(d[1] == 5 and d[5] == g1 + 1 and d[2] == 0,
        "重载得到残留的完整新版本 R10X gen=%d（code=%d）" % (d[5], d[1]))
    chk(d[6] == 3 and d[7] == 3, "两槽均存在且有效（exist=0x%X valid=0x%X）" % (d[6], d[7]))
    # 后续提交按已加载最高代继续
    r = mode(44, arg=1, settle=0.03)
    chk(wait_until(lambda: rd("g_db_svc_pending") == 0), "后续 R10Y 任务完成")
    st = mode(27, arg=r[1])
    chk(s32(st[0]) == 1, "未知终态后下一笔提交成功（job=%d）" % s32(st[0]))
    d = mode(42, arg=idx)
    show("R10Y后", d)
    chk(d[1] == 6 and d[5] == g1 + 2 and d[2] == 0, "R10Y gen=%d 生效（code=%d）" % (d[5], d[1]))
    reset()
    d = mode(42, arg=idx)
    chk(d[1] == 6 and d[5] == g1 + 2, "冷复位后 R10Y/gen 保持")
    g2 = d[5]

    # ---------- C. 同步失败且撤销删除失败（结果未知） ----------
    print("== C. R10-03 同步：失败 + 撤销删除失败 → 返回 -7 ==")
    nxt = g2 + 1
    mask = 1 if (nxt & 1) == 0 else 2
    un0 = rd("g_db_unknown")
    h0 = rd("g_db_inj_unlink_hits")
    wr("g_db_inj_io_mask", [mask])
    wr("g_db_inj_unlink_fail", [1])
    r = mode(45)
    wr("g_db_inj_io_mask", [0])
    wr("g_db_inj_unlink_fail", [0])
    chk(s32(r[0]) == -7, "同步写返回 -7 结果未知（%d）" % s32(r[0]))
    chk(rd("g_db_unknown") - un0 == 1 and rd("g_db_inj_unlink_hits") - h0 == 1,
        "同步未知计数/删除注入各 +1（unknown+%d hits+%d）" %
        (rd("g_db_unknown") - un0, rd("g_db_inj_unlink_hits") - h0))
    d = mode(42, arg=idx)
    show("同步未知读盘", d)
    chk(d[1] == 7 and d[5] == nxt and d[2] == 0,
        "重载得到残留完整新版本 R10Z gen=%d（code=%d blocked=%d）" % (d[5], d[1], d[2]))
    r = mode(44, arg=1, settle=0.03)
    chk(wait_until(lambda: rd("g_db_svc_pending") == 0), "同步未知后异步 R10Y 完成")
    st = mode(27, arg=r[1])
    chk(s32(st[0]) == 1, "后续提交成功（%d）" % s32(st[0]))
    d = mode(42, arg=idx)
    chk(d[1] == 6 and d[5] == nxt + 1 and d[2] == 0, "R10Y gen=%d 生效" % d[5])

    # ---------- D. 加载恢复等级 ----------
    print("== D. R10-04 加载恢复等级 ==")
    r = mode(46)
    print("  legacy 救援: rc=%d has_old=%d lvl=%d st=%d" % (s32(r[0]), r[1], r[2], r[3]))
    chk(s32(r[0]) > 0 and r[1] == 1, "双槽损坏时回退 legacy v2 内容可读")
    chk(r[2] == 2 and r[3] == 0, "标记 US_LVL_LEGACY=2（g_db_status=0）")
    r = mode(13)
    print("  低代槽降级: rcL=%d v1=%d v2=%d lvl=%d" % (s32(r[2]), r[3], r[4], r[5]))
    chk(s32(r[2]) > 0 and r[3] == 1 and r[4] == 0 and r[5] == 1, "回退低代槽标记 US_LVL_DEGRADED=1")

    # ---------- 清理 ----------
    print("== 清理 ==")
    n = 0
    for _ in range(8):
        r = mode(43)
        n += r[0]
        if r[0] == 0:
            break
        time.sleep(0.2)
    chk(n >= 1, "清理 R10 联系人 %d 个" % n)
    reset()
    v = mode(5)
    chk(v[0] == c_base, "清理后联系人回到基线 %d" % v[0])
    d = mode(42, arg=0)
    chk(d[4] == 0 or d[4] == 4, "清理后正常加载（等级=%d）" % d[4])

    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
