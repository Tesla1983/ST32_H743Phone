/* ===========================================================================
 * 阶段 4：W25Q128 QUADSPI 接入实现（indirect + memory-mapped XIP）
 *
 * 命令层与早期 Rust 参照工程的 norflash 驱动同源（那套在同一块板上
 * 实测通过），这里按本工程的 C + HAL 环境重写，并把计划书 §6.2 的三个坑逐条落实。
 *
 * ★计划书 §6.2 的三个必踩坑，逐条对应到本文件的实现★
 *   ① 片选必须自己配：`qspi_pins_init()` 里显式配 PB10 → AF9。
 *   ② 数据寄存器按 8 位访问：`qspi_read()` / `qspi_write_data()` 用
 *      `*(volatile uint8_t *)&QUADSPI->DR`，绝不用 32 位访问。
 *   ③ 事务一次配完，顺序 DLR → CCR → AR：见 `qspi_config_xfer()`。
 *
 * 额外纪律（与 FMC/Touch 一致）：**所有等待都有上限**。厂商源码里是死等，
 * 片选悬空/芯片虚焊时 BUSY 永不清、FIFO 永远空，会把固件永久卡在初始化里
 * —— 外部表现和"板子坏了"一模一样。这里一律有超时，失败往上返回错误码。
 * =========================================================================== */

#include "qspi_port.h"
#include "stm32h7xx_hal.h"
#include <string.h>
#include "stack_wm.h"

/* ===================== 指令表（厂商 norflash.h 原样）===================== */
#define CMD_WRITE_ENABLE      0x06u
#define CMD_WRITE_DISABLE     0x04u
#define CMD_READ_SR1          0x05u
#define CMD_READ_SR2          0x35u
#define CMD_WRITE_SR1         0x01u
#define CMD_WRITE_SR2         0x31u
#define CMD_FAST_READ_QUAD    0xEBu
#define CMD_PAGE_PROGRAM_QUAD 0x32u
#define CMD_SECTOR_ERASE      0x20u
/* P2 探测：W25Q128JV 的 Erase/Program Suspend(75h) / Resume(7Ah)。
 * 挂起期间芯片允许读命令与读状态寄存器，禁止写/擦除 ⇒ 理论上可恢复 XIP 渲染。 */
#define CMD_ERASE_SUSPEND     0x75u
#define CMD_ERASE_RESUME      0x7Au
#define PROBE_SECTOR_ADDR     0x00FFF000u   /* §6.4 约定留空的最后 4 KB 扇区 */
#define CMD_MANUF_DEVICE_ID   0x90u
#define CMD_JEDEC_ID          0x9Fu
#define CMD_EXIT_QPI          0xFFu
#define CMD_READ_DATA         0x03u    /* 单线读，链路体检用 */

/* ===================== 位域（照 CMSIS stm32h743xx.h 核对）=====================
 * QUADSPI_CCR：INSTRUCTION[7:0] IMODE[9:8] ADMODE[11:10] ADSIZE[13:12]
 *              ABMODE[15:14] ABSIZE[17:16] DCYC[22:18](5 位) DMODE[25:24]
 *              FMODE[27:26] DHHC[30] DDRM[31]
 * QUADSPI_DCR：CKMODE[0] CSHT[10:8] FSIZE[20:16]
 * QUADSPI_CR ：EN[0] ABORT[1] TCEN[3] SSHIFT[4] DFM[6] FTHRES[12:8] PRESCALER[31:24]
 * QUADSPI_SR ：TCF[1] BUSY[5] FLEVEL[13:8]
 * QUADSPI_FCR：CTCF[1] 等
 * ===================================================================== */

/* CR：使能 + 采样移半周期(SSHIFT) + FIFO 阈值 4 + 预分频 1。
 * 预分频 1 ⇒ QSPI CLK = qspi_ker_ck / (1+1) = HCLK3(200MHz)/2 = 100MHz
 * （W25Q128 上限 133MHz；厂商例程同值）。
 * 注意：RCC_D1CCIPR.QUADSPISEL 复位值是 0 = hclk3，本工程没改过它，
 *       所以 qspi_ker_ck = HCLK3 = 200MHz。运行时把该字段读进 g_qspi_ker_sel 复核。 */
#define QSPI_CR_VAL   (QUADSPI_CR_EN | (1u << QUADSPI_CR_SSHIFT_Pos) | \
                       (4u << QUADSPI_CR_FTHRES_Pos) | (1u << QUADSPI_CR_PRESCALER_Pos))

/* DCR：CKMode=1(Mode3，空闲 CLK 高) + CSHT=5(片选高 5 周期) + FSIZE=23(2^24=16MB) */
#define QSPI_DCR_VAL  (QUADSPI_DCR_CKMODE | (5u << QUADSPI_DCR_CSHT_Pos) | \
                       (23u << QUADSPI_DCR_FSIZE_Pos))

/* 超时上限（@400MHz 这类循环约 4 周期一次）
 *   快：≈17ms，够跑完任意一条 QSPI 事务
 *   忙：≈830ms，覆盖扇区擦除（典型 45ms，最大 400ms） */
#define WAIT_FAST_LOOPS  2000000u
#define WAIT_BUSY_LOOPS  100000000u

#define PAGE_SIZE        256u
#define SECTOR_SIZE      4096u
#define ADDR_WIDTH_24BIT 2u          /* ADSIZE 编码：2 = 24 位 */

/* 验收用的抽样块大小 / 块数：全 16MB 覆盖，每块首 256B → 共比对 64KB */
#define VERIFY_CHUNK     256u
#define VERIFY_BLOCK     0x10000u    /* 64KB */
#define VERIFY_BLOCKS    (QSPI_XIP_SIZE / VERIFY_BLOCK)   /* = 256 */

/* 擦写回环落点：字体区尾部的空闲扇区（见 qspi_port.h 的布局说明）。
 * ⚠ 特意**不用** §6.4 指定的"最后扇区 0x00FFF000" —— 那里计划书明确要求留空
 *   （早期参照工程的自检在用），本工程遵循该约定避开。 */
#define VERIFY_LOOP_ADDR QSPI_VERIFY_LOOP_ADDR

/* ===================== 诊断量 ===================== */
volatile uint32_t g_qspi_rc           = 99;
volatile uint32_t g_qspi_jedec        = 0;
volatile uint32_t g_qspi_id90         = 0;
volatile uint32_t g_qspi_sr_snap      = 0;
volatile uint32_t g_qspi_cr           = 0;
volatile uint32_t g_qspi_dcr          = 0;
volatile uint32_t g_qspi_ker_sel      = 0xFFFFFFFFu;
volatile uint32_t g_qspi_mm_ok        = 0;
volatile uint32_t g_qspi_verify_rc    = 0xFFFFFFFFu;
volatile uint32_t g_qspi_cmp_blocks   = 0;
volatile uint32_t g_qspi_cmp_bytes    = 0;
volatile uint32_t g_qspi_cmp_mismatch = 0;
volatile uint32_t g_qspi_first_bad    = 0xFFFFFFFFu;
volatile uint32_t g_qspi_loop_ok      = 0;
volatile uint32_t g_qspi_loop_w0      = 0;
volatile uint32_t g_qspi_loop_r0      = 0;
volatile uint32_t g_qspi_loop_x0      = 0;
volatile uint32_t g_qspi_erase_cnt    = 0;
volatile uint32_t g_qspi_busy_snap    = 0;
volatile uint32_t g_qspi_err_cnt      = 0;

/* ---- 写扇区分段耗时（P1-C，2026-12-18）----
 * 为什么量它：分片导入的单拍上限 = 一次 qspi_write（4 KB 读-改-擦-写回）。
 * 板上最坏拍到过 ~98 ms > 音频环余量 ≈84 ms；只看到总时长分不清是
 * "读 4 KB / 扇区擦除 / 16 页编程"哪一段出的尖峰，所以分段各记 last+max。
 * 除数是 HCLK 400 MHz（同 main.c 的 g_dwt_hz）。SAT 换算为 ms。 */
#define QSPI_CYC_PER_MS 400000u
volatile uint32_t g_qspi_wr_ms_total_last = 0;
volatile uint32_t g_qspi_wr_ms_total_max  = 0;
volatile uint32_t g_qspi_wr_ms_read_max   = 0;
volatile uint32_t g_qspi_wr_ms_erase_max  = 0;
volatile uint32_t g_qspi_wr_ms_prog_max   = 0;
volatile uint32_t g_qspi_wr_ms_erase_last = 0;
volatile uint32_t g_qspi_wr_ms_prog_last  = 0;
volatile uint32_t g_qspi_wr_erase_cnt     = 0;
volatile uint32_t g_qspi_wr_noerase_cnt   = 0;   /* P2：页编程可达而跳过擦除的次数 */
volatile uint32_t g_qspi_wr_ms_max_at     = 0;   /* 最坏那次：读/擦/写各自的 ms */
volatile uint32_t g_qspi_wr_max_read      = 0;
volatile uint32_t g_qspi_wr_max_erase     = 0;
volatile uint32_t g_qspi_wr_max_prog      = 0;

