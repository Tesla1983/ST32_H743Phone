# 主循环延迟打点与并发压力测试方案（2026-12-17）

> 状态：**S1 打点已实施并上板；S2 开销对比与 S3 `--no-bt` 基线已测（结果见 §8）。** 下一步 S4（接 ESP32 四重并发）与按数据决定的缓解。
> 目标：回答两个问题 ——（1）主循环每个服务各占多少时间？（2）音乐播放、图库导入、触摸、
> 蓝牙收文件同时进行时，音频会不会欠载、UI 会不会卡死、文件是否正确？

---

## 1. 现状口径（为什么不能拿 g_tick_ms_* 当服务耗时）

`src/main.c` 已有两个量：

| 变量 | 定义 | 读数特征 |
|---|---|---|
| `g_tick_ms_max` | 相邻两拍顶部的 DWT 间隔（`last_cyc` → `now`） | **含上一拍末尾的 `delay_ms(rest_ms)`**；空载也约 16 ms（`FRAME_TARGET_MS`），不是"阻塞了多久" |
| `g_tick_ms_over20` | 间隔 > 20 ms 的拍数 | 只能看"掉帧"，看不出是哪个服务造成 |

`img_store_poll` 分片实测：单切片最长 48~57 ms（`g_img_slice_ms_max`）、同期 `g_tick_ms_max` 50~58 ms ——
说明 16 ms 节拍被该切片本身撑破。**但仅凭这个数字，无法判断音频/蓝牙/触摸各自被拖慢多少，
也无法确认音频 DMA 是否欠载。** 因此需要分服务计时。

音频硬约束（同在一个主循环，漏拍即代价）：
- `wav_play_tick()`：DMA 半缓冲 2048 帧 ≈ **42 ms**（`wav_play.h`）；漏拍即停声/卡顿；
- `audio_rec_poll()`：采集环 **84 ms**（main.c 注释）；漏拍即 `g_cap_lost` 增长。

---

## 2. 打点模型

### 2.1 两个独立口径

| 口径 | 定义 | 用途 |
|---|---|---|
| **服务耗时** `svc` | 调用前/后各读一次 `DWT->CYCCNT`，差值 = 该调用所见墙钟时间 | 找"谁慢" |
| **拍内忙时** `loop busy` | 本拍顶部 `now` 到进入末尾 `delay_ms` 之前（**不含补足延时的等待**） | 看每拍真实占用；与 16 ms 预算对比 |

> 口径说明：`CYCCNT` 在中断期间照走，所以服务耗时 = 主循环视角墙钟（含被 ISR 抢占的周期）。
> 这正符合"对音频/UI 有没有影响"的关注点；不做纯 CPU 时间校正。
> 现有 `g_tick_ms_max` / `g_tick_ms_over20` **保留不动**（帧间隔视角）。

### 2.2 服务槽位（固定顺序，脚本/文档共用）

| # | 枚举 | 调用点（`src/main.c`） | 正常期望 |
|---|---|---|---|
| 0 | `PERF_SVC_TOUCH` | `touch_port_poll()` | 每拍 |
| 1 | `PERF_SVC_UART` | `uart_link_poll(uptime_ms)` | 每拍 |
| 2 | `PERF_SVC_RNG` | `rng_service_poll()` | 每拍 |
| 3 | `PERF_SVC_SPI` | `spi_link_poll(uptime_ms)` | 每拍 |
| 4 | `PERF_SVC_BT` | `bt_recv_poll(uptime_ms)` | 每拍 |
| 5 | `PERF_SVC_RENDER` | `PhoneShell_BoardTick(ms)` 或回退分支 `YMGUI_Refresh(s_ctx)` | 每拍 |
| 6 | `PERF_SVC_WAV` | `wav_play_tick()` | 每拍 |
| 7 | `PERF_SVC_REC` | `audio_rec_poll()` | 每拍 |
| 8 | `PERF_SVC_IMG` | `img_store_poll()` | 每拍（导入时才是长切片） |
| 9 | `PERF_SVC_IMG_MK` | `img_store_mk_poll()` | 每拍（仅测试夹具用） |
| 10 | `PERF_SVC_QSPI_PROV` | `qspi_provision_poll()` | 每拍（未灌库构建为空） |
| 11 | `PERF_SVC_PWM` | 亮度计算 + `bl_pwm_tick()` | 每拍 |
| 12 | `PERF_SVC_DB` | `user_store_poll()` | 每拍（R10-10 新增；Storage Service 分阶段推进） |

