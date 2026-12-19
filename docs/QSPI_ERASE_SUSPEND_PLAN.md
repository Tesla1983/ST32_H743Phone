# QSPI 擦除挂起（Erase Suspend）可行性与 P2 卡顿治理评估

> 2026-12-18，基于 `main` 分支 R4-P0 之后的上板实测。
> 本文只回答**事实与权衡**，不改 `qspi_write_begin/prog` 主写路径；
> 固件里新增的是 SWD 显式触发的独立探测钩子（默认不执行，常态开销 1 次判断）。

## 1. 问题

`docs/CONCURRENCY_MATRIX.md` WARN 2 与 `docs/MAIN_LOOP_LATENCY_PLAN.md` §10 记录：
图片/蓝牙导入窗口内 `g_tick_ms_max` 59~82 ms、`g_tick_ms_over20` 30~50 拍。
P1-C 已经把 4 KB 扇区写拆成"读-比对-擦除"拍与"页编程"拍，分段实测
擦除 47~49 ms / 页编程 7~8 ms，因此**单拍大头就是 `qspi_erase_sector()` 里的
`qspi_wait_busy()` 忙等**。音频不受影响（环余量 ≈84 ms、音频泵补两块），
数据正确性也不受影响，所以它是体验项（P2），不是功能失败。

评审给的候选手段是"QSPI 预擦除 / 擦除挂起"。本文用板级事实判断哪条路能走、
代价是什么。

## 2. 探测方法

### 2.1 固件钩子（`src/qspi_port.c`）

`qspi_suspend_probe(mode)`，由主循环在 `qspi_provision_poll()` 之后、
`img_store_poll()` 之前检测 `g_qspi_sus_probe` 触发一次，跑完自动清 0。
序列（**完全独立于主写路径**）：

1. `qspi_ensure_indirect()`；`qspi_read()` 字模区开头 64 B 作参考值；
2. 从末端扇区 `0x00FFF000` 往下扫 32 个候选，选第一个**整扇 4 KB 全 0xFF** 的
   （实测 0x00FFF000 已被早期自检写过，写死扇区会破坏数据；选中者擦完仍全空，
   无需备份写回，也不碰任何 XIP 常量或图库数据）；
3. `WREN` → `0x20` 扇区擦除（**只发命令，不 `qspi_wait_busy()`**）→ `0x75` 挂起；
4. 等 tSUS（30 µs）→ 读 SR1/SR2；
5. **只有 SR1.BUSY 已落**（挂起成功）才 `qspi_enter_mmap()` 并 XIP 读 64 B 与参考值比对；
6. `qspi_exit_mmap()` → `0x7A` Resume → `qspi_wait_busy()`，记录剩余擦除耗时；
7. 读回**整扇 4 KB**验证全 0xFF；任何出口统一按 SR2.SUS 决定是否显式 `0x7A`：
   Resume 后必须观察到 BUSY 先置位再清零，最终 SUS=0/BUSY=0，最后恢复 mmap。
   清理失败写 `g_qspi_sus_rc=30..38`，不静默覆盖原错误。

安全约束见 `qspi_port.c` 探测函数头部注释。诊断量定义在 `src/qspi_port.h`
（`g_qspi_sus_*`），验收脚本 `tools/qspi_suspend_probe.py`。

⚠ 探测复用 `qspi_port.c` 的 `s_sector` 4 KB 缓冲来扫空闲扇区，因此采用**双层互斥**：
脚本触发前等 `s_split_busy==0 && g_img_busy==0 && g_img_test==0`；主循环消费请求前再查
`qspi_split_write_busy()==0 && g_img_busy==0 && g_img_test==0`，忙时保留请求并记
`g_qspi_sus_defer_cnt`；`qspi_suspend_probe()` 内部最后拒绝 `s_split_busy!=0`。
从而覆盖"主机检查后、固件消费前恰好启动导入"的竞态。

### 2.2 判据

硬判据：`rc==0`、`pattern_ok==1`、挂起后 `SR1.BUSY==0 && SR2.SUS==1`、
`resume_seen==1`、最终 `BUSY==0 && SUS==0`、`xip_bad==0`、`erase_ff==1`、
`g_fault==0`、`g_qspi_mm_ok==1`，且探测后 `g_loop_count` 仍在涨。
选中空闲扇区后先编程/读回 64 B 已知图案，再擦除并验证整扇 4 KB 全 FF，
排除"原本全 FF 导致假通过"。`--inject-fault` 用 mode bit8 模拟挂起后进入映射失败，
要求原错误 16 保留且清理仍完成 Resume/BUSY/SUS 收敛。

