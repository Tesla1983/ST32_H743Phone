# 本机用户数据持久化（P1-D + P0 加固 + R9-06 v3 双槽，2026-12-19）

把过去只存在于本次运行的三个应用改成 **真读写 TF 卡**，并按 P0 评审把
**掉电事务安全、读取错误防覆盖、可注入恢复测试**补齐：

| 应用 | 过去 | 现在 |
|---|---|---|
| 待办（`apps/tasks.c`） | 5 条写死示例任务；勾选/添加仅内存 | 任务文本 / 勾选 / 新增存 `/YMGUI/DATA/TASKS.TXT`（最多 5 条） |
| 通讯录（`apps/contacts.c`） | 4 个写死示例联系人、只读 | 最多 8 条，可新增 / 编辑 / 删除 / 翻页 / 搜索；存 `/YMGUI/DATA/CONTACTS.TXT` |
| 聊天（原「短信」，`apps/messages.c`） | 一条编辑器 +「已模拟发送」，草稿退出即丢 | 「聊天」按会话对象存 `/YMGUI/DATA/CHAT_<号码>.TXT`，只读回看历史；发送即追加事务写；状态如实写「已保存到本机会话 · 不联网发送」 |

> 本板没有蜂窝/短信/网络消息通道；聊天仍是"本机会话记录"。`phone_lang.c` 应用标题
> 「短信」→「聊天 / Chat」，并对 WiFi/蓝牙/已连接/已开启/已关闭/等待同步补了英文译文。

## 1. 文件格式（v3 双槽，`src/user_store.c` / `user_store.h`）

目录 `/YMGUI/DATA/`（`img_scan_mkdir` 先建 `/YMGUI`）。逻辑路径 → 两个物理槽：

```
CONTACTS.TXT      实际数据槽 CONTACTS.TXT.D0 / CONTACTS.TXT.D1
TASKS.TXT         实际数据槽 TASKS.TXT.D0 / TASKS.TXT.D1
CHAT_<号码>.TXT    实际数据槽 CHAT_<号码>.TXT.D0 / .D1
```

每个槽保存一条记录（v3；v2 同构、`v1` 旧格式仅 legacy 回退可读）：

```
<NAME>,3,<gen>,<CRC32 8hex>,<len>\n + 正文（每行 "姓名\t号码\n" / "0|1\t任务\n" / "me\t消息\n"）
```

- `gen` 每次成功写入 +1；新记录固定写入槽 `gen & 1`（偶数→`.D0`，奇数→`.D1`），
  另一槽保留上一有效版本。
- 读取时两槽都校验（头/长度/CRC32），选 **gen 最高且有效** 的槽；
  任一槽 I/O 异常 → 整体返回 `IOERR`（不忽略未知状态、不删除文件）。
- `CRC32` 覆盖正文，长度为正文字节数；写入前把 `\t/\r/\n` 替换为空格防注入。
- 聊天仅保留最新约 1.5 KB 的整行（超出丢最旧行）。
- legacy v1/v2 文件（`CONTACTS.TXT` 等本体）仅在两槽都不存在或无有效内容时回退读取；
  下一次写入自动写 v3 双槽（升级）；旧 `.TMP`/`.BAK` 只在 legacy 回退路径的
  `us_recover()` 中处理，正常 v3 事务不再产生它们。
- 缓存与 2×2 KB 缓冲放 SRAM2 `.bss_sram2`（不挤 DTCM heap0；当前 heap0 37,200 B，
  距 36,864 B 门槛 **336 B**）。
- 分层：UI 只调 `phone_shell_board.h` 的 `BoardContacts_* / BoardTasks_* / BoardChat_*`；
  宿主构建由 `host_check/host_board_stub.c` 提供同默认值内存桩。

## 2. 事务写与故障恢复（v3）

Async Storage Service 每拍推进一阶段，与同步 `us_write_tx` 共用同一套槽语义：

```
阶段0  选择目标槽 (gen & 1)、算 CRC/头、mount/mkdir
阶段1  f_open(target, FA_CREATE_ALWAYS|FA_WRITE) + 写头
阶段2  写正文
阶段3  f_sync
阶段4  f_close
阶段5  回读校验目标槽（头/代数/长度/CRC）→ 提交（更新 gen/计数/完成状态）
```

- **普通事务不再 rename/unlink/stat**：只写一个槽（6 阶段，原 v2 为 12 阶段）。
- 运行期事务失败（写错/注入/校验失败）：删除本次目标槽，上一有效槽不受影响；
  Async 同时失效内存缓存并释放队首，后续任务继续执行。
- 真实断电/复位发生在写槽中途：目标槽留下半截或 CRC/长度非法记录，下次加载自动忽略，
  选用另一槽的有效旧版本；不封锁、不丢旧数据。
