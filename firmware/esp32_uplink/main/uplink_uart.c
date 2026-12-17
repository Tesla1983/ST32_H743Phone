/*
 * 上行链路串口层实现 —— 帧与日志分口
 * ============================================================================
 * 设计说明（改动前先读 main/uplink_uart.h 顶部的长注释，那里写了为什么重写）
 *
 * 本文件只负责三件事：
 *   1. 装好两个 UART（帧口 + 日志口）
 *   2. 把 ESP_LOG 的输出**硬性重定向**到日志口（esp_log_set_vprintf）
 *   3. 送帧：只往帧口写，且保证帧独占一行
 *
 * 不含任何业务组帧逻辑（那部分在 time_weather.c）。
 *
 * ---------------------------------------------------------------------------
 * 并发与内存纪律（与同工程其它文件一致）
 * ---------------------------------------------------------------------------
 *   1. **日志回调天然可重入**：每个调用者都在自己的栈上格式化
 *      （局部缓冲 256 B），不共享任何静态缓冲，因此不需要加锁。
 *      esp_log_set_vprintf 的官方要求就是"回调必须可重入"（esp_log_write.h:26）。
 *   2. **零动态分配**：日志缓冲在栈上，帧缓冲由调用方提供。
 *   3. **回调里不做阻塞等待**：uart_write_bytes 写不满就少写，不重试
 *      —— 日志丢几个字节无所谓，卡住日志调用方才是事故。
 * ============================================================================
 */

#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_log_write.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "uplink_protocol.h"
#include "uplink_uart.h"
#include "spi_link.h"           /* g_xport_spi / spi_link_send_bytes：SPI 接管时帧改走这里 */

static const char *TAG = "uplink_uart";

/* --------------------------- 端口与引脚 ---------------------------------- */

#if defined(CONFIG_UPLINK_FRAME_PORT_UART0)
#define FRAME_PORT       UART_NUM_0
#define FRAME_TX_GPIO    1
#define FRAME_RX_GPIO    3
#else                                  /* CONFIG_UPLINK_FRAME_PORT_UART2 */
#define FRAME_PORT       UART_NUM_2
#define FRAME_TX_GPIO    17
#define FRAME_RX_GPIO    16
#endif

/* 命令口 RX 的实际脚号。**换线只改 Kconfig，不改代码** —— 2026-10-09 为这件事
   来回改过两版代码，留个配置项省得以后再翻源码。
   ⚠ GPIO9 只有在 flash 跑 DIO 模式时才可用（详见 Kconfig.projbuild 的 help）。 */
#define CMD_RX_GPIO      CONFIG_UPLINK_CMD_RX_GPIO

/* 帧口之外的另一个口。UART_NUM_1 的脚在 flash 区，本工程只有 0/2 可用。 */
#define OTHER_PORT       ((FRAME_PORT == UART_NUM_0) ? UART_NUM_2 : UART_NUM_0)
#define OTHER_TX_GPIO    ((FRAME_PORT == UART_NUM_0) ? 17 : 1)
#define OTHER_RX_GPIO    ((FRAME_PORT == UART_NUM_0) ? CMD_RX_GPIO : 3)

/* 日志口：<0 表示"日志不占任何串口"（最干净，排障时再打开） */
#if defined(CONFIG_UPLINK_LOG_DEST_NONE)
#define LOG_PORT         (-1)
#elif defined(CONFIG_UPLINK_LOG_DEST_SAME)
#define LOG_PORT         FRAME_PORT
#elif defined(CONFIG_UPLINK_LOG_DEST_UART0)
#define LOG_PORT         UART_NUM_0
#elif defined(CONFIG_UPLINK_LOG_DEST_UART2)
#define LOG_PORT         UART_NUM_2
#else                                  /* CONFIG_UPLINK_LOG_DEST_OTHER（默认） */
#define LOG_PORT         OTHER_PORT
#endif

