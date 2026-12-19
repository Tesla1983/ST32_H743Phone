/* ===========================================================================
 * 通讯录（P1-D，2026-12-18：真实增删改 + 持久化到 TF 卡 /YMGUI/DATA/CONTACTS.TXT）
 *
 * 【改了什么】旧版 4 个联系人写死在数组里，"示例联系人"不可改。
 *   现在：
 *     · 联系人列表经 BoardContacts_* 读写（最多 8 条；卡上无文件时给原来的 4 条默认）；
 *     · 列表每页 4 行 + 「下一页/上一页」翻页（>4 条时可翻页）；
 *     · 「编辑」把当前选中联系人载入表单，「新增」清空表单；表单里「保存」→
 *       BoardContacts_Save 写盘，「删除」→ BoardContacts_Delete 写盘，「返回」不改。
 *     · 搜索/电话/短信沿用原布局与行为（电话/短信把号码作为打开参数传给目标 App）。
 * 【分层】UI 只调 phone_shell_board.h 的 BoardContacts_*，不认识 FAT/TXT 格式。
 * =========================================================================== */

#include "phone_ui.h"
#include "phone_host.h"
#include "phone_shell_board.h"

#define C_ROWS 4
#define C_MAX  8

typedef struct
{
	GYOBJ search, rows[C_ROWS], selected, page_btn;
	GYOBJ btn_call, btn_msg, btn_edit, btn_add;
	GYOBJ form_name_lbl, form_num_lbl, name_input, num_input, form_status;
	GYOBJ btn_save, btn_del, btn_back;
	char  names[C_MAX][24];
	char  nums[C_MAX][20];
	int   filt[C_MAX];
	int   total;
	int   nf;
	int   page;
	int   sel;          /* 当前选中联系人的真实下标；-1=未选 */
	int   editing;      /* -1=列表页；-2=新增；>=0=编辑该下标 */
	uint32_t save_job;  /* R9-04：待确认落盘的异步事务编号（0=无） */
} AppState;
static AppState state;

static void contact_filter(GYOBJ obj, const char* text);
static void contact_pick(GYOBJ obj);
static void contact_call(GYOBJ obj);
static void contact_message(GYOBJ obj);
static void contact_page(GYOBJ obj);
static void contact_edit(GYOBJ obj);
static void contact_add(GYOBJ obj);
static void form_save(GYOBJ obj);
static void form_del(GYOBJ obj);
static void form_back(GYOBJ obj);

static void update_selected_label(void)
{
	char text[80];
	if (state.sel >= 0 && state.sel < state.total)
		snprintf(text, sizeof(text), "%s  %s", state.names[state.sel], state.nums[state.sel]);
	else
		snprintf(text, sizeof(text), "请选择联系人");
	PhoneUI_text_set(state.selected, text);
}

static void update_rows(void)
{
	int pages = (state.nf + C_ROWS - 1) / C_ROWS;
	if (pages < 1) pages = 1;
	if (state.page >= pages) state.page = pages - 1;
	if (state.page < 0) state.page = 0;

	for (int r = 0; r < C_ROWS; ++r)
	{
		int pos = state.page * C_ROWS + r;
		if (pos < state.nf)
		{
			int idx = state.filt[pos];
			char text[64];
			snprintf(text, sizeof(text), "%s  %s", state.names[idx], state.nums[idx]);
			PhoneUI_button_set(state.rows[r], text);
			YMGUI_Obj_SetHidden(state.rows[r], 0);
		}
		else
		{
			YMGUI_Obj_SetHidden(state.rows[r], 1);
		}
	}
	if (pages > 1)
	{
		PhoneUI_button_set(state.page_btn, (state.page + 1 < pages) ? "下一页" : "上一页");
		YMGUI_Obj_SetHidden(state.page_btn, 0);
	}
	else
	{
		YMGUI_Obj_SetHidden(state.page_btn, 1);
	}
}

