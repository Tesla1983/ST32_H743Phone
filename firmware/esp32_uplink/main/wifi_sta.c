/*
 * ESP32 WiFi Station —— 连接本地 WiFi 并把状态打到串口
 * ============================================================================
 *
 *  目标硬件 : ESP32-D0WD-V3（经典 ESP32，双核 240 MHz，4 MB Flash）
 *  开发框架 : ESP-IDF v6.0.3
 *  串口     : COM8（CH340 USB-UART 桥，VID_1A86 / PID_7523）
 *
 *  行为：
 *    1) 初始化 NVS / netif / 事件循环 / WiFi 驱动
 *    2) （可选）扫描一次周围 AP，打印可见列表并标出目标 SSID 是否在范围
 *    3) 以 STA 模式连接 Kconfig 中配置的 SSID（本工程为 ChinaNet-RdU7）
 *    4) 拿到 IPv4 后打印 IP / 掩码 / 网关
 *    5) 每隔 N 秒打印 RSSI / 信道 / 剩余堆 / 两个任务的最低栈余量
 *    6) 断线自动重连：500 ms 起指数退避，上限 8 s
 *
 *  ---------------------------------------------------------------------------
 *  并发设计（本文件的核心，改动前请先读这一段）
 *  ---------------------------------------------------------------------------
 *  角色划分：
 *    - 事件回调（跑在 ESP-IDF 默认事件循环任务里）
 *        只做两件事：解析事件 → 往队列里投一条 wifi_evt_t。
 *        不调用任何可能阻塞的 API，不做重连，不读 WiFi 状态。
 *        （回调里做阻塞操作会拖垮整个事件循环，这是最常见的隐蔽故障源。）
 *    - wifi_ctrl_task（唯一消费者）
 *        独占「重连次数 / 退避时长」这两个状态量，因此它们不需要任何加锁。
 *    - wifi_status_task（只读观察者）
 *        只读事件组里的 EV_CONNECTED 位，不写任何共享状态。
 *
 *  跨任务共享的数据只有**一个**：事件组。
 *    - EV_CONNECTED 由事件回调置位/清零（唯一写者），其它任务只读。
 *    事件组本身是 FreeRTOS 提供的同步原语，相比「裸 volatile 变量 + 祈祷」
 *    才是正确的做法 —— 上一版把 s_retry / s_backoff_ms 也做成跨任务共享变量，
 *    控制任务和状态任务两头都在写，属于竞态，现已收敛为单一所有者。
 *
 *  内存纪律：
 *    - 任务开始运行后**不再动态分配**。扫描结果用静态数组 s_scan_recs，
 *      不用 calloc/free（堆碎片是长期运行设备的常见死因）。
 *
 *  栈纪律：
 *    - 任务栈尺寸必须是**实测**出来的，不能拍脑袋。本文件每 30 秒打印
 *      两个任务的最低栈余量（uxTaskGetStackHighWaterMark，ESP-IDF 返回**字节**，
 *      与上游 FreeRTOS 返回「字」不同，见 task.h:1495-1510），据此定尺寸。
 *      当前值由实测水位 + 安全余量得出，详见 README。
 * ============================================================================
 */

#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_idf_version.h"
#include "esp_timer.h"

#include "bt_radio.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "lwip/err.h"
#include "lwip/sys.h"

#include "wifi_sta.h"
#include "uplink.h"
#include "uplink_uart.h"
#include "uplink_cmd.h"
#include "spi_link.h"

/* ======================= 编译期配置（来自 Kconfig） ======================= */

#define WIFI_SSID        CONFIG_ESP_WIFI_SSID
#define WIFI_PASSWORD    CONFIG_ESP_WIFI_PASSWORD
#define WIFI_MAX_RETRY   CONFIG_ESP_MAXIMUM_RETRY          /* 0 = 无限重连 */
#define WIFI_STATUS_SEC  CONFIG_ESP_WIFI_STATUS_INTERVAL_S

/* 可接受的加密门槛，由 menuconfig 的 choice 决定 */
#if defined(CONFIG_ESP_WIFI_AUTH_OPEN)
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_OPEN
#elif defined(CONFIG_ESP_WIFI_AUTH_WPA_PSK)
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_WPA_PSK
#elif defined(CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK)
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_WPA_WPA2_PSK
#elif defined(CONFIG_ESP_WIFI_AUTH_WPA3_PSK)
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_WPA3_PSK
#elif defined(CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK)
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_WPA2_WPA3_PSK
#else
#define WIFI_AUTH_THRESHOLD   WIFI_AUTH_WPA2_PSK            /* 默认 */
#endif

