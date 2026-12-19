# 改进清单（源自 2026-12-16 外部评审 + 仓库核实）

> 口径：只列经代码/仓库核实**值得做**的项；评审里“补蜂窝/浏览器/相机真实功能”“立即上 RTOS”
> 等不采纳（原因见文末）。状态随推进更新。

## P0 — 低成本、直接补短板（本轮实施）

| # | 项 | 动作 | 状态 |
|---|---|---|---|
| P0-1 | **宿主自检纳入 CI** | `host_check/ci_check_host.sh` 一键：构建宿主 → `--selftest` 全过 → 三套 UI 脚本 13 张 raw565 两遍逐字节一致；`build_host.sh`/`run_host_ui.sh` 改为按脚本定位仓库（Windows Git Bash 与 Linux CI 通用）；`.github/workflows/firmware-build.yml` 新增 `host-check` job | ✅ 已实施 |
| P0-2 | **16 App「真实 / 界面演示」矩阵** | `README.md` / `README_EN.md` 在“固件能力”下加表，明确每个 App 的数据来源与硬件依赖；同时去掉 README 里厂商原理图的本机盘符路径 | ✅ 已实施 |
| P0-3 | **LICENSE 拆分第三方许可** | `LICENSE.md` 明确：项目原创部分 CC-BY-SA-4.0；YMGUI（Apache-2.0）、STM32H7 HAL/LL、CMSIS（Apache-2.0）、FatFs（ChaN）、BSP/SYSTEM 厂商示例、DejaVu 字模各自保留原许可并列出位置 | ✅ 已实施 |
| P0-4 | **清源码残留旧板 I2C 结论** | `src/es8311.h`、`src/es8311.c`、`phone_shell/apps/{files,recorder}.c` 的“无外部上拉 / 内部 ~40 kΩ / 根治 4.7 kΩ”等旧板注释删除；严格同线数替换，固件二进制哈希不变 | ✅ 已实施（闸门 2/2 PASS） |
| P0-5 | **ESP32 链路协议参考文档** | 新增 `docs/ESP32_LINK_PROTOCOL.md`：SPI1 64B 事务格式、UART4 回退帧、命令/响应表、`$!BD` 二进制模式、BT 文件会话 2 KB 块 + CRC16 + 重传、超时/重试参数、版本兼容规则 | ✅ 已实施（文档） |

## P1 — 单独立项（需专门迭代 + 上板验证）

| # | 项 | 范围与验收 | 状态 |
|---|---|---|---|
| P1-1 | **`img_store_poll` / QSPI 擦写分片化** | 把 BMP/JPEG 导入、删除的阻塞流程改为可恢复状态机，每拍只做有限工作；保留 XIP 映射不变式；验收含导入耗时上限、动画/触摸/音频/网络并发不卡死、既有图片验收脚本回归。设计与里程碑见 `docs/IMG_IMPORT_TIME_SLICING_PLAN.md` | ✅ 已实施（2026-12-16，见下） |
| P1-2 | **ESP32 固件入库 + 协议版本号** | ESP32 源码已入主仓库 `firmware/esp32_uplink/`；CI 新增 `esp32-build`（ESP-IDF v6.1）；`$?PING` 回应答 `<proto>,<caps>`（v1.3）；两侧按 `docs/ESP32_LINK_PROTOCOL.md` 兼容规则维护 | ✅ 已实施（2026-12-18） |
| P1-3 | **硬件资料归档** | 原理图/模块接线图的允许公开版本 + 硬件版本说明放入 `docs/hw_ref/`；README 引用改为仓库内文档（本机盘符路径已去） | ⏸ 待提供可分发资料 |

### P1-1 实施结果（2026-12-16）