- 两槽都无效且无 IOERR：返回 `CORRUPT`（显示默认并封锁写入），或回退 legacy v1/v2。
- 旧版 `.TMP`/`.BAK` 的 `us_recover()` 流程仍保留，仅当 v3 双槽无有效内容时作为 legacy
  回退路径执行；legacy 迁移测试（mode 39）PASS。
- 注入点：
  - 同步 `g_db_inj_stage`：1=只写头（半截槽）；2=完整落盘未校验；3=校验后统计前；
  - Async `g_db_svc_inject_stage`：阶段执行前失败（0..5）；
  - Async `g_db_svc_inject_after_stage`：阶段成功后失败（0..4）。
  - `g_db_recover` 只统计 legacy 回退路径的恢复提升；v3 双槽选择不修改文件。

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
- `g_db_inj_io=1` 可强制所有读路径返回 `IOERR`；`g_db_inj_io_mask` 按
  `bit0=槽D0/legacy正式 / bit1=槽D1/legacy TMP / bit2=legacy BAK` 独立注入故障。
- v3 读取时任一槽为 `IOERR` → 整体返回 `IOERR`（不忽略未知状态、不删除任何槽文件），
  并封锁写入；legacy 回退路径遇 IOERR 候选同样原样保留、不删不改名不提升。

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
| ⑥ | v3 阶段注入 stage=1（只写头半截槽）/2（完整落盘未校验）/3（校验后统计前）→ 复位 | 三次注入命中、写返回失败；stage1 半截槽被忽略、旧有效槽保持且不封锁；stage2/3 有效新槽被选用、不封锁；清理均恢复基线 |
| ⑦ | 写入“下一代数目标槽”损坏文件 + 重载 | 旧有效槽保持不变、不封锁、gen 不变；坏槽被加载忽略（后续写入覆盖） |
| ⑧ | 高代槽损坏 → 回退另一有效低代槽（专用会话） | 两代写入成功，破坏最高代槽后加载回退低代内容、不封锁 |
| ⑪ | legacy v2 文件读取 → 追加升级 v3 槽（mode 39） | v2 记录直接可读；追加后新写 `.D0` 槽且读取含旧+新内容 |
| ⑨ | 写坏聊天文件 + Load/Append/再 Load | 均返回 -5，坏文件未被新内容重建覆盖 |
| ⑩ | `g_db_inj_io=1` 读错 + 重载 + 尝试保存/追加 | 显示默认 4/3 且封锁=1；保存/追加均 -5；撤销注入后恢复基线 4/3，无非法数据 |

- `tools/bak_ioerr_check.py`：两槽均有效后对 D0 注入 IOERR，要求加载返回 IOERR、
  两槽文件均不删不改、缓存封锁；撤销后恢复有效最高槽。板上 PASS。

> ⚠ 测试方法边界：没有可控电源开关时，stage=1/2/3 是**事务状态级的崩溃点注入**
> （写代码路径在检查点直接退出，留下与断电相同的卡上文件组合），再配合 `probe-rs reset`
> 冷重启验证恢复逻辑；不是物理切断整板电源。若要测物理断电需额外硬件（USB 开关/继电器）。

- 当前固件：bin `74bda2b9…` / elf `d6ab5fe4…`，FLASH **1,731,160 B（82.55%）**；
  DTCM 静态 44,712 B、heap0 37,200 B；SRAM2 104,504 B（79.73%）。

## 5. 已知边界 / 后续

- UI 写操作已改为 **Storage Service 异步提交**：内存立即生效，FatFs 事务由
  `user_store_poll()` 每拍推进一个阶段；同步 API 保留给测试/钩子使用。
  R9-06 v3 双槽后 500 事务压力：耗时 55.1 s（9.08 事务/s）、零失败，
  P50 1~2 ms / P95 8~12 ms / P99 16~20 ms（仅 6 阶段，无 rename/unlink），
  详见 `docs/STORAGE_SERVICE.md` §9。
- R9-06（2026-12-19）：v3 双槽格式（`.D0`/`.D1`，gen 奇偶映射）；普通事务 6 阶段、
  不再 rename/unlink；失败删除目标槽、断电自动回退另一有效槽；legacy v1/v2 可读并升级。
- R9（2026-12-19）：聊天/联系人/待办统一读取同路径队列最高代数快照；事务失败
  释放队首后缓存失效仍优先读快照，不再落回旧盘；事务带 job_id 与终态查询
  （保存中/已保存/保存失败）。
- 无任务删除/聊天清空 UI；最多 8 联系人 / 5 待办；聊天保留尾部约 1.5 KB。
- heap0 余量仅 336 B：后续新静态缓冲须放 SRAM2/SRAM3 或 `GY_malloc1`（heap1），
  预算闸门（`docs/SIZE_BUDGET.md`）会直接拦住超线。
- 所有恢复/封锁行为依赖上电后首次惰性加载或保存前重试；若卡持续 I/O 异常，UI 会提示保存失败 rc=-5。