不纳入槽位（属于一次性测试钩子，但会计入 `loop busy`）：
`fatfs_bench_poll`、`sd_bench_poll`、`run_dma_bench`、`audio_test_poll`、`run_render_micro`、
`run_xip_micro`、`audio_rec_scan_poll`、`g_flush_measure`/`g_fmc_timing_sweep`/`g_gram_recheck` 等。
（它们仅由 SWD/脚本触发，正常运行时为零；需要时后续再给一槽。）

### 2.3 全局 ABI（`src/main.c`，普通 `.bss`，~224 B）

```c
#define PERF_SVC_N 13
enum {
    PERF_SVC_TOUCH = 0, PERF_SVC_UART, PERF_SVC_RNG, PERF_SVC_SPI, PERF_SVC_BT,
    PERF_SVC_RENDER, PERF_SVC_WAV, PERF_SVC_REC, PERF_SVC_IMG, PERF_SVC_IMG_MK,
    PERF_SVC_QSPI_PROV, PERF_SVC_PWM, PERF_SVC_DB
};
extern volatile uint32_t g_perf_svc_cyc_max[PERF_SVC_N];   /* 该槽最长一次（DWT 周期） */
extern volatile uint32_t g_perf_svc_ms_max[PERF_SVC_N];    /* 同上的毫秒值（只在新 max 时算） */
extern volatile uint32_t g_perf_svc_calls[PERF_SVC_N];     /* 调用次数 */
extern volatile uint32_t g_perf_svc_over2ms[PERF_SVC_N];   /* 单次 > 2 ms 的次数 */
extern volatile uint32_t g_perf_loop_cyc_max;          /* 拍内忙时（不含 delay）最长 */
extern volatile uint32_t g_perf_loop_ms_max;
extern volatile uint32_t g_perf_loop_over16;           /* 拍内忙时 > 16 ms 的拍数 */
extern volatile uint32_t g_perf_enable;                /* 默认 1；写 0 关闭打点（对比开销） */
extern volatile uint32_t g_perf_reset;                 /* 写 1 → 下一拍清空全部并自清 0 */
```

- 放普通 `.bss`（**不要放 `.bss_img`**：NOLOAD 区暖复位不清零）；
- 复位逻辑放在主循环顶部（`now` 之后）：检测 `g_perf_reset`，清零所有计数后清 `g_perf_reset=0`；
- `s_perf_cyc_per_ms = g_dwt_hz / 1000u` 在主循环前算一次，避免每次除；新 max 时才做除法写 `_ms_max`；
- 宏（实现参考）：

```c
#define PERF_T0()                 uint32_t _perf_t0 = DWT->CYCCNT
#define PERF_T1(slot)             do { \
    if (g_perf_enable) { \
        uint32_t _c = DWT->CYCCNT - _perf_t0; \
        if (_c > g_perf_svc_cyc_max[(slot)]) { \
            g_perf_svc_cyc_max[(slot)] = _c; \
            g_perf_svc_ms_max[(slot)]  = _c / s_perf_cyc_per_ms; \
        } \
        g_perf_svc_calls[(slot)]++; \
        if (_c > s_perf_over2_cyc) g_perf_svc_over2ms[(slot)]++; \
    } \
} while (0)
```

- 慢路径统计：`s_perf_over2_cyc = (g_dwt_hz / 1000u) * 2u`（2 ms 阈值）；
- 拍内忙时：在 `spent_ms = (DWT->CYCCNT - now) / ...` 处同时算 `busy_cyc = DWT->CYCCNT - now`，
  比较 `g_perf_loop_cyc_max`、`>16ms` 计数 `g_perf_loop_over16`；
- 开销：每槽一次 CYCCNT 读取 + 比较/计数（无除法，除非刷新 max）；13 个槽位合计远低于 1 ms/拍；
  实施后用 `g_perf_enable=0/1` 对比 `g_refr_cyc` 与 `g_tick_ms_max` 验证开销 < 1%。

---

## 3. 采样与读数

- **SWD 直读**：`bench.rd("g_perf_svc_ms_max", 12)` 等；脚本 `tools/loop_concurrency_check.py`
  已按上表槽位顺序列名并打印表格（打点未实现时自动跳过该表，仅用既有诊断）。
- **清零**：写 `g_perf_reset=1`；`g_tick_ms_max` / `g_img_*` / `g_ao_under_dma` /
  `g_wav_underrun` 仍可单独写 0 清。
