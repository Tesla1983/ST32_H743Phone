/*
 * bt_file.c —— 蓝牙文件接收会话（P3，2026-10-10）
 * 设计说明 / 协议 / 对端格式约定见 bt_file.h 顶部。
 */
#include "bt_file.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"        /* esp_timer_get_time()：裸流 EOF 的空闲计时 */
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"

static const char *TAG = "bt_file";

/* ---------------------------------------------------------------------------
 * 环形缓冲
 * ---------------------------------------------------------------------------
 * 16 KB：SPP 一块最多 ~990 字节，STM32 一次取 2048 字节。
 * 之所以要这么大 —— STM32 那边还在渲染、写卡（两次取块之间隔几十 ms），
 * 期间手机可能又推进来几 KB；缓冲太小就会溢出丢数据。
 */
#define BF_RING_CAP   16384u
#define BF_RING_MASK  (BF_RING_CAP - 1u)
#define BF_NAME_MAX   48u
#define BF_MAX_W      1024u
#define BF_MAX_H      1024u

/* 裸流（无 YMFILE 头）判定"文件发完了"的空闲时长：连续这么久没有新字节即判收全。
 *
 * ⚠ 为什么需要它（2026-10-10 实测：用通用蓝牙串口助手发 .txt/.bmp 一律"发送失败"）：
 *   通用助手只发裸字节流，没有本工程的 `YMFILE,<名>,<大小>` 头 ⇒ s_size 恒为 0；
 *   而"收全"判据原本是 `s_size>0 && s_recv>=s_size` ⇒ **永远不成立** ⇒ 会话一直挂着，
 *   直到 STM32 侧 12 s STALL 超时判死。
 *
 * ⚠ 为什么用"空闲超时"而不是"对端断连"（用户确认 2026-10-10）：
 *   手机端的蓝牙串口助手发完文件后**保持连接**，不会断开 ⇒ 收不到 ESP_SPP_CLOSE_EVT，
 *   只能靠"一段时间没有新字节"判文件发完了。
 *
 * 为什么 2 s 够安全：SPP 一包最多 ~990 B，连续发送时包间隔是毫秒级；而 STM32 把
 * 缓冲拉满会让手机被流控卡住——那时缓冲是**满**的，下面的"环已排空"判据不成立，
 * 不会误判。⇒ 只有在"缓冲空 + 2 s 没新字节"时才判收全，两个条件互相兜底。 */
#define BF_EOF_IDLE_MS   2000u

static uint8_t           s_ring[BF_RING_CAP];
static volatile uint32_t s_head;          /* 写（SPP 回调 / 自测源） */
static volatile uint32_t s_tail;          /* 读（bt_file_take） */
static portMUX_TYPE      s_mux = portMUX_INITIALIZER_UNLOCKED;

/* 会话状态。**计数与状态位都在临界区或单写者下更新**：
 *   · Bluedroid 回调任务：bt_file_push / set_peer_connected
 *   · uplink_cmd 命令任务：take / state / name / open / abort
 * 标量读写是原子的（32 位对齐），名字只在会话开启时写一次，所以不加锁；
 * 环形缓冲的 head/tail 才进临界区。 */
static volatile int      s_state;
static char              s_name[BF_NAME_MAX];
static volatile uint32_t s_size;
/* 最近一次从手机收到正文字节的时刻（ms）。**只用于裸流的空闲 EOF 判定**，
 * 有 YMFILE 头声明总长的会话不看它（那种按长度收全）。 */
static volatile uint32_t s_last_rx_ms;
static volatile uint32_t s_recv;
static volatile uint32_t s_taken;
static volatile uint32_t s_seq;
static volatile bool     s_peer;

/* 文件头解析：in_header=1 表示正文还没开始（字节都算头） */
static int  s_in_header;
static int  s_hdr_len;
static char s_hdr[64];