static void apply_filter(void)
{
	const char* text = YMGUI_TextInput_GetText(state.search);
	if (text == NULL) text = "";
	state.nf = 0;
	for (int i = 0; i < state.total; ++i)
	{
		if (text[0] == 0 || strstr(state.names[i], text) != NULL || strstr(state.nums[i], text) != NULL)
			state.filt[state.nf++] = i;
	}
	state.page = 0;
	update_rows();
}

/* 从板级缓存重载（卡上文件变化后调用）；清掉搜索词，展示全部。 */
static void reload_contacts(void)
{
	int n = BoardContacts_Count();
	if (n > C_MAX) n = C_MAX;
	if (n < 0) n = 0;
	state.total = n;
	for (int i = 0; i < n; ++i)
		(void)BoardContacts_Get(i, state.names[i], (int)sizeof(state.names[i]),
								 state.nums[i], (int)sizeof(state.nums[i]));
	YMGUI_TextInput_SetText(state.search, "");
	apply_filter();
}

static void set_list_visible(int show)
{
	YMGUI_Obj_SetHidden(state.search, show ? 0 : 1);
	for (int i = 0; i < C_ROWS; ++i)
		YMGUI_Obj_SetHidden(state.rows[i], show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.selected, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_call, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_msg, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_edit, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_add, show ? 0 : 1);
	if (show) update_rows();
	else YMGUI_Obj_SetHidden(state.page_btn, 1);
}

static void set_form_visible(int show)
{
	YMGUI_Obj_SetHidden(state.form_name_lbl, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.form_num_lbl, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.name_input, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.num_input, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.form_status, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_save, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_del, show ? 0 : 1);
	YMGUI_Obj_SetHidden(state.btn_back, show ? 0 : 1);
}

static void contact_filter(GYOBJ obj, const char* text)
{
	(void)obj;
	(void)text;
	apply_filter();
}

static void contact_pick(GYOBJ obj)
{
	for (int r = 0; r < C_ROWS; ++r)
	{
		if (obj == state.rows[r])
		{
			int pos = state.page * C_ROWS + r;
			if (pos < state.nf)
			{
				state.sel = state.filt[pos];
				update_selected_label();
			}
			return;
		}
	}
}

static void contact_page(GYOBJ obj)
{
	(void)obj;
	int pages = (state.nf + C_ROWS - 1) / C_ROWS;
	if (pages <= 1) return;
	state.page = (state.page + 1 < pages) ? state.page + 1 : 0;
	update_rows();
}

static void contact_call(GYOBJ obj)
{
	(void)obj;
	PhoneIME_Hide();
	if (state.sel < 0 || state.sel >= state.total)
	{
		PhoneUI_text_set(state.selected, "请先选择联系人");
		return;
	}
	PhoneHost_Open(PHONE, state.nums[state.sel]);
}

static void contact_message(GYOBJ obj)
{
	(void)obj;
	PhoneIME_Hide();
	if (state.sel < 0 || state.sel >= state.total)
	{
		PhoneUI_text_set(state.selected, "请先选择联系人");
		return;
	}
	PhoneHost_Open(MESSAGES, state.nums[state.sel]);
}

static void open_form(int edit_idx)
{
	state.editing = edit_idx;
	if (edit_idx >= 0 && edit_idx < state.total)
	{
		YMGUI_TextInput_SetText(state.name_input, state.names[edit_idx]);
		YMGUI_TextInput_SetText(state.num_input, state.nums[edit_idx]);
		PhoneUI_text_set(state.form_status, "修改后点保存；或删除该联系人");
	}
	else
	{
		YMGUI_TextInput_SetText(state.name_input, "");
		YMGUI_TextInput_SetText(state.num_input, "");
		PhoneUI_text_set(state.form_status, "输入姓名与号码后点保存");
	}
	set_list_visible(0);
	set_form_visible(1);
}

