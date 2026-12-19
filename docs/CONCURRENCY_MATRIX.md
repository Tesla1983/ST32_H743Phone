# 全系统并发验收矩阵（P0，2026-12-18）

对应第三轮评审的"四重并发验收"补齐项。下列用例均在当时的固件
（bin `525ac2e5…` / FLASH 1,714,376 B）上板实测，硬件为 STM32H743VIT6 小板 +
W25Q128 XIP + TF 卡 + ES8311 + 经典 ESP32-D0WD-V3（WiFi/SPI 上行，ESP-IDF v6.1；
不是 ESP32-S3，实际 STA MAC `C0:49:EF:B4:3F:BC`）。
其后固件变更与回归结论见 §4。

## 1. 测试矩阵与结果

| # | 场景 | 脚本 | 结果 | 关键实测数据 |
|---|---|---|---|---|
| 1 | 音乐播放 + JPEG 导入 + 触摸 | `tools/loop_concurrency_check.py --jpg --w 284 --h 230 --no-bt` | **PASS** | JPEG 284×230 → 84~85 切片、输出 130,640 B、像素字节正确；切片 max **49 ms**；`g_ao_under_dma=0 / g_ao_underrun=0 / g_wav_underrun=0`；触摸 `home_index 0→1`；`g_fault=0` |
| 2 | 音乐播放 + 蓝牙收文件 + JPEG 导入 + 触摸（四重） | `tools/loop_concurrency_check.py --jpg --w 284 --h 230` | **PASS** | JPEG 切片 max **51~52 ms**；蓝牙 done+1、bytes **102,198/102,198**、`imp_final=0`、图库最终 +2；全程音频欠载 **0**；触摸 0→1；`g_fault=0`；BT 服务 max 14 ms、IMG 52 ms、WAV 43 ms（>2 ms 计数仅作证据） |
| 3 | 录音 + 蓝牙收文件（同时写 TF 卡） | `tools/rec_bt_concurrency.py` | **PASS** | 录音保持到 BT 结束；`g_rec_rc=0`、bytes=2,605,056、`g_rec_fsize=44+bytes`、`g_rec_werr=0`、`hdr_ok=1`、`g_cap_lost=0 / g_cap_ovr=0`；单次写卡 max 19 ms；BT 102,198/102,198、`imp_final=0`、图库 +1 |
| 4 | 蓝牙传输中 SPI 失联 → UART8 回退 → 恢复 | `tools/bt_failover_check.py` | **PASS** | 传输到 14,336 B 时注入 `g_spi_sim_dead=1`：`degrade+1`、传输耗时 3.2 s、会话 done+1 / rc=0 / bytes **36,918/36,918** / `imp_final=0`、图库 +1；撤销注入后 `recover+1`、`healthy=1` |
| 5 | 用户数据保存 + 音乐播放 | `tools/storage_audio_concurrency.py` | **PASS** | 音乐中执行联系人/待办/聊天事务写 + mode5 重载 + 清理：落盘 `saves+5`、数据一致；音频欠载增量全部 **0**；播放全程保持；`g_fault=0` |
| 6 | 音乐播放 + 蓝牙收文件（无图库导入） | 由用例 2 覆盖（同窗口内 BT 与音乐/触摸/JPEG 同时运行） | 通过（嵌入 2） | 用例 2 中 BT 服务 max 14 ms、SPI max 2 ms，音频欠载 0；未再单独跑不带图片导入的重复组合 |

硬判据汇总：`g_ao_under_dma`、`g_ao_underrun`、`g_wav_underrun`、
`g_cap_lost`、`g_cap_ovr` 增量均为 0；`g_bt_done` 增加、`g_bt_rc==0`、
`g_bt_bytes==期望`、`g_bt_imp_final==0`；文件最终大小/头校验/图库计数正确；
`g_fault==0`、`g_shell_rc==0`。

## 2. 观察项（WARN，不掩盖）