/* 命令口（收 STM32 的 $? 命令）。
 * 默认 = 帧口之外的另一个口的 RX（UART2/GPIO16），理由见 uplink_uart.h 的注释：
 * 帧口 UART0 的 RX(GPIO3) 被板载 CH340 驱动，不能再挂第二个推挽驱动源。 */
#if defined(CONFIG_UPLINK_CMD_PORT_NONE)
#define CMD_PORT         (-1)
#elif defined(CONFIG_UPLINK_CMD_PORT_SAME)
#define CMD_PORT         FRAME_PORT
#else                                  /* CONFIG_UPLINK_CMD_PORT_OTHER（默认） */
#define CMD_PORT         OTHER_PORT
#endif

#define UPLINK_RX_BUF    256
#define UPLINK_TX_BUF    256
#define UPLINK_LOG_TX_BUF 1024   /* 日志口 TX 缓冲给大一点，少截断 */
#define UPLINK_BAUD      CONFIG_UPLINK_UART_BAUD

static bool s_installed;

/* --------------------------- 端口查询 ------------------------------------ */

uart_port_t uplink_frame_port(void)
{
    return (uart_port_t)FRAME_PORT;
}

uart_port_t uplink_cmd_port(void)
{
    return (uart_port_t)CMD_PORT;      /* 可能是 -1（关闭） */
}

/* --------------------------- 日志重定向 ---------------------------------- */

/*
 * ESP_LOG 的输出函数。esp_log_set_vprintf() 注册后，所有 ESP_LOGE/W/I/D/V
 * 最终都走这里（esp_log_write.h:33 的 vprintf_like_t 签名）。
 *
 * ⚠ 官方明确要求"回调必须可重入"（可能被多个任务并行调用）：
 *   所以缓冲放在**栈**上，不共享任何静态缓冲，也就不需要锁。
 *   栈用量 256 B，调用方（本项目任务 ≥2 KB 栈、IDF 组件任务通常 ≥2 KB）够用。
 */
static int uplink_log_vprintf(const char *fmt, va_list ap)
{
    char buf[256];
    int  len = vsnprintf(buf, sizeof(buf), fmt, ap);

    if (len <= 0) {
        return len;
    }
    if (len >= (int)sizeof(buf)) {
        len = (int)sizeof(buf) - 1;   /* 截断，绝不越界 */
    }
    buf[len] = '\0';

    if (LOG_PORT >= 0) {
        /* 写不满就少写：日志不以"完整"为第一目标，不能卡住调用方 */
        uart_write_bytes((uart_port_t)LOG_PORT, buf, (size_t)len);
    }
    return len;
}

/* ------------------------------ 初始化 ----------------------------------- */

