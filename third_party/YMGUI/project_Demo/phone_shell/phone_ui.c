#include "phone_ui.h"
#include "phone_shell_board.h"   /* BoardNet_WeatherCode()（只有板级构建才有） */

#include <string.h>              /* strcmp：PhoneUI_text_if_changed 用 */

static const GYfont* fonts[] = {&phone_font_regular, &phone_font_display, &phone_font_small, &phone_font_title};
static const uint8* font_advances[] = {phone_font_regular_advance, phone_font_display_advance,
									   phone_font_small_advance, phone_font_title_advance};
static const int font_heights[] = {24, 66, 18, 36};

/* 双线性缩放共享列轴表（见 phone_ui.h）。320 项 × 12 B = 3840 B，放 SRAM2。 */
#define PHONE_UI_AXIS_MAX  320
#if defined(__arm__)
#define PHONE_UI_AXIS_ATTR __attribute__((section(".bss_sram2")))
#else
#define PHONE_UI_AXIS_ATTR
#endif
static GYScaleAxis s_phone_ui_axis[PHONE_UI_AXIS_MAX] PHONE_UI_AXIS_ATTR;

GYScaleAxis* PhoneUI_ScaleAxis(int* cap)
{
	if (cap != NULL)
		*cap = PHONE_UI_AXIS_MAX;
	return s_phone_ui_axis;
}

void PhoneUI_rounded(GYSURFACE surface, const GYrect* area, GYcolor color, int radius, GYopa opa)
{
	if (radius > area->h / 2)
		radius = area->h / 2;
	if (radius > area->w / 2)
		radius = area->w / 2;
	int first = surface->clip.y > area->y ? surface->clip.y - area->y : 0;
	int last = surface->clip.y + surface->clip.h - area->y;
	if (last > area->h)
		last = area->h;
	if (first < 0)
		first = 0;
	if (last <= first)
		return;

	/* ★2026-10-03 优化：中间实心带合并成一次填充★
	 *
	 * 【原实现的浪费】下面是**每一行**调一次 YMGUI_Draw_Fill()。但圆角只影响
	 * 上下各 radius 行，中间 h-2×radius 行的 inset 恒为 0 —— 也就是说这些行
	 * 填的都是**同一个整宽矩形**，却各自付了一次 Draw_Fill 的调用开销：
	 * 两次矩形求交、行指针重算、内层循环启动。卡片越高浪费越大。
	 *
	 * 【这里的做法】先把中间带合成**一个**矩形一次填掉，下面的逐行循环只处理
	 * 真正受圆角影响的行。填充的像素集合与原实现逐位相同（中间行 inset=0、
	 * 不产生抗锯齿像素），所以这是等价变换，不改变任何显示结果。 */
	{
		int mid_top = radius;                 /* 圆角上带结束 */
		int mid_bot = area->h - radius;       /* 圆角下带开始 */
		if (mid_bot < mid_top)
			mid_bot = mid_top;
		int v_top = first > mid_top ? first : mid_top;
		int v_bot = last  < mid_bot ? last  : mid_bot;
		if (v_bot > v_top)
		{
			GYrect mid = {(GYcoord)area->x, (GYcoord)(area->y + v_top),
						  (GYcoord)area->w, (GYcoord)(v_bot - v_top)};
			YMGUI_Draw_Fill(surface, &mid, color, opa);
		}
	}

	for (int yy = first; yy < last; ++yy)
	{
		double d, edge;
		int inset;
		GYrect row;
		if (yy >= radius && yy < area->h - radius)
			continue;                         /* 中间带上面已经整块填过了 */
		d = yy < radius ? radius - yy - 0.5 : yy >= area->h - radius ? yy - (area->h - radius) + 0.5
																	: 0;
		edge = d ? radius - sqrt(radius * radius - d * d) : 0;
		inset = (int)ceil(edge);
		row.x = (GYcoord)(area->x + inset);
		row.y = (GYcoord)(area->y + yy);
		row.w = (GYcoord)(area->w - inset * 2);
		row.h = 1;
		YMGUI_Draw_Fill(surface, &row, color, opa);
		if (inset)
		{
			GYopa coverage = (GYopa)((inset - edge) * opa);
			GYrect pixel = {(GYcoord)(area->x + inset - 1), (GYcoord)(area->y + yy), 1, 1};
			YMGUI_Draw_Fill(surface, &pixel, color, coverage);
			pixel.x = area->x + area->w - inset;
			YMGUI_Draw_Fill(surface, &pixel, color, coverage);
		}
	}
}

static void panel_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	PhoneUI_rounded(surface, area, obj->bg_color, 17, GY_OPA_COVER);
}

void PhoneUI_glass_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	PhoneUI_rounded(surface, area, obj->bg_color, 22, 190);
}

static uint32 text_codepoint(const unsigned char** text)
{
	const unsigned char* p = *text;
	uint32 cp = *p++;
	int count = cp < 0x80 ? 0 : (cp & 0xe0) == 0xc0 ? 1
							: (cp & 0xf0) == 0xe0	? 2
							: (cp & 0xf8) == 0xf0	? 3
													: 0;
	if (count)
		cp &= (1u << (6 - count)) - 1;
	while (count--)
	{
		if ((*p & 0xc0) != 0x80)
		{
			*text = p;
			return '?';
		}
		cp = (cp << 6) | (*p++ & 63);
	}
	*text = p;
	return cp;
}