- 读数组用一次连续批量读（`b32 base N`），避免逐符号读导致内核短暂停机影响测量。

---

## 4. 验收指标（首轮基线后确认阈值）

### 4.1 服务级（正常负载 / 并发负载各测一轮）

| 类别 | 槽位 | 目标 | 判定 |
|---|---|---|---|
| 在线热路径 | TOUCH / UART / RNG / SPI / BT / PWM | 单次 ≤ 1 ms（首轮看实际） | `over2ms` 应为 0（不满足先看基线再谈优化） |
| 渲染 | RENDER | 平时 / 满负载 ≤ 16 ms 目标；看 `g_refr_cyc` 同口径 | 只记录，掉帧用 `g_tick_ms_over20` |
| 音频 | WAV / REC | 单次 ≤ 5 ms | 超过需看是否与擦写/读卡争用 |
| 导入 | IMG | 非擦写切片应 ≤ 10 ms；擦写切片（约 45 ms）单列 | 用 `g_img_slice_ms_max` 交叉核对 |

> `g_perf_over2ms` 是统一 2 ms 阈值计数，RENDER/WAV/IMG 会天然出现非零，**不按 0 门禁**；门禁只看热路径六项。

### 4.2 并发场景（`tools/loop_concurrency_check.py`）

场景：**音乐播放 + BMP 图库导入 + 桌面触摸滑动 + 蓝牙收文件（ESP32 自测源）** 同时进行。

硬性 PASS：
1. 手动 BMP 导入 `g_img_rc == 0`、`g_img_out_bytes == w*h*2`、`g_img_count == base+1`（在 BT 完成前捕获）；
2. BT 会话 `g_bt_done` 增加、`g_bt_rc == 0`、`g_bt_bytes == 预期`、`g_bt_imp_rc == 0`，最终 `g_img_count == base+2`；
3. `g_ao_under_dma` 增量 == 0、`g_wav_underrun` 增量 == 0（音频不欠载）；
4. 触摸注入被消费：`home_index` 改变（第一/二/三页均按当前页选方向）；`g_img_busy_ticks/refr` 增长；
5. `g_fault == 0`、`g_shell_rc == 0`。

WARN（记录、不下 FAIL，作为后续治理输入）：
- 任一热路径槽 `ms_max > 2 ms`；`g_perf_loop_over16 > 0`；`g_tick_ms_over20` 增长。
- 若音乐正常播完（曲目较短）导致中途停播：仅 WARN，不当作错误。

---

## 5. 并发脚本说明（`tools/loop_concurrency_check.py`）

```
python tools/loop_concurrency_check.py                  # 默认：192x128 BMP + 音乐 + 触摸 + 224x152 蓝牙自测
python tools/loop_concurrency_check.py --no-bt           # 不依赖 ESP32
python tools/loop_concurrency_check.py --no-music        # 无声卡/TF 音乐也可跑
python tools/loop_concurrency_check.py --w 256 --h 192   # 更长的导入窗口
python tools/loop_concurrency_check.py --bt-w 160 --bt-h 120
python tools/loop_concurrency_check.py --no-touch
python tools/loop_concurrency_check.py --keep-gallery   # 不清空图库（计数断言放宽）
```

流程（前置写操作都在计时窗口外做完）：
1. 健康检查（`g_boot_magic`、`g_loop_count` 变化）→ `goto_home` 回桌面；
2. 清空图库（默认；`--keep-gallery` 跳过）→ 写测试 BMP 到卡 `/YMGUI/t_conc.bmp`；
3. 预置触摸注入方向（按当前 `home_index`）、清空诊断计数、预置 `g_bt_recv_w/h`；
4. 窗口开始：起播音乐（`g_wav_test=1`，等 `g_wav_state=1 && g_ao_playing=1`）→ 触发 BT（`g_bt_recv_req=1`）→ 触发图像导入（`g_img_test=1`）→ 触发触摸滑动（`g_bdtap_seq+1`）；
5. 轮询手动导入完成，立即捕获 `img_rc / out_bytes / count / slice_ms_max`；然后等 BT 完成并等其异步导入落库；
6. 停音乐（`g_wav_test=2`）；读取 `g_ao_under_dma`、`g_wav_underrun`、`g_tick_ms_*`、`g_perf_*`、`g_fault` 等；
7. 打印表格 + PASS/FAIL；退出码 0 = 无 FAIL。