- **BMP**：拆成 `bmp_begin()` / 每拍一次 `bmp_step()`（一块 4 KB）/ `bmp_finish()`，局部变量迁入 `.bss` 的 `ImgSlice_t`；像素算法/索引/去重不变。
- **JPEG**：`HAL_JPEG_Pause/Resume` 把解码改成可恢复状态机；ISR 回调只置 `paused_in/paused_out` 并暂停 FIFO，输入补块（`jpeg_read_aligned`）、输出块行转码与 4 KB 写都在主循环切片里完成（顺带消除 ISR 里做 FatFs 与 QSPI 擦写）。超时兜底 8 s，尾部不足块走同一路径补处理。
- **XIP/并发**：每个切片返回前 `qspi_enter_mmap()`；`main.c` 去掉 `g_img_busy` 对渲染/触摸的门闩；只读 Gallery 访问器不再被 busy 拦截；删除/清空/新导入写路径仍按 busy 拒绝。
- **删除**：单张删除仅改 16 B 索引（单次扇区擦写，~45 ms 上限），保持同步并纳入切片耗时留证。
- **诊断**：新增 `g_img_slices / g_img_slice_ms_max / g_img_slice_cyc_max / g_img_last_slices / g_img_state`，`main.c` 增 `g_img_busy_ticks`（busy 期间主循环拍数）与 `g_img_busy_refr`（busy 期间渲染次数）。
- **实测**（`tools/img_slice_check.py`、`tools/jpeg_check.py`、`tools/files_check.py`、`tools/img_check.py`、导入中触摸横滑）：
  - 192×128 BMP：14 拍、单切片最大 **48~57 ms**（旧实现整张一拍 200ms~数秒；本图旧口径 207ms for 96×64，按比例约 1 s）；`g_tick_ms_max` 50~58 ms；busy 期间主循环 13 拍、渲染 13 次；像素失配 0；重复导入 rc=17、条目数不变。
  - JPEG 240×180：37 拍、像素判定 OK（平坦区平均误差 2.72、超差 0）；284×230：51 拍、OK；超限 328×200 → rc=7（parse 拒收）。
  - 导入期间注入桌面横滑：`home_index 0→1`、`g_img_busy_ticks=36`、`g_img_busy_refr=36`、切片最大 54 ms、`g_fault=0`。
  - `files_check.py` PASS（清空图库后）；`img_check.py` PASS；`gallery_shot.py` 修正「下一张」坐标 (62,426) 后目视第 1/2 张正确。
  - 固件 `text 1,693,332`（+1,848 B）/ `bss +160 B`；FLASH `1,697,828 B`（80.96%）；新参考哈希 bin `21aef597…` / elf `66870684…`。

## 不采纳 / 暂缓（附理由）

| 建议 | 判断 |
|---|---|
| 引入 FreeRTOS / 立即大改调度 | 评审自身也未要求；先做 P1-1 协作式分片即可覆盖主要阻塞点 |
| 补蜂窝通信、网页引擎、真实相机/陀螺仪 | 属硬件与新项目，不是当前阶段改进；已在 README 矩阵中标注为界面演示 |
| 立刻拆分 `audio_out.c`/`es8311.c` 等百 KB 模块 | 等 P0-1 CI 守护到位后，随功能改动渐进拆，避免无测试保护的大重构 |
| 把项目改名/重定位为“多媒体终端” | README 已按“裸机手机原型/主体功能已上板实测”+真实/演示矩阵表述，无需改名 |

## 本轮验证记录（2026-12-16）

- `bash host_check/ci_check_host.sh` → rc=0：`phone_shell selftest: OK`；13/13 raw565、尺寸 307200、两遍逐字节一致。
- 板级重建 `cmake --build build --target ymgui-bin` → `python3 ci/check_firmware_hash.py build ci/firmware_reference.sha256` **2/2 PASS**（bin `be50b3d4…` / elf `fa664058…`，与参考一致；本轮仅改注释/脚本/文档）。
- CI：`firmware-build`（固件构建+哈希闸门）与 `host-check`（宿主自检+UI 确定性）两个 job。

### 补充（2026-12-17）：PB9 复用根治

原评审第 4 条「硬件复用关系」落地：ESP32 串口由 UART4(PB9/PB8) 迁到 **UART8(PE1/PE0)**，PB9 专归 ES8311 I2S2_WS(LRCK)，不再放音借脚/停声还脚。新板接线按 README 表改 PE1/PE0；验证见 `docs/upstream/README.md` §十五。

## 第二轮评审 P0（稳定性里程碑首批，2026-12-17 ~ 18）