int PhoneUI_text_width(const char* value, uint8 large)
{
	const uint8* advances = font_advances[large];
	int width = 0;
	for (const unsigned char* p = (const unsigned char*)value; *p;)
	{
		uint32 cp = text_codepoint(&p);
		width += cp >= 32 && cp <= 126 ? advances[cp - 32] : 16;
	}
	return width;
}

void PhoneUI_draw_text(GYSURFACE surface, const char* value, GYcolor color,
					   uint8 large, int cx, int top)
{
	const GYfont* font = fonts[large];
	const uint8* advances = font_advances[large];
	int x = cx - PhoneUI_text_width(value, large) / 2;
	for (const unsigned char* p = (const unsigned char*)value; *p;)
	{
		uint32 cp = text_codepoint(&p);
		if (cp >= 32 && cp <= 126)
		{
			YMGUI_Draw_Glyph(surface, font, (GYcoord)x, (GYcoord)top, cp, color);
			x += advances[cp - 32];
		}
		else
		{
			YMGUI_Draw_Glyph(surface, &YMGUI_Font_Default, x, top + (font_heights[large] - 16) / 2, cp, color);
			x += 16;
		}
	}
}

static void text_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	PhoneText* t = (PhoneText*)obj->user_data;
	GYsurface clipped = *surface;
	if (!GY_Rect_Intersect(&clipped.clip, area, &surface->clip))
		return;
	PhoneUI_draw_text(&clipped, t->value, t->color, t->large,
					  area->x + (t->left ? PhoneUI_text_width(t->value, t->large) / 2 : area->w / 2),
					  area->y + (area->h - font_heights[t->large]) / 2);
}

static void data_free(GYOBJ obj)
{
	GY_free1(obj->user_data);
}

void PhoneUI_text_set(GYOBJ obj, const char* value)
{
	PhoneText* t = (PhoneText*)obj->user_data;
	snprintf(t->value, sizeof(t->value), "%s", value ? value : "");
	/* 固定缓冲截断时，回退到完整 UTF-8 码点。 */
	if (value && strlen(value) >= sizeof(t->value))
	{
		size_t end = sizeof(t->value) - 1;
		while (end && (((unsigned char)value[end] & 0xc0) == 0x80))
			--end;
		t->value[end] = 0;
	}
	YMGUI_Obj_Invalidate(obj);
}

/* 只在**内容真的变了**时才写回并置脏。
 *
 * 【为什么不能各自记一份"上次写入的字符串"】
 *   周期性刷新（上行链路的时间/日期/天气）若用调用方自己缓存的 last 值做比较，
 *   一旦有别的路径直接改了 label（例如 PhoneHost_RefreshLanguage 在切语言时
 *   把桌面小组件整体重设一遍），缓存就与 label 实际内容脱钩：缓存仍是旧值、
 *   label 却已被改掉 ⇒ 比较恒等 ⇒ **永远不再刷新**。
 *   2026-10-09 实测现象即此：链路数据层 g_net_mon/mday/wday = 10/9/5 全对，
 *   屏幕上却一直显示切语言时写入的硬编码 "9月29日 星期二"。
 *   ⇒ 判据必须是 **label 当前内容**（PhoneText.value），它才是唯一真源。 */
void PhoneUI_text_if_changed(GYOBJ obj, const char* value)
{
	PhoneText* t;
	if (obj == NULL)
		return;
	t = (PhoneText*)obj->user_data;
	if (t == NULL)
		return;
	if (value == NULL)
		value = "";
	if (strcmp(t->value, value) == 0)
		return;                       /* 一致：不置脏，省一次重绘 */
	PhoneUI_text_set(obj, value);
}

GYOBJ PhoneUI_label_ex(GYOBJ parent, int x, int y, int w, const char* value,
					   GYcolor color, uint8 large)
{
	GYOBJ obj = YMGUI_Creat_Obj_Creat(parent, x, y, w, font_heights[large]);
	PhoneText* t = (PhoneText*)GY_malloc1(sizeof(*t));
	if (!obj || !t)
		return obj;
	memset(t, 0, sizeof(*t));
	t->color = color;
	t->large = large;
	obj->user_data = t;
	obj->draw_cb = text_draw;
	obj->free_cb = data_free;
	PhoneUI_text_set(obj, value);
	return obj;
}

GYOBJ PhoneUI_label(GYOBJ parent, int x, int y, int w, const char* value, GYcolor color)
{
	return PhoneUI_label_ex(parent, x, y, w, value, color, 0);
}

GYOBJ PhoneUI_left_label(GYOBJ parent, int x, int y, int w, const char* value, GYcolor color, uint8 size)
{
	GYOBJ obj = PhoneUI_label_ex(parent, x, y, w, value, color, size);
	((PhoneText*)obj->user_data)->left = 1;
	return obj;
}

void PhoneUI_button_set(GYOBJ obj, const char* value)
{
	PhoneButton* b = (PhoneButton*)obj->user_data;
	snprintf(b->value, sizeof(b->value), "%s", value ? value : "");
	YMGUI_Obj_Invalidate(obj);
}

