# 存储异常与掉电恢复（P1-B，2026-12-18）

两条持久化链路：**W25Q128 图库索引**（外部 QSPI，XIP 只读）与 **TF 卡 FatFs**（笔记 / 图片 / 音乐）。
验收脚本：`python tools/storage_recovery_check.py`（4 组用例、全整数判据，板上实跑 rc=0）。

## 1. 图库索引加固（`src/img_store.c` / `img_store.h`）

### 1.1 问题

索引每条 16 B，布局 `magic(2) | flags(2) | off(4) | len(4) | w(2) | h(2)`，原来是
「写数据块 → 最后写 16 B 索引」。旧判据只有 `magic == 0x4947 && flags & 1`：

- 掉电/电源塌陷只写进去前几个字节 ⇒ 出现 **magic/flags 已落、off/len/w/h 还是垃圾**的"半条"；
- 位翻转也可能把字段改出越界偏移/长度/不可能的宽高。
- 旧代码会把这种条目当有效：相册按垃圾地址读 XIP（花屏/越界）、分配器把垃圾当已占用
  （"图库莫名没空间"或分配重叠覆盖别的图）。

### 1.2 修法

- 新增 `img_entry_ok()`：所有有效性判断统一走它（计数、查询、去重、占用统计、空洞分配、
  槽位选择、下一张查找）。
  结构约束：
  - `magic == IMG_MAGIC` 且 `flags & IMG_FLAG_VALID`；
  - `flags & IMG_FLAG_CRC`（bit1）时，bits2..15 必须等于 **14 位 CRC**
    （CRC-16/CCITT-FALSE 取低 14 位，覆盖除 flags 两字节外的 14 字节）；
  - `off` 按 4 KB 对齐、`off < IMG_DATA_SIZE`、`len ∈ (0, IMG_DATA_SIZE - off]`；
  - `w,h > 0` 且 `(uint64_t)w*h*2 == len`（64 位算，防 16 位宽高乘积溢出）。
- 新写入条目一律带 CRC（`img_entry_encode()`，BMP 与 JPEG 两条收尾路径共用）。
- **向后兼容**：旧固件写的条目 `flags == 0x0001`（无 CRC 位）只过结构校验、仍被认作有效；
  不需要重新灌图、不升索引版本。
- 坏条目按空槽处理：不计张数、不参与分配/去重，下一次导入直接复用槽位（数据区覆盖）。

### 1.3 顺带修掉的真实缺陷：`pick_new_note()`

`BoardNote_Save()` 新建笔记时用 `f_stat()` 找空号，原实现 `if (f_stat(...) != FR_OK) return 0;`
把 **任何** 错误（含 `FR_DISK_ERR`）都当成"文件不存在"。实测注入一次盘读失败时，
笔记保存竟然返回 0，并且 `FA_CREATE_ALWAYS` 静默覆盖了已有 `noteNN.txt`。
现改为：只有 `FR_NO_FILE` 才算空号；其他 `FRESULT` 记入 `g_note_fs_rc` 并返回错误
（`g_note_rc = -9`，模式 6 外层为 `-109`）。

## 2. TF / FatFs

- 新增故障注入 `g_fs_io_fail`（`fatfs_port.c/.h`）：`>0` 时接下来 N 次 `disk_read/disk_write`
  直接返回 `RES_ERROR`，每命中一次减 1 并累加 `g_fs_io_fail_hits`；0 = 正常（常态）。
- 注入一次失败时：`f_mount` 返回 `FR_DISK_ERR`（`g_fs_state=1`）、上层给出明确失败码、不触发
  HardFault；注入清零后自检/笔记保存均自愈（缓存挂载路径不需要重新烧板/复位）。
- 卡上残留**半截文件**（蓝牙传输/文件写入被断电打断）：
  - 重启后 FatFs 正常挂载、既有文件可读、自检读写删失配 0；
  - 半截 BMP 触发导入会干净失败（`rc=12 RC_READ_ROW`），**不写索引、不留半条条目**、`g_fault=0`；
  - 半截文件可正常删除。
  - 说明：不自动删除卡上的半截文件（避免误删用户数据）；文件管理器/相册扫描可见并可删。

