/*
 * bt_file.h —— 蓝牙文件接收会话（P3，2026-10-10）
 * ============================================================================
 *
 * 【做什么】把"手机经经典蓝牙 SPP 发来的字节流"组织成一个**可被 STM32 分块拉取**
 *   的文件会话：识别文件头 → 把数据堆进环形缓冲 → STM32 一块一块取走写 TF 卡。
 *
 * 【为什么是"STM32 拉"而不是"ESP32 推"】
 *   SPI 上主机是 STM32，从机（ESP32）只能把数据塞进出站环等主机来取。
 *   出站环只有几 KB，而文件动辄几十上百 KB —— 推模式必然溢出丢数据。
 *   拉模式天然有背压：主机取一块、ESP32 才放一块。
 *
 * ---------------------------------------------------------------------------
 * 与 STM32 的协议（命令走 uplink_cmd.c，数据走本模块）
 * ---------------------------------------------------------------------------
 *   STM32 → ESP32
 *     $?BTF,OPEN         开始接收会话（BT 未开则由上层先开；启动 SPP 服务端）
 *     $?BTF,GET,<seq>    取第 <seq> 块（主机拉取；seq 从 0 递增）
 *     $?BTF,ABORT        中止会话
 *     $?BTF,TEST,<w>,<h> 自测：合成一张 <w>×<h> 的 24 位 BMP 走**同一条下游管道**
 *                        （不需要手机，用来验收 ESP32→SPI→STM32→TF 全链路）
 *   ESP32 → STM32
 *     $BT,<state>,<name>,<size>,<recv>   会话状态（状态变化 / 每次 GET 之后推）
 *     $!BD,<seq>,<len>,<crc16> + <len> 字节裸负载   一块文件数据
 *         ⚠ **复用既有的 $!BD 头帧 + 裸负载机制**：STM32 侧的 parse_frame 与
 *           "二进制模式按长度收"早就为 $?WGET 做好了，这里不必再造一套。
 *     $!RS,BTF,0                          暂时没有数据（主机隔一会儿再 GET）
 *     $!RS,BTF,-1                         序号越界（主机应重新 OPEN）
 *
 *   state: 0=空闲 1=等待对端连接 2=接收中 3=完成 4=错误
 *   name : ASCII 文件名（未知时为空串），size/recv 单位字节（size=0 表示未知）
 *
 * ---------------------------------------------------------------------------
 * 为什么要「按序号取 + 重传缓存」
 * ---------------------------------------------------------------------------
 *   数据块要走 SPI 出去（主机每笔只搬 61 字节，一块 2 KB 要 35 笔）。任何一笔
 *   被截断，块就坏了 —— 而块一旦出环就没了。所以：
 *     · 主机每次都带它**期望的序号**来 GET（不是"给我下一块"）；
 *     · ESP32 把**最后发出去的那一块**留一份副本（BT_FILE_CHUNK_MAX 字节）；
 *       若主机要的序号 == 上一块，说明它 CRC 没过，**原样重发**。
 *   代价是 2 KB RAM，换来"坏块可恢复"，比事后发现图片花屏再说便宜得多。
 *
 * ---------------------------------------------------------------------------
 * 对端（手机）发来的文件格式约定
 * ---------------------------------------------------------------------------
 *   可选的一行 ASCII 头：`YMFILE,<name>,<size>\n`，之后紧跟 <size> 字节原始数据。
 *   没有头（首字节不是 'Y'）时按"裸流"处理：名字用 btrecv.bin、总长未知
 *   （进度条退化成"已收 N 字节"）。
 *   ⚠ 头只认**最前面**：一旦开始按裸流收，后面再出现 'Y' 也不会重新解析。
 * ============================================================================
 */
#ifndef BT_FILE_H
#define BT_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 一块文件数据的最大值。受 STM32 侧 UART_LINK_BODY_CAP = 2048 约束，
 * 改这里必须同时改那边（不一致的症状是"对端报长度超限、整块丢弃"）。 */
#define BT_FILE_CHUNK_MAX 2048u

/* 会话状态（与 $BT 帧的 state 字段一一对应） */
typedef enum {
    BT_FILE_IDLE  = 0,   /* 没有会话 */
    BT_FILE_WAIT  = 1,   /* 会话已开，等手机连接 / 等文件头 */
    BT_FILE_RECV  = 2,   /* 正在收数据 */
    BT_FILE_DONE  = 3,   /* 文件收全 */
    BT_FILE_ERROR = 4,   /* 出错（缓冲溢出 / 对端断开且没发完） */
} bt_file_state_t;

/* 初始化（只清状态，不碰 SPP）。 */
void bt_file_init(void);

