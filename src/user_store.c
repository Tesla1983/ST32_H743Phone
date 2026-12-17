/* ===========================================================================
 * 本机用户数据持久化实现（设计/格式/约束见 user_store.h 顶部）
 * =========================================================================== */

#include "user_store.h"
#include "fatfs_port.h"
#include "img_store.h"
#include "ff.h"

#include <string.h>

/* ---- 诊断量（DTCM .bss；SWD 可读，见 user_store.h）---- */
volatile uint32_t g_db_rc    = 0xFFFFFFFFu;
volatile uint32_t g_db_bytes = 0;
volatile uint32_t g_db_loads = 0;
volatile uint32_t g_db_saves = 0;

#define US_DIR           "/YMGUI/DATA"
#define US_CONTACTS_PATH US_DIR "/CONTACTS.TXT"
#define US_TASKS_PATH    US_DIR "/TASKS.TXT"
#define US_BUF_MAX       2048u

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

static int us_starts_with(const char* s, const char* prefix)
{
    while (prefix[0] != 0)
    {
        if (s[0] != prefix[0]) { return 0; }
        s++;
        prefix++;
    }
    return 1;
}

/* 确保 /YMGUI/DATA 存在（img_scan_mkdir 会先补父目录 /YMGUI） */
static int us_ensure_dir(void)
{
    return img_scan_mkdir(US_DIR);
}

/* 读整个文件到 s_buf（最多 maxlen 字节 + NUL）。返回：
 *   0 = 读到（s_buf 已是 NUL 终止字符串）；
 *   1 = 文件不存在（s_buf = ""）；
 *  <0 = 错误（-1 挂载失败，-4 读失败/超限）。 */
static int us_read_all(const char* path, uint32_t maxlen)
{
    FIL     f;
    FRESULT fr;
    UINT    br = 0;
    FSIZE_t sz;

    s_buf[0] = 0;
    if (fatfs_ensure_mounted() != 0) { g_db_rc = 0xFFFFFFFEu; return -1; }

    fr = f_open(&f, path, FA_READ);
    if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH)) { g_db_rc = 0; return 1; }
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return -4; }

    sz = f_size(&f);
    if ((uint64_t)sz > (uint64_t)maxlen)
    {
        (void)f_close(&f);
        g_db_rc = (uint32_t)FR_INVALID_PARAMETER;
        return -4;
    }
    if (sz > 0)
    {
        fr = f_read(&f, s_buf, (UINT)sz, &br);
        if ((fr != FR_OK) || (br != (UINT)sz))
        {
            (void)f_close(&f);
            g_db_rc = (uint32_t)fr;
            return -4;
        }
    }
    (void)f_close(&f);
    s_buf[br] = 0;
    g_db_bytes = br;
    return 0;
}

/* 原子写：先写 <path>.TMP，再删旧、改名。 */
static int us_write_atomic(const char* path, const char* data, uint32_t len)
{
    FIL     f;
    FRESULT fr;
    UINT    bw = 0;
    char    tmp[64];
    uint32_t n = us_slen(path);
    uint32_t i;

    if ((n + 5u) >= sizeof(tmp)) { g_db_rc = (uint32_t)FR_INVALID_NAME; return -4; }
    for (i = 0; i < n; ++i) { tmp[i] = path[i]; }
    tmp[i++] = '.'; tmp[i++] = 'T'; tmp[i++] = 'M'; tmp[i++] = 'P'; tmp[i] = 0;

    if (us_ensure_dir() != 0) { g_db_rc = (uint32_t)FR_NO_PATH; return -1; }

    fr = f_open(&f, tmp, (BYTE)(FA_CREATE_ALWAYS | FA_WRITE));
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return -4; }
    fr = f_write(&f, data, (UINT)len, &bw);
    if ((fr == FR_OK) && (bw != (UINT)len)) { fr = FR_DENIED; }
    (void)f_close(&f);
    if (fr != FR_OK)
    {
        (void)f_unlink(tmp);
        g_db_rc = (uint32_t)fr;
        return -4;
    }

    (void)f_unlink(path);
    fr = f_rename(tmp, path);
    if (fr != FR_OK)
    {
        (void)f_unlink(tmp);
        g_db_rc = (uint32_t)fr;
        return -4;
    }
    g_db_saves++;
    g_db_bytes = len;
    g_db_rc = 0;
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