/* 重连退避区间 */
#define BACKOFF_MIN_MS   500u
#define BACKOFF_MAX_MS   8000u

/* 状态任务的轮询节拍 —— 用于「状态一变就立刻打印」 */
#define STATUS_TICK_MS   1000u

/* 扫描结果最多保留多少个（静态缓冲，非堆分配） */
#define SCAN_MAX_LIST    24

/* 事件队列深度。断线事件最快约 1 次/8 s（退避上限），8 格绰绰有余；
   留余量是为了应付「扫描期间 + 多次断开」叠在一起的情况。 */
#define EVT_QUEUE_LEN    8

/*
 * 任务栈尺寸（字节）—— 按 uxTaskGetStackHighWaterMark() 的实测值收敛得出：
 *
 *   任务         初版分配   实测最低余量   推算峰值用量
 *   wifi_ctrl      4096       2988 B        1108 B
 *   wifi_status    3072       2016 B        1056 B
 *
 *   实测条件（logs/monitor-20261001-021624.log）：
 *   完成一次 24 个 AP 的扫描打印 → 连上 WiFi → 连续运行 65 s。
 *   峰值已包含扫描打印这一最深的调用嵌套。
 *
 * 取值规则：**峰值用量 × 2，向上取整到 256 字节边界**，
 * 多出来的约 100% 余量用于覆盖本次未走到的错误分支
 * （如 connect_with_local_retry 里的 ESP_LOGE 路径）。
 *     1108 × 2 = 2216 → 2304
 *     1056 × 2 = 2112 → 2304
 *
 * 兜底：CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY 已启用（IDF 默认），
 * 真发生越界会 panic 并点名任务，而不是静默踩坏别的内存。
 */
#define CTRL_TASK_STACK_BYTES    2304
#define STATUS_TASK_STACK_BYTES  2304

/* ============================== 模块状态 ================================= */

static const char *TAG = "wifi_sta";

/* 事件组位：整个工程唯一一处跨任务共享数据 */
#define EV_CONNECTED   BIT0   /* 已获取 IPv4 地址（事件回调写，其它任务只读） */

/* 事件回调 → 控制任务的投递类型 */
typedef enum {
    WIFI_EVT_STARTED = 0,   /* STA 已启动，可以发起连接 */
    WIFI_EVT_DISCONNECTED,  /* 已断开，附 reason / rssi */
    WIFI_EVT_GOT_IP,        /* 已拿到 IPv4 */
} wifi_evt_type_t;

typedef struct {
    wifi_evt_type_t type;
    uint8_t         reason;   /* 仅 WIFI_EVT_DISCONNECTED 有效 */
    int8_t          rssi;     /* 仅 WIFI_EVT_DISCONNECTED 有效 */
} wifi_evt_t;

static EventGroupHandle_t s_ev;
static QueueHandle_t      s_evt_queue;
static esp_netif_t       *s_netif;
static bool               s_wifi_started = false;   /* STA 是否已 start（开关意图） */

static TaskHandle_t       s_ctrl_task;
static TaskHandle_t       s_status_task;

/* 扫描结果缓冲：静态分配，避免任务运行期 malloc/free。
   约 24 × sizeof(wifi_ap_record_t) ≈ 2.3 KB 静态 RAM。 */
static wifi_ap_record_t   s_scan_recs[SCAN_MAX_LIST];

/* ============================== 小工具 =================================== */

static const char *auth_mode_str(wifi_auth_mode_t m)
{
    switch (m) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA-PSK";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2-PSK";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2-PSK";
    case WIFI_AUTH_ENTERPRISE:      return "WPA2-Enterprise";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3-PSK";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3-PSK";
    case WIFI_AUTH_WAPI_PSK:        return "WAPI-PSK";
    case WIFI_AUTH_OWE:             return "OWE";
    default:                        return "OTHER";
    }
}

/*
 * 断开原因码 → 人话。纯函数 + 显式规则，无状态、无副作用。
 * 原因码取自 wifi_err_reason_t / IEEE 802.11 status code，
 * 只覆盖家用场景最常见的几种，其余仅打印数字。
 */