/* ---- P2 擦除挂起探测诊断量（见 qspi_port.h 说明）---- */
volatile uint32_t g_qspi_sus_probe     = 0;
volatile uint32_t g_qspi_sus_cnt       = 0;
volatile uint32_t g_qspi_sus_rc        = 0;
volatile uint32_t g_qspi_sus_sr1       = 0;
volatile uint32_t g_qspi_sus_sr2       = 0;
volatile uint32_t g_qspi_sus_xip_bad   = 0;
volatile uint32_t g_qspi_sus_xip_us    = 0;
volatile uint32_t g_qspi_sus_resume_ms = 0;
volatile uint32_t g_qspi_sus_erase_ff  = 0;
volatile uint32_t g_qspi_sus_pre_ff    = 0;
volatile uint32_t g_qspi_sus_addr      = 0;
volatile uint32_t g_qspi_sus_mode      = 0;
volatile uint32_t g_qspi_sus_resume_seen = 0; /* 0x7A 后 SR1.BUSY 曾置位 = 1 */
volatile uint32_t g_qspi_sus_final_sus  = 0; /* 清理后 SR2.SUS，必须为 0 */
volatile uint32_t g_qspi_sus_final_busy = 0xFFu; /* 清理后 SR1.BUSY，必须为 0 */
volatile uint32_t g_qspi_sus_pattern_ok = 0; /* 擦前已知图案编程/读回均正确 = 1 */
volatile uint32_t g_qspi_sus_defer_cnt  = 0; /* 因写路径忙而延迟消费的次数 */
volatile uint32_t g_qspi_sus_inject     = 0; /* 诊断注入位：bit8=enter_mmap失败 bit9=Resume失败 bit10=状态读失败 bit11=exit_mmap失败 bit12=BUSY不清 */
volatile uint32_t g_qspi_fault_latch    = 0; /* 1=芯片状态未知，拒绝 mmap 并请求受控复位 */
volatile uint32_t g_qspi_fault_at_ms    = 0; /* 故障锁存时刻（HAL_GetTick） */
volatile uint32_t g_qspi_fault_reason   = 0; /* 首次锁存原因码（见 qspi_port.h） */
volatile uint32_t g_qspi_boot_sus_cnt   = 0; /* 启动时发现 Flash 遗留 SUS=1 的次数 */
volatile uint32_t g_qspi_boot_sus_rc    = 0; /* 0=未发现/恢复成功；>0=恢复失败 */
volatile uint32_t g_qspi_ab_windows = 0;     /* 分时 Resume 窗口数 */
volatile uint32_t g_qspi_ab_total_ms = 0;    /* 从首次 Resume 到擦除完成的总耗时 */
volatile uint32_t g_qspi_ab_max_win_us = 0;  /* 单窗口最大阻塞 */
volatile uint32_t g_qspi_ab_xip_bad = 0;     /* 分时窗口内 XIP 读失配 */

static uint32_t qspi_cyc_ms(uint32_t cyc)
{
    return cyc / QSPI_CYC_PER_MS;
}

/* 读写回环共用的两块 256B 缓冲 + 整扇区暂存（写前"读-改-擦-写回"要用） */
static uint8_t s_ind[VERIFY_CHUNK];
static uint8_t s_xip[VERIFY_CHUNK];
static uint8_t s_sector[SECTOR_SIZE];

/* 分段写状态（qspi_write_begin → qspi_write_prog）：待页编程的扇区号。 */
static uint32_t s_split_busy   = 0u;
static uint32_t s_split_sector = 0u;

/* 当前是否处于 memory-mapped 模式。indirect 操作前会自动退出映射，
 * 避免"映射模式下发 indirect 命令"这种必错的用法。 */
static uint32_t s_in_mmap = 0;

/* ===================== 引脚与时钟 ===================== */

static void qspi_pins_init(void)
{
    GPIO_InitTypeDef g;

    __HAL_RCC_GPIOB_CLK_ENABLE();
    __HAL_RCC_GPIOD_CLK_ENABLE();
    __HAL_RCC_GPIOE_CLK_ENABLE();

    g.Mode      = GPIO_MODE_AF_PP;
    g.Pull      = GPIO_PULLUP;
    g.Speed     = GPIO_SPEED_FREQ_VERY_HIGH;
    g.Alternate = GPIO_AF9_QUADSPI;

    /* CLK = PB2, NCS = PB10
     * ★坑 ①★ NCS 就是这里配的 —— HAL 的 QSPI 初始化**不含片选**，
     *   漏掉它片选悬空，读回永远是 0xFF。 */
    g.Pin = GPIO_PIN_2 | GPIO_PIN_10;
    HAL_GPIO_Init(GPIOB, &g);

    /* IO0 = PD11, IO1 = PD12, IO3 = PD13 */
    g.Pin = GPIO_PIN_11 | GPIO_PIN_12 | GPIO_PIN_13;
    HAL_GPIO_Init(GPIOD, &g);

    /* IO2 = PE2 */
    g.Pin = GPIO_PIN_2;
    HAL_GPIO_Init(GPIOE, &g);
}

/* ===================== 收发三件套 ===================== */

static int qspi_wait_idle(void)
{
    uint32_t guard = WAIT_FAST_LOOPS;

    while ((QUADSPI->SR & QUADSPI_SR_BUSY) != 0u)
    {
        if (--guard == 0u)
        {
            g_qspi_busy_snap = QUADSPI->SR;
            return QSPI_ERR_COMM;
        }
    }
    return QSPI_OK;
}

static int qspi_wait_done(void)
{
    uint32_t guard = WAIT_FAST_LOOPS;

    while ((QUADSPI->SR & QUADSPI_SR_TCF) == 0u)
    {
        if (--guard == 0u)
        {
            g_qspi_busy_snap = QUADSPI->SR;
            return QSPI_ERR_COMM;
        }
    }
    QUADSPI->FCR = QUADSPI_FCR_CTCF;
    return QSPI_OK;
}

/* 超时收尾：记录 SR 并中止事务。不中止的话外设会一直 BUSY，后面每步都跟着超时。 */
static void qspi_unwedge(void)
{
    uint32_t guard = WAIT_FAST_LOOPS;

    g_qspi_busy_snap = QUADSPI->SR;
    QUADSPI->CR |= QUADSPI_CR_ABORT;
    while (((QUADSPI->SR & QUADSPI_SR_BUSY) != 0u) || ((QUADSPI->CR & QUADSPI_CR_ABORT) != 0u))
    {
        if (--guard == 0u)
        {
            break;
        }
    }
    QUADSPI->FCR = QUADSPI_FCR_CTCF | QUADSPI_FCR_CTEF | QUADSPI_FCR_CSMF | QUADSPI_FCR_CTOF;
}

/**
 * 配置并启动一次事务 —— **一次写完，顺序 DLR → CCR → AR**（★坑 ③★）。
 *
 * 照 HAL 的 QSPI_Config()：先把长度写进 DLR，再写 CCR（含 FMODE，**这一写就启动事务**），
 * 有地址阶段的话最后写 AR。
 * 早先把"配命令"和"配长度"拆成两步，结果是**所有不带地址的事务都通、带 24 位地址的
 * 全不启动**（超时瞬间 SR 里 BUSY=0 且 TCF=0）。
 *
 * mode 位域：bit[1:0] 指令线数 / bit[3:2] 地址线数 / bit[5:4] 地址位宽 / bit[7:6] 数据线数
 * len  = 数据阶段字节数（0 = 无数据阶段，此时不动 DLR）
 * fmode= 0b00 间接写 / 0b01 间接读
 */
static void qspi_config_xfer(uint8_t cmd, uint32_t addr, uint8_t mode, uint8_t dmcycle,
                             uint32_t fmode, uint32_t len)
{
    if (len > 0u)
    {
        QUADSPI->DLR = len - 1u;
    }

    QUADSPI->CCR = (fmode                     << QUADSPI_CCR_FMODE_Pos)     |
                   ((uint32_t)((mode >> 6) & 0x03u) << QUADSPI_CCR_DMODE_Pos)    |
                   ((uint32_t)(dmcycle & 0x1Fu)     << QUADSPI_CCR_DCYC_Pos)     |
                   ((uint32_t)((mode >> 4) & 0x03u) << QUADSPI_CCR_ADSIZE_Pos)   |
                   ((uint32_t)((mode >> 2) & 0x03u) << QUADSPI_CCR_ADMODE_Pos)   |
                   ((uint32_t)((mode >> 0) & 0x03u) << QUADSPI_CCR_IMODE_Pos)    |
                   ((uint32_t)cmd);

    if (((mode >> 2) & 0x03u) != 0u)
    {
        QUADSPI->AR = addr;
    }
}

/* 只发命令、无数据阶段。无数据阶段时配置写完事务立即启动，所以要等 TC 并清标志。 */
static int qspi_send_cmd(uint8_t cmd, uint32_t addr, uint8_t mode, uint8_t dmcycle)
{
    int rc = qspi_wait_idle();
    if (rc != QSPI_OK) { qspi_unwedge(); return rc; }

    qspi_config_xfer(cmd, addr, mode, dmcycle, 0x0u, 0u);

    rc = qspi_wait_done();
    if (rc != QSPI_OK) { qspi_unwedge(); }
    return rc;
}

/* 发命令并读 len 字节。 */
static int qspi_read_data(uint8_t cmd, uint32_t addr, uint8_t mode, uint8_t dmcycle,
                          uint8_t *buf, uint32_t len)
{
    uint32_t i;
    volatile uint8_t *dr8 = (volatile uint8_t *)&QUADSPI->DR;
    int rc = qspi_wait_idle();

    if (rc != QSPI_OK) { qspi_unwedge(); return rc; }

    /* FMODE=01 间接读，这一写就启动事务 */
    qspi_config_xfer(cmd, addr, mode, dmcycle, 0x1u, len);

    /* ★坑 ②★ 必须按 8 位访问 DR。FIFO 是按访问宽度弹数据的：
     * 一次 32 位读会弹走 4 个字节而我只取 1 个，剩下 3 个丢掉，
     * 现象是"第一个字节对、后面全超时"。 */
    for (i = 0; i < len; i++)
    {
        uint32_t guard = WAIT_FAST_LOOPS;

        while ((QUADSPI->SR & QUADSPI_SR_FLEVEL) == 0u)   /* FIFO 里有货才读 */
        {
            if (--guard == 0u)
            {
                qspi_unwedge();
                return QSPI_ERR_COMM;
            }
        }
        buf[i] = *dr8;
    }

    rc = qspi_wait_done();
    if (rc != QSPI_OK) { qspi_unwedge(); }
    return rc;
}

