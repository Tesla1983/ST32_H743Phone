/* ===========================================================================
 * 聊天（原「短信」，P1-D 2026-12-18 改造：真实本机会话记录）
 *
 * 【改了什么】旧版只有一条编辑器 + "已模拟发送"的状态，草稿退出即丢。
 *   现在：
 *     · 会话对象（号码）按对象分文件持久化：/YMGUI/DATA/CHAT_<号码>.TXT
 *       （每行 "me\t消息"）；打开 App / 从通讯录带号码打开时自动载入历史；
 *     · 「发送」把消息追加写入 TF 卡并刷新会话记录视图，清空输入框；
 *       状态明确写"已保存到本机会话 · 不联网发送"——本板没有短信/蜂窝网络，
 *       不冒充真发送（README 的"真实/演示矩阵"口径不变）；
 *     · 会话记录用只读 TextView（自动折行、可拖动滚动），底部是消息输入框。
 * 【分层】只调 phone_shell_board.h 的 BoardChat_*，不认识 FatFs/文件格式。
 * 【为什么动态分配 2 KB】录制/显示缓冲只在 App 存活期需要；用 GY_malloc1 放
 *   heap1，不占 DTCM（heap0 余量很紧，预算闸门盯着）。
 * =========================================================================== */

#include "phone_ui.h"
#include "phone_host.h"
#include "phone_shell_board.h"

#define CHAT_RAW_CAP  1024u
#define CHAT_SHOW_CAP 1024u

typedef struct
{
	GYOBJ message_to, message_view, message_editor, message_status, message_send_btn;
	char* chat_mem;     /* 2048 B：前 1024 原始行，后 1024 拼好的显示文本 */
	uint32_t save_job;  /* R9-04：待确认落盘的异步事务编号（0=无） */
	int      saved_cnt; /* 提交时该会话条数（保存成功后显示） */
} AppState;
static AppState state;

static void app_show(const char* argument);
static void message_send(GYOBJ obj);
static int  chat_show_peer(const char* peer);

static int chat_show_peer(const char* peer)
{
	char* raw;
	char* out;
	uint32_t o = 0;
	int n, cnt = 0;
	const char* p;
	const char* end;

	if (state.chat_mem == NULL) return -1;
	raw = state.chat_mem;
	out = state.chat_mem + CHAT_RAW_CAP;
	n = BoardChat_Load(peer, raw, (int)CHAT_RAW_CAP);
	if (n < 0)
	{
		YMGUI_TextView_SetText(state.message_view, "");
		PhoneUI_text_set(state.message_status, "读取会话失败 · 卡不可用");
		return -1;
	}
	p = raw;
	end = raw + n;
	while (p < end && o + 16u < CHAT_SHOW_CAP)
	{
		const char* eol = (const char*)memchr(p, '\n', (size_t)(end - p));
		int len = eol ? (int)(eol - p) : (int)(end - p);
		if (len > 0)
		{
			cnt++;
			if (len >= 3 && p[0] == 'm' && p[1] == 'e' && p[2] == '\t')
			{
				const char* body = p + 3;
				int bl = len - 3;
				const char* tag = "我: ";
				int tl = (int)strlen(tag);
				if (o + (uint32_t)tl + (uint32_t)bl + 2u > CHAT_SHOW_CAP) break;
				memcpy(out + o, tag, (size_t)tl); o += (uint32_t)tl;
				memcpy(out + o, body, (size_t)bl); o += (uint32_t)bl;
			}
			else
			{
				if (o + (uint32_t)len + 2u > CHAT_SHOW_CAP) break;
				memcpy(out + o, p, (size_t)len); o += (uint32_t)len;
			}
			out[o++] = '\n';
		}
		p = eol ? (eol + 1) : end;
	}
	out[o] = 0;
	YMGUI_TextView_SetText(state.message_view, out);
	YMGUI_TextView_SetScroll(state.message_view, 10000);

	if (cnt == 0)
		PhoneUI_text_set(state.message_status, "暂无记录 · 输入消息后点发送即存入本机");
	else
	{
		char st[64];
		snprintf(st, sizeof(st), "本机会话 %d 条 · 仅保存在 TF 卡", cnt);
		PhoneUI_text_set(state.message_status, st);
	}
	return cnt;
}

static void app_show(const char* argument)
{
	state.save_job = 0u;
	if (argument != NULL && argument[0] != 0 && state.message_to != 0)
		YMGUI_TextInput_SetText(state.message_to, argument);
	if (state.message_view != 0)
	{
		const char* peer = YMGUI_TextInput_GetText(state.message_to);
		(void)chat_show_peer(peer != NULL ? peer : "");
	}
}

