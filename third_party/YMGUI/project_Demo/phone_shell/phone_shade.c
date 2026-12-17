#include "phone_ui.h"
#include "phone_shade.h"
#include "phone_host.h"
#include "YMGUI_Image.h"
#include "phone_quick.h"
#include "phone_quick_builtin.h"
#include "phone_shell_board.h"   /* BoardNet_*：控制中心顶部的日期/时间也走上行链路 */

/* 控制中心（下拉抽屉）的高度与"收起"时的 y 坐标。
 *
 * 【为什么 2026-10-12 从 448 改成 480（= 全屏 H）】亮度下面新增了**音量**滑杆
 *   （一整行 36 px + 4 px 间距），而 448 高的 sheet 里从亮度到"收起"按钮
 *   已经排满（收起按钮 423..446，只剩 2 px）。硬塞只有两条路：把通知卡片
 *   和快捷瓦片一起压小（改第三方 demo 的视觉比例），或者把 sheet 放满屏。
 *   选后者：**元素尺寸一个都不变**，只把通知区块整体下移 38 px。
 *
 * ⚠ 代价：overlay 现在覆盖 y=448..480，会压住底部导航栏（navigation）。
 *   抽屉开着时点底部导航栏 ⇒ 命中 overlay ⇒ 只是收起抽屉（与"先关抽屉"
 *   的既有语义一致，不影响自检断言）；抽屉一收起导航栏就恢复可点。
 *
 * ⚠ 所有展开/收起坐标必须走这两个常量 —— 别再写 -448 / 448 字面量。 */
#define SHADE_H        480
#define SHADE_HIDDEN_Y (-SHADE_H)

static GYCTX ctx;
/* 控制中心顶部的日期与时间。原来是硬编码的 "09:41" / "9月29日 星期二"，
 * 而 sheet 只在 PhoneShade_Init 里建一次 ⇒ 不改就是**永远停在初始值**。
 * 句柄存下来，由 PhoneShade_Update 每 500 ms 刷。 */
static GYOBJ shade_clock, shade_date;
static char s_shade_hm[8], s_shade_date[40];
static uint32 s_shade_acc;
static GYOBJ trigger, overlay, sheet, tiles[PHONE_QUICK_CAPACITY], bright, volume, cards[2], empty, preview, preview_image;
static int enabled, visible, closing, start_y, drag_origin, dragging;
static int notices[2] = {1, 1}, quick_page;
static int clearing;
static GYOBJ page_label, page_prev, page_next;
static int last_active[PHONE_QUICK_CAPACITY];
static GYpx* captured;
static int capture_shift_used;   /* captured 是按哪一档倍数申请的：0=原尺寸，1=1/2，2=1/4 */
static GYimg capture_image;
static void transparent_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	(void)obj;
	(void)s;
	(void)a;
}
static void backdrop_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	(void)obj;
	YMGUI_Draw_Fill(s, a, RGB(14, 20, 36), 160);
}