| # | 项 | 动作 | 状态 |
|---|---|---|---|
| R2-P0-1 | **主循环长耗时治理：逐服务打点 + 基线** | `src/main.c` 增 `g_perf_svc_*[12]` / `g_perf_loop_*` 打点（S1）；S2 开销噪声内；S3 `--no-bt` 基线：热路径 6 槽 <1 ms，IMG 48~57 ms 擦写切片；归因证明首报 26 次欠载是脚本 `stop_music()` 后读数误报，修正取样后窗口内**欠载 0**，48~57 ms 切片在音频环余量（≈84 ms）内 ⇒ **不做延后擦写**（详见 `docs/MAIN_LOOP_LATENCY_PLAN.md` §8） | ✅ 已实施（268599e / 783497d） |
| R2-P0-2 | **ESP32 固件进入 CI** | `.github/workflows/firmware-build.yml` 新增 `esp32-build` job（`espressif/idf:v6.1` 容器，构建 `firmware/esp32_uplink/`，上传 bin/elf）；本地干净目录同配置构建通过（bin 1,324,336 B） | ✅ 已实施（2026-12-18） |
| R2-P0-3 | **SPI 心跳 / 失联降级 UART8 / 协议版本与序号去重** | SPI status `bit1`=从机存活；1200 ms 无存活→降级（命令走 UART8，清未发命令环）；降级每 100 ms 探测、连续 3 次存活恢复；ESP32 SPI 静默 >1 s 自动把帧输出切回 UART0；`$?PING` 回 `<proto=1.3>,<caps=3>`；命令 `#<seq>$?...` 重试复用序号、对端重复 seq 只重放缓存 `$!RS` 不重执行；新增 `tools/link_health_check.py` | ✅ 已实施并上板验证（2026-12-18） |
| R2-P0-4 | **文档一致性** | `LICENSE.md`（ESP32 源码位置）、ESP32 CMake/源码注释 v6.0.3→v6.1、README 命令口 GPIO16→GPIO22/现行口表、HARDWARE 旧设计加历史抬头、`docs/ESP32_LINK_PROTOCOL.md` 升 v1.3、本清单 P1-2 更新 | ✅ 已实施（2026-12-18） |

## 第三轮 P1（按序推进，2026-12-18 起）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R3-P1-A | **Flash/RAM 分区预算进 CI** | 新增 `ci/check_size_budget.py` + `ci/size_budget.json` + `docs/SIZE_BUDGET.md`：STM32（FLASH 2 MB、DTCM heap0 门槛 36 KB、AXI heap1 门槛 128 KB、SRAM1~4 90% 红线、段重叠/越界硬断言）与 ESP32（factory 2 MB 分区 85% 红线、分区表不越 4 MB、IRAM 97% / DRAM 94% / RTC SLOW 95% 红线）双侧闸门；CI `build` 与 `esp32-build` job 各加一步；纯 Python ELF 解析不依赖交叉工具链 | ✅ 已实施 |
| R3-P1-B | **存储异常与掉电恢复测试** | 图库索引加 CRC14 + 结构校验（坏条目按空槽、旧格式 flags=0x0001 兼容）；修 `pick_new_note` 把 f_stat I/O 错误当空号导致覆盖旧笔记；`g_img_inj_*` / `g_fs_io_fail` 故障注入；`tools/storage_recovery_check.py` 4 组用例板上全 PASS（坏条目拒收/旧格式兼容、导入中途复位、卡上半截文件、FatFs I/O 注入自愈），详见 `docs/STORAGE_RECOVERY.md` | ✅ 已实施（2026-12-18） |
| R3-P1-C | **JPEG 大图长图切片耗时优化** | 4 KB 扇区写拆两拍（`qspi_write_begin` 擦除 / `qspi_write_prog` 页编程，BMP/JPEG 状态机各加 `wr_stage`）；去重前置到写索引之前（消除 rc=17 时同拍两次擦除 ≈98 ms）；音频泵每拍最多补两块并补齐残余（擦写拍 50~63 ms 时环不再累积下降）。实测：JPEG 284×230 切片 49~51 ms、擦 47~49 / 写 7~8 ms；重复导入 50 ms（修前 97~98）；`img_slice_check` PASS（26 拍/51 ms/像素 0 失配）、`jpeg_check` PASS（误差与改前一致）、`loop_concurrency_check --no-bt` PASS（音频欠载 0）；详见 `docs/MAIN_LOOP_LATENCY_PLAN.md` §9 | ✅ 已实施（2026-12-18） |
| R3-P1-D | **真实功能：联系/任务持久化 + 聊天应用** | 新增 `src/user_store.c/.h` + `BoardContacts_*/BoardTasks_*/BoardChat_*`：TF 卡 `/YMGUI/DATA/*.TXT` 文本存储（TMP+改名原子写、坏行忽略/回退默认、SRAM2 缓冲不挤 heap0）；待办可自定义新增并持久化文本/勾选；通讯录支持增删改/翻页/搜索（最多 8 条）；「短信」改「聊天」按对象保存会话历史并只读回看（如实标注不联网发送）；宿主内存桩 + `phone_selftest.inc` 同步；`tools/user_data_check.py` 板端实测（写入/重载/掉电重启保持/清理）全 PASS，`docs/USER_DATA_STORAGE.md` | ✅ 已实施（2026-12-18） |