/* 自测数据源 */
static int      s_test_on;
static uint32_t s_test_w;
static uint32_t s_test_h;
static uint32_t s_test_row;
static int      s_test_hdr_sent;
/* 最大一行 = 1024 px × 3 B = 3072（行已 4 字节对齐，无需额外余量） */
static uint8_t  s_rowbuf[BF_MAX_W * 3u];

volatile uint32_t g_btf_rx_bytes;
volatile uint32_t g_btf_tx_bytes;
volatile uint32_t g_btf_overrun;
volatile uint32_t g_btf_sessions;
volatile uint32_t g_btf_done;
volatile uint32_t g_btf_chunks;
volatile uint32_t g_btf_retx;
volatile uint32_t g_btf_badseq;

/* 裸流 EOF 判定的"否决原因"计数（2026-10-11）。
 * 为什么需要：实测出现"手机已发完 8 s 以上、环已排空、state 仍卡在 RECV"，
 * 光看结果分不清卡在哪一条判据上。逐条记数后，经 $BS 帧回送到 STM32，
 * 用 SWD 一读就知道是哪条在挡（读本端串口日志会复位、计数清零，抓不到现场）。 */
volatile uint32_t g_eof_run;      /* eof_check 被调用的次数（心跳是否还在） */
volatile uint32_t g_eof_v_state;  /* 否决：状态不是 RECV */
volatile uint32_t g_eof_v_size;   /* 否决：已声明总长（非裸流） */
volatile uint32_t g_eof_v_recv;   /* 否决：一个字节都还没收到 */
volatile uint32_t g_eof_v_ring;   /* 否决：环里还有字节没被取走 */
volatile uint32_t g_eof_v_time;   /* 否决：空闲时长还不够 */
volatile uint32_t g_eof_idle;     /* 最近一次算出的空闲时长（ms） */
volatile uint32_t g_eof_fired;    /* 成功判定收全的次数 */

/* 重传缓存：最后发出去的那一块的原样副本（见 bt_file.h 的说明）。
 * 只在 bt_file_get_chunk 里碰它，而那个函数只被命令任务调用（单写者）⇒ 无锁。 */
static uint8_t  s_last[BT_FILE_CHUNK_MAX];
static uint32_t s_last_len;
static int      s_has_last;

/* ---------------------------------------------------------------------------
 * 环形缓冲
 * ------------------------------------------------------------------------- */
static uint32_t ring_free(void)
{
    uint32_t h = s_head, t = s_tail;
    return BF_RING_CAP - 1u - ((h - t) & BF_RING_MASK);
}

static size_t ring_push_locked(const uint8_t *d, size_t n)
{
    size_t w = 0;
    portENTER_CRITICAL(&s_mux);
    for (; w < n; w++) {
        uint32_t next = (s_head + 1u) & BF_RING_MASK;
        if (next == s_tail) {
            break;                       /* 满 */
        }
        s_ring[s_head] = d[w];
        s_head = next;
    }
    portEXIT_CRITICAL(&s_mux);
    return w;
}

/* ---------------------------------------------------------------------------
 * BMP 合成（自测源）
 * ---------------------------------------------------------------------------
 * 确定性图案：列渐变(B) + 行号(G) + 棋盘(R)。STM32 侧只需比对长度与 CRC；
 * 需要更强校验时可按同一算法在主机上重算。
 */
static uint32_t bmp_row_bytes(uint32_t w) { return ((w * 3u + 3u) / 4u) * 4u; }
static uint32_t bmp_file_bytes(uint32_t w, uint32_t h) { return 54u + bmp_row_bytes(w) * h; }

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu); p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void bmp_header(uint8_t *h, uint32_t w, uint32_t hh)
{
    memset(h, 0, 54u);
    h[0] = 'B'; h[1] = 'M';
    put_le32(h + 2,  bmp_file_bytes(w, hh));
    put_le32(h + 10, 54u);
    put_le32(h + 14, 40u);               /* BITMAPINFOHEADER */
    put_le32(h + 18, w);
    put_le32(h + 22, hh);
    put_le16(h + 26, 1u);
    put_le16(h + 28, 24u);               /* 24bpp */
    put_le32(h + 34, bmp_row_bytes(w) * hh);
}