static const char *reason_hint(uint8_t r)
{
    switch (r) {
    case 2:   return "AUTH_EXPIRE —— AP 没在超时内响应认证，多半是信号太弱";
    case 4:   return "AUTH_FAIL —— 认证失败（密码错 或 加密方式不匹配）";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT —— 四次握手超时，最常见原因是**密码错误**";
    case 8:   return "ASSOC_LEAVE —— 被 AP 断开（踢下线）或 STA 主动离开";
    case 200: return "BEACON_TIMEOUT —— 收不到 AP 信标，信号弱或 AP 关机";
    case 201: return "NO_AP_FOUND —— **没找到这个 SSID**，不在范围内 / 是 5GHz-only / SSID 拼错";
    case 202: return "AUTH_FAIL —— 认证被拒";
    case 203: return "ASSOC_FAIL —— 关联被拒（AP 连接数满？MAC 过滤？）";
    case 204: return "HANDSHAKE_TIMEOUT —— 握手超时，多为密码错误";
    case 205: return "CONNECTION_FAIL —— 连接失败";
    default:  return "";
    }
}

/* 已连上？读事件组（唯一权威来源） */
static inline bool is_connected(void)
{
    return (xEventGroupGetBits(s_ev) & EV_CONNECTED) != 0;
}

/*
 * 分段等待，期间若已连上则提前返回 true。
 * 为什么不直接 vTaskDelay 一整段：等待期间可能已经重连成功，
 * 睡完再无脑 esp_wifi_connect() 会把一个好连接打断。
 */
static bool wait_or_connected(uint32_t ms)
{
    const TickType_t slice = pdMS_TO_TICKS(100);
    TickType_t remaining = pdMS_TO_TICKS(ms);

    while (remaining > 0) {
        if (is_connected()) {
            return true;
        }
        TickType_t d = (remaining > slice) ? slice : remaining;
        vTaskDelay(d);
        remaining -= d;
    }
    return is_connected();
}

/*
 * 调 esp_wifi_connect()，失败时**就地**有限次重试。
 * 为什么必须就地重试：esp_wifi_connect() 返回错误时不会产生任何事件，
 * 若只是记一条日志就回等队列，本任务会永久卡住（这一条是上一版的真实缺陷）。
 * 返回 true 表示调用成功、或等待期间已连上。
 */
static bool connect_with_local_retry(const char *when)
{
    for (int i = 0; i < 3; i++) {
        esp_err_t err = esp_wifi_connect();
        if (err == ESP_OK) {
            return true;
        }
        ESP_LOGE(TAG, "%s: esp_wifi_connect() 返回 %s（第 %d 次）",
                 when, esp_err_to_name(err), i + 1);
        if (wait_or_connected(BACKOFF_MIN_MS)) {
            return true;
        }
    }
    ESP_LOGE(TAG, "%s: 连续 3 次调用均失败，等下一个事件再试", when);
    return false;
}

/* ============================ 开机横幅 =================================== */

static void print_banner(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    uint8_t mac[6] = { 0 };
    char    mac_str[18] = "??";
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "==================== ESP32 WiFi Station ====================");
    ESP_LOGI(TAG, " 芯片      : model=%d, %u 核, revision v%u.%02u",
             (int)chip.model, chip.cores,
             (unsigned)(chip.revision / 100), (unsigned)(chip.revision % 100));
    ESP_LOGI(TAG, " IDF 版本  : %s", esp_get_idf_version());
    ESP_LOGI(TAG, " STA MAC   : %s", mac_str);
    ESP_LOGI(TAG, " 目标 SSID : \"%s\"", WIFI_SSID);
    ESP_LOGI(TAG, " 加密门槛  : %s", auth_mode_str(WIFI_AUTH_THRESHOLD));
    ESP_LOGI(TAG, " 重连策略  : %s",
             (WIFI_MAX_RETRY == 0) ? "无限重连（500ms 起指数退避，上限 8s）"
                                   : "有限次重连");
    ESP_LOGI(TAG, "============================================================");
}

/* ============================ 扫描并打印 ================================= */
/*
 * 只用静态缓冲，不堆分配。
 * 注意 esp_wifi_scan_get_ap_records() 调用后驱动内部结果即被释放，
 * 因此每个 AP 的信息必须在拿到后立刻用掉。
 */
