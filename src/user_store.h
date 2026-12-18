/* ===========================================================================
 * 本机用户数据持久化（通讯录 / 待办 / 聊天记录）—— P1-D，2026-12-18
 *
 * 存哪：TF 卡 FatFs，目录 /YMGUI/DATA/（与 /YMGUI/NOTE、/YMGUI/PIC 同级）。
 *   CONTACTS.TXT   "YMCONTACTS,2,<gen>,<CRC32>,<len>\n" + 每行 "姓名\t号码\n"（最多 8 条）
 *   TASKS.TXT      "YMTASKS,2,<gen>,<CRC32>,<len>\n"    + 每行 "0|1\t任务文本\n"（最多 5 条）
 *   CHAT_<号码>.TXT "YMCHAT,2,<gen>,<CRC32>,<len>\n"    + 每行 "me\t消息文本\n"（每个会话对象一份）
 *
 * P0 加固（2026-12-18）：
 *   1) 事务写：写 .TMP → f_sync/f_close 检查 → 回读校验 → 旧正式改名 .BAK →
 *      .TMP 改名正式 → 再校验 → 删 .BAK。启动/加载前扫描 正式/.TMP/.BAK，
 *      选代数最高且校验通过的恢复；半截 .TMP 被忽略清理。
 *   2) 读状态明确区分：OK / NOT_FOUND / CORRUPT / IO_ERROR。I/O 或校验失败
 *      绝不回退默认后允许保存覆盖：显示默认但封锁写入（返回 -5），直到恢复成功；
 *      聊天读取失败时 Append 返回 -5，不重建截断历史。
 *   3) 旧 v1 文件（"<NAME>,1\n" + 正文，无 CRC/代数）仍可读，下次保存升级为 v2。
 *      正文里的 \t / \r / \n 写入前替换成空格，防行结构被注入。
 *
 * ⚠ 缓冲放 SRAM2（.bss_sram2）：DTCM 的 heap0 只剩 ~6 KB 运行时余量且预算闸门
 *   要求 heap0 ≥ 36 KB；把 2 KB 读写缓冲 + 缓存挪出 DTCM，不挤 UI 堆。
 *   本模块只在主循环上下文被 UI 回调调用，不可重入（单缓冲）。
 * =========================================================================== */

#ifndef USER_STORE_H
#define USER_STORE_H

#include <stdint.h>

#define US_MAX_CONTACTS 8
#define US_MAX_TASKS    5
#define US_NAME_MAX     24u   /* 含 NUL */
#define US_NUM_MAX      20u
#define US_TASK_MAX     40u
#define US_CHAT_BUF     1024u /* 单次聊天记录读取/显示上限（字节） */

/* 文件读取/校验状态（g_db_status） */
#define US_ST_OK        0u
#define US_ST_NF        1u    /* 文件确实不存在 */
#define US_ST_CORRUPT   2u    /* 存在但格式/CRC/长度不对 */
#define US_ST_IOERR     3u    /* 卡读写/挂载异常 */

/* ---- 诊断（DTCM .bss，SWD 可读，验收脚本用）---- */
extern volatile uint32_t g_db_rc;       /* 最近一次存储操作结果：0=成功，<0=错误（-1 挂载/-2 参数/-3 满/-4 卡写失败/-5 存储异常封锁） */
extern volatile uint32_t g_db_bytes;    /* 最近一次读/写文件的字节数 */
extern volatile uint32_t g_db_loads;    /* 从卡上成功加载次数（惰性加载触发计数） */
extern volatile uint32_t g_db_saves;    /* 成功写盘次数 */
extern volatile uint32_t g_db_status;   /* 最近一次加载状态 US_ST_* */
extern volatile uint32_t g_db_gen;      /* 最近一次成功写/读的代数 */
extern volatile uint32_t g_db_recover;  /* 启动恢复（提升 TMP / 回滚 BAK）次数 */
extern volatile uint32_t g_db_inj_stage;/* 事务阶段注入：1=TMP 写完 / 2=已转 BAK / 3=已替换未删 BAK */
extern volatile uint32_t g_db_inj_hit;  /* 本次注入命中阶段（非 0 时调用方不自动重载，测试随后复位） */
extern volatile uint32_t g_db_inj_io;   /* 1=强制读返回 I/O 错误（防覆盖测试） */
extern volatile uint32_t g_db_inj_io_mask; /* bit0=正式 bit1=TMP bit2=BAK 独立 I/O 注入 */

/* ---- 通讯录 ----
 * Count/Get 只读缓存（首次调用惰性从卡加载；缺失则给默认 4 条）。
 * Save：i>=0 覆盖第 i 条，i<0 追加；返回 0 成功 / 写入后的索引(>=0) 或 <0 错误：
 *       追加成功返回新下标；覆盖成功返回 i；错误 <0。Delete 返回 0 或 <0。 */
int  BoardContacts_Count(void);
int  BoardContacts_Get(int i, char* name, int n, char* number, int m);
int  BoardContacts_Save(int i, const char* name, const char* number);
int  BoardContacts_Delete(int i);

/* ---- 待办 ----
 * Get：返回 0 成功；done 写 0/1。SetDone 更新并落盘：0 成功/<0 错误。
 * Add：追加一条（最多 US_MAX_TASKS），返回新下标或 <0。 */
int  BoardTasks_Count(void);
int  BoardTasks_Get(int i, char* text, int n, int* done);
int  BoardTasks_SetDone(int i, int done);
int  BoardTasks_Add(const char* text);

