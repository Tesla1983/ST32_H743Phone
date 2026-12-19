/* ===========================================================================
 * 宿主构建的板级桩实现（无硬件时的"空数据"默认态）
 *
 * 与板上真实行为对齐的默认态：
 *   - 无 ESP32 上行链路：时间未同步、天气等待、WiFi/BT 状态未知；
 *   - TF 卡上没有图库/照片/笔记/音乐/录音条目；
 *   - 抓屏整帧暂存用一块静态 320×480 缓冲（宿主行为与板级块平均一致）。
 *
 * 少数有状态的桩（无线电开关 / 静音）按 src/uart_link.c、src/main.c 的
 * 契约实现，保证 phone_selftest.inc 里的断言可以真实通过。
 * =========================================================================== */

#include "host_board_shim.h"

#include <stddef.h>
#include <string.h>

/* ---- 诊断全局量（板级定义在 src/uart_link.c / phone_ime.c）---- */
volatile int      g_cmd_tx = 0;
volatile uint32_t g_net_rd_pkts = 0;
volatile int      g_net_radio_wifi = 0;
volatile int      g_net_radio_bt = 0;
volatile int32_t  g_diag_ime_visible = 0;

/* ===================== BoardNet_*（无 ESP32 链路）===================== */

int BoardNet_HasTime(void)
{
    return 0;
}

int BoardNet_HasWeather(void)
{
    return 0;
}

void BoardNet_ClockHM(char* out, int n)
{
    if (out == NULL || n <= 0) return;
    const char* s = "--:--";
    int i = 0;
    while (s[i] != 0 && i < n - 1) { out[i] = s[i]; ++i; }
    out[i] = 0;
}

void BoardNet_ClockHMS(char* out, int n)
{
    if (out == NULL || n <= 0) return;
    const char* s = "--:--:--";
    int i = 0;
    while (s[i] != 0 && i < n - 1) { out[i] = s[i]; ++i; }
    out[i] = 0;
}

void BoardNet_ClockHH(char* out, int n)
{
    if (out == NULL || n <= 0) return;
    const char* s = "--";
    int i = 0;
    while (s[i] != 0 && i < n - 1) { out[i] = s[i]; ++i; }
    out[i] = 0;
}

void BoardNet_ClockMM(char* out, int n)
{
    if (out == NULL || n <= 0) return;
    const char* s = "--";
    int i = 0;
    while (s[i] != 0 && i < n - 1) { out[i] = s[i]; ++i; }
    out[i] = 0;
}

int BoardNet_ColonBlink(void)
{
    return 1;   /* 未同步时冒号常亮（与 uart_link.c 一致） */
}

static void copy_text(char* out, int n, const char* s)
{
    if (out == NULL || n <= 0) return;
    int i = 0;
    if (s != NULL)
        while (s[i] != 0 && i < n - 1) { out[i] = s[i]; ++i; }
    out[i] = 0;
}

void BoardNet_DateText(char* out, int n)
{
    copy_text(out, n, "未同步");
}

void BoardNet_WeatherText(char* out, int n)
{
    copy_text(out, n, "等待天气");
}

void BoardNet_HomeWeather(BoardNetHomeWeather* out)
{
    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    /* 宿主没有 ESP32：整卡走无数据空态，卡片仍显示地点空 + 等待天气。 */
    strncpy(out->cond, "等待天气", sizeof(out->cond) - 1);
    strncpy(out->temp, "--", sizeof(out->temp) - 1);
}

int BoardNet_WeatherCode(void)
{
    return -1;
}

int BoardNet_CityCount(void)
{
    return 3;
}

const char* BoardNet_CityName(int i)
{
    static const char* const names[3] = {"杭州", "上海", "成都"};
    if (i < 0 || i >= 3) return "";
    return names[i];
}

int BoardNet_CityHasData(int i)
{
    (void)i;
    return 0;
}

int BoardNet_CityCode(int i)
{
    (void)i;
    return -1;
}