static void wifi_scan_and_report(void)
{
    ESP_LOGI(TAG, "开始扫描周围 AP ...（约 2 秒）");

    esp_err_t err = esp_wifi_scan_start(NULL, true);   /* NULL = 默认全信道主动扫描 */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "扫描失败: %s（跳过，直接尝试连接）", esp_err_to_name(err));
        return;
    }

    uint16_t ap_num = 0;
    if (esp_wifi_scan_get_ap_num(&ap_num) != ESP_OK || ap_num == 0) {
        ESP_LOGW(TAG, "没扫到任何 AP —— 射频可能有问题，或周围确实没有 2.4GHz 信号");
        return;
    }

    uint16_t want = (ap_num > SCAN_MAX_LIST) ? (uint16_t)SCAN_MAX_LIST : ap_num;
    uint16_t got  = want;
    err = esp_wifi_scan_get_ap_records(&got, s_scan_recs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取扫描结果失败: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "本次扫描共发现 %u 个 AP，下面列出前 %u 个：", ap_num, got);

    bool target_seen = false;
    for (uint16_t i = 0; i < got; i++) {
        bool is_target = (strcmp((const char *)s_scan_recs[i].ssid, WIFI_SSID) == 0);
        if (is_target) {
            target_seen = true;
        }
        ESP_LOGI(TAG, "  [%2u] %-32s ch=%-2u rssi=%-4d auth=%-14s%s",
                 (unsigned)(i + 1),
                 (const char *)s_scan_recs[i].ssid,
                 (unsigned)s_scan_recs[i].primary,
                 (int)s_scan_recs[i].rssi,
                 auth_mode_str(s_scan_recs[i].authmode),
                 is_target ? "   <<== 目标 SSID" : "");
    }

    if (target_seen) {
        ESP_LOGI(TAG, "✓ 目标 SSID \"%s\" 在扫描列表中，信号可见，继续连接。", WIFI_SSID);
    } else {
        ESP_LOGW(TAG, "✗ 扫描列表里没有 \"%s\"！", WIFI_SSID);
        ESP_LOGW(TAG, "  可能原因：① 距离太远/信号太弱；② 该 SSID 只在 5GHz 广播"
                      "（ESP32 仅支持 2.4GHz）；③ SSID 拼写不符。");
        ESP_LOGW(TAG, "  仍会按配置继续尝试连接，从串口日志可确认结果。");
    }
}

/* ============================ 事件回调 =================================== */
/*
 * 跑在 ESP-IDF 默认事件循环任务里。
 * 铁律：只做「解析 + 投队列 + 置事件位 + 打印」，绝不阻塞、绝不调耗时 API。
 */
static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    wifi_evt_t e = { 0 };

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        e.type = WIFI_EVT_STARTED;

    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        e.type   = WIFI_EVT_DISCONNECTED;
        e.reason = d->reason;
        e.rssi   = d->rssi;
        xEventGroupClearBits(s_ev, EV_CONNECTED);
        ESP_LOGW(TAG, "连接断开: reason=%u%s%s  rssi=%d",
                 (unsigned)d->reason,
                 reason_hint(d->reason)[0] ? " | " : "",
                 reason_hint(d->reason),
                 (int)d->rssi);

    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *g = (const ip_event_got_ip_t *)data;
        e.type = WIFI_EVT_GOT_IP;
        /* 只用事件自带的数据，不在此处调用任何 WiFi/网络 API */
        ESP_LOGI(TAG, "");
        ESP_LOGI(TAG, "============ WiFi 连接成功 ============");
        ESP_LOGI(TAG, "  SSID : %s", WIFI_SSID);
        ESP_LOGI(TAG, "  IP   : " IPSTR, IP2STR(&g->ip_info.ip));
        ESP_LOGI(TAG, "  掩码 : " IPSTR, IP2STR(&g->ip_info.netmask));
        ESP_LOGI(TAG, "  网关 : " IPSTR, IP2STR(&g->ip_info.gw));
        ESP_LOGI(TAG, "=======================================");
        xEventGroupSetBits(s_ev, EV_CONNECTED);

    } else {
        return;   /* 不关心的事件，不投递 */
    }

    /*
     * 队列满时**不能等**（这是事件循环任务，阻塞会拖垮整个系统）。
     * 按「进入异常态报一次 + 恢复时补报一次」节流，避免刷屏。
     */
    static bool s_full_reported = false;
    if (xQueueSend(s_evt_queue, &e, 0) != pdTRUE) {
        if (!s_full_reported) {
            ESP_LOGE(TAG, "事件队列已满，丢弃一条事件（type=%d）。控制任务可能被卡住。",
                     (int)e.type);
            s_full_reported = true;
        }
    } else if (s_full_reported) {
        ESP_LOGW(TAG, "事件队列已恢复，之前的丢弃告警解除。");
        s_full_reported = false;
    }
}