/* 发命令并写 len 字节（长度由 DLR 决定，中途不能改，所以整段一次配好）。 */
static int qspi_write_data(uint8_t cmd, uint32_t addr, uint8_t mode, uint8_t dmcycle,
                           const uint8_t *buf, uint32_t len)
{
    uint32_t i;
    volatile uint8_t *dr8 = (volatile uint8_t *)&QUADSPI->DR;
    int rc = qspi_wait_idle();

    if (rc != QSPI_OK) { qspi_unwedge(); return rc; }

    qspi_config_xfer(cmd, addr, mode, dmcycle, 0x0u, len);

    /* 同理按 8 位写：32 位写会一次塞 4 个字节，长度就不对了 */
    for (i = 0; i < len; i++)
    {
        uint32_t guard = WAIT_FAST_LOOPS;

        while ((QUADSPI->SR & QUADSPI_SR_FLEVEL) >= (32u << QUADSPI_SR_FLEVEL_Pos))
        {
            if (--guard == 0u)
            {
                qspi_unwedge();
                return QSPI_ERR_COMM;
            }
        }
        *dr8 = buf[i];
    }

    rc = qspi_wait_done();
    if (rc != QSPI_OK) { qspi_unwedge(); }
    return rc;
}

/* ===================== W25Q128 命令层 ===================== */

