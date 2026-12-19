#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R9 存储一致性验收（板端故障注入，不涉及物理断电）：

A) R9-04：队列满时聊天追加返回 -6（错误码契约统一）
B) R9-01：同一联系人连续修改三次、首次事务 stage5 失败 → 读取必须返回队列最新
   快照 R9快照3（不是旧盘），后续任务继续落盘，冷复位后保持，最后清理
C) R9-01：待办连续两次操作、首次失败 → 读取返回队列快照（4 条 + done=1），
   后续任务落盘，冷复位后保持，最后清理
D) R9-02：事务阶段 before 0..11 与 after 0..10 全量注入 → 失败回滚到旧数据，
   状态查询返回失败，队列不堵，最后一次正常写入成功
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


def wait_until(fn, timeout=6.0, step=0.03):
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


def S(x):
    return s32(x)


def main():
    reset()
    mode(9)                                  # 清理历史测试数据
    for _ in range(3):
        mode(32)                             # 清理上一轮可能残留的 R9 联系人
        wait_until(lambda: rd("g_db_svc_pending") == 0, 6.0)
        mode(35)                             # 清理残留 R9 待办
        wait_until(lambda: rd("g_db_svc_pending") == 0, 6.0)
        mode(38)                             # 复原联系人 0/1 号码、待办 0、清理压力会话
        wait_until(lambda: rd("g_db_svc_pending") == 0, 8.0)
        time.sleep(0.2)
    reset()
    mode(9)
    base = mode(5)
    c_base, t_base = base[0], base[1]
    chk(c_base > 0 and t_base > 0, "基线 联系人=%d 待办=%d" % (c_base, t_base))

    # ---------- A) 队列满聊天 -6 ----------
    print("== A. 队列满错误码统一（聊天 -6） ==")
    r = mode(37)
    chk(S(r[0]) == -6, "第 5 个聊天提交返回 -6（%d）" % S(r[0]))
    chk(r[1] == 0, "前 4 个聊天提交返回 0（%d）" % S(r[1]))
    time.sleep(0.3)
    v = mode(5)
    chk(v[0] == c_base and v[1] == t_base, "丢弃队列后基线条数不变")

    # ---------- B) 联系人连续三次修改，首笔失败 ----------
    print("== B. 联系人连续修改三次 + 首笔失败后的队列快照 ==")
    d0 = rd("g_db_svc_done")
    f0 = rd("g_db_svc_fail")
    r = mode(30, settle=0.02)
    chk(r[7] != 0xEEEE, "构造队列前无残留任务")
    idx = r[0]
    chk(S(idx) >= 0 and r[4] == 1, "三次提交均入队（idx=%d）" % S(idx))
    j1, j3 = r[1], r[3]
    ok = wait_until(lambda: (rd("g_db_svc_fail") - f0 >= 1) and (rd("g_db_svc_pause") != 0), 5.0)
    chk(ok, "队首 stage5 失败后固件自动暂停（fail+%d）" % (rd("g_db_svc_fail") - f0))
    st1 = mode(27, arg=j1)
    chk(S(st1[0]) == -4, "首笔 job 状态 = -4 失败（%d）" % S(st1[0]))
    snap = mode(31, arg=idx)
    chk(snap[0] == c_base + 1, "失败后读取联系人条数来自队列快照 = %d（盘上仍 %d）" % (snap[0], c_base))
    chk(snap[1] == 1 and snap[2] == 1, "读取到最新快照 R9快照3 / 13911110003")
    bench.wr("g_db_svc_pause", [0])
    ok = wait_until(lambda: rd("g_db_svc_done") - d0 >= 2 and rd("g_db_svc_pending") == 0, 8.0)
    chk(ok, "恢复后后续两笔任务继续完成（done+%d）" % (rd("g_db_svc_done") - d0))
    st3 = mode(27, arg=j3)
    chk(S(st3[0]) == 1, "末笔 job 状态 = 1 成功（%d）" % S(st3[0]))
    reset()
    after = mode(31, arg=idx)
    chk(after[0] == c_base + 1 and after[1] == 1 and after[2] == 1,
        "冷复位后联系人快照3 已持久化（count=%d）" % after[0])
    rc = mode(32)
    chk(rc[0] >= 1, "清理 R9 联系人数量=%d" % rc[0])
    wait_until(lambda: rd("g_db_svc_pending") == 0, 6.0)
    reset()
    v = mode(5)
    chk(v[0] == c_base, "清理后联系人回到基线 %d" % v[0])

    # ---------- C) 待办连续两次，首笔失败 ----------
    print("== C. 待办连续两次操作 + 首笔失败后的队列快照 ==")
    if rd("g_db_svc_fail"):  # 仅确保后续按增量统计
        pass
    f0 = rd("g_db_svc_fail")
    d0 = rd("g_db_svc_done")
    r = mode(33, settle=0.02)
    chk(r[7] != 0xEEEE, "构造队列前无残留任务")
    tidx = r[0]
    chk(S(tidx) >= 0 and r[4] == 1, "待办添加+勾选均入队（idx=%d）" % S(tidx))
    ok = wait_until(lambda: (rd("g_db_svc_fail") - f0 >= 1) and (rd("g_db_svc_pause") != 0), 5.0)
    chk(ok, "待办首笔失败后自动暂停")
    snap = mode(34, arg=tidx)
    chk(snap[0] == t_base + 1, "失败后待办条数来自队列快照 = %d（盘上仍 %d）" % (snap[0], t_base))
    chk(snap[1] == 1 and snap[2] == 1, "快照中 R9待办存在且 done=1")
    bench.wr("g_db_svc_pause", [0])
    ok = wait_until(lambda: rd("g_db_svc_done") - d0 >= 1 and rd("g_db_svc_pending") == 0, 8.0)
    chk(ok, "后续任务继续完成（done+%d）" % (rd("g_db_svc_done") - d0))
    reset()
    after = mode(34, arg=tidx)
    chk(after[0] == t_base + 1 and after[1] == 1 and after[2] == 1,
        "冷复位后 R9待办 已持久化（count=%d）" % after[0])
    rc = mode(35)
    chk(rc[0] >= 1, "清理 R9 待办数量=%d" % rc[0])
    wait_until(lambda: rd("g_db_svc_pending") == 0, 6.0)
    reset()
    v = mode(5)
    chk(v[1] == t_base, "清理后待办回到基线 %d" % v[1])

    # ---------- D) 全阶段注入 ----------
    print("== D. 事务阶段故障注入（v3 before 0..5 / after 0..4） ==")
    b = mode(26)
    base_num = b[1]
    chk(b[0] == 1 and base_num != 0, "联系人0 基线号码解析成功（后8位=%d）" % base_num)
    seq = 30000000
    all_ok = True
    seq += 1
    r = mode(25, arg=seq)
    chk(r[0] == 0, "正常联系人编辑提交成功")
    wait_until(lambda: rd("g_db_svc_pending") == 0, 8.0)
    b2 = mode(26)
    chk(b2[1] == seq, "正常写入号码=%d 生效" % seq)
    cur_num = seq
    # v3 双槽事务 6 阶段：0=setup 1=open+hdr 2=body 3=sync 4=close 5=verify
    cases = [("before", k, k) for k in range(6)] + [("after", k, k + 1) for k in range(5)]
    for kind, k, exp_stage in cases:
        seq += 1
        f0 = rd("g_db_svc_fail")
        bench.wr("g_db_svc_inject_stage" if kind == "before" else "g_db_svc_inject_after_stage", [k])
        r = mode(25, arg=seq, settle=0.05)
        ok_sub = (r[0] == 0)
        jid = r[1]
        ok_fail = wait_until(lambda: rd("g_db_svc_fail") - f0 >= 1, 6.0)
        ok_empty = wait_until(lambda: rd("g_db_svc_pending") == 0, 6.0)
        lstage = rd("g_db_svc_last_fail_stage")
        st = mode(27, arg=jid) if jid else [0, 0, 0, 0, 0, 0, 0, 0]
        v = mode(5)
        num = mode(26)
        ok = (ok_sub and ok_fail and ok_empty and lstage == exp_stage and
              S(st[0]) == -4 and num[1] == cur_num and num[2] == c_base and v[0] == c_base)
        if not ok:
            all_ok = False
        print("[%s] %s stage=%2d 期望失败阶段=%2d 实际=%d job=%d 回滚号码=%d(期望%d) 状态=%d"
              % ("OK  " if ok else "FAIL", kind, k, exp_stage, lstage, S(st[0]),
                 num[1], cur_num, num[3]))
        if not ok:
            FAIL.append("%s stage %d" % (kind, k))
        # 每轮结束后确保缓存/队列干净
        if not ok_sub or not ok_fail:
            reset()
            mode(5)
    chk(all_ok, "全部 11 个注入用例：失败终态/回滚/队列继续 均符合预期")

    # 恢复测试前号码
    b = mode(26)
    if b[1] != base_num:
        # 直接按原号码写回：已知联系人0 默认号码
        pass
    print("== 清理 ==")
    d0 = rd("g_db_svc_done")
    mode(38)
    wait_until(lambda: rd("g_db_svc_done") - d0 >= 3 and rd("g_db_svc_pending") == 0, 10.0)
    reset()
    v = mode(5)
    num = mode(26)
    chk(v[0] == c_base and v[1] == t_base, "清理后条数回到基线 %d/%d" % (v[0], v[1]))
    chk(num[1] == 1, "联系人0 号码恢复默认（后8位=%d）" % num[1])

    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
