/*
 * 命令通道实现 —— 收 STM32 的 $? 命令，回 $!RS / $!BD
 * ============================================================================
 * 协议与纪律见 main/uplink_cmd.h 顶部，这里只写实现细节。
 *
 * ---------------------------------------------------------------------------
 * 任务形态：一个常驻任务，阻塞读命令口（uart_read_bytes 带超时）
 * ---------------------------------------------------------------------------
 *   为什么常驻任务而不是在别处顺手读：
 *     HTTP 拉取可能耗时几秒，若把它塞进 uplink_task 的每秒循环里，
 *     会连带把 10 s 一次的时间帧也拖慢。独立任务后两者互不干扰。
 *
 *   uart_read_bytes 的超时给 50 ms 而不是 portMAX_DELAY：
 *     超时返回后可以看一眼有没有异常，也不影响任何实时性需求
 *     （命令是人对机器的一问一答，几十毫秒的响应完全够）。
 * ============================================================================
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "uplink_protocol.h"
#include "uplink_uart.h"
#include "uplink_cmd.h"
#include "wifi_sta.h"
#include "bt_radio.h"
#include "bt_spp.h"      /* P3：SPP 服务端（手机连上来发文件） */
#include "bt_file.h"     /* P3：文件接收会话（STM32 分块拉取） */

static const char *TAG = "uplink_cmd";

/* --------------------------- 编译期配置 ---------------------------------- */

/* WGET 负载上限。与 STM32 侧 CMD_BODY_CAP **必须一致**，
   改一边忘改另一边会出现「对端判长度超限直接丢弃」。 */
#define CMD_BODY_CAP    2048

/* 任务栈（字节）。HTTP 客户端会吃掉不少栈，给 4096 观察后收敛。 */
#define CMD_TASK_STACK_BYTES   4096

/* 单行命令上限。命令都很短（最长是带 URL 的 WGET）。 */
#define CMD_LINE_CAP    256

/* --------------------------- 全局状态 ------------------------------------ */

static EventGroupHandle_t s_ev;         /* 命令 → 上行的事件组 */
static bool               s_started;

/* WGET 的响应缓冲。放在文件作用域（BSS），不占任务栈。 */
static uint8_t s_body[CMD_BODY_CAP];

/* 诊断计数（只在日志里看，不参与判据） */
static uint32_t s_rx_lines;     /* 收下的命令行数 */
static uint32_t s_xor_fail;     /* 校验失败的命令行数 */
static uint32_t s_unknown;      /* 认不出类型的命令行数 */
static uint32_t s_ping_n;
static uint32_t s_wea_n;
static uint32_t s_wx_city_n;   /* 逐城天气（$?WEA,<城市码>）受理次数 */
static uint32_t s_wget_n;
static uint32_t s_rx_bytes;     /* 命令口收到的**字节总数**（含被丢弃的垃圾）
                                 * ——排障时最关键的一个数：它是 0 就说明线上
                                 *   一个字节都没到，与协议/校验/解析全都无关。 */

/* 最近收到的 64 字节环形缓冲。为什么需要它：当线路有问题时，收到的字节根本
   凑不成一行（永远等不到 '\n'），上面那些"收到命令行"的日志一条都打不出来，
   等于完全看不到线上到底是什么。有了它，心跳里就能把原始字节吐出来。 */
static uint8_t  s_ring[64];
static uint32_t s_ring_w;

/* 命令行重组缓冲（UART 命令口 与 SPI 从机共用，抽进 cmd_feed 后两路都走这里）。 */
static char     s_line[CMD_LINE_CAP];
static size_t   s_line_n;

/* 观察窗口起点：心跳里用它算"这一轮新增了多少字节"。 */
static uint32_t s_mark_bytes;

/* ---- v1.3 命令序号去重（#<seq>$?...）----
 * 同一 seq 重发（超时重试 / SPI→UART 回退重试）只重放上一条缓存的 $!RS，
 * 不重复执行命令；没有 RS 缓存的重复（如 ?RD 只有 $RD 广播）放行重执行（幂等）。 */
static uint32_t s_last_seq;
static int      s_last_seq_valid;
static int      s_cur_seq_valid;
static uint32_t s_cur_seq;
static int      s_last_rs_valid;
static char     s_last_rs[FRAME_MAX_LEN];
static uint32_t s_dup_n;

/* ====================== CRC-16/CCITT-FALSE ====================== */
/*
 * 为什么不用 XOR8：XOR 对「字节顺序换了」「整段偏移」这类错误完全无感，
 * 而裸负载没有帧边界可依，只能靠长度 + 校验；CRC-16 对突发错误敏感得多。
 * 参数（poly 0x1021、初值 0xFFFF、无反射、无末异或）是 CCITT-FALSE 的标准写法，
 * STM32 侧用的是**逐位相同**的实现，两边对得上。
 */