/* ---- 聊天记录 ----
 * Load：把该会话对象的历史消息读进 out（NUL 结尾；每条一行 "me\t文本\n"），
 *       返回字节数（>=0；文件不存在=0）；out 不够/出错返回 <0。
 * Append：追加一条 "me\t文本\n" 并落盘（同时把文件限制在约 1.8 KB 内：超了丢最旧整行），
 *       返回 0 或 <0。peer 里的非数字字符不参与文件名（空= "default"）。 */
int  BoardChat_Load(const char* peer, char* out, int n);
int  BoardChat_Append(const char* peer, const char* text);

/* ---- R6 Storage Service：UI 用异步提交，内存立即生效、落盘由主循环分阶段推进 ----
 * 返回值与同步版一致；队列满返回 -6。写失败只反映在 g_db_rc / g_db_svc_fail，
 * 内存态会在下次重新加载时按卡上事务结果重同步。 */
int  BoardContacts_SaveAsync(int i, const char* name, const char* number);
int  BoardContacts_DeleteAsync(int i);
int  BoardTasks_SetDoneAsync(int i, int done);
int  BoardTasks_AddAsync(const char* text);
int  BoardChat_AppendAsync(const char* peer, const char* text);
int  user_store_job_pending(void);
extern volatile uint32_t g_db_svc_ticks;   /* 服务推进过的阶段数 */
extern volatile uint32_t g_db_svc_done;    /* 完成的事务数 */
extern volatile uint32_t g_db_svc_fail;    /* 失败的事务数 */
extern volatile uint32_t g_db_svc_max_stage_us; /* 单阶段最大耗时（us） */
extern volatile uint32_t g_db_svc_stage_max_us[12]; /* 各阶段最大耗时（us） */
extern volatile uint32_t g_db_svc_inject_stage; /* 指定阶段失败注入一次；0xFFFFFFFF=关 */
extern volatile uint32_t g_db_svc_last_fail_stage;
extern volatile uint32_t g_db_svc_dropped;      /* 失败后已释放的槽位数 */
extern volatile uint32_t g_db_svc_pause;        /* 诊断：暂停服务推进 */
extern volatile uint32_t g_db_svc_clear_req;    /* 诊断：清空队列并失效缓存 */

/* ---- 验收钩子（SWD 写 g_db_test 触发，下一拍执行完自动清 0）----
 * 用途：板上没有 PC 读卡器，验收脚本用这一组命令写/重载/清理测试数据：
 *   1 = 确保测试联系人「测试联系人 / 13900000099」存在（没有则追加）
 *   2 = 追加测试任务「持久化测试任务」
 *   3 = 把最后一条任务勾选为完成
 *   4 = 向会话 13900000099 追加一条测试聊天「你好，P1-D 持久化测试」
 *   5 = 丢掉内存缓存、强制从卡重载，并把结果填进 g_db_test_res[0..6]：
 *       [0]=联系人条数 [1]=待办条数 [2]=最后一条待办 done
 *       [3]=最后一条待办文本是测试任务 [4]=测试会话读取字节数
 *       [5]=会话内容含 "P1-D" [6]=测试联系人存在且号码正确
 *   9 = 清理测试数据（删除测试联系人/任务/会话文件后重载），res[0..1]=恢复后的条数
 *   6 = 读回联系人状态 res[0]=条数 [1]=代数 [2]=封锁 [3]=恢复计数 [4]=测试联系人下标
 *   7 = 追加「事务测试任务」，res[0]=下标 [1]=条数 [2]=代数 [3]=恢复计数
 *   8 = 读回待办状态 res[0]=条数 [1]=代数 [2]=封锁 [3]=末条是事务测试任务 [4]=done
 *  10 = 写坏聊天会话 13900000088 并试 Load/Append/再 Load（应全部 <0，不覆盖）
 *  11 = 清理聊天 13900000088 文件
 *  12 = 生成半截 TASKS.TXT.TMP 并重载（应忽略并清理，正式不变）
 *  13 = 正式改名 BAK + 写坏 TMP 后重载（应从 BAK 恢复并清理坏 TMP）
 *  14 = 注入读 I/O 错误并重载：显示默认但封锁，保存/追加返回 -5（不覆盖）
 *  15 = 撤销读错误注入并重载：恢复基线
 *  16 = R6 计时：经公开包装执行联系人/待办/聊天写与读取，读 g_db_perf_*
 *  17 = R6 Storage Service：提交联系人/待办/聊天三个异步写，等 g_db_svc_done +3 后用模式 5 复核
 *  18 = 清理模式 17 写入的服务联系人/待办/聊天
 *  19 = 读取服务会话：res[0]=字节，res[1]=含“服务消息”
 *  20 = 只注入 BAK IOERR，res[0]=状态(3=IOERR)，res[1..3]=正式/TMP/BAK 是否存在
 *  21 = 撤销注入并重载，验证 TMP 提升与恢复计数
 *  22 = R8 队列满回滚：填满 4 槽后尝试联系人编辑/删除与待办新增/勾选，再丢弃队列
 *  23 = 同一会话连续异步追加 3 条并立即读内存快照
 *  24 = 复位后复核 3 条连续消息全部落盘
 * 这些钩子只在 g_db_test 非 0 时执行，常态零行为。 */
extern volatile uint32_t g_db_test;
extern volatile uint32_t g_db_test_res[8];

/* R6 测量：公开 API 的 UI 回调耗时（微秒），以及事务写各阶段最大耗时。 */
extern volatile uint32_t g_db_perf_calls;
extern volatile uint32_t g_db_perf_last_us;
extern volatile uint32_t g_db_perf_max_us;
extern volatile uint32_t g_db_perf_over16;
extern volatile uint32_t g_db_perf_over50;
extern volatile uint32_t g_db_perf_stage_max_us[7];
extern volatile uint32_t g_db_perf_stage_last_us[7];
void user_store_poll(void);

#endif /* USER_STORE_H */
