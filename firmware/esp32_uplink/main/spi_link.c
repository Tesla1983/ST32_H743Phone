/* ===========================================================================
 * VSPI（SPI3_HOST）从机 —— STM32 SPI1 主的业务应答端
 * 接线 / 协议 / "为什么回的是上一次" 见 spi_link.h 顶部长注释。
 *
 * 每个事务（主机轮询发起）：把出站队列前段装进 tx[3..] 回报 data_len，
 * 把主机 master TX 槽里的命令字节（$?... 片段）喂进 uplink_cmd_feed_bytes()。
 *
 * ⚠ 依据 ESP-IDF **v6.1** 官方头文件（不是网上老例程）：
 *   components/esp_driver_spi/include/driver/spi_slave.h
 *   spi_slave_initialize / spi_slave_queue_trans / spi_slave_get_trans_result
 * =========================================================================== */

#include "spi_link.h"

#include <string.h>
#include <stdint.h>
#include <stdio.h>          /* snprintf：诊断打印命令事务的 rx hex */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/portmacro.h"
#include "driver/gpio.h"
#include "driver/spi_slave.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "uplink_cmd.h"     /* uplink_cmd_feed_bytes() */
#include "uplink_uart.h"    /* uplink_xport_set_spi()：主机静默时帧输出切回 UART0 */
#include "bt_file.h"        /* bt_file_is_open()：文件会话期间把汇总日志打密一点 */

static const char *TAG = "spi_link";

/* ---- 引脚（与 STM32 侧逐脚对应）---- */
#define SLAVE_SCK_GPIO    18
#define SLAVE_MOSI_GPIO   23
#define SLAVE_MISO_GPIO   19
#define SLAVE_CS_GPIO     4      /* 不用 VSPI 默认 GPIO5：strapping 脚 */
#define SLAVE_READY_GPIO  21     /* 出站队列非空 → 拉高，提示主机来读 */

#define SLAVE_HOST        SPI3_HOST   /* = VSPI_HOST（v6 宏别名） */
#define XFER_BYTES        64u

/* 出站环形队列：上行帧（$DT/$WD/$WF/$WX/$!RS/$!BD）先入这里，等主机来读。
 * 容量 4096：覆盖 $!BD 的 2048 裸负载 + 头帧 + 若干推送帧的余量。
 * ⚠ 双核 ESP32 上 uplink_task 与 cmd_task 会**并发**写 head，slave task 读 tail，
 *   所以 push/pop 都包在临界区里（环形缓冲本身不自带锁）。 */
#define TX_RING_CAP       4096u
#define TX_RING_MASK      (TX_RING_CAP - 1u)
static uint8_t    s_tx_ring[TX_RING_CAP];
static uint32_t   s_tx_head;          /* 写（spi_link_send_bytes） */
static uint32_t   s_tx_tail;          /* 读（slave task） */
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;

bool g_xport_spi = false;

/* 诊断：被截断（trans_len != 512）而被丢弃的事务笔数。
 * 非 0 说明物理层还在丢位（见 slave task 里"完整性判定"那段注释）。 */
volatile uint32_t g_spi_bad_trans = 0;

/* 整段拷进环（临界区**按段**加，不再逐字节）。
 *
 * ⚠⚠ 为什么必须批量（2026-10-10 定位的 burst 丢字节根因之二）：
 *   旧写法是**每字节**一次 portENTER_CRITICAL/portEXIT_CRITICAL。一次 $!BD
 *   负载 2048 字节（+ 头帧）就是 2000 多对自旋锁进出，实测要几百 µs 到 1 ms。
 *   而本函数是在 **SPI 从机任务的热路径里**被调用的（命令在从机任务里就地解析，
 *   见 uplink_cmd.c 的 cmd_feed），这段时间从机根本来不及给下一笔事务排队 ⇒
 *   主机连发（g_spi_burst>1）时那几笔事务落空、MISO 字节丢失。
 *   ⇒ 改成"整段算好可写长度、临界区只进出最多两次（环尾 + 回卷）"。
 *   语义与原实现完全一致：仍然是截断式写入（环满就丢弃剩下的）。
 */
