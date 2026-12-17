#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""链路健康回归（v1.3）：协议版本协商 / 同序号去重 / SPI 失联降级 UART8 回退 / 自动恢复。

用法：
    python tools/link_health_check.py          # 需要 102 板已烧 P0-3 固件 + ESP32 在线
    python tools/link_health_check.py --no-failover   # 只验版本 + 去重（不动链路）

判据（全部硬性 PASS）：
  V1  g_net_proto_major==1 / minor>=3 / g_net_proto_bad==0 / g_cmd_seq_en==1
  V2  g_net_proto_caps 含 bit0+bit1 (=3)；g_spi_healthy==1 且 alive 位在涨
  D1  新 PING 使 g_net_esp_uptime_ms 变化；随后 g_cmd_dup_req=1 重发同 seq：
      g_cmd_rx 增长（重放响应）而 g_net_esp_uptime_ms 不变（未重复执行）
  F1  g_spi_sim_dead=1 → g_spi_healthy==0、g_spi_degrade_n+1、SPI 事务停
  F2  降级期 $?PING/$?RD 经 UART8 成功（g_cmd_rx / g_net_rd_pkts 增长且 uart_rx_bytes 增长）
  F3  g_spi_sim_dead=0 → g_spi_healthy==1、g_spi_recover_n+1，命令回到 SPI（spi_rx_bytes 增长）
  H   g_fault==0、g_shell_rc==0
"""
import sys
import time

sys.path.insert(0, "tools")
import bench


def rd1(n):
    return bench.rd(n, 1)[0]


def wr1(n, v):
    bench.wr(n, [v & 0xFFFFFFFF])


def main():
    args = sys.argv[1:]
    no_failover = "--no-failover" in args
    fails = []
    warns = []

    def chk(name, ok, detail=""):
        print("  [%s] %s%s" % ("PASS" if ok else "FAIL", name,
                               (" (%s)" % detail) if detail else ""), flush=True)
        if not ok:
            fails.append(name)

    print("== V 协议版本与存活位 ==", flush=True)
    major = rd1("g_net_proto_major")
    minor = rd1("g_net_proto_minor")
    caps = rd1("g_net_proto_caps")
    bad = rd1("g_net_proto_bad")
    seq_en = rd1("g_cmd_seq_en")
    healthy = rd1("g_spi_healthy")
    alive0 = rd1("g_spi_alive_tx_n")
    time.sleep(0.3)
    alive1 = rd1("g_spi_alive_tx_n")
    print("  proto=%d.%d caps=%d bad=%d seq_en=%d healthy=%d alive %d->%d" % (
        major, minor, caps, bad, seq_en, healthy, alive0, alive1), flush=True)
    chk("V1 协议版本 v1.3 协商", major == 1 and minor >= 3 and bad == 0 and seq_en == 1)
    chk("V2 caps=3 且 SPI 存活位在涨", (caps & 3) == 3 and healthy == 1 and alive1 > alive0)

    print("== D 同序号重发去重 ==", flush=True)
    t_before = rd1("g_net_esp_uptime_ms")
    wr1("g_cmd_req", 1)                          # 新 PING（新 seq）
    time.sleep(0.9)
    t0 = rd1("g_net_esp_uptime_ms")
    if t0 == t_before:
        time.sleep(0.6)
        t0 = rd1("g_net_esp_uptime_ms")
    rx0 = rd1("g_cmd_rx")
    time.sleep(0.25)
    wr1("g_cmd_dup_req", 1)                      # 复用上一 seq 重发 PING
    time.sleep(0.9)
    rx1 = rd1("g_cmd_rx")
    t1 = rd1("g_net_esp_uptime_ms")
    print("  fresh ping: uptime %d->%d ; dup: rx %d->%d uptime %d->%d" % (
        t_before, t0, rx0, rx1, t0, t1), flush=True)
    chk("D1 新 PING 更新 uptime", t0 != t_before)
    chk("D1 同 seq 重发只重放响应不重执行", rx1 > rx0 and t1 == t0)

    if not no_failover:
        print("== F SPI 失联降级 → UART8 回退 → 恢复 ==", flush=True)
        deg0 = rd1("g_spi_degrade_n")
        rec0 = rd1("g_spi_recover_n")
        wr1("g_spi_sim_dead", 1)
        time.sleep(0.4)
        chk("F1 立即降级", rd1("g_spi_healthy") == 0 and rd1("g_spi_degrade_n") == deg0 + 1)
        time.sleep(1.4)                          # 等 ESP32 SPI 静默 >1s 切回 UART0
        spi_tx0 = rd1("g_spi_tx_n")
        uart0 = rd1("g_uart_rx_bytes")
        rx0 = rd1("g_cmd_rx")
        wr1("g_cmd_req", 1)                      # PING via UART8
        time.sleep(0.9)
        rx1 = rd1("g_cmd_rx")
        if rx1 <= rx0:
            time.sleep(0.8)                      # 单次窗口边缘：再等一轮
            rx1 = rd1("g_cmd_rx")
        uart1 = rd1("g_uart_rx_bytes")
        spi_tx1 = rd1("g_spi_tx_n")
        print("  fallback: uart_rx %d->%d cmd_rx %d->%d spi_tx %d->%d" % (
            uart0, uart1, rx0, rx1, spi_tx0, spi_tx1), flush=True)
        chk("F2 降级期命令经 UART8 往返", rx1 > rx0 and uart1 > uart0 and spi_tx1 == spi_tx0)
        rd0 = rd1("g_net_rd_pkts")
        wr1("g_cmd_req", 6)                      # $?RD via UART8 → 推 $RD
        time.sleep(0.9)
        chk("F2 降级期 $RD 经 UART8 到达", rd1("g_net_rd_pkts") > rd0)

        wr1("g_spi_sim_dead", 0)
        time.sleep(1.6)                          # 3 笔 alive 探测 + 余量
        ok_rec = (rd1("g_spi_healthy") == 1 and rd1("g_spi_recover_n") == rec0 + 1)
        chk("F3 自动恢复 healthy=1 + recover_n+1", ok_rec,
            "healthy=%d recover=%d" % (rd1("g_spi_healthy"), rd1("g_spi_recover_n")))
        rd0 = rd1("g_net_rd_pkts")
        spi_rx0 = rd1("g_spi_rx_bytes")
        wr1("g_cmd_req", 6)                      # $?RD 回到 SPI
        time.sleep(0.9)
        chk("F3 恢复后命令回到 SPI", rd1("g_net_rd_pkts") > rd0 and rd1("g_spi_rx_bytes") > spi_rx0)

    fault = rd1("g_fault")
    shell = rd1("g_shell_rc")
    chk("H g_fault=0 g_shell_rc=0", fault == 0 and shell == 0, "fault=%d shell=%d" % (fault, shell))

    print("== 结果：%s（%d 失败）==" % ("PASS" if not fails else "FAIL", len(fails)), flush=True)
    for w in warns:
        print("  [WARN] " + w, flush=True)
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
