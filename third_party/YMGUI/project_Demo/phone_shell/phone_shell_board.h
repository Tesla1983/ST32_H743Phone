#ifndef PHONE_SHELL_BOARD_H
#define PHONE_SHELL_BOARD_H

#include "YMGUI_Hal.h"

/* ===========================================================================
 * phone_shell 的板级入口（阶段 5）
 *
 * 为什么需要单独一组入口：宿主版的 `main()` 依赖 SDL_LCD_*（窗口/事件/延时）
 * 与 stdio（getenv/atoi/fopen），板上都没有。做成独立入口后
 *   - 应用逻辑**一行都不改**（桌面验证过的行为板上一致）；
 *   - 板级主循环自己掌握时基与刷新节奏（DWT 计时 + 触摸轮询）。
 *
 * 定义在 phone_shell.c 里、由 `PHONE_SHELL_BOARD` 宏开启；宿主构建不定义该宏，
 * 于是 `main()` 照旧、这些入口不存在，两边互不干扰。
 * =========================================================================== */

/* 绑定板级 ctx 与 GYdisp，并完成应用层初始化（校验应用表、挂中文字体、
 * 注册快捷开关、build_ui()，其中 build_ui 末尾会 begin_boot() 进入开机动画）。
 * 返回 0 成功；-1 参数非法，-2 应用表校验失败，-3 快捷开关注册失败。 */
int PhoneShell_BoardInit(GYDISP disp, GYCTX board_ctx);

/* 每个主循环拍调一次：内部等价于 advance(elapsed_ms) + YMGUI_Refresh(ctx)。 */
void PhoneShell_BoardTick(uint32 elapsed_ms);

/* 取内部 ctx（板级做显示自检时需要）。 */
GYCTX PhoneShell_BoardCtx(void);

/* 挂"半透明开关"的持久化回调（2026-10-04 新增）。
 * phone_shell 在**开关真的变化**时回调一次，参数 1=半透明 / 0=不透明。
 * 由板级 main.c 接到 AppConfig_Save —— shell 层不认识 app_config，
 * 与 PhoneLang_SetPersistCallback 是同一套分层套路。
 * ⚠ 必须在 PhoneShell_BoardInit **之前**挂好，否则用户在设置页拨动开关无处落盘。 */
void PhoneShell_SetRibbonPersistCallback(void (*cb)(uint8_t translucent));

/* 挂"屏幕亮度"的持久化回调（2026-10-04 新增，与上一条同构）。
 * phone_shell 在 PhoneHost_SetBrightness 收到**与当前不同**的值时回调一次，
 * 参数是 0..100 的亮度值（不是布尔）。"值相同不回调"这条很关键：
 * 开机时 main.c 会用配置里的值调一次 SetBrightness 同步首帧，
 * 无条件回调会导致每次开机都擦一次 flash。
 * ⚠ 同样必须在 PhoneShell_BoardInit **之前**挂好。 */
void PhoneShell_SetBrightnessPersistCallback(void (*cb)(uint8_t brightness));

/* 挂"音量"的持久化回调（2026-10-12 新增，与亮度完全同构）。
 * phone_shell 在用户松手提交音量时回调一次，参数是 0..100 的音量值。
 * 由板级 main.c 接到 AppConfig_Save + ES8311 音量寄存器。
 * ⚠ 同样必须在 PhoneShell_BoardInit **之前**挂好。 */
void PhoneShell_SetVolumePersistCallback(void (*cb)(uint8_t volume));

/* 设置音量（0..100，越界自动钳位；**值相同则什么都不做**）。
 * 与亮度同款：由 src/main.c 在 PhoneShell_BoardInit 之前用配置里的值调一次，
 * 好让首值就是用户上次拖的那档（音量进不了 framebuffer，不存在"首帧闪一下"，
 * 但 codec 起播时要读到正确的值）。 */
void PhoneHost_SetVolume(int volume);

/* 当前音量 0..100（board 侧每拍可读，与 PhoneHost_GetBrightness 同层同理由）。 */
int PhoneHost_GetVolume(void);