esp_err_t spi_link_send_bytes(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return ESP_OK;
    }

    size_t off = 0;
    while (off < len) {
        uint32_t wrote = 0;

        portENTER_CRITICAL(&s_ring_mux);
        uint32_t head = s_tx_head;
        uint32_t tail = s_tx_tail;
        uint32_t free_n = TX_RING_CAP - 1u - ((head - tail) & TX_RING_MASK);
        size_t   room   = (len - off < free_n) ? (len - off) : free_n;
        /* 到环尾为止能连续写的长度（回卷留到下一轮，避免两次拷贝挤在一个临界区里判断） */
        size_t   till   = TX_RING_CAP - head;
        size_t   k      = (room < till) ? room : till;
        if (k > 0u) {
            memcpy(&s_tx_ring[head], data + off, k);
            s_tx_head = (head + k) & TX_RING_MASK;
            wrote = (uint32_t)k;
        }
        portEXIT_CRITICAL(&s_ring_mux);

        if (wrote == 0u) {
            break;                      /* 环满：静默丢弃（应极少发生） */
        }
        off += wrote;
    }
    return ESP_OK;
}

/* 预排队笔数：让 SPI 从机硬件**始终有 ≥1 笔待处理的事务**。
 *
 * ⚠ 为什么必须预排队（2026-10-10 定位的丢帧根因之一）：
 *   原来的写法是"排一笔 → 等结果 → 处理 → 再排下一笔"，中间那一小段
 *   （尤其处理里若掺了 ESP_LOGI 走 UART 打印）从机是**没有排队事务**的状态；
 *   而主机的 5 ms 轮询不看从机状态照发 ⇒ 那一拍的事务被截断（trans_len 不是 512，
 *   尾部字节丢失并保持 memset 的 0x00）⇒ 命令帧损坏后被静默丢弃。
 *   ⇒ 预排多笔：处理第 1 笔的结果时其它笔已经在硬件里等主机，
 *     处理完立刻补排，任何时刻都不会出现"空窗"。
 *
 * ⚠⚠ 为什么从 2 加到 4（2026-10-10 第三轮：批量文件传输时 burst 提速档丢字节）：
 *   预排 2 笔 = 只有 **1 笔**的冗余。主机 g_spi_burst=8 时一笔事务只占 ~0.34 ms，
 *   也就是说从机任务必须在 ~0.34 ms 内完成"取结果 → 处理 → 重新排队"，
 *   否则队列被掏空、ISR 不再给硬件装配下一笔（见 ESP-IDF spi_slave.c 的
 *   spi_intr：`xQueueReceiveFromISR(trans_queue)` 取不到就 cur_trans=NULL、
 *   连 CS 都不恢复）⇒ 那一拍主机读到的是垃圾、61 字节凭空丢失。
 *   而处理里只要掺进一条阻塞的 ESP_LOGI（921600 下几十~上百 µs）或一次
 *   几毫秒的批量搬运，0.34 ms 的余量立刻不够。
 *   ⇒ 4 笔 = **3 笔冗余 ≈ 1 ms**，把"偶发调度抖动/单条日志"吸收掉。
 *   ⚠ 必须同步把 `slv.queue_size` 提到 > SLAVE_PRIME，否则 queue_trans 会阻塞。
 *
 * ⚠⚠⚠ 2026-10-10 第四轮的结论（**比笔数重要得多**）：
 *   单纯加大 SLAVE_PRIME **治不了本** —— 深度不是"排了多少"决定，而是
 *   "任务补得多快"决定。真正的病根是 spi_slave_task 里
 *   **先解析命令、后补排硬件**（解析要毫秒级），硬件在那期间裸露，
 *   主机接连发来的事务连中断都不产生 ⇒ 对从机完全不可见。
 *   已把"拷贝 + 补排"提前到解析之前（见该函数内的"顺序铁律"注释）。
 *   ⚠ 深度也不是越大越好：`slave_fill_queue` 是在**排队那一刻**就把出站环拷进
 *     s_txb[k] 的（data_len 随之冻结），队越深、响应越"滞后"。既然补排已经
 *     提前到 memcpy 之后（几十 µs 级），4 笔（3 笔冗余）足够吸收调度抖动，
 *     保持原值不动。 */
#define SLAVE_PRIME      4u

