/*
 * bt_spp.h —— ESP32 经典蓝牙 SPP **服务端**（P3，2026-10-10）
 * ============================================================================
 *
 * 【它干什么】让手机（或任何经典蓝牙串口 App）能**主动连上来**，把文件字节流
 *   推进 `bt_file` 的接收会话。本模块只管"把收到的字节交出去"，不关心文件格式
 *   （那是 bt_file 的事），也不管怎么送到 STM32（那是 SPI 链路的事）。
 *
 * ---------------------------------------------------------------------------
 * 为什么是"服务端（SRV）"而不是"客户端（CLIENT）"
 * ---------------------------------------------------------------------------
 *   客户端模式下 ESP32 要先去 SDP 发现手机的串口通道号、再 connect —— 手机侧
 *   还得先开一个"监听"的串口服务，手机上基本没有这种 App。
 *   反过来，ESP32 起服务端、手机用任意"蓝牙串口助手"去连，才是手机上能用的形态。
 *
 * ---------------------------------------------------------------------------
 * ⚠ 必须先开 BT 无线电（bt_radio_enable），否则这里全部返回错误
 * ---------------------------------------------------------------------------
 *   SPP 依赖 Bluedroid；Bluedroid 没 enable 时 register_callback 会返回
 *   ESP_ERR_INVALID_STATE。顺序：bt_radio_enable() → bt_spp_start()。
 *
 * ⚠ 关闭无线电前必须先 bt_spp_stop()，否则 Bluedroid deinit 会带着 SPP 内部
 *   状态一起走，下次再 init 极可能失败。bt_radio_disable() 里已兜底调用。
 *
 * ---------------------------------------------------------------------------
 * 与旧版 ESP-IDF 的差异（写代码时踩过，记在这）
 * ---------------------------------------------------------------------------
 *   v6.0.3 **没有** `esp_spp_init()` 了，只有 `esp_spp_enhanced_init(const esp_spp_cfg_t*)`
 *   （见 components/bt/host/bluedroid/api/include/api/esp_spp_api.h）。
 *   网上老例程一律写 esp_spp_init(ESP_SPP_MODE_CB)，照抄会编不过。
 * ============================================================================
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 SPP 服务端（幂等）。name 为 NULL 时用 "YMGUI-FILE"。
 * 成功后会同时把设备名设成 DEV_NAME 并进入"可连接 + 可发现"模式，
 * 手机在蓝牙列表里才看得到本机。
 * ⚠ 调用前必须 bt_radio_enable() 成功。 */
esp_err_t bt_spp_start(const char *name);

/* 停止 SPP 服务端（幂等，未启动时是空操作）。 */
esp_err_t bt_spp_stop(void);

/* SPP 服务端是否在跑（诊断/回归脚本用）。 */
bool bt_spp_running(void);

/* SPP 是否已有对端连上且通道打开。 */
bool bt_spp_connected(void);

/* 诊断计数（SWD/日志用，不参与判据） */
extern volatile uint32_t g_spp_opens;      /* 对端连上来的次数 */
extern volatile uint32_t g_spp_closes;     /* 断开次数 */
extern volatile uint32_t g_spp_rx;         /* 从 SPP 收到的总字节 */
extern volatile uint32_t g_spp_last_len;   /* 最近一次 DATA_IND 的字节数 */
extern volatile uint32_t g_spp_err;        /* 回调里记下的非成功状态次数 */

#ifdef __cplusplus
}
#endif