## 第四轮 P0（数据完整性与全系统并发，2026-12-18）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R4-P0-1 | **用户数据事务写与掉电恢复** | `user_store` 格式升 v2（gen + 头 + 正文 CRC32）；写 TMP → f_sync/f_close 检查 → 回读校验 → 旧正式改 BAK → TMP 改正式 → 再校验 → 删 BAK；启动扫描 正式/.TMP/.BAK 选代数最高且有效者恢复；旧 v1 兼容。`g_db_inj_stage=1/2/3` 阶段注入 + 复位 + `g_db_recover` 验证，以及半截 TMP 忽略、BAK 回滚用例全 PASS（见 `docs/USER_DATA_STORAGE.md`） | ✅ 已实施（2026-12-18） |
| R4-P0-2 | **读取错误状态区分与防覆盖** | `US_ST_OK/NF/CORRUPT/IOERR`（`g_db_status`）；通讯录/待办读错显示默认但封锁保存（返回 -5），保存前重试恢复；聊天读错 Load/Append 均负值拒绝、绝不重建截断历史；`g_db_inj_io` 注入读错验证不覆盖原文件 | ✅ 已实施（2026-12-18） |
| R4-P0-3 | **四重并发与全矩阵实测** | 补 `--jpg` + 新增 `rec_bt_concurrency.py` / `bt_failover_check.py` / `storage_audio_concurrency.py`；音乐+JPEG+触摸、音乐+JPEG+蓝牙+触摸、录音+蓝牙、蓝牙中 SPI 失联、用户数据+音乐全 PASS，音频/采集欠载 0、文件与图库校验正确；`g_bt_crc_bad` 重传与导入卡顿按 WARN 如实记录（`docs/CONCURRENCY_MATRIX.md`） | ✅ 已实施（2026-12-18） |
| R4-P0-4 | **CI 翻译表检查 + 尺寸文档统一** | `tools/check_lang_keys.py` 未引用条目降为提示（rc=0）、缺键仍 rc=1；workflow `host-check` job 新增翻译键检查步骤；`SIZE_BUDGET.md` / `USER_DATA_STORAGE.md` 数字统一到当前固件（FLASH 1,714,376 B 81.75%、heap0 37,624 B、SRAM2 93,904 B） | ✅ 已实施（2026-12-18） |

## 第五轮 P2（导入卡顿治理，2026-12-18）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R5-P2-1 | **QSPI 擦除挂起可行性探测** | 新增 `qspi_suspend_probe()` 钩子 + `tools/qspi_suspend_probe.py` + `docs/QSPI_ERASE_SUSPEND_PLAN.md`；板上 3 次 PASS（SR1.BUSY=0、SR2.SUS=1、挂起期间 XIP 读 64B 仅 2µs 零失配、Resume 擦除完成、g_fault=0），同时证实 **Resume 仍需 42~43 ms**，分时 Resume 会把导入时长放大 1.4~7 倍 | ✅ 已实施（探测与结论） |
| R5-P2-2 | **精确化擦除判据（零风险）** | `qspi_sector_write_mode()` 按位判断：仅当期望内容需要 0→1 时才擦扇区，页编程可达则直接进 `qspi_write_prog`（`g_qspi_wr_noerase_cnt`）；`qspi_write_begin` 返回 1 语义扩为"扇区已就绪待页编程"；img_slice/jpeg/并发回归验证 | ✅ 已实施（2026-12-18） |
| R5-P2-3 | **分时 Resume 上主路径** | 需按 `QSPI_ERASE_SUSPEND_PLAN.md` §4 选 W（推荐 12 ms）实测 `g_tick_ms_max` / 导入墙钟 / 音频欠载后再决定是否替换；属产品体验取舍，**不默认采纳** | ⏸ 待取舍 |
| R5-P2-4 | **g_bt_crc_bad 零坏块** | 四重并发 +5~13（单跑也 +3，重传兜住）；需调 SPI 时钟/CS gap 或协议增强 | ⏸ 待立项 |