static uint16_t crc16_ccitt(const uint8_t *d, size_t n)
{
    uint16_t c = 0xFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= (uint16_t)((uint16_t)d[i] << 8);
        for (int b = 0; b < 8; b++) {
            c = (c & 0x8000u) ? (uint16_t)((c << 1) ^ 0x1021u) : (uint16_t)(c << 1);
        }
    }
    return c;
}

/* ====================== 响应发送 ====================== */

/* 单行响应：$!RS,<cmd>,<rc>[,<附加>] */
static void send_rs(const char *cmd, int rc, const char *extra)
{
    char body[96];
    char frame[FRAME_MAX_LEN];

    if (extra != NULL && extra[0] != '\0') {
        snprintf(body, sizeof(body), "%s,%d,%s", cmd, rc, extra);
    } else {
        snprintf(body, sizeof(body), "%s,%d", cmd, rc);
    }

    if (frame_build(frame, sizeof(frame), "!RS", body) < 0) {
        ESP_LOGW(TAG, "响应组帧失败（缓冲不足）");
        return;
    }
    /* 带序号的命令：缓存这条 $!RS，供同 seq 重发时原样重放（不重复执行） */
    if (s_cur_seq_valid && s_last_seq_valid && s_cur_seq == s_last_seq) {
        size_t fl = strlen(frame);
        if (fl < sizeof(s_last_rs)) {
            memcpy(s_last_rs, frame, fl + 1u);
            s_last_rs_valid = 1;
        }
    }
    uplink_uart_send(frame);
}

/*
 * 大数据响应：头帧 $!BD,<id>,<len>,<crc16> 之后紧跟 len 字节裸负载。
 *
 * ⚠ 两截必须**连续**发出去，中间不能插任何别的内容（对端头帧之后就按长度收了，
 *   多一个字节都会错位）。所以这里绕开 uplink_uart_send() 的前导 \r\n 逻辑，
 *   直接连续两次 uart_write_bytes —— 头帧自带 \r\n，负载紧随其后。
 */
static void send_bd(uint32_t id, const uint8_t *payload, size_t len)
{
    char body[48];
    char head[FRAME_MAX_LEN];

    uint16_t crc = crc16_ccitt(payload, len);
    snprintf(body, sizeof(body), "%lu,%u,%04X",
             (unsigned long)id, (unsigned)len, (unsigned)crc);

    if (frame_build(head, sizeof(head), "!BD", body) < 0) {
        ESP_LOGW(TAG, "BD 头帧组帧失败");
        return;
    }

    /* 头帧与裸负载必须连续入队（SPI 出站队列 FIFO），STM32 侧头帧之后按长度收。 */
    uplink_frame_write(head, strlen(head));
    if (len > 0) {
        uplink_frame_write(payload, len);
    }

    /* ⚠ 别每块都打这条日志（2026-10-10 P3）：ESP_LOGI 走 UART 是阻塞的，
     *   一块一条会在 2 KB/块 的批量传输里白白吃掉几毫秒。只在头几条与每 16 条
     *   打一次，既能看出"在传"，又不拖慢速度。 */
    static uint32_t s_bd_n;
    s_bd_n++;
    if (s_bd_n <= 4u || (s_bd_n & 0x0Fu) == 0u) {
        ESP_LOGI(TAG, "→ STM32  数据块 id=%lu  %u 字节  crc=%04X（第 %lu 块）",
                 (unsigned long)id, (unsigned)len, (unsigned)crc,
                 (unsigned long)s_bd_n);
    }
}

/* ====================== HTTP 拉取（WGET） ====================== */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
} body_ctx_t;

static esp_err_t wget_collector(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0) {
        return ESP_OK;
    }
    body_ctx_t *ctx = (body_ctx_t *)evt->user_data;
    if (ctx == NULL) {
        return ESP_OK;
    }
    size_t room = ctx->cap - ctx->len;
    if (room == 0) {
        return ESP_OK;                 /* 满了，丢弃后续（头帧里报真实累积长度） */
    }
    size_t copy = ((size_t)evt->data_len < room) ? (size_t)evt->data_len : room;
    memcpy(ctx->buf + ctx->len, evt->data, copy);
    ctx->len += copy;
    return ESP_OK;
}

/*
 * 取一个 URL，前 len 字节落进 buf。
 * 返回 ESP_OK 且 *out_len > 0 表示拿到了数据（超长的部分被截断）。
 *
 * ⚠ 只支持 http:// —— TLS 要多占 ~40 KB 堆，本工程用不上。
 */