迭代工具兼容：
- 固件**未实现** `g_perf_*` 时脚本不报错，跳过逐服务表并提示"未打点（仅既有诊断）"；
- `--no-bt` 时 BT 相关判据自动跳过；
- 音乐文件缺失：`g_wav_rc<0` → 若 `--no-music` 未给则 FAIL 并提示缺 `/YMGUI/MUSIC/TOKYOHOT.WAV`。

---

## 6. 实施步骤

| 步 | 内容 | 验证 |
|---|---|---|
| S1 | `src/main.c` 加 `g_perf_*` 全局、宏、清零钩子、槽位包裹、拍内忙时统计；不改服务顺序/逻辑 | 板级构建 `text/bss` 增量；宿主 `ci_check_host.sh` 不受影响（main.c 不进宿主） |
| S2 | 空载验证：`g_perf_enable=1` vs `0` 对比 `g_refr_cyc`/`g_tick_ms_max`，确认打点开销 < 1%；读 `g_perf_*` 确认 12 槽位都在计数 | 上板 SWD 读数表 |
| S3 | 跑 `loop_concurrency_check.py --no-bt` 与 `--no-bt --no-music`，拿到**单/双任务**基线 | PASS/FAIL + 打印表 |
| S4 | 接 ESP32 跑完整四重并发（音乐 + 导入 + 触摸 + 蓝牙）；看 `g_ao_under_dma` 是否因 45~57 ms 擦写切片欠载 | 结果决定 §7 |
| S5 | 依据 S4 定缓解措施（暂停擦写/预擦除/加缓冲），复测到音频欠载 0 | 回归 |

## 7. 如果测出音频欠载的缓解顺序（先测后改，不先改）

1. **优先测**：播放/录音活跃时把 `img_store` 的长切片（>10 ms，基本就是 QSPI 扇区擦写）**延后**——导入状态机在没有擦写请求时仍可推进读/转码小步；等音频空闲或暂停时再做擦写。
2. 备选：空闲时**预擦除**目标数据扇区（利用无音频的间隙），导入时只写；仍受"擦除时 XIP 停摆"影响，但可避开音频窗口。
3. 备选：加大音频 DMA 缓冲（2048→更大）——以 RAM 预算和 `audio_out.c` 复杂度换时间，不作为首选。
4. 不全盘推迟：手写"暂停音频 50 ms 再继续"会引入可闻断音，除非前面方案不可行。

---

## 8. 上板结果（2026-12-17，S1–S3）

**固件**：`src/main.c` 加 `g_perf_*` 全局/宏/清零钩子/13 处调用点包裹 + 拍内忙时统计（不改服务顺序与逻辑）；`text 1,693,612 → 1,694,492（+880 B）`、`bss 773,924（+220 B）`、FLASH `1,699,008 B（81.02%）`；bin `07a3d8bb…` / elf `b2200b43…`，闸门 2/2 PASS。

### 8.1 S2 槽位确认 + 开销（空闲，g_perf_enable=1）

- 12 槽位调用数全部在涨（1.5 s 窗口 134 次），避免 `-fdata-sections/--gc-sections` 把数组裁掉或漏包裹；
- 空闲 12 槽 `max_ms` 全为 **0（<1 ms）**：TOUCH/UART/RNG/SPI/BT/IMG/IMG_MK/QSPI_PROV/PWM ≤270 cycles；RENDER/WAV 略高但在 1 ms 内；
- 开销对比（同一负载强制重绘，各 25 次中位值）：
  - `enable=1`：903 / 875 cycles；`enable=0`：874 / 881 cycles ⇒ **差异在噪声内**（渲染本身 ~880 cycles 的空间时间）；
  - 静态估算：每拍 13 次 CYCCNT 读 + 比较/计数约 300~400 cycles ≈ 0.75~1 µs / 16 ms ⇒ 远低于 1%。

### 8.2 S3 `loop_concurrency_check.py --no-bt` 基线（192×128 BMP + 音乐 + 触摸）

| 槽位 | calls | max_ms | >2ms |
|---|---:|---:|---:|
| TOUCH | 699 | 0 | 0 |
| UART | 699 | 0 | 0 |
| RNG | 699 | 0 | 0 |
| SPI | 699 | 0 | 0 |
| BT | 699 | 0 | 0 |
| RENDER | 699 | **9** | 6 |
| WAV | 699 | **19** | 9 |
| REC | 699 | 0 | 0 |
| IMG | 699 | **57** | 13 |
| IMG_MK | 699 | 0 | 0 |
| QSPI_PROV | 699 | 0 | 0 |
| PWM | 699 | 0 | 0 |

