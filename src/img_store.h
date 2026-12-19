/* ===========================================================================
 * 图库：TF 卡上的 BMP → RGB565 → 灌进 W25Q128 → XIP 直读显示
 *
 * 【它解决什么】
 * 相册面板 284×230 全尺寸 RGB565 = 130 640 B，超过 heap1 的 115 KB 余量；
 * 板上又没有外部 RAM。但 `YMGUI_DrawImg.h:12` 的 `const GYpx* data` 是**只读指针**，
 * 可以指向 QSPI 的 XIP 窗口 0x9000_0000。于是把图片事先转成 RGB565 放进 W25Q128，
 * 显示时**零 RAM 开销**。
 *
 * 【为什么在固件里转，而不是 PC 侧转好灌进去】
 * PC 侧（tools/img2rgb565.py + tools/qspi_provision.py）也能做，但要 PC 和线缆；
 * 固件内转换让用户"往卡里丢一张图就能看"。代价是要处理 §3.2 的 XIP 冲突。
 *
 * 【核心设计：流式，且与图片尺寸无关】
 *   f_read 一行 → 转 RGB565 → 攒满 4 KB → qspi_write → 丢弃 → 下一行
 * 峰值 RAM 只有「4 KB 块缓冲 + 一行源数据（≤2 KB）」，**与图片尺寸无关**，
 * 所以 320×480（RGB565 307 KB）也放得下 —— heap1 的 115 KB 限制不再是约束。
 *
 * 【⚠⚠ 最大的坑：写 W25 必须退出 memory-mapped，而退出后读 XIP 会 BusFault】
 * 字模（0x000000，982 KB）与 IME 词典（0x300000，1.27 MB）都在 XIP 上，UI 每帧都在读。
 * 写 W25 前必须 exit_mmap；**但 qspi_write 只退不恢复**（只有 qspi_erase_sector 会恢复）。
 *
 * 实测（2026-10-08）：在 indirect 模式下读 XIP 窗口 ⇒ **精确 BusFault 升级成 HardFault**，
 *   g_fault.kind = 1、CFSR = 0x8200（PRECISERR + BFARVALID）、BFAR = 0x9001_0000，
 *   主循环就此卡死（g_loop_count 不再增长）。
 *   ⚠ 只**读一次**不会挂（探针 g_img_test=2 曾因此得出"没事"的错误结论），
 *     读上百次必挂 —— 这是一次典型的**假阴性**，靠单点采样下结论会翻车。
 *
 * ⇒ 两条硬规矩：
 *   ① 任何 indirect 写之后、下一次 XIP 读之前，**必须 qspi_enter_mmap()**
 *      （import_bmp 结尾与 img_store_poll 末尾各有一处，后者是兜底）；
 *   ② 导入/擦写期间 `g_img_busy = 1`；分片化（P1-1）后每个切片返回前都会
 *      qspi_enter_mmap()，所以主循环每拍（切片之间）XIP 仍可读，渲染/触摸照常；
 *      写路径（删除/清空/新导入）仍按 busy 拒绝并发。
 *
 * 【为什么 QSPI 必须按 4 KB 块写】
 * qspi_write 内部是「读整个扇区 → 擦 → 改 → 写回」。若每次只写 256 B page，
 * 每个 page 都会触发一次整扇区读改擦写（sector erase 约 45 ms）⇒ 慢几十倍。
 * 所以这里按 **4 KB 对齐的块**攒满再写，一个块正好一个扇区。
 *
 * 【BMP 行序与读写顺序（本文件最容易写错的地方）】
 * BMP 绝大多数是 **bottom-up**（文件里第 0 行 = 图像最底行），而 GYimg 要 top-down。
 * 同时 QSPI 只能按扇区批量写、不能逐行倒着写。
 * ⇒ 解法：**输出块从后往前写**（先写最后一个 4 KB 块），
 *   这样每个块对应的源行区间在文件里是**递增**的 ⇒ 源文件全程**顺序读**，
 *   块内也从后往前填行，连 f_lseek 都不用（详见 img_store.c 的 import_bmp）。
 * =========================================================================== */

#ifndef IMG_STORE_H
#define IMG_STORE_H

#include <stdint.h>

