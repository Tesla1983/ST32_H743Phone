#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""RI8 Storage Service 边界验收：
  1) 队列满时联系人编辑/删除、待办新增/勾选失败后 RAM 完整回滚；
  2) 服务阶段 5 强制失败：任务终态释放、后续任务继续、缓存从盘重同步；
  3) 同一会话连续异步追加 3 条：提交即见最新快照，冷复位后 3 条全在。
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


def wait_done(d0, need):
    t0 = time.time()
    while time.time() - t0 < 20.0:
        if rd("g_db_svc_done") - d0 >= need:
            return True
        time.sleep(0.1)
    return False


def chk(cond, msg):
    print(("[OK  ] " if cond else "[FAIL] ") + msg)
    if not cond:
        FAIL.append(msg)


def main():
    reset()
    mode(9)                        # 清理常规测试数据
    base = mode(5)
    chk(base[0] > 0 and base[1] > 0, "基线有联系人/待办（%d/%d）" % (base[0], base[1]))

    # ---- 1) 队列满回滚 ----
    print("== 1. 队列满提交失败后的 RAM 回滚 ==")
    r = mode(22)
    chk(s32(r[0]) == -6, "队列满联系人编辑返回 -6（%d）" % s32(r[0]))
    chk(r[1] == 1, "编辑失败后联系人姓名/号码/条数完整恢复")
    chk(r[2] == 1, "删除失败后联系人数组/条数完整恢复")
    chk(r[3] == 1, "待办新增失败后条数恢复")
    chk(r[4] == 1, "待办勾选失败后 done/文本恢复")
    chk(r[7] == 1, "基线联系人/待办非空")
    t0 = time.time()
    while time.time() - t0 < 2 and rd("g_db_svc_clear_req") != 0:
        time.sleep(0.05)
    time.sleep(0.2)
    after = mode(5)
    chk(after[0] == base[0] and after[1] == base[1], "丢弃队列后从盘重载回到基线")

    # ---- 2) 异步事务阶段失败：队列继续 ----
    print("== 2. Storage Service 阶段失败终态与后续任务 ==")
    mode(18)
    time.sleep(0.4)
    d0 = rd("g_db_svc_done")
    f0 = rd("g_db_svc_fail")
    q0 = rd("g_db_svc_dropped")
    bench.wr("g_db_svc_inject_stage", [5])
    mode(17)
    ok = wait_done(d0, 2)
    time.sleep(0.4)
    chk(ok, "失败首任务后其余 2 个任务仍完成（done+%d）" % (rd("g_db_svc_done") - d0))
    chk(rd("g_db_svc_fail") - f0 == 1, "失败计数 +1")
    chk(rd("g_db_svc_dropped") - q0 == 1, "失败任务槽位已释放")
    chk(rd("g_db_svc_last_fail_stage") == 5, "失败阶段记录为 5")
    reset()
    f_after_reset = rd("g_db_svc_fail")
    v = mode(5)
    chk(v[1] > base[1], "同批待办事务成功落盘（%d→%d）" % (base[1], v[1]))
    chat = mode(19)
    chk(chat[0] > 0 and chat[1] == 1, "同批聊天事务成功落盘")
    mode(18)
    time.sleep(0.5)

    # ---- 3) 连续追加同一会话 ----
    print("== 3. 同一会话连续异步追加 3 条 ==")
    d1 = rd("g_db_svc_done")
    r = mode(23)
    chk(r[0] == 0 and r[1] == 0 and r[2] == 0, "3 次提交均返回 0")
    chk(r[4] == 1 and r[5] == 1 and r[6] == 1, "提交后立即读取快照含全部 3 条")
    ok = wait_done(d1, 3)
    chk(ok, "3 个串行任务全部完成")
    chk(rd("g_db_svc_fail") - f_after_reset == 0, "连续追加零新增失败")
    reset()
    z = mode(24)
    print("冷复位复核 res=%s" % z[:4])
    chk(z[0] > 0 and z[1] == 1 and z[2] == 1 and z[3] == 1,
        "冷复位后 3 条消息全部存在")
    mode(18)
    time.sleep(0.5)
    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