/* 自测数据源推进：在 TEST 会话里按需把合成数据填进环。
 * 由 uplink_cmd 的任务循环每拍调一次（SPP 会话下是空操作）。
 * ⚠ 必须定期调，否则自测会话会停在"等待数据"不动。 */
void bt_file_poll(void);

/* ---- 会话控制（供 uplink_cmd.c 的命令处理调用）---- */
/* 开始会话：清缓冲、置 WAIT。返回 false = 参数不对。
 * ⚠ 不负责开 BT 无线电 —— 那是 bt_radio_enable() 的事，由命令层先调。 */
bool bt_file_open(void);
/* 中止会话（丢弃已收内容）。 */
void bt_file_abort(void);
/* 开始自测会话：往环里灌一张 w×h 的 24 位 BMP。返回 false = 尺寸不合法。 */
bool bt_file_test_open(unsigned w, unsigned h);

/* ---- 数据面（供 SPP 回调调用）---- */
/* 把收到的字节推进环。返回实际接受的字节数；< len 表示环满（计一次溢出）。
 * ⚠ SPP 回调在 Bluedroid 任务里跑，这里不能阻塞。 */
size_t bt_file_push(const uint8_t *data, size_t len);

/* ---- 供命令层拉块 ---- */
/* 从环里取最多 cap 字节到 buf。返回取到的字节数（0 = 暂时没有）。
 * 会顺带推进"已收/块序号"，并在收满时把状态置 DONE。
 * ⚠ 直接用它会丢掉"重传"能力，命令层请用 bt_file_get_chunk()。 */
size_t bt_file_take(uint8_t *buf, size_t cap);

/* 按序号取块（命令层的唯一入口）。语义：
 *   返回  1 = *out_len 有效（新块 或 上一块的原样重发）
 *   返回  0 = 暂时没有数据（主机隔一会儿再问）
 *   返回 -1 = 序号越界（既不是下一块、也不是上一块 ⇒ 主机应重开会话）
 * cap 至少要 BT_FILE_CHUNK_MAX，否则重传拿不全。 */
int bt_file_get_chunk(uint32_t seq, uint8_t *buf, size_t cap, size_t *out_len);

/* 下一块应有的序号（诊断/回归脚本用）。 */
uint32_t bt_file_next_seq(void);

/* ---- 状态查询 ---- */
bt_file_state_t bt_file_state(void);
const char *bt_file_name(void);
uint32_t bt_file_size(void);      /* 0 = 未知 */
uint32_t bt_file_recv(void);      /* 已收字节（含尚未被取走的部分） */
uint32_t bt_file_taken(void);     /* 已被 STM32 取走的字节 */
bool bt_file_is_open(void);       /* 会话在 WAIT/RECV 中 */
/* 对端连接标志（SPP 层置位；TEST 会话恒为 true）。 */
void bt_file_set_peer_connected(bool on);
bool bt_file_peer_connected(void);
/* 出环后的收尾：把 WAIT 推进到 RECV（收到第一份数据时自动做）。 */

/* 诊断计数 */
extern volatile uint32_t g_btf_rx_bytes;     /* 从 SPP 收到的总字节 */
extern volatile uint32_t g_btf_tx_bytes;     /* 被 STM32 取走的总字节 */
extern volatile uint32_t g_btf_overrun;      /* 环满丢弃次数 */
extern volatile uint32_t g_btf_sessions;     /* 会话开启次数 */
extern volatile uint32_t g_btf_done;         /* 收满的会话数 */
extern volatile uint32_t g_btf_chunks;       /* 已发出的块数 */
extern volatile uint32_t g_btf_retx;         /* 因主机重问而重发的块数（>0 说明路上丢过块） */
extern volatile uint32_t g_btf_badseq;       /* 序号越界的 GET 次数 */

/* 裸流 EOF 判定的否决原因计数（2026-10-11，经 $BS 回送到 STM32 供 SWD 读取）。
 * 用途：定位"手机发完了但会话卡在 RECV"到底卡在哪一条判据上。 */
extern volatile uint32_t g_eof_run;      /* eof_check 被调用次数（0 ⇒ poll 根本没跑） */
extern volatile uint32_t g_eof_v_state;  /* 否决：状态不是 RECV */
extern volatile uint32_t g_eof_v_size;   /* 否决：已声明总长（非裸流） */
extern volatile uint32_t g_eof_v_recv;   /* 否决：一个字节都还没收到 */
extern volatile uint32_t g_eof_v_ring;   /* 否决：环里还有字节没被取走 */
extern volatile uint32_t g_eof_v_time;   /* 否决：空闲时长还不够 */
extern volatile uint32_t g_eof_idle;     /* 最近一次算出的空闲时长（ms） */
extern volatile uint32_t g_eof_fired;    /* 成功判定收全的次数 */

#endif /* BT_FILE_H */