1. **`g_bt_crc_bad` 增量不为 0**：四重并发 +13（另几轮 +5~+9），单跑同样 128×96/224×152
   也会 +3，说明这是当前 SPI 链路的既有重传特性（块 CRC 失败后按序重取，`g_bt_retx` 兜底），
   并非并发引入；最终字节数、导入结果均正确。因此本矩阵将其作为 **WARN 证据** 记录，
   硬判据取最终完整性。若要求零坏块，需要后续 P2 调 SPI 时钟/CS gap 或协议增强。
2. **导入期间 UI 帧间隔**：JPEG/蓝牙导入窗口内 `g_tick_ms_max` 59~82 ms、
   `g_tick_ms_over20` 30~50 拍（主因仍是 QSPI 扇区擦除 47~49 ms 与整拍调度），
   音频不受影响。此项是体验优化（P2 QSPI 预擦除/擦除挂起），不是本轮功能失败。
   2026-12-18 已上板证明 75h 挂起可行但**不能无损降卡顿**（Resume 仍需 42~43 ms），
   量化权衡与结论见 `docs/QSPI_ERASE_SUSPEND_PLAN.md`；本轮只落地零风险的
   "页编程可达则不擦除"判据，见 §4。
3. **蓝牙服务单拍耗时**：四重并发时 `BT` 服务 max 14~22 ms（含 FAT 写入/分片），
   `WAV` max 43 ms（补两块策略）；均未造成音频欠载。
4. 录音并发测试会新增录音文件（`REC_xxxx.WAV`），测试后不自动删除（验收脚本保持只读清理范围）；
   需要保持卡整洁时手动清理或由回收脚本处理。

## 3. 复现

```bash
# 先确认链路健康（ESP32 在线、协议 v1.3）
python tools/link_health_check.py --no-failover

# 1) 音乐 + JPEG + 触摸
python tools/loop_concurrency_check.py --jpg --w 284 --h 230 --no-bt
# 2) 四重并发（音乐 + JPEG + 蓝牙 + 触摸）
python tools/loop_concurrency_check.py --jpg --w 284 --h 230
# 3) 录音 + 蓝牙同时写卡
python tools/rec_bt_concurrency.py
# 4) 蓝牙传输中 SPI 失联回退
python tools/bt_failover_check.py
# 5) 用户数据保存 + 音乐
python tools/storage_audio_concurrency.py
```

> 注：SWD 读数（`bench.rd/wr` 单次约 0.4 s）会拉长脚本墙钟，并出现在 `g_perf_*` 的
> `calls` 中；判据看设备端诊断量增量，不看脚本墙钟。
>
> 新增/调整的工具：`tools/loop_concurrency_check.py --jpg`（+ `g_bt_crc_bad` 增量证据）、
> `tools/rec_bt_concurrency.py`、`tools/bt_failover_check.py`、`tools/storage_audio_concurrency.py`。

## 4. 后续固件变更的回归（2026-12-18，bin `c0a11d89…` / FLASH 1,715,368 B）

P2 探测钩子与"页编程可达则不擦除"判据合入后，对受影响的热路径重跑：

| 用例 | 结果 |
|---|---|
| `tools/qspi_suspend_probe.py --repeat 2` | PASS：SR1.BUSY=0 / SR2.SUS=1 / XIP 0 失配 / Resume 擦除完成 / `g_fault=0` |
| `tools/img_slice_check.py` | PASS：192×128 BMP，26 切片、`slice_ms_max=50 ms`、`tick_max=52 ms`、像素失配 0、重复导入 rc=17 |
| `tools/jpeg_check.py` | PASS：240×180 与 284×230 解码误差与改前一致（平坦区平均 2.72/2.73、超差 0），640×480 拒收 rc=7 |
| `tools/loop_concurrency_check.py --jpg --w 284 --h 230 --no-bt` | PASS（0 失败）：JPEG 85 切片 / 130,640 B、音频三类欠载 0、触摸 0→1、`g_fault=0`；`tick_max=59 ms`、`over20=28`、`img_slice_ms_max=50 ms` |
| `ci/check_size_budget.py stm32` | PASS：FLASH 81.80%、heap0 37,576 B（门槛 36,864） |
| `ci/check_firmware_hash.py` / `host_check/ci_check_host.sh` | PASS 2/2；13/13 raw565 两遍逐字节一致 |