## 3. 板上实测（3 次，PASS）

| 次 | rc | SR1 | SR2 | SUS(bit7) | xip_bad | xip_us | resume_ms | erase_ff | 扇区 | fault |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | 0 | 0x00 | 0x82 | 1 | 0 | 2 | 42 | 1 | 0xFFE000 | 0 |
| 2 | 0 | 0x00 | 0x82 | 1 | 0 | 2 | 43 | 1 | 0xFFE000 | 0 |
| 3 | 0 | 0x00 | 0x82 | 1 | 0 | 2 | 4  | 1 | 0xFFE000 | 0 |

- `SR2=0x82` ⇒ SUS(bit7)=1、QE(bit1)=1，**W25Q128JV 的 75h 挂起确实生效**；
- 挂起期间 XIP 读 64 B 仅 **2 µs、零失配**，说明 QUADSPI 控制器在
  "芯片擦除挂起 + memory-mapped 模式"下工作正常，常量区读不受影响；
- 0x7A Resume 能把擦除跑完（扇区全 0xFF），映射恢复、主循环继续、`g_fault=0`；
- 第 3 次 `resume_ms=4` 是擦除时间波动/已空扇区提前完成，不影响结论。

**结论 A：擦除挂起在本硬件与驱动下可行，且已验证挂起期间能正确读取字模常量。**
⚠ 现有证据只覆盖一次 64 B XIP 读，**尚未证明跨主循环持续渲染与触摸**；
后一句话须待分时 Resume 状态机的真实 UI/音频/触摸 A/B 实验后才能成立。

**结论 B（关键）：单纯"发起擦除 → 挂起 → 下一拍 Resume"不能消除卡顿。**
擦除是浮栅物理过程，挂起期间**不推进**；Resume 后仍需 42~43 ms 忙等，
只是把 47 ms 阻塞从拍 A 挪到拍 B。要真正降帧间隔，必须把 Resume 时间**切片**，
并且接受吞吐代价。

## 4. 分时 Resume 的量化权衡

设擦除总时长 E≈47 ms，主循环目标拍 P=16 ms（`FRAME_TARGET_MS`），
每次分时窗口 W = 该拍内允许 Resume 推进的时长（纯 CPU 忙等，不发 QSPI 命令），
每拍命令开销 O≈0.1 ms（exit_mmap / 7Ah / 75h / enter_mmap / 读 SR）。
需要 N=⌈E/W⌉ 个分时拍，之后才进入页编程拍。

以 `loop_concurrency_check.py --jpg --w 284 --h 230` 的 JPEG 284×230（≈84 个 4 KB 切片）为例：

| W | N | 每拍 QSPI 阻塞 | 每扇区占拍数（含编程拍） | 导入总时长（估） | 窗口内帧间隔 |
|---|---|---|---|---|---|
| 现状（不挂起） | 1 | 47~49 ms | 2 | ≈84×55 ms ≈ **4.6 s** | **47~82 ms** |
| 2 ms | 24 | ≈2 ms | 25 | ≈84×25×16 ms ≈ **33.6 s** | ≈16 ms |
| 8 ms | 6 | ≈8 ms | 7 | ≈84×7×16 ms ≈ **9.4 s** | 16~24 ms |
| 12 ms | 4 | ≈12 ms | 5 | ≈84×5×16 ms ≈ **6.7 s** | 16~28 ms |

（估算按每分时拍占满一个主循环拍；W 越大，拍内留给渲染/触摸/音频服务的时间越少，
实际帧间隔会向 W+其它服务靠拢，故给出区间。）

**这是典型的"用吞吐换延迟"**：擦除时间不会凭空消失，只是被摊到多个主循环拍里，
每摊一拍就多消耗一个 16 ms 帧预算。因此不存在"既消除 47 ms 卡顿、又保持导入时长"的
擦除挂起方案。W=12 ms 是三者里最平衡的：导入 4.6 s → 约 6.7 s（+45%），
但帧间隔从最坏 82 ms 降到 16~28 ms。