> 本轮口径：探测证明机制可行 ≠ 应该实施。用户此前已因"导入会拖到曲目结束"否决 S5
> 延后擦写（`MAIN_LOOP_LATENCY_PLAN.md` §8.4），对导入总时长敏感，故 P2 只做
> 无副作用的判据优化与事实留证，不替用户拍板吞吐/延迟取舍。

## 第六轮评审整改（QSPI 状态保护，2026-12-18）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R6-P0-1 | **挂起探测异常恢复** | 清理函数按 SR2.SUS 显式 Resume；验证 BUSY 先置位后清零、最终 SUS=0；失败写 rc=30..38 且保留原错误。`--inject-fault --repeat 2` 板上 PASS（rc=16 保留、状态收敛、fault=0） | ✅ 已实施 |
| R6-P0-2 | **固件侧互斥** | 主循环消费前检查 `g_img_test/g_img_busy/qspi_split_write_busy()`，忙时保留请求并计 `g_qspi_sus_defer_cnt`；QSPI 层内部再拒绝 `s_split_busy!=0`，覆盖主机检查与消费之间的竞态 | ✅ 已实施 |
| R6-P0-3 | **SUS/Resume 硬验收 + 已知图案** | 挂起必须 SUS=1；Resume 必须观察到 BUSY=1 再归零；最终 SUS=0；空闲扇区先写/读回 64 B 图案，擦后验证整扇 4 KB 全 FF。正常路径 3 次 PASS | ✅ 已实施 |
| R6-P1-1 | **不擦除页编程专项** | 新增 `tools/qspi_write_mode_check.py`：空白部分写、重复写跳过、0→1 擦除、未改区保留、整扇读回；专用扇区 0xFE000，结束恢复全 FF。实测 noerase_delta=1、erase_delta=3、bad=0 | ✅ 已实施 |
| R6-P0-4 | **分段写错误码契约统一** | `qspi_write_begin/prog()` 原实现返回正错误码、头文件却约定负错误码，调用方 `q<0` 会漏判；已统一错误返回负数，0/1 语义不变 | ✅ 已实施 |
| R6-P2-1 | **修正测试硬件型号** | `CONCURRENCY_MATRIX.md` 的 ESP32-S3 改为实际经典 ESP32-D0WD-V3，并记录 STA MAC；与 ESP32 README 一致 | ✅ 已实施 |
| R6-P1-2 | **真实物理断电恢复** | 仍需 USB 开关/继电器切断整板电源；现有 stage 注入 + 复位不能替代物理掉电 | ⏸ 待硬件 |
| R6-P1-3 | **Storage Service 分阶段写** | 先量得 UI 写操作最大 43.97 ms（TMP 写 15.3 / 改名 16.1 / 删 BAK 11.4 ms）；新增主循环 12 阶段有限状态机、4 槽异步提交、SRAM2 缓冲与同步 API 兼容；UI 改调 Async，内存立即生效、事务后台落盘。`tools/storage_service_check.py` 两轮 PASS：回调 2.77 ms、单阶段 10.2~12.1 ms、零失败、冷复位数据保持；原 `user_data_check.py` 全量 PASS。详见 `docs/STORAGE_SERVICE.md` | ✅ 已实施（2026-12-18） |
| R6-P1-4 | **蓝牙 CRC 坏块定位** | 需记录坏块序号、期望/实际 CRC、重试次数与 SPI CS/READY 时序；现有重传保证完整但未零坏块 | ⏸ 待立项 |

