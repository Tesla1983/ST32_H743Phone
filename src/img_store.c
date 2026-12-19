/* ===========================================================================
 * 图库实现（说明见 img_store.h 顶部，尤其是 BMP 行序与 XIP 冲突那两节）
 *
 * 判据（tools/img_check.py 会自动比，都是整数结论）：
 *   ① 导入：g_img_rc == 0，g_img_out_bytes == out_w*out_h*2
 *   ② 内容：XIP 上读回的 RGB565 与「主机侧独立算出的参考」逐字节失配 == 0
 *   ③ 索引：g_img_count 增加 1，槽位 off/len/w/h 与导入结果一致
 *   ④ XIP 探针：g_img_xip_fault == 0（退出映射期间读 XIP 没炸）
 * =========================================================================== */

#include "img_store.h"

#include "ff.h"
#include "diskio.h"
#include "stm32h7xx_hal.h"
#include "stm32h7xx_hal_jpeg.h"
#include "qspi_port.h"
#include "fatfs_port.h"
#include "board_fault.h"
#include <string.h>

/* 前置声明：img_store_poll 的 mode 6（笔记往返自检）位于本文件较后处，
 * 但 poll 在它前面 ⇒ 必须在这里先声明，否则编译器在 poll 里见不到。 */
int BoardNote_Save(int i, const char* text);
int BoardNote_Load(int i, char* out, int n);

/* ---- 失败返回码（g_img_rc）----
 * ⚠ 2026-10-11 搬到 img_store.h：bt_recv.c 要把导入失败翻译成人能读的中文
 *   （UI 不能再说"已进相册"），两边必须用同一套数字，抄一份必然走偏。 */

/* ---- 步骤编号（g_img_step）---- */
#define STEP_MOUNT   1u
#define STEP_OPEN    2u
#define STEP_HDR     3u
#define STEP_PARSE   4u
#define STEP_ALLOC   5u
#define STEP_IMPORT  6u
#define STEP_INDEX   7u

#define IMG_BLK      4096u                 /* = W25Q128 一个扇区，qspi_write 的粒度 */
#define LINE_MAX     2048u                 /* 一行源数据上限（24bpp ⇒ 宽 ≤ 682） */

/* 块缓冲与行缓冲放 SRAM1（非缓存区，链接脚本 .bss_img）。
 * 放非缓存区不是因为现在需要（QSPI 是 CPU 轮询 FIFO，没有 DMA 参与），
 * 而是跟 SD 侧保持同一条规矩：**凡是给外设当缓冲的内存一律非缓存**，
 * 免得哪天改成 MDMA 时静默踩坑。 */
__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_blk[IMG_BLK];
__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_line[LINE_MAX];

static FIL s_fil;
static FIL s_mfil;              /* 写文件夹具专用（与导入用的 s_fil 分开，互不干扰） */

/* ---- 诊断量定义 ---- */
volatile uint32_t g_img_busy   = 0;
volatile uint32_t g_img_test   = 0;
volatile uint32_t g_img_inj_clear_mmap = 0;  /* 诊断注入：清库收尾映射恢复失败 */
volatile uint32_t g_img_rc     = 0xFFFFFFFFu;
volatile uint32_t g_img_step   = 0;
volatile uint32_t g_img_slot   = 0xFFFFFFFFu;
volatile uint32_t g_img_scale  = 1;
volatile uint32_t g_img_src_w  = 0;
volatile uint32_t g_img_src_h  = 0;
volatile uint32_t g_img_bpp    = 0;
volatile uint32_t g_img_out_w  = 0;
volatile uint32_t g_img_out_h  = 0;
volatile uint32_t g_img_out_bytes = 0;
volatile uint32_t g_img_used   = 0;
volatile uint32_t g_img_fs_rc  = 0xFFFFFFFFu;
volatile uint32_t g_img_qspi_rc = 0;
volatile uint32_t g_img_cyc    = 0;
volatile uint32_t g_img_count  = 0;
volatile uint32_t g_img_dup_skip = 0;   /* 导入去重跳过的次数（见 find_duplicate_of）*/

volatile uint32_t g_img_mk       = 0;
volatile uint32_t g_img_mk_len   = 0;
volatile uint32_t g_img_mk_rc    = 0xFFFFFFFFu;
volatile uint32_t g_img_mk_total = 0;

/* 删除的 SWD 手工触发（验收脚本用，见 img_store.h 的说明）。
 * 为什么要有：删除在 UI 上是按钮，脚本没法点；没有这个入口就只能靠人点着测，
 * 一旦出问题分不清是"底层删除没生效"还是"按钮没接上"。 */
volatile uint32_t g_img_del_req  = 0xFFFFFFFFu;   /* 0xFFFFFFFF = 无请求；否则 = 要删的槽位 */
volatile int      g_img_del_rc   = -1;            /* 0 成功；1 忙；3 flash 写失败 */
volatile int      g_img_del_next = -1;            /* 删完后下一个有效槽位 */

/* 存储异常/掉电恢复验收的故障注入（见 img_store.h 说明）。 */
volatile uint32_t g_img_inj_kind = 0;
volatile uint32_t g_img_inj_slot = 0;
volatile uint32_t g_img_inj_rc   = 0xFFFFFFFFu;

/* ---- 分片状态机诊断（P1-1，2026-12-16）----
 * 背景：img_store_poll 原来是阻塞式一次性跑完（大图几秒，主循环/触摸/渲染全停）。
 * 现在 BMP/JPEG 导入拆成可恢复状态机：每次 img_store_poll 只推进一个"切片"
 * （BMP 一个 4 KB 块写；JPEG 一块输入补齐 / 一块输出的行转码 / 一次 4 KB 写），
 * 每拍返回前一律 qspi_enter_mmap()，因此主循环每一拍都能保证 XIP 可读、UI/触摸可跑。 */
volatile uint32_t g_img_slices        = 0;  /* 累计切片次数（每次推进态 poll +1）*/
volatile uint32_t g_img_slice_ms_max  = 0;  /* 单次 img_store_poll 最长耗时（ms，SWD 写 0 清零）*/
volatile uint32_t g_img_slice_cyc_max = 0;  /* 同上（DWT 周期数）*/
volatile uint32_t g_img_last_slices   = 0;  /* 最近一次导入用了几拍 */
volatile uint32_t g_img_state         = 0;  /* 0=空闲 1=BMP 分片 2=JPEG 分片 */

volatile uint32_t g_img_qdiag[8] = {0, 0, 0, 0, 0, 0, 0, 0};
volatile uint32_t g_img_board_count = 0xFFFFFFFFu;
volatile uint32_t g_img_slot_snap[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};

volatile uint32_t g_img_xip_inmap    = 0;
volatile uint32_t g_img_xip_exited   = 0;
volatile uint32_t g_img_xip_restored = 0;
volatile uint32_t g_img_xip_fault    = 0;

char g_img_path[IMG_PATH_MAX] = "/YMGUI/pic.bmp";

/* ===========================================================================
 * 索引表（在 W25Q128 上，经 XIP 直读）
 * 每条 16 B，全部按**小端字节**手工编解码 —— 不用结构体映射，
 * 免得编译器对齐/填充把布局搞偏（flash 上的布局必须逐字节确定）。
 * =========================================================================== */

#define XIP_PTR(addr)  ((const uint8_t *)(0x90000000u + (uint32_t)(addr)))

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/* ===========================================================================
 * 索引条目的完整性与恢复（P1-B，2026-12-18）
 *
 * 【为什么不能只判 magic + VALID】（掉电/位翻转会产生"半条"）
 *   写索引是 16 B 一次页编程：若在编程中途掉电（或电源塌陷只写进去几个字节），
 *   可能出现 magic+flags 已落、off/len/w/h 还是 0xFF / 0 / 垃圾的条目。
 *   旧代码只认 `magic == IMG_MAGIC && flags & VALID`，会把这种条目当有效：
 *     · off/len 溢出/越界 ⇒ 相册按垃圾地址读 XIP，显示花屏/越界；
 *     · idx_alloc_in 把垃圾当成已占用 ⇒ 图库"莫名没空间"或分配重叠覆盖别的图。
 *   同样，位翻转也可能把合法条目改出一个非法宽高。
 *
 * 【判据】`img_entry_ok()` 对每条索引做结构性校验：
 *     ① magic + VALID；
 *     ② 若 flags 带 CRC 位（新固件写的条目）：bits2..15 必须等于 14 位 CRC；
 *        旧固件写的条目 flags 仅 0x0001（CRC 位=0）⇒ 只做结构校验（向后兼容，
 *        不破坏已存图库，不要求重新灌图）；
 *     ③ off 按 4 KB 对齐、off < 数据区、len ∈ (0, 数据区−off]、w/h > 0、
 *        len == w*h*2（用 64 位算，防 16 位宽高乘积溢出）——BMP/JPEG 输出都满足。
 *   坏条目一律按"空槽"处理：不计入张数、不参与占用/去重/分配，下次导入直接复用。
 *
 * 【CRC 覆盖范围】除 flags 两个字节（字节 2..3）以外的 14 字节，
 *   CRC-16/CCITT-FALSE（poly 0x1021 初值 0xFFFF）取低 14 位放 bits2..15。
 *   flags 自己不能进 CRC（否则自指），但 VALID/CRC 位被篡改会表现为
 *   CRC 位=0 的"假旧条目"或 CRC 值不匹配；前者还要过 ③ 的结构校验，
 *   撕裂/翻转随机字节几乎不可能同时凑过全部字段约束。
 * =========================================================================== */

static uint16_t img_entry_crc(const uint8_t *e)
{
    uint16_t crc = 0xFFFFu;
    uint32_t i;

    for (i = 0u; i < IMG_ENTRY_BYTES; i++)
    {
        uint32_t b = 0u;
        if (i != 2u && i != 3u)
        {
            crc ^= (uint16_t)((uint16_t)e[i] << 8);
            for (b = 0u; b < 8u; b++)
            {
                crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                      : (uint16_t)(crc << 1);
            }
        }
    }
    return (uint16_t)(crc & 0x3FFFu);
}

static int img_entry_ok(const uint8_t *e)
{
    uint16_t magic, flags, w, h;
    uint32_t off, len;

    magic = rd16(e);
    flags = rd16(e + 2u);
    off   = rd32(e + 4u);
    len   = rd32(e + 8u);
    w     = rd16(e + 12u);
    h     = rd16(e + 14u);

    if ((magic != IMG_MAGIC) || ((flags & IMG_FLAG_VALID) == 0u)) { return 0; }

    if ((flags & IMG_FLAG_CRC) != 0u)
    {
        uint16_t crc_stored = (uint16_t)((flags >> 2) & 0x3FFFu);
        if (crc_stored != img_entry_crc(e)) { return 0; }
    }

    if ((w == 0u) || (h == 0u)) { return 0; }
    if ((off & (IMG_BLK - 1u)) != 0u) { return 0; }
    if ((off >= IMG_DATA_SIZE) || (len == 0u) || (len > (IMG_DATA_SIZE - off))) { return 0; }
    if ((uint64_t)w * (uint64_t)h * 2u != (uint64_t)len) { return 0; }
    return 1;
}

/* 按新格式（含 CRC）编码一条索引条目；off/len/w/h 由调用方保证合法。 */
static void img_entry_encode(uint8_t *e, uint32_t off, uint32_t len,
                             uint32_t w, uint32_t h)
{
    uint16_t crc;

    memset(e, 0, IMG_ENTRY_BYTES);
    wr16(e + 0u,  IMG_MAGIC);
    wr32(e + 4u,  off);
    wr32(e + 8u,  len);
    wr16(e + 12u, (uint16_t)w);
    wr16(e + 14u, (uint16_t)h);
    crc = img_entry_crc(e);   /* flags 字节不参与 CRC，先算后写 */
    wr16(e + 2u,  (uint16_t)(IMG_FLAG_VALID | IMG_FLAG_CRC |
                             (uint16_t)((crc & 0x3FFFu) << 2)));
}

/* ===========================================================================
 * 查询接口
 * =========================================================================== */

/* 擦除 4 KB 索引扇区并回读确认全 0xFF。
 * 若启动时发现 Flash 遗留擦除挂起，qspi_port_init() 已先做 0x7A 恢复；
 * 这里最多重试 3 次，仍失败则明确返回错误，不再把"命令返回成功"当清库成功。 */
static int img_idx_wipe(void)
{
    int q, retry;
    uint32_t i;
    for (retry = 0; retry < 3; ++retry)
    {
        q = qspi_erase_sector(IMG_IDX_ADDR / IMG_BLK);
        if (q != QSPI_OK) { continue; }
        q = qspi_read(s_blk, IMG_IDX_ADDR, IMG_BLK);
        if (q != QSPI_OK) { continue; }
        for (i = 0u; i < IMG_BLK; ++i) { if (s_blk[i] != 0xFFu) { break; } }
        if (i == IMG_BLK) { return QSPI_OK; }
    }
    return (q != QSPI_OK) ? q : QSPI_ERR_COMM;
}

int img_store_count(void)
{
    uint32_t i, n = 0;

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = XIP_PTR(IMG_IDX_ADDR + i * IMG_ENTRY_BYTES);
        if (img_entry_ok(e))
        {
            n++;
        }
    }
    return (int)n;
}

int img_store_slot_info(uint32_t slot, uint32_t *off, uint32_t *len,
                        uint32_t *w, uint32_t *h)
{
    const uint8_t *e;

    if (slot >= IMG_MAX_SLOTS) { return 1; }
    e = XIP_PTR(IMG_IDX_ADDR + slot * IMG_ENTRY_BYTES);
    if (!img_entry_ok(e))
    {
        return 2;
    }
    if (off) { *off = rd32(e + 4u); }
    if (len) { *len = rd32(e + 8u); }
    if (w)   { *w   = rd16(e + 12u); }
    if (h)   { *h   = rd16(e + 14u); }
    return 0;
}

const void *img_store_pixels(uint32_t slot)
{
    uint32_t off = 0;

    if (img_store_slot_info(slot, &off, NULL, NULL, NULL) != 0) { return NULL; }
    return (const void *)XIP_PTR(IMG_DATA_ADDR + off);
}

int img_store_next_valid(int from)
{
    uint32_t i;
    uint32_t s;

    if (from < 0) { from = 0; }
    s = (uint32_t)from % IMG_MAX_SLOTS;

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = XIP_PTR(IMG_IDX_ADDR + s * IMG_ENTRY_BYTES);
        if (img_entry_ok(e))
        {
            return (int)s;
        }
        s++;
        if (s >= IMG_MAX_SLOTS) { s = 0u; }
    }
    return -1;
}

int img_store_delete(uint32_t slot)
{
    uint8_t e[IMG_ENTRY_BYTES];
    int     q;

    if (slot >= IMG_MAX_SLOTS) { return 1; }

    /* 幂等：条目本来就是空的也照写一遍（写 0 无害），所以只做越界检查，
     * 不先读一次 —— 顺带避开"XIP 读之后紧接着 qspi_write"这个已知雷区
     * （见 used_bytes() 上方的注释：大量 AHB 读后立刻写会让 qspi_write 超时）。 */
    memset(e, 0, sizeof(e));
    q = qspi_write(e, IMG_IDX_ADDR + slot * IMG_ENTRY_BYTES, IMG_ENTRY_BYTES);

    /* ★★ 写完必须**立刻**恢复内存映射 ★★
     * qspi_write 内部会退出映射且**不自己恢复**；在 indirect 模式下读 XIP 窗口
     * 会触发**精确 BusFault**（2026-10-08 实测：CFSR=0x8200、BFAR=0x90010000，
     * 正是索引区的 XIP 地址）。写索引那条路径（STEP_INDEX）也是这么处理的。 */
    (void)qspi_enter_mmap();

    if (q != QSPI_OK) { return 2; }
    return 0;
}