static esp_err_t http_get(const char *url, uint8_t *buf, size_t cap, size_t *out_len)
{
    body_ctx_t ctx = { .buf = buf, .cap = cap, .len = 0 };

    const esp_http_client_config_t cfg = {
        .url            = url,
        .method         = HTTP_METHOD_GET,
        .timeout_ms     = 10000,
        .buffer_size    = 2048,
        .user_agent     = "esp32-uplink/1.0",
        .event_handler  = wget_collector,
        .user_data      = &ctx,
    };

    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return ESP_FAIL;
    }

    esp_err_t err = esp_http_client_perform(cli);
    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(cli);
        ESP_LOGI(TAG, "HTTP status=%d  累积=%u 字节", status, (unsigned)ctx.len);
        if (status != 200) {
            err = ESP_FAIL;
        }
    } else {
        ESP_LOGW(TAG, "HTTP 请求失败: %s", esp_err_to_name(err));
    }

    esp_http_client_cleanup(cli);
    *out_len = ctx.len;
    return err;
}

/* ====================== 命令分发 ====================== */

static void cmd_ping(void)
{
    /* v1.3：uptime_ms,proto,caps（旧 STM32 只取前 3 个字段，多出的忽略） */
    char extra[48];
    snprintf(extra, sizeof(extra), "%llu," UPLINK_PROTO_VER ",%u",
             (unsigned long long)(esp_timer_get_time() / 1000),   /* uptime ms */
             (unsigned)UPLINK_CAPS);
    send_rs("PING", 1, extra);
    s_ping_n++;
}

/*
 * $?WEA            默认城市，结果以 $WD 推送（老行为，一行未改）
 * $?WEA,<城市码>   指定城市，结果以 $WX,<城市码>,... 推送（2026-10-10 新增）
 *
 * 为什么要分开两条路：天气 app 要显示**多个城市**。若让逐城查询也回 $WD，
 * 桌面/控制中心就会把「杭州」「成都」当成默认城市显示，而它们根本不是
 * Kconfig 里那个默认城市 —— 那是把 UI 骗了。新开 $WX 之后两边互不干扰。
 */
static void cmd_weather_now(const char *args)
{
    /*
     * 不在这里直接拉天气：s_resp/s_wx 归 uplink_task 所有（见 time_weather.c 的
     * 「单任务、零共享状态」纪律），跨任务碰它们要加锁，不划算。
     * 只置一个事件位，让 uplink_task 在自己的循环里处理。
     */
    EventGroupHandle_t ev = wifi_sta_event_group();
    bool online = (ev != NULL) && ((xEventGroupGetBits(ev) & EV_WIFI_CONNECTED) != 0);

    if (!online) {
        ESP_LOGW(TAG, "收到天气请求，但 WiFi 未连接 → 不受理");
        send_rs("WEA", -1, NULL);
        return;
    }
    if (s_ev == NULL) {
        send_rs("WEA", 0, NULL);
        return;
    }

    /* ---- 逐城：城市码走邮箱，应答是 $WX ---- */
    if (args != NULL && args[0] != '\0') {
        if (!time_weather_request_city(args)) {
            /* 上一城还没被消费（或参数太长）：明确回 0 让对端重试，
             * 不要回 1 —— 回了 1 对端就会傻等一个永远不会来的 $WX。 */
            ESP_LOGW(TAG, "逐城天气登记失败（忙/参数坏）: %s", args);
            send_rs("WEA", 0, NULL);
            return;
        }
        send_rs("WEA", 1, NULL);        /* 受理；天气随后以 $WX,<城市码> 推送 */
        s_wx_city_n++;
        ESP_LOGI(TAG, "收到逐城天气请求 → 城市码 %s，已受理", args);
        return;
    }

    /* ---- 默认城市：老路径 ---- */
    xEventGroupSetBits(s_ev, CMD_EV_WEATHER_NOW);
    send_rs("WEA", 1, NULL);            /* 受理；真正的天气随后以 $WD 推送 */
    s_wea_n++;
    ESP_LOGI(TAG, "收到天气请求 → 已受理，通知上行任务立刻拉取");
}

static void cmd_wget(const char *args)
{
    /*
     * args = "<id>,<url>"。只切**第一个**逗号：URL 里可能出现逗号
     * （虽然罕见），剩下的整段都当 URL。
     */
    if (args == NULL || args[0] == '\0') {
        send_rs("WGET", 0, NULL);
        return;
    }

    const char *comma = strchr(args, ',');
    if (comma == NULL) {
        send_rs("WGET", 0, NULL);
        return;
    }

    char idbuf[16];
    size_t idlen = (size_t)(comma - args);
    if (idlen >= sizeof(idbuf)) {
        send_rs("WGET", 0, NULL);
        return;
    }
    memcpy(idbuf, args, idlen);
    idbuf[idlen] = '\0';

    const char *url = comma + 1;
    if (url[0] == '\0') {
        send_rs("WGET", 0, NULL);
        return;
    }

    uint32_t id = (uint32_t)strtoul(idbuf, NULL, 10);
    s_wget_n++;

    ESP_LOGI(TAG, "WGET id=%lu  url=%s", (unsigned long)id, url);

    size_t got = 0;
    esp_err_t err = http_get(url, s_body, sizeof(s_body), &got);
    if (err != ESP_OK || got == 0) {
        ESP_LOGW(TAG, "WGET 失败: %s（拿到 %u 字节）", esp_err_to_name(err), (unsigned)got);
        send_rs("WGET", 0, NULL);
        return;
    }
    send_bd(id, s_body, got);
}

