/*
 * 上行链路业务：NTP 校时 + 天气获取 + 周期发往 STM32H743
 * ============================================================================
 *
 *  目标：ESP32 连上 WiFi 后，把「准确时间」和「天气实况」通过 UART2 送给
 *        STM32H743，让 H7 侧不必自己实现 TCP/IP 栈。
 *
 *  ---------------------------------------------------------------------------
 *  数据来源（都是实测过的，不是照文档猜的）
 *  ---------------------------------------------------------------------------
 *  时间 : SNTP，默认服务器 ntp.aliyun.com（用户指定），备 time.pool.aliyun.com
 *         ESP-IDF v6.0.3 的 esp_netif_sntp_* 系列 API。
 *
 *  天气 : http://t.weather.sojson.com/api/weather/city/<城市码>
 *         城市码默认来自 Kconfig；2026-12-17 起可先按**公网 IP 归属地**
 *         自动选一个城市码（仅一次 HTTP，失败回退配置值）。
 *         —— 免 API key、明文 HTTP（省掉 TLS 的 ~40 KB 堆开销）、
 *            本机实测 0.13 s 返回 3.5 KB JSON。
 *         选它的过程见 docs/UPLINK-NTP-WEATHER.md：Open-Meteo 与 wttr.in
 *         在本机网络被 RST 拒绝，和风/高德/心知都要 key，只有它可用。
 *
 *  ---------------------------------------------------------------------------
 *  并发与内存纪律（与 wifi_sta.c 保持一致，改动前先读）
 *  ---------------------------------------------------------------------------
 *  1. **单任务、零共享状态**。本文件所有状态都是 uplink_task 的局部变量或
 *     文件静态变量且只有本任务访问，因此不需要任何加锁。
 *     与 WiFi 之间唯一的耦合是事件组的 EV_WIFI_CONNECTED 位（只读）。
 *
 *  2. **本任务代码零动态分配**。HTTP 响应落在文件静态缓冲 s_resp[]（BSS，
 *     不占任务栈）；解析结果拷进静态结构 s_wx。
 *     注意：esp_http_client 组件内部仍会 malloc/free，那是 IDF 组件的行为
 *     （连接、TLS、解析器都要堆），不是本任务代码引入的；它随 cleanup 释放。
 *
 *  3. **回调不阻塞**：本文件不注册任何事件回调，SNTP 同步用
 *     esp_netif_sntp_sync_wait() 同步等待（带超时），不在回调里做事。
 *
 *  4. **栈尺寸实测后定**：初值 4096 是**待实测的占位值**，
 *     烧录后读串口打印的「栈余量 uplink=..B」再收敛，规则同 wifi_sta.c
 *     （峰值 ×2、对齐 256 字节）。
 * ============================================================================
 */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_http_client.h"
#include "esp_wifi.h"
#include "lwip/ip4_addr.h"

#include "wifi_sta.h"
#include "uplink_protocol.h"
#include "uplink_uart.h"
#include "uplink_cmd.h"

static const char *TAG = "uplink";

/* ----------------------------- 编译期配置 -------------------------------- */

#define CITY_CODE        CONFIG_UPLINK_CITY_CODE
#define GEOIP_ENABLE     CONFIG_UPLINK_GEOIP_ENABLE
#define GEOIP_URL        CONFIG_UPLINK_GEOIP_URL
#define GEOIP_TIMEOUT_MS CONFIG_UPLINK_GEOIP_TIMEOUT_MS
#define TIME_PERIOD_S    CONFIG_UPLINK_TIME_INTERVAL_S
#define WEATHER_PERIOD_S CONFIG_UPLINK_WEATHER_INTERVAL_S
/* 缓存天气的重推间隔（0 = 不重推）。见 Kconfig 的说明：
   对端复位后不必干等 30 分钟才等到下一帧 $WD。 */
#define WEATHER_REPUSH_S CONFIG_UPLINK_WEATHER_REPUSH_S
/* WiFi 状态帧（$WF）的周期重发间隔（秒）。
 * ⚠ 为什么必须周期性发：原来只在「连上 / 断开」两个**事件**时发一帧，
 *   于是 STM32 单独复位一次（ESP32 一直在跑、WiFi 状态没变 ⇒ 不产生事件）
 *   就永远收不到 $WF，状态栏那个 WiFi 图标会一直停在"未知"（暗轮廓）
 *   —— 实测复位后 5 分钟仍 g_net_wf_pkts=0。屏幕上"不知道"和"没连上"
 *   长得不一样，但两者都不是"已连接"，用户只会当成没网。
 *   与天气的 WEATHER_REPUSH_S 是同一个道理：对端会复位，周期重发才兜得住。
 * 30 s 的代价：一帧约 40 字节 @921600 ≈ 0.4 ms，可忽略；顺带让 RSSI
 *   （信号格数）也能跟着刷新，而不只在上电那一刻定死。 */