## 3. 掉电中断图库导入

`img_store` 的 BMP/JPEG 导入是分片状态机，索引在**最后一个切片**才写：

- 导入 [`320×320 JPEG`（每轮随机内容、50 个扇区全部真实擦写）触发后约 `0.5 s` 发 `probe-rs reset`（NRST，最接近掉电的可用手段）。
  ⚠ 不能先用 SWD 轮询"切片数 ≥N"再复位：每次 `probe-rs read` 约 0.3 s，分片后切片更密，读到第二次时导入已经完成（实测会误判成"掉电后还有有效条目"）。且清空图库只擦索引、不擦数据区，测试图必须每轮换内容，否则"内容相同跳过擦写"会把 3 s 的导入缩成 1.7 s；
- 重启后 `g_shell_rc=0`、`g_fault=0`、`g_img_busy=g_img_state=0`、索引有效条目 0（无半条）；
- 再次完整导入同一张图：`rc=0`、`slot=0`、`count=1`、`out_bytes=204,800`、`g_img_used=204,800`，
  索引条目 `len=204800, 320×320` 且 CRC 校验通过。

## 4. 验收脚本与实测结果

```bash
python tools/storage_recovery_check.py
```

| 用例 | 判据 | 结果 |
|---|---|---|
| ① 索引坏条目 + 旧格式兼容 | 撕裂条目（flags=0x0001、字段垃圾）与 CRC 错条目均被拒；垃圾条目不占张数，新图复用槽 0；新条目 flags=0x0CCB 带 CRC 且与主机独立 `crc14` 一致；旧格式合法条目仍被认（占槽 0 时新图落槽 1，count=2） | PASS（13/13） |
| ② 导入中途掉电 | 复位后无半条有效条目、状态机归零、g_fault=0；重导同一 JPEG 成功且条目正确 | PASS（9/9，P1-C 分片后回归） |
| ③ 卡上半截文件 | 重启后自检 mount/write/read/unlink 全过 mis=0；半截 BMP 导入 rc=12 且不写索引；可删除 | PASS（8/8） |
| ④ FatFs I/O 异常注入 | 注入 1 次：挂载明确失败（mount_rc=1）、命中 1 次、无故障；清零后自检自愈；缓存挂载路径笔记保存返回负码（-109），异常消失后保存/读回 `g_note_rc=0、cmp=0` | PASS（9/9） |

回归：`tools/img_slice_check.py` PASS（`rc=0`、14 拍、切片上限 57 ms、去重 rc=17，
新索引 flags=57423=0xE04F 仍满足 `flags & 1` 的既有脚本判据）。

## 5. 故障注入接口（均只在被写非 0 时生效，常态零行为）

| 变量 | 作用 |
|---|---|
| `g_img_inj_kind` / `g_img_inj_slot` / `g_img_inj_rc` | 空闲拍向索引槽写一条构造坏条目：`1`=撕裂字段（旧 flags）、`2`=结构合法但 CRC 错、`3`=旧格式合法条目（兼容用例）；结果 `g_img_inj_rc`（0 成功 / 2 忙 / 3 参数错 / 其他 QSPI 码） |
| `g_fs_io_fail` / `g_fs_io_fail_hits` | 让接下来 N 次 `disk_read/disk_write` 返 `RES_ERROR`，用于验证错误码与自愈 |

## 6. 局限与后续

- `probe-rs reset` 走 NRST，能打断导入/QSPI 写，但不是真正断电（外设/卡供电不消失）；
  真掉电下 W25Q 扇区编程被截断的情形已用注入条目覆盖，整卡掉电挂载由 FatFs 自身恢复。
- 索引 CRC 为 14 位（16 B 条目塞不下整 16 位），用于拦"半条/随机位翻转"已足够；
  若以后扩条目格式可升到 CRC16。
- `g_fs_io_fail` 只注入 `disk_read/write`；SD 初始化失败路径（无卡/坏卡）由既有
  `fatfs_ensure_mounted()` 在 `fs_type==0` 时每次重试覆盖。