void PhoneUI_button_icon(GYOBJ obj, uint8 icon)
{
	PhoneButton* b = (PhoneButton*)obj->user_data;
	b->icon = icon;
	YMGUI_Obj_Invalidate(obj);
}

void PhoneUI_icon_draw(GYSURFACE surface, uint8 icon, int cx, int cy, GYcolor tint)
{
	GYcolor white = RGB(250, 252, 253);
	if (icon == ICON_TASK)
	{
		for (int i = 0; i < 3; ++i)
		{
			GYrect box = {(GYcoord)(cx - 13), (GYcoord)(cy - 12 + i * 10), 5, 5};
			GYrect line = {(GYcoord)(cx - 3), (GYcoord)(cy - 11 + i * 10), 16, 2};
			YMGUI_Draw_Fill(surface, &box, white, GY_OPA_COVER);
			YMGUI_Draw_Fill(surface, &line, white, GY_OPA_COVER);
		}
	}
	else if (icon == ICON_MUSIC)
	{
		GYrect stem = {(GYcoord)(cx + 7), (GYcoord)(cy - 14), 3, 22};
		GYrect beam = {(GYcoord)(cx - 3), (GYcoord)(cy - 14), 13, 3};
		YMGUI_Draw_Fill(surface, &stem, white, GY_OPA_COVER);
		YMGUI_Draw_Fill(surface, &beam, white, GY_OPA_COVER);
		YMGUI_Draw_CircleFill(surface, cx + 2, cy + 8, 6, white);
	}
	else if (icon == ICON_GALLERY)
	{
		GYrect frame = {(GYcoord)(cx - 15), (GYcoord)(cy - 12), 30, 25};
		PhoneUI_rounded(surface, &frame, white, 5, GY_OPA_COVER);
		YMGUI_Draw_CircleFill(surface, cx + 7, cy - 4, 3, RGB(211, 125, 121));
		YMGUI_Draw_Line(surface, cx - 11, cy + 7, cx - 3, cy - 1, RGB(211, 125, 121));
		YMGUI_Draw_Line(surface, cx - 3, cy - 1, cx + 8, cy + 9, RGB(211, 125, 121));
	}
	else if (icon == ICON_SETTINGS)
	{
		for (int i = 0; i < 8; ++i)
		{
			double a = i * 3.14159265 / 4;
			GYrect tooth = {(GYcoord)(cx + cos(a) * 12 - 3), (GYcoord)(cy + sin(a) * 12 - 3), 6, 6};
			PhoneUI_rounded(surface, &tooth, white, 1, GY_OPA_COVER);
		}
		YMGUI_Draw_CircleFill(surface, cx, cy, 12, white);
		YMGUI_Draw_CircleFill(surface, cx, cy, 6, tint);
	}
	else if (icon == ICON_CLOCK)
	{
		YMGUI_Draw_ArcThick(surface, cx, cy, 12, 14, 0, 360, white);
		YMGUI_Draw_Line(surface, cx, cy, cx, cy - 8, white);
		YMGUI_Draw_Line(surface, cx, cy, cx + 6, cy + 4, white);
	}
	else if (icon == ICON_WEATHER)
	{
		YMGUI_Draw_CircleFill(surface, cx - 3, cy - 4, 10, RGB(255, 222, 125));
		YMGUI_Draw_CircleFill(surface, cx + 6, cy + 5, 9, white);
		YMGUI_Draw_CircleFill(surface, cx - 5, cy + 9, 6, white);
	}
	else if (icon == ICON_NOTES || icon == ICON_CALCULATOR)
	{
		GYrect paper = {cx - 12, cy - 15, 24, 30};
		PhoneUI_rounded(surface, &paper, white, 3, GY_OPA_COVER);
		GYcolor ink = tint;
		for (int i = 0; i < 3; ++i)
		{
			GYrect line = {cx - 7, cy - 8 + i * 8, 14, 2};
			YMGUI_Draw_Fill(surface, &line, ink, GY_OPA_COVER);
			if (icon == ICON_CALCULATOR && i)
			{
				line.x = cx - 1;
				line.y -= 2;
				line.w = 2;
				line.h = 6;
				YMGUI_Draw_Fill(surface, &line, ink, GY_OPA_COVER);
			}
		}
	}
	else if (icon == ICON_PHONE)
	{
		YMGUI_Draw_ArcThick(surface, cx + 7, cy - 6, 16, 21, 100, 190, white);
		GYrect cap = {cx - 14, cy - 14, 10, 9};
		PhoneUI_rounded(surface, &cap, white, 3, 255);
		cap = (GYrect){cx + 2, cy + 5, 12, 10};
		PhoneUI_rounded(surface, &cap, white, 3, 255);
	}
	else if (icon == ICON_MESSAGES)
	{
		GYrect bubble = {cx - 15, cy - 12, 30, 23};
		PhoneUI_rounded(surface, &bubble, white, 6, 255);
		YMGUI_Draw_Line(surface, cx - 7, cy + 10, cx - 11, cy + 16, white);
		for (int i = 0; i < 3; ++i)
			YMGUI_Draw_CircleFill(surface, cx - 8 + i * 8, cy, 2, tint);
	}
	else if (icon == ICON_CONTACTS)
	{
		GYrect card = {cx - 13, cy - 15, 26, 30};
		PhoneUI_rounded(surface, &card, white, 4, 255);
		YMGUI_Draw_CircleFill(surface, cx, cy - 6, 5, tint);
		GYrect person = {cx - 8, cy + 1, 16, 10};
		PhoneUI_rounded(surface, &person, tint, 5, 255);
	}
	else if (icon == ICON_RECORDER)
	{
		GYrect mic = {cx - 5, cy - 15, 10, 22};
		PhoneUI_rounded(surface, &mic, white, 5, 255);
		YMGUI_Draw_ArcThick(surface, cx, cy, 9, 11, 0, 180, white);
		GYrect stem = {cx - 1, cy + 9, 2, 6};
		YMGUI_Draw_Fill(surface, &stem, white, 255);
		stem = (GYrect){cx - 7, cy + 14, 14, 2};
		YMGUI_Draw_Fill(surface, &stem, white, 255);
	}
	else if (icon == ICON_FILES)
	{
		/* Windows 风格扁平文件夹：黄色"手册式"（manila folder）。
		 * 造型 = 后片（含左上标签）+ 压在上面的前盖，两档黄色拉开层次；
		 * 纯色块、无描边无渐变 —— 与 ICON_FILE（文件）共用同一 30×28 画布和 2px 圆角
		 * ⇒ 两者尺寸、对齐、视觉重量一致（列表里并排不会一高一矮）。 */
		GYcolor back  = RGB(233, 174, 56);   /* 后片 + 标签：深一档的黄 */
		GYcolor front = RGB(253, 212, 96);   /* 前盖：亮一档的黄 */
		GYrect tab  = {cx - 15, cy - 13, 14, 7};    /* 左上标签 */
		GYrect body = {cx - 15, cy - 7, 30, 20};    /* 后片 */
		GYrect flap = {cx - 13, cy - 3, 26, 15};    /* 前盖 */

		PhoneUI_rounded(surface, &tab, back, 2, GY_OPA_COVER);
		PhoneUI_rounded(surface, &body, back, 2, GY_OPA_COVER);
		PhoneUI_rounded(surface, &flap, front, 2, GY_OPA_COVER);
	}
	else if (icon == ICON_FILE)
	{
		/* Windows 风格扁平文档：白纸 + 右上折角 + 三行灰线。
		 * 与 ICON_FILES 同画布、同圆角、同垂直中心 ⇒ 与文件夹图标并排时尺寸/对齐一致。 */
		GYcolor paper = RGB(240, 244, 248);
		GYcolor fold  = RGB(196, 208, 221);
		GYcolor line  = RGB(150, 166, 182);
		GYrect sheet  = {cx - 10, cy - 14, 20, 28};
		GYrect corner = {cx + 3, cy - 14, 7, 7};

		PhoneUI_rounded(surface, &sheet, paper, 2, GY_OPA_COVER);
		PhoneUI_rounded(surface, &corner, fold, 2, GY_OPA_COVER);
		for (int i = 0; i < 3; ++i)
		{
			GYrect l = {cx - 6, cy - 5 + i * 6, 12, 2};
			YMGUI_Draw_Fill(surface, &l, line, GY_OPA_COVER);
		}
	}
	else if (icon == ICON_GYROSCOPE)
	{
		YMGUI_Draw_ArcThick(surface, cx, cy, 13, 15, 0, 360, white);
		YMGUI_Draw_Line(surface, cx - 17, cy, cx + 17, cy, white);
		YMGUI_Draw_Line(surface, cx, cy - 17, cx, cy + 17, white);
		YMGUI_Draw_CircleFill(surface, cx + 4, cy - 4, 4, RGB(255, 225, 145));
	}
	else if (icon == ICON_CAMERA)
	{
		GYrect camera = {cx - 16, cy - 10, 32, 23};
		PhoneUI_rounded(surface, &camera, white, 4, 255);
		camera = (GYrect){cx - 9, cy - 15, 13, 8};
		PhoneUI_rounded(surface, &camera, white, 2, 255);
		YMGUI_Draw_CircleFill(surface, cx, cy + 1, 8, tint);
		YMGUI_Draw_CircleFill(surface, cx, cy + 1, 4, white);
	}
	else if (icon == ICON_BROWSER)
	{
		YMGUI_Draw_ArcThick(surface, cx, cy, 13, 15, 0, 360, white);
		YMGUI_Draw_Line(surface, cx - 13, cy, cx + 13, cy, white);
		YMGUI_Draw_Line(surface, cx - 10, cy - 7, cx + 10, cy - 7, white);
		YMGUI_Draw_Line(surface, cx - 10, cy + 7, cx + 10, cy + 7, white);
		YMGUI_Draw_Line(surface, cx - 4, cy - 12, cx - 4, cy + 12, white);
		YMGUI_Draw_Line(surface, cx + 4, cy - 12, cx + 4, cy + 12, white);
	}
	else if (icon == ICON_HOME)
	{
		YMGUI_Draw_ArcThick(surface, cx, cy, 6, 8, 0, 360, white);
	}
	else if (icon == ICON_RECENTS)
	{
		GYrect box = {(GYcoord)(cx - 6), (GYcoord)(cy - 6), 12, 12};
		PhoneUI_rounded(surface, &box, white, 2, GY_OPA_COVER);
	}
	else if (icon == ICON_BACK)
	{
		YMGUI_Draw_Line(surface, cx + 4, cy - 7, cx - 5, cy, white);
		YMGUI_Draw_Line(surface, cx - 5, cy, cx + 4, cy + 7, white);
	}
	else if (icon == ICON_PLAY || icon == ICON_NEXT || icon == ICON_PREVIOUS)
	{
		int dir = icon == ICON_PREVIOUS ? -1 : 1;
		for (int i = 0; i < 15; ++i)
			YMGUI_Draw_Line(surface, cx + dir * (i - 6), cy - (14 - i) / 2,
							cx + dir * (i - 6), cy + (14 - i) / 2, white);
		if (icon != ICON_PLAY)
		{
			GYrect line = {(GYcoord)(cx + dir * 10), (GYcoord)(cy - 8), 2, 16};
			YMGUI_Draw_Fill(surface, &line, white, GY_OPA_COVER);
		}
	}
	else if (icon == ICON_PAUSE)
	{
		GYrect a = {(GYcoord)(cx - 7), (GYcoord)(cy - 8), 5, 16};
		PhoneUI_rounded(surface, &a, white, 1, GY_OPA_COVER);
		a.x += 10;
		PhoneUI_rounded(surface, &a, white, 1, GY_OPA_COVER);
	}
	else if (icon == ICON_POWER)
	{
		YMGUI_Draw_ArcThick(surface, cx, cy, 9, 11, 36, 322, white);
		GYrect stem = {(GYcoord)(cx - 1), (GYcoord)(cy - 14), 3, 12};
		YMGUI_Draw_Fill(surface, &stem, white, GY_OPA_COVER);
	}
}