#define WIFI_PERIOD_S    30
#define NTP_SERVER       CONFIG_UPLINK_NTP_SERVER
#define NTP_SERVER_BAK   CONFIG_UPLINK_NTP_SERVER_BACKUP

/* HTTP 响应缓冲。sojson 实测 3.5 KB，留一倍余量应对字段变长。
   放在文件作用域（BSS），**不占任务栈**，也避免任务运行期 malloc。 */
#define RESP_CAP         6144
static char s_resp[RESP_CAP];
static int  s_resp_len;      /* 已累积的字节数；只被 uplink_task 使用 */

/*
 * HTTP body 收集器 —— 在事件回调里累积，这是 IDF v6 官方示例的做法。
 *
 * 为什么不「esp_http_client_perform() 之后再 esp_http_client_read()」：
 *   实测那样读到 0 字节（日志显示「响应体为空」），perform() 已经把响应
 *   消费掉了。官方 esp_http_client_example.c 是在 HTTP_EVENT_ON_DATA 里
 *   往 user_data 累积的，照它改才拿得到数据。
 *
 * 回调纪律：这里只做 memcpy，不阻塞、不调任何耗时 API。
 * 并发安全：请求由 uplink_task 同步发起，期间没有别的任务碰这两个变量。
 */
static esp_err_t http_body_collector(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    if (evt->data_len <= 0) {
        return ESP_OK;
    }

    int room = (int)sizeof(s_resp) - 1 - s_resp_len;
    if (room <= 0) {
        return ESP_OK;      /* 缓冲满，丢弃后续（已够解析用） */
    }
    int copy = (evt->data_len < room) ? evt->data_len : room;
    memcpy(s_resp + s_resp_len, evt->data, (size_t)copy);
    s_resp_len    += copy;
    s_resp[s_resp_len] = '\0';
    return ESP_OK;
}

/*
 * 任务栈（字节）—— 由 uxTaskGetStackHighWaterMark() **实测收敛**得出：
 *
 *   实测条件（logs/monitor-20261008-222314.log）：
 *     完整走通「连 WiFi → SNTP 校时 → HTTP 拉天气(4080 B) → 解析 → 组帧发送」
 *     这一条最深的调用路径，并连续运行 60 s。
 *
 *   分配 4096 B，实测最低余量 2064 B → 峰值用量 = 4096 − 2064 = **2032 B**
 *
 * 取值规则（与 wifi_sta.c 一致）：**峰值 ×2，向上对齐到 256 字节**
 *     2032 × 2 = 4064 → 4096      ← 当前值，即收敛结果
 * 余量约 50%，用于覆盖本次未走到的分支（HTTP 失败重试、SNTP 超时日志等）。
 *
 * ESP-IDF 的 uxTaskGetStackHighWaterMark() 返回**字节**，
 * 与上游 FreeRTOS 返回「字」不同（task.h:1495-1510），不要乘 4。
 */
#define UPLINK_TASK_STACK_BYTES   4096

/* 栈水位打印间隔（秒）。1 秒一次会把日志刷满，30 秒足够观察趋势。 */
#define STACK_LOG_PERIOD_S        30

/* SNTP 同步等待上限。超时不致命：下一轮循环会重试。 */
#define SNTP_WAIT_TICKS  pdMS_TO_TICKS(15000)

/* ------------------------------ 天气数据 --------------------------------- */

typedef struct {
    bool     valid;        /* 是否拿满了一次有效数据 */
    int      temp_x10;     /* 温度 ×10（203 → 20.3 ℃） */
    int      rh;           /* 相对湿度 % */
    int      pm25;         /* -1 = 无数据 */
    int      aqi;          /* -1 = 无数据 */
    int      code;         /* 天气数字码 */
    char     text[24];     /* 天气文本（UTF-8） */
    char     city[24];     /* 城市名（UTF-8） */
    int      high_x10;     /* 今日最高温 ×10；-999 = 无数据 */
    int      low_x10;      /* 今日最低温 ×10；-999 = 无数据 */
} weather_t;

static weather_t s_wx;   /* 只被 uplink_task 读写 */

/* 当前默认城市的 sojson 码。开机后若归属地解析成功会被替换；
 * 初值取 Kconfig，保证解析失败时行为与旧固件完全一致。 */
static char s_city_code[16] = CONFIG_UPLINK_CITY_CODE;
static bool s_geo_done;      /* 每次启动只查一次，失败也不反复打接口 */

/* JSON 辅助函数在下方定义；这里给归属地解析一个前置声明。 */
static bool json_get_str(const char *json, const char *key, char *out, size_t cap);
static int  wx_temp_from_text(const char *s);   /* sojson「高温 9℃」→ 90 */

/* 公网 IP 归属地 city → sojson 城市码。
 * 城市码均经 sojson 逐个 HTTP 200 + cityInfo.city 核对（2026-12-17）；
 * 只收国内主要城市，查不到就回退 CITY_CODE —— 不猜码。
 * 匹配用 strstr：接口带 lang=zh-CN 时返回「北京市 / 广州市」，
 * 少数出口返回「北京 / Guangzhou」，前者能匹配，后者落回退。 */