**结论**：精确化擦除判据对现有图库导入没有行为变化（`g_qspi_wr_noerase_cnt=0`，
因待写扇区都含旧数据、确实需要擦除），诊断量 `g_qspi_wr_ms_erase_max=47 ms` /
`prog_max=7 ms` 与 P1-C 基线一致；导入窗口 WARN 2 的口径不变，治理取舍见
`docs/QSPI_ERASE_SUSPEND_PLAN.md`。

## 5. R6 状态保护整改后的最终回归（bin `1bca5116…` / FLASH 1,717,040 B）

| 用例 | 结果 |
|---|---|
| 固件侧忙时延迟消费 | PASS：`g_img_busy=1` 期间 `cnt_delta=0`、`defer_delta=87`、请求保留；清 busy 后 `cnt_delta=1`、请求归零、rc=0 |
| `qspi_suspend_probe.py --repeat 1`（最终固件） | PASS：pattern_ok=1、SR2.SUS=1、resume_seen=1、最终 BUSY/SUS=0、XIP 2µs 零失配、整扇全 FF |
| `qspi_suspend_probe.py --inject-fault` | PASS：模拟挂起后 enter_mmap 失败仍 Resume 并收敛状态，保留 rc=16（整改期间共 3 次） |
| `qspi_write_mode_check.py` | PASS：noerase_delta=1、erase_delta=3、bad=0、fault=0 |
| `img_slice_check.py` | PASS：16 切片、slice_ms_max=52 ms、tick_max=54 ms、像素失配 0、重复导入 rc=17 |
| `jpeg_check.py` | PASS：240×180/284×230 误差 3.51/3.61，平坦区超差 0；640×480 拒收 rc=7 |
| `loop_concurrency_check.py --jpg --w 284 --h 230 --no-bt` | PASS（0 失败）：85 切片、音频三类欠载 0、触摸 0→1、fault/shell_rc=0；tick_max=54 ms、over20=36（仍为 P2 WARN） |
| `verify_board_image.py` | PASS：机内 1,717,040 B 与本地 bin 全量一致 |
| 尺寸 / 哈希 / 宿主 / 语言键 | PASS：FLASH 81.87%、heap0 37,520 B；哈希 2/2；宿主 13/13；语言键无缺失 |

## 6. Storage Service 后的最终回归（bin `17eefb7a…` / FLASH 1,722,696 B）

| 用例 | 结果 |
|---|---|
| `tools/storage_service_check.py` | PASS ×2：UI 提交回调 2.77 ms、服务单阶段 10.2~12.1 ms、三个事务完成且零失败、冷复位后联系人/待办/会话均恢复 |
| `tools/user_data_check.py` | PASS：正常写、stage=1/2/3 事务注入、BAK 回滚、坏 TMP、坏聊天、I/O 错误防覆盖全部保持 |
| `host_check/ci_check_host.sh` | PASS：13/13 raw565 两遍逐字节一致 |
| 尺寸预算 | PASS：FLASH 82.14%、heap0 37,376 B、SRAM2 103,800 B |

Storage Service 只改用户数据写路径；图库/BT/音频并发结论沿用 §5，
写入事务阶段从 UI 回调移入主循环后，回调最大耗时从 43.97 ms 降至 2.77 ms。

## 7. R7 可靠性收口回归（bin `4bd1d08e…` / FLASH 1,724,024 B）