/* 设置屏幕亮度（0..100，越界自动钳位；**值相同则什么都不做**）。
 * 由 src/main.c 在 PhoneShell_BoardInit 之前用配置里的值调一次，好让首帧
 * 就用对亮度（晚一步会先画一帧错的再纠正，用户看得见闪一下）。
 * ⚠ 允许在 ctx 还没建立时调用 —— 内部有 NULL 守卫，此时只记值不重绘。 */
void PhoneHost_SetBrightness(int brightness);

/* ---- 图库（2026-10-08）：相册 app 经这一组接口取 W25Q128 上的图片 ----
 * 为什么要绕一层 board 接口，而不是让 gallery.c 直接 include src/img_store.h：
 *   phone_shell 是 third_party 里的官方 Demo，**不能依赖本工程的 src/**；
 *   已有的亮度/壁纸持久化也是同样的做法（回调 + board 层）。
 * 返回的数据指针指向 **QSPI 的 XIP 窗口**（0x9000_0000 起），是只读的，
 * 对应 YMGUI_DrawImg.h 里 `const GYpx* data` —— 图像不占任何 RAM。
 * ⚠ 退出 memory-mapped 期间（图库导入中）这些**都不能调用**，
 *   见 src/img_store.h 顶部关于 XIP 冲突的说明。 */
int         BoardGallery_Count(void);                       /* 有效图片数 */
int         BoardGallery_Info(int slot, unsigned int *off, unsigned int *len,
                              unsigned int *w, unsigned int *h);
const void *BoardGallery_Pixels(int slot);                  /* NULL = 该槽位无图 */

/* ---- 抓屏降采样用整帧暂存（2026-12-15）----
 * 预览截屏要"块平均"降采样（2×2 / 4×4 块求均值），而 flush 是按 band 逐条回调的，
 * 一个平均块可能跨 band ⇒ 只能先攒整帧再降。板级给出 320×480 的整帧缓冲
 * （AXI 常驻的 _frame_buf，不占 heap），实现见 src/ymgui_port.c。
 * suppress_mirror=1：期间暂时关掉 g_frame_mirror，避免"整帧镜像"那条路在同一拍
 *   把（可能被软件调暗的）band 写进同一缓冲、覆盖这里的未调暗数据；Done 原样恢复。
 * 返回 NULL = 板级没提供（调用方回退逐 band 最近邻老路径）。 */
GYpx* BoardScreen_FrameScratch(int suppress_mirror);
void  BoardScreen_FrameScratchDone(void);

/* 删除第 slot 张（2026-10-11）。
 * 返回：0 = 成功；1 = 图库忙（导入中，拒绝）；2 = 槽位非法；3 = flash 写失败。
 * next_valid：成功时写入"下一张该显示的槽位"，图库删空了则写 -1（可传 NULL）。
 *
 * ⚠ UI 必须改用返回值里的 next_valid 当新下标，不能沿用旧下标：
 *   槽位索引是**物理槽号**不是"第几张"，删掉中间一张后会出现空洞，
 *   继续按旧下标取图会取到空槽（画面空白）。槽位总数是图库内部实现，
 *   这一层负责"找下一张"，UI 只管显示。 */
int         BoardGallery_Delete(int slot, int *next_valid);

/* 从 from 开始（含 from，回绕一圈）找下一个**有效**槽位；没有返回 -1。
 * ⚠ "下一张"必须用它，不能用 (index+1) % total：槽位号是物理槽号、不是"第几张"，
 *   一旦有人删过中间的图，索引就会出现空洞，取模算法会落在空槽上（画面空白）。 */
int         BoardGallery_Next(int from);

/* 当前还能存下的单张最大图字节数；-1 = 导入中（XIP 不可读）。
 * 相册 UI 拿它显示「剩余容量」或「已满」。 */
int         BoardGallery_FreeBytes(void);

/* 清空整本图库（两段式确认在 UI 层做）。返回 0=成功；1=忙；3=flash 失败。 */
int         BoardGallery_Clear(void);