> 对照历史决策：`docs/MAIN_LOOP_LATENCY_PLAN.md` §8.4 已因"S5 延后擦写会把导入
> 卡到曲目结束（77 s）"而否决延后擦写。用户对**导入总时长**是敏感的，
> 所以 W=2/8 ms 这类放大 2~7 倍的做法不应默认采纳。

## 5. 其它候选手段

| 手段 | 判断 |
|---|---|
| **空闲预擦除池**：空闲时提前把待用扇区擦成 0xFF，导入时跳过擦除 | 需要知道待写扇区并管理空闲池；连续擦除仍是每扇区 47 ms 阻塞，只是移出导入窗口。可作为"后台低优先级服务"另立项，但会与音频/触摸的空闲时间竞争，且需保证 XIP 读不撞上擦除 |
| **精确化擦除判据**（零风险、零代价，**本轮已实施**） | 现 `qspi_write_begin()` 的 `need_erase` 用"扇区内容与 buf 不同"判断；NOR 页编程只能 1→0，因此只有当 `buf` 想把某位从 0 变 1 时才需要擦除。新 `qspi_sector_write_mode()` 按位判断 `(want & ~old) != 0`，页编程可达时直接进 `qspi_write_prog()`（`g_qspi_wr_noerase_cnt` 计数）。对现有图库导入收益有限（实测 `noerase_cnt=0`，待写扇区都含旧数据），但没有任何副作用；`img_slice_check` / `jpeg_check` / 并发回归全部 PASS，见 `CONCURRENCY_MATRIX.md` §4 |
| **64 KB 块擦除（0xD8）批量擦** | 单次阻塞更长（典型 150 ms~1 s），与"降单拍延迟"目标相反 |
| **提高 QSPI 时钟 / 调 CS gap** | 只影响命令传输，不影响浮栅擦除时间；对 `g_bt_crc_bad` WARN 可能有用，是另一条线 |

## 6. 本轮结论与下一步

1. 擦除挂起机制已在本板验证可行（结论 A），钩子与脚本保留为可复现证据：
   `python tools/qspi_suspend_probe.py --repeat 3`。
2. **本轮不实施分时 Resume**：结论 B + §4 表明它必然拉长导入总时长，
   属于产品体验取舍，需先拿到取舍数据再决定，不宜默认替换。
   现有状态（音频零欠载、数据零错误、仅导入窗口帧间隔变大）是已如实记录的 P2 WARN。
   本轮只落地零副作用的精确化擦除判据，全套回归见 `CONCURRENCY_MATRIX.md` §4。
3. 若要继续，顺序为：
   - §5 的**精确化擦除判据已实施**（回归 PASS，但对现有图库无行为变化）；
   - 再用 `g_qspi_sus_probe` 扩展一个分时窗口 W 的可配置实测钩子，
     以 W=12 ms 跑一遍 `loop_concurrency_check.py --jpg` 与 `img_slice_check.py`，
     用真实 `g_tick_ms_max` / 导入墙钟 / 音频欠载数据决定是否上主路径。
4. 无论是否继续，`g_bt_crc_bad` 的零坏块目标（调 SPI 时钟/CS gap）与
   P1-3 硬件资料归档（待提供可分发资料）仍是独立待办。

## 7. 复现

```bash
# 探测（需板上固件含 qspi_suspend_probe 钩子）
python tools/qspi_suspend_probe.py --repeat 3

# 现状并发基线（对照 §4 的"现状"行）
python tools/loop_concurrency_check.py --jpg --w 284 --h 230 --no-bt
python tools/img_slice_check.py
```

> 探测会先在一个**整扇全 0xFF 的空闲扇区**（实测选到 0xFFE000）写入已知图案，
> 再执行擦除挂起；成功后擦回全 0xFF，不改动 XIP 常量、图库索引与 TF 卡任何文件。

## 8. 2026-12-18 评审整改（R6）

### 8.1 P0 状态恢复与互斥

- `qspi_sus_finish()` 改为显式状态机：读 SR1/SR2 → SUS=1 时发 `0x7A` →
  观察 BUSY 置位 → 等 BUSY 清零 → 再确认 SUS=0 → 恢复 mmap。