void PhoneUI_icon_tile_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	PhoneUI_rounded(surface, area, obj->bg_color, 12, GY_OPA_COVER);
	PhoneUI_icon_draw(surface, (uint8)(intptr_t)obj->user_data,
					  area->x + area->w / 2, area->y + area->h / 2, obj->bg_color);
}

static void button_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	PhoneButton* b = (PhoneButton*)obj->user_data;
	GYcolor color = (obj->state & GY_STATE_Pressed) ? RGB(99, 135, 153) : obj->bg_color;
	if (color)
		PhoneUI_rounded(surface, area, color, area->h >= 50 ? 15 : 12, GY_OPA_COVER);
	if (b->icon)
	{
		PhoneUI_icon_draw(surface, b->icon, area->x + area->w / 2,
						  area->y + (b->value[0] ? area->h / 2 - 8 : area->h / 2), obj->bg_color);
		if (b->value[0])
			PhoneUI_draw_text(surface, b->value, RGB(237, 248, 252), 0,
							  area->x + area->w / 2, area->y + area->h - 20);
	}
	else
		PhoneUI_draw_text(surface, b->value, RGB(250, 252, 253), 0,
						  area->x + area->w / 2, area->y + (area->h - 24) / 2);
}

void PhoneUI_button_event(GYOBJ obj, GYEvent event)
{
	PhoneButton* b = (PhoneButton*)obj->user_data;
	if (event == GY_EVENT_Clicked && b->clicked)
		b->clicked(obj);
	if (event == GY_EVENT_Pressed || event == GY_EVENT_Released || event == GY_EVENT_ReleasedOff)
		YMGUI_Obj_Invalidate(obj);
}

