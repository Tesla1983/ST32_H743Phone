/* ===========================================================================
 * 阶段 4：W25Q128（16 MB SPI NOR）经 QUADSPI 接入
 *
 * 两件事：
 *   1. **indirect 模式**：按指令收发（读/写/擦除），用来给 Flash 灌数据。
 *   2. **memory-mapped（XIP）模式**：把整颗 16 MB 映射到 0x9000_0000，
 *      CPU 直接当内存读 —— 只读常量（字模/图片/词典载荷）走这条。
 *
 * 引脚（厂商 qspi.h，全部 AF9）：
 *   CLK = PB2   NCS = PB10   IO0 = PD11   IO1 = PD12   IO2 = PE2   IO3 = PD13
 * ⚠ NCS 必须**自己配成 AF9**：HAL 的 QSPI 初始化不管片选，漏了它片选悬空、
 *   读回永远是 0xFF。
 * ⚠ 这几个脚与 LCD 的 FMC 不冲突（本板 FMC 只用 PD0/1/8/9/10/14/15 与 PE7..PE15，
 *   LCD 控制线在 PA8/PB1/PD4/PD5/PD7/PE3）。
 *
 * 内存属性：XIP 区 0x9000_0000 的 MPU 区域在 BSP/MPU/mpu.c 里（region 0，
 * 只读 + 非缓存 + XN）。**不加那条 MPU 区域就会走默认存储图（可缓存 Normal）**。
 * =========================================================================== */

#ifndef QSPI_PORT_H
#define QSPI_PORT_H

#include <stdint.h>

/* ---- XIP 窗口 ---- */
#define QSPI_XIP_BASE   0x90000000u
#define QSPI_XIP_SIZE   (16u * 1024u * 1024u)   /* W25Q128 = 2^24，DCR.FSIZE = 23 */

/* ---- 内容布局（计划书 §6.4）----
 *   0x000000 ~ 0x0FFFFF  字模：第 i 字在 i×128 偏移（GB2312 16×16 4bpp）
 *   0x100000 ~ 0x2FFFFF  图片/壁纸常量
 *   0x300000 ~ 0x5FFFFF  IME 词典载荷
 *   0x600000 ~ 0xFEFFFF  文件系统区
 *   0x00FFF000           最后 1 个扇区：**留空**（早期参照工程自检占用，避开）
 *
 * 字模区尾部 0xEFC00~0xFFFFF 是字库本身**不占用**的余量（字库正好 0xEFC00），
 * 本工程在这里放两个记账扇区，从而不动 §6.4 指定的任何区域。 */
#define QSPI_FONT_REGION_BASE   0x00000000u
#define QSPI_FONT_REGION_SIZE   0x00100000u                     /* 1 MB */
#define QSPI_FONT_BLOB_SIZE     (982016u)                       /* gb2312_glyphs.bin 实测大小 = 0xEFC00 */
#define QSPI_VERIFY_LOOP_ADDR   0x000FE000u                     /* 阶段 4 擦写回环落点 */
#define QSPI_HOUSEKEEP_ADDR     0x000FF000u                     /* 记账/配置扇区（font_provision 用） */

/* ---- 芯片识别 ---- */
#define QSPI_W25Q128_ID      0xEF17u            /* 0x90 读回（厂商 norflash.h） */
#define QSPI_JEDEC_W25Q128   0x00EF4018u        /* 0x9F 读回：EFh + 40h + 18h */

/* ---- 返回码 ---- */
#define QSPI_OK          0
#define QSPI_ERR_COMM    1      /* 通信超时（片选悬空 / 芯片没焊 / 时序不对） */
#define QSPI_ERR_ID      2      /* ID 不符 */
#define QSPI_ERR_PARAM   3      /* 参数非法 */
#define QSPI_ERR_STATE   4      /* 状态不对（如映射模式下不能发 indirect 命令） */

/* 初始化：配引脚/时钟/QSPI 寄存器 → 退 QPI → 置 QE → 读 ID。
 * 返回 QSPI_OK / QSPI_ERR_COMM / QSPI_ERR_ID。失败不致命，显示与触摸照常。 */
int qspi_port_init(void);

/* ---- indirect 读写（0xEB 四线快读 / 0x32 四线页写 / 0x20 扇区擦除）---- */
int qspi_read (uint8_t *buf, uint32_t addr, uint32_t len);
int qspi_write(const uint8_t *buf, uint32_t addr, uint32_t len);
int qspi_erase_sector(uint32_t sector);        /* 参数是**扇区号**，不是字节地址 */