int BoardNet_CityTempX10(int i)
{
    (void)i;
    return 0;
}

int BoardNet_CityRh(int i)
{
    (void)i;
    return -1;
}

int BoardNet_CityPm25(int i)
{
    (void)i;
    return -1;
}

int BoardNet_CityAqi(int i)
{
    (void)i;
    return -1;
}

void BoardNet_CityTempText(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "--");
}

void BoardNet_CityCondText(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "等待数据");
}

void BoardNet_CitySubText(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
}

int BoardNet_CityUpdatedCount(void)
{
    return 0;
}

int BoardNet_CityBusy(void)
{
    return 0;
}

int BoardNet_WifiUp(void)
{
    return -1;
}

int BoardNet_WifiRssi(void)
{
    return 0;
}

int BoardNet_WifiBars(void)
{
    return -1;
}

const char* BoardNet_WifiIp(void)
{
    return "";
}

/* 与 src/uart_link.c 同契约：$RD 回流前返回 -1（未知）；回流后按标志位。 */
int BoardNet_RadioWifiOn(void)
{
    if (g_net_rd_pkts == 0u) return -1;
    return g_net_radio_wifi ? 1 : 0;
}

int BoardNet_RadioBtOn(void)
{
    if (g_net_rd_pkts == 0u) return -1;
    return g_net_radio_bt ? 1 : 0;
}

int BoardNet_SetWifi(int on)
{
    (void)on;
    g_cmd_tx++;
    return 0;
}

int BoardNet_SetBt(int on)
{
    (void)on;
    g_cmd_tx++;
    return 0;
}

int BoardNet_QueryRadio(void)
{
    g_cmd_tx++;
    return 0;
}

/* ===================== 音频静音（输出门控）===================== */

static int s_audio_mute = 0;

int BoardAudio_MuteOn(void)
{
    return s_audio_mute;
}

void BoardAudio_SetMute(int on)
{
    s_audio_mute = on ? 1 : 0;
}

/* ===================== 抓屏整帧暂存（宿主用静态整帧，块平均与板级一致）===================== */

static GYpx s_host_capture_frame[320 * 480];

GYpx* BoardScreen_FrameScratch(int suppress_mirror)
{
    (void)suppress_mirror;
    return s_host_capture_frame;
}

void BoardScreen_FrameScratchDone(void)
{
}

/* ===================== 图库（空库）===================== */

int BoardGallery_Count(void)
{
    return 0;
}

int BoardGallery_Info(int slot, unsigned int* off, unsigned int* len,
                      unsigned int* w, unsigned int* h)
{
    (void)slot;
    if (off) *off = 0u;
    if (len) *len = 0u;
    if (w) *w = 0u;
    if (h) *h = 0u;
    return -1;
}

const void* BoardGallery_Pixels(int slot)
{
    (void)slot;
    return NULL;
}

int BoardGallery_Delete(int slot, int* next_valid)
{
    (void)slot;
    if (next_valid) *next_valid = -1;
    return 2;   /* 槽位非法 */
}

int BoardGallery_Next(int from)
{
    (void)from;
    return -1;
}

int BoardGallery_FreeBytes(void)
{
    return 2 * 1024 * 1024;
}

int BoardGallery_Clear(void)
{
    return 0;
}

/* ===================== 文件管理器：照片（宿主虚拟 1 张，供 UI 交互回归）===================== */

int BoardPic_Scan(void) { return 1; }
int BoardPic_Count(void) { return 1; }

int BoardPic_Name(int i, char* out, int n)
{
    if (i != 0) { copy_text(out, n, ""); return -1; }
    copy_text(out, n, "demo.bmp");
    return 0;
}

int BoardPic_Size(int i, uint32_t* size)
{
    if (size) *size = 0u;
    if (i != 0) return -1;
    if (size) *size = 1234u;
    return 0;
}

