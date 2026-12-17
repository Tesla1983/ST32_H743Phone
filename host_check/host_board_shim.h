/* ===========================================================================
 * 宿主构建的板级声明补丁（只由 host_check/build_host.sh 用 -include 引入）
 *
 * 为什么需要：
 *   - phone_shell_board.h 里 BoardNet_* 的声明在 src/uart_link.h，只有
 *     PHONE_SHELL_BOARD 宏下才 include（宿主没有 src 头路径）；
 *   - phone_shell.c 在宿主构建不 include phone_shell_board.h（它走 SDL 主入口），
 *     但少数板级钩子（BoardScreen_FrameScratch / BoardMusic_CurrentName）仍被调用；
 *   - phone_ime.h 在 YAOMI_IME=0 下只给了部分 static inline 桩，缺
 *     PhoneIME_RegisterSelfAvoiding 与 g_diag_ime_visible。
 *
 * 这里按原头文件的原型补齐声明；实现全部在 host_board_stub.c，
 * 语义取"板上没有 ESP32 / 空 TF 卡"的默认态（也是真机当前状态）。
 * =========================================================================== */
#ifndef HOST_BOARD_SHIM_H
#define HOST_BOARD_SHIM_H

#include <stdint.h>

#include "YMGUI_Obj.h"            /* GYCTX / GYOBJ（phone_shell_board.h 需要） */
#include "phone_shell_board.h"

/* ---- BoardNet_*（原型照抄 src/uart_link.h）---- */
int  BoardNet_HasTime(void);
int  BoardNet_HasWeather(void);
void BoardNet_ClockHM(char* out, int n);
void BoardNet_ClockHMS(char* out, int n);
void BoardNet_ClockHH(char* out, int n);
void BoardNet_ClockMM(char* out, int n);
int  BoardNet_ColonBlink(void);
void BoardNet_DateText(char* out, int n);
void BoardNet_WeatherText(char* out, int n);
int  BoardNet_WeatherCode(void);
/* ---- 桌面天气卡片的一次性结构化快照（$WD v1.2）----
 * UI 只把字段贴到 label，不让 phone_shell 认识 g_net_* 这些板级全局。
 * 格式化（℃/--/高低温组合）全在这一层，与 BoardNet_WeatherText 同一纪律。 */
typedef struct {
    char city[16];        /* UTF-8 城市名；空串 = 无 */
    char cond[12];        /* 天气文本 "小雨" / "等待天气" */
    char temp[10];        /* "5°" / "--" */
    char highlow[24];     /* "高 9°  低 6°"；无数据为空串 */
    char aux[56];         /* "湿度 100%  PM2.5 31  AQI 111" */
    char aux_narrow[32];  /* 窄屏版："湿度 100%  AQI 111" */
    char updated[14];     /* "更新 21:52"；无数据为空串 */
    int  has_data;        /* 1 = 收到过有效 $WD */
} BoardNetHomeWeather;

void BoardNet_HomeWeather(BoardNetHomeWeather* out);

int  BoardNet_CityCount(void);
const char* BoardNet_CityName(int i);
int  BoardNet_CityHasData(int i);
int  BoardNet_CityCode(int i);
int  BoardNet_CityTempX10(int i);
int  BoardNet_CityRh(int i);
int  BoardNet_CityPm25(int i);
int  BoardNet_CityAqi(int i);
void BoardNet_CityTempText(int i, char* out, int n);
void BoardNet_CityCondText(int i, char* out, int n);
void BoardNet_CitySubText(int i, char* out, int n);
int  BoardNet_CityUpdatedCount(void);
int  BoardNet_CityBusy(void);

int  BoardNet_WifiUp(void);
int  BoardNet_WifiRssi(void);
int  BoardNet_WifiBars(void);
const char* BoardNet_WifiIp(void);

int  BoardNet_RadioWifiOn(void);
int  BoardNet_RadioBtOn(void);
int  BoardNet_SetWifi(int on);
int  BoardNet_SetBt(int on);
int  BoardNet_QueryRadio(void);

/* ---- 板级在 src/uart_link.c / phone_ime.c 定义的诊断全局量 ---- */
extern volatile int      g_cmd_tx;
extern volatile uint32_t g_net_rd_pkts;
extern volatile int      g_net_radio_wifi;
extern volatile int      g_net_radio_bt;
extern volatile int32_t  g_diag_ime_visible;

/* ---- YAOMI_IME=0 时 phone_ime.h 的 else 分支缺这个桩 ---- */
struct GYobj;
void PhoneIME_RegisterSelfAvoiding(struct GYobj* root);

#endif /* HOST_BOARD_SHIM_H */