- 拍内忙时 max **68 ms**、>16 ms 拍数 **14**；`g_tick_ms_max=69`、`g_tick_ms_over20=14`；
- 手动 BMP 导入正常：`rc=0`、`out_bytes=49152`、14 片、图库 0→1；触摸滑动 `home_index 0→1`、`busy_ticks/refr=13/13`；`g_fault=0`、`g_shell_rc=0`；
- ⚠ **首版报的欠载 26 次是取样时机误报（见 §8.4 归因）**：脚本先 `stop_music()` 再读 `g_ao_under_dma`；停播淡出（≥300 ms）里 `wav_play_stop()` 已清 feeder、环被抽干，DMA 半缓冲缺口每次停播被记 +10~13（纯播放无导入也一样）。窗口内实际欠载 = 0。
- RENDER 9 ms / WAV 19 ms 也出现在导入窗口内 —— 是各自被擦写切片放大的单拍排队，不是独立慢路径（热路径 TOUCH/UART/RNG/SPI/BT/PWM 全为 0）。

### 8.3 结论与下一步（按 §7 先测后改）

- 热路径（TOUCH/UART/RNG/SPI/BT/PWM）单拍全部 **< 1 ms**，无需改动；
- **S5「延后擦写」经实测不需要做**：单次 48~57 ms 的 QSPI 擦写切片在音频环余量（最低 4096 半字≈42 ms + DMA 双半缓冲 ≈42 ms ≈ **84 ms**）之内，窗口内 `g_ao_under_dma` 保持 0；延后反而会让导入在整首曲目（TOKYOHOT.WAV ≈77 s）期间卡住；
- 需修正的是压测脚本取样时机（已在 §8.4 修正并复测 PASS）；
- 残余观察项：JPEG 长图导入历史最坏切片约 98 ms（> 84 ms 余量）—— 若后续 S4/JPEG 并发复现欠载，再按 §7.1 治理。

### 8.4 S5 归因与修正后复测（2026-12-17）

**归因实验（同固件、192×128 BMP、音乐播放）**

| 实验 | 条件 | 结果 |
|---|---|---|
| 原脚本首/次跑 | 导入 + 触摸 + 轮询，读欠载在 `stop_music()` **之后** | `under_dma=26` / `13`，`ring_used_min=0`，`under_short=2048`，`under_first_ms=898~2491` |
| A/B（无轮询） | 音乐 + 无效路径(1 次 SWD 写) vs 音乐+BMP 导入(14 片/54 ms) | 两者 `under_dma=0`；B 环最低 6144 半字(63 ms) |
| C | 纯播放 + 低频 SWD 轮询（无导入） | `under_dma=0` |
| H | 纯播放：2 s 盲等读 0；连读 5 次仍 0；**`stop_music()` 后跳到 10** | 停播本身产生欠载计数（rmin=0, short=2048） |
| G | 盲窗口（音乐+BMP 导入+触摸，零 SWD 3 s）后**首读** | **`under_dma=0`**，rmin=4096 半字(42 ms)，切片 49 ms，busy_ticks/refr=26/26 |

⇒ 26/13 来自停播淡出阶段（`wav_play_stop` 清 feeder 后环抽干、DMA 用 hold 填半缓冲），与导入窗口无关。

**脚本修正**：`tools/loop_concurrency_check.py` 把 `g_ao_under_dma / g_ao_underrun / g_wav_underrun` 锁存移到 `stop_music()` **之前**（窗口/蓝牙等待结束后立即读），并在文首注明该取样约定。

**修正后 `--no-bt` 复测（PASS，0 失败）**

- `g_ao_under_dma=0`、`g_ao_underrun=0`、`g_wav_underrun=0`（`playing_mid=1`）；
- `IMG max 55 ms（>2ms 13 次）`、`WAV 11 ms`、`RENDER 9 ms`、热路径 6 槽 `max_ms=0`；
- `loop busy max 66 ms / over16=2`、`g_tick_ms_max=67`、`g_tick_ms_over20=2`；
- 导入 `rc=0 / out_bytes=49152 / slices=14 / 图库 0→1`；触摸 `home_index 0→1`、`busy_ticks/refr=13/13`；`g_fault=0`、`g_shell_rc=0`。

---

## 9. P1-C 图像写扇区切片拆分与音频补数（2026-12-18）

### 9.1 原因定位（先量后改）