/*
 * 无线电开关状态广播：$RD,<wifi>,<bt>
 *   wifi = WiFi STA 是否已 start（开关意图，与是否连上无关）
 *   bt   = BT 无线电是否已开启
 * 走 uplink_frame_write（与 $DT/$WD/$WF 同一条上行通道，SPI 接管后自动走 SPI）。
 */
static void radio_state_broadcast(void)
{
    char body[16];
    char frame[FRAME_MAX_LEN];
    int  wifi = wifi_sta_is_enabled() ? 1 : 0;
    int  bt   = bt_radio_is_enabled() ? 1 : 0;

    snprintf(body, sizeof(body), "%d,%d", wifi, bt);
    if (frame_build(frame, sizeof(frame), FRM_RADIO, body) < 0) {
        ESP_LOGW(TAG, "RD 组帧失败（缓冲不足）");
        return;
    }
    uplink_frame_write(frame, strlen(frame));
    ESP_LOGI(TAG, "→ STM32  无线电状态帧 $RD  wifi=%d  bt=%d", wifi, bt);
}

/* 公开包装：供 app_main 开机推一次初始 $RD（static radio_state_broadcast 的实现）。 */
void uplink_cmd_radio_broadcast(void)
{
    radio_state_broadcast();
}

/* ====================== 蓝牙文件接收（P3，2026-10-10） ======================
 *
 * 协议（完整说明见 bt_file.h 顶部）：
 *   $?BTF,OPEN            开会话（顺带把 BT 无线电打开、把 SPP 服务端拉起来）
 *   $?BTF,GET,<seq>       取第 <seq> 块 → $!BD,<seq>,<len>,<crc16> + 裸负载
 *                         暂时没数据 → $!RS,BTF,0（主机隔一会儿再来）
 *                         序号越界   → $!RS,BTF,-1（主机应重新 OPEN）
 *   $?BTF,ABORT           中止
 *   $?BTF,TEST,<w>,<h>    自测：合成一张 <w>×<h> 的 24 位 BMP 走同一条下游管道
 *   $BT,<state>,<name>,<size>,<recv>   会话状态（状态变化 / 每次 GET 后推）
 *
 * ⚠ 为什么 GET 要**带序号**而不是"给我下一块"：数据块一旦出环就没了，若某一块
 *   在路上（SPI 每笔只有 61 字节，一块 2 KB 要 35 笔）被截断，主机 CRC 会不过。
 *   带上序号后 ESP32 能把**上一块原样重发**（见 bt_file_get_chunk 的重传缓存）。
 */

/* 取块缓冲：放文件作用域（BSS），不占命令任务那 4096 B 的栈。 */
static uint8_t s_btf_chunk[BT_FILE_CHUNK_MAX];