int BoardPic_Import(int i) { return i == 0 ? 0 : -1; }
int BoardPic_Busy(void) { return 0; }
int BoardPic_LastRc(void) { return 0; }
int BoardPic_Delete(int i) { (void)i; return 2; }

int BoardNote_Scan(void) { return 0; }
int BoardNote_Count(void) { return 0; }

int BoardNote_Name(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
    return -1;
}

int BoardNote_Size(int i, uint32_t* size)
{
    (void)i;
    if (size) *size = 0u;
    return -1;
}

int BoardNote_Delete(int i) { (void)i; return 2; }

int BoardNote_Load(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
    return -1;
}

int BoardNote_Save(int i, const char* text)
{
    (void)i;
    (void)text;
    return -1;
}

/* ===================== 本机用户数据（P1-D）：内存桩 =====================
 * 宿主没有 TF 卡：用静态数组模拟 /YMGUI/DATA/*.TXT 的默认内容与增删改。
 * 默认值与板级 user_store.c 完全一致（4 联系人 / 3 待办），这样 selftest
 * 在宿主与板端行为一致；修改在进程内保留（模拟"卡上已落盘"）。 */

static char s_host_c_name[8][24];
static char s_host_c_num[8][20];
static int  s_host_c_n = 0;
static int  s_host_c_init = 0;

static char s_host_t_text[5][40];
static unsigned char s_host_t_done[5];
static int  s_host_t_n = 0;
static int  s_host_t_init = 0;

static char s_host_chat_peer[24];
static char s_host_chat_buf[1024];
static int  s_host_chat_n = 0;

static void host_copy_text(char* dst, int cap, const char* src)
{
    int n = 0;
    if (dst == NULL || cap <= 0) return;
    if (src != NULL)
        while (src[n] != 0 && n < cap - 1) { dst[n] = src[n]; ++n; }
    dst[n] = 0;
}

static void host_contacts_init(void)
{
    static const char* const dn[4] = {"小米", "阿明", "小雨", "工作室"};
    static const char* const dm[4] = {"13800000001", "13800000002", "13800000003", "01000000000"};
    if (s_host_c_init) return;
    for (int i = 0; i < 4; ++i)
    {
        host_copy_text(s_host_c_name[i], 24, dn[i]);
        host_copy_text(s_host_c_num[i], 20, dm[i]);
    }
    s_host_c_n = 4;
    s_host_c_init = 1;
}

int BoardContacts_Count(void)
{
    host_contacts_init();
    return s_host_c_n;
}

int BoardContacts_Get(int i, char* name, int n, char* number, int m)
{
    host_contacts_init();
    if (i < 0 || i >= s_host_c_n) return -1;
    if (name) host_copy_text(name, n, s_host_c_name[i]);
    if (number) host_copy_text(number, m, s_host_c_num[i]);
    return 0;
}

int BoardContacts_Save(int i, const char* name, const char* number)
{
    host_contacts_init();
    if (name == NULL || number == NULL || name[0] == 0 || number[0] == 0) return -2;
    int idx;
    if (i < 0)
    {
        if (s_host_c_n >= 8) return -3;
        idx = s_host_c_n++;
    }
    else
    {
        if (i >= s_host_c_n) return -2;
        idx = i;
    }
    host_copy_text(s_host_c_name[idx], 24, name);
    host_copy_text(s_host_c_num[idx], 20, number);
    return idx;
}

int BoardContacts_Delete(int i)
{
    host_contacts_init();
    if (i < 0 || i >= s_host_c_n) return -2;
    for (int k = i; k + 1 < s_host_c_n; ++k)
    {
        host_copy_text(s_host_c_name[k], 24, s_host_c_name[k + 1]);
        host_copy_text(s_host_c_num[k], 20, s_host_c_num[k + 1]);
    }
    s_host_c_n--;
    return 0;
}

