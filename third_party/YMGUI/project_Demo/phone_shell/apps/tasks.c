/* ===========================================================================
 * 待办（P1-D，2026-12-18：真实持久化到 TF 卡 /YMGUI/DATA/TASKS.TXT）
 *
 * 【改了什么】旧版是 5 条写死的示例任务：勾选/新增只在本次运行（或控件树）里
 *   有效，重启/销毁就回到 3 条；"+ 添加任务"只是把下一条隐藏行显形。
 *   现在：
 *     · 任务文本、勾选状态、已添加条数全部经 BoardTasks_* 落盘（TF 卡）；
 *     · 底部新增单行输入框 + 「添加」按钮：可输入任意自定义任务（UTF-8）；
 *       输入为空时沿用原来的默认任务名（保留旧交互的自检/演示习惯）；
 *     · 最多 5 条（与版面 5 行一致）；勾选和添加都会立即写盘。
 * 【分层】UI 只调 phone_shell_board.h 的 BoardTasks_*，不认识 FatFs/文件格式。
 * 【为什么文本另存 task_text[5][40]】YMGUI_Checkbox 没有 GetText，自绘 check_draw
 *   需要任务文字；存一份 200 B 静态缓冲比反查控件内部结构稳。
 * =========================================================================== */

#include "phone_ui.h"
#include "phone_host.h"
#include "phone_shell_board.h"   /* BoardNet_DateText / BoardTasks_* */

#define TASK_MAX 5

typedef struct
{
	GYOBJ task_boxes[TASK_MAX], task_add_button, task_progress, task_summary, task_input;
	char  task_text[TASK_MAX][40];
	int   task_count;
	uint32_t save_job;  /* R9-04：待确认落盘的异步事务编号（0=无） */
} AppState;
static AppState state;

static const char* task_fallback[TASK_MAX] = {
	"计划一次小旅行", "画一点新想法", "停下来休息片刻", "发现一张新歌单", "去看一场日落"};

static void check_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area);
static void check_changed(GYOBJ obj, uint8 checked);
static GYOBJ checkbox(GYOBJ parent, const char* value);
static void update_task_count(void);
static void on_add_task(GYOBJ btn);
static int  task_index_of(GYOBJ obj);

static void task_set_text(int i, const char* text)
{
	if (i < 0 || i >= TASK_MAX)
		return;
	if (text == NULL)
		text = "";
	snprintf(state.task_text[i], sizeof(state.task_text[i]), "%s", text);
	YMGUI_Checkbox_SetText(state.task_boxes[i], state.task_text[i]);
}

static void check_draw(GYOBJ obj, GYSURFACE surface, const GYrect* area)
{
	int id = task_index_of(obj);
	if (id < 0)
		return;
	int checked = YMGUI_Checkbox_GetChecked(obj);
	GYcolor tint = checked ? PhoneApps_Get(TASKS)->color : RGB(206, 212, 223);
	int cx = area->x + 15, cy = area->y + area->h / 2;
	const char* name = state.task_text[id];
	YMGUI_Draw_CircleFill(surface, cx, cy, 10, tint);
	if (checked)
	{
		YMGUI_Draw_Line(surface, cx - 5, cy, cx - 1, cy + 4, WHITE);
		YMGUI_Draw_Line(surface, cx - 1, cy + 4, cx + 6, cy - 5, WHITE);
	}
	else
		YMGUI_Draw_CircleFill(surface, cx, cy, 8, WHITE);
	PhoneUI_draw_text(surface, name, checked ? MUTED : INK, 0,
					  area->x + 34 + PhoneUI_text_width(name, 0) / 2, area->y + (area->h - 24) / 2);
	if (checked)
		YMGUI_Draw_Line(surface, area->x + 34, cy,
						area->x + 34 + PhoneUI_text_width(name, 0), cy, MUTED);
}

static int task_index_of(GYOBJ obj)
{
	for (int i = 0; i < TASK_MAX; ++i)
		if (state.task_boxes[i] == obj)
			return i;
	return -1;
}

static void check_changed(GYOBJ obj, uint8 checked)
{
	int id = task_index_of(obj);
	int rc = 0;
	if (id >= 0 && id < state.task_count)
		rc = BoardTasks_SetDoneAsync(id, checked ? 1 : 0);
	update_task_count();
	if (id >= 0 && id < state.task_count)
	{
		if (rc < 0)
			PhoneUI_text_set(state.task_summary, rc == -6 ? "保存失败 · 队列已满" : "保存失败 · 卡不可写");
		else
		{
			state.save_job = BoardStore_LastJob();
			if (BoardStore_JobState(state.save_job) > 0) { state.save_job = 0u; PhoneUI_text_set(state.task_summary, "已保存到本机"); }
			else PhoneUI_text_set(state.task_summary, "正在保存到本机…");
		}
	}
}

static GYOBJ checkbox(GYOBJ parent, const char* value)
{
	GYOBJ obj = YMGUI_Creat_Checkbox_Creat(parent, 9, 3, 264, 30);
	YMGUI_Checkbox_SetText(obj, value);
	YMGUI_Checkbox_SetChanged(obj, check_changed);
	obj->draw_cb = check_draw;
	return obj;
}

static void update_task_count(void)
{
	char text[40];
	int done = 0;
	for (int i = 0; i < state.task_count; ++i)
		done += YMGUI_Checkbox_GetChecked(state.task_boxes[i]) ? 1 : 0;
	PhoneUI_button_set(state.task_add_button, state.task_count < TASK_MAX ? "添加" : "已满");
	snprintf(text, sizeof(text), "已完成 %d / %d 项", done, state.task_count);
	PhoneUI_text_set(state.task_summary, text);
	PhoneUI_animate_bar(state.task_progress,
						state.task_count > 0 ? done * 100 / state.task_count : 0, 280);
}