/* ---- 文件管理器：照片 / 笔记分类的真实文件（2026-10-09）----
 * 同一套分层（不让 phone_shell 认识 FatFs）。
 *
 * ⚠ **调用顺序有约束**：BoardPic_Scan() 会真正去读 TF 卡目录（毫秒级），
 *   所以**只在进入分类时调一次**；之后 Count / Name / Size 都读缓存表、不碰卡。
 *   表只有一份、照片与笔记共用 —— 切分类必须重新 Scan，索引不能跨分类混用。
 *
 * 目录固定为 /YMGUI/PIC（.bmp）与 /YMGUI/NOTE（.txt），Scan 内部会 f_mkdir
 * 保证目录存在，所以空卡第一次进分类也能得到 0 而不是失败。
 * 诊断量 g_scan_n / g_scan_cyc / g_scan_fs_rc 可直接 SWD 读。 */
int  BoardPic_Scan(void);                                   /* 扫一次，返回条目数；<0 = 目录打不开 */
int  BoardPic_Count(void);                                  /* 上次扫描的条目数 */
int  BoardPic_Name(int i, char* out, int n);                /* 文件名（不含目录），i 越界返回 -1 */
int  BoardPic_Size(int i, uint32_t* size);                  /* 字节数 */
int  BoardPic_Import(int i);                                /* 异步导入到图库：0=已排队，<0=没排上 */
int  BoardPic_Busy(void);                                   /* 1 = 正在导入（导入中不要重复点） */
int  BoardPic_LastRc(void);                                 /* 上一次导入的返回码（0 = 成功） */
/* 返回码里唯一需要 UI 特判的一个：这张图**已经在图库里**（导入去重，2026-10-18）。
 * ⚠ 它不算失败：像素数据完整、只是与已有条目逐字节相同，所以没有新增条目。
 *   数值必须与 src/img_store.h 的 RC_DUP 保持一致（改那边要同步这里）。 */
#define BOARD_PIC_RC_DUP   17

/* ---- 笔记分类：/YMGUI/NOTE 下的 .txt ----
 * ⚠ **文件名一律用 ASCII**（note0.txt / note1.txt …），不拿标题当文件名：
 *   卡是 FAT32 + FF_CODE_PAGE=936，中文文件名要过 CP936 转码，写进去再读回来
 *   未必逐字节一致；而笔记正文是 UTF-8 原样读写，不受影响。
 *   ⇒ 标题存正文第一行，文件名只当槽位 id。 */
int  BoardNote_Scan(void);                                  /* 扫一次，返回条目数 */
int  BoardNote_Count(void);
int  BoardNote_Name(int i, char* out, int n);
int  BoardNote_Size(int i, uint32_t* size);
/* 删除第 i 个文件（真删 + 立刻重扫，使后续下标有效）。
 * 返回：0=成功  2=下标无效  -1=卡未挂载  -3=路径拼接失败  -4=f_unlink 失败。 */
int  BoardPic_Delete(int i);
int  BoardNote_Delete(int i);
/* 读第 i 条正文到 out（NUL 结尾），返回读到的字节数；<0 = 失败 */
int  BoardNote_Load(int i, char* out, int n);
/* 写正文：i >= 0 覆盖第 i 条，i < 0 新建一个文件。返回写入后的索引；<0 = 失败 */
int  BoardNote_Save(int i, const char* text);

/* ---- 本机用户数据（P1-D，2026-12-18）：通讯录 / 待办 / 聊天记录 ----
 * 落盘在 TF 卡 /YMGUI/DATA 下的 TXT 文件（说明见 src/user_store.h）。
 * 与 BoardNote_* 同一分层：phone_shell 只拿数据，不认识 FatFs / 文件格式。
 * 所有返回值 <0 表示失败（诊断量 g_db_rc 为最近错误）。 */

/* 通讯录（最多 8 条，按插入顺序；卡上无文件时给 4 条默认联系人）。
 * Get：0 成功，<0 下标越界；name/number 传 NULL 表示不要该字段。
 * Save：i>=0 覆盖第 i 条，i<0 追加；成功返回写后下标（>=0），<0 失败。
 *        （保存时会过滤 \t/\r/\n；姓名/号码为空返回 <0）
 * Delete：删除第 i 条并把后续条目前移；0 成功，<0 失败。 */