给 `qspi_write` 增加分段耗时（`g_qspi_wr_ms_*`、`g_qspi_wr_max_*`）并新增
`tools/jpeg_slice_probe.py`，在同一张 284×230 JPEG（每轮随机内容、全扇区擦写）上连测：

| 段落 | 耗时 |
|---|---:|
| 4 KB 读（整扇区覆盖时直接跳过） | <1 ms |
| 扇区擦除（含忙等待） | **46~49 ms** |
| 16 页编程（256 B×16） | **7~8 ms** |
| 一次 `qspi_write` 合计 | 54~56 ms |

⇒ 旧「单拍 = 擦除 + 页编程」≈56 ms；而历史最坏 **97~98 ms** 的根因另行定位到
**重复导入（rc=17）收尾**：旧流程先写新索引条目（索引扇区擦除 ~48 ms），再
`img_store_delete()` 写 0 删除同一条目（同扇区再擦除 ~48 ms），两次 `qspi_write`
落在同一拍。板上对重复导入实测 `g_img_slice_ms_max = 97~98 ms`（`touch_probe --immediate`）。

### 9.2 改动

1. **把 4 KB 扇区写拆成两拍**（`src/qspi_port.c/.h`）：
   - `qspi_write_begin(buf, addr, len)`：读-比对-擦除（整扇区覆盖时省掉 4 KB 读）；
     返回 `0`=内容相同无需写、`1`=已擦除待页编程、`<0`=错误；
   - `qspi_write_prog()`：只做 16 页编程（退映射+1 字节探测读后写，沿用旧安全序列）；
   - `qspi_write_cancel()`：异常收尾清挂起状态（`img_finish` 统一调用）。
   - 约束：单次写入 ≤4 KB 且不跨扇区（BMP/JPEG 块写、尾块、16 B 索引都满足）。
2. **BMP / JPEG 状态机**（`src/img_store.c`）：
   - `ImgSlice_t.wr_stage` / `JpegCtx.wr_stage+wr_len+rem_n`：擦除拍结束返回，下一拍只页编程；
   - JPEG 行跨 4 KB 块边界的余量存 `s_jrem[640]`（`.bss_img`，SRAM1 +640 B）；
   - 去掉 `slice_flushed` 单拍限制，改为「本拍触发过一次擦除即让出」。
3. **去重前置**：`bmp_finish` / `jpeg_finalize` 先 `find_duplicate_of()`，重复时直接返回
   rc=17、**不写索引**（未写索引的槽位仍为空，数据区空块与删除后状态一致），
   消除两次擦除同拍。
4. **音频补数加强**（`src/audio_out.c`）：擦写拍让主循环单拍 ~50~63 ms，而原泵每拍最多补
   一块（半环 4096 半字 = 42 ms）⇒ 平均拍长连续 >42 ms 时环单调下降至见底（实测并发
   压测 `g_ao_under_dma=3~6`、`ring_min=0`）。改为每拍最多补两块：第一块仍按原阈值
   （空间 ≥半环才读卡，正常 16 ms 节拍读卡频率不变），其后把残余空间（≥128 半字）也
   用小补数补满（可补到半环），等效每拍补数上限 84 ms；退役无用的 `pump_quarter()`。
5. **诊断**（`src/qspi_port.c`）：`g_qspi_wr_ms_total_last/max`、`g_qspi_wr_ms_erase_max`、
   `g_qspi_wr_ms_prog_max`、`g_qspi_wr_ms_read_max`、`g_qspi_wr_max_*`、`g_qspi_wr_erase_cnt`。

### 9.3 实测（P1-C 固件，FLASH 1,701,440 B / 81.13%）

| 用例 | 结果 |
|---|---|
| `tools/jpeg_slice_probe.py`（284×230×4 轮全擦写） | 切片上限 **49~51 ms**（分段前 55~57）；擦除 max 47~49 ms、页编程 max 7~8 ms；rc=0 |
| 重复导入（rc=17） | `g_img_slice_ms_max = 50 ms`（修前 97~98 ms）；count 不变、dup_skip+1 |
| `tools/img_slice_check.py`（192×128 BMP） | PASS：26 拍（原 14）、切片上限 **51 ms**、像素失配 0、去重 rc=17 count 1→1 |
| `tools/jpeg_check.py` | PASS：240×180 误差 3.51 / 284×230 误差 3.61（与改前逐项一致）、640×480 rc=7 |
| `tools/loop_concurrency_check.py --no-bt` | **PASS 0 失败**：`g_ao_under_dma=0 / g_ao_underrun=0 / g_wav_underrun=0`；IMG max 52 ms、WAV max 26 ms、RENDER 9 ms、loop busy 62 ms、tick 63 ms；触摸 `home_index 0→1`；rc=0、slices=26、busy/refr=25/25、`g_fault=0` |
| `tools/storage_recovery_check.py` | P1-C 后回归通过（320×320 JPEG 中途复位用例已适配分片节拍） |