static void refresh(void)
{
	for (int i = 0; i < PhoneQuick_Count(); ++i)
	{
		YMGUI_Obj_SetHidden(tiles[i], i / 8 != quick_page);
		YMGUI_Obj_Invalidate(tiles[i]);
	}
	if (page_label)
	{
		char text[24];
		snprintf(text, sizeof(text), "%d/%d", quick_page + 1, (PhoneQuick_Count() + 7) / 8);
		PhoneUI_text_set(page_label, text);
	}
	for (int i = 0; i < 2; ++i)
		YMGUI_Obj_SetHidden(cards[i], !notices[i]);
	YMGUI_Obj_SetHidden(empty, notices[0] || notices[1]);
}
static void tile_draw(GYOBJ obj, GYSURFACE surface, const GYrect* a)
{
	const PhoneQuick* feature = obj->user_data;
	GYsurface clipped = *surface;
	if (!GY_Rect_Intersect(&clipped.clip, a, &surface->clip))
		return;
	GYSURFACE s = &clipped;
	GYcolor bg = feature->active && feature->active() ? RGB(77, 100, 221) : RGB(42, 51, 70);
	if (obj->state & GY_STATE_Pressed)
		bg = RGB(103, 120, 201);
	PhoneUI_rounded(s, a, bg, 8, 255);
	int x = a->x + a->w / 2, y = a->y + 20;
	if (feature->draw_icon)
		feature->draw_icon(s, x, y, bg);
	else
		PhoneUI_icon_draw(s, ICON_SETTINGS, x, y, bg);
	char title[96];
	snprintf(title, sizeof(title), "%s", feature->title);
	while (PhoneUI_text_width(title, 0) > a->w - 10 && title[0])
	{
		size_t n = strlen(title) - 1;
		while (n && ((unsigned char)title[n] & 0xc0) == 0x80)
			--n;
		title[n] = 0;
	}
	PhoneUI_draw_text(s, title, WHITE, 0, x, a->y + 37);
}
static void page_click(GYOBJ obj)
{
	int last = (PhoneQuick_Count() - 1) / 8;
	if (obj == page_next && quick_page < last)
		++quick_page;
	if (obj == page_prev && quick_page > 0)
		--quick_page;
	refresh();
}
static void notification_draw(GYOBJ obj, GYSURFACE surface, const GYrect* a)
{
	GYsurface clipped = *surface;
	if (!GY_Rect_Intersect(&clipped.clip, a, &surface->clip))
		return;
	GYSURFACE s = &clipped;
	int message = obj == cards[0];
	PhoneUI_rounded(s, a, RGB(42, 51, 70), 8, 255);
	GYrect icon = {a->x + 9, a->y + 13, 24, 24};
	PhoneUI_rounded(s, &icon, message ? RGB(64, 143, 217) : RGB(193, 147, 66), 5, 255);
	PhoneUI_draw_text(s, message ? "信" : "晴", WHITE, 2, a->x + 21, a->y + 16);
	const char* title = message ? "小雨 · 聊天" : "天气提醒";
	const char* detail = message ? "今天一起去散步吗？" : "今天晴，适合出门";
	PhoneUI_draw_text(s, title, WHITE, 2, a->x + 44 + PhoneUI_text_width(title, 2) / 2, a->y + 6);
	PhoneUI_draw_text(s, detail, RGB(162, 174, 198), 2, a->x + 44 + PhoneUI_text_width(detail, 2) / 2, a->y + 28);
}
static void slider_panel_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	(void)obj;
	PhoneUI_rounded(s, a, RGB(34, 43, 62), 8, 255);
}
static void close_click(GYOBJ obj)
{
	(void)obj;
	PhoneShade_Close(1);
}
static void preview_close(GYOBJ obj)
{
	(void)obj;
	YMGUI_Obj_SetHidden(preview, 1);
}
void PhoneShade_Capture(void)
{
	PhoneShade_Close(0);
	/* 先试全尺寸；申请不到退到 1/2（160×240 = 76.8KB，预览 1:1 不再放大发虚），
	 * 再不行才退到 1/4（见 phone_ui.h 的说明）。比例必须告诉抓屏侧，
	 * 否则步长不一致会写出错位的图。 */
	int shift = 0;
	if (!captured)
	{
		captured = GY_malloc1(W * H * sizeof(GYpx));
		if (!captured)
		{
			shift = 1;
			captured = GY_malloc1((W >> 1) * (H >> 1) * sizeof(GYpx));
		}
		if (!captured)
		{
			shift = PHONE_BACKDROP_SHIFT;
			captured = GY_malloc1(PHONE_BACKDROP_W * PHONE_BACKDROP_H * sizeof(GYpx));
		}
	}
	else
	{
		shift = capture_shift_used;   /* 复用上次成功申请到的那档 */
	}
	if (!captured)
	{
		PhoneHost_Notice("截屏", "内存不足，未截取画面");
		return;
	}
	capture_shift_used = shift;
	PhoneHost_SetCaptureShift(shift);
	PhoneHost_Capture(captured);
	PhoneHost_SetCaptureShift(0);   /* 立刻复位：别人的抓屏是全尺寸契约 */
	capture_image = (GYimg){.data = captured,
							.w = (GYcoord)(W >> shift),
							.h = (GYcoord)(H >> shift)};
	YMGUI_Image_SetSrc(preview_image, &capture_image);
	PhoneShade_Open();
	YMGUI_Obj_SetHidden(preview, 0);
}
static void tile_event(GYOBJ obj, GYEvent event)
{
	if (event == GY_EVENT_Pressed || event == GY_EVENT_Released || event == GY_EVENT_ReleasedOff)
		YMGUI_Obj_Invalidate(obj);
	if (event != GY_EVENT_Clicked)
		return;
	const PhoneQuick* feature = obj->user_data;
	feature->activate();
	refresh();
}
static void brightness_changed(GYOBJ obj, int32 value)
{
	(void)obj;
	PhoneHost_SetBrightness(value);
}
/* 音量滑杆（2026-10-12 新增，与亮度同构：拖动中走 Preview、松手走 Set 落盘）。
 * ⚠ 这里调的是 PhoneHost_SetVolume —— 与 YMGUI_Slider 的"changed 回调在松手时
 *   也发一次"的语义一致（亮度那条走的就是这条路，验过）。 */