typedef struct {
    const char *key;          /* 城市名（可带“市”后缀） */
    const char *code;         /* sojson 城市码 */
} city_code_map_t;

static const city_code_map_t s_city_map[] = {
    {"北京",   "101010100"}, {"上海",   "101020100"},
    {"广州",   "101280101"}, {"深圳",   "101280601"},
    {"杭州",   "101210101"}, {"成都",   "101270101"},
    {"西安",   "101110101"}, {"重庆",   "101040100"},
    {"武汉",   "101200101"}, {"南京",   "101190101"},
    {"天津",   "101030100"}, {"郑州",   "101180101"},
    {"长沙",   "101250101"}, {"青岛",   "101120201"},
    {"济南",   "101120101"}, {"合肥",   "101220101"},
    {"福州",   "101230101"}, {"厦门",   "101230201"},
    {"昆明",   "101290101"}, {"贵阳",   "101260101"},
    {"南宁",   "101300101"}, {"柳州",   "101300301"},
    {"来宾",   "101300401"}, {"桂林",   "101300501"},
    {"梧州",   "101300601"}, {"贺州",   "101300701"},
    {"贵港",   "101300801"}, {"玉林",   "101300901"},
    {"百色",   "101301001"}, {"钦州",   "101301101"},
    {"河池",   "101301201"}, {"北海",   "101301301"},
    {"防城港", "101301401"}, {"海口",   "101310101"},
    {"兰州",   "101160101"}, {"乌鲁木齐", "101130101"},
    {"沈阳",   "101070101"}, {"长春",   "101060101"},
    {"哈尔滨", "101050101"}, {"石家庄", "101090101"},
    {"太原",   "101100101"}, {"南昌",   "101240101"},
};

/*
 * 查一次公网 IP 归属地，把 s_city_code 换成匹配到的城市码。
 *
 * 纪律：
 *   - 只在 uplink_task 里同步调用，s_resp[] 仍是该任务的私有缓冲；
 *   - 返回前必 esp_http_client_cleanup()，任何失败路径都不阻塞重试；
 *   - 公网出口 IP 可能是 NAT / VPN，定位只到城市级，查不到一律回退配置值。
 */
static void geoip_resolve_once(void)
{
    if (!GEOIP_ENABLE || s_geo_done) {
        return;
    }
    s_geo_done = true;   /* 先置位：失败也不在每次 WiFi 重连时反复请求 */

    const esp_http_client_config_t cfg = {
        .url         = GEOIP_URL,
        .method      = HTTP_METHOD_GET,
        .timeout_ms  = GEOIP_TIMEOUT_MS,
        .buffer_size = 1024,
        .user_agent  = "esp32-uplink/1.0",
        .event_handler = http_body_collector,
        .user_data   = s_resp,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        ESP_LOGW(TAG, "归属地查询：http client 初始化失败，使用城市码 %s", s_city_code);
        return;
    }

    s_resp_len = 0;
    s_resp[0]  = '\0';
    esp_err_t err = esp_http_client_perform(cli);
    int code = esp_http_client_get_status_code(cli);
    if (err != ESP_OK || code != 200 || s_resp_len == 0) {
        ESP_LOGW(TAG, "归属地查询失败（err=%s status=%d bytes=%d），使用城市码 %s",
                 esp_err_to_name(err), code, s_resp_len, s_city_code);
        esp_http_client_cleanup(cli);
        return;
    }

    char st[16] = "", city[32] = "";
    bool ok = json_get_str(s_resp, "status", st, sizeof(st)) &&
              strcmp(st, "success") == 0 &&
              json_get_str(s_resp, "city", city, sizeof(city));
    if (!ok) {
        ESP_LOGW(TAG, "归属地响应无 city（status=%s），使用城市码 %s", st, s_city_code);
        esp_http_client_cleanup(cli);
        return;
    }

    for (size_t i = 0; i < sizeof(s_city_map) / sizeof(s_city_map[0]); ++i) {
        if (strstr(city, s_city_map[i].key) != NULL) {
            snprintf(s_city_code, sizeof(s_city_code), "%s", s_city_map[i].code);
            ESP_LOGI(TAG, "公网 IP 归属地: %s → 天气城市 %s（%s）",
                     city, s_city_code, s_city_map[i].key);
            esp_http_client_cleanup(cli);
            return;
        }
    }
    ESP_LOGW(TAG, "归属地城市「%s」不在映射表，回退城市码 %s", city, s_city_code);
    esp_http_client_cleanup(cli);
}


/* ========================== JSON 极简字段提取 ============================ */
/*
 * 为什么不用 cJSON：ESP-IDF v6.0.3 **不再自带 json 组件**
 * （components/json 已移除，需走组件管理器联网拉取）。
 * 而这里只需要从一个结构固定的 3.5 KB 响应里取 7 个字段，
 * 为它引入一个带 malloc 的解析库既不划算，也违反本任务的内存纪律。
 * 所以写一个只认 `"key": value` 形式的提取器，零分配、零依赖。
 *
 * 局限（明确说出来）：不支持转义字符与嵌套取值。
 * 对本接口足够——实测响应里这些字段都是裸值。
 */

