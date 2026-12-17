#ifndef SPI_LINK_H
#define SPI_LINK_H

/* ===========================================================================
 * VSPI（SPI3_HOST）**从机** —— 配合 STM32H743 的 SPI1 主做**业务链路**
 *
 * 2026-10-10 由「自检通道」升级为**真正替换 UART 帧口的上行链路**：
 * 上行帧（$DT/$WD/$WF/$WX/$!RS/$!BD）经 spi_link_send_bytes() 入出站队列，
 * 由主机轮询取走；主机下发的命令字节（事务里 master TX 槽）经 uplink_cmd_feed_bytes()
 * 喂进命令解析层（与 UART 命令口共用）。
 *
 * 接线（与 STM32 侧 src/spi_link.h 逐脚对应，两侧必须逐脚对上）
 * ---------------------------------------------------------------------------
 *   ESP32 经典款（从 / VSPI=SPI3_HOST）   STM32H743（主 / SPI1）
 *   GPIO18  SCK                    <--   PA5
 *   GPIO23  MOSI                   <--   PA7
 *   GPIO19  MISO                   -->   PB4
 *   GPIO4   CS                     <--   PC5
 *   GPIO21  ready（出站队列非空）     -->   PC0
 *
 * ⚠ CS 用 GPIO4 而不是 VSPI 默认的 GPIO5：GPIO5 是 ESP32 经典款的 strapping 脚
 *   （影响 VDDSDIO 电压档），上电时不能被外部拉高；GPIO4 是纯 GPIO。
 *
 * ⚠ **必须用 DMA**（SPI_DMA_CH_AUTO + WORD_ALIGNED_ATTR 缓冲）：实测 SPI_DMA_DISABLED
 *   时从机收不到 MOSI —— 与"线没接"表现完全相同，别先怪线。
 *
 * 事务协议（与 STM32 侧一致，64 字节全双工）
 * ---------------------------------------------------------------------------
 *   Master TX（STM32 → ESP32）：
 *     [0]    op: 0x00 = 无命令 / 0x01 = 有命令字节
 *     [1..2] cmd_len（LE）：命令字节数，位于 [3 ..]
 *     [3 ..] 命令字节（$?... 命令行片段，可能跨多个事务）
 *   Slave  TX（ESP32 → STM32）：
 *     [0]    status: bit0 = 有数据
 *     [1..2] data_len（LE）：有效数据字节数，位于 [3 ..]
 *     [3 ..] 数据字节（$DT/$WD/... 片段）
 *     [rest] 0xFF 填充（data_len 权威）
 *
 *   ⚠ 流水线延迟：从机在事务 T 里回的是 **T-1 结束时**出站队列的状态；
 *     主机的命令字节在 T 里被收到，T 结束后才处理。天然收敛，主循环高频轮询即可。
 *
 * ⚠⚠ 事务完整性（2026-10-10 修，改这块前必读）
 * ---------------------------------------------------------------------------
 *   ESP32 从机在 DMA 模式下 `trans_len`（= 硬件 RCV_BITLEN，实收 bit 数）
 *   **偶尔小于主机声明的 512**，IDF 随之告警
 *     "Use DMA but real trans_len is not 4 bytes aligned, slave may loss data"。
 *   实测形态：多数是 trans_len == 0（主机拉了 CS 却没出时钟），
 *   少量是"非 0 但尾部丢位"。两种都会让 rx 尾部保留事务前的 memset(0) 值
 *   ⇒ 若照 cmdlen 整包喂，命令帧尾部会变成 0x00 ⇒ XOR 校验尾丢失 ⇒ 静默丢弃。
 *   已在 slave 侧定两条规矩（见 spi_link.c）：
 *     ① **预排队 2 笔**（SLAVE_PRIME），消掉"取结果→再排队"之间的空窗；
 *     ② 喂命令的判据是 **`trans_len >= (3 + cmdlen) * 8`**（命令区完整即喂），
 *        不再要求整笔 512 bit —— SPI 收到的 bit 一定从头连续，尾部填充丢了无害。
 *   主机侧配套：命令是一次性的（开关），丢了不会自己回来，所以
 *   STM32 的 `src/uart_link.c` 有 `RADIO_RETRY` 按 $RD 回流状态重发兜底。
 * =========================================================================== */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* 初始化 VSPI 从机并起后台任务。重复调用无副作用。 */
esp_err_t spi_link_start(void);

/* 把一个字节流入出站队列（帧口 / 响应原本要 uart_write_bytes 的地方改调它）。
 * 返回 ESP_OK。队列满时静默丢弃（容量 4096，应极少发生）。 */
esp_err_t spi_link_send_bytes(const uint8_t *data, size_t len);

/* 是否用 SPI 承载业务（替代 UART 帧口）。spi_link_start 之后由 wifi_sta.c 置 true。 */
extern bool g_xport_spi;

#endif /* SPI_LINK_H */
