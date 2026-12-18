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

#include <stdio.h>
#include <string.h>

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
volatile uint32_t g_db_inj_io    = 0;  /* 1=强制读路径返回 I/O 错误（测防覆盖） */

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
    int n = snprintf(out, (size_t)cap, "%s,2,%lu,%08lX,%lu\n",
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
    if (p[i] != '2') { return 0; }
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

    if (g_db_inj_io != 0u) { return US_ST_IOERR; }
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

/* ---- 启动/加载前恢复：正式 / .TMP / .BAK 三选一 ---- */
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
        /* 提升已验证的 TMP（更新的一笔事务） */
        if (st[0] == US_ST_IOERR) { return US_ST_IOERR; }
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
        if (moved_bak != 0) { (void)us_unlink_if_exists(c[2]); }
        else { (void)us_unlink_if_exists(c[2]); }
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

/* 读出正文到 s_buf（恢复 → 解析 → 校验）。返回 US_ST_*；OK 时给出正文长度/代数。 */
static int us_load(const char* path, const char* name, uint32_t maxlen,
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

/* 事务写：TMP → 校验 → PATH 改名 BAK → TMP 改名 PATH → 校验 → 删 BAK。
 * 返回 0 成功；-1 挂载/目录；-4 写/校验/改名失败。 */
static int us_write_tx(const char* path, const char* name,
                       const char* body, uint32_t len, uint32_t gen)
{
    char tmp[64], bak[64], hdr[US_HDR_MAX];
    uint32_t hlen, crc, pg = 0u;
    FIL f;
    FILINFO fi;
    FRESULT fr, frc;
    UINT bw = 0;
    int st;
    int moved = 0;

    if (len > (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
    if ((us_derived(path, ".TMP", tmp, sizeof(tmp)) != 0) ||
        (us_derived(path, ".BAK", bak, sizeof(bak)) != 0)) { g_db_rc = (uint32_t)FR_INVALID_NAME; return -4; }

    crc  = us_crc32(body, len);
    hlen = us_make_hdr(hdr, sizeof(hdr), name, gen, crc, len);
    if ((hlen == 0u) || (hlen >= US_HDR_MAX)) { g_db_rc = (uint32_t)FR_INVALID_NAME; return -4; }

    if (fatfs_ensure_mounted() != 0) { g_db_rc = 0xFFFFFFFEu; return -1; }
    if (us_ensure_dir() != 0) { g_db_rc = (uint32_t)FR_NO_PATH; return -1; }

    fr = f_open(&f, tmp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE));
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return -4; }
    fr = f_write(&f, hdr, (UINT)hlen, &bw);
    if ((fr == FR_OK) && (bw != (UINT)hlen)) { fr = FR_DENIED; }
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
        (void)f_unlink(tmp);
        g_db_rc = (uint32_t)fr;
        return -4;
    }

    /* 回读校验 TMP：头、长度、CRC、代数全部对上才算写完 */
    st = us_probe(tmp, name, &pg);
    if ((st != US_ST_OK) || (pg != gen))
    {
        (void)f_unlink(tmp);
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }
    if (us_inj_hit(1u) != 0) { return -4; }   /* 现场：TMP 已写完，旧文件未动 */

    fr = f_stat(path, &fi);
    if (fr == FR_OK)
    {
        if ((f_stat(bak, &fi) == FR_OK) && (us_unlink_if_exists(bak) != 0))
        {
            (void)f_unlink(tmp);
            g_db_rc = (uint32_t)FR_DENIED;
            return -4;
        }
        if (f_rename(path, bak) != FR_OK)
        {
            (void)f_unlink(tmp);
            g_db_rc = (uint32_t)FR_DENIED;
            return -4;
        }
        moved = 1;
    }
    else if ((fr != FR_NO_FILE) && (fr != FR_NO_PATH))
    {
        (void)f_unlink(tmp);
        g_db_rc = (uint32_t)fr;
        return -4;
    }
    if (us_inj_hit(2u) != 0) { return -4; }   /* 现场：正式已改名 BAK，TMP 待改名 */

    if (f_rename(tmp, path) != FR_OK)
    {
        if (moved != 0)
        {
            if (f_rename(bak, path) == FR_OK)
            {
                (void)f_unlink(tmp);
            }
        }
        g_db_rc = (uint32_t)FR_DENIED;
        return -4;
    }
    if (us_inj_hit(3u) != 0) { return -4; }   /* 现场：正式已替换，BAK 未删 */

    st = us_probe(path, name, &pg);
    if ((st != US_ST_OK) || (pg != gen))
    {
        g_db_rc = (uint32_t)FR_INT_ERR;
        return -4;
    }
    (void)us_unlink_if_exists(bak);

    g_db_saves++;
    g_db_bytes = len;
    g_db_gen   = gen;
    g_db_rc    = 0;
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

static int contacts_store(void)
{
    uint32_t k;
    int i;
    int rc;

    us_copy(s_buf, US_BUF_MAX, "");
    k = 0u;
    for (i = 0; i < s_nc; ++i)
    {
        uint32_t a = us_slen(s_contacts[i].name);
        uint32_t b = us_slen(s_contacts[i].num);
        if ((k + a + b + 3u) >= (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        memcpy(s_buf + k, s_contacts[i].name, a); k += a;
        s_buf[k++] = '\t';
        memcpy(s_buf + k, s_contacts[i].num, b); k += b;
        s_buf[k++] = '\n';
    }
    s_buf[k] = 0;
    rc = us_write_tx(US_CONTACTS_PATH, US_CONTACTS_NAME, s_buf, k, s_c_gen + 1u);
    if (rc == 0) { s_c_gen++; }
    return rc;
}

static void contacts_ensure(void)
{
    if (s_nc < 0) { contacts_load(); }
}

/* 若上次加载被封锁：保存前先重新加载/恢复一次。返回 0=可写。 */
static int contacts_unblock(void)
{
    if (s_c_blocked != 0)
    {
        s_nc = -1;
        contacts_load();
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

    if (contacts_store() != 0)
    {
        s_nc = old_n;
        if (g_db_inj_hit == 0u)
        {
            s_nc = -1;                 /* 写失败：从卡重同步（恢复逻辑会挑可用版本） */
            contacts_ensure();
        }
        return -4;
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
    if (contacts_store() != 0)
    {
        if (g_db_inj_hit == 0u)
        {
            s_nc = -1;
            contacts_ensure();
        }
        return -4;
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

static int tasks_store(void)
{
    uint32_t k;
    int i;
    int rc;

    us_copy(s_buf, US_BUF_MAX, "");
    k = 0u;
    for (i = 0; i < s_nt; ++i)
    {
        uint32_t tl = us_slen(s_tasks[i].text);
        if ((k + tl + 4u) >= (US_BUF_MAX - US_HDR_MAX)) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        s_buf[k++] = s_tasks[i].done ? '1' : '0';
        s_buf[k++] = '\t';
        memcpy(s_buf + k, s_tasks[i].text, tl); k += tl;
        s_buf[k++] = '\n';
    }
    s_buf[k] = 0;
    rc = us_write_tx(US_TASKS_PATH, US_TASKS_NAME, s_buf, k, s_t_gen + 1u);
    if (rc == 0) { s_t_gen++; }
    return rc;
}

static void tasks_ensure(void)
{
    if (s_nt < 0) { tasks_load(); }
}

static int tasks_unblock(void)
{
    if (s_t_blocked != 0)
    {
        s_nt = -1;
        tasks_load();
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
    if (tasks_store() != 0)
    {
        if (g_db_inj_hit == 0u)
        {
            s_nt = -1;
            tasks_ensure();
        }
        return -4;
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
    if (tasks_store() != 0)
    {
        if (g_db_inj_hit == 0u)
        {
            s_nt = -1;
            tasks_ensure();
        }
        return -4;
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
    st = us_load(path, US_CHAT_NAME, US_BUF_MAX - 1u, &len, &gen);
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
    return (rc == 0) ? 0 : -4;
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

void user_store_poll(void)
{
    uint32_t m = g_db_test;
    uint32_t i;
    int      rc;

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
        if (fatfs_ensure_mounted() == 0)
        {
            char t[64];
            (void)f_unlink(path);
            if (us_derived(path, ".TMP", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
            if (us_derived(path, ".BAK", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
        }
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
            (void)f_unlink(path);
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
        if (fatfs_ensure_mounted() == 0)
        {
            (void)f_unlink(path);
            if (us_derived(path, ".TMP", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
            if (us_derived(path, ".BAK", t, sizeof(t)) == 0) { (void)us_unlink_if_exists(t); }
        }
        break;
    }
    case 12u:
    {
        /* 半截 TMP 必须被忽略并清掉，正式文件保持原样 */
        char tmp[64];
        FIL  f;
        UINT bw = 0;
        static const char bad[] = "YMTASKS,2,99,DEADBEEF,50\nhalf";
        if (us_derived(US_TASKS_PATH, ".TMP", tmp, sizeof(tmp)) == 0 && fatfs_ensure_mounted() == 0)
        {
            if (f_open(&f, tmp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
            {
                (void)f_write(&f, bad, (UINT)(sizeof(bad) - 1u), &bw);
                (void)f_close(&f);
            }
        }
        s_nt = -1;
        tasks_load();
        g_db_test_res[0] = (uint32_t)s_nt;
        g_db_test_res[1] = (uint32_t)s_t_blocked;
        g_db_test_res[2] = (uint32_t)s_t_gen;
        {
            FILINFO fi;
            g_db_test_res[3] = ((f_stat(tmp, &fi) == FR_OK) ? 1u : 0u);
        }
        break;
    }
    case 13u:
    {
        /* BAK 回滚：正式缺失 + TMP 坏 + BAK 有效 → 恢复 BAK */
        char bak[64], tmp[64];
        FIL  f;
        UINT bw = 0;
        static const char bad[] = "YMTASKS,2,99,DEADBEEF,50\nhalf";
        tasks_ensure();
        s_nt = -1;
        tasks_load();
        if (tasks_store() != 0) { g_db_test_res[0] = 0xFFFFFFFFu; break; }
        if ((us_derived(US_TASKS_PATH, ".BAK", bak, sizeof(bak)) != 0) ||
            (us_derived(US_TASKS_PATH, ".TMP", tmp, sizeof(tmp)) != 0)) { break; }
        (void)us_unlink_if_exists(bak);
        (void)us_unlink_if_exists(tmp);
        if (f_rename(US_TASKS_PATH, bak) != FR_OK) { g_db_test_res[0] = 0xFFFFFFFEu; break; }
        if (f_open(&f, tmp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE)) == FR_OK)
        {
            (void)f_write(&f, bad, (UINT)(sizeof(bad) - 1u), &bw);
            (void)f_close(&f);
        }
        s_nt = -1;
        tasks_load();
        {
            FILINFO fi;
            g_db_test_res[0] = (uint32_t)s_nt;
            g_db_test_res[1] = (uint32_t)s_t_blocked;
            g_db_test_res[2] = ((f_stat(tmp, &fi) == FR_OK) ? 1u : 0u);
            g_db_test_res[3] = ((f_stat(bak, &fi) == FR_OK) ? 1u : 0u);
            g_db_test_res[4] = (uint32_t)s_t_gen;
        }
        break;
    }
    case 14u:
        /* 模拟读 I/O 错误：显示默认但封锁保存；保存尝试返回 -5 且不覆盖 */
        g_db_inj_io = 1u;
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
        s_nc = -1;
        s_nt = -1;
        contacts_load();
        tasks_load();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_c_blocked;
        g_db_test_res[2] = (uint32_t)s_nt;
        g_db_test_res[3] = (uint32_t)s_t_blocked;
        break;
    default:
        g_db_test_res[0] = 0xFFFFFFFFu;
        break;
    }
}