GYOBJ PhoneUI_button(GYOBJ parent, int x, int y, int w, int h,
					 const char* value, GYbtn_clicked_cb cb, GYcolor color)
{
	GYOBJ obj = YMGUI_Creat_Obj_Creat(parent, x, y, w, h);
	PhoneButton* b = (PhoneButton*)GY_malloc1(sizeof(*b));
	if (!obj || !b)
		return obj;
	memset(b, 0, sizeof(*b));
	b->clicked = cb;
	obj->user_data = b;
	obj->draw_cb = button_draw;
	obj->event_cb = PhoneUI_button_event;
	obj->free_cb = data_free;
	YMGUI_Obj_SetBgColor(obj, color);
	PhoneUI_button_set(obj, value);
	return obj;
}

/* 挪对象位置 —— 全工程 30 个调用点（图标拖动、桌面滑动、ghost 跟随、shade 滑入…）
 * 都走这里，所以只改这一个函数就能全部受益，调用点一处不用动。
 *
 * 【2026-10-04 优化】原来实现是"改完 area 直接脏 ctx->root"，即**每次挪动都整屏重绘**
 *   （15 个 band 全刷）。拖动时每帧都调本函数 ⇒ 拖动 = 满负载帧代价。
 *   现在委托给引擎新增的 YMGUI_Obj_SetPos()，它标脏的是**旧位置 ∪ 新位置**：
 *   正确性上比脏 root 更强或等价（旧位置露出的下层内容会被重绘），
 *   代价上只脏对象自身矩形 ⇒ band 按脏区宽度切（band_w = min(cap, dirty.w)），
 *   一个小图标从"整屏 153600 px"降到"1 条窄 band 几百~几千 px"。
 * ⚠ 有个例外值得知道：home_strip 那类**整页宽的容器**（w=960）新旧并集本身就
 *   覆盖整屏，此时与脏 root 等价，不会有反效果。 */