- 清理错误码 `30..38` 独立记录；原错误非 0 时保留原错误，避免异常出口被报成成功。
- 主循环 + QSPI 层双层互斥，忙时延迟消费，不再依赖 Python 单侧检查。
- 板上 `--inject-fault --repeat 2` PASS：模拟挂起后 `enter_mmap` 失败，
  两次均保留 `rc=16`，`resume_seen=1`、最终 `BUSY=0/SUS=0`、`g_fault=0`。

### 8.2 P0 严格状态验收

正常路径 `--repeat 3` PASS：`pattern_ok=1`、挂起 `SR1=0x00/SR2=0x82`、
`resume_seen=1`、最终 BUSY/SUS 均为 0、XIP 64 B 零失配、整扇 4 KB 全 FF。
Resume 剩余擦除耗时实测 3/40/45 ms，仍说明挂起不缩短物理擦除时间。

### 8.3 P1 不擦除页编程专项

新增 `tools/qspi_write_mode_check.py` 与固件钩子 `qspi_write_mode_poll()`，
仅使用专用扇区 `0x000FE000`，结束恢复全 FF。覆盖：

| 用例 | 结果 |
|---|---|
| 空白扇区部分写 128 B | 命中 1 次 noerase，未擦除 |
| 相同内容再次写入 | `qspi_write_begin()` 返回 0，计数不涨 |
| 前 64 B 改为反码（0→1） | 恰好增加 1 次擦除 |
| 未修改区域 | 整扇 XIP 读回保持原值 |
| 收尾 | 恢复整扇全 FF |

实测 PASS：`noerase_delta=1`、`erase_delta=3`（初始化 + 0→1 + 收尾）、`bad=0`、
`g_fault=0`。专项初期曾因"第一次写入误用最终图案期望"失败；修正测试后通过，
生产读写路径未为该测试保留任何试探性改动。

## 9. 失败关闭、分时 A/B 与栈水位（R7）

### 9.1 失败关闭

`qspi_sus_finish()` 不再在状态未知时无条件进入 mmap：

- 最多 3 轮重读 SR1/SR2，必要时重试 Resume 并等待 BUSY 置位/清零；
- 只有最终明确读到 `BUSY=0 && SUS=0` 才允许 `qspi_enter_mmap()`；
- 状态读取失败、BUSY/SUS 不清或 Resume 失败时写 `g_qspi_sus_rc=39`、
  置 `g_qspi_fault_latch=1`，主循环留 15 s SWD 诊断窗口后受控复位；
- 故障期间探测请求直接拒绝，不再触碰芯片状态。

注入结果：

| 注入 | 期望 | 实测 |
|---|---|---|
| 挂起后进入 mmap 失败 | 原 rc=16，清理成功 | PASS |
| 退出 mmap 失败 | rc=18，清理成功 | PASS |
| Resume 失败 + 状态读失败 | rc=39，锁存，最终状态未知 | PASS |
| BUSY 不清 | rc=39，锁存 | PASS |

> 15 s 窗口只为诊断可读；若未来把挂起接入业务写路径，应改为专用安全状态机，
> 而不是依赖复位。

### 9.2 分时 Resume A/B（仅诊断）

`tools/qspi_suspend_probe.py --ab W` 使用 mode bit31 启用、bit[16:23] 传 W。
只做 Resume/挂起窗口与 SR 状态轮询，不在窗口间切换 mmap，因此测的是
**真实擦除吞吐与窗口长度**，不把它们误称为“渲染已验证”。

| W | 窗口数 | 总耗时 | 单窗口最大 | XIP 失配 |
|---:|---:|---:|---:|---:|
| 0（不挂起） | 1 | 1~42 ms | 1.9~42.5 ms | 0 |
| 2 ms | 3 | 4 ms | 2.0 ms | 0 |
| 8 ms | 1~6 | 0~43 ms | 8.0 ms | 0 |
| 12 ms | 4 | 47 ms | 12.0 ms | 0 |

擦除耗时波动较大；结论不变：挂起不能缩短物理擦除，只能把阻塞切成 W ms
窗口，窗口数增加会带来命令与调度开销。**主写路径仍未采用分时 Resume。**

### 9.3 主栈水位