int  BoardContacts_Count(void);
int  BoardContacts_Get(int i, char* name, int n, char* number, int m);
int  BoardContacts_Save(int i, const char* name, const char* number);
int  BoardContacts_Delete(int i);

/* 待办（最多 5 条；卡上无文件时给 3 条默认待办）。
 * Get：0 成功；done 写 0/1。SetDone：更新勾选并落盘，0 成功/<0 失败。
 * Add：追加一条（文本为空返回 <0），成功返回新下标（>=0），<0 失败。 */
int  BoardTasks_Count(void);
int  BoardTasks_Get(int i, char* text, int n, int* done);
int  BoardTasks_SetDone(int i, int done);
int  BoardTasks_Add(const char* text);

/* 聊天记录（按会话对象号码各一份 /YMGUI/DATA/CHAT_<号码>.TXT）。
 * Load：读该对象的历史记录到 out（NUL 结尾；每行 "me\t文本\n"），返回字节数（>=0，
 *       无记录=0），out 太小或出错返回 <0。
 * Append：追加一条 "me\t文本\n" 并落盘；0 成功，<0 失败。 */
int  BoardChat_Load(const char* peer, char* out, int n);
int  BoardChat_Append(const char* peer, const char* text);

/* R6 Storage Service：UI 优先用 Async 版本，内存立即生效、
 * FatFs 事务由主循环 user_store_poll() 分阶段推进；返回值语义同上。 */
int  BoardContacts_SaveAsync(int i, const char* name, const char* number);
int  BoardContacts_DeleteAsync(int i);
int  BoardTasks_SetDoneAsync(int i, int done);
int  BoardTasks_AddAsync(const char* text);
int  BoardChat_AppendAsync(const char* peer, const char* text);
/* R9-04：异步事务状态查询。LastJob=最近提交编号；JobState: 0=排队/写入中，
 * 1=已落盘校验通过，<0=失败（-4 事务失败 / -2 未知）。 */
uint32_t BoardStore_LastJob(void);
int      BoardStore_JobState(uint32_t job_id);

/* ---- 蓝牙收文件（P5，2026-10-10）----
 * 链路：手机 --(经典蓝牙 SPP)--> ESP32 --(SPI 从机)--> STM32 --(FatFs)--> TF 卡
 *                                                       --> 图库导入 --> 相册可见
 *
 * 这一层存在的理由与 BoardPic_* 完全一样：phone_shell 不许 include src/bt_recv.h。
 * 实现是纯转发（src/bt_recv.c 末尾），逻辑都在 src/bt_recv.c 上半部分。
 *
 * ⚠ **文件的落地与"进没进相册"是两件事**：收完先写 /YMGUI/PIC 下的 .bmp，
 *   然后由 img_store 异步导入图库；导入期间读 XIP 会触发 BusFault，
 *   所以导入是异步的（见 src/img_store.h）。UI 里"接收完成"只代表写盘成功。
 * ⚠ 收的是什么文件、多大，由**对端**在 OPEN 阶段告知（手机发的文件头），
 *   不是本板决定的 —— 所以 BoardBt_Total() 在拿到文件头之前是 0，
 *   这时进度条要画"不定长"态，别拿 0/0 算百分比。 */
int         BoardBt_Start(void);      /* 开始接收：开 BT 无线 + 起 SPP 服务端 + 开会话。
                                       * 0 = 已发起；-1 = 已有会话在跑；-2 = 链路无对端 */
int         BoardBt_Abort(void);      /* 中止并删掉半截文件；0 = 已中止，-1 = 本来没有会话 */
int         BoardBt_Busy(void);       /* 1 = 会话在跑（UI 该显示进度条而不是"开始"按钮）*/
int         BoardBt_State(void);      /* BT_RECV_IDLE/WAIT/RECV/DONE/ERROR = 0/1/2/3/4 */
int         BoardBt_Progress(void);   /* 0..100；**-1 = 总长还未知**（画不定长态）*/
uint32_t    BoardBt_Bytes(void);      /* 已写进 TF 的字节数 */
uint32_t    BoardBt_Total(void);      /* 对端声明的总字节数；0 = 未知 */
const char* BoardBt_Name(void);       /* 落地的文件名（不含目录）；无 = "" */
int         BoardBt_LastRc(void);     /* 最近一次会话结果码：0 = 成功，<0 = 失败阶段 */
const char* BoardBt_StatusText(void); /* 可直接画的一行中文状态 */

