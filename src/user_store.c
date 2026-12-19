/* ===========================================================================
 * 本机用户数据持久化实现（设计/格式/约束见 user_store.h 顶部）
 *
 * P0 加固（2026-12-18）：
 *   1) 事务写：写 .TMP → f_sync/f_close 检查 → 回读校验(CRC32＋长度＋代数)
 *      → 旧正式文件改名 .BAK（不再先删旧）→ .TMP 改名正式 → 再校验 → 删 .BAK。
 *      任一步骤断电，启动扫描 正式/.TMP/.BAK 三个文件，选代数最高且校验通过的恢复。
 *   2) 状态区分：OK / NOT_FOUND / CORRUPT / IO_ERROR。读失败（I/O 或校验坏）
 *      不再回退默认后允许保存覆盖原文件：显示默认但封锁写入（-5），直到重新加载成功。
 *      聊天追加读失败也绝不重建截断历史。
 *   3) 文件格式 v2：`<NAME>,2,<gen>,<CRC32 8hex>,<len>\n` + 正文；
 *      旧 v1（`<NAME>,1\n` + 正文）仍可读，下次保存升级为 v2。
 * =========================================================================== */

#include "user_store.h"
#include "fatfs_port.h"
#include "img_store.h"
#include "ff.h"
#include "stm32h7xx_hal.h"

#include <stdio.h>
#include <string.h>

/* R6 测量：把公开 API 改名到 us_impl_*，文件末尾再包一层计时器。
 * 文件内部的相互调用保留直连，避免重复计时；UI 经头文件看到的仍是原名。 */
#define BoardContacts_Count  us_impl_BoardContacts_Count
#define BoardContacts_Get    us_impl_BoardContacts_Get
#define BoardContacts_Save   us_impl_BoardContacts_Save
#define BoardContacts_Delete us_impl_BoardContacts_Delete
#define BoardTasks_Count     us_impl_BoardTasks_Count
#define BoardTasks_Get       us_impl_BoardTasks_Get
#define BoardTasks_SetDone   us_impl_BoardTasks_SetDone
#define BoardTasks_Add       us_impl_BoardTasks_Add
#define BoardChat_Load       us_impl_BoardChat_Load
#define BoardChat_Append     us_impl_BoardChat_Append
#define BoardContacts_SaveAsync   us_impl_BoardContacts_SaveAsync
#define BoardContacts_DeleteAsync us_impl_BoardContacts_DeleteAsync
#define BoardTasks_SetDoneAsync   us_impl_BoardTasks_SetDoneAsync
#define BoardTasks_AddAsync       us_impl_BoardTasks_AddAsync
#define BoardChat_AppendAsync     us_impl_BoardChat_AppendAsync

/* ---- 诊断量（DTCM .bss；SWD 可读，见 user_store.h）---- */
volatile uint32_t g_db_rc      = 0xFFFFFFFFu;
volatile uint32_t g_db_bytes   = 0;
volatile uint32_t g_db_loads   = 0;
volatile uint32_t g_db_saves   = 0;
volatile uint32_t g_db_status  = 0;    /* 最近一次加载状态（US_ST_*） */
volatile uint32_t g_db_gen     = 0;    /* 最近一次成功写/读的代数 */
volatile uint32_t g_db_recover = 0;    /* 启动恢复提升/回滚次数 */
volatile uint32_t g_db_inj_stage = 0;  /* 事务阶段注入：1/2/3 */
volatile uint32_t g_db_inj_hit   = 0;  /* 命中阶段（非 0 时调用方不做自动重载） */
volatile uint32_t g_db_inj_io    = 0;  /* 1=强制所有读路径返回 I/O 错误（兼容旧用例） */
volatile uint32_t g_db_inj_io_mask = 0; /* 按槽注入：bit0=D0 bit1=D1 bit2=旧BAK */
volatile uint32_t g_db_load_level  = US_LVL_EMPTY; /* R10-04：最近加载恢复等级 */
volatile uint32_t g_db_unknown     = 0;  /* R10-03：同步写结果未知（撤销删除失败）次数 */
volatile uint32_t g_db_inj_unlink_fail = 0; /* >0：下一次目标槽回滚/撤销删除强制失败一次 */
volatile uint32_t g_db_inj_unlink_hits = 0;

/* R6 存储耗时诊断（us，DWT@400MHz）：UI 回调总耗时 + 事务各阶段。
 * 阶段：0 mount/mkdir，1 TMP 写+sync+close，2 TMP 回读校验，
 *       3 正式→BAK，4 TMP→正式，5 正式回读校验，6 删 BAK。 */
volatile uint32_t g_db_perf_calls = 0;
volatile uint32_t g_db_perf_last_us = 0;
volatile uint32_t g_db_perf_max_us = 0;
volatile uint32_t g_db_perf_over16 = 0;
volatile uint32_t g_db_perf_over50 = 0;
volatile uint32_t g_db_perf_stage_max_us[7];
volatile uint32_t g_db_perf_stage_last_us[7];

static uint32_t us_perf_now(void) { return DWT->CYCCNT; }
static uint32_t us_perf_us(uint32_t t0) { return (us_perf_now() - t0) / 400u; }

static void us_perf_api(uint32_t t0)
{
    uint32_t us = us_perf_us(t0);
    g_db_perf_calls++;
    g_db_perf_last_us = us;
    if (us > g_db_perf_max_us) { g_db_perf_max_us = us; }
    if (us > 16000u) { g_db_perf_over16++; }
    if (us > 50000u) { g_db_perf_over50++; }
}

static void us_perf_stage(uint32_t stage, uint32_t t0)
{
    uint32_t us = us_perf_us(t0);
    g_db_perf_stage_last_us[stage] = us;
    if (us > g_db_perf_stage_max_us[stage]) { g_db_perf_stage_max_us[stage] = us; }
}

#define US_DIR           "/YMGUI/DATA"
#define US_CONTACTS_NAME "YMCONTACTS"
#define US_TASKS_NAME    "YMTASKS"
#define US_CHAT_NAME     "YMCHAT"
#define US_CONTACTS_PATH US_DIR "/CONTACTS.TXT"
#define US_TASKS_PATH    US_DIR "/TASKS.TXT"
#define US_BUF_MAX       2048u
#define US_HDR_MAX       56u

typedef struct
{
    char name[US_NAME_MAX];
    char num[US_NUM_MAX];
} UsContact;

typedef struct
{
    char    text[US_TASK_MAX];
    uint8_t done;
} UsTask;

/* 缓存与读写缓冲放 SRAM2（不占 DTCM/heap0；NOLOAD，启动已清零再由 loaded 标志惰性加载） */
__attribute__((section(".bss_sram2"), aligned(8)))
static UsContact s_contacts[US_MAX_CONTACTS];
__attribute__((section(".bss_sram2"), aligned(8)))
static UsTask s_tasks[US_MAX_TASKS];
__attribute__((section(".bss_sram2"), aligned(8)))
static char s_buf[US_BUF_MAX];
__attribute__((section(".bss_sram2"), aligned(8)))
static char s_buf2[US_BUF_MAX];

/* -1 = 还没从卡加载过（普通 .bss，暖复位会清零） */
static int s_nc = -1;
static int s_nt = -1;
static uint32_t s_c_gen = 0;    /* 通讯录当前代数（0=无文件/旧 v1） */
static uint32_t s_t_gen = 0;
static int s_c_blocked = 0;     /* 1=加载遇到 I/O 或校验失败，禁止覆盖 */
static int s_t_blocked = 0;

/* R9-01：同路径尚未落盘的最新正文快照（定义在 Storage Service 段）。
 * 返回 1=有快照且已拷入 dst；0=队列中无该路径任务。 */
static int us_svc_latest_body(const char* path, char* dst, uint32_t cap,
                              uint32_t* out_len, uint32_t* out_gen);

/* ===================== 小工具 ===================== */

static uint32_t us_slen(const char* s)
{
    uint32_t n = 0;
    if (s != NULL)
    {
        while (s[n] != 0) { n++; }
    }
    return n;
}

/* 拷贝并把行/列分隔符替换为空格（防卡上文本格式被注入）。保证 NUL 结尾。 */
static void us_clean_copy(char* dst, uint32_t cap, const char* src)
{
    uint32_t n = 0;
    if ((dst == NULL) || (cap == 0u)) { return; }
    if (src != NULL)
    {
        while ((src[0] != 0) && (n + 1u < cap))
        {
            char c = src[0];
            if ((c == '\t') || (c == '\r') || (c == '\n')) { c = ' '; }
            dst[n++] = c;
            src++;
        }
    }
    dst[n] = 0;
}

static void us_copy(char* dst, uint32_t cap, const char* src)
{
    uint32_t n = 0;
    if ((dst == NULL) || (cap == 0u)) { return; }
    if (src != NULL)
    {
        while ((src[0] != 0) && (n + 1u < cap)) { dst[n++] = src[0]; src++; }
    }
    dst[n] = 0;
}

/* 确保 /YMGUI/DATA 存在（img_scan_mkdir 会先补父目录 /YMGUI） */
static int us_ensure_dir(void)
{
    return img_scan_mkdir(US_DIR);
}

static int us_derived(const char* path, const char* suffix, char* out, uint32_t cap)
{
    uint32_t n = us_slen(path);
    uint32_t m = us_slen(suffix);
    if (n + m + 1u > cap) { return -1; }
    memcpy(out, path, n);
    memcpy(out + n, suffix, m + 1u);
    return 0;
}

static int us_unlink_if_exists(const char* path)
{
    FRESULT fr = f_unlink(path);
    return ((fr == FR_OK) || (fr == FR_NO_FILE) || (fr == FR_NO_PATH)) ? 0 : -1;
}

/* ===================== R10-01 路径级已提交代数缓存 =====================
 * 记录每个逻辑路径“当前已提交（盘上最高有效）的 v3 代数”。异步任务在
 * stage 1 打开目标槽前以 base+1 重新排定代数与槽位：任一前序任务失败
 * 被释放后，后续任务自动落到“最后有效槽的另一侧”，绝不会用
 * FA_CREATE_ALWAYS 截断唯一有效数据（修复 v3 首版按入队代数选槽的跳号风险）。 */
#define US_GEN_CACHE_N 6u
typedef struct
{
    char     path[48];
    uint32_t gen;
    uint8_t  valid;
} UsGenCache;

__attribute__((section(".bss_sram2"), aligned(8)))
static UsGenCache s_gen_cache[US_GEN_CACHE_N];
static uint8_t s_gen_rr = 0u;

static void us_gen_set(const char* path, uint32_t gen)
{
    uint32_t i, slot = 0xFFFFFFFFu;
    for (i = 0u; i < US_GEN_CACHE_N; ++i)
    {
        if ((s_gen_cache[i].valid != 0u) && (strcmp(s_gen_cache[i].path, path) == 0))
        {
            s_gen_cache[i].gen = gen;
            return;
        }
        if ((slot == 0xFFFFFFFFu) && (s_gen_cache[i].valid == 0u)) { slot = i; }
    }
    if (slot == 0xFFFFFFFFu)
    {
        slot = (uint32_t)s_gen_rr;      /* 表满：轮转覆盖最旧表项 */
        s_gen_rr = (uint8_t)((s_gen_rr + 1u) % US_GEN_CACHE_N);
        s_gen_cache[slot].valid = 0u;
    }
    {
        uint32_t k = 0u;
        while ((k + 1u < sizeof(s_gen_cache[slot].path)) && (path[k] != 0))
        {
            s_gen_cache[slot].path[k] = path[k];
            k++;
        }
        s_gen_cache[slot].path[k] = 0;
    }
    s_gen_cache[slot].gen = gen;
    s_gen_cache[slot].valid = 1u;
}

static int us_gen_get(const char* path, uint32_t* out_gen)
{
    uint32_t i;
    for (i = 0u; i < US_GEN_CACHE_N; ++i)
    {
        if ((s_gen_cache[i].valid != 0u) && (strcmp(s_gen_cache[i].path, path) == 0))
        {
            if (out_gen != NULL) { *out_gen = s_gen_cache[i].gen; }
            return 1;
        }
    }
    return 0;
}

/* 目标槽回滚/撤销删除：检查注入并返回真实结果（0=已删/本不存在，-1=删除失败）。 */
static int us_unlink_target(const char* path)
{
    if (g_db_inj_unlink_fail != 0u)
    {
        g_db_inj_unlink_fail--;
        g_db_inj_unlink_hits++;
        return -1;
    }
    return us_unlink_if_exists(path);
}

