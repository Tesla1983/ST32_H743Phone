/*
 * 上行链路串口层 —— ESP32 → STM32H743（**帧与日志分口**）
 * ============================================================================
 *
 * ---------------------------------------------------------------------------
 * 为什么重写这一层（2026-10-09，板上实证，不是推测）
 * ---------------------------------------------------------------------------
 * 现象：STM32 侧收到的"帧"其实是从 ESP32 的 console 日志行里抠出来的。
 *   板上 g_uart_line 的原文长这样（PC7 上真实收到的字节）：
 *     I (62151214) uplink: → STM32  时间 2026-10-09 16:03:02 | $DT,1791532982,...*24
 *   而且采样 16 行里出现过**完全不含 '$'** 的纯日志行：
 *     I (62165694) wifi_sta: [状态] 已连接 ssid=... rssi=-78 dBm 堆=... 栈余量 ...
 *
 * 判定：STM32 的 PC7 收到的是 ESP32 **console（UART0 TX = GPIO1）** 的输出，
 *   不是 UART2（GPIO17）的帧流。之所以"时间还能用"，是因为 uplink 业务日志
 *   把整帧文本打印了出来（ESP_LOGI("... | %s", frame)），STM32 侧的解析器
 *   恰好写了"取最后一个 '$'"的兜底，于是从日志行里把帧抠了出来。
 *   这是**靠巧合工作**：一旦日志级别被调低，时间立刻断流。
 *
 * 修法（两层，缺一不可）：
 *   1. **日志不再打印整帧**（time_weather.c），日志文本里不允许出现 '$'；
 *   2. **帧与日志走两个不同 UART**，并且用 esp_log_set_vprintf() 把日志
 *      **硬性重定向**到日志口 —— 不依赖 menuconfig 里 console 的配置，
 *      这样无论谁改了 console 口，帧口上都只会吐帧。
 *
 * ---------------------------------------------------------------------------
 * 端口分配（Kconfig 可切换，不必改代码）
 * ---------------------------------------------------------------------------
 *   帧口   CONFIG_UPLINK_FRAME_PORT  默认 **UART0 / GPIO1(TX) GPIO3(RX)**
 *                                    —— 因为实测 STM32 的 PC7 现在就接在
 *                                       开发板上标 "TX" 的这只脚上，
 *                                       选它 = 不用改线就能立刻干净。
 *   日志口 CONFIG_UPLINK_LOG_DEST    默认 "帧口之外的另一个口"（= UART2）
 *
 *   UART0 = GPIO1(TX)/GPIO3(RX)    开发板上标 TX/RX，接 CH340（COM10）
 *   UART2 = GPIO17(TX)/GPIO16(RX)  HARDWARE-UPLINK-STM32H7.md 原方案
 *
 *   以后若把 STM32 的线改到 GPIO17：把帧口改成 UART2、日志口改成 UART0 即可，
 *   代码一行都不用动。
 *
 * 为什么不用 UART1：默认脚 GPIO9/GPIO10 落在 GPIO6–11 的 flash 占用区，用不了。
 *
 * ---------------------------------------------------------------------------
 * 帧口的字节纪律
 * ---------------------------------------------------------------------------
 *   帧口上**只允许出现** `$<TYPE>,...*<HH>\r\n` 这一种行。
 *   为兜住"上电瞬间线上残留的半个日志行"，每帧前面补一个 `\r\n`
 *   （CONFIG_UPLINK_FRAME_LEADING_CRLF，默认开）—— 保证帧永远从行首开始，
 *   绝不和上一行的残留内容拼成一行。
 *   ⚠ 唯一例外：ESP32 上电时 ROM bootloader 会在 GPIO1 上吐 74880 波特乱码，
 *     这段无法用软件关掉。STM32 侧有 XOR 校验，会当坏帧丢弃，不影响业务。
 * ============================================================================
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "driver/uart.h"

/* 初始化两个 UART 并把日志重定向到日志口。在 app_main 里**最早**调用一次。
 * 幂等：重复调用不会重复 install。 */
void uplink_uart_init(void);

/* 帧口（ESP32 → STM32 的方向）。命令通道要用它发响应。 */
uart_port_t uplink_frame_port(void);

/*
 * 命令口（STM32 → ESP32 的方向，收 $? 命令）。
 * 返回 <0 表示命令通道被关掉（CONFIG_UPLINK_CMD_PORT_NONE）。
 *
 * ⚠ 默认取「帧口之外的另一个口」，不是帧口本身：
 *   帧口若是 UART0，它的 RX(GPIO3) 还被板载 CH340 的 TX 驱动着，
 *   STM32 的 TX 再接上去就是两个推挽驱动同一条线（直通电流 + 双方收不到正确电平）。
 *   GPIO16/17 是纯 GPIO，没有任何别的器件驱动，安全。
 */
uart_port_t uplink_cmd_port(void);

/* 送出一帧（应由 frame_build() 组好，以 \r\n 结尾）。返回实际写出字节数。 */
int uplink_uart_send(const char *frame);

/*
 * 统一写出入口：**两种传输层只在这一处切换**。
 *   g_xport_spi 为真 → 写进 SPI 出站队列（spi_link_send_bytes）；
 *   否则 → 写帧口 UART（uart_write_bytes）。
 * uplink_uart_send 与 $!BD 裸负载都经它，升级到 SPI 时不用到处改。
 */
int uplink_frame_write(const void *data, size_t len);

/* 切换业务传输层：on=1 时帧与响应改走 SPI（替代 UART 帧口）。
 * 由 wifi_sta.c 在 spi_link_start 成功后调用。 */
void uplink_xport_set_spi(int on);

/*
 * 回环自检：在**帧口**上发一帧并尝试收回同一帧。
 *
 * 用法与判据：
 *   - 需要把帧口的 TX/RX 两脚短接才会成功（UART0 = GPIO1/GPIO3，
 *     UART2 = GPIO17/GPIO16；同芯片、同电源、3.3 V 逻辑、无灌电流风险）。
 *   - 成功 → 证明该口的外设配置、引脚映射、波特率三者都对。
 *   - 超时失败 → **不代表** UART 有问题，通常只是没短接。
 * ⚠ 默认关闭（CONFIG_UPLINK_LOOPBACK_SELFCHECK=n）：自检帧 $LB 会被 STM32
 *   收下但不认识（计入 g_net_bad_pkts），平时没必要污染业务链路。
 */
bool uplink_uart_loopback_check(void);