/* 找到 `"key":` 之后的值起始位置；找不到返回 NULL */
static const char *json_locate(const char *json, const char *key)
{
    char needle[48];
    int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || n >= (int)sizeof(needle)) {
        return NULL;
    }

    const char *p = strstr(json, needle);
    if (p == NULL) {
        return NULL;
    }
    p += (size_t)n;

    const char *c = strchr(p, ':');
    if (c == NULL) {
        return NULL;
    }
    c++;
    while (*c == ' ' || *c == '\t' || *c == '\r' || *c == '\n') {
        c++;
    }
    return c;
}

/* 取字符串值（自动去掉两侧引号） */
static bool json_get_str(const char *json, const char *key, char *out, size_t cap)
{
    const char *v = json_locate(json, key);
    if (v == NULL || *v != '"') {
        return false;
    }
    v++;

    size_t i = 0;
    while (*v != '\0' && *v != '"' && (i + 1) < cap) {
        out[i++] = *v++;
    }
    out[i] = '\0';
    return i > 0;
}

/* 取数值（不含引号的裸数字） */
static bool json_get_num(const char *json, const char *key, double *out)
{
    const char *v = json_locate(json, key);
    if (v == NULL || *v == '"') {
        return false;
    }
    char  *end = NULL;
    double d   = strtod(v, &end);
    if (end == v) {
        return false;      /* 不是数字 */
    }
    *out = d;
    return true;
}

/* ============================ 天气拉取 =================================== */

/*
 * 拉一次天气。成功则把结果写进 *out（**不碰 s_wx**）。
 * 返回 true 表示本次拿到了有效数据。
 *
 * ⚠ 为什么把 city_code 变成参数（2026-10-10）：
 *   天气 app 要显示**多个城市**，而 $WD 只有默认城市那一城。
 *   这里抽成「给任意城市码取一次」，默认城市就退化成
 *   weather_fetch_city(CITY_CODE, &s_wx) 一次调用，老的周期逻辑一行不改。
 *
 * ⚠ **只被 uplink_task 调用**：s_resp[] 是本任务的私有缓冲（见文件头纪律 1），
 *   把这个函数暴露给别的任务会破坏「零共享状态」。跨任务请照老样子传事件位。
 */
static bool weather_fetch_city(const char *city_code, weather_t *out)
{
    if (city_code == NULL || city_code[0] == '\0' || out == NULL) {
        return false;
    }

    char url[192];
    int  n = snprintf(url, sizeof(url),
                      "http://t.weather.sojson.com/api/weather/city/%s", city_code);
    if (n < 0 || n >= (int)sizeof(url)) {
        ESP_LOGE(TAG, "URL 组不出来（城市码太长？）");
        return false;
    }

    s_resp_len = 0;
    s_resp[0]  = '\0';

    const esp_http_client_config_t cfg = {
        .url          = url,
        .method       = HTTP_METHOD_GET,
        .timeout_ms   = 10000,
        .buffer_size  = 2048,
        .user_agent   = "esp32-uplink/1.0",
        .event_handler = http_body_collector,
        .user_data     = s_resp,      /* 回调里往这里累积 */
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        ESP_LOGE(TAG, "esp_http_client_init() 失败");
        return false;
    }

    bool ok = false;
    esp_err_t err = esp_http_client_perform(cli);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "HTTP 请求失败: %s", esp_err_to_name(err));
        goto done;
    }

    int     status = esp_http_client_get_status_code(cli);
    int64_t clen   = esp_http_client_get_content_length(cli);
    ESP_LOGI(TAG, "HTTP status=%d  content_length=%" PRId64 "  回调累积=%d 字节",
             status, clen, s_resp_len);

    if (status != 200) {
        ESP_LOGW(TAG, "HTTP 状态码 %d（非 200）", status);
        goto done;
    }

    if (s_resp_len == 0) {
        ESP_LOGW(TAG, "响应体为空（事件回调没收到任何数据）");
        goto done;
    }

    ESP_LOGI(TAG, "天气响应 %d 字节，开始解析", s_resp_len);

    /* --- 提取字段 --- */
    char   tmp[32];
    double num = 0;

    weather_t w = {
        .valid    = false,
        .temp_x10 = 0,
        .rh       = -1,
        .pm25     = -1,
        .aqi      = -1,
        .code     = 99,
        .text     = "",
        .city     = "",
        .high_x10 = -999,
        .low_x10  = -999,
    };

    /* 温度：data.wendu 形如 "20.0" */
    if (json_get_str(s_resp, "wendu", tmp, sizeof(tmp))) {
        w.temp_x10 = (int)(strtod(tmp, NULL) * 10.0);
    }

    /* 湿度：data.shidu 形如 "47%" —— atoi 会在 '%' 处停下，正好取到数值 */
    if (json_get_str(s_resp, "shidu", tmp, sizeof(tmp))) {
        w.rh = atoi(tmp);
    }

    /* PM2.5 与 AQI 是裸数字 */
    if (json_get_num(s_resp, "pm25", &num)) {
        w.pm25 = (int)num;
    }
    if (json_get_num(s_resp, "aqi", &num)) {
        w.aqi = (int)num;
    }

    /* 天气文本：forecast[0].type（响应里第一个 "type" 即今天） */
    if (json_get_str(s_resp, "type", w.text, sizeof(w.text))) {
        w.code = weather_code_from_text(w.text);
    }

    /* 今日高低温：forecast[0].high / .low，json_get_str 取第一个匹配即今天 */
    if (json_get_str(s_resp, "high", tmp, sizeof(tmp))) {
        int v = wx_temp_from_text(tmp);
        if (v != -999) w.high_x10 = v * 10;
    }
    if (json_get_str(s_resp, "low", tmp, sizeof(tmp))) {
        int v = wx_temp_from_text(tmp);
        if (v != -999) w.low_x10 = v * 10;
    }

    /* 城市名（cityInfo.city） */
    json_get_str(s_resp, "city", w.city, sizeof(w.city));

    /* 判定：至少要有温度或天气文本之一，否则当作无效 */
    if (w.temp_x10 == 0 && w.text[0] == '\0') {
        ESP_LOGW(TAG, "解析结果为空，判定本次无效（接口结构可能变了）");
        goto done;
    }

    *out = w;
    out->valid = true;
    ok = true;

    ESP_LOGI(TAG, "天气: %s  温度 %.1f C  高 %.1f / 低 %.1f C  湿度 %d%%  PM2.5 %d  AQI %d  %s(code=%d)",
             out->city[0] ? out->city : "?",
             out->temp_x10 / 10.0,
             out->high_x10 / 10.0, out->low_x10 / 10.0,
             out->rh, out->pm25, out->aqi,
             out->text, out->code);