/* ======================= 控制任务：扫描 + 连接 + 退避 ==================== */
/*
 * 事件队列的唯一消费者，因此 retry / backoff_ms 是它的私有状态，
 * 不需要任何加锁。
 */
static void wifi_ctrl_task(void *arg)
{
    (void)arg;
    bool     first_attempt = true;
    uint32_t backoff_ms    = BACKOFF_MIN_MS;
    int      retry         = 0;

    for (;;) {
        wifi_evt_t e;
        if (xQueueReceive(s_evt_queue, &e, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        switch (e.type) {

        case WIFI_EVT_STARTED:
            ESP_LOGI(TAG, "STA 已启动，开始连接 \"%s\"。", WIFI_SSID);
            retry      = 0;
            backoff_ms = BACKOFF_MIN_MS;
            if (first_attempt) {
                first_attempt = false;
#if CONFIG_ESP_WIFI_SCAN_ON_BOOT
                wifi_scan_and_report();
#endif
            }
            (void)connect_with_local_retry("启动连接");
            break;

        case WIFI_EVT_GOT_IP:
            /* IP 信息已在回调里打印；这里只重置重连状态 */
            retry      = 0;
            backoff_ms = BACKOFF_MIN_MS;
            break;

        case WIFI_EVT_DISCONNECTED:
            if (WIFI_MAX_RETRY > 0 && retry >= WIFI_MAX_RETRY) {
                ESP_LOGE(TAG, "已连续失败 %d 次（上限 %d），停止重连。"
                              "可在 menuconfig 把上限设为 0 改为无限重连。",
                         retry, WIFI_MAX_RETRY);
                break;
            }
            retry++;
            ESP_LOGI(TAG, "%" PRIu32 " ms 后发起第 %d 次连接 ...", backoff_ms, retry);

            if (wait_or_connected(backoff_ms)) {
                /* 等待期间自己连上了，不要再去打断它 */
                retry      = 0;
                backoff_ms = BACKOFF_MIN_MS;
                break;
            }
            backoff_ms = (backoff_ms * 2u >= BACKOFF_MAX_MS)
                         ? BACKOFF_MAX_MS : backoff_ms * 2u;

            (void)connect_with_local_retry("断线重连");
            break;

        default:
            ESP_LOGW(TAG, "收到未知事件类型 %d，忽略。", (int)e.type);
            break;
        }
    }
}

/* ========================= 状态打印任务（只读） ========================== */

static void wifi_status_task(void *arg)
{
    (void)arg;
    bool     was_connected = false;
    uint32_t elapsed_s     = 0;
    bool     first         = true;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(STATUS_TICK_MS));
        elapsed_s++;

        bool now = is_connected();

        /* 状态刚变化 → 立刻打印一次（首次连接成功可马上看到 RSSI） */
        if (now != was_connected || first) {
            first         = false;
            was_connected = now;
            elapsed_s     = 0;
        } else if (elapsed_s < WIFI_STATUS_SEC) {
            continue;
        } else {
            elapsed_s = 0;
        }

        /* 最低栈余量（字节）。ESP-IDF 的返回值单位是字节，与上游 FreeRTOS 的「字」不同。 */
        unsigned ctrl_free   = (s_ctrl_task   != NULL)
                               ? (unsigned)uxTaskGetStackHighWaterMark(s_ctrl_task)   : 0u;
        unsigned status_free = (s_status_task != NULL)
                               ? (unsigned)uxTaskGetStackHighWaterMark(s_status_task) : 0u;

        if (now) {
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                ESP_LOGI(TAG, "[状态] 已连接  ssid=%s  ch=%u  rssi=%d dBm  "
                              "堆=%" PRIu32 " B  栈余量 ctrl=%u B status=%u B  运行=%" PRIu32 " s",
                         (const char *)ap.ssid,
                         (unsigned)ap.primary,
                         (int)ap.rssi,
                         (uint32_t)esp_get_free_heap_size(),
                         ctrl_free, status_free,
                         (uint32_t)(esp_timer_get_time() / 1000000));
            } else {
                ESP_LOGI(TAG, "[状态] 已连接（AP 详情暂不可读）  堆=%" PRIu32 " B  "
                              "栈余量 ctrl=%u B status=%u B",
                         (uint32_t)esp_get_free_heap_size(), ctrl_free, status_free);
            }
        } else {
            ESP_LOGW(TAG, "[状态] 未连接  堆=%" PRIu32 " B  "
                          "栈余量 ctrl=%u B status=%u B  运行=%" PRIu32 " s",
                     (uint32_t)esp_get_free_heap_size(),
                     ctrl_free, status_free,
                     (uint32_t)(esp_timer_get_time() / 1000000));
        }
    }
}