static void close_form(void)
{
	state.editing = -1;
	set_form_visible(0);
	set_list_visible(1);
}

static void contact_edit(GYOBJ obj)
{
	(void)obj;
	if (state.sel < 0 || state.sel >= state.total)
	{
		PhoneUI_text_set(state.selected, "请先选择要编辑的联系人");
		return;
	}
	open_form(state.sel);
}

static void contact_add(GYOBJ obj)
{
	(void)obj;
	open_form(-2);
}

static void form_save(GYOBJ obj)
{
	(void)obj;
	const char* name = YMGUI_TextInput_GetText(state.name_input);
	const char* num  = YMGUI_TextInput_GetText(state.num_input);
	int idx = BoardContacts_SaveAsync(state.editing >= 0 ? state.editing : -1, name, num);
	if (idx < 0)
	{
		char st[96];
		if (idx == -6) snprintf(st, sizeof(st), "保存失败 · 存储队列已满（rc=%d）", idx);
		else if (idx == -5) snprintf(st, sizeof(st), "保存失败 · 卡存储异常（rc=%d）", idx);
		else snprintf(st, sizeof(st), "保存失败 rc=%d（姓名/号码不能为空）", idx);
		PhoneUI_text_set(state.form_status, st);
		return;
	}
	PhoneIME_Hide();
	close_form();
	reload_contacts();
	state.sel = idx;
	state.page = idx / C_ROWS;
	update_rows();
	update_selected_label();
	state.save_job = BoardStore_LastJob();
	if (BoardStore_JobState(state.save_job) > 0)
	{
		PhoneUI_text_set(state.selected, "已保存到本机");
		state.save_job = 0u;
	}
	else PhoneUI_text_set(state.selected, "正在保存联系人…");
}

static void form_del(GYOBJ obj)
{
	(void)obj;
	if (state.editing < 0)
	{
		PhoneUI_text_set(state.form_status, "新建联系人尚未保存，无需删除");
		return;
	}
	int rc = BoardContacts_DeleteAsync(state.editing);
	if (rc < 0)
	{
		char st[64];
		if (rc == -6) snprintf(st, sizeof(st), "删除失败 · 存储队列已满（rc=%d）", rc);
		else snprintf(st, sizeof(st), "删除失败 rc=%d", rc);
		PhoneUI_text_set(state.form_status, st);
		return;
	}
	PhoneIME_Hide();
	close_form();
	reload_contacts();
	state.sel = -1;
	update_selected_label();
	state.save_job = BoardStore_LastJob();
	if (BoardStore_JobState(state.save_job) > 0)
	{
		PhoneUI_text_set(state.selected, "删除已保存到本机");
		state.save_job = 0u;
	}
	else PhoneUI_text_set(state.selected, "正在删除联系人…");
}

static void form_back(GYOBJ obj)
{
	(void)obj;
	PhoneIME_Hide();
	close_form();
	update_selected_label();
}