done:
    esp_http_client_cleanup(cli);
    return ok;
}

/* sojson 的 forecast[0].high/low 形如「高温 9℃」「低温 6℃」：
 * 开头是中文，atoi 会直接返回 0，必须先跳到第一个数字再取。
 * 取不到返回 -999（哨兵），由对端显示为「--」。 */
static int wx_temp_from_text(const char *s)
{
    const char *p = s;
    while (*p && (*p < '0' || *p > '9')) {
        if (*p == '-') break;
        p++;
    }
    if (*p == '\0') return -999;
    return atoi(p);        /* 摄氏度整数，调用处 ×10 存 */
}

/* 拉**默认城市**（Kconfig 的 CONFIG_UPLINK_CITY_CODE），结果进 s_wx。 */
static bool weather_fetch(void)
{
    return weather_fetch_city(s_city_code, &s_wx);
}

/*
 * 逐城天气帧 $WX,<citykey>,<temp_x10>,<rh>,<pm25>,<aqi>,<code>,<text>
 * —— $?WEA,<城市码> 的应答，与 $WD 字段一致、只多一个城市码。
 *
 * 为什么**回传城市码**：STM32 一次只问一个城市（它的命令通道是半双工问答式），
 * 靠这个字段把响应对上它当初问的那一城。没有它的话，一旦某一城超时，
 * 后面到的帧就会被记到错的城市上，而且看不出错了。
 */
static void send_weather_city_frame(const weather_t *w, const char *citykey)
{
    char body[160];
    char frame[FRAME_MAX_LEN];
    snprintf(body, sizeof(body), "%s,%d,%d,%d,%d,%d,%s",
             citykey, w->temp_x10, w->rh, w->pm25, w->aqi,
             w->code, w->text);

    if (frame_build(frame, sizeof(frame), FRM_WEATH_X, body) < 0) {
        ESP_LOGW(TAG, "逐城天气帧组帧失败（缓冲不足）");
        return;
    }

    uplink_uart_send(frame);
    /* 同上：只描述内容，不打印帧原文 */
    ESP_LOGI(TAG, "→ STM32  逐城天气帧 %s  %.1f C  code=%d  %s",
             citykey, w->temp_x10 / 10.0, w->code, w->text);
}

/* ====================== 逐城天气请求邮箱（命令任务 → 本任务）======================
 *
 * 为什么是「一个槽位的邮箱」而不是队列：STM32 侧是**一次只问一个城市**的
 * （发一帧、等 $WX 或超时、再发下一帧），所以同一时刻最多只有一个待办。
 * 用 4 KB 的队列去装一个 10 字节的城市码，是把简单问题复杂化。
 *
 * 并发：写方只有命令任务、读方只有 uplink_task 的循环体，且用事件位
 * （CMD_EV_WEATHER_CITY）做「信箱非空」的信号 —— 与 CMD_EV_WEATHER_NOW
 * 完全同一套纪律，不引入任何锁。
 * ⚠ 命令任务写完才置位、本任务先清位再读，顺序不能反。
 */