/* ========================== 对外：事件组句柄 ============================= */
/*
 * 上行任务靠它判断「能不能上网」。暴露句柄而不是暴露一个 bool，
 * 是因为调用方需要的是**阻塞等待**能力（没连上就等，连上了立刻干活），
 * 而 bool 快照只能读到过去的瞬间值。
 */
EventGroupHandle_t wifi_sta_event_group(void)
{
    return s_ev;
}

/* ============================== 初始化 =================================== */

static void wifi_init_sta(void)
{
    s_ev = xEventGroupCreate();
    configASSERT(s_ev != NULL);

    s_evt_queue = xQueueCreate(EVT_QUEUE_LEN, sizeof(wifi_evt_t));
    configASSERT(s_evt_queue != NULL);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_netif = esp_netif_create_default_wifi_sta();
    configASSERT(s_netif != NULL);

#if defined(CONFIG_WIFI_DISABLED_TEST)
    /* ★ 诊断开关（2026-10-27）：跳过 esp_wifi_init/start，不触发 phy 射频校准
     * 那一下电流冲击，用于验证「COM10 频繁掉线 = WiFi RF 拉垮 3.3V 轨、连带
     * CH340 掉线」的假设。事件组/队列/netif 已建好，依赖它们的上行任务会安全
     * 阻塞在 EV_WIFI_CONNECTED 上（portMAX_DELAY），不崩、不忙等。 */
    ESP_LOGW(TAG, "[TEST] CONFIG_WIFI_DISABLED_TEST=y：跳过 esp_wifi_init/start，"
                  "不触发射频校准电流冲击；仅保留事件组/上行壳");
    return;
#endif

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* 横幅放在 esp_wifi_init() 之后：esp_wifi_get_mac() 依赖 WiFi 已初始化 */
    print_banner();

    esp_event_handler_instance_t inst_any_id;
    esp_event_handler_instance_t inst_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                       ESP_EVENT_ANY_ID,
                                                       &wifi_event_handler,
                                                       NULL,
                                                       &inst_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                       IP_EVENT_STA_GOT_IP,
                                                       &wifi_event_handler,
                                                       NULL,
                                                       &inst_got_ip));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid     = WIFI_SSID,
            .password = WIFI_PASSWORD,
            /* 加密门槛：只接受比它更安全的 AP。
             * 若此值等于 OPEN 且密码长度 ≥ 8，驱动会自动提升为 WPA2。 */
            .threshold.authmode = WIFI_AUTH_THRESHOLD,
            /* WPA3：HUNT_AND_PECK 与 H2E 都允许 */
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    /* 先建任务再启动 WiFi：保证 STA_START 事件不会没人接。
       注意必须检查返回值 —— 栈开不出来时静默失败会让人查半天。 */
    BaseType_t ok1 = xTaskCreate(wifi_ctrl_task, "wifi_ctrl",
                                 CTRL_TASK_STACK_BYTES, NULL, 5, &s_ctrl_task);
    BaseType_t ok2 = xTaskCreate(wifi_status_task, "wifi_status",
                                 STATUS_TASK_STACK_BYTES, NULL, 4, &s_status_task);
    if (ok1 != pdPASS || ok2 != pdPASS) {
        ESP_LOGE(TAG, "任务创建失败: ctrl=%d status=%d（栈开不出来？）", (int)ok1, (int)ok2);
        return;
    }

    ESP_ERROR_CHECK(esp_wifi_start());
    s_wifi_started = true;

    /* ★ 限 WiFi 发射功率（2026-10-18 第三轮修正 —— 前两版都没生效，原因不同）。
     *
     * ⚠ 位置**必须**在 esp_wifi_start() 之后，这不是风格问题，是 API 契约：
     *   `esp_wifi_set_max_tx_power()` 官方允许的错误码里明确列了
     *   `ESP_ERR_WIFI_NOT_STARTED: WiFi is not started by esp_wifi_start`
     *   （`components/esp_wifi/include/esp_wifi.h`）。
     *   实测：把它写在 esp_wifi_init() 之后、start() 之前，
     *   实机日志得到 `WiFi 发射功率上限 10 dBm 设置结果: ESP_ERR_WIFI_NOT_STARTED,
     *   回读=0`，即**调用被拒、功率丝毫未变**，等于没改。
     *
     * ⚠ 但**这一步治不了这块板的欠压**，别指望它：欠压发生在
     *   `esp_wifi_init()` 内部 phy 校准时（日志顺序 `phy_init` → 紧接 `E BOD`），
     *   比这里早，start() 之后早没机会执行。真正够得到校准那一刻的只有
     *   **编译期 PHY init data**：`CONFIG_ESP_PHY_MAX_WIFI_TX_POWER=10`
     *   （写进 `components/esp_phy/esp32/phy_init_data.c` 的功率表，见 Kconfig range 10~20）
     *   + `CONFIG_ESP_PHY_REDUCE_TX_POWER=y`（phy_init.c:931：**上次复位是 BROWNOUT 就
     *   把整张表压到最低**）。两者本工程均已置位，判据读 `build/config/sdkconfig.h`。
     *
     * 这里保留运行时调用是**兜底**（覆盖 start 之后被驱动重新抬高的情形），
     * 失败只打日志、不 ESP_ERROR_CHECK：降不了功率不该让开机失败。
     * 单位 0.25 dBm：40 = 10 dBm（API 允许下限 2 dBm）。 */
    {
        esp_err_t pwr = esp_wifi_set_max_tx_power(40);
        int8_t got = 0;
        esp_wifi_get_max_tx_power(&got);   /* 回读实际生效值：别只信 set 的返回值 */
        if (pwr != ESP_OK) {
            ESP_LOGW(TAG, "发射功率限制失败: %s（继续启动）", esp_err_to_name(pwr));
        }
        ESP_LOGI(TAG, "WiFi 发射功率上限 10 dBm 设置结果: %s, 回读=%d (=%d.%02d dBm)",
                 esp_err_to_name(pwr), (int)got,
                 (int)got / 4, ((int)got % 4) * 25);
    }
}