/* ---- ESP32 上行链路：NTP 时间 + 天气（2026-10-08）----
 * 声明实际在 src/uart_link.h（那里有完整的协议与踩坑说明），这里只是转一手，
 * 让 phone_shell 不用直接 include src 下的头。
 * 与图库同一套分层：UI 只拿"能直接画的字符串"，温度×10 → "20℃"、wday → "星期四"
 * 这类换算全部在 src/uart_link.c 里。
 *
 * ⚠ 只在板级构建里引：uart_link.h 在 src/ 下，宿主（SDL 桌面）构建**没有**这个头，
 *   无条件 include 会直接编不过。与 phone_ime.c 里那处同款条件编译。 */
#if defined(PHONE_SHELL_BOARD)
#include "uart_link.h"
#endif

/* 读回当前亮度（0..100）。本来就存在于 phone_host.h，但本工程的 board 侧
 * （src/main.c）只包含本头，而 main 需要**每拍**读它去换算背光 PWM 占空比
 * （拖动滑杆时走的是 Preview 路径、不触发落盘回调，所以不能靠回调拿值）。
 * ⚠ 不要为了这一个声明把 phone_host.h 整个引进来：那会把 APP 层依赖也带进
 *   board 侧，而本工程刻意让 board 只依赖 phone_shell_board.h 这一层。 */
int PhoneHost_GetBrightness(void);

/* 统计当前 UI 的**可见对象数**（不含 Hidden 的），并把最大树深写进 *out_max_depth。
 * 用途：每 band 的固定开销 ∝ 对象数 × 树深，数出来才知道裁剪/减 band 能省多少。 */
int PhoneShell_BoardObjStats(int* out_max_depth);

/* ---- 输出静音（2026-10-18 补丁32）：控制中心「静音」瓦片的板级落地 ----
 * 【为什么不复用音量滑杆】静音**不改用户的音量设定**：关掉静音后要回到原来的档位。
 *   若用"把音量设 0"实现，用户的设定就被改掉了，且重启后仍然 0（"开机没声音"）。
 * 实现在 src/main.c（g_audio_mute 与 g_audio_volume 在同一处，合成走
 * es8311_ui_volume_effective()）。播放中调用立即生效（写 REG32），
 * 未播放时只记标志 —— 随后起播的 ramp 目标也是 0。 */
int         BoardAudio_MuteOn(void);                /* 1 = 静音中 */
void        BoardAudio_SetMute(int on);             /* 幂等；只压输出，不动用户音量设定 */

/* ---- 音乐：TF 卡 /YMGUI/MUSIC 下的 .wav（2026-10-12）----
 * 与 BoardPic_* / BoardNote_* 同一套分层：phone_shell 不认识 FatFs，
 * 实现在 src/wav_play.c（播放链路）与 src/img_store.c（目录扫描表）。
 *
 * ⚠ 扫描表只有一张、与照片/笔记共用 ⇒ 切分类必须重新 Scan，索引不能跨分类混用。
 * ⚠ 播放是**流式**的：数据从 TF 卡边读边送 I2S，不在 RAM 里放整首歌（一首
 *   48 828 Hz/16 bit 的歌 154 秒 ≈ 15 MB，板上 RAM 总共才 1 MB 级）。
 * ⚠ 采样率：I2S 的 fs 由 MCLK 固定为 48 828 Hz，文件不是这个率就会变速变调
 *   （48 k 文件快 1.7% 听不出；44.1 k 会慢 10.7%，明显不对）。 */
