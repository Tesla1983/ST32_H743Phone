/* ===========================================================================
 * 本机用户数据持久化（通讯录 / 待办 / 聊天记录）—— P1-D，2026-12-18
 *
 * 存哪：TF 卡 FatFs，目录 /YMGUI/DATA/（与 /YMGUI/NOTE、/YMGUI/PIC 同级）。
 *   CONTACTS.TXT   "YMCONTACTS,1\n" + 每行 "姓名\t号码\n"（最多 8 条）
 *   TASKS.TXT      "YMTASKS,1\n"    + 每行 "0|1\t任务文本\n"（最多 5 条）
 *   CHAT_<号码>.TXT "YMCHAT,1\n"    + 每行 "me\t消息文本\n"（每个会话对象一份）
 *
 * 为什么用文本而不是结构体：UTF-8 原样进出（与笔记同一取舍）；行分隔解析不依赖
 * 编译器的结构体对齐/填充；卡拔到 PC 上也能直接看（英文/UTF-8）。
 * 为什么写盘走"先写 .TMP → 删旧 → 改名"：避免写到一半掉电把原文件写坏（P1-B 的
 * 同一套容错思路）。读取时：文件缺失/头不对/行截断（无换行尾）一律忽略或回退默认，
 * 绝不因卡上数据半截让 UI 崩。写入前把文本里的 \t / \r / \n 替换成空格，防行结构被注入。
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

/* ---- 诊断（DTCM .bss，SWD 可读，验收脚本用）---- */
extern volatile uint32_t g_db_rc;      /* 最近一次存储操作结果：0=成功，<0=错误（-1 挂载/-2 参数/-3 满/-4 卡写失败） */
extern volatile uint32_t g_db_bytes;   /* 最近一次读/写文件的字节数 */
extern volatile uint32_t g_db_loads;   /* 从卡上成功加载次数（惰性加载触发计数） */
extern volatile uint32_t g_db_saves;   /* 成功写盘次数 */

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
 * 这些钩子只在 g_db_test 非 0 时执行，常态零行为。 */
extern volatile uint32_t g_db_test;
extern volatile uint32_t g_db_test_res[8];
void user_store_poll(void);

#endif /* USER_STORE_H */
