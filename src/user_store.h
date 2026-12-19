/* ===========================================================================
 * 本机用户数据持久化（通讯录 / 待办 / 聊天记录）—— P1-D，2026-12-18
 *
 * 存哪：TF 卡 FatFs，目录 /YMGUI/DATA/（与 /YMGUI/NOTE、/YMGUI/PIC 同级）。
 * R9-06 v3 双槽格式：逻辑路径 CONTACTS.TXT / TASKS.TXT / CHAT_<号码>.TXT 对应
 * 物理槽 ...TXT.D0 / ...TXT.D1；记录为 "<NAME>,3,<gen>,<CRC32>,<len>\n" + 正文；
 * 新记录 gen+1 写入槽 (gen & 1)，另一槽保留上一有效版本；读取校验两槽取最高有效
 * gen（任一槽 IOERR 则整体 IOERR）。旧 v2/v1 文件仅在两槽无有效内容时回退读取，
 * 下一次写入自动写 v3 槽升级。普通事务无 rename/unlink/stat（6 阶段）。
 *
 * P0 加固（2026-12-18，v2 legacy 回退路径仍保留）：
 *   1) 事务写：写 .TMP → f_sync/f_close 检查 → 回读校验 → 旧正式改名 .BAK →
 *      .TMP 改名正式 → 再校验 → 删 .BAK。启动/加载前扫描 正式/.TMP/.BAK，
 *      选代数最高且校验通过的恢复；半截 .TMP 被忽略清理。
 *   2) 读状态明确区分：OK / NOT_FOUND / CORRUPT / IO_ERROR。I/O 或校验失败
 *      绝不回退默认后允许保存覆盖：显示默认但封锁写入（返回 -5），直到恢复成功；
 *      聊天读取失败时 Append 返回 -5，不重建截断历史。
 *   3) 旧 v1 文件（"<NAME>,1\n" + 正文，无 CRC/代数）仍可读，下次保存升级。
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

/* R10-04 加载恢复等级（g_db_load_level）：不允许把旧版本救援伪装成普通成功 */
#define US_LVL_NORMAL   0u    /* v3 双槽最高有效版本 */
#define US_LVL_DEGRADED 1u    /* v3 低代槽恢复：另一槽损坏/不可用，回退到上一有效版本 */
#define US_LVL_LEGACY   2u    /* v3 双槽均无有效数据，回退 legacy v1/v2（旧版本救援） */
#define US_LVL_UNKNOWN  3u    /* I/O 或校验异常，数据状态未知（业务写入封锁） */
#define US_LVL_EMPTY    4u    /* 确实没有文件（首次使用/默认值） */

/* ---- 诊断（DTCM .bss，SWD 可读，验收脚本用）---- */
extern volatile uint32_t g_db_rc;       /* 最近一次存储操作结果：0=成功，<0=错误（-1 挂载/-2 参数/-3 满/-4 卡写失败/-5 存储异常封锁/-7 结果未知：撤销删除失败） */
extern volatile uint32_t g_db_bytes;    /* 最近一次读/写文件的字节数 */
extern volatile uint32_t g_db_loads;    /* 从卡上成功加载次数（惰性加载触发计数） */
extern volatile uint32_t g_db_saves;    /* 成功写盘次数 */
extern volatile uint32_t g_db_status;   /* 最近一次加载状态 US_ST_* */
extern volatile uint32_t g_db_gen;      /* 最近一次成功写/读的代数 */
extern volatile uint32_t g_db_recover;  /* 启动恢复（提升 TMP / 回滚 BAK）次数 */
extern volatile uint32_t g_db_inj_stage;/* 事务阶段注入：1=TMP 写完 / 2=已转 BAK / 3=已替换未删 BAK */
extern volatile uint32_t g_db_inj_hit;  /* 本次注入命中阶段（非 0 时调用方不自动重载，测试随后复位） */
extern volatile uint32_t g_db_inj_io;   /* 1=强制读返回 I/O 错误（防覆盖测试） */
extern volatile uint32_t g_db_inj_io_mask; /* bit0=D0(旧正式) bit1=D1(旧TMP) bit2=旧BAK 独立 I/O 注入 */
extern volatile uint32_t g_db_load_level;  /* R10-04 最近一次加载恢复等级 US_LVL_* */
extern volatile uint32_t g_db_unknown;     /* R10-03 同步写结果未知（撤销删除失败）次数 */
extern volatile uint32_t g_db_inj_unlink_fail; /* >0：下一次目标槽回滚/撤销删除强制失败一次并自减 */
extern volatile uint32_t g_db_inj_unlink_hits; /* 注入命中次数 */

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
 * 返回值与同步版一致；队列满返回 -6；-7=结果未知（撤销删除失败，见 R10-03）。
 * 写失败只反映在 g_db_rc / g_db_svc_fail，
 * 内存态会在下次重新加载时按卡上事务结果重同步。 */
