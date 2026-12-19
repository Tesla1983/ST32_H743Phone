# 本机用户数据持久化（P1-D + P0 加固，2026-12-18）

把过去只存在于本次运行的三个应用改成 **真读写 TF 卡**，并按 P0 评审把
**掉电事务安全、读取错误防覆盖、可注入恢复测试**补齐：

| 应用 | 过去 | 现在 |
|---|---|---|
| 待办（`apps/tasks.c`） | 5 条写死示例任务；勾选/添加仅内存 | 任务文本 / 勾选 / 新增存 `/YMGUI/DATA/TASKS.TXT`（最多 5 条） |
| 通讯录（`apps/contacts.c`） | 4 个写死示例联系人、只读 | 最多 8 条，可新增 / 编辑 / 删除 / 翻页 / 搜索；存 `/YMGUI/DATA/CONTACTS.TXT` |
| 聊天（原「短信」，`apps/messages.c`） | 一条编辑器 +「已模拟发送」，草稿退出即丢 | 「聊天」按会话对象存 `/YMGUI/DATA/CHAT_<号码>.TXT`，只读回看历史；发送即追加事务写；状态如实写「已保存到本机会话 · 不联网发送」 |

> 本板没有蜂窝/短信/网络消息通道；聊天仍是"本机会话记录"。`phone_lang.c` 应用标题
> 「短信」→「聊天 / Chat」，并对 WiFi/蓝牙/已连接/已开启/已关闭/等待同步补了英文译文。

## 1. 文件格式（v2，`src/user_store.c` / `user_store.h`）

目录 `/YMGUI/DATA/`（`img_scan_mkdir` 先建 `/YMGUI`）。文本行 UTF-8：

```
CONTACTS.TXT       YMCONTACTS,2,<gen>,<CRC32 8hex>,<len>\n + 每行 "姓名\t号码\n"   （≤8 行）
TASKS.TXT          YMTASKS,2,<gen>,<CRC32 8hex>,<len>\n    + 每行 "0|1\t任务文本\n"（≤5 行）
CHAT_<号码>.TXT    YMCHAT,2,<gen>,<CRC32 8hex>,<len>\n    + 每行 "me\t消息文本\n"   （每对象一份）
```

- `gen` 为每次成功写入递增的代数（从 1 开始）；`CRC32` 覆盖正文，长度为正文字节数。
- 旧 v1（`<NAME>,1\n` + 正文，无 CRC/代数）仍可读，下次保存升级 v2；v1 的代数按 0 参与恢复选择。
- 写前把姓名/号码/任务/消息里的 `\t`、`\r`、`\n` 替换为空格，防行结构被注入。
- 聊天仅保留最新约 1.5 KB 的整行（超出丢最旧行），避免 Append 无界增长。
- 缓存与 2×2 KB 缓冲放 SRAM2 `.bss_sram2`（不挤 DTCM heap0；当前 heap0 37,288 B，
  距 36,864 B 门槛仅 **424 B**）。
- 分层：UI 只调 `phone_shell_board.h` 的 `BoardContacts_* / BoardTasks_* / BoardChat_*`；
  宿主构建由 `host_check/host_board_stub.c` 提供同默认值内存桩。

## 2. 事务写与启动恢复

写入顺序（`us_write_tx`）：

```
写 <文件>.TMP（头+正文） → f_sync 检查 → f_close 检查
  → 回读校验 TMP（头/代数/长度/CRC32）
  → 旧正式文件改名 <文件>.BAK（不再先删旧文件）
  → TMP 改名为正式文件
  → 再回读校验正式文件
  → 删除 .BAK
```

- `f_sync` / `f_close` / `f_write` 返回值全部检查；TMP 改写前先校验。
- 启动/加载前 `us_recover()` 扫描 **正式 / .TMP / .BAK**，逐一校验（头+长度+CRC），
  选 **代数最高且校验通过** 的恢复：
  - TMP 有效且更新 → 提升为正式（旧正式先转 BAK，再清理），覆盖 stage=1/2 断电现场；
  - 正式有效且最新 → 清理坏/旧 TMP 与 BAK，覆盖 stage=3；
  - 正式缺失/损坏 + BAK 有效 → 从 BAK 回滚；
  - 半截/坏 TMP 一律忽略并清理；
  - 无任何有效版本 → 返回 CORRUPT/IOERR，不静默重建。
- 恢复/提升次数记 `g_db_recover`（SWD 可读）。

## 3. 读取状态区分与防覆盖

`us_load()` 返回明确状态（`g_db_status`）：

| 状态 | 含义 | 是否允许后续保存覆盖 |
|---|---|---|
| `US_ST_OK` (0) | 读取且 CRC/结构通过 | 允许 |
| `US_ST_NF` (1) | 文件确实不存在 | 允许创建（走默认数据） |
| `US_ST_CORRUPT` (2) | 存在但格式/CRC/长度不对 | **禁止**；显示默认但封锁写入 |
| `US_ST_IOERR` (3) | 挂载/读卡异常 | **禁止**；封锁写入 |