void PhoneUI_set_pos(GYOBJ obj, GYcoord x, GYcoord y)
{
	YMGUI_Obj_SetPos(obj, x, y);
}

void PhoneUI_move(GYOBJ obj, GYcoord x, GYcoord y, uint32 duration)
{
#if YMGUI_ANIM
	if (YMGUI_Anim_MoveTo(obj, x, y, duration, GY_ANIM_EASE_OUT))
		return;
#else
	(void)duration;
#endif
	PhoneUI_set_pos(obj, x, y);
}

void PhoneUI_gallery_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	GYsurface clipped = *surface;
	int x0 = clipped.clip.x > area->x ? clipped.clip.x : area->x;
	int y0 = clipped.clip.y > area->y ? clipped.clip.y : area->y;
	int x1 = clipped.clip.x + clipped.clip.w < area->x + area->w ? clipped.clip.x + clipped.clip.w : area->x + area->w;
	int y1 = clipped.clip.y + clipped.clip.h < area->y + area->h ? clipped.clip.y + clipped.clip.h : area->y + area->h;
	if (x1 <= x0 || y1 <= y0)
		return;
	clipped.clip = (GYrect){(GYcoord)x0, (GYcoord)y0, (GYcoord)(x1 - x0), (GYcoord)(y1 - y0)};
	PhoneUI_rounded(&clipped, area, obj->bg_color, 20, GY_OPA_COVER);
	YMGUI_Draw_CircleFill(&clipped, area->x + 205, area->y + 64, 31, RGB(255, 213, 169));
	GYrect horizon = {area->x, (GYcoord)(area->y + 132), area->w, 75};
	YMGUI_Draw_Fill(&clipped, &horizon, RGB(54, 83, 112), GY_OPA_COVER);
	YMGUI_Draw_CircleFill(&clipped, area->x + 48, area->y + 206, 94, RGB(38, 72, 96));
	YMGUI_Draw_CircleFill(&clipped, area->x + 241, area->y + 237, 116, RGB(27, 59, 83));
	for (int yy = area->h - 20; yy < area->h; ++yy)
	{
		int d = yy - (area->h - 20);
		int inset = 20 - (int)sqrt((double)(400 - d * d));
		if (inset < 1)
			continue;
		GYrect left = {area->x, (GYcoord)(area->y + yy), (GYcoord)inset, 1};
		GYrect right = {(GYcoord)(area->x + area->w - inset), (GYcoord)(area->y + yy),
						(GYcoord)inset, 1};
		YMGUI_Draw_Fill(&clipped, &left, PAPER, GY_OPA_COVER);
		YMGUI_Draw_Fill(&clipped, &right, PAPER, GY_OPA_COVER);
	}
}

void PhoneUI_switch_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	int on = YMGUI_Switch_GetOn(obj);
	PhoneUI_rounded(s, a, on ? ACCENT : RGB(204, 209, 221), a->h / 2, GY_OPA_COVER);
	YMGUI_Draw_CircleFill(s, a->x + (on ? a->w - a->h / 2 : a->h / 2),
						  a->y + a->h / 2, a->h / 2 - 3, WHITE);
}

void PhoneUI_slider_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	int x = a->x + a->h / 2 + (a->w - a->h) * YMGUI_Slider_GetValue(obj) / 100;
	GYrect track = {a->x, a->y + a->h / 2 - 2, a->w, 4};
	PhoneUI_rounded(s, &track, RGB(214, 217, 229), 2, GY_OPA_COVER);
	track.w = x - a->x;
	PhoneUI_rounded(s, &track, ACCENT, 2, GY_OPA_COVER);
	YMGUI_Draw_CircleFill(s, x, a->y + a->h / 2, 7, ACCENT);
	YMGUI_Draw_CircleFill(s, x, a->y + a->h / 2, 3, WHITE);
}

GYOBJ PhoneUI_panel(GYOBJ parent, int x, int y, int w, int h, GYcolor color)
{
	GYOBJ obj = YMGUI_Creat_Obj_Creat(parent, x, y, w, h);
	obj->bg_color = color;
	obj->draw_cb = panel_draw;
	return obj;
}

/* 天气图标（52×52）。原来**永远是同一朵云**（示例数据写死的），
 * 现在按 ESP32 给的**天气数字码**换图形 —— 用数字码而不是比对中文文本：
 * 文本是第三方接口原样透传的，哪天换个说法就匹配不上了（见 src/uart_link.h）。
 *
 * ⚠ 宿主（SDL 桌面）构建没有 uart_link.h，所以整段按 PHONE_SHELL_BOARD 条件编译：
 *    板上按真实码画，桌面退回原来的固定云朵。 */
#if defined(PHONE_SHELL_BOARD)

static void wx_cloud(GYSURFACE s, int x, int y, GYcolor c)
{
	YMGUI_Draw_CircleFill(s, x, y, 10, c);
	YMGUI_Draw_CircleFill(s, x + 11, y + 3, 8, c);
	GYrect r = {x - 10, y + 3, 22, 9};
	PhoneUI_rounded(s, &r, c, 4, GY_OPA_COVER);
}