/* ---- W25Q128 上的布局 ----
 * 取 qspi_port.h 布局表的「0x100000 ~ 0x2FFFFF 图片/壁纸常量区」。
 * 实测该区**目前没有任何代码使用**（只在注释里出现）⇒ 可以拿来放图库。
 *   +0x000000  索引扇区 4 KB（每条 16 B，256 条）
 *   +0x001000  数据区（2 MB − 4 KB）
 */
#define IMG_BASE        0x00100000u
#define IMG_IDX_ADDR    (IMG_BASE)
#define IMG_DATA_ADDR   (IMG_BASE + 4096u)
#define IMG_DATA_SIZE   (0x00200000u - 4096u)
#define IMG_ENTRY_BYTES 16u
#define IMG_MAX_SLOTS   256u                /* 4096 / 16 */

#define IMG_MAGIC       0x4947u             /* 'IG'（小端存进 flash） */
#define IMG_FLAG_VALID  0x0001u
#define IMG_FLAG_CRC    0x0002u             /* flags bit1=1：bits2..15 = 14 位 CRC（新写入条目都带） */

#define IMG_PATH_MAX    64u

/* ---- 诊断量（DTCM 的 .bss，SWD 直读）---- */

extern volatile uint32_t g_img_busy;        /* 1 = 分片导入/同步操作进行中（写路径忙；只读索引可照常） */
extern volatile uint32_t g_img_test;        /* 1=导入 BMP  2=XIP 冲突探针  3=清空图库 */
extern volatile uint32_t g_img_inj_clear_mmap; /* R9-03 注入：清库最后 enter_mmap 模拟失败（验证失败关闭） */
extern volatile uint32_t g_img_rc;          /* 0=成功；非 0 见下面的 RC_* */
extern volatile uint32_t g_img_slices;        /* 累计分片推进次数 */
extern volatile uint32_t g_img_slice_ms_max;  /* 单次 img_store_poll 最长耗时（ms，SWD 写 0 清零）*/
extern volatile uint32_t g_img_slice_cyc_max; /* 同上（DWT 周期数）*/
extern volatile uint32_t g_img_last_slices;   /* 最近一次导入用了几拍 */
extern volatile uint32_t g_img_state;         /* 0=空闲 1=BMP 分片 2=JPEG 分片 */

/* ---- 失败返回码（g_img_rc）----
 * 2026-10-11 从 img_store.c 搬到这里：bt_recv.c 的 UI 文案要按它翻译，
 * 两边共用一份，抄一份必然走偏。 */
#define RC_FS_MOUNT    1u
#define RC_OPEN        2u
#define RC_READ_HDR    3u
#define RC_NOT_BMP     4u
#define RC_BPP         5u
#define RC_COMPRESS    6u
#define RC_TOO_WIDE    7u
#define RC_NO_SPACE    8u
#define RC_NO_SLOT     9u
#define RC_QSPI        10u
#define RC_PARAM       11u
#define RC_READ_ROW    12u
#define RC_WRITE_FILE  13u
#define RC_CLOSE       14u
#define RC_JPEG_DEC    15u   /* JPEG：HAL_JPEG_Decode 没返回 HAL_OK */
#define RC_JPEG_SHORT  16u   /* JPEG：解码出的字节数与头里声明的宽高不一致（多半是截断文件） */
/* 17：**这张图已经在图库里了**（导入去重，2026-10-18 补丁33）。
 * ⚠ 语义上它不是"失败"：像素数据已完整转换、只是与已有条目逐字节相同，于是本次不新增条目。
 *   UI 应按"已存在，未重复添加"提示，不要报"导入失败"。 */
#define RC_DUP         17u
extern volatile uint32_t g_img_step;        /* 失败时看它卡在哪一步 */
extern volatile uint32_t g_img_dup_skip;    /* 已被去重跳过的导入次数（>0 = 确实发生过重复导入）*/
extern volatile uint32_t g_img_slot;        /* 分配到的槽位 */
extern volatile uint32_t g_img_scale;       /* 抽样倍率：1=原尺寸 2=1/2 4=1/4 */
extern volatile uint32_t g_img_src_w;
extern volatile uint32_t g_img_src_h;
extern volatile uint32_t g_img_bpp;         /* 源位深（16 或 24）*/
extern volatile uint32_t g_img_out_w;
extern volatile uint32_t g_img_out_h;
extern volatile uint32_t g_img_out_bytes;   /* 写入 W25 的字节数 = out_w*out_h*2 */
extern volatile uint32_t g_img_used;        /* 导入后图库已用字节 */
extern volatile uint32_t g_img_fs_rc;       /* 最后一个 FRESULT */
extern volatile uint32_t g_img_qspi_rc;     /* 最后一个 QSPI 返回码 */
extern volatile uint32_t g_img_cyc;         /* 整轮 DWT 周期数 */
extern volatile uint32_t g_img_count;       /* ★上一次导入结束后写的图片数快照。
                                             * ⚠ 它不是"当前值"：**复位后是 0**（还没跑过导入），
                                             *   只有 img_store_poll 走完 mode 1 才会刷新。
                                             *   想知道"此刻图库里有多少张"要用 BoardGallery_Count()
                                             *   （它每次实时读索引）。2026-10-08 曾把 0 当成 bug 查。 */

