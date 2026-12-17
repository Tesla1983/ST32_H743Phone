# 本机用户数据持久化（P1-D，2026-12-18）

把过去只存在于本次运行的三个应用改成 **真读写 TF 卡**：

| 应用 | 过去 | 现在 |
|---|---|---|
| 待办（`apps/tasks.c`） | 5 条写死的示例任务；勾选/添加仅内存 | 任务文本 / 勾选 / 新增存 `/YMGUI/DATA/TASKS.TXT`；底部输入框可新建自定义任务（最多 5 条） |
| 通讯录（`apps/contacts.c`） | 4 个写死示例联系人、只读 | 最多 8 条，可新增 / 编辑 / 删除 / 翻页 / 搜索；存 `/YMGUI/DATA/CONTACTS.TXT`；电话/短信仍把号码作为参数带过去 |
| 聊天（原「短信」，`apps/messages.c`） | 一条编辑器 +「已模拟发送」，草稿退出即丢 | 标题改为「聊天」；按会话对象存 `/YMGUI/DATA/CHAT_<号码>.TXT`，只读会话记录视图可滚动回看历史，发送即追加写盘；状态如实写「已保存到本机会话 · 不联网发送」 |

> 说明：本板没有蜂窝/短信/网络消息通道。聊天/短信的**能力边界仍是"本机会话记录"**——
> 不冒充真发短信，README 的真实/演示矩阵已同步。`phone_lang.c` 应用标题由「短信」改为「聊天 / Chat」。

## 1. 存储格式（`src/user_store.c` / `user_store.h`）

目录 `/YMGUI/DATA/`（`img_scan_mkdir` 负责先建 `/YMGUI`）。全部为 UTF-8 文本行：

```
CONTACTS.TXT      YMCONTACTS,1\n
                  姓名\t号码\n ...                    （最多 8 行）

TASKS.TXT         YMTASKS,1\n
                  0|1\t任务文本\n ...                 （最多 5 行）

CHAT_<号码>.TXT   YMCHAT,1\n
                  me\t消息文本\n ...                 （每个会话对象一份）
```

- 写入一律 **先写 `<文件>.TMP` → 删旧 → `f_rename` 改名**，避免写到一半掉电破坏原文件；
  读取时：文件缺失/头不匹配/尾部半行（无 `\n`）一律忽略或回退默认（默认 4 联系人 / 3 待办）。
- 写前把姓名/号码/任务/消息里的 `\t`、`\r`、`\n` 替换为空格，防行结构被注入。
- 聊天文件只保留最新约 1.5 KB 的整行（超出丢最旧行），避免 Append 无界增长；
  `BoardChat_Append` 读旧尾部 + 追加 + 原子重写。
- 联系人/待办缓存和 2×2 KB 读写缓冲放 **SRAM2 `.bss_sram2`**（不挤 DTCM heap0；
  heap0 只剩 37,664 B，距预算门槛 36,864 B 仅 800 B）。
- 分层：`phone_shell_board.h` 新增 `BoardContacts_* / BoardTasks_* / BoardChat_*`，
  UI 不认识 FatFs/格式；宿主构建由 `host_check/host_board_stub.c` 提供同默认值的内存桩。

## 2. 验收

- **宿主闸门**：`bash host_check/ci_check_host.sh` → `--selftest` OK（自检已更新：
  通讯录过滤改为紧凑排列后点第 0 行；待办添加用 `click_object(task_add_button)`；
  聊天检查状态含「已保存」且 TextView 含消息正文）；三套 UI 脚本 13 张 raw565 两遍一致
  （第 2 页截图因「短信」改名「聊天」而变化，属预期）。
- **板端数据验收**：`python tools/user_data_check.py`（走 `g_db_test` 验收钩子，见 `src/user_store.h`）：

| 步骤 | 结果 |
|---|---|
| 清理测试数据后基线 | 联系人 4 / 待办 3，`g_db_rc=0` |
| 追加测试联系人 / 测试任务 / 勾选 / 聊天消息 | 5 条联系人 / 4 条待办 / 最后任务 done=1 / 会话 33 B |
| 丢缓存强制从卡重载（mode 5） | `[5,4,1,1,33,1,1]`：条数、勾选、任务文本、会话含 "P1-D"、测试号码全对 |
| `probe-rs reset` 掉电重启后再 mode 5 | 同上 7 项全部保持（真落盘） |
| mode 9 清理后复核 | 恢复基线 4/3，测试联系人/任务/会话文件均消失；`g_fault=0`、`g_shell_rc=0` |

- 固件尺寸：FLASH **1,710,624 B（81.57%）**、text +9,160 B、bss +5,368 B（含 `user_store` 缓存/缓冲在 SRAM2，
  SRAM2 93,904/131,072 = 71.64%）、DTCM 静态 44,248 B（heap0 37,664 B，仍高于 36 KB 门槛）。

## 3. 已知边界 / 后续

- 没有任务删除、聊天清空 UI（任务最多 5 条、聊天文件自动截断最旧行，够当前演示与个人使用）；
- 保存为同步 FatFs 写（小文件 1 次 temp+rename），最坏单拍可能十几 ms；不在音频/导入并发路径中触发；
- heap0 余量已接近 36 KB 门槛（800 B）：后续再加静态 UI 缓冲应优先放 SRAM2/SRAM3 或 `GY_malloc1`（heap1），
  否则尺寸预算闸门会直接 FAIL（见 `docs/SIZE_BUDGET.md`）。