/* 雨滴：n 滴，从云的下方垂下来 */
static void wx_rain(GYSURFACE s, int x, int y, int n)
{
	for (int i = 0; i < n; ++i)
	{
		GYrect d = {x - 7 + i * 7, y + 13, 2, 7};
		YMGUI_Draw_Fill(s, &d, RGB(150, 200, 255), GY_OPA_COVER);
	}
}

/* 雪花：三个小方块错开，比画六角省事且在小尺寸下更易认 */
static void wx_snow(GYSURFACE s, int x, int y, int n)
{
	for (int i = 0; i < n; ++i)
	{
		GYrect d = {x - 6 + i * 7, y + 14 + (i % 2) * 3, 3, 3};
		YMGUI_Draw_Fill(s, &d, WHITE, GY_OPA_COVER);
	}
}

/* 霾/雾/沙尘：几条横线，条数表示"糊"的程度 */
static void wx_haze(GYSURFACE s, int x, int y, int n, GYcolor c)
{
	for (int i = 0; i < n; ++i)
	{
		GYrect d = {x - 11, y + 4 + i * 6, 24 - i * 3, 2};
		YMGUI_Draw_Fill(s, &d, c, GY_OPA_COVER);
	}
}

void PhoneUI_weather_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	(void)obj;
	int cx = a->x + 26, cy = a->y + 24;
	int code = BoardNet_WeatherCode();

	switch (code)
	{
	case 0:     /* 晴 */
		YMGUI_Draw_CircleFill(s, cx, cy, 13, RGB(255, 214, 137));
		break;
	case 1:     /* 多云：太阳 + 云 */
		YMGUI_Draw_CircleFill(s, cx - 8, cy - 8, 8, RGB(255, 214, 137));
		wx_cloud(s, cx + 3, cy + 6, WHITE);
		break;
	case 2:     /* 阴 */
		wx_cloud(s, cx - 2, cy, RGB(206, 210, 226));
		wx_cloud(s, cx + 9, cy + 6, RGB(176, 180, 200));
		break;
	case 3:  case 10:   /* 小雨 / 阵雨 */
		wx_cloud(s, cx - 2, cy - 4, WHITE);
		wx_rain(s, cx - 2, cy - 4, 2);
		break;
	case 4:  case 5:    /* 中雨 / 大雨 */
		wx_cloud(s, cx - 2, cy - 4, RGB(220, 224, 236));
		wx_rain(s, cx - 2, cy - 4, 3);
		break;
	case 6:  case 7:  case 8:   /* 暴雨 / 大暴雨 / 特大暴雨 */
		wx_cloud(s, cx - 2, cy - 5, RGB(196, 200, 216));
		wx_rain(s, cx - 2, cy - 5, 4);
		break;
	case 9:     /* 雷阵雨：云 + 一道闪电（两段矩形拼 z 形） */
		wx_cloud(s, cx - 2, cy - 6, RGB(210, 214, 230));
		{
			GYrect b1 = {cx + 1, cy + 10, 6, 2};
			GYrect b2 = {cx - 1, cy + 12, 6, 2};
			GYrect b3 = {cx + 1, cy + 14, 6, 2};
			YMGUI_Draw_Fill(s, &b1, RGB(255, 226, 120), GY_OPA_COVER);
			YMGUI_Draw_Fill(s, &b2, RGB(255, 226, 120), GY_OPA_COVER);
			YMGUI_Draw_Fill(s, &b3, RGB(255, 226, 120), GY_OPA_COVER);
		}
		break;
	case 11: case 12: case 13: case 14: case 15:   /* 雨夹雪 / 小雪~暴雪 */
		wx_cloud(s, cx - 2, cy - 4, WHITE);
		wx_snow(s, cx - 2, cy - 4, 3);
		break;
	case 16:    /* 雾 */
		wx_haze(s, cx, cy - 4, 3, RGB(214, 218, 230));
		break;
	case 17:    /* 霾 */
		wx_haze(s, cx, cy - 4, 3, RGB(206, 186, 150));
		break;
	case 18: case 19: case 20:   /* 浮尘 / 扬沙 / 沙尘暴 */
		wx_haze(s, cx, cy - 4, 4, RGB(214, 186, 128));
		break;
	default:    /* 没收到（-1）或未识别（99）：退回原来的固定云朵，不要画成空白 */
		YMGUI_Draw_CircleFill(s, cx, cy, 13, RGB(255, 214, 137));
		YMGUI_Draw_CircleFill(s, cx + 11, cy + 11, 10, WHITE);
		YMGUI_Draw_CircleFill(s, cx - 1, cy + 15, 8, WHITE);
		{
			GYrect cloud = {cx - 1, cy + 12, 21, 10};
			PhoneUI_rounded(s, &cloud, WHITE, 5, GY_OPA_COVER);
		}
		break;
	}
}

#else  /* 宿主构建：没有上行链路，保持原来的固定图形 */