- 通讯录/待办：加载到 `CORRUPT`/`IOERR` 时 UI 仍有默认数据可显示，但 `s_*_blocked=1`；
  `BoardContacts_Save/Delete`、`BoardTasks_Add/SetDone` 返回 **-5**（`g_db_rc` 记错），
  保存前会先尝试重载恢复；恢复成功才放行。**不会用默认数据覆盖原文件**。
- 聊天：`BoardChat_Load` 出错返回负值（UI 显示"读取会话失败 · 卡不可用"）；
  `BoardChat_Append` 读旧历史返回 `CORRUPT`/`IOERR` 时直接返回 **-5**，绝不拿新消息重建截断历史。
- `g_db_inj_io=1` 可强制所有读路径返回 `IOERR`；`g_db_inj_io_mask` 可按
  `bit0=正式 / bit1=TMP / bit2=BAK` 独立注入混合故障。
- 恢复时任何探测为 `IOERR` 的候选文件都原样保留，不删除、不改名、不提升；
  `best==1` 且 BAK 状态未知时直接返回 `IOERR`，封锁写入。

## 4. 验收

### 4.1 宿主闸门

`bash host_check/ci_check_host.sh` → `--selftest` OK（`phone_shell selftest: OK`）+
三套 UI 脚本 13 张 raw565 两遍一致；`python3 tools/check_lang_keys.py` 缺键失败、
未引用条目仅提示（已接入 CI `host-check` job）。

### 4.2 板端数据验收（`python3 tools/user_data_check.py`，全 PASS）

| 组 | 用例 | 实测结果 |
|---|---|---|
| ①~④ | 写入联系人/任务/勾选/聊天 → 丢缓存重载 → `probe-rs reset` 后重载 | 基线 4/3；重载 `[5,4,1,1,33,1,1,0]`；重启后 7 项全保持；`g_fault=0 g_shell_rc=0` |
| ⑤ | mode9 清理并复核 | 恢复 4/3；测试数据全消失；`loads/saves` 增长 |
| ⑥ | 事务阶段断电注入 stage=1（TMP 写完未动旧）/2（旧已转 BAK，待改名）/3（已替换未删 BAK） | 三次均：注入命中、写返回失败；复位后新任务恢复存在、不封锁；stage1/2 `g_db_recover=1` 由 TMP 提升，stage3 正式已是新版本直接选用；清理恢复 4/3 |
| ⑦ | 半截 `TASKS.TXT.TMP` + 重载 | 坏 TMP 被忽略并清理，正式待办 3 条不变，不封锁 |
| ⑧ | 正式缺失 + 坏 TMP + 有效 BAK + 重载 | 从 BAK 回滚恢复 3 条，坏 TMP/BAK 均清理，不封锁 |
| ⑨ | 写坏聊天文件 + Load/Append/再 Load | 均返回 -5，坏文件未被新内容重建覆盖 |
| ⑩ | `g_db_inj_io=1` 读错 + 重载 + 尝试保存/追加 | 显示默认 4/3 且封锁=1；保存/追加均 -5；撤销注入后恢复基线 4/3，无非法数据 |

- ⑪ `tools/bak_ioerr_check.py`：制造“正式有效 + TMP 有效 + BAK IOERR”现场，
  要求恢复返回 IOERR 且三个候选文件均不被删除/改名；撤销注入后 TMP 正常提升。
  板上 PASS。

> ⚠ 测试方法边界：没有可控电源开关时，stage=1/2/3 是**事务状态级的崩溃点注入**
> （写代码路径在检查点直接退出，留下与断电相同的卡上文件组合），再配合 `probe-rs reset`
> 冷重启验证恢复逻辑；不是物理切断整板电源。若要测物理断电需额外硬件（USB 开关/继电器）。

- 当前固件：bin `40860186…` / elf `ed6edf7c…`，FLASH **1,730,968 B（82.54%）**；
  DTCM 静态 44,712 B、heap0 37,200 B；SRAM2 104,760 B（79.93%）。

## 5. 已知边界 / 后续

- UI 写操作已改为 **Storage Service 异步提交**：内存立即生效，FatFs 事务由
  `user_store_poll()` 每拍推进一个阶段；同步 API 保留给测试/钩子使用。
  实测 UI 回调最大 2.77 ms，单阶段常规 10~15 ms；500 事务压力下 P50 1~2 ms /
  P95 16~20 ms / P99 40~50 ms（长尾主要是 f_sync），详见 `docs/STORAGE_SERVICE.md`。
- R9（2026-12-19）：聊天/联系人/待办统一读取同路径队列最高代数快照；事务失败
  释放队首后缓存失效仍优先读快照，不再落回旧盘；所有 12 阶段均支持执行前/执行后
  故障注入；事务带 job_id 与终态查询（保存中/已保存/保存失败）。
- 无任务删除/聊天清空 UI；最多 8 联系人 / 5 待办；聊天保留尾部约 1.5 KB。
- heap0 余量仅 336 B：后续新静态缓冲须放 SRAM2/SRAM3 或 `GY_malloc1`（heap1），
  预算闸门（`docs/SIZE_BUDGET.md`）会直接拦住超线。
- 所有恢复/封锁行为依赖上电后首次惰性加载或保存前重试；若卡持续 I/O 异常，UI 会提示保存失败 rc=-5。