/* ======================= 运行时开关（供 $?RADIO 控制） ======================= */

esp_err_t wifi_sta_enable(void)
{
    if (s_wifi_started) {
        return ESP_OK;                 /* 已开，幂等 */
    }
    esp_err_t rc = esp_wifi_start();
    if (rc == ESP_OK) {
        s_wifi_started = true;
        ESP_LOGI(TAG, "WiFi STA 已开启（控制任务将自动连接）");
    } else {
        ESP_LOGE(TAG, "esp_wifi_start 失败: %s", esp_err_to_name(rc));
    }
    return rc;
}

esp_err_t wifi_sta_disable(void)
{
    if (!s_wifi_started) {
        return ESP_OK;                 /* 已关，幂等 */
    }
    esp_wifi_disconnect();             /* 先断开，再 stop（官方建议顺序） */
    esp_err_t rc = esp_wifi_stop();
    if (rc == ESP_OK) {
        s_wifi_started = false;
        xEventGroupClearBits(s_ev, EV_CONNECTED);
        ESP_LOGI(TAG, "WiFi STA 已关闭");
    } else {
        ESP_LOGE(TAG, "esp_wifi_stop 失败: %s", esp_err_to_name(rc));
    }
    return rc;
}

bool wifi_sta_is_enabled(void)
{
    return s_wifi_started;
}