| 用例 | 结果 |
|---|---|
| `bak_ioerr_check.py` | PASS：BAK IOERR 时正式/TMP 均保留、无恢复提升；撤销注入后 TMP 正常提升 |
| `qspi_suspend_probe.py` 正常 / 挂起后 mmap 失败 / 退出 mmap 失败 | PASS |
| `qspi_suspend_probe.py --inject-hard / --inject-timeout` | PASS：rc=39、故障锁存、状态未知、受控复位 |
| `loop_concurrency_check.py --jpg --bt-w 160 --bt-h 120` | PASS：JPEG + BT + 音乐 + 触摸，图库 +2、音频三类欠载 0、touch 0→1、fault/shell_rc=0；crc_bad+4 由重传兜住 |
| `rec_bt_concurrency.py --bt-w 225 --bt-h 153` | PASS：录音无写错、采集无丢失/溢出；BT 字节正确、图库 +1；crc_bad+4 由重传兜住 |
| 栈水位 | QSPI 探测后最低剩余 27,920 B、溢出 0 |
| 分时 A/B | W=0/2/8/12 均完成擦除；窗口最大 1.9~42.5 / 2.0 / 8.0 / 12.0 ms；主写路径不变 |

说明：完整 BT 与录音并发均未做到 `g_bt_crc_bad` 零坏块，但文件字节、图像导入、
音频和采集全部正确；坏块由协议重传恢复，仍是独立 WARN。

### 7.1 图库测试状态隔离（2026-12-19，bin `8a1a6aab…`）

根因：受控复位不清 W25Q128 的擦除挂起状态（SUS=1），后续清索引扇区命令
被芯片忽略，返回成功但索引仍保留旧条目，导致测试槽位累积和内容失配。
修复：`qspi_port_init()` 启动时恢复遗留 SUS；清库擦除后回读首 16 B 校验
并恢复 XIP、归零 `g_img_used/g_img_count`。

干净重跑：

| 用例 | 结果 |
|---|---|
| `qspi_boot_sus_cnt/rc` | 复位后 1 / 0（成功恢复遗留挂起） |
| `img_slice_check.py` | PASS：26 切片、52 ms、像素失配 0、去重 rc=17 |
| `jpeg_check.py` | PASS：240×180/284×230 误差 3.51/3.61，640×480 rc=7 |

## 8. R8 Storage Service / QSPI 专项回归（bin `b31ef380…` / 1,726,104 B）

| 用例 | 结果 |
|---|---|
| `storage_service_edge_check.py` | PASS：队列满四项回滚；stage5 失败后 done+2/fail+1/dropped+1，后续任务落盘；同会话连续 3 条冷复位后全在 |
| `storage_service_check.py` | PASS：Async 回调 2.74~2.88 ms；单阶段常见 10~15 ms，介质抖动出现过 20~57 ms（WARN，硬闸门 <100 ms）；三事务零失败、冷复位保持 |
| `bak_ioerr_check.py` / `user_data_check.py` | PASS：BAK IOERR 保留现场、事务 stage1/2/3、BAK 回滚、坏文件/IO 封锁全部保持 |
| QSPI 全部注入 | PASS：正常、挂起后 mmap 失败、退出映射失败、Resume+状态失败、BUSY 不清、最终 mmap 失败；最终失败 rc=38 latch=1、最终 SUS/BUSY=0、锁存后 `g_mark_refr` 2200→2200 停止渲染 |
| 探测稳定性 | 改为有界等待 BUSY=1 后发 75h；正常探测 `--repeat 2` PASS，消除偶发 rc=12 |
| 清库 / 图像 | `img_slice_check` PASS（26/52ms/失配0/去重17）；`jpeg_check` PASS |
| 完整蓝牙并发 / 录音并发 | 蓝牙四重并发 PASS（音频三类欠载0、图库+2、57,654 B 正确）；录音+BT PASS（BT 104,774 B 正确、录音无错/采集无丢失）|
| 尺寸 / 哈希 / 宿主 13/13 / 语言键 / 镜像 | PASS：FLASH 82.31%、heap0 37,288 B；板上 1,726,104 B 全量一致 |

说明：`g_bt_crc_bad` 仍有 +4~+5（重传兜住，WARN）；其余项无失败。

## 9. R9 跨路径一致性 / QSPI 故障闭环回归（bin `40860186…` / 1,730,968 B）