static void contacts_load(void)
{
    int valid = 0;

    s_nc = 0;
    if (us_read_all(US_CONTACTS_PATH, US_BUF_MAX - 1u) == 0)
    {
        const char* p = s_buf;
        if (us_starts_with(p, "YMCONTACTS,1\n"))
        {
            valid = 1;
            p += 13;
            while ((p[0] != 0) && (s_nc < (int)US_MAX_CONTACTS))
            {
                const char* eol = (const char*)strchr(p, '\n');
                const char* tab;
                if (eol == NULL) { break; }          /* 尾部半行（掉电）：忽略 */
                tab = (const char*)strchr(p, '\t');
                if ((tab != NULL) && (tab < eol) && (tab > p) && ((eol - tab) > 1))
                {
                    uint32_t nl = (uint32_t)(tab - p);
                    uint32_t dl = (uint32_t)(eol - tab - 1);
                    if (nl >= US_NAME_MAX) { nl = US_NAME_MAX - 1u; }
                    if (dl >= US_NUM_MAX)  { dl = US_NUM_MAX - 1u; }
                    memcpy(s_contacts[s_nc].name, p, nl);
                    s_contacts[s_nc].name[nl] = 0;
                    memcpy(s_contacts[s_nc].num, tab + 1, dl);
                    s_contacts[s_nc].num[dl] = 0;
                    s_nc++;
                }
                p = eol + 1;
            }
        }
    }
    /* 文件缺失/头不对/坏行全被忽略：回退默认 4 条；头合法但 0 条（用户删光了）保持空。 */
    if (!valid) { contacts_defaults(); }
    g_db_loads++;
    g_db_rc = 0;
}

static int contacts_store(void)
{
    uint32_t k = 0;
    int i;

    us_copy(s_buf, US_BUF_MAX, "YMCONTACTS,1\n");
    k = us_slen(s_buf);
    for (i = 0; i < s_nc; ++i)
    {
        uint32_t a = us_slen(s_contacts[i].name);
        uint32_t b = us_slen(s_contacts[i].num);
        if ((k + a + b + 3u) >= US_BUF_MAX) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        memcpy(s_buf + k, s_contacts[i].name, a); k += a;
        s_buf[k++] = '\t';
        memcpy(s_buf + k, s_contacts[i].num, b); k += b;
        s_buf[k++] = '\n';
    }
    s_buf[k] = 0;
    return us_write_atomic(US_CONTACTS_PATH, s_buf, k);
}

static void contacts_ensure(void)
{
    if (s_nc < 0) { contacts_load(); }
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
        s_nc = -1;                 /* 写失败：从卡重同步 */
        contacts_ensure();
        return -4;
    }
    return idx;
}