## 第七轮可靠性收口（2026-12-18）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R7-P0-1 | **BAK IOERR 误删除** | `us_recover()` 在 `best==1` 时只要正式或 BAK 为 IOERR 即返回 IOERR；未知状态候选一律不删除；只有旧正式已安全转 BAK 且新正式校验通过才删 BAK。新增 `g_db_inj_io_mask` 按正式/TMP/BAK 独立注入；`tools/bak_ioerr_check.py` 板上 PASS | ✅ 已实施 |
| R7-P0-2 | **QSPI 失败关闭** | `qspi_sus_finish()` 有限重试、只有 SR 明确 BUSY=0/SUS=0 才恢复 mmap；状态未知写 rc=39、锁存故障并受控复位。挂起后 mmap 失败、退出 mmap 失败、Resume+状态读失败、BUSY 不清四类注入 PASS | ✅ 已实施 |
| R7-P1-1 | **完整并发回归** | 最终固件 `loop_concurrency_check.py --jpg` 带 BT PASS（音频三类欠载 0、图库 +2、触摸生效、crc_bad+4 由重传兜住）；`rec_bt_concurrency.py` PASS（录音无写错/采集无丢失、BT 字节与图库+import 均正确，crc_bad+4）；修正两个脚本按实际输出尺寸/增量断言 | ✅ 已实施 |
| R7-P1-2 | **主栈水位** | 新增 `src/stack_wm.c/.h`、DTCM 栈哨兵与每拍采样；QSPI 探测额外采样。实测最低剩余 27,920 B、溢出 0 | ✅ 已实施 |
| R7-P2-1 | **分时 Resume A/B** | 新增 `--ab W` 诊断钩子（mode bit31 + W 高位），W=0/2/8/12 实测窗口与总耗时；不改主写路径，产品取舍仍待用户确认 | ✅ 已实测 |
| R7-P2-2 | **真实物理断电** | 用户明确不做；现有 stage 注入 + 冷复位不能替代物理断电 | ⏸ 用户决定不做 |
| R7-P0-3 | **图库测试污染隔离** | 根因：受控复位不清 W25Q 擦除挂起（SR2.SUS 遗留），导致后续擦索引返回成功但内容不变；`qspi_port_init()` 增加启动 `0x7A` 恢复；清库擦后校验并恢复 XIP、归零 used/count（R8 起升级为整扇 4 KB 校验）。复跑 `img_slice_check`、`jpeg_check` 全 PASS | ✅ 已实施（2026-12-19） |

## 第八轮 Storage Service / QSPI 可靠性专项（2026-12-19）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R8-P0-1 | **Storage Service 失败终态与队列释放** | `us_svc_fail` 统一释放槽位、回滚 BAK/TMP、失效内存缓存；`g_db_svc_inject_stage` 阶段失败注入。`storage_service_edge_check.py`：stage5 失败后 done+2/fail+1/dropped+1，后续事务继续并落盘 | ✅ 已实施 |
| R8-P0-2 | **同一会话连续异步追加** | 基于队列中同路径最高代数快照追加，严格串行；Load 在有待处理任务时直接返回内存快照、不触盘恢复。连续 3 条立即快照与冷复位后全部存在 PASS | ✅ 已实施 |
| R8-P0-3 | **QSPI 最终 mmap 失败锁存与 XIP 阻断** | 清理前强制 exit_mmap；最终 enter_mmap 失败置 latch/rc38；锁存期主循环跳过触摸/UI/存储/渲染，仅保留诊断，15 s 后受控复位。`--inject-final-mmap` 实测 rc38/latch1/渲染计数停止增长 | ✅ 已实施 |
| R8-P1-1 | **清库整扇 4 KB 校验** | `img_idx_wipe` 回读整扇 4 KB 全 FF，最多重试 3 次 | ✅ 已实施 |
| R8-P1-2 | **异步提交失败完整回滚** | 联系人编辑保存旧结构体、删除保存完整数组、待办新增/勾选恢复原状态；模式22队列满四项回滚全 PASS | ✅ 已实施 |
| R8-P1-3 | **栈水位状态语义** | 拆为 `saturated`（达到测量上限）/`min_free` 低水位/`overflow`（哨兵触底或 SP 到底部）；不再把安全饱和标为溢出 | ✅ 已实施 |
| R8-P2-1 | **最终固件完整回归** | 存储边界/Storage Service/BAK/用户数据、QSPI 全部注入、图像、完整蓝牙/录音并发、宿主、尺寸与镜像均 PASS（卡侧阶段抖动 WARN） | ✅ 已实施（2026-12-19） |