备注：`g_perf_svc_ms_max` 的 WAV 由改前 14~20 ms 升到 26 ms（长拍后补两块、SD 读 2 次），
换来连续擦写期间环不再下降；WAV 不在热路径（>2 ms 计数只作 WARN，不判 FAIL）。

---

## 10. P0 并发矩阵补齐（2026-12-18）

第三轮评审指出的"四重并发尚未真跑"已在上板补齐，详细结果、脚本与 WARN 口径见
`docs/CONCURRENCY_MATRIX.md`。摘要：

- `loop_concurrency_check.py` 新增 `--jpg`（JPEG 手动导入），默认即音乐 + 导入 + 蓝牙 + 触摸；
  JPEG 284×230 → 84~85 切片、切片 max 49~52 ms、音频三类欠载增量均 0；
- 四重并发（音乐 + JPEG + 蓝牙收文件 + 触摸）：BT 102,198/102,198 B、导入成功、图库 +2，
  音频欠载 0；`g_bt_crc_bad` 增量为 5~13（单跑也 +3，重传兜住，按 WARN 记）；
- 新增 `tools/rec_bt_concurrency.py`（录音 + 蓝牙同时写卡）：录音 2.6 MB，
  `werr=0`、`cap_lost=0`、`hdr_ok=1`、BT 导入成功；
- 新增 `tools/bt_failover_check.py`（蓝牙传输中 SPI 失联）：降级 +1、会话 3.2 s 完成、
  bytes 36,918/36,918、导入成功、撤销后恢复 +1；
- 新增 `tools/storage_audio_concurrency.py`（音乐中用户数据事务写）：saves +5、
  数据一致、音频欠载 0。

体验项仍保留：导入窗口 `g_tick_ms_max` 59~82 ms、`over20` 30~50 拍（QSPI 擦除 47~49 ms
仍是单拍大头），属 P2 体验优化（预擦除/擦除挂起），不影响音频与数据正确性。

## 11. P2 擦除挂起探测与精确化擦除判据（2026-12-18）

针对 §10 末尾的体验项，先量后改，完整数据、量化模型与方案对比见
`docs/QSPI_ERASE_SUSPEND_PLAN.md`：

- 新增 `qspi_suspend_probe()`（SWD 写 `g_qspi_sus_probe` 触发一次）与
  `tools/qspi_suspend_probe.py`：自动挑选整扇全 0xFF 的空闲扇区，
  验证 `0x20` 擦除 → `0x75` 挂起 → 恢复 mmap → XIP 读 → `0x7A` Resume 全流程；
- 板上 3 次全 PASS：挂起后 `SR1.BUSY=0`、`SR2=0x82`（SUS=1/QE=1），
  挂起期间 XIP 读 64 B 仅 2 µs、零失配，Resume 后擦除完成、`g_fault=0`、
  主循环继续；**但 Resume 后仍需 42~43 ms 忙等** ⇒ 挂起可让 XIP 恢复，
  却不能无损消除擦除时间，分时 Resume 必然拉长导入总时长（吞吐换延迟）；
- 因此本轮**不实施分时 Resume**，只落地零风险的 `qspi_sector_write_mode()`
  按位判据：NOR 页编程只能 1→0，仅当期望内容需要把 0 变 1 时才擦扇区
  （`g_qspi_wr_noerase_cnt` 计数）；`qspi_write_begin` 返回值 1 的语义
  扩为"扇区已就绪待页编程"，`qspi_write_prog` 不变；
- 结论：导入窗口帧间隔仍是 P2 WARN，若要继续需按 §11 文档的 W 参数实测取舍
  （推荐先试 W=12 ms），本轮不做产品体验层面的默认替换。

---

## 12. R10-10 帧耗时细分（2026-12-19）

§2 的服务槽只回答"每个**服务**最长占多少"，回答不了"**这一帧**是谁拖慢的"：
`g_perf_loop_ms_max` 变大时，慢的那一帧与当前槽的 max 可能根本不在同一帧
（max 是跨帧最大值，而慢帧是某一帧的偶发）。R10-10 补的就是这一层归因。