int BoardContacts_Delete(int i)
{
    int k;

    contacts_ensure();
    if ((i < 0) || (i >= s_nc)) { return -2; }
    for (k = i; k + 1 < s_nc; ++k) { s_contacts[k] = s_contacts[k + 1]; }
    s_nc--;
    if (contacts_store() != 0)
    {
        s_nc = -1;
        contacts_ensure();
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

static void tasks_load(void)
{
    int valid = 0;

    s_nt = 0;
    if (us_read_all(US_TASKS_PATH, US_BUF_MAX - 1u) == 0)
    {
        const char* p = s_buf;
        if (us_starts_with(p, "YMTASKS,1\n"))
        {
            valid = 1;
            p += 10;
            while ((p[0] != 0) && (s_nt < (int)US_MAX_TASKS))
            {
                const char* eol = (const char*)strchr(p, '\n');
                const char* tab;
                if (eol == NULL) { break; }          /* 半行忽略 */
                tab = (const char*)strchr(p, '\t');
                if ((tab != NULL) && (tab < eol) && (tab > p) && ((eol - tab) > 1))
                {
                    uint32_t tl = (uint32_t)(eol - tab - 1);
                    if (tl >= US_TASK_MAX) { tl = US_TASK_MAX - 1u; }
                    s_tasks[s_nt].done = (p[0] == '1') ? 1u : 0u;
                    memcpy(s_tasks[s_nt].text, tab + 1, tl);
                    s_tasks[s_nt].text[tl] = 0;
                    s_nt++;
                }
                p = eol + 1;
            }
        }
    }
    if (!valid) { tasks_defaults(); }
    g_db_loads++;
    g_db_rc = 0;
}

static int tasks_store(void)
{
    uint32_t k;
    int i;

    us_copy(s_buf, US_BUF_MAX, "YMTASKS,1\n");
    k = us_slen(s_buf);
    for (i = 0; i < s_nt; ++i)
    {
        uint32_t tl = us_slen(s_tasks[i].text);
        if ((k + tl + 4u) >= US_BUF_MAX) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
        s_buf[k++] = s_tasks[i].done ? '1' : '0';
        s_buf[k++] = '\t';
        memcpy(s_buf + k, s_tasks[i].text, tl); k += tl;
        s_buf[k++] = '\n';
    }
    s_buf[k] = 0;
    return us_write_atomic(US_TASKS_PATH, s_buf, k);
}

static void tasks_ensure(void)
{
    if (s_nt < 0) { tasks_load(); }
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
    if ((i < 0) || (i >= s_nt)) { return -2; }
    s_tasks[i].done = (done != 0) ? 1u : 0u;
    if (tasks_store() != 0)
    {
        s_nt = -1;
        tasks_ensure();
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
    if (s_nt >= (int)US_MAX_TASKS) { g_db_rc = (uint32_t)FR_DENIED; return -3; }
    idx = s_nt;
    us_copy(s_tasks[idx].text, sizeof(s_tasks[idx].text), ct);
    s_tasks[idx].done = 0;
    s_nt++;
    if (tasks_store() != 0)
    {
        s_nt = -1;
        tasks_ensure();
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

/* 读文件尾部最多 maxlen 字节并裁成整行（跳过头部半行）；结果在 s_buf。返回有效字节数（0=无）。 */
static uint32_t chat_read_tail(const char* path, uint32_t maxlen)
{
    FIL     f;
    FRESULT fr;
    UINT    br = 0;
    FSIZE_t sz;
    uint32_t start = 0, avail;
    char*   p;

    s_buf[0] = 0;
    if (fatfs_ensure_mounted() != 0) { g_db_rc = 0xFFFFFFFEu; return 0u; }
    fr = f_open(&f, path, FA_READ);
    if ((fr == FR_NO_FILE) || (fr == FR_NO_PATH)) { g_db_rc = 0; return 0u; }
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return 0u; }
    sz = f_size(&f);
    if (sz == 0) { (void)f_close(&f); return 0u; }

    if ((uint32_t)sz > maxlen)
    {
        start = (uint32_t)sz - maxlen;
        if (f_lseek(&f, (FSIZE_t)start) != FR_OK) { (void)f_close(&f); return 0u; }
    }
    avail = (uint32_t)sz - start;
    if (avail > (US_BUF_MAX - 1u)) { avail = US_BUF_MAX - 1u; }
    fr = f_read(&f, s_buf, avail, &br);
    (void)f_close(&f);
    if (fr != FR_OK) { g_db_rc = (uint32_t)fr; return 0u; }
    s_buf[br] = 0;

    p = s_buf;
    if (start > 0u)
    {
        /* 从中间读起：丢掉首个不完整行 */
        char* nl = (char*)strchr(p, '\n');
        if (nl == NULL) { return 0u; }
        p = nl + 1;
    }
    if (us_starts_with(p, "YMCHAT,1\n"))
    {
        p += 9;
    }
    /* 丢掉尾部不完整行（掉电截断） */
    {
        uint32_t len = us_slen(p);
        while ((len > 0u) && (p[len - 1u] != '\n')) { len--; }
        p[len] = 0;
        if (p != s_buf) { memmove(s_buf, p, len + 1u); }
        return len;
    }
}

int BoardChat_Load(const char* peer, char* out, int n)
{
    char     path[40];
    uint32_t len;

    if ((out == NULL) || (n <= 1)) { return -2; }
    out[0] = 0;
    chat_path(path, (uint32_t)sizeof(path), peer);
    len = chat_read_tail(path, US_CHAT_BUF);
    if (len >= (uint32_t)n) { len = (uint32_t)n - 1u; }
    memcpy(out, s_buf, len);
    out[len] = 0;
    g_db_bytes = len;
    g_db_rc = 0;
    return (int)len;
}

int BoardChat_Append(const char* peer, const char* text)
{
    char     path[40];
    char     ct[200];
    const char* hdr = "YMCHAT,1\n";
    uint32_t k, tl, i;
    int      rc;

    us_clean_copy(ct, sizeof(ct), text);
    if (ct[0] == 0) { g_db_rc = (uint32_t)FR_INVALID_PARAMETER; return -2; }
    chat_path(path, (uint32_t)sizeof(path), peer);

    /* 已有记录（尾部 ≤1500B，整行）→ s_buf；新文件组装到 s_buf2 */
    (void)chat_read_tail(path, 1500u);
    tl = us_slen(s_buf);

    k = 0;
    for (i = 0; hdr[i] != 0; ++i) { s_buf2[k++] = hdr[i]; }
    if (k + tl + 8u >= US_BUF_MAX) { g_db_rc = (uint32_t)FR_DENIED; return -4; }
    if (tl > 0u)
    {
        memcpy(s_buf2 + k, s_buf, tl);
        k += tl;
    }
    s_buf2[k++] = 'm'; s_buf2[k++] = 'e'; s_buf2[k++] = '\t';
    {
        uint32_t cl = us_slen(ct);
        if (k + cl + 2u >= US_BUF_MAX) { cl = US_BUF_MAX - k - 2u; }
        memcpy(s_buf2 + k, ct, cl);
        k += cl;
    }
    s_buf2[k++] = '\n';
    s_buf2[k] = 0;

    rc = us_write_atomic(path, s_buf2, k);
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
        break;
    }
    case 2u:
        rc = BoardTasks_Add("持久化测试任务");
        tasks_ensure();
        g_db_test_res[0] = (rc >= 0) ? (uint32_t)rc : 0xFFFFFFFFu;
        g_db_test_res[1] = (uint32_t)s_nt;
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
        if (s_nt > 0)
        {
            g_db_test_res[2] = (uint32_t)s_tasks[s_nt - 1].done;
            g_db_test_res[3] = (strcmp(s_tasks[s_nt - 1].text, "持久化测试任务") == 0) ? 1u : 0u;
        }
        rc = BoardChat_Load("13900000099", s_buf2, (int)US_BUF_MAX);
        g_db_test_res[4] = (rc > 0) ? (uint32_t)rc : 0u;
        g_db_test_res[5] = (strstr(s_buf2, "P1-D") != NULL) ? 1u : 0u;
        {
            int ci = us_find_contact("测试联系人");
            g_db_test_res[6] = ((ci >= 0) &&
                                (strcmp(s_contacts[ci].num, "13900000099") == 0)) ? 1u : 0u;
        }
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
            if (strcmp(s_tasks[i].text, "持久化测试任务") == 0)
            {
                int k;
                for (k = (int)i; k + 1 < s_nt; ++k) { s_tasks[k] = s_tasks[k + 1]; }
                s_nt--;
                changed = 1;
            }
        }
        if (changed != 0) { (void)tasks_store(); }
        chat_path(path, (uint32_t)sizeof(path), "13900000099");
        if (fatfs_ensure_mounted() == 0) { (void)f_unlink(path); }
        s_nc = -1;
        s_nt = -1;
        contacts_ensure();
        tasks_ensure();
        g_db_test_res[0] = (uint32_t)s_nc;
        g_db_test_res[1] = (uint32_t)s_nt;
        break;
    }
    default:
        g_db_test_res[0] = 0xFFFFFFFFu;
        break;
    }
}