/* 往卡里写文件（测试夹具：把 PC 侧的测试 BMP 分片送进 TF 卡）。
 * 为什么需要：TF 卡插在开发板上，PC 不能直接拷文件；拔卡再插要断电且得人工参与。
 * 于是让板子自己写：主机每次把 ≤4 KB 的一片塞进 s_blk，置 g_img_mk 触发。
 *   1 = 新建（CREATE_ALWAYS）并写本片   2 = 追加（OPEN_APPEND）写本片
 * 每片都 open→write→close，不留打开状态：中途复位最多丢最后一片，不会留半个文件。 */
extern volatile uint32_t g_img_mk;          /* 1=新建写片  2=追加写片 */
extern volatile uint32_t g_img_mk_len;      /* 本片字节数（从缓冲起，≤4096） */
extern volatile uint32_t g_img_mk_rc;       /* 0=成功 */
extern volatile uint32_t g_img_mk_total;    /* 累计写入字节数（应等于文件大小） */

/* QSPI 分步诊断（g_img_test=4）—— 定位"灌库写失败在哪一步"。
 * 两组对照，专门比较"退出映射前有没有做过大量 XIP 读"：
 *   A 组（无 XIP 读）：[0] exit_mmap rc  [1] write 4 KB rc  [2] 回读失配
 *   B 组（先读 XIP）：[3] enter_mmap rc [4] 256 次 XIP 读的校验和
 *                     [5] exit_mmap rc  [6] write 4 KB rc   [7] 回读失配
 * 返回码含义：0 = QSPI_OK，1 = COMM（通信超时），4 = STATE（状态不对）。
 * 为什么要它：直接调 qspi_write 只会返回一个笼统的 QSPI_ERR_COMM，
 * 分不清是"读扇区超时""擦除超时""页写超时"，也分不清是不是 XIP 读引起的。 */
extern volatile uint32_t g_img_qdiag[8];

/* 相册侧采样（诊断"为什么 UI 读到的图片数与 poll 快照不同"）：
 *   g_img_board_count = BoardGallery_Count() 最后一次的返回值
 *   g_img_slot_snap   = 那一刻从 XIP 读到的 slot0/slot1 的 (magic, flags) */
extern volatile uint32_t g_img_board_count;
extern volatile uint32_t g_img_slot_snap[4];

/* XIP 冲突探针（g_img_test=2）的结果：
 * 三个时刻读「偏移 0x300000（IME 词典首，实测 = 0x4D494D59 = "YMIM"）」得到的值。
 * ⚠ 探针地址必须选**已知非 0** 的位置：读字模区首会拿到 0，
 *   三个采样全 0 看起来"没问题"，其实是**什么都没测出来**（第一版就踩了）。 */
extern volatile uint32_t g_img_xip_inmap;    /* ① 正常映射中 */
extern volatile uint32_t g_img_xip_exited;   /* ② 退出映射后（★要测的就是它） */
extern volatile uint32_t g_img_xip_restored; /* ③ 重新进入映射后 */
extern volatile uint32_t g_img_xip_fault;    /* 探针期间有没有新增故障（0/1） */

/* 待导入的文件路径（SWD 写入，NUL 结尾） */
extern char g_img_path[IMG_PATH_MAX];