static void host_tasks_init(void)
{
    static const char* const dt[3] = {"计划一次小旅行", "画一点新想法", "停下来休息片刻"};
    if (s_host_t_init) return;
    for (int i = 0; i < 3; ++i)
    {
        host_copy_text(s_host_t_text[i], 40, dt[i]);
        s_host_t_done[i] = 0;
    }
    s_host_t_n = 3;
    s_host_t_init = 1;
}

int BoardTasks_Count(void)
{
    host_tasks_init();
    return s_host_t_n;
}

int BoardTasks_Get(int i, char* text, int n, int* done)
{
    host_tasks_init();
    if (i < 0 || i >= s_host_t_n) return -1;
    if (text) host_copy_text(text, n, s_host_t_text[i]);
    if (done) *done = s_host_t_done[i] ? 1 : 0;
    return 0;
}

int BoardTasks_SetDone(int i, int done)
{
    host_tasks_init();
    if (i < 0 || i >= s_host_t_n) return -2;
    s_host_t_done[i] = done ? 1 : 0;
    return 0;
}

int BoardTasks_Add(const char* text)
{
    host_tasks_init();
    if (text == NULL || text[0] == 0) return -2;
    if (s_host_t_n >= 5) return -3;
    host_copy_text(s_host_t_text[s_host_t_n], 40, text);
    s_host_t_done[s_host_t_n] = 0;
    return s_host_t_n++;
}

int BoardChat_Load(const char* peer, char* out, int n)
{
    if (out == NULL || n <= 0) return -2;
    out[0] = 0;
    if (peer == NULL) peer = "";
    if (s_host_chat_n > 0 && !strcmp(peer, s_host_chat_peer))
    {
        int k = s_host_chat_n < n - 1 ? s_host_chat_n : n - 1;
        memcpy(out, s_host_chat_buf, (size_t)k);
        out[k] = 0;
        return k;
    }
    return 0;
}

int BoardChat_Append(const char* peer, const char* text)
{
    if (text == NULL || text[0] == 0) return -2;
    if (peer == NULL) peer = "";
    if (strcmp(peer, s_host_chat_peer) != 0)
    {
        host_copy_text(s_host_chat_peer, 24, peer);
        s_host_chat_n = 0;
        s_host_chat_buf[0] = 0;
    }
    int tlen = (int)strlen(text);
    if (s_host_chat_n + 3 + tlen + 1 >= (int)sizeof(s_host_chat_buf)) return -4;
    s_host_chat_buf[s_host_chat_n++] = 'm';
    s_host_chat_buf[s_host_chat_n++] = 'e';
    s_host_chat_buf[s_host_chat_n++] = '\t';
    for (int i = 0; i < tlen; ++i) s_host_chat_buf[s_host_chat_n++] = text[i];
    s_host_chat_buf[s_host_chat_n++] = '\n';
    s_host_chat_buf[s_host_chat_n] = 0;
    return 0;
}

/* ===================== 蓝牙收文件（无对端）===================== */

int BoardBt_Start(void) { return -2; }
int BoardBt_Abort(void) { return -1; }
int BoardBt_Busy(void) { return 0; }
int BoardBt_State(void) { return 0; }
int BoardBt_Progress(void) { return 0; }
uint32_t BoardBt_Bytes(void) { return 0u; }
uint32_t BoardBt_Total(void) { return 0u; }
const char* BoardBt_Name(void) { return ""; }
int BoardBt_LastRc(void) { return 0; }
const char* BoardBt_StatusText(void) { return ""; }

/* ===================== 音乐（宿主虚拟 1 首曲目，供 UI 交互回归）=====================
 * 宿主没有 TF 卡也没有 ESP32 音频链路；给一条确定性的虚拟曲目，让音乐 App 的
 * 播放/暂停/进度/切歌 UI 状态机与自检（--selftest）可以走通。 */

static const char s_host_music_name[] = "demo.wav";
static const char s_host_music_path[] = "/YMGUI/MUSIC/demo.wav";
static int      s_music_playing = 0;
static int      s_music_paused = 0;
static uint32_t s_music_pos_ms = 0u;
static uint32_t s_music_total_ms = 0u;