/* 计算「当前还能存下的单张最大图」字节数（空洞优先分配下 = 最大连续空闲块）。
 * 与 idx_alloc_in 同口径：直接读 XIP 做 O(n²) 扫描太慢（256×256 次 AHB 事务），
 * 先拷 4 KB 索引副本到 s_blk 再算。返回 -1 = 导入中（XIP 不可读）；0 = 完全满。
 *
 * 为什么是「最大连续空闲块」而不是「已用/总量」：删除不擦数据区，图库里存在空洞，
 * 一个 N 字节的新图只要能塞进某段空闲（尾部余量或某个空洞）就能导入。
 * 报「剩余容量」若按高水位算会**谎报**（明明有空洞却显示满了），所以这里报的是
 * 分配器实际能放下的最大单张 —— 这才是诚实的「还能存多大一张」。 */
static uint32_t idx_free_in(const uint8_t *base)
{
    uint32_t i, high = 0u, best;

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = base + i * IMG_ENTRY_BYTES;
        if (img_entry_ok(e))
        {
            uint32_t end = rd32(e + 4u) + rd32(e + 8u);
            if (end > high) { high = end; }
        }
    }
    high = (high + (IMG_BLK - 1u)) & ~(IMG_BLK - 1u);
    best = (IMG_DATA_SIZE > high) ? (IMG_DATA_SIZE - high) : 0u;   /* 尾部余量 */

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = base + i * IMG_ENTRY_BYTES;
        uint32_t off_i, prev_end, j, start, gap;
        if (!img_entry_ok(e)) { continue; }
        off_i = rd32(e + 4u);
        prev_end = 0u;
        for (j = 0u; j < IMG_MAX_SLOTS; j++)
        {
            const uint8_t *f = base + j * IMG_ENTRY_BYTES;
            uint32_t off_f, end_f;
            if (img_entry_ok(f))
            {
                off_f = rd32(f + 4u);
                end_f = off_f + rd32(f + 8u);
                if (off_f < off_i && end_f > prev_end) { prev_end = end_f; }
            }
        }
        start = (prev_end + (IMG_BLK - 1u)) & ~(IMG_BLK - 1u);
        if (off_i > start)
        {
            gap = off_i - start;
            if (gap > best) { best = gap; }
        }
    }
    return best;
}

int img_store_free_bytes(void)
{
    if (g_img_busy != 0u) { return -1; }
    memcpy(s_blk, XIP_PTR(IMG_IDX_ADDR), IMG_BLK);
    return (int)idx_free_in(s_blk);
}

/* 清空整本图库（使所有索引条目失效）：擦掉索引扇区（4 KB，正好 256 条）。
 * 数据区**不擦**（与单张删除同一取舍：留待后续空洞复用）。
 * 返回 0 = 成功；1 = 忙（导入中或有别的诊断操作在跑）；3 = flash 写失败。
 * ⚠ qspi_erase_sector 只退映射、不自动恢复 ⇒ 这里必须手动 qspi_enter_mmap()，
 *   否则返回后 UI 下一帧读 XIP（字模/IME 词典）会 BusFault。 */
int img_store_clear(void)
{
    int q, mr;
    if (g_img_busy != 0u || g_img_test != 0u) { return 1; }
    q = img_idx_wipe();
    g_img_qspi_rc = (q < 0) ? (uint32_t)(-q) : (uint32_t)q;
    mr = qspi_enter_mmap();
    if ((g_img_inj_clear_mmap != 0u) || (mr != QSPI_OK))
    {
        /* R9-03：索引已擦但映射未恢复——绝不能返回清库成功（后续 UI 会读 XIP）。
         * 统一走故障锁存，主循环立刻停止 XIP 相关服务并等待受控复位。 */
        g_img_inj_clear_mmap = 0u;
        g_img_qspi_rc = (mr != QSPI_OK) ? (uint32_t)(-mr) : (uint32_t)QSPI_ERR_COMM;
        qspi_fault_set(0x12u);
        return 3;
    }
    if (q == QSPI_OK)
    {
        g_img_used  = 0u;
        g_img_count = 0u;   /* 索引整扇写 0 后立即归零，避免 UI/脚本读到旧快照 */
        return 0;
    }
    return 3;
}

static uint32_t idx_used_in(const uint8_t *base);   /* 定义在下面（导入路径专用） */

/* 已用字节数（= 所有有效条目里 max(off+len)，再向上按 4 KB 对齐）
 *
 * ⚠ 导入路径**不要**用它：它会逐条读 XIP（256 次 AHB 事务），而紧接着就要
 * qspi_write（必须先退出映射）。实测（2026-10-08）导入时走这条路径会让
 * qspi_write 返回 QSPI_ERR_COMM（通信超时），而单独跑 QSPI 分步诊断每步都 OK
 * ⇒ 罪魁就是"退出映射前刚做过大量 XIP 读"。
 * 所以导入改用 idx_used_in() —— 在已经拷到 RAM 的索引副本上算。 */
static uint32_t used_bytes(void)
{
    return idx_used_in(XIP_PTR(IMG_IDX_ADDR));
}

static uint32_t idx_used_in(const uint8_t *base)
{
    uint32_t i, mx = 0;

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = base + i * IMG_ENTRY_BYTES;
        if (img_entry_ok(e))
        {
            uint32_t end = rd32(e + 4u) + rd32(e + 8u);
            if (end > mx) { mx = end; }
        }
    }
    return (mx + (IMG_BLK - 1u)) & ~(IMG_BLK - 1u);
}

/* 在索引副本上找一块放得下 need 字节的空洞，返回它相对**数据区起点**的偏移；
 * 0xFFFFFFFF = 放不下（图库真的满了）。
 *
 * ⚠ 为什么必须有它（2026-10-11 板上实测暴露）：
 *   原来的分配是"永远追加在 used = max(off+len) 之后" ⇒ **删掉中间某张不会回收
 *   空间**，只有删掉最靠后那张才会。于是"相册有删除按钮，却腾不出空间"。
 *   实测图库 31 张占满 2 MB 之后，连一张合法的 224×152 BMP 都导不进去
 *   （g_img_rc=8 RC_NO_SPACE、g_img_step=5 STEP_ALLOC）—— 收文件那一侧完全正常，
 *   是被图库空间卡死的。
 *   有了它，删除任意一张腾出的空洞都能被后续导入复用。
 *
 * 判据与历史行为保持一致：**每条目的起点都对齐到 IMG_BLK**（旧代码用
 *   align_up(max end) 当下一条的起点），所以空洞的可用起点也按块向上对齐；
 *   且新条目必须**整段**落在下一条有效条目之前（跨过去就会覆盖别人的数据）。
 *
 * 为什么不用"排序 + 临时数组"：候选表最坏 256 条，用"每轮找起点最小的下一条"
 *   的 O(n²) 扫描即可（n=256 ⇒ 至多约 6.5 万次整数比较），省掉 2 KB 栈。
 * ⚠ 跳过 len==0 的条目：否则 cur 不前进，循环会卡死。
 */
static uint32_t idx_alloc_in(const uint8_t *base, uint32_t need)
{
    uint32_t cur = 0u;

    for (;;)
    {
        uint32_t i, bs = 0xFFFFFFFFu, be = 0u, start, len;

        /* 找"起点 >= cur"里起点最小的那一条 */
        for (i = 0u; i < IMG_MAX_SLOTS; i++)
        {
            const uint8_t *e = base + i * IMG_ENTRY_BYTES;
            if (img_entry_ok(e))
            {
                uint32_t s = rd32(e + 4u);
                len = rd32(e + 8u);
                if (len != 0u && s >= cur && s < bs) { bs = s; be = s + len; }
            }
        }

        start = (cur + (IMG_BLK - 1u)) & ~(IMG_BLK - 1u);

        if (bs == 0xFFFFFFFFu)
        {
            /* 后面没有条目了：追加在末尾（与旧行为逐字相同）*/
            return ((start + need) <= IMG_DATA_SIZE) ? start : 0xFFFFFFFFu;
        }
        /* ⚠ bs >= start 恒成立：条目的起点都是块对齐的，align_up(cur) 不会越过它 */
        if ((bs - start) >= need) { return start; }
        cur = be;
    }
}

/* ===========================================================================
 * XIP 冲突探针（g_img_test = 2）
 *
 * 要回答的问题：**退出 memory-mapped 之后，读 0x9000_0000 会发生什么**。
 * 这决定导入期间必须采取什么隔离措施（现在是"主循环跳过渲染+触摸"）。
 *
 * ⚠⚠ 2026-10-08 实测结论（推翻了最初的乐观判断）：
 *   退出映射后**单次**读 XIP 确实不会挂（返回锁存值），于是第一版探针得出"没事"；
 *   但随后在 indirect 模式下**连续读上百次**（扫描索引）就必挂：
 *     HardFault / CFSR=0x8200 / BFAR=0x90010000。
 *   ⇒ **探针的"没挂"是假阴性**。真正可靠的结论是：
 *     "退出映射后任何 XIP 读都不可信，且可能触发总线故障"，
 *     所以规矩是"写完立刻 enter_mmap"，而不是"反正读一下也没事"。
 *
 * 安全措施：
 *   · 探针期间 g_img_busy=1 ⇒ 主循环不渲染，不会有第二条路径同时读 XIP；
 *   · 退出前把 g_img_xip_exited 预置成 0xDEADDEAD。若读操作直接把内核打挂，
 *     这个标记就留在那里，配合 g_img_xip_fault 能判断"是挂在读上"；
 *   · 探针结束（含异常路径判断后）必须 enter_mmap，由 img_store_poll 末尾兜底。
 * =========================================================================== */

/* ★探针读哪个地址：必须是**已知非 0** 的位置，否则三个值都是 0、
 * 什么也测不出来（第一版读字模区首 0x000000 就踩了这个坑：那里正好是 0，
 * 三个采样值全是 0x00000000，看起来"没问题"其实是**假阴性**）。
 * IME 词典区首（偏移 0x300000）实测 = 0x504D4959（"YMIM"），是运行时真会读的
 * 区域之一 —— 拿它当探针，测的正是我们要保护的那种访问。 */
#define XIP_PROBE_OFF  0x00300000u

static void run_xip_probe(void)
{
    volatile uint32_t v;
    uint32_t          faults_before = g_fault.count;

    g_img_xip_inmap    = 0;
    g_img_xip_exited   = 0xDEADDEADu;
    g_img_xip_restored = 0;
    g_img_xip_fault    = 0;

    /* ① 正常映射中读一次（基准） */
    v = *(volatile uint32_t *)XIP_PTR(XIP_PROBE_OFF);
    g_img_xip_inmap = v;

    /* ② 退出映射后再读 —— 本探针要测的就是这一步 */
    (void)qspi_exit_mmap();
    v = *(volatile uint32_t *)XIP_PTR(XIP_PROBE_OFF);
    g_img_xip_exited = v;

    /* ③ 恢复映射后再读，验证能回到正常值 */
    (void)qspi_enter_mmap();
    v = *(volatile uint32_t *)XIP_PTR(XIP_PROBE_OFF);
    g_img_xip_restored = v;

    /* 有没有新增故障：比对故障快照的**累计次数**，比看 magic 更可靠
     * （magic 若是开机前就非 0，看它反而分不清是不是这次造成的）。 */
    g_img_xip_fault = (g_fault.count != faults_before) ? 1u : 0u;
}

/* ===========================================================================
 * BMP → RGB565 → W25Q128
 * =========================================================================== */