/* ---- 分段写（P1-C，2026-12-18）：把 4 KB 扇区写拆成"读-比对-擦除"与"页编程"两拍 ----
 * 背景：qspi_write 一次最多 56 ms（读 4 KB≈0 + 扇区擦除 46~48 ms + 16 页编程 7~8 ms），
 * 历史最坏拍到 98 ms，超过音频 DMA 环余量 ≈84 ms。拆开后每拍只承担其中一段，
 * 擦除抖动（~48 ms 典型）与页编程（~8 ms）不再串在同一拍里。
 * 约束：单次写入必须落在**同一个 4 KB 扇区**内（len ∈ [1,4096] 且不跨扇区），
 *       img_store 的 BMP/JPEG 块写正好都是这个粒度。
 * 用法：
 *   q = qspi_write_begin(buf, addr, len);
 *     q < 0  : 错误码
 *     q == 0 : 扇区内容本来就与 buf 一致，无需写（整次操作已完成）
 *     q == 1 : 扇区已就绪（已擦除，或 P2 判据证明页编程可达而无需擦除）并锁存整扇区数据
 *              ⇒ 稍后（下一拍）必须调 qspi_write_prog()
 *   q = qspi_write_prog();  0 = 写完成；<0 = 错误码。
 * 注意：begin/prog 会退出 memory-mapped 模式且**不自动恢复**；调用方在返回主循环前
 *       必须自己 qspi_enter_mmap()（img_store_poll 末尾兜底）。prog 可在不同主循环
 *       拍里调用，期间映射已恢复（渲染照常）。 */
int qspi_write_begin(const uint8_t *buf, uint32_t addr, uint32_t len);
int qspi_write_prog(void);
/* 丢弃挂起的第二拍（导入超时/出错收尾时调用，避免下次 qspi_write_begin 报 STATE）。 */
void qspi_write_cancel(void);

/* ---- memory-mapped（XIP）进出 ----
 * 进出成对使用：映射模式下**不能**发 indirect 命令（含擦写），必须先 exit。 */
int qspi_enter_mmap(void);
int qspi_exit_mmap(void);

/* 阶段 4 验收（计划书 §6.6）：
 *   ① 全地址空间抽样：每 64 KB 块首 256 B，XIP 与 indirect 逐字节比对；
 *   ② 擦写回环：最后一个扇区擦除→写图案→indirect 读回→**退出映射再重进**→XIP 读回，
 *      两次都要与写入图案一致。
 * 返回 QSPI_OK 表示 ② 通过且 ① 的失配数为 0。 */
int qspi_port_verify(void);

/* ---- P2 探测（2026-12-18）：W25Q128 擦除挂起 0x75 / 恢复 0x7A ----
 * 只由 SWD 写 g_qspi_sus_probe 触发一次，从 0x00FFF000 往下扫 32 个扇区、
 * 选第一个整扇全 0xFF 的空闲扇区（实测最后扇区已被早期自检写过），
 * 验证：发擦除→挂起→SR2.SUS→挂起期间 XIP 读常量区→Resume→擦除完成。
 * 不改 qspi_write_begin/prog 现有写路径；结论决定是否需要把擦除分时化。
 * mode bit8=1 时模拟挂起后进入映射失败，仅用于验证异常清理路径。 */
int qspi_suspend_probe(uint32_t mode);
/* 1 = 已擦除/已锁存扇区、等待 qspi_write_prog()；探测不得覆盖 s_sector。 */
int qspi_split_write_busy(void);
/* SWD 写 g_qspi_wr_test_req=1：专用扇区验证页编程/擦除分支，结束恢复全 FF。 */
void qspi_write_mode_poll(void);
extern volatile uint32_t g_qspi_wr_test_req;
extern volatile uint32_t g_qspi_wr_test_rc;    /* 0=全通过，0xFFFFFFFF=未运行 */
extern volatile uint32_t g_qspi_wr_test_step;
extern volatile uint32_t g_qspi_wr_test_noerase;
extern volatile uint32_t g_qspi_wr_test_erase;
extern volatile uint32_t g_qspi_wr_test_bad;