int BoardMusic_Scan(void) { return 1; }
int BoardMusic_Count(void) { return 1; }

int BoardMusic_Name(int i, char* out, int n)
{
    if (i != 0) { copy_text(out, n, ""); return -1; }
    copy_text(out, n, s_host_music_name);
    return 0;
}

int BoardMusic_Size(int i, uint32_t* size)
{
    if (size) *size = 0u;
    if (i != 0) return -1;
    if (size) *size = 44100u * 2u * 10u;   /* 10 s / 44.1 kHz / 16 bit 单声道 */
    return 0;
}

int BoardMusic_Path(int i, char* out, int n)
{
    if (i != 0) { copy_text(out, n, ""); return -1; }
    copy_text(out, n, s_host_music_path);
    return 0;
}

int BoardMusic_Delete(int i) { (void)i; return 2; }

int BoardMusic_Play(int i)
{
    if (i != 0) return -1;
    s_music_playing = 1;
    s_music_paused = 0;
    s_music_pos_ms = 0u;
    s_music_total_ms = 120000u;
    return 0;
}

int BoardMusic_PlayFile(const char* path) { (void)path; return -1; }

void BoardMusic_Stop(void)
{
    s_music_playing = 0;
    s_music_paused = 0;
    s_music_pos_ms = 0u;
    s_music_total_ms = 0u;
}

int BoardMusic_Playing(void) { return s_music_playing; }
int BoardMusic_LastRc(void) { return 0; }
uint32_t BoardMusic_ElapsedMs(void) { return s_music_pos_ms; }
uint32_t BoardMusic_TotalMs(void) { return (s_music_playing || s_music_paused) ? s_music_total_ms : 0u; }

int BoardMusic_Seek(uint32_t ms)
{
    if (!s_music_playing && !s_music_paused) return -1;
    if (ms > s_music_total_ms) ms = s_music_total_ms;
    s_music_pos_ms = ms;
    return 0;
}

int BoardMusic_Pause(void)
{
    if (!s_music_playing) return -1;
    s_music_playing = 0;
    s_music_paused = 1;
    return 0;
}

int BoardMusic_Resume(void)
{
    if (!s_music_paused) return -1;
    s_music_paused = 0;
    s_music_playing = 1;
    return 0;
}

int BoardMusic_Paused(void) { return s_music_paused; }

int BoardMusic_CurrentName(char* out, int n)
{
    if (!s_music_playing && !s_music_paused) { copy_text(out, n, ""); return -1; }
    copy_text(out, n, s_host_music_name);
    return 0;
}

/* ===================== 录音机 / 录音列表（宿主虚拟一段，供 UI 交互回归）=====================
 * 宿主机没有 ES8311/I2S；给一个最小虚拟录音会话：Start→录中，ElapsedMs 按调用次数
 * 递增 50 ms（与 --selftest 的 step_time 50 ms 切片同节拍），Stop→收尾。
 * ⚠ 只为 UI 状态机自检；不代表真实音频数据。 */

static int      s_rec_active = 0;
static int      s_rec_pending = 0;
static int      s_rec_last_rc = 0;
static uint32_t s_rec_elapsed_ms = 0u;
static uint32_t s_rec_bytes = 0u;
static const char s_rec_name[] = "REC_0001.WAV";

int BoardRec_Start(void)
{
    if (s_rec_active) return -1;
    s_rec_active = 1;
    s_rec_pending = 0;
    s_rec_last_rc = 0;
    s_rec_elapsed_ms = 0u;
    s_rec_bytes = 0u;
    return 0;
}

int BoardRec_Stop(void)
{
    if (s_rec_active)
    {
        s_rec_bytes = s_rec_elapsed_ms * 88u;   /* 44.1 kHz / 16 bit 单声道的近似字节数 */
        s_rec_active = 0;
    }
    return 0;
}

int BoardRec_Active(void) { return s_rec_active; }
int BoardRec_Pending(void) { return s_rec_pending; }

