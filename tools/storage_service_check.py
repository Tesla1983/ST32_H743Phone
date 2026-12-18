#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R6 Storage Service 验收：UI 提交立即返回，FatFs 事务由主循环分阶段完成。

模式 17 提交联系人/待办/聊天三个异步写；等待 g_db_svc_done +3；
复位后模式 5 从卡重载，验证三份数据均持久化。模式 18 清理专项数据。

    python tools/storage_service_check.py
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


def wait_idle(done_base, need=0):
    t0 = time.time()
    while time.time() - t0 < 15.0:
        if (rd("g_db_svc_done") - done_base >= need):
            return True
        time.sleep(0.1)
    return False


def main():
    reset()
    mode(18)                       # 清理上一轮残留
    wait_idle(rd("g_db_svc_done"), 2)
    reset()
    base_res = mode(5)
    base_done = rd("g_db_svc_done")
    base_fail = rd("g_db_svc_fail")

    # 只统计模式 17 的 UI 提交路径
    for n in ("g_db_perf_calls", "g_db_perf_last_us", "g_db_perf_max_us",
              "g_db_perf_over16", "g_db_perf_over50", "g_db_svc_max_stage_us"):
        bench.wr(n, [0])

    sub = mode(17)
    ok_wait = wait_idle(base_done, 3)
    done = rd("g_db_svc_done") - base_done
    fail = rd("g_db_svc_fail") - base_fail
    cb_max = rd("g_db_perf_max_us")
    stage_max = rd("g_db_svc_max_stage_us")
    ticks = rd("g_db_svc_ticks")
    stages = bench.rd("g_db_svc_stage_max_us", 12)

    print("提交返回=%s done=%d fail=%d ticks=%d callback_max=%dus stage_max=%dus"
          % (sub[:5], done, fail, ticks, cb_max, stage_max))
    print("阶段最大耗时 us（0=mount/mkdir,1=open+hdr,2=body,3=sync,4=close,5=TMP校验,"
          "6=stat正式,7=stat/删BAK,8=改名BAK,9=改名正式,10=正式校验,11=删BAK）=%s" % stages)

    chk(ok_wait and done >= 3, "三个异步事务均由主循环服务完成")
    chk(fail == 0, "异步事务零失败")
    chk(cb_max < 16000, "UI 提交回调最大耗时 <16ms（实测 %dus）" % cb_max)
    # 卡侧单阶段存在介质抖动（FAT 碎片/GC），硬门槛按“无擦除级长阻塞”100ms；
    # 超过 16ms 帧预算时明确打印 WARN，不把介质抖动伪装成硬失败。
    chk(stage_max < 100000, "服务单阶段无擦除级长阻塞 <100ms（实测 %dus）" % stage_max)
    if stage_max > 16000:
        print("[WARN] 单阶段超过 16ms 帧预算：%dus（卡侧抖动，后续可再细分 rename/stat）" % stage_max)
    chk(rd("g_db_rc") == 0, "最终 g_db_rc=0")

    # 冷复位后从卡重载，确认不是只改了内存缓存
    reset()
    after = mode(5)
    print("重载前基线=%s 重载后=%s" % (base_res[:7], after[:7]))
    chk(after[0] > base_res[0], "通讯录条数增加（%d→%d）" % (base_res[0], after[0]))
    chk(after[1] > base_res[1], "待办条数增加（%d→%d）" % (base_res[1], after[1]))
    chat = mode(19)
    chk(chat[0] > 0 and chat[1] == 1, "服务会话冷复位后仍可读（%d B，内容匹配=%d）"
        % (chat[0], chat[1]))
    chk(rd("g_db_status") in (0, 1), "重载状态 OK/NF（实测 %d）" % rd("g_db_status"))
    chk(rd("g_fault") == 0 and rd("g_shell_rc") == 0, "系统健康量正常")

    # 清理，避免影响后续 user_data_check
    mode(18)
    wait_idle(rd("g_db_svc_done"), 2)
    print("\n==== %s ====" % ("PASS" if not FAIL else "FAIL"))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