#define CITY_KEY_CAP    16
static char s_req_city[CITY_KEY_CAP];

/* 命令任务调用：登记一个待取城市。已在忙（上一个还没被消费）时返回 false，
 * 让命令任务回 $!RS,WEA,0（不受理）而不是把上一个请求悄悄覆盖掉。 */
bool time_weather_request_city(const char *citykey)
{
    if (citykey == NULL || citykey[0] == '\0') {
        return false;
    }
    size_t n = strlen(citykey);
    if (n >= CITY_KEY_CAP) {
        return false;
    }

    EventGroupHandle_t cev = uplink_cmd_event_group();
    if (cev == NULL) {
        return false;
    }
    /* 还在忙 → 不覆盖，让对方稍后重试（STM32 侧本来就有超时重扫） */
    if ((xEventGroupGetBits(cev) & CMD_EV_WEATHER_CITY) != 0) {
        return false;
    }

    memcpy(s_req_city, citykey, n + 1);
    xEventGroupSetBits(cev, CMD_EV_WEATHER_CITY);
    return true;
}

/* ============================== SNTP 校时 ================================ */

static bool sntp_inited;

/* 启动（或重启）SNTP 并等待同步。返回 true 表示时间已同步。 */
static bool time_sync_once(void)
{
    if (!sntp_inited) {
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
            2, ESP_SNTP_SERVER_LIST(NTP_SERVER, NTP_SERVER_BAK));
        cfg.start = false;      /* 先 init，再显式 start，便于重连后重启 */

        esp_err_t err = esp_netif_sntp_init(&cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_netif_sntp_init() 失败: %s", esp_err_to_name(err));
            return false;
        }
        sntp_inited = true;
        ESP_LOGI(TAG, "SNTP 已初始化: %s / %s", NTP_SERVER, NTP_SERVER_BAK);
    }

    esp_err_t err = esp_netif_sntp_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_netif_sntp_start() 返回 %s", esp_err_to_name(err));
    }

    err = esp_netif_sntp_sync_wait(SNTP_WAIT_TICKS);
    if (err == ESP_OK) {
        return true;
    }
    if (err == ESP_ERR_TIMEOUT) {
        ESP_LOGW(TAG, "SNTP 同步超时（15 s），稍后重试");
    } else {
        ESP_LOGW(TAG, "SNTP 同步未成功: %s", esp_err_to_name(err));
    }
    return false;
}

/* ============================== 组帧发送 ================================= */

static void send_time_frame(void)
{
    time_t    now = time(NULL);
    struct tm tm_local;
    localtime_r(&now, &tm_local);

    char date[16];
    char hms[16];
    strftime(date, sizeof(date), "%Y-%m-%d", &tm_local);
    strftime(hms,  sizeof(hms),  "%H:%M:%S", &tm_local);

    /* tm_wday: 0=周日。转成 ISO 8601 的 1=周一 .. 7=周日 */
    int iso_wday = (tm_local.tm_wday == 0) ? 7 : tm_local.tm_wday;

    char body[96];
    char frame[FRAME_MAX_LEN];
    snprintf(body, sizeof(body), "%lld,%s,%s,%d",
             (long long)now, date, hms, iso_wday);

    if (frame_build(frame, sizeof(frame), FRM_TIME, body) < 0) {
        ESP_LOGW(TAG, "时间帧组帧失败（缓冲不足）");
        return;
    }

    uplink_uart_send(frame);
    /*
     * ⚠ 日志里**绝不能打印整帧**（曾经写成 "... | %s", frame）。
     * 那会让日志文本里出现一个完整的 "$DT,...*HH"，看起来像"发了两遍帧"；
     * 更糟的是 2026-10-09 实测发现 STM32 侧的 PC7 当时接的是 console 口，
     * 界面上的时间竟是从这条日志行里抠出来的（靠"取最后一个 $"兜底）。
     * 日志只描述"发了什么类型、内容是什么"，**不复述帧原文**。
     */
    ESP_LOGI(TAG, "→ STM32  时间帧 %s %s（周%d）", date, hms, iso_wday);
}

static void send_weather_frame(void)
{
    if (!s_wx.valid) {
        return;
    }

    char body[128];
    char frame[FRAME_MAX_LEN];
    /* v1.2：$WD 末尾追加今日高低温（×10，-999=无）。
     * 字段顺序：temp,rh,pm25,aqi,code,text,city,high,low。
     * 旧 STM32 只读前 7 个字段，多出来的两个会被忽略。 */
    snprintf(body, sizeof(body), "%d,%d,%d,%d,%d,%s,%s,%d,%d",
             s_wx.temp_x10, s_wx.rh, s_wx.pm25, s_wx.aqi,
             s_wx.code, s_wx.text, s_wx.city[0] ? s_wx.city : "-",
             s_wx.high_x10, s_wx.low_x10);

    if (frame_build(frame, sizeof(frame), FRM_WEATH, body) < 0) {
        ESP_LOGW(TAG, "天气帧组帧失败（缓冲不足）");
        return;
    }

    uplink_uart_send(frame);
    /* 同上：只描述内容，不打印帧原文 */
    ESP_LOGI(TAG, "→ STM32  天气帧 %.1f C  湿度 %d%%  code=%d  %s",
             s_wx.temp_x10 / 10.0, s_wx.rh, s_wx.code, s_wx.text);
}