新增 `src/stack_wm.c/.h`：启动时在 DTCM 主栈填 `0xA5A5A5A5` 哨兵
（保留 2 KB guard），主循环每拍采样，QSPI 探测在 4 KB 局部数组仍驻留时额外采样。

实测：初始化剩余 30,248 B；QSPI 探测后最低剩余 **27,920 B**，
`g_stack_wm_overflow=0`。未发现栈溢出。

### 9.4 受控复位后的遗留 SUS 恢复与测试隔离

受控复位只复位 MCU，不会清除 W25Q128 的擦除挂起状态。硬故障注入后
Flash 保持 `SR2.SUS=1`，下次启动普通擦除命令会被芯片忽略并返回"成功"，
这正是图库测试状态污染的根因。

- `qspi_port_init()` 在确保 QE 后调用 `qspi_recover_orphan_suspend()`：
  读到 SUS=1 时发 `0x7A`，等待 BUSY/SUS 收敛；结果记入
  `g_qspi_boot_sus_cnt / g_qspi_boot_sus_rc`。
- `img_store_clear()` / 测试模式 3 的清库改为：擦索引扇区后回读整扇 4 KB
  确认全 0xFF，最多重试 3 次；不成功则明确返回错误，不再伪造成功。
- 清库后恢复 XIP 映射并立即将 `g_img_used / g_img_count` 归零。
- 板上验证：复位后 `g_qspi_boot_sus_cnt=1`、`boot_sus_rc=0`；
  `img_slice_check` PASS（26 切片、52 ms、像素失配 0、去重 rc=17）；
  `jpeg_check` PASS（240×180/284×230 误差 3.51/3.61，640×480 rc=7）。

### 9.5 最终 mmap 失败锁存与 XIP 业务阻断（R8）

- `qspi_sus_finish()` 在清理前先强制 `qspi_exit_mmap()`，异常发生在映射态时
  不再向映射模式发状态命令；退出失败直接锁存。
- 最终 `qspi_enter_mmap()` 失败也置 `g_qspi_fault_latch=1`（rc=38）。
- 主循环在锁存期间跳过触摸/UI/存储/渲染等一切可能访问 XIP 的服务，只保留
  时基与 SWD 诊断，15 s 后受控复位。
- `--inject-final-mmap` PASS：rc=38、latch=1、Flash 最终 SUS/BUSY 均为 0，
  锁存后 `g_mark_refr` 在 0.4 s 内不增长（2200→2200），证明渲染已停止。
- `--inject-timeout` 复测 PASS：rc=39、latch=1、最终状态未知。

### 9.6 QSPI 统一故障接口（R9-03）

- 新增 `qspi_fault_set(reason)`：首次锁存记录 `g_qspi_fault_reason` 并尽量退出映射；
  `qspi_enter_mmap()` / `qspi_exit_mmap()` 超时、锁存态下所有间接访问
  (`qspi_ensure_indirect`) 均自动失败关闭，不再依赖各调用方自觉检查返回值。
- 缺口修复：
  - `img_store_clear()` 与测试清库 `run_clear()` 检查 `qspi_enter_mmap()` 结果；
    失败时 `g_img_rc=RC_QSPI(10)`、`g_img_qspi_rc` 非零并锁存，清库不再伪报成功。
  - 启动路径 `qspi_port_verify()` 非 OK 或 `font_provision_ensure()` 非 0 时锁存
    （原因 0x10/0x11），跳过后续依赖 XIP 的启动流程，保留 15 s SWD 诊断窗口后复位。
- 原因码：0x10 启动校验 / 0x11 字库 / 0x12 清库 / 0x18 探测退出映射 / 0x20 mmap 进 /
  0x21 mmap 退 / 0x26 探测 rc38 / 0x27 rc39；首次原因保留。
- 验收 `tools/r9_qspi_isolation_check.py` PASS：
  - `--inject-final-mmap`：rc=38、latch=1、reason=0x26、最终 SUS/BUSY=0、
    `g_mark_refr` 停止增长（873→873），16 s 复位后启动校验恢复 OK；
  - `g_img_inj_clear_mmap=1` 清库注入：latch=1、reason=0x12、`g_img_rc=10`、
    `g_img_qspi_rc!=0`、渲染停止（1592→1592），复位后恢复；
  - 正常探测、挂起后 mmap 失败（rc16）、退出映射失败（rc18）回归均 PASS。