void app_main(void)
{
    /* SPI 从机是否起得来，供后面决定要不要把上行通道切到 SPI（见用了它的那段注释）。
     * 放函数内静态变量而不是全局：只有 app_main 用得上，也不污染外部符号。 */
    static bool spi_ready;

    /*
     * 0) 串口与日志**必须先于一切**。
     *    uplink_uart_init() 会装好帧口/日志口，并把 ESP_LOG 的输出重定向到日志口
     *    （见 uplink_uart.h 顶部：2026-10-09 实测 STM32 一直在读 console 日志，
     *     界面上的时间是从日志行里抠出来的）。放在 nvs_flash_init() 之前，
     *     帧口上就只剩 ROM bootloader 上电那一小段乱码了。
     */
    uplink_uart_init();

    /* 1) NVS：WiFi 驱动要往 NVS 存校准数据与配置 */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 空间不足或版本不兼容，擦除后重建");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* BT 模块就绪（无线电保持 OFF；若 BT_RADIO_SELFTEST=1 会顺跑一遍开/关自检）。
     * 必须在 nvs_flash_init() 之后：Bluedroid 依赖 NVS。 */
    bt_radio_init();

    /*
     * ★ SPI 从机**提前到 WiFi 之前**（2026-10-18）。
     *
     * 为什么改顺序：这块板在 `wifi_init_sta()` 的 phy 校准阶段会触发
     *   `E BOD: Brownout detector was triggered` 并反复复位（BOD 阈值已是最低档
     *   CONFIG_ESP_BROWNOUT_DET_LVL=0 ≈ 2.43 V，说明 3.3 V 真的塌了）。
     *   原顺序把 SPI 排在 WiFi 之后，于是 SPI 从机**一次都没起来过**。
     *
     * SPI 从机不依赖 WiFi / 事件组 / NVS（只配三只脚、初始化 SPI 外设、建一个钉在
     * CPU1 的任务），因此可以安全提前；提前之后即使 WiFi 阶段欠压重启，业务链路
     * 也已经上线，STM32 能收到 $RD 初始帧。
     *
     * 用的三只脚 SCK18/MOSI23/MISO19/CS4/READY21 都不在 strapping 脚上
     * （strapping = GPIO0/2/5/12/15）⇒ 开机瞬间不会被外部驱动拉偏，
     * 所以"提前"对启动模式没有副作用。任务钉在 CPU1、优先级 10，
     * 也在 WiFi 任务起来之前就位。
     *
     * ⚠ 失败只打日志，不影响后续 WiFi / 上行。
     * ⚠ `uplink_xport_set_spi(1)` **不在这里**——挪到下面 `uplink_start()` 之后，
     *   否则开机的 `$RD` 帧会在 SPI 已配置的情况下仍从 UART0 发出去（见那里的注释）。
     */
    if (spi_link_start() == ESP_OK) {
        spi_ready = true;
        ESP_LOGI(TAG, "SPI 业务链路已就绪（从机任务已在 CPU1 运行）");
    }

    wifi_init_sta();

    /* 上行链路：必须在 wifi_init_sta() 之后 —— 它要取事件组句柄，
       而事件组是 wifi_init_sta() 里创建的。 */
    uplink_start();

    /* ★ 切上行通道到 SPI：**必须排在 uplink_start() 之后**（2026-10-18 第二轮修正）。
     *   这一句原先紧跟在 spi_link_start() 后面，但 spilink 的发送侧只有在从机任务
     *   起来之后才有意义，而 `uplink_start()` 是建上行任务的地方 —— 顺序摆错的结果是
     *   "SPI 已接管"这句话被提前打出来，随后开机的 $RD 帧仍从 UART0 发出
     *   （`uplink_frame_write()` 只看 `g_xport_spi`，而它当时还是 0）。
     *   放在 uplink_start() 之后、`uplink_cmd_radio_broadcast()` 之前，
     *   开机的 $RD 初始帧就确实走 SPI 了。 */
    if (spi_ready) {
        uplink_xport_set_spi(1);
        ESP_LOGI(TAG, "SPI 业务链路已接管上行（替代 UART 帧口）");
    }

    /* 开机推一帧初始无线电状态（$RD,<wifi>,<bt>），让 STM32 设置页开关有正确初值。
     * 必须在 SPI 接管之后调用，否则这帧会走 UART 帧口而 STM32 已切到 SPI 读取。 */
    uplink_cmd_radio_broadcast();

    /* app_main 无需常驻：连接、状态维护、上行发送都在各自的后台任务里 */
    ESP_LOGI(TAG, "初始化完成，连接流程与上行链路已交给后台任务。");
}