/* ⚠ 开 DMA 后 rx/tx 缓冲必须 4 字节对齐（每行 64 B，天然满足行间对齐） */
WORD_ALIGNED_ATTR static uint8_t s_txb[SLAVE_PRIME][XFER_BYTES];
WORD_ALIGNED_ATTR static uint8_t s_rxb[SLAVE_PRIME][XFER_BYTES];
static spi_slave_transaction_t    s_trans[SLAVE_PRIME];

/* 把出站环前段装进第 k 槽并排队。
 * head 可能被 uplink_task / cmd_task 并发改写（双核），取数包在临界区里。 */
static esp_err_t slave_fill_queue(uint32_t k)
{
    uint8_t *tx = s_txb[k];
    uint32_t n;

    portENTER_CRITICAL(&s_ring_mux);
    uint32_t avail = (s_tx_head - s_tx_tail) & TX_RING_MASK;
    n = (avail > (XFER_BYTES - 3u)) ? (XFER_BYTES - 3u) : avail;
    for (uint32_t i = 0; i < n; i++) {
        tx[3u + i] = s_tx_ring[s_tx_tail];
        s_tx_tail = (s_tx_tail + 1u) & TX_RING_MASK;
    }
    portEXIT_CRITICAL(&s_ring_mux);

    /* 其余填 0xFF（data_len 权威，忽略填充）；头部标 data_len */
    for (uint32_t i = 3u + n; i < XFER_BYTES; i++) {
        tx[i] = 0xFFu;
    }
    /* v1.3：status bit1 恒 1 = 从机固件在线（主机据此判链路存活；bit0 = 有数据） */
    tx[0] = 0x02u | ((n > 0u) ? 0x01u : 0x00u);
    tx[1] = (uint8_t)(n & 0xFFu);
    tx[2] = (uint8_t)((n >> 8) & 0xFFu);

    memset(s_rxb[k], 0, XFER_BYTES);
    memset(&s_trans[k], 0, sizeof(s_trans[k]));
    s_trans[k].length    = XFER_BYTES * 8;   /* ⚠ 单位 bit；64B=512bit，%32==0 */
    s_trans[k].tx_buffer = s_txb[k];
    s_trans[k].rx_buffer = s_rxb[k];

    return spi_slave_queue_trans(SLAVE_HOST, &s_trans[k], portMAX_DELAY);
}