| 用例 | 结果 |
|---|---|
| `r9_storage_consistency_check.py` | PASS：队列满聊天 -6；联系人连续三次修改首笔失败→读队列快照(基线+1, R9快照3/13911110003)→后续完成→冷复位保持→清理回基线；待办连续两次首笔失败→快照(基线+1, R9待办 done=1)→落盘→冷复位；before 0..11 / after 0..10 共 23 注入全部回滚正确、job=-4、队列不堵 |
| `r9_qspi_isolation_check.py` | PASS：启动 verify=0；`--inject-final-mmap` rc=38 latch=1 reason=0x26、渲染 873→873 停止、复位恢复；清库映射注入 latch=1 reason=0x12、`g_img_rc=10`、`g_img_qspi_rc!=0`、渲染 1592→1592 停止、复位恢复 |
| `qspi_suspend_probe.py` | PASS：正常探测（rc=0, erase_ff=1, xip_bad=0, resume 43ms）；挂起后异常出口（rc=16 保留原错、BUSY/SUS 收敛）；退出映射失败（rc=18） |
| `storage_service_stress_check.py --count 500` | PASS：500 事务 / 120.2s / 零失败（4.16/s）；P50 1~2ms、P95 16~20ms、P99 40~50ms、max 63.9ms；>16ms 6.98%、>50ms 0.37%、>120ms 0；长尾主因 stage3 f_sync（295/500 >16ms）、删BAK(72)、改名(25)；队列最深 4、最老等待 973ms；压力后/冷复位数据一致并清理回基线 |
| `storage_service_edge_check.py` / `storage_service_check.py` | PASS：R8 队列满回滚、stage5 失败后 done+2、连续 3 条消息冷复位；三事务回调 2.825ms、单阶段 max 12.17ms、零失败、冷复位保持 |
| `user_data_check.py` | PASS：正常读写 + stage1/2/3 + BAK 回滚 + 坏文件/IO 错误封锁，收尾 fault=0 |
| `bak_ioerr_check.py` | PASS：IOERR 期间不恢复/删除，撤销后 TMP 正常提升、恢复计数增加 |
| `img_slice_check.py` / `jpeg_check.py` | PASS：BMP 内容一致/主循环渲染推进/去重 rc=17；JPEG 240×180 误差 3.51、284×230 3.61、640×480 正确拒收 rc=7 |
| 宿主自检 / 语言键 / 尺寸 / 哈希 / 镜像 | 见最终交付记录（13/13、无缺键、FLASH 82.54%、heap0 37,200 B、全量镜像一致） |

## 10. R9-06 v3 双槽格式回归（bin `74bda2b9…` / 1,731,160 B）

| 用例 | 结果 |
|---|---|
| `user_data_check.py`（v3 改版） | PASS：正常读写/重载/冷复位；stage1/2/3 注入（半截槽忽略/有效新槽/校验后）；坏目标槽忽略；高代槽损坏回退低代；坏文件 -5；IO 错误封锁；legacy v2 读取并升级 `.D0` 槽 |
| `bak_ioerr_check.py`（v3 改版） | PASS：两槽均存在时 D0 IOERR → 返回 US_ST_IOERR、两槽文件不删、缓存封锁；撤销后恢复最高有效槽 |
| `r9_storage_consistency_check.py` | PASS：快照/队列满 -6/连续修改场景保持；v3 before 0..5 + after 0..4 共 11 注入全部回滚旧版本、job=-4、队列不堵 |
| `storage_service_edge_check.py` | PASS：队列满回滚、stage5 失败后 done+2/fail+1、连续 3 条消息冷复位 |
| `storage_service_check.py` | PASS：三事务 done=3/fail=0/ticks=18、回调 max 4.74 ms、单阶段 max 14.39 ms、冷复位保持 |
| `storage_service_stress_check.py --count 500` | PASS：55.1 s / 9.08 事务/s / 零失败；P50 1~2 ms、P95 8~12 ms、P99 16~20 ms、max 60.3 ms；>16 ms 1.60%、>50 ms 0.03%；队列最深 4、最老等待 439 ms；冷复位数据一致并清理回基线 |

