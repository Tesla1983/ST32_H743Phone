# 全系统并发验收矩阵（P0，2026-12-18）

对应第三轮评审的"四重并发验收"补齐项。所有用例均在当前固件
（bin `525ac2e5…` / FLASH 1,714,376 B）上板实测，硬件为 STM32H743VIT6 小板 +
W25Q128 XIP + TF 卡 + ES8311 + ESP32-S3（WiFi/SPI 上行，ESP-IDF v6.1）。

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