static void spi_slave_task(void *arg)
{
    uint32_t s_rx_n      = 0;
    uint32_t s_bad_cmd   = 0;      /* 命令区被截断而丢弃的命令笔数（要靠重试补） */
    uint32_t s_bad_zero  = 0;      /* trans_len == 0 的"空事务"（CS 动了没出时钟） */
    uint32_t s_bad_part  = 0;      /* 尾部截断但无待喂命令（无害，仅记账） */
    uint32_t s_qfail     = 0;      /* ⚠ slave_fill_queue 失败次数：失败 = 该槽位永久丢失，
                                    *   预排队会一路空下去（2026-10-10 第三轮的怀疑对象，
                                    *   单独计数才能证伪/证实） */
    uint32_t s_cmd_n     = 0;      /* 真正喂进解析层的命令笔数（判"GET 到底有没有到"） */

    ESP_LOGI(TAG, "slave task start: SCK=%d MOSI=%d MISO=%d CS=%d READY=%d",
             SLAVE_SCK_GPIO, SLAVE_MOSI_GPIO, SLAVE_MISO_GPIO,
             SLAVE_CS_GPIO, SLAVE_READY_GPIO);

    /* 先排满 SLAVE_PRIME 笔，让硬件一开始就有货 */
    for (uint32_t k = 0; k < SLAVE_PRIME; k++) {
        esp_err_t qr = slave_fill_queue(k);
        if (qr != ESP_OK) {
            s_qfail++;
            ESP_LOGE(TAG, "初始 queue_trans(%u) failed: %s", (unsigned)k,
                     esp_err_to_name(qr));
        }
    }

    int64_t last_rx_us = esp_timer_get_time();

    while (1) {
        spi_slave_transaction_t *out = NULL;
        /* 事务由主机发起（拉低 CS 出时钟）。超时 100 ms 用于检测主机是否已切走：
         * STM32 降级回 UART8 后不再发 SPI 事务 ⇒ 帧输出必须切回 UART0（GPIO1）回退口，
         * 否则帧仍在 SPI 出站环里堆积、UART 回退收不到任何响应。 */
        esp_err_t r = spi_slave_get_trans_result(SLAVE_HOST, &out, pdMS_TO_TICKS(100));
        if (r == ESP_ERR_TIMEOUT) {
            if (g_xport_spi && (esp_timer_get_time() - last_rx_us) > 1000000) {
                uplink_xport_set_spi(0);
                ESP_LOGI(TAG, "SPI 主机静默 >1s → 帧输出切回 UART0 回退");
            }
            continue;
        }
        if (r != ESP_OK) {
            ESP_LOGE(TAG, "get_trans_result failed: %s", esp_err_to_name(r));
            continue;
        }
        last_rx_us = esp_timer_get_time();
        if (!g_xport_spi) {
            uplink_xport_set_spi(1);
            ESP_LOGI(TAG, "SPI 主机恢复活动 → 帧输出切回 SPI");
        }

        /* 指回我们自己的槽位（IDF 原样返回放入的指针）。
         * ⚠ SLAVE_PRIME 改大后这里必须按数组长度**通用**查找，不能再写死 0/1。 */
        uint32_t k = 0u;
        for (uint32_t i = 0; i < SLAVE_PRIME; i++) {
            if (out == &s_trans[i]) { k = i; break; }
        }

        /* ⚠⚠⚠ 顺序铁律（2026-10-10 第四轮，本文件最贵的一条教训）：
         *   **"拷出收到的字节 → 立刻补排硬件" 必须排在 "解析命令" 之前。**
         *
         *   ESP32(经典) 从机的有效事务深度**不由 queue_size 决定**，而是由
         *   "每完成一笔、任务补排一笔"维持的：IDF 的 ISR 只能在 trans_queue
         *   非空时才给硬件装配下一笔，一旦掏空就 cur_trans=NULL —— 此后主机
         *   那一笔事务**连中断都不会产生**，对从机**完全不可见**
         *   （`s_rx_n` 不涨、`空事务` 也不涨，什么都不留）。
         *
         *   而解析一条 `$?BTF,GET,<seq>` 要读文件块 + 往 16 KB 出站环里灌 2 KB，
         *   是**毫秒级**的。原顺序（先解析、后补排）让硬件在整个解析期间裸露；
         *   批量传输时主机正连着发事务 ⇒ 约 1/3 的 GET 就这么凭空消失，
         *   主机侧表现为"GET 无应答、白等 2 s 再重发"（32 次空等 ≈ 64 s，
         *   这正是 100 KB 文件要跑 44~100 s 的真因）。
         *
         *   ⇒ 先 memcpy 到栈上（64 字节，<1 µs），把硬件裸露窗口压到最短，
         *     再从容解析这份副本。
         *
         * ⚠⚠⚠ **`trans_len` 必须在补排之前读出来**（2026-10-10 第四轮踩的坑，
         *   板上一跑就是"8192 笔事务全是空事务、收下命令 0"）：
         *   `out` 就是 `&s_trans[k]`，而 `slave_fill_queue(k)` 开头就
         *   `memset(&s_trans[k], 0, sizeof(s_trans[k]))` —— 补排之后 `out->trans_len`
         *   已经被清零。先补排、后读，等于**把每一笔都当成 0 bit 的空事务**。 */
        uint32_t rcv_bits = out->trans_len;      /* ← 必须在 slave_fill_queue 之前！ */
        uint8_t  rx_copy[XFER_BYTES];
        memcpy(rx_copy, s_rxb[k], XFER_BYTES);
        {
            esp_err_t qr = slave_fill_queue(k);
            if (qr != ESP_OK) {
                s_qfail++;
                if (s_qfail <= 4u) {
                    ESP_LOGE(TAG, "queue_trans(%u) 失败 #%lu: %s（该槽位丢失，预排队变浅）",
                             (unsigned)k, (unsigned long)s_qfail, esp_err_to_name(qr));
                }
            }
        }
        const uint8_t *rx = rx_copy;

        /* ---- 事务完整性判定：**按"命令区是否完整到达"判，不要求整笔 512 bit** ----
         *
         * ⚠⚠ 本链路最关键的一段（2026-10-10 实测定位）：
         *   ESP32 从机在 DMA 模式下的 `trans_len`（= 硬件 RCV_BITLEN，实际收到的
         *   bit 数）**偶尔小于主机声明的 512**，IDF 随之告警
         *     "Use DMA but real trans_len is not 4 bytes aligned, slave may loss data"
         *   实测形态有两种：
         *     · trans_len == 0    —— 主机拉了 CS 却没出时钟（空事务）；
         *     · 0 < trans_len < 512，且往往不是 32 的整数倍 —— 尾部若干 bit 丢了。
         *   丢的是**尾部**，而 `rx` 在事务前被 memset 成 0 ⇒ 那几位读出来是 0x00。
         *   曾经的 bug 现象：`$?RADIO,BT,ON*79\r\n` 前 14 字节收到了，后 5 字节
         *   （`*79\r\n`）变成 5 个 0x00，却仍按 cmdlen=18 整包喂进解析层
         *   ⇒ XOR 校验尾丢失 ⇒ 对端**静默丢弃**整条命令（"拨了开关没反应"）。
         *
         * ⇒ 正确判据：**命令区（3 字节头 + cmdlen 字节）整段收满就喂**；
         *   只丢尾部填充不影响命令。命令区本身被截断则整包丢弃，
         *   让主机侧的命令重试（src/uart_link.c 的 RADIO_RETRY）再发一遍。
         *   SPI 是移位寄存器，收到的 bit 一定是**从头开始连续**的，
         *   所以只要 trans_len >= 命令区所需 bit 数，前面这些字节就是可靠的。 */
        uint32_t cmdlen   = 0;
        int      has_cmd  = (rcv_bits >= 24u) && (rx[0] == 0x01u);

        if (has_cmd) {
            cmdlen = (uint32_t)(rx[1] | (rx[2] << 8));
        }

        if (has_cmd && cmdlen > 0u && cmdlen <= (XFER_BYTES - 3u)) {
            uint32_t need_bits = (3u + cmdlen) * 8u;
            if (rcv_bits >= need_bits) {
                s_cmd_n++;
                uplink_cmd_feed_bytes(rx + 3u, cmdlen);
            } else {
                s_bad_cmd++;                 /* 命令区被截断：丢弃，等主机重试 */
            }
        } else if (rcv_bits == 0u) {
            s_bad_zero++;                    /* 空事务：CS 动了但没出时钟 */
        } else if (rcv_bits != (XFER_BYTES * 8u)) {
            s_bad_part++;                    /* 尾部截断但没有待喂命令：无害，记账 */
        }
        g_spi_bad_trans = s_bad_cmd + s_bad_zero + s_bad_part;

        /* ready 反映"还有没有数据没被读走"，提示主机可来读（主机也会周期轮询） */
        gpio_set_level(SLAVE_READY_GPIO,
                       ((s_tx_head - s_tx_tail) & TX_RING_MASK) > 0u ? 1 : 0);

        /* ⚠ 补排已经**挪到本循环开头**（拷贝完立刻补，见上面的"顺序铁律"），
         *   这里不要再补一次 —— 重复补排会把 s_rxb[k] 立刻清零，
         *   而我们上面拷的是副本所以无害，但队列里会多出一笔"下一拍才该发"的事务。 */

        s_rx_n++;
        /* ⚠⚠ **热循环里尽量别打日志**（2026-10-10 教训）：
         *   ESP_LOGI 走 UART 是阻塞的（921600 下一条几十~上百 µs），
         *   打印期间从机处理被拖慢。虽然已改成预排队（硬件有货），
         *   但逐笔打印仍会拖累整体节奏，所以这里只在**异常**时打点、且限次数。 */
        if (s_bad_cmd != 0u && s_bad_cmd <= 8u && rcv_bits < (3u + cmdlen) * 8u) {
            ESP_LOGW(TAG, "命令区被截断 #%lu: 收到 %u bit < 需要 %u bit，已丢弃（等主机重试）",
                     (unsigned long)s_bad_cmd, (unsigned)rcv_bits,
                     (unsigned)((3u + cmdlen) * 8u));
        }
        /* 汇总日志：**平时**每 8192 笔（~40 s，空闲时不刷屏）；**文件会话进行中**
         * 缩到每 512 笔 —— 那一档是唯一会连续跑满带宽的场景，出问题的窗口只有几秒，
         * 40 s 才打一条等于什么都看不到（2026-10-10 第三轮踩过）。 */
        {
            uint32_t period = bt_file_is_open() ? 512u : 8192u;
            if ((s_rx_n % period) == 0u) {
                ESP_LOGI(TAG, "#%lu 事务累计 | 空事务 %lu | 命令区截断 %lu | 尾部截断 %lu | 收下命令 %lu | 补排失败 %lu | 出站剩余 %lu",
                         (unsigned long)s_rx_n, (unsigned long)s_bad_zero,
                         (unsigned long)s_bad_cmd, (unsigned long)s_bad_part,
                         (unsigned long)s_cmd_n, (unsigned long)s_qfail,
                         (unsigned long)((s_tx_head - s_tx_tail) & TX_RING_MASK));
            }
        }
    }
}