## 11. R10 双槽事务正确性 / -7 未知终态 / 恢复等级 / v3 并发回归（bin `b84938ea…` / 1,734,792 B）

| 用例 | 结果 |
|---|---|
| `r10_slot_tx_check.py` | PASS：连续双失败（A stage5 失败、B 再失败 → 盘上 baseline 完好、`exist=valid=1<<(G&1)`、未封锁；C 成功 gen=G+1、冷复位保持 R10C）；异步删除失败 → job=-7、`g_db_svc_unknown+1`、重载 R10X 后 R10Y 正常；同步删除失败 → -7、`g_db_unknown+1`、后续 gen 顺延；mode 46 legacy 救援 `lvl=2`、mode 13 降级 `lvl=1`、正常 `lvl=0`；清理回基线 |
| `user_data_check.py` | PASS：正常读写/冷复位、stage1/2/3、坏目标槽忽略、高代槽损坏回退（`lvl=1`）、坏文件 -5、IO 封锁、legacy v2 迁移 `.D0` |
| `bak_ioerr_check.py` | PASS：两槽均有效时 D0 IOERR → 整体 IOERR、两槽不删不改、封锁；撤销后恢复最高有效槽 |
| `r9_storage_consistency_check.py` | PASS：队列满 -6、联系人/待办快照、11 个 before/after 注入全部回滚且不堵队列 |
| `storage_service_edge_check.py` / `storage_service_check.py` | PASS：队列满回滚、stage5 失败后 done+2、连续 3 条消息冷复位全在；三事务 done=3/fail=0、回调 4.74 ms、单阶段 21.1 ms（WARN） |
| `storage_service_stress_check.py --count 500` | PASS：500 事务 / 64.9 s（7.71 事务/s）/ 零失败；P50 1~2 ms、P95 12~16 ms、P99 40~50 ms、max 60.3 ms；>16 ms 4.70%、>50 ms 0.37%、>120 ms 0；stage3 f_sync 90/500 >16 ms、stage1 open 49/500（max 60.3 ms）；清理回基线 |
| `r10_v3_concurrency_check.py` | PASS（两轮）：音乐 + 200 事务 v3 压力（23.4 s / 34.4 s）零失败、音频三类欠载增量 0、播放全程保持；录音+蓝牙 160×120 + 120 事务（24.3 s / 16.1 s）零失败、录音 rc=0/werr=0/hdr=1/fsize=44+bytes/cap 0、BT 57654 精确/imp_final=0/图库+1 |
| `loop_concurrency_check.py --jpg --w 284 --h 230 --bt-w 160 --bt-h 120` | PASS：JPEG rc=0、BT 字节正确、图库 +2、音频三类欠载 0、触摸生效；WARN：BT 热路径 8 ms、`g_tick_ms_over20=20`、crc_bad+6 |
| `rec_bt_concurrency.py --bt-w 226 --bt-h 154` | PASS：录音无错（write_max 26 ms）、BT 104774 精确、imp_final=0、图库 +1；crc_bad+5（重传兜住，WARN） |
| `img_slice_check.py` / `jpeg_check.py` | PASS：BMP 26 切片/失配 0/去重 17；JPEG 240×180 误差 3.51、284×230 3.61、640×480 正确拒收 rc=7 |
| `storage_audio_concurrency.py` | PASS：音乐 + 同步存储写；音频欠载增量 0、落盘 +5、重载一致、清理回基线 |
| 宿主 / 语言键 / 尺寸 / 哈希 / 镜像 | 见最终交付记录（13/13、无缺键、FLASH 82.72%、heap0 37,176 B、板上 1,734,792 B 全量一致） |

说明：本轮修复了评审 P0 的“失败后后续任务代数跳号截断唯一有效槽”风险；`g_bt_crc_bad`
仍偶发 +2~+7（重传保证字节/导入正确，WARN）；一次三路并发片段曾出现 BT 字节多 9 B
（rc=0、导入成功），已加“按声明总长截断/丢弃越界块 + `g_bt_over_total`”防护，最终
固件复测精确匹配。