static void send_wifi_frame(bool up)
{
    char  ip[16]  = "0.0.0.0";
    int   rssi    = 0;

    if (up) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi = ap.rssi;
        }
        esp_netif_ip_info_t info;
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif != NULL && esp_netif_get_ip_info(netif, &info) == ESP_OK) {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
        }
    }

    char body[64];
    char frame[FRAME_MAX_LEN];
    snprintf(body, sizeof(body), "%d,%s,%d", up ? 1 : 0, ip, rssi);

    if (frame_build(frame, sizeof(frame), FRM_WIFI, body) < 0) {
        return;
    }
    uplink_uart_send(frame);
    /* 同上：只描述内容，不打印帧原文 */
    ESP_LOGI(TAG, "→ STM32  WiFi 帧 up=%d  ip=%s  rssi=%d", up ? 1 : 0, ip, rssi);
}

/* ============================== 主任务 =================================== */

static TaskHandle_t s_uplink_task;

static void uplink_task(void *arg)
{
    (void)arg;
    EventGroupHandle_t ev = wifi_sta_event_group();

    bool   time_ok       = false;
    bool   wx_ever_ok    = false;
    uint32_t sec_since_time = 0;
    uint32_t sec_since_wx   = 0;   /* 用一个大初值实现「首次立刻拉」 */
    uint32_t sec_since_repush = 0; /* 缓存天气重推计时（P1 的免接线兜底） */
    uint32_t sec_since_wf     = 0; /* WiFi 帧周期重发计时（对端复位兜底，见 WIFI_PERIOD_S） */
    uint32_t sec_since_stacklog = 0;

    for (;;) {
        /* ---------- 阶段 1：等 WiFi 连上 ---------- */
        ESP_LOGI(TAG, "等待 WiFi 连接 ...");
        xEventGroupWaitBits(ev, EV_WIFI_CONNECTED,
                            pdFALSE, pdTRUE, portMAX_DELAY);

        ESP_LOGI(TAG, "WiFi 已连接，启动上行链路");
        send_wifi_frame(true);
        geoip_resolve_once();   /* 公网 IP 归属地 → 天气城市码（只一次，失败回退） */

        /* ---------- 阶段 2：校时 ---------- */
        if (!time_ok) {
            time_ok = time_sync_once();
            if (time_ok) {
                time_t now = time(NULL);
                struct tm tmv;
                localtime_r(&now, &tmv);
                char buf[32];
                strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
                ESP_LOGI(TAG, "NTP 校时成功（%s）: %s", NTP_SERVER, buf);
                sec_since_time = TIME_PERIOD_S;   /* 立刻发一帧 */
                sec_since_wx   = WEATHER_PERIOD_S; /* 立刻拉一次 */
            }
        }

        /* ---------- 阶段 3：连着就周期发 ---------- */
        while ((xEventGroupGetBits(ev) & EV_WIFI_CONNECTED) != 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));

            if (!time_ok) {
                /* 之前没同步成功，趁在线再试一次（每轮最多 15 s） */
                time_ok = time_sync_once();
                continue;
            }

            if (++sec_since_time >= TIME_PERIOD_S) {
                sec_since_time = 0;
                send_time_frame();
            }

            /* WiFi 状态帧：周期性重发（不只是连上/断开时发）。
             * 理由见 WIFI_PERIOD_S 的注释 —— 对端单独复位后要靠它把
             * 状态栏的 WiFi 图标点亮，否则会永远停在"未知"。 */
            if (++sec_since_wf >= WIFI_PERIOD_S) {
                sec_since_wf = 0;
                send_wifi_frame(true);
            }

            /*
             * 命令通道：「立刻拉一次天气」（P1）
             * ------------------------------------------------------------------
             * 为什么需要它：STM32 复位一次，屏幕上的天气就要干等最多 30 分钟
             * （本任务的 30 分钟计时不受对端复位影响）。有了 $?WEA，H7 开机
             * 主动问一次就能马上拿到。
             *
             * 为什么只置事件位、不在这里直接调 weather_fetch()：
             *   命令任务设置了 CMD_EV_WEATHER_NOW，而 s_resp/s_wx 是**本任务**
             *   的私有状态（见本文件顶部的「单任务、零共享状态」纪律）。
             *   跨任务只传一个位，取数、组帧、发送仍全部留在本任务里，
             *   因此不需要任何加锁。
             */
            EventGroupHandle_t cev = uplink_cmd_event_group();
            if (cev != NULL &&
                (xEventGroupWaitBits(cev, CMD_EV_WEATHER_NOW,
                                     pdTRUE, pdFALSE, 0) & CMD_EV_WEATHER_NOW) != 0)
            {
                ESP_LOGI(TAG, "对端请求天气 → 立刻拉取（不等 30 分钟周期）");
                if (weather_fetch()) {
                    wx_ever_ok = true;
                    send_weather_frame();
                }
                sec_since_wx     = 0;  /* 重新计时，别让周期在请求后 1 s 又触发 */
                sec_since_repush = 0;
            }

            /*
             * 命令通道：「给我某一城的天气」（$?WEA,<城市码>）
             * ------------------------------------------------------------------
             * 与上面那条同构，区别在于**城市码由对端指定**、结果进局部 w
             * 而不是 s_wx —— 逐城查询不应该改写「默认城市」的缓存，
             * 否则桌面/控制中心的天气会被天气 app 翻页顺手改掉。
             */
            if (cev != NULL &&
                (xEventGroupWaitBits(cev, CMD_EV_WEATHER_CITY,
                                     pdTRUE, pdFALSE, 0) & CMD_EV_WEATHER_CITY) != 0)
            {
                weather_t w = { 0 };
                ESP_LOGI(TAG, "对端请求逐城天气 → 城市码 %s", s_req_city);
                if (weather_fetch_city(s_req_city, &w) && w.valid) {
                    send_weather_city_frame(&w, s_req_city);
                } else {
                    ESP_LOGW(TAG, "逐城天气取失败：%s", s_req_city);
                }
            }

            /*
             * 重推缓存天气：不请求接口，只是把 s_wx 再发一遍。
             * 解决"对端复位后要干等 30 分钟"——这是命令通道接上线之前
             * 唯一不依赖新接线的手段（见 Kconfig 里的现状说明）。
             */
#if WEATHER_REPUSH_S > 0
            if (s_wx.valid && ++sec_since_repush >= WEATHER_REPUSH_S) {
                sec_since_repush = 0;
                send_weather_frame();
            }
#endif

            if (++sec_since_wx >= WEATHER_PERIOD_S) {
                sec_since_wx = 0;
                if (weather_fetch()) {
                    wx_ever_ok = true;
                    sec_since_repush = 0;   /* 刚发过，别紧接着再重推一次 */
                    send_weather_frame();
                } else if (!wx_ever_ok) {
                    /* 一次都没成功过：10 秒后重试，别等满一个周期 */
                    sec_since_wx = (WEATHER_PERIOD_S > 10)
                                   ? (WEATHER_PERIOD_S - 10) : 0;
                    ESP_LOGW(TAG, "天气还没拿到过，10 s 后重试");
                }
            }

            /* 栈水位（字节）与堆余量，每 STACK_LOG_PERIOD_S 秒一次 */
            if (++sec_since_stacklog >= STACK_LOG_PERIOD_S) {
                sec_since_stacklog = 0;
                ESP_LOGI(TAG, "栈余量 uplink=%u B  堆=%" PRIu32 " B",
                         (unsigned)uxTaskGetStackHighWaterMark(NULL),
                         (uint32_t)esp_get_free_heap_size());
            }
        }

        /* ---------- 阶段 4：断开 → 回阶段 1 ---------- */
        ESP_LOGW(TAG, "WiFi 断开，暂停上行；重连后自动恢复");
        send_wifi_frame(false);
        time_ok = false;
    }
}