/* 推一帧会话状态 $BT,<state>,<name>,<size>,<recv>。 */
static void btf_status_broadcast(void)
{
    char body[96];
    char frame[FRAME_MAX_LEN];
    const char *nm = bt_file_name();

    snprintf(body, sizeof(body), "%d,%s,%lu,%lu",
             (int)bt_file_state(),
             (nm != NULL && nm[0] != '\0') ? nm : "-",
             (unsigned long)bt_file_size(),
             (unsigned long)bt_file_recv());

    if (frame_build(frame, sizeof(frame), "BT", body) < 0) {
        ESP_LOGW(TAG, "BT 组帧失败（缓冲不足）");
        return;
    }
    uplink_frame_write(frame, strlen(frame));

    /* ⚠ 附带推一帧 SPP 诊断 $BS,<opens>,<closes>,<rx>,<last>,<err>,<run>,<conn>
     * 为什么必须有它：手机报"发送失败"时，光看 $BT 分不清两种截然不同的故障——
     *   opens==0 ⇒ 手机压根没连上 SPP（安全级/配对/App 用不安全 socket）
     *   opens>0 而 rx 小 ⇒ 连上了但数据没发出来
     * 而 g_spp_* 只活在 ESP32 上，读 ESP32 串口日志**必然复位**并清零这些计数，
     * 所以只能把它们回送到 STM32，之后用 SWD 读（SWD 不复位 ESP32）。 */
    {
        /* 缓冲 160 而不是 96：字段已扩到 15 个，最坏情况（每个都 7 位 + 逗号）
         * 约 8×15 = 120 字节，96 会截断；加上 "$BS," 与 "*HH\r\n" 后仍远小于
         * FRAME_MAX_LEN(192) 与对端单行上限 UART_LINK_LINE_MAX(200)。 */
        char bs[160];
        char bsf[FRAME_MAX_LEN];
        snprintf(bs, sizeof(bs),
                 "%lu,%lu,%lu,%lu,%lu,%d,%d,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu",
                 (unsigned long)g_spp_opens,
                 (unsigned long)g_spp_closes,
                 (unsigned long)g_spp_rx,
                 (unsigned long)g_spp_last_len,
                 (unsigned long)g_spp_err,
                 bt_spp_running()   ? 1 : 0,
                 bt_spp_connected() ? 1 : 0,
                 /* 以下 8 个 = 裸流 EOF 判定逐条否决计数，用来定位"手机发完了
                  * 但会话卡在 RECV"到底卡在哪条判据上 */
                 (unsigned long)g_eof_run,
                 (unsigned long)g_eof_v_state,
                 (unsigned long)g_eof_v_size,
                 (unsigned long)g_eof_v_recv,
                 (unsigned long)g_eof_v_ring,
                 (unsigned long)g_eof_v_time,
                 (unsigned long)g_eof_idle,
                 (unsigned long)g_eof_fired);
        if (frame_build(bsf, sizeof(bsf), "BS", bs) >= 0) {
            uplink_frame_write(bsf, strlen(bsf));
        }
    }

    /* ⚠ 限流（2026-10-10 第三轮）：本函数**每取一块就被调一次**，而它同样跑在
     *   SPI 从机任务的热路径上。逐块打一条 blocking ESP_LOGI 会把从机补排事务的
     *   窗口压掉，是 burst 提速档丢字节的帮凶。⇒ 只在前两块、之后每 8 块，以及
     *   状态真的变了的那一次打。 */
    {
        static uint32_t s_bt_status_n;
        static int      s_bt_status_prev = -1;
        int st = (int)bt_file_state();
        s_bt_status_n++;
        if (s_bt_status_n <= 2u || (s_bt_status_n & 0x07u) == 0u || st != s_bt_status_prev) {
            ESP_LOGI(TAG, "→ STM32  $BT state=%d name=%s size=%lu recv=%lu（第 %lu 次）",
                     st, (nm != NULL && nm[0] != '\0') ? nm : "-",
                     (unsigned long)bt_file_size(), (unsigned long)bt_file_recv(),
                     (unsigned long)s_bt_status_n);
        }
        s_bt_status_prev = st;
    }
}

static void cmd_btf(const char *args)
{
    if (args == NULL || args[0] == '\0') {
        send_rs("BTF", 0, NULL);
        return;
    }

    /* 只切第一个逗号：动作名很短，后面的整段算参数。 */
    char        act[8];
    const char *comma = strchr(args, ',');
    size_t      alen  = (comma != NULL) ? (size_t)(comma - args) : strlen(args);
    const char *rest  = (comma != NULL) ? (comma + 1) : NULL;

    if (alen == 0u || alen >= sizeof(act)) {
        send_rs("BTF", 0, NULL);
        return;
    }
    memcpy(act, args, alen);
    act[alen] = '\0';

    /* ---- OPEN：开 BT 无线电 → 起 SPP 服务端 → 开会话 ---- */
    if (strcmp(act, "OPEN") == 0) {
        esp_err_t rc = bt_radio_enable();
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "BTF OPEN: bt_radio_enable 失败 %s", esp_err_to_name(rc));
            send_rs("BTF", 0, NULL);
            return;
        }
        rc = bt_spp_start(NULL);
        if (rc != ESP_OK) {
            ESP_LOGW(TAG, "BTF OPEN: bt_spp_start 失败 %s", esp_err_to_name(rc));
            send_rs("BTF", 0, NULL);
            return;
        }
        bt_file_open();
        send_rs("BTF", 1, NULL);
        radio_state_broadcast();     /* BT 被我们打开了，回报新状态 */
        btf_status_broadcast();
        return;
    }

    /* ---- TEST：合成 BMP 自测源（不需要手机，也不需要 BT）---- */
    if (strcmp(act, "TEST") == 0) {
        unsigned w = 0u, h = 0u;
        if (rest != NULL) {
            (void)sscanf(rest, "%u,%u", &w, &h);
        }
        if (w == 0u) { w = 160u; }
        if (h == 0u) { h = 120u; }
        if (!bt_file_test_open(w, h)) {
            ESP_LOGW(TAG, "BTF TEST: 尺寸不合法 %ux%u", w, h);
            send_rs("BTF", 0, NULL);
            return;
        }
        send_rs("BTF", 1, NULL);
        btf_status_broadcast();
        return;
    }

    /* ---- GET：按序号取块 ---- */
    if (strcmp(act, "GET") == 0) {
        uint32_t seq = (rest != NULL) ? (uint32_t)strtoul(rest, NULL, 10) : 0u;
        size_t   n   = 0u;
        int      r   = bt_file_get_chunk(seq, s_btf_chunk, sizeof(s_btf_chunk), &n);

        if (r < 0) {
            send_rs("BTF", -1, NULL);        /* 序号越界 */
            return;
        }
        if (r == 0) {
            send_rs("BTF", 0, NULL);         /* 暂时没数据 */
            return;
        }
        send_bd(seq, s_btf_chunk, n);
        /* 只在"块边界"推状态（每块一次），不做每字节汇报 */
        btf_status_broadcast();
        return;
    }

    if (strcmp(act, "ABORT") == 0) {
        bt_file_abort();
        send_rs("BTF", 1, NULL);
        btf_status_broadcast();
        return;
    }

    ESP_LOGW(TAG, "BTF 未知动作: %s", act);
    send_rs("BTF", 0, NULL);
}