static void bmp_row(uint8_t *row, uint32_t w, uint32_t y)
{
    uint32_t stride = bmp_row_bytes(w);
    memset(row, 0, stride);
    for (uint32_t x = 0; x < w; x++) {
        uint8_t *p = row + x * 3u;
        p[0] = (uint8_t)(x & 0xFFu);                       /* B */
        p[1] = (uint8_t)(y & 0xFFu);                       /* G */
        p[2] = (uint8_t)(((x >> 3) ^ (y >> 3)) & 0xFFu);   /* R：棋盘 */
    }
}

/* 文件名净化：$BT 帧是逗号分隔的，名字里若混进逗号会把字段切错。
 * 统一把 ',' 换成 '_'（其余原样）。 */
static void sanitize_name(char *s)
{
    if (s == NULL) {
        return;
    }
    for (; *s != '\0'; s++) {
        if (*s == ',') {
            *s = '_';
        }
    }
}

/* ---------------------------------------------------------------------------
 * 文件头解析
 * ---------------------------------------------------------------------------
 * 只在正文开始前逐字节看。头形如 `YMFILE,<name>,<size>\n`。
 * 首字节不是 'Y' ⇒ 判为裸流，头解析立即结束（那个字节算正文，由调用方处理）。
 * 返回 1 = 这个字节被头吃掉了；0 = 头已结束，该字节属于正文。
 */
static int header_feed(uint8_t c)
{
    if (!s_in_header) {
        return 0;
    }
    if (s_hdr_len == 0 && c != (uint8_t)'Y') {
        s_in_header = 0;
        strncpy(s_name, "btrecv.bin", sizeof(s_name) - 1);
        s_size  = 0u;
        s_state = BT_FILE_RECV;
        ESP_LOGI(TAG, "无文件头 ⇒ 按裸流接收（名字 btrecv.bin，总长未知）");
        return 0;                        /* 这一字节是正文 */
    }
    if (s_hdr_len < (int)sizeof(s_hdr) - 1) {
        s_hdr[s_hdr_len] = (char)c;
    }
    s_hdr_len++;

    if (c != (uint8_t)'\n') {
        if (s_hdr_len >= (int)sizeof(s_hdr) - 1) {
            s_in_header = 0;             /* 头过长：放弃，转裸流 */
            strncpy(s_name, "btrecv.bin", sizeof(s_name) - 1);
            s_size  = 0u;
            s_state = BT_FILE_RECV;
            ESP_LOGW(TAG, "文件头过长 ⇒ 转裸流");
        }
        return 1;
    }

    /* 收到 '\n'：解析 */
    int n = s_hdr_len - 1;
    if (n > (int)sizeof(s_hdr) - 1) {
        n = (int)sizeof(s_hdr) - 1;
    }
    s_hdr[n] = '\0';
    s_in_header = 0;

    char *p = s_hdr;
    if (strncmp(p, "YMFILE,", 7) == 0) {
        p += 7;
        char *comma = strrchr(p, ',');
        if (comma != NULL) {
            *comma = '\0';
            uint32_t sz = 0u;
            for (const char *q = comma + 1; *q >= '0' && *q <= '9'; q++) {
                sz = sz * 10u + (uint32_t)(*q - '0');
            }
            if (p[0] != '\0') {
                strncpy(s_name, p, sizeof(s_name) - 1);
                s_name[sizeof(s_name) - 1] = '\0';
                sanitize_name(s_name);
            }
            s_size  = sz;
            s_state = BT_FILE_RECV;
            ESP_LOGI(TAG, "文件头: 名字=%s 大小=%lu", s_name, (unsigned long)sz);
            return 1;
        }
    }
    /* 头不合法 ⇒ 裸流（丢掉这最多 63 字节的头，代价可忽略） */
    strncpy(s_name, "btrecv.bin", sizeof(s_name) - 1);
    s_size  = 0u;
    s_state = BT_FILE_RECV;
    ESP_LOGW(TAG, "文件头格式不对 ⇒ 按裸流接收");
    return 1;
}