/* ---- 供 SWD 阅读的量 ---- */
extern volatile uint32_t g_qspi_sus_probe;      /* 写 1 触发一次探测，跑完自动清 0 */
extern volatile uint32_t g_qspi_sus_cnt;        /* 已执行次数 */
extern volatile uint32_t g_qspi_sus_rc;         /* 0 = 全通过；>0 = 阶段错误码 */
extern volatile uint32_t g_qspi_sus_sr1;        /* 挂起后 SR1（期望 BUSY=0） */
extern volatile uint32_t g_qspi_sus_sr2;        /* 挂起后 SR2（期望 SUS=1，即 bit7） */
extern volatile uint32_t g_qspi_sus_xip_bad;    /* 挂起期间 XIP 读与 indirect 参考值的失配字节数 */
extern volatile uint32_t g_qspi_sus_xip_us;     /* 挂起期间 XIP 读 64B 耗时（us） */
extern volatile uint32_t g_qspi_sus_resume_ms;  /* 0x7A 后等擦除完成的耗时 */
extern volatile uint32_t g_qspi_sus_erase_ff;   /* Resume 后整扇 4KB 全 0xFF = 1 */
extern volatile uint32_t g_qspi_sus_pre_ff;     /* 探测**前**选中扇区整扇全 0xFF = 1（否则拒擦，防破坏） */
extern volatile uint32_t g_qspi_sus_addr;       /* 实际选中的探测扇区字节地址（0 = 未找到空闲扇区） */
extern volatile uint32_t g_qspi_sus_mode;       /* 最近一次探测的 mode */
extern volatile uint32_t g_qspi_sus_resume_seen; /* Resume 后 BUSY 曾置位 = 1 */
extern volatile uint32_t g_qspi_sus_final_sus;   /* 清理后 SUS 位，必须为 0 */
extern volatile uint32_t g_qspi_sus_final_busy;  /* 清理后 BUSY 位，必须为 0 */
extern volatile uint32_t g_qspi_sus_pattern_ok;  /* 擦前已知图案写入/读回成功 = 1 */
extern volatile uint32_t g_qspi_sus_defer_cnt;   /* 固件/QSPI 层因写忙拒绝次数 */
extern volatile uint32_t g_qspi_sus_inject;      /* 诊断注入位（见 qspi_port.c） */
extern volatile uint32_t g_qspi_fault_latch;     /* 1=状态未知，禁止 mmap，主循环受控复位 */
extern volatile uint32_t g_qspi_fault_at_ms;     /* 故障锁存时刻 */
extern volatile uint32_t g_qspi_fault_reason;    /* 首次锁存原因码（0x10 启动校验/0x11 字库/0x12 清库/0x20 mmap进/0x21 mmap退/0x26 rc38/其他=探测rc） */

/* R9-03：统一故障锁存接口。任何 XIP 映射/校验失败都走这里：
 * 置 g_qspi_fault_latch + 记录首次原因 + 尽量退出映射，主循环随即停止所有 XIP 相关服务。 */
void qspi_fault_set(uint32_t reason);
extern volatile uint32_t g_qspi_boot_sus_cnt;    /* 启动发现 Flash 遗留擦除挂起次数 */
extern volatile uint32_t g_qspi_boot_sus_rc;     /* 启动恢复结果（0=OK） */

/* A/B 分时 Resume 实测：mode bit16=启用，bit[15:8]=窗口 W(ms)。 */
extern volatile uint32_t g_qspi_ab_windows;
extern volatile uint32_t g_qspi_ab_total_ms;
extern volatile uint32_t g_qspi_ab_max_win_us;
extern volatile uint32_t g_qspi_ab_xip_bad;

extern volatile uint32_t g_qspi_rc;          /* qspi_port_init 返回值 */
extern volatile uint32_t g_qspi_jedec;       /* 0x9F 三字节，期望 0x00EF4018 */
extern volatile uint32_t g_qspi_id90;        /* 0x90 两字节，期望 0xEF17 */
extern volatile uint32_t g_qspi_sr_snap;     /* SR1 | SR2<<8（SR2 的 bit1 = QE） */
extern volatile uint32_t g_qspi_cr;          /* 最终 CR 实测值 */
extern volatile uint32_t g_qspi_dcr;         /* 最终 DCR 实测值 */
extern volatile uint32_t g_qspi_ker_sel;     /* RCC_D1CCIPR.QUADSPISEL（0 = HCLK3） */
extern volatile uint32_t g_qspi_mm_ok;       /* 最近一次 enter/exit mmap 是否成功 */
extern volatile uint32_t g_qspi_verify_rc;   /* qspi_port_verify 返回值 */
extern volatile uint32_t g_qspi_cmp_blocks;  /* 已比对的 64 KB 块数（目标 256） */
extern volatile uint32_t g_qspi_cmp_bytes;   /* 已比对的字节数（目标 65536） */
extern volatile uint32_t g_qspi_cmp_mismatch;/* XIP vs indirect 失配字节数（目标 0） */
extern volatile uint32_t g_qspi_first_bad;   /* 首个失配偏移（0xFFFFFFFF = 无） */
extern volatile uint32_t g_qspi_loop_ok;     /* 擦写回环：0=未跑 1=两次读都一致 2=不符 */
extern volatile uint32_t g_qspi_loop_w0;     /* 写入的第 1 个字（小端 4 字节） */
extern volatile uint32_t g_qspi_loop_r0;     /* indirect 读回的第 1 个字 */
extern volatile uint32_t g_qspi_loop_x0;     /* 重进映射后 XIP 读回的第 1 个字 */
extern volatile uint32_t g_qspi_erase_cnt;   /* 本工程执行的扇区擦除次数 */
extern volatile uint32_t g_qspi_busy_snap;   /* 最近一次超时瞬间的 QUADSPI->SR */
extern volatile uint32_t g_qspi_err_cnt;     /* indirect 读失败次数 */

#endif /* QSPI_PORT_H */
