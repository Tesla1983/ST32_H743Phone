/*
 * WiFi 模块对外暴露的接口
 * ============================================================================
 * 只有一样东西对外：事件组句柄。
 *
 * 为什么不是「暴露一个 bool」：
 *   - bool 快照读到的是过去，读到之后立刻可能断开，用它会写出
 *     「以为连上了才开始发数据」这类偶发故障。
 *   - 事件组既能读当前状态，也能**阻塞等待**状态变化，
 *     上行任务需要「没连上就等，连上了立刻干活」，事件组正合适。
 *
 * 为什么不是「暴露重连次数」：那是 wifi_ctrl_task 的私有状态，
 * 单独所有者是本项目并发设计的基石，不对外暴露。
 * ============================================================================
 */

#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

/* 事件位（与 main/wifi_sta.c 内的 s_ev 使用同一套定义） */
#define EV_WIFI_CONNECTED   BIT0   /* 已拿到 IPv4，可以上网 */

/*
 * 取得 WiFi 模块的事件组句柄。句柄在 wifi_init_sta() 内创建，
 * 因此在 app_main 调用 wifi_init_sta() 之后才有效。
 */
EventGroupHandle_t wifi_sta_event_group(void);

/*
 * 运行时开关 WiFi STA（供 STM32 通过 $?RADIO 命令控制）。
 *   wifi_sta_enable()  : esp_wifi_start()（已开则幂等，STA_START 事件会触发既有
 *                        控制任务去连接，无需另行处理）。
 *   wifi_sta_disable() : esp_wifi_disconnect() + esp_wifi_stop()，清空 EV_CONNECTED。
 *   wifi_sta_is_enabled(): STA 是否已 start —— 反映的是「开关意图」，与是否连上无关
 *                        （连上/没连上是连接状态，不是开关状态）。
 * ⚠ 这些函数由命令任务（不同核/任务）调用，与 wifi_ctrl_task 通过事件组协作，
 *   不共享私有状态，无加锁需求。
 */
esp_err_t wifi_sta_enable(void);
esp_err_t wifi_sta_disable(void);
bool      wifi_sta_is_enabled(void);