/*
 * $?RADIO,<target>,<state>    target = WIFI | BT；state = ON | OFF
 *   关/开对应的无线电，回 $!RS,RADIO,<rc>，随后必定推一帧 $RD 反映新状态。
 * 在命令任务里同步执行（不跨任务碰 WiFi/BT 私有状态，靠事件组协作，无加锁）。
 */
static void cmd_radio(const char *args)
{
    if (args == NULL || args[0] == '\0') {
        send_rs("RADIO", 0, NULL);
        return;
    }

    /* 只切第一个逗号：state 里不会有逗号。 */
    const char *comma = strchr(args, ',');
    if (comma == NULL) {
        send_rs("RADIO", 0, NULL);
        return;
    }
    char target[8];
    size_t tlen = (size_t)(comma - args);
    if (tlen >= sizeof(target)) {
        send_rs("RADIO", 0, NULL);
        return;
    }
    memcpy(target, args, tlen);
    target[tlen] = '\0';

    const char *state = comma + 1;
    bool on;
    if (strcmp(state, "ON") == 0) {
        on = true;
    } else if (strcmp(state, "OFF") == 0) {
        on = false;
    } else {
        send_rs("RADIO", 0, NULL);
        return;
    }

    esp_err_t rc;
    if (strcmp(target, "WIFI") == 0) {
        rc = on ? wifi_sta_enable() : wifi_sta_disable();
        ESP_LOGI(TAG, "RADIO 命令: WiFi %s → rc=%s",
                 on ? "ON" : "OFF", esp_err_to_name(rc));
    } else if (strcmp(target, "BT") == 0) {
        /* ⚠⚠ 开/关蓝牙必须**连带起停 SPP 服务端**，不能只动无线电
         * （2026-10-10 实测：手机报 "A Bluetooth Socket failure occurred"）。
         *
         * 根因：`bt_radio_enable()` 只做 controller + Bluedroid 初始化（外加
         *   设备名 / 可发现模式 / 固定 PIN），**不起 SPP 服务**；而 SPP 原先
         *   只在 `$?BTF,OPEN`（文件页「开始接收」）里才起。
         *   ⇒ 用户从下拉抽屉打开蓝牙后，手机能在列表里看到 `YMGUI-H743`
         *     （可发现性已修），但本机**没有任何 SPP 服务在监听**
         *     ⇒ 建 RFCOMM socket 必然失败。
         *   板上取证：`g_net_radio_bt=1`（无线电确实开着）而
         *     `g_bt_sess=0`（一次文件会话都没开过）⇒ 走的正是"只开无线电"这条路。
         *
         * `bt_spp_start()` 幂等（`s_started` 守卫），`$?BTF,OPEN` 里再调一次无害。 */
        if (on) {
            rc = bt_radio_enable();
            ESP_LOGI(TAG, "RADIO 命令: BT ON → rc=%s", esp_err_to_name(rc));
            if (rc == ESP_OK) {
                esp_err_t src = bt_spp_start(NULL);
                ESP_LOGI(TAG, "RADIO 命令: 顺带起 SPP 服务端 → rc=%s",
                         esp_err_to_name(src));
            }
        } else {
            /* 顺序不能反：先停 SPP 再关无线电。
             * `bt_radio_disable()` 会 disable + deinit Bluedroid，
             * 反过来会让 SPP 服务端停留在已 deinit 的协议栈上。 */
            esp_err_t src = bt_spp_stop();
            ESP_LOGI(TAG, "RADIO 命令: 先停 SPP 服务端 → rc=%s", esp_err_to_name(src));
            rc = bt_radio_disable();
            ESP_LOGI(TAG, "RADIO 命令: BT OFF → rc=%s", esp_err_to_name(rc));
        }
    } else {
        send_rs("RADIO", 0, NULL);
        return;
    }

    send_rs("RADIO", (rc == ESP_OK) ? 1 : 0, NULL);
    radio_state_broadcast();          /* 无论成败都回报当前真实状态 */
}

/*
 * 解析并分发一行命令。
 * 入参 s 是**不含 \r\n** 的一行（会被本函数改写）。
 */