static void on_add_task(GYOBJ btn)
{
	(void)btn;
	if (state.task_count >= TASK_MAX)
		return;
	const char* typed = YMGUI_TextInput_GetText(state.task_input);
	char text[40];
	if (typed != NULL && typed[0] != 0)
		snprintf(text, sizeof(text), "%s", typed);
	else
		snprintf(text, sizeof(text), "%s",
				 task_fallback[state.task_count < TASK_MAX ? state.task_count : TASK_MAX - 1]);

	int idx = BoardTasks_AddAsync(text);
	if (idx < 0 || idx >= TASK_MAX)
	{
		PhoneUI_text_set(state.task_summary, idx == -6 ? "添加失败 · 存储队列已满" : "添加失败 · 卡不可写");
		return;
	}
	state.save_job = BoardStore_LastJob();
	task_set_text(idx, text);
	YMGUI_Checkbox_SetChecked(state.task_boxes[idx], 0);
	YMGUI_TextInput_SetText(state.task_input, "");

	GYOBJ row = state.task_boxes[idx]->parent;
	YMGUI_Obj_SetHidden(row, 0);
	int final_y = row->area.y;
	PhoneUI_set_pos(row, 34, final_y + 8);
	PhoneUI_move(row, 18, final_y, 220);
	state.task_count = idx + 1;
	update_task_count();
	if (BoardStore_JobState(state.save_job) > 0) { state.save_job = 0u; PhoneUI_text_set(state.task_summary, "已保存到本机"); }
	else PhoneUI_text_set(state.task_summary, "正在保存到本机…");
}

static void app_create(GYOBJ view)
{
	state = (AppState){0};
	/* 头部日期取上行链路的真实日期；未同步时 board 层给 "未同步" 占位串。 */
	char today[40];
	BoardNet_DateText(today, (int)sizeof(today));
	PhoneUI_app_header(view, "待办", today);
	GYOBJ progress = PhoneUI_panel(view, 18, 66, 284, 62, RGB(229, 242, 238));
	state.task_summary = PhoneUI_left_label(progress, 14, 7, 254, "已完成 0 / 0 项", RGB(44, 126, 106), 0);
	state.task_progress = YMGUI_Creat_Bar_Creat(progress, 15, 40, 254, 4);
	YMGUI_Bar_SetRange(state.task_progress, 0, 100);
	YMGUI_Bar_SetColors(state.task_progress, RGB(197, 224, 215), PhoneApps_Get(TASKS)->color);

	/* 从卡上加载（无文件时 board 层给 3 条默认待办） */
	int n = BoardTasks_Count();
	if (n > TASK_MAX) n = TASK_MAX;
	if (n < 0) n = 0;
	state.task_count = n;
	for (int i = 0; i < TASK_MAX; ++i)
	{
		char text[40];
		int done = 0;
		if (i < n)
			(void)BoardTasks_Get(i, text, (int)sizeof(text), &done);
		else
			snprintf(text, sizeof(text), "%s", task_fallback[i]);
		GYOBJ row = PhoneUI_panel(view, 18, 136 + i * 40, 284, 36, WHITE);
		state.task_boxes[i] = checkbox(row, text);
		task_set_text(i, text);
		if (i < n)
			YMGUI_Checkbox_SetChecked(state.task_boxes[i], done ? 1 : 0);
		if (i >= n)
			YMGUI_Obj_SetHidden(row, 1);
	}
	/* 新增任务输入框 + 添加按钮（底部一行；原「+ 添加任务」按钮位） */
	state.task_input = YMGUI_Creat_TextInput_Creat(view, 18, 344, 198, 32, 63);
	state.task_input->draw_cb = PhoneUI_phone_input_draw;
	YMGUI_TextInput_SetText(state.task_input, "");
	state.task_add_button = PhoneUI_button(view, 224, 344, 78, 32, "添加", on_add_task, PhoneApps_Get(TASKS)->color);
	update_task_count();
}

static void app_tick(uint32 elapsed)
{
	(void)elapsed;
	if (state.save_job == 0u) return;
	int st = BoardStore_JobState(state.save_job);
	if (st == 0) return;
	PhoneUI_text_set(state.task_summary, st > 0 ? "已保存到本机" : "保存失败 · 卡不可写");
	state.save_job = 0u;
}

static void app_destroy(void)
{
	memset(&state, 0, sizeof(state));
}

static intptr_t app_inspect(const char* name, int index)
{
	if (!strcmp(name, "task_boxes"))
		return index >= 0 && index < TASK_MAX ? (intptr_t)state.task_boxes[index] : 0;
	if (!strcmp(name, "task_add_button"))
		return (intptr_t)state.task_add_button;
	if (!strcmp(name, "task_input"))
		return (intptr_t)state.task_input;
	if (!strcmp(name, "task_progress"))
		return (intptr_t)state.task_progress;
	if (!strcmp(name, "task_summary"))
		return (intptr_t)state.task_summary;
	if (!strcmp(name, "task_count"))
		return (intptr_t)state.task_count;
	return 0;
}

const PhoneApp PhoneApp_tasks = {
	.key = "tasks", .title = "待办", .color = RGB(53, 172, 146), .icon = ICON_TASK, .create = app_create, .inspect = app_inspect, .tick = app_tick, .destroy = app_destroy};