int         BoardMusic_Scan(void);                  /* 扫一次，返回条目数；<0 = 目录打不开 */
int         BoardMusic_Count(void);
int         BoardMusic_Name(int i, char* out, int n);
int         BoardMusic_Size(int i, uint32_t* size);
/* 补丁30：/YMGUI/MUSIC 的完整路径与删除（文件管理器新增的「音乐」分类用）。
 * ⚠ 扫描表与照片/笔记共用一张 ⇒ 进「音乐」分类必须先 BoardMusic_Scan()，
 *   进去后别再调 BoardPic_Scan/BoardNote_Scan，否则表被覆盖、下标全错。 */
int         BoardMusic_Path(int i, char* out, int n);
int         BoardMusic_Delete(int i);   /* 0=成功 2=下标无效 -1=未挂载 -3=路径错 -4=删失败 */
int         BoardMusic_Play(int i);                 /* 0 = 已起播；<0 = 失败（看 g_wav_rc）*/
/* 播放任意路径的 WAV（补丁29）：文件管理器的「播放」用它把录音交给音乐 App。
 * 不走 /YMGUI/MUSIC 扫描表 —— 录音在 /YMGUI/RECORD，下标语义不同，套用会播错文件。 */
int         BoardMusic_PlayFile(const char* path);  /* 0 = 已起播；<0 = 失败 */
void        BoardMusic_Stop(void);
int         BoardMusic_Playing(void);               /* 1 = 在播 */
int         BoardMusic_LastRc(void);                /* 上一次动作的返回码（UI 直接显示）*/
uint32_t    BoardMusic_ElapsedMs(void);             /* 已播毫秒（按文件采样率折算）*/
uint32_t    BoardMusic_TotalMs(void);               /* 总时长毫秒 */
int         BoardMusic_Seek(uint32_t ms);           /* 跳播到指定毫秒（拖动进度条用）*/
int         BoardMusic_Pause(void);                 /* 暂停：停出音但保留文件句柄与位置（可续播）*/
int         BoardMusic_Resume(void);                /* 从暂停处（或暂停后 seek 到的新位置）续播 */
int         BoardMusic_Paused(void);                /* 1 = 有暂停会话（可续播），0 = 无 */
int         BoardMusic_CurrentName(char* out, int n);/* 当前在播/暂停曲目名（停止返回 <0，out=""）*/

/* ---- 录音机：MIC → ES8311 ADC → I2S2 主收 → WAV 落卡（2026-10-16 补丁18）----
 * 与 BoardMusic_* / BoardPic_* 同一套分层：phone_shell 不认识 FatFs/I2S/ES8311，
 * 实现在 src/audio_rec.c（引擎 + 文件）与 src/audio_out.c（I2S2 主收 + DMA）。
 *
 * ⚠⚠ 硬件前提：ES8311 模块的 **DOUT 必须接到排针 P2-9（PC2 = I2S2_SDI）**。
 *   本工程放音只用模块 DIN（STM32 PB15 驱动），**DOUT 一直是空着的**（接线表里那行
 *   写的就是"录音才接"）。没接时链路照常"跑通"、文件照常生成，但内容是悬空电平 ⇒
 *   判据看 g_cap_peak_l/r 与 g_cap_dc_l/r（tools/rec_check.py 直接给结论）。
 *
 * ⚠ 与放音**互斥**：I2S2 同一时刻只能主发或主收（RM0433 §50.7.6）⇒ 录音前必须先停音乐。
 *   BoardRec_Start() 会自己发起"停音乐"，并从**下一拍**开始录；这期间返回 2（准备中），
 *   App 应当照常每拍调它、把按钮显示成"准备中…"，而不是把主循环阻塞住等。 */
int         BoardRec_Start(void);      /* 0=已开始录音；2=准备中（下一拍再调）；<0=失败 */
int         BoardRec_Stop(void);       /* 停止并把 WAV 头回填成真实长度；0=已停 */
int         BoardRec_Active(void);     /* 1=正在录音 */
int         BoardRec_Pending(void);    /* 1=正在准备（等放音停完）*/
uint32_t    BoardRec_ElapsedMs(void);  /* 已录毫秒（按**帧数**折算，不是按 tick）*/
uint32_t    BoardRec_Bytes(void);      /* 已写入文件的数据字节数 */
const char* BoardRec_Name(void);       /* 落地文件名（不含目录）；无 = "" */
const char* BoardRec_StatusText(void); /* 可直接画的一行中文状态 */
int         BoardRec_LastRc(void);     /* 最近一次动作码：0=成功，<0=失败阶段（见 src/audio_rec.c）*/
int         BoardRec_Scan(void);       /* 扫一次 /YMGUI/RECORD，返回其中的文件数 */
int         BoardRec_Level(void);      /* 当前输入电平 0..100（取 L/R 采样峰值较大者）*/
int         BoardRec_MicOk(void);      /* 1 = 本次录音采到过明显信号；0 = 一直很小
                                        * ⇒ UI 应当如实提示"未检测到麦克风信号"而不是
                                        * 继续显示"录音中"（假数据零容忍）*/
