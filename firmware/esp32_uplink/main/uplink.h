/*
 * 上行链路（ESP32 → STM32H743）对外入口
 */

#pragma once

/*
 * 初始化 UART2、设置时区、创建上行任务。
 * 必须在 wifi_init_sta() **之后**调用：上行任务要用 WiFi 的事件组句柄。
 */
void uplink_start(void);