static void message_send(GYOBJ obj)
{
	(void)obj;
	const char* peer = YMGUI_TextInput_GetText(state.message_to);
	const char* text = YMGUI_EditView_GetText(state.message_editor);

	PhoneIME_Hide();
	if (peer == NULL || peer[0] == 0 || text == NULL || text[0] == 0)
	{
		PhoneUI_text_set(state.message_status, "请填写收件人和消息内容");
		return;
	}
	int rc = BoardChat_AppendAsync(peer, text);
	if (rc < 0)
	{
		char st[64];
		if (rc == -6) snprintf(st, sizeof(st), "保存失败 · 存储队列已满（rc=%d）", rc);
		else          snprintf(st, sizeof(st), "保存失败 rc=%d · 卡不可写", rc);
		PhoneUI_text_set(state.message_status, st);
		return;
	}
	YMGUI_EditView_SetText(state.message_editor, "");
	{
		int cnt = chat_show_peer(peer);
		char st[64];
		if (cnt < 0) cnt = 0;
		state.save_job = BoardStore_LastJob();
		state.saved_cnt = cnt;
		if (BoardStore_JobState(state.save_job) > 0)
		{
			/* 已落盘（如宿主同步桩）：直接显示已保存 */
			snprintf(st, sizeof(st), "已保存到本机会话（%d 条） · 不联网发送", cnt);
			state.save_job = 0u;
		}
		else
		{
			/* R9-04：入队只代表“保存中”，落盘校验通过后由 app_tick 改为“已保存” */
			snprintf(st, sizeof(st), "正在保存到本机…（%d 条）", cnt);
		}
		PhoneUI_text_set(state.message_status, st);
	}
}

static void app_tick(uint32 elapsed)
{
	(void)elapsed;
	if (state.save_job == 0u) return;
	int st = BoardStore_JobState(state.save_job);
	if (st == 0) return;
	if (st > 0)
	{
		char text[64];
		snprintf(text, sizeof(text), "已保存到本机会话（%d 条） · 不联网发送", state.saved_cnt);
		PhoneUI_text_set(state.message_status, text);
	}
	else
	{
		PhoneUI_text_set(state.message_status, "保存失败 · 请检查存储卡后重试");
	}
	state.save_job = 0u;
}

static void app_create(GYOBJ view)
{
	state = (AppState){0};
	state.chat_mem = (char*)GY_malloc1(CHAT_RAW_CAP + CHAT_SHOW_CAP);
	if (state.chat_mem != NULL)
		state.chat_mem[0] = 0;

	PhoneUI_app_header(view, "聊天", "本机会话记录 · 存到 TF 卡，不联网发送");
	PhoneUI_left_label(view, 24, 65, 272, "会话对象", MUTED, 2);
	state.message_to = PhoneUI_app_input(view, 24, 88, 272, "13800000001", 95);

	state.message_view = YMGUI_Creat_TextView_Creat(view, 24, 132, 272, 118);
	YMGUI_TextView_SetWrap(state.message_view, 1);
	YMGUI_TextView_SetLineHeight(state.message_view, 20);
	YMGUI_TextView_SetTextColor(state.message_view, INK);
	YMGUI_TextView_SetBgColor(state.message_view, WHITE);
	YMGUI_TextView_SetText(state.message_view, "");

	state.message_editor = YMGUI_Creat_EditView_Creat(view, 24, 258, 272, 64, 256);
	YMGUI_EditView_SetText(state.message_editor, "");
	YMGUI_EditView_SetWrap(state.message_editor, 1);
	YMGUI_EditView_SetPadding(state.message_editor, 6, 6, 6, 6);
	YMGUI_EditView_SetBgColor(state.message_editor, WHITE);
	YMGUI_EditView_SetTextColor(state.message_editor, INK);

	state.message_status = PhoneUI_label_ex(view, 16, 328, 288, "暂无记录", MUTED, 2);
	state.message_send_btn = PhoneUI_button(view, 24, 356, 272, 42, "发送", message_send, PhoneApps_Get(MESSAGES)->color);

	(void)chat_show_peer(YMGUI_TextInput_GetText(state.message_to));
}

static void app_destroy(void)
{
	if (state.chat_mem != NULL)
	{
		GY_free1(state.chat_mem);
		state.chat_mem = NULL;
	}
	memset(&state, 0, sizeof(state));
}

static intptr_t app_inspect(const char* name, int index)
{
	(void)index;
	if (!strcmp(name, "message_to"))
		return (intptr_t)state.message_to;
	if (!strcmp(name, "message_view"))
		return (intptr_t)state.message_view;
	if (!strcmp(name, "message_editor"))
		return (intptr_t)state.message_editor;
	if (!strcmp(name, "message_status"))
		return (intptr_t)state.message_status;
	if (!strcmp(name, "message_send_btn"))
		return (intptr_t)state.message_send_btn;
	return 0;
}

const PhoneApp PhoneApp_messages = {
	.key = "messages", .title = "聊天", .color = RGB(57, 153, 221), .icon = ICON_MESSAGES, .create = app_create, .inspect = app_inspect, .show = app_show, .tick = app_tick, .destroy = app_destroy};