/* ---------------------------------------------------------------------------
 * 收到的字节统一入口（SPP 回调调用）
 * ------------------------------------------------------------------------- */
size_t bt_file_push(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0u) {
        return 0u;
    }
    if (s_state != BT_FILE_WAIT && s_state != BT_FILE_RECV) {
        return 0u;                       /* 没有会话：整体丢弃 */
    }

    size_t off = 0u;
    while (off < len && header_feed(data[off])) {
        off++;                           /* 这个字节被文件头吃掉 */
    }
    if (s_in_header) {
        return off;                      /* 头还没结束，剩下的等下一包 */
    }

    if (off < len) {
        size_t want = len - off;
        size_t got;
        /* 手机还在发 ⇒ 刷新"最后收到字节"的时刻。
         * ⚠ 这里**不管 got 是否为 0**都刷新：got==0 表示缓冲满、手机被流控卡住，
         *   那也是"手机仍在发送中"，绝不能因此判文件发完了（缓冲满时下面的
         *   "环已排空"判据本来也不成立，两处互相兜底）。 */
        s_last_rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        got = ring_push_locked(data + off, want);
        s_recv += (uint32_t)got;
        g_btf_rx_bytes += (uint32_t)got;
        if (got < want) {
            g_btf_overrun++;
        }
        if (s_state == BT_FILE_WAIT && got > 0u) {
            s_state = BT_FILE_RECV;
        }
    }
    return off + ((off < len) ? (len - off) : 0u);
}

/* ---------------------------------------------------------------------------
 * 自测数据源推进（uplink_cmd 任务每拍调）
 * ------------------------------------------------------------------------- */
/* 裸流收尾判定（空闲即收全）。
 *
 * 只在"没有声明总长"的裸流会话上生效；有 YMFILE 头的会话仍按长度收全
 * （bt_file_take 里那条），这里直接跳过，两套判据不打架。
 *
 * ⚠ 必须同时满足**缓冲已排空**才能置 DONE：
 *   对端（STM32 bt_recv.c 收尾判定）是 `state==DONE && s_total==0` 就立刻 finish_ok()，
 *   **不会等缓冲排空** ⇒ 若还有字节没被取走就置 DONE，尾部数据会被整体丢掉。
 */
static void bt_file_eof_check(void)
{
    uint32_t now, tail, head;

    g_eof_run++;                               /* 心跳：本函数到底有没有被周期调用 */

    if (s_state != BT_FILE_RECV) { g_eof_v_state++; return; }
    if (s_size != 0u)            { g_eof_v_size++;  return; }  /* 非裸流：按长度收全 */
    if (s_recv == 0u)            { g_eof_v_recv++;  return; }  /* 还没收到字节 */

    portENTER_CRITICAL(&s_mux);
    tail = s_tail;
    head = s_head;
    portEXIT_CRITICAL(&s_mux);
    if (tail != head)            { g_eof_v_ring++;  return; }  /* 还有字节没被取走 */

    now = (uint32_t)(esp_timer_get_time() / 1000);
    {
        uint32_t idle = (uint32_t)(now - s_last_rx_ms);
        g_eof_idle = idle;                     /* 暴露给 $BS：看空闲到底累积到多少 */
        if (idle > BF_EOF_IDLE_MS)
        {
            s_state = BT_FILE_DONE;
            g_btf_done++;
            g_eof_fired++;
            ESP_LOGI(TAG, "裸流收全（空闲 %lums 无新字节）: %s，共 %lu 字节",
                     (unsigned long)idle, s_name, (unsigned long)s_recv);
        }
        else
        {
            g_eof_v_time++;
        }
    }
}