uint32_t BoardRec_ElapsedMs(void)
{
    if (s_rec_active)
        s_rec_elapsed_ms += 50u;
    return s_rec_elapsed_ms;
}

uint32_t BoardRec_Bytes(void) { return s_rec_bytes; }
const char* BoardRec_Name(void) { return s_rec_active || s_rec_bytes != 0u ? s_rec_name : ""; }
const char* BoardRec_StatusText(void) { return ""; }
int BoardRec_LastRc(void) { return s_rec_last_rc; }
int BoardRec_Scan(void) { return 0; }
int BoardRec_Level(void) { return 0; }
int BoardRec_MicOk(void) { return 0; }
uint32_t BoardRec_PeakRaw(void) { return 0u; }
int BoardRec_PlayLast(void) { return -1; }
void BoardRec_StopPlay(void) {}
int BoardRec_Playing(void) { return 0; }
int BoardRec_PlayRc(void) { return 0; }

int BoardRec_PlayName(char* out, int n)
{
    copy_text(out, n, "");
    return -1;
}

int BoardRec_EsRc(void) { return 0; }
int BoardRec_AdcRetry(void) { return 0; }
int BoardRec_Count(void) { return 0; }

int BoardRec_ListName(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
    return -1;
}

int BoardRec_ListPath(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
    return -1;
}

int BoardRec_ListSize(int i, uint32_t* size)
{
    (void)i;
    if (size) *size = 0u;
    return -1;
}

uint32_t BoardRec_DurationMs(int i) { (void)i; return 0u; }

int BoardRec_DateText(int i, char* out, int n)
{
    (void)i;
    copy_text(out, n, "");
    return -1;
}

int BoardRec_IsValid(int i) { (void)i; return 0; }
int BoardRec_PlayIndex(void) { return -1; }
int BoardRec_PlayList(int i) { (void)i; return -1; }
void BoardRec_PlayStop(void) {}
int BoardRec_PlayPause(void) { return -1; }
int BoardRec_PlayResume(void) { return -1; }
int BoardRec_PlayPaused(void) { return 0; }
uint32_t BoardRec_PlayElapsedMs(void) { return 0u; }
uint32_t BoardRec_PlayTotalMs(void) { return 0u; }
int BoardRec_PlaySeek(uint32_t ms) { (void)ms; return -1; }

int BoardRec_Delete(int i, int* next_valid)
{
    (void)i;
    if (next_valid) *next_valid = -1;
    return 2;
}

int BoardRec_Rename(int i, const char* newname)
{
    (void)i;
    (void)newname;
    return -1;
}

int BoardRec_Share(int i) { (void)i; return -1; }

/* ===================== 杂项 ===================== */

uint32_t BoardCycNow(void)
{
    return 0u;
}

void PhoneIME_RegisterSelfAvoiding(struct GYobj* root)
{
    (void)root;
}

/* R6 Storage Service：宿主无 TF 卡，异步接口退化为同语义的内存桩。 */
int BoardContacts_SaveAsync(int i, const char* name, const char* number)
{ return BoardContacts_Save(i, name, number); }
int BoardContacts_DeleteAsync(int i)
{ return BoardContacts_Delete(i); }
int BoardTasks_SetDoneAsync(int i, int done)
{ return BoardTasks_SetDone(i, done); }
int BoardTasks_AddAsync(const char* text)
{ return BoardTasks_Add(text); }
int BoardChat_AppendAsync(const char* peer, const char* text)
{ return BoardChat_Append(peer, text); }

/* 宿主桩同步完成：提交即视为落盘成功。 */
static uint32_t s_host_job = 0u;
uint32_t BoardStore_LastJob(void)
{
    s_host_job++;
    return s_host_job;
}
int BoardStore_JobState(uint32_t job_id)
{
    return (job_id != 0u) ? 1 : -2;
}
int user_store_job_pending(void) { return 0; }
