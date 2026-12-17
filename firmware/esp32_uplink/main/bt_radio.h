/*
 * bt_radio.h —— ESP32 蓝牙无线电运行时开关（2026-10-10 P1）
 *
 * 设计要点（务必先读）：
 *   - 本模块只负责把 BT 无线电「开 / 关」，不负责 SPP 收文件（那是 P3 的事）。
 *   - ⚠ 绝不允许调用 esp_bt_mem_release()：该调用**不可逆**，会永久释放 BT 内存，
 *     之后无法再 esp_bt_controller_enable()。本工程要「运行时反复开关」，所以
 *     关闭时只做 disable + deinit，内存保留，下次 enable 重新 init 即可。
 *   - 开启顺序：controller_init → controller_enable(模式) → bluedroid_init → bluedroid_enable
 *     关闭顺序（逆）：bluedroid_disable → bluedroid_deinit → controller_disable → controller_deinit
 *   - controller_enable 的模式用官方宏 BTDM_CONTROLLER_MODE_EFF（按 Kconfig 的
 *     BTDM_CTRL_MODE 自动选：BR_EDR_ONLY → ESP_BT_MODE_CLASSIC_BT）。
 *     本工程已编为 BR/EDR 单模以省 IRAM（SPP 只需经典 BT，不需要 BLE）。
 *   - 依据：ESP-IDF v6.0.3 esp_bt.h（esp_bt_controller_get_status / init / enable / disable /
 *     deinit，以及 esp_bluedroid_*）。同一模式关后再开是官方支持的。
 *   - 必须在 nvs_flash_init() 之后调用（Bluedroid 依赖 NVS）。
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 设备名（手机蓝牙列表里看到的）。蓝牙无线电与 SPP 共用同一个名，
 * 故定义在此一处，bt_radio.c / bt_spp.c 都引用它，避免两处漂移。 */
#define BT_DEV_NAME "YMGUI-H743"

/* 初始化模块状态（不开启无线电）。必须在 nvs_flash_init() 之后调用一次。 */
void bt_radio_init(void);

/* 运行时开启 BT 无线电（经典 BT + Bluedroid；实际模式由 Kconfig 决定）。
 * 可重复调用（幂等）。 */
esp_err_t bt_radio_enable(void);

/*
 * 运行时关闭 BT 无线电：仅 disable + deinit，**绝不**调用 esp_bt_mem_release()。
 * 内存保留，可再次 enable。
 */
esp_err_t bt_radio_disable(void);

/* 当前 BT 无线电是否已开启 */
bool bt_radio_is_enabled(void);

/*
 * 让本机在手机蓝牙列表里可见：设设备名（BT_DEV_NAME）+ 进入
 * "可连接 + 可发现"模式（ESP_BT_GENERAL_DISCOVERABLE）。
 * 必须在 Bluedroid 已 enable 后调用；重复调用幂等。
 *
 * ⚠ 关键修复（2026-10-10）：此前可发现性只设在 bt_spp_start() 里，
 * 而 bt_spp_start() 只有点"开始接收"才调 —— 于是只开抽屉蓝牙开关、没点
 * "开始接收"时，ESP32 无线电是开的却不可发现、没设备名，手机扫不到。
 * 现在 bt_radio_enable() 也会调它，开蓝牙即立即可被发现。
 */
esp_err_t bt_radio_set_visible(void);

/* 板级自检：enable → 查状态 → disable → 查状态，结束后保持 OFF。
 * 用于验证开关序列；由 BT_RADIO_SELFTEST 宏控制是否在 init 时自动跑。 */
esp_err_t bt_radio_self_test(void);

#ifdef __cplusplus
}
#endif