esp_err_t spi_link_start(void)
{
    /* ready 输出：默认低 */
    gpio_config_t io;
    memset(&io, 0, sizeof(io));
    io.pin_bit_mask = (1ULL << SLAVE_READY_GPIO);
    io.mode         = GPIO_MODE_OUTPUT;
    io.pull_up_en   = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type    = GPIO_INTR_DISABLE;
    esp_err_t r = gpio_config(&io);
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "ready gpio config failed: %s", esp_err_to_name(r));
        return r;
    }
    gpio_set_level(SLAVE_READY_GPIO, 0);

    spi_bus_config_t bus;
    memset(&bus, 0, sizeof(bus));
    bus.mosi_io_num     = SLAVE_MOSI_GPIO;
    bus.miso_io_num     = SLAVE_MISO_GPIO;
    bus.sclk_io_num     = SLAVE_SCK_GPIO;
    bus.quadwp_io_num   = -1;
    bus.quadhd_io_num   = -1;
    bus.max_transfer_sz = XFER_BYTES;          /* 改 64：事务就是 64 字节 */

    /* ⚠ 中断钉到 **CPU1**（2026-10-10 第三轮）：
     *   默认 ESP_INTR_CPU_AFFINITY_AUTO 会把从机 ISR 挂在调用者所在的核（app_main
     *   在 CPU0），而 WiFi / BT 控制器的高优先级中断与任务也都在 CPU0 ——
     *   批量传输时 ISR 被挤晚几百 µs，就等于"硬件没被及时喂上下一笔事务"。
     *   本工程用不着 WiFi/BT 的时候也都在跑，所以把从机整条路径（ISR + 任务）
     *   一起挪到 CPU1，与它们彻底分开。 */
    bus.isr_cpu_id      = ESP_INTR_CPU_AFFINITY_1;

    spi_slave_interface_config_t slv;
    memset(&slv, 0, sizeof(slv));
    slv.spics_io_num   = SLAVE_CS_GPIO;
    slv.flags          = 0;
    slv.queue_size     = 8;                    /* ⚠ 必须 > SLAVE_PRIME(=4)，否则 queue_trans 阻塞 */
    slv.mode           = 0;                    /* CPOL=0 CPHA=0，与 STM32 一致 */
    slv.post_setup_cb  = NULL;
    slv.post_trans_cb  = NULL;

    /* ⚠ 用 DMA（SPI_DMA_CH_AUTO）：SPI_DMA_DISABLED 时从机收不到 MOSI。 */
    r = spi_slave_initialize(SLAVE_HOST, &bus, &slv, SPI_DMA_CH_AUTO);
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "spi_slave_initialize failed: %s", esp_err_to_name(r));
        return r;
    }

    /* ⚠ 钉核 + 提优先级（理由同上面的 isr_cpu_id）：从机任务必须在每笔事务之后的
     *   百微秒级窗口内完成补排，任何"等 WiFi/BT 任务让出 CPU"都可能错过窗口。 */
    if (xTaskCreatePinnedToCore(spi_slave_task, "spi_slv", 4096, NULL, 10, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "create task failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "VSPI(SPI3_HOST) slave ready, %u bytes/trans, mode 0, DMA", XFER_BYTES);
    return ESP_OK;
}