### 12.1 归并模型（13 槽 → 7 类）

| 类 | 成员槽 |
|---|---|
| `INPUT` | `TOUCH` |
| `RENDER` | `RENDER` |
| `STORAGE` | `DB`（`user_store_poll`，R10-10 新增打点） |
| `IMG` | `IMG` + `IMG_MK` |
| `LINK` | `UART` + `SPI` + `BT` |
| `AUDIO` | `WAV` + `REC` |
| `OTHER` | `RNG` + `QSPI_PROV` + `PWM`，以及未归类的直调（兜底） |

### 12.2 诊断量（全部 `.bss_sram2`，不挤 DTCM heap0）

```c
#define FRAME_CAT_N  7u
#define FRAME_HIST_N 6u
extern volatile uint32_t g_perf_frame_slot_cyc[PERF_SVC_N];   /* 帧内各槽累计（归并前原始）*/
extern volatile uint32_t g_frame_break_us[FRAME_CAT_N];       /* 最近一帧各类忙时 us */
extern volatile uint32_t g_frame_break_max_us[FRAME_CAT_N];   /* 单帧各类最大 us */
extern volatile uint32_t g_frame_slow_sum_us[FRAME_CAT_N];    /* 慢帧(>16ms)各类累计 us */
extern volatile uint32_t g_frame_slow_worst_us[FRAME_CAT_N];  /* 最慢一帧的 7 类拆解 us */
extern volatile uint32_t g_frame_slow_dom[FRAME_CAT_N];       /* 慢帧中各类"当最大头"次数 */
extern volatile uint32_t g_frame_hist[FRAME_HIST_N];          /* 帧间隔直方图 */
extern volatile uint32_t g_frame_last_busy_us;                /* 最近帧忙时 us */
extern volatile uint32_t g_frame_busy_max_us;                 /* 单帧忙时最大 us */
extern volatile uint32_t g_frame_slow_cnt;                    /* 慢帧数（帧间隔 > 16 ms）*/
extern volatile uint32_t g_frame_slow_worst_ms;               /* 最慢一帧帧间隔 ms */
extern volatile uint32_t g_frame_slow_worst_busy_us;          /* 最慢一帧忙时 us */
extern volatile uint32_t g_frame_slow_worst_dom;              /* 最慢一帧"最大头"类 */
extern volatile uint32_t g_frame_break_valid;                 /* 上一帧拆解是否有效 */
```

**直方图分桶边界与"慢帧"判据严格对齐**（这一条是被 E3 自检逼出来的）：

| 桶 | 0 | 1 | 2 | 3 | 4 | 5 |
|---|---|---|---|---|---|---|
| 区间 | < 12 ms | 12–15 ms | == 16 ms（目标节拍）| 17–24 ms | 25–40 ms | ≥ 41 ms |

于是得到一条**硬约束**：`g_frame_slow_cnt == hist[3] + hist[4] + hist[5]`。
最初的分桶是"<8 / 8-11 / 12-15 / 16-19 / 20-31 / ≥32"，与慢帧判据 `> 16 ms`
不对齐 ⇒ 空载 16 ms 节拍全部落进"16-19"桶，`slow_cnt=0` 而桶合计 1323，
`tools/r10_frame_break_check.py` 的 E3 直接判 FAIL。这不是脚本写错，是**固件口径不自洽**，
按"用数据说话"改正分桶，而不是放宽脚本。

### 12.3 时序（为什么归因放在"下一拍顶部"）

`g_perf_frame_slot_cyc` 在一帧内由 `PERF_T1` 累加，帧尾算归类并置 `g_frame_break_valid=1`；
**下一拍顶部**才用它 + 这一拍的 `ms`（= 刚结束那一帧的帧间隔）判慢帧、归因、填直方图，
判完立刻清空槽计数供本帧重新累加。这样"慢帧"与"这一帧的拆解"是同一帧的数据，
不会出现"max 来自第 100 帧、拆解却是第 1376 帧"的错配。

### 12.4 验收脚本

`tools/r10_frame_break_check.py`（E0–E6）：有效位、归并守恒（7 类 ≤ 忙时）、
慢帧与直方图一致（§12.2 硬约束）、归因成对（每慢帧恰有一个最大头）、
最慢帧拆解合理、无 ≥41 ms 超长帧。场景：`idle` / `music` / `gallery`。