/* ---- 目录扫描（照片 / 笔记分类的真实文件列表，2026-10-09）----
 *
 * 【为什么不让 UI 直接调 f_readdir】
 *   phone_shell 是 third_party 的演示代码，不该认识 FatFs（与 BoardGallery_*
 *   同一套分层）；且 FILINFO 开了 LFN 后约 280 B，压进 UI 调用栈不划算。
 *   ⇒ 这里扫完缓存成定长表，UI 只取"名字 + 大小"。
 *
 * 【开销与调用时机】一次扫描 = 若干次 f_readdir（每次可能读一个目录扇区），
 *   实测在**毫秒级**，只在进入分类时扫一次，**不每帧扫**。g_scan_cyc 留证。
 *
 * 【⚠ 一张表串行复用】s_scan 只有一份，照片和笔记共用；切分类时重新扫。
 *   UI 不得跨分类混用索引。 */
#define IMG_SCAN_MAX      24u
#define IMG_SCAN_NAME_MAX 48u

#define IMG_PIC_DIR   "/YMGUI/PIC"
#define IMG_NOTE_DIR  "/YMGUI/NOTE"
/* 音乐（2026-10-12）：TF 卡上的 .wav 放这里，与照片/笔记同一套扫描表。 */
#define IMG_MUSIC_DIR "/YMGUI/MUSIC"

extern volatile uint32_t g_scan_n;       /* 上次扫描到的条目数 */
extern volatile uint32_t g_scan_cyc;     /* 上次扫描耗时的 DWT 周期数 */
extern volatile uint32_t g_scan_fs_rc;   /* 最后一个 FRESULT */
extern volatile uint32_t g_scan_kind;    /* 上次扫的是哪个分类：1=照片 2=笔记 3=音乐 */

/* ---- JPEG 解码诊断（2026-10-09）----
 * g_jpeg_diag[0..3]  **第一块**的三个平面首字节（用来确认 Y/Cb/Cr 的排列顺序）与行号；
 * g_jpeg_swap        运行期开关：1 = 把第二、三平面当 Cr、Cb（即交换色度分量）。
 *   为什么做成开关：JPEG 输出的色度平面顺序要**靠板上实测**确定，猜错了就得重新
 *   烧一次固件（一次 3.5 分钟）。做成开关后，读到 diag 就能当场定序、当场验证。 */
extern volatile uint32_t g_jpeg_diag[8];
extern volatile uint32_t g_jpeg_swap;
extern volatile uint32_t g_jpeg_dbg;    /* 1 = 留一份首块 YUV 快照供脚本 dump（内部符号，用 nm 找地址） */
extern volatile uint32_t g_jpeg_trace[8];/* 中断路径追踪：见 img_store.c 里的注释（ISR/回调次数 + SR/CR 位） */

/* 笔记读写的诊断量（SWD 直读，判据用） */
extern volatile int32_t  g_note_rc;      /* 0 = 成功；<0 见 img_store.c 的返回码 */
extern volatile uint32_t g_note_bytes;   /* 上次读/写的字节数 */
extern volatile uint32_t g_note_fs_rc;   /* 最后一个 FRESULT */
extern volatile uint32_t g_note_cmp;     /* 自检（g_img_test=6）往返比对的失配字节数，0 = 完全一致 */

/* 扫描 dir 下后缀为 ext（传小写，如 ".bmp"）的文件，返回条目数；<0 = 失败
 * （目录不存在等，具体看 g_scan_fs_rc）。空目录返回 0。 */
int  img_scan_dir(const char* dir, const char* ext, int kind);
int  img_scan_count(void);
/* 第 i 条的名字（不含目录前缀）与字节数；i 越界返回 -1 */
int  img_scan_name(int i, char* out, int n);
int  img_scan_size(int i, uint32_t* size);
/* 拼出第 i 条的完整路径，给导入/打开用 */
int  img_scan_path(int i, const char* dir, char* out, int n);
/* 确保目录存在（已存在不算失败） */
int  img_scan_mkdir(const char* dir);
/* 触发异步导入第 i 条（置 g_img_test=1，由 img_store_poll 执行）。
 * 返回 0 = 已排队；<0 = 索引越界 / 上一轮还没跑完。 */
int  img_scan_import(int i, const char* dir);

/* 按**完整路径**排队导入（不查扫描表）。
 * 为什么要它：蓝牙文件接收（src/bt_recv.c）把文件直接写进 /YMGUI/PIC 之后
 * 要立刻让它"相册可见"，而那时扫描表里还没有这一条（表是"进分类时扫一次"的
 * 快照）。重新扫一遍目录当然也行，但那是多余的几十毫秒 I/O。
 * 返回 0 = 已排队；<0 = 路径非法 / 上一轮还没跑完（g_img_test 非 0）。 */