static void install_port(uart_port_t port, int tx_gpio, int rx_gpio, int tx_buf)
{
    const uart_config_t cfg = {
        .baud_rate  = UPLINK_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,   /* esp32 上 = APB，见 clk_tree_defs.h */
    };

    ESP_ERROR_CHECK(uart_param_config(port, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(port, tx_gpio, rx_gpio,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    /*
     * RX 脚加内部上拉。
     *
     * 为什么需要：UART 的 RX 若浮空，会被采样成**连续的低电平起始位**，
     * 于是每帧都是 0x00 + 帧错误，一秒钟能刷出上千个"字节"。真正的命令行
     * 沉在噪声里，排障时看到的计数全是虚的（2026-10-09 就被这个误导过一轮）。
     *
     * 正常接线时它是多余的（对端 TX 空闲就是高电平），只有**线没接好、
     * 或对端还没起来**的窗口里起作用 —— 而这恰好是最需要干净判据的时候。
     *
     * ⚠ 必须在 uart_set_pin 之后：gpio_config 只改上下拉与输入使能，
     *   不动 GPIO matrix 的信号路由，所以不会撤销上面那一步的映射。
     */
    if (rx_gpio >= 0) {
        const gpio_config_t io = {
            .pin_bit_mask = (1ULL << rx_gpio),
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&io));
    }

    ESP_ERROR_CHECK(uart_driver_install(port, UPLINK_RX_BUF, tx_buf, 0, NULL, 0));
}

void uplink_uart_init(void)
{
    if (s_installed) {
        return;                       /* 幂等 */
    }

    install_port(FRAME_PORT, FRAME_TX_GPIO, FRAME_RX_GPIO, UPLINK_TX_BUF);
    install_port((uart_port_t)OTHER_PORT, OTHER_TX_GPIO, OTHER_RX_GPIO,
                 (LOG_PORT == OTHER_PORT) ? UPLINK_LOG_TX_BUF : UPLINK_TX_BUF);

    /*
     * 把日志从 console 搬到日志口。
     *
     * 为什么必须显式做这一步，而不是靠 menuconfig 里 CONFIG_ESP_CONSOLE_UART_NUM：
     *   那条配置只决定"console 默认落在哪个 UART"，改它要重新烧 bootloader 语义，
     *   而且 IDF 的 panic/ROM 输出仍会走 UART0。这里直接接管 vprintf，
     *   **应用层的每一条 ESP_LOG 都会落到日志口**，与 console 配置解耦。
     *
     * ⚠ 时机：本函数由 app_main 在**最开头**调用，因此从 NVS 初始化开始
     *   日志就走日志口了；帧口上只剩下 ROM bootloader 上电那一小段乱码。
     */
    esp_log_set_vprintf(uplink_log_vprintf);

    s_installed = true;

    /* 命令口也打印出来：2026-10-09 排障时吃过亏 —— 日志里只看得到帧口和日志口，
       看不出板上这版固件到底在听哪个口、哪只脚，而「改了 sdkconfig 只 build
       没 flash」又没有任何直接判据，只能靠这条日志一眼确认。
       ⚠ 命令口的 RX 脚号现在是配置项（CONFIG_UPLINK_CMD_RX_GPIO），
         所以这里必须**打印实测脚号**，不能写死字符串，否则换线后日志会骗人。 */
    char cmd_desc[40];
    if (CMD_PORT < 0) {
        snprintf(cmd_desc, sizeof(cmd_desc), "关闭");
    } else if (CMD_PORT == UART_NUM_0) {
        snprintf(cmd_desc, sizeof(cmd_desc), "UART0 RX=GPIO3");
    } else {
        snprintf(cmd_desc, sizeof(cmd_desc), "UART%d RX=GPIO%d",
                 (int)CMD_PORT, CMD_RX_GPIO);
    }

    char log_desc[40];
    if (LOG_PORT < 0) {
        snprintf(log_desc, sizeof(log_desc), "关闭");
    } else {
        snprintf(log_desc, sizeof(log_desc), "UART%d TX=GPIO%d", (int)LOG_PORT,
                 (LOG_PORT == UART_NUM_0) ? 1 : 17);
    }

    ESP_LOGI(TAG, "上行串口就绪: 帧口=UART%d(TX=GPIO%d/RX=GPIO%d)  日志口=%s  命令口=%s  波特率=%d",
             (int)FRAME_PORT, FRAME_TX_GPIO, FRAME_RX_GPIO,
             log_desc, cmd_desc, (int)UPLINK_BAUD);
}

/* ------------------------------ 送帧 ------------------------------------- */

/* 统一写出入口：SPI 接管时帧与响应用这一处切换，别处不用改。 */
int uplink_frame_write(const void *data, size_t len)
{
    if (g_xport_spi) {
        spi_link_send_bytes((const uint8_t *)data, len);
        return (int)len;
    }
    return uart_write_bytes(FRAME_PORT, data, len);
}

void uplink_xport_set_spi(int on)
{
    g_xport_spi = (on != 0);
}

int uplink_uart_send(const char *frame)
{
    if (frame == NULL || frame[0] == '\0') {
        return 0;
    }

#if defined(CONFIG_UPLINK_FRAME_LEADING_CRLF)
    /*
     * 帧前补一个 \r\n：把"上一行残留"提前断掉，保证帧永远从行首开始。
     * 典型场景是上电瞬间帧口上残留的半个 console 行——没有这个前导，
     * 残留内容会和第一帧拼成一行，STM32 侧就会看到脏行。
     * 代价只是多一个空行（STM32 按行解析，空行会被直接丢掉）。
     */
    char  out[FRAME_MAX_LEN + 4];
    int   n = snprintf(out, sizeof(out), "\r\n%s", frame);
    if (n <= 0 || n >= (int)sizeof(out)) {
        return -1;
    }
    const char *payload = out;
    size_t      len     = (size_t)n;
#else
    const char *payload = frame;
    size_t      len     = strlen(frame);
#endif

    int sent = uplink_frame_write(payload, len);

#if defined(CONFIG_UPLINK_FRAME_MIRROR)
    /* 同时往另一口也发一份：用于"两口都接了接收方"或临时用串口助手抓帧。
       默认关闭 —— 帧只在帧口出现，链路判据才清晰。 */
    uart_write_bytes((uart_port_t)OTHER_PORT, payload, len);
#endif

    if (sent != (int)len) {
        /* 写不满通常是 TX 缓冲不足。帧有校验位，STM32 会丢掉不完整的帧，
           这里只告警，不上报业务层。 */
        ESP_LOGW(TAG, "帧口写入不完整: 期望 %u 字节，实际 %d", (unsigned)len, sent);
    }
    return sent;
}

/* ---------------------------- 回环自检 ----------------------------------- */

bool uplink_uart_loopback_check(void)
{
    char frame[FRAME_MAX_LEN];
    if (frame_build(frame, sizeof(frame), FRM_LOOP, "1") < 0) {
        return false;
    }

    /* 清掉历史残留，避免把上一次的数据误当回环响应 */
    uart_flush_input(FRAME_PORT);

    int w = uart_write_bytes(FRAME_PORT, frame, strlen(frame));
    if (w <= 0) {
        ESP_LOGW(TAG, "回环自检: 发送失败 (%d)", w);
        return false;
    }

    char    rx[FRAME_MAX_LEN];
    size_t  got = 0;
    int64_t t0  = esp_timer_get_time();

    /* 逐字节收，收到 \n 或超时即停。用整体超时而不是每字节超时，
       避免「每字节都等到超时」导致总时长失控。 */
    while ((esp_timer_get_time() - t0) < 300 * 1000) {
        int n = uart_read_bytes(FRAME_PORT, &rx[got], 1, pdMS_TO_TICKS(20));
        if (n > 0) {
            got += (size_t)n;
            if (got >= sizeof(rx) - 1 || rx[got - 1] == '\n') {
                break;
            }
        }
    }

    if (got == 0) {
        ESP_LOGW(TAG, "回环自检: 300 ms 内没收到任何字节。");
        ESP_LOGW(TAG, "  这是预期的——需要把 GPIO%d 与 GPIO%d 短接才会收到自己发出的帧。",
                 FRAME_TX_GPIO, FRAME_RX_GPIO);
        return false;
    }

    rx[got] = '\0';
    bool same = (strncmp(rx, frame, strlen(frame)) == 0);
    if (same) {
        ESP_LOGI(TAG, "回环自检通过: 发出与收回一致（%u 字节）→ 帧口引脚映射与波特率正确",
                 (unsigned)got);
    } else {
        ESP_LOGW(TAG, "回环自检: 收到 %u 字节但与发出的不一致", (unsigned)got);
        ESP_LOGW(TAG, "  发出: %s", frame);
        ESP_LOGW(TAG, "  收回: %s", rx);
    }
    return same;
}
