#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""用户数据持久化验收（P1-D + P0 加固，2026-12-18）：通讯录 / 待办 / 聊天记录（TF 卡 /YMGUI/DATA）。

板上没有 PC 读卡器，所以走固件的验收钩子 g_db_test（说明见 src/user_store.h）：
  1 确保测试联系人存在（“测试联系人 / 13900000099”）
  2 追加测试任务“持久化测试任务”
  3 勾选最后一条任务
  4 向会话 13900000099 追加“你好，P1-D 持久化测试”
  5 丢弃内存缓存、强制从卡重载 → 结果填 g_db_test_res[0..7]
  7 追加「事务测试任务」（配合 g_db_inj_stage 注入断电现场）
  8 读回待办状态（含末条是否事务测试任务）
  9 清理测试数据并重载
 10 写坏聊天会话（Load/Append 均拒绝且不覆盖）
 11 清理坏聊天文件
 12 生成半截 TASKS.TXT.TMP 并重载（忽略并清理）
 13 正式转 BAK + 坏 TMP 后重载（从 BAK 恢复）
 14 注入读 I/O 错误：封锁保存（-5，不覆盖）
 15 撤销读错误并重载（恢复基线）

判据（全整数）：
  ① 清理后基线 Nc/Nt 与卡上一致；
  ② 写入测试联系人/任务、勾选、聊天后，mode5 读回：
     Nc+1 / Nt+1 / done=1 / 最后任务是测试任务 / 会话字节>0 / 含 P1-D / 测试联系人号码正确；
  ③ probe-rs reset（掉电重启）后再 mode5：以上 7 项必须仍然成立（真落盘）；
  ④ mode9 清理后恢复基线，且测试联系人/任务/会话均消失；
  ⑤ 追加/追加/对话后 g_db_saves 增长且 g_db_status==0；
  ⑥ 事务阶段注入 stage=1/2/3（TMP 写完 / 已转 BAK / 已替换未删 BAK）后复位，
     新任务必须恢复存在、不封锁、复核通过；
  ⑦ 半截 TMP 被忽略并清理，正式文件不变；
  ⑧ 正式缺失 + 坏 TMP + 有效 BAK → 从 BAK 回滚恢复；
  ⑨ 聊天文件损坏：Load/Append 返回 <0，不重建覆盖；
  ⑩ 读 I/O 错误：显示默认但封锁（-5），撤销后基线未被污染；
  ⑪ g_fault==0、g_shell_rc==0、g_db_loads/g_db_saves 有增长。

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


def s32(v):
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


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