int  img_import_path(const char* full);

/* 主循环挂载点（写 g_img_test 触发，跑完自动清 0） */
void img_store_poll(void);

/* 写文件夹具的挂载点（写 g_img_mk 触发，跑完自动清 0） */
void img_store_mk_poll(void);

/* ---- 查询接口（供相册 app 经 board 层调用）---- */
int  img_store_count(void);
int  img_store_slot_info(uint32_t slot, uint32_t *off, uint32_t *len,
                         uint32_t *w, uint32_t *h);
/* 返回该槽位像素在 XIP 窗口里的地址；无图返回 0 */
const void *img_store_pixels(uint32_t slot);

/* 删除（使失效）一个槽位。返回 0 = 成功，1 = 槽位越界，2 = flash 写失败。
 *
 * 做法：把该槽位的整条 16 字节索引**写 0**。有效性判据是
 *   rd16(e) == IMG_MAGIC && (rd16(e+2) & IMG_FLAG_VALID)
 * （见 img_store_count / img_store_slot_info），写 0 之后两条都不成立
 * ⇒ 该槽位立即失效，且会被下一次导入当作空位复用（分配空位用的是同一判据）。
 *
 * ⚠ 不擦数据区，这是**有意**的取舍：图库的空间账是"所有有效条目里
 *   max(off+len)"（idx_used_in），条目删掉后那块数据虽然还占着 flash，
 *   但没有条目指向它、也不会被新数据覆盖（新数据从 max(off+len) 之后分配）
 *   ⇒ 不会出错，只是暂时不回收。真正回收要做紧凑整理（搬移后续所有图片），
 *   代价大且需长时间关映射，对"最多 256 张、总量 2 MB"的相册不划算。 */
int  img_store_delete(uint32_t slot);

/* 当前还能存下的单张最大图字节数（空洞优先分配下 = 最大连续空闲块）；
 * -1 = 导入中（XIP 不可读）。相册 UI 用它显示剩余容量 / 已满。 */
int  img_store_free_bytes(void);

/* 清空整本图库（擦索引扇区，数据区不擦）。返回 0=成功；1=忙；3=flash 失败。 */
int  img_store_clear(void);

/* 从 from 开始找下一个有效槽位（含 from 自身，回绕一圈）；没有返回 -1。 */
int  img_store_next_valid(int from);

/* 删除的 SWD 手工触发（验收脚本用，与 UI 上的删除按钮走同一套底层）：
 *   写 0..IMG_MAX_SLOTS-1 到 g_img_del_req ⇒ 下一拍删除该槽位，
 *   结果看 g_img_del_rc（0 成功 / 1 忙 / 3 flash 写失败）与 g_img_del_next。
 *   0xFFFFFFFF 表示"无请求"（初值）。 */
extern volatile uint32_t g_img_del_req;
extern volatile int      g_img_del_rc;
extern volatile int      g_img_del_next;

/* ---- 存储异常/掉电恢复验收的故障注入（tools/storage_recovery_check.py 用）----
 * 真实掉电会把 16 B 索引条目写成"半条"（magic/flags 已落、字段还是垃圾）
 * 或位翻转导致字段看似合法但校验不过。SWD 无法直接写外部 QSPI，所以由固件
 * 在空闲拍按下面参数把一条**故意构造的坏索引**写到 W25Q128 索引扇区：
 *   g_img_inj_kind = 0：无请求（常态）
 *   g_img_inj_kind = 1：撕裂条目 —— magic/flags=VALID（旧格式无 CRC），off/len/w/h 为垃圾
 *   g_img_inj_kind = 2：结构合法但 CRC 错 —— flags 带 CRC 位、值不对
 *   g_img_inj_kind = 3：旧固件写的合法条目（flags 仅 VALID、字段合法）——验证向后兼容
 *   g_img_inj_slot ：目标槽位（0..255）
 *   g_img_inj_rc   ：0=写入成功；2=忙（导入中拒绝）；其他=QSPI 返回码
 * 处理完自动把 g_img_inj_kind 清 0。 */
extern volatile uint32_t g_img_inj_kind;
extern volatile uint32_t g_img_inj_slot;
extern volatile uint32_t g_img_inj_rc;

#endif /* IMG_STORE_H */