int  BoardContacts_SaveAsync(int i, const char* name, const char* number);
int  BoardContacts_DeleteAsync(int i);
int  BoardTasks_SetDoneAsync(int i, int done);
int  BoardTasks_AddAsync(const char* text);
int  BoardChat_AppendAsync(const char* peer, const char* text);
int  user_store_job_pending(void);

/* R9-04：事务提交状态（UI 区分“保存中 / 已保存 / 保存失败”）。
 *   BoardStore_LastJob()       最近一次成功入队的事务编号（0=尚未提交）
 *   BoardStore_JobState(job)   0=排队/执行中；>0=已落盘校验通过；<0=失败；-2=未知/已淘汰 */
uint32_t BoardStore_LastJob(void);
int      BoardStore_JobState(uint32_t job_id);

extern volatile uint32_t g_db_svc_ticks;   /* 服务推进过的阶段数 */
extern volatile uint32_t g_db_svc_done;    /* 完成的事务数 */
extern volatile uint32_t g_db_svc_fail;    /* 失败的事务数 */
extern volatile uint32_t g_db_svc_max_stage_us; /* 单阶段最大耗时（us） */
extern volatile uint32_t g_db_svc_stage_max_us[12]; /* 各阶段最大耗时（us） */
extern volatile uint32_t g_db_svc_inject_stage; /* 指定阶段执行前失败注入一次；0xFFFFFFFF=关 */
extern volatile uint32_t g_db_svc_inject_after_stage; /* 指定阶段成功后失败注入一次（验证已改名的回滚）；0xFFFFFFFF=关 */
extern volatile uint32_t g_db_svc_last_fail_stage;
extern volatile uint32_t g_db_svc_dropped;      /* 失败后已释放的槽位数 */
extern volatile uint32_t g_db_svc_pause;        /* 诊断：暂停服务推进 */
extern volatile uint32_t g_db_svc_pause_on_fail; /* R9 诊断：事务失败后自动暂停 */
extern volatile uint32_t g_db_svc_pending;      /* 当前队列任务数（每拍刷新） */
extern volatile uint32_t g_db_svc_unknown;      /* R10-03 失败但目标槽撤销删除失败（结果未知）次数 */
extern volatile uint32_t g_db_svc_clear_req;    /* 诊断：清空队列并失效缓存 */
extern volatile uint32_t g_db_svc_last_job;     /* 最近提交事务编号 */
extern volatile uint32_t g_db_svc_oldest_wait_ms;     /* 当前队列中最老事务已等待 ms */
extern volatile uint32_t g_db_svc_oldest_wait_max_ms; /* 观测到的最大等待 ms */
extern volatile uint32_t g_db_svc_queue_depth_max;    /* 观测到的最大队列深度 */
#define US_SVC_HIST_BUCKETS 16
extern volatile uint32_t g_db_svc_hist[US_SVC_HIST_BUCKETS];            /* 全部阶段耗时直方图 */
extern volatile uint32_t g_db_svc_stage_hist[12][US_SVC_HIST_BUCKETS];  /* 分阶段耗时直方图 */