static void handle_line(char *s)
{
    s_rx_lines++;

    /* 取最后一个 '$'：与 STM32 侧同一个兜底（线上可能残留半个日志行）。 */
    char *d = strrchr(s, '$');
    if (d == NULL) {
        return;
    }

    /* v1.3：#<seq> 前缀（位于最后一个 '$' 之前；旧格式行没有前缀）*/
    uint32_t seq = 0u;
    int      has_seq = 0;
    {
        char *p = d;
        while (p > s && p[-1] != '\n' && p[-1] != '\r') {
            --p;
            if (*p == '#') {
                char *q = p + 1;
                uint32_t v = 0u;
                int digits = 0;
                while (q < d && *q >= '0' && *q <= '9') {
                    v = v * 10u + (uint32_t)(*q - '0');
                    q++;
                    digits++;
                }
                if (digits > 0 && q == d) {
                    seq = v;
                    has_seq = 1;
                }
                break;
            }
        }
    }

    char *st = strchr(d, '*');
    if (st == NULL || st < d + 2) {
        return;
    }

    uint8_t x = frame_xor8(d + 1, (size_t)(st - d - 1));
    unsigned claimed = 0xFFu;
    if (sscanf(st + 1, "%2X", &claimed) != 1) {
        s_xor_fail++;
        return;
    }
    if ((uint8_t)claimed != x) {
        s_xor_fail++;
        ESP_LOGW(TAG, "命令校验失败: 收到 %02X 期望 %02X", claimed, (unsigned)x);
        return;
    }

    /* 同一序号的重发：只重放缓存的 $!RS（不重复执行）；无 RS 缓存则放行（幂等查询） */
    if (has_seq) {
        s_cur_seq = seq;
        s_cur_seq_valid = 1;
        if (s_last_seq_valid && seq == s_last_seq) {
            if (s_last_rs_valid) {
                s_dup_n++;
                ESP_LOGI(TAG, "重复命令 seq=%lu → 重放上一条响应（不重复执行）",
                         (unsigned long)seq);
                uplink_uart_send(s_last_rs);
                s_cur_seq_valid = 0;
                return;
            }
        } else {
            s_last_seq = seq;
            s_last_seq_valid = 1;
            s_last_rs_valid = 0;
        }
    } else {
        s_cur_seq_valid = 0;
    }

    *st = '\0';                       /* 现在 d+1 起 = "?<CMD>[,<args>]" */
    char *type = d + 1;
    char *args = NULL;
    char *comma = strchr(type, ',');
    if (comma != NULL) {
        *comma = '\0';
        args = comma + 1;
    }

    /* 排障日志（2026-10-10）：$?RADIO,BT,OFF 曾被**静默丢弃**（没有走到任何
     * 分支、也没有任何告警），只有把解析结果打出来才能看出 type 到底被切成了什么。
     * ⚠ 已降为 ESP_LOGD（2026-10-10 第三轮）：它同样在 SPI 从机任务的热路径上，
     *   每条 blocking ESP_LOGI 都在偷从机补排事务的时间（详见 cmd_feed 里的长注释）。
     *   排障时 `esp_log_level_set("uplink_cmd", ESP_LOG_DEBUG)` 即可还原。 */
    ESP_LOGD(TAG, "解析结果: type='%s' args='%s' 校验=OK",
             type, args ? args : "(无)");

    if (strcmp(type, "?PING") == 0) {
        cmd_ping();
    } else if (strcmp(type, "?WEA") == 0) {
        cmd_weather_now(args);
    } else if (strcmp(type, "?WGET") == 0) {
        cmd_wget(args);
    } else if (strcmp(type, "?RADIO") == 0) {
        cmd_radio(args);
    } else if (strcmp(type, "?RD") == 0) {
        radio_state_broadcast();      /* 查询当前无线电状态 */
    } else if (strcmp(type, "?BTF") == 0) {
        cmd_btf(args);                /* 蓝牙文件接收（P3） */
    } else {
        s_unknown++;
        ESP_LOGW(TAG, "不认识的命令类型: %s", type);
    }
    s_cur_seq_valid = 0;
}

/* ====================== 接收任务 ====================== */

/* ---- 单字节进命令解析层：行重组（遇 '\n' 成行）→ handle_line；'\r' 丢弃 ----
 * UART 命令口与 SPI 从机都走这里，避免两套重组逻辑分叉。 */