static void app_create(GYOBJ view)
{
	state = (AppState){.sel = -1, .editing = -1};
	PhoneUI_app_header(view, "通讯录", "搜索姓名或号码 · 可增删改，存到 TF 卡");
	state.search = PhoneUI_app_input(view, 24, 65, 272, "", 63);
	for (int i = 0; i < C_ROWS; ++i)
		state.rows[i] = PhoneUI_button(view, 24, 110 + i * 42, 272, 36, "—", contact_pick, RGB(114, 142, 169));
	YMGUI_TextInput_SetChanged(state.search, contact_filter);
	state.selected = PhoneUI_label_ex(view, 24, 284, 182, "请选择联系人", MUTED, 2);
	state.page_btn = PhoneUI_button(view, 212, 280, 84, 30, "下一页", contact_page, RGB(114, 142, 169));
	state.btn_call = PhoneUI_button(view, 24, 316, 130, 36, "电话", contact_call, PhoneApps_Get(PHONE)->color);
	state.btn_msg  = PhoneUI_button(view, 166, 316, 130, 36, "聊天", contact_message, PhoneApps_Get(MESSAGES)->color);
	state.btn_edit = PhoneUI_button(view, 24, 358, 130, 36, "编辑", contact_edit, RGB(114, 142, 169));
	state.btn_add  = PhoneUI_button(view, 166, 358, 130, 36, "新增", contact_add, PhoneApps_Get(CONTACTS)->color);

	/* ---- 编辑/新增表单（默认隐藏） ---- */
	state.form_name_lbl = PhoneUI_left_label(view, 24, 96, 272, "姓名", MUTED, 2);
	state.name_input = PhoneUI_app_input(view, 24, 120, 272, "", 63);
	state.form_num_lbl = PhoneUI_left_label(view, 24, 166, 272, "号码", MUTED, 2);
	state.num_input = PhoneUI_app_input(view, 24, 190, 272, "", 31);
	state.form_status = PhoneUI_label_ex(view, 24, 236, 272, "", MUTED, 2);
	state.btn_save = PhoneUI_button(view, 24, 268, 130, 40, "保存", form_save, PhoneApps_Get(CONTACTS)->color);
	state.btn_del  = PhoneUI_button(view, 166, 268, 130, 40, "删除", form_del, RGB(196, 84, 84));
	state.btn_back = PhoneUI_button(view, 24, 322, 272, 38, "返回", form_back, RGB(114, 142, 169));
	set_form_visible(0);

	reload_contacts();
	update_selected_label();
}

static void app_tick(uint32 elapsed)
{
	(void)elapsed;
	if (state.save_job == 0u) return;
	int st = BoardStore_JobState(state.save_job);
	if (st == 0) return;
	PhoneUI_text_set(state.selected, st > 0 ? "已保存到本机" : "保存失败 · 卡不可写或队列已满");
	state.save_job = 0u;
}

static void app_destroy(void)
{
	memset(&state, 0, sizeof(state));
}

static intptr_t app_inspect(const char* name, int index)
{
	if (!strcmp(name, "contact_search"))
		return (intptr_t)state.search;
	if (!strcmp(name, "contact_rows"))
		return index >= 0 && index < C_ROWS ? (intptr_t)state.rows[index] : 0;
	if (!strcmp(name, "contact_selected"))
		return (intptr_t)state.selected;
	if (!strcmp(name, "contact_index"))
		return (intptr_t)state.sel;
	if (!strcmp(name, "contact_total"))
		return (intptr_t)state.total;
	if (!strcmp(name, "contact_editing"))
		return (intptr_t)state.editing;
	if (!strcmp(name, "contact_name_input"))
		return (intptr_t)state.name_input;
	if (!strcmp(name, "contact_num_input"))
		return (intptr_t)state.num_input;
	if (!strcmp(name, "contact_form_status"))
		return (intptr_t)state.form_status;
	if (!strcmp(name, "contact_btn_call"))
		return (intptr_t)state.btn_call;
	if (!strcmp(name, "contact_btn_msg"))
		return (intptr_t)state.btn_msg;
	if (!strcmp(name, "contact_btn_edit"))
		return (intptr_t)state.btn_edit;
	if (!strcmp(name, "contact_btn_add"))
		return (intptr_t)state.btn_add;
	if (!strcmp(name, "contact_btn_save"))
		return (intptr_t)state.btn_save;
	if (!strcmp(name, "contact_btn_del"))
		return (intptr_t)state.btn_del;
	if (!strcmp(name, "contact_btn_back"))
		return (intptr_t)state.btn_back;
	return 0;
}

const PhoneApp PhoneApp_contacts = {
	.key = "contacts", .title = "通讯录", .color = RGB(68, 132, 198), .icon = ICON_CONTACTS, .create = app_create, .inspect = app_inspect, .tick = app_tick, .destroy = app_destroy};