static void volume_changed(GYOBJ obj, int32 value)
{
	(void)obj;
	PhoneHost_SetVolume(value);
}
/* 收起中途也提交清空，取消动画后复位隐藏卡片，重开不留下半截卡片。 */
static void finish_clear(void)
{
	clearing = 0;
	for (int i = 0; i < 2; ++i)
	{
#if YMGUI_ANIM
		YMGUI_Anim_CancelObject(cards[i]);
#endif
		notices[i] = 0;
		YMGUI_Obj_SetHidden(cards[i], 1);
		PhoneUI_set_pos(cards[i], 14, cards[i]->area.y);
	}
	refresh();
}
static void clear_click(GYOBJ obj)
{
	(void)obj;
	if (clearing || (!notices[0] && !notices[1]))
		return;
	clearing = 1;
#if YMGUI_ANIM
	int order = 0;
	for (int i = 0; i < 2; ++i)
	{
		if (!notices[i])
			continue;
		GYANIM anim = YMGUI_Anim_MoveTo(cards[i], W + 8, cards[i]->area.y, 240, GY_ANIM_EASE_IN);
		if (anim)
			YMGUI_Anim_SetDelay(ctx, anim, (uint32)(order++ * 55));
		else
			PhoneUI_set_pos(cards[i], W + 8, cards[i]->area.y);
	}
#else
	finish_clear();
#endif
}
static void notification_click(GYOBJ obj)
{
	if (clearing)
		return;
	int id = obj == cards[0] ? 0 : 1;
	notices[id] = 0;
	PhoneShade_Close(0);
	PhoneHost_Open(id ? WEATHER : MESSAGES, NULL);
}
static void drag_event(GYOBJ obj, GYEvent event)
{
	if (!enabled)
		return;
	if (event == GY_EVENT_Pressed)
	{
		start_y = ctx->point_y;
		drag_origin = visible ? sheet->area.y : SHADE_HIDDEN_Y;
		dragging = 0;
#if YMGUI_ANIM
		YMGUI_Anim_CancelObject(sheet);
#endif
	}
	else if (event == GY_EVENT_Pressing)
	{
		int delta = ctx->point_y - start_y;
		if (abs(delta) < 5 && !dragging)
			return;
		dragging = 1;
		if (!visible)
		{
			PhoneIME_Hide();
			visible = 1;
			closing = 0;
			YMGUI_Obj_SetHidden(overlay, 0);
		}
		int y = drag_origin + delta;
		if (y < SHADE_HIDDEN_Y)
			y = SHADE_HIDDEN_Y;
		if (y > 0)
			y = 0;
		PhoneUI_set_pos(sheet, 0, y);
	}
	else if (event == GY_EVENT_Released || event == GY_EVENT_ReleasedOff)
	{
		if (!ctx->pressed_obj)
		{
			if (drag_origin == SHADE_HIDDEN_Y)
				PhoneShade_Close(0);
			else
				PhoneShade_Open();
			dragging = 1;
		}
		else if (dragging)
		{
			int delta = ctx->point_y - start_y;
			if ((drag_origin == SHADE_HIDDEN_Y && delta > 45) || (drag_origin != SHADE_HIDDEN_Y && delta > -65))
				PhoneShade_Open();
			else
				PhoneShade_Close(1);
		}
	}
	else if (event == GY_EVENT_Clicked && !dragging)
	{
		if (obj == trigger)
			PhoneShade_Open();
		else
			PhoneShade_Close(1);
	}
}
void PhoneShade_Open(void)
{
	if (!enabled)
		return;
	PhoneIME_Hide();
	if (!visible)
		PhoneUI_set_pos(sheet, 0, SHADE_HIDDEN_Y);
	visible = 1;
	closing = 0;
	YMGUI_Obj_SetHidden(overlay, 0);
	PhoneShade_Sync();
	refresh();
	PhoneUI_move(sheet, 0, 0, 220);
}
int PhoneShade_Close(int animate)
{
	if (!visible)
		return 0;
	YMGUI_Obj_SetHidden(preview, 1);
	if (animate)
	{
		closing = 1;
		PhoneUI_move(sheet, 0, SHADE_HIDDEN_Y, 200);
	}
	else
	{
		if (clearing)
			finish_clear();
#if YMGUI_ANIM
		YMGUI_Anim_CancelObject(sheet);
#endif
		visible = closing = 0;
		YMGUI_Obj_SetHidden(overlay, 1);
	}
	return 1;
}
int PhoneShade_Visible(void)
{
	return visible;
}
void PhoneShade_Update(int allow)
{
	if (clearing && (!notices[0] || cards[0]->area.x >= W) && (!notices[1] || cards[1]->area.x >= W))
		finish_clear();
	enabled = allow;
	YMGUI_Obj_SetHidden(trigger, !allow);
	if (!allow)
		PhoneShade_Close(0);
	if (closing && sheet->area.y <= SHADE_HIDDEN_Y)
		PhoneShade_Close(0);
	if (visible)
		for (int i = 0; i < PhoneQuick_Count(); ++i)
		{
			const PhoneQuick* feature = PhoneQuick_Get(i);
			int on = feature->active && feature->active();
			if (on != last_active[i])
			{
				last_active[i] = on;
				YMGUI_Obj_Invalidate(tiles[i]);
			}
		}

	/* 顶部时间/日期：每 500 ms 刷一次（这里没有 elapsed 参数，用固定步长累加即可 ——
	 * 本函数由 PhoneShell_BoardTick 每拍调用一帧的量级约 16 ms，误差不影响显示）。
	 * ⚠ 只在**可见**时刷：控制中心收起时刷它只会白白置脏。 */
	if (!visible)
		return;
	s_shade_acc += 16;
	if (s_shade_acc < 500u)
		return;
	s_shade_acc = 0;

	/* ⚠ 判据是 label **当前内容**（PhoneUI_text_if_changed），不是本文件自己缓存
	 *   的 s_shade_*_prev —— 缓存与 label 脱钩后会永久失同步，见 phone_ui.c 的
	 *   长注释（2026-10-09 桌面日期就是这么卡住的）。 */
	BoardNet_ClockHM(s_shade_hm, (int)sizeof(s_shade_hm));
	PhoneUI_text_if_changed(shade_clock, s_shade_hm);

	BoardNet_DateText(s_shade_date, (int)sizeof(s_shade_date));
	PhoneUI_text_if_changed(shade_date, s_shade_date);
}
void PhoneShade_SetWifi(int on)
{
	PhoneQuickBuiltin_SetWifi(on);
	if (sheet)
		refresh();
}
int PhoneShade_GetWifi(void)
{
	return PhoneQuickBuiltin_State("wifi");
}
void PhoneShade_Sync(void)
{
	if (bright)
		YMGUI_Slider_SetValue(bright, PhoneHost_GetBrightness());
	if (volume)
		YMGUI_Slider_SetValue(volume, PhoneHost_GetVolume());
}
void PhoneShade_Init(GYCTX context)
{
	ctx = context;
	PhoneQuick_RegisterDefaults();
	PhoneQuick_Lock();
	trigger = YMGUI_Creat_Obj_Creat(ctx->top_layer, 0, 0, W, 28);
	trigger->event_cb = drag_event;
	trigger->draw_cb = transparent_draw;
	YMGUI_Obj_SetHidden(trigger, 1);
	overlay = YMGUI_Creat_Obj_Creat(ctx->top_layer, 0, 0, W, SHADE_H);
	overlay->draw_cb = backdrop_draw;
	overlay->state |= GY_STATE_ClipChildren;
	overlay->event_cb = drag_event;
	sheet = YMGUI_Creat_Obj_Creat(overlay, 0, SHADE_HIDDEN_Y, W, SHADE_H);
	YMGUI_Obj_SetBgColor(sheet, RGB(20, 28, 44));
	sheet->event_cb = drag_event;
	PhoneUI_left_label(sheet, 18, 4, 180, "Yaomi", RGB(162, 174, 198), 2);
	/* 时间/日期取 ESP32 上行链路（NTP）。没同步到时 board 层给占位串，
	 * 由 PhoneShade_Update 每 500 ms 刷一次。 */
	BoardNet_ClockHM(s_shade_hm, (int)sizeof(s_shade_hm));
	shade_clock = PhoneUI_left_label(sheet, 18, 27, 165, s_shade_hm, WHITE, 3);
	PhoneUI_left_label(sheet, 196, 33, 110, "控制中心", WHITE, 0);
	/* 未同步时 board 层给 "未同步" 占位串，**不要**在这里写死一个假日期 ——
	 * 假日期与真日期在屏幕上无法区分（2026-10-09 修复）。 */
	BoardNet_DateText(s_shade_date, (int)sizeof(s_shade_date));
	shade_date = PhoneUI_left_label(sheet, 18, 65, 176, s_shade_date, RGB(162, 174, 198), 2);
	if (PhoneQuick_Count() > 8)
	{
		page_label = PhoneUI_label_ex(sheet, 174, 64, 56, "", MUTED, 2);
		page_prev = PhoneUI_button(sheet, 236, 62, 30, 22, "<", page_click, RGB(42, 51, 70));
		page_next = PhoneUI_button(sheet, 276, 62, 30, 22, ">", page_click, RGB(42, 51, 70));
	}
	else
		PhoneUI_left_label(sheet, 228, 65, 78, "本地演示", RGB(120, 142, 195), 2);
	for (int i = 0; i < PhoneQuick_Count(); ++i)
	{
		GYrect slot;
		PhoneQuick_Place(i, &slot);
		tiles[i] = YMGUI_Creat_Obj_Creat(sheet, slot.x, slot.y, slot.w, slot.h);
		tiles[i]->user_data = (void*)PhoneQuick_Get(i);
		tiles[i]->draw_cb = tile_draw;
		tiles[i]->event_cb = tile_event;
		tiles[i]->state |= GY_STATE_ClipChildren;
	}
	GYOBJ slider_panel = YMGUI_Creat_Obj_Creat(sheet, 14, 224, 292, 36);
	slider_panel->draw_cb = slider_panel_draw;
	PhoneUI_left_label(sheet, 18, 230, 55, "亮度", WHITE, 2);
	bright = YMGUI_Creat_Slider_Creat(sheet, 78, 230, 226, 24);
	bright->draw_cb = PhoneUI_slider_draw;
	YMGUI_Slider_SetChanged(bright, brightness_changed);
	/* 音量（2026-10-12 新增）：亮度下面再开一块同尺寸面板，样式逐项对齐
	 *   —— 同 x/同宽/同高/同 label 字号/同滑杆绘制回调，只是标签改成"音量"。
	 *   ⚠ 下面"通知"那一整块（标题 + 清空 + 两张卡片 + 空态 + 收起按钮）
	 *   因此整体下移 38 px，sheet 高度同步从 448 提到 480（见 SHADE_H）。 */
	GYOBJ volume_panel = YMGUI_Creat_Obj_Creat(sheet, 14, 262, 292, 36);
	volume_panel->draw_cb = slider_panel_draw;
	PhoneUI_left_label(sheet, 18, 268, 55, "音量", WHITE, 2);
	volume = YMGUI_Creat_Slider_Creat(sheet, 78, 268, 226, 24);
	volume->draw_cb = PhoneUI_slider_draw;
	YMGUI_Slider_SetChanged(volume, volume_changed);
	PhoneUI_left_label(sheet, 18, 310, 180, "通知", WHITE, 0);
	PhoneUI_button(sheet, 242, 308, 64, 26, "清空", clear_click, RGB(55, 62, 83));
	cards[0] = PhoneUI_button(sheet, 14, 339, 292, 51, "小雨 · 今天一起去散步吗？", notification_click, RGB(55, 62, 83));
	cards[1] = PhoneUI_button(sheet, 14, 399, 292, 51, "天气 · 今天晴，适合出门", notification_click, RGB(55, 62, 83));
	cards[0]->draw_cb = cards[1]->draw_cb = notification_draw;
	empty = PhoneUI_label(sheet, 14, 388, 292, "暂无通知", RGB(164, 174, 202));
	GYOBJ handle = PhoneUI_button(sheet, 108, 455, 104, 23, "收起", close_click, 0);
	handle->event_cb = drag_event;
	preview = YMGUI_Creat_Obj_Creat(overlay, 0, 0, W, SHADE_H);
	YMGUI_Obj_SetBgColor(preview, PAPER);
	PhoneUI_label(preview, 18, 25, 284, "截屏预览", INK);
	preview_image = YMGUI_Creat_Image_Creat(preview, 80, 75, 160, 240);
	YMGUI_Image_SetScaleMode(preview_image, GY_IMG_FIT);
	{
		/* 截图预览走双线性（FIT，源 320×480 → 160×240）；轴表与相册共用 phone_ui 的 SRAM2 表 */
		int axcap = 0;
		YMGUI_Image_SetScaleAxis(PhoneUI_ScaleAxis(&axcap), axcap);
	}
	PhoneUI_label_ex(preview, 10, 329, 300, "当前画面 · 仅保留本次截屏", MUTED, 2);
	PhoneUI_button(preview, 72, 369, 176, 42, "返回控制中心", preview_close, ACCENT);
	YMGUI_Obj_SetHidden(preview, 1);
	YMGUI_Obj_SetHidden(overlay, 1);
	refresh();
}
void PhoneShade_Shutdown(void)
{
	GY_free1(captured);
	captured = NULL;
}
intptr_t PhoneShade_Inspect(const char* name)
{
	if (!strcmp(name, "page"))
		return quick_page;
	/* WiFi 瓦片当前状态（1 开 / 0 关）。⚠ 来源是 $RD 回流（对端 ESP32 的真实无线
	 * 电状态），不是本地假开关 —— 自检要验"瓦片跟随回流值"就得读它。 */
	if (!strcmp(name, "wifi"))
		return PhoneQuickBuiltin_State("wifi");
	if (!strcmp(name, "flight"))
		return PhoneQuickBuiltin_State("flight");
	if (!strcmp(name, "data"))
		return PhoneQuickBuiltin_State("data");
	if (!strcmp(name, "hotspot"))
		return PhoneQuickBuiltin_State("hotspot");
	if (!strcmp(name, "bluetooth"))
		return PhoneQuickBuiltin_State("bluetooth");
	if (!strcmp(name, "muted"))
		return PhoneQuickBuiltin_State("sound");
	if (!strcmp(name, "clearing"))
		return clearing;
	/* 音量滑杆当前值（2026-10-12）。自检要验"拖滑杆 → 值真的落到
	 * PhoneHost_GetVolume" 就读它；"volume" 与 PhoneHost_GetVolume 恒等。 */
	if (!strcmp(name, "volume"))
		return PhoneHost_GetVolume();
	if (!strcmp(name, "card0"))
		return (intptr_t)cards[0];
	if (!strcmp(name, "card1"))
		return (intptr_t)cards[1];
	if (!strcmp(name, "empty"))
		return !(empty->state & GY_STATE_Hidden);
	if (!strcmp(name, "notices"))
		return notices[0] + notices[1];
	if (!strcmp(name, "capture"))
		return (intptr_t)captured;
	if (!strcmp(name, "preview"))
		return preview && !(preview->state & GY_STATE_Hidden);
	return 0;
}
