#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""用户数据持久化验收（P1-D，2026-12-18）：通讯录 / 待办 / 聊天记录（TF 卡 /YMGUI/DATA）。

板上没有 PC 读卡器，所以走固件的验收钩子 g_db_test（说明见 src/user_store.h）：
  1 确保测试联系人存在（“测试联系人 / 13900000099”）
  2 追加测试任务“持久化测试任务”
  3 勾选最后一条任务
  4 向会话 13900000099 追加“你好，P1-D 持久化测试”
  5 丢弃内存缓存、强制从卡重载 → 结果填 g_db_test_res[0..6]
  9 清理测试数据并重载

判据（全整数）：
  ① 清理后基线 Nc/Nt 与卡上一致；
  ② 写入测试联系人/任务、勾选、聊天后，mode5 读回：
     Nc+1 / Nt+1 / done=1 / 最后任务是测试任务 / 会话字节>0 / 含 P1-D / 测试联系人号码正确；
  ③ probe-rs reset（掉电重启）后再 mode5：以上 7 项必须仍然成立（真落盘）；
  ④ mode9 清理后恢复基线，且测试联系人/任务/会话均消失；
  ⑤ g_fault==0、g_shell_rc==0、g_db_loads/g_db_saves 有增长。

用法：python tools/user_data_check.py
退出码：0 全过；1 有失败。
"""
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench
import img_check as ic

FAILS = []


def rd1(n):
    return bench.rd(n, 1)[0]


def wr1(n, v):
    bench.wr(n, [v & 0xFFFFFFFF])


def ok(msg):
    print("  [OK  ] %s" % msg)


def fail(msg):
    print("  [FAIL] %s" % msg)
    FAILS.append(msg)


def check(cond, msg):
    if cond:
        ok(msg)
    else:
        fail(msg)
    return cond


def db(mode):
    """触发验收钩子并等主循环处理完，返回 res[0..7]。"""
    bench.wr("g_db_test_res", [0] * 8)
    wr1("g_db_test", mode)
    t0 = time.time()
    while time.time() - t0 < 5:
        if rd1("g_db_test") == 0:
            break
        time.sleep(0.05)
    time.sleep(0.05)
    return bench.rd("g_db_test_res", 8)


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
    if not ic.health():
        print("[FAIL] 固件没在跑（先 reset）")
        return 1
    for n in ("g_db_test", "g_db_test_res", "g_db_rc", "g_db_loads", "g_db_saves", "g_db_bytes"):
        if n not in bench.T:
            print("[FAIL] 固件缺符号 %s —— 烧的是旧固件？" % n)
            return 1

    print("== ① 清理测试数据 → 取基线")
    r = db(9)
    base_nc, base_nt = r[0], r[1]
    print("  基线：联系人 %d 条，待办 %d 条（g_db_rc=%d）" % (base_nc, base_nt, rd1("g_db_rc")))
    if not check(rd1("g_db_rc") == 0, "清理后 g_db_rc==0"):
        return 1
    if base_nc >= 8 or base_nt >= 5:
        print("[SKIP] 卡上数据已满（联系人 %d/待办 %d），无法追加测试条目" % (base_nc, base_nt))
        return 1
    loads0 = rd1("g_db_loads")
    saves0 = rd1("g_db_saves")

    print("== ② 写入：联系人 + 待办 + 勾选 + 聊天")
    r = db(1)
    check(r[0] == base_nc and r[1] == base_nc + 1,
          "追加测试联系人：idx=%d count=%d（期望 %d/%d）" % (r[0], r[1], base_nc, base_nc + 1))
    r = db(2)
    check(r[0] == base_nt and r[1] == base_nt + 1,
          "追加测试任务：idx=%d count=%d（期望 %d/%d）" % (r[0], r[1], base_nt, base_nt + 1))
    r = db(3)
    check(r[0] == 0 and r[1] == 1, "勾选最后一条任务：rc=%d done=%d" % (r[0], r[1]))
    r = db(4)
    check(r[0] == 0, "追加聊天消息：rc=%d" % r[0])

    print("== ③ 丢弃缓存并从卡重载（mode 5）")
    r = db(5)
    print("  res =", r)
    check(r[0] == base_nc + 1 and r[1] == base_nt + 1,
          "重载后条数：联系人 %d / 待办 %d" % (r[0], r[1]))
    check(r[2] == 1 and r[3] == 1, "任务勾选/文本持久化：done=%d is_test=%d" % (r[2], r[3]))
    check(r[4] > 0 and r[5] == 1, "聊天记录读回：bytes=%d contains_P1D=%d" % (r[4], r[5]))
    check(r[6] == 1, "测试联系人存在且号码正确")

    print("== ④ 掉电重启（NRST）后再从卡重载")
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(2.0)
    t0 = time.time()
    while time.time() - t0 < 15:
        try:
            a = rd1("g_loop_count")
            time.sleep(0.4)
            if rd1("g_loop_count") != a and rd1("g_boot_magic") == 0x594D4731:
                break
        except Exception:
            pass
        time.sleep(0.2)
    check(rd1("g_shell_rc") == 0 and rd1("g_fault") == 0,
          "重启后系统正常：shell_rc=%d fault=%d" % (rd1("g_shell_rc"), rd1("g_fault")))
    r = db(5)
    print("  res =", r)
    check(r[0] == base_nc + 1 and r[1] == base_nt + 1 and r[2] == 1 and r[3] == 1
          and r[4] > 0 and r[5] == 1 and r[6] == 1,
          "掉电重启后 7 项数据全部保持（真落盘）")

    print("== ⑤ 清理测试数据并复核")
    r = db(9)
    check(r[0] == base_nc and r[1] == base_nt,
          "清理后恢复基线：联系人 %d / 待办 %d" % (r[0], r[1]))
    r = db(5)
    print("  res =", r)
    check(r[0] == base_nc and r[1] == base_nt, "重载条数等于基线")
    check(r[3] == 0 and r[4] == 0 and r[5] == 0 and r[6] == 0,
          "测试联系人/任务/会话均已删除：is_test=%d chat_bytes=%d has_p1d=%d contact=%d" %
          (r[3], r[4], r[5], r[6]))
    check(rd1("g_db_loads") > loads0 and rd1("g_db_saves") > saves0,
          "持久化计数增长：loads %d→%d saves %d→%d" %
          (loads0, rd1("g_db_loads"), saves0, rd1("g_db_saves")))
    check(rd1("g_fault") == 0 and rd1("g_shell_rc") == 0,
          "全程无故障：fault=%d shell_rc=%d" % (rd1("g_fault"), rd1("g_shell_rc")))

    print()
    if FAILS:
        print("[FAIL] %d 项未通过：" % len(FAILS))
        for f in FAILS:
            print("  - " + f)
        return 1
    print("[PASS] 通讯录/待办/聊天持久化：写入 → 重载 → 掉电重启保持 → 清理，全部通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