void bt_file_poll(void)
{
    if (s_test_on == 0) {
        /* 真实 SPP 会话：数据由回调推进，但"文件发完了没有"得靠这里的心跳来判。
         * ⚠ 本函数由命令任务每 ≤50 ms 调一次（uart_read_bytes 超时 50 ms），
         *   频率足够，不需要另外起定时器。 */
        bt_file_eof_check();
        return;
    }
    if (s_test_hdr_sent == 0) {
        uint8_t h[54];
        bmp_header(h, s_test_w, s_test_h);
        if (ring_push_locked(h, sizeof(h)) == sizeof(h)) {
            s_test_hdr_sent = 1;
        }
        return;
    }

    uint32_t stride = bmp_row_bytes(s_test_w);
    while (s_test_row < s_test_h) {
        if (ring_free() < stride) {
            break;                       /* 环不够一整行：等下一拍 */
        }
        bmp_row(s_rowbuf, s_test_w, s_test_row);
        if (ring_push_locked(s_rowbuf, stride) < stride) {
            g_btf_overrun++;
            break;
        }
        s_test_row++;
    }

    /* 收满：整张图都进环了（s_recv 是"生产的字节数"，自测源与真实 SPP 语义一致） */
    if (s_test_row >= s_test_h && s_test_hdr_sent == 1) {
        s_recv = s_size;
        if (s_state == BT_FILE_RECV && ring_free() == BF_RING_CAP - 1u - 0u) {
            /* 环空 = STM32 已全部取走 */
        }
    }
}

/* ---------------------------------------------------------------------------
 * 会话控制
 * ------------------------------------------------------------------------- */
static void session_reset(void)
{
    portENTER_CRITICAL(&s_mux);
    s_head = 0u;
    s_tail = 0u;
    portEXIT_CRITICAL(&s_mux);
    s_state   = BT_FILE_IDLE;
    s_name[0] = '\0';
    s_size    = 0u;
    s_recv    = 0u;
    s_taken   = 0u;
    s_seq     = 0u;
    s_in_header = 1;
    s_hdr_len   = 0;
    memset(s_hdr, 0, sizeof(s_hdr));
    s_test_on = 0;
    s_test_row = 0u;
    s_test_hdr_sent = 0;
    s_has_last  = 0;
    s_last_len  = 0u;
    /* 空闲计时的起点取"会话开启"这一刻 ⇒ 裸流在未收到任何字节前（s_recv==0）
     * 不会误判收全；收到第一字节后由 bt_file_push 接管刷新。 */
    s_last_rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
}

bool bt_file_open(void)
{
    session_reset();
    s_state = BT_FILE_WAIT;
    s_peer  = false;
    g_btf_sessions++;
    ESP_LOGI(TAG, "文件会话开启，等待对端连接 / 文件头");
    return true;
}

void bt_file_abort(void)
{
    if (s_state == BT_FILE_IDLE) {
        return;
    }
    ESP_LOGW(TAG, "文件会话中止（已收 %lu 字节）", (unsigned long)s_recv);
    session_reset();
}

bool bt_file_test_open(unsigned w, unsigned h)
{
    if (w < 8u || w > BF_MAX_W || h < 8u || h > BF_MAX_H) {
        return false;
    }
    session_reset();
    s_test_on  = 1;
    s_test_w   = w;
    s_test_h   = h;
    s_size     = bmp_file_bytes(w, h);
    strncpy(s_name, "bt_test.bmp", sizeof(s_name) - 1);
    s_peer     = true;                   /* 自测无真实对端，直接算已连 */
    s_state    = BT_FILE_RECV;
    s_in_header = 0;                     /* 自测不走头部解析 */
    g_btf_sessions++;
    ESP_LOGI(TAG, "自测会话: %ux%u BMP = %lu 字节", w, h, (unsigned long)s_size);
    return true;
}