/* 24bpp：BGR 字节序；16bpp（BI_RGB）：RGB555，小端 u16 */
static uint16_t px_to_565(const uint8_t *p, uint32_t bpp)
{
    uint32_t r, g, b;

    if (bpp == 24u)
    {
        b = p[0]; g = p[1]; r = p[2];
        return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    /* 16bpp = RGB555：5 位扩到 565 的 6 位绿，用位复制 g<<1 | g>>4 更准 */
    {
        uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        r = (v >> 10) & 0x1Fu;
        g = (v >> 5) & 0x1Fu;
        b = v & 0x1Fu;
        return (uint16_t)((r << 11) | (((g << 1) | (g >> 4)) << 5) | b);
    }
}

/* ===========================================================================
 * 导入去重（2026-10-18）
 *
 * 【为什么需要】图库以前**完全不查重**：同一张卡上图片每导入一次就新增一条索引 +
 *   一份数据。于是任何"重复触发"都会让相册里的图片越攒越多 —— 重复点同一张卡片、
 *   蓝牙重传同一文件、验收脚本重跑，用户看到的表现都是"又冒出一张图"，而内容其实一样。
 *
 * 【判据】① 宽、高、字节数全相同（不同图同尺寸很常见，单靠它不够）；
 *         ② 数据区 **5 段各 32 B 逐字节相同**（0、1/4、1/2、3/4、末段）。
 *   同尺寸的两张不同照片要在 5 个采样点全部撞上，实际上只有纯色/空白图可能，
 *   而那类图在相册里本来也无法区分。
 *
 * 【调用时机】像素数据已写完、索引条目已写好之后。命中即**撤销本次新增**
 *   （img_store_delete 只清 VALID 位，数据区空洞由下一次导入复用）。
 *   ⚠ 必须在内存映射模式下调用（这里用 XIP_PTR 直接读数据区）。
 *
 * @return 1 = 与已有条目重复；0 = 不重复
 * =========================================================================== */
static int find_duplicate_of(uint32_t slot, uint32_t off, uint32_t len,
                             uint32_t w, uint32_t h)
{
    static const uint8_t frac[5] = {0u, 1u, 2u, 3u, 4u};   /* 0、1/4、1/2、3/4、末段 */
    const uint8_t *src;
    uint32_t step;
    uint32_t i;

    if (len < 32u) { return 0; }        /* 太短：不采样（也没有可比的意义）*/
    src  = (const uint8_t *)XIP_PTR(IMG_DATA_ADDR + off);
    step = len / 4u;

    for (i = 0u; i < IMG_MAX_SLOTS; i++)
    {
        const uint8_t *e = XIP_PTR(IMG_IDX_ADDR + i * IMG_ENTRY_BYTES);
        const uint8_t *dst;
        uint32_t o2, l2, k;
        int      same = 1;

        if (i == slot) { continue; }
        if (!img_entry_ok(e)) { continue; }
        if ((uint32_t)rd16(e + 12u) != w || (uint32_t)rd16(e + 14u) != h) { continue; }
        l2 = rd32(e + 8u);
        if (l2 != len) { continue; }
        o2  = rd32(e + 4u);
        dst = (const uint8_t *)XIP_PTR(IMG_DATA_ADDR + o2);

        for (k = 0u; k < 5u; ++k)
        {
            uint32_t at = (k == 4u) ? (len - 32u) : (frac[k] * step);
            uint32_t m;

            if (at + 32u > len) { at = len - 32u; }
            for (m = 0u; m < 32u; ++m)
            {
                if (src[at + m] != dst[at + m]) { same = 0; break; }
            }
            if (same == 0) { break; }
        }
        if (same != 0) { return 1; }
    }
    return 0;
}

/* ---- BMP 导入状态机（P1-1，2026-12-16）----
 * 原 import_bmp() 是"一次跑完整张图"：循环里每块 qspi_write 4 KB（擦扇区 ~45 ms），
 * 一张 320×240 要 2~3 秒，主循环、触摸、渲染全被憋住。
 * 拆成 bmp_begin() + 每拍一次 bmp_step()（一次只写一块）+ bmp_finish()：
 *   · 局部变量搬进 s_is，文件句柄保持打开（s_fil）；
 *   · 每拍写 QSPI 前显式 qspi_exit_mmap() + 探测读（沿用老规避开"退映射前大量 XIP
 *     读导致 qspi_write 超时"的坑），返回前一律 qspi_enter_mmap()。 */

#define IMG_RUNNING   0xFFFFFFFEu   /* 状态机"进行中"返回值（真 RC 都是 0..17）*/
#define IMG_CYC_PER_MS 400000u      /* g_dwt_hz = 400 MHz（main.c 固定）*/

typedef struct
{
    uint32_t state;        /* 0=空闲 1=BMP 运行 2=JPEG 运行 */
    uint32_t start_cyc;    /* 本次触发起点（算 g_img_cyc）*/
    uint32_t slices;       /* 本次用了几拍 */
    /* ---- BMP 上下文 ---- */
    uint32_t offbits;
    uint32_t src_w, src_h, bpp, scale;
    uint32_t src_row_bytes, row_bytes;
    uint32_t out_w, out_h, out_len;
    uint32_t slot, slot_off, nblk;
    uint32_t k;            /* 下一块序号（按处理顺序 0..nblk-1）*/
    uint32_t wr_stage;     /* P1-C：1 = 当前块扇区已擦除，下一拍只做页编程 */
    uint32_t blk_first;
    int      bdir;
    int      topdown;
    FSIZE_t  cur;
    int      seeked;
} ImgSlice_t;

/* 状态机上下文放普通 .bss（启动清零）——⚠ 不能放 .bss_img（NOLOAD，启动不清零）：
 * 暖复位时若上次导入被中途复位，残留的 state 会让开机第一拍就去写 QSPI。 */
static ImgSlice_t s_is;

static uint32_t bmp_begin(void)
{
    uint8_t hdr[54];
    UINT    br = 0;
    FRESULT fr;
    uint32_t offbits, src_w, src_h, bpp, compress;
    uint32_t src_row_bytes, out_w, out_h, out_len, row_bytes;
    uint32_t slot, slot_off, nblk, used, scale;
    int      topdown;

    g_img_step = STEP_MOUNT;
    if (fatfs_ensure_mounted() != 0) { return RC_FS_MOUNT; }

    g_img_step = STEP_OPEN;
    g_img_path[IMG_PATH_MAX - 1u] = '\0';
    fr = f_open(&s_fil, g_img_path, FA_READ);
    g_img_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { return RC_OPEN; }

    g_img_step = STEP_HDR;
    fr = f_read(&s_fil, hdr, sizeof(hdr), &br);
    g_img_fs_rc = (uint32_t)fr;
    if ((fr != FR_OK) || (br != sizeof(hdr)))
    {
        (void)f_close(&s_fil);
        return RC_READ_HDR;
    }

    g_img_step = STEP_PARSE;
    if (!((hdr[0] == 'B') && (hdr[1] == 'M'))) { (void)f_close(&s_fil); return RC_NOT_BMP; }
    offbits  = rd32(hdr + 10u);
    src_w    = rd32(hdr + 18u);
    {
        int32_t hh = (int32_t)rd32(hdr + 22u);
        topdown = (hh < 0) ? 1 : 0;
        src_h   = (hh < 0) ? (uint32_t)(-hh) : (uint32_t)hh;
    }
    bpp      = rd16(hdr + 28u);
    compress = rd32(hdr + 30u);

    g_img_src_w = src_w;
    g_img_src_h = src_h;
    g_img_bpp   = bpp;

    scale = g_img_scale;
    if (!((scale == 1u) || (scale == 2u) || (scale == 4u))) { scale = 1u; }
    if ((src_w == 0u) || (src_h == 0u)) { (void)f_close(&s_fil); return RC_PARAM; }
    if (compress != 0u) { (void)f_close(&s_fil); return RC_COMPRESS; }
    if (!((bpp == 24u) || (bpp == 16u))) { (void)f_close(&s_fil); return RC_BPP; }

    src_row_bytes = ((src_w * (bpp / 8u)) + 3u) & ~3u;
    if (src_row_bytes > LINE_MAX) { (void)f_close(&s_fil); return RC_TOO_WIDE; }

    out_w = src_w / scale;
    out_h = src_h / scale;
    if ((out_w == 0u) || (out_h == 0u)) { (void)f_close(&s_fil); return RC_PARAM; }
    row_bytes = out_w * 2u;
    out_len   = row_bytes * out_h;
    nblk      = (out_len + (IMG_BLK - 1u)) / IMG_BLK;

    g_img_out_w     = out_w;
    g_img_out_h     = out_h;
    g_img_out_bytes = out_len;

    /* 分配槽位：整段索引拷进 s_blk 在 RAM 上扫（避免退出映射前大量 XIP 读） */
    g_img_step = STEP_ALLOC;
    memcpy(s_blk, (const void *)XIP_PTR(IMG_IDX_ADDR), IMG_BLK);
    __DSB();
    __ISB();
    used = idx_alloc_in(s_blk, out_len);
    if (used == 0xFFFFFFFFu) { (void)f_close(&s_fil); return RC_NO_SPACE; }

    for (slot = 0u; slot < IMG_MAX_SLOTS; slot++)
    {
        const uint8_t *e = s_blk + slot * IMG_ENTRY_BYTES;
        if (!img_entry_ok(e))
        {
            break;
        }
    }
    if (slot >= IMG_MAX_SLOTS) { (void)f_close(&s_fil); return RC_NO_SLOT; }
    slot_off = used;
    g_img_slot = slot;

    s_is.offbits       = offbits;
    s_is.src_w         = src_w;
    s_is.src_h         = src_h;
    s_is.bpp           = bpp;
    s_is.scale         = scale;
    s_is.src_row_bytes = src_row_bytes;
    s_is.row_bytes     = row_bytes;
    s_is.out_w         = out_w;
    s_is.out_h         = out_h;
    s_is.out_len       = out_len;
    s_is.slot          = slot;
    s_is.slot_off      = slot_off;
    s_is.nblk          = nblk;
    s_is.k             = 0u;
    s_is.topdown       = topdown;
    s_is.blk_first     = topdown ? 0u : (nblk - 1u);
    s_is.bdir          = topdown ? 1 : -1;
    s_is.cur           = 0;
    s_is.seeked        = 0;
    return IMG_RUNNING;
}

static uint32_t bmp_finish(void);

static uint32_t bmp_step(void)
{
    uint32_t k = s_is.k;
    uint32_t blk, bstart, bend, r0, r1, nrows, ri, i;
    int      q;
    FSIZE_t  cur = s_is.cur;
    int      seeked = s_is.seeked;

    if (k >= s_is.nblk) { return bmp_finish(); }

    g_img_step = STEP_IMPORT;

    /* ---- P1-C 分段写第二拍：扇区已在上一拍擦好，这一拍只做 16 页编程（~8 ms）----
     * 不在这里叠加擦除（~48 ms）：单拍峰值从"擦+写 ~56 ms"拆成两个独立切片，
     * 给音频环 84 ms 余量留出擦除抖动空间。s_blk 内容保持当前块不变。 */
    if (s_is.wr_stage == 1u)
    {
        q = qspi_write_prog();
        g_img_qspi_rc = (uint32_t)q;
        if (q != QSPI_OK)
        {
            g_img_qdiag[0] = k;
            g_img_qdiag[1] = (uint32_t)q;
            g_img_qdiag[2] = IMG_DATA_ADDR + s_is.slot_off;
            (void)qspi_enter_mmap();
            (void)f_close(&s_fil);
            return RC_QSPI;
        }
        s_is.wr_stage = 0u;
        g_img_qdiag[0] = k + 1u;
        s_is.k = k + 1u;
        (void)qspi_enter_mmap();
        return IMG_RUNNING;
    }

    /* 显式退映射 + 探测读：老实现踩过"刚做过大量 XIP 读就直接让 qspi_write
     * 内部退映射 ⇒ 命令超时"，这里每拍都按同样安全序列来。 */
    q = qspi_exit_mmap();
    g_img_qdiag[3] = (uint32_t)q;
    if (q == QSPI_OK) { q = qspi_read(s_line, IMG_DATA_ADDR + s_is.slot_off, 256u); }
    g_img_qdiag[4] = (uint32_t)q;

    blk    = s_is.blk_first + (uint32_t)((int)k * s_is.bdir);
    bstart = blk * IMG_BLK;
    bend   = bstart + IMG_BLK;
    if (bend > s_is.out_len) { bend = s_is.out_len; }
    r0    = bstart / s_is.row_bytes;
    r1    = (bend - 1u) / s_is.row_bytes;
    nrows = r1 - r0 + 1u;

    for (ri = 0u; ri < nrows; ri++)
    {
        uint32_t r        = s_is.topdown ? (r0 + ri) : (r1 - ri);
        uint32_t rowbyte0 = r * s_is.row_bytes;
        uint32_t lo       = (bstart > rowbyte0) ? bstart : rowbyte0;
        uint32_t hi       = (bend < (rowbyte0 + s_is.row_bytes))
                            ? bend : (rowbyte0 + s_is.row_bytes);
        uint32_t c0       = (lo - rowbyte0) / 2u;
        uint32_t nc       = (hi - lo) / 2u;
        uint32_t src_row  = s_is.topdown ? (r * s_is.scale)
                                         : ((s_is.src_h - 1u) - r * s_is.scale);
        FSIZE_t  want     = (FSIZE_t)s_is.offbits +
                            (FSIZE_t)src_row * (FSIZE_t)s_is.src_row_bytes;
        UINT    br = 0;
        FRESULT fr;

        if ((!seeked) || (want != cur))
        {
            fr = f_lseek(&s_fil, want);
            g_img_fs_rc = (uint32_t)fr;
            if (fr != FR_OK)
            {
                (void)f_close(&s_fil);
                (void)qspi_enter_mmap();
                return RC_READ_ROW;
            }
            seeked = 1;
        }
        fr = f_read(&s_fil, s_line, s_is.src_row_bytes, &br);
        g_img_fs_rc = (uint32_t)fr;
        if ((fr != FR_OK) || (br != s_is.src_row_bytes))
        {
            (void)f_close(&s_fil);
            (void)qspi_enter_mmap();
            return RC_READ_ROW;
        }
        cur = want + (FSIZE_t)s_is.src_row_bytes;

        for (i = 0u; i < nc; i++)
        {
            uint32_t   x  = c0 + i;
            uint32_t   sx = x * s_is.scale;
            uint16_t   v;
            uint8_t   *d  = &s_blk[(lo - bstart) + (i * 2u)];

            if (s_is.bpp == 24u) { v = px_to_565(&s_line[sx * 3u], 24u); }
            else                 { v = px_to_565(&s_line[sx * 2u], 16u); }
            d[0] = (uint8_t)(v & 0xFFu);
            d[1] = (uint8_t)((v >> 8) & 0xFFu);
        }
    }
    s_is.cur    = cur;
    s_is.seeked = seeked;

    q = qspi_write_begin(s_blk, IMG_DATA_ADDR + s_is.slot_off + bstart, bend - bstart);
    g_img_qspi_rc = (uint32_t)q;
    if (q < 0)
    {
        g_img_qdiag[0] = k;
        g_img_qdiag[1] = (uint32_t)q;
        g_img_qdiag[2] = IMG_DATA_ADDR + s_is.slot_off + bstart;
        (void)qspi_enter_mmap();
        (void)f_close(&s_fil);
        return RC_QSPI;
    }
    if (q == 1)
    {
        /* 已擦除：本拍到此为止（页编程下一拍），k 暂不前进 */
        s_is.wr_stage = 1u;
        (void)qspi_enter_mmap();
        return IMG_RUNNING;
    }
    /* q==0：扇区内容本来就相同，无需擦写 */
    g_img_qdiag[0] = k + 1u;
    s_is.k = k + 1u;
    (void)qspi_enter_mmap();
    return IMG_RUNNING;
}

static uint32_t bmp_finish(void)
{
    uint8_t e[IMG_ENTRY_BYTES];
    int q;

    (void)f_close(&s_fil);

    g_img_step = STEP_INDEX;

    /* P1-C：先去重再写索引。原先是"先写索引→发现重复→再写 0 删除"：
     * 两次 qspi_write 各含一次扇区擦除（~48 ms×2 ≈ 98 ms）落在同一拍里，
     * 超过音频环余量；实测重复导入单拍 97~98 ms。重复时本就不该写索引，
     * 未写索引 ⇒ 槽位仍为空、数据区那块成为无引用空洞（与删除后的状态一致）。 */
    if (find_duplicate_of(s_is.slot, s_is.slot_off, s_is.out_len,
                          s_is.out_w, s_is.out_h) != 0)
    {
        g_img_dup_skip++;
        g_img_used = used_bytes();
        g_img_slot = s_is.slot;
        return RC_DUP;
    }

    (void)qspi_exit_mmap();
    (void)qspi_read(s_line, IMG_DATA_ADDR + s_is.slot_off, 256u);

    img_entry_encode(e, s_is.slot_off, s_is.out_len, s_is.out_w, s_is.out_h);

    q = qspi_write(e, IMG_IDX_ADDR + s_is.slot * IMG_ENTRY_BYTES, IMG_ENTRY_BYTES);
    g_img_qspi_rc = (uint32_t)q;
    if (q != QSPI_OK) { (void)qspi_enter_mmap(); return RC_QSPI; }

    (void)qspi_enter_mmap();
    g_img_used = used_bytes();
    return 0u;
}

/* ===========================================================================
 * JPEG 硬解码导入（2026-10-09）—— "没有整帧内存"怎么做
 *
 * 【问题】相册面板 284×230 的 RGB565 全帧 = 130 640 B，而把整帧留在 RAM 里
 *   既不经济也不安全（还要留余量给别的分配）。
 *
 * 【解法：分块解码 + 边转边写】
 *   H743 自带 JPEG 编解码器，输出是**按 MCU 行**增量吐出的：
 *     4:2:0 → 一块 = 宽×16 行，YUV 共 24×宽 字节（厂商「实验30」实测公式）
 *     4:2:2 → 一块 = 宽×8 行，16×宽 字节
 *     4:4:4 → 一块 = 宽×8 行，24×宽 字节
 *   于是：一块 YUV 到手 → 立刻转 RGB565 → 攒进 4 KB 块 → 满了就写 W25Q128
 *   → 最后从 XIP 显示（零 RAM）。
 *   峰值 RAM ≈ 输入 4 KB + YUV 块 7.7 KB ≈ 12 KB，而不是 130 KB。
 *
 * 【为什么不用 MDMA / DMA2D】
 *   解码走 polling（HAL_JPEG_Decode），YCbCr→RGB565 由 CPU 做：65 k 像素
 *   约几毫秒，比再引 MDMA + DMA2D 两个外设（还要开中断槽位）划算得多。
 *
 * 【尺寸硬限制 —— 这也是"没有内存"的另一半答案】
 *   硬件**没有缩放**（JPEG CONFR0~7 无 SCALE 位，DMA2D 也不能缩放），
 *   降采样只能 CPU 做。⇒ 超过上限的图**直接拒绝**，不去换内存布局迁就它。
 *   真要显示大图，正确做法是在 PC 侧预缩到相册尺寸再放进卡里。
 * =========================================================================== */

#define JPEG_IN_BUF    4096u
#define JPEG_MAX_W     320u                  /* 宽度上限（相册面板 284 宽） */
#define JPEG_MAX_H     320u                  /* 高度上限：防止超大图占满 2 MB 图片区 */
#define JPEG_YUV_MAX   (24u * JPEG_MAX_W)    /* 一块 YUV 上限：24×宽（4:2:0/4:4:4） */
#define JPEG_TIMEOUT   3000u                 /* HAL_JPEG_Decode 的超时（ms） */

#define JPEG_SUB_444   0u
#define JPEG_SUB_420   1u
#define JPEG_SUB_422   2u

/* 路径是否以 .jpg / .jpeg 结尾（大小写不敏感）。
 * 放在这里而不是复用 ext_match：后者定义在文件更后面，而 poll 要用它。 */
static int path_is_jpeg(const char* p)
{
    int n = (int)strlen(p);
    int i;
    const char* tail;

    if (n < 4) { return 0; }
    tail = p + (n - 4);
    if (!((tail[0] == '.') && (tail[1] == 'j' || tail[1] == 'J'))) { return 0; }
    /* ".jpg" */
    if ((tail[2] == 'p' || tail[2] == 'P') && (tail[3] == 'g' || tail[3] == 'G')) { return 1; }
    /* ".jpeg"（末 5 字符） */
    if (n >= 5)
    {
        const char* t5 = p + (n - 5);
        if ((t5[0] == '.') && (t5[1] == 'j' || t5[1] == 'J') &&
            (t5[2] == 'p' || t5[2] == 'P') && (t5[3] == 'e' || t5[3] == 'E') &&
            (t5[4] == 'g' || t5[4] == 'G'))
        {
            return 1;
        }
    }
    (void)i;
    return 0;
}

/* 按**文件内容**的魔数判断是真 JPEG 还是 BMP。
 * 返回  1 = JPEG；0 = BMP；-1 = 读不出来/认不出（调用方应回退到看扩展名）。
 *
 * ⚠ 为什么不再只看扩展名（2026-10-10 实测：蓝牙收到的图进不了相册）：
 *   蓝牙那条路上，手机用通用串口助手发的是**裸字节流**，没有本工程的
 *   `YMFILE,<名>,<大小>` 头 ⇒ 对端把名字强制成 `btrecv.bin`，原始的
 *   `.jpg` / `.bmp` 后缀**全丢了**。只看扩展名的话，`.bin` 一律走 import_bmp，
 *   里面装的 JPEG 就被 import_bmp 用"不是 BM 签名"拒掉（RC_NOT_BMP）。
 *   ⇒ 改成按内容判：JPEG 的 SOI 是 FF D8，BMP 是 'BM'。
 *
 * ⚠ 必须用**独立的 FIL**：import_bmp / import_jpeg 自己要用全局 s_fil，
 *   这里若也用 s_fil 会把它们的文件句柄冲掉（本函数在它们**之前**调用）。
 *
 * ⚠ 只在这里读 2 字节然后立刻关掉，不持有句柄、不改动 g_img_step ——
 *   真正的导入随后由 import_bmp/import_jpeg 各自重新打开。
 */
/* 诊断：最近一次嗅探读到的文件头（前 4 字节，大端）与实际读到的字节数。
 * 为什么需要：手机走裸流发来的文件一律被命名成 btrecv.bin（原始后缀在对端就丢了），
 * 一旦嗅探没认出格式就会回退到"看扩展名"⇒ 当成 BMP ⇒ 报 RC_NOT_BMP(4)。
 * 只看返回码无法知道文件**到底是什么**，把头字节打出来才能一眼看出
 * （是 PNG / 有垃圾前缀 / 还是被截断）。 */
__attribute__((used)) volatile uint32_t g_sniff_magic;
__attribute__((used)) volatile uint32_t g_sniff_bytes;

static int sniff_image_kind(const char* p)
{
    FIL     f;
    UINT    br = 0;
    FRESULT fr;
    uint8_t sig[8];

    if (p == NULL || p[0] == 0) { return -1; }
    if (fatfs_ensure_mounted() != 0) { return -1; }

    fr = f_open(&f, p, FA_READ);
    if (fr != FR_OK) { return -1; }

    /* 读 8 字节而不是 2：多读几个只为诊断（看清前缀/容器头），判定仍只用前 2 个。 */
    fr = f_read(&f, sig, sizeof(sig), &br);
    (void)f_close(&f);

    g_sniff_bytes = (uint32_t)br;
    if (br >= 4u) {
        g_sniff_magic = ((uint32_t)sig[0] << 24) | ((uint32_t)sig[1] << 16) |
                        ((uint32_t)sig[2] << 8)  |  (uint32_t)sig[3];
    } else {
        g_sniff_magic = 0u;
    }

    if ((fr != FR_OK) || (br < 2u)) { return -1; }

    if ((sig[0] == 0xFFu) && (sig[1] == 0xD8u)) { return 1; }   /* JPEG SOI  */
    if ((sig[0] == 'B')  && (sig[1] == 'M'))    { return 0; }   /* BMP 'BM'  */
    return -1;                                                  /* 其它：交给扩展名兜底 */
}

__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_jin[JPEG_IN_BUF];           /* 输入：从卡顺序读进来的 JPEG 字节流 */
__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_jyuv[JPEG_YUV_MAX];         /* 输出：硬件吐出的一块 YUV */

typedef struct
{
    FIL      f;
    int      file_open;
    int      eof;          /* 文件已读完 */
    uint32_t w, h;
    uint32_t sub;          /* JPEG_SUB_* */
    uint32_t blk_h;        /* 一块的行数（420 = 16，422/444 = 8） */
    uint32_t mcu_w;        /* 一个 MCU 的像素宽（420/422 = 16，444 = 8） */
    uint32_t per_mcu;      /* 一个 MCU 的字节数（420 = 384，422 = 256，444 = 192） */
    uint32_t yuv_size;
    uint32_t slot;         /* 槽位号 */
    uint32_t slot_off;     /* W25 数据区偏移（相对 IMG_DATA_ADDR） */
    uint32_t out_len;      /* 输出字节数 = w*h*2 */
    uint32_t written;      /* 已写入 W25 的字节数 */
    volatile uint32_t row; /* 已输出到第几行（0-based；ISR 回调读它做首块诊断）*/
    uint32_t blk_n;        /* s_blk 里攒的字节数（复用 BMP 导入那块 4 KB） */
    int      qspi_err;
    /* ---- 分片状态（P1-1）---- */
    uint32_t inited;       /* 1 = JPEG 句柄与中断已启用 */
    volatile uint32_t paused_in;    /* 1 = 输入被暂停，等主循环补数据 */
    volatile uint32_t paused_out;   /* 1 = 输出块就绪，等主循环消费 s_jyuv */
    uint32_t yrow;         /* 当前 s_jyuv 块内已处理到第几行 */
    uint32_t final_stage;  /* 收尾阶段（0 = 还没收尾准备）*/
    /* ---- P1-C 分段写（2026-12-18）----
     * 一块 4 KB 输出拆成两拍：wr_stage=1 表示"扇区已擦除、待页编程"，
     * 下一拍只做页编程并把 written += wr_len、blk_n 归零（再补上跨块行余量 rem_n）。
     * 目的：单拍不同时承担 48 ms 擦除 + 8 ms 页编程，给音频环 84 ms 余量留擦除抖动空间。 */
    uint32_t wr_stage;
    uint32_t wr_len;
    uint32_t rem_n;        /* 行尾跨块暂存在 s_jrem 的字节数（≤ w*2）*/
    uint32_t t_start;      /* 解码起点（超时判据，DWT）*/
    uint32_t hs_dec;       /* HAL_JPEG_Init / Decode_IT 返回值留证 */
} JpegCtx;

static JpegCtx s_j;

/* 一行 RGB565 跨过 4 KB 块边界时，余下字节暂存这里，等下一页编程完后补回 s_blk。 */
__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_jrem[2u * JPEG_MAX_W];

volatile uint32_t g_jpeg_diag[8] = {0, 0, 0, 0, 0, 0, 0, 0};
volatile uint32_t g_jpeg_swap    = 0;
volatile uint32_t g_jpeg_dbg     = 0;

/* 中断路径追踪（2026-10-09）—— 一次烧录 3.5 分钟，所以一次把该看的都记下来：
 * [0] 进 JPEG_IRQHandler 的次数      [1] GetDataCallback 次数
 * [2] DataReadyCallback 次数         [3] ISR 里见到的 SR 位（累积）
 * [4] 等待循环里见到的 SR 位（累积）  [5] hjpeg.State
 * [6] hjpeg.ErrorCode                [7] Init 返回 | (Decode_IT 返回 << 8) */
volatile uint32_t g_jpeg_trace[8] = {0, 0, 0, 0, 0, 0, 0, 0};

/* ⚠ g_jpeg_dbg=1 时的**首块 YUV 快照**：色度平面的排列只能靠板上实测的
 * 原始字节来定（猜一次错一次，一次烧录 3.5 分钟）。脚本用 nm 找符号地址后
 * 直接整块读走，与主机侧的 YCbCr 参考对账。产品路径不碰它。 */
__attribute__((section(".bss_img"), aligned(32)))
static uint8_t s_jyuv_snap[JPEG_YUV_MAX];

/* JPEG 句柄与完成标志必须是**文件级**：ISR 要用句柄、回调要置标志。
 * ⚠ 为什么要走中断：HAL_JPEG_Decode(polling) 实测**超时**（g_img_qdiag[5]=3）且
 *   输出缓冲拿不到数据 —— H7 的 JPEG 输出 FIFO 要靠中断（或 MDMA）搬运，
 *   CPU 轮询等标志等不到。厂商「实验30」也是 MDMA 双缓冲 + 中断的路子。 */
static JPEG_HandleTypeDef s_hjpeg;
static volatile int       s_jpeg_done = 0;   /* 1 = 完成，-1 = 出错，0 = 进行中 */

/* JPEG 中断入口：定义在本文件（与 SDMMC1_IRQHandler 定义在 sd_card.c 同一套路，
 * 槽位见 src/startup_gcc.s —— IRQ121）。 */
void JPEG_IRQHandler(void)
{
    g_jpeg_trace[0]++;                 /* 进 ISR 的次数 */
    g_jpeg_trace[3] |= JPEG->SR;       /* ISR 里见到的状态位（累积） */
    HAL_JPEG_IRQHandler(&s_hjpeg);
}

void HAL_JPEG_DecodeCpltCallback(JPEG_HandleTypeDef* hjpeg)
{
    (void)hjpeg;
    s_jpeg_done = 1;
}

void HAL_JPEG_ErrorCallback(JPEG_HandleTypeDef* hjpeg)
{
    (void)hjpeg;
    s_jpeg_done = -1;
}

/* ---- YCbCr → RGB565（BT.601，整数定点）---- */
static uint16_t jpeg_yuv_px(int y, int cb, int cr)
{
    int c = cb - 128;
    int d = cr - 128;
    int r = y + ((d * 1436) >> 10);            /* 1.402   */
    int g = y - ((c * 352 + d * 731) >> 10);   /* 0.344 / 0.714 */
    int b = y + ((c * 1814) >> 10);            /* 1.772   */

    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;

    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

/* 记录一次 QSPI 分段写失败并返回 -1（调用方转 jpeg_fail(RC_QSPI)）。 */
static int jpeg_qspi_err(int q, uint32_t addr)
{
    s_j.qspi_err   = q;
    g_img_qspi_rc  = (uint32_t)q;
    g_img_qdiag[1] = (uint32_t)q;
    g_img_qdiag[2] = addr;
    return -1;
}

/* s_j.slot_off 按 4 KB 对齐；written 每次 +4 KB（整块）或收尾尾块 / 跨块余量，
 * 故每次写入都不跨扇区（qspi_write_begin 也有跨扇区参数检查兜底）。 */
static int jpeg_write_begin(uint32_t n)
{
    uint32_t addr = IMG_DATA_ADDR + s_j.slot_off + s_j.written;
    int q;

    /* 沿用旧 jpeg_flush 的安全序列：显式退映射 + 探测读再发间接写（老坑：大量
     * XIP 读后直接写会命令超时；虽然分段后每拍先退映射，但探测读成本仅 ~1 ms）。 */
    (void)qspi_exit_mmap();
    (void)qspi_read(s_line, addr, 256u);

    q = qspi_write_begin(s_blk, addr, n);
    if (q < 0) { return jpeg_qspi_err(q, addr); }
    if (q == 1)
    {
        s_j.wr_stage = 1u;
        s_j.wr_len   = n;
        return 1;
    }
    /* 内容相同：逻辑上等同写完 */
    s_j.written += n;
    s_j.blk_n    = 0u;
    return 0;
}

/* 把 nbytes 追加进 s_blk，攒满 4 KB 就触发一次分段写第一拍（擦除）。
 * 返回：0 = 正常且本行全部装下/内容相同跳过；1 = 已擦除待页编程（本行余下字节
 *       已存入 s_jrem，调用方必须结束本拍）；-1 = QSPI 错误。 */
static int jpeg_emit(const uint8_t* src, uint32_t nbytes)
{
    uint32_t i = 0u;

    while (i < nbytes)
    {
        uint32_t room = IMG_BLK - s_j.blk_n;
        uint32_t n    = nbytes - i;

        if (n > room) { n = room; }
        memcpy(s_blk + s_j.blk_n, src + i, n);
        s_j.blk_n += n;
        i         += n;

        if (s_j.blk_n >= IMG_BLK)
        {
            int r = jpeg_write_begin(IMG_BLK);
            if (r < 0) { return -1; }
            if (r == 1)
            {
                s_j.rem_n = nbytes - i;
                if (s_j.rem_n > 0u) { memcpy(s_jrem, src + i, s_j.rem_n); }
                return 1;
            }
            /* r==0：内容本来就一致，无需擦写，继续装余下字节 */
        }
    }
    return 0;
}

/* ---- 色度上采样 ----
 * 为什么不能直接用最近邻：libjpeg（以及 Pillow 背后的解码器）默认做的是
 * "fancy upsampling"（三角形滤波，权重 3/4 : 1/4）。固件若取最近邻，颜色突变处
 * 会差出 20~40 —— 2026-10-09 实测：整幅平均误差 5.55，但**平坦区平均只有 2.81
 * 且零超差**，超差像素 100% 落在非平坦区 ⇒ 差异完全来自上采样方式。
 * ⇒ 这里照 libjpeg 的权重做，边界夹取到块内（跨 MCU 那一行/列的邻居取不到，
 *   夹取带来的误差只出现在每 16 行/列一次的边界上，肉眼不可见）。
 */
static int chroma_at(const uint8_t* yuv, int base, int cy, int cx)
{
    if (cy < 0) { cy = 0; } else if (cy > 7) { cy = 7; }
    if (cx < 0) { cx = 0; } else if (cx > 7) { cx = 7; }
    return (int)yuv[base + cy * 8 + cx];
}

/* 水平 2:1：偶数像素 (3·近 + 1·左 + 2)/4，奇数像素 (3·近 + 1·右 + 1)/4 */
static int chroma_h(const uint8_t* yuv, int base, int cy, int x)
{
    int i = (x % 16) / 2;
    int a, b;
    if ((x & 1) == 0)
    {
        a = chroma_at(yuv, base, cy, i - 1);
        b = chroma_at(yuv, base, cy, i);
        return (3 * b + a + 2) >> 2;
    }
    a = chroma_at(yuv, base, cy, i);
    b = chroma_at(yuv, base, cy, i + 1);
    return (3 * a + b + 1) >> 2;
}

/* 4:2:0：先水平再垂直，垂直同样用 (3/4,1/4) */
static int chroma_up2(const uint8_t* yuv, int base, int cy, int cx, int r, int x)
{
    int v0 = chroma_h(yuv, base, cy, x);
    (void)cx;
    if ((r & 1) == 0)
    {
        int vm = chroma_h(yuv, base, cy - 1, x);
        return (3 * v0 + vm + 2) >> 2;
    }
    int vp = chroma_h(yuv, base, cy + 1, x);
    return (3 * v0 + vp + 1) >> 2;
}

/* 一块 YUV → 若干行 RGB565 → 流式写 W25。
 *
 * ★ 布局是**按 MCU 交错**的，不是"Y 平面 / Cb 平面 / Cr 平面"三段（2026-10-09
 *   板上实测：32×16 纯红 4:2:0 图，硬件吐出 768 字节 = 2 个 MCU × 384）：
 *     MCU_i = [ Y 4 块 256 B ][ Cb 64 B ][ Cr 64 B ]
 *   Y 的 4 块在 MCU 内按 raster 排：左上、右上、左下、右下。
 *   Cb/Cr 各一个 8×8 块，覆盖整个 MCU（4:2:0 是 16×16 ⇒ 每 2×2 取一个）。
 *   ⇒ 取像素要先定位它落在哪个 MCU，再在 MCU 内定位块。 */
/* 可恢复的"一块 YUV → 若干行 RGB565"：每拍从 s_j.yrow 继续，处理到本块结束、
 * 行结束，或本拍已触发一次扇区擦除（返回 1，待下一拍页编程）为止。
 * 返回：0 = 正常推进；1 = 已擦除待页编程（下一拍先 prog）；-1 = 失败
 * （QSPI 返回码记在 s_j.qspi_err）。几何与色度上采样逻辑不变。 */
static int jpeg_block_rows_slice(const uint8_t* yuv)
{
    uint32_t w     = s_j.w;
    uint32_t rows  = s_j.blk_h;
    uint8_t  line[2u * JPEG_MAX_W];

    /* 第一块：留一份原始字节（g_jpeg_dbg=1）供脚本对账，并记录 MCU 几何。 */
    if ((s_j.row == 0u) && (s_j.yrow == 0u))
    {
        g_jpeg_diag[0] = yuv[0];
        g_jpeg_diag[1] = yuv[s_j.per_mcu - 128u];
        g_jpeg_diag[2] = yuv[s_j.per_mcu - 64u];
        g_jpeg_diag[3] = yuv[1];
        g_jpeg_diag[4] = s_j.yuv_size;
        g_jpeg_diag[5] = s_j.per_mcu;
        g_jpeg_diag[6] = s_j.sub;

        if (g_jpeg_dbg != 0u)
        {
            memcpy(s_jyuv_snap, yuv, s_j.yuv_size);
        }
    }

    while ((s_j.yrow < rows) && (s_j.row < s_j.h))
    {
        uint32_t r = s_j.yrow;
        uint32_t x;

        for (x = 0u; x < w; x++)
        {
            int      yy, cb, cr;
            uint16_t v;
            uint32_t mx   = x / s_j.mcu_w;
            uint32_t base = mx * s_j.per_mcu;
            uint32_t yo, co;

            if (s_j.sub == JPEG_SUB_420)
            {
                uint32_t bx = (x % 16u) / 8u;
                uint32_t by = r / 8u;
                yo = base + (by * 2u + bx) * 64u + (r % 8u) * 8u + (x % 8u);
                co = base + 256u;
            }
            else if (s_j.sub == JPEG_SUB_422)
            {
                uint32_t bx = (x % 16u) / 8u;
                yo = base + bx * 64u + r * 8u + (x % 8u);
                co = base + 128u;
            }
            else
            {
                yo = base + r * 8u + (x % 8u);
                co = base + 64u + r * 8u + (x % 8u);
            }

            yy = yuv[yo];

            if (s_j.sub == JPEG_SUB_420)
            {
                int cx = (int)((x % 16u) / 2u);
                int cy = (int)(r / 2u);
                cb = chroma_up2(yuv, (int)co,      cy, cx, (int)r, (int)x);
                cr = chroma_up2(yuv, (int)co + 64, cy, cx, (int)r, (int)x);
            }
            else if (s_j.sub == JPEG_SUB_422)
            {
                cb = chroma_h(yuv, (int)co,      (int)r, (int)x);
                cr = chroma_h(yuv, (int)co + 64, (int)r, (int)x);
            }
            else
            {
                cb = (int)yuv[co];
                cr = (int)yuv[co + 64u];
            }
            if (g_jpeg_swap != 0u) { int t = cb; cb = cr; cr = t; }

            v = jpeg_yuv_px(yy, cb, cr);
            line[2u * x]      = (uint8_t)(v & 0xFFu);
            line[2u * x + 1u] = (uint8_t)((v >> 8) & 0xFFu);
        }

        {
            int er = jpeg_emit(line, w * 2u);
            if (er < 0) { return -1; }
            s_j.yrow++;
            s_j.row++;
            if (er > 0) { return 1; }   /* 本拍已擦除，页编程留到下一拍 */
        }
    }
    return 0;
}

/* 从卡上读一"份"输入，并保证交给 HAL 的长度是 **4 的倍数且一个字节不丢**。
 *
 * ⚠⚠ 这是本模块最要命的一条坑（2026-10-09 实测定位，花了三版才抓到）：
 *   HAL_JPEG_Decode_IT / HAL_JPEG_ConfigInputBuffer 内部都会做
 *       InDataLength - (InDataLength % 4)
 *   —— 被截掉的 1~3 字节**直接丢弃，不会留到下一次**。
 *   639 字节的 JPEG 被截成 636，丢掉的正好压着 EOI 结束标记 ⇒ 解码器永远
 *   等不到结束：实测 ISR 进了 22 次、GetData 回调 1 次、**DataReady 一次都没有**、
 *   句柄停在 HAL_JPEG_STATE_BUSY_DECODING(4) 直到超时。表现出来就是"画面全灰"
 *   而字节数还恰好对得上（因为那 1024 字节是收尾那次用垃圾数据补出来的）。
 *
 * ⇒ 解法：不足一个字的尾巴**不能丢**。分两种情形：
 *     · 还没读到文件尾（缓冲被读满）⇒ 用 f_lseek 把尾巴退回去，下次读取时
 *       它自然排在最前面，一个字节不丢，也不需要拼接缓冲；
 *     · 已经读到文件尾（尾部凑不满一个字）⇒ **补零凑到 4 的倍数**送进去。
 *       补在 EOI 之后的字节解码器不认，安全。⚠ 这一支不能也去 lseek 回退：
 *       退回去之后下次还是同一个尾巴，永远凑不满一个字 ⇒ 那几个字节就永远
 *       送不进去了（2026-10-09 第二版就是这么又卡住的）。 */
static uint32_t jpeg_read_aligned(void)
{
    UINT    br  = 0u;
    uint32_t rem;
    FRESULT fr;

    fr = f_read(&s_j.f, s_jin, JPEG_IN_BUF, &br);
    g_img_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { br = 0u; }

    rem = ((uint32_t)br) % 4u;
    if (rem != 0u)
    {
        uint32_t need = 4u - rem;
        if (((uint32_t)br + need) <= JPEG_IN_BUF)
        {
            memset(s_jin + br, 0, need);      /* 文件尾：补零凑够一个字 */
            br += need;
        }
        else
        {
            (void)f_lseek(&s_j.f, f_tell(&s_j.f) - (FSIZE_t)rem);
            br -= rem;
        }
    }
    return (uint32_t)br;
}

/* ---- HAL_JPEG 的两个回调（弱定义，本文件实现即覆盖）----
 * ⚠ 它们是**全局符号**：整个固件只能有一份，也只有本模块在用 JPEG。 */

void HAL_JPEG_GetDataCallback(JPEG_HandleTypeDef* hjpeg, uint32_t NbDecodedData)
{
    (void)NbDecodedData;
    g_jpeg_trace[1]++;

    /* 分片后主循环仍在跑：不在 ISR 里做 FatFs 读（会和 UI/蓝牙/文件访问并发，
     * FatFs 不可重入）。暂停输入中断，由 jpeg_step 在主循环上下文补下一块
     * （jpeg_read_aligned）。 */
    s_j.paused_in = 1u;
    (void)HAL_JPEG_Pause(hjpeg, JPEG_PAUSE_RESUME_INPUT);
}

void HAL_JPEG_DataReadyCallback(JPEG_HandleTypeDef* hjpeg, uint8_t* pDataOut,
                                uint32_t OutDataLength)
{
    (void)pDataOut;

    g_img_qdiag[6]++;                                   /* 块计数 */
    g_jpeg_trace[2]++;
    if (s_j.row == 0u) { g_jpeg_diag[7] = OutDataLength; }  /* 首块实际产出 */

    /* 不在 ISR 里转码/写 QSPI（一次扇区擦写 ~45 ms，会卡死中断与主循环）：
     * 暂停输出 FIFO，把 s_jyuv 交给 jpeg_step 在主循环里分片消费。 */
    s_j.paused_out = 1u;
    (void)HAL_JPEG_Pause(hjpeg, JPEG_PAUSE_RESUME_OUTPUT);
}

/* ---- 自己解析 JPEG 头（SOF0/1/2）拿宽高与采样 ----
 * 为什么不靠 HAL_JPEG_GetInfo：那样要等 "InfoReady" 回调，而**输出缓冲的大小
 * 必须在发起解码时就给定**，回调里再配已经晚了。自己扫一遍标记更简单可控。 */
static int jpeg_probe_header(const uint8_t* b, uint32_t n,
                             uint32_t* w, uint32_t* h, uint32_t* sub)
{
    uint32_t i = 2u;                      /* 跳过 SOI（FF D8） */

    while (i + 9u < n)
    {
        uint8_t  m;
        uint32_t len;

        if (b[i] != 0xFFu) { i++; continue; }
        m = b[i + 1u];
        /* 无长度字段的标记 */
        if ((m == 0x01u) || (m == 0xD8u) || ((m >= 0xD0u) && (m <= 0xD7u)))
        {
            i += 2u;
            continue;
        }
        if (i + 3u >= n) { break; }
        len = ((uint32_t)b[i + 2u] << 8) | (uint32_t)b[i + 3u];
        if (len < 2u) { break; }

        if ((m == 0xC0u) || (m == 0xC1u) || (m == 0xC2u))   /* SOF0 / SOF1 / SOF2 */
        {
            uint8_t nf;
            *h   = ((uint32_t)b[i + 5u] << 8) | (uint32_t)b[i + 6u];
            *w   = ((uint32_t)b[i + 7u] << 8) | (uint32_t)b[i + 8u];
            nf   = b[i + 9u];
            if (nf < 3u)
            {
                return -2;                /* 灰度 / 分量数异常：本模块只处理 YCbCr 三分量 */
            }
            if (i + 11u < n)
            {
                uint8_t hv = b[i + 11u];
                uint8_t hh = (uint8_t)(hv >> 4);
                uint8_t vv = (uint8_t)(hv & 0x0Fu);
                if ((hh == 2u) && (vv == 2u))      *sub = JPEG_SUB_420;
                else if ((hh == 2u) && (vv == 1u)) *sub = JPEG_SUB_422;
                else                                *sub = JPEG_SUB_444;
            }
            else
            {
                *sub = JPEG_SUB_444;
            }
            return 0;
        }
        if (m == 0xDAu) { return -1; }    /* 到 SOS 还没见着 SOF */
        i += 2u + len;
    }
    return -1;
}

/* ---- JPEG 导入状态机（P1-1，2026-12-16）----
 * 原 import_jpeg() 在 HAL 中断回调里直接转码并 qspi_write（一次扇区擦写 ~45 ms
 * 发生在 ISR 里！），主循环在等待循环里被打死 1.5 s+。
 * 拆成：
 *   jpeg_begin()   —— 开文件/解头/分配槽位/启动 HAL_JPEG_Decode_IT；
 *   jpeg_step()    —— 每拍只推进一步：补一块输入 / 转一块输出的一部分（最多一次
 *                     QSPI 写）/ 等中断 / 收尾；
 *   jpeg_finalize()—— 校验字节数、写索引、去重。
 * ISR 只置标志 + HAL_JPEG_Pause，不碰 FatFs/QSPI/大计算。 */

static void jpeg_close_file(void)
{
    if (s_j.file_open != 0)
    {
        s_j.file_open = 0;
        (void)f_close(&s_j.f);
    }
}

static uint32_t jpeg_fail(uint32_t rc)
{
    if (s_j.inited != 0u)
    {
        s_j.inited = 0u;
        HAL_NVIC_DisableIRQ(JPEG_IRQn);
        (void)HAL_JPEG_DeInit(&s_hjpeg);
    }
    jpeg_close_file();
    s_j.paused_in  = 0u;
    s_j.paused_out = 0u;
    (void)qspi_enter_mmap();
    return rc;
}

static uint32_t jpeg_finalize(void);

static uint32_t jpeg_begin(void)
{
    FRESULT fr;
    UINT    br = 0u;
    uint32_t out_w, out_h, out_len, used, slot, slot_off;
    HAL_StatusTypeDef hs, dit;

    memset(&s_j, 0, sizeof(s_j));
    s_j.t_start = DWT->CYCCNT;

    /* ---- 1) 挂载 + 打开 ---- */
    g_img_step = STEP_MOUNT;
    if (fatfs_ensure_mounted() != 0) { return RC_FS_MOUNT; }

    g_img_step = STEP_OPEN;
    g_img_path[IMG_PATH_MAX - 1u] = '\0';
    fr = f_open(&s_j.f, g_img_path, FA_READ);
    g_img_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { return RC_OPEN; }
    s_j.file_open = 1;

    /* ---- 2) 读开头一段解析头 ---- */
    g_img_step = STEP_HDR;
    br = jpeg_read_aligned();
    if ((g_img_fs_rc != 0u) || (br < 64u))
    {
        jpeg_close_file();
        return RC_READ_HDR;
    }

    g_img_step = STEP_PARSE;
    if (jpeg_probe_header(s_jin, br, &out_w, &out_h, &s_j.sub) != 0)
    {
        jpeg_close_file();
        return RC_NOT_BMP;
    }
    if ((out_w == 0u) || (out_h == 0u) || (out_w > JPEG_MAX_W) || (out_h > JPEG_MAX_H))
    {
        jpeg_close_file();
        return RC_TOO_WIDE;
    }

    s_j.w = out_w;
    s_j.h = out_h;

    if (s_j.sub == JPEG_SUB_422)
    {
        s_j.blk_h   = 8u;
        s_j.mcu_w   = 16u;
        s_j.per_mcu = 256u;
    }
    else if (s_j.sub == JPEG_SUB_420)
    {
        s_j.blk_h   = 16u;
        s_j.mcu_w   = 16u;
        s_j.per_mcu = 384u;
    }
    else
    {
        s_j.blk_h   = 8u;
        s_j.mcu_w   = 8u;
        s_j.per_mcu = 192u;
    }
    s_j.yuv_size = ((out_w + s_j.mcu_w - 1u) / s_j.mcu_w) * s_j.per_mcu;
    if (s_j.yuv_size > JPEG_YUV_MAX)
    {
        jpeg_close_file();
        return RC_TOO_WIDE;
    }

    out_len = out_w * out_h * 2u;
    s_j.out_len = out_len;
    g_img_src_w  = out_w;
    g_img_src_h  = out_h;
    g_img_bpp    = 24u;
    g_img_out_w  = out_w;
    g_img_out_h  = out_h;
    g_img_out_bytes = out_len;

    /* ---- 3) 分配槽位（同 BMP：整段索引拷进 s_blk 在 RAM 上扫）---- */
    g_img_step = STEP_ALLOC;
    memcpy(s_blk, (const void *)XIP_PTR(IMG_IDX_ADDR), IMG_BLK);
    __DSB();
    __ISB();
    used = idx_alloc_in(s_blk, out_len);
    if (used == 0xFFFFFFFFu) { jpeg_close_file(); return RC_NO_SPACE; }
    for (slot = 0u; slot < IMG_MAX_SLOTS; slot++)
    {
        const uint8_t *e = s_blk + slot * IMG_ENTRY_BYTES;
        if (!img_entry_ok(e))
        {
            break;
        }
    }
    if (slot >= IMG_MAX_SLOTS) { jpeg_close_file(); return RC_NO_SLOT; }
    slot_off = used;
    g_img_slot = slot;
    s_j.slot     = slot;
    s_j.slot_off = slot_off;

    /* 与老实现一致：进解码前先显式退映射 + 探测读一次（留证 qdiag[3]/[4]），
     * 随后立刻恢复映射——分片期间每拍返回时 XIP 必须可用。 */
    g_img_step = STEP_IMPORT;
    {
        int q = qspi_exit_mmap();
        g_img_qdiag[3] = (uint32_t)q;
        if (q == QSPI_OK) { q = qspi_read(s_line, IMG_DATA_ADDR + slot_off, 256u); }
        g_img_qdiag[4] = (uint32_t)q;
        (void)qspi_enter_mmap();
    }

    __HAL_RCC_JPGDECEN_CLK_ENABLE();
    memset(&s_hjpeg, 0, sizeof(s_hjpeg));
    s_hjpeg.Instance = JPEG;
    hs = HAL_JPEG_Init(&s_hjpeg);
    g_jpeg_trace[7] = (uint32_t)hs;
    s_j.hs_dec = (uint32_t)hs;
    if (hs != HAL_OK)
    {
        g_img_qdiag[5]  = (uint32_t)hs;
        g_jpeg_trace[5] = (uint32_t)s_hjpeg.State;
        g_jpeg_trace[6] = (uint32_t)s_hjpeg.ErrorCode;
        jpeg_close_file();
        return RC_JPEG_DEC;
    }

    s_jpeg_done = 0;
    HAL_NVIC_SetPriority(JPEG_IRQn, 5u, 0u);
    HAL_NVIC_EnableIRQ(JPEG_IRQn);
    s_j.inited = 1u;

    dit = HAL_JPEG_Decode_IT(&s_hjpeg, s_jin, br, s_jyuv, s_j.yuv_size);
    g_jpeg_trace[7] |= ((uint32_t)dit << 8);
    if (dit != HAL_OK)
    {
        g_img_qdiag[5] = (uint32_t)dit;
        return jpeg_fail(RC_JPEG_DEC);
    }
    return IMG_RUNNING;
}

static uint32_t jpeg_step(void)
{
    /* ---- 0) 超时兜底（墙钟 8 s；分片期间会插渲染/触摸，留足余量）---- */
    if ((DWT->CYCCNT - s_j.t_start) > (8u * IMG_CYC_PER_MS * 1000u))
    {
        return jpeg_fail(RC_JPEG_DEC);
    }

    /* ---- 0b) P1-C 分段写第二拍：扇区已擦除，这一拍只做 16 页编程（~8 ms）----
     * 与 BMP 同理：不在同一拍里叠加擦除（~48 ms），避免单拍出现"擦+写"峰值。 */
    if (s_j.wr_stage != 0u)
    {
        int q = qspi_write_prog();
        if (q != QSPI_OK)
        {
            return jpeg_fail(RC_QSPI);
        }
        s_j.wr_stage = 0u;
        s_j.written += s_j.wr_len;
        s_j.blk_n    = 0u;
        if (s_j.rem_n != 0u)
        {
            memcpy(s_blk, s_jrem, s_j.rem_n);
            s_j.blk_n = s_j.rem_n;
            s_j.rem_n = 0u;
        }
        return IMG_RUNNING;
    }

    /* ---- 1) 输入被暂停：在主循环上下文补下一块（FatFs 只在主循环用）---- */
    if (s_j.paused_in != 0u)
    {
        s_j.paused_in = 0u;
        if (s_j.eof != 0)
        {
            HAL_JPEG_ConfigInputBuffer(&s_hjpeg, s_jin, 0u);
        }
        else
        {
            uint32_t br = jpeg_read_aligned();
            if (br == 0u)
            {
                s_j.eof = 1u;
                HAL_JPEG_ConfigInputBuffer(&s_hjpeg, s_jin, 0u);
            }
            else
            {
                HAL_JPEG_ConfigInputBuffer(&s_hjpeg, s_jin, br);
            }
        }
        (void)HAL_JPEG_Resume(&s_hjpeg, JPEG_PAUSE_RESUME_INPUT);
        return IMG_RUNNING;
    }

    /* ---- 2) 输出块就绪：分片转码（每拍最多一次擦除，页编程在下一拍）---- */
    if (s_j.paused_out != 0u)
    {
        uint32_t rows = s_j.blk_h;
        int sr = jpeg_block_rows_slice(s_jyuv);

        if (sr < 0) { return jpeg_fail(RC_QSPI); }
        if (sr > 0) { return IMG_RUNNING; }   /* 已擦除待页编程（wr_stage=1） */
        if ((s_j.row >= s_j.h) || (s_j.yrow >= rows))
        {
            s_j.yrow = 0u;
            s_j.paused_out = 0u;
            if (s_jpeg_done == 0)
            {
                HAL_JPEG_ConfigOutputBuffer(&s_hjpeg, s_jyuv, s_j.yuv_size);
                (void)HAL_JPEG_Resume(&s_hjpeg, JPEG_PAUSE_RESUME_OUTPUT);
            }
        }
        return IMG_RUNNING;
    }

    /* ---- 3) 解码进行中（等 JPEG 中断置标志），让出主循环 ---- */
    if (s_jpeg_done == 0)
    {
        return IMG_RUNNING;
    }

    /* ---- 4) 解码结束：收尾准备只做一次 ---- */
    if (s_j.final_stage == 0u)
    {
        s_j.final_stage = 1u;
        if (s_j.inited != 0u)
        {
            s_j.inited = 0u;
            HAL_NVIC_DisableIRQ(JPEG_IRQn);
        }
        g_jpeg_trace[4] = 0u;
        g_img_qdiag[0]  = 0u;
        g_jpeg_trace[5] = (uint32_t)s_hjpeg.State;
        g_jpeg_trace[6] = (uint32_t)s_hjpeg.ErrorCode;
        g_img_qdiag[5]  = s_j.hs_dec;
        g_img_qdiag[7]  = (uint32_t)s_jpeg_done;
        (void)HAL_JPEG_DeInit(&s_hjpeg);
        jpeg_close_file();

        /* HAL 收尾时不会为最后"不足整块的尾巴"触发 DataReady（实测）：
         * 残留数据还在 s_jyuv ⇒ 复用块处理路径补处理（row>=h 自动截断）。 */
        if ((s_j.row < s_j.h) && (s_j.paused_out == 0u))
        {
            s_j.yrow = 0u;
            s_j.paused_out = 1u;
        }
        if (s_j.paused_out != 0u)
        {
            return IMG_RUNNING;
        }
    }

    /* ---- 5) 写出 s_blk 里剩下不足 4 KB 的尾巴（同样拆两拍：本拍擦除，下拍页编程）---- */
    if (s_j.blk_n != 0u)
    {
        uint32_t n = s_j.blk_n;
        int r = jpeg_write_begin(n);
        if (r < 0) { return jpeg_fail(RC_QSPI); }
        (void)qspi_enter_mmap();
        return IMG_RUNNING;   /* r==1 时 wr_stage=1，下一拍页编程；r==0 即内容相同已完成 */
    }

    /* ---- 6) 校验 + 写索引 + 去重 ---- */
    return jpeg_finalize();
}

static uint32_t jpeg_finalize(void)
{
    uint8_t e[IMG_ENTRY_BYTES];
    int q;

    g_img_step = STEP_INDEX;
    (void)qspi_enter_mmap();

    if (s_j.qspi_err != 0) { return RC_QSPI; }

    if (s_j.written != s_j.out_len)
    {
        g_img_out_bytes = s_j.written;
        return RC_JPEG_DEC;
    }
    if (s_j.row != s_j.h)
    {
        g_img_out_bytes = s_j.written;
        return RC_JPEG_SHORT;
    }

    /* P1-C：先去重再写索引（理由同 bmp_finish：避免"写索引+删索引"两次擦除同拍 ≈98 ms） */
    if (find_duplicate_of(s_j.slot, s_j.slot_off, s_j.out_len, s_j.w, s_j.h) != 0)
    {
        g_img_dup_skip++;
        g_img_used = used_bytes();
        g_img_slot = s_j.slot;
        return RC_DUP;
    }

    img_entry_encode(e, s_j.slot_off, s_j.out_len, s_j.w, s_j.h);

    (void)qspi_exit_mmap();
    (void)qspi_read(s_line, IMG_DATA_ADDR + s_j.slot_off, 256u);
    q = qspi_write(e, IMG_IDX_ADDR + s_j.slot * IMG_ENTRY_BYTES, IMG_ENTRY_BYTES);
    g_img_qspi_rc = (uint32_t)q;
    if (q != QSPI_OK) { (void)qspi_enter_mmap(); return RC_QSPI; }

    (void)qspi_enter_mmap();
    g_img_used = used_bytes();
    return 0u;
}

/* QSPI 分步诊断（g_img_test=4）
 *
 * 分两组，专门用来对比"退出映射前有没有做过大量 XIP 读"：
 *   A 组（q[0..2]）：直接 exit → 写 4 KB → 回读
 *   B 组（q[3..7]）：进映射 → 做 256 次 XIP 读 → exit → 写 4 KB → 回读
 * 若 A 全 0 而 B 的写失败，就证实了"刚读过 XIP 就退出映射 ⇒ 后续命令超时"。
 */
static void run_qspi_diag(void)
{
    uint32_t i;
    int      rc;

    for (i = 0u; i < 8u; i++) { g_img_qdiag[i] = 0xFFFFFFFFu; }

    /* ---------- A 组：不做任何 XIP 读 ---------- */
    rc = qspi_exit_mmap();
    g_img_qdiag[0] = (uint32_t)rc;

    for (i = 0u; i < IMG_BLK; i++) { s_blk[i] = (uint8_t)((i >> 2) & 0xFFu); }
    rc = qspi_write(s_blk, IMG_DATA_ADDR, IMG_BLK);
    g_img_qdiag[1] = (uint32_t)rc;

    rc = qspi_read(s_line, IMG_DATA_ADDR, 256u);
    if (rc == QSPI_OK)
    {
        uint32_t mis = 0u;
        for (i = 0u; i < 256u; i++)
        {
            if (s_line[i] != (uint8_t)((i >> 2) & 0xFFu)) { mis++; }
        }
        g_img_qdiag[2] = mis;
    }
    else
    {
        g_img_qdiag[2] = 0xFFFFFFFEu;      /* 回读本身失败 */
    }

    /* ---------- B 组：先做 256 次 XIP 读（模拟导入时扫描索引） ---------- */
    rc = qspi_enter_mmap();
    g_img_qdiag[3] = (uint32_t)rc;

    {
        uint32_t sum = 0u;
        for (i = 0u; i < IMG_MAX_SLOTS; i++)     /* 256 次，与导入时一样多 */
        {
            const uint8_t *e = XIP_PTR(IMG_IDX_ADDR + i * IMG_ENTRY_BYTES);
            sum += rd16(e) + rd32(e + 4u);
        }
        g_img_qdiag[4] = sum;                     /* 非 0 才说明真的读到了东西 */
    }

    rc = qspi_exit_mmap();
    g_img_qdiag[5] = (uint32_t)rc;

    for (i = 0u; i < IMG_BLK; i++) { s_blk[i] = (uint8_t)((i >> 3) & 0xFFu); }
    rc = qspi_write(s_blk, IMG_DATA_ADDR + IMG_BLK, IMG_BLK);
    g_img_qdiag[6] = (uint32_t)rc;                /* ★若 A 组的 q[1]==0 而这里是 1，根因确认 */

    rc = qspi_read(s_line, IMG_DATA_ADDR + IMG_BLK, 256u);
    if (rc == QSPI_OK)
    {
        uint32_t mis = 0u;
        for (i = 0u; i < 256u; i++)
        {
            if (s_line[i] != (uint8_t)((i >> 3) & 0xFFu)) { mis++; }
        }
        g_img_qdiag[7] = mis;
    }
    else
    {
        g_img_qdiag[7] = 0xFFFFFFFEu;
    }

    (void)qspi_enter_mmap();
}

/* 把一个 ≤4 KB 的片段写进卡上的文件（测试夹具，见 img_store.h 的 g_img_mk） */
static uint32_t write_chunk(int create)
{
    FRESULT fr;
    UINT    bw = 0u;
    uint8_t mode;

    if (fatfs_ensure_mounted() != 0) { return RC_FS_MOUNT; }

    mode = create ? (uint8_t)(FA_WRITE | FA_CREATE_ALWAYS)
                  : (uint8_t)(FA_WRITE | FA_OPEN_APPEND);

    g_img_path[IMG_PATH_MAX - 1u] = '\0';
    fr = f_open(&s_mfil, g_img_path, mode);
    g_img_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { return RC_OPEN; }

    if (g_img_mk_len > IMG_BLK) { g_img_mk_len = IMG_BLK; }   /* 缓冲就这么大 */
    fr = f_write(&s_mfil, s_blk, g_img_mk_len, &bw);
    g_img_fs_rc = (uint32_t)fr;
    if ((fr != FR_OK) || (bw != g_img_mk_len))
    {
        (void)f_close(&s_mfil);
        return RC_WRITE_FILE;
    }

    fr = f_close(&s_mfil);
    g_img_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { return RC_CLOSE; }

    g_img_mk_total += bw;
    return 0u;
}

static void run_clear(void)
{
    int q, mr;

    q = img_idx_wipe();
    /* 整扇擦除后恢复映射：失败不得当成功，统一走 QSPI 故障锁存。 */
    mr = qspi_enter_mmap();
    if ((g_img_inj_clear_mmap != 0u) || (mr != QSPI_OK))
    {
        g_img_inj_clear_mmap = 0u;
        g_img_qspi_rc = (mr != QSPI_OK) ? (uint32_t)(-mr) : (uint32_t)QSPI_ERR_COMM;
        g_img_rc      = RC_QSPI;
        qspi_fault_set(0x12u);
        return;
    }
    g_img_qspi_rc = (q < 0) ? (uint32_t)(-q) : (uint32_t)q;
    g_img_rc      = (q == QSPI_OK) ? 0u : RC_QSPI;
    if (q == QSPI_OK)
    {
        g_img_used  = 0u;
        g_img_count = 0u;
    }
}

/* ===========================================================================
 * 主循环挂载点
 * =========================================================================== */

static void img_note_slice_cyc(uint32_t cyc)
{
    uint32_t ms = cyc / IMG_CYC_PER_MS;

    g_img_slices++;
    if (cyc > g_img_slice_cyc_max) { g_img_slice_cyc_max = cyc; }
    if (ms  > g_img_slice_ms_max)  { g_img_slice_ms_max  = ms;  }
}

static void img_finish(uint32_t rc)
{
    qspi_write_cancel();          /* 任何早退/超时都清掉未完成的第二拍 */
    g_img_rc  = rc;
    g_img_cyc = DWT->CYCCNT - s_is.start_cyc;
    g_img_last_slices = s_is.slices;
    (void)qspi_enter_mmap();
    s_is.state  = 0u;
    g_img_state = 0u;
    g_img_busy  = 0u;
    g_img_count = (uint32_t)img_store_count();
}

void img_store_poll(void)
{
    uint32_t t0 = DWT->CYCCNT;
    uint32_t mode = g_img_test;
    uint32_t rc;

    /* ---- 0) 推进中的分片状态机优先：每拍只推进一步 ---- */
    if (s_is.state != 0u)
    {
        s_is.slices++;
        if (s_is.state == 1u) { rc = bmp_step(); }
        else                  { rc = jpeg_step(); }
        (void)qspi_enter_mmap();      /* 兜底：任何路径返回前必须恢复映射 */
        img_note_slice_cyc(DWT->CYCCNT - t0);
        if (rc != IMG_RUNNING)
        {
            img_finish(rc);
        }
        return;
    }

    /* 空闲且没有新请求：快速返回 */
    if (g_img_del_req == 0xFFFFFFFFu && mode == 0u && g_img_inj_kind == 0u) { return; }

    /* ---- SWD 手工删除（同步；忙时拒绝）----
     * 删除只改写 16 B 索引：一次 qspi_write 至多含一次扇区擦除（~45 ms），
     * 不再拆状态机（单拍上限已在 g_img_slice_ms_max 留证）。 */
    if (g_img_del_req != 0xFFFFFFFFu)
    {
        uint32_t s = g_img_del_req;
        g_img_del_req = 0xFFFFFFFFu;

        if (g_img_busy != 0u)
        {
            g_img_del_rc = 1;
        }
        else if (img_store_delete(s) != 0)
        {
            g_img_del_rc = 3;
        }
        else
        {
            g_img_del_rc   = 0;
            g_img_del_next = img_store_next_valid((int)s);
        }
        img_note_slice_cyc(DWT->CYCCNT - t0);
    }

    /* ---- 存储异常注入（同步；忙时拒绝）：模拟掉电写一半 / 位翻转 / 旧格式条目 ---- */
    if (g_img_inj_kind != 0u)
    {
        uint32_t kind = g_img_inj_kind;
        uint32_t slot = g_img_inj_slot;
        uint8_t  e[IMG_ENTRY_BYTES];
        int      q;

        g_img_inj_kind = 0u;
        if ((g_img_busy != 0u) || (slot >= IMG_MAX_SLOTS) || (kind > 3u))
        {
            g_img_inj_rc = (g_img_busy != 0u) ? 2u : 3u;
        }
        else
        {
            memset(e, 0, sizeof(e));
            wr16(e + 0u, IMG_MAGIC);
            if (kind == 1u)
            {
                /* 模拟掉电写一半：magic/flags 已落（旧格式无 CRC），字段还是垃圾 */
                wr16(e + 2u, IMG_FLAG_VALID);
                wr32(e + 4u, 0x12345670u);   /* 未按 4 KB 对齐 + 越界 */
                wr32(e + 8u, 0x7FFFFFFFu);
                wr16(e + 12u, 0x1234u);
                wr16(e + 14u, 0x5678u);
            }
            else if (kind == 2u)
            {
                /* 结构合法但 CRC 错（模拟位翻转 / 半条带 CRC） */
                uint16_t crc;
                wr32(e + 4u, 0u);
                wr32(e + 8u, 16u);
                wr16(e + 12u, 2u);
                wr16(e + 14u, 4u);
                crc = (uint16_t)(img_entry_crc(e) ^ 0x0001u);
                wr16(e + 2u, (uint16_t)(IMG_FLAG_VALID | IMG_FLAG_CRC |
                                        (uint16_t)((crc & 0x3FFFu) << 2)));
            }
            else
            {
                /* kind=3：旧固件写的合法条目（无 CRC 位，结构合法）——向后兼容用例 */
                wr16(e + 2u, IMG_FLAG_VALID);
                wr32(e + 4u, 0u);
                wr32(e + 8u, 16u);
                wr16(e + 12u, 2u);
                wr16(e + 14u, 4u);
            }

            q = qspi_exit_mmap();
            if (q == QSPI_OK)
            {
                (void)qspi_read(s_line, IMG_DATA_ADDR, 256u);
                q = qspi_write(e, IMG_IDX_ADDR + slot * IMG_ENTRY_BYTES,
                               IMG_ENTRY_BYTES);
            }
            (void)qspi_enter_mmap();
            g_img_inj_rc = (uint32_t)q;
        }
        img_note_slice_cyc(DWT->CYCCNT - t0);
    }

    if (mode == 0u) { return; }
    g_img_test = 0u;

    g_img_rc        = 0xFFFFFFFFu;
    g_img_step      = 0u;
    g_img_slot      = 0xFFFFFFFFu;
    g_img_fs_rc     = 0xFFFFFFFFu;
    g_img_qspi_rc   = 0u;
    g_img_out_bytes = 0u;

    memset(&s_is, 0, sizeof(s_is));
    s_is.start_cyc = t0;
    s_is.slices    = 1u;
    g_img_busy     = 1u;

    if (mode == 1u)
    {
        /* 导入分流：优先按内容魔数判 JPEG / BMP，嗅不出才回退扩名（同老实现）。 */
        int kind    = sniff_image_kind(g_img_path);
        int is_jpeg = (kind < 0) ? (path_is_jpeg(g_img_path) != 0) : (kind == 1);

        if (is_jpeg)
        {
            rc = jpeg_begin();
            if (rc == IMG_RUNNING) { s_is.state = 2u; g_img_state = 2u; }
            else                   { img_finish(rc); }
        }
        else
        {
            rc = bmp_begin();
            if (rc == IMG_RUNNING) { s_is.state = 1u; g_img_state = 1u; }
            else                   { img_finish(rc); }
        }
        img_note_slice_cyc(DWT->CYCCNT - t0);
        return;
    }
    else if (mode == 2u)
    {
        run_xip_probe();
        g_img_rc = 0u;
    }
    else if (mode == 3u)
    {
        run_clear();
    }
    else if (mode == 4u)
    {
        run_qspi_diag();
        g_img_rc = 0u;
    }
    else if (mode == 5u)
    {
        /* 建好 /YMGUI/PIC 与 /YMGUI/NOTE 并扫一次照片分类（验收脚本准备内容用）。 */
        (void)img_scan_mkdir(IMG_PIC_DIR);
        (void)img_scan_mkdir(IMG_NOTE_DIR);
        g_img_rc = (uint32_t)img_scan_dir(IMG_PIC_DIR, ".bmp", 1);
    }
    else if (mode == 6u)
    {
        /* 笔记往返自检：新建一条 → 读回 → 逐字节比对（含中文，验证 UTF-8 原样）。 */
        static const char s[] = "note-selftest\n中文内容 ABC";
        int idx = BoardNote_Save(-1, s);
        g_note_cmp = 0xFFFFFFFFu;
        if (idx < 0)
        {
            g_note_rc = -100 + idx;
        }
        else
        {
            int n = BoardNote_Load(idx, (char*)s_line, (int)LINE_MAX);
            if (n < 0)
            {
                g_note_rc = -200 + n;
            }
            else
            {
                uint32_t want = (uint32_t)strlen(s);
                uint32_t i;
                g_note_cmp = 0u;
                for (i = 0; i < want && i < (uint32_t)n; ++i)
                    if (s_line[i] != (uint8_t)s[i]) g_note_cmp++;
                if ((uint32_t)n != want) g_note_cmp++;
                g_note_rc = (g_note_cmp == 0u) ? 0 : -300;
            }
        }
        g_img_rc = 0u;
    }
    else if (mode == 7u)
    {
        /* 删除 g_img_path 指向的文件（FR_NO_FILE 也算达成目的，幂等）。 */
        if (fatfs_ensure_mounted() == 0)
        {
            FRESULT fr = f_unlink(g_img_path);
            g_img_fs_rc = (uint32_t)fr;
            g_img_rc    = (fr == FR_OK || fr == FR_NO_FILE) ? 0u : (uint32_t)fr;
        }
        else
        {
            g_img_rc = RC_PARAM;
        }
    }
    else
    {
        g_img_rc = RC_PARAM;
    }

    img_note_slice_cyc(DWT->CYCCNT - t0);
    img_finish(g_img_rc);
}

/* ===========================================================================
 * 目录扫描（照片 / 笔记分类的真实文件列表）—— 说明见 img_store.h
 * =========================================================================== */


typedef struct
{
    char     name[IMG_SCAN_NAME_MAX];
    uint32_t size;
} ScanEntry;

/* 放 SRAM1 的 .bss_img（与块缓冲同一段，非缓存区）。
 * 24 × (48 + 4) = 1 248 B，与块缓冲合计仍在 SRAM1 的 128 KB 内。 */
__attribute__((section(".bss_img")))
static ScanEntry s_scan[IMG_SCAN_MAX];
static int s_scan_n;

volatile uint32_t g_scan_n      = 0;
volatile uint32_t g_scan_cyc    = 0;
volatile uint32_t g_scan_fs_rc  = 0xFFFFFFFFu;
volatile uint32_t g_scan_kind   = 0;

volatile int32_t  g_note_rc     = -1;
volatile uint32_t g_note_bytes  = 0;
volatile uint32_t g_note_fs_rc  = 0xFFFFFFFFu;
volatile uint32_t g_note_cmp    = 0xFFFFFFFFu;

/* 后缀匹配：ext 传小写（".bmp" / ".txt"），名字里的大小写不敏感。 */
static int ext_match(const char* name, const char* ext)
{
    int nl = (int)strlen(name);
    int el = (int)strlen(ext);
    int i;
    const char* p;

    if (nl < el) return 0;
    p = name + (nl - el);
    for (i = 0; i < el; ++i)
    {
        char c = p[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + ('a' - 'A'));
        if (c != ext[i]) return 0;
    }
    return 1;
}

static void copy_str(char* dst, int n, const char* src)
{
    int i = 0;
    if (n <= 0) return;
    while (src[i] != 0 && i < n - 1) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}

int img_scan_dir(const char* dir, const char* ext, int kind)
{
    DIR     d;
    FILINFO fi;
    FRESULT fr;
    uint32_t c0 = DWT->CYCCNT;

    s_scan_n = 0;
    g_scan_kind = (uint32_t)kind;

    /* ⚠ 必须先确保卷已挂载：直接 f_opendir 会拿 FR_NOT_ENABLED(12)
     * —— 卷没有工作区，FatFs 根本不知道该问哪个盘（2026-10-09 实测）。 */
    if (fatfs_ensure_mounted() != 0)
    {
        g_scan_fs_rc = 0xFFFFFFFEu;
        g_scan_cyc   = DWT->CYCCNT - c0;
        return -2;
    }

    memset(&d, 0, sizeof(d));
    memset(&fi, 0, sizeof(fi));

    fr = f_opendir(&d, dir);
    g_scan_fs_rc = (uint32_t)fr;
    if (fr != FR_OK)
    {
        g_scan_n   = 0;
        g_scan_cyc = DWT->CYCCNT - c0;
        return -1;
    }

    for (;;)
    {
        fr = f_readdir(&d, &fi);
        g_scan_fs_rc = (uint32_t)fr;
        if (fr != FR_OK) break;
        if (fi.fname[0] == 0) break;                 /* 目录结束 */
        if (fi.fattrib & AM_DIR) continue;           /* 跳过子目录 */
        if (ext != NULL && ext[0] != 0 && !ext_match(fi.fname, ext)) continue;
        if (s_scan_n >= (int)IMG_SCAN_MAX) break;    /* 表满：后面的不列 */

        copy_str(s_scan[s_scan_n].name, (int)IMG_SCAN_NAME_MAX, fi.fname);
        s_scan[s_scan_n].size = (uint32_t)fi.fsize;
        s_scan_n++;
    }

    (void)f_closedir(&d);
    g_scan_n   = (uint32_t)s_scan_n;
    g_scan_cyc = DWT->CYCCNT - c0;
    return s_scan_n;
}

int img_scan_count(void)
{
    return s_scan_n;
}

int img_scan_name(int i, char* out, int n)
{
    if (i < 0 || i >= s_scan_n || out == NULL || n <= 0) return -1;
    copy_str(out, n, s_scan[i].name);
    return 0;
}

int img_scan_size(int i, uint32_t* size)
{
    if (i < 0 || i >= s_scan_n || size == NULL) return -1;
    *size = s_scan[i].size;
    return 0;
}

int img_scan_path(int i, const char* dir, char* out, int n)
{
    int k = 0;
    int j;

    if (i < 0 || i >= s_scan_n || out == NULL || n <= 0) return -1;
    if (dir != NULL)
    {
        while (dir[k] != 0 && k < n - 1) { out[k] = dir[k]; ++k; }
        if (k > 0 && k < n - 1 && out[k - 1] != '/') { out[k++] = '/'; }
    }
    for (j = 0; s_scan[i].name[j] != 0 && k < n - 1; ++j)
        out[k++] = s_scan[i].name[j];
    out[k] = 0;
    return 0;
}

int img_scan_mkdir(const char* dir)
{
    FRESULT fr;
    char    parent[IMG_PATH_MAX];
    int     k = 0;

    if (dir == NULL) return -1;
    if (fatfs_ensure_mounted() != 0) { g_scan_fs_rc = 0xFFFFFFFEu; return -2; }

    /* ⚠ FatFs 的 f_mkdir **不会级联创建**：/YMGUI 还不存在时直接建 /YMGUI/PIC
     * 会返回 FR_NO_PATH（2026-10-09 实测：第一次进照片分类就是这么失败的）。
     * ⇒ 先保证父目录存在：把 dir 的最后一段去掉再建一次。 */
    while (dir[k] != 0 && k < (int)sizeof(parent) - 1) { parent[k] = dir[k]; ++k; }
    parent[k] = 0;
    while (k > 0 && parent[k - 1] != '/') { --k; parent[k] = 0; }
    while (k > 1 && parent[k - 1] == '/') { --k; parent[k] = 0; }
    if (k > 1)
    {
        fr = f_mkdir(parent);
        g_scan_fs_rc = (uint32_t)fr;
        /* 父目录建不出来就别往下试了（FR_EXIST 是"已存在"，不算错） */
        if (fr != FR_OK && fr != FR_EXIST) return -1;
    }

    fr = f_mkdir(dir);
    g_scan_fs_rc = (uint32_t)fr;
    /* 已存在不算失败（FatFs 对已存在的目录返回 FR_EXIST） */
    return (fr == FR_OK || fr == FR_EXIST) ? 0 : -1;
}

int img_scan_import(int i, const char* dir)
{
    char full[IMG_PATH_MAX];

    if (i < 0 || i >= s_scan_n) return -1;
    /* 上一轮还没跑完就不要覆盖（g_img_test 非 0 = 还有活没做） */
    if (g_img_test != 0u || g_img_busy != 0u) return -2;
    if (img_scan_path(i, dir, full, (int)sizeof(full)) != 0) return -3;

    copy_str(g_img_path, (int)IMG_PATH_MAX, full);
    g_img_test = 1u;            /* 异步：由 img_store_poll 执行 import_bmp */
    return 0;
}

/* 按完整路径排队导入（不查扫描表）。见 img_store.h 的说明。
 * ⚠ 唯一的新增风险是"路径由调用方给"，所以这里要挡掉明显不合法的输入。 */
int img_import_path(const char* full)
{
    if (full == NULL || full[0] == 0) return -1;
    if (full[0] != '/')              return -1;      /* 只收绝对路径，避免拼错目录 */
    if (g_img_test != 0u || g_img_busy != 0u) return -2;
    copy_str(g_img_path, (int)IMG_PATH_MAX, full);
    g_img_test = 1u;
    return 0;
}

/* ===========================================================================
 * board 层接口（phone_shell 的相册 app 用，见 phone_shell_board.h 的说明）
 * =========================================================================== */

/* ---- 照片分类：卡上 /YMGUI/PIC 的真实 .bmp 列表 ----
 * BoardPic_Scan() 只在**进入分类时**调一次（内部会 f_mkdir 保证目录存在），
 * 之后 Count/Name/Size 都读缓存表，不再碰文件系统。 */
int BoardPic_Scan(void)
{
    (void)img_scan_mkdir(IMG_PIC_DIR);
    return img_scan_dir(IMG_PIC_DIR, ".bmp", 1);
}

int BoardPic_Count(void)
{
    return img_scan_count();
}

int BoardPic_Name(int i, char* out, int n)
{
    return img_scan_name(i, out, n);
}

int BoardPic_Size(int i, uint32_t* size)
{
    return img_scan_size(i, size);
}

/* 把第 i 张导入图库（异步：置 g_img_test，由 img_store_poll 跑）。
 * 返回 0 = 已排队；UI 侧看 g_img_busy 归零后读 g_img_rc 判成功。 */
int BoardPic_Import(int i)
{
    return img_scan_import(i, IMG_PIC_DIR);
}

int BoardPic_Busy(void)
{
    return (g_img_busy != 0u || g_img_test != 0u) ? 1 : 0;
}

int BoardPic_LastRc(void)
{
    return (int)g_img_rc;
}

/* ---- 笔记：/YMGUI/NOTE 下的 .txt ----
 * 与照片共用同一张扫描表（同一时刻只服务一个分类，见 img_store.h 的说明）。
 *
 * ⚠ 文件名固定用 ASCII 的 note<N>.txt。原因有两条：
 *   ① FF_CODE_PAGE 已是 437（2026-10-09 从 936 改来，省 178 KB FLASH），
 *      FatFs 不再做 GBK↔UTF-16 转码 ⇒ 中文名自己保证不了往返一致；
 *   ② 笔记正文是 UTF-8 原样读写，不受代码页影响 ⇒ 标题放正文第一行。 */
int BoardNote_Scan(void)
{
    (void)img_scan_mkdir(IMG_NOTE_DIR);
    return img_scan_dir(IMG_NOTE_DIR, ".txt", 2);
}

int BoardNote_Count(void)
{
    return img_scan_count();
}

int BoardNote_Name(int i, char* out, int n)
{
    return img_scan_name(i, out, n);
}

int BoardNote_Size(int i, uint32_t* size)
{
    return img_scan_size(i, size);
}

/* ---- 删除（文件管理器「删除」按钮用，2026-10-18 新增）----
 * 【为什么必须**真删并重扫**】文件列表的下标是扫描表的下标，删掉一个文件后表就失效了：
 *   不重扫的话 UI 会拿着旧下标继续 Name/Size/Delete ⇒ 删错文件 / 读到空名。
 *   ⇒ 拼绝对路径 → f_unlink → 立刻 BoardXxx_Scan() 重建。
 * 【返回值】与 BoardRec_Delete 同风格，UI 按码如实提示（假数据零容忍）：
 *     0 = 成功；2 = 下标无效（已删/越界）；-1 = 卡未挂载；-3 = 路径拼接失败；-4 = f_unlink 失败。 */
int BoardPic_Delete(int i)
{
    char    full[IMG_PATH_MAX];
    FRESULT fr;

    if (i < 0 || i >= img_scan_count()) { return 2; }
    if (fatfs_ensure_mounted() != 0)    { return -1; }
    if (img_scan_path(i, IMG_PIC_DIR, full, (int)sizeof(full)) != 0) { return -3; }

    fr = f_unlink(full);
    if (fr != FR_OK) { return -4; }

    (void)BoardPic_Scan();          /* 重建扫描表，让后续下标有效 */
    return 0;
}

int BoardNote_Delete(int i)
{
    char    full[IMG_PATH_MAX];
    FRESULT fr;

    if (i < 0 || i >= img_scan_count()) { return 2; }
    if (fatfs_ensure_mounted() != 0)    { return -1; }
    if (img_scan_path(i, IMG_NOTE_DIR, full, (int)sizeof(full)) != 0) { return -3; }

    fr = f_unlink(full);
    if (fr != FR_OK) { return -4; }

    (void)BoardNote_Scan();         /* 同上：重建扫描表 */
    return 0;
}

int BoardNote_Load(int i, char* out, int n)
{
    FIL     f;
    FRESULT fr;
    UINT    br = 0;
    char    full[IMG_PATH_MAX];

    g_note_rc     = -1;
    g_note_bytes  = 0;

    if (i < 0 || i >= img_scan_count() || out == NULL || n <= 1) { g_note_rc = -2; return -2; }
    if (fatfs_ensure_mounted() != 0) { g_note_rc = -6; return -6; }
    if (img_scan_path(i, IMG_NOTE_DIR, full, (int)sizeof(full)) != 0) { g_note_rc = -3; return -3; }

    fr = f_open(&f, full, FA_READ);
    g_note_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { g_note_rc = -4; return -4; }

    fr = f_read(&f, out, (UINT)(n - 1), &br);
    (void)f_close(&f);
    g_note_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { g_note_rc = -5; return -5; }

    out[br] = 0;
    g_note_bytes = br;
    g_note_rc    = 0;
    return (int)br;
}

/* 挑一个没被占用的 note<N>.txt（N 从 0 往上找，最多 100 个）。
 * 返回 0 = 可用；-1 = 100 个编号都被占；-2 = f_stat 出错（非 FR_NO_FILE，见内注）。 */
static int pick_new_note(char* full, int n)
{
    FILINFO fi;
    FRESULT fr;
    int     k;
    int     j;

    for (k = 0; k < 100; ++k)
    {
        int p = 0;
        const char* dir = IMG_NOTE_DIR;
        while (dir[p] != 0 && p < n - 1) { full[p] = dir[p]; ++p; }
        if (p < n - 1) full[p++] = '/';
        /* "note" */
        { const char* tag = "note"; j = 0; while (tag[j] != 0 && p < n - 1) { full[p++] = tag[j]; ++j; } }
        /* 十进制 N */
        if (k >= 10 && p < n - 1) full[p++] = (char)('0' + (k / 10));
        if (p < n - 1) full[p++] = (char)('0' + (k % 10));
        { const char* ext = ".txt"; j = 0; while (ext[j] != 0 && p < n - 1) { full[p++] = ext[j]; ++j; } }
        full[p] = 0;

        fr = f_stat(full, &fi);
        if (fr == FR_OK) { continue; }      /* 已存在 ⇒ 试下一个编号 */
        if (fr == FR_NO_FILE) { return 0; } /* 确实不存在 ⇒ 可以用 */
        /* ⚠ 其他 FRESULT（FR_DISK_ERR 等）**不能**当成"不存在"：
         * 否则一次 I/O 抖动就会把已有 noteNN.txt 当成空号，随后
         * f_open(FA_CREATE_ALWAYS) 直接覆盖用户的旧笔记（2026-12-18 实测：
         * 注入一次盘读失败时 g_note_rc 竟返回 0，旧笔记被静默顶掉）。 */
        g_note_fs_rc = (uint32_t)fr;
        return -2;
    }
    return -1;
}

int BoardNote_Save(int i, const char* text)
{
    FIL     f;
    FRESULT fr;
    UINT    bw = 0;
    char    full[IMG_PATH_MAX];
    uint32_t len;

    g_note_rc    = -1;
    g_note_bytes = 0;

    if (text == NULL) { g_note_rc = -2; return -2; }
    if (fatfs_ensure_mounted() != 0) { g_note_rc = -8; return -8; }
    len = (uint32_t)strlen(text);

    if (i >= 0)
    {
        if (i >= img_scan_count()) { g_note_rc = -3; return -3; }
        if (img_scan_path(i, IMG_NOTE_DIR, full, (int)sizeof(full)) != 0) { g_note_rc = -4; return -4; }
    }
    else
    {
        int pr = pick_new_note(full, (int)sizeof(full));
        if (pr != 0)
        {
            /* -1=编号耗尽；-2=f_stat I/O 失败（g_note_fs_rc 为 FRESULT） */
            g_note_rc = (pr == -2) ? -9 : -5;
            return (int)g_note_rc;
        }
    }

    fr = f_open(&f, full, (uint8_t)(FA_WRITE | FA_CREATE_ALWAYS));
    g_note_fs_rc = (uint32_t)fr;
    if (fr != FR_OK) { g_note_rc = -6; return -6; }

    fr = f_write(&f, text, (UINT)len, &bw);
    g_note_fs_rc = (uint32_t)fr;
    (void)f_close(&f);

    if (fr != FR_OK || bw != (UINT)len) { g_note_rc = -7; return -7; }

    g_note_bytes = bw;
    g_note_rc    = 0;

    /* 重新扫一遍，让"新建"后的索引对得上（调用方可能要立刻列目录） */
    (void)img_scan_dir(IMG_NOTE_DIR, ".txt", 2);
    for (int k = 0; k < img_scan_count(); ++k)
    {
        char nm[IMG_SCAN_NAME_MAX];
        if (img_scan_name(k, nm, (int)sizeof(nm)) == 0)
        {
            /* full 的末段文件名与 nm 相同 ⇒ 它就是刚写的那条 */
            int a = 0, b = 0;
            for (int t = 0; full[t] != 0; ++t)
                if (full[t] == '/') a = t + 1;
            while (full[a + b] != 0 && nm[b] != 0 && full[a + b] == nm[b]) ++b;
            if (full[a + b] == 0 && nm[b] == 0)
                return k;
        }
    }
    return 0;
}

int BoardGallery_Count(void)
{
    int n;

    /* 分片（P1-1）后：切片之间 XIP 始终映射（每拍返回前已 enter_mmap），只读索引安全；
     * 写路径 / 需要 s_blk 副本的 FreeBytes 仍由 busy 拦住。 */
    n = img_store_count();

    /* 诊断：把"UI 线程这一刻实际读到的索引"留证。
     * 起因：g_img_count（poll 末尾快照）读到 2，而相册里显示的总数是 1 ——
     * 同一个 img_store_count() 两个时刻结果不同，必须先把两次采样都落下来。 */
    g_img_board_count = (uint32_t)n;
    {
        const uint8_t *e0 = XIP_PTR(IMG_IDX_ADDR);
        const uint8_t *e1 = XIP_PTR(IMG_IDX_ADDR + IMG_ENTRY_BYTES);
        g_img_slot_snap[0] = rd16(e0);
        g_img_slot_snap[1] = rd16(e0 + 2u);
        g_img_slot_snap[2] = rd16(e1);
        g_img_slot_snap[3] = rd16(e1 + 2u);
    }
    return n;
}

int BoardGallery_Info(int slot, unsigned int *off, unsigned int *len,
                      unsigned int *w, unsigned int *h)
{
    uint32_t o = 0, l = 0, ww = 0, hh = 0;

    if (img_store_slot_info((uint32_t)slot, &o, &l, &ww, &hh) != 0) { return 2; }
    if (off) { *off = o; }
    if (len) { *len = l; }
    if (w)   { *w   = ww; }
    if (h)   { *h   = hh; }
    return 0;
}

const void *BoardGallery_Pixels(int slot)
{
    return img_store_pixels((uint32_t)slot);
}

/* 删除第 slot 张。
 * 返回：0 = 成功；1 = 导入中（忙，拒绝）；2 = 槽位非法；3 = flash 写失败。
 * next_valid：成功时填入"下一个该显示的槽位"，图库已空则填 -1（可为 NULL）。
 *
 * ⚠ 为什么要回传 next_valid：槽位索引**不是**"第几张"—— 删掉中间一张后索引
 *   会出现空洞，UI 若继续按旧下标取图就会取到空槽（表现为画面空白）。
 *   而槽位上限 IMG_MAX_SLOTS 属于图库内部实现，phone_shell 不该知道，
 *   所以由这一层负责"找下一张"，UI 只管显示。 */
int BoardGallery_Next(int from)
{
    return img_store_next_valid(from);
}

int BoardGallery_Delete(int slot, int *next_valid)
{
    if (g_img_busy != 0u) { return 1; }
    if (slot < 0)         { return 2; }

    if (img_store_delete((uint32_t)slot) != 0) { return 3; }

    if (next_valid) { *next_valid = img_store_next_valid(slot); }
    return 0;
}

/* 当前还能存下的单张最大图字节数；-1 = 导入中（XIP 不可读）。
 * 相册 UI 拿它显示「剩余容量」或「已满」。 */
int BoardGallery_FreeBytes(void)
{
    return img_store_free_bytes();
}

/* 清空整本图库（两段式确认在 UI 层做）。返回 0 = 成功；1 = 忙；3 = flash 失败。 */
int BoardGallery_Clear(void)
{
    return img_store_clear();
}

/* 写文件夹具：不走 busy（写卡不涉及 XIP，UI 可以继续跑） */
void img_store_mk_poll(void)
{
    uint32_t mode = g_img_mk;

    if (mode == 0u) { return; }
    g_img_mk = 0u;

    if (mode == 1u)
    {
        g_img_mk_total = 0u;
        g_img_mk_rc = write_chunk(1);
    }
    else if (mode == 2u)
    {
        g_img_mk_rc = write_chunk(0);
    }
    else
    {
        g_img_mk_rc = RC_PARAM;
    }
}