/* R9-05：microSD 长期压力测试（SWD 写 g_db_stress_req=N 后触发 g_db_test=28） */
extern volatile uint32_t g_db_stress_req;
extern volatile uint32_t g_db_stress_total;
extern volatile uint32_t g_db_stress_submitted;
extern volatile uint32_t g_db_stress_fail;
extern volatile uint32_t g_db_stress_active;
extern volatile uint32_t g_db_test_arg;    /* 验收钩子参数（模式 25/26/27 等） */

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
 *  12 = 写入损坏的“下一代数目标槽”并重载（应被忽略，旧有效槽不变）
 *  13 = 专用会话两代写入后破坏高代槽，重载应从另一有效低代槽回退
 *  14 = 注入读 I/O 错误并重载：显示默认但封锁，保存/追加返回 -5（不覆盖）
 *  15 = 撤销读错误注入并重载：恢复基线
 *  16 = R6 计时：经公开包装执行联系人/待办/聊天写与读取，读 g_db_perf_*
 *  17 = R6 Storage Service：提交联系人/待办/聊天三个异步写，等 g_db_svc_done +3 后用模式 5 复核
 *  18 = 清理模式 17 写入的服务联系人/待办/聊天
 *  19 = 读取服务会话：res[0]=字节，res[1]=含“服务消息”
 *  20 = 仅 D0 槽 IOERR，res[0]=状态 res[1]=封锁 res[2..3]=D0/D1 是否存在
 *  21 = 撤销槽 IOERR 注入并重载，恢复最高有效槽
 *  22 = R8 队列满回滚：填满 4 槽后尝试联系人编辑/删除与待办新增/勾选，再丢弃队列
 *  23 = 同一会话连续异步追加 3 条并立即读内存快照
 *  24 = 复位后复核 3 条连续消息全部落盘
 *  25 = 用 g_db_test_arg 生成号码编辑联系人0；res[0]=rc res[1]=job_id
 *  26 = 读联系人0：res[0]=号码以139开头 res[1]=后8位数值 res[2]=联系人条数 res[3]=加载状态
 *  27 = 查询 job 状态：g_db_test_arg=job_id；res[0]=BoardStore_JobState res[1]=LastJob
 *  28 = 启动压力测试：g_db_stress_req=事务总数（状态见 g_db_stress_*）
 *  30 = R9 联系人连续修改三次（暂停队列提交，注入队首 stage5 后恢复）；res[0]=idx res[1..3]=三个job号 res[4]=末次状态
 *  31 = 校验联系人 idx=g_db_test_arg 是否 R9快照3/13911110003；res[0]=Count res[1]=名匹配 res[2]=号匹配 res[3]=当前状态
 *  32 = 清理 R9 联系人（名字以 R9 开头），res[0]=删除个数
 *  33 = R9 待办连续两次提交（暂停队列）；res[0]=idx res[1..2]=提交返回 res[3]=末次job res[4]=末次状态
 *  34 = 校验待办 idx=g_db_test_arg 是否“R9待办”；res[0]=Count res[1]=存在 res[2]=done res[3]=当前状态
 *  35 = 清理 R9 待办（文本以 R9 开头），res[0]=删除个数
 *  36 = 队列/压力诊断快照：res[0]=oldest_wait_max_ms res[1]=queue_depth_max res[2]=stage_max_us res[3]=done res[4]=fail res[5]=submitted
 *  39 = legacy v2 文件读取 → 追加升级为 v3 槽并复核
 *  40 = R10 确保专用联系人「R10目标 / 13911120000」已提交；res[0]=rc res[1]=条数 res[2]=代数 res[3]=加载等级
 *  41 = R10 连续修改三次入队（暂停队列，注入队首 stage5 失败）；res[0]=idx res[1..3]=job res[4]=提交成功
 *  42 = R10 直接从盘重载联系人并报告：res[0]=条数 res[1]=匹配码(0其他 1目标 2R10A 3R10B 4R10C 5R10X 6R10Y 7R10Z)
 *       res[2]=封锁 res[3]=状态 res[4]=加载等级 res[5]=代数 res[6]=槽存在位图 res[7]=槽有效位图
 *  43 = R10 清理名字以 "R10" 开头的联系人（同步删除）；res[0]=删除个数 res[1]=剩余条数
 *  44 = R10 异步编辑 R10联系人：g_db_test_arg=0→R10X/13911120009，1→R10Y/13911120010；res[0]=rc res[1]=job
 *  45 = R10 同步编辑 R10联系人为 R10Z/13911120011；res[0]=rc res[1]=idx res[2]=代数
 *  46 = R10 legacy 救援：双槽损坏 + v2 旧文件有效 → 读取标记 US_LVL_LEGACY；res[0]=rc res[1]=含旧内容 res[2]=等级 res[3]=状态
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