/* ---------------------------------------------------------------------------
 * 取块
 * ------------------------------------------------------------------------- */
size_t bt_file_take(uint8_t *buf, size_t cap)
{
    if (buf == NULL || cap == 0u) {
        return 0u;
    }
    bt_file_poll();                      /* 自测源按需补货 */

    size_t n = 0u;
    portENTER_CRITICAL(&s_mux);
    while (n < cap && s_tail != s_head) {
        buf[n++] = s_ring[s_tail];
        s_tail = (s_tail + 1u) & BF_RING_MASK;
    }
    portEXIT_CRITICAL(&s_mux);
    if (n > 0u) {
        s_taken += (uint32_t)n;
        g_btf_tx_bytes += (uint32_t)n;
    }

    /* 收满判定：有声明的总长、已收够、且环已清空 */
    if (s_size > 0u && s_recv >= s_size && s_state == BT_FILE_RECV && s_tail == s_head) {
        s_state = BT_FILE_DONE;
        g_btf_done++;
        ESP_LOGI(TAG, "文件收全: %s %lu 字节", s_name, (unsigned long)s_size);
    }
    return n;
}

/* ---------------------------------------------------------------------------
 * 按序号取块（命令层唯一入口）—— 序号语义见 bt_file.h
 * ------------------------------------------------------------------------- */
uint32_t bt_file_next_seq(void) { return s_seq; }

int bt_file_get_chunk(uint32_t seq, uint8_t *buf, size_t cap, size_t *out_len)
{
    if (buf == NULL || out_len == NULL || cap < BT_FILE_CHUNK_MAX) {
        return -1;
    }

    /* ---- ① 主机要的正是"下一块"：从环里取新的 ---- */
    if (seq == s_seq) {
        size_t n = bt_file_take(buf, cap);
        if (n == 0u) {
            return 0;                    /* 暂时没有数据：让主机稍后再来 */
        }
        memcpy(s_last, buf, n);          /* 留副本供重传 */
        s_last_len = (uint32_t)n;
        s_has_last = 1;
        s_seq++;
        g_btf_chunks++;
        *out_len = n;
        return 1;
    }

    /* ---- ② 主机要"上一块"：说明它那边 CRC 没过，原样重发 ---- */
    if (s_has_last && seq + 1u == s_seq) {
        memcpy(buf, s_last, s_last_len);
        *out_len = s_last_len;
        g_btf_retx++;
        ESP_LOGW(TAG, "重发第 %lu 块（%lu 字节）", (unsigned long)seq,
                 (unsigned long)s_last_len);
        return 1;
    }

    /* ---- ③ 其它序号：对不上（主机可能刚复位完，序号从头来）---- */
    g_btf_badseq++;
    ESP_LOGW(TAG, "GET 序号越界: 请求 %lu，本端下一块是 %lu",
             (unsigned long)seq, (unsigned long)s_seq);
    return -1;
}

/* ---------------------------------------------------------------------------
 * 状态查询（供 $BT 帧组装）—— 见 bt_file.h 的声明
 * ------------------------------------------------------------------------- */
bt_file_state_t bt_file_state(void)          { return (bt_file_state_t)s_state; }
const char     *bt_file_name(void)           { return s_name; }
uint32_t        bt_file_size(void)           { return s_size; }
uint32_t        bt_file_recv(void)           { return s_taken; }   /* 报"已交付 STM32 的量"更贴合进度条 */
uint32_t        bt_file_taken(void)          { return s_taken; }
bool            bt_file_is_open(void)        { return s_state == BT_FILE_WAIT || s_state == BT_FILE_RECV; }
void            bt_file_set_peer_connected(bool on) { s_peer = on; }
bool            bt_file_peer_connected(void) { return s_peer; }

void bt_file_init(void)
{
    session_reset();
    ESP_LOGI(TAG, "bt_file 就绪（环 %u 字节）", (unsigned)BF_RING_CAP);
}