## 第九轮 R9：跨路径事务一致性与存储故障闭环（2026-12-19）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R9-01 | **联系人/待办路径级快照** | 统一 `us_svc_latest_body()`；contacts/tasks 缓存失效时先读同路径最高代数队列快照，不触盘恢复。连续三次修改首笔失败后读取快照正确、后续落盘、冷复位保持；待办同理 | ✅ 已实施 |
| R9-02 | **全阶段故障注入** | 新增 after-stage 注入（0..10）；修复 `st` 被 us_probe 覆盖导致 stage5/10 注入与计时错误；before 0..11 + after 0..10 共 23 用例全部回滚正确、队列不堵 | ✅ 已实施 |
| R9-03 | **QSPI 统一故障接口** | `qspi_fault_set(reason)` + `g_qspi_fault_reason`；enter/exit mmap 超时与锁存态间接访问自动失败关闭；清库检查映射恢复并锁存（CLI 不再伪报成功）；启动 verify/font 失败锁存并停止后续 XIP 启动路径。隔离验收 PASS | ✅ 已实施 |
| R9-04 | **事务 job 状态与 UI 保存反馈** | job_id、8 槽结果环、`BoardStore_LastJob/JobState`；聊天/联系人/待办 tick 更新保存中→已保存/失败；聊天队列满统一 -6 | ✅ 已实施 |
| R9-05 | **microSD 长期压力测试** | 压力模式 28 + 直方图；500 事务 120.2s 零失败，P50 1~2ms / P95 16~20ms / P99 40~50ms / max 63.9ms；长尾主因 stage3 f_sync（295/500 >16ms），其次删 BAK 与改名 | ✅ 已实施 |
| R9-07 | **队列观测** | `g_db_svc_pending`、`oldest_wait_ms/max`、`queue_depth_max`、16 桶全局/分阶段直方图；500 事务下队列最深 4、最老等待 max 973ms | ✅ 已实施 |
| R9-06 | **存储格式 v3 双槽（降 rename/unlink）** | 逻辑文件→`.D0/.D1` 双槽，gen 奇偶映射；事务 12→6 阶段，普通写无 rename/unlink/stat；失败删除本次目标槽、断电回退旧槽；legacy v1/v2 自动读取并升级。500 事务压力：120.2s→55.1s（9.08/s），P99 40~50→16~20ms，>16ms 6.98%→1.60%，>50ms 0.37%→0.03% | ✅ 已实施（2026-12-19） |
| R9-08 | 读写一致性交错专项 | R9-01/02 已覆盖写失败+读快照；与加载/并发交错压力可视需求并入后续 | ⏸ 后续 |
| R9-09 | 蓝牙 CRC 坏块诊断 | 记录坏块序号/CRC/重试/SPI 时序后再调速率 | ➡ 由 R10-09 落地（2026-12-19） |
| R9-10 | UI 帧间隔归因 | 现有 g_perf 服务分项 + 存储直方图；进一步细分渲染/输入 | ➡ 由 R10-10 落地（2026-12-19） |
| R9-11/12 | 长期运行与 CI 静态闸门 | 每轮回归已有尺寸/哈希/语言键/宿主；长期运行留待长测 | ⏸ 后续 |

## 第十轮 R10：双槽事务正确性与 v3 并发验收（2026-12-19）