def reset_board():
    """NRST 复位并等待主循环恢复（保留 Flash/TF 卡上的数据，等同掉电重启后的冷态）。"""
    subprocess.run("probe-rs reset %s --chip %s" % (bench.PROBE, bench.CHIP),
                   shell=True, capture_output=True, text=True,
                   encoding="utf-8", errors="ignore")
    time.sleep(2.0)
    t0 = time.time()
    while time.time() - t0 < 15:
        try:
            a = rd1("g_loop_count")
            time.sleep(0.3)
            if rd1("g_loop_count") != a and rd1("g_boot_magic") == 0x594D4731:
                return True
        except Exception:
            pass
        time.sleep(0.2)
    return False


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except Exception:
        pass
    if not ic.health():
        print("[FAIL] 固件没在跑（先 reset）")
        return 1
    need = ("g_db_test", "g_db_test_res", "g_db_rc", "g_db_loads", "g_db_saves",
            "g_db_bytes", "g_db_status", "g_db_gen", "g_db_recover",
            "g_db_inj_stage", "g_db_inj_hit", "g_db_inj_io")
    for n in need:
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
    check(r[7] == 0, "加载状态 OK（g_db_status=%d）" % r[7])

    print("== ④ 掉电重启（NRST）后再从卡重载")
    reset_board()
    check(rd1("g_shell_rc") == 0 and rd1("g_fault") == 0,
          "重启后系统正常：shell_rc=%d fault=%d" % (rd1("g_shell_rc"), rd1("g_fault")))
    r = db(5)
    print("  res =", r)
    check(r[0] == base_nc + 1 and r[1] == base_nt + 1 and r[2] == 1 and r[3] == 1
          and r[4] > 0 and r[5] == 1 and r[6] == 1,
          "掉电重启后 7 项数据全部保持（真落盘）")

    print("== ⑤ 清理测试数据并复核")
    loads0 = rd1("g_db_loads")       # 复位会清计数，所以在本轮启动内取基线
    saves0 = rd1("g_db_saves")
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

    print("== ⑥ 事务阶段注入（v3 双槽：stage=1 半截槽 / 2 完整未校验 / 3 校验后统计前）→ 复位")
    for stage in (1, 2, 3):
        wr1("g_db_inj_hit", 0)
        wr1("g_db_inj_stage", stage)
        r = db(7)
        check(r[0] == 0xFFFFFFFF and rd1("g_db_inj_hit") == stage,
              "stage=%d 注入命中且本次写返回失败：rc=0x%X hit=%d" %
              (stage, r[0], rd1("g_db_inj_hit")))
        if not reset_board():
            fail("stage=%d 复位后主循环未恢复" % stage)
            break
        r = db(8)
        print("  stage=%d 复位后 res=%s" % (stage, r))
        if stage == 1:
            check(r[0] == base_nt and r[2] == 0,
                  "stage=1 半截槽被忽略、旧有效槽保持且不封锁：count=%d blocked=%d" %
                  (r[0], r[2]))
        else:
            check(r[0] == base_nt + 1 and r[2] == 0 and r[3] == 1,
                  "stage=%d 有效新槽被选用、不封锁：count=%d blocked=%d is_tx=%d" %
                  (stage, r[0], r[2], r[3]))
        r = db(9)
        check(r[0] == base_nc and r[1] == base_nt,
              "stage=%d 清理恢复基线：%d/%d" % (stage, r[0], r[1]))

    print("== ⑦ v3 下一代数目标槽损坏被忽略（旧有效槽保持不变）")
    db(5)
    r = db(12)
    print("  res =", r)
    check(r[0] == base_nt and r[1] == 0 and r[2] > 0,
          "旧有效槽保持且不封锁：count=%d blocked=%d gen=%d" % (r[0], r[1], r[2]))
    check(r[3] == 1, "坏目标槽被写入但加载忽略（后续写入覆盖）")

    print("== ⑧ v3 高代槽损坏 → 回退另一有效低代槽")
    r = db(13)
    print("  res =", r)
    check(r[0] == 0 and r[1] == 0 and r[2] > 0, "两代写入成功且损坏后仍可加载 rc=%d/%d/%d" %
          (s32(r[0]), s32(r[1]), s32(r[2])))
    check(r[3] == 1 and r[4] == 0, "回退到低代有效槽（含 v3-tui-1=1，不含损坏的 v3-tui-2）")
    check(r[5] == 1, "R10-04 低代槽恢复标记 US_LVL_DEGRADED=1（%d）" % r[5])

    print("== ⑨ 聊天文件损坏：拒绝读取/追加，不覆盖历史")
    r = db(10)
    print("  res =", r)
    check(s32(r[0]) < 0 and s32(r[1]) == -5 and s32(r[2]) < 0,
          "坏文件 Load=%d Append=%d 再Load=%d（期望 <0 / -5 / <0）" %
          (s32(r[0]), s32(r[1]), s32(r[2])))
    db(11)

    print("== ⑩ 读 I/O 错误：显示默认但封锁，不允许覆盖")
    r = db(14)
    print("  res =", r)
    check(r[0] == 4 and r[1] == 1 and r[2] == 3 and r[3] == 1,
          "读错显示默认且封锁：C=%d/%d T=%d/%d" % (r[0], r[1], r[2], r[3]))
    check(s32(r[4]) == -5 and s32(r[5]) == -5,
          "封锁期间保存/追加均拒绝：save=%d add=%d（期望 -5）" % (s32(r[4]), s32(r[5])))
    r = db(15)
    print("  res =", r)
    check(r[0] == base_nc and r[1] == 0 and r[2] == base_nt and r[3] == 0,
          "撤销错误后恢复基线且未写入非法数据：C=%d/%d T=%d/%d" % (r[0], r[1], r[2], r[3]))

    print("== ⑪ legacy v2 迁移：仅旧格式文件存在 → 读取 → 追加升级为 v3 双槽")
    r = db(39)
    print("  res =", r)
    check(r[0] > 0 and r[1] == 1, "legacy v2 记录可直接读取（字节=%d）" % r[0])
    check(r[2] == 0, "追加写返回成功（rc=%d）" % s32(r[2]))
    check(r[3] > 0 and r[4] == 1 and r[5] == 1, "追加后读取含旧+新内容（legacy + v3）")
    check(r[6] == 1, "新记录已写入 v3 槽 .D0")

    check(rd1("g_fault") == 0 and rd1("g_shell_rc") == 0,
          "收尾无故障：fault=%d shell_rc=%d" % (rd1("g_fault"), rd1("g_shell_rc")))

    print()
    if FAILS:
        print("[FAIL] %d 项未通过：" % len(FAILS))
        for f in FAILS:
            print("  - " + f)
        return 1
    print("[PASS] 用户数据：正常读写 + v3 双槽/阶段注入 + 损坏回退 + legacy 迁移 + 坏文件/IO 错误防覆盖，全部通过。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