void PhoneUI_weather_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	(void)obj;
	int x = a->x + 26, y = a->y + 24;
	YMGUI_Draw_CircleFill(s, x, y, 13, RGB(255, 214, 137));
	YMGUI_Draw_CircleFill(s, x + 11, y + 11, 10, WHITE);
	YMGUI_Draw_CircleFill(s, x - 1, y + 15, 8, WHITE);
	GYrect cloud = {x - 1, y + 12, 21, 10};
	PhoneUI_rounded(s, &cloud, WHITE, 5, GY_OPA_COVER);
}

#endif /* PHONE_SHELL_BOARD */

void PhoneUI_app_header(GYOBJ view, const char* title, const char* subtitle)
{
	PhoneUI_left_label(view, 22, 0, 276, title, INK, 3);
	PhoneUI_left_label(view, 23, 37, 275, subtitle, MUTED, 2);
}

void PhoneUI_phone_input_draw(GYOBJ obj, GYSURFACE s, const GYrect* a)
{
	/* 只换皮肤；输入、光标定位、选区和滚动仍由 TextInput 管理。 */
	GYcolor line = obj->state & GY_STATE_Focused ? ACCENT : RGB(218, 214, 204);
	YMGUI_Draw_Fill(s, a, WHITE, 255);
	GYrect border = {a->x, a->y + a->h - 2, a->w, 2};
	YMGUI_Draw_Fill(s, &border, line, 255);
	GYsurface clipped = *s;
	int x0 = a->x + 2 > s->clip.x ? a->x + 2 : s->clip.x;
	int y0 = a->y + 2 > s->clip.y ? a->y + 2 : s->clip.y;
	int x1 = a->x + a->w - 2 < s->clip.x + s->clip.w ? a->x + a->w - 2 : s->clip.x + s->clip.w;
	int y1 = a->y + a->h - 2 < s->clip.y + s->clip.h ? a->y + a->h - 2 : s->clip.y + s->clip.h;
	if (x1 <= x0 || y1 <= y0)
		return;
	clipped.clip = (GYrect){x0, y0, x1 - x0, y1 - y0};
	const char* text = YMGUI_TextInput_GetText(obj);
	int tx = a->x + 5 - YMGUI_TextInput_GetScrollX(obj), ty = a->y + (a->h - 16) / 2;
	size_t start, end;
	YMGUI_TextInput_GetSelection(obj, &start, &end);
	int cursor = tx + YMGUI_Font_TextWidthN(&YMGUI_Font_Default, text, (uint32)start);
	if (start != end)
	{
		GYrect selection = {cursor, ty, YMGUI_Font_TextWidthN(&YMGUI_Font_Default, text + start, (uint32)(end - start)), 16};
		YMGUI_Draw_Fill(&clipped, &selection, RGB(205, 214, 252), 255);
	}
	else if (obj->state & GY_STATE_Editing)
	{
		GYrect caret = {cursor, ty, 1, 16};
		YMGUI_Draw_Fill(&clipped, &caret, ACCENT, 255);
	}
	YMGUI_Draw_Text(&clipped, &YMGUI_Font_Default, tx, ty, text, INK);
}

#if YMGUI_ANIM
static void bar_value(int32 value, void* user)
{
	YMGUI_Bar_SetValue((GYOBJ)user, value);
}
void PhoneUI_animate_bar(GYOBJ bar, int value, uint32 duration)
{
	if (!YMGUI_Anim_ValueTo(bar->ctx, bar, YMGUI_Bar_GetValue(bar), value,
							duration, GY_ANIM_SMOOTH, bar_value, bar))
		YMGUI_Bar_SetValue(bar, value);
}
#else
void PhoneUI_animate_bar(GYOBJ bar, int value, uint32 duration)
{
	(void)duration;
	YMGUI_Bar_SetValue(bar, value);
}
#endif


GYOBJ PhoneUI_app_text(GYOBJ parent, int x, int y, int w, int h, const char* value)
{
	GYOBJ obj = YMGUI_Creat_TextView_Creat(parent, x, y, w, h);
	YMGUI_TextView_SetWrap(obj, 1);
	YMGUI_TextView_SetLineHeight(obj, 24);
	/* ⚠ 2026-10-18 修：原色 RGB(234,238,247) 是给**深色面板**用的近白色，
	 *   而这里的父容器是 app view（浅色 PAPER=RGB(246,247,251)）⇒ 白底白字、
	 *   说明区看起来一片空白（"内容没渲染出来"的假象）。改用正文灰。
	 * ⚠ 2026-12-16 补修：TextView 自带默认深色底（d->bg=0x1C1C24 给深色面板用），
	 *   只改字色 ⇒ **深灰字压黑底**（实测底 24,28,32 / 字 80,92,104，几乎看不清）。
	 *   这里必须同时把 TextView 背景改成页面底色 PAPER —— 浅底深字才匹配。 */
	YMGUI_TextView_SetTextColor(obj, RGB(86, 94, 106));
	YMGUI_TextView_SetBgColor(obj, PAPER);
	YMGUI_TextView_SetText(obj, value);
	return obj;
}
GYOBJ PhoneUI_app_input(GYOBJ view, int x, int y, int w, const char* value, size_t cap)
{
	GYOBJ obj = YMGUI_Creat_TextInput_Creat(view, x, y, w, 34, cap);
	obj->draw_cb = PhoneUI_phone_input_draw;
	YMGUI_TextInput_SetText(obj, value);
	return obj;
}