| # | 项 | 动作 / 验收 | 状态 |
|---|---|---|---|
| R10-01 | **双槽任务执行时重排代数 + 硬保护** | 路径级已提交代数缓存（6 项，SRAM2）+ `us_gen_rescan`；stage 0 只做 mount/mkdir，stage 1 打开目标槽前重设 `gen=base+1`、选相反奇偶槽并硬校验；同步 `us_write_tx` 对 `gen<=已提交` 强制+1。修复“A 失败后 B 按入队代数截断唯一有效槽”的跳号风险 | ✅ 已实施 |
| R10-02 | **连续双失败注入测试** | `tools/r10_slot_tx_check.py`：A 失败、B 再失败，baseline 槽完好且唯一有效；C 随后成功 gen+1，冷复位保持 | ✅ 已实施 |
| R10-03 | **回滚删除检查与 -7 未知终态** | `us_unlink_target()` 检查结果 + `g_db_inj_unlink_fail`；删除失败 → -7、`g_db_svc_unknown`/`g_db_unknown`、同步 API 透传 -7；异步/同步注入均 PASS，残留完整新槽重载生效且后续 gen 顺延 | ✅ 已实施 |
| R10-04 | **加载恢复等级** | `g_db_load_level`（0 正常/1 低代槽降级/2 legacy 救援/3 未知/4 空）；mode 46 双槽损坏+legacy 有效 → `lvl=2`；mode 13 → `lvl=1` | ✅ 已实施 |
| R10-05 | **v3 存储 + 音乐并发** | `r10_v3_concurrency_check.py`：音乐 + 200 事务零失败，音频三类欠载增量 0（两轮 23.4 s / 34.4 s） | ✅ 已实施 |
| R10-06 | **v3 存储 + 录音 + 蓝牙并发** | 录音 + BT 160×120 + 120 事务零失败；录音 rc=0/werr=0/hdr=1/cap 0；BT 字节精确、imp_final=0、图库+1（两轮 24.3 s / 16.1 s） | ✅ 已实施 |
| R10-07 | **FATFS 长尾分析** | 500 事务复测 3 次：55.1/58.2/64.9 s 零失败；长尾来自 stage3 `f_sync`（90/500 >16 ms，max 55.1 ms）与 stage1 `f_open(CREATE_ALWAYS)` 分配（49/500，max 60.3 ms），随卡状态波动；不改格式，后续可做 cluster/分配诊断或降 sync 频率 | ✅ 已分析 |
| R10-08 | **长时间稳定运行** | 500 事务压力 + 两轮 200/120 事务并发 + 全量回归，零失败、冷复位一致、队列最深 4、无封锁 | ✅ 已覆盖 |
| R10-09 | **蓝牙 CRC 坏块诊断** | **本轮完成**：`uart_link` 新增 BD 负载 CRC 失败环（8 项：seq/len/want/got/span_ms/tx/tx_us/spi_err）+ 最近块三件套；`bt_recv` 新增最近坏块上下文（seq/len/retry/gap/wait）与 `g_bt_retry_max`、`g_bt_bad_hist[5]`（连续第 1/2/3/4/≥5 次失败分布）、`g_bt_jump_last`；`spi_link` 新增单笔事务 CS 时序（`g_spi_tx_us_last/max`）与 burst 统计（`g_spi_burst_last/max/polls/sum`）。`tools/r10_bt_crc_diag_check.py` 上板 7/7 PASS：57 头帧/57 收齐/7 坏块，环计数与累计一致、环内容自洽（`want≠got` 确为真失配）、重试上界与分布成对；坏块归因（seq=44/len=2048/第 1 次/gap 112 ms/span 64 ms/tx 31）说明坏块集中在特定块且**一次重传即成功**；D6 由实测 228 µs vs 理论 328 µs（64 B @1.562 MHz）确认单笔事务无拖长。保留按声明总长截断越界块保护（`g_bt_over_total`） | ✅ 已实施（2026-12-19） |
| R10-10 | **UI 帧耗时细分** | **本轮完成**：13 个服务槽 → 7 类归并（INPUT/RENDER/STORAGE/IMG/LINK/AUDIO/OTHER），新增 `PERF_SVC_DB` 把 `user_store_poll` 纳入打点；诊断量含最近帧拆解/单帧最大/慢帧各类累计/慢帧最大头次数/最慢帧 7 类快照/帧间隔直方图，全部 `.bss_sram2`；**直方图分桶与慢帧判据严格对齐**（桶 3+4+5 之和恒等于 `g_frame_slow_cnt`，此约束由 E3 自检逼出）。`tools/r10_frame_break_check.py` 三场景 7/7 PASS：idle 零慢帧、music 14 慢帧**全部归因 STORAGE**（累计 323 ms，与 R10-07 `f_sync` 长尾一致）、gallery 17 慢帧全部归因 IMG（累计 807 ms，与 §9 导入切片一致） | ✅ 已实施（2026-12-19） |