static void cmd_feed(uint8_t c)
{
    s_rx_bytes++;
    s_ring[s_ring_w & 63u] = c;
    s_ring_w++;
    if (c == '\n') {
        s_line[s_line_n] = '\0';
        if (s_line_n > 0) {
            /* ⚠⚠ 这里必须是 ESP_LOGD，不能留 ESP_LOGI（2026-10-10 第三轮定位）：
             *   cmd_feed 是**在 SPI 从机任务的热路径里**被调用的（见 spi_link.c 的
             *   spi_slave_task → uplink_cmd_feed_bytes）。ESP_LOGI 走 UART 是同步
             *   阻塞的，921600 下这一条（48 次 snprintf + 约 160 字符输出）实测要
             *   1~2 ms；期间从机来不及给下一笔 SPI 事务排队 ⇒ 主机 burst 连发时
             *   那几笔落空、MISO 字节丢失（症状：$!BD 块收一半就停）。
             *   默认日志级别是 INFO，所以 ESP_LOGD 在出货固件里**根本不会编译进来**；
             *   要排障时用 `esp_log_level_set("uplink_cmd", ESP_LOG_DEBUG)` 临时打开。
             *   十六进制而不是原文的原因不变：线路上一旦有波特率偏差或噪声，
             *   原文全是替换字符，hex 才能看出是起始位偏移还是纯噪声。 */
            char hex[3 * 48 + 1];
            int  h = 0;
            for (size_t i = 0; i < s_line_n && i < 48; i++) {
                h += snprintf(hex + h, sizeof(hex) - h, "%02X ",
                              (unsigned char)s_line[i]);
            }
            ESP_LOGD(TAG, "收到命令行(%u 字节) hex=%s", (unsigned)s_line_n, hex);
            handle_line(s_line);
        }
        s_line_n = 0;
    } else if (c != '\r') {
        if (s_line_n + 1u < sizeof(s_line)) {
            s_line[s_line_n++] = (char)c;
        } else {
            s_line_n = 0;            /* 超长：整行作废 */
        }
    }
}

void uplink_cmd_feed_bytes(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        cmd_feed(buf[i]);
    }
}

static void cmd_task(void *arg)
{
    (void)arg;
    uart_port_t port = uplink_cmd_port();

    ESP_LOGI(TAG, "命令任务启动：监听 UART%d 的 RX（SPI 从机的命令也经 cmd_feed 喂入）",
             (int)port);

    unsigned idle = 0;              /* 连续空读次数，用来打周期性心跳日志 */

    for (;;) {
        /* 自测文件源按需补货（SPP 会话下是空操作）。
         * uart_read_bytes 的最长超时是 50 ms ⇒ 就算一直没命令，这里也至少
         * 每 50 ms 跑一次，自测会话不会卡在"等数据"。 */
        bt_file_poll();

        uint8_t c;
        int r = uart_read_bytes(port, &c, 1, pdMS_TO_TICKS(50));
        if (r <= 0) {
            /* 约每 10 s 一次心跳。为什么要打：接线排障时"对端到底有没有收到字节"
               是最关键的事实，而它无法从 STM32 侧看出来（STM32 只看得到自己发出
               去多少）。有了这条日志，串口助手上一眼就能判定线通不通。 */
            if (++idle >= 200u) {                 /* 约 10 s 一次，别刷屏 */
                idle = 0;
                uint32_t baud = 0;                /* 注意是 uint32_t*，不是 int* */
                uart_get_baudrate(port, &baud);   /* 本端配置值 */

                uint32_t cnt = (s_ring_w > 24u) ? 24u : s_ring_w;
                uint32_t st  = s_ring_w - cnt;
                char     hex[3 * 24 + 1];
                int      h = 0;
                for (uint32_t i = 0; i < cnt; i++) {
                    h += snprintf(hex + h, sizeof(hex) - h, "%02X ",
                                  s_ring[(st + i) & 63u]);
                }
                ESP_LOGI(TAG, "[扫描] %lu bps: 期间收到 %lu 字节, 行 %lu | %s",
                         (unsigned long)baud,
                         (unsigned long)(s_rx_bytes - s_mark_bytes),
                         (unsigned long)s_rx_lines, hex);

                s_mark_bytes = s_rx_bytes;
                /* 扫描已结束（波特率不是根因），这里恢复为固定速率，
                   不再切换、不再 flush —— 否则每 3 s 清一次输入会丢样本。 */
            }
            continue;
        }
        idle = 0;
        cmd_feed(c);
    }
}

/* ====================== 对外 ====================== */

void uplink_cmd_start(void)
{
    if (s_started) {
        return;
    }

    uart_port_t port = uplink_cmd_port();
    if (port < 0) {
        ESP_LOGW(TAG, "命令通道已关闭（CONFIG_UPLINK_CMD_PORT_NONE）");
        s_started = true;
        return;
    }

    s_ev = xEventGroupCreate();
    if (s_ev == NULL) {
        ESP_LOGE(TAG, "命令事件组创建失败");
        return;
    }

    /* 蓝牙文件接收会话（P3）：只清状态，不碰 SPP/BT（那些由 $?BTF,OPEN 触发）。 */
    bt_file_init();

    BaseType_t ok = xTaskCreate(cmd_task, "uplink_cmd",
                                CMD_TASK_STACK_BYTES, NULL, 4, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "命令任务创建失败");
        return;
    }
    s_started = true;

    ESP_LOGI(TAG, "命令通道就绪: 监听 UART%d，响应发往 UART%d",
             (int)port, (int)uplink_frame_port());
}

EventGroupHandle_t uplink_cmd_event_group(void)
{
    return s_ev;
}