uint32_t    BoardRec_PeakRaw(void);    /* 原始峰值 0..32767（排障/验收脚本用）*/
/* ---- 试听（2026-10-16 补丁18b）----
 * 把**最近一段**录音（目录里编号最大的 REC_xxxx.WAV）用同一块板、同一只喇叭放出来。
 * 复用音乐播放链路（wav_play）⇒ 起播安全栅/音量 ramp/DMA 路径与音乐 App 完全一致，
 * 所以"试听有没有爆音"等价于"播放有没有爆音"，不是另一条待验证的路径。
 * ⚠ 与录音互斥（I2S2 主发/主收二选一）：录音中调 PlayLast() 会先**正常收尾**再放。 */
int         BoardRec_PlayLast(void);   /* 0=已起播；-1 没有录音；<0 其它（同 wav_play_start）*/
void        BoardRec_StopPlay(void);   /* 停止试听（不动文件）*/
int         BoardRec_Playing(void);    /* 1 = 正在试听出声 */
int         BoardRec_PlayRc(void);     /* 最近一次试听的返回码（映射失败文案用）*/
int         BoardRec_PlayName(char* out, int n); /* 正在试听的文件名；<0 = 没有 */
/* ★ 补丁18c：录音起不来时，**为什么**起不来（旧实现只给一个 -2，用户无从判断）：
 *   0 = 正常 / -1 = ES8311 回读不符（I2C 丢写，已自动重试）/
 *  -3 = 总线上找不到 ES8311（模块没接好或接线松）/ -4 = I2C 总线本身起不来。 */
int         BoardRec_EsRc(void);
int         BoardRec_AdcRetry(void);   /* ADC 配置"整段重试"的累计次数（排障用）*/

/* ---- 文件管理器录音卡片（2026-10-16 补丁19）----
 * 在 BoardRec_* 基础上再开一组"按索引枚举 / 播放 / 删除 / 重命名 / 分享"的接口，
 * 让文件管理器把 /YMGUI/RECORD 里的录音当成卡片列出。
 * ⚠ 与 BoardRec_PlayLast() 复用**同一个** wav_play 会话（一次只能放一个），
 *   文件管理器起的播放也会体现在 BoardRec_Playing() 上。 */
int         BoardRec_Count(void);                  /* 枚举到的录音条数 */
int         BoardRec_ListName(int i, char* out, int n);  /* 第 i 条文件名（不含目录）*/
/* 第 i 条完整路径（补丁29）：文件管理器「播放」把它交给音乐播放器，UI 不自己拼目录。 */
int         BoardRec_ListPath(int i, char* out, int n);
int         BoardRec_ListSize(int i, uint32_t* size);    /* 字节数 */
uint32_t    BoardRec_DurationMs(int i);             /* 时长（按 WAV 头 data 区折算；损坏=0）*/
int         BoardRec_DateText(int i, char* out, int n);  /* "YYYY-MM-DD HH:MM"；无日期="无日期" */
int         BoardRec_IsValid(int i);                /* 1 = WAV 头可解析（可播放）；0 = 损坏 */
int         BoardRec_PlayIndex(void);               /* 当前在放/暂停的卡片下标；-1 = 无 */
int         BoardRec_PlayList(int i);               /* 播放第 i 条；返回码同 wav_play_start */
void        BoardRec_PlayStop(void);                /* 停当前播放 */
int         BoardRec_PlayPause(void);
int         BoardRec_PlayResume(void);
int         BoardRec_PlayPaused(void);
uint32_t    BoardRec_PlayElapsedMs(void);
uint32_t    BoardRec_PlayTotalMs(void);
int         BoardRec_PlaySeek(uint32_t ms);
int         BoardRec_Delete(int i, int* next_valid);     /* 删第 i 条；成功写回 next_valid(-1=空) */
int         BoardRec_Rename(int i, const char* newname);  /* 重命名；返回新下标 / <0 失败 */
int         BoardRec_Share(int i);                      /* 复制到 /YMGUI/SHARE；0 = 成功 */