static uint8_t qspi_read_sr(uint8_t regno)
{
    uint8_t cmd = (regno == 2u) ? CMD_READ_SR2 : CMD_READ_SR1;
    uint8_t one = 0xFFu;

    /* 指令 1 线 + 无地址 + **数据 1 线**（DMODE = 0b01 → 模式码的 bit6 必须为 1）。
     * ⚠ 这里写错过一次：DMODE 落在 bit[7:6]，写成 (0u << 6) 就是"无数据阶段"，
     *   而函数却按"间接读 1 字节"配了 FMODE=01 + DLR=0 ⇒ 控制器等一个永远采不到的
     *   数据阶段，**BUSY 一直为 1、FLEVEL 一直为 0**，所有读状态/读 ID 全超时。
     *   现象与"片选悬空"一模一样，极易误判成硬件问题。 */
    if (qspi_read_data(cmd, 0u, (1u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u, &one, 1u) != QSPI_OK)
    {
        return 0xFFu;      /* 通信失败：数据线全高，语义一致 */
    }
    return one;
}

static int qspi_write_sr(uint8_t regno, uint8_t sr)
{
    uint8_t cmd = (regno == 2u) ? CMD_WRITE_SR2 : CMD_WRITE_SR1;

    if (qspi_send_cmd(CMD_WRITE_ENABLE, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u) != QSPI_OK)
    {
        return QSPI_ERR_COMM;
    }
    /* 写状态寄存器：单线指令 + 无地址 + **单线数据**（同上，bit6 必须为 1） */
    return qspi_write_data(cmd, 0u, (1u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u, &sr, 1u);
}

static int qspi_wait_busy(void)
{
    uint32_t guard = WAIT_BUSY_LOOPS;

    while ((qspi_read_sr(1u) & 0x01u) == 0x01u)
    {
        if (--guard == 0u)
        {
            return QSPI_ERR_COMM;
        }
    }
    return (qspi_read_sr(1u) != 0xFFu) ? QSPI_OK : QSPI_ERR_COMM;
}

static int qspi_exit_qpi(void)
{
    /* 4 线发 0xFF。芯片若本来就工作在标准 SPI，这串在 DI 上是全 1 = 空操作，无害。 */
    return qspi_send_cmd(CMD_EXIT_QPI, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (3u << 0), 0u);
}

/* 置 QE（状态寄存器 2 的 bit1）。不置这一位 IO2/IO3 不当数据线用，四线读必失败。 */
static int qspi_qe_enable(void)
{
    uint8_t sr1 = qspi_read_sr(1u);
    uint8_t sr2 = qspi_read_sr(2u);

    g_qspi_sr_snap = (uint32_t)sr1 | ((uint32_t)sr2 << 8);

    if ((sr1 == 0xFFu) && (sr2 == 0xFFu))
    {
        return QSPI_ERR_COMM;      /* 两条读状态都超时 ⇒ 链路不通 */
    }
    if ((sr2 & 0x02u) == 0u)
    {
        return qspi_write_sr(2u, (uint8_t)(sr2 | 0x02u));
    }
    return QSPI_OK;
}

/* 0x9F 读 JEDEC ID（3 字节，不需要地址）。比 0x90 更通用，做首选判据。 */
static uint32_t qspi_read_jedec(void)
{
    uint8_t b[3] = {0u, 0u, 0u};

    /* 单线指令 + 无地址 + **单线数据 3 字节**（bit6 必须为 1，理由同 read_sr） */
    if (qspi_read_data(CMD_JEDEC_ID, 0u, (1u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u, b, 3u) != QSPI_OK)
    {
        return 0u;
    }
    return ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | (uint32_t)b[2];
}

/* 0x90 读厂商/器件 ID（2 字节，带 24 位地址 0）。厂商例程用的就是这条。 */
static uint16_t qspi_read_id90(void)
{
    uint8_t b[2] = {0u, 0u};

    if (qspi_read_data(CMD_MANUF_DEVICE_ID, 0u,
                       (1u << 6) | (2u << 4) | (1u << 2) | (1u << 0), 0u, b, 2u) != QSPI_OK)
    {
        return 0u;
    }
    return (uint16_t)(((uint16_t)b[0] << 8) | (uint16_t)b[1]);
}

/* ===================== indirect 读写（对外）===================== */

/* 置锁存但绝不再调用可能失败的总线操作（供 exit_mmap 超时自身使用，避免递归）。 */
static void qspi_latch_raw(uint32_t reason)
{
    if (g_qspi_fault_latch == 0u)
    {
        g_qspi_fault_reason = reason;
        g_qspi_fault_at_ms  = HAL_GetTick();
        g_qspi_fault_latch  = 1u;
    }
}

/* R9-03：统一故障入口。首次置位记原因；尝试退出映射（失败关闭，若退出本身
 * 超时由 qspi_latch_raw 保底，且不覆盖调用方的首次原因）。 */
void qspi_fault_set(uint32_t reason)
{
    uint32_t first = 0u;
    if (g_qspi_fault_latch == 0u)
    {
        first = 1u;
        g_qspi_fault_reason = reason;
        g_qspi_fault_at_ms  = HAL_GetTick();
        g_qspi_fault_latch  = 1u;
    }
    if (s_in_mmap != 0u)
    {
        (void)qspi_exit_mmap();
    }
    if (first != 0u) { g_qspi_fault_reason = reason; }
}

static int qspi_ensure_indirect(void)
{
    if (g_qspi_fault_latch != 0u) { return QSPI_ERR_STATE; }
    if (s_in_mmap != 0u)
    {
        return qspi_exit_mmap();
    }
    return QSPI_OK;
}

int qspi_read(uint8_t *buf, uint32_t addr, uint32_t len)
{
    int rc;

    if ((buf == NULL) || (len == 0u) || (addr + len > QSPI_XIP_SIZE))
    {
        return QSPI_ERR_PARAM;
    }
    rc = qspi_ensure_indirect();
    if (rc != QSPI_OK) { return rc; }

    /* 0xEB 快速四线读：指令 1 线 + 地址 4 线(24 位) + 6 空周期 + 数据 4 线 */
    rc = qspi_read_data(CMD_FAST_READ_QUAD, addr,
                        (3u << 6) | (ADDR_WIDTH_24BIT << 4) | (3u << 2) | (1u << 0),
                        6u, buf, len);
    if (rc != QSPI_OK) { g_qspi_err_cnt++; }
    return rc;
}

int qspi_erase_sector(uint32_t sector)
{
    int rc;

    if (sector >= (QSPI_XIP_SIZE / SECTOR_SIZE)) { return QSPI_ERR_PARAM; }
    rc = qspi_ensure_indirect();
    if (rc != QSPI_OK) { return rc; }

    /* 指令 1 线 + 地址 1 线(24 位) + 无数据 */
    rc = qspi_send_cmd(CMD_WRITE_ENABLE, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
    if (rc == QSPI_OK) { rc = qspi_wait_busy(); }
    if (rc == QSPI_OK)
    {
        rc = qspi_send_cmd(CMD_SECTOR_ERASE, sector * SECTOR_SIZE,
                           (0u << 6) | (ADDR_WIDTH_24BIT << 4) | (1u << 2) | (1u << 0), 0u);
    }
    if (rc == QSPI_OK) { rc = qspi_wait_busy(); }

    if (rc == QSPI_OK) { g_qspi_erase_cnt++; }
    return rc;
}

/* 页内写（<=256 B，不跨页） */
static int qspi_write_page(const uint8_t *buf, uint32_t addr)
{
    int rc = qspi_send_cmd(CMD_WRITE_ENABLE, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);

    if (rc != QSPI_OK) { return rc; }

    /* 0x32 四线页写：指令 1 线 + 地址 4 线 + 数据 4 线，无空周期 */
    rc = qspi_write_data(CMD_PAGE_PROGRAM_QUAD, addr,
                         (3u << 6) | (ADDR_WIDTH_24BIT << 4) | (1u << 2) | (1u << 0), 0u, buf, PAGE_SIZE);
    if (rc != QSPI_OK) { return rc; }

    return qspi_wait_busy();
}

/* 自动换页的连续写（不带擦除） */
static int qspi_write_nocheck(const uint8_t *buf, uint32_t addr, uint32_t len)
{
    uint32_t done = 0u;

    while (done < len)
    {
        uint32_t page_left = PAGE_SIZE - ((addr + done) % PAGE_SIZE);
        uint32_t n = len - done;
        uint8_t page[PAGE_SIZE];
        uint32_t i;
        int rc;

        if (n > page_left) { n = page_left; }

        /* 页写固定按整页长度发（DLR 由数据阶段长度决定，这里补齐 0xFF） */
        for (i = 0u; i < PAGE_SIZE; i++)
        {
            page[i] = (i < n) ? buf[done + i] : 0xFFu;
        }
        rc = qspi_write_page(page, addr + done);
        if (rc != QSPI_OK) { return rc; }

        done += n;
    }
    return QSPI_OK;
}

/* 完整写：SPI Flash 只能把 1 写成 0，改任意字节必须整扇区"读-改-擦-写回"。 */
int qspi_write(const uint8_t *buf, uint32_t addr, uint32_t len)
{
    uint32_t a = addr;
    uint32_t rest = len;
    uint32_t t_all = DWT->CYCCNT;
    uint32_t rd_ms = 0u, er_ms = 0u, pr_ms = 0u;
    uint32_t t0;

    if ((buf == NULL) || (len == 0u) || (addr + len > QSPI_XIP_SIZE))
    {
        return QSPI_ERR_PARAM;
    }
    if (s_split_busy != 0u) { return QSPI_ERR_STATE; }
    if (qspi_ensure_indirect() != QSPI_OK) { return QSPI_ERR_STATE; }

    while (rest > 0u)
    {
        uint32_t sector = a / SECTOR_SIZE;
        uint32_t off    = a % SECTOR_SIZE;
        uint32_t n      = SECTOR_SIZE - off;
        uint32_t i;
        int need_erase = 0;
        int rc;

        if (n > rest) { n = rest; }

        /* 先读整扇区（擦完就全是 0xFF 了，必须用擦除前这份，否则会丢掉扇区里其它数据） */
        t0 = DWT->CYCCNT;
        rc = qspi_read(s_sector, sector * SECTOR_SIZE, SECTOR_SIZE);
        rd_ms += qspi_cyc_ms(DWT->CYCCNT - t0);
        if (rc != QSPI_OK) { return rc; }

        for (i = 0u; i < n; i++)
        {
            if (s_sector[off + i] != buf[len - rest + i])
            {
                need_erase = 1;
                break;
            }
        }

        if (need_erase != 0)
        {
            for (i = 0u; i < n; i++)
            {
                s_sector[off + i] = buf[len - rest + i];
            }
            t0 = DWT->CYCCNT;
            rc = qspi_erase_sector(sector);
            er_ms += qspi_cyc_ms(DWT->CYCCNT - t0);
            if (rc != QSPI_OK) { return rc; }
            t0 = DWT->CYCCNT;
            rc = qspi_write_nocheck(s_sector, sector * SECTOR_SIZE, SECTOR_SIZE);
            pr_ms += qspi_cyc_ms(DWT->CYCCNT - t0);
            if (rc != QSPI_OK) { return rc; }
            g_qspi_wr_erase_cnt++;
        }
        /* 不需要擦除说明这段本来就是要写的内容，直接跳过 */

        a    += n;
        rest -= n;
    }

    {
        uint32_t tot = qspi_cyc_ms(DWT->CYCCNT - t_all);
        g_qspi_wr_ms_total_last = tot;
        g_qspi_wr_ms_erase_last = er_ms;
        g_qspi_wr_ms_prog_last  = pr_ms;
        if (er_ms > g_qspi_wr_ms_erase_max) { g_qspi_wr_ms_erase_max = er_ms; }
        if (pr_ms > g_qspi_wr_ms_prog_max)  { g_qspi_wr_ms_prog_max  = pr_ms; }
        if (rd_ms > g_qspi_wr_ms_read_max)  { g_qspi_wr_ms_read_max  = rd_ms; }
        if (tot > g_qspi_wr_ms_total_max)
        {
            g_qspi_wr_ms_total_max = tot;
            g_qspi_wr_ms_max_at    = 0;
            g_qspi_wr_max_read     = rd_ms;
            g_qspi_wr_max_erase    = er_ms;
            g_qspi_wr_max_prog     = pr_ms;
        }
    }
    return QSPI_OK;
}

/* ---- 分段写（见 qspi_port.h 说明）：begin 只读+比对+擦，prog 只页编程 ----
 * P2 精确化（2026-12-18）：NOR 页编程只能把 1 写成 0，因此只有**期望内容想把
 * 芯片里当前为 0 的位变回 1** 时才必须擦扇区。旧逻辑用"内容不同"判据，
 * 扇区已是 0xFF（或只补 0 位）时也会白擦 47~49 ms。改按位判据后这类情况
 * 直接进页编程；三种模式见 qspi_sector_write_mode()。 */
static uint32_t qspi_sector_write_mode(const uint8_t *chip, const uint8_t *want,
                                       uint32_t off, uint32_t len)
{
    uint32_t i, diff = 0u;
    for (i = 0u; i < len; i++)
    {
        if (chip[off + i] != want[i]) { diff = 1u; }
        if ((want[i] & (uint8_t)~chip[off + i]) != 0u) { return 2u; }  /* 需要 0→1 ⇒ 必须擦 */
    }
    return (diff != 0u) ? 1u : 0u;   /* 1 = 页编程可达；0 = 内容已相同 */
}

int qspi_write_begin(const uint8_t *buf, uint32_t addr, uint32_t len)
{
    uint32_t sector, off;
    uint32_t t0, rd_ms, er_ms;
    uint32_t mode;
    int rc;

    if ((buf == NULL) || (len == 0u) || (len > SECTOR_SIZE) ||
        (addr + len > QSPI_XIP_SIZE))
    {
        return -QSPI_ERR_PARAM;
    }
    if (((addr % SECTOR_SIZE) + len) > SECTOR_SIZE)
    {
        return -QSPI_ERR_PARAM;         /* 跨扇区：调用方应拆成两次 */
    }
    if (s_split_busy != 0u) { return -QSPI_ERR_STATE; }

    rc = qspi_ensure_indirect();
    if (rc != QSPI_OK) { return -rc; }

    sector = addr / SECTOR_SIZE;
    off    = addr % SECTOR_SIZE;

    t0 = DWT->CYCCNT;
    if ((off == 0u) && (len == SECTOR_SIZE))
    {
        /* 整扇覆盖：也要读一次现状，用来判断"能不能不擦直接页编程"。 */
        rc = qspi_read(s_sector, sector * SECTOR_SIZE, SECTOR_SIZE);
        rd_ms = qspi_cyc_ms(DWT->CYCCNT - t0);
        if (rd_ms > g_qspi_wr_ms_read_max) { g_qspi_wr_ms_read_max = rd_ms; }
        if (rc != QSPI_OK) { return -rc; }
        mode = qspi_sector_write_mode(s_sector, buf, 0u, SECTOR_SIZE);
    }
    else
    {
        rc = qspi_read(s_sector, sector * SECTOR_SIZE, SECTOR_SIZE);
        rd_ms = qspi_cyc_ms(DWT->CYCCNT - t0);
        if (rd_ms > g_qspi_wr_ms_read_max) { g_qspi_wr_ms_read_max = rd_ms; }
        if (rc != QSPI_OK) { return -rc; }
        mode = qspi_sector_write_mode(s_sector, buf, off, len);
        if (mode != 0u) { memcpy(s_sector + off, buf, len); }
    }
    if (mode == 0u) { return QSPI_OK; }      /* 内容已相同 ⇒ 无需写 */

    if (mode == 1u)
    {
        /* 页编程可达：不必擦 47~49 ms，直接锁存扇区待下一拍 prog 写回。 */
        if (off == 0u && len == SECTOR_SIZE) { memcpy(s_sector, buf, SECTOR_SIZE); }
        s_split_sector = sector;
        s_split_busy   = 1u;
        g_qspi_wr_noerase_cnt++;
        return 1;
    }

    if (off == 0u && len == SECTOR_SIZE) { memcpy(s_sector, buf, SECTOR_SIZE); }

    t0 = DWT->CYCCNT;
    rc = qspi_erase_sector(sector);
    er_ms = qspi_cyc_ms(DWT->CYCCNT - t0);
    g_qspi_wr_ms_erase_last = er_ms;
    if (er_ms > g_qspi_wr_ms_erase_max) { g_qspi_wr_ms_erase_max = er_ms; }
    if (rc != QSPI_OK) { return -rc; }

    s_split_sector = sector;
    s_split_busy   = 1u;
    return 1;
}

int qspi_write_prog(void)
{
    uint32_t t0, pr_ms;
    int rc;

    if (s_split_busy == 0u) { return -QSPI_ERR_STATE; }
    rc = qspi_ensure_indirect();
    if (rc != QSPI_OK) { s_split_busy = 0u; return -rc; }

    /* 老坑：刚做过大量 XIP 读就立刻间接命令会超时 ⇒ 退映射后先做一次小读探路 */
    {
        uint8_t probe;
        rc = qspi_read(&probe, s_split_sector * SECTOR_SIZE, 1u);
        if (rc != QSPI_OK) { s_split_busy = 0u; return -rc; }
    }

    t0 = DWT->CYCCNT;
    rc = qspi_write_nocheck(s_sector, s_split_sector * SECTOR_SIZE, SECTOR_SIZE);
    pr_ms = qspi_cyc_ms(DWT->CYCCNT - t0);
    g_qspi_wr_ms_prog_last = pr_ms;
    if (pr_ms > g_qspi_wr_ms_prog_max) { g_qspi_wr_ms_prog_max = pr_ms; }
    s_split_busy = 0u;
    return (rc == QSPI_OK) ? QSPI_OK : -rc;
}

void qspi_write_cancel(void)
{
    s_split_busy = 0u;
}

/* ===================== P2 擦除挂起探测（SWD 触发，不改主写路径）=====================
 *
 * 目的：回答"擦除 47~49 ms 单拍阻塞能不能靠 75h 挂起让 XIP 恢复"这个事实问题。
 * 序列：indirect 读参考 → WREN → 20h 发起擦除（**不等待芯片 BUSY**）→ 75h 挂起
 *       → 读 SR1/SR2 → enter_mmap → XIP 读常量区比对 → exit_mmap → 7Ah → wait_busy。
 *
 * 安全约束：
 *   · 从末端扇区往下扫 32 个候选，只用**整扇 4KB 全 0xFF** 的空闲扇区（实测
 *     0x00FFF000 已被早期自检写过，不能写死）；擦完仍全空，无需备份写回；
 *   · 只有确认 SR1.BUSY 已落（挂起成功）才允许 enter_mmap + XIP 读，否则宁可
 *     等擦除自然完成，避免"芯片 BUSY 时恢复映射"把 CPU 卡死在 XIP 读上；
 *   · 任何出口都按 SR2.SUS 显式 Resume，并验证 BUSY 置位/清零、SUS 清零后进 mmap；
 *   · s_split_busy 时必须拒绝探测，避免覆盖已锁存的 s_sector。
 * =========================================================================== */
static void qspi_sus_us_delay(uint32_t us)
{
    uint32_t start = DWT->CYCCNT;
    uint32_t span  = us * 400u;      /* HCLK 400 MHz ⇒ 400 cyc/us */
    while ((DWT->CYCCNT - start) < span) { }
}

/* 状态读取必须能区分"通信失败"与真实值 0xFF，供异常恢复判定。 */
static int qspi_read_status(uint8_t *sr1, uint8_t *sr2)
{
    return qspi_read_data(CMD_READ_SR1, 0u,
                          (1u << 6) | (0u << 4) | (0u << 2) | (1u << 0),
                          0u, sr1, 1u) == QSPI_OK
         && qspi_read_data(CMD_READ_SR2, 0u,
                          (1u << 6) | (0u << 4) | (0u << 2) | (1u << 0),
                          0u, sr2, 1u) == QSPI_OK ? QSPI_OK : QSPI_ERR_COMM;
}

static void qspi_sus_record_cleanup_error(uint32_t code)
{
    if (g_qspi_sus_rc == 0u) { g_qspi_sus_rc = code; }
}

/* 所有出口共用：SUS=1 时必须显式 Resume，不能把 BUSY=0 当成已恢复。
 * Resume 后先观察 BUSY 置位（证明命令被芯片接受），再等其清零并确认 SUS=0。 */
static void qspi_sus_finish(void)
{
    uint8_t sr1 = 0xFFu, sr2 = 0xFFu;
    uint32_t guard, attempt;
    uint32_t inj = g_qspi_sus_inject;
    int rc, safe = 0;

    /* 异常可能发生在 mmap 态（如 XIP 读失配/退出映射失败）：清理前必须先
     * 回到 indirect，否则状态寄存器命令会发在映射模式下，可能触发总线故障。 */
    if (qspi_exit_mmap() != QSPI_OK)
    {
        qspi_sus_record_cleanup_error(18u);
        qspi_latch_raw(18u);
        return;
    }

    /* 有限次状态收敛：读 SR → 必要时 Resume → 等 BUSY → 再读 SR。
     * 只有最后一次 SR 明确显示 BUSY=0/SUS=0 才允许恢复 XIP 映射。 */
    for (attempt = 0u; (attempt < 3u) && (safe == 0); attempt++)
    {
        if ((inj & 0x400u) != 0u) { rc = QSPI_ERR_COMM; }
        else { rc = qspi_read_status(&sr1, &sr2); }

        if (rc != QSPI_OK)
        {
            qspi_sus_record_cleanup_error(attempt == 0u ? 30u : 36u);
            continue;
        }

        if ((sr2 & 0x80u) != 0u)
        {
            if ((inj & 0x200u) == 0u)
            {
                rc = qspi_send_cmd(CMD_ERASE_RESUME, 0u,
                                   (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
            }
            else { rc = QSPI_ERR_COMM; }   /* 注入：Resume 命令失败 */
            if (rc != QSPI_OK) { qspi_sus_record_cleanup_error(31u); continue; }

            guard = WAIT_FAST_LOOPS;
            do
            {
                if ((inj & 0x400u) != 0u) { rc = QSPI_ERR_COMM; }
                else { rc = qspi_read_status(&sr1, &sr2); }
                if (rc != QSPI_OK) { qspi_sus_record_cleanup_error(32u); break; }
                if ((sr1 & 0x01u) != 0u) { g_qspi_sus_resume_seen = 1u; break; }
                if (--guard == 0u) { qspi_sus_record_cleanup_error(33u); break; }
            } while (1u);

            if ((rc == QSPI_OK) && (g_qspi_sus_resume_seen != 0u) &&
                ((inj & 0x1000u) == 0u))
            {
                if (qspi_wait_busy() != QSPI_OK) { qspi_sus_record_cleanup_error(34u); }
            }
            else if ((inj & 0x1000u) != 0u) { qspi_sus_record_cleanup_error(34u); }
            continue;                       /* 下一轮重新读最终状态 */
        }

        if ((sr1 & 0x01u) != 0u)
        {
            if (qspi_wait_busy() != QSPI_OK) { qspi_sus_record_cleanup_error(35u); }
            continue;
        }

        /* 模拟“状态仍不清”：用于验证失败关闭路径，不伪造真实芯片状态。 */
        if ((inj & 0x1000u) != 0u) { sr1 |= 0x01u; }
        g_qspi_sus_final_sus  = (sr2 >> 7) & 1u;
        g_qspi_sus_final_busy = (sr1 >> 0) & 1u;
        if ((g_qspi_sus_final_sus == 0u) && (g_qspi_sus_final_busy == 0u)) { safe = 1; }
        else { qspi_sus_record_cleanup_error(37u); }
    }

    if (safe == 0)
    {
        /* 失败关闭：芯片状态未知时绝不进入 mmap（QUADSPI BUSY≠Flash BUSY）。
         * 记录故障锁存，主循环延时后执行受控复位，由 qspi_port_init 重建映射。 */
        g_qspi_sus_final_sus  = 0xFFu;
        g_qspi_sus_final_busy = 0xFFu;
        g_qspi_sus_rc = 39u;   /* 失败关闭是最终结论，覆盖中间清理错误 */
        qspi_fault_set(39u);
        return;
    }

    if (((inj & 0x2000u) != 0u) || (qspi_enter_mmap() != QSPI_OK))
    {
        /* Flash 已安全但控制器映射未恢复：同样属于不可继续 XIP 的故障。 */
        qspi_sus_record_cleanup_error(38u);
        qspi_fault_set(38u);
    }
}

int qspi_split_write_busy(void)
{
    return (s_split_busy != 0u) ? 1 : 0;
}

int qspi_suspend_probe(uint32_t mode)
{
    uint8_t ref[64], now[64], sec[SECTOR_SIZE], pattern[64];
    uint32_t i, t0, probe_addr;
    uint8_t sr1, sr2;
    int rc;

    if (g_qspi_fault_latch != 0u) { return QSPI_ERR_STATE; } /* 状态未知，只允许受控复位恢复 */
    /* QSPI 层最终互斥：不得覆盖分段写锁存的 s_sector。 */
    if (s_split_busy != 0u) { g_qspi_sus_defer_cnt++; return QSPI_ERR_STATE; }

    g_qspi_sus_cnt++;
    g_qspi_sus_mode  = mode;
    g_qspi_sus_inject = ((mode & 0x80000000u) != 0u) ? 0u : (mode & 0x3F00u);
    g_qspi_sus_resume_seen = 0;
    g_qspi_sus_final_sus  = 0xFFu;
    g_qspi_sus_final_busy = 0xFFu;
    g_qspi_sus_pattern_ok = 0;
    g_qspi_sus_rc    = 0;
    g_qspi_sus_sr1   = 0;
    g_qspi_sus_sr2   = 0;
    g_qspi_sus_xip_bad   = 0;
    g_qspi_sus_xip_us    = 0;
    g_qspi_sus_resume_ms = 0;
    g_qspi_sus_erase_ff  = 0;
    g_qspi_sus_pre_ff    = 0;
    g_qspi_sus_addr      = 0;

    rc = qspi_ensure_indirect();
    if (rc != QSPI_OK) { g_qspi_sus_rc = 10u; goto out; }

    /* ① 参考值：字模区开头 64B（indirect 读），稍后 XIP 读要比对 */
    rc = qspi_read(ref, 0u, sizeof(ref));
    if (rc != QSPI_OK) { g_qspi_sus_rc = 11u; goto out; }

    /* ② 防破坏：从最后一扇区往下扫 32 个候选，选第一个**整扇 4KB 全 0xFF** 的。
     * 实测 0x00FFF000 并非空白（早期参照工程自检写过），故不能写死一个扇区；
     * 选中者本来全空，擦完仍全空 ⇒ 无需备份/写回，也不会动任何 XIP 常量或图库数据。 */
    {
        uint32_t k;
        probe_addr = 0u;
        for (k = 0u; k < 32u; k++)
        {
            uint32_t a = PROBE_SECTOR_ADDR - k * SECTOR_SIZE;
            uint32_t ff = 1u;
            rc = qspi_read(s_sector, a, SECTOR_SIZE);
            if (rc != QSPI_OK) { g_qspi_sus_rc = 19u; goto out; }
            for (i = 0u; i < SECTOR_SIZE; i++) { if (s_sector[i] != 0xFFu) { ff = 0u; break; } }
            if (ff != 0u) { probe_addr = a; break; }
        }
        g_qspi_sus_addr   = probe_addr;
        g_qspi_sus_pre_ff = (probe_addr != 0u) ? 1u : 0u;
        if (probe_addr == 0u) { g_qspi_sus_rc = 20u; goto out; }
    }

    /* ②b 先编程已知图案：原扇区整扇全 FF，可直接页编程，无需擦除。
     * 之后必须观察到擦前图案正确、擦后整扇全 FF，避免"本来全 FF"造成假通过。 */
    for (i = 0u; i < sizeof(pattern); i++)
    {
        pattern[i] = (uint8_t)((i * 37u) ^ 0x5Au);
    }
    rc = qspi_write_nocheck(pattern, probe_addr + 0x100u, sizeof(pattern));
    if (rc != QSPI_OK)
    {
        g_qspi_sus_rc = 25u;
        (void)qspi_erase_sector(probe_addr / SECTOR_SIZE); /* 失败则尽量恢复全 FF */
        goto out;
    }
    rc = qspi_read(sec, probe_addr + 0x100u, sizeof(pattern));
    if ((rc != QSPI_OK) || (memcmp(sec, pattern, sizeof(pattern)) != 0))
    {
        g_qspi_sus_rc = 26u;
        (void)qspi_erase_sector(probe_addr / SECTOR_SIZE);
        goto out;
    }
    g_qspi_sus_pattern_ok = 1u;

    /* ③ 发起擦除：只发命令，绝不 qspi_wait_busy()（等了就还是一拍 47ms） */
    rc = qspi_send_cmd(CMD_WRITE_ENABLE, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 13u; goto out; }
    rc = qspi_send_cmd(CMD_SECTOR_ERASE, probe_addr,
                       (0u << 6) | (ADDR_WIDTH_24BIT << 4) | (1u << 2) | (1u << 0), 0u);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 14u; goto out; }

    /* ④ 先有界等待芯片真正进入 BUSY，再发挂起：固定 100us 在个别板态下
     * 会早于 BUSY 置位，导致 75h 被忽略（rc=12）。 */
    {
        uint32_t busy_guard = 1000u;
        uint8_t bsr1, bsr2;
        do
        {
            rc = qspi_read_status(&bsr1, &bsr2);
            if (rc != QSPI_OK) { g_qspi_sus_rc = 27u; goto out; }
            if ((bsr1 & 0x01u) != 0u) { break; }
            qspi_sus_us_delay(10u);
        } while (--busy_guard != 0u);
        if ((bsr1 & 0x01u) == 0u) { g_qspi_sus_rc = 14u; goto out; }
    }
    rc = qspi_send_cmd(CMD_ERASE_SUSPEND, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 15u; goto out; }
    qspi_sus_us_delay(30u);
    if ((mode & 0x400u) != 0u) { g_qspi_sus_rc = 27u; goto out; } /* 注入状态读失败 */
    rc = qspi_read_status(&sr1, &sr2);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 27u; goto out; }
    g_qspi_sus_sr1 = sr1;
    g_qspi_sus_sr2 = sr2;

    if (((sr1 & 0x01u) != 0u) || ((sr2 & 0x80u) == 0u))
    {
        g_qspi_sus_rc = 12u; goto out; /* BUSY 未落或 SUS 未置位 ⇒ 挂起失败 */
    }

    /* mode bit8：显式模拟"挂起后进入映射失败"，验证 out 清理仍会 Resume。
     * 仅诊断钩子使用，不进入任何业务写路径。 */
    if ((mode & 0x100u) != 0u) { g_qspi_sus_rc = 16u; goto out; }

    /* ⑤ 挂起期间恢复 XIP 并读 64B：这是"能否边擦边渲染"的关键证据 */
    rc = qspi_enter_mmap();
    if (rc != QSPI_OK) { g_qspi_sus_rc = 16u; goto out; }
    {
        volatile uint8_t *xip = (volatile uint8_t *)QSPI_XIP_BASE;
        t0 = DWT->CYCCNT;
        for (i = 0u; i < sizeof(now); i++) { now[i] = xip[i]; }
        g_qspi_sus_xip_us = (DWT->CYCCNT - t0) / 400u;
    }
    for (i = 0u; i < sizeof(now); i++) { if (now[i] != ref[i]) { g_qspi_sus_xip_bad++; } }
    if (g_qspi_sus_xip_bad != 0u) { g_qspi_sus_rc = 17u; }

    /* ⑤b A/B 分时 Resume（仅诊断）：mode bit16 启用，W=bit[15:8] ms。
     * 只量擦除状态机的真实吞吐/窗口耗时，不在窗口间切换 mmap；
     * 渲染可读性由 ⑤ 的单次 XIP 读证明，本钩子不改业务写路径。 */
    if ((mode & 0x80000000u) != 0u)
    {
        uint32_t w_ms = (mode >> 16) & 0xFFu;
        uint32_t ab_t0 = DWT->CYCCNT, win_t0, win_us, guard;
        uint32_t windows = 0u, done_erase = 0u;
        g_qspi_ab_windows = 0u;
        g_qspi_ab_total_ms = 0u;
        g_qspi_ab_max_win_us = 0u;
        g_qspi_ab_xip_bad = 0u;

        if (qspi_exit_mmap() != QSPI_OK) { g_qspi_sus_rc = 18u; goto out; }
        while ((windows < 64u) && (done_erase == 0u))
        {
            win_t0 = DWT->CYCCNT;
            if (qspi_send_cmd(CMD_ERASE_RESUME, 0u,
                              (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u) != QSPI_OK)
            {
                g_qspi_sus_rc = 21u; goto out;
            }
            g_qspi_sus_resume_seen = 1u;
            if (w_ms == 0u)
            {
                if (qspi_wait_busy() != QSPI_OK) { g_qspi_sus_rc = 22u; goto out; }
                done_erase = 1u;
            }
            else
            {
                guard = w_ms * 400000u;
                while ((DWT->CYCCNT - win_t0) < guard)
                {
                    if (qspi_read_status(&sr1, &sr2) != QSPI_OK) { g_qspi_sus_rc = 27u; goto out; }
                    if ((sr1 & 0x01u) == 0u) { done_erase = 1u; break; }
                }
                if (done_erase == 0u)
                {
                    if (qspi_send_cmd(CMD_ERASE_SUSPEND, 0u,
                                      (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u) != QSPI_OK)
                    {
                        g_qspi_sus_rc = 15u; goto out;
                    }
                }
            }
            win_us = (DWT->CYCCNT - win_t0) / 400u;
            if (win_us > g_qspi_ab_max_win_us) { g_qspi_ab_max_win_us = win_us; }
            windows++;
            if (done_erase == 0u) { qspi_sus_us_delay(50u); }
        }
        g_qspi_ab_windows = windows;
        g_qspi_ab_total_ms = qspi_cyc_ms(DWT->CYCCNT - ab_t0);
        if (done_erase == 0u) { g_qspi_sus_rc = 24u; goto out; }
        rc = qspi_read(sec, probe_addr, sizeof(sec));
        if ((rc != QSPI_OK) || (sec[0] != 0xFFu) || (sec[sizeof(sec) - 1u] != 0xFFu))
        {
            g_qspi_sus_rc = 24u; goto out;
        }
        g_qspi_sus_resume_ms = g_qspi_ab_total_ms;
        g_qspi_sus_erase_ff = 1u;
        goto out;
    }

    /* ⑥ 退出映射 → Resume → 等擦除完成，记录剩余擦除耗时 */
    if ((mode & 0x800u) != 0u) { g_qspi_sus_rc = 18u; goto out; } /* 注入退出映射失败 */
    rc = qspi_exit_mmap();
    if (rc != QSPI_OK) { g_qspi_sus_rc = 18u; goto out; }
    t0 = DWT->CYCCNT;
    rc = qspi_send_cmd(CMD_ERASE_RESUME, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 21u; goto out; }
    {
        uint32_t guard = WAIT_FAST_LOOPS;
        do
        {
            rc = qspi_read_status(&sr1, &sr2);
            if (rc != QSPI_OK) { g_qspi_sus_rc = 27u; goto out; }
            if ((sr1 & 0x01u) != 0u) { g_qspi_sus_resume_seen = 1u; break; }
            if (--guard == 0u) { g_qspi_sus_rc = 28u; goto out; }
        } while (1u);
    }
    rc = qspi_wait_busy();
    g_qspi_sus_resume_ms = qspi_cyc_ms(DWT->CYCCNT - t0);
    if (rc != QSPI_OK) { g_qspi_sus_rc = 22u; goto out; }
    if ((qspi_read_status(&sr1, &sr2) != QSPI_OK) || ((sr2 & 0x80u) != 0u))
    {
        g_qspi_sus_rc = 29u; goto out;
    }
    g_qspi_sus_final_sus = 0u;
    g_qspi_erase_cnt++;

    /* ⑦ 擦除结果：Resume 后偶发读回早于介质稳定，最多重试 3 次再判失败。 */
    {
        uint32_t retry;
        for (retry = 0u; retry < 3u; retry++)
        {
            rc = qspi_read(sec, probe_addr, sizeof(sec));
            if (rc != QSPI_OK) { g_qspi_sus_rc = 23u; goto out; }
            {
                uint32_t ff = 1u;
                for (i = 0u; i < sizeof(sec); i++) { if (sec[i] != 0xFFu) { ff = 0u; break; } }
                g_qspi_sus_erase_ff = ff;
                if (ff != 0u) { break; }
            }
            if (retry < 2u) { qspi_sus_us_delay(1000u); }
        }
        if (g_qspi_sus_erase_ff == 0u) { g_qspi_sus_rc = 24u; }
    }

out:
    stack_wm_sample();   /* 在 probe 的 4 KB 局部数组仍在栈上时取一次水位 */
    qspi_sus_finish();
    return (int)g_qspi_sus_rc;
}

/* ---- P1 专项：NOR 不擦除页编程 / 部分写保留（SWD 触发）----
 * 只用阶段 4 的专用回环扇区 QSPI_VERIFY_LOOP_ADDR；复用 s_ind，不新增大缓冲。 */
volatile uint32_t g_qspi_wr_test_req = 0;
volatile uint32_t g_qspi_wr_test_rc = 0xFFFFFFFFu;
volatile uint32_t g_qspi_wr_test_step = 0;
volatile uint32_t g_qspi_wr_test_noerase = 0;
volatile uint32_t g_qspi_wr_test_erase = 0;
volatile uint32_t g_qspi_wr_test_bad = 0;
volatile uint32_t g_qspi_wr_test_bad_off = 0;
volatile uint32_t g_qspi_wr_test_bad_actual = 0;
volatile uint32_t g_qspi_wr_test_bad_want = 0;
static uint8_t qspi_wr_test_byte(uint32_t off, uint32_t final)
{
    if ((off >= 0x100u) && (off < 0x140u) && (final != 0u))
    {
        return (uint8_t)~((off - 0x100u) * 37u);
    }
    if ((off >= 0x100u) && (off < 0x180u)) { return (uint8_t)((off - 0x100u) * 37u); }
    return 0xFFu;
}

static int qspi_wr_test_verify_ff(void)
{
    uint32_t off;
    int rc = qspi_enter_mmap();
    if (rc != QSPI_OK) { return rc; }
    for (off = 0u; off < SECTOR_SIZE; off += VERIFY_CHUNK)
    {
        uint32_t i;
        memcpy(s_ind, (const void *)(QSPI_XIP_BASE + QSPI_VERIFY_LOOP_ADDR + off), VERIFY_CHUNK);
        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            if (s_ind[i] != 0xFFu) { qspi_exit_mmap(); return QSPI_ERR_COMM; }
        }
    }
    return qspi_exit_mmap();
}

static int qspi_wr_test_verify(uint32_t final)
{
    uint32_t off;
    int rc = qspi_enter_mmap();
    if (rc != QSPI_OK) { return rc; }
    for (off = 0u; off < SECTOR_SIZE; off += VERIFY_CHUNK)
    {
        uint32_t i;
        memcpy(s_ind, (const void *)(QSPI_XIP_BASE + QSPI_VERIFY_LOOP_ADDR + off), VERIFY_CHUNK);
        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            if (s_ind[i] != qspi_wr_test_byte(off + i, final))
            {
                g_qspi_wr_test_bad_off = off + i;
                g_qspi_wr_test_bad_actual = s_ind[i];
                g_qspi_wr_test_bad_want = qspi_wr_test_byte(off + i, final);
                qspi_exit_mmap();
                return QSPI_ERR_COMM;
            }
        }
    }
    return qspi_exit_mmap();
}

void qspi_write_mode_poll(void)
{
    uint8_t a[128], b[64];
    uint32_t i, e0, n0;
    int rc = QSPI_OK, q;

    if (g_qspi_wr_test_req == 0u) { return; }
    g_qspi_wr_test_req = 0u;
    g_qspi_wr_test_rc = 0xFFFFFFFFu;
    g_qspi_wr_test_step = 0;
    g_qspi_wr_test_bad = 0;
    g_qspi_wr_test_bad_off = 0xFFFFFFFFu;
    g_qspi_wr_test_bad_actual = 0xFFFFFFFFu;
    g_qspi_wr_test_bad_want = 0xFFFFFFFFu;
    if (s_split_busy != 0u) { g_qspi_wr_test_rc = QSPI_ERR_STATE; return; }

    for (i = 0u; i < sizeof(a); i++) { a[i] = (uint8_t)(i * 37u); }
    for (i = 0u; i < sizeof(b); i++) { b[i] = (uint8_t)~a[i]; }

    g_qspi_wr_test_step = 1;
    rc = qspi_erase_sector(QSPI_VERIFY_LOOP_ADDR / SECTOR_SIZE);
    if (rc != QSPI_OK) { goto out; }
    rc = qspi_wr_test_verify_ff();
    if (rc != QSPI_OK) { goto out; }
    e0 = g_qspi_erase_cnt; n0 = g_qspi_wr_noerase_cnt;

    g_qspi_wr_test_step = 2;
    q = qspi_write_begin(a, QSPI_VERIFY_LOOP_ADDR + 0x100u, sizeof(a));
    if (q < 0) { rc = -q; goto out; }
    if (q != 0) { if (qspi_write_prog() != QSPI_OK) { rc = QSPI_ERR_COMM; goto out; } }
    if ((g_qspi_erase_cnt != e0) || (g_qspi_wr_noerase_cnt != n0 + 1u)) { rc = QSPI_ERR_STATE; goto out; }
    g_qspi_wr_test_noerase = g_qspi_wr_noerase_cnt;
    rc = qspi_wr_test_verify(0u);
    if (rc != QSPI_OK) { goto out; }

    g_qspi_wr_test_step = 3;
    q = qspi_write_begin(a, QSPI_VERIFY_LOOP_ADDR + 0x100u, sizeof(a));
    if ((q != 0) || (g_qspi_wr_noerase_cnt != n0 + 1u) || (g_qspi_erase_cnt != e0)) { rc = QSPI_ERR_STATE; goto out; }

    g_qspi_wr_test_step = 4;
    q = qspi_write_begin(b, QSPI_VERIFY_LOOP_ADDR + 0x100u, sizeof(b));
    if (q < 0) { rc = -q; goto out; }
    if (q != 0) { if (qspi_write_prog() != QSPI_OK) { rc = QSPI_ERR_COMM; goto out; } }
    if ((g_qspi_erase_cnt != e0 + 1u) || (g_qspi_wr_noerase_cnt != n0 + 1u)) { rc = QSPI_ERR_STATE; goto out; }
    g_qspi_wr_test_erase = g_qspi_erase_cnt;
    rc = qspi_wr_test_verify(1u);
    if (rc == QSPI_OK) { rc = QSPI_OK; goto out; }

out:
    /* 测试扇区恢复全 FF，不给后续阶段 4 验收留下图案。 */
    if (qspi_erase_sector(QSPI_VERIFY_LOOP_ADDR / SECTOR_SIZE) != QSPI_OK && rc == QSPI_OK) { rc = QSPI_ERR_COMM; }
    g_qspi_wr_test_bad = (rc == QSPI_OK) ? 0u : 1u;
    g_qspi_wr_test_rc = (rc == QSPI_OK) ? 0u : (uint32_t)rc;
    if (qspi_enter_mmap() != QSPI_OK) { g_qspi_wr_test_rc = QSPI_ERR_COMM; }
}

/* ===================== memory-mapped（XIP）===================== */

int qspi_exit_mmap(void)
{
    uint32_t guard = WAIT_FAST_LOOPS;

    if (s_in_mmap == 0u)
    {
        return QSPI_OK;
    }

    /* CR.ABORT：中止当前（映射）事务并回到间接模式。
     * 它会自动清 0；等到它清掉且 BUSY 落下才算退出完成。 */
    QUADSPI->CR |= QUADSPI_CR_ABORT;
    while (((QUADSPI->CR & QUADSPI_CR_ABORT) != 0u) || ((QUADSPI->SR & QUADSPI_SR_BUSY) != 0u))
    {
        if (--guard == 0u)
        {
            qspi_latch_raw(0x21u);      /* 无法退出映射 = 控制器状态不可确认 → 失败关闭 */
            return QSPI_ERR_COMM;
        }
    }
    QUADSPI->FCR = QUADSPI_FCR_CTCF | QUADSPI_FCR_CTEF | QUADSPI_FCR_CSMF | QUADSPI_FCR_CTOF;
    s_in_mmap = 0u;
    return QSPI_OK;
}

int qspi_enter_mmap(void)
{
    uint32_t guard = WAIT_FAST_LOOPS;

    if (g_qspi_fault_latch != 0u) { return QSPI_ERR_STATE; }  /* 故障锁存后禁止重新进入 XIP */
    if (s_in_mmap != 0u)
    {
        return QSPI_OK;
    }

    /* XIP 区保持 NOT_CACHEABLE（见 `third_party/BSP/MPU/mpu.c` 里的实测记录：
     * 改成可缓存对帧率零收益，只会多背一层 cache 维护负担）。
     * 因此进入映射前不需要维护 D-Cache —— 每次读都真的落到 QSPI，
     * 这也是 A4「XIP 与 indirect 逐字节一致」能直接成立的前提。 */
    while ((QUADSPI->SR & QUADSPI_SR_BUSY) != 0u)
    {
        if (--guard == 0u)
        {
            qspi_latch_raw(0x20u);      /* 无法进入映射：任何业务都不得再访问 XIP */
            return QSPI_ERR_COMM;
        }
    }

    QUADSPI->DLR = 0u;                /* 映射模式不使用 DLR/AR */

    /* 一次写完 CCR（FMODE=0b11 这一写即进入映射模式）：
     *   沿用 0xEB 快读：指令 1 线 + 地址 4 线(24 位) + 6 空周期 + 数据 4 线
     * 位域逐位核对自 CMSIS：FMODE[27:26] DMODE[25:24] DCYC[22:18]
     *                        ADSIZE[13:12] ADMODE[11:10] IMODE[9:8] INSTRUCTION[7:0] */
    QUADSPI->CCR = (0x3u << QUADSPI_CCR_FMODE_Pos)     /* 0b11 = memory-mapped */
                 | (0x3u << QUADSPI_CCR_DMODE_Pos)     /* 0b11 = 四线数据        */
                 | (6u   << QUADSPI_CCR_DCYC_Pos)      /* 6 个空周期            */
                 | (0x2u << QUADSPI_CCR_ADSIZE_Pos)    /* 0b10 = 24 位地址      */
                 | (0x3u << QUADSPI_CCR_ADMODE_Pos)    /* 0b11 = 四线地址       */
                 | (0x1u << QUADSPI_CCR_IMODE_Pos)     /* 0b01 = 单线指令       */
                 | (uint32_t)CMD_FAST_READ_QUAD;

    s_in_mmap = 1u;
    return QSPI_OK;
}

/* 启动恢复：MCU 在擦除挂起(__75h)期间复位后，NOR Flash 仍保持 SUS=1，
 * 新固件若不做 0x7A Resume，后续扇区擦除命令会被芯片忽略（返回成功但内容不变）。
 * 这里在确保 QE 后先检查 SR2.SUS，显式恢复并等待擦除收尾。 */
static int qspi_recover_orphan_suspend(void)
{
    uint8_t sr1 = 0xFFu, sr2 = 0xFFu;
    uint32_t guard;
    int rc = qspi_read_status(&sr1, &sr2);
    if (rc != QSPI_OK) { return rc; }
    if ((sr2 & 0x80u) == 0u) { return QSPI_OK; }

    g_qspi_boot_sus_cnt++;
    rc = qspi_send_cmd(CMD_ERASE_RESUME, 0u, (0u << 6) | (0u << 4) | (0u << 2) | (1u << 0), 0u);
    if (rc != QSPI_OK) { g_qspi_boot_sus_rc = 40u; return rc; }
    guard = WAIT_BUSY_LOOPS;
    do
    {
        rc = qspi_read_status(&sr1, &sr2);
        if (rc != QSPI_OK) { g_qspi_boot_sus_rc = 41u; return rc; }
        if (((sr2 & 0x80u) == 0u) && ((sr1 & 0x01u) == 0u)) { break; }
        if (--guard == 0u) { g_qspi_boot_sus_rc = 42u; return QSPI_ERR_COMM; }
    } while (1u);
    g_qspi_boot_sus_rc = 0u;
    return QSPI_OK;
}

/* ===================== 初始化 ===================== */

int qspi_port_init(void)
{
    uint16_t id90;
    uint32_t jedec;

    qspi_pins_init();

    __HAL_RCC_QSPI_CLK_ENABLE();      /* RCC_AHB3ENR.QSPIEN */

    /* 记录 QSPI 内核时钟选择（0 = hclk3，本工程未改过 → 200MHz，预分频 1 → 100MHz） */
    g_qspi_ker_sel = (RCC->D1CCIPR & RCC_D1CCIPR_QSPISEL_Msk) >> RCC_D1CCIPR_QSPISEL_Pos;

    QUADSPI->CR  = 0u;                /* 先关，保证配置从干净状态开始 */
    QUADSPI->DCR = QSPI_DCR_VAL;      /* CKMODE / CSHT / FSIZE(=23) */
    QUADSPI->CR  = QSPI_CR_VAL;       /* EN + SSHIFT + FTHRES + PRESCALER */

    g_qspi_cr  = QUADSPI->CR;
    g_qspi_dcr = QUADSPI->DCR;

    /* 退 QPI → 置 QE → 读 ID。任一步失败都记错误码返回，不把板子卡住。 */
    if (qspi_exit_qpi() != QSPI_OK)
    {
        g_qspi_rc = QSPI_ERR_COMM;
        return QSPI_ERR_COMM;
    }
    if (qspi_qe_enable() != QSPI_OK)
    {
        g_qspi_rc = QSPI_ERR_COMM;
        return QSPI_ERR_COMM;
    }

    if (qspi_recover_orphan_suspend() != QSPI_OK)
    {
        g_qspi_rc = QSPI_ERR_COMM;
        return QSPI_ERR_COMM;
    }

    jedec = qspi_read_jedec();
    id90  = qspi_read_id90();
    g_qspi_jedec = jedec;
    g_qspi_id90  = (uint32_t)id90;

    /* 0x9F 是 JEDEC 标准、跟型号无关，作首选；0x90 是厂商例程用法，作兜底。
     * 两条都不符才算失败。 */
    if ((jedec != QSPI_JEDEC_W25Q128) && ((uint32_t)id90 != (uint32_t)QSPI_W25Q128_ID))
    {
        g_qspi_rc = QSPI_ERR_ID;
        return QSPI_ERR_ID;
    }

    g_qspi_rc = QSPI_OK;
    return QSPI_OK;
}

/* ===================== 阶段 4 验收（计划书 §6.6）===================== */

int qspi_port_verify(void)
{
    uint32_t blk;
    uint32_t i;
    int rc;

    g_qspi_cmp_blocks   = 0u;
    g_qspi_cmp_bytes    = 0u;
    g_qspi_cmp_mismatch = 0u;
    g_qspi_first_bad    = 0xFFFFFFFFu;
    g_qspi_loop_ok      = 0u;

    if (qspi_exit_mmap() != QSPI_OK)
    {
        g_qspi_verify_rc = QSPI_ERR_COMM;
        return QSPI_ERR_COMM;
    }

    /* ---- ① 全地址空间抽样比对：每 64KB 块首 256B，XIP 与 indirect 逐字节比 ----
     * 每次进出映射都走一遍真实路径（§6.6 要求的"退出映射/重进映射"顺带被覆盖 256 次）。 */
    for (blk = 0u; blk < VERIFY_BLOCKS; blk++)
    {
        uint32_t off = blk * VERIFY_BLOCK;

        rc = qspi_read(s_ind, off, VERIFY_CHUNK);
        if (rc != QSPI_OK)
        {
            g_qspi_verify_rc = rc;
            return rc;
        }

        rc = qspi_enter_mmap();
        if (rc != QSPI_OK)
        {
            g_qspi_mm_ok = 0u;
            g_qspi_verify_rc = rc;
            return rc;
        }
        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            s_xip[i] = *(volatile uint8_t *)(QSPI_XIP_BASE + off + i);
        }
        rc = qspi_exit_mmap();
        if (rc != QSPI_OK)
        {
            g_qspi_mm_ok = 0u;
            g_qspi_verify_rc = rc;
            return rc;
        }

        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            g_qspi_cmp_bytes++;
            if (s_ind[i] != s_xip[i])
            {
                if (g_qspi_first_bad == 0xFFFFFFFFu)
                {
                    g_qspi_first_bad = off + i;
                }
                g_qspi_cmp_mismatch++;
            }
        }
        g_qspi_cmp_blocks++;
    }

    /* ---- ② 擦写回环：最后一个扇区（§6.4 列为"留空"）----
     * 擦 → 写图案 → indirect 读回比 → 退出映射再重进 → XIP 读回比。 */
    {
        uint8_t pat[VERIFY_CHUNK];
        uint8_t rb[VERIFY_CHUNK];
        uint32_t w0;
        uint32_t r0;
        uint32_t x0;
        int same_ind;
        int same_xip;

        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            pat[i] = (uint8_t)(0xA5u + (uint8_t)i);   /* 好认的花样 */
        }
        w0 = (uint32_t)pat[0] | ((uint32_t)pat[1] << 8) | ((uint32_t)pat[2] << 16) | ((uint32_t)pat[3] << 24);
        g_qspi_loop_w0 = w0;

        rc = qspi_write(pat, VERIFY_LOOP_ADDR, VERIFY_CHUNK);
        if (rc != QSPI_OK)
        {
            g_qspi_loop_ok = 3;                 /* 写阶段就失败了 */
            g_qspi_verify_rc = rc;
            return rc;
        }

        rc = qspi_read(rb, VERIFY_LOOP_ADDR, VERIFY_CHUNK);
        if (rc != QSPI_OK)
        {
            g_qspi_loop_ok = 4;                 /* 读阶段超时 */
            g_qspi_verify_rc = rc;
            return rc;
        }
        same_ind = 1;
        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            if (rb[i] != pat[i]) { same_ind = 0; }
        }
        r0 = (uint32_t)rb[0] | ((uint32_t)rb[1] << 8) | ((uint32_t)rb[2] << 16) | ((uint32_t)rb[3] << 24);
        g_qspi_loop_r0 = r0;

        /* 退出映射 → 重进映射 → 再用 XIP 读同一地址 */
        if (qspi_exit_mmap() != QSPI_OK) { g_qspi_verify_rc = QSPI_ERR_COMM; return QSPI_ERR_COMM; }
        if (qspi_enter_mmap() != QSPI_OK) { g_qspi_verify_rc = QSPI_ERR_COMM; return QSPI_ERR_COMM; }

        {
            volatile uint8_t *p = (volatile uint8_t *)(QSPI_XIP_BASE + VERIFY_LOOP_ADDR);
            for (i = 0u; i < VERIFY_CHUNK; i++)
            {
                s_xip[i] = p[i];
            }
        }
        same_xip = 1;
        for (i = 0u; i < VERIFY_CHUNK; i++)
        {
            if (s_xip[i] != pat[i]) { same_xip = 0; }
        }
        x0 = (uint32_t)s_xip[0] | ((uint32_t)s_xip[1] << 8) | ((uint32_t)s_xip[2] << 16) | ((uint32_t)s_xip[3] << 24);
        g_qspi_loop_x0 = x0;

        g_qspi_loop_ok = (same_ind != 0 && same_xip != 0) ? 1u : 2u;
    }

    /* 收尾：**停在 memory-mapped 模式**。
     * 这是本工程的稳态 —— XIP 区 0x9000_0000 就是给只读常量用的，
     * 停在映射模式才能直接 `*(const uint8_t*)0x90000000` 读。
     * 反过来若停在间接模式，对 0x9000_0000 的访问是未定义行为（可能返回垃圾）。
     * 需要擦写时不用手工退出：qspi_read / qspi_write / qspi_erase_sector
     * 都会经 qspi_ensure_indirect() 自动先退出映射。 */
    g_qspi_mm_ok = (qspi_enter_mmap() == QSPI_OK) ? 1u : 0u;
    if (g_qspi_mm_ok == 0u)
    {
        g_qspi_verify_rc = QSPI_ERR_COMM;
        return QSPI_ERR_COMM;
    }

    {
        int ok = (g_qspi_cmp_mismatch == 0u) && (g_qspi_loop_ok == 1u);
        g_qspi_verify_rc = ok ? QSPI_OK : QSPI_ERR_STATE;
        return g_qspi_verify_rc;
    }
}