/* ============================== 对外启动 ================================= */

void uplink_start(void)
{
    /*
     * 时区必须在取本地时间之前设好。
     * "CST-8" 是 POSIX TZ 写法：CST 是时区名，-8 表示 **UTC+8**
     * （POSIX 的符号与直觉相反）。写法取自 IDF 官方 sntp 示例 line 114。
     * 中国不使用夏令时，因此不需要 M3.2.0 那类规则。
     */
    setenv("TZ", "CST-8", 1);
    tzset();

    uplink_uart_init();

    /* 命令通道（STM32 → ESP32）。必须在 wifi_init_sta() 之后
       —— 它要读 WiFi 事件组来判断「是否在线」。 */
    uplink_cmd_start();

#if CONFIG_UPLINK_LOOPBACK_SELFCHECK
    uplink_uart_loopback_check();
#endif

    BaseType_t ok = xTaskCreate(uplink_task, "uplink",
                                UPLINK_TASK_STACK_BYTES, NULL, 4, &s_uplink_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "uplink 任务创建失败（栈开不出来？）");
        return;
    }
    ESP_LOGI(TAG, "上行任务已启动: 时间 %d s / 天气 %d s / 城市码 %s（归属地自动选城 %s）",
             (int)TIME_PERIOD_S, (int)WEATHER_PERIOD_S, s_city_code,
             GEOIP_ENABLE ? "开" : "关");
}