/* ---- 输入法自测（SWD 触发，无需碰屏）----
 * 板上没有物理键盘也没有 stdio，"看着屏幕上有没有候选"不算可靠判据。
 * 这里把「打开笔记 → 聚焦输入框 → 逐字母敲软键盘」做成可由 SWD 触发的状态机，
 * 敲的每一个字母都走手指点键那个真实的 action() 处理器。
 *
 *   g_ime_test = 1   启动；跑完（成功或失败）自动清 0
 *   g_ime_step       0 未启动 / 1 已发打开 / 2 等开场动画 / 3 已聚焦 / 4 已输入 / 5 已上屏 / 6 结束
 *   g_ime_rc         0 = 成功；-1 找不到 notes；-2 打开失败；
 *                    -3 树里没有可用输入框；-4 拼音字母没被全部接收；
 *                    -5 词典没给出候选；-6 上屏失败
 *   g_ime_pinyin[16] 待验证的拼音串（SWD 先写串再置 g_ime_test = 1，省得每次换词重烧 flash）
 * 结果读 phone_ime.h 里的 PhoneIME_BoardCand[] / PhoneIME_BoardCandCount（候选）
 * 与 PhoneIME_BoardText（上屏后目标输入框的完整文本）。 */
extern volatile int g_ime_test;
extern volatile int g_ime_step;
extern volatile int g_ime_rc;
extern volatile char g_ime_pinyin[16];

/* ---- 输入法按键耗时台架（2026-10-07，方案 B 验收用）----
 * 目的：把"每次按键要多久"从估算变成板上实测。方案 B 把词组词典搬去外部 flash
 * 之后，`imeCandidatesReset()` 里多了一段 XIP 顺序读，这笔钱必须量出来。
 *
 * 只在 YMGUI_XIP_BENCH=ON 的构建里存在（与 case 20~30 同一口径，不进出货构建）。
 *
 *   g_ime_bench_py[32]  待测拼音串（SWD 先写串，再置 g_ime_bench_cmd = 1）
 *   g_ime_bench_cmd     1 = 跑一次；跑完固件清 0
 *   g_ime_bench_cyc_r   imeCandidatesReset() 的周期数（建候选索引：扫词典）
 *   g_ime_bench_cyc_f   extendPrefixCandidates(6) 的周期数（惰性取满 6 个候选）
 *   g_ime_bench_words   这次一共产生了多少个候选
 * 候选串照旧落在 PhoneIME_BoardCand[] / PhoneIME_BoardCandCount。
 *
 * 【为什么拆成两段】reset 是"扫词典 + 组合 DP"，fill 是"惰性从游标里取词"。
 * 前者随拼音长度线性放大（每多一个字母多扫一次桶），后者基本恒定 —— 拆开
 * 才知道该优化哪一段。 */
#if defined(YMGUI_XIP_BENCH)
extern volatile char     g_ime_bench_py[32];
extern volatile uint32_t g_ime_bench_cmd;
extern volatile uint32_t g_ime_bench_cyc_r;
extern volatile uint32_t g_ime_bench_cyc_f;
extern volatile uint32_t g_ime_bench_words;
void PhoneIME_BoardBenchPoll(void);
#endif

/* DWT_CYCCNT 快照。phone_ime.c 不直接碰 CMSIS 寄存器，走板级这一层。
 * ⚠ 调用前必须已开 DWT 的 CYCCNT（main.c 的 board_init 里做的）。 */
uint32_t BoardCycNow(void);

#endif /* PHONE_SHELL_BOARD_H */