/* 标准 CRC32（反射多项式 0xEDB88320），逐位实现省查表 Flash。 */
static uint32_t us_crc32(const char* p, uint32_t n)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;
    int k;
    for (i = 0u; i < n; ++i)
    {
        crc ^= (uint8_t)p[i];
        for (k = 0; k < 8; ++k)
        {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint32_t us_make_hdr(char* out, uint32_t cap, const char* name,
                            uint32_t gen, uint32_t crc, uint32_t len)
{
    int n = snprintf(out, (size_t)cap, "%s,3,%lu,%08lX,%lu\n",
                     name, (unsigned long)gen, (unsigned long)crc, (unsigned long)len);
    if ((n <= 0) || ((uint32_t)n >= cap)) { return 0u; }
    return (uint32_t)n;
}

static int us_hexval(char c)
{
    if ((c >= '0') && (c <= '9')) { return c - '0'; }
    if ((c >= 'a') && (c <= 'f')) { return c - 'a' + 10; }
    if ((c >= 'A') && (c <= 'F')) { return c - 'A' + 10; }
    return -1;
}

/* 解析一行头（p[0..n) 含结尾 '\n'）。返回 1=OK，0=不是该格式。 */
static int us_parse_hdr(const char* p, uint32_t n, const char* name,
                        uint32_t* hlen, int* legacy, uint32_t* gen,
                        uint32_t* crc, uint32_t* bodylen)
{
    uint32_t nl = us_slen(name);
    uint32_t i;
    uint32_t g = 0u, cl = 0u, bl = 0u;
    int d;

    if (n < nl + 3u) { return 0; }
    for (i = 0u; i < nl; ++i)
    {
        if (p[i] != name[i]) { return 0; }
    }
    i = nl;
    if (p[i++] != ',') { return 0; }

    if (p[i] == '1')
    {
        if ((i + 2u != n) || (p[i + 1u] != '\n')) { return 0; }
        *hlen    = n;
        *legacy  = 1;
        *gen     = 0u;
        *crc     = 0u;
        *bodylen = 0u;
        return 1;
    }
    if ((p[i] != '2') && (p[i] != '3')) { return 0; }
    i++;
    if (p[i++] != ',') { return 0; }

    /* gen：至少 1 位十进制 */
    d = 0;
    while ((i < n) && (p[i] >= '0') && (p[i] <= '9') && (d < 9))
    {
        g = g * 10u + (uint32_t)(p[i] - '0');
        i++;
        d++;
    }
    if ((d == 0) || (i >= n) || (p[i] != ',')) { return 0; }
    i++;

    /* crc：恰好 8 位十六进制 */
    for (d = 0; d < 8; ++d)
    {
        int hv = (i < n) ? us_hexval(p[i]) : -1;
        if (hv < 0) { return 0; }
        cl = (cl << 4) | (uint32_t)hv;
        i++;
    }
    if ((i >= n) || (p[i] != ',')) { return 0; }
    i++;

    /* bodylen：十进制 */
    d = 0;
    while ((i < n) && (p[i] >= '0') && (p[i] <= '9') && (d < 7))
    {
        bl = bl * 10u + (uint32_t)(p[i] - '0');
        i++;
        d++;
    }
    if (d == 0) { return 0; }
    if ((i + 1u != n) || (p[i] != '\n')) { return 0; }

    *hlen    = n;
    *legacy  = 0;
    *gen     = g;
    *crc     = cl;
    *bodylen = bl;
    return 1;
}

/* 从文件当前位置读一行头（最多 55 字节）。返回 0=OK，-1=I/O，-2=格式坏。 */
static int us_read_hdr(FIL* f, const char* name, char* hdr, uint32_t* hlen,
                       int* legacy, uint32_t* gen, uint32_t* crc, uint32_t* bodylen)
{
    uint32_t n = 0u;
    char c;
    FRESULT fr;
    UINT br = 0;

    while (n < (US_HDR_MAX - 1u))
    {
        fr = f_read(f, &c, 1u, &br);
        if (fr != FR_OK) { return -1; }
        if (br == 0u) { break; }
        hdr[n++] = c;
        if (c == '\n') { break; }
    }
    hdr[n] = 0;
    if ((n == 0u) || (hdr[n - 1u] != '\n')) { return -2; }
    if (us_parse_hdr(hdr, n, name, hlen, legacy, gen, crc, bodylen) == 0) { return -2; }
    return 0;
}

/* ---- 只检查文件是否完整（流式读，不占 s_buf）----
 * 返回 US_ST_*；ok 时 *out_gen 填代数。 */
/* 按候选文件注入 I/O 错误：未知状态的文件必须被恢复逻辑原样保留。 */
static int us_inj_io_path(const char* path)
{
    uint32_t n, bit;
    if (g_db_inj_io != 0u) { return 1; }
    n = us_slen(path);
    if ((n >= 3u) && (strcmp(path + n - 3u, ".D0") == 0)) { bit = 1u; }
    else if ((n >= 3u) && (strcmp(path + n - 3u, ".D1") == 0)) { bit = 2u; }
    else if ((n >= 4u) && (strcmp(path + n - 4u, ".BAK") == 0)) { bit = 4u; }
    else if ((n >= 4u) && (strcmp(path + n - 4u, ".TMP") == 0)) { bit = 2u; }
    else { bit = 1u; }
    return (g_db_inj_io_mask & bit) != 0u ? 1 : 0;
}

static int us_probe(const char* path, const char* name, uint32_t* out_gen)
{
    FIL f;
    FILINFO fi;
    FRESULT fr;
    FSIZE_t sz;
    char hdr[US_HDR_MAX];
    uint32_t hlen = 0, gen = 0, crc = 0, blen = 0;
    int legacy = 0;
    uint32_t crc_calc = 0xFFFFFFFFu;
    uint32_t total = 0;
    uint8_t buf[64];
    UINT br = 0;
    int rc;

    if (us_inj_io_path(path) != 0) { return US_ST_IOERR; }
    if (fatfs_ensure_mounted() != 0) { return US_ST_IOERR; }
    fr = f_open(&f, path, FA_READ);
    if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH)) { return US_ST_NF; }
    if (fr != FR_OK) { return US_ST_IOERR; }
    (void)fi;
    sz = f_size(&f);
    if (sz == 0) { (void)f_close(&f); return US_ST_CORRUPT; }

    rc = us_read_hdr(&f, name, hdr, &hlen, &legacy, &gen, &crc, &blen);
    if (rc == -1) { (void)f_close(&f); return US_ST_IOERR; }
    if (rc < 0)   { (void)f_close(&f); return US_ST_CORRUPT; }

    if (legacy != 0)
    {
        (void)f_close(&f);
        *out_gen = 0u;
        return US_ST_OK;
    }

    if (((uint64_t)hlen + (uint64_t)blen) != (uint64_t)sz)
    {
        (void)f_close(&f);
        return US_ST_CORRUPT;
    }

    while (total < blen)
    {
        uint32_t want = blen - total;
        uint32_t k;
        if (want > sizeof(buf)) { want = (uint32_t)sizeof(buf); }
        fr = f_read(&f, buf, (UINT)want, &br);
        if ((fr != FR_OK) || (br != (UINT)want)) { (void)f_close(&f); return US_ST_IOERR; }
        for (k = 0u; k < want; ++k)
        {
            int b;
            crc_calc ^= (uint32_t)buf[k];
            for (b = 0; b < 8; ++b)
            {
                uint32_t mask = (uint32_t)(-(int32_t)(crc_calc & 1u));
                crc_calc = (crc_calc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        total += want;
    }
    (void)f_close(&f);
    if ((crc_calc ^ 0xFFFFFFFFu) != crc) { return US_ST_CORRUPT; }
    *out_gen = gen;
    return US_ST_OK;
}

/* ===================== R9-06 v3 双槽日志格式 =====================
 * 逻辑路径 .../NAME.TXT 对应两个物理槽 .../NAME.TXT.D0 / .D1。
 * 新记录 gen = 旧 gen + 1，写入槽 (gen & 1)；另一槽保存上一有效版本。
 * 写入不再 rename/unlink：目标槽写完 -> f_sync -> f_close -> 回读校验即提交。
 * 断电/写坏时目标槽 CRC/长度非法，加载自动选另一槽的有效最高代数。 */
static int us_slot_path(const char* path, uint32_t slot, char* out, uint32_t cap)
{
    return us_derived(path, ((slot & 1u) != 0u) ? ".D1" : ".D0", out, cap);
}

/* 删除某逻辑路径的全部存储变体：v3 双槽 + legacy 正式/TMP/BAK（测试清理用）。 */
static void us_remove_all_variants(const char* path)
{
    char t[64];
    (void)us_unlink_if_exists(path);
    if (us_slot_path(path, 0u, t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
    if (us_slot_path(path, 1u, t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
    if (us_derived(path, ".TMP", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
    if (us_derived(path, ".BAK", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
}

/* 读取一个 v3/v2 槽：校验头/长度/CRC 后把正文写到 dst（capBuf 含 NUL）。 */
static int us_read_slot(const char* spath, const char* name, char* dst, uint32_t capBuf,
                        uint32_t* out_len, uint32_t* out_gen)
{
    FIL f;
    FSIZE_t sz;
    FRESULT fr;
    char hdr[US_HDR_MAX];
    uint32_t hlen = 0u, gen = 0u, crc = 0u, blen = 0u;
    int legacy = 0, rc;
    UINT br = 0;

    if (us_inj_io_path(spath) != 0) { return US_ST_IOERR; }
    if (fatfs_ensure_mounted() != 0) { return US_ST_IOERR; }
    fr = f_open(&f, spath, FA_READ);
    if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH)) { return US_ST_NF; }
    if (fr != FR_OK) { return US_ST_IOERR; }
    sz = f_size(&f);
    if (sz == 0) { (void)f_close(&f); return US_ST_CORRUPT; }

    rc = us_read_hdr(&f, name, hdr, &hlen, &legacy, &gen, &crc, &blen);
    if (rc == -1) { (void)f_close(&f); return US_ST_IOERR; }
    if (rc < 0)   { (void)f_close(&f); return US_ST_CORRUPT; }
    if (legacy != 0) { (void)f_close(&f); return US_ST_CORRUPT; }  /* 槽不接受无 CRC 的 v1 */
    if (((uint64_t)hlen + (uint64_t)blen) != (uint64_t)sz) { (void)f_close(&f); return US_ST_CORRUPT; }
    if (blen >= capBuf) { (void)f_close(&f); return US_ST_CORRUPT; }
    if (blen > 0u)
    {
        fr = f_read(&f, dst, (UINT)blen, &br);
        if ((fr != FR_OK) || (br != (UINT)blen)) { (void)f_close(&f); return US_ST_IOERR; }
    }
    (void)f_close(&f);
    dst[blen] = 0;
    if (us_crc32(dst, blen) != crc) { return US_ST_CORRUPT; }
    *out_len = blen;
    *out_gen = gen;
    return US_ST_OK;
}

/* 两槽中选择 gen 最高且校验通过的正文到 s_buf。
 * 任一槽 I/O 失败 -> IOERR（未知状态不得被忽略）；
 * 两槽都不存在 -> NF（交给 legacy v1/v2 回退）；
 * 槽存在但都无效 -> CORRUPT。
 * R10-04：out_degraded=1 表示“另一槽存在但损坏/无效，本次靠低代有效槽恢复”。 */
static int us_load_slots(const char* path, const char* name, uint32_t maxlen,
                         uint32_t* out_len, uint32_t* out_gen, int* out_degraded)
{
    char sp0[64], sp1[64];
    uint32_t l0 = 0u, g0 = 0u, l1 = 0u, g1 = 0u;
    int st0, st1, best = -1;

    if (out_degraded != NULL) { *out_degraded = 0; }
    s_buf[0] = 0;
    if ((us_slot_path(path, 0u, sp0, sizeof(sp0)) != 0) ||
        (us_slot_path(path, 1u, sp1, sizeof(sp1)) != 0)) { return US_ST_IOERR; }

    st0 = us_read_slot(sp0, name, s_buf, US_BUF_MAX, &l0, &g0);
    if ((st0 == US_ST_OK) && (l0 > maxlen)) { st0 = US_ST_CORRUPT; }
    st1 = us_read_slot(sp1, name, s_buf2, US_BUF_MAX, &l1, &g1);
    if ((st1 == US_ST_OK) && (l1 > maxlen)) { st1 = US_ST_CORRUPT; }

    if ((st0 == US_ST_IOERR) || (st1 == US_ST_IOERR)) { return US_ST_IOERR; }

    if (st0 == US_ST_OK) { best = 0; }
    if ((st1 == US_ST_OK) && ((best < 0) || (g1 > g0))) { best = 1; }

    if (best == 0)
    {
        if ((out_degraded != NULL) && (st1 == US_ST_CORRUPT)) { *out_degraded = 1; }
        *out_len = l0;
        *out_gen = g0;
        return US_ST_OK;
    }
    if (best == 1)
    {
        if ((out_degraded != NULL) && (st0 == US_ST_CORRUPT)) { *out_degraded = 1; }
        memcpy(s_buf, s_buf2, l1 + 1u);
        *out_len = l1;
        *out_gen = g1;
        return US_ST_OK;
    }
    if ((st0 == US_ST_NF) && (st1 == US_ST_NF)) { return US_ST_NF; }
    return US_ST_CORRUPT;
}

/* ---- 启动/加载前恢复：正式 / .TMP / .BAK 三选一（仅 legacy v1/v2 使用）---- */
static int us_recover(const char* path, const char* name)
{
    char c[3][64];
    int  st[3];
    uint32_t gen[3];
    uint32_t i;
    int  best = -1;
    uint32_t best_gen = 0u;
    int  any_io = 0;
    int  any_corrupt = 0;
    int  moved_bak = 0;

    if (us_derived(path, "", c[0], sizeof(c[0])) != 0) { return US_ST_IOERR; }
    if (us_derived(path, ".TMP", c[1], sizeof(c[1])) != 0) { return US_ST_IOERR; }
    if (us_derived(path, ".BAK", c[2], sizeof(c[2])) != 0) { return US_ST_IOERR; }

    for (i = 0u; i < 3u; ++i)
    {
        gen[i] = 0u;
        st[i] = us_probe(c[i], name, &gen[i]);
        if (st[i] == US_ST_IOERR) { any_io = 1; }
        if (st[i] == US_ST_CORRUPT) { any_corrupt = 1; }
        if (st[i] == US_ST_OK)
        {
            if ((best < 0) || (gen[i] > best_gen))
            {
                best = (int)i;
                best_gen = gen[i];
            }
        }
    }

    if (best < 0)
    {
        if (any_io != 0) { return US_ST_IOERR; }
        if (any_corrupt != 0) { return US_ST_CORRUPT; }
        return US_ST_NF;
    }

    if (best == 0)
    {
        /* 正式文件最好：清理坏/旧附属文件（I/O 不明的不动） */
        for (i = 1u; i < 3u; ++i)
        {
            if ((st[i] != US_ST_NF) && (st[i] != US_ST_IOERR))
            {
                (void)us_unlink_if_exists(c[i]);
            }
        }
        return US_ST_OK;
    }

    if (best == 1)
    {
        /* 提升已验证的 TMP（更新的一笔事务）。
         * 未知状态的正式/BAK 一律不删：读失败不等于数据无效，
         * 必须保留现场并封锁，等外部诊断或人工恢复。 */
        if ((st[0] == US_ST_IOERR) || (st[2] == US_ST_IOERR)) { return US_ST_IOERR; }
        if (st[0] == US_ST_OK)
        {
            if ((st[2] != US_ST_NF) && (us_unlink_if_exists(c[2]) != 0)) { return US_ST_IOERR; }
            if (f_rename(c[0], c[2]) != FR_OK) { return US_ST_IOERR; }
            moved_bak = 1;
        }
        else if (st[0] == US_ST_CORRUPT)
        {
            if (us_unlink_if_exists(c[0]) != 0) { return US_ST_IOERR; }
        }
        if (f_rename(c[1], c[0]) != FR_OK)
        {
            if (moved_bak != 0) { (void)f_rename(c[2], c[0]); }
            return US_ST_IOERR;
        }
        /* moved_bak=1 表示旧正式已安全转存到 BAK，新正式已回读校验通过；
         * 此时才允许删除 BAK。其余情况保留候选文件，不做不可逆销毁。 */
        if (moved_bak != 0) { (void)us_unlink_if_exists(c[2]); }
        g_db_recover++;
        return US_ST_OK;
    }

    /* best == 2：正式缺失/损坏时用 BAK 回滚 */
    if (st[0] == US_ST_IOERR) { return US_ST_IOERR; }
    if (st[0] != US_ST_NF)
    {
        if (us_unlink_if_exists(c[0]) != 0) { return US_ST_IOERR; }
    }
    if (f_rename(c[2], c[0]) != FR_OK) { return US_ST_IOERR; }
    if ((st[1] != US_ST_NF) && (st[1] != US_ST_IOERR))
    {
        (void)us_unlink_if_exists(c[1]);
    }
    g_db_recover++;
    return US_ST_OK;
}

/* legacy v1/v2 读出正文到 s_buf（恢复 → 解析 → 校验）。 */
static int us_load_legacy(const char* path, const char* name, uint32_t maxlen,
                          uint32_t* out_len, uint32_t* out_gen)
{
    int st;
    FIL f;
    FILINFO fi;
    FRESULT fr;
    FSIZE_t sz;
    char hdr[US_HDR_MAX];
    uint32_t hlen = 0, gen = 0, crc = 0, blen = 0;
    int legacy = 0;
    int rc;
    UINT br = 0;

    st = us_recover(path, name);
    g_db_status = (uint32_t)st;
    if (st != US_ST_OK) { g_db_rc = (uint32_t)st; return st; }

    s_buf[0] = 0;
    if (fatfs_ensure_mounted() != 0) { g_db_status = US_ST_IOERR; return US_ST_IOERR; }
    if (g_db_inj_io != 0u) { g_db_status = US_ST_IOERR; g_db_rc = 0xFFFFFFFEu; return US_ST_IOERR; }
    fr = f_open(&f, path, FA_READ);
    if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH)) { return US_ST_NF; }
    if (fr != FR_OK) { g_db_status = US_ST_IOERR; return US_ST_IOERR; }
    (void)fi;
    sz = f_size(&f);

    rc = us_read_hdr(&f, name, hdr, &hlen, &legacy, &gen, &crc, &blen);
    if (rc == -1) { (void)f_close(&f); return US_ST_IOERR; }
    if (rc < 0)   { (void)f_close(&f); return US_ST_CORRUPT; }

    if (legacy != 0)
    {
        if ((uint64_t)sz < (uint64_t)hlen) { (void)f_close(&f); return US_ST_CORRUPT; }
        blen = (uint32_t)((uint64_t)sz - (uint64_t)hlen);
        crc  = 0u;
    }
    else if (((uint64_t)hlen + (uint64_t)blen) != (uint64_t)sz)
    {
        (void)f_close(&f);
        return US_ST_CORRUPT;
    }

    if (blen > maxlen) { (void)f_close(&f); return US_ST_CORRUPT; }

    if (blen > 0u)
    {
        fr = f_read(&f, s_buf, (UINT)blen, &br);
        if ((fr != FR_OK) || (br != (UINT)blen)) { (void)f_close(&f); return US_ST_IOERR; }
    }
    (void)f_close(&f);
    s_buf[blen] = 0;

    if (legacy == 0)
    {
        if (us_crc32(s_buf, blen) != crc)
        {
            g_db_status = US_ST_CORRUPT;
            return US_ST_CORRUPT;
        }
    }
    g_db_status = US_ST_OK;
    *out_len = blen;
    *out_gen = gen;
    return US_ST_OK;
}

/* 统一加载：优先 v3 双槽；仅当两槽都不存在/都无效时回退 legacy v1/v2。
 * R10-04：同时记录加载恢复等级 g_db_load_level，调用方/验收可区分：
 *   0 正常 v3 最新槽；1 v3 低代槽降级；2 legacy 旧版本救援；3 未知；4 无文件。 */
static int us_load(const char* path, const char* name, uint32_t maxlen,
                   uint32_t* out_len, uint32_t* out_gen)
{
    int deg = 0;
    int st = us_load_slots(path, name, maxlen, out_len, out_gen, &deg);
    int ls;
    if (st == US_ST_OK)
    {
        g_db_status = US_ST_OK;
        g_db_load_level = (deg != 0) ? US_LVL_DEGRADED : US_LVL_NORMAL;
        us_gen_set(path, *out_gen);
        return US_ST_OK;
    }
    if (st == US_ST_IOERR)
    {
        g_db_status = US_ST_IOERR;
        g_db_load_level = US_LVL_UNKNOWN;
        return US_ST_IOERR;
    }
    ls = us_load_legacy(path, name, maxlen, out_len, out_gen);
    if (ls == US_ST_OK)
    {
        g_db_load_level = US_LVL_LEGACY;
        us_gen_set(path, *out_gen);
        return US_ST_OK;
    }
    if (ls == US_ST_IOERR)
    {
        g_db_load_level = US_LVL_UNKNOWN;
        return US_ST_IOERR;
    }
    if (st == US_ST_CORRUPT)
    {
        g_db_status = US_ST_CORRUPT;
        g_db_load_level = US_LVL_UNKNOWN;
        return US_ST_CORRUPT;
    }
    if (ls == US_ST_NF)
    {
        g_db_load_level = US_LVL_EMPTY;
        us_gen_set(path, 0u);
    }
    else
    {
        g_db_load_level = US_LVL_UNKNOWN;   /* legacy 损坏 */
    }
    return ls;   /* NF（两槽均无文件且 legacy 也无文件）或 legacy 损坏 */
}

/* R10-01：缓存未知时从盘上重新确定某路径的已提交 v3 代数（写任务 stage 1 兜底）。
 * 返回 0=已确定（含“确实无文件 → 0 代”），-1=状态未知（IOERR/损坏，拒绝写入）。 */
static int us_gen_rescan(const char* path, const char* name)
{
    uint32_t len = 0u, gen = 0u;
    int deg = 0;
    int st = us_load_slots(path, name, US_BUF_MAX - 1u, &len, &gen, &deg);
    if (st == US_ST_OK)
    {
        g_db_load_level = (deg != 0) ? US_LVL_DEGRADED : US_LVL_NORMAL;
        us_gen_set(path, gen);
        return 0;
    }
    if (st == US_ST_NF)
    {
        int ls = us_load_legacy(path, name, US_BUF_MAX - 1u, &len, &gen);
        if (ls == US_ST_OK)
        {
            g_db_load_level = US_LVL_LEGACY;
            us_gen_set(path, gen);
            return 0;
        }
        if (ls == US_ST_NF)
        {
            g_db_load_level = US_LVL_EMPTY;
            us_gen_set(path, 0u);
            return 0;
        }
        g_db_load_level = US_LVL_UNKNOWN;
        return -1;
    }
    if (st == US_ST_CORRUPT)
    {
        /* 两槽都坏且无 legacy：无有效 v3 数据，从第 1 代重新开始（写覆盖其中一槽） */
        g_db_load_level = US_LVL_UNKNOWN;
        us_gen_set(path, 0u);
        return 0;
    }
    g_db_load_level = US_LVL_UNKNOWN;
    return -1;    /* IOERR：状态未知，不写 */
}

/* 注入点命中判定（一次性）：测试在 stage 1/2/3 留出“刚断电”的文件现场。 */
static int us_inj_hit(uint32_t stage)
{
    if (g_db_inj_stage == stage)
    {
        g_db_inj_stage = 0u;
        g_db_inj_hit   = stage;
        return 1;
    }
    return 0;
}

/* R9-06 v3 事务写：目标槽 = (gen & 1)，写头+正文 → f_sync → f_close → 回读校验。
 * 不 rename、不删 BAK：旧有效槽始终保留，失败/断电时加载自动回退旧版本。 */
static int us_write_tx(const char* path, const char* name,
                       const char* body, uint32_t len, uint32_t gen)
{
    char dst[64], hdr[US_HDR_MAX];
    uint32_t hlen, crc, pg = 0u;
    FIL f;
    FRESULT fr, frc;
    UINT bw = 0;
    int st;
    uint32_t pt0 = us_perf_now();

    if (len > (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
    /* R10-01 硬保护：若已知已提交代数，目标代数必须严格大于它（落在另一槽），
     * 不允许用旧代/同代覆盖当前唯一有效槽。 */
    {
        uint32_t cur = 0u;
        if ((us_gen_get(path, &cur) != 0) && (gen <= cur)) { gen = cur + 1u; }
    }
    if (us_slot_path(path, gen & 1u, dst, sizeof(dst)) != 0)
    {
        g_db_rc = (uint32_t)FR_INVALID_NAME;
        return -4;
    }

    crc  = us_crc32(body, len);
    hlen = us_make_hdr(hdr, sizeof(hdr), name, gen, crc, len);
    if ((hlen == 0u) || (hlen >= US_HDR_MAX)) { g_db_rc = (uint32_t)FR_INVALID_NAME; return -4; }

    if (fatfs_ensure_mounted() != 0) { g_db_rc = 0xFFFFFFFEu; return -1; }
    if (us_ensure_dir() != 0) { g_db_rc = (uint32_t)FR_NO_PATH; return -1; }
    us_perf_stage(0u, pt0); pt0 = us_perf_now();

    fr = f_open(&f, dst, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE));
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return -4; }
    fr = f_write(&f, hdr, (UINT)hlen, &bw);
    if ((fr == FR_OK) && (bw != (UINT)hlen)) { fr = FR_DENIED; }
    if (us_inj_hit(1u) != 0)   /* 现场：只写了头（半截槽），正文未写 */
    {
        (void)f_close(&f);
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }
    if (fr == FR_OK)
    {
        bw = 0;
        fr = f_write(&f, body, (UINT)len, &bw);
        if ((fr == FR_OK) && (bw != (UINT)len)) { fr = FR_DENIED; }
    }
    if (fr == FR_OK) { fr = f_sync(&f); }
    frc = f_close(&f);
    if ((fr == FR_OK) && (frc != FR_OK)) { fr = frc; }
    if (fr != FR_OK)
    {
        /* R10-03：回滚删除必须检查结果；删不掉时新半截槽可能仍在，结果未知 */
        if (us_unlink_target(dst) != 0)
        {
            g_db_unknown++;
            g_db_rc = (uint32_t)fr;
            return -7;
        }
        g_db_rc = (uint32_t)fr;
        return -4;
    }
    us_perf_stage(1u, pt0); pt0 = us_perf_now();
    if (us_inj_hit(2u) != 0)   /* 现场：新槽已完整落盘，尚未回读校验（有效新版本） */
    {
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }

    st = us_probe(dst, name, &pg);
    if ((st != US_ST_OK) || (pg != gen))
    {
        if (us_unlink_target(dst) != 0)
        {
            g_db_unknown++;
            g_db_rc = (uint32_t)FR_INT_ERR;
            return -7;
        }
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }
    us_perf_stage(2u, pt0); pt0 = us_perf_now();
    if (us_inj_hit(3u) != 0)   /* 现场：新版本已校验通过，提交统计前打断 */
    {
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }

    g_db_saves++;
    g_db_bytes = len;
    g_db_gen   = gen;
    g_db_rc    = 0;
    us_gen_set(path, gen);
    return 0;
}

/* ===================== 通讯录 ===================== */

static void contacts_defaults(void)
{
    static const char* const dn[4] = {"小米", "阿明", "小雨", "工作室"};
    static const char* const dm[4] = {"13800000001", "13800000002", "13800000003", "01000000000"};
    int i;

    for (i = 0; i < 4; ++i)
    {
        memset(&s_contacts[i], 0, sizeof(s_contacts[i]));
        us_clean_copy(s_contacts[i].name, sizeof(s_contacts[i].name), dn[i]);
        us_clean_copy(s_contacts[i].num,  sizeof(s_contacts[i].num),  dm[i]);
    }
    s_nc = 4;
}

static void contacts_parse(const char* p, uint32_t len)
{
    const char* end = p + len;
    s_nc = 0;
    while ((p < end) && (p[0] != 0) && (s_nc < (int)US_MAX_CONTACTS))
    {
        const char* eol = (const char*)strchr(p, '\n');
        const char* tab;
        if ((eol == NULL) || (eol >= end)) { break; }      /* 尾部半行（掉电）：忽略 */
        tab = (const char*)strchr(p, '\t');
        if ((tab != NULL) && (tab < eol) && (tab > p) && ((eol - tab) > 1))
        {
            uint32_t nl = (uint32_t)(tab - p);
            uint32_t dl = (uint32_t)(eol - tab - 1);
            if (nl >= US_NAME_MAX) { nl = US_NAME_MAX - 1u; }
            if (dl >= US_NUM_MAX)  { dl = US_NUM_MAX - 1u; }
            memset(&s_contacts[s_nc], 0, sizeof(s_contacts[s_nc]));
            memcpy(s_contacts[s_nc].name, p, nl);
            s_contacts[s_nc].name[nl] = 0;
            memcpy(s_contacts[s_nc].num, tab + 1, dl);
            s_contacts[s_nc].num[dl] = 0;
            s_nc++;
        }
        p = eol + 1;
    }
}

static void contacts_load(void)
{
    uint32_t len = 0u, gen = 0u;
    int st = us_load(US_CONTACTS_PATH, US_CONTACTS_NAME, US_BUF_MAX - 1u, &len, &gen);

    s_nc = 0;
    s_c_blocked = 0;
    if (st == US_ST_OK)
    {
        contacts_parse(s_buf, len);
        s_c_gen = gen;
    }
    else if (st == US_ST_NF)
    {
        contacts_defaults();
        s_c_gen = 0u;
        g_db_rc = 0u;
    }
    else
    {
        /* I/O 或校验失败：显示默认，但封锁保存，避免把原文件覆盖掉 */
        contacts_defaults();
        s_c_blocked = 1;
        s_c_gen = 0u;
    }
    g_db_loads++;
    if (st == US_ST_OK) { g_db_rc = 0u; }
}

static int us_contacts_body(char* dst, uint32_t* out_len)
{
    uint32_t k = 0u;
    int i;
    for (i = 0; i < s_nc; ++i)
    {
        uint32_t a = us_slen(s_contacts[i].name);
        uint32_t b = us_slen(s_contacts[i].num);
        if ((k + a + b + 3u) >= (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        memcpy(dst + k, s_contacts[i].name, a); k += a;
        dst[k++] = '\t';
        memcpy(dst + k, s_contacts[i].num, b); k += b;
        dst[k++] = '\n';
    }
    dst[k] = 0;
    *out_len = k;
    return 0;
}

static int contacts_store(void)
{
    uint32_t k = 0u;
    int rc = us_contacts_body(s_buf, &k);
    if (rc != 0) { return rc; }
    rc = us_write_tx(US_CONTACTS_PATH, US_CONTACTS_NAME, s_buf, k, s_c_gen + 1u);
    if (rc == 0) { s_c_gen++; }
    return rc;
}

/* R9-01：缓存失效时优先从同路径待落盘最新快照恢复，避免读到旧盘后覆盖排队事务。 */
static int contacts_snapshot(void)
{
    uint32_t len = 0u, gen = 0u;
    if (us_svc_latest_body(US_CONTACTS_PATH, s_buf, US_BUF_MAX - 1u, &len, &gen) == 0)
    {
        return 0;
    }
    s_c_blocked = 0;
    contacts_parse(s_buf, len);
    s_c_gen = gen;
    g_db_loads++;
    return 1;
}

static void contacts_ensure(void)
{
    if (s_nc < 0)
    {
        if (contacts_snapshot() == 0) { contacts_load(); }
    }
}

/* 若上次加载被封锁：保存前先重新加载/恢复一次。返回 0=可写。 */
static int contacts_unblock(void)
{
    if (s_c_blocked != 0)
    {
        s_nc = -1;
        contacts_ensure();
    }
    return (s_c_blocked == 0) ? 0 : -5;
}

int BoardContacts_Count(void)
{
    contacts_ensure();
    return s_nc;
}

int BoardContacts_Get(int i, char* name, int n, char* number, int m)
{
    contacts_ensure();
    if ((i < 0) || (i >= s_nc)) { return -1; }
    if ((name != NULL) && (n > 0)) { us_copy(name, (uint32_t)n, s_contacts[i].name); }
    if ((number != NULL) && (m > 0)) { us_copy(number, (uint32_t)m, s_contacts[i].num); }
    return 0;
}

int BoardContacts_Save(int i, const char* name, const char* number)
{
    char cn[US_NAME_MAX];
    char cm[US_NUM_MAX];
    int  idx;
    int  old_n;

    us_clean_copy(cn, sizeof(cn), name);
    us_clean_copy(cm, sizeof(cm), number);
    if ((cn[0] == 0) || (cm[0] == 0)) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }

    contacts_ensure();
    if (contacts_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }

    old_n = s_nc;
    if (i < 0)
    {
        if (s_nc >= (int)US_MAX_CONTACTS) { g_db_rc = (uint32_t)FR_DENIED; return -3; }
        idx = s_nc;
        s_nc++;
    }
    else
    {
        if (i >= s_nc) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
        idx = i;
    }
    us_copy(s_contacts[idx].name, sizeof(s_contacts[idx].name), cn);
    us_copy(s_contacts[idx].num,  sizeof(s_contacts[idx].num),  cm);

    {
        int wrc = contacts_store();
        if (wrc != 0)
        {
            s_nc = old_n;
            if (g_db_inj_hit == 0u)
            {
                s_nc = -1;                 /* 写失败：从卡重同步（恢复逻辑会挑可用版本） */
                contacts_ensure();
            }
            return (wrc == -7) ? -7 : -4;  /* R10-03：撤销删除失败 = 结果未知 */
        }
    }
    return idx;
}

int BoardContacts_Delete(int i)
{
    int k;

    contacts_ensure();
    if (contacts_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if ((i < 0) || (i >= s_nc)) { return -2; }
    for (k = i; k + 1 < s_nc; ++k) { s_contacts[k] = s_contacts[k + 1]; }
    s_nc--;
    {
        int wrc = contacts_store();
        if (wrc != 0)
        {
            if (g_db_inj_hit == 0u)
            {
                s_nc = -1;
                contacts_ensure();
            }
            return (wrc == -7) ? -7 : -4;
        }
    }
    return 0;
}

/* ===================== 待办 ===================== */

static void tasks_defaults(void)
{
    static const char* const dt[3] = {"计划一次小旅行", "画一点新想法", "停下来休息片刻"};
    int i;

    memset(s_tasks, 0, sizeof(s_tasks));
    for (i = 0; i < 3; ++i)
    {
        us_clean_copy(s_tasks[i].text, sizeof(s_tasks[i].text), dt[i]);
        s_tasks[i].done = 0;
    }
    s_nt = 3;
}

static void tasks_parse(const char* p, uint32_t len)
{
    const char* end = p + len;
    s_nt = 0;
    while ((p < end) && (p[0] != 0) && (s_nt < (int)US_MAX_TASKS))
    {
        const char* eol = (const char*)strchr(p, '\n');
        const char* tab;
        if ((eol == NULL) || (eol >= end)) { break; }      /* 半行忽略 */
        tab = (const char*)strchr(p, '\t');
        if ((tab != NULL) && (tab < eol) && (tab > p) && ((eol - tab) > 1))
        {
            uint32_t tl = (uint32_t)(eol - tab - 1);
            if (tl >= US_TASK_MAX) { tl = US_TASK_MAX - 1u; }
            memset(&s_tasks[s_nt], 0, sizeof(s_tasks[s_nt]));
            s_tasks[s_nt].done = (p[0] == '1') ? 1u : 0u;
            memcpy(s_tasks[s_nt].text, tab + 1, tl);
            s_tasks[s_nt].text[tl] = 0;
            s_nt++;
        }
        p = eol + 1;
    }
}

static void tasks_load(void)
{
    uint32_t len = 0u, gen = 0u;
    int st = us_load(US_TASKS_PATH, US_TASKS_NAME, US_BUF_MAX - 1u, &len, &gen);

    s_nt = 0;
    s_t_blocked = 0;
    if (st == US_ST_OK)
    {
        tasks_parse(s_buf, len);
        s_t_gen = gen;
    }
    else if (st == US_ST_NF)
    {
        tasks_defaults();
        s_t_gen = 0u;
        g_db_rc = 0u;
    }
    else
    {
        tasks_defaults();
        s_t_blocked = 1;
        s_t_gen = 0u;
    }
    g_db_loads++;
    if (st == US_ST_OK) { g_db_rc = 0u; }
}

static int us_tasks_body(char* dst, uint32_t* out_len)
{
    uint32_t k = 0u;
    int i;
    for (i = 0; i < s_nt; ++i)
    {
        uint32_t tl = us_slen(s_tasks[i].text);
        if ((k + tl + 4u) >= (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        dst[k++] = s_tasks[i].done ? '1' : '0';
        dst[k++] = '\t';
        memcpy(dst + k, s_tasks[i].text, tl); k += tl;
        dst[k++] = '\n';
    }
    dst[k] = 0;
    *out_len = k;
    return 0;
}

static int tasks_store(void)
{
    uint32_t k = 0u;
    int rc = us_tasks_body(s_buf, &k);
    if (rc != 0) { return rc; }
    rc = us_write_tx(US_TASKS_PATH, US_TASKS_NAME, s_buf, k, s_t_gen + 1u);
    if (rc == 0) { s_t_gen++; }
    return rc;
}

/* R9-01：同联系人待办同路径快照（与联系人同一规则）。 */
static int tasks_snapshot(void)
{
    uint32_t len = 0u, gen = 0u;
    if (us_svc_latest_body(US_TASKS_PATH, s_buf, US_BUF_MAX - 1u, &len, &gen) == 0)
    {
        return 0;
    }
    s_t_blocked = 0;
    tasks_parse(s_buf, len);
    s_t_gen = gen;
    g_db_loads++;
    return 1;
}

static void tasks_ensure(void)
{
    if (s_nt < 0)
    {
        if (tasks_snapshot() == 0) { tasks_load(); }
    }
}

static int tasks_unblock(void)
{
    if (s_t_blocked != 0)
    {
        s_nt = -1;
        tasks_ensure();
    }
    return (s_t_blocked == 0) ? 0 : -5;
}

int BoardTasks_Count(void)
{
    tasks_ensure();
    return s_nt;
}

int BoardTasks_Get(int i, char* text, int n, int* done)
{
    tasks_ensure();
    if ((i < 0) || (i >= s_nt)) { return -1; }
    if ((text != NULL) && (n > 0)) { us_copy(text, (uint32_t)n, s_tasks[i].text); }
    if (done != NULL) { *done = (s_tasks[i].done != 0u) ? 1 : 0; }
    return 0;
}

int BoardTasks_SetDone(int i, int done)
{
    tasks_ensure();
    if (tasks_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if ((i < 0) || (i >= s_nt)) { return -2; }
    s_tasks[i].done = (done != 0) ? 1u : 0u;
    {
        int wrc = tasks_store();
        if (wrc != 0)
        {
            if (g_db_inj_hit == 0u)
            {
                s_nt = -1;
                tasks_ensure();
            }
            return (wrc == -7) ? -7 : -4;
        }
    }
    return 0;
}

int BoardTasks_Add(const char* text)
{
    char ct[US_TASK_MAX];
    int  idx;

    us_clean_copy(ct, sizeof(ct), text);
    if (ct[0] == 0) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    tasks_ensure();
    if (tasks_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if (s_nt >= (int)US_MAX_TASKS) { g_db_rc = (uint32_t)FR_DENIED; return -3; }
    idx = s_nt;
    us_copy(s_tasks[idx].text, sizeof(s_tasks[idx].text), ct);
    s_tasks[idx].done = 0;
    s_nt++;
    {
        int wrc = tasks_store();
        if (wrc != 0)
        {
            if (g_db_inj_hit == 0u)
            {
                s_nt = -1;
                tasks_ensure();
            }
            return (wrc == -7) ? -7 : -4;
        }
    }
    return idx;
}

/* ===================== 聊天记录 ===================== */

static void chat_path(char* out, uint32_t cap, const char* peer)
{
    static const char pre[] = US_DIR "/CHAT_";
    uint32_t k = 0;
    uint32_t i;
    int nd = 0;

    for (i = 0; (i + 1u < sizeof(pre)) && (k + 1u < cap); ++i) { out[k++] = pre[i]; }
    if (peer != NULL)
    {
        for (i = 0; (peer[i] != 0) && (k + 6u < cap); ++i)
        {
            char c = peer[i];
            if ((c >= '0') && (c <= '9'))
            {
                out[k++] = c;
                nd++;
            }
        }
    }
    if (nd == 0)
    {
        static const char dflt[] = "default";
        for (i = 0; (i + 1u < sizeof(dflt)) && (k + 5u < cap); ++i) { out[k++] = dflt[i]; }
    }
    out[k++] = '.'; out[k++] = 'T'; out[k++] = 'X'; out[k++] = 'T'; out[k] = 0;
}

int BoardChat_Load(const char* peer, char* out, int n)
{
    char     path[40];
    uint32_t len = 0u, gen = 0u;
    uint32_t start = 0u;
    int st;

    if ((out == NULL) || (n <= 1)) { return -2; }
    out[0] = 0;
    chat_path(path, (uint32_t)sizeof(path), peer);
    if (us_svc_latest_body(path, s_buf, US_BUF_MAX, &len, &gen) != 0)
    {
        st = US_ST_OK;                 /* 有待处理事务：读取最新内存快照，不触盘/恢复 */
    }
    else
    {
        st = us_load(path, US_CHAT_NAME, US_BUF_MAX - 1u, &len, &gen);
    }
    if (st == US_ST_NF)
    {
        g_db_rc = 0u;
        return 0;
    }
    if (st != US_ST_OK) { g_db_rc = (uint32_t)st; return -5; }

    /* 显示上限 n-1：超出时保留最新的尾部整行（丢掉开头的残缺行） */
    if (len > (uint32_t)(n - 1))
    {
        start = len - (uint32_t)(n - 1);
        while ((start < len) && (s_buf[start] != '\n')) { start++; }
        if (start < len) { start++; }
        len -= start;
    }
    memcpy(out, s_buf + start, len);
    out[len] = 0;
    g_db_bytes = len;
    g_db_rc = 0u;
    return (int)len;
}

int BoardChat_Append(const char* peer, const char* text)
{
    char     path[40];
    char     ct[200];
    uint32_t blen = 0u, gen = 0u;
    uint32_t k;
    int      st;
    int      rc;

    us_clean_copy(ct, sizeof(ct), text);
    if (ct[0] == 0) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    chat_path(path, (uint32_t)sizeof(path), peer);

    st = us_load(path, US_CHAT_NAME, US_BUF_MAX - 1u, &blen, &gen);
    if ((st != US_ST_OK) && (st != US_ST_NF))
    {
        /* 读失败/校验坏：绝不拿新内容重建覆盖旧历史 */
        g_db_rc = (st == US_ST_IOERR) ? 0xFFFFFFFEu : (uint32_t)FR_INT_ERR;
        return -5;
    }

    /* 只保留尾部约 1500 B 的整行（超了从最旧整行丢） */
    if ((st == US_ST_OK) && (blen > 1500u))
    {
        uint32_t cut = blen - 1500u;
        while ((cut < blen) && (s_buf[cut] != '\n')) { cut++; }
        if (cut < blen) { cut++; }
        memmove(s_buf, s_buf + cut, blen - cut);
        blen -= cut;
        s_buf[blen] = 0;
    }

    if (blen >= (US_BUF_MAX - US_HDR_MAX - 8u)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
    if (st == US_ST_OK)
    {
        memcpy(s_buf2, s_buf, blen);
    }
    k = blen;
    s_buf2[k++] = 'm'; s_buf2[k++] = 'e'; s_buf2[k++] = '\t';
    {
        uint32_t cl = us_slen(ct);
        if ((k + cl + 2u) >= (US_BUF_MAX - US_HDR_MAX)) { cl = (US_BUF_MAX - US_HDR_MAX) - k - 2u; }
        memcpy(s_buf2 + k, ct, cl);
        k += cl;
    }
    s_buf2[k++] = '\n';
    s_buf2[k] = 0;

    rc = us_write_tx(path, US_CHAT_NAME, s_buf2, k, gen + 1u);
    return (rc == 0) ? 0 : ((rc == -7) ? -7 : -4);
}

/* ===================== R6 分阶段 Storage Service =====================
 * UI 回调只做内存缓存变更 + 快照入队并返回；FatFs 事务由 user_store_poll()
 * 每拍推进一个阶段。阶段划分依据实测：TMP 写 15.3ms / 正式→BAK 16.1ms /
 * 删 BAK 11.4ms 必须拆开。队列 4 项、缓冲放 SRAM2，不占 DTCM heap0。 */
#define US_SVC_QUEUE 4u
#define US_SVC_K_CONTACTS 1u
#define US_SVC_K_TASKS    2u
#define US_SVC_K_CHAT     3u

typedef struct
{
    uint8_t  kind;
    uint8_t  busy;
    char     path[48];
    char     name[16];
    char     dst[64];       /* R9-06 v3：本事务目标槽路径 ...TXT.D0/.D1 */
    char     hdr[US_HDR_MAX];
    uint8_t  body[US_BUF_MAX];
    uint32_t len;
    uint32_t gen;
    uint32_t hlen;
    uint32_t crc;
    uint8_t  stage;
    uint8_t  target_touched; /* 1=目标槽已打开/写入，失败时必须删除撤销 */
    int      result;
    uint32_t job_id;        /* R9-04：事务编号（UI 查询状态） */
    uint32_t t_enq_ms;      /* R9-07：入队时刻（HAL_GetTick），用于队列等待诊断 */
} UsSvcJob;

__attribute__((section(".bss_sram2"), aligned(8)))
static UsSvcJob s_svc_jobs[US_SVC_QUEUE];
__attribute__((section(".bss_sram2"), aligned(8)))
static FIL s_svc_file;
#define US_SVC_RESULT_RING 8u
typedef struct
{
    uint32_t job_id;
    int32_t  result;
    uint8_t  valid;
} UsSvcResult;
__attribute__((section(".bss_sram2"), aligned(8)))
static UsSvcResult s_svc_results[US_SVC_RESULT_RING];
static uint8_t s_svc_res_next = 0u;
static uint8_t s_svc_head = 0u, s_svc_count = 0u, s_svc_open = 0u;
volatile uint32_t g_db_svc_ticks = 0;
volatile uint32_t g_db_svc_done = 0;
volatile uint32_t g_db_svc_fail = 0;
volatile uint32_t g_db_svc_max_stage_us = 0;
volatile uint32_t g_db_svc_stage_max_us[12];
volatile uint32_t g_db_svc_inject_stage = 0xFFFFFFFFu; /* 指定阶段强制失败一次；0xFFFFFFFF=关 */
volatile uint32_t g_db_svc_last_fail_stage = 0xFFFFFFFFu;
volatile uint32_t g_db_svc_dropped = 0;
volatile uint32_t g_db_svc_unknown = 0;   /* R10-03：失败但目标槽撤销删除失败（结果未知）次数 */
volatile uint32_t g_db_svc_pause = 0;       /* 诊断：1=暂停推进（测试队列满） */
volatile uint32_t g_db_svc_pause_on_fail = 0; /* R9 诊断：事务失败后自动暂停（确定性读取队列快照） */
volatile uint32_t g_db_svc_pending = 0;       /* 当前队列任务数（每拍刷新，SWD 可读） */
volatile uint32_t g_db_svc_clear_req = 0;   /* 诊断：1=丢弃队列并失效缓存 */
volatile uint32_t g_db_svc_inject_after_stage = 0xFFFFFFFFu; /* 指定阶段成功后失败注入一次 */
volatile uint32_t g_db_svc_last_job = 0;
static   uint32_t s_svc_next_job = 0u;
volatile uint32_t g_db_svc_oldest_wait_ms = 0;
volatile uint32_t g_db_svc_oldest_wait_max_ms = 0;
volatile uint32_t g_db_svc_queue_depth_max = 0;
__attribute__((section(".bss_sram2"), aligned(8)))
volatile uint32_t g_db_svc_hist[US_SVC_HIST_BUCKETS];
__attribute__((section(".bss_sram2"), aligned(8)))
volatile uint32_t g_db_svc_stage_hist[12][US_SVC_HIST_BUCKETS];
volatile uint32_t g_db_stress_req = 0;
volatile uint32_t g_db_stress_total = 0;
volatile uint32_t g_db_stress_submitted = 0;
volatile uint32_t g_db_stress_fail = 0;
volatile uint32_t g_db_stress_active = 0;
volatile uint32_t g_db_test_arg = 0;

static int us_svc_submit(uint8_t kind, const char* path, const char* name,
                         const char* body, uint32_t len, uint32_t gen)
{
    uint32_t i, slot;
    if (len > (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
    if (s_svc_count >= US_SVC_QUEUE) { g_db_rc = (uint32_t)FR_DENIED; return -6; }
    slot = (uint32_t)s_svc_head + s_svc_count;
    while (slot >= US_SVC_QUEUE) { slot -= US_SVC_QUEUE; }
    memset(&s_svc_jobs[slot], 0, sizeof(s_svc_jobs[slot]));
    for (i = 0u; i < sizeof(s_svc_jobs[slot].path); i++)
    {
        if ((s_svc_jobs[slot].path[i] = path[i]) == 0) { break; }
    }
    for (i = 0u; i < sizeof(s_svc_jobs[slot].name); i++)
    {
        if ((s_svc_jobs[slot].name[i] = name[i]) == 0) { break; }
    }
    memcpy(s_svc_jobs[slot].body, body, len);
    s_svc_jobs[slot].body[len] = 0;
    s_svc_jobs[slot].len = len;
    s_svc_jobs[slot].gen = gen;
    s_svc_jobs[slot].kind = kind;
    s_svc_jobs[slot].busy = 1u;
    s_svc_jobs[slot].result = -1;
    s_svc_next_job++;
    s_svc_jobs[slot].job_id = s_svc_next_job;
    s_svc_jobs[slot].t_enq_ms = HAL_GetTick();
    g_db_svc_last_job = s_svc_next_job;
    s_svc_count++;
    g_db_rc = 0u;
    return 0;
}

static UsSvcJob* us_svc_find_latest(const char* path)
{
    UsSvcJob* best = NULL;
    uint32_t k;
    for (k = 0u; k < s_svc_count; ++k)
    {
        uint32_t idx = ((uint32_t)s_svc_head + k) % US_SVC_QUEUE;
        UsSvcJob* q = &s_svc_jobs[idx];
        if ((q->busy != 0u) && (strcmp(q->path, path) == 0))
        {
            if ((best == NULL) || (q->gen >= best->gen)) { best = q; }
        }
    }
    return best;
}

static uint32_t us_svc_next_gen(const char* path, uint32_t current)
{
    UsSvcJob* best = us_svc_find_latest(path);
    uint32_t g = current;
    if ((best != NULL) && (best->gen > g)) { g = best->gen; }
    return g + 1u;
}

/* R9-01：统一路径级最新快照（聊天/联系人/待办共用）。
 * 返回 1 并拷贝同路径尚未落盘的最高代数正文；0=无待处理事务。 */
static int us_svc_latest_body(const char* path, char* dst, uint32_t cap,
                              uint32_t* out_len, uint32_t* out_gen)
{
    UsSvcJob* j = us_svc_find_latest(path);
    if ((j == NULL) || (j->len >= cap)) { return 0; }
    memcpy(dst, j->body, j->len);
    dst[j->len] = 0;
    *out_len = j->len;
    *out_gen = j->gen;
    return 1;
}

static void us_svc_gen_done(UsSvcJob* j)
{
    us_gen_set(j->path, j->gen);        /* R10-01：记录已提交代数 */
    if (j->kind == US_SVC_K_CONTACTS) { s_c_gen = j->gen; }
    else if (j->kind == US_SVC_K_TASKS) { s_t_gen = j->gen; }
}

static void us_svc_release_head(void)
{
    if (s_svc_count == 0u) { return; }
    memset(&s_svc_jobs[s_svc_head], 0, sizeof(s_svc_jobs[s_svc_head]));
    s_svc_head++;
    if (s_svc_head >= US_SVC_QUEUE) { s_svc_head = 0u; }
    s_svc_count--;
}

static void us_svc_result_add(uint32_t job_id, int result)
{
    uint8_t k = s_svc_res_next;
    s_svc_results[k].job_id = job_id;
    s_svc_results[k].result = result;
    s_svc_results[k].valid = 1u;
    s_svc_res_next++;
    if (s_svc_res_next >= US_SVC_RESULT_RING) { s_svc_res_next = 0u; }
}

uint32_t BoardStore_LastJob(void)
{
    return g_db_svc_last_job;
}

/* 0=排队/执行中，1=落盘校验通过，<0=失败（含 -4 事务失败、-2 未知/被淘汰）。 */
int BoardStore_JobState(uint32_t job_id)
{
    uint32_t i;
    if (job_id == 0u) { return -2; }
    for (i = 0u; i < US_SVC_QUEUE; i++)
    {
        if ((s_svc_jobs[i].busy != 0u) && (s_svc_jobs[i].job_id == job_id)) { return 0; }
    }
    for (i = 0u; i < US_SVC_RESULT_RING; i++)
    {
        if ((s_svc_results[i].valid != 0u) && (s_svc_results[i].job_id == job_id))
        {
            int r = (int)s_svc_results[i].result;
            return (r == 0) ? 1 : ((r < 0) ? r : -1);
        }
    }
    return -2;
}

static void us_svc_fail(UsSvcJob* j, int rc)
{
    uint32_t fail_stage = (uint32_t)j->stage;
    int out_unknown = 0;

    if (s_svc_open != 0u) { (void)f_close(&s_svc_file); s_svc_open = 0u; }
    /* R9-06 v3：失败只撤销本次目标槽；另一槽（上一有效版本）绝不触碰。
     * 目标槽在打开前失败则 target_touched=0，保持原文件（可能是更旧有效槽）。
     * R10-03：撤销删除必须检查结果；删不掉时目标槽可能仍残留完整新版本，
     * 本事务终态记 -7（结果未知），不再伪报普通失败。 */
    if ((j->target_touched != 0u) && (j->dst[0] != 0))
    {
        if (us_unlink_target(j->dst) != 0)
        {
            out_unknown = 1;
            g_db_svc_unknown++;
        }
        j->target_touched = 0u;
    }

    /* 内存缓存是乐观更新，事务失败后必须失效，让下次读取回到磁盘真值。 */
    if (j->kind == US_SVC_K_CONTACTS) { s_nc = -1; }
    else if (j->kind == US_SVC_K_TASKS) { s_nt = -1; }

    if (out_unknown != 0) { rc = -7; }
    j->result = rc;
    us_svc_result_add(j->job_id, rc);
    g_db_svc_last_fail_stage = fail_stage;
    g_db_rc = (uint32_t)FR_INT_ERR;
    g_db_svc_fail++;
    g_db_svc_dropped++;            /* 终态失败：释放槽位，后续任务继续 */
    us_svc_release_head();
    if (g_db_svc_pause_on_fail != 0u)
    {
        g_db_svc_pause_on_fail = 0u;
        g_db_svc_pause = 1u;
    }
}

/* 阶段耗时直方图（上界阈值 us，16 桶）：用于长期压力下的 P50/P95/P99 估计。 */
static void us_svc_hist_add(uint32_t st, uint32_t us)
{
    static const uint32_t bounds[US_SVC_HIST_BUCKETS] = {
        250u, 500u, 1000u, 2000u, 4000u, 8000u, 12000u, 16000u,
        20000u, 30000u, 40000u, 50000u, 80000u, 120000u, 250000u, 0xFFFFFFFFu
    };
    uint32_t k = 0u;
    while ((k + 1u < US_SVC_HIST_BUCKETS) && (us > bounds[k])) { k++; }
    g_db_svc_hist[k]++;
    if (st < 12u) { g_db_svc_stage_hist[st][k]++; }
}

/* 每拍只推进一阶段；返回 1 = 本拍执行过 FatFs 阶段。 */
static int us_service_step(void)
{
    UsSvcJob* j;
    uint32_t t0, us;
    FRESULT fr;
    int st, stage_idx;
    UINT bw = 0u;
    uint32_t pg = 0u;

    if (g_db_svc_clear_req != 0u)
    {
        g_db_svc_clear_req = 0u;
        memset(s_svc_jobs, 0, sizeof(s_svc_jobs));
        s_svc_head = 0u;
        s_svc_count = 0u;
        s_svc_open = 0u;
        s_nc = -1;
        s_nt = -1;                 /* 丢弃未落盘任务：内存缓存失效，下拍从盘重载 */
        return 0;
    }
    /* R9-07：队列深度与最老事务等待时间（含排队 + 正在执行）。 */
    if (s_svc_count != 0u)
    {
        uint32_t now_ms = HAL_GetTick();
        uint32_t k2, depth = (uint32_t)s_svc_count, best = 0u;
        if (depth > g_db_svc_queue_depth_max) { g_db_svc_queue_depth_max = depth; }
        for (k2 = 0u; k2 < depth; ++k2)
        {
            UsSvcJob* q = &s_svc_jobs[((uint32_t)s_svc_head + k2) % US_SVC_QUEUE];
            if (q->t_enq_ms != 0u)
            {
                uint32_t w = now_ms - q->t_enq_ms;
                if (w > best) { best = w; }
            }
        }
        g_db_svc_oldest_wait_ms = best;
        if (best > g_db_svc_oldest_wait_max_ms) { g_db_svc_oldest_wait_max_ms = best; }
    }
    else
    {
        g_db_svc_oldest_wait_ms = 0u;
    }
    if ((g_db_svc_pause != 0u) || (s_svc_count == 0u) || (s_svc_head >= US_SVC_QUEUE)) { return 0; }
    j = &s_svc_jobs[s_svc_head];
    stage_idx = (int)j->stage;
    st = stage_idx;                 /* st 在 case 5/10 会被 us_probe() 结果覆盖，
                                     * 阶段记账/注入必须用未被覆盖的 stage_idx */
    t0 = us_perf_now();
    g_db_svc_ticks++;

    /* 异步失败注入：在指定阶段执行前强制失败一次，用于验证终态释放与回滚。 */
    if (g_db_svc_inject_stage == (uint32_t)j->stage)
    {
        g_db_svc_inject_stage = 0xFFFFFFFFu;
        us_svc_fail(j, -4);
        return 1;
    }

    switch (j->stage)
    {
    case 0u:
        /* R10-01：stage 0 只做挂载/目录准备；代数与目标槽留到 stage 1 打开
         * 前按“当前已提交代数”即时确定（同拍完成，不存在并发窗口）。 */
        if ((fatfs_ensure_mounted() != 0) || (us_ensure_dir() != 0)) { us_svc_fail(j, -4); break; }
        j->stage = 1u;
        break;
    case 1u:
    {
        uint32_t base = 0u, cur = 0u;
        if (us_gen_get(j->path, &base) == 0)
        {
            if (us_gen_rescan(j->path, j->name) != 0) { us_svc_fail(j, -4); break; }
            (void)us_gen_get(j->path, &base);
        }
        j->gen = base + 1u;            /* 前序任务失败释放后，按真实已提交代数重排 */
        j->crc = us_crc32((const char*)j->body, j->len);
        j->hlen = us_make_hdr(j->hdr, sizeof(j->hdr), j->name, j->gen, j->crc, j->len);
        if ((j->hlen == 0u) || (j->hlen >= US_HDR_MAX) ||
            (us_slot_path(j->path, j->gen & 1u, j->dst, sizeof(j->dst)) != 0))
        { us_svc_fail(j, -4); break; }
        /* 硬保护：目标代数必须严格大于已提交代数且奇偶相反 ⇒ 绝不截断唯一有效槽 */
        if ((us_gen_get(j->path, &cur) == 0) || (j->gen <= cur) ||
            ((j->gen & 1u) == (cur & 1u)))
        { us_svc_fail(j, -4); break; }
        fr = f_open(&s_svc_file, j->dst, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE));
        if (fr != FR_OK) { us_svc_fail(j, -4); break; }
        s_svc_open = 1u;
        j->target_touched = 1u;
        bw = 0u;
        fr = f_write(&s_svc_file, j->hdr, (UINT)j->hlen, &bw);
        if ((fr != FR_OK) || (bw != (UINT)j->hlen)) { us_svc_fail(j, -4); break; }
        j->stage = 2u;
        break;
    }
    case 2u:
        bw = 0u;
        fr = f_write(&s_svc_file, (const char*)j->body, (UINT)j->len, &bw);
        if ((fr != FR_OK) || (bw != (UINT)j->len)) { us_svc_fail(j, -4); break; }
        j->stage = 3u;
        break;
    case 3u:
        if (f_sync(&s_svc_file) != FR_OK) { us_svc_fail(j, -4); break; }
        j->stage = 4u;
        break;
    case 4u:
        fr = f_close(&s_svc_file);
        s_svc_open = 0u;
        if (fr != FR_OK) { us_svc_fail(j, -4); break; }
        j->stage = 5u;
        break;
    case 5u:
        st = us_probe(j->dst, j->name, &pg);
        if ((st != US_ST_OK) || (pg != j->gen)) { us_svc_fail(j, -4); break; }
        us_svc_gen_done(j);
        g_db_saves++;
        g_db_bytes = j->len;
        g_db_gen = j->gen;
        g_db_rc = 0u;
        j->result = 0;
        us_svc_result_add(j->job_id, 0);
        g_db_svc_done++;
        us_svc_release_head();                /* 清零并释放槽位 */
        break;
    default:
        us_svc_fail(j, -4);
        break;
    }

    /* R9-02：阶段“已执行但返回错误”注入——在成功推进后被强制判失败，
     * 用于验证正式已改名 BAK / 新正式已替换后的回滚路径（st<=10 避免已释放槽位）。 */
    if ((g_db_svc_inject_after_stage != 0xFFFFFFFFu) &&
        (g_db_svc_inject_after_stage == (uint32_t)stage_idx) &&
        (stage_idx >= 0) && (stage_idx <= 4))
    {
        g_db_svc_inject_after_stage = 0xFFFFFFFFu;
        us_svc_fail(j, -4);
        return 1;
    }

    us = us_perf_us(t0);
    if (us > g_db_svc_max_stage_us) { g_db_svc_max_stage_us = us; }
    if ((stage_idx >= 0) && (stage_idx < 12) && (us > g_db_svc_stage_max_us[stage_idx]))
    {
        g_db_svc_stage_max_us[stage_idx] = us;
    }
    us_svc_hist_add((uint32_t)stage_idx, us);
    return 1;
}

/* ---- UI 用异步 API：内存立即生效，落盘交给服务；返回值与同步版一致 ---- */
int BoardContacts_SaveAsync(int i, const char* name, const char* number)
{
    char cn[US_NAME_MAX], cm[US_NUM_MAX];
    UsContact oldc;
    uint32_t len = 0u, gen;
    int idx, old_n, rc, had_old = 0;

    us_clean_copy(cn, sizeof(cn), name);
    us_clean_copy(cm, sizeof(cm), number);
    if ((cn[0] == 0) || (cm[0] == 0)) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    contacts_ensure();
    if (contacts_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    old_n = s_nc;
    if (i < 0)
    {
        if (s_nc >= (int)US_MAX_CONTACTS) { g_db_rc = (uint32_t)FR_DENIED; return -3; }
        idx = s_nc++;
    }
    else
    {
        if (i >= s_nc) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
        idx = i;
        oldc = s_contacts[idx];
        had_old = 1;
    }
    us_copy(s_contacts[idx].name, sizeof(s_contacts[idx].name), cn);
    us_copy(s_contacts[idx].num,  sizeof(s_contacts[idx].num),  cm);
    rc = us_contacts_body(s_buf2, &len);
    gen = us_svc_next_gen(US_CONTACTS_PATH, s_c_gen);
    if (rc == 0) { rc = us_svc_submit(US_SVC_K_CONTACTS, US_CONTACTS_PATH, US_CONTACTS_NAME, s_buf2, len, gen); }
    if (rc != 0)
    {
        s_nc = old_n;
        if (had_old != 0) { s_contacts[idx] = oldc; }
        return rc;
    }
    return idx;
}

int BoardContacts_DeleteAsync(int i)
{
    UsContact old_all[US_MAX_CONTACTS];
    uint32_t len = 0u, gen;
    int k, rc, old_n;

    contacts_ensure();
    if (contacts_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if ((i < 0) || (i >= s_nc)) { return -2; }
    old_n = s_nc;
    memcpy(old_all, s_contacts, sizeof(s_contacts));
    for (k = i; k + 1 < s_nc; ++k) { s_contacts[k] = s_contacts[k + 1]; }
    s_nc--;
    rc = us_contacts_body(s_buf2, &len);
    gen = us_svc_next_gen(US_CONTACTS_PATH, s_c_gen);
    if (rc == 0) { rc = us_svc_submit(US_SVC_K_CONTACTS, US_CONTACTS_PATH, US_CONTACTS_NAME, s_buf2, len, gen); }
    if (rc != 0)
    {
        s_nc = old_n;
        memcpy(s_contacts, old_all, sizeof(s_contacts));
        return rc;
    }
    return 0;
}

int BoardTasks_SetDoneAsync(int i, int done)
{
    uint32_t len = 0u, gen;
    uint8_t old = 0;
    int rc;

    tasks_ensure();
    if (tasks_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if ((i < 0) || (i >= s_nt)) { return -2; }
    old = s_tasks[i].done;
    s_tasks[i].done = (done != 0u) ? 1u : 0u;
    rc = us_tasks_body(s_buf2, &len);
    gen = us_svc_next_gen(US_TASKS_PATH, s_t_gen);
    if (rc == 0) { rc = us_svc_submit(US_SVC_K_TASKS, US_TASKS_PATH, US_TASKS_NAME, s_buf2, len, gen); }
    if (rc != 0) { s_tasks[i].done = old; return rc; }
    return 0;
}

int BoardTasks_AddAsync(const char* text)
{
    char ct[US_TASK_MAX];
    UsTask oldt;
    uint32_t len = 0u, gen;
    int idx, rc;

    us_clean_copy(ct, sizeof(ct), text);
    if (ct[0] == 0) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    tasks_ensure();
    if (tasks_unblock() != 0) { g_db_rc = (uint32_t)FR_DENIED; return -5; }
    if (s_nt >= (int)US_MAX_TASKS) { g_db_rc = (uint32_t)FR_DENIED; return -3; }
    idx = s_nt;
    oldt = s_tasks[idx];
    us_copy(s_tasks[idx].text, sizeof(s_tasks[idx].text), ct);
    s_tasks[idx].done = 0;
    s_nt++;
    rc = us_tasks_body(s_buf2, &len);
    gen = us_svc_next_gen(US_TASKS_PATH, s_t_gen);
    if (rc == 0) { rc = us_svc_submit(US_SVC_K_TASKS, US_TASKS_PATH, US_TASKS_NAME, s_buf2, len, gen); }
    if (rc != 0) { s_nt--; s_tasks[idx] = oldt; return rc; }
    return idx;
}

int BoardChat_AppendAsync(const char* peer, const char* text)
{
    char path[40], ct[200];
    uint32_t blen = 0u, gen = 0u, k, len;
    int st, rc;

    us_clean_copy(ct, sizeof(ct), text);
    if (ct[0] == 0) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    chat_path(path, (uint32_t)sizeof(path), peer);
    if (us_svc_latest_body(path, s_buf, US_BUF_MAX, &blen, &gen) != 0)
    {
        st = US_ST_OK;               /* 同一会话已有待落盘事务：基于最新快照追加 */
    }
    else
    {
        st = us_load(path, US_CHAT_NAME, US_BUF_MAX - 1u, &blen, &gen);
    }
    if ((st != US_ST_OK) && (st != US_ST_NF))
    {
        g_db_rc = (st == US_ST_IOERR) ? 0xFFFFFFFEu : (uint32_t)FR_INT_ERR;
        return -5;
    }
    if ((st == US_ST_OK) && (blen > 1500u))
    {
        uint32_t cut = blen - 1500u;
        while ((cut < blen) && (s_buf[cut] != '\n')) { cut++; }
        if (cut < blen) { cut++; }
        memmove(s_buf, s_buf + cut, blen - cut);
        blen -= cut;
    }
    k = blen;
    s_buf2[k++] = 'm'; s_buf2[k++] = 'e'; s_buf2[k++] = '\t';
    {
        uint32_t cl = us_slen(ct);
        if ((k + cl + 2u) >= (US_BUF_MAX - US_HDR_MAX)) { cl = (US_BUF_MAX - US_HDR_MAX) - k - 2u; }
        memcpy(s_buf2 + k, ct, cl); k += cl;
    }
    s_buf2[k++] = '\n'; s_buf2[k] = 0; len = k;
    gen = us_svc_next_gen(path, gen);
    rc = us_svc_submit(US_SVC_K_CHAT, path, US_CHAT_NAME, s_buf2, len, gen);
    return rc;   /* 0=已入队；-6=队列满；-4=正文构建失败 */
}

int user_store_job_pending(void)
{
    return (s_svc_count != 0u) ? 1 : 0;
}

/* ===================== 验收钩子（见 user_store.h）===================== */

volatile uint32_t g_db_test = 0;
volatile uint32_t g_db_test_res[8] = {0};

static int us_find_contact(const char* name)
{
    int i;
    contacts_ensure();
    for (i = 0; i < s_nc; ++i)
    {
        if (strcmp(s_contacts[i].name, name) == 0) { return i; }
    }
    return -1;
}

/* 验收钩子必须走公开包装，才能量到 UI 回调同口径的耗时。 */
#undef BoardContacts_Count
#undef BoardContacts_Get
#undef BoardContacts_Save
#undef BoardContacts_Delete
#undef BoardTasks_Count
#undef BoardTasks_Get
#undef BoardTasks_SetDone
#undef BoardTasks_Add
#undef BoardChat_Load
#undef BoardChat_Append
#undef BoardContacts_SaveAsync
#undef BoardContacts_DeleteAsync
#undef BoardTasks_SetDoneAsync
#undef BoardTasks_AddAsync
#undef BoardChat_AppendAsync

/* ===================== R9-05 长期压力测试（SWD 触发的诊断模式） =====================
 * 每拍最多提交一个事务（队列满则等下一拍），四类操作轮换：
 * 联系人 0 编辑 / 聊天追加 / 待办勾选 / 联系人 1 编辑。
 * 结果统计由 g_db_svc_done/fail 增量与 g_db_svc_hist 分桶给出。 */
static void us_stress_step(void)
{
    uint32_t seq;
    int rc = -4;

    if (g_db_stress_active == 0u) { return; }
    if (g_db_stress_submitted >= g_db_stress_total)
    {
        if (s_svc_count == 0u) { g_db_stress_active = 0u; }
        return;
    }
    if (s_svc_count >= (uint8_t)US_SVC_QUEUE) { return; }

    seq = g_db_stress_submitted;
    switch (seq % 4u)
    {
    case 0u:
    {
        char nm[US_NAME_MAX], nmb[US_NUM_MAX], nb[US_NUM_MAX];
        if (BoardContacts_Get(0, nm, (int)sizeof(nm), nmb, (int)sizeof(nmb)) == 0)
        {
            snprintf(nb, sizeof(nb), "139%08u", (unsigned)(seq % 100000000u));
            rc = BoardContacts_SaveAsync(0, nm, nb);
        }
        break;
    }
    case 1u:
    {
        char msg[28];
        snprintf(msg, sizeof(msg), "压力消息%u", (unsigned)seq);
        rc = BoardChat_AppendAsync("13900002222", msg);
        break;
    }
    case 2u:
    {
        int d = 0;
        if (BoardTasks_Get(0, NULL, 0, &d) == 0)
        {
            rc = BoardTasks_SetDoneAsync(0, d ? 0 : 1);
        }
        break;
    }
    default:
    {
        char nm[US_NAME_MAX], nmb[US_NUM_MAX], nb[US_NUM_MAX];
        if (BoardContacts_Get(1, nm, (int)sizeof(nm), nmb, (int)sizeof(nmb)) == 0)
        {
            snprintf(nb, sizeof(nb), "137%08u", (unsigned)(seq % 100000000u));
            rc = BoardContacts_SaveAsync(1, nm, nb);
        }
        break;
    }
    }
    if (rc == -6) { return; }          /* 队列满：下一拍重试，不推进计数 */
    g_db_stress_submitted++;
    if (rc < 0) { g_db_stress_fail++; } /* 异步 API 成功返回 0 或下标(>=0) */
}

static int us_find_r10(void)
{
    int i;
    contacts_ensure();
    for (i = 0; i < s_nc; ++i)
    {
        if (strncmp(s_contacts[i].name, "R10", 3u) == 0) { return i; }
    }
    return -1;
}

void user_store_poll(void)
{
    uint32_t m = g_db_test;
    uint32_t i;
    int      rc;

    (void)us_service_step();        /* Storage Service：每拍最多推进一个 FatFs 阶段 */
    us_stress_step();               /* R9-05 压力测试进行中时每拍提交下一个事务 */
    g_db_svc_pending = (uint32_t)s_svc_count;
    if (m == 0u) { return; }
    g_db_test = 0u;
    for (i = 0u; i < 8u; ++i) { g_db_test_res[i] = 0u; }

    switch (m)
    {
    case 1u:
    {
        int idx = us_find_contact("测试联系人");
        if (idx < 0)
        {
            idx = BoardContacts_Save(-1, "测试联系人", "13900000099");
        }
        contacts_ensure();
        g_db_test_res[0] = (idx >= 0) ? (uint32_t)idx : 0xFFFFFFFFu;
        g_db_test_res[1] = (uint32_t)s_nc;
        g_db_test_res[2] = (uint32_t)s_c_blocked;
        break;
    }
    case 2u:
        rc = BoardTasks_Add("持久化测试任务");
        tasks_ensure();
        g_db_test_res[0] = (rc >= 0) ? (uint32_t)rc : 0xFFFFFFFFu;
        g_db_test_res[1] = (uint32_t)s_nt;
        g_db_test_res[2] = (uint32_t)s_t_blocked;
        break;
    case 3u:
        tasks_ensure();
        rc = BoardTasks_SetDone(s_nt - 1, 1);
        g_db_test_res[0] = (uint32_t)rc;
        g_db_test_res[1] = (s_nt > 0) ? (uint32_t)s_tasks[s_nt - 1].done : 0xFFFFFFFFu;
        break;
    case 4u:
        rc = BoardChat_Append("13900000099", "你好，P1-D 持久化测试");
        g_db_test_res[0] = (uint32_t)rc;
        break;
    case 5u:
        s_nc = -1;
        s_nt = -1;
        contacts_ensure();
        tasks_ensure();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_nt;
        g_db_test_res[2] = (s_nt > 0) ? (uint32_t)s_tasks[s_nt - 1].done : 0u;
        g_db_test_res[3] = (s_nt > 0) ? ((strcmp(s_tasks[s_nt - 1].text, "持久化测试任务") == 0) ? 1u : 0u) : 0u;
        rc = BoardChat_Load("13900000099", s_buf2, (int)US_BUF_MAX);
        g_db_test_res[4] = (rc > 0) ? (uint32_t)rc : 0u;
        g_db_test_res[5] = (strstr(s_buf2, "P1-D") != NULL) ? 1u : 0u;
        {
            int ci = us_find_contact("测试联系人");
            g_db_test_res[6] = ((ci >= 0) &&
                                (strcmp(s_contacts[ci].num, "13900000099") == 0)) ? 1u : 0u;
        }
        g_db_test_res[7] = g_db_status;
        break;
    case 6u:
        /* 联系人新增/保存结果（用于注入/重载后的恢复校验） */
        rc = us_find_contact("测试联系人");
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_c_gen;
        g_db_test_res[2] = (uint32_t)s_c_blocked;
        g_db_test_res[3] = g_db_recover;
        g_db_test_res[4] = (rc >= 0) ? (uint32_t)rc : 0xFFFFFFFFu;
        break;
    case 7u:
        /* 待办新增一条自定义文本（用于注入阶段测试） */
        rc = BoardTasks_Add("事务测试任务");
        tasks_ensure();
        g_db_test_res[0] = (rc >= 0) ? (uint32_t)rc : 0xFFFFFFFFu;
        g_db_test_res[1] = (uint32_t)s_nt;
        g_db_test_res[2] = (uint32_t)s_t_gen;
        g_db_test_res[3] = g_db_recover;
        break;
    case 8u:
        /* 查询待办末条内容是否等于指定文本（见 res[3]） */
        tasks_ensure();
        g_db_test_res[0] = (uint32_t)s_nt;
        g_db_test_res[1] = (uint32_t)s_t_gen;
        g_db_test_res[2] = (uint32_t)s_t_blocked;
        g_db_test_res[3] = (s_nt > 0 && strcmp(s_tasks[s_nt - 1].text, "事务测试任务") == 0) ? 1u : 0u;
        g_db_test_res[4] = (s_nt > 0) ? (uint32_t)s_tasks[s_nt - 1].done : 0u;
        break;
    case 9u:
    {
        char path[40];
        int  changed = 0;
        contacts_ensure();
        for (i = (uint32_t)(s_nc - 1); (int)i >= 0; i--)
        {
            if (strcmp(s_contacts[i].name, "测试联系人") == 0) { (void)BoardContacts_Delete((int)i); }
        }
        tasks_ensure();
        for (i = (uint32_t)(s_nt - 1); (int)i >= 0; i--)
        {
            if ((strcmp(s_tasks[i].text, "持久化测试任务") == 0) ||
                (strcmp(s_tasks[i].text, "事务测试任务") == 0))
            {
                int k;
                for (k = (int)i; k + 1 < s_nt; ++k) { s_tasks[k] = s_tasks[k + 1]; }
                s_nt--;
                changed = 1;
            }
        }
        if (changed != 0) { (void)tasks_store(); }
        chat_path(path, (uint32_t)sizeof(path), "13900000099");
        if (fatfs_ensure_mounted() == 0) { us_remove_all_variants(path); }
        s_nc = -1;
        s_nt = -1;
        contacts_ensure();
        tasks_ensure();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_nt;
        break;
    }
    case 10u:
    {
        /* 聊天损坏：写坏文件 → Load/Append 都必须拒绝，且不重建覆盖 */
        char path[40];
        char bad[32];
        FIL  f;
        UINT bw = 0;
        chat_path(path, (uint32_t)sizeof(path), "13900000088");
        g_db_test_res[7] = 0xFFFFFFFFu;
        if (fatfs_ensure_mounted() == 0)
        {
            us_remove_all_variants(path);
            us_clean_copy(bad, sizeof(bad), "YMCHAT,2,999,00000000,900\nBROKEN");
            if (f_open(&f, path, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
            {
                (void)f_write(&f, bad, (UINT)us_slen(bad), &bw);
                (void)f_close(&f);
            }
            rc = BoardChat_Load("13900000088", s_buf2, 512);
            g_db_test_res[0] = (uint32_t)rc;
            g_db_test_res[1] = (uint32_t)BoardChat_Append("13900000088", "不应写入");
            g_db_test_res[2] = (uint32_t)BoardChat_Load("13900000088", s_buf2, 512);
        }
        break;
    }
    case 11u:
    {
        char path[40], t[64];
        chat_path(path, (uint32_t)sizeof(path), "13900000088");
        if (fatfs_ensure_mounted() == 0) { us_remove_all_variants(path); }
        break;
    }
    case 12u:
    {
        /* R9-06 v3：损坏“下一代数目标槽”必须被忽略，旧有效槽保持且不封锁 */
        char dst[64];
        FIL  f;
        UINT bw = 0;
        static const char bad[] = "YMTASKS,3,999,DEADBEEF,50\nhalf";
        tasks_ensure();
        if ((us_slot_path(US_TASKS_PATH, (s_t_gen + 1u) & 1u, dst, sizeof(dst)) == 0) &&
            (fatfs_ensure_mounted() == 0))
        {
            (void)us_unlink_if_exists(dst);
            if (f_open(&f, dst, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
            {
                (void)f_write(&f, bad, (UINT)(sizeof(bad) - 1u), &bw);
                (void)f_close(&f);
            }
        }
        else { dst[0] = 0; }
        s_nt = -1;
        tasks_load();
        g_db_test_res[0] = (uint32_t)s_nt;
        g_db_test_res[1] = (uint32_t)s_t_blocked;
        g_db_test_res[2] = (uint32_t)s_t_gen;
        {
            FILINFO fi;
            g_db_test_res[3] = ((dst[0] != 0) && (f_stat(dst, &fi) == FR_OK)) ? 1u : 0u;
        }
        break;
    }
    case 13u:
    {
        /* R9-06 v3：高代槽损坏 → 回退另一有效低代槽（专用会话，结束清理） */
        char path[40], sp[64];
        FIL  f;
        UINT bw = 0;
        static const char bad[] = "YMCHAT,3,2,DEADBEEF,4\nxxxx";
        int rc1, rc2, rcL;
        chat_path(path, (uint32_t)sizeof(path), "13900000077");
        us_remove_all_variants(path);
        rc1 = BoardChat_Append("13900000077", "v3-tui-1");
        rc2 = BoardChat_Append("13900000077", "v3-tui-2");   /* gen2 → 槽 D0 */
        if ((us_slot_path(path, 0u, sp, sizeof(sp)) == 0) && (fatfs_ensure_mounted() == 0))
        {
            if (f_open(&f, sp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
            {
                (void)f_write(&f, bad, (UINT)(sizeof(bad) - 1u), &bw);
                (void)f_close(&f);
            }
        }
        rcL = BoardChat_Load("13900000077", s_buf2, 256);
        g_db_test_res[0] = (uint32_t)rc1;
        g_db_test_res[1] = (uint32_t)rc2;
        g_db_test_res[2] = (uint32_t)rcL;
        g_db_test_res[3] = (strstr(s_buf2, "v3-tui-1") != NULL) ? 1u : 0u;
        g_db_test_res[4] = (strstr(s_buf2, "v3-tui-2") != NULL) ? 1u : 0u;
        g_db_test_res[5] = g_db_load_level;    /* R10-04：应为 US_LVL_DEGRADED(1) */
        us_remove_all_variants(path);
        break;
    }
    case 14u:
        /* 模拟读 I/O 错误：显示默认但封锁保存；保存尝试返回 -5 且不覆盖 */
        g_db_inj_io = 1u;
        g_db_inj_io_mask = 0u;
        s_nc = -1;
        s_nt = -1;
        contacts_load();
        tasks_load();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_c_blocked;
        g_db_test_res[2] = (uint32_t)s_nt;
        g_db_test_res[3] = (uint32_t)s_t_blocked;
        g_db_test_res[4] = (uint32_t)BoardContacts_Save(-1, "不应写入", "13911112222");
        g_db_test_res[5] = (uint32_t)BoardTasks_Add("不应写入任务");
        break;
    case 15u:
        /* 撤掉读错误注入：重新加载恢复，条数应等于基线且未写入非法数据 */
        g_db_inj_io = 0u;
        g_db_inj_io_mask = 0u;
        s_nc = -1;
        s_nt = -1;
        contacts_load();
        tasks_load();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_c_blocked;
        g_db_test_res[2] = (uint32_t)s_nt;
        g_db_test_res[3] = (uint32_t)s_t_blocked;
        break;
    case 16u:
        /* R6 计时专用：经公开包装执行典型 UI 写/读，结果供 SWD 读 perf 诊断。 */
        g_db_test_res[0] = (uint32_t)BoardContacts_Save(-1, "计时联系人", "13900012345");
        g_db_test_res[1] = (uint32_t)BoardTasks_Add("计时任务");
        g_db_test_res[2] = (uint32_t)BoardChat_Append("13900012345", "计时消息");
        g_db_test_res[3] = (uint32_t)BoardChat_Load("13900012345", s_buf2, 512);
        g_db_test_res[4] = (uint32_t)BoardContacts_Count();
        break;
    case 17u:
        /* R6 Storage Service：提交三个写事务，主循环分阶段落盘；
         * res[0..2]=提交返回，res[3..4]=聊天读取字节与联系人条数。 */
        g_db_test_res[0] = (uint32_t)BoardContacts_SaveAsync(-1, "服务联系人", "13900056789");
        g_db_test_res[1] = (uint32_t)BoardTasks_AddAsync("服务任务");
        g_db_test_res[2] = (uint32_t)BoardChat_AppendAsync("13900056789", "服务消息");
        g_db_test_res[3] = (uint32_t)BoardChat_Load("13900056789", s_buf2, 512);
        g_db_test_res[4] = (uint32_t)BoardContacts_Count();
        break;
    case 18u:
        /* R6 清理：删掉 Storage Service 专项写入，避免污染既有 user_data_check。 */
        {
            int ci = us_find_contact("服务联系人");
            int ti = -1;
            char path[40];
            if (ci >= 0) { (void)BoardContacts_DeleteAsync(ci); }
            for (i = 0; i < (uint32_t)s_nt; ++i)
            {
                if (strcmp(s_tasks[i].text, "服务任务") == 0) { ti = (int)i; break; }
            }
            if (ti >= 0)
            {
                uint32_t k, len = 0u;
                for (k = (uint32_t)ti; k + 1u < (uint32_t)s_nt; ++k) { s_tasks[k] = s_tasks[k + 1]; }
                s_nt--;
                if (us_tasks_body(s_buf2, &len) == 0)
                {
                    (void)us_svc_submit(US_SVC_K_TASKS, US_TASKS_PATH, US_TASKS_NAME,
                                        s_buf2, len,
                                        us_svc_next_gen(US_TASKS_PATH, s_t_gen));
                }
            }
            chat_path(path, (uint32_t)sizeof(path), "13900056789");
            us_remove_all_variants(path);
            chat_path(path, (uint32_t)sizeof(path), "13900056790");
            us_remove_all_variants(path);
            g_db_test_res[0] = (uint32_t)(ci >= 0 ? 1u : 0u);
            g_db_test_res[1] = (uint32_t)(ti >= 0 ? 1u : 0u);
        }
        break;
    case 19u:
        /* R6 复核：读取 Storage Service 会话，res[0]=字节，res[1]=是否含“服务消息”。 */
        g_db_test_res[0] = (uint32_t)BoardChat_Load("13900056789", s_buf2, 512);
        g_db_test_res[1] = (strstr(s_buf2, "服务消息") != NULL) ? 1u : 0u;
        break;
    case 20u:
    {
        /* R9-06 v3：任一槽 IOERR → 整体加载返回 IOERR，不忽略未知状态、不删文件 */
        char sp0[64], sp1[64];
        FILINFO fi;
        tasks_ensure();
        (void)us_slot_path(US_TASKS_PATH, 0u, sp0, sizeof(sp0));
        (void)us_slot_path(US_TASKS_PATH, 1u, sp1, sizeof(sp1));
        g_db_inj_io_mask = 1u;    /* 仅 D0 注入 IOERR */
        s_nt = -1;
        tasks_load();
        g_db_test_res[0] = g_db_status;
        g_db_test_res[1] = (s_t_blocked != 0) ? 1u : 0u;
        g_db_test_res[2] = (f_stat(sp0, &fi) == FR_OK) ? 1u : 0u;
        g_db_test_res[3] = (f_stat(sp1, &fi) == FR_OK) ? 1u : 0u;
        break;
    }
    case 21u:
    {
        /* 撤销注入：恢复最高有效槽 */
        g_db_inj_io_mask = 0u;
        s_nt = -1;
        tasks_load();
        g_db_test_res[0] = g_db_status;
        g_db_test_res[1] = (uint32_t)s_nt;
        g_db_test_res[2] = (uint32_t)s_t_gen;
        g_db_test_res[3] = (uint32_t)s_t_blocked;
        break;
    }
    case 22u:
        /* R8 队列满回滚：暂停服务，先用 4 个聊天任务填满队列，再验证
         * 联系人编辑/删除、待办新增/勾选在入队失败后内存缓存完整恢复。 */
        {
            char on[US_NAME_MAX], onum[US_NUM_MAX], gn[US_NAME_MAX], gnum[US_NUM_MAX];
            char ot[US_TASK_MAX], gt[US_TASK_MAX];
            int od = 0, gd = 0, c0, t0, r;
            uint32_t i2;
            g_db_svc_pause = 1u;
            for (i2 = 0u; i2 < 4u; ++i2)
            {
                char msg[16];
                snprintf(msg, sizeof(msg), "filler%d", (int)i2);
                (void)BoardChat_AppendAsync("13900056799", msg);
            }
            contacts_ensure(); tasks_ensure();
            c0 = s_nc; t0 = s_nt;
            g_db_test_res[7] = (uint32_t)((c0 > 0) && (t0 > 0)) ? 1u : 0u;
            if ((c0 > 0) && (t0 > 0))
            {
                (void)BoardContacts_Get(0, on, (int)sizeof(on), onum, (int)sizeof(onum));
                r = BoardContacts_SaveAsync(0, "QUEUE_FULL_SHOULD_FAIL", "000");
                g_db_test_res[0] = (uint32_t)r;
                (void)BoardContacts_Get(0, gn, (int)sizeof(gn), gnum, (int)sizeof(gnum));
                g_db_test_res[1] = ((r == -6) && (strcmp(on, gn) == 0) &&
                                    (strcmp(onum, gnum) == 0) && (s_nc == c0)) ? 1u : 0u;
                r = BoardContacts_DeleteAsync(0);
                g_db_test_res[2] = ((r == -6) && (s_nc == c0)) ? 1u : 0u;
                (void)BoardTasks_Get(0, ot, (int)sizeof(ot), &od);
                r = BoardTasks_AddAsync("QUEUE_FULL_TASK");
                g_db_test_res[3] = ((r == -6) && (s_nt == t0)) ? 1u : 0u;
                r = BoardTasks_SetDoneAsync(0, od ? 0 : 1);
                (void)BoardTasks_Get(0, gt, (int)sizeof(gt), &gd);
                g_db_test_res[4] = ((r == -6) && (gd == od) && (strcmp(ot, gt) == 0)) ? 1u : 0u;
            }
            g_db_svc_clear_req = 1u;   /* 丢弃填队列任务并失效缓存 */
            g_db_svc_pause = 0u;
        }
        break;
    case 23u:
        /* R8 同一会话连续异步追加 3 条：提交后立即读取应看到全部 3 条快照。 */
        g_db_test_res[0] = (uint32_t)BoardChat_AppendAsync("13900056790", "连续消息一");
        g_db_test_res[1] = (uint32_t)BoardChat_AppendAsync("13900056790", "连续消息二");
        g_db_test_res[2] = (uint32_t)BoardChat_AppendAsync("13900056790", "连续消息三");
        g_db_test_res[3] = (uint32_t)BoardChat_Load("13900056790", s_buf2, 512);
        g_db_test_res[4] = (strstr(s_buf2, "连续消息一") != NULL) ? 1u : 0u;
        g_db_test_res[5] = (strstr(s_buf2, "连续消息二") != NULL) ? 1u : 0u;
        g_db_test_res[6] = (strstr(s_buf2, "连续消息三") != NULL) ? 1u : 0u;
        break;
    case 24u:
        /* R8 冷复位后复核连续消息全部落盘。 */
        g_db_test_res[0] = (uint32_t)BoardChat_Load("13900056790", s_buf2, 512);
        g_db_test_res[1] = (strstr(s_buf2, "连续消息一") != NULL) ? 1u : 0u;
        g_db_test_res[2] = (strstr(s_buf2, "连续消息二") != NULL) ? 1u : 0u;
        g_db_test_res[3] = (strstr(s_buf2, "连续消息三") != NULL) ? 1u : 0u;
        break;
    case 25u:
    {
        /* R9-02：用 g_db_test_arg 生成新号码编辑联系人 0；res[0]=rc res[1]=job_id */
        char nm[US_NAME_MAX], nb[US_NUM_MAX];
        int idx = -4;
        uint32_t jid = 0u;
        if (BoardContacts_Get(0, nm, (int)sizeof(nm), nb, (int)sizeof(nb)) == 0)
        {
            snprintf(nb, sizeof(nb), "139%08u", (unsigned)(g_db_test_arg % 100000000u));
            idx = BoardContacts_SaveAsync(0, nm, nb);
            jid = g_db_svc_last_job;
        }
        g_db_test_res[0] = (uint32_t)idx;
        g_db_test_res[1] = (idx == 0) ? jid : 0u;
        break;
    }
    case 26u:
    {
        /* 读联系人 0：res[0]=号码以139开头 res[1]=后8位 res[2]=条数 res[3]=封锁状态 */
        char nm[US_NAME_MAX], nb[US_NUM_MAX];
        uint32_t ok = 0u, v = 0u;
        int r = BoardContacts_Get(0, nm, (int)sizeof(nm), nb, (int)sizeof(nb));
        if ((r == 0) && (nb[0] == '1') && (nb[1] == '3') && (us_slen(nb) == 11u))
        {
            ok = 1u;
            for (i = 3u; i < 11u; ++i)
            {
                if ((nb[i] < '0') || (nb[i] > '9')) { ok = 0u; break; }
                v = v * 10u + (uint32_t)(nb[i] - '0');
            }
        }
        g_db_test_res[0] = ok;
        g_db_test_res[1] = v;
        g_db_test_res[2] = (uint32_t)BoardContacts_Count();
        g_db_test_res[3] = (s_c_blocked != 0) ? US_ST_IOERR : g_db_status;
        break;
    }
    case 27u:
        /* 查询 job 状态：g_db_test_arg=job_id；res[0]=状态 res[1]=LastJob */
        g_db_test_res[0] = (uint32_t)BoardStore_JobState(g_db_test_arg);
        g_db_test_res[1] = BoardStore_LastJob();
        break;
    case 28u:
        g_db_stress_total = g_db_stress_req;
        g_db_stress_submitted = 0u;
        g_db_stress_fail = 0u;
        g_db_stress_active = (g_db_stress_total != 0u) ? 1u : 0u;
        g_db_test_res[0] = g_db_stress_total;
        break;
    case 30u:
    {
        /* R9 联系人连续修改三次：暂停队列提交，设队首 stage5 失败后恢复服务。
         * res[0]=idx res[1..3]=三个 job 号 res[4]=末次状态 res[7]=前置错误(0xEEEE=队列非空) */
        uint32_t j1 = 0u, j2 = 0u, j3 = 0u;
        int idx = -4, r1 = -4, r2 = -4, r3 = -4;
        if ((s_svc_count != 0u) || (g_db_svc_pause != 0u)) { g_db_test_res[7] = 0xEEEEu; break; }
        g_db_svc_pause = 1u;
        (void)BoardContacts_Count();
        if (s_nc < (int)US_MAX_CONTACTS)
        {
            r1 = BoardContacts_SaveAsync(-1, "R9快照1", "13911110001");
            j1 = g_db_svc_last_job;
            if (r1 >= 0)
            {
                idx = r1;
                r2 = BoardContacts_SaveAsync(idx, "R9快照2", "13911110002");
                j2 = g_db_svc_last_job;
                r3 = BoardContacts_SaveAsync(idx, "R9快照3", "13911110003");
                j3 = g_db_svc_last_job;
                g_db_svc_inject_stage = 5u;
                g_db_svc_pause_on_fail = 1u;   /* 队首失败后固件自动暂停，脚本可确定性读快照 */
            }
        }
        g_db_svc_pause = 0u;
        g_db_test_res[0] = (uint32_t)idx;
        g_db_test_res[1] = (r1 >= 0) ? j1 : 0u;
        g_db_test_res[2] = (r2 >= 0) ? j2 : 0u;
        g_db_test_res[3] = (r3 >= 0) ? j3 : 0u;
        g_db_test_res[4] = (r1 >= 0 && r2 >= 0 && r3 >= 0) ? 1u : 0u;
        break;
    }
    case 31u:
    {
        /* 校验联系人 idx=g_db_test_arg 是否 R9快照3 / 13911110003（读接口须优先返回队列快照） */
        char nm[US_NAME_MAX], nb[US_NUM_MAX];
        int r = BoardContacts_Get((int)g_db_test_arg, nm, (int)sizeof(nm), nb, (int)sizeof(nb));
        g_db_test_res[0] = (uint32_t)BoardContacts_Count();
        g_db_test_res[1] = (r == 0 && strcmp(nm, "R9快照3") == 0) ? 1u : 0u;
        g_db_test_res[2] = (r == 0 && strcmp(nb, "13911110003") == 0) ? 1u : 0u;
        break;
    }
    case 32u:
    {
        /* 清理 R9 联系人（名字以 R9 开头） */
        int n = 0, k;
        (void)BoardContacts_Count();
        for (k = s_nc - 1; k >= 0; --k)
        {
            if (strncmp(s_contacts[k].name, "R9", 2) == 0)
            {
                if (BoardContacts_DeleteAsync(k) == 0) { n++; }
            }
        }
        g_db_test_res[0] = (uint32_t)n;
        break;
    }
    case 33u:
    {
        /* R9 待办连续两次提交：暂停队列，添加 R9待办 再勾选，设队首 stage5 失败 */
        int idx = -4, r1 = -4, r2 = -4;
        uint32_t jl = 0u;
        if ((s_svc_count != 0u) || (g_db_svc_pause != 0u)) { g_db_test_res[7] = 0xEEEEu; break; }
        g_db_svc_pause = 1u;
        (void)BoardTasks_Count();
        if (s_nt < (int)US_MAX_TASKS)
        {
            r1 = BoardTasks_AddAsync("R9待办");
            jl = g_db_svc_last_job;
            if (r1 >= 0)
            {
                idx = r1;
                r2 = BoardTasks_SetDoneAsync(r1, 1);
                jl = g_db_svc_last_job;
                g_db_svc_inject_stage = 5u;
                g_db_svc_pause_on_fail = 1u;
            }
        }
        g_db_svc_pause = 0u;
        g_db_test_res[0] = (uint32_t)idx;
        g_db_test_res[1] = (uint32_t)r1;
        g_db_test_res[2] = (uint32_t)r2;
        g_db_test_res[3] = (r1 >= 0 && r2 == 0) ? jl : 0u;
        g_db_test_res[4] = (r1 >= 0 && r2 == 0) ? 1u : 0u;
        break;
    }
    case 34u:
    {
        /* 校验待办 idx=g_db_test_arg 是否 R9待办且 done=1 */
        char tx[US_TASK_MAX];
        int done = 0, r;
        g_db_test_res[0] = (uint32_t)BoardTasks_Count();
        r = BoardTasks_Get((int)g_db_test_arg, tx, (int)sizeof(tx), &done);
        g_db_test_res[1] = (r == 0 && strcmp(tx, "R9待办") == 0) ? 1u : 0u;
        g_db_test_res[2] = (r == 0 && done != 0) ? 1u : 0u;
        break;
    }
    case 35u:
    {
        /* 清理 R9 待办（文本以 R9 开头） */
        int n = 0, k, i2;
        uint32_t len = 0u;
        (void)BoardTasks_Count();
        for (k = s_nt - 1; k >= 0; --k)
        {
            if (strncmp(s_tasks[k].text, "R9", 2) == 0)
            {
                for (i2 = k; i2 + 1 < s_nt; ++i2) { s_tasks[i2] = s_tasks[i2 + 1]; }
                s_nt--;
                n++;
            }
        }
        if ((n > 0) && (us_tasks_body(s_buf2, &len) == 0))
        {
            (void)us_svc_submit(US_SVC_K_TASKS, US_TASKS_PATH, US_TASKS_NAME, s_buf2, len,
                                us_svc_next_gen(US_TASKS_PATH, s_t_gen));
        }
        g_db_test_res[0] = (uint32_t)n;
        break;
    }
    case 36u:
        g_db_test_res[0] = g_db_svc_oldest_wait_max_ms;
        g_db_test_res[1] = g_db_svc_queue_depth_max;
        g_db_test_res[2] = g_db_svc_max_stage_us;
        g_db_test_res[3] = g_db_svc_done;
        g_db_test_res[4] = g_db_svc_fail;
        g_db_test_res[5] = g_db_stress_submitted;
        break;
    case 37u:
    {
        /* R9-04：队列满时聊天追加也必须返回 -6（错误码统一），随后丢弃队列 */
        int i2, rc;
        if (g_db_svc_pause != 0u) { g_db_test_res[7] = 0xEEEEu; break; }
        g_db_svc_pause = 1u;
        for (i2 = 0; i2 < 4; ++i2)
        {
            int r = BoardChat_AppendAsync("13900056791", "qfill");
            if (i2 == 0) { g_db_test_res[1] = (uint32_t)r; }
            if (r != 0) { g_db_test_res[2] = (uint32_t)r; }
        }
        rc = BoardChat_AppendAsync("13900056791", "qoverflow");
        g_db_test_res[0] = (uint32_t)rc;
        g_db_svc_clear_req = 1u;
        g_db_svc_pause = 0u;
        break;
    }
    case 38u:
    {
        /* R9-05：压力测试数据清理（会话 13900002222、联系人 0/1 号码、待办 0 勾选复位） */
        char path[40], nm[US_NAME_MAX], nb[US_NUM_MAX];
        uint32_t n = 0u;
        chat_path(path, (uint32_t)sizeof(path), "13900002222");
        if (fatfs_ensure_mounted() == 0)
        {
            us_remove_all_variants(path);
            n = 1u;
        }
        (void)BoardContacts_Count();
        if ((s_nc > 0) && (BoardContacts_Get(0, nm, (int)sizeof(nm), nb, (int)sizeof(nb)) == 0))
        {
            (void)BoardContacts_SaveAsync(0, nm, "13800000001");
        }
        if ((s_nc > 1) && (BoardContacts_Get(1, nm, (int)sizeof(nm), nb, (int)sizeof(nb)) == 0))
        {
            (void)BoardContacts_SaveAsync(1, nm, "13800000002");
        }
        (void)BoardTasks_Count();
        if (s_nt > 0) { (void)BoardTasks_SetDoneAsync(0, 0); }
        g_db_test_res[0] = n;
        break;
    }
    case 39u:
    {
        /* R9-06：仅 legacy v2 文件存在 → 旧格式读取 → 追加写升级到 v3 槽 */
        char path[40], hdr[64], body[24], slot[64];
        FIL  f;
        FILINFO fi;
        UINT bw = 0;
        int rcL, rcA, rcL2;
        us_clean_copy(body, sizeof(body), "me\tlegacy-msg\n");
        chat_path(path, (uint32_t)sizeof(path), "13900000066");
        us_remove_all_variants(path);
        snprintf(hdr, sizeof(hdr), "YMCHAT,2,7,%08lX,%lu\n",
                 (unsigned long)us_crc32(body, us_slen(body)), (unsigned long)us_slen(body));
        if ((fatfs_ensure_mounted() == 0) &&
            (f_open(&f, path, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK))
        {
            (void)f_write(&f, hdr, (UINT)us_slen(hdr), &bw);
            (void)f_write(&f, body, (UINT)us_slen(body), &bw);
            (void)f_close(&f);
        }
        rcL = BoardChat_Load("13900000066", s_buf2, 256);
        g_db_test_res[0] = (uint32_t)rcL;
        g_db_test_res[1] = (strstr(s_buf2, "legacy-msg") != NULL) ? 1u : 0u;
        rcA = BoardChat_Append("13900000066", "v3-msg");
        g_db_test_res[2] = (uint32_t)rcA;
        rcL2 = BoardChat_Load("13900000066", s_buf2, 256);
        g_db_test_res[3] = (uint32_t)rcL2;
        g_db_test_res[4] = (strstr(s_buf2, "legacy-msg") != NULL) ? 1u : 0u;
        g_db_test_res[5] = (strstr(s_buf2, "v3-msg") != NULL) ? 1u : 0u;
        (void)us_slot_path(path, 0u, slot, sizeof(slot));   /* gen8 偶数 → D0 */
        g_db_test_res[6] = ((f_stat(slot, &fi) == FR_OK) ? 1u : 0u);
        us_remove_all_variants(path);
        break;
    }
    case 40u:
    {
        /* R10：确保专用联系人「R10目标 / 13911120000」已提交（同步写） */
        int idx, rc;
        contacts_ensure();
        idx = us_find_contact("R10目标");
        if (idx >= 0) { rc = BoardContacts_Save(idx, "R10目标", "13911120000"); }
        else          { rc = BoardContacts_Save(-1, "R10目标", "13911120000"); }
        g_db_test_res[0] = (uint32_t)rc;
        g_db_test_res[1] = (uint32_t)s_nc;
        g_db_test_res[2] = (uint32_t)s_c_gen;
        g_db_test_res[3] = g_db_load_level;
        break;
    }
    case 41u:
    {
        /* R10-01/02：同一联系人连续三次修改入队（暂停队列），设队首 stage5 失败后自动暂停 */
        int idx, r1 = -4, r2 = -4, r3 = -4;
        uint32_t j1 = 0u, j2 = 0u, j3 = 0u;
        if ((s_svc_count != 0u) || (g_db_svc_pause != 0u)) { g_db_test_res[7] = 0xEEEEu; break; }
        contacts_ensure();
        idx = us_find_contact("R10目标");
        if (idx < 0) { g_db_test_res[7] = 0xDDDDu; break; }
        g_db_svc_pause = 1u;
        r1 = BoardContacts_SaveAsync(idx, "R10A", "13911120001"); j1 = g_db_svc_last_job;
        r2 = BoardContacts_SaveAsync(idx, "R10B", "13911120002"); j2 = g_db_svc_last_job;
        r3 = BoardContacts_SaveAsync(idx, "R10C", "13911120003"); j3 = g_db_svc_last_job;
        g_db_svc_inject_stage = 5u;
        g_db_svc_pause_on_fail = 1u;
        g_db_svc_pause = 0u;
        g_db_test_res[0] = (uint32_t)idx;
        g_db_test_res[1] = j1;
        g_db_test_res[2] = j2;
        g_db_test_res[3] = j3;
        g_db_test_res[4] = ((r1 == idx) && (r2 == idx) && (r3 == idx)) ? 1u : 0u;
        break;
    }
    case 42u:
    {
        /* R10：绕过队列快照直接读盘，核对真实提交结果与两槽存在/有效位图 */
        char nm[US_NAME_MAX], nb[US_NUM_MAX], sp[64];
        FILINFO fi;
        uint32_t exist = 0u, valid = 0u, pg = 0u, code = 0u;
        int rc, k;
        s_nc = -1;
        contacts_load();
        rc = BoardContacts_Get((int)g_db_test_arg, nm, (int)sizeof(nm), nb, (int)sizeof(nb));
        if (rc == 0)
        {
            if ((strcmp(nm, "R10目标") == 0) && (strcmp(nb, "13911120000") == 0)) { code = 1u; }
            else if ((strcmp(nm, "R10A") == 0) && (strcmp(nb, "13911120001") == 0)) { code = 2u; }
            else if ((strcmp(nm, "R10B") == 0) && (strcmp(nb, "13911120002") == 0)) { code = 3u; }
            else if ((strcmp(nm, "R10C") == 0) && (strcmp(nb, "13911120003") == 0)) { code = 4u; }
            else if ((strcmp(nm, "R10X") == 0) && (strcmp(nb, "13911120009") == 0)) { code = 5u; }
            else if ((strcmp(nm, "R10Y") == 0) && (strcmp(nb, "13911120010") == 0)) { code = 6u; }
            else if ((strcmp(nm, "R10Z") == 0) && (strcmp(nb, "13911120011") == 0)) { code = 7u; }
        }
        for (k = 0; k < 2; ++k)
        {
            if (us_slot_path(US_CONTACTS_PATH, (uint32_t)k, sp, sizeof(sp)) != 0) { continue; }
            if (f_stat(sp, &fi) == FR_OK) { exist |= (1u << k); }
            if (us_probe(sp, US_CONTACTS_NAME, &pg) == US_ST_OK) { valid |= (1u << k); }
        }
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = code;
        g_db_test_res[2] = (s_c_blocked != 0) ? 1u : 0u;
        g_db_test_res[3] = g_db_status;
        g_db_test_res[4] = g_db_load_level;
        g_db_test_res[5] = (uint32_t)s_c_gen;
        g_db_test_res[6] = exist;
        g_db_test_res[7] = valid;
        break;
    }
    case 43u:
    {
        /* R10：清理名字以 R10 开头的联系人（先读盘取真值再同步删除） */
        int n = 0, k;
        s_nc = -1;
        contacts_load();
        for (k = s_nc - 1; k >= 0; --k)
        {
            if (strncmp(s_contacts[k].name, "R10", 3u) == 0)
            {
                if (BoardContacts_Delete(k) == 0) { n++; }
            }
        }
        g_db_test_res[0] = (uint32_t)n;
        g_db_test_res[1] = (uint32_t)s_nc;
        break;
    }
    case 44u:
    {
        /* R10：异步编辑 R10 联系人（arg=0→R10X/13911120009，1→R10Y/13911120010） */
        int idx, rc = -2;
        idx = us_find_r10();
        if (idx >= 0)
        {
            if (g_db_test_arg == 0u) { rc = BoardContacts_SaveAsync(idx, "R10X", "13911120009"); }
            else                     { rc = BoardContacts_SaveAsync(idx, "R10Y", "13911120010"); }
            g_db_test_res[1] = g_db_svc_last_job;
        }
        g_db_test_res[0] = (uint32_t)rc;
        break;
    }
    case 45u:
    {
        /* R10：同步写 R10Z/13911120011（用于删除失败的未知终态测试） */
        int idx, rc = -2;
        contacts_ensure();
        idx = us_find_r10();
        if (idx >= 0) { rc = BoardContacts_Save(idx, "R10Z", "13911120011"); }
        g_db_test_res[0] = (uint32_t)rc;
        g_db_test_res[1] = (uint32_t)idx;
        g_db_test_res[2] = (uint32_t)s_c_gen;
        break;
    }
    case 46u:
    {
        /* R10-04：双槽均损坏 + legacy v2 仍存在 → 回退旧版本并标记 US_LVL_LEGACY */
        char path[40], hdr[64], body[32], sp[64];
        static const char bad[] = "YMCHAT,3,9,DEADBEEF,4\nxxxx";
        FIL  f;
        UINT bw = 0;
        int  rcL, k;
        us_clean_copy(body, sizeof(body), "me\tlegacy-v2-old\n");
        chat_path(path, (uint32_t)sizeof(path), "13900000067");
        us_remove_all_variants(path);
        if (fatfs_ensure_mounted() == 0)
        {
            snprintf(hdr, sizeof(hdr), "YMCHAT,2,7,%08lX,%lu\n",
                     (unsigned long)us_crc32(body, us_slen(body)),
                     (unsigned long)us_slen(body));
            if (f_open(&f, path, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
            {
                (void)f_write(&f, hdr, (UINT)us_slen(hdr), &bw);
                (void)f_write(&f, body, (UINT)us_slen(body), &bw);
                (void)f_close(&f);
            }
            for (k = 0; k < 2; ++k)
            {
                if (us_slot_path(path, (uint32_t)k, sp, sizeof(sp)) != 0) { continue; }
                if (f_open(&f, sp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
                {
                    (void)f_write(&f, bad, (UINT)(sizeof(bad) - 1u), &bw);
                    (void)f_close(&f);
                }
            }
        }
        rcL = BoardChat_Load("13900000067", s_buf2, 256);
        g_db_test_res[0] = (uint32_t)rcL;
        g_db_test_res[1] = (strstr(s_buf2, "legacy-v2-old") != NULL) ? 1u : 0u;
        g_db_test_res[2] = g_db_load_level;   /* 期望 US_LVL_LEGACY(2) */
        g_db_test_res[3] = g_db_status;
        us_remove_all_variants(path);
        break;
    }
    default:
        g_db_test_res[0] = 0xFFFFFFFFu;
        break;
    }
}

/* ---- R6 公开 API 计时包装 ---- */
#undef BoardContacts_Count
#undef BoardContacts_Get
#undef BoardContacts_Save
#undef BoardContacts_Delete
#undef BoardTasks_Count
#undef BoardTasks_Get
#undef BoardTasks_SetDone
#undef BoardTasks_Add
#undef BoardChat_Load
#undef BoardChat_Append
#undef BoardContacts_SaveAsync
#undef BoardContacts_DeleteAsync
#undef BoardTasks_SetDoneAsync
#undef BoardTasks_AddAsync
#undef BoardChat_AppendAsync

/* 手写包装，避免宏参数里的类型逗号被当成多个实参。 */
#define US_WRAP_BEGIN uint32_t _t = us_perf_now(); int _r =
#define US_WRAP_END us_perf_api(_t); return _r;

int BoardContacts_Count(void)
{ US_WRAP_BEGIN us_impl_BoardContacts_Count(); US_WRAP_END }
int BoardContacts_Get(int i, char* name, int n, char* number, int m)
{ US_WRAP_BEGIN us_impl_BoardContacts_Get(i, name, n, number, m); US_WRAP_END }
int BoardContacts_Save(int i, const char* name, const char* number)
{ US_WRAP_BEGIN us_impl_BoardContacts_Save(i, name, number); US_WRAP_END }
int BoardContacts_Delete(int i)
{ US_WRAP_BEGIN us_impl_BoardContacts_Delete(i); US_WRAP_END }
int BoardTasks_Count(void)
{ US_WRAP_BEGIN us_impl_BoardTasks_Count(); US_WRAP_END }
int BoardTasks_Get(int i, char* text, int n, int* done)
{ US_WRAP_BEGIN us_impl_BoardTasks_Get(i, text, n, done); US_WRAP_END }
int BoardTasks_SetDone(int i, int done)
{ US_WRAP_BEGIN us_impl_BoardTasks_SetDone(i, done); US_WRAP_END }
int BoardTasks_Add(const char* text)
{ US_WRAP_BEGIN us_impl_BoardTasks_Add(text); US_WRAP_END }
int BoardChat_Load(const char* peer, char* out, int n)
{ US_WRAP_BEGIN us_impl_BoardChat_Load(peer, out, n); US_WRAP_END }
int BoardChat_Append(const char* peer, const char* text)
{ US_WRAP_BEGIN us_impl_BoardChat_Append(peer, text); US_WRAP_END }

/* UI 实际调用的是 Async 入口，同样计入回调耗时诊断。 */
int BoardContacts_SaveAsync(int i, const char* name, const char* number)
{ US_WRAP_BEGIN us_impl_BoardContacts_SaveAsync(i, name, number); US_WRAP_END }
int BoardContacts_DeleteAsync(int i)
{ US_WRAP_BEGIN us_impl_BoardContacts_DeleteAsync(i); US_WRAP_END }
int BoardTasks_SetDoneAsync(int i, int done)
{ US_WRAP_BEGIN us_impl_BoardTasks_SetDoneAsync(i, done); US_WRAP_END }
int BoardTasks_AddAsync(const char* text)
{ US_WRAP_BEGIN us_impl_BoardTasks_AddAsync(text); US_WRAP_END }
int BoardChat_AppendAsync(const char* peer, const char* text)
{ US_WRAP_BEGIN us_impl_BoardChat_AppendAsync(peer, text); US_WRAP_END }
